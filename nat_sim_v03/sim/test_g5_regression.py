"""
Gate G5 Fail-Then-Pass Regression Suite (F1-F5).

Proves that silent correctness bugs (R2-01, R2-04, R2-03, R2-09, R2-08/R2-05):
  - REPRODUCIBLY FAIL on V0.2
  - CLEANLY PASS on V0.3
"""

from __future__ import annotations

import sys
from nat_model import NatOffloadSubsystem


def test_f1_r2_01_port_reuse_misdelivery(mode: str) -> tuple[bool, str]:
    """
    F1 (R2-01 [BLOCKER]):
    Client A uses slot idx=42 -> gets wan_port P1 -> flow closes.
    Client B reuses slot idx=42 -> gets wan_port P2.
    Residual remote packet sent to P1 (destined for Client A, e.g. wildcard/UDP or same server)
    must NOT be misdelivered to Client B.
    """
    sub = NatOffloadSubsystem(mode=mode, cache_kb=16)
    p1 = sub.create_flow(
        entry_idx=42, client_idx=1, lan_port=50001,
        remote_ip=0, remote_port=0, now_ms=1000, proto=17,
    )
    sub.delete_flow(42)

    p2 = sub.create_flow(
        entry_idx=42, client_idx=2, lan_port=50002,
        remote_ip=0, remote_port=0, now_ms=2000, proto=17,
    )
    action, dst_client = sub.forward_dl_packet(
        wan_port=p1, proto=17, remote_ip=0x08080808, remote_port=53,
        pkt_len=128, ttl=64, now_us=2_500_000,
    )
    passed = (p1 != p2) and (action == "MISS") and (dst_client is None)
    detail = f"P1={p1}, P2={p2}, residual_pkt_action={action}, dst_client={dst_client}"
    return passed, detail


def test_f2_r2_04_stale_flt_premature_delete(mode: str) -> tuple[bool, str]:
    """
    F2 (R2-04 [MAJOR]):
    Flow 1 uses idx=100 at t=1s (FLT[100]=100). Flow 1 deleted at t=2s.
    At t=40s (>30s later), brand-new Flow 2 allocates idx=100.
    Before Flow 2 receives its first packet, Core0 runs 30s aging scan at t=41s.
    Flow 2 MUST survive (must NOT be prematurely deleted by stale FLT[100]).
    """
    sub = NatOffloadSubsystem(mode=mode, cache_kb=16)
    p1 = sub.create_flow(
        entry_idx=100, client_idx=1, lan_port=41000,
        remote_ip=0x01010101, remote_port=443, now_ms=1_000,
    )
    # One packet touches FLT[100] at t=1s
    sub.forward_dl_packet(
        wan_port=p1, proto=6, remote_ip=0x01010101, remote_port=443,
        pkt_len=100, ttl=64, now_us=1_000_000,
    )
    sub.delete_flow(100)

    # 39 seconds later, new flow reuses idx=100
    sub.create_flow(
        entry_idx=100, client_idx=3, lan_port=42000,
        remote_ip=0x02020202, remote_port=443, now_ms=40_000,
    )
    deleted = sub.aging_scan(now_ms=41_000, flt_stale_threshold_ms=30_000)
    survived = (100 not in deleted) and sub.hot_table[100].valid
    detail = f"FLT[100]={sub.flt[100]}, deleted_at_41s={deleted}, new_flow_valid={sub.hot_table[100].valid}"
    return survived, detail


def test_f3_r2_03_static_rule_custom_port(mode: str) -> tuple[bool, str]:
    """
    F3 (R2-03 [MAJOR]):
    User configures static port forwarding external port 8080 -> Client 5:80.
    Multiple arbitrary remote peers connect to WAN:8080, AND dynamic pool must have all 4096 slots.
    """
    sub = NatOffloadSubsystem(mode=mode, cache_kb=16)
    sub.add_static_rule(slot=0, wan_port=8080, proto=6, client_idx=5, lan_port=80)

    act1, c1 = sub.forward_dl_packet(8080, 6, 0x11223344, 51000, 120, 64, 100_000)
    act2, c2 = sub.forward_dl_packet(8080, 6, 0x55667788, 52000, 120, 64, 200_000)
    dyn_slots = len(sub.dynamic_pool_range())
    passed = (act1 == "FORWARD" and c1 == 5 and act2 == "FORWARD" and c2 == 5 and dyn_slots == 4096)
    detail = f"peer1=({act1},{c1}), peer2=({act2},{c2}), dyn_slots={dyn_slots}"
    return passed, detail


def test_f4_r2_09_sparse_periodic_promotion(mode: str) -> tuple[bool, str]:
    """
    F4 (R2-09 [MEDIUM]):
    A sparse periodic keepalive flow sends 1 packet every 200 ms (> 100 ms PROMOTE_WIN).
    After 5 packets, V0.3's 2-bit hit counter + 2000 ms sparse window MUST promote it into Cache.
    """
    sub = NatOffloadSubsystem(mode=mode, cache_kb=16)
    hits = 0
    for k in range(5):
        if sub.cache.lookup(entry_idx=200, now_us=k * 200_000):
            hits += 1
    passed = (sub.cache.promotions >= 1) and (hits >= 2)
    detail = f"promotions={sub.cache.promotions}, cache_hits={hits}/5"
    return passed, detail


def test_f5_r2_08_and_r2_05_ttl_punt_and_dma_stats(mode: str) -> tuple[bool, str]:
    """
    F5 (R2-08 [MEDIUM] + R2-05 [MAJOR]):
    1) TTL <= 1 packet must PUNT to Core0 (not silent DROP) so traceroute works.
    2) Normal packet must increment DMA per-client stats with zero Core2 hot-table writes.
    """
    sub = NatOffloadSubsystem(mode=mode, cache_kb=16)
    p = sub.create_flow(
        entry_idx=300, client_idx=7, lan_port=33000,
        remote_ip=0x03030303, remote_port=443, now_ms=1000,
    )
    act_ttl, _ = sub.forward_dl_packet(p, 6, 0x03030303, 443, 64, ttl=1, now_us=1_100_000)
    act_ok, c_ok = sub.forward_dl_packet(p, 6, 0x03030303, 443, 1500, ttl=64, now_us=1_200_000)

    stats = sub.dma_stats[7]
    passed = (
        act_ttl == "PUNT_TTL"
        and act_ok == "FORWARD"
        and c_ok == 7
        and stats.rx_pkts == 1
        and stats.rx_bytes == 1500
        and sub.hot_table_core2_writes == 0
    )
    detail = f"ttl_act={act_ttl}, dma_rx=({stats.rx_pkts}pkts,{stats.rx_bytes}B), hot_writes={sub.hot_table_core2_writes}"
    return passed, detail


def main() -> int:
    tests = [
        ("F1_R2-01_PortReuse", test_f1_r2_01_port_reuse_misdelivery),
        ("F2_R2-04_StaleFLT", test_f2_r2_04_stale_flt_premature_delete),
        ("F3_R2-03_StaticRule", test_f3_r2_03_static_rule_custom_port),
        ("F4_R2-09_SparsePromo", test_f4_r2_09_sparse_periodic_promotion),
        ("F5_R2-08_R2-05_TTL_DMA", test_f5_r2_08_and_r2_05_ttl_punt_and_dma_stats),
    ]

    print("=" * 88)
    print(f"{'Case':<24} | {'V0.2 Baseline':<14} | {'V0.3 Fixed':<12} | V0.3 Details")
    print("-" * 88)
    all_v03_pass = True
    for name, fn in tests:
        p_v02, _ = fn("v02")
        p_v03, det_v03 = fn("v03")
        all_v03_pass = all_v03_pass and p_v03
        s_v02 = "PASS" if p_v02 else "FAIL (repro)"
        s_v03 = "PASS" if p_v03 else "FAIL"
        print(f"{name:<24} | {s_v02:<14} | {s_v03:<12} | {det_v03}")
    print("=" * 88)
    return 0 if all_v03_pass else 1


if __name__ == "__main__":
    sys.exit(main())
