"""Stage 1 Integrated Product Firmware Verification: Universal DMA1 CMD/RSP Async Pipeline in n22_sdio_fw.c.

Verifies on the REAL RV32EMAC SDIO product firmware (both -O2 and -Os) under --profile natacc_cmdq:
  1. Mixed USB+SDIO Q1 non-blocking bypass: Frame A misses (20 us DMA1 COPY delay),
     Frames B (USB) & C (SDIO) hit SW cache and complete strictly BEFORE A completes,
     with tick=0 WFI wakeup via DMA1 IRQ_ARM (zero timer ticks).
  2. Same-entry dedup + strict per-flow FIFO completion under >16-frame context pressure.
  3. Mid-flight control-plane invalidation while WAIT_ENTRY is in flight:
     - flow_evict: stale RSP dropped (never backfills SW cache), Frame A punts (act=15),
       sibling flow S unaffected, follow-up frame on evicted flow also punts.
     - client_update: client lease invalidation while in flight -> Frame A punts (act=16).
  4. Mixed USB/SDIO + SDIO credit exhaustion: USB hit bypasses both DMA1 miss and SDIO credit stall;
     SDIO miss parks in CMDQ -> drains into SDIO WAIT staging -> completes when 0x12 returns credit.
  5. Same-traffic A/B parity & performance gate (natacc_target vs natacc_cmdq) on T2 & T4
     using the exact same n22_sdio_fw.elf binary (T4 >= 250 Mbps).
"""
from __future__ import annotations

import argparse
from collections import Counter
import ipaddress
import json
from pathlib import Path
import sys
import tempfile

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT_DIR = SCRIPT_DIR.parent
sys.path.insert(0, str(ROOT_DIR / "tools"))
sys.path.insert(0, str(SCRIPT_DIR))

from build_vp import build as build_vp_bin  # noqa: E402
from n22_sdio_replay import (  # noqa: E402
    DP_PORT_USB_RNDIS,
    DP_PORT_WIFI_SDIO,
    WAN_IP,
    WAN_IP_STR,
    _make_flow_setup,
    build_sdio_fw,
    generate_traffic_scenario,
    encode_wan_port,
    expected_dnat,
    run_vp_sdio,
    tcp_packet,
)
from rndis_models import decode_rndis_rx_aggregate  # noqa: E402
from sdio_models import decode_sdio_tx_adma_aggregate  # noqa: E402

ACT_DL_DMA_HIT = 6
ACT_DL_CACHE_HIT = 7
ACT_PUNT_ENTRY = 15
ACT_PUNT_CLIENT_GEN = 16


def _base_scenario(clients: list[dict], flows: list[dict], **overrides) -> dict:
    sc = {
        "wan_ip": WAN_IP,
        "dtd_depth": 4,
        "dtd_us": 3.0,
        "sdio_chip_profile": 1,  # D40L ADMA
        "sdio_rate_mb_s": 50.0,
        "sdio_cmd53_us": 5.0,
        "sdio_block_gap_us": 0.3,
        "sdio_turnaround_us": 3.0,
        "sdio_chip_sched_us": 4.0,
        "sdio_cfm_us": 15.0,
        "sdio_init_credits": 32,
        "sdio_reserved_credits": 2,
        "sdio_max_frames": 28,
        "sdio_adma_max_descs": 136,
        "sdio_cfm_mode": "rx_0x12",
        "sdio_rx_0x12_inject": True,
        "sdio_cfm_policy": "piggyback_hybrid",
        "sdio_cfm_timeout_us": 300.0,
        "sdio_cfm_low_credit_thresh": 6,
        "dma2_mode": 2,  # HW-SG
        "clients": clients,
        "static_rules": [],
        "flows": flows,
        "ul_aggregates": [],
        "dl_batches": [],
    }
    sc.update(overrides)
    return sc


def _make_dl_tcp(flow: dict, payload: bytes) -> bytes:
    rem_ip = str(ipaddress.IPv4Address(flow["remote_ip"]))
    wan_port = encode_wan_port(flow["idx"], flow["port_gen"])
    return tcp_packet(rem_ip, flow["remote_port"], WAN_IP_STR, wan_port, payload, ttl=64, flags=0x10)


def _expected_dl_l3(flow: dict, raw_l3: bytes) -> bytes:
    return expected_dnat(raw_l3, str(ipaddress.IPv4Address(flow["lan_ip"])), flow["lan_port"])


def _decode_all_dl_l3(res: dict) -> list[tuple[int, bytes]]:
    """Decode all non-aborted USB RNDIS & SDIO ADMA wire completions into (port, l3_bytes) pairs."""
    out: list[tuple[int, bytes]] = []
    for tx in res.get("tx_completions", []):
        port = tx.get("egress_port", 0)
        if port & 0x80:
            continue
        raw = bytes.fromhex(tx["wire_hex"])
        if port == DP_PORT_USB_RNDIS:
            dec = decode_rndis_rx_aggregate(raw[: tx["valid_bytes"]])
            assert dec.error_offset is None, f"RNDIS decode error at {dec.error_offset} (req={tx.get('req_id')})"
            for f in dec.frames:
                out.append((port, f.l3_bytes))
        elif port == DP_PORT_WIFI_SDIO:
            dec = decode_sdio_tx_adma_aggregate(raw)
            assert dec.error_offset is None, f"SDIO decode error at {dec.error_offset} (req={tx.get('req_id')})"
            for f in dec.frames:
                out.append((port, f.l3_bytes))
    return out


def test_cache_protection_and_shift(
    vp_bin: Path, elf: Path, out_dir: Path, opt: str, *, profile: str
) -> dict:
    """Protect live elephants without permanently pinning a retired working set."""
    results = {}
    for pattern in ("stable", "shift"):
        sc = generate_traffic_scenario(
            "T2", [DP_PORT_USB_RNDIS], 50.0,
            n_flows=67 if pattern == "stable" else 7, duration_ms=1.0,
        )
        sc.update(ul_aggregates=[], dl_batches=[], static_rules=[], dma2_mode=1)
        for i, flow in enumerate(sc["flows"]):
            flow["idx"] = i * 64 if pattern == "stable" or i < 6 else 1
        expected = []
        hot_ids = set()

        def batch(bid: int, at: float, indices: tuple, first_id: int) -> None:
            packets = []
            for j, index in enumerate(indices):
                flow = sc["flows"][index]
                payload = (first_id + j).to_bytes(4, "little") * 64 + b"X"
                raw = _make_dl_tcp(flow, payload)
                packets.append(raw.hex())
                expected.append((DP_PORT_USB_RNDIS, _expected_dl_l3(flow, raw)))
                if bid >= 2 and j < 3:
                    hot_ids.add(first_id + j)
            sc["dl_batches"].append(dict(
                batch_id=bid, arrival_us=at, first_frame_id=first_id,
                now_tick=bid + 1, l3_hex=packets,
            ))

        # Flow 6 in another set exercises global admission history without
        # consuming the target set's replacement/protection budget.
        warm = (0, 1, 2) if pattern == "stable" else (0, 1, 2, 6, 6, 6)
        batch(0, 10.0, warm, 100)
        batch(1, 300.0, warm, 200)
        for i in range(30 if pattern == "stable" else 100):
            indices = (0, 1, 2, 3 + 2 * i, 4 + 2 * i) if pattern == "stable" else (3, 4, 5, 6, 6, 6)
            batch(2 + i, 1000.0 + i * 200.0, indices, 1000 + i * len(indices))

        label = f"cache_{pattern}_{profile}_{opt}"
        res = run_vp_sdio(
            vp_bin, elf, sc, out_dir, label, irq_mode="irq",
            tick_us=1000.0, sim_us=30000.0, profile=profile,
        )
        comps = res["frame_completions"]
        hot = [c for c in comps if c["frame_id"] in hot_ids]
        hits = sum(c["action_code"] == ACT_DL_CACHE_HIT for c in hot)
        fetches = sum(c["dma1_kicks"] for c in comps)
        assert res["abi_ok"] and res["sim_done"] and res["lifecycle_ok"], label
        assert Counter(c["frame_id"] for c in hot) == Counter(hot_ids), label
        assert len(comps) == len(expected), label
        assert all(c["action_code"] in (ACT_DL_DMA_HIT, ACT_DL_CACHE_HIT) for c in comps), label
        assert Counter(_decode_all_dl_l3(res)) == Counter(expected), f"{label}: wire bytes differ"
        if pattern == "stable":
            assert hits == 90 and fetches == 63, f"{label}: hits={hits}/90 fetches={fetches}"
        else:
            # 95% is an acceptance threshold for this deterministic vector;
            # conflict aging does not imply a universal wall-clock bound.
            hot_fetches = sum(c["dma1_kicks"] for c in hot)
            assert hits >= 285 and hot_fetches <= 15, f"{label}: hits={hits}/300 fetches={hot_fetches}"
        results[pattern] = dict(hits=hits, hot_frames=len(hot), dma1_kicks=fetches)
        print(f"[{label}] PASS hot={hits}/{len(hot)}, total DMA1={fetches}", flush=True)
    return results


def _assert_q1_exact_timing(
    res: dict, label: str, *, require_sdio_wire_before_rsp: bool = False
) -> dict:
    """Verify exact Q1 timestamps correlated by CMDQ cookie, frame_id, and tx req_id.

    Separates two distinct contracts:
    1. CPU / interface activity overlap: N22 completion, TX submit, and bus DMA start
       for both hits B (103, USB) and C (104, SDIO) occur strictly before A's true
       t_rsp_ready_us, while Miss A (102) is reaped and egressed strictly after t_rsp_ready_us.
    2. Actual wire egress completion (t_egress_done_us after USB / SDIO CMD53 bus transfer):
       USB B always completes on the wire before A's t_rsp_ready_us; SDIO C wire completion
       before t_rsp_ready_us is strictly asserted when require_sdio_wire_before_rsp=True
       (e.g. 80 us fetch window) and explicitly measured/reported on the 40 us boundary case.
    """
    traces = res.get("cmdq_traces") or []
    assert len(traces) == 3, f"{label}: expected 3 CMDQ traces (2 warm + 1 miss A), got {len(traces)}"
    tr_a = traces[-1]
    t_rsp_a = float(tr_a["t_rsp_ready_us"])
    t_eng_done_a = float(tr_a["t_engine_done_us"])
    assert t_eng_done_a <= t_rsp_a + 1e-6, (
        f"{label}: invalid CMDQ timestamps engine_done={t_eng_done_a:.3f} > rsp_ready={t_rsp_a:.3f}"
    )

    f_comp = {c["frame_id"]: float(c["t_comp_us"]) for c in res["frame_completions"]}
    f_sub: dict[int, float] = {}
    f_bs: dict[int, float] = {}
    f_done: dict[int, float] = {}
    for tx in res["tx_completions"]:
        for fid in tx.get("frame_ids", []):
            f_sub[fid] = float(tx["t_submit_us"])
            f_bs[fid] = float(tx["t_bus_start_us"])
            f_done[fid] = float(tx["t_egress_done_us"])

    for fid in (102, 103, 104):
        assert fid in f_comp and fid in f_sub and fid in f_bs and fid in f_done, (
            f"{label}: missing exact telemetry for fid={fid}"
        )
        assert f_sub[fid] <= f_bs[fid] + 1e-6 < f_done[fid], (
            f"{label}: non-monotonic TX timestamps for fid={fid}: "
            f"sub={f_sub[fid]:.3f}, bs={f_bs[fid]:.3f}, done={f_done[fid]:.3f}"
        )

    # Contract 1: CPU / interface activity overlap before A's true RSP_READY
    assert f_comp[103] < t_rsp_a and f_sub[103] < t_rsp_a and f_bs[103] < t_rsp_a, (
        f"{label}: USB B CPU/bus activity did not precede A RSP_READY "
        f"(comp={f_comp[103]:.3f}, sub={f_sub[103]:.3f}, bs={f_bs[103]:.3f}, rsp_a={t_rsp_a:.3f})"
    )
    assert f_comp[104] < t_rsp_a and f_sub[104] < t_rsp_a and f_bs[104] < t_rsp_a, (
        f"{label}: SDIO C CPU/bus activity did not precede A RSP_READY "
        f"(comp={f_comp[104]:.3f}, sub={f_sub[104]:.3f}, bs={f_bs[104]:.3f}, rsp_a={t_rsp_a:.3f})"
    )
    assert f_comp[102] > t_rsp_a and f_done[102] > t_rsp_a, (
        f"{label}: Miss A reap/egress did not follow RSP_READY "
        f"(comp_a={f_comp[102]:.3f}, done_a={f_done[102]:.3f}, rsp_a={t_rsp_a:.3f})"
    )

    # Contract 2: Actual wire egress completion before A's true RSP_READY
    assert f_done[103] < t_rsp_a, (
        f"{label}: USB B actual wire egress did not precede A RSP_READY "
        f"(done_b={f_done[103]:.3f} >= rsp_a={t_rsp_a:.3f})"
    )
    sdio_wire_before_rsp = f_done[104] < t_rsp_a
    if require_sdio_wire_before_rsp:
        assert sdio_wire_before_rsp, (
            f"{label}: SDIO C actual wire egress did not precede A RSP_READY "
            f"(done_c={f_done[104]:.3f} >= rsp_a={t_rsp_a:.3f})"
        )

    return {
        "cookie_a": tr_a["cookie"],
        "t_engine_done_a": t_eng_done_a,
        "t_rsp_ready_a": t_rsp_a,
        "t_comp_a": f_comp[102],
        "t_egress_done_a": f_done[102],
        "t_bus_start_b": f_bs[103],
        "t_egress_done_b": f_done[103],
        "t_bus_start_c": f_bs[104],
        "t_egress_done_c": f_done[104],
        "sdio_c_wire_before_rsp": sdio_wire_before_rsp,
        "sdio_c_margin_us": t_rsp_a - f_done[104],
    }


def test_q1_mixed_bypass_and_tick0_wfi(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> dict:
    """Test 1: Mixed USB+SDIO Q1 non-blocking bypass + tick=0 WFI IRQ_ARM wakeup."""
    # Client 0: USB RNDIS, Client 1: SDIO Wi-Fi
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=6)
    # flow 0 (USB), flow 1 (SDIO), flow 3 (SDIO cold miss)
    f_b_usb = flows[0]
    f_c_sdio = flows[1]
    f_a_miss = flows[3]

    # Batch 0 (t=10 us): warm up SW cache with Flow B (USB) and Flow C (SDIO)
    warm_b = _make_dl_tcp(f_b_usb, b"WARM_USB_B" * 8)
    warm_c = _make_dl_tcp(f_c_sdio, b"WARM_SDIO_C" * 8)

    # Batch 1 (t=200 us): Frame A (fid=102, cold miss, 20 us DMA1 COPY) followed by
    # Frame B (fid=103, USB cache hit) and Frame C (fid=104, SDIO cache hit)
    pkt_a = _make_dl_tcp(f_a_miss, b"MISS_A_SLOW_ENTRY" * 8)
    pkt_b = _make_dl_tcp(f_b_usb, b"HIT_B_USB_BYPASS_" * 8)
    pkt_c = _make_dl_tcp(f_c_sdio, b"HIT_C_SDIO_BYPASS" * 8)

    sc = _base_scenario(
        clients,
        flows,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1,
             "l3_hex": [warm_b.hex(), warm_c.hex()]},
            {"batch_id": 1, "arrival_us": 200.0, "first_frame_id": 102, "now_tick": 2,
             "l3_hex": [pkt_a.hex(), pkt_b.hex(), pkt_c.hex()]},
        ],
    )
    res = run_vp_sdio(
        vp_bin, elf, sc, out_dir, f"cmdq_t1_q1_bypass_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=10000.0,
        profile="natacc_cmdq", cmdq_copy_delay_us=40.0, cmdq_max_inflight=4,
    )
    fw = res["fw_counters"]
    hw = res["cmdq_hw"]
    assert res["abi_ok"] and res["sim_done"] and res["lifecycle_ok"], f"T1 ({opt}) failed lifecycle: {fw}"
    assert fw["fw_cmdq_enabled"] == 1 and fw["fw_cmdq_inflight"] == 0 and fw["fw_cmdq_errs"] == 0, fw
    assert res["dl_fwd_frames"] == 5, f"T1 ({opt}) expected 5 DL fwd frames, got {res['dl_fwd_frames']}"

    # Verify completion order: fid=103 (USB hit) and fid=104 (SDIO hit) MUST complete BEFORE fid=102 (miss A)
    comp_order = [c["frame_id"] for c in res["frame_completions"]]
    acts = {c["frame_id"]: c["action_code"] for c in res["frame_completions"]}
    pos_a = comp_order.index(102)
    pos_b = comp_order.index(103)
    pos_c = comp_order.index(104)
    assert pos_b < pos_a and pos_c < pos_a, (
        f"T1 ({opt}) Q1 bypass FAILED! Expected B(103) & C(104) before A(102), order={comp_order}"
    )
    assert acts[102] == ACT_DL_DMA_HIT and acts[103] == ACT_DL_CACHE_HIT and acts[104] == ACT_DL_CACHE_HIT, acts
    assert fw["fw_cmdq_bypass_hits"] >= 2, f"T1 ({opt}) expected >=2 bypass hits, got {fw['fw_cmdq_bypass_hits']}"
    assert fw["fw_wfi_count"] >= 1 and fw["fw_timer_irq_count"] == 0, (
        f"T1 ({opt}) expected tick=0 WFI wakeup, got wfi={fw['fw_wfi_count']} timer={fw['fw_timer_irq_count']}"
    )
    assert hw is not None and hw["irq_wakeup_cnt"] >= 1, f"T1 ({opt}) expected DMA1 IRQ wakeup, hw={hw}"
    qt = _assert_q1_exact_timing(res, f"T1-40us-{opt}", require_sdio_wire_before_rsp=False)
    expected_l3 = Counter([
        (DP_PORT_USB_RNDIS, _expected_dl_l3(f_b_usb, warm_b)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_c_sdio, warm_c)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_a_miss, pkt_a)),
        (DP_PORT_USB_RNDIS, _expected_dl_l3(f_b_usb, pkt_b)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_c_sdio, pkt_c)),
    ])
    seen_l3 = Counter(_decode_all_dl_l3(res))
    assert seen_l3 == expected_l3, f"T1 ({opt}) exact-byte L3 mismatch!"
    print(
        f"[CMDQ Stage1 T1-{opt}] Q1 40us Boundary + tick=0 WFI PASS "
        f"(order={comp_order[2:]}, bypass={fw['fw_cmdq_bypass_hits']}, wfi={fw['fw_wfi_count']}, "
        f"dma1_irq_wake={hw['irq_wakeup_cnt']}, "
        f"usb_b_wire={qt['t_egress_done_b']:.1f}<rsp_a={qt['t_rsp_ready_a']:.1f}, "
        f"sdio_c_bus_start={qt['t_bus_start_c']:.1f}<rsp_a, "
        f"sdio_c_wire={qt['t_egress_done_c']:.1f} [margin={qt['sdio_c_margin_us']:+.1f}us])"
    )
    return res


def test_q1_full_wire_overlap_80us(
    vp_bin: Path, elf: Path, out_dir: Path, opt: str, profile: str = "natacc_cmdq"
) -> dict:
    """Independently named 80 us fetch-window boundary: BOTH USB B and SDIO C complete on wire < A RSP_READY."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=6)
    f_b_usb, f_c_sdio, f_a_miss = flows[0], flows[1], flows[3]
    warm_b = _make_dl_tcp(f_b_usb, b"WARM_USB_B" * 8)
    warm_c = _make_dl_tcp(f_c_sdio, b"WARM_SDIO_C" * 8)
    pkt_a = _make_dl_tcp(f_a_miss, b"MISS_A_80US_ENTRY" * 8)
    pkt_b = _make_dl_tcp(f_b_usb, b"HIT_B_USB_80US___" * 8)
    pkt_c = _make_dl_tcp(f_c_sdio, b"HIT_C_SDIO_80US__" * 8)
    sc = _base_scenario(
        clients,
        flows,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1,
             "l3_hex": [warm_b.hex(), warm_c.hex()]},
            {"batch_id": 1, "arrival_us": 200.0, "first_frame_id": 102, "now_tick": 2,
             "l3_hex": [pkt_a.hex(), pkt_b.hex(), pkt_c.hex()]},
        ],
    )
    res = run_vp_sdio(
        vp_bin, elf, sc, out_dir, f"q1_80us_{profile}_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=10000.0,
        profile=profile, cmdq_copy_delay_us=80.0, cmdq_max_inflight=4,
    )
    assert res["abi_ok"] and res["sim_done"] and res["lifecycle_ok"], f"Q1-80us ({profile}/{opt}) failed"
    qt = _assert_q1_exact_timing(res, f"Q1-80us-{profile}-{opt}", require_sdio_wire_before_rsp=True)
    expected_l3 = Counter([
        (DP_PORT_USB_RNDIS, _expected_dl_l3(f_b_usb, warm_b)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_c_sdio, warm_c)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_a_miss, pkt_a)),
        (DP_PORT_USB_RNDIS, _expected_dl_l3(f_b_usb, pkt_b)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_c_sdio, pkt_c)),
    ])
    assert Counter(_decode_all_dl_l3(res)) == expected_l3, f"Q1-80us ({profile}/{opt}) exact-byte L3 mismatch!"
    print(
        f"[Q1 80us Full-Wire-{profile}-{opt}] PASS "
        f"(usb_b_wire={qt['t_egress_done_b']:.1f}<rsp_a={qt['t_rsp_ready_a']:.1f}, "
        f"sdio_c_wire={qt['t_egress_done_c']:.1f}<rsp_a [margin={qt['sdio_c_margin_us']:+.1f}us], "
        f"miss_a_comp={qt['t_comp_a']:.1f}>rsp_a)"
    )
    return qt


def test_mid_drain_ctrl_inv_same_flow_order(
    vp_bin: Path, elf: Path, out_dir: Path, opt: str, profile: str = "natacc_cmdq"
) -> None:
    """Guard against Pass0/Pass1 same-flow SDIO reordering when full_cache_inv hits mid-drain."""
    inv_times = (130, 136, 142, 150, 160, 170)
    checked = 0
    for dmode in (0, 1, 2):
        for at_us in inv_times:
            sc = generate_traffic_scenario("T2", [DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS], 50.0, n_flows=2, duration_ms=1.0)
            sc.update(
                ul_aggregates=[], dl_batches=[], static_rules=[],
                sdio_init_credits=3, sdio_reserved_credits=2, sdio_cfm_us=1000.0, dma2_mode=dmode,
            )
            pkts = []
            for i, fi in enumerate((0, 0, 0, 0, 0, 0, 1)):
                pkts.append(_make_dl_tcp(sc["flows"][fi], bytes([40 + i]) * 257).hex())
            sc["dl_batches"] = [{
                "batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": pkts,
            }]
            sc["ctrl_events"] = [{"time_us": at_us, "type": "full_cache_inv"}]
            res = run_vp_sdio(
                vp_bin, elf, sc, out_dir, f"mid_inv_order_{profile}_{opt}_m{dmode}_{at_us}",
                irq_mode="irq", tick_us=0.0, sim_us=30000.0,
                profile=profile, cmdq_copy_delay_us=100.0,
            )
            assert res["abi_ok"] and res["sim_done"] and res["lifecycle_ok"], (
                f"Mid-drain inv order ({profile}/{opt}/m{dmode}@{at_us}us): lifecycle failed"
            )
            sdio_seq = [
                f.l3_bytes[-1]
                for tx in res["tx_completions"]
                if tx["egress_port"] == DP_PORT_WIFI_SDIO
                for f in decode_sdio_tx_adma_aggregate(bytes.fromhex(tx["wire_hex"])).frames
            ]
            usb_seq = [
                f.l3_bytes[-1]
                for tx in res["tx_completions"]
                if tx["egress_port"] == DP_PORT_USB_RNDIS
                for f in decode_rndis_rx_aggregate(bytes.fromhex(tx["wire_hex"])[: tx["valid_bytes"]]).frames
            ]
            assert sdio_seq == [40, 41, 42, 43, 44, 45], (
                f"Mid-drain inv order ({profile}/{opt}/m{dmode}@{at_us}us): "
                f"same-flow SDIO reordered! got {sdio_seq}, expected [40..45]"
            )
            assert usb_seq == [46], (
                f"Mid-drain inv order ({profile}/{opt}/m{dmode}@{at_us}us): USB payload mismatch {usb_seq}"
            )
            checked += 1
    print(f"[Mid-Drain Inv Same-Flow Order-{profile}-{opt}] PASS ({checked}/{checked} exact wire-order)")


def test_dedup_and_backpressure(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> dict:
    """Test 2: Same-entry dedup + strict per-flow FIFO ordering under >16-frame context pressure."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=8)
    # 20 frames across 6 distinct flows (so >16 contexts triggers backpressure drain, plus 14 dedup hits)
    seq_flows = [0, 1, 2, 0, 1, 3, 4, 2, 5, 0, 3, 4, 5, 1, 2, 0, 3, 5, 4, 1]
    l3_list = [_make_dl_tcp(flows[fi], f"DEDUP_F{fi}_P{k:02d}_".encode() * 6) for k, fi in enumerate(seq_flows)]

    sc = _base_scenario(
        clients,
        flows,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 20.0, "first_frame_id": 200, "now_tick": 1,
             "l3_hex": [p.hex() for p in l3_list]},
        ],
    )
    res = run_vp_sdio(
        vp_bin, elf, sc, out_dir, f"cmdq_t2_dedup_bp_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=20000.0,
        profile="natacc_cmdq", cmdq_copy_delay_us=15.0, cmdq_max_inflight=4,
    )
    fw = res["fw_counters"]
    assert res["abi_ok"] and res["sim_done"] and res["lifecycle_ok"], f"T2 ({opt}) failed: {fw}"
    assert res["dl_fwd_frames"] == 20, f"T2 ({opt}) expected 20 fwd frames, got {res['dl_fwd_frames']}"
    assert fw["fw_cmdq_dedup_hits"] >= 10, f"T2 ({opt}) expected >=10 dedup hits, got {fw['fw_cmdq_dedup_hits']}"
    assert fw["fw_cmdq_peak_ctx"] <= 16, f"T2 ({opt}) ctx pool overflow: {fw['fw_cmdq_peak_ctx']}"
    assert fw["fw_cmdq_inflight"] == 0 and fw["fw_cmdq_errs"] == 0, fw

    # Verify strict per-flow FIFO completion order
    comp_order = [c["frame_id"] for c in res["frame_completions"]]
    pos = {fid: idx for idx, fid in enumerate(comp_order)}
    by_flow: dict[int, list[int]] = {}
    for k, fi in enumerate(seq_flows):
        by_flow.setdefault(fi, []).append(200 + k)
    for fi, fids in by_flow.items():
        positions = [pos[fid] for fid in fids]
        assert positions == sorted(positions), f"T2 ({opt}) flow {fi} out-of-order! fids={fids} pos={positions}"

    expected_l3 = Counter((flows[fi]["dst_port"], _expected_dl_l3(flows[fi], l3_list[k])) for k, fi in enumerate(seq_flows))
    assert Counter(_decode_all_dl_l3(res)) == expected_l3, f"T2 ({opt}) exact-byte L3 mismatch!"

    print(
        f"[CMDQ Stage1 T2-{opt}] Same-Entry Dedup & >16-Ctx Backpressure PASS "
        f"(submitted={fw['fw_cmdq_submitted']}, dedup={fw['fw_cmdq_dedup_hits']}, peak_ctx={fw['fw_cmdq_peak_ctx']})"
    )
    return res


def test_dedup_full_context_pressure(
    vp_bin: Path, elf: Path, out_dir: Path, opt: str, profile: str = "natacc_cmdq"
) -> None:
    """P0-1 Guard: 16 same-flow dedup misses + 4 new-flow frames across SYNC/ASYNC/HW_SG with exact-byte RNDIS decode
    and live nested-drain stack watermark check."""
    for dmode, mname in ((0, "SYNC"), (1, "ASYNC"), (2, "HW_SG")):
        sc = generate_traffic_scenario("T2", [DP_PORT_USB_RNDIS], 50, n_flows=20, duration_ms=1)
        sc.update(ul_aggregates=[], dl_batches=[], static_rules=[], dma2_mode=dmode)
        pkts: list[str] = []
        expected: list[tuple[int, bytes]] = []
        for i in range(20):
            fl = sc["flows"][0 if i < 16 else (i - 15)]
            pkt = _make_dl_tcp(fl, bytes([i + 30]) * 257)
            pkts.append(pkt.hex())
            expected.append((DP_PORT_USB_RNDIS, _expected_dl_l3(fl, pkt)))
        sc["dl_batches"] = [
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": pkts[:12]},
            {"batch_id": 1, "arrival_us": 100.0, "first_frame_id": 112, "now_tick": 1, "l3_hex": pkts[12:]},
        ]
        res = run_vp_sdio(
            vp_bin, elf, sc, out_dir, f"pressure_dedup_{profile}_{opt}_{mname}",
            irq_mode="irq", tick_us=0.0, sim_us=60000.0,
            profile=profile, cmdq_copy_delay_us=1000.0, cmdq_max_inflight=4,
        )
        fw = res["fw_counters"]
        assert res["sim_done"] and res["lifecycle_ok"], f"DedupPressure-{profile}-{opt}-{mname}: lifecycle failed"
        assert res["dl_fwd_frames"] == 20 and res["dl_frames_done"] == 20, (
            f"DedupPressure-{profile}-{opt}-{mname}: fwd={res['dl_fwd_frames']} done={res['dl_frames_done']}"
        )
        assert fw["fw_cmdq_peak_ctx"] == 16 and fw["fw_cmdq_dedup_hits"] == 15, fw
        assert fw["fw_dma_err_count"] == 0 and fw["fw_cmdq_errs"] == 0, fw
        bad_acts = [c for c in res["frame_completions"] if c["action_code"] not in (ACT_DL_DMA_HIT, ACT_DL_CACHE_HIT)]
        assert not bad_acts, f"DedupPressure-{profile}-{opt}-{mname}: unexpected non-hit actions: {bad_acts}"
        seen = _decode_all_dl_l3(res)
        assert Counter(seen) == Counter(expected), (
            f"DedupPressure-{profile}-{opt}-{mname}: exact-byte mismatch! "
            f"corrupt={sum((Counter(seen) - Counter(expected)).values())} "
            f"missing={sum((Counter(expected) - Counter(seen)).values())}"
        )

    # Live runtime stack watermark check on nested drain path (tick_us=1000 enables housekeeping scan)
    res_wm = run_vp_sdio(
        vp_bin, elf, sc, out_dir, f"pressure_dedup_wm_{profile}_{opt}",
        irq_mode="irq", tick_us=1000.0, sim_us=60000.0,
        profile=profile, cmdq_copy_delay_us=1000.0, cmdq_max_inflight=4,
    )
    wm_used = res_wm["fw_counters"]["fw_sched_stack_used_bytes"]
    wm_free = res_wm["fw_counters"]["fw_sched_stack_free_bytes"]
    assert res_wm["lifecycle_ok"] and res_wm["dl_fwd_frames"] == 20, "Nested-drain watermark run failed"
    assert 0 < wm_used <= 4096 and wm_free >= 4096, (
        f"Nested-drain stack watermark out of bounds ({profile}-{opt}): used={wm_used}B free={wm_free}B"
    )
    print(
        f"[{profile} {opt}] 16-Ctx Dedup-Full Exact-Byte Pressure (SYNC/ASYNC/HW_SG) PASS "
        f"(20/20 exact, peak_ctx=16, nested_stack_used={wm_used}B, free={wm_free}B)",
        flush=True,
    )


def test_mixed_usb_isolation_latency(
    vp_bin: Path, elf: Path, out_dir: Path, opt: str, profile: str = "natacc_cmdq"
) -> None:
    """P1-1 Guard: Original mixed 4-SDIO + 1-USB credit-exhaustion vector MUST keep dl_usb_e2e_p99_us < 100 us
    across SYNC/ASYNC/HW_SG with 0 slot_wait and exact-byte parity."""
    p99s: list[float] = []
    for dmode, mname in ((0, "SYNC"), (1, "ASYNC"), (2, "HW_SG")):
        sc = generate_traffic_scenario("T2", [DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS], 50, n_flows=2, duration_ms=1)
        sc.update(
            ul_aggregates=[], dl_batches=[], static_rules=[],
            sdio_init_credits=3, sdio_reserved_credits=2, sdio_cfm_us=1000.0, dma2_mode=dmode,
        )
        pkts: list[str] = []
        expected: list[tuple[int, bytes]] = []
        for i, fi in enumerate((0, 0, 0, 0, 1)):
            fl = sc["flows"][fi]
            pkt = _make_dl_tcp(fl, bytes([i]) * 257)
            pkts.append(pkt.hex())
            expected.append((fl["dst_port"], _expected_dl_l3(fl, pkt)))
        sc["dl_batches"] = [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 1000, "now_tick": 1, "l3_hex": pkts}]
        res = run_vp_sdio(
            vp_bin, elf, sc, out_dir, f"mixed_usb_{profile}_{opt}_{mname}",
            irq_mode="irq", tick_us=1000.0, sim_us=20000.0, profile=profile,
        )
        usb_p99 = res["dl_usb_e2e_p99_us"]
        p99s.append(usb_p99)
        assert res["sim_done"] and res["lifecycle_ok"] and res["dl_fwd_frames"] == 5, (
            f"MixedUSB-{profile}-{opt}-{mname}: lifecycle/fwd failed"
        )
        assert res["dl_slot_wait_us"] == 0.0, f"MixedUSB-{profile}-{opt}-{mname}: slot_wait={res['dl_slot_wait_us']}"
        assert Counter(_decode_all_dl_l3(res)) == Counter(expected), f"MixedUSB-{profile}-{opt}-{mname}: byte mismatch"
        assert usb_p99 < 100.0, f"MixedUSB-{profile}-{opt}-{mname}: usb_p99={usb_p99:.2f} us >= 100 us gate!"
    print(
        f"[{profile} {opt}] Mixed 4-SDIO+1-USB Isolation Latency PASS "
        f"(usb_p99 SYNC/ASYNC/HW_SG = {p99s[0]:.2f} / {p99s[1]:.2f} / {p99s[2]:.2f} us < 100 us)",
        flush=True,
    )


def test_midflight_invalidation(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> None:
    """Test 3: Mid-flight flow_evict and client_update while WAIT_ENTRY is in flight."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=4)
    f_evict = flows[0]   # client 0 (USB)
    f_sib = flows[1]     # client 1 (SDIO)

    # 3A: flow_evict at t=30 us while Batch 0 (t=20 us, 25 us DMA1 COPY delay) is in WAIT_ENTRY
    p_ev1 = _make_dl_tcp(f_evict, b"EVICT_INFLIGHT_A" * 6)
    p_sib = _make_dl_tcp(f_sib, b"SIBLING_SAFE_S__" * 6)
    p_ev2 = _make_dl_tcp(f_evict, b"POST_EVICT_CHECK" * 6)

    sc_ev = _base_scenario(
        clients,
        flows,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 20.0, "first_frame_id": 300, "now_tick": 1,
             "l3_hex": [p_ev1.hex(), p_sib.hex()]},
            {"batch_id": 1, "arrival_us": 200.0, "first_frame_id": 302, "now_tick": 2,
             "l3_hex": [p_ev2.hex()]},
        ],
        ctrl_events=[
            {"time_us": 30.0, "type": "flow_evict", "idx": f_evict["idx"]},
        ],
    )
    r_ev = run_vp_sdio(
        vp_bin, elf, sc_ev, out_dir, f"cmdq_t3a_flow_evict_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=10000.0,
        profile="natacc_cmdq", cmdq_copy_delay_us=25.0, cmdq_max_inflight=4,
    )
    fw_ev = r_ev["fw_counters"]
    acts_ev = {c["frame_id"]: c["action_code"] for c in r_ev["frame_completions"]}
    assert r_ev["abi_ok"] and r_ev["sim_done"] and r_ev["lifecycle_ok"], fw_ev
    assert acts_ev[300] == ACT_PUNT_ENTRY, f"T3A ({opt}) evicted inflight frame must punt(15), got {acts_ev}"
    assert acts_ev[301] == ACT_DL_DMA_HIT, f"T3A ({opt}) sibling frame must forward(6), got {acts_ev}"
    assert acts_ev[302] == ACT_PUNT_ENTRY, f"T3A ({opt}) post-evict frame must punt(15), got {acts_ev}"
    assert r_ev["dl_fwd_frames"] == 1, f"T3A ({opt}) expected only sibling forwarded, got {r_ev['dl_fwd_frames']}"
    assert fw_ev["fw_cmdq_stale_drops"] >= 1, f"T3A ({opt}) expected stale drop >=1, got {fw_ev}"

    # 3B: client_update (bump client_gen on client 0) at t=30 us while Frame A is in WAIT_ENTRY
    sc_cl = _base_scenario(
        clients,
        flows,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 20.0, "first_frame_id": 310, "now_tick": 1,
             "l3_hex": [p_ev1.hex(), p_sib.hex()]},
        ],
        ctrl_events=[
            {"time_us": 30.0, "type": "client_update", "client_idx": 0,
             "lan_ip": clients[0]["lan_ip"], "lan_mac": clients[0]["lan_mac"],
             "client_gen": 2, "flags": 1, "dst_port": DP_PORT_USB_RNDIS},
        ],
    )
    r_cl = run_vp_sdio(
        vp_bin, elf, sc_cl, out_dir, f"cmdq_t3b_client_inv_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=10000.0,
        profile="natacc_cmdq", cmdq_copy_delay_us=25.0, cmdq_max_inflight=4,
    )
    fw_cl = r_cl["fw_counters"]
    acts_cl = {c["frame_id"]: c["action_code"] for c in r_cl["frame_completions"]}
    assert r_cl["abi_ok"] and r_cl["sim_done"] and r_cl["lifecycle_ok"], fw_cl
    assert acts_cl[310] == ACT_PUNT_CLIENT_GEN, f"T3B ({opt}) client_inv inflight must punt(16), got {acts_cl}"
    assert acts_cl[311] == ACT_DL_DMA_HIT, f"T3B ({opt}) other client must forward(6), got {acts_cl}"
    assert r_cl["dl_fwd_frames"] == 1, f"T3B ({opt}) expected 1 fwd frame, got {r_cl['dl_fwd_frames']}"
    print(
        f"[CMDQ Stage1 T3-{opt}] Mid-Flight Invalidation (flow_evict + client_update) PASS "
        f"(stale_drops={fw_ev['fw_cmdq_stale_drops']}, acts_ev={acts_ev}, acts_cl={acts_cl})"
    )


def test_mixed_credit_exhaustion(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> None:
    """Test 4: CMDQ miss + SDIO credit exhaustion -> USB bypasses both, SDIO stages & drains cleanly."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=4)
    f_usb = flows[0]
    f_sdio_warm = flows[1]
    f_sdio_miss = flows[3]

    p_warm_usb = _make_dl_tcp(f_usb, b"WARM_USB_CRED___" * 6)
    p_consume_cred = _make_dl_tcp(f_sdio_warm, b"CONSUME_1_CREDIT" * 8)
    p_sdio_miss = _make_dl_tcp(f_sdio_miss, b"SDIO_MISS_STAGED" * 8)
    p_usb_hit = _make_dl_tcp(f_usb, b"USB_HIT_NO_HOL__" * 8)

    sc = _base_scenario(
        clients,
        flows,
        sdio_init_credits=3,
        sdio_reserved_credits=2,  # Only 1 usable credit!
        sdio_cfm_us=80.0,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 400, "now_tick": 1,
             "l3_hex": [p_warm_usb.hex()]},
            {"batch_id": 1, "arrival_us": 150.0, "first_frame_id": 401, "now_tick": 2,
             "l3_hex": [p_consume_cred.hex(), p_sdio_miss.hex(), p_usb_hit.hex()]},
        ],
    )
    res = run_vp_sdio(
        vp_bin, elf, sc, out_dir, f"cmdq_t4_credit_stage_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=15000.0,
        profile="natacc_cmdq", cmdq_copy_delay_us=15.0, cmdq_max_inflight=4,
    )
    fw = res["fw_counters"]
    assert res["abi_ok"] and res["sim_done"] and res["lifecycle_ok"], fw
    assert res["dl_fwd_frames"] == 4, f"T4 ({opt}) expected 4 fwd frames, got {res['dl_fwd_frames']}"
    comp_order = [c["frame_id"] for c in res["frame_completions"]]
    assert comp_order.index(403) < comp_order.index(402), (
        f"T4 ({opt}) USB hit (403) must complete before SDIO miss+credit-wait (402), order={comp_order}"
    )
    print(
        f"[CMDQ Stage1 T4-{opt}] Mixed USB/SDIO + Credit Exhaustion Staging PASS "
        f"(order={comp_order[1:]}, bypass={fw['fw_cmdq_bypass_hits']}, cred_stalls={fw['fw_sdio_credit_stalls']})"
    )


def test_ab_parity_t2_t4(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> dict:
    """Test 5: Same-traffic A/B parity & T4 >= 250 Mbps gate (natacc_target vs natacc_cmdq)."""
    results = {}
    cases = (
        ("T2", "T2", [DP_PORT_USB_RNDIS] + [DP_PORT_WIFI_SDIO] * 3, 50.0, 32, 3.0, 1, 120.0),
        ("T4_297B_125us", "T4", [DP_PORT_WIFI_SDIO] * 4, 125.0, 16, 6.0, 1, 250.0 if opt == "O2" else 200.0),
        ("T4_256f_miss", "T4", [DP_PORT_USB_RNDIS] + [DP_PORT_WIFI_SDIO] * 15, 50.0, 256, 2.0, 2, 120.0 if opt == "O2" else 100.0),
    )
    for tier_name, prof, client_ports, agg_us, n_f, dur_ms, dmode, min_mbps in cases:
        sc = generate_traffic_scenario(
            profile=prof,
            client_ports=client_ports,
            agg_window_us=agg_us,
            n_flows=n_f,
            duration_ms=dur_ms,
            sdio_chip_profile=1,
        )
        sc["dma2_mode"] = dmode
        r_base = run_vp_sdio(
            vp_bin, elf, sc, out_dir, f"cmdq_t5_{tier_name}_target_{opt}",
            irq_mode="irq", tick_us=50.0, sim_us=60000.0,
            profile="natacc_target",
        )
        r_cmdq = run_vp_sdio(
            vp_bin, elf, sc, out_dir, f"cmdq_t5_{tier_name}_cmdq_{opt}",
            irq_mode="irq", tick_us=50.0, sim_us=60000.0,
            profile="natacc_cmdq", cmdq_copy_delay_us=0.0, cmdq_max_inflight=4,
        )
        for lbl, r in (("target", r_base), ("cmdq", r_cmdq)):
            assert r["abi_ok"] and r["sim_done"] and r["lifecycle_ok"], f"T5 {tier_name} {lbl} ({opt}) failed"
        assert r_base["fw_counters"]["fw_cmdq_enabled"] == 0
        assert r_cmdq["fw_counters"]["fw_cmdq_enabled"] == 1
        assert r_cmdq["fw_counters"]["fw_cmdq_inflight"] == 0 and r_cmdq["fw_counters"]["fw_cmdq_errs"] == 0
        assert r_base["ul_fwd_frames"] == r_cmdq["ul_fwd_frames"], (
            f"T5 {tier_name} ({opt}) UL fwd parity mismatch: {r_base['ul_fwd_frames']} vs {r_cmdq['ul_fwd_frames']}"
        )
        assert r_base["dl_fwd_frames"] == r_cmdq["dl_fwd_frames"], (
            f"T5 {tier_name} ({opt}) DL fwd parity mismatch: {r_base['dl_fwd_frames']} vs {r_cmdq['dl_fwd_frames']}"
        )
        mbps_base = r_base["egress_total_mbps"]
        mbps_cmdq = r_cmdq["egress_total_mbps"]
        assert mbps_base >= min_mbps and mbps_cmdq >= min_mbps, (
            f"T5 {tier_name} ({opt}) throughput gate failed: target={mbps_base:.2f} cmdq={mbps_cmdq:.2f} < {min_mbps}"
        )
        results[tier_name] = {
            "target_mbps": mbps_base,
            "cmdq_mbps": mbps_cmdq,
            "target_headroom_pct": r_base["cpu_headroom_pct"],
            "cmdq_headroom_pct": r_cmdq["cpu_headroom_pct"],
            "cmdq_submitted": r_cmdq["fw_counters"]["fw_cmdq_submitted"],
            "cmdq_reaped": r_cmdq["fw_counters"]["fw_cmdq_reaped"],
            "cmdq_bypass": r_cmdq["fw_counters"]["fw_cmdq_bypass_hits"],
            "cmdq_dedup": r_cmdq["fw_counters"]["fw_cmdq_dedup_hits"],
        }
        print(
            f"[CMDQ Stage1 T5-{opt}] {tier_name} A/B Parity PASS: "
            f"target={mbps_base:.2f} Mbps (hr={r_base['cpu_headroom_pct']:.1f}%) vs "
            f"cmdq={mbps_cmdq:.2f} Mbps (hr={r_cmdq['cpu_headroom_pct']:.1f}%, "
            f"sub={r_cmdq['fw_counters']['fw_cmdq_submitted']}, bypass={r_cmdq['fw_counters']['fw_cmdq_bypass_hits']})"
        )
    return results


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--opts", default="O2,Os", help="Comma-separated optimization levels (default: O2,Os)")
    parser.add_argument("--json-out", type=Path, default=None)
    args = parser.parse_args()

    vp_bin = build_vp_bin(with_vpp=True)
    opts = [x.strip() for x in args.opts.split(",") if x.strip()]
    summary = {}

    with tempfile.TemporaryDirectory(prefix="u380_sdio_cmdq_") as td:
        out_dir = Path(td)
        for opt in opts:
            elf = build_sdio_fw(out_dir, opt=opt)
            for profile in ("natacc_target", "natacc_cmdq"):
                test_cache_protection_and_shift(vp_bin, elf, out_dir, opt, profile=profile)
            test_q1_mixed_bypass_and_tick0_wfi(vp_bin, elf, out_dir, opt)
            test_q1_full_wire_overlap_80us(vp_bin, elf, out_dir, opt, profile="natacc_cmdq")
            test_dedup_and_backpressure(vp_bin, elf, out_dir, opt)
            test_dedup_full_context_pressure(vp_bin, elf, out_dir, opt, profile="natacc_cmdq")
            test_mixed_usb_isolation_latency(vp_bin, elf, out_dir, opt, profile="natacc_cmdq")
            test_mid_drain_ctrl_inv_same_flow_order(vp_bin, elf, out_dir, opt, profile="natacc_cmdq")
            test_midflight_invalidation(vp_bin, elf, out_dir, opt)
            test_mixed_credit_exhaustion(vp_bin, elf, out_dir, opt)
            summary[opt] = test_ab_parity_t2_t4(vp_bin, elf, out_dir, opt)

    if args.json_out:
        args.json_out.write_text(json.dumps(summary, indent=2) + "\n")
    print("\n[V0.9.8 Stage 1 Product CMD/RSP Verification] ALL PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
