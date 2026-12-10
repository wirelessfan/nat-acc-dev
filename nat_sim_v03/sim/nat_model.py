"""
Behavioral + Cycle-Approximate Simulator for LTE Cat.4 MiFi NAT Offload Subsystem.

Supports:
  - mode="v02" (V0.2 baseline with R2-01, R2-03, R2-04, R2-08, R2-09 defects)
  - mode="v03" (V0.3 fixed architecture: 2-bit port_gen, 16-entry static rule table,
                FLT INV_ADDR clear + SW timer authority, TTL<=1 Punt, 2-bit sparse
                staging promotion, DMA per-client stats)
  - cache_kb in {0, 8, 16} (0 = direct DDR bypass, 8/16 = 4-way Read-Only DataCache)
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Dict, List, Optional, Tuple
import numpy as np


# 12-bit bijective permutation on 0..4095: perm(idx) = ((idx * A) & 0xFFF) ^ B
PERM_A = 2653  # odd -> coprime with 4096
PERM_A_INV = pow(PERM_A, -1, 4096)
PERM_B = 0x5A3
PORT_BASE = 10000


def perm12(idx: int) -> int:
    return ((idx * PERM_A) & 0xFFF) ^ PERM_B


def perm12_inv(val: int) -> int:
    return ((val ^ PERM_B) * PERM_A_INV) & 0xFFF


@dataclass
class NatEntry:
    entry_idx: int
    valid: bool = False
    client_idx: int = 0
    client_gen: int = 0
    port_gen: int = 0  # V0.3 R2-01: 2-bit generation in rsvd0[1:0]
    proto: int = 6
    lan_port: int = 0
    remote_ip: int = 0
    remote_port: int = 0
    is_static: bool = False  # V0.2 only (occupies idx 0..15)


@dataclass
class NatCtrlMeta:
    """Core0 DDR control-plane metadata (~16B/entry -> 64KB total)."""
    created_ms: int = 0
    last_seen_ms: int = 0
    proto_timeout_ms: int = 30_000
    port_gen_counter: int = 0  # monotonically increments mod 4 on each slot reuse


@dataclass
class StaticRule:
    """V0.3 R2-03: Dedicated 16-entry static port-forwarding / DMZ rule in Core2 SRAM."""
    valid: bool = False
    wan_port: int = 0
    proto: int = 6
    client_idx: int = 0
    lan_port: int = 0


@dataclass
class ClientEntry:
    valid: bool = True
    client_gen: int = 1
    lan_ip: int = 0xC0A80101


@dataclass
class DmaClientStats:
    """V0.3 R2-05: 64 x 24B = 1.5 KB DMA completion accumulator."""
    rx_bytes: int = 0
    tx_bytes: int = 0
    rx_pkts: int = 0
    tx_pkts: int = 0


@dataclass
class CacheLine:
    valid: bool = False
    tag: int = -1  # entry_idx >> 1 (64B line holds 2 x 32B entries)
    lru_ts: int = 0


@dataclass
class StagingSlot:
    line_addr: int = -1
    last_seen_us: int = 0
    hits: int = 0  # V0.3 R2-09: 2-bit saturating hit counter (0..3)


class ReadOnlyNatDataCache:
    """4-way set-associative Read-Only NAT DataCache (0 / 8 / 16 KB) + 64-entry Staging."""

    def __init__(
        self,
        cache_kb: int = 16,
        mode: str = "v03",
        promote_win_us: int = 100_000,        # 100 ms burst window
        promote_sparse_win_us: int = 2_000_000,  # 2000 ms sparse periodic window (V0.3)
    ):
        self.cache_kb = cache_kb
        self.mode = mode
        self.promote_win_us = promote_win_us
        self.promote_sparse_win_us = promote_sparse_win_us
        self.ways = 4
        self.line_bytes = 64  # 2 x 32B NAT entries per cacheline
        self.num_sets = (cache_kb * 1024) // (self.ways * self.line_bytes) if cache_kb > 0 else 0
        self.sets: List[List[CacheLine]] = [
            [CacheLine() for _ in range(self.ways)] for _ in range(self.num_sets)
        ]
        self.staging: List[StagingSlot] = [StagingSlot() for _ in range(64)]
        self.access_seq = 0

        # Counters
        self.hits = 0
        self.misses = 0
        self.promotions = 0
        self.bypasses = 0

    def invalidate_entry(self, entry_idx: int) -> None:
        if self.num_sets == 0:
            return
        line_addr = entry_idx >> 1
        set_idx = line_addr % self.num_sets
        tag = line_addr // self.num_sets
        for way in self.sets[set_idx]:
            if way.valid and way.tag == tag:
                way.valid = False

    def lookup(self, entry_idx: int, now_us: int) -> bool:
        """Return True on cache hit, False on miss (and update staging/promotion)."""
        self.access_seq += 1
        if self.num_sets == 0:
            self.misses += 1
            self.bypasses += 1
            return False

        line_addr = entry_idx >> 1
        set_idx = line_addr % self.num_sets
        tag = line_addr // self.num_sets

        for way in self.sets[set_idx]:
            if way.valid and way.tag == tag:
                way.lru_ts = self.access_seq
                self.hits += 1
                return True

        self.misses += 1
        # Check 64-entry direct-mapped staging buffer
        stg = self.staging[line_addr & 63]
        promote = False
        if stg.line_addr == line_addr:
            gap = now_us - stg.last_seen_us
            if self.mode == "v02":
                promote = gap <= self.promote_win_us
            else:
                # V0.3 R2-09: burst window OR 2-bit hit counter within sparse window
                stg.hits = min(3, stg.hits + 1)
                promote = (gap <= self.promote_win_us) or (
                    stg.hits >= 2 and gap <= self.promote_sparse_win_us
                )
            stg.last_seen_us = now_us
        else:
            stg.line_addr = line_addr
            stg.last_seen_us = now_us
            stg.hits = 1

        if promote:
            self._install(set_idx, tag)
            self.promotions += 1
            stg.line_addr = -1
            stg.hits = 0
        else:
            self.bypasses += 1
        return False

    def _install(self, set_idx: int, tag: int) -> None:
        ways = self.sets[set_idx]
        victim = min(ways, key=lambda w: (0 if not w.valid else 1, w.lru_ts))
        victim.valid = True
        victim.tag = tag
        victim.lru_ts = self.access_seq


class NatOffloadSubsystem:
    """Full behavioral + cycle-approximate model of Core0 + Core2 + DataCache + DMA."""

    def __init__(
        self,
        mode: str = "v03",
        cache_kb: int = 16,
        core2_freq_mhz: float = 200.0,
        r_cycles: float = 150.0,
        hdr_ddr_fetches: float = 1.0,
        policer_pps: Optional[int] = None,
    ):
        assert mode in ("v02", "v03")
        self.mode = mode
        self.cache_kb = cache_kb
        self.core2_freq_hz = core2_freq_mhz * 1e6
        self.r_cycles = r_cycles
        self.hdr_ddr_fetches = hdr_ddr_fetches
        self.policer_pps = policer_pps

        self.hot_table: List[NatEntry] = [NatEntry(entry_idx=i) for i in range(4096)]
        self.ctrl_meta: List[NatCtrlMeta] = [NatCtrlMeta() for _ in range(4096)]
        self.flt: List[int] = [0] * 4096  # 16-bit Tick_10ms timestamp (0 = sentinel in V0.3)
        self.clients: List[ClientEntry] = [
            ClientEntry(valid=True, client_gen=1, lan_ip=0xC0A80101 + i) for i in range(64)
        ]
        self.static_rules: List[StaticRule] = [StaticRule() for _ in range(16)]
        self.dma_stats: List[DmaClientStats] = [DmaClientStats() for _ in range(64)]
        self.cache = ReadOnlyNatDataCache(cache_kb=cache_kb, mode=mode)

        # Runtime counters
        self.hot_table_core2_writes = 0
        self.punted_ttl_pkts = 0
        self.dropped_ttl_pkts = 0
        self.policer_dropped_pkts = 0

    def dynamic_pool_range(self) -> range:
        return range(16, 4096) if self.mode == "v02" else range(0, 4096)

    def encode_wan_port(self, entry_idx: int, port_gen: int) -> int:
        if self.mode == "v02":
            return PORT_BASE + perm12(entry_idx)
        return PORT_BASE + ((perm12(entry_idx) << 2) | (port_gen & 0x3))

    def decode_wan_port(self, wan_port: int) -> Optional[Tuple[int, int]]:
        offset = wan_port - PORT_BASE
        if self.mode == "v02":
            if not (0 <= offset < 4096):
                return None
            return perm12_inv(offset), 0
        if not (0 <= offset < 16384):
            return None
        pgen = offset & 0x3
        idx = perm12_inv(offset >> 2)
        return idx, pgen

    def add_static_rule(self, slot: int, wan_port: int, proto: int, client_idx: int, lan_port: int) -> bool:
        if not (0 <= slot < 16):
            return False
        if self.mode == "v02":
            # V0.2 mistakenly puts static rule inside flow table 0..15 with fixed perm(idx) port
            e = self.hot_table[slot]
            e.valid = True
            e.is_static = True
            e.client_idx = client_idx
            e.client_gen = self.clients[client_idx].client_gen
            e.proto = proto
            e.lan_port = lan_port
            e.remote_ip = 0
            e.remote_port = 0
            return True
        self.static_rules[slot] = StaticRule(
            valid=True, wan_port=wan_port, proto=proto, client_idx=client_idx, lan_port=lan_port
        )
        return True

    def create_flow(
        self,
        entry_idx: int,
        client_idx: int,
        lan_port: int,
        remote_ip: int,
        remote_port: int,
        now_ms: int,
        proto: int = 6,
        proto_timeout_ms: int = 30_000,
    ) -> int:
        meta = self.ctrl_meta[entry_idx]
        if self.mode == "v03":
            meta.port_gen_counter = (meta.port_gen_counter + 1) & 0x3
        pgen = meta.port_gen_counter if self.mode == "v03" else 0

        e = self.hot_table[entry_idx]
        e.valid = True
        e.client_idx = client_idx
        e.client_gen = self.clients[client_idx].client_gen
        e.port_gen = pgen
        e.proto = proto
        e.lan_port = lan_port
        e.remote_ip = remote_ip
        e.remote_port = remote_port
        e.is_static = False

        meta.created_ms = now_ms
        meta.last_seen_ms = now_ms
        meta.proto_timeout_ms = proto_timeout_ms
        return self.encode_wan_port(entry_idx, pgen)

    def delete_flow(self, entry_idx: int) -> None:
        self.hot_table[entry_idx].valid = False
        self.cache.invalidate_entry(entry_idx)
        if self.mode == "v03":
            # R2-04: INV_ADDR clears FLT[idx] = 0 (sentinel)
            self.flt[entry_idx] = 0

    def aging_scan(self, now_ms: int, flt_stale_threshold_ms: int = 30_000) -> List[int]:
        """Core0 30s aging scan; returns list of deleted entry_idx."""
        deleted: List[int] = []
        now_tick_10ms = (now_ms // 10) & 0xFFFF
        thresh_ticks = flt_stale_threshold_ms // 10

        for idx in self.dynamic_pool_range():
            e = self.hot_table[idx]
            if not e.valid:
                continue
            flt_val = self.flt[idx]
            meta = self.ctrl_meta[idx]

            if self.mode == "v02":
                # V0.2 defect (R2-04): relies solely on FLT without sentinel or SW timer check
                age_ticks = (now_tick_10ms - flt_val) & 0xFFFF
                if flt_val != 0 and age_ticks >= thresh_ticks:
                    self.delete_flow(idx)
                    deleted.append(idx)
            else:
                # V0.3 fix (R2-04): FLT=0 means untouched since creation; FLT stale is
                # necessary but not sufficient — final authority is Core0 32-bit SW timer.
                if flt_val != 0:
                    age_ticks = (now_tick_10ms - flt_val) & 0xFFFF
                    flt_stale = age_ticks >= thresh_ticks
                    if not flt_stale:
                        # Sync Core0 SW last_seen from fresh FLT
                        meta.last_seen_ms = now_ms - age_ticks * 10
                        continue
                if (now_ms - meta.last_seen_ms) >= meta.proto_timeout_ms:
                    self.delete_flow(idx)
                    deleted.append(idx)
        return deleted

    def forward_dl_packet(
        self,
        wan_port: int,
        proto: int,
        remote_ip: int,
        remote_port: int,
        pkt_len: int,
        ttl: int,
        now_us: int,
    ) -> Tuple[str, Optional[int]]:
        """
        Process a WAN->LAN packet on Core2.
        Returns (action, target_client_idx) where action in {"FORWARD", "MISS", "PUNT_TTL", "DROP_TTL"}.
        """
        if ttl <= 1:
            if self.mode == "v02":
                self.dropped_ttl_pkts += 1
                return "DROP_TTL", None
            self.punted_ttl_pkts += 1
            return "PUNT_TTL", None

        # V0.3 R2-03: Check dedicated 16-entry static rule table first (supports arbitrary external port & peers)
        if self.mode == "v03":
            for rule in self.static_rules:
                if rule.valid and rule.wan_port == wan_port and rule.proto == proto:
                    cidx = rule.client_idx
                    self.dma_stats[cidx].rx_bytes += pkt_len
                    self.dma_stats[cidx].rx_pkts += 1
                    return "FORWARD", cidx

        decoded = self.decode_wan_port(wan_port)
        if decoded is None:
            return "MISS", None
        idx, pgen = decoded
        e = self.hot_table[idx]

        # Lookup cache (updates cache stats)
        self.cache.lookup(idx, now_us)

        if not e.valid:
            return "MISS", None
        if e.proto != proto:
            return "MISS", None
        if self.mode == "v03" and e.port_gen != pgen:
            return "MISS", None

        # Client generation check
        c = self.clients[e.client_idx]
        if not c.valid or c.client_gen != e.client_gen:
            return "MISS", None

        # V0.2 static rule in flow table vs dynamic entry remote check
        if not e.is_static:
            if e.remote_ip != 0 and (e.remote_ip != remote_ip or e.remote_port != remote_port):
                return "MISS", None

        # Hardware updates FLT on Cache/Bridge hit (read-only hot table!)
        now_tick_10ms = ((now_us // 1000) // 10) & 0xFFFF
        self.flt[idx] = now_tick_10ms if now_tick_10ms != 0 else 1

        # V0.3 R2-05: DMA completion accumulator updates per-client stats
        if self.mode == "v03":
            self.dma_stats[e.client_idx].rx_bytes += pkt_len
            self.dma_stats[e.client_idx].rx_pkts += 1

        return "FORWARD", e.client_idx

    def simulate_workload(
        self,
        events,
        target_pps: int,
        ddr_l_mean: float,
        ddr_l_std_ratio: float = 0.15,
        seed: int = 123,
    ) -> Dict[str, float]:
        """Run cycle-approximate simulation over a packet event stream."""
        rng = np.random.default_rng(seed)
        n = len(events)
        if n == 0:
            return {}

        # Reset cache stats for clean run
        self.cache = ReadOnlyNatDataCache(cache_kb=self.cache_kb, mode=self.mode)
        self.policer_dropped_pkts = 0

        # Generate lognormal DDR latency samples around ddr_l_mean
        sigma = np.sqrt(np.log(1.0 + ddr_l_std_ratio ** 2))
        mu = np.log(ddr_l_mean) - 0.5 * sigma ** 2
        l_samples = rng.lognormal(mean=mu, sigma=sigma, size=n)

        # Effective PPS after optional LAN Rx Ring policer
        eff_pps = target_pps
        policer_drop_rate = 0.0
        if self.policer_pps is not None and target_pps > self.policer_pps:
            eff_pps = self.policer_pps
            policer_drop_rate = (target_pps - self.policer_pps) / target_pps

        budget_cyc = self.core2_freq_hz / eff_pps
        total_cyc = np.empty(n, dtype=np.float64)

        for i, ev in enumerate(events):
            # Map flow_id to entry_idx in 0..4095
            idx = ev.flow_id & 0xFFF if ev.flow_id >= 0 else (ev.src_port ^ ev.dst_port) & 0xFFF
            hit = self.cache.lookup(idx, ev.ts_us)
            l_val = float(l_samples[i])
            entry_stall = 2.0 if hit else l_val
            total_cyc[i] = self.r_cycles + self.hdr_ddr_fetches * l_val + entry_stall

        mean_cyc = float(np.mean(total_cyc))
        p99_cyc = float(np.percentile(total_cyc, 99))
        cpu_util = mean_cyc / budget_cyc
        # Steady-state queue drop estimate when mean utilization > 100%
        overload_drop = max(0.0, 1.0 - 1.0 / cpu_util) if cpu_util > 1.0 else 0.0
        total_drop = 1.0 - (1.0 - policer_drop_rate) * (1.0 - overload_drop)

        hit_rate = self.cache.hits / max(1, (self.cache.hits + self.cache.misses))
        return {
            "target_pps": float(target_pps),
            "eff_pps": float(eff_pps),
            "ddr_l_mean": float(ddr_l_mean),
            "ddr_l_p99": float(np.percentile(l_samples, 99)),
            "budget_cyc": float(budget_cyc),
            "mean_cyc": mean_cyc,
            "p99_cyc": p99_cyc,
            "cpu_util_pct": cpu_util * 100.0,
            "hit_rate_pct": hit_rate * 100.0,
            "overload_drop_pct": overload_drop * 100.0,
            "total_drop_pct": total_drop * 100.0,
            "promotions": float(self.cache.promotions),
        }
