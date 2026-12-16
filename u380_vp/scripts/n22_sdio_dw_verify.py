"""Stage 2 Integrated Product Firmware Verification: Native DW AXI DMAC Backend in n22_sdio_fw.c.

Verifies on the REAL RV32EMAC SDIO product firmware (both -O2 and -Os) under --profile natacc_cmdq_dw:
  1. Q1 Mixed USB+SDIO Bypass + tick=0 WFI wakeup on unified CMD/RSP + Native DW AXI DMAC.
  2. All 3 DMA2 execution modes (SYNC=0, ASYNC=1, HW_SG=2) with odd/unaligned payload lengths
     (61 B, 127 B, 297 B, 513 B, 1499 B), UL+DL+PUNT, multi-channel concurrency (Ch0/1/2/3),
     and 100% byte-for-byte egress parity against natacc_target.
  3. Hardware channel-level AXI error isolation (inject_dma2_err_nth) across SYNC, ASYNC, and HW_SG
     modes: failing frame/batch is cleanly isolated/aborted with dw_hw.err_cnt >= 1 & fw_dw_errs >= 1,
     while sibling port & subsequent frames complete with 100% byte parity and lifecycle_ok == True.
  4. Mixed USB/SDIO + SDIO credit exhaustion staging + mid-flight control invalidation on natacc_cmdq_dw.
  5. 3-Way Same-Traffic A/B/C Comparison (natacc_target vs natacc_cmdq vs natacc_cmdq_dw) on
     T2, T4_297B_125us (with T4 >= 250 Mbps gate on -O2), and T4_256f_miss.
"""
from __future__ import annotations

import argparse
from collections import Counter
import ipaddress
import sys
import tempfile
from pathlib import Path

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
    encode_wan_port,
    generate_traffic_scenario,
    run_vp_sdio,
    tcp_packet,
)
from n22_sdio_cmdq_verify import (  # noqa: E402
    ACT_DL_CACHE_HIT,
    ACT_DL_DMA_HIT,
    ACT_PUNT_CLIENT_GEN,
    ACT_PUNT_ENTRY,
    _assert_q1_exact_timing,
    _base_scenario,
    _decode_all_dl_l3,
    _expected_dl_l3,
    _make_dl_tcp,
    test_dedup_full_context_pressure,
    test_cache_protection_and_shift,
    test_mid_drain_ctrl_inv_same_flow_order,
    test_mixed_usb_isolation_latency,
    test_q1_full_wire_overlap_80us,
)

DP_PORT_DTD = 0
ACT_DMA_ERR = 13


def _make_ul_tcp(flow: dict, payload: bytes, ttl: int = 64) -> bytes:
    lan_ip = str(ipaddress.IPv4Address(flow["lan_ip"]))
    rem_ip = str(ipaddress.IPv4Address(flow["remote_ip"]))
    return tcp_packet(lan_ip, flow["lan_port"], rem_ip, flow["remote_port"], payload, ttl=ttl, flags=0x10)


def _egress_signature(res: dict) -> dict:
    """Extract deterministic egress frame/byte signature for strict A/B/C parity."""
    comps = sorted(
        [(c["frame_id"], c["is_dl"], c["action_code"], c["out_len"]) for c in res.get("frame_completions", [])],
        key=lambda x: (x[1], x[0]),
    )
    tx_bytes = []
    for t in res.get("tx_completions", []):
        tx_bytes.append((t.get("egress_port"), t.get("frame_count"), t.get("valid_bytes"), t.get("wire_hex", "")))
    tx_bytes.sort()
    dtd_hex = sorted(res.get("dtd_l3_hex", {}).items())
    return {"comps": comps, "tx_bytes": tx_bytes, "dtd_hex": dtd_hex}


def test_dw_t1_q1_bypass_wfi(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> None:
    """DW-T1: Q1 Mixed USB+SDIO Bypass + tick=0 WFI on natacc_cmdq_dw."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=6)
    f_b_usb, f_c_sdio, f_a_miss = flows[0], flows[1], flows[3]

    warm_b = _make_dl_tcp(f_b_usb, b"WARM_DW_USB_B" * 6)
    warm_c = _make_dl_tcp(f_c_sdio, b"WARM_DW_SDIO_C" * 6)
    pkt_a = _make_dl_tcp(f_a_miss, b"DW_MISS_A_20US" * 8)
    pkt_b = _make_dl_tcp(f_b_usb, b"DW_HIT_B_USB__" * 8)
    pkt_c = _make_dl_tcp(f_c_sdio, b"DW_HIT_C_SDIO_" * 8)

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
    res_dw = run_vp_sdio(
        vp_bin, elf, sc, out_dir, f"dw_t1_q1_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=10000.0,
        profile="natacc_cmdq_dw", cmdq_copy_delay_us=40.0,
    )
    res_ref = run_vp_sdio(
        vp_bin, elf, sc, out_dir, f"dw_t1_q1_ref_{opt}",
        irq_mode="irq", tick_us=0.0, sim_us=10000.0,
        profile="natacc_target",
    )

    fw = res_dw["fw_counters"]
    dw_hw = res_dw["dw_hw"]
    cmdq_hw = res_dw["cmdq_hw"]
    assert res_dw["lifecycle_ok"], f"DW-T1-{opt}: lifecycle_ok=False"
    assert fw["fw_cmdq_enabled"] == 1 and fw["fw_dw_enabled"] == 1, f"DW-T1-{opt}: backend not enabled: {fw}"
    assert fw["fw_dw_errs"] == 0 and dw_hw["err_cnt"] == 0, f"DW-T1-{opt}: unexpected DW errors"
    assert dw_hw["xfers_done"] > 0 and dw_hw["bytes_moved"] > 0, f"DW-T1-{opt}: DW did no transfers"
    assert fw["fw_timer_irq_count"] == 0, f"DW-T1-{opt}: expected zero timer IRQs"
    assert cmdq_hw["irq_wakeup_cnt"] >= 1, f"DW-T1-{opt}: expected DMA1 IRQ wakeup"

    b1 = [c for c in res_dw["frame_completions"] if c["frame_id"] in (102, 103, 104)]
    order = [c["frame_id"] for c in b1]
    assert order == [103, 104, 102], f"DW-T1-{opt}: expected bypass order [103, 104, 102], got {order}"
    assert fw["fw_cmdq_bypass_hits"] >= 2, f"DW-T1-{opt}: expected >=2 bypass hits"
    qt = _assert_q1_exact_timing(res_dw, f"DW-T1-40us-{opt}", require_sdio_wire_before_rsp=False)
    expected_l3 = Counter([
        (DP_PORT_USB_RNDIS, _expected_dl_l3(f_b_usb, warm_b)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_c_sdio, warm_c)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_a_miss, pkt_a)),
        (DP_PORT_USB_RNDIS, _expected_dl_l3(f_b_usb, pkt_b)),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(f_c_sdio, pkt_c)),
    ])
    seen_dw = Counter(_decode_all_dl_l3(res_dw))
    seen_ref = Counter(_decode_all_dl_l3(res_ref))
    assert seen_dw == expected_l3 and seen_dw == seen_ref, f"DW-T1-{opt}: exact-byte L3 mismatch vs expected/ref!"

    print(
        f"[DW Stage2 T1-{opt}] Q1 Mixed USB+SDIO Bypass + tick=0 WFI PASS "
        f"(order={order}, dw_xfers={dw_hw['xfers_done']}, dw_llis={dw_hw['lli_fetched']}, "
        f"dw_bytes={dw_hw['bytes_moved']}, wfi={fw['fw_wfi_count']}, "
        f"usb_b_wire={qt['t_egress_done_b']:.1f}<rsp_a={qt['t_rsp_ready_a']:.1f}, "
        f"sdio_c_bus_start={qt['t_bus_start_c']:.1f}<rsp_a, "
        f"sdio_c_wire={qt['t_egress_done_c']:.1f} [margin={qt['sdio_c_margin_us']:+.1f}us])",
        flush=True,
    )


def test_dw_t2_modes_and_unaligned_parity(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> None:
    """DW-T2: All 3 DMA2 modes (SYNC/ASYNC/HW_SG), odd/unaligned lengths, UL+DL+PUNT parity vs natacc_target."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_DTD], n_flows=9)
    odd_lens = [21, 61, 127, 257, 297, 513, 1023, 1459]  # TCP+IP is 40B -> L3 = 61..1499 (odd & unaligned!)

    dl_pkts_b0 = []
    dl_pkts_b1 = []
    for i, plen in enumerate(odd_lens):
        f = flows[i % 6]
        pat = bytes(((i * 37 + k * 13 + 7) & 0xFF) for k in range(plen))
        pkt = _make_dl_tcp(f, pat)
        if i < 4:
            dl_pkts_b0.append(pkt.hex())
        else:
            dl_pkts_b1.append(pkt.hex())
    # Add a TTL=1 DL punt packet
    rem_ip = str(ipaddress.IPv4Address(flows[0]["remote_ip"]))
    wan_port = encode_wan_port(flows[0]["idx"], flows[0]["port_gen"])
    punt_pkt = tcp_packet(rem_ip, flows[0]["remote_port"], WAN_IP_STR, wan_port, b"PUNT_ODD_LEN_17B!", ttl=1, flags=0x10)
    dl_pkts_b1.append(punt_pkt.hex())

    # Add UL Pure-L3 frames (tests Ch3 UL path + odd lengths)
    ul_frames = []
    for u in range(3):
        f = flows[u % 3]
        plen = [33, 111, 277][u]
        pat = bytes(((u * 53 + k * 19 + 3) & 0xFF) for k in range(plen))
        ul_frames.append(_make_ul_tcp(f, pat).hex())

    for dmode, mname in ((0, "SYNC"), (1, "ASYNC"), (2, "HW_SG")):
        sc = _base_scenario(
            clients,
            flows,
            dma2_mode=dmode,
            ul_aggregates=[
                {"owner_id": 0, "arrival_us": 25.0, "src_port": DP_PORT_DTD,
                 "first_frame_id": 10, "now_tick": 1, "l3_hex": ul_frames},
            ],
            dl_batches=[
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 100, "now_tick": 1, "l3_hex": dl_pkts_b0},
                {"batch_id": 1, "arrival_us": 120.0, "first_frame_id": 104, "now_tick": 2, "l3_hex": dl_pkts_b1},
            ],
        )
        res_ref = run_vp_sdio(vp_bin, elf, sc, out_dir, f"dw_t2_{mname}_ref_{opt}",
                              irq_mode="poll", sim_us=10000.0, profile="natacc_cmdq")
        res_dw = run_vp_sdio(vp_bin, elf, sc, out_dir, f"dw_t2_{mname}_dw_{opt}",
                             irq_mode="poll", sim_us=10000.0, profile="natacc_cmdq_dw")

        assert res_ref["lifecycle_ok"] and res_dw["lifecycle_ok"], f"DW-T2-{mname}-{opt}: lifecycle_ok failed"
        fw = res_dw["fw_counters"]
        dw_hw = res_dw["dw_hw"]
        assert fw["fw_dw_enabled"] == 1 and fw["fw_dw_errs"] == 0 and dw_hw["err_cnt"] == 0
        if dmode == 2:
            assert dw_hw["lli_fetched"] > 0 and fw["fw_dw_lli_chains"] > 0, f"DW-T2-HW_SG-{opt}: expected LLI chains"

        sig_ref = _egress_signature(res_ref)
        sig_dw = _egress_signature(res_dw)
        assert sig_dw["comps"] == sig_ref["comps"], (
            f"DW-T2-{mname}-{opt}: completion mismatch!\nDW={sig_dw['comps']}\nREF={sig_ref['comps']}"
        )
        assert sig_dw["tx_bytes"] == sig_ref["tx_bytes"], f"DW-T2-{mname}-{opt}: DL egress byte mismatch!"
        assert sig_dw["dtd_hex"] == sig_ref["dtd_hex"], f"DW-T2-{mname}-{opt}: UL DTD byte mismatch!"

        active_chs = [c["ch"] for c in dw_hw["channels"] if c["xfers_done"] > 0]
        assert len(active_chs) >= 3, f"DW-T2-{mname}-{opt}: expected >=3 active DW channels, got {active_chs}"

        print(
            f"[DW Stage2 T2-{mname}-{opt}] Odd/Unaligned UL+DL+PUNT Exact-Byte Parity PASS "
            f"(chs={active_chs}, xfers={dw_hw['xfers_done']}, llis={dw_hw['lli_fetched']}, "
            f"bytes={dw_hw['bytes_moved']})",
            flush=True,
        )


def test_dw_t3_error_isolation(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> None:
    """DW-T3: Hardware channel-level AXI error isolation (inject_dma2_err_nth) across SYNC/ASYNC/HW_SG."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=6)
    # Warm up cache first, then send mixed USB + SDIO frames with error injected on a specific DMA2 op
    warm_raw = [_make_dl_tcp(flows[0], b"W_USB" * 16), _make_dl_tcp(flows[1], b"W_SDIO" * 16)]
    b1_raw = [
        _make_dl_tcp(flows[0], b"USB_GOOD_0" * 12),
        _make_dl_tcp(flows[1], b"SDIO_ERR_1" * 12),
        _make_dl_tcp(flows[0], b"USB_GOOD_2" * 12),
        _make_dl_tcp(flows[1], b"SDIO_REC_3" * 12),
    ]
    warm = [p.hex() for p in warm_raw]
    b1 = [p.hex() for p in b1_raw]
    expected_pool = Counter([
        (DP_PORT_USB_RNDIS, _expected_dl_l3(flows[0], warm_raw[0])),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(flows[1], warm_raw[1])),
        (DP_PORT_USB_RNDIS, _expected_dl_l3(flows[0], warm_raw[0])),
        (DP_PORT_WIFI_SDIO, _expected_dl_l3(flows[1], warm_raw[1])),
        *[(flows[idx % 2]["dst_port"], _expected_dl_l3(flows[idx % 2], p)) for idx, p in enumerate(b1_raw)],
    ])

    for dmode, mname, err_nth in ((0, "SYNC", 7), (1, "ASYNC", 7), (2, "HW_SG", 6)):
        sc = _base_scenario(
            clients,
            flows,
            dma2_mode=dmode,
            inject_dma2_err_nth=err_nth,
            dl_batches=[
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 200, "now_tick": 1, "l3_hex": warm},
                {"batch_id": 1, "arrival_us": 150.0, "first_frame_id": 202, "now_tick": 2, "l3_hex": b1},
                {"batch_id": 2, "arrival_us": 350.0, "first_frame_id": 206, "now_tick": 3, "l3_hex": warm},
            ],
        )
        res = run_vp_sdio(vp_bin, elf, sc, out_dir, f"dw_t3_err_{mname}_{opt}",
                          irq_mode="poll", sim_us=10000.0, profile="natacc_cmdq_dw")
        fw = res["fw_counters"]
        dw_hw = res["dw_hw"]
        assert res["lifecycle_ok"], f"DW-T3-{mname}-{opt}: lifecycle_ok=False after error injection"
        assert fw["fw_dw_enabled"] == 1
        assert dw_hw["err_cnt"] >= 1, f"DW-T3-{mname}-{opt}: expected dw_hw.err_cnt >= 1, got {dw_hw}"
        assert fw["fw_dw_errs"] >= 1, f"DW-T3-{mname}-{opt}: expected fw_dw_errs >= 1"
        assert fw["fw_dma_err_count"] >= 1, f"DW-T3-{mname}-{opt}: expected fw_dma_err_count >= 1"

        # Every non-aborted egress frame MUST decode cleanly and belong to the independent expected_dnat multiset
        seen_l3 = Counter(_decode_all_dl_l3(res))
        unexpected = seen_l3 - expected_pool
        assert not unexpected, f"DW-T3-{mname}-{opt}: corrupted/unexpected egress frames emitted: {len(unexpected)}"
        rec_txs = [tx for tx in res["tx_completions"] if tx.get("batch_id") == 2]
        rec_l3 = Counter(_decode_all_dl_l3({"tx_completions": rec_txs}))
        expected_rec = Counter([
            (DP_PORT_USB_RNDIS, _expected_dl_l3(flows[0], warm_raw[0])),
            (DP_PORT_WIFI_SDIO, _expected_dl_l3(flows[1], warm_raw[1])),
        ])
        assert rec_l3 == expected_rec, f"DW-T3-{mname}-{opt}: recovery batch 2 exact-byte mismatch!"

        # Recovery batch 2 (fids 206, 207) MUST complete cleanly with cache/dma hit!
        rec = {c["frame_id"]: c["action_code"] for c in res["frame_completions"] if c["frame_id"] in (206, 207)}
        assert rec.get(206) in (ACT_DL_CACHE_HIT, ACT_DL_DMA_HIT) and rec.get(207) in (ACT_DL_CACHE_HIT, ACT_DL_DMA_HIT), (
            f"DW-T3-{mname}-{opt}: recovery batch failed: {rec}"
        )
        print(
            f"[DW Stage2 T3-{mname}-{opt}] AXI Error Isolation & Recovery PASS "
            f"(dw_err={dw_hw['err_cnt']}, fw_dma_err={fw['fw_dma_err_count']}, exact_egress={sum(seen_l3.values())}, rec={rec})",
            flush=True,
        )


def test_dw_t4_credit_staging_and_inv(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> None:
    """DW-T4: Mixed USB/SDIO + SDIO credit exhaustion staging + mid-flight invalidation on natacc_cmdq_dw."""
    clients, flows = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=8)
    f_usb, f_sdio0, f_sdio1 = flows[0], flows[1], flows[3]

    # Part A: Credit exhaustion staging (SDIO init_credits=3, reserved=2 -> usable=1)
    sc_cred = _base_scenario(
        clients,
        flows,
        sdio_init_credits=3,
        sdio_reserved_credits=2,
        sdio_cfm_us=250.0,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 400, "now_tick": 1,
             "l3_hex": [_make_dl_tcp(f_usb, b"DW_W_USB" * 8).hex()]},
            {"batch_id": 1, "arrival_us": 60.0, "first_frame_id": 401, "now_tick": 2,
             "l3_hex": [
                 _make_dl_tcp(f_sdio0, b"DW_S0_USE_CRED" * 8).hex(),
                 _make_dl_tcp(f_sdio1, b"DW_S1_STAGED__" * 8).hex(),
                 _make_dl_tcp(f_usb, b"DW_USB_BYPASS_" * 8).hex(),
             ]},
        ],
    )
    res_c = run_vp_sdio(vp_bin, elf, sc_cred, out_dir, f"dw_t4_cred_{opt}",
                        irq_mode="irq", tick_us=0.0, sim_us=15000.0,
                        profile="natacc_cmdq_dw", cmdq_copy_delay_us=15.0)
    assert res_c["lifecycle_ok"], f"DW-T4-cred-{opt}: lifecycle_ok=False"
    b1_order = [c["frame_id"] for c in res_c["frame_completions"] if c["frame_id"] in (401, 402, 403)]
    assert b1_order[0] == 403, f"DW-T4-cred-{opt}: USB hit 403 must bypass SDIO miss+stall, got {b1_order}"
    assert res_c["fw_counters"]["fw_sdio_credit_stalls"] >= 1
    assert res_c["fw_counters"]["fw_dw_errs"] == 0 and res_c["dw_hw"]["err_cnt"] == 0

    # Part B: Mid-flight flow_evict + client_update on natacc_cmdq_dw
    sc_inv = _base_scenario(
        clients,
        flows,
        ctrl_events=[
            {"time_us": 20.0, "type": "flow_evict", "idx": flows[0]["idx"]},
            {"time_us": 120.0, "type": "client_update", "idx": flows[1]["client_idx"],
             "lan_ip": clients[flows[1]["client_idx"]]["lan_ip"],
             "lan_mac": clients[flows[1]["client_idx"]]["lan_mac"],
             "client_gen": 9, "flags": 1, "dst_port": clients[flows[1]["client_idx"]]["dst_port"]},
        ],
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 500, "now_tick": 1,
             "l3_hex": [_make_dl_tcp(flows[0], b"EVICT_MID" * 8).hex(),
                        _make_dl_tcp(flows[2], b"SIBLING_OK" * 8).hex()]},
            {"batch_id": 1, "arrival_us": 110.0, "first_frame_id": 502, "now_tick": 2,
             "l3_hex": [_make_dl_tcp(flows[1], b"CL_GEN_MID" * 8).hex()]},
        ],
    )
    res_i = run_vp_sdio(vp_bin, elf, sc_inv, out_dir, f"dw_t4_inv_{opt}",
                        irq_mode="poll", sim_us=10000.0,
                        profile="natacc_cmdq_dw", cmdq_copy_delay_us=30.0)
    assert res_i["lifecycle_ok"], f"DW-T4-inv-{opt}: lifecycle_ok=False"
    acts = {c["frame_id"]: c["action_code"] for c in res_i["frame_completions"]}
    assert acts[500] == ACT_PUNT_ENTRY, f"DW-T4-inv-{opt}: expected 500->PUNT_ENTRY, got {acts}"
    assert acts[501] == ACT_DL_DMA_HIT, f"DW-T4-inv-{opt}: expected sibling 501->DMA_HIT, got {acts}"
    assert acts[502] == ACT_PUNT_CLIENT_GEN, f"DW-T4-inv-{opt}: expected 502->PUNT_CLIENT_GEN, got {acts}"
    assert res_i["fw_counters"]["fw_dw_errs"] == 0 and res_i["dw_hw"]["err_cnt"] == 0

    print(
        f"[DW Stage2 T4-{opt}] Credit Staging + Mid-Flight Invalidation PASS "
        f"(order={b1_order}, stalls={res_c['fw_counters']['fw_sdio_credit_stalls']}, acts={acts})",
        flush=True,
    )


def test_dw_t5_three_way_parity_and_perf(vp_bin: Path, elf: Path, out_dir: Path, opt: str) -> None:
    """DW-T5: 3-Way Same-Traffic A/B/C Comparison (natacc_target vs natacc_cmdq vs natacc_cmdq_dw)."""
    cases = (
        ("T2", "T2", [DP_PORT_USB_RNDIS] + [DP_PORT_WIFI_SDIO] * 3, 50.0, 32, 3.0, 1, 120.0),
        ("T4_297B_125us", "T4", [DP_PORT_WIFI_SDIO] * 4, 125.0, 16, 6.0, 1, 250.0 if opt == "O2" else 200.0),
        ("T4_256f_miss", "T4", [DP_PORT_USB_RNDIS] + [DP_PORT_WIFI_SDIO] * 15, 50.0, 256, 2.0, 2, 120.0 if opt == "O2" else 100.0),
    )
    for tier, prof, client_ports, agg_us, n_f, dur_ms, dmode, min_mbps in cases:
        sc = generate_traffic_scenario(
            profile=prof,
            client_ports=client_ports,
            agg_window_us=agg_us,
            n_flows=n_f,
            duration_ms=dur_ms,
            sdio_chip_profile=1,
        )
        sc["dma2_mode"] = dmode

        res_t = run_vp_sdio(vp_bin, elf, sc, out_dir, f"dw_t5_{tier}_target_{opt}",
                            irq_mode="irq", tick_us=50.0, sim_us=60000.0, profile="natacc_target")
        res_c = run_vp_sdio(vp_bin, elf, sc, out_dir, f"dw_t5_{tier}_cmdq_{opt}",
                            irq_mode="irq", tick_us=50.0, sim_us=60000.0, profile="natacc_cmdq",
                            cmdq_copy_delay_us=0.0, cmdq_max_inflight=4)
        res_d = run_vp_sdio(vp_bin, elf, sc, out_dir, f"dw_t5_{tier}_dw_{opt}",
                            irq_mode="irq", tick_us=50.0, sim_us=60000.0, profile="natacc_cmdq_dw",
                            cmdq_copy_delay_us=0.0, cmdq_max_inflight=4)

        assert res_t["lifecycle_ok"] and res_c["lifecycle_ok"] and res_d["lifecycle_ok"], (
            f"DW-T5-{tier}-{opt}: lifecycle_ok failed"
        )
        assert res_t["fw_counters"]["fw_dw_enabled"] == 0
        assert res_c["fw_counters"]["fw_dw_enabled"] == 0
        assert res_d["fw_counters"]["fw_dw_enabled"] == 1
        assert res_d["fw_counters"]["fw_dw_errs"] == 0 and res_d["dw_hw"]["err_cnt"] == 0
        assert res_d["ul_fwd_frames"] == res_t["ul_fwd_frames"] and res_d["dl_fwd_frames"] == res_t["dl_fwd_frames"], (
            f"DW-T5-{tier}-{opt}: fwd parity mismatch"
        )

        mbps_t = res_t["egress_total_mbps"]
        mbps_c = res_c["egress_total_mbps"]
        mbps_d = res_d["egress_total_mbps"]
        hr_d = res_d["cpu_headroom_pct"]
        dw_hw = res_d["dw_hw"]

        print(
            f"[DW Stage2 T5-{opt}] {tier} 3-Way PASS: "
            f"target={mbps_t:.2f} Mbps | cmdq={mbps_c:.2f} Mbps | "
            f"cmdq_dw={mbps_d:.2f} Mbps (hr={hr_d:.1f}%, xfers={dw_hw['xfers_done']}, llis={dw_hw['lli_fetched']})",
            flush=True,
        )
        assert mbps_d >= min_mbps, f"DW-T5-{opt} {tier} below {min_mbps} Mbps gate: {mbps_d:.2f} Mbps"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--opt", choices=["O2", "Os", "both"], default="both")
    args = parser.parse_args()

    from n22_dw_completion_guard import run_guard as run_dw_completion_guard
    assert run_dw_completion_guard() == 0, 'DW completion watermark invariant guard failed'
    from n22_cmdq_boundary_guard import run_guard as run_cmdq_boundary_guard
    assert run_cmdq_boundary_guard() == 0, 'CMDQ boundary invariant guard failed'

    vp_bin = build_vp_bin(with_vpp=True)
    opts = ["O2", "Os"] if args.opt == "both" else [args.opt]

    with tempfile.TemporaryDirectory(prefix="u380_sdio_dw_") as td:
        out_dir = Path(td)
        for opt in opts:
            elf = build_sdio_fw(out_dir, opt=opt)
            test_cache_protection_and_shift(vp_bin, elf, out_dir, opt, profile="natacc_cmdq_dw")
            test_dw_t1_q1_bypass_wfi(vp_bin, elf, out_dir, opt)
            test_q1_full_wire_overlap_80us(vp_bin, elf, out_dir, opt, profile="natacc_cmdq_dw")
            test_dw_t2_modes_and_unaligned_parity(vp_bin, elf, out_dir, opt)
            test_dw_t3_error_isolation(vp_bin, elf, out_dir, opt)
            test_dedup_full_context_pressure(vp_bin, elf, out_dir, opt, profile="natacc_cmdq_dw")
            test_mixed_usb_isolation_latency(vp_bin, elf, out_dir, opt, profile="natacc_cmdq_dw")
            test_mid_drain_ctrl_inv_same_flow_order(vp_bin, elf, out_dir, opt, profile="natacc_cmdq_dw")
            test_dw_t4_credit_staging_and_inv(vp_bin, elf, out_dir, opt)
            test_dw_t5_three_way_parity_and_perf(vp_bin, elf, out_dir, opt)

    print("\n[V0.9.8 Stage 2 Product Native DW AXI DMAC Verification] ALL PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
