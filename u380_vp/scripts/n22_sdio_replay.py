#!/usr/bin/env python3
"""V0.9.5.2 Patch 2 Real RV32EMAC N22 SDIO Wi-Fi (DW/D40L ADMA) + USB RNDIS Dual-Interface Replay & Benchmark Suite.

Modes:
  --mode golden       Verify RX 576 B golden, TX ADMA DW/D40L 436 B/512 B (CRC-8), real IRQ + 0x92 msg,
                      strict credit split (init=4/res=2), shared TX slot protection (1 USB + 8 SDIO),
                      true 136-desc ADMA boundary split (70x64B -> 67+3), DMA2 fault injection, and
                      causal TCP ACK + first-frame timer verification on both -O2 and -Os.
  --mode paths        Four-path comparison (pure_l3, usb_only, sdio_dw_only, sdio_d40l_only, dual_split 50/50)
                      on T1 (330 Mbps) and T2 (175 Mbps).
  --mode split_sweep  Dual-interface fixed client/flow ownership sweep (25/75, 50/50, 62.5/37.5, 75/25 USB/Wi-Fi)
                      for both aic_dw_adma (25 MB/s) and aic_d40l_adma (50 MB/s).
  --mode timer_sweep  Aggregation timer sweep (0, 50, 125, 150, 500 us) quantifying bus efficiency,
                      CPU/USB/SDIO/DMA/HyperRAM busy %, backpressure wait, egress Mbps, and E2E P99/P99.9.
"""

from __future__ import annotations

import argparse
import hashlib
import ipaddress
import inspect
import json
import math
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
for _sub in ("tools", "scripts"):
    if str(ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(ROOT / _sub))

from bidi_replay import (  # noqa: E402
    build_smoke_scenario,
    encode_wan_port,
    eth_frame,
    expected_dnat,
    expected_snat,
    tcp_packet,
    udp_packet,
)
from build_vp import BUILD, build  # noqa: E402
from n22_bidi_fw_replay import compile_firmware  # noqa: E402
from n22_rndis_replay import _dynamic_coalesce_events  # noqa: E402
from rndis_models import (  # noqa: E402
    decode_rndis_rx_aggregate,
    pack_rndis_rx_aggregate,
)
from sdio_models import (  # noqa: E402
    GOLDEN_SDIO_RX_576_SHA256,
    SDIO_TYPE_DATA,
    SdioRxBlockSpec,
    SdioTxFrameSpec,
    build_80211_data_frame,
    build_golden_sdio_vectors,
    decode_sdio_tx_adma_aggregate,
    pack_sdio_rx_aggregate,
    pack_sdio_tx_cfm_payload,
    pack_sdio_tx_adma_aggregate,
    verify_sdio_golden_vectors,
)

DP_PORT_PURE_L3 = 0
DP_PORT_USB_RNDIS = 1
DP_PORT_WIFI_SDIO = 2

WAN_IP_STR = "203.0.113.10"
WAN_IP = int(ipaddress.IPv4Address(WAN_IP_STR))
GW_MAC = bytes.fromhex("020000000001")


def ip_u32(s: str) -> int:
    return int(ipaddress.IPv4Address(s))


def build_sdio_fw(out_dir: Path, opt: str = "O2") -> Path:
    return compile_firmware(out_dir, "n22_sdio_fw.c", "n22_sdio_fw", opt=f"-{opt}")


def run_vp_sdio(
    vp_bin: Path,
    elf: Path,
    scenario: dict,
    out_dir: Path,
    tag: str,
    irq_mode: str = "wfi",
    sim_us: float = 200000.0,
    mhz: float = 200.0,
    tick_us: float = 0.0,
    bg_cycles: int = 0,
    allow_fail: bool = False,
    profile: str = "natacc_target",
    cmdq_copy_delay_us: float = 0.0,
    cmdq_max_inflight: int = 4,
) -> dict:
    sc_path = out_dir / f"{tag}_scenario.json"
    res_path = out_dir / f"{tag}_result.json"
    tr_path = out_dir / f"{tag}_trace.json"
    sc_path.write_text(json.dumps(scenario))

    cmd = [
        str(vp_bin),
        "--elf", str(elf),
        "--profile", profile,
        "--n22-mhz", str(mhz),
        "--sim-us", str(sim_us),
        "--irq-mode", irq_mode,
        "--sdio-replay", str(sc_path),
        "--sdio-out", str(res_path),
        "--trace-out", str(tr_path),
    ]
    if profile in ("natacc_cmdq", "natacc_cmdq_dw"):
        cmd += ["--cmdq-max-inflight", str(cmdq_max_inflight)]
        if cmdq_copy_delay_us > 0.0:
            cmd += ["--cmdq-copy-delay-us", str(cmdq_copy_delay_us)]
    if tick_us > 0.0:
        cmd += ["--tick-us", str(tick_us), "--bg-cycles", str(bg_cycles)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if (proc.returncode != 0 and not allow_fail) or not res_path.exists():
        raise RuntimeError(
            f"VP++ SDIO failed ({tag}, rc={proc.returncode}):\nSTDOUT:\n{proc.stdout}\nSTDERR:\n{proc.stderr}"
        )
    return json.loads(res_path.read_text())


def make_static_rules(count: int = 16) -> list[dict]:
    return [
        {
            "wan_port": 9000 + i,
            "lan_port": 8000 + i,
            "proto": 1,
            "client_idx": i % 4,
            "flags": 1,
        }
        for i in range(count)
    ]


def _make_flow_setup(client_ports: list[int], n_flows: int = 16) -> tuple[list[dict], list[dict]]:
    clients = []
    for ci, port in enumerate(client_ports):
        clients.append({
            "idx": ci,
            "lan_ip": ip_u32(f"192.168.1.{10 + ci}"),
            "lan_mac": f"0200000000{10 + ci:02x}",
            "client_gen": 1,
            "flags": 1,
            "dst_port": port,
        })
    flows = []
    for fi in range(n_flows):
        ci = fi % len(clients)
        flows.append({
            "idx": 100 + fi,
            "proto": 1,
            "client_idx": ci,
            "client_gen": 1,
            "port_gen": 0,
            "lan_ip": clients[ci]["lan_ip"],
            "remote_ip": ip_u32(f"198.51.100.{10 + (fi % 200)}"),
            "lan_port": 40000 + fi,
            "remote_port": 443 + (fi % 16),
            "dst_port": clients[ci]["dst_port"],
        })
    return clients, flows


def _pack_pure_l3_list(l3_list: list[bytes]) -> bytes:
    out = bytearray()
    for l3 in l3_list:
        out += len(l3).to_bytes(2, "little") + b"\x00\x00" + l3
        rem = len(out) & 3
        if rem:
            out += b"\x00" * (4 - rem)
    return bytes(out)


def _pack_sdio_rx_l3_list(
    l3_list: list[bytes],
    sa: bytes = bytes.fromhex("020000000010"),
    qos: bool = True,
    sec_hdr_len: int = 8,
) -> bytes:
    blocks = []
    protected = sec_hdr_len > 0
    for l3 in l3_list:
        f80211 = build_80211_data_frame(
            l3, da=GW_MAC, sa=sa, qos=qos, protected=protected, sec_hdr_len=sec_hdr_len
        )
        blocks.append(SdioRxBlockSpec(SDIO_TYPE_DATA, f80211, status=0x00, rx_flags=0x40))
    return pack_sdio_rx_aggregate(blocks, append_terminator=True, pad_to_512=False).valid_bytes


def test_golden_vectors(vp_bin: Path, out_dir: Path, opts: tuple[str, ...] = ("O2", "Os")) -> None:
    """Suite 1: Real RV32EMAC N22 golden & Patch 1 regression guards on both -O2 and -Os."""
    verify_sdio_golden_vectors()
    print("[SDIO Golden] Python independent golden & negative tests PASS")

    gv = build_golden_sdio_vectors()
    rx_297, rx_64 = gv["ips"]
    rx_576 = gv["rx_576"].valid_bytes
    assert hashlib.sha256(rx_576).hexdigest() == GOLDEN_SDIO_RX_576_SHA256

    lan_ip_str = "192.168.1.10"
    rem_ip_str = "198.51.100.10"
    lan_port = 50000
    rem_port = 443
    wan_port_100 = encode_wan_port(100, 0)

    clients = [
        {"idx": 0, "lan_ip": ip_u32(lan_ip_str), "lan_mac": "020000000010",
         "client_gen": 1, "flags": 1, "dst_port": DP_PORT_WIFI_SDIO},
    ]
    flows = [
        {"idx": 100, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 0,
         "lan_ip": ip_u32(lan_ip_str), "remote_ip": ip_u32(rem_ip_str),
         "lan_port": lan_port, "remote_port": rem_port},
    ]
    dl_297 = tcp_packet(rem_ip_str, rem_port, WAN_IP_STR, wan_port_100, bytes([0x5A]) * (297 - 40), ttl=64)
    dl_64 = tcp_packet(rem_ip_str, rem_port, WAN_IP_STR, wan_port_100, bytes([0xA5]) * (64 - 40), ttl=64)
    exp_ul_0 = expected_snat(rx_297, WAN_IP_STR, wan_port_100)
    exp_ul_1 = expected_snat(rx_64, WAN_IP_STR, wan_port_100)
    exp_dl_0 = expected_dnat(dl_297, lan_ip_str, lan_port)
    exp_dl_1 = expected_dnat(dl_64, lan_ip_str, lan_port)

    for opt in opts:
        elf = build_sdio_fw(out_dir, opt=opt)

        # ---- 1A: RX 576 B Golden + TX ADMA DW & D40L (436 B / 512 B) + Interface HyperRAM TLM ----
        for chip_id, chip_name, exp_b3 in ((0, "aic_dw_adma", 0x00), (1, "aic_d40l_adma", 0x6E)):
            sc = {
                "wan_ip": WAN_IP,
                "dtd_depth": 4,
                "dtd_us": 3.0,
                "sdio_chip_profile": chip_id,
                "sdio_rate_mb_s": 25.0 if chip_id == 0 else 50.0,
                "sdio_init_credits": 32,
                "sdio_reserved_credits": 2,
                "sdio_max_frames": 28,
                "sdio_adma_max_descs": 136,
                "clients": clients,
                "static_rules": make_static_rules(16),
                "flows": flows,
                "ul_aggregates": [
                    {
                        "batch_id": 0,
                        "arrival_us": 10.0,
                        "first_frame_id": 0,
                        "expected_frames": 2,
                        "now_tick": 1,
                        "src_port": DP_PORT_WIFI_SDIO,
                        "wire_hex": rx_576.hex(),
                    }
                ],
                "dl_batches": [
                    {
                        "batch_id": 0,
                        "arrival_us": 80.0,
                        "first_frame_id": 1000,
                        "now_tick": 1,
                        "l3_hex": [dl_297.hex(), dl_64.hex()],
                    }
                ],
            }
            res = run_vp_sdio(vp_bin, elf, sc, out_dir, f"golden_{chip_name}_{opt}", irq_mode="wfi")
            assert res["abi_ok"] and res["sim_done"] and not res["owner_err"] and not res["buf_overflow_err"]
            assert not res["tx_slot_err"] and not res["hostid_err"]
            assert res["ul_count_ok"] and res["dl_count_ok"] and res["lifecycle_ok"]
            assert res["hyperram_if_dma_busy_us"] > 0.0, "P1-3: interface-side HyperRAM TLM must be charged"
            assert bytes.fromhex(res["dtd_l3_hex"]["0"]) == exp_ul_0, f"{chip_name} UL frame 0 mismatch"
            assert bytes.fromhex(res["dtd_l3_hex"]["1"]) == exp_ul_1, f"{chip_name} UL frame 1 mismatch"
            assert len(res["cfm_msgs_rx"]) == 1 and res["cfm_msgs_rx"][0]["msg_type"] == 0x12
            assert res["cfm_msgs_rx"][0]["body_len"] == 8

            assert len(res["tx_completions"]) == 1
            txc = res["tx_completions"][0]
            assert txc["egress_port"] == DP_PORT_WIFI_SDIO
            assert txc["frame_count"] == 2
            assert txc["valid_bytes"] == 436
            assert txc["bus_bytes"] == 512
            wire = bytes.fromhex(txc["wire_hex"])
            assert len(wire) == 512
            assert wire[0:4] == bytes([0x4C, 0x01, 0x01, exp_b3]), f"{chip_name} env mismatch: {wire[0:4].hex()}"
            exp_tx = pack_sdio_tx_adma_aggregate(
                [
                    SdioTxFrameSpec(exp_dl_0, da=bytes.fromhex("020000000010"), sa=GW_MAC, ethertype=0x0800, hostid=1, vif_idx=0, staid=1),
                    SdioTxFrameSpec(exp_dl_1, da=bytes.fromhex("020000000010"), sa=GW_MAC, ethertype=0x0800, hostid=2, vif_idx=0, staid=1),
                ],
                profile=chip_name,
                pad_to_512=True,
            ).bus_bytes
            assert wire == exp_tx, f"{chip_name} full 512 B ADMA TX wire mismatch"
            dec = decode_sdio_tx_adma_aggregate(wire, profile=chip_name)
            assert [f.l3_bytes for f in dec.frames] == [exp_dl_0, exp_dl_1]
            assert res["stage1_sdio_dma2_frames"] == 2
            assert res["stage2_cmd53_done_frames"] == 2
            assert res["stage3_tx_cfm_done_frames"] == 2
            assert res["end_sdio_inflight_frames"] == 0
            assert res["end_sdio_free_credits"] == 32
            assert res["sdio_credit_underflows"] == 0
            print(f"[SDIO Golden] {chip_name} (-{opt}): RX 576B + 0x12 + TX ADMA 436B/512B + IF-HyperRAM PASS")

        # ---- 1B: ADMA desc-cap split + 2-credit reservation backpressure ----
        clients_bp, flows_bp = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=4)
        dl_40 = []
        for i in range(40):
            fl = flows_bp[i % 4]
            wp = encode_wan_port(fl["idx"], fl["port_gen"])
            dl_40.append(tcp_packet(
                str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                WAN_IP_STR, wp, bytes([(i + 1) & 0xFF]) * 256, ttl=64,
            ).hex())
        sc_bp = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "sdio_chip_profile": 1,
            "sdio_rate_mb_s": 50.0,
            "sdio_cfm_us": 60.0,
            "sdio_init_credits": 10,
            "sdio_reserved_credits": 2,
            "sdio_max_frames": 8,
            "sdio_adma_max_descs": 24,
            "clients": clients_bp,
            "static_rules": make_static_rules(16),
            "flows": flows_bp,
            "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": dl_40}
            ],
        }
        res_bp = run_vp_sdio(vp_bin, elf, sc_bp, out_dir, f"golden_bp_{opt}", irq_mode="wfi")
        assert res_bp["lifecycle_ok"] and res_bp["dl_count_ok"]
        assert res_bp["fw_counters"]["fw_sdio_tx_splits"] > 0
        assert res_bp["fw_counters"]["fw_sdio_credit_stalls"] > 0
        assert res_bp["min_sdio_free_credits"] >= 2
        assert res_bp["peak_sdio_inflight_frames"] <= 8
        assert res_bp["sdio_credit_underflows"] == 0
        assert res_bp["stage1_sdio_dma2_frames"] == 40
        assert res_bp["stage2_cmd53_done_frames"] == 40
        assert res_bp["stage3_tx_cfm_done_frames"] == 40
        for txc in res_bp["tx_completions"]:
            assert txc["adma_descs"] <= 24
            assert txc["bus_bytes"] % 512 == 0
            decode_sdio_tx_adma_aggregate(bytes.fromhex(txc["wire_hex"]), profile="aic_d40l_adma")
        print(
            f"[SDIO Golden] ADMA split + 2-credit BP (-{opt}): splits={res_bp['fw_counters']['fw_sdio_tx_splits']} "
            f"cred_stalls={res_bp['fw_counters']['fw_sdio_credit_stalls']} min_cred={res_bp['min_sdio_free_credits']} PASS"
        )

        # ---- 1C: Dual-interface + Pure L3 simultaneous routing ----
        clients_mix, flows_mix = _make_flow_setup(
            [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_PURE_L3], n_flows=3
        )
        ul_l3_usb = tcp_packet(
            str(ipaddress.IPv4Address(flows_mix[0]["lan_ip"])), flows_mix[0]["lan_port"],
            str(ipaddress.IPv4Address(flows_mix[0]["remote_ip"])), flows_mix[0]["remote_port"],
            b"U" * 160, ttl=64,
        )
        ul_l3_sdio = tcp_packet(
            str(ipaddress.IPv4Address(flows_mix[1]["lan_ip"])), flows_mix[1]["lan_port"],
            str(ipaddress.IPv4Address(flows_mix[1]["remote_ip"])), flows_mix[1]["remote_port"],
            b"W" * 180, ttl=64,
        )
        ul_l3_pure = tcp_packet(
            str(ipaddress.IPv4Address(flows_mix[2]["lan_ip"])), flows_mix[2]["lan_port"],
            str(ipaddress.IPv4Address(flows_mix[2]["remote_ip"])), flows_mix[2]["remote_port"],
            b"P" * 140, ttl=64,
        )
        dl_l3_mix = [
            tcp_packet(
                str(ipaddress.IPv4Address(f["remote_ip"])), f["remote_port"],
                WAN_IP_STR, encode_wan_port(f["idx"], f["port_gen"]),
                bytes([0x30 + i]) * 200, ttl=64,
            )
            for i, f in enumerate(flows_mix)
        ]
        usb_rx_wire = pack_rndis_rx_aggregate([eth_frame(ul_l3_usb)]).wire_bytes
        sdio_rx_wire = _pack_sdio_rx_l3_list([ul_l3_sdio], sa=bytes.fromhex("020000000011"), qos=False, sec_hdr_len=0)
        sc_mix = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "sdio_chip_profile": 1,
            "clients": clients_mix,
            "static_rules": make_static_rules(16),
            "flows": flows_mix,
            "ul_aggregates": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "expected_frames": 1, "now_tick": 1,
                 "src_port": DP_PORT_USB_RNDIS, "wire_hex": usb_rx_wire.hex()},
                {"batch_id": 1, "arrival_us": 20.0, "first_frame_id": 1, "expected_frames": 1, "now_tick": 1,
                 "src_port": DP_PORT_WIFI_SDIO, "wire_hex": sdio_rx_wire.hex()},
                {"batch_id": 2, "arrival_us": 30.0, "first_frame_id": 2, "expected_frames": 1, "now_tick": 1,
                 "src_port": DP_PORT_PURE_L3, "wire_hex": _pack_pure_l3_list([ul_l3_pure]).hex()},
            ],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 80.0, "first_frame_id": 100, "now_tick": 1,
                 "l3_hex": [p.hex() for p in dl_l3_mix]}
            ],
        }
        res_mix = run_vp_sdio(vp_bin, elf, sc_mix, out_dir, f"golden_mix_{opt}", irq_mode="wfi")
        assert res_mix["lifecycle_ok"] and res_mix["ul_count_ok"] and res_mix["dl_count_ok"]
        assert bytes.fromhex(res_mix["dtd_l3_hex"]["0"]) == expected_snat(ul_l3_usb, WAN_IP_STR, encode_wan_port(flows_mix[0]["idx"], 0))
        assert bytes.fromhex(res_mix["dtd_l3_hex"]["1"]) == expected_snat(ul_l3_sdio, WAN_IP_STR, encode_wan_port(flows_mix[1]["idx"], 0))
        assert bytes.fromhex(res_mix["dtd_l3_hex"]["2"]) == expected_snat(ul_l3_pure, WAN_IP_STR, encode_wan_port(flows_mix[2]["idx"], 0))
        ports_seen = {t["egress_port"]: t for t in res_mix["tx_completions"]}
        assert set(ports_seen.keys()) == {DP_PORT_PURE_L3, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO}
        usb_dec = decode_rndis_rx_aggregate(bytes.fromhex(ports_seen[DP_PORT_USB_RNDIS]["wire_hex"]))
        assert len(usb_dec.frames) == 1 and usb_dec.frames[0].l3_bytes == expected_dnat(
            dl_l3_mix[0], str(ipaddress.IPv4Address(flows_mix[0]["lan_ip"])), flows_mix[0]["lan_port"]
        )
        sdio_dec = decode_sdio_tx_adma_aggregate(bytes.fromhex(ports_seen[DP_PORT_WIFI_SDIO]["wire_hex"]), profile="aic_d40l_adma")
        assert len(sdio_dec.frames) == 1 and sdio_dec.frames[0].l3_bytes == expected_dnat(
            dl_l3_mix[1], str(ipaddress.IPv4Address(flows_mix[1]["lan_ip"])), flows_mix[1]["lan_port"]
        )
        assert bytes.fromhex(ports_seen[DP_PORT_PURE_L3]["wire_hex"]) == expected_dnat(
            dl_l3_mix[2], str(ipaddress.IPv4Address(flows_mix[2]["lan_ip"])), flows_mix[2]["lan_port"]
        )
        print(f"[SDIO Golden] Simultaneous USB+SDIO+PureL3 routing (-{opt}): PASS")

        # ---- 1D (P1-1 + P1-5): Real IRQ mode (mtvec + 1ms tick + 2000 cyc bg) + 0x92 RX msg ----
        f0 = build_80211_data_frame(rx_297, da=GW_MAC, sa=bytes.fromhex("020000000010"), qos=True, protected=True, sec_hdr_len=8)
        rx_92_wire = pack_sdio_rx_aggregate(
            [SdioRxBlockSpec(0x92, b"\x55" * 8), SdioRxBlockSpec(SDIO_TYPE_DATA, f0, status=0x00, rx_flags=0x40)],
            append_terminator=True,
            pad_to_512=False,
        ).valid_bytes
        sc_irq = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "sdio_chip_profile": 1,
            "clients": clients,
            "static_rules": make_static_rules(16),
            "flows": flows,
            "ul_aggregates": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "expected_frames": 1, "now_tick": 1,
                 "src_port": DP_PORT_WIFI_SDIO, "wire_hex": rx_92_wire.hex()},
            ],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 1200.0, "first_frame_id": 10, "now_tick": 1,
                 "l3_hex": [dl_297.hex()]},
            ],
        }
        res_irq = run_vp_sdio(
            vp_bin, elf, sc_irq, out_dir, f"golden_irq92_{opt}",
            irq_mode="irq", tick_us=1000.0, bg_cycles=2000, sim_us=50000.0,
        )
        assert res_irq["lifecycle_ok"] and res_irq["ul_count_ok"] and res_irq["dl_count_ok"]
        assert res_irq["fw_counters"]["fw_ext_irq_count"] > 0, "P1-1: ext IRQ must fire in irq mode"
        assert res_irq["fw_counters"]["fw_timer_irq_count"] >= 1, "P1-1: timer IRQ must fire in irq mode"
        assert res_irq["fw_counters"]["fw_isr_cycles"] >= 2000, "P1-1: bg_work_cycles must run in timer ISR"
        assert len(res_irq["cfm_msgs_rx"]) == 1 and res_irq["cfm_msgs_rx"][0]["msg_type"] == 0x12, "P1-5: 0x92 must mask to 0x12"
        assert bytes.fromhex(res_irq["dtd_l3_hex"]["0"]) == exp_ul_0
        print(
            f"[SDIO Golden] P1-1 IRQ + P1-5 0x92 mask (-{opt}): ext_irq={res_irq['fw_counters']['fw_ext_irq_count']} "
            f"timer_irq={res_irq['fw_counters']['fw_timer_irq_count']} isr_cyc={res_irq['fw_counters']['fw_isr_cycles']} PASS"
        )

        # ---- 1E (P0-3): Strict credit reservation enforcement (init=4, reserved=2 -> avail=2, 8 frames) ----
        dl_8 = [
            tcp_packet(rem_ip_str, rem_port, WAN_IP_STR, wan_port_100, bytes([(0x10 + k) & 0xFF]) * 200, ttl=64)
            for k in range(8)
        ]
        sc_cred = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "sdio_chip_profile": 1,
            "sdio_cfm_us": 25.0,
            "sdio_init_credits": 4,
            "sdio_reserved_credits": 2,
            "sdio_max_frames": 16,
            "sdio_adma_max_descs": 136,
            "clients": clients,
            "static_rules": make_static_rules(16),
            "flows": flows,
            "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [p.hex() for p in dl_8]}
            ],
        }
        res_cred = run_vp_sdio(vp_bin, elf, sc_cred, out_dir, f"golden_p03_cred_{opt}", irq_mode="irq")
        assert res_cred["lifecycle_ok"] and res_cred["dl_count_ok"]
        assert res_cred["peak_sdio_inflight_frames"] <= 2, f"P0-3 violated: peak_inflight={res_cred['peak_sdio_inflight_frames']}"
        assert res_cred["min_sdio_free_credits"] >= 2
        assert res_cred["sdio_credit_underflows"] == 0
        assert res_cred["fw_counters"]["fw_sdio_tx_splits"] >= 3
        assert res_cred["fw_counters"]["fw_sdio_credit_stalls"] >= 3
        got_l3_cred = []
        for txc in res_cred["tx_completions"]:
            assert txc["frame_count"] <= 2
            dec = decode_sdio_tx_adma_aggregate(bytes.fromhex(txc["wire_hex"]), profile="aic_d40l_adma")
            assert dec.error_offset is None
            got_l3_cred.extend(f.l3_bytes for f in dec.frames)
        exp_l3_cred = [expected_dnat(p, lan_ip_str, lan_port) for p in dl_8]
        assert got_l3_cred == exp_l3_cred, "P0-3 decoded L3 mismatch"
        print(
            f"[SDIO Golden] P0-3 Credit Split (4/2, 8f) (-{opt}): batches={len(res_cred['tx_completions'])} "
            f"peak_inflight={res_cred['peak_sdio_inflight_frames']} min_cred={res_cred['min_sdio_free_credits']} PASS"
        )

        # ---- 1F (P0-2): Shared TX slot wrap-around protection (1 USB + 8 SDIO @ sdio_max_frames=1) ----
        clients_s2, flows_s2 = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=2)
        usb_pkt = tcp_packet(
            str(ipaddress.IPv4Address(flows_s2[0]["remote_ip"])), flows_s2[0]["remote_port"],
            WAN_IP_STR, encode_wan_port(flows_s2[0]["idx"], 0), b"U" * 200, ttl=64,
        )
        sdio_pkts_8 = [
            tcp_packet(
                str(ipaddress.IPv4Address(flows_s2[1]["remote_ip"])), flows_s2[1]["remote_port"],
                WAN_IP_STR, encode_wan_port(flows_s2[1]["idx"], 0), bytes([0x60 + k]) * 256, ttl=64,
            )
            for k in range(8)
        ]
        sc_slot = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "sdio_chip_profile": 1,
            "sdio_init_credits": 32,
            "sdio_reserved_credits": 2,
            "sdio_max_frames": 1,
            "clients": clients_s2,
            "static_rules": make_static_rules(16),
            "flows": flows_s2,
            "ul_aggregates": [],
            "dl_batches": [
                {
                    "batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1,
                    "l3_hex": [usb_pkt.hex()] + [p.hex() for p in sdio_pkts_8],
                }
            ],
        }
        res_slot = run_vp_sdio(vp_bin, elf, sc_slot, out_dir, f"golden_p02_slot_{opt}", irq_mode="irq")
        assert res_slot["lifecycle_ok"] and res_slot["dl_count_ok"] and not res_slot["tx_slot_err"]
        usb_txcs = [t for t in res_slot["tx_completions"] if t["egress_port"] == DP_PORT_USB_RNDIS]
        sdio_txcs = [t for t in res_slot["tx_completions"] if t["egress_port"] == DP_PORT_WIFI_SDIO]
        assert len(usb_txcs) == 1 and len(sdio_txcs) == 8
        usb_dec2 = decode_rndis_rx_aggregate(bytes.fromhex(usb_txcs[0]["wire_hex"]))
        assert usb_dec2.error_offset is None and len(usb_dec2.frames) == 1
        assert usb_dec2.frames[0].l3_bytes == expected_dnat(
            usb_pkt, str(ipaddress.IPv4Address(flows_s2[0]["lan_ip"])), flows_s2[0]["lan_port"]
        ), "P0-2 violated: USB TX slot was overwritten!"
        got_sdio_8 = []
        for t in sdio_txcs:
            d = decode_sdio_tx_adma_aggregate(bytes.fromhex(t["wire_hex"]), profile="aic_d40l_adma")
            assert d.error_offset is None and len(d.frames) == 1
            got_sdio_8.append(d.frames[0].l3_bytes)
        exp_sdio_8 = [
            expected_dnat(p, str(ipaddress.IPv4Address(flows_s2[1]["lan_ip"])), flows_s2[1]["lan_port"])
            for p in sdio_pkts_8
        ]
        assert got_sdio_8 == exp_sdio_8, "P0-2 SDIO frames mismatch"
        print(
            f"[SDIO Golden] P0-2 Shared TX Slot (1 USB + 8 SDIO) (-{opt}): "
            f"slot_stalls={res_slot['fw_counters']['fw_tx_slot_stalls']} tx_slot_err=False PASS"
        )

        # ---- 1G (P2): True 136-descriptor ADMA hardware boundary split (70 x 64B -> 67 + 3) ----
        dl_70 = [
            tcp_packet(rem_ip_str, rem_port, WAN_IP_STR, wan_port_100, bytes([(0x20 + k) & 0xFF]) * 24, ttl=64)
            for k in range(70)
        ]
        sc_adma = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "sdio_chip_profile": 1,
            "sdio_init_credits": 128,
            "sdio_reserved_credits": 2,
            "sdio_max_frames": 128,
            "sdio_adma_max_descs": 136,
            "clients": clients,
            "static_rules": make_static_rules(16),
            "flows": flows,
            "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [p.hex() for p in dl_70]}
            ],
        }
        res_adma = run_vp_sdio(vp_bin, elf, sc_adma, out_dir, f"golden_p2_adma_{opt}", irq_mode="wfi")
        assert res_adma["lifecycle_ok"] and res_adma["dl_count_ok"]
        assert res_adma["fw_counters"]["fw_sdio_tx_splits"] == 1
        assert [t["frame_count"] for t in res_adma["tx_completions"]] == [67, 3]
        assert res_adma["tx_completions"][0]["adma_descs"] == 135
        assert res_adma["tx_completions"][1]["adma_descs"] == 7
        got_70 = []
        for t in res_adma["tx_completions"]:
            d = decode_sdio_tx_adma_aggregate(bytes.fromhex(t["wire_hex"]), profile="aic_d40l_adma")
            assert d.error_offset is None
            got_70.extend(f.l3_bytes for f in d.frames)
        assert got_70 == [expected_dnat(p, lan_ip_str, lan_port) for p in dl_70]
        print(
            f"[SDIO Golden] P2 Pure ADMA 136-Desc Split (70x64B -> 67+3) (-{opt}): "
            f"descs={[t['adma_descs'] for t in res_adma['tx_completions']]} PASS"
        )

        # ---- 1H (P1-4): DMA2 fault injection on SDIO tail-pad & Pure L3 DL ----
        # Single 64 B SDIO DL frame: dma2 #1 = hdr_fetch(64 B), dma2 #2 = seg1(36+64=100 B), dma2 #3 = tail-pad chunk 1!
        sc_fi_sdio = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "sdio_chip_profile": 1,
            "inject_dma2_err_nth": 3,
            "clients": clients,
            "static_rules": make_static_rules(16),
            "flows": flows,
            "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [dl_64.hex()]}
            ],
        }
        res_fi_sdio = run_vp_sdio(vp_bin, elf, sc_fi_sdio, out_dir, f"golden_p14_sdio_{opt}", irq_mode="wfi")
        assert res_fi_sdio["lifecycle_ok"] and res_fi_sdio["dl_count_ok"]
        assert res_fi_sdio["fw_counters"]["fw_dma_err_count"] == 1
        assert res_fi_sdio["fw_counters"]["fw_tx_aborts"] == 1
        assert len(res_fi_sdio["tx_completions"]) == 0, "P1-4: aborted SDIO TX must not be published"

        # Pure L3 DL frame: dma2 #1 = hdr_fetch, dma2 #2 = Pure L3 write -> fail #2
        clients_l3, flows_l3 = _make_flow_setup([DP_PORT_PURE_L3], n_flows=1)
        dl_l3_one = tcp_packet(
            str(ipaddress.IPv4Address(flows_l3[0]["remote_ip"])), flows_l3[0]["remote_port"],
            WAN_IP_STR, encode_wan_port(flows_l3[0]["idx"], 0), b"L" * 100, ttl=64,
        )
        sc_fi_l3 = {
            "wan_ip": WAN_IP,
            "dtd_depth": 4,
            "dtd_us": 3.0,
            "inject_dma2_err_nth": 2,
            "clients": clients_l3,
            "static_rules": make_static_rules(16),
            "flows": flows_l3,
            "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [dl_l3_one.hex()]}
            ],
        }
        res_fi_l3 = run_vp_sdio(vp_bin, elf, sc_fi_l3, out_dir, f"golden_p14_l3_{opt}", irq_mode="wfi")
        assert res_fi_l3["lifecycle_ok"] and res_fi_l3["dl_count_ok"]
        assert res_fi_l3["fw_counters"]["fw_dma_err_count"] == 1
        assert res_fi_l3["frame_completions"][0]["action_code"] == 14  # SDI1_ACT_DMA_ERR
        assert len(res_fi_l3["tx_completions"]) == 0
        print(f"[SDIO Golden] P1-4 DMA2 Fault Injection (SDIO tail-pad abort + Pure L3 err) (-{opt}): PASS")

    # ---- 1I (P1-2): Causal TCP seq/ack & causal first-frame timer guard ----
    sc_caus = generate_traffic_scenario("T1", [DP_PORT_WIFI_SDIO] * 4, agg_window_us=50.0, duration_ms=4.0)
    # Verify causal first-frame timer: for every DL batch with <24 frames and <14800 est bytes that didn't hit byte limit,
    # arrival_us >= frame_arrivals_us[0] + 50.0 when next batch starts > t0 + 50.0
    dl_b = sc_caus["dl_batches"]
    timed_out_checked = 0
    for idx in range(len(dl_b) - 1):
        fa = dl_b[idx]["frame_arrivals_us"]
        nxt_t0 = dl_b[idx + 1]["frame_arrivals_us"][0]
        if (nxt_t0 - fa[0]) > 50.0:
            assert dl_b[idx]["arrival_us"] >= round(fa[0] + 50.0, 3) - 1e-3, (
                f"P1-2 early timer fire: arr={dl_b[idx]['arrival_us']} < t0+50={fa[0]+50.0}"
            )
            timed_out_checked += 1
    assert timed_out_checked > 0, "P1-2 expected at least one timeout-closed DL batch"

    # Verify causal TCP ACK ordering on T1: UL ACK ack_num must never exceed previously sent DL seq+len on same flow
    ev_all: list[tuple[float, str, bytes]] = []
    for b in sc_caus["dl_batches"]:
        for ts, hx in zip(b["frame_arrivals_us"], b["l3_hex"]):
            ev_all.append((ts, "dl", bytes.fromhex(hx)))
    for a in sc_caus["ul_aggregates"]:
        from sdio_models import decode_sdio_rx_aggregate
        dec = decode_sdio_rx_aggregate(bytes.fromhex(a["wire_hex"]))
        for ts, f in zip(a["frame_arrivals_us"], dec.frames):
            ev_all.append((ts, "ul", f.l3_bytes))
    ev_all.sort(key=lambda x: (x[0], 0 if len(x[2]) > 40 else 1))
    wan_port_to_fidx = {encode_wan_port(fl["idx"], fl["port_gen"]): fl["idx"] for fl in sc_caus["flows"]}
    seen_dl_end: dict[int, int] = {}
    seen_ul_end: dict[int, int] = {}
    ack_checked = 0
    for ts, d, pkt in ev_all:
        sport, dport, seq, ack = struct.unpack_from("!HHII", pkt, 20)
        plen = len(pkt) - 40
        if d == "dl":
            fidx = wan_port_to_fidx[dport]
            if plen > 0:
                seen_dl_end[fidx] = seq + plen
            else:
                assert fidx in seen_ul_end and ack <= seen_ul_end[fidx], "P1-2 non-causal DL ACK!"
                ack_checked += 1
        else:
            # sport is lan_port = 40000 + fi -> flow idx = 100 + fi
            fidx = 100 + (sport - 40000)
            if plen > 0:
                seen_ul_end[fidx] = seq + plen
            else:
                assert fidx in seen_dl_end and ack <= seen_dl_end[fidx], "P1-2 non-causal UL ACK!"
                ack_checked += 1
    assert ack_checked > 0
    print(f"[SDIO Golden] P1-2 Causal TCP ACK ({ack_checked} ACKs) + First-Frame Timer ({timed_out_checked} timeout batches): PASS")

    # ---- Patch 2 Guards (2A..2F) ----
    # 2A. P0-1: Migrate V0.9.2 15-packet Smoke into SDI1 across USB, SDIO, Pure L3 (-O2 & -Os)
    smoke_flows_raw, smoke_srules_raw, smoke_pkts, smoke_exp = build_smoke_scenario()
    for opt in opts:
        elf = build_sdio_fw(out_dir, opt=opt)
        for port_id, port_tag in ((DP_PORT_USB_RNDIS, "usb"), (DP_PORT_WIFI_SDIO, "sdio"), (DP_PORT_PURE_L3, "l3")):
            s_clients = [
                {"idx": 0, "lan_ip": ip_u32("192.168.1.12"), "lan_mac": "020000000010", "client_gen": 1, "flags": 1, "dst_port": port_id},
                {"idx": 1, "lan_ip": ip_u32("192.168.1.13"), "lan_mac": "020000000011", "client_gen": 1, "flags": 1, "dst_port": port_id},
            ]
            s_flows = [
                {
                    "idx": f[0],
                    "proto": 1 if f[6] == 6 else 2,
                    "client_idx": 0 if f[2] == "192.168.1.12" else 1,
                    "client_gen": 1,
                    "port_gen": f[1],
                    "lan_ip": ip_u32(f[2]),
                    "remote_ip": ip_u32(f[4]),
                    "lan_port": f[3],
                    "remote_port": f[5],
                }
                for f in smoke_flows_raw
            ]
            s_rules = [
                {
                    "wan_port": r[0],
                    "lan_port": r[1],
                    "proto": 1 if r[3] == 6 else 2,
                    "client_idx": r[2],
                    "flags": 1,
                }
                for r in smoke_srules_raw
            ]
            ul_aggs_sm = []
            dl_l3s_sm = []
            ul_exp_by_fid = {}
            dl_exp_list = []
            for p_idx, (pkt_ev, exp_ev) in enumerate(zip(smoke_pkts, smoke_exp)):
                d_char, arr_us, raw_bytes = pkt_ev
                _ed, exp_act, exp_l3 = exp_ev
                if d_char == "U":
                    l3_b = raw_bytes[14:]
                    if port_id == DP_PORT_USB_RNDIS:
                        wire = pack_rndis_rx_aggregate([raw_bytes]).wire_bytes
                    elif port_id == DP_PORT_WIFI_SDIO:
                        wire = _pack_sdio_rx_l3_list([l3_b], qos=True, sec_hdr_len=8)
                    else:
                        wire = _pack_pure_l3_list([l3_b])
                    ul_aggs_sm.append({
                        "batch_id": len(ul_aggs_sm),
                        "arrival_us": float(arr_us),
                        "first_frame_id": p_idx,
                        "expected_frames": 1,
                        "now_tick": 1,
                        "src_port": port_id,
                        "wire_hex": wire.hex(),
                    })
                    ul_exp_by_fid[p_idx] = (exp_act, exp_l3)
                else:
                    l3_b = raw_bytes
                    dl_l3s_sm.append((p_idx, l3_b, exp_act, exp_l3))
                    dl_exp_list.append((p_idx, exp_act, exp_l3))

            dl_batches_sm = [
                {
                    "batch_id": bi,
                    "arrival_us": 50.0 + bi * 20.0,
                    "first_frame_id": p_idx,
                    "now_tick": 1,
                    "l3_hex": [l3_b.hex()],
                }
                for bi, (p_idx, l3_b, _, _) in enumerate(dl_l3s_sm)
            ]
            sc_sm = {
                "wan_ip": WAN_IP,
                "dtd_depth": 4,
                "dtd_us": 3.0,
                "sdio_chip_profile": 1,
                "sdio_rate_mb_s": 50.0,
                "sdio_init_credits": 32,
                "sdio_reserved_credits": 2,
                "clients": s_clients,
                "static_rules": s_rules,
                "flows": s_flows,
                "ul_aggregates": ul_aggs_sm,
                "dl_batches": dl_batches_sm,
            }
            res_sm = run_vp_sdio(vp_bin, elf, sc_sm, out_dir, f"p2_smoke_{port_tag}_{opt}", irq_mode="irq", tick_us=1000.0, bg_cycles=2000)
            assert res_sm["lifecycle_ok"] and res_sm["ul_count_ok"] and res_sm["dl_count_ok"]
            assert res_sm["dl_fwd_frames"] == 6, f"Expected 6 DL forwarded frames on {port_tag}/{opt}, got {res_sm['dl_fwd_frames']}"
            comp_by_fid = {c["frame_id"]: c for c in res_sm["frame_completions"]}
            # Pkts 11, 12, 15 (0-based indices 10, 11, 14) must be SDI1_ACT_PUNT_HEADER (13)
            for bad_fid in (10, 11, 14):
                assert comp_by_fid[bad_fid]["action_code"] == 13, (
                    f"Smoke pkt {bad_fid+1} on {port_tag}/{opt}: expected PUNT_HEADER(13), got {comp_by_fid[bad_fid]['action_code']}"
                )
            # Verify forwarded UL L3 byte-for-byte
            for u_fid, (u_act, u_l3) in ul_exp_by_fid.items():
                if u_l3:
                    assert bytes.fromhex(res_sm["dtd_l3_hex"][str(u_fid)]) == u_l3
            # Verify forwarded DL L3 byte-for-byte
            dl_expected_fwd = [exp_l3 for _, exp_act, exp_l3 in dl_exp_list if exp_l3]
            dl_actual_fwd = []
            for tc in res_sm["tx_completions"]:
                raw_tx = bytes.fromhex(tc["wire_hex"])
                if port_id == DP_PORT_WIFI_SDIO:
                    dec = decode_sdio_tx_adma_aggregate(raw_tx[:tc["valid_bytes"]], profile="aic_d40l_adma")
                    dl_actual_fwd.extend([f.l3_bytes for f in dec.frames])
                elif port_id == DP_PORT_USB_RNDIS:
                    dec = decode_rndis_rx_aggregate(raw_tx[:tc["valid_bytes"]])
                    dl_actual_fwd.extend([f.eth_bytes[14:] for f in dec.frames])
                else:
                    # Pure L3 slot holds raw L3 bytes
                    dl_actual_fwd.append(raw_tx[:len(dl_expected_fwd[len(dl_actual_fwd)])])
            assert dl_actual_fwd == dl_expected_fwd, f"Smoke DL L3 mismatch on {port_tag}/{opt}"
        print(f"[SDIO Golden] P2-2A V0.9.2 15-Pkt Smoke (USB/SDIO/L3, DL fwd=6, pkts 11/12/15 PUNT_HEADER) (-{opt}): PASS")

        # 2B. P0-2: Invalid client (flags=0 and client_gen mismatch) must punt UL & DL
        for inv_tag, c_flags, c_gen in (("flags0", 0, 1), ("gen_mismatch", 1, 7)):
            inv_clients, inv_flows = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=1)
            inv_clients[0]["flags"] = c_flags
            inv_clients[0]["client_gen"] = c_gen
            fl0 = inv_flows[0]
            wp0 = encode_wan_port(fl0["idx"], fl0["port_gen"])
            ul_p = tcp_packet("192.168.1.10", fl0["lan_port"], "198.51.100.10", fl0["remote_port"], b"U" * 40)
            dl_p = tcp_packet("198.51.100.10", fl0["remote_port"], WAN_IP_STR, wp0, b"D" * 40)
            dl_st = tcp_packet("198.51.100.10", 5555, WAN_IP_STR, 9000, b"S" * 40)
            sc_inv = {
                "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
                "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0,
                "clients": inv_clients,
                "static_rules": [{"wan_port": 9000, "lan_port": 8000, "proto": 1, "client_idx": 0, "flags": 1, "client_gen": 1}],
                "flows": inv_flows,
                "ul_aggregates": [{
                    "batch_id": 0, "arrival_us": 0.0, "first_frame_id": 0, "expected_frames": 1,
                    "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO,
                    "wire_hex": _pack_sdio_rx_l3_list([ul_p], qos=True, sec_hdr_len=8).hex(),
                }],
                "dl_batches": [{
                    "batch_id": 0, "arrival_us": 20.0, "first_frame_id": 10, "now_tick": 1,
                    "l3_hex": [dl_p.hex(), dl_st.hex()],
                }],
            }
            res_inv = run_vp_sdio(vp_bin, elf, sc_inv, out_dir, f"p2_inv_{inv_tag}_{opt}", irq_mode="irq")
            assert res_inv["lifecycle_ok"] and res_inv["ul_fwd_frames"] == 0 and res_inv["dl_fwd_frames"] == 0
            assert len(res_inv["frame_completions"]) == 3
            for c in res_inv["frame_completions"]:
                assert c["action_code"] == 16, f"Expected PUNT_CLIENT_GEN(16) for {inv_tag}/{opt}, got {c['action_code']}"
        print(f"[SDIO Golden] P2-2B Invalid Client UL+DL Dynamic+Static (flags=0 & client_gen mismatch -> PUNT_CLIENT_GEN) (-{opt}): PASS")

        # 2C. P1-1 & P1-3: Mid-batch DMA2 error hostid exact match + tail-pad abort unclosed_tx_reqs==0
        c_mid, f_mid = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=1)
        wp_mid = encode_wan_port(f_mid[0]["idx"], f_mid[0]["port_gen"])
        dl_3 = [tcp_packet("198.51.100.10", f_mid[0]["remote_port"], WAN_IP_STR, wp_mid, bytes([0x41 + i]) * 24) for i in range(3)]
        # Frame 0: hdr_fetch(1) + tx(2) -> DMA2 #1,#2; Frame 1: hdr_fetch(3) + tx(4) -> inject on #4 so frame 1 fails TX DMA2!
        sc_mid = {
            "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
            "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "inject_dma2_err_nth": 4,
            "clients": c_mid, "static_rules": [], "flows": f_mid,
            "ul_aggregates": [],
            "dl_batches": [{"batch_id": 0, "arrival_us": 0.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [p.hex() for p in dl_3]}],
        }
        res_mid = run_vp_sdio(vp_bin, elf, sc_mid, out_dir, f"p2_mid_dma2_{opt}", irq_mode="irq")
        assert res_mid["lifecycle_ok"] and not res_mid["hostid_err"]
        assert res_mid["unclosed_tx_reqs"] == 0
        assert res_mid["dl_fwd_frames"] == 2 and len(res_mid["tx_completions"]) == 1
        wire_hids = res_mid["tx_completions"][0]["hostids"]
        assert len(wire_hids) == 2 and wire_hids == res_mid["confirmed_hostids"], (
            f"hostid mismatch: wire={wire_hids}, cfm={res_mid['confirmed_hostids']}"
        )
        # Tail-pad abort closure check (inject on DMA2 #7 = 512B tail pad of 3-frame batch)
        sc_tail = dict(sc_mid, inject_dma2_err_nth=7)
        res_tail = run_vp_sdio(vp_bin, elf, sc_tail, out_dir, f"p2_tail_abort_{opt}", irq_mode="irq")
        assert res_tail["lifecycle_ok"] and res_tail["unclosed_tx_reqs"] == 0
        assert res_tail["fw_counters"]["fw_tx_aborts"] == 1 and res_tail["tx_aborted_batches"] == 1
        assert len(res_tail["tx_completions"]) == 0
        print(f"[SDIO Golden] P2-2C Mid-Batch hostid={wire_hids} Exact Match + Tail-Pad Abort Closure (-{opt}): PASS")

        # 2D. P1-2 / Patch 3 P1-1: Strict per-hostid RX 0x12 confirm (2 independent batches: hostid=1, hostid=2)
        sc_rx_base = {
            "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
            "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cfm_mode": "rx_0x12",
            "clients": c_mid, "static_rules": [], "flows": f_mid,
            "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 0.0,  "first_frame_id": 0, "now_tick": 1, "l3_hex": [dl_3[0].hex()]},
                {"batch_id": 1, "arrival_us": 40.0, "first_frame_id": 1, "now_tick": 1, "l3_hex": [dl_3[1].hex()]},
            ],
        }
        # 2D-1: No 0x12 -> confirmed=[], end_credits=30, lifecycle_ok=False
        res_rx0 = run_vp_sdio(vp_bin, elf, sc_rx_base, out_dir, f"p3_rx0_{opt}", irq_mode="irq", sim_us=600.0, allow_fail=True)
        assert res_rx0["stage2_cmd53_done_frames"] == 2 and res_rx0["confirmed_hostids"] == []
        assert res_rx0["end_sdio_free_credits"] == 30 and res_rx0["sdio_timer_cfm_batches"] == 0 and not res_rx0["lifecycle_ok"]

        # 2D-2: All-zero (12 B) + 1-byte zero -> rejected, confirmed=[], end_credits=30, lifecycle_ok=False
        wire_bad = pack_sdio_rx_aggregate([
            SdioRxBlockSpec(block_type=0x12, payload=b"\x00" * 12),
            SdioRxBlockSpec(block_type=0x12, payload=b"\x00"),
        ]).valid_bytes
        sc_rx_bad = dict(sc_rx_base, ul_aggregates=[{
            "batch_id": 0, "arrival_us": 120.0, "first_frame_id": 100, "expected_frames": 0,
            "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": wire_bad.hex(),
        }])
        res_rx_bad = run_vp_sdio(vp_bin, elf, sc_rx_bad, out_dir, f"p3_rxbad_{opt}", irq_mode="irq", sim_us=600.0, allow_fail=True)
        assert res_rx_bad["confirmed_hostids"] == [] and res_rx_bad["end_sdio_free_credits"] == 30
        assert res_rx_bad["sdio_cfm_malformed_msgs"] == 1 and res_rx_bad["sdio_cfm_unknown_hostids"] == 3
        assert not res_rx_bad["lifecycle_ok"]

        # 2D-3: Unknown hostid=99 + duplicate hostid=1 -> confirmed=[1], end_credits=31, unknown=1, dup=1, lifecycle_ok=False
        wire_dup = pack_sdio_rx_aggregate([
            SdioRxBlockSpec(block_type=0x12, payload=pack_sdio_tx_cfm_payload([99, 1])),
            SdioRxBlockSpec(block_type=0x12, payload=pack_sdio_tx_cfm_payload([1])),
        ]).valid_bytes
        sc_rx_dup = dict(sc_rx_base, ul_aggregates=[{
            "batch_id": 0, "arrival_us": 120.0, "first_frame_id": 100, "expected_frames": 0,
            "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": wire_dup.hex(),
        }])
        res_rx_dup = run_vp_sdio(vp_bin, elf, sc_rx_dup, out_dir, f"p3_rxdup_{opt}", irq_mode="irq", sim_us=600.0, allow_fail=True)
        assert res_rx_dup["confirmed_hostids"] == [1] and res_rx_dup["end_sdio_free_credits"] == 31
        assert res_rx_dup["sdio_cfm_unknown_hostids"] == 1 and res_rx_dup["sdio_cfm_dup_hostids"] == 1
        assert not res_rx_dup["lifecycle_ok"]

        # 2D-4: Out-of-order confirm [2] then [1] -> confirmed=[2, 1], end_credits=32, lifecycle_ok=True
        wire_ooo_2 = pack_sdio_rx_aggregate([SdioRxBlockSpec(block_type=0x12, payload=pack_sdio_tx_cfm_payload([2]))]).valid_bytes
        wire_ooo_1 = pack_sdio_rx_aggregate([SdioRxBlockSpec(block_type=0x12, payload=pack_sdio_tx_cfm_payload([1]))]).valid_bytes
        sc_rx_ooo = dict(sc_rx_base, ul_aggregates=[
            {"batch_id": 0, "arrival_us": 120.0, "first_frame_id": 100, "expected_frames": 0,
             "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": wire_ooo_2.hex()},
            {"batch_id": 1, "arrival_us": 160.0, "first_frame_id": 100, "expected_frames": 0,
             "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": wire_ooo_1.hex()},
        ])
        res_rx_ooo = run_vp_sdio(vp_bin, elf, sc_rx_ooo, out_dir, f"p3_rxooo_{opt}", irq_mode="irq", sim_us=2000.0)
        assert res_rx_ooo["lifecycle_ok"] and res_rx_ooo["confirmed_hostids"] == [2, 1]
        assert res_rx_ooo["end_sdio_free_credits"] == 32 and res_rx_ooo["stage3_tx_cfm_done_batches"] == 2
        assert res_rx_ooo["sdio_rx_0x12_cfm_msgs"] == 2 and res_rx_ooo["sdio_timer_cfm_batches"] == 0
        print(f"[SDIO Golden] P3-2D Strict Per-Hostid RX 0x12 (Zero/1B/Unknown/Dup Rejected + OOO [2,1] OK) (-{opt}): PASS")

        # 2G. Patch 3 P1-3: Post-egress control responses must not inflate egress-window bus utilization
        sc_bus_base = {
            "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
            "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0,
            "clients": c_mid, "static_rules": [], "flows": f_mid,
            "ul_aggregates": [],
            "dl_batches": [
                {"batch_id": 0, "arrival_us": 0.0,  "first_frame_id": 0, "now_tick": 1, "l3_hex": [dl_3[0].hex()]},
                {"batch_id": 1, "arrival_us": 40.0, "first_frame_id": 1, "now_tick": 1, "l3_hex": [dl_3[1].hex()]},
            ],
        }
        res_bus0 = run_vp_sdio(vp_bin, elf, sc_bus_base, out_dir, f"p3_bus0_{opt}", irq_mode="irq")
        wire_ctrl = pack_sdio_rx_aggregate([SdioRxBlockSpec(block_type=0x11, payload=b"\x01\x02\x03\x04")]).valid_bytes
        sc_bus_ctrl = dict(sc_bus_base, ul_aggregates=[
            {"batch_id": 0, "arrival_us": 200.0, "first_frame_id": 100, "expected_frames": 0,
             "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": wire_ctrl.hex()},
            {"batch_id": 1, "arrival_us": 240.0, "first_frame_id": 100, "expected_frames": 0,
             "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": wire_ctrl.hex()},
        ])
        res_bus1 = run_vp_sdio(vp_bin, elf, sc_bus_ctrl, out_dir, f"p3_bus1_{opt}", irq_mode="irq")
        assert res_bus0["lifecycle_ok"] and res_bus1["lifecycle_ok"]
        assert abs(res_bus1["egress_span_us"] - res_bus0["egress_span_us"]) < 1e-6
        assert abs(res_bus1["sdio_busy_us"] - res_bus0["sdio_busy_us"]) < 1e-6
        assert abs(res_bus1["sdio_busy_pct"] - res_bus0["sdio_busy_pct"]) < 1e-6
        assert res_bus1["sdio_total_busy_us"] > res_bus1["sdio_busy_us"] + 10.0
        print(
            f"[SDIO Golden] P3-2G Egress-Window Bus Util Invariance "
            f"(win={res_bus1['sdio_busy_us']:.2f}us/{res_bus1['sdio_busy_pct']:.2f}%, total={res_bus1['sdio_total_busy_us']:.2f}us) (-{opt}): PASS"
        )

        # 2E. P1-4 & P1-5: FW credit wait_us > 0 & separated egress/cpu/cfm_drain spans
        dl_8 = [tcp_packet("198.51.100.10", f_mid[0]["remote_port"], WAN_IP_STR, wp_mid, bytes([0x30 + i]) * 24) for i in range(8)]
        sc_cw = {
            "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
            "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0,
            "sdio_init_credits": 4, "sdio_reserved_credits": 2, "sdio_cfm_us": 25.0,
            "clients": c_mid, "static_rules": [], "flows": f_mid,
            "ul_aggregates": [],
            "dl_batches": [{"batch_id": 0, "arrival_us": 0.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [p.hex() for p in dl_8]}],
        }
        res_cw0 = run_vp_sdio(vp_bin, elf, sc_cw, out_dir, f"p2_cw0_{opt}", irq_mode="irq")
        assert res_cw0["lifecycle_ok"] and res_cw0["fw_counters"]["fw_sdio_credit_stalls"] >= 3
        assert res_cw0["fw_sdio_credit_wait_us"] > 0.0 and res_cw0["sdio_credit_wait_us"] >= res_cw0["fw_sdio_credit_wait_us"]
        assert res_cw0["cfm_drain_span_us"] > 0.0
        # Shift first-frame arrival by +125 us: egress_span_us must grow by ~125 us, cpu_span_us unchanged
        sc_cw125 = dict(sc_cw, dl_batches=[{"batch_id": 0, "arrival_us": 125.0, "first_frame_id": 0, "now_tick": 1, "l3_hex": [p.hex() for p in dl_8]}])
        res_cw125 = run_vp_sdio(vp_bin, elf, sc_cw125, out_dir, f"p2_cw125_{opt}", irq_mode="irq")
        assert res_cw125["lifecycle_ok"]
        eg_delta = res_cw125["egress_span_us"] - res_cw0["egress_span_us"]
        cpu_delta = abs(res_cw125["cpu_span_us"] - res_cw0["cpu_span_us"])
        assert eg_delta >= 120.0, f"Expected egress_span_us +125us, got delta={eg_delta:.2f}us"
        assert cpu_delta < 10.0, f"Expected cpu_span_us stable, got delta={cpu_delta:.2f}us"
        print(
            f"[SDIO Golden] P2-2E Credit Wait ({res_cw0['sdio_credit_wait_us']:.1f}us) & "
            f"3-Span Split (egress +{eg_delta:.1f}us, cpu_delta={cpu_delta:.1f}us, drain={res_cw0['cfm_drain_span_us']:.1f}us) (-{opt}): PASS"
        )

    # 2F. Regular T2 (4 users, 32 flows) & T3 (16 users, 128 flows) Suite 15 regression (-O2)
    elf_o2 = build_sdio_fw(out_dir, opt="O2")
    for prof_name, n_users, n_fl in (("T2", 4, 32), ("T3", 16, 128)):
        sc_prod = generate_traffic_scenario(
            prof_name, [DP_PORT_WIFI_SDIO] * n_users, agg_window_us=50.0,
            n_flows=n_fl, duration_ms=4.0, sdio_chip_profile=1, sec_hdr_len=8,
        )
        res_prod = run_vp_sdio(
            vp_bin, elf_o2, sc_prod, out_dir, f"p2_reg_{prof_name}",
            irq_mode="irq", sim_us=40000.0, tick_us=1000.0, bg_cycles=2000,
        )
        assert res_prod["lifecycle_ok"] and res_prod["ul_count_ok"] and res_prod["dl_count_ok"]
        assert res_prod["unclosed_tx_reqs"] == 0 and not res_prod["hostid_err"] and not res_prod["tx_slot_err"]
        print(
            f"[SDIO Golden] P2-2F {prof_name} ({n_users}u/{n_fl}f D40L 50us IRQ): "
            f"{res_prod['egress_total_mbps']:.2f} Mbps headroom={res_prod['cpu_headroom_pct']:.1f}% "
            f"ram={res_prod['hyperram_busy_pct']:.1f}% dl_p99={res_prod['dl_e2e_p99_us']:.1f}us PASS"
        )


def generate_traffic_scenario(
    profile: str,
    client_ports: list[int],
    agg_window_us: float = 50.0,
    n_flows: int = 16,
    duration_ms: float = 12.0,
    sdio_chip_profile: int = 1,
    sec_hdr_len: int = 8,
    seed: int = 20260952,
    dl_mbps_override: float | None = None,
    ul_mbps_override: float | None = None,
) -> dict:
    """Unified causal V0.9.5.1/V0.9.5.2 traffic generator with causal TCP seq/ack and first-frame timer."""
    _ = seed
    clients, flows = _make_flow_setup(client_ports, n_flows=n_flows)

    if profile in ("T1", "T1_ack1"):
        dl_mbps, ul_mbps = 220.0, 110.0
        ack_every = 2 if profile == "T1" else 1
    elif profile == "T2":
        dl_mbps, ul_mbps = 100.0, 75.0
        ack_every = 0
    elif profile == "T3":
        dl_mbps, ul_mbps = 80.0, 50.0
        ack_every = 0
    elif profile == "T4":
        dl_mbps, ul_mbps = 220.0, 110.0
        ack_every = 0
    else:
        raise ValueError(f"Unknown profile: {profile}")
    if dl_mbps_override is not None:
        dl_mbps = float(dl_mbps_override)
    if ul_mbps_override is not None:
        ul_mbps = float(ul_mbps_override)

    dur_us = duration_ms * 1000.0

    # Unified chronological schedule: (ts_us, prio, is_dl, fi, plen, seq_idx)
    sched: list[tuple[float, int, bool, int, int, int]] = []
    if profile in ("T1", "T1_ack1"):
        ack_term = 40.0 / ack_every
        dl_data_mbps = dl_mbps - ul_mbps * (ack_term / 1460.0)
        ul_data_mbps = ul_mbps - dl_mbps * (ack_term / 1460.0)
        dl_gap = (1460.0 * 8.0) / dl_data_mbps
        ul_gap = (1460.0 * 8.0) / ul_data_mbps

        dl_flow_cnt = [0] * n_flows
        ul_flow_cnt = [0] * n_flows
        seq_i = 0
        t = 10.0
        cnt = 0
        while t < dur_us:
            fi = cnt % n_flows
            sched.append((t, 0, True, fi, 1460, seq_i))
            seq_i += 1
            dl_flow_cnt[fi] += 1
            if (dl_flow_cnt[fi] % ack_every) == 0:
                sched.append((t + 1.0, 1, False, fi, 40, seq_i))
                seq_i += 1
            t += dl_gap
            cnt += 1

        t = 10.0
        cnt = 0
        while t < dur_us:
            fi = cnt % n_flows
            sched.append((t, 0, False, fi, 1460, seq_i))
            seq_i += 1
            ul_flow_cnt[fi] += 1
            if (ul_flow_cnt[fi] % ack_every) == 0:
                sched.append((t + 1.0, 1, True, fi, 40, seq_i))
                seq_i += 1
            t += ul_gap
            cnt += 1
    else:
        mix = [297] if profile == "T4" else [40, 220, 820, 1460, 1460]
        seq_i = 0
        t_ul = 10.0
        cnt = 0
        while t_ul < dur_us:
            plen = mix[cnt % len(mix)]
            sched.append((t_ul, 0, False, cnt % n_flows, plen, seq_i))
            seq_i += 1
            t_ul += (plen * 8.0) / ul_mbps
            cnt += 1
        t_dl = 10.0
        cnt = 0
        while t_dl < dur_us:
            plen = mix[cnt % len(mix)]
            sched.append((t_dl, 0, True, cnt % n_flows, plen, seq_i))
            seq_i += 1
            t_dl += (plen * 8.0) / dl_mbps
            cnt += 1

    # Single chronological walk guarantees causal TCP seq/ack across both directions
    sched.sort(key=lambda x: (x[0], x[1], x[5]))
    ul_seq = [1000 + fi * 100000 for fi in range(n_flows)]
    dl_seq = [5000 + fi * 100000 for fi in range(n_flows)]
    ul_events_by_port: dict[int, list[tuple[float, int, bytes]]] = {0: [], 1: [], 2: []}
    dl_events: list[tuple[float, int, bytes]] = []

    for idx_ev, (ts, _prio, is_dl, fi, plen, _sq) in enumerate(sched):
        fl = flows[fi]
        wp = encode_wan_port(fl["idx"], fl["port_gen"])
        pay = bytes([(idx_ev + 3) & 0xFF]) * max(0, plen - 40)
        if is_dl:
            pkt = tcp_packet(
                str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                WAN_IP_STR, wp, pay, ttl=64, seq=dl_seq[fi], ack=ul_seq[fi],
            )
            dl_seq[fi] += len(pay)
            dl_events.append((ts, idx_ev, pkt))
        else:
            pkt = tcp_packet(
                str(ipaddress.IPv4Address(fl["lan_ip"])), fl["lan_port"],
                str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                pay, ttl=64, seq=ul_seq[fi], ack=dl_seq[fi],
            )
            ul_seq[fi] += len(pay)
            ul_events_by_port[fl["dst_port"]].append((ts, idx_ev, pkt))

    ul_aggs = []
    ul_fid = 0
    ul_bid = 0
    for port in (DP_PORT_PURE_L3, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO):
        evs = ul_events_by_port[port]
        if not evs:
            continue
        if port == DP_PORT_PURE_L3 or agg_window_us <= 0.0:
            batches = [(ts, [(ts, fid, pkt)]) for ts, fid, pkt in evs]
        else:
            ovh = (60 + 26 + sec_hdr_len + 8 + 4) if port == DP_PORT_WIFI_SDIO else 64
            batches, _ = _dynamic_coalesce_events(
                evs, max_frames=24, max_bytes=14800, timeout_us=agg_window_us, overhead_per_frame=ovh,
            )
        for emit_t, grp in batches:
            l3s = [g[2] for g in grp]
            if port == DP_PORT_USB_RNDIS:
                wire = pack_rndis_rx_aggregate([eth_frame(x) for x in l3s]).wire_bytes
            elif port == DP_PORT_WIFI_SDIO:
                wire = _pack_sdio_rx_l3_list(l3s, qos=True, sec_hdr_len=sec_hdr_len)
            else:
                wire = _pack_pure_l3_list(l3s)
            ul_aggs.append({
                "batch_id": ul_bid,
                "arrival_us": round(emit_t, 3),
                "first_frame_id": ul_fid,
                "expected_frames": len(l3s),
                "now_tick": 1,
                "src_port": port,
                "wire_hex": wire.hex(),
                "frame_arrivals_us": [round(g[0], 3) for g in grp],
            })
            ul_fid += len(l3s)
            ul_bid += 1

    ul_aggs.sort(key=lambda x: x["arrival_us"])

    if agg_window_us <= 0.0:
        dl_grp_batches = [(ts, [(ts, fid, pkt)]) for ts, fid, pkt in dl_events]
    else:
        dl_grp_batches, _ = _dynamic_coalesce_events(
            dl_events, max_frames=24, max_bytes=14800, timeout_us=agg_window_us, overhead_per_frame=64,
        )
    dl_batches = []
    dl_fid = 100000
    for dl_bid, (emit_t, grp) in enumerate(dl_grp_batches):
        dl_batches.append({
            "batch_id": dl_bid,
            "arrival_us": round(emit_t, 3),
            "first_frame_id": dl_fid,
            "now_tick": 1,
            "l3_hex": [g[2].hex() for g in grp],
            "frame_arrivals_us": [round(g[0], 3) for g in grp],
        })
        dl_fid += len(grp)

    return {
        "wan_ip": WAN_IP,
        "dtd_depth": 4,
        "dtd_us": 3.0,
        "sdio_chip_profile": sdio_chip_profile,
        "sdio_rate_mb_s": 25.0 if sdio_chip_profile == 0 else 50.0,
        "sdio_cmd53_us": 3.0,
        "sdio_cfm_us": 15.0,
        "sdio_init_credits": 32,
        "sdio_reserved_credits": 2,
        "sdio_max_frames": 24,
        "sdio_adma_max_descs": 136,
        "usb_rate_mb_s": 48.0,
        "usb_setup_us": 2.0,
        "clients": clients,
        "static_rules": make_static_rules(16),
        "flows": flows,
        "ul_aggregates": ul_aggs,
        "dl_batches": dl_batches,
    }


def _row_summary(name: str, r: dict) -> dict:
    return {
        "name": name,
        "frames": r["total_frames"],
        "egress_ul_mbps": round(r["egress_ul_mbps"], 2),
        "egress_dl_usb_mbps": round(r["egress_dl_usb_mbps"], 2),
        "egress_dl_sdio_mbps": round(r["egress_dl_sdio_mbps"], 2),
        "egress_dl_mbps": round(r["egress_dl_mbps"], 2),
        "egress_total_mbps": round(r["egress_total_mbps"], 2),
        "cpu_headroom_pct": round(r["cpu_headroom_pct"], 2),
        "cyc_per_frame": round(r["phase_cycles_per_frame"]["total"], 1),
        "usb_busy_pct": round(r["usb_busy_pct"], 2),
        "sdio_busy_pct": round(r["sdio_busy_pct"], 2),
        "dma_busy_pct": round(r["dma_busy_pct"], 2),
        "ram_busy_pct": round(r["hyperram_busy_pct"], 2),
        "if_ram_busy_pct": round(r["hyperram_if_dma_busy_pct"], 2),
        "usb_eff_pct": round(r["usb_eff_pct"], 2),
        "sdio_eff_pct": round(r["sdio_eff_pct"], 2),
        "sdio_block_eff_pct": round(r["sdio_block_eff_pct"], 2),
        "sdio_bus_mb_s": round(r["sdio_bus_mb_s"], 2),
        "ul_e2e_p99_us": round(r["ul_e2e_p99_us"], 1),
        "dl_e2e_p99_us": round(r["dl_e2e_p99_us"], 1),
        "dl_e2e_p999_us": round(r["dl_e2e_p999_us"], 1),
        "sdio_q_wait_us": round(r["sdio_queue_wait_us"], 1),
        "sdio_cred_wait_us": round(r["sdio_credit_wait_us"], 1),
        "lifecycle_ok": r["lifecycle_ok"],
    }


def run_paths_mode(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int
) -> list[dict]:
    elf = build_sdio_fw(out_dir, opt="O2")
    rows = []
    configs = [
        ("T1_pure_l3",       "T1", [DP_PORT_PURE_L3] * 4, 1),
        ("T1_usb_only",      "T1", [DP_PORT_USB_RNDIS] * 4, 1),
        ("T1_sdio_dw_only",  "T1", [DP_PORT_WIFI_SDIO] * 4, 0),
        ("T1_sdio_d40l_only","T1", [DP_PORT_WIFI_SDIO] * 4, 1),
        ("T1_dual50_dw",     "T1", [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], 0),
        ("T1_dual50_d40l",   "T1", [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], 1),
        ("T2_pure_l3",       "T2", [DP_PORT_PURE_L3] * 4, 1),
        ("T2_usb_only",      "T2", [DP_PORT_USB_RNDIS] * 4, 1),
        ("T2_sdio_dw_only",  "T2", [DP_PORT_WIFI_SDIO] * 4, 0),
        ("T2_sdio_d40l_only","T2", [DP_PORT_WIFI_SDIO] * 4, 1),
        ("T2_dual50_dw",     "T2", [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], 0),
    ]
    print(f"\n=== V0.9.5.2 Patch 2 Four-Path Comparison (50 us agg, irq={irq_mode}, tick={tick_us}us, sec={sec_hdr_len}B) ===")
    print(f"{'Case':<19} {'EgressMbps':>10} {'UL/DL':>13} {'Headrm%':>8} {'USB%':>6} {'SDIO%':>6} {'DMA%':>6} {'RAM%':>6} {'DL_P99us':>9}")
    for name, prof, ports, chip in configs:
        sc = generate_traffic_scenario(
            prof, ports, agg_window_us=50.0, duration_ms=duration_ms,
            sdio_chip_profile=chip, sec_hdr_len=sec_hdr_len,
        )
        res = run_vp_sdio(
            vp_bin, elf, sc, out_dir, name, irq_mode=irq_mode,
            sim_us=duration_ms * 1000.0 * 4.0, tick_us=tick_us, bg_cycles=bg_cycles,
        )
        assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"]
        s = _row_summary(name, res)
        rows.append(s)
        print(
            f"{name:<19} {s['egress_total_mbps']:>10.2f} "
            f"{s['egress_ul_mbps']:>6.1f}/{s['egress_dl_mbps']:<6.1f} "
            f"{s['cpu_headroom_pct']:>7.2f}% {s['usb_busy_pct']:>5.1f}% {s['sdio_busy_pct']:>5.1f}% "
            f"{s['dma_busy_pct']:>5.1f}% {s['ram_busy_pct']:>5.1f}% {s['dl_e2e_p99_us']:>8.1f}"
        )
    return rows


def run_split_sweep(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int
) -> list[dict]:
    elf = build_sdio_fw(out_dir, opt="O2")
    rows = []
    splits = [
        ("25_75",   [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_WIFI_SDIO, DP_PORT_WIFI_SDIO]),
        ("50_50",   [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO]),
        ("625_375", [DP_PORT_USB_RNDIS] * 5 + [DP_PORT_WIFI_SDIO] * 3),
        ("75_25",   [DP_PORT_USB_RNDIS, DP_PORT_USB_RNDIS, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO]),
    ]
    print(f"\n=== V0.9.5.2 Patch 2 Dual-Interface Split Sweep (T1 330 Mbps, 50 us agg, irq={irq_mode}) ===")
    print(f"{'Case':<19} {'EgressMbps':>10} {'DL_USB':>7} {'DL_SDIO':>8} {'Headrm%':>8} {'USB%':>6} {'SDIO%':>6} {'RAM%':>6} {'DL_P99us':>9}")
    for chip_id, chip_tag in ((0, "DW"), (1, "D40L")):
        for ratio_tag, ports in splits:
            name = f"T1_{chip_tag}_{ratio_tag}"
            sc = generate_traffic_scenario(
                "T1", ports, agg_window_us=50.0, duration_ms=duration_ms,
                sdio_chip_profile=chip_id, sec_hdr_len=sec_hdr_len,
            )
            res = run_vp_sdio(
                vp_bin, elf, sc, out_dir, name, irq_mode=irq_mode,
                sim_us=duration_ms * 1000.0 * 4.0, tick_us=tick_us, bg_cycles=bg_cycles,
            )
            assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"]
            s = _row_summary(name, res)
            rows.append(s)
            print(
                f"{name:<19} {s['egress_total_mbps']:>10.2f} {s['egress_dl_usb_mbps']:>7.1f} "
                f"{s['egress_dl_sdio_mbps']:>8.1f} {s['cpu_headroom_pct']:>7.2f}% "
                f"{s['usb_busy_pct']:>5.1f}% {s['sdio_busy_pct']:>5.1f}% {s['ram_busy_pct']:>5.1f}% "
                f"{s['dl_e2e_p99_us']:>8.1f}"
            )
    return rows


def run_timer_sweep(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int
) -> list[dict]:
    elf = build_sdio_fw(out_dir, opt="O2")
    rows = []
    timers = [0.0, 50.0, 125.0, 150.0, 500.0]
    cases = [
        ("T1_D40L_only", "T1", [DP_PORT_WIFI_SDIO] * 4, 1),
        ("T1_DW_only",   "T1", [DP_PORT_WIFI_SDIO] * 4, 0),
        ("T2_DW_only",   "T2", [DP_PORT_WIFI_SDIO] * 4, 0),
    ]
    print(f"\n=== V0.9.5.2 Patch 2 Aggregation Timer Sweep (0/50/125/150/500 us, irq={irq_mode}) ===")
    print(f"{'Case':<22} {'EgressMbps':>10} {'BusMB/s':>8} {'Eff%':>6} {'BlkEff%':>8} {'SDIO%':>6} {'RAM%':>6} {'Headrm%':>8} {'DL_P99':>8} {'DL_P999':>8}")
    for ctag, prof, ports, chip in cases:
        for w_us in timers:
            name = f"{ctag}_{int(w_us)}us"
            sc = generate_traffic_scenario(
                prof, ports, agg_window_us=w_us, duration_ms=duration_ms,
                sdio_chip_profile=chip, sec_hdr_len=sec_hdr_len,
            )
            res = run_vp_sdio(
                vp_bin, elf, sc, out_dir, name, irq_mode=irq_mode,
                sim_us=duration_ms * 1000.0 * 4.0, tick_us=tick_us, bg_cycles=bg_cycles,
            )
            assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"]
            s = _row_summary(name, res)
            rows.append(s)
            print(
                f"{name:<22} {s['egress_total_mbps']:>10.2f} {s['sdio_bus_mb_s']:>8.2f} "
                f"{s['sdio_eff_pct']:>5.1f}% {s['sdio_block_eff_pct']:>7.1f}% "
                f"{s['sdio_busy_pct']:>5.1f}% {s['ram_busy_pct']:>5.1f}% {s['cpu_headroom_pct']:>7.2f}% "
                f"{s['dl_e2e_p99_us']:>8.1f} {s['dl_e2e_p999_us']:>8.1f}"
            )
    return rows



def run_v0953_guard(vp_bin: Path, out_dir: Path) -> None:
    """V0.9.5.3 Guard Suite (Suite 16):
    - 3A: P2 Unified Egress-Window Resource Invariance (sdio_busy_pct, sdio_bus_mb_s, hyperram_busy_pct, hyperram_if_dma_busy_pct)
    - 3B: P0 Real SDIO Timing Breakdown + Real In-Band 0x12 RX Confirm Injection
    - 3C: P1 sync_dma2 (0) vs async_dma2 (1) vs hw_sg (2) Byte-for-Byte Parity + Mid-Batch Fault Recovery (-O2 & -Os)
    - 3D: P1 Product-Grade Steady-State Acceptance (T1/T1_ack1/T2/T3/T4/DW)
    """
    elf_o2 = build_sdio_fw(out_dir, opt="O2")
    elf_os = build_sdio_fw(out_dir, opt="Os")

    # ---- Guard 3A: P2 Full Unified Resource Window Invariance ----
    clients_w, flows_w = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=2)
    dl_w = [
        tcp_packet(
            str(ipaddress.IPv4Address(flows_w[i]["remote_ip"])), flows_w[i]["remote_port"],
            WAN_IP_STR, encode_wan_port(flows_w[i]["idx"], flows_w[i]["port_gen"]),
            bytes([0x50 + i]) * 180, ttl=64,
        ).hex()
        for i in range(2)
    ]
    base_3a = {
        "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
        "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 3.0,
        "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
        "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
        "sdio_cfm_mode": "timer",
        "clients": clients_w, "static_rules": [], "flows": flows_w,
        "ul_aggregates": [],
        "dl_batches": [
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 2000, "now_tick": 1, "l3_hex": dl_w},
        ],
    }
    res_3a_base = run_vp_sdio(vp_bin, elf_o2, base_3a, out_dir, "v0953_3a_base", irq_mode="wfi")
    msg_ctrl = pack_sdio_rx_aggregate([SdioRxBlockSpec(block_type=0x11, payload=b"\x01\x02\x03\x04")]).valid_bytes
    extra_3a = json.loads(json.dumps(base_3a))
    extra_3a["ul_aggregates"] = [
        {"batch_id": 1, "arrival_us": 250.0, "first_frame_id": 10, "expected_frames": 0,
         "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": msg_ctrl.hex()},
        {"batch_id": 2, "arrival_us": 350.0, "first_frame_id": 20, "expected_frames": 0,
         "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": msg_ctrl.hex()},
    ]
    res_3a_extra = run_vp_sdio(vp_bin, elf_o2, extra_3a, out_dir, "v0953_3a_extra", irq_mode="wfi")
    for k in ("sdio_busy_pct", "sdio_bus_mb_s", "hyperram_busy_pct", "hyperram_if_dma_busy_pct", "egress_span_us"):
        diff = abs(res_3a_base[k] - res_3a_extra[k])
        assert diff < 1e-6, f"Guard 3A failed: {k} drifted {res_3a_base[k]} -> {res_3a_extra[k]}"
    assert res_3a_extra["sdio_total_busy_us"] > res_3a_base["sdio_total_busy_us"]
    assert res_3a_extra["hyperram_total_busy_us"] > res_3a_base["hyperram_total_busy_us"]
    assert res_3a_extra["sdio_total_bus_mb_s"] > res_3a_extra["sdio_bus_mb_s"]
    print(
        f"[V0.9.5.3 3A] P2 Unified Window Invariance PASS: "
        f"sdio_busy={res_3a_base['sdio_busy_pct']:.2f}% sdio_mb_s={res_3a_base['sdio_bus_mb_s']:.2f} "
        f"ram={res_3a_base['hyperram_busy_pct']:.2f}% if_ram={res_3a_base['hyperram_if_dma_busy_pct']:.2f}% "
        f"(total_ram {res_3a_base['hyperram_total_busy_us']:.2f}->{res_3a_extra['hyperram_total_busy_us']:.2f}us)"
    )

    # ---- Guard 3B: P0 Real SDIO Timing Breakdown + Real In-Band 0x12 Confirm Injection ----
    sc_3b = generate_traffic_scenario(
        "T2", [DP_PORT_WIFI_SDIO] * 4, agg_window_us=125.0, n_flows=16, duration_ms=4.0, sdio_chip_profile=1,
    )
    sc_3b.update({
        "sdio_cmd53_us": 5.0,
        "sdio_block_gap_us": 0.3,
        "sdio_turnaround_us": 3.0,
        "sdio_chip_sched_us": 4.0,
        "sdio_cfm_mode": "rx_0x12",
        "sdio_rx_0x12_inject": True,
    })
    res_3b = run_vp_sdio(vp_bin, elf_o2, sc_3b, out_dir, "v0953_3b_cal_0x12", irq_mode="irq", sim_us=30000.0)
    assert res_3b["abi_ok"] and res_3b["sim_done"] and res_3b["ul_count_ok"] and res_3b["dl_count_ok"] and res_3b["lifecycle_ok"]
    tb = res_3b["sdio_timing_breakdown"]
    sum_parts = tb["cmd_us"] + tb["gap_us"] + tb["sched_us"] + tb["turnaround_us"] + tb["data_us"]
    assert abs(sum_parts - res_3b["sdio_total_busy_us"]) < 1e-3, f"Timing sum mismatch: {sum_parts} vs {res_3b['sdio_total_busy_us']}"
    assert tb["turnaround_count"] > 0 and tb["gap_us"] > 0.0 and tb["sched_us"] > 0.0
    assert tb["injected_0x12_msgs"] > 0 and tb["cfm_0x12_bus_us"] > 0.0
    assert res_3b["sdio_rx_0x12_cfm_msgs"] == tb["injected_0x12_msgs"]
    assert res_3b["sdio_timer_cfm_batches"] == 0
    assert res_3b["end_sdio_free_credits"] == 32 and res_3b["sdio_credit_underflows"] == 0
    print(
        f"[V0.9.5.3 3B] P0 Real SDIO Timing + In-Band 0x12 PASS: "
        f"egress={res_3b['egress_total_mbps']:.2f}Mbps sdio={res_3b['sdio_busy_pct']:.1f}% "
        f"ta={tb['turnaround_count']}x/{tb['turnaround_us']:.1f}us 0x12={tb['injected_0x12_msgs']}msgs/{tb['cfm_0x12_bus_us']:.1f}us"
    )

    # ---- Guard 3C: P1 sync_dma2 (0) vs async_dma2 (1) vs hw_sg (2) Parity & Fault Injection (-O2 & -Os) ----
    sc_3c = generate_traffic_scenario(
        "T2", [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_PURE_L3, DP_PORT_WIFI_SDIO],
        agg_window_us=125.0, n_flows=16, duration_ms=3.0, sdio_chip_profile=1,
    )
    for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
        ref_dtd = None
        ref_tx = None
        kicks_by_mode = {}
        for mode_id, mname in ((0, "sync"), (1, "async"), (2, "hw_sg")):
            sc_m = json.loads(json.dumps(sc_3c))
            sc_m["dma2_mode"] = mode_id
            r = run_vp_sdio(vp_bin, elf, sc_m, out_dir, f"v0953_3c_{mname}_{opt}", irq_mode="irq", sim_us=30000.0)
            assert r["abi_ok"] and r["sim_done"] and r["ul_count_ok"] and r["dl_count_ok"] and r["lifecycle_ok"]
            assert not r["owner_err"] and not r["tx_slot_err"] and not r["hostid_err"]
            tx_wires = [(t["egress_port"], t["frame_count"], t["wire_hex"]) for t in r["tx_completions"]]
            if ref_dtd is None:
                ref_dtd = r["dtd_l3_hex"]
                ref_tx = tx_wires
            else:
                assert r["dtd_l3_hex"] == ref_dtd, f"Guard 3C UL L3 mismatch in {mname} (-{opt})"
                assert tx_wires == ref_tx, f"Guard 3C DL wire_hex mismatch in {mname} (-{opt})"
            kicks_by_mode[mode_id] = r["fw_counters"]["fw_dma2_kicks"]
            if mode_id == 2:
                assert r["fw_counters"]["fw_dma2_sg_chains"] > 0 and r["fw_counters"]["fw_dma2_sg_descs"] > 0
        assert kicks_by_mode[2] < kicks_by_mode[0], f"HW-SG should reduce DMA2 kicks: {kicks_by_mode}"

        # Fault injection in async_dma2 & hw_sg modes: mid-batch abort + next-batch recovery
        clients_fi, flows_fi = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=2)
        dl_fi_a = [
            tcp_packet(
                str(ipaddress.IPv4Address(flows_fi[i]["remote_ip"])), flows_fi[i]["remote_port"],
                WAN_IP_STR, encode_wan_port(flows_fi[i]["idx"], flows_fi[i]["port_gen"]),
                bytes([0x61 + i]) * 120, ttl=64,
            ).hex()
            for i in range(2)
        ]
        dl_fi_b = [
            tcp_packet(
                str(ipaddress.IPv4Address(flows_fi[i]["remote_ip"])), flows_fi[i]["remote_port"],
                WAN_IP_STR, encode_wan_port(flows_fi[i]["idx"], flows_fi[i]["port_gen"]),
                bytes([0x71 + i]) * 120, ttl=64,
            ).hex()
            for i in range(2)
        ]
        exp_fi_a = [
            expected_dnat(bytes.fromhex(dl_fi_a[i]), str(ipaddress.IPv4Address(flows_fi[i]["lan_ip"])), flows_fi[i]["lan_port"])
            for i in range(2)
        ]
        exp_fi_b = [
            expected_dnat(bytes.fromhex(dl_fi_b[i]), str(ipaddress.IPv4Address(flows_fi[i]["lan_ip"])), flows_fi[i]["lan_port"])
            for i in range(2)
        ]
        for mode_id, mname in ((1, "async"), (2, "hw_sg")):
            # P1-1: Single-frame prefetch error (nth=2) must NOT contaminate other frames or batch 1
            sc_pf = {
                "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
                "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 3.0,
                "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
                "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
                "inject_dma2_err_nth": 2,
                "dma2_mode": mode_id,
                "clients": clients_fi, "static_rules": [], "flows": flows_fi,
                "ul_aggregates": [],
                "dl_batches": [
                    {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 3000, "now_tick": 1, "l3_hex": dl_fi_a},
                    {"batch_id": 1, "arrival_us": 120.0, "first_frame_id": 3010, "now_tick": 1, "l3_hex": dl_fi_b},
                ],
            }
            r_pf = run_vp_sdio(vp_bin, elf, sc_pf, out_dir, f"v0953_3c_pf_{mname}_{opt}", irq_mode="wfi")
            assert r_pf["abi_ok"] and r_pf["sim_done"] and r_pf["lifecycle_ok"]
            assert r_pf["tx_aborted_batches"] == 0, f"P1-1: prefetch err leaked to TX abort in {mname} (-{opt})"
            assert len(r_pf["tx_completions"]) == 2, f"P1-1: expected 2 clean TX batches in {mname} (-{opt})"
            d0 = decode_sdio_tx_adma_aggregate(bytes.fromhex(r_pf["tx_completions"][0]["wire_hex"]), profile="aic_d40l_adma")
            d1 = decode_sdio_tx_adma_aggregate(bytes.fromhex(r_pf["tx_completions"][1]["wire_hex"]), profile="aic_d40l_adma")
            assert [f.l3_bytes for f in d0.frames] == [exp_fi_a[0]], f"P1-1 batch 0 mismatch in {mname} (-{opt})"
            assert [f.l3_bytes for f in d1.frames] == exp_fi_b, f"P1-1 batch 1 mismatch in {mname} (-{opt})"

            # Mid-batch TX payload DMA2 error (nth=3) must abort batch 0 and recover cleanly on batch 1
            sc_fi = json.loads(json.dumps(sc_pf))
            sc_fi["inject_dma2_err_nth"] = 3
            r_fi = run_vp_sdio(vp_bin, elf, sc_fi, out_dir, f"v0953_3c_fi_{mname}_{opt}", irq_mode="wfi")
            assert r_fi["abi_ok"] and r_fi["sim_done"] and r_fi["lifecycle_ok"]
            assert r_fi["tx_aborted_batches"] == 1, f"Expected 1 TX abort in {mname} (-{opt})"
            assert len(r_fi["tx_completions"]) == 1, f"Expected clean recovery batch in {mname} (-{opt})"
            d_rec = decode_sdio_tx_adma_aggregate(bytes.fromhex(r_fi["tx_completions"][0]["wire_hex"]), profile="aic_d40l_adma")
            assert [f.l3_bytes for f in d_rec.frames] == exp_fi_b, f"Recovery batch payload mismatch in {mname} (-{opt})"
        print(
            f"[V0.9.5.3 3C] P1 DMA2 Parity, P1-1 Prefetch Isolation & TX Fault Recovery (-{opt}) PASS: "
            f"kicks sync={kicks_by_mode[0]} async={kicks_by_mode[1]} hw_sg={kicks_by_mode[2]}"
        )

    # ---- Guard 3D: P1-3 Product-Grade Steady-State Acceptance (with explicit Mbps & P99 thresholds) ----
    steady_cases = [
        ("T1_D40L_125us",    "T1",      [DP_PORT_WIFI_SDIO] * 4, 125.0, 16, 1, 315.0, 1000.0, False),
        ("T1_ack1_125us",    "T1_ack1", [DP_PORT_WIFI_SDIO] * 4, 125.0, 16, 1, 315.0, 1000.0, False),
        ("T2_4u32f_125us",   "T2",      [DP_PORT_WIFI_SDIO] * 4, 125.0, 32, 1, 165.0,  500.0, False),
        ("T3_16u128f_125us", "T3",      [DP_PORT_WIFI_SDIO] * 16, 125.0, 128, 1, 120.0, 500.0, False),
        ("T4_297B_125us",    "T4",      [DP_PORT_WIFI_SDIO] * 4, 125.0, 16, 1, 250.0, 5000.0, True),
        ("DW_625_375",       "T1",      [DP_PORT_USB_RNDIS] * 5 + [DP_PORT_WIFI_SDIO] * 3, 125.0, 16, 0, 315.0, 1000.0, False),
    ]
    for cname, prof, ports, agg_us, nf, chip, min_mbps, max_p99_us, is_cpu_bound in steady_cases:
        sc_st = generate_traffic_scenario(
            prof, ports, agg_window_us=agg_us, n_flows=nf, duration_ms=6.0, sdio_chip_profile=chip,
        )
        sc_st["dma2_mode"] = 1  # validate steady-state under recommended Async DMA2 FIFO
        r_st = run_vp_sdio(vp_bin, elf_o2, sc_st, out_dir, f"v0953_3d_{cname}", irq_mode="irq", sim_us=40000.0)
        assert r_st["abi_ok"] and r_st["sim_done"] and r_st["ul_count_ok"] and r_st["dl_count_ok"] and r_st["lifecycle_ok"]
        assert r_st["sdio_credit_underflows"] == 0
        assert r_st["egress_total_mbps"] >= min_mbps, (
            f"Guard 3D {cname}: egress {r_st['egress_total_mbps']:.2f} < {min_mbps} Mbps"
        )
        assert r_st["dl_e2e_p99_us"] <= max_p99_us, (
            f"Guard 3D {cname}: dl_p99 {r_st['dl_e2e_p99_us']:.1f} > {max_p99_us} us"
        )
        tag = " [CPU-BOUND]" if is_cpu_bound else ""
        print(
            f"[V0.9.5.3 3D] {cname:<16} egress={r_st['egress_total_mbps']:>6.2f}Mbps "
            f"headrm={r_st['cpu_headroom_pct']:>5.1f}% sdio={r_st['sdio_busy_pct']:>5.1f}% "
            f"dl_p99={r_st['dl_e2e_p99_us']:>6.1f}us dl_p999={r_st['dl_e2e_p999_us']:>6.1f}us{tag} PASS"
        )

    # ---- Guard 3P0-1: DL 128-Slot Wrap-Around Integrity (128+2 frames, 160B & 1460B, USB & SDIO, async & hw_sg, -O2 & -Os) ----
    for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
        for port_id, pname in ((DP_PORT_USB_RNDIS, "usb"), (DP_PORT_WIFI_SDIO, "sdio")):
            clients_w1, flows_w1 = _make_flow_setup([port_id], n_flows=2)
            fl = flows_w1[0]
            for pay_len in (120, 1420):  # L3 = 160 B and 1460 B
                n_total = 130  # 128 + 2 wrap-around
                raw_pkts = [
                    tcp_packet(
                        str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                        WAN_IP_STR, encode_wan_port(fl["idx"], fl["port_gen"]),
                        bytes([(0x41 + i) & 0xFF]) * pay_len, ttl=64,
                    )
                    for i in range(n_total)
                ]
                exp_pkts = [
                    expected_dnat(pkt, str(ipaddress.IPv4Address(fl["lan_ip"])), fl["lan_port"])
                    for pkt in raw_pkts
                ]
                dl_batches = []
                # Pack in batches of 16 + final 2 so slots 0,1 wrap tightly while earlier frames are in flight
                idx_p = 0
                bid_p = 0
                while idx_p < n_total:
                    chunk = raw_pkts[idx_p : idx_p + 16]
                    dl_batches.append({
                        "batch_id": bid_p, "arrival_us": 10.0 + bid_p * 5.0,
                        "first_frame_id": 4000 + idx_p, "now_tick": 1,
                        "l3_hex": [x.hex() for x in chunk],
                    })
                    idx_p += len(chunk)
                    bid_p += 1
                for mode_id, mname in ((1, "async"), (2, "hw_sg")):
                    sc_w1 = {
                        "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
                        "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 3.0,
                        "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
                        "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
                        "dma2_mode": mode_id,
                        "clients": clients_w1, "static_rules": [], "flows": flows_w1,
                        "ul_aggregates": [], "dl_batches": dl_batches,
                    }
                    r_w1 = run_vp_sdio(vp_bin, elf, sc_w1, out_dir, f"v0953_p01_{pname}_{pay_len}_{mname}_{opt}", irq_mode="wfi", sim_us=30000.0)
                    assert r_w1["abi_ok"] and r_w1["sim_done"] and r_w1["dl_count_ok"] and r_w1["lifecycle_ok"]
                    got_pkts = []
                    for txc in r_w1["tx_completions"]:
                        w = bytes.fromhex(txc["wire_hex"])
                        if port_id == DP_PORT_USB_RNDIS:
                            got_pkts.extend([f.l3_bytes for f in decode_rndis_rx_aggregate(w).frames])
                        else:
                            got_pkts.extend([f.l3_bytes for f in decode_sdio_tx_adma_aggregate(w, profile="aic_d40l_adma").frames])
                    assert len(got_pkts) == n_total, f"P0-1 count mismatch {len(got_pkts)}!={n_total} ({pname}/{pay_len}/{mname}/-{opt})"
                    for fi in range(n_total):
                        assert got_pkts[fi] == exp_pkts[fi], (
                            f"P0-1 wrap corruption at frame {fi} ({pname}/{pay_len}/{mname}/-{opt})"
                        )
    print("[V0.9.5.3 P0-1] 128+2 DL Slot Wrap-Around Byte-for-Byte Integrity (USB/SDIO x 160B/1460B x async/hw_sg x -O2/-Os) PASS")

    # ---- Guard 3P0-2: HW-SG 2nd-Frame PUNT Bank Switch ([normal, TTL=1, normal, normal]) ----
    clients_p2, flows_p2 = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=2)
    fl2 = flows_p2[0]
    p2_raw = [
        tcp_packet(str(ipaddress.IPv4Address(fl2["remote_ip"])), fl2["remote_port"], WAN_IP_STR, encode_wan_port(fl2["idx"], fl2["port_gen"]), bytes([0xA1]) * 120, ttl=64),
        tcp_packet(str(ipaddress.IPv4Address(fl2["remote_ip"])), fl2["remote_port"], WAN_IP_STR, encode_wan_port(fl2["idx"], fl2["port_gen"]), bytes([0xA2]) * 120, ttl=1),
        tcp_packet(str(ipaddress.IPv4Address(fl2["remote_ip"])), fl2["remote_port"], WAN_IP_STR, encode_wan_port(fl2["idx"], fl2["port_gen"]), bytes([0xA3]) * 120, ttl=64),
        tcp_packet(str(ipaddress.IPv4Address(fl2["remote_ip"])), fl2["remote_port"], WAN_IP_STR, encode_wan_port(fl2["idx"], fl2["port_gen"]), bytes([0xA4]) * 120, ttl=64),
    ]
    p2_exp = [expected_dnat(p2_raw[k], str(ipaddress.IPv4Address(fl2["lan_ip"])), fl2["lan_port"]) for k in (0, 2, 3)]
    for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
        sc_p2 = {
            "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
            "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 3.0,
            "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
            "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
            "dma2_mode": 2,
            "clients": clients_p2, "static_rules": [], "flows": flows_p2,
            "ul_aggregates": [],
            "dl_batches": [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 5000, "now_tick": 1, "l3_hex": [x.hex() for x in p2_raw]}],
        }
        r_p2 = run_vp_sdio(vp_bin, elf, sc_p2, out_dir, f"v0953_p02_hwsg_{opt}", irq_mode="wfi")
        assert r_p2["abi_ok"] and r_p2["sim_done"] and r_p2["lifecycle_ok"]
        assert r_p2["dl_fwd_frames"] == 3, f"P0-2: expected 3 fwd frames, got {r_p2['dl_fwd_frames']} (-{opt})"
        got_p2 = []
        for txc in r_p2["tx_completions"]:
            got_p2.extend([f.l3_bytes for f in decode_sdio_tx_adma_aggregate(bytes.fromhex(txc["wire_hex"]), profile="aic_d40l_adma").frames])
        assert got_p2 == p2_exp, f"P0-2 payload mismatch (-{opt})"
    print("[V0.9.5.3 P0-2] HW-SG 2nd-Frame PUNT Bank Switch (3/4 fwd byte-exact, -O2/-Os) PASS")

    # ---- Guard 3P0-3: Mixed USB+SDIO Async/HW-SG Per-Port Error Isolation ----
    clients_p3, flows_p3 = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=2)
    p3_usb_raw = tcp_packet(str(ipaddress.IPv4Address(flows_p3[0]["remote_ip"])), flows_p3[0]["remote_port"], WAN_IP_STR, encode_wan_port(flows_p3[0]["idx"], flows_p3[0]["port_gen"]), bytes([0xB1]) * 160, ttl=64)
    p3_sdio_raw = tcp_packet(str(ipaddress.IPv4Address(flows_p3[1]["remote_ip"])), flows_p3[1]["remote_port"], WAN_IP_STR, encode_wan_port(flows_p3[1]["idx"], flows_p3[1]["port_gen"]), bytes([0xB2]) * 160, ttl=64)
    p3_usb_exp = expected_dnat(p3_usb_raw, str(ipaddress.IPv4Address(flows_p3[0]["lan_ip"])), flows_p3[0]["lan_port"])
    for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
        for mode_id, mname in ((1, "async"), (2, "hw_sg")):
            # DMA2 calls: 1=pf0, 2=pf1, 3=usb_hdr, 4=usb_pay, 5=sdio_hdr, 6=sdio_pay -> inject on 6!
            sc_p3 = {
                "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
                "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 3.0,
                "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
                "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
                "inject_dma2_err_nth": 6,
                "dma2_mode": mode_id,
                "clients": clients_p3, "static_rules": [], "flows": flows_p3,
                "ul_aggregates": [],
                "dl_batches": [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 6000, "now_tick": 1, "l3_hex": [p3_usb_raw.hex(), p3_sdio_raw.hex()]}],
            }
            r_p3 = run_vp_sdio(vp_bin, elf, sc_p3, out_dir, f"v0953_p03_{mname}_{opt}", irq_mode="wfi")
            assert r_p3["abi_ok"] and r_p3["sim_done"] and r_p3["lifecycle_ok"]
            assert len(r_p3["tx_aborts"]) == 1 and r_p3["tx_aborts"][0]["egress_port"] == DP_PORT_WIFI_SDIO, (
                f"P0-3: expected SDIO abort only in {mname} (-{opt}), got {r_p3['tx_aborts']}"
            )
            assert len(r_p3["tx_completions"]) == 1 and r_p3["tx_completions"][0]["egress_port"] == DP_PORT_USB_RNDIS, (
                f"P0-3: expected USB completion only in {mname} (-{opt}), got {r_p3['tx_completions']}"
            )
            dec_u = decode_rndis_rx_aggregate(bytes.fromhex(r_p3["tx_completions"][0]["wire_hex"]))
            assert [f.l3_bytes for f in dec_u.frames] == [p3_usb_exp], f"P0-3 USB payload mismatch ({mname}/-{opt})"
    print("[V0.9.5.3 P0-3] Mixed USB+SDIO Per-Port DMA2 Error Isolation (USB intact, SDIO aborted, -O2/-Os) PASS")

    # ---- Guard 3P1-2: Exact N-1 Inter-Block Gap Accounting ----
    clients_g, flows_g = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=1)
    fg = flows_g[0]
    # Single 100B L3 packet -> 136B ADMA -> 512B (1 block -> 0 gaps); 3x600B L3 -> 1908B -> 2048B (4 blocks -> 3 gaps)
    pkt_1blk = tcp_packet(str(ipaddress.IPv4Address(fg["remote_ip"])), fg["remote_port"], WAN_IP_STR, encode_wan_port(fg["idx"], fg["port_gen"]), bytes([0xC1]) * 60, ttl=64).hex()
    sc_g1 = {
        "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
        "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 5.0,
        "sdio_block_gap_us": 0.5, "sdio_cfm_mode": "timer",
        "clients": clients_g, "static_rules": [], "flows": flows_g,
        "ul_aggregates": [],
        "dl_batches": [{"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 7000, "now_tick": 1, "l3_hex": [pkt_1blk]}],
    }
    r_g1 = run_vp_sdio(vp_bin, elf_o2, sc_g1, out_dir, "v0953_p12_1blk", irq_mode="wfi")
    assert abs(r_g1["sdio_timing_breakdown"]["gap_us"] - 0.0) < 1e-9, f"P1-2 1-block gap must be 0, got {r_g1['sdio_timing_breakdown']['gap_us']}"
    pkt_600 = tcp_packet(str(ipaddress.IPv4Address(fg["remote_ip"])), fg["remote_port"], WAN_IP_STR, encode_wan_port(fg["idx"], fg["port_gen"]), bytes([0xC2]) * 560, ttl=64).hex()
    sc_g4 = json.loads(json.dumps(sc_g1))
    sc_g4["dl_batches"][0]["l3_hex"] = [pkt_600, pkt_600, pkt_600]  # 3 * (36+600) = 1908B -> 2048B = 4 blocks -> 3 gaps
    r_g4 = run_vp_sdio(vp_bin, elf_o2, sc_g4, out_dir, "v0953_p12_4blk", irq_mode="wfi")
    assert abs(r_g4["sdio_timing_breakdown"]["gap_us"] - 1.5) < 1e-6, f"P1-2 4-block gap must be 3*0.5=1.5us, got {r_g4['sdio_timing_breakdown']['gap_us']}"
    print("[V0.9.5.3 P1-2] Exact N-1 Inter-Block Gap Accounting (1blk=0.0us, 4blk=1.5us) PASS")

    # ---- Guard 3E: 4 SDIO Confirm Policy Edge Cases (Pure DL, Sparse UL, Credit Exhaustion, Tail Batch) ----
    clients_e, flows_e = _make_flow_setup([DP_PORT_WIFI_SDIO], n_flows=4)
    def _mk_dl_pkt(k: int, sz: int = 200) -> bytes:
        fl_k = flows_e[k % 4]
        return tcp_packet(str(ipaddress.IPv4Address(fl_k["remote_ip"])), fl_k["remote_port"], WAN_IP_STR, encode_wan_port(fl_k["idx"], fl_k["port_gen"]), bytes([(0x20 + k) & 0xFF]) * sz, ttl=64)

    def _mk_ul_pkt(k: int, sz: int = 120) -> bytes:
        fl_k = flows_e[k % 4]
        return tcp_packet(str(ipaddress.IPv4Address(fl_k["lan_ip"])), fl_k["lan_port"], str(ipaddress.IPv4Address(fl_k["remote_ip"])), fl_k["remote_port"], bytes([(0x80 + k) & 0xFF]) * sz, ttl=64)

    common_cal = {
        "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
        "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 5.0,
        "sdio_block_gap_us": 0.3, "sdio_turnaround_us": 3.0, "sdio_chip_sched_us": 4.0,
        "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
        "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
        "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True, "dma2_mode": 1,
        "clients": clients_e, "static_rules": [], "flows": flows_e,
    }
    # 3E-1: Pure DL (no UL traffic) across coalesced, piggyback, piggyback_hybrid
    pure_dl_raw = [_mk_dl_pkt(k) for k in range(40)]
    pure_dl_exp = [expected_dnat(pure_dl_raw[k], str(ipaddress.IPv4Address(flows_e[k % 4]["lan_ip"])), flows_e[k % 4]["lan_port"]) for k in range(40)]
    for pol in ("coalesced", "piggyback", "piggyback_hybrid"):
        sc_e1 = dict(common_cal, sdio_cfm_policy=pol, ul_aggregates=[], dl_batches=[
            {"batch_id": b, "arrival_us": 10.0 + b * 125.0, "first_frame_id": 8000 + b * 4, "now_tick": 1,
             "l3_hex": [x.hex() for x in pure_dl_raw[b * 4 : (b + 1) * 4]]}
            for b in range(10)
        ])
        r_e1 = run_vp_sdio(vp_bin, elf_o2, sc_e1, out_dir, f"v0953_3e1_puredl_{pol}", irq_mode="irq", sim_us=30000.0)
        assert r_e1["abi_ok"] and r_e1["sim_done"] and r_e1["lifecycle_ok"] and r_e1["end_sdio_free_credits"] == 32
        assert r_e1["sdio_cfm_piggyback_msgs"] == 0 and r_e1["sdio_cfm_standalone_msgs"] > 0
        got_e1 = [f.l3_bytes for txc in r_e1["tx_completions"] for f in decode_sdio_tx_adma_aggregate(bytes.fromhex(txc["wire_hex"]), profile="aic_d40l_adma").frames]
        assert got_e1 == pure_dl_exp, f"3E-1 Pure DL payload mismatch ({pol})"

    # 3E-2: Sparse UL (1 UL agg every 2 ms while DL arrives every 125 us)
    sparse_ul = [
        {"batch_id": u, "arrival_us": 500.0 + u * 2000.0, "first_frame_id": 8500 + u, "expected_frames": 1,
         "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([_mk_ul_pkt(u)]).hex()}
        for u in range(2)
    ]
    sc_e2 = dict(common_cal, sdio_cfm_policy="piggyback_hybrid", ul_aggregates=sparse_ul, dl_batches=[
        {"batch_id": b, "arrival_us": 10.0 + b * 125.0, "first_frame_id": 8600 + b * 4, "now_tick": 1,
         "l3_hex": [x.hex() for x in pure_dl_raw[b * 4 : (b + 1) * 4]]}
        for b in range(10)
    ])
    r_e2 = run_vp_sdio(vp_bin, elf_o2, sc_e2, out_dir, "v0953_3e2_sparse_ul", irq_mode="irq", sim_us=30000.0)
    assert r_e2["abi_ok"] and r_e2["sim_done"] and r_e2["ul_count_ok"] and r_e2["dl_count_ok"] and r_e2["lifecycle_ok"]
    assert r_e2["end_sdio_free_credits"] == 32 and r_e2["sdio_cfm_standalone_msgs"] > 0

    # 3E-3: Credit Exhaustion (init=8, res=2 -> 6 usable credits, 32 DL frames, zero UL)
    for pol in ("coalesced", "piggyback", "piggyback_hybrid"):
        sc_e3 = dict(common_cal, sdio_init_credits=8, sdio_reserved_credits=2, sdio_cfm_low_credit_thresh=2,
                     sdio_cfm_policy=pol, ul_aggregates=[], dl_batches=[
            {"batch_id": b, "arrival_us": 10.0 + b * 60.0, "first_frame_id": 9000 + b * 4, "now_tick": 1,
             "l3_hex": [x.hex() for x in pure_dl_raw[b * 4 : (b + 1) * 4]]}
            for b in range(8)
        ])
        r_e3 = run_vp_sdio(vp_bin, elf_o2, sc_e3, out_dir, f"v0953_3e3_cred_{pol}", irq_mode="irq", sim_us=30000.0)
        assert r_e3["abi_ok"] and r_e3["sim_done"] and r_e3["dl_count_ok"] and r_e3["lifecycle_ok"]
        assert r_e3["min_sdio_free_credits"] >= 2 and r_e3["end_sdio_free_credits"] == 8
        assert r_e3["sdio_cfm_emergency_flushes"] > 0, f"3E-3 expected emergency flushes in {pol}"

    # 3E-4: Tail-Batch Confirm (UL stops at 400 us, final DL arrives at 1000 us -> must piggyback early & tail-flush late)
    ul_tail = [
        {"batch_id": u, "arrival_us": 100.0 + u * 100.0, "first_frame_id": 9500 + u, "expected_frames": 1,
         "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([_mk_ul_pkt(u)]).hex()}
        for u in range(4)
    ]
    dl_tail = [
        {"batch_id": 0, "arrival_us": 20.0,   "first_frame_id": 9600, "now_tick": 1, "l3_hex": [x.hex() for x in pure_dl_raw[0:4]]},
        {"batch_id": 1, "arrival_us": 150.0,  "first_frame_id": 9604, "now_tick": 1, "l3_hex": [x.hex() for x in pure_dl_raw[4:8]]},
        {"batch_id": 2, "arrival_us": 1000.0, "first_frame_id": 9608, "now_tick": 1, "l3_hex": [x.hex() for x in pure_dl_raw[8:12]]},
    ]
    sc_e4 = dict(common_cal, sdio_cfm_policy="piggyback_hybrid", ul_aggregates=ul_tail, dl_batches=dl_tail)
    r_e4 = run_vp_sdio(vp_bin, elf_o2, sc_e4, out_dir, "v0953_3e4_tail", irq_mode="irq", sim_us=30000.0)
    assert r_e4["abi_ok"] and r_e4["sim_done"] and r_e4["ul_count_ok"] and r_e4["dl_count_ok"] and r_e4["lifecycle_ok"]
    assert r_e4["sdio_cfm_piggyback_msgs"] >= 1 and (r_e4["sdio_cfm_tail_flushes"] + r_e4["sdio_cfm_timeout_flushes"]) >= 1
    print(
        f"[V0.9.5.3 3E] Confirm Edge Cases (Pure DL / Sparse UL / Credit Exhaustion / Tail Batch) PASS: "
        f"tail_test pb={r_e4['sdio_cfm_piggyback_msgs']} sa={r_e4['sdio_cfm_standalone_msgs']}"
    )

    # ---- Patch 2 P0-PB1 & P0-PB2: Piggyback member-length insertion guards (-O2/-Os x piggyback/hybrid) ----
    def _mk_ul_pkt_payload(k: int, payload: bytes) -> bytes:
        fl_k = flows_e[k % 4]
        return tcp_packet(
            str(ipaddress.IPv4Address(fl_k["lan_ip"])), fl_k["lan_port"],
            str(ipaddress.IPv4Address(fl_k["remote_ip"])), fl_k["remote_port"],
            payload, ttl=64,
        )

    for opt_lbl, elf_cur in (("O2", elf_o2), ("Os", elf_os)):
        for pol in ("piggyback", "piggyback_hybrid"):
            # P0-PB1: No terminator, TCP payload ends with 00 00 00 00
            ul_p1 = _mk_ul_pkt_payload(0, (b"\x55" * 96) + b"\x00\x00\x00\x00")
            ul_p1_exp = expected_snat(ul_p1, WAN_IP_STR, encode_wan_port(flows_e[0]["idx"], flows_e[0]["port_gen"]))
            raw_no_term = _pack_sdio_rx_l3_list([ul_p1])
            assert raw_no_term.endswith(b"\x00\x00\x00\x00")
            raw_no_term = raw_no_term[:-4]  # strip terminator -> last 4 bytes are now TCP payload zeros!
            assert raw_no_term.endswith(b"\x00\x00\x00\x00")
            sc_pb1 = dict(
                common_cal, sdio_cfm_policy=pol, sdio_cfm_timeout_us=1000.0,
                dl_batches=[
                    {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 9500, "now_tick": 1,
                     "l3_hex": [_mk_dl_pkt(0).hex(), _mk_dl_pkt(1).hex()]},
                    {"batch_id": 1, "arrival_us": 800.0, "first_frame_id": 9502, "now_tick": 1,
                     "l3_hex": [_mk_dl_pkt(2).hex()]},
                ],
                ul_aggregates=[{"batch_id": 0, "arrival_us": 250.0, "first_frame_id": 9510, "expected_frames": 1,
                                "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": raw_no_term.hex()}],
            )
            r_pb1 = run_vp_sdio(vp_bin, elf_cur, sc_pb1, out_dir, f"v0953_p0_pb1_{opt_lbl}_{pol}", irq_mode="irq", sim_us=15000.0)
            assert r_pb1["abi_ok"] and r_pb1["sim_done"] and r_pb1["ul_count_ok"] and r_pb1["dl_count_ok"] and r_pb1["lifecycle_ok"], (
                f"P0-PB1 failed ({opt_lbl}/{pol}): lifecycle={r_pb1['lifecycle_ok']} cred={r_pb1['end_sdio_free_credits']}"
            )
            assert r_pb1["end_sdio_free_credits"] == 32 and r_pb1["sdio_cfm_piggyback_msgs"] >= 1
            got_ul1 = [bytes.fromhex(v) for _, v in sorted(r_pb1["dtd_l3_hex"].items(), key=lambda kv: int(kv[0]))]
            assert got_ul1 == [ul_p1_exp], f"P0-PB1 UL payload corrupted ({opt_lbl}/{pol})"

            # P0-PB2: 268 B valid aggregate (264 B member + 4 B terminator) zero-padded to 512 B
            # 60 B RX hdr + 14 B Eth + 20 B IP + 20 B TCP + 150 B payload = 264 B member; + 4 B term = 268 B
            ul_p2 = _mk_ul_pkt_payload(1, bytes([(0x30 + i) & 0xFF for i in range(122)]))
            ul_p2_exp = expected_snat(ul_p2, WAN_IP_STR, encode_wan_port(flows_e[1]["idx"], flows_e[1]["port_gen"]))
            raw_268 = _pack_sdio_rx_l3_list([ul_p2])
            assert len(raw_268) == 268, f"expected 268B agg, got {len(raw_268)}"
            raw_512 = raw_268 + b"\x00" * (512 - len(raw_268))
            sc_pb2 = dict(
                common_cal, sdio_cfm_policy=pol, sdio_cfm_timeout_us=1000.0,
                dl_batches=[
                    {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 9600, "now_tick": 1,
                     "l3_hex": [_mk_dl_pkt(2).hex(), _mk_dl_pkt(3).hex()]},
                    {"batch_id": 1, "arrival_us": 800.0, "first_frame_id": 9602, "now_tick": 1,
                     "l3_hex": [_mk_dl_pkt(0).hex()]},
                ],
                ul_aggregates=[{"batch_id": 0, "arrival_us": 250.0, "first_frame_id": 9610, "expected_frames": 1,
                                "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": raw_512.hex()}],
            )
            r_pb2 = run_vp_sdio(vp_bin, elf_cur, sc_pb2, out_dir, f"v0953_p0_pb2_{opt_lbl}_{pol}", irq_mode="irq", sim_us=15000.0)
            assert r_pb2["abi_ok"] and r_pb2["sim_done"] and r_pb2["ul_count_ok"] and r_pb2["dl_count_ok"] and r_pb2["lifecycle_ok"], (
                f"P0-PB2 failed ({opt_lbl}/{pol}): lifecycle={r_pb2['lifecycle_ok']} cred={r_pb2['end_sdio_free_credits']}"
            )
            assert r_pb2["end_sdio_free_credits"] == 32 and r_pb2["sdio_cfm_piggyback_msgs"] >= 1
            got_ul2 = [bytes.fromhex(v) for _, v in sorted(r_pb2["dtd_l3_hex"].items(), key=lambda kv: int(kv[0]))]
            assert got_ul2 == [ul_p2_exp], f"P0-PB2 UL payload corrupted ({opt_lbl}/{pol})"
    print("[V0.9.5.3 P2-P0] Piggyback Member-Length Insertion (No-Term Zero-Tail & 268B->512B Pad, -O2/-Os x pb/hybrid) PASS")

    # ---- Patch 2 P1-1: Piggyback Extra Block Overhead Accounting ----
    # 60 B RX hdr + 14 B Eth + 20 B IP + 20 B TCP + 390 B payload = 504 B member; + 4 B term = 508 B (1 block)
    # Piggybacking 12 B (4 B hdr + 2*4 B hostids) -> 520 B (2 blocks -> +1 extra block!)
    ul_bdy = _mk_ul_pkt_payload(2, bytes([(0x40 + i) & 0xFF for i in range(362)]))
    raw_508 = _pack_sdio_rx_l3_list([ul_bdy])
    assert len(raw_508) == 508, f"expected 508B agg, got {len(raw_508)}"
    sc_p11 = dict(
        common_cal, sdio_cfm_policy="piggyback", sdio_cfm_timeout_us=1000.0,
        dl_batches=[
            {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 9700, "now_tick": 1,
             "l3_hex": [_mk_dl_pkt(0).hex(), _mk_dl_pkt(1).hex()]},
            {"batch_id": 1, "arrival_us": 800.0, "first_frame_id": 9702, "now_tick": 1,
             "l3_hex": [_mk_dl_pkt(2).hex()]},
        ],
        ul_aggregates=[{"batch_id": 0, "arrival_us": 250.0, "first_frame_id": 9710, "expected_frames": 1,
                        "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": raw_508.hex()}],
    )
    r_p11 = run_vp_sdio(vp_bin, elf_o2, sc_p11, out_dir, "v0953_p1_1_pb_extra_blk", irq_mode="irq", sim_us=15000.0)
    assert r_p11["abi_ok"] and r_p11["lifecycle_ok"] and r_p11["sdio_cfm_piggyback_extra_blocks"] == 1, (
        f"P1-1 expected 1 extra block, got {r_p11.get('sdio_cfm_piggyback_extra_blocks')}"
    )
    exp_extra_us = (512.0 / 50.0) + 0.3
    assert abs(r_p11["sdio_cfm_piggyback_extra_us"] - exp_extra_us) < 1e-6
    assert r_p11["sdio_cfm_bus_pct"] > r_p11["sdio_cfm_standalone_bus_pct"]
    print(f"[V0.9.5.3 P2-P1-1] Piggyback Extra-Block Overhead Accounting (extra_blk=1, extra_us={r_p11['sdio_cfm_piggyback_extra_us']:.2f}us) PASS")

    # ---- Patch 2 P1-2: Bounded Confirm Timeout in Pure Piggyback & Hybrid ----
    for pol in ("piggyback", "piggyback_hybrid"):
        sc_p12 = dict(
            common_cal, sdio_cfm_policy=pol, sdio_cfm_timeout_us=150.0,
            dl_batches=[
                {"batch_id": 0, "arrival_us": 10.0, "first_frame_id": 9800, "now_tick": 1,
                 "l3_hex": [_mk_dl_pkt(0).hex(), _mk_dl_pkt(1).hex()]},
                {"batch_id": 1, "arrival_us": 3000.0, "first_frame_id": 9802, "now_tick": 1,
                 "l3_hex": [_mk_dl_pkt(2).hex()]},
            ],
            ul_aggregates=[{"batch_id": 0, "arrival_us": 2000.0, "first_frame_id": 9810, "expected_frames": 1,
                            "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([_mk_ul_pkt(0)]).hex()}],
        )
        r_p12 = run_vp_sdio(vp_bin, elf_o2, sc_p12, out_dir, f"v0953_p1_2_timeout_{pol}", irq_mode="irq", sim_us=15000.0)
        assert r_p12["abi_ok"] and r_p12["lifecycle_ok"] and r_p12["end_sdio_free_credits"] == 32
        assert r_p12["sdio_cfm_timeout_flushes"] >= 1, f"P1-2 expected timeout flush in {pol}"
        assert r_p12["sdio_cfm_e2e_p99_us"] < 600.0, f"P1-2 confirm waited too long in {pol}: {r_p12['sdio_cfm_e2e_p99_us']}"
    print("[V0.9.5.3 P2-P1-2] Bounded Confirm Timeout (150us timeout vs 2000us UL, piggyback & hybrid) PASS")

    # ---- V0.9.6 C1: Real-Board SDIO Profile JSON Loader & Override Guard ----
    prof_path = ROOT / "tools" / "sdio_d40l_typical_profile.json"
    prof_ov = load_sdio_profile_json(str(prof_path))
    assert prof_ov["sdio_cmd53_us"] == 5.0 and prof_ov["sdio_cfm_timeout_us"] == 300.0 and prof_ov["sdio_cfm_low_credit_thresh"] == 6
    bad_prof = out_dir / "bad_sdio_profile.json"
    bad_prof.write_text(json.dumps({"unknown_key": 1}), encoding="utf-8")
    try:
        load_sdio_profile_json(str(bad_prof))
        raise AssertionError("Expected ValueError for unknown SDIO profile key")
    except ValueError:
        pass
    print("[V0.9.6 C1] DMA2 SSOT Header & Real-Board SDIO Profile JSON Loader PASS")

    # ---- V0.9.6 C2: Core0 <-> Core2 Live Flow Add/Evict, Client Lease Churn & SW Cache Invalidation (-O2 & -Os) ----
    clients_c2, flows_c2 = _make_flow_setup([DP_PORT_WIFI_SDIO, DP_PORT_WIFI_SDIO], n_flows=4)
    new_flow_4 = {
        "idx": 40, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 0,
        "lan_ip": clients_c2[0]["lan_ip"], "remote_ip": 0xC6336428,
        "lan_port": 44040, "remote_port": 443,
    }
    def _mk_dl_f(fl: dict, tag_b: int) -> bytes:
        return tcp_packet(
            str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
            WAN_IP_STR, encode_wan_port(fl["idx"], fl["port_gen"]),
            bytes([tag_b & 0xFF]) * 160, ttl=64,
        )
    def _mk_ul_f(fl: dict, tag_b: int) -> bytes:
        return tcp_packet(
            str(ipaddress.IPv4Address(fl["lan_ip"])), fl["lan_port"],
            str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
            bytes([tag_b & 0xFF]) * 120, ttl=64,
        )
    dl_static_pkt = tcp_packet("198.51.100.77", 54321, WAN_IP_STR, 8080, b"\xA5" * 100, ttl=64)

    for opt_lbl, elf_cur in (("O2", elf_o2), ("Os", elf_os)):
        sc_c2 = dict(
            common_cal,
            clients=clients_c2,
            flows=flows_c2,
            static_rules=[],
            sdio_cfm_policy="piggyback_hybrid",
            sdio_cfm_timeout_us=300.0,
            dl_batches=[
                {"batch_id": 0, "arrival_us": 20.0,  "first_frame_id": 10000, "now_tick": 1,
                 "l3_hex": [_mk_dl_f(flows_c2[0], 0x10).hex(), _mk_dl_f(flows_c2[1], 0x11).hex(),
                            _mk_dl_f(flows_c2[2], 0x12).hex(), _mk_dl_f(new_flow_4, 0x14).hex()]},
                {"batch_id": 1, "arrival_us": 120.0, "first_frame_id": 10010, "now_tick": 1,
                 "l3_hex": [_mk_dl_f(flows_c2[0], 0x20).hex(), _mk_dl_f(flows_c2[1], 0x21).hex()]},
                {"batch_id": 2, "arrival_us": 700.0, "first_frame_id": 10020, "now_tick": 2,
                 "l3_hex": [_mk_dl_f(flows_c2[0], 0x30).hex(), _mk_dl_f(flows_c2[1], 0x31).hex(),
                            _mk_dl_f(flows_c2[2], 0x32).hex(), _mk_dl_f(new_flow_4, 0x34).hex(),
                            dl_static_pkt.hex()]},
            ],
            ul_aggregates=[
                {"batch_id": 0, "arrival_us": 60.0, "first_frame_id": 10100, "expected_frames": 2,
                 "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO,
                 "wire_hex": _pack_sdio_rx_l3_list([_mk_ul_f(flows_c2[0], 0x40), _mk_ul_f(flows_c2[1], 0x41)]).hex()},
                {"batch_id": 1, "arrival_us": 800.0, "first_frame_id": 10110, "expected_frames": 3,
                 "now_tick": 2, "src_port": DP_PORT_WIFI_SDIO,
                 "wire_hex": _pack_sdio_rx_l3_list([_mk_ul_f(flows_c2[0], 0x50), _mk_ul_f(flows_c2[1], 0x51), _mk_ul_f(new_flow_4, 0x54)]).hex()},
            ],
            ctrl_events=[
                {"time_us": 400.0, "type": "flow_evict", "idx": flows_c2[0]["idx"],
                 "lan_ip": flows_c2[0]["lan_ip"], "remote_ip": flows_c2[0]["remote_ip"],
                 "lan_port": flows_c2[0]["lan_port"], "remote_port": flows_c2[0]["remote_port"], "proto": 1},
                {"time_us": 405.0, "type": "flow_add", "flow": new_flow_4},
                {"time_us": 410.0, "type": "client_update", "client": {"idx": 1, "client_gen": 2}},
                {"time_us": 415.0, "type": "static_update", "static_rules": [
                    {"wan_port": 8080, "lan_port": 8080, "proto": 1, "client_idx": 0, "flags": 1, "client_gen": 1}
                ]},
            ],
        )
        r_c2 = run_vp_sdio(vp_bin, elf_cur, sc_c2, out_dir, f"v096_c2_dyn_{opt_lbl}", irq_mode="irq", sim_us=20000.0)
        assert r_c2["abi_ok"] and r_c2["sim_done"] and r_c2["lifecycle_ok"] and r_c2["end_sdio_free_credits"] == 32
        fw_c2 = r_c2["fw_counters"]
        assert fw_c2["ctrl_events_applied"] == 4 and fw_c2["fw_ctrl_inv_processed"] == 4, fw_c2
        assert fw_c2["fw_sw_cache_evictions"] >= 2, f"Expected >=2 SW cache evictions, got {fw_c2}"
        assert fw_c2["fw_static_rule_reloads"] >= 1, f"Expected >=1 static reload, got {fw_c2}"
        c_by_fid = {c["frame_id"]: c["action_code"] for c in r_c2["frame_completions"]}
        # Phase 1: warmup DL batch 0 (10000..10003): 0,1,2=DL_DMA_HIT(6), 3(new_flow_4)=PUNT_ENTRY(15)
        assert c_by_fid[10000] == 6 and c_by_fid[10001] == 6 and c_by_fid[10002] == 6 and c_by_fid[10003] == 15, c_by_fid
        # Phase 1: warmup DL batch 1 (10010,10011): both hit SW Elephant Cache -> DL_CACHE_HIT(7)
        assert c_by_fid[10010] == 7 and c_by_fid[10011] == 7, c_by_fid
        # Phase 2: post-churn DL batch 2 (10020..10024):
        #   10020 (flow 0 evicted) -> PUNT_ENTRY(15)
        #   10021 (flow 1 client_gen bumped) -> PUNT_CLIENT_GEN(16)
        #   10022 (flow 2 untouched) -> DL_CACHE_HIT(7)
        #   10023 (new_flow_4 added live) -> DL_DMA_HIT(6)
        #   10024 (static rule added live) -> DL_STATIC_HIT(8)
        assert c_by_fid[10020] == 15, f"Evicted flow 0 should PUNT_ENTRY(15), got {c_by_fid[10020]}"
        assert c_by_fid[10021] == 16, f"Stale client_gen flow 1 should PUNT_CLIENT_GEN(16), got {c_by_fid[10021]}"
        assert c_by_fid[10022] == 7,  f"Untouched flow 2 should stay DL_CACHE_HIT(7), got {c_by_fid[10022]}"
        assert c_by_fid[10023] == 6,  f"Live-added flow 4 should DL_DMA_HIT(6), got {c_by_fid[10023]}"
        assert c_by_fid[10024] == 8,  f"Live-added static rule should DL_STATIC_HIT(8), got {c_by_fid[10024]}"
        # Phase 2: post-churn UL batch 1 (10110..10112):
        #   10110 (flow 0 evicted) -> PUNT_INDEX(5)
        #   10111 (flow 1 client_gen bumped) -> PUNT_CLIENT_GEN(16)
        #   10112 (new_flow_4 added live) -> CACHE_HIT(2) or DMA_HIT(1)
        assert c_by_fid[10110] == 5,  f"Evicted UL flow 0 should PUNT_INDEX(5), got {c_by_fid[10110]}"
        assert c_by_fid[10111] == 16, f"Stale client_gen UL flow 1 should PUNT_CLIENT_GEN(16), got {c_by_fid[10111]}"
        assert c_by_fid[10112] in (1, 2), f"Live-added UL flow 4 should forward (1/2), got {c_by_fid[10112]}"
        assert r_c2["dl_fwd_frames"] == 8 and r_c2["ul_fwd_frames"] == 3
    print("[V0.9.6 C2] Core0<->Core2 Live Flow Add/Evict, Lease Churn & SW Cache Invalidation (-O2 & -Os) PASS")


def run_sdio_cal_mode(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int
) -> list[dict]:
    """P0: Real SDIO Timing Calibration Sweep on D40L (100/125/150 us) & DW (62.5/37.5 & 75/25)."""
    elf = build_sdio_fw(out_dir, opt="O2")
    corners = [
        ("Ideal_V0952",  {"sdio_cmd53_us": 3.0,  "sdio_block_gap_us": 0.0, "sdio_turnaround_us": 0.0, "sdio_chip_sched_us": 0.0,  "sdio_cfm_mode": "timer",   "sdio_rx_0x12_inject": False}),
        ("Typical_Real", {"sdio_cmd53_us": 5.0,  "sdio_block_gap_us": 0.3, "sdio_turnaround_us": 3.0, "sdio_chip_sched_us": 4.0,  "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True}),
        ("Mod_Heavy",    {"sdio_cmd53_us": 8.0,  "sdio_block_gap_us": 0.5, "sdio_turnaround_us": 5.0, "sdio_chip_sched_us": 8.0,  "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True}),
        ("Worst_Heavy",  {"sdio_cmd53_us": 10.0, "sdio_block_gap_us": 0.8, "sdio_turnaround_us": 8.0, "sdio_chip_sched_us": 12.0, "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True}),
    ]
    topos = [
        ("D40L_100us",  "T1", [DP_PORT_WIFI_SDIO] * 4, 100.0, 1),
        ("D40L_125us",  "T1", [DP_PORT_WIFI_SDIO] * 4, 125.0, 1),
        ("D40L_150us",  "T1", [DP_PORT_WIFI_SDIO] * 4, 150.0, 1),
        ("DW_625_375",  "T1", [DP_PORT_USB_RNDIS] * 5 + [DP_PORT_WIFI_SDIO] * 3, 125.0, 0),
        ("DW_75_25",    "T1", [DP_PORT_USB_RNDIS] * 3 + [DP_PORT_WIFI_SDIO] * 1, 125.0, 0),
    ]
    rows = []
    print(f"\n=== V0.9.5.3 P0 Real SDIO Timing Calibration Sweep (dur={duration_ms}ms, irq={irq_mode}) ===")
    print(f"{'Topology':<12} {'Corner':<13} {'Mbps':>7} {'SDIO%':>6} {'BusMB/s':>8} {'Headrm%':>8} {'DL_P99':>8} {'DL_P999':>8} {'0x12_us':>8} {'Ovh%':>6}")
    for tname, prof, ports, agg_us, chip in topos:
        for cname, cparams in corners:
            sc = generate_traffic_scenario(
                prof, ports, agg_window_us=agg_us, duration_ms=duration_ms,
                sdio_chip_profile=chip, sec_hdr_len=sec_hdr_len,
            )
            sc.update(cparams)
            res = run_vp_sdio(
                vp_bin, elf, sc, out_dir, f"cal_{tname}_{cname}", irq_mode=irq_mode,
                sim_us=duration_ms * 1000.0 * 6.0, tick_us=tick_us, bg_cycles=bg_cycles,
            )
            assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"]
            tb = res["sdio_timing_breakdown"]
            tot_b = max(1e-6, res["sdio_total_busy_us"])
            ovh_pct = 100.0 * (tb["cmd_us"] + tb["gap_us"] + tb["sched_us"] + tb["turnaround_us"]) / tot_b
            row = _row_summary(f"{tname}_{cname}", res)
            row["topology"] = tname
            row["corner"] = cname
            row["ovh_pct"] = round(ovh_pct, 2)
            row["cfm_0x12_bus_us"] = round(tb["cfm_0x12_bus_us"], 1)
            row["timing_breakdown"] = tb
            rows.append(row)
            print(
                f"{tname:<12} {cname:<13} {row['egress_total_mbps']:>7.2f} {row['sdio_busy_pct']:>5.1f}% "
                f"{row['sdio_bus_mb_s']:>8.2f} {row['cpu_headroom_pct']:>7.2f}% "
                f"{row['dl_e2e_p99_us']:>8.1f} {row['dl_e2e_p999_us']:>8.1f} "
                f"{tb['cfm_0x12_bus_us']:>8.1f} {ovh_pct:>5.1f}%"
            )
    return rows


def run_dma2_compare_mode(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int
) -> list[dict]:
    """P1: Identical-traffic comparison of sync_dma2 (0) vs async_dma2 (1) vs hw_sg (2)."""
    elf = build_sdio_fw(out_dir, opt="O2")
    cases = [
        ("T1_D40L_125us",   "T1",      [DP_PORT_WIFI_SDIO] * 4,  125.0, 16,  1),
        ("T1_ack1_125us",   "T1_ack1", [DP_PORT_WIFI_SDIO] * 4,  125.0, 16,  1),
        ("T2_4u32f_125us",  "T2",      [DP_PORT_WIFI_SDIO] * 4,  125.0, 32,  1),
        ("T3_16u128f_125us","T3",      [DP_PORT_WIFI_SDIO] * 16, 125.0, 128, 1),
        ("T4_297B_125us",   "T4",      [DP_PORT_WIFI_SDIO] * 4,  125.0, 16,  1),
    ]
    modes = ((0, "sync"), (1, "async"), (2, "hw_sg"))
    rows = []
    print(f"\n=== V0.9.5.3 P1 DMA2 Mode Comparison: sync vs async vs hw_sg (dur={duration_ms}ms, irq={irq_mode}) ===")
    print(f"{'Scenario':<17} {'Mode':<6} {'Mbps':>7} {'Cyc/F':>7} {'DMA_c':>6} {'Headrm%':>8} {'Kicks':>7} {'SG_Ch':>6} {'DL_P99':>8} {'UL_P99':>8}")
    for cname, prof, ports, agg_us, nf, chip in cases:
        base_sc = generate_traffic_scenario(
            prof, ports, agg_window_us=agg_us, n_flows=nf, duration_ms=duration_ms,
            sdio_chip_profile=chip, sec_hdr_len=sec_hdr_len,
        )
        for mid, mname in modes:
            sc = json.loads(json.dumps(base_sc))
            sc["dma2_mode"] = mid
            res = run_vp_sdio(
                vp_bin, elf, sc, out_dir, f"dma2_{cname}_{mname}", irq_mode=irq_mode,
                sim_us=duration_ms * 1000.0 * 6.0, tick_us=tick_us, bg_cycles=bg_cycles,
            )
            assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"]
            ph = res["phase_cycles_per_frame"]
            fc = res["fw_counters"]
            row = _row_summary(f"{cname}_{mname}", res)
            row["scenario"] = cname
            row["dma2_mode_name"] = mname
            row["dma_cyc_per_frame"] = round(ph["dma"], 1)
            row["encap_cyc_per_frame"] = round(ph["encap"], 1)
            row["fw_dma2_kicks"] = fc["fw_dma2_kicks"]
            row["fw_dma2_sg_chains"] = fc["fw_dma2_sg_chains"]
            row["fw_dma2_sg_descs"] = fc["fw_dma2_sg_descs"]
            rows.append(row)
            print(
                f"{cname:<17} {mname:<6} {row['egress_total_mbps']:>7.2f} {ph['total']:>7.1f} "
                f"{ph['dma']:>6.1f} {row['cpu_headroom_pct']:>7.2f}% {fc['fw_dma2_kicks']:>7d} "
                f"{fc['fw_dma2_sg_chains']:>6d} {row['dl_e2e_p99_us']:>8.1f} {row['ul_e2e_p99_us']:>8.1f}"
            )
    return rows


def run_cfm_sweep_mode(
    vp_bin: Path, out_dir: Path, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int,
    durations_ms: tuple[float, ...] = (20.0, 100.0, 500.0),
) -> list[dict]:
    """V0.9.5.3 Patch 1: 4 SDIO Confirm Policies + Timer Baseline across 20 / 100 / 500 ms (D40L 125us Typical Real)."""
    elf = build_sdio_fw(out_dir, opt="O2")
    policies = [
        ("timer",            {"sdio_cfm_mode": "timer",   "sdio_rx_0x12_inject": False, "sdio_cfm_policy": "per_batch"}),
        ("per_batch",        {"sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,  "sdio_cfm_policy": "per_batch"}),
        ("coalesced",        {"sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,  "sdio_cfm_policy": "coalesced", "sdio_cfm_coalesce_batches": 4, "sdio_cfm_timeout_us": 150.0}),
        ("piggyback",        {"sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,  "sdio_cfm_policy": "piggyback", "sdio_cfm_timeout_us": 1000.0}),
        ("piggyback_hybrid", {"sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,  "sdio_cfm_policy": "piggyback_hybrid", "sdio_cfm_timeout_us": 150.0, "sdio_cfm_low_credit_thresh": 8}),
    ]
    rows = []
    print("\n=== V0.9.5.3 Patch 1: SDIO Confirm Policy Sweep (D40L 125us, 200MHz -O2, Typical Real CMD53, Async DMA2) ===")
    print(
        f"{'Dur':<6} {'Policy':<17} {'Mbps':>7} {'AvgF/B':>7} {'MinCr':>6} {'TailUs':>8} "
        f"{'CfmBus%':>8} {'SDIO%':>6} {'PB/SA':>11} {'DL_P99':>8} {'DL_P999':>9}"
    )
    for dur_ms in durations_ms:
        base_sc = generate_traffic_scenario(
            "T1", [DP_PORT_WIFI_SDIO] * 4, agg_window_us=125.0, n_flows=16,
            duration_ms=dur_ms, sdio_chip_profile=1, sec_hdr_len=sec_hdr_len,
        )
        base_sc.update({
            "sdio_cmd53_us": 5.0,
            "sdio_block_gap_us": 0.3,
            "sdio_turnaround_us": 3.0,
            "sdio_chip_sched_us": 4.0,
            "dma2_mode": 1,
        })
        for pname, pcfg in policies:
            sc = json.loads(json.dumps(base_sc))
            sc.update(pcfg)
            res = run_vp_sdio(
                vp_bin, elf, sc, out_dir, f"cfm_{int(dur_ms)}ms_{pname}", irq_mode=irq_mode,
                sim_us=dur_ms * 1000.0 * 4.0 + 50000.0, tick_us=tick_us, bg_cycles=bg_cycles,
            )
            assert res["abi_ok"] and res["sim_done"] and res["ul_count_ok"] and res["dl_count_ok"] and res["lifecycle_ok"], (
                f"cfm_sweep failed for {dur_ms}ms {pname}"
            )
            tail_backlog_us = max(0.0, res["egress_span_us"] - dur_ms * 1000.0)
            row = _row_summary(f"{int(dur_ms)}ms_{pname}", res)
            row.update({
                "duration_ms": dur_ms,
                "policy": pname,
                "avg_sdio_tx_frames_per_batch": round(res["avg_sdio_tx_frames_per_batch"], 2),
                "min_sdio_free_credits": res["min_sdio_free_credits"],
                "tail_backlog_us": round(tail_backlog_us, 1),
                "cfm_drain_span_us": round(res["cfm_drain_span_us"], 1),
                "sdio_cfm_bus_pct": round(res["sdio_cfm_bus_pct"], 2),
                "sdio_cfm_piggyback_msgs": res["sdio_cfm_piggyback_msgs"],
                "sdio_cfm_standalone_msgs": res["sdio_cfm_standalone_msgs"],
                "sdio_cfm_emergency_flushes": res["sdio_cfm_emergency_flushes"],
                "sdio_cfm_timeout_flushes": res["sdio_cfm_timeout_flushes"],
                "sdio_cfm_tail_flushes": res["sdio_cfm_tail_flushes"],
            })
            rows.append(row)
            pb_sa = f"{res['sdio_cfm_piggyback_msgs']}/{res['sdio_cfm_standalone_msgs']}"
            print(
                f"{int(dur_ms):>3}ms  {pname:<17} {row['egress_total_mbps']:>7.2f} "
                f"{row['avg_sdio_tx_frames_per_batch']:>7.2f} {row['min_sdio_free_credits']:>6d} "
                f"{row['tail_backlog_us']:>8.1f} {row['sdio_cfm_bus_pct']:>7.2f}% "
                f"{row['sdio_busy_pct']:>5.1f}% {pb_sa:>11} "
                f"{row['dl_e2e_p99_us']:>8.1f} {row['dl_e2e_p999_us']:>9.1f}"
            )
    return rows


_SDIO_PROFILE_ALLOWED_KEYS = {
    "name", "sdio_rate_mb_s", "sdio_cmd53_us", "sdio_block_gap_us",
    "sdio_turnaround_us", "sdio_chip_sched_us", "sdio_cfm_us",
    "sdio_cfm_policy", "sdio_cfm_timeout_us", "sdio_cfm_low_credit_thresh",
    "sdio_init_credits", "sdio_reserved_credits", "sdio_max_frames",
}


_SDIO_VALID_CFM_MODES = {"timer", "rx_0x12"}
_SDIO_VALID_CFM_POLICIES = {"per_batch", "coalesced", "piggyback", "piggyback_hybrid"}


def _check_profile_num(k: str, v, allow_zero: bool, path: str) -> float:
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        raise ValueError(f"SDIO profile {path}: '{k}' must be a finite number, got {v!r}")
    fv = float(v)
    if not math.isfinite(fv):
        raise ValueError(f"SDIO profile {path}: '{k}' must be finite, got {v!r}")
    if allow_zero:
        if fv < 0.0:
            raise ValueError(f"SDIO profile {path}: '{k}' must be >= 0, got {v!r}")
    else:
        if fv <= 0.0:
            raise ValueError(f"SDIO profile {path}: '{k}' must be > 0, got {v!r}")
    return fv


def _check_profile_int(k: str, v, min_v: int, max_v: int | None, path: str) -> int:
    if isinstance(v, bool) or not isinstance(v, int):
        raise ValueError(f"SDIO profile {path}: '{k}' must be an integer, got {v!r}")
    if v < min_v or (max_v is not None and v > max_v):
        raise ValueError(f"SDIO profile {path}: '{k}' out of range [{min_v}, {max_v}], got {v!r}")
    return v


def load_sdio_profile_json(profile_path: str) -> dict:
    """Load and validate an external real-board SDIO timing calibration JSON profile."""
    if not profile_path:
        return {}
    raw = json.loads(Path(profile_path).read_text(encoding="utf-8"))
    if not isinstance(raw, dict):
        raise ValueError(f"SDIO profile JSON must be an object: {profile_path}")
    unknown = sorted(set(raw.keys()) - _SDIO_PROFILE_ALLOWED_KEYS)
    if unknown:
        raise ValueError(f"Unknown keys in SDIO profile JSON {profile_path}: {unknown}")

    out: dict = {}
    for k, v in raw.items():
        if k == "name":
            if not isinstance(v, str):
                raise ValueError(f"SDIO profile {profile_path}: 'name' must be a string")
            continue
        elif k == "sdio_rate_mb_s":
            out[k] = _check_profile_num(k, v, allow_zero=False, path=profile_path)
        elif k in ("sdio_cmd53_us", "sdio_block_gap_us", "sdio_turnaround_us",
                   "sdio_chip_sched_us", "sdio_cfm_us", "sdio_cfm_timeout_us"):
            out[k] = _check_profile_num(k, v, allow_zero=True, path=profile_path)
        elif k == "sdio_chip_profile":
            out[k] = _check_profile_int(k, v, 0, 1, profile_path)
        elif k == "sdio_cfm_mode":
            if not isinstance(v, str) or v not in _SDIO_VALID_CFM_MODES:
                raise ValueError(f"SDIO profile {profile_path}: invalid sdio_cfm_mode {v!r}")
            out[k] = v
        elif k == "sdio_cfm_policy":
            if not isinstance(v, str) or v not in _SDIO_VALID_CFM_POLICIES:
                raise ValueError(f"SDIO profile {profile_path}: invalid sdio_cfm_policy {v!r}")
            out[k] = v
        elif k == "sdio_cfm_low_credit_thresh":
            out[k] = _check_profile_int(k, v, 0, None, profile_path)
        elif k == "sdio_init_credits":
            out[k] = _check_profile_int(k, v, 1, None, profile_path)
        elif k == "sdio_reserved_credits":
            out[k] = _check_profile_int(k, v, 0, None, profile_path)
        elif k == "sdio_max_frames":
            out[k] = _check_profile_int(k, v, 1, None, profile_path)

    init_cr = out.get("sdio_init_credits", 32)
    res_cr = out.get("sdio_reserved_credits", 2)
    if res_cr >= init_cr:
        raise ValueError(
            f"SDIO profile {profile_path}: sdio_reserved_credits ({res_cr}) must be < sdio_init_credits ({init_cr})"
        )
    return out


def run_sustain_sweep_mode(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int,
    sdio_profile_overrides: dict | None = None,
) -> list[dict]:
    """V0.9.5.3 Patch 2: Sustainable Throughput Sweep (DL:UL = 2:1, 240..290 Mbps, D40L 125us Typical Real)."""
    elf = build_sdio_fw(out_dir, opt="O2")
    totals = [240.0, 250.0, 260.0, 270.0, 280.0, 290.0]
    policies = [
        ("piggyback",        {"sdio_cfm_policy": "piggyback", "sdio_cfm_timeout_us": 1000.0}),
        ("hybrid_500_6",     {"sdio_cfm_policy": "piggyback_hybrid", "sdio_cfm_timeout_us": 500.0, "sdio_cfm_low_credit_thresh": 6}),
    ]
    rows = []
    print(f"\n=== V0.9.5.3 Patch 2: Sustainable Throughput Sweep (DL:UL=2:1, {duration_ms:.0f}ms, D40L 125us Typical Real) ===")
    print(
        f"{'Offered':>8} {'Policy':<14} {'EffMbps':>8} {'DrainMs':>8} {'MinCr':>6} {'Cfm%':>6} {'PBBlk':>6} "
        f"{'SDIO%':>6} {'UL_P99':>8} {'UL_P999':>8} {'DL_P99':>8} {'DL_P999':>8}"
    )
    for tot in totals:
        dl_m = tot * 2.0 / 3.0
        ul_m = tot / 3.0
        base_sc = generate_traffic_scenario(
            "T1", [DP_PORT_WIFI_SDIO] * 4, agg_window_us=125.0, n_flows=16,
            duration_ms=duration_ms, sdio_chip_profile=1, sec_hdr_len=sec_hdr_len,
            dl_mbps_override=dl_m, ul_mbps_override=ul_m,
        )
        base_sc.update({
            "sdio_cmd53_us": 5.0, "sdio_block_gap_us": 0.3,
            "sdio_turnaround_us": 3.0, "sdio_chip_sched_us": 4.0,
            "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True, "dma2_mode": 1,
        })
        if sdio_profile_overrides:
            base_sc.update(sdio_profile_overrides)
        for pname, pcfg in policies:
            sc = json.loads(json.dumps(base_sc))
            sc.update(pcfg)
            res = run_vp_sdio(
                vp_bin, elf, sc, out_dir, f"sustain_{int(tot)}_{pname}", irq_mode=irq_mode,
                sim_us=duration_ms * 1000.0 * 3.0 + 50000.0, tick_us=tick_us, bg_cycles=bg_cycles,
            )
            assert res["abi_ok"] and res["sim_done"] and res["ul_count_ok"] and res["dl_count_ok"] and res["lifecycle_ok"]
            drain_ms = max(0.0, res["egress_span_us"] - duration_ms * 1000.0) / 1000.0
            row = _row_summary(f"{int(tot)}_{pname}", res)
            row.update({
                "offered_mbps": tot, "policy": pname, "drain_ms": round(drain_ms, 3),
                "min_sdio_free_credits": res["min_sdio_free_credits"],
                "sdio_cfm_bus_pct": round(res["sdio_cfm_bus_pct"], 2),
                "sdio_cfm_piggyback_extra_blocks": res["sdio_cfm_piggyback_extra_blocks"],
            })
            rows.append(row)
            print(
                f"{tot:>6.0f}M  {pname:<14} {row['egress_total_mbps']:>8.2f} {drain_ms:>7.2f}ms "
                f"{row['min_sdio_free_credits']:>6d} {row['sdio_cfm_bus_pct']:>5.2f}% "
                f"{row['sdio_cfm_piggyback_extra_blocks']:>6d} {row['sdio_busy_pct']:>5.1f}% "
                f"{row['ul_e2e_p99_us']:>8.1f} {res['ul_e2e_p999_us']:>8.1f} "
                f"{row['dl_e2e_p99_us']:>8.1f} {row['dl_e2e_p999_us']:>8.1f}"
            )
    return rows


def run_hybrid_sweep_mode(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int,
    sdio_profile_overrides: dict | None = None,
) -> list[dict]:
    """V0.9.5.3 Patch 2: Hybrid Joint Parameter Sweep (timeout 150..1000us x low_credit 2..8)."""
    elf = build_sdio_fw(out_dir, opt="O2")
    timeouts = [150.0, 300.0, 500.0, 750.0, 1000.0]
    low_creds = [2, 4, 6, 8]
    rows = []
    for label, dl_m, ul_m in (("260M_Sustain", 260.0 * 2.0 / 3.0, 260.0 / 3.0), ("330M_Peak", 220.0, 110.0)):
        base_sc = generate_traffic_scenario(
            "T1", [DP_PORT_WIFI_SDIO] * 4, agg_window_us=125.0, n_flows=16,
            duration_ms=duration_ms, sdio_chip_profile=1, sec_hdr_len=sec_hdr_len,
            dl_mbps_override=dl_m, ul_mbps_override=ul_m,
        )
        base_sc.update({
            "sdio_cmd53_us": 5.0, "sdio_block_gap_us": 0.3,
            "sdio_turnaround_us": 3.0, "sdio_chip_sched_us": 4.0,
            "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,
            "sdio_cfm_policy": "piggyback_hybrid", "dma2_mode": 1,
        })
        if sdio_profile_overrides:
            base_sc.update(sdio_profile_overrides)
        print(f"\n=== V0.9.5.3 Patch 2: Hybrid Joint Sweep [{label}] ({duration_ms:.0f}ms, D40L 125us Typical Real) ===")
        print(
            f"{'TmoUs':>6} {'LowCr':>5} {'EffMbps':>8} {'DrainMs':>8} {'MinCr':>5} {'Cfm%':>6} "
            f"{'PB/SA':>9} {'TmoFl':>6} {'EmgFl':>6} {'UL_P99':>8} {'DL_P99':>8}"
        )
        for tmo in timeouts:
            for lcr in low_creds:
                sc = json.loads(json.dumps(base_sc))
                sc["sdio_cfm_timeout_us"] = tmo
                sc["sdio_cfm_low_credit_thresh"] = lcr
                res = run_vp_sdio(
                    vp_bin, elf, sc, out_dir, f"hyb_{label}_{int(tmo)}_{lcr}", irq_mode=irq_mode,
                    sim_us=duration_ms * 1000.0 * 3.0 + 50000.0, tick_us=tick_us, bg_cycles=bg_cycles,
                )
                assert res["abi_ok"] and res["sim_done"] and res["ul_count_ok"] and res["dl_count_ok"] and res["lifecycle_ok"]
                drain_ms = max(0.0, res["egress_span_us"] - duration_ms * 1000.0) / 1000.0
                row = {
                    "load": label, "timeout_us": tmo, "low_credit": lcr,
                    "egress_total_mbps": round(res["egress_total_mbps"], 2),
                    "drain_ms": round(drain_ms, 3),
                    "min_sdio_free_credits": res["min_sdio_free_credits"],
                    "sdio_cfm_bus_pct": round(res["sdio_cfm_bus_pct"], 2),
                    "pb_msgs": res["sdio_cfm_piggyback_msgs"],
                    "sa_msgs": res["sdio_cfm_standalone_msgs"],
                    "tmo_flushes": res["sdio_cfm_timeout_flushes"],
                    "emg_flushes": res["sdio_cfm_emergency_flushes"],
                    "ul_p99_us": round(res["ul_e2e_p99_us"], 1),
                    "dl_p99_us": round(res["dl_e2e_p99_us"], 1),
                }
                rows.append(row)
                pb_sa = f"{row['pb_msgs']}/{row['sa_msgs']}"
                print(
                    f"{int(tmo):>6d} {lcr:>5d} {row['egress_total_mbps']:>8.2f} {drain_ms:>7.2f}ms "
                    f"{row['min_sdio_free_credits']:>5d} {row['sdio_cfm_bus_pct']:>5.2f}% "
                    f"{pb_sa:>9} {row['tmo_flushes']:>6d} {row['emg_flushes']:>6d} "
                    f"{row['ul_p99_us']:>8.1f} {row['dl_p99_us']:>8.1f}"
                )
    return rows


def run_dual_cap_sweep_mode(
    vp_bin: Path, out_dir: Path, duration_ms: float, irq_mode: str, tick_us: float, bg_cycles: int, sec_hdr_len: int,
    sdio_profile_overrides: dict | None = None,
) -> list[dict]:
    """V0.9.5.3 Patch 2: USB + D40L Dual-Interface Joint Capacity Sweep at 330 Mbps."""
    elf = build_sdio_fw(out_dir, opt="O2")
    usb_counts = [0, 1, 2, 3, 4, 5, 6, 8]
    rows = []
    print(f"\n=== V0.9.5.3 Patch 2: USB + D40L Dual-Interface 330 Mbps Sweep ({duration_ms:.0f}ms, D40L 125us Typical Real, Hybrid 500us/6) ===")
    print(
        f"{'USB%':>6} {'EffMbps':>8} {'DrainMs':>8} {'SDIO%':>6} {'USB%Bus':>8} {'CPUHead':>8} "
        f"{'MinCr':>5} {'Cfm%':>6} {'UL_P99':>8} {'DL_P99':>8} {'DL_SDIO99':>9}"
    )
    for u_cnt in usb_counts:
        ports = [DP_PORT_USB_RNDIS] * u_cnt + [DP_PORT_WIFI_SDIO] * (16 - u_cnt)
        usb_pct = 100.0 * u_cnt / 16.0
        sc = generate_traffic_scenario(
            "T1", ports, agg_window_us=125.0, n_flows=16,
            duration_ms=duration_ms, sdio_chip_profile=1, sec_hdr_len=sec_hdr_len,
        )
        sc.update({
            "sdio_cmd53_us": 5.0, "sdio_block_gap_us": 0.3,
            "sdio_turnaround_us": 3.0, "sdio_chip_sched_us": 4.0,
            "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,
            "sdio_cfm_policy": "piggyback_hybrid",
            "sdio_cfm_timeout_us": 500.0, "sdio_cfm_low_credit_thresh": 6,
            "dma2_mode": 1,
        })
        if sdio_profile_overrides:
            sc.update(sdio_profile_overrides)
        res = run_vp_sdio(
            vp_bin, elf, sc, out_dir, f"dual_usb{u_cnt}", irq_mode=irq_mode,
            sim_us=duration_ms * 1000.0 * 3.0 + 50000.0, tick_us=tick_us, bg_cycles=bg_cycles,
        )
        assert res["abi_ok"] and res["sim_done"] and res["ul_count_ok"] and res["dl_count_ok"] and res["lifecycle_ok"]
        drain_ms = max(0.0, res["egress_span_us"] - duration_ms * 1000.0) / 1000.0
        row = _row_summary(f"usb_{usb_pct:.2f}pct", res)
        row.update({
            "usb_clients": u_cnt, "usb_pct": round(usb_pct, 2), "drain_ms": round(drain_ms, 3),
            "min_sdio_free_credits": res["min_sdio_free_credits"],
            "sdio_cfm_bus_pct": round(res["sdio_cfm_bus_pct"], 2),
            "dl_sdio_e2e_p99_us": round(res["dl_sdio_e2e_p99_us"], 1),
        })
        rows.append(row)
        print(
            f"{usb_pct:>5.1f}% {row['egress_total_mbps']:>8.2f} {drain_ms:>7.2f}ms "
            f"{row['sdio_busy_pct']:>5.1f}% {row['usb_busy_pct']:>7.1f}% {row['cpu_headroom_pct']:>7.1f}% "
            f"{row['min_sdio_free_credits']:>5d} {row['sdio_cfm_bus_pct']:>5.2f}% "
            f"{row['ul_e2e_p99_us']:>8.1f} {row['dl_e2e_p99_us']:>8.1f} {row['dl_sdio_e2e_p99_us']:>9.1f}"
        )
    return rows




def run_v096_guard(vp_bin: Path, out_dir: Path) -> None:
    """Suite 17/17 (V0.9.6 Batch 1): DMA2 SSOT, Live Ctrl-Plane Churn & N22->N45 PUNT Backpressure Isolation."""
    elf_o2 = build_sdio_fw(out_dir, opt="O2")
    elf_os = build_sdio_fw(out_dir, opt="Os")

    # 17A: Real-board SDIO Profile JSON loader, strict value validation & sweep signature guard
    prof_path = ROOT / "tools" / "sdio_d40l_typical_profile.json"
    prof_ov = load_sdio_profile_json(str(prof_path))
    assert prof_ov["sdio_cmd53_us"] == 5.0 and prof_ov["sdio_cfm_timeout_us"] == 300.0 and prof_ov["sdio_cfm_low_credit_thresh"] == 6
    for bad_idx, bad_obj in enumerate((
        {"sdio_rate_mb_s": 0},
        {"sdio_rate_mb_s": -10.0},
        {"sdio_cmd53_us": -1.0},
        {"sdio_cmd53_us": float("nan")},
        {"sdio_cmd53_us": "5.0"},
        {"sdio_cmd53_us": True},
        {"sdio_cfm_policy": "bogus_policy"},
        {"sdio_cfm_mode": "invalid_mode"},
        {"sdio_init_credits": 4, "sdio_reserved_credits": 4},
        {"sdio_init_credits": 4, "sdio_reserved_credits": 6},
    )):
        bad_p = out_dir / f"bad_prof_{bad_idx}.json"
        bad_p.write_text(json.dumps(bad_obj, allow_nan=True), encoding="utf-8")
        try:
            load_sdio_profile_json(str(bad_p))
            raise AssertionError(f"17A expected ValueError for bad profile {bad_obj}")
        except ValueError:
            pass
    for fn in (run_sustain_sweep_mode, run_hybrid_sweep_mode, run_dual_cap_sweep_mode):
        assert "sdio_profile_overrides" in inspect.signature(fn).parameters, f"Missing sdio_profile_overrides on {fn.__name__}"
    print("[V0.9.6 17A] DMA2 HW-SG SSOT, SDIO Profile Validation & Sweep API Guard PASS")

    clients_p, flows_p = _make_flow_setup([DP_PORT_WIFI_SDIO, DP_PORT_WIFI_SDIO], n_flows=4)
    common_p = {
        "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
        "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 5.0,
        "sdio_block_gap_us": 0.3, "sdio_turnaround_us": 3.0, "sdio_chip_sched_us": 4.0,
        "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
        "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
        "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,
        "sdio_cfm_policy": "piggyback_hybrid", "sdio_cfm_timeout_us": 300.0,
        "sdio_cfm_low_credit_thresh": 6, "dma2_mode": 1,
        "clients": clients_p, "static_rules": [], "flows": flows_p,
    }
    def _mk_dl(k: int, ttl: int = 64, sz: int = 200) -> bytes:
        fl_k = flows_p[k % 4]
        return tcp_packet(
            str(ipaddress.IPv4Address(fl_k["remote_ip"])), fl_k["remote_port"],
            WAN_IP_STR, encode_wan_port(fl_k["idx"], fl_k["port_gen"]),
            bytes([(0x20 + k) & 0xFF]) * sz, ttl=ttl,
        )
    def _mk_ul(k: int, ttl: int = 64, sz: int = 120) -> bytes:
        fl_k = flows_p[k % 4]
        return tcp_packet(
            str(ipaddress.IPv4Address(fl_k["lan_ip"])), fl_k["lan_port"],
            str(ipaddress.IPv4Address(fl_k["remote_ip"])), fl_k["remote_port"],
            bytes([(0x60 + k) & 0xFF]) * sz, ttl=ttl,
        )

    # 17B: PUNT Ring Backpressure & Non-Blocking Tail-Drop Guard (-O2 & -Os)
    # 24 PUNT frames (TTL=1) interleaved with 24 established fast-path frames; tight punt_ring_cap=4, slow N45=250us
    dl_mix_batches = []
    for b in range(6):
        pkts = []
        for j in range(4):
            pkts.append(_mk_dl(b * 4 + j, ttl=64).hex())  # fast-path
            pkts.append(_mk_dl(b * 4 + j, ttl=1).hex())   # PUNT_TTL
        dl_mix_batches.append({
            "batch_id": b, "arrival_us": 10.0 + b * 40.0, "first_frame_id": 11000 + b * 8,
            "now_tick": 1, "l3_hex": pkts,
        })
    for opt_lbl, elf_cur in (("O2", elf_o2), ("Os", elf_os)):
        sc_17b = dict(
            common_p,
            punt_ring_cap=4,
            punt_n45_service_us=250.0,
            ul_aggregates=[],
            dl_batches=dl_mix_batches,
        )
        r_17b = run_vp_sdio(vp_bin, elf_cur, sc_17b, out_dir, f"v096_17b_punt_bp_{opt_lbl}", irq_mode="irq", sim_us=30000.0)
        assert r_17b["abi_ok"] and r_17b["sim_done"] and r_17b["lifecycle_ok"] and not r_17b["punt_err"] and r_17b["end_sdio_free_credits"] == 32
        fw_b = r_17b["fw_counters"]
        assert fw_b["fw_punt_enqueued"] + fw_b["fw_punt_ring_drops"] == 24, fw_b
        assert fw_b["fw_punt_ring_drops"] > 0, f"17B ({opt_lbl}) expected tail drops under slow N45, got {fw_b}"
        assert fw_b["n45_punt_consumed"] == fw_b["fw_punt_enqueued"], fw_b
        assert fw_b["n45_punt_peak_depth"] <= 4, fw_b
        assert r_17b["dl_fwd_frames"] == 24, f"17B ({opt_lbl}) fast-path frames lost: {r_17b['dl_fwd_frames']}"
        # Byte-for-byte original L3 verification of every N45-consumed PUNT packet
        exp_dl_by_fid = {}
        for batch_i in dl_mix_batches:
            for pi, phex in enumerate(batch_i["l3_hex"]):
                exp_dl_by_fid[batch_i["first_frame_id"] + pi] = phex
        pp_b = r_17b["punt_packets"]
        assert len(pp_b) == fw_b["n45_punt_consumed"] and len(pp_b) > 0
        for rec in pp_b:
            assert rec["is_dl"] == 1 and rec["pkt_len"] > 0 and rec["ddr_addr"] >= 0x40180000
            assert 0 <= rec["slot_id"] < 128 and rec["generation"] >= 1
            assert rec["pkt_hex"] == exp_dl_by_fid[rec["frame_id"]], f"17B ({opt_lbl}) PUNT byte mismatch fid={rec['frame_id']}"
    print(
        f"[V0.9.6 17B] N22->N45 PUNT Ring Backpressure & Tail-Drop (-O2 & -Os) PASS: "
        f"enq={fw_b['fw_punt_enqueued']} drop={fw_b['fw_punt_ring_drops']} peak={fw_b['n45_punt_peak_depth']}/4 fast_fwd=24/24"
    )

    # 17C: Sustained 20% PUNT Flood Isolation on D40L 125us Typical Real (12ms)
    # Established fast-path (~200 Mbps) + 20% TTL=1 flood with slow N45 (200us/pkt, ring cap 8)
    dl_flood = []
    ul_flood = []
    fid = 12000
    ufid = 15000
    for tick in range(96):  # 96 * 125us = 12ms
        t_us = 20.0 + tick * 125.0
        dl_pkts = [_mk_dl(tick * 3 + j, ttl=64, sz=1000).hex() for j in range(2)]
        dl_pkts.append(_mk_dl(tick, ttl=1, sz=64).hex())  # 1 PUNT per 2 fast-path (~33% pkt flood)
        dl_flood.append({"batch_id": tick, "arrival_us": t_us, "first_frame_id": fid, "now_tick": 1, "l3_hex": dl_pkts})
        fid += len(dl_pkts)
        if tick % 2 == 0:
            ul_pkts = [_mk_ul(tick, ttl=64, sz=800), _mk_ul(tick + 1, ttl=1, sz=64)]
            ul_flood.append({
                "batch_id": tick // 2, "arrival_us": t_us + 25.0, "first_frame_id": ufid,
                "expected_frames": len(ul_pkts), "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO,
                "wire_hex": _pack_sdio_rx_l3_list(ul_pkts).hex(),
            })
            ufid += len(ul_pkts)
    sc_17c = dict(
        common_p,
        punt_ring_cap=8,
        punt_n45_service_us=200.0,
        dl_batches=dl_flood,
        ul_aggregates=ul_flood,
    )
    r_17c = run_vp_sdio(vp_bin, elf_o2, sc_17c, out_dir, "v096_17c_punt_flood", irq_mode="irq", sim_us=50000.0)
    assert r_17c["abi_ok"] and r_17c["sim_done"] and r_17c["lifecycle_ok"] and r_17c["end_sdio_free_credits"] == 32
    fw_c = r_17c["fw_counters"]
    assert r_17c["dl_fwd_frames"] == 96 * 2 and r_17c["ul_fwd_frames"] == 48
    assert fw_c["fw_punt_enqueued"] + fw_c["fw_punt_ring_drops"] == 96 + 48, fw_c
    assert fw_c["fw_punt_ring_drops"] > 0 and fw_c["n45_punt_consumed"] == fw_c["fw_punt_enqueued"], fw_c
    assert not r_17c["punt_err"]
    exp_17c_by_fid = {}
    for batch_i in dl_flood:
        for pi, phex in enumerate(batch_i["l3_hex"]):
            exp_17c_by_fid[batch_i["first_frame_id"] + pi] = phex
    for tick in range(96):
        if tick % 2 == 0:
            uf0 = 15000 + (tick // 2) * 2
            exp_17c_by_fid[uf0] = _mk_ul(tick, ttl=64, sz=800).hex()
            exp_17c_by_fid[uf0 + 1] = _mk_ul(tick + 1, ttl=1, sz=64).hex()
    pp_c = r_17c["punt_packets"]
    assert len(pp_c) == fw_c["n45_punt_consumed"] and len(pp_c) > 0
    ul_punt_verified = 0
    dl_punt_verified = 0
    for rec in pp_c:
        assert rec["pkt_len"] > 0 and rec["ddr_addr"] != 0 and rec["generation"] >= 1
        assert rec["pkt_hex"] == exp_17c_by_fid[rec["frame_id"]], f"17C PUNT byte mismatch fid={rec['frame_id']}"
        if rec["is_dl"] == 1:
            dl_punt_verified += 1
        else:
            ul_punt_verified += 1
    assert ul_punt_verified > 0 and dl_punt_verified > 0, f"17C expected both UL and DL PUNTs, got ul={ul_punt_verified} dl={dl_punt_verified}"
    assert r_17c["dl_e2e_p99_us"] < 800.0, f"17C fast-path DL P99 degraded under PUNT flood: {r_17c['dl_e2e_p99_us']}"
    print(
        f"[V0.9.6 17C] PUNT Flood Isolation & Byte-Exact N45 Delivery (12ms D40L 125us Typical) PASS: "
        f"fast_dl=192/192 fast_ul=48/48 punt_enq={fw_c['fw_punt_enqueued']} (ul={ul_punt_verified},dl={dl_punt_verified}) "
        f"punt_drop={fw_c['fw_punt_ring_drops']} dl_p99={r_17c['dl_e2e_p99_us']:.1f}us min_cr={r_17c['min_sdio_free_credits']}"
    )

    # 17D: Overflow-Chain Head & Middle flow_evict Guard (-O2 & -Os)
    # Find 6 flows that hash to the exact same primary bucket b1 (causing way[0] overflow chain)
    def _fnv_hash(lan_ip: int, rem_ip: int, lport: int, rport: int, proto: int, seed: int) -> int:
        h = seed
        for b in struct.pack(">IIHHB", lan_ip, rem_ip, lport, rport, proto):
            h = ((h ^ b) * 16777619) & 0xFFFFFFFF
        return (h ^ (h >> 16)) & 0xFFFFFFFF

    c0_ip = clients_p[0]["lan_ip"]
    rem_base = int(ipaddress.IPv4Address("198.51.100.10"))
    target_b1 = None
    colliding = []
    lp_cand = 20000
    while len(colliding) < 6:
        h1 = _fnv_hash(c0_ip, rem_base, lp_cand, 443, 1, 2166136261)
        b1 = h1 & 0xFFF
        if target_b1 is None:
            target_b1 = b1
        if b1 == target_b1:
            idx_c = len(colliding)
            colliding.append({
                "idx": idx_c, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 0,
                "lan_ip": c0_ip, "remote_ip": rem_base, "lan_port": lp_cand, "remote_port": 443,
            })
        lp_cand += 1
    # Initial 4 flows fill b1/b2; then live flow_add flows 4 and 5 so way[0] becomes overflow chain 5 -> 4 -> head0
    # Wait: fill b1 all 4 ways AND put extra flows so flow 4 & 5 definitely overflow way[0] of b1
    # Even better: pick flows whose b1 == target_b1 and also fill their b2 buckets via 4 filler flows per b2, OR
    # simply pre-fill 8 flows with b1 == target_b1 and b2 == same or add 10 colliding flows so overflow is guaranteed!
    while len(colliding) < 10:
        h1 = _fnv_hash(c0_ip, rem_base, lp_cand, 443, 1, 2166136261)
        if (h1 & 0xFFF) == target_b1:
            colliding.append({
                "idx": len(colliding), "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 0,
                "lan_ip": c0_ip, "remote_ip": rem_base, "lan_port": lp_cand, "remote_port": 443,
            })
        lp_cand += 1
    # Check which colliding flows land in b1 overflow chain using the exact same 2-choice placement
    used_b = {}
    placed_where = []
    for fl in colliding:
        h1 = _fnv_hash(fl["lan_ip"], fl["remote_ip"], fl["lan_port"], fl["remote_port"], 1, 2166136261)
        h2 = _fnv_hash(fl["lan_ip"], fl["remote_ip"], fl["lan_port"], fl["remote_port"], 1, 0x9E3779B9)
        b1, b2 = h1 & 0xFFF, h2 & 0xFFF
        if used_b.get(b1, 0) < 4:
            used_b[b1] = used_b.get(b1, 0) + 1
            placed_where.append(("b1", b1))
        elif used_b.get(b2, 0) < 4:
            used_b[b2] = used_b.get(b2, 0) + 1
            placed_where.append(("b2", b2))
        else:
            placed_where.append(("ovf", b1))
    # Force an explicit 3-deep overflow chain in b1 by filling b2 of colliding[4] & colliding[5] with 4 fillers each
    fillers = []
    next_idx = len(colliding)
    for target_fl in (colliding[4], colliding[5]):
        tb2 = _fnv_hash(target_fl["lan_ip"], target_fl["remote_ip"], target_fl["lan_port"], target_fl["remote_port"], 1, 0x9E3779B9) & 0xFFF
        found_f = 0
        rp_c = 1000
        while found_f < 4:
            fh1 = _fnv_hash(c0_ip, rem_base + 1, 30000 + next_idx, rp_c, 1, 2166136261)
            if (fh1 & 0xFFF) == tb2:
                fillers.append({
                    "idx": next_idx, "proto": 1, "client_idx": 0, "client_gen": 1, "port_gen": 0,
                    "lan_ip": c0_ip, "remote_ip": rem_base + 1, "lan_port": 30000 + next_idx, "remote_port": rp_c,
                })
                next_idx += 1
                found_f += 1
            rp_c += 1
    init_flows_17d = colliding[:4] + fillers + [colliding[4], colliding[5]]
    # colliding[5] is now guaranteed head of b1.way[0] -> colliding[4] -> colliding[0]
    def _mk_ul_fl(fl_x: dict, tag_b: int) -> bytes:
        return tcp_packet(
            str(ipaddress.IPv4Address(fl_x["lan_ip"])), fl_x["lan_port"],
            str(ipaddress.IPv4Address(fl_x["remote_ip"])), fl_x["remote_port"],
            bytes([tag_b & 0xFF]) * 80, ttl=64,
        )
    ul_17d = [
        {
            "batch_id": 0, "arrival_us": 10.0, "first_frame_id": 18000, "expected_frames": 3, "now_tick": 1,
            "src_port": DP_PORT_WIFI_SDIO,
            "wire_hex": _pack_sdio_rx_l3_list([
                _mk_ul_fl(colliding[5], 0x51), _mk_ul_fl(colliding[4], 0x41), _mk_ul_fl(colliding[0], 0x01)
            ]).hex(),
        },
        {
            "batch_id": 1, "arrival_us": 200.0, "first_frame_id": 18003, "expected_frames": 3, "now_tick": 2,
            "src_port": DP_PORT_WIFI_SDIO,
            "wire_hex": _pack_sdio_rx_l3_list([
                _mk_ul_fl(colliding[5], 0x52), _mk_ul_fl(colliding[4], 0x42), _mk_ul_fl(colliding[0], 0x02)
            ]).hex(),
        },
    ]
    for opt_lbl, elf_cur in (("O2", elf_o2), ("Os", elf_os)):
        sc_17d = dict(
            common_p,
            flows=init_flows_17d,
            ul_aggregates=ul_17d,
            dl_batches=[],
            ctrl_events=[{"time_us": 100.0, "type": "flow_evict", "idx": colliding[5]["idx"]}],
        )
        r_17d = run_vp_sdio(vp_bin, elf_cur, sc_17d, out_dir, f"v096_17d_ovf_evict_{opt_lbl}", irq_mode="irq", sim_us=15000.0)
        assert r_17d["abi_ok"] and r_17d["sim_done"] and r_17d["lifecycle_ok"] and not r_17d["punt_err"]
        acts_d = {c["frame_id"]: c["action_code"] for c in r_17d["frame_completions"]}
        hit_acts = {1, 2, 9, 10}
        assert acts_d[18000] in hit_acts and acts_d[18001] in hit_acts and acts_d[18002] in hit_acts, f"17D pre-evict ({opt_lbl}): {acts_d}"
        assert acts_d[18003] == 5, f"17D evicted head should be PUNT_INDEX(5), got {acts_d}"
        assert acts_d[18004] in hit_acts and acts_d[18005] in hit_acts, f"17D surviving chain flows broken ({opt_lbl}): {acts_d}"
    print("[V0.9.6 17D] Overflow-Chain Head Eviction Preserves Surviving Flows (-O2 & -Os) PASS")

    # 17E: Auto-Shutdown Waits for Late-Scheduled ctrl_events (IRQ & WFI)
    for imode in ("irq", "wfi"):
        sc_17e = dict(
            common_p,
            ul_aggregates=[],
            dl_batches=[{
                "batch_id": 0, "arrival_us": 10.0, "first_frame_id": 19000, "now_tick": 1,
                "l3_hex": [_mk_dl(0, ttl=64, sz=100).hex()],
            }],
            ctrl_events=[{"time_us": 100.0, "type": "flow_evict", "idx": flows_p[0]["idx"]}],
        )
        r_17e = run_vp_sdio(vp_bin, elf_o2, sc_17e, out_dir, f"v096_17e_late_ctrl_{imode}", irq_mode=imode, sim_us=15000.0)
        assert r_17e["abi_ok"] and r_17e["sim_done"] and r_17e["lifecycle_ok"]
        fw_e = r_17e["fw_counters"]
        assert fw_e["ctrl_events_applied"] == 1 and fw_e["fw_ctrl_inv_processed"] == 1, f"17E ({imode}) skipped late ctrl_event: {fw_e}"
    print("[V0.9.6 17E] Auto-Shutdown Waits for Late-Scheduled ctrl_events (IRQ & WFI) PASS")

    # 17F: Legacy 'SDI1' ABI Handshake Rejection Guard
    from n22_bidi_fw_replay import n22_toolchain
    legacy_c = out_dir / "legacy_sdi1_stub.c"
    legacy_elf = out_dir / "legacy_sdi1_stub.elf"
    legacy_c.write_text(
        "#include <stdint.h>\n"
        "void n22_irq_handler(uint32_t mcause) { (void)mcause; }\n"
        "int main(void) {\n"
        "    *(volatile uint32_t *)0x10001800U = 0x53444931U;\n"
        "    for (;;) { __asm__ volatile(\"nop\"); }\n"
        "}\n",
        encoding="utf-8",
    )
    cc, cc_flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    subprocess.run(
        [
            str(cc), *cc_flags, "-Os", "-ffreestanding", "-nostdlib",
            "-msmall-data-limit=0", "-mno-relax", "-mno-save-restore",
            "-T", str(fw_dir / "n22_ul_fw.ld"),
            str(fw_dir / "n22_ul_start.S"), str(legacy_c),
            "-o", str(legacy_elf),
        ],
        check=True,
    )
    sc_17f = dict(common_p, ul_aggregates=[], dl_batches=[])
    r_17f = run_vp_sdio(vp_bin, legacy_elf, sc_17f, out_dir, "v096_17f_legacy_abi", irq_mode="irq", sim_us=5000.0, allow_fail=True)
    assert r_17f["abi_ok"] is False, f"17F expected abi_ok=False for legacy SDI1 ELF, got {r_17f}"
    print("[V0.9.6 17F] Legacy 'SDI1' ABI Handshake Rejected Immediately (abi_ok=False) PASS")

    # 17G: Bounded Slow-Path PUNT Pool Isolation Guard (20ms Mixed USB+SDIO, 1ms N45 service, cap=1/4/32, -O2 & -Os)
    clients_g, flows_g = _make_flow_setup([DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO], n_flows=4)
    common_g = dict(common_p, clients=clients_g, flows=flows_g)
    def _mk_dl_g(k: int, ttl: int = 64, sz: int = 900) -> bytes:
        fl_k = flows_g[k % 4]
        return tcp_packet(
            str(ipaddress.IPv4Address(fl_k["remote_ip"])), fl_k["remote_port"],
            WAN_IP_STR, encode_wan_port(fl_k["idx"], fl_k["port_gen"]),
            bytes([(0x40 + k) & 0xFF]) * sz, ttl=ttl,
        )
    def _mk_ul_g(k: int, ttl: int = 64, sz: int = 400) -> bytes:
        fl_k = flows_g[k % 4]
        return tcp_packet(
            str(ipaddress.IPv4Address(fl_k["lan_ip"])), fl_k["lan_port"],
            str(ipaddress.IPv4Address(fl_k["remote_ip"])), fl_k["remote_port"],
            bytes([(0x80 + k) & 0xFF]) * sz, ttl=ttl,
        )
    dl_17g = []
    ul_17g = []
    exp_17g_by_fid = {}
    fid_g = 30000
    ufid_g = 40000
    for tick in range(160):  # 160 * 125us = 20ms, 640 DL frames (5x wrap of 128-slot DL ring)
        t_us = 20.0 + tick * 125.0
        dl_pkts = [
            _mk_dl_g(tick * 3 + 0, ttl=64, sz=900).hex(),  # USB fast-path
            _mk_dl_g(tick * 3 + 1, ttl=64, sz=900).hex(),  # SDIO fast-path
            _mk_dl_g(tick * 3 + 2, ttl=64, sz=900).hex(),  # USB/SDIO alternating
            _mk_dl_g(tick, ttl=1, sz=96).hex(),            # DL PUNT (160 total)
        ]
        for pi, ph in enumerate(dl_pkts):
            exp_17g_by_fid[fid_g + pi] = ph
        dl_17g.append({"batch_id": tick, "arrival_us": t_us, "first_frame_id": fid_g, "now_tick": 1, "l3_hex": dl_pkts})
        fid_g += len(dl_pkts)
        if tick % 4 == 0:
            up0 = _mk_ul_g(tick, ttl=64, sz=400)
            up1 = _mk_ul_g(tick + 1, ttl=1, sz=80)
            exp_17g_by_fid[ufid_g] = up0.hex()
            exp_17g_by_fid[ufid_g + 1] = up1.hex()
            ul_17g.append({
                "batch_id": tick // 4, "arrival_us": t_us + 30.0, "first_frame_id": ufid_g,
                "expected_frames": 2, "now_tick": 1, "src_port": DP_PORT_WIFI_SDIO,
                "wire_hex": _pack_sdio_rx_l3_list([up0, up1]).hex(),
            })
            ufid_g += 2
    g_summary = []
    for opt_lbl, opt_elf in (("O2", elf_o2), ("Os", elf_os)):
        for cap_g in (1, 4, 32):
            sc_17g = dict(
                common_g,
                punt_ring_cap=cap_g,
                punt_n45_service_us=1000.0,  # 1 ms/pkt slow N45
                dl_batches=dl_17g,
                ul_aggregates=ul_17g,
            )
            r_17g = run_vp_sdio(vp_bin, opt_elf, sc_17g, out_dir, f"v096_17g_hol_{opt_lbl}_cap{cap_g}", irq_mode="irq", sim_us=120000.0)
            assert r_17g["abi_ok"] and r_17g["sim_done"] and r_17g["lifecycle_ok"] and not r_17g["punt_err"], (
                f"17G ({opt_lbl}, cap={cap_g}) failed lifecycle/punt_err: {r_17g['fw_counters']}"
            )
            assert r_17g["end_sdio_free_credits"] == 32
            assert r_17g["dl_fwd_frames"] == 160 * 3 and r_17g["ul_fwd_frames"] == 40
            fw_g = r_17g["fw_counters"]
            assert fw_g["fw_punt_enqueued"] + fw_g["fw_punt_ring_drops"] == 160 + 40, fw_g
            assert fw_g["n45_punt_consumed"] == fw_g["fw_punt_enqueued"] and fw_g["n45_punt_consumed"] > 0
            for rec in r_17g["punt_packets"]:
                expected_addr = 0x401C0000 + rec["slot_id"] * 2048
                assert rec["ddr_addr"] == expected_addr, f"17G PUNT not in dedicated pool: {rec}"
                assert rec["pkt_hex"] == exp_17g_by_fid[rec["frame_id"]], f"17G PUNT byte mismatch fid={rec['frame_id']}"
            assert r_17g["dl_slot_wait_us"] < 50.0, (
                f"17G ({opt_lbl}, cap={cap_g}) fast-path DL source-slot HOL blocking: dl_slot_wait_us={r_17g['dl_slot_wait_us']}"
            )
            assert r_17g["dl_e2e_p99_us"] < 800.0, (
                f"17G ({opt_lbl}, cap={cap_g}) fast-path DL P99 regressed: {r_17g['dl_e2e_p99_us']}"
            )
            g_summary.append(f"{opt_lbl}/c{cap_g}:p99={r_17g['dl_e2e_p99_us']:.0f}us,wait={r_17g['dl_slot_wait_us']:.1f}us,enq={fw_g['fw_punt_enqueued']}")
    print(f"[V0.9.6 17G] Bounded PUNT Pool Fast/Slow Isolation (20ms Mixed USB+SDIO, 1ms N45, cap=1/4/32, -O2/-Os) PASS: {' | '.join(g_summary)}")


def run_v096_b2_guard(vp_bin: Path, out_dir: Path) -> None:
    """Suite 18/18 (V0.9.6 Batch 2): Event-driven PUNT->N45 flow-install cutover,
    SDIO fault/resync & mixed-control resilience, and real-board capture calibration + Gate G7."""
    elf_o2 = build_sdio_fw(out_dir, opt="O2")
    elf_os = build_sdio_fw(out_dir, opt="Os")

    def _pack_sdio_rx_l3_list(pkts: list[bytes]) -> bytes:
        buf = bytearray()
        for l3 in pkts:
            hdr80211 = bytearray(26 + 8 + 8)
            hdr80211[0] = 0x88  # QoS Data
            hdr80211[1] = 0x41  # ToDS=1 | Protected=1
            hdr80211[34:42] = bytes([0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x08, 0x00])
            frame80211 = bytes(hdr80211) + l3
            meta = bytearray(60)
            struct.pack_into("<H", meta, 0, len(frame80211))
            meta[2] = 0x00
            struct.pack_into("<I", meta, 0x30, 0x40)
            raw = bytes(meta) + frame80211
            buf.extend(raw)
            buf.extend(bytes((-len(raw)) & 3))
        buf.extend(b"\x00\x00\x00\x00")
        pad512 = (-len(buf)) & 511
        buf.extend(bytes(pad512))
        return bytes(buf)

    # 18A: Event-Driven First-Packet PUNT -> N45 Flow-Install -> Fast-Path Cutover (-O2 & -Os)
    clients_a, _ = _make_flow_setup([DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS], n_flows=2)
    lan_ip_0 = str(ipaddress.IPv4Address(clients_a[0]["lan_ip"]))
    rem_ip_a = "198.51.100.77"
    rem_ip_b = "198.51.100.88"
    base_a = {
        "wan_ip": WAN_IP, "dtd_depth": 4, "dtd_us": 3.0,
        "sdio_chip_profile": 1, "sdio_rate_mb_s": 50.0, "sdio_cmd53_us": 5.0,
        "sdio_block_gap_us": 0.3, "sdio_turnaround_us": 3.0, "sdio_chip_sched_us": 4.0,
        "sdio_cfm_us": 15.0, "sdio_init_credits": 32, "sdio_reserved_credits": 2,
        "sdio_max_frames": 28, "sdio_adma_max_descs": 136,
        "sdio_cfm_mode": "rx_0x12", "sdio_rx_0x12_inject": True,
        "sdio_cfm_policy": "piggyback_hybrid", "sdio_cfm_timeout_us": 300.0,
        "sdio_cfm_low_credit_thresh": 6, "dma2_mode": 1,
        "clients": clients_a, "static_rules": [], "flows": [],
        "punt_auto_install": True, "punt_install_base_idx": 10,
    }

    for opt_lbl, opt_elf in (("O2", elf_o2), ("Os", elf_os)):
        # 18A-1: Empty flow table -> SYN PUNT + concurrent pkt1 dedup -> UL & DL fast-path cutover
        syn_a = tcp_packet(lan_ip_0, 41000, rem_ip_a, 443, b"", ttl=64, flags=0x02)
        p1_a  = tcp_packet(lan_ip_0, 41000, rem_ip_a, 443, b"CONCURRENT_BEFORE_INSTALL", ttl=64, flags=0x10)
        p2_a  = tcp_packet(lan_ip_0, 41000, rem_ip_a, 443, b"FASTPATH_AFTER_CUTOVER_2", ttl=64, flags=0x10)
        p3_a  = tcp_packet(lan_ip_0, 41000, rem_ip_a, 443, b"FASTPATH_AFTER_CUTOVER_3", ttl=64, flags=0x10)
        dl_a  = tcp_packet(rem_ip_a, 443, WAN_IP_STR, encode_wan_port(10, 0), b"DL_FASTPATH_REPLY_A", ttl=64, flags=0x10)
        ul_aggs_1 = [
            {"batch_id": 0, "arrival_us": 20.0,  "first_frame_id": 5000, "expected_frames": 1, "now_tick": 1,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([syn_a]).hex()},
            {"batch_id": 1, "arrival_us": 80.0,  "first_frame_id": 5001, "expected_frames": 1, "now_tick": 1,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([p1_a]).hex()},
            {"batch_id": 2, "arrival_us": 450.0, "first_frame_id": 5002, "expected_frames": 2, "now_tick": 2,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([p2_a, p3_a]).hex()},
        ]
        dl_batches_1 = [
            {"batch_id": 0, "arrival_us": 520.0, "first_frame_id": 5100, "now_tick": 2, "l3_hex": [dl_a.hex()]},
        ]
        sc_a1 = dict(base_a, punt_ring_cap=8, punt_n45_service_us=200.0, ul_aggregates=ul_aggs_1, dl_batches=dl_batches_1)
        r_a1 = run_vp_sdio(vp_bin, opt_elf, sc_a1, out_dir, f"v096_18a1_cutover_{opt_lbl}", irq_mode="irq", sim_us=20000.0)
        assert r_a1["abi_ok"] and r_a1["sim_done"] and r_a1["lifecycle_ok"] and not r_a1["punt_err"], r_a1["fw_counters"]
        fw_a1 = r_a1["fw_counters"]
        assert fw_a1["n45_flows_installed"] == 1 and fw_a1["n45_flows_dedup"] == 1, f"18A-1 ({opt_lbl}) expected 1 install + 1 dedup: {fw_a1}"
        assert r_a1["ul_fwd_frames"] == 2 and r_a1["dl_fwd_frames"] == 1, f"18A-1 ({opt_lbl}) fast-path cutover failed: ul={r_a1['ul_fwd_frames']} dl={r_a1['dl_fwd_frames']}"
        exp_p2_snat = expected_snat(p2_a, WAN_IP_STR, encode_wan_port(10, 0)).hex()
        exp_p3_snat = expected_snat(p3_a, WAN_IP_STR, encode_wan_port(10, 0)).hex()
        assert r_a1["dtd_l3_hex"].get("5002") == exp_p2_snat, f"18A-1 ({opt_lbl}) SNAT mismatch fid=5002"
        assert r_a1["dtd_l3_hex"].get("5003") == exp_p3_snat, f"18A-1 ({opt_lbl}) SNAT mismatch fid=5003"
        pp_map = {rec["frame_id"]: rec for rec in r_a1["punt_packets"]}
        assert pp_map[5000]["pkt_hex"] == syn_a.hex() and pp_map[5000]["installed_idx"] == 10
        assert pp_map[5001]["pkt_hex"] == p1_a.hex() and pp_map[5001]["installed_idx"] == -1

        # 18A-2: Tail-drop retry (cap=1) + flow_evict + re-establish on same slot
        blocker = tcp_packet(lan_ip_0, 41999, rem_ip_b, 80, b"BLOCK_CAP1", ttl=1, flags=0x10)
        syn_b   = tcp_packet(lan_ip_0, 42000, rem_ip_b, 443, b"", ttl=64, flags=0x02)
        data_b1 = tcp_packet(lan_ip_0, 42000, rem_ip_b, 443, b"FLOW_B_FIRST_LIFE", ttl=64, flags=0x10)
        data_b2 = tcp_packet(lan_ip_0, 42000, rem_ip_b, 443, b"FLOW_B_POST_EVICT_MISS", ttl=64, flags=0x10)
        data_b3 = tcp_packet(lan_ip_0, 42000, rem_ip_b, 443, b"FLOW_B_REESTABLISHED_FAST", ttl=64, flags=0x10)
        ul_aggs_2 = [
            {"batch_id": 0, "arrival_us": 20.0,   "first_frame_id": 6000, "expected_frames": 2, "now_tick": 1,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([blocker, syn_b]).hex()},
            {"batch_id": 1, "arrival_us": 400.0,  "first_frame_id": 6002, "expected_frames": 1, "now_tick": 2,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([syn_b]).hex()},
            {"batch_id": 2, "arrival_us": 800.0,  "first_frame_id": 6003, "expected_frames": 1, "now_tick": 3,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_b1]).hex()},
            {"batch_id": 3, "arrival_us": 1100.0, "first_frame_id": 6004, "expected_frames": 1, "now_tick": 4,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_b2]).hex()},
            {"batch_id": 4, "arrival_us": 1500.0, "first_frame_id": 6005, "expected_frames": 1, "now_tick": 5,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_b3]).hex()},
        ]
        sc_a2 = dict(
            base_a,
            punt_ring_cap=1,
            punt_n45_service_us=250.0,
            ul_aggregates=ul_aggs_2,
            dl_batches=[],
            ctrl_events=[{"time_us": 950.0, "type": "flow_evict", "idx": 10}],
        )
        r_a2 = run_vp_sdio(vp_bin, opt_elf, sc_a2, out_dir, f"v096_18a2_retry_reest_{opt_lbl}", irq_mode="irq", sim_us=25000.0)
        assert r_a2["abi_ok"] and r_a2["sim_done"] and r_a2["lifecycle_ok"] and not r_a2["punt_err"], r_a2["fw_counters"]
        fw_a2 = r_a2["fw_counters"]
        assert fw_a2["fw_punt_ring_drops"] == 1, f"18A-2 ({opt_lbl}) expected 1 tail-drop on cap=1: {fw_a2}"
        assert fw_a2["n45_flows_installed"] == 2, f"18A-2 ({opt_lbl}) expected 2 installs (initial + re-establish): {fw_a2}"
        assert r_a2["ul_fwd_frames"] == 2, f"18A-2 ({opt_lbl}) expected 2 fast-path UL forwards (6003 & 6005): {r_a2['ul_fwd_frames']}"
        assert r_a2["dtd_l3_hex"].get("6003") == expected_snat(data_b1, WAN_IP_STR, encode_wan_port(10, 0)).hex()
        assert r_a2["dtd_l3_hex"].get("6005") == expected_snat(data_b3, WAN_IP_STR, encode_wan_port(10, 0)).hex()

        # 18A-3: Client lease gen bump (PUNT_CLIENT_GEN) + original slot reused by another flow -> must NOT falsely dedup
        syn_c   = tcp_packet(lan_ip_0, 43000, rem_ip_b, 443, b"", ttl=64, flags=0x02)
        data_c1 = tcp_packet(lan_ip_0, 43000, rem_ip_b, 443, b"FLOW_C_GEN1_FAST", ttl=64, flags=0x10)
        data_c2 = tcp_packet(lan_ip_0, 43000, rem_ip_b, 443, b"FLOW_C_GEN2_PUNT", ttl=64, flags=0x10)
        data_c3 = tcp_packet(lan_ip_0, 43000, rem_ip_b, 443, b"FLOW_C_GEN2_FAST", ttl=64, flags=0x10)
        data_c4 = tcp_packet(lan_ip_0, 43000, rem_ip_b, 443, b"FLOW_C_SLOT_REUSED_PUNT", ttl=64, flags=0x10)
        data_c5 = tcp_packet(lan_ip_0, 43000, rem_ip_b, 443, b"FLOW_C_NEW_SLOT_FAST", ttl=64, flags=0x10)
        data_d1 = tcp_packet(lan_ip_0, 44000, "198.51.100.77", 8080, b"FLOW_D_OCCUPIED_SLOT10", ttl=64, flags=0x10)
        ul_aggs_3 = [
            {"batch_id": 0, "arrival_us": 20.0,   "first_frame_id": 6100, "expected_frames": 1, "now_tick": 1,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([syn_c]).hex()},
            {"batch_id": 1, "arrival_us": 200.0,  "first_frame_id": 6101, "expected_frames": 1, "now_tick": 2,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_c1]).hex()},
            {"batch_id": 2, "arrival_us": 450.0,  "first_frame_id": 6102, "expected_frames": 1, "now_tick": 3,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_c2]).hex()},
            {"batch_id": 3, "arrival_us": 650.0,  "first_frame_id": 6103, "expected_frames": 1, "now_tick": 4,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_c3]).hex()},
            {"batch_id": 4, "arrival_us": 950.0,  "first_frame_id": 6104, "expected_frames": 1, "now_tick": 5,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_c4]).hex()},
            {"batch_id": 5, "arrival_us": 1200.0, "first_frame_id": 6105, "expected_frames": 2, "now_tick": 6,
             "src_port": DP_PORT_WIFI_SDIO, "wire_hex": _pack_sdio_rx_l3_list([data_c5, data_d1]).hex()},
        ]
        sc_a3 = dict(
            base_a,
            punt_ring_cap=4,
            punt_n45_service_us=40.0,
            ul_aggregates=ul_aggs_3,
            dl_batches=[],
            ctrl_events=[
                {"time_us": 320.0, "type": "client_update", "idx": 0, "client_gen": 2},
                {"time_us": 780.0, "type": "flow_evict", "idx": 10},
                {"time_us": 820.0, "type": "flow_add", "flow": {
                    "idx": 10, "proto": 1, "client_idx": 0, "client_gen": 2, "port_gen": 0,
                    "lan_ip": int(ipaddress.IPv4Address(lan_ip_0)),
                    "remote_ip": int(ipaddress.IPv4Address("198.51.100.77")),
                    "lan_port": 44000, "remote_port": 8080,
                }},
            ],
        )
        r_a3 = run_vp_sdio(vp_bin, opt_elf, sc_a3, out_dir, f"v096_18a3_lease_reuse_{opt_lbl}", irq_mode="irq", sim_us=25000.0)
        assert r_a3["abi_ok"] and r_a3["sim_done"] and r_a3["lifecycle_ok"] and not r_a3["punt_err"], r_a3["fw_counters"]
        fw_a3 = r_a3["fw_counters"]
        assert fw_a3["n45_flows_installed"] == 3 and fw_a3["n45_flows_dedup"] == 0, (
            f"18A-3 ({opt_lbl}) expected 3 installs (init + lease refresh + fresh slot after reuse) & 0 dedup: {fw_a3}"
        )
        assert r_a3["ul_fwd_frames"] == 4, f"18A-3 ({opt_lbl}) expected 4 UL forwards (6101, 6103, 6105, 6106): {r_a3['ul_fwd_frames']}"
        assert r_a3["dtd_l3_hex"].get("6101") == expected_snat(data_c1, WAN_IP_STR, encode_wan_port(10, 0)).hex()
        assert r_a3["dtd_l3_hex"].get("6103") == expected_snat(data_c3, WAN_IP_STR, encode_wan_port(10, 0)).hex()
        assert r_a3["dtd_l3_hex"].get("6105") == expected_snat(data_c5, WAN_IP_STR, encode_wan_port(11, 0)).hex()
        assert r_a3["dtd_l3_hex"].get("6106") == expected_snat(data_d1, WAN_IP_STR, encode_wan_port(10, 0)).hex()
    print("[V0.9.6 18A] Event-Driven PUNT->N45 Flow-Install Cutover, Dedup, Tail-Drop Retry, Lease Refresh & Slot Reuse (-O2 & -Os) PASS")

    # 18B: SDIO Lost-0x12 Watchdog Credit Reclamation & Mixed 0x11/0x13/Malformed RX Resilience (-O2 & -Os)
    clients_b, flows_b = _make_flow_setup([DP_PORT_WIFI_SDIO, DP_PORT_WIFI_SDIO], n_flows=2)
    fl_b0 = flows_b[0]
    lan_b0 = str(ipaddress.IPv4Address(fl_b0["lan_ip"]))
    rem_b0 = str(ipaddress.IPv4Address(fl_b0["remote_ip"]))

    def _mk_sdio_msg_member(mtype: int, body: bytes) -> bytes:
        hdr = struct.pack("<HBB", len(body), mtype & 0xFF, 0)
        raw = hdr + body
        return raw + bytes((-len(raw)) & 3)

    def _mk_sdio_data_member(l3: bytes) -> bytes:
        hdr80211 = bytearray(26 + 8 + 8)
        hdr80211[0] = 0x88
        hdr80211[1] = 0x41
        hdr80211[34:42] = bytes([0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00, 0x08, 0x00])
        frame80211 = bytes(hdr80211) + l3
        meta = bytearray(60)
        struct.pack_into("<H", meta, 0, len(frame80211))
        meta[2] = 0x00
        struct.pack_into("<I", meta, 0x30, 0x40)
        raw = bytes(meta) + frame80211
        return raw + bytes((-len(raw)) & 3)

    for opt_lbl, opt_elf in (("O2", elf_o2), ("Os", elf_os)):
        # 18B-1: Drop ALL 4 usable credits' 0x12 confirms (init=6, reserved=2) -> watchdog reclaims -> remaining 8 frames complete + late dup 0x12 ignored
        dl_b1 = [
            tcp_packet(rem_b0, fl_b0["remote_port"], WAN_IP_STR, encode_wan_port(fl_b0["idx"], fl_b0["port_gen"]),
                       bytes([(0x30 + i) & 0xFF]) * 180, ttl=64)
            for i in range(12)
        ]
        # Inject a late duplicate 0x12 for hostid=1 at t=800us (after watchdog at ~260us already reclaimed it)
        late_dup_wire = bytearray(_mk_sdio_msg_member(0x12, struct.pack("<I", 1)))
        late_dup_wire.extend(b"\x00\x00\x00\x00")
        late_dup_wire.extend(bytes((-len(late_dup_wire)) & 511))
        sc_b1 = dict(
            base_a,
            clients=clients_b, flows=flows_b, punt_auto_install=False,
            sdio_init_credits=6, sdio_reserved_credits=2, sdio_max_frames=4,
            sdio_cfm_policy="per_batch", sdio_cfm_us=20.0,
            sdio_drop_cfm_hostids=[1, 2, 3, 4],
            sdio_cfm_watchdog_us=250.0,
            dl_batches=[
                {"batch_id": b, "arrival_us": 20.0 + b * 40.0, "first_frame_id": 7000 + b * 4, "now_tick": 1,
                 "l3_hex": [p.hex() for p in dl_b1[b * 4:(b + 1) * 4]]}
                for b in range(3)
            ],
            ul_aggregates=[
                {"batch_id": 0, "arrival_us": 900.0, "first_frame_id": 7100, "expected_frames": 0, "now_tick": 2,
                 "src_port": DP_PORT_WIFI_SDIO, "wire_hex": bytes(late_dup_wire).hex()},
            ],
        )
        r_b1 = run_vp_sdio(vp_bin, opt_elf, sc_b1, out_dir, f"v096_18b1_watchdog_{opt_lbl}", irq_mode="irq", sim_us=30000.0)
        assert r_b1["abi_ok"] and r_b1["sim_done"] and r_b1["lifecycle_ok"], f"18B-1 ({opt_lbl}) failed: {r_b1}"
        assert r_b1["sdio_cfm_dropped_hostids"] == 4 and r_b1["sdio_cfm_watchdog_reclaims"] == 4, (
            f"18B-1 ({opt_lbl}) watchdog mismatch: drop={r_b1['sdio_cfm_dropped_hostids']} rec={r_b1['sdio_cfm_watchdog_reclaims']}"
        )
        assert r_b1["sdio_cfm_dup_hostids"] >= 1, f"18B-1 ({opt_lbl}) late dup 0x12 not rejected: {r_b1['sdio_cfm_dup_hostids']}"
        assert r_b1["dl_fwd_frames"] == 12 and r_b1["end_sdio_free_credits"] == 6, (
            f"18B-1 ({opt_lbl}) recovery incomplete: dl={r_b1['dl_fwd_frames']} cr={r_b1['end_sdio_free_credits']}"
        )

        # 18B-2: Mixed 0x11/0x13 (incl. 200B oversized log > 160B scratch) + valid UL data + truncated/malformed RX agg -> zero owner leak
        ul_good_0 = tcp_packet(lan_b0, fl_b0["lan_port"], rem_b0, fl_b0["remote_port"], b"MIXED_CTRL_GOOD_0", ttl=64)
        ul_good_1 = tcp_packet(lan_b0, fl_b0["lan_port"], rem_b0, fl_b0["remote_port"], b"POST_MALFORMED_GOOD_1", ttl=64)
        mixed_wire = bytearray()
        mixed_wire.extend(_mk_sdio_msg_member(0x11, b"CTRL_RESP_OK" * 2))        # 24B 0x11
        mixed_wire.extend(_mk_sdio_msg_member(0x13, b"L" * 200))                  # 200B 0x13 (> 160B scratch!)
        mixed_wire.extend(_mk_sdio_data_member(ul_good_0))                        # valid UL data
        mixed_wire.extend(_mk_sdio_msg_member(0x91, b"CTRL_HIGHBIT"))             # 0x91 -> 0x11 via 7-bit mask
        mixed_wire.extend(b"\x00\x00\x00\x00")
        mixed_wire.extend(bytes((-len(mixed_wire)) & 511))

        # Truncated/malformed RX aggregate: claims 400B data member inside 128B buffer -> must abort safely & release owner
        malformed_wire = bytearray(128)
        struct.pack_into("<HBB", malformed_wire, 0, 400, 0x00, 0)

        # Follow-up valid RX aggregate proving pipeline & owners are 100% healthy after malformed aggregate
        followup_wire = _pack_sdio_rx_l3_list([ul_good_1])

        sc_b2 = dict(
            base_a,
            clients=clients_b, flows=flows_b, punt_auto_install=False,
            dl_batches=[],
            ul_aggregates=[
                {"batch_id": 0, "arrival_us": 20.0,  "first_frame_id": 8000, "expected_frames": 1, "now_tick": 1,
                 "src_port": DP_PORT_WIFI_SDIO, "wire_hex": bytes(mixed_wire).hex()},
                {"batch_id": 1, "arrival_us": 120.0, "first_frame_id": 8010, "expected_frames": 0, "now_tick": 1,
                 "src_port": DP_PORT_WIFI_SDIO, "wire_hex": bytes(malformed_wire).hex()},
                {"batch_id": 2, "arrival_us": 220.0, "first_frame_id": 8020, "expected_frames": 1, "now_tick": 2,
                 "src_port": DP_PORT_WIFI_SDIO, "wire_hex": followup_wire.hex()},
            ],
        )
        r_b2 = run_vp_sdio(vp_bin, opt_elf, sc_b2, out_dir, f"v096_18b2_mixed_ctrl_{opt_lbl}", irq_mode="irq", sim_us=20000.0)
        assert r_b2["abi_ok"] and r_b2["sim_done"] and r_b2["lifecycle_ok"] and len(r_b2["owner_releases"]) == 3, (
            f"18B-2 ({opt_lbl}) owner leak or lifecycle failure: {r_b2}"
        )
        assert r_b2["sdio_rx_0x11_msgs"] == 2 and r_b2["sdio_rx_0x13_msgs"] == 1, (
            f"18B-2 ({opt_lbl}) expected 2x0x11 + 1x0x13, got {r_b2['sdio_rx_0x11_msgs']}/{r_b2['sdio_rx_0x13_msgs']}"
        )
        assert r_b2["fw_counters"]["fw_ul_agg_errors"] == 1, f"18B-2 ({opt_lbl}) malformed agg not caught: {r_b2['fw_counters']}"
        assert r_b2["ul_fwd_frames"] == 2
        assert r_b2["dtd_l3_hex"].get("8000") == expected_snat(ul_good_0, WAN_IP_STR, encode_wan_port(fl_b0["idx"], fl_b0["port_gen"])).hex()
        assert r_b2["dtd_l3_hex"].get("8020") == expected_snat(ul_good_1, WAN_IP_STR, encode_wan_port(fl_b0["idx"], fl_b0["port_gen"])).hex()
    print("[V0.9.6 18B] SDIO Lost-0x12 Watchdog Credit Recovery, Late Dup Reject & Mixed 0x11/0x13/Malformed RX Isolation (-O2 & -Os) PASS")

    # 18C: Real-Board CMD53 Capture Calibration Tool + Gate G7 ELF ILM/DLM/Stack Budget Gate (-O2 & -Os)
    tools_dir = str(ROOT / "tools")
    if tools_dir not in sys.path:
        sys.path.insert(0, tools_dir)
    from sdio_capture_cal import (
        audit_elf_gate_g7,
        calibrate_profile_from_samples,
        predict_cmd53_dur_us,
        run_self_test as run_capture_cal_self_test,
    )

    cal_res = run_capture_cal_self_test()
    assert cal_res["rx"]["ok"] and cal_res["tx_dw"]["ok"] and cal_res["tx_d40l"]["ok"], cal_res
    g7_o2 = audit_elf_gate_g7(elf_o2)
    g7_os = audit_elf_gate_g7(elf_os)
    assert g7_o2["gate_g7_ok"], f"18C Gate G7 failed for -O2: {g7_o2}"
    assert g7_os["gate_g7_ok"], f"18C Gate G7 failed for -Os: {g7_os}"

    # 18C Negative Guard 1: Synthetic out-of-bounds ELF32 binaries (SRAM OOB, reserved DLM gap, PT_LOAD LMA overflow)
    def _mk_synth_elf(sec_specs: list[tuple[str, int, int]], ph_specs: list[tuple[int, int, int, int]] | None = None) -> bytes:
        shstr = bytearray(b"\x00")
        sh_entries = [struct.pack("<IIIIIIIIII", 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)]
        for sname, saddr, ssize in sec_specs:
            noff = len(shstr)
            shstr += sname.encode("ascii") + b"\x00"
            sh_entries.append(struct.pack("<IIIIIIIIII", noff, 1, 0x2, saddr, 0, ssize, 0, 0, 4, 0))
        shstr_name_off = len(shstr)
        shstr += b".shstrtab\x00"
        ph_list = ph_specs or []
        ph_off = 52 if ph_list else 0
        shstr_file_off = 52 + len(ph_list) * 32
        sh_off = shstr_file_off + len(shstr)
        sh_entries.append(struct.pack("<IIIIIIIIII", shstr_name_off, 3, 0, 0, shstr_file_off, len(shstr), 0, 0, 1, 0))
        ehdr = struct.pack(
            "<16sHHIIIIIHHHHHH",
            b"\x7fELF\x01\x01\x01" + b"\x00" * 9,
            2, 243, 1, 0, ph_off, sh_off, 0, 52, 32, len(ph_list), 40, len(sh_entries), len(sh_entries) - 1,
        )
        ph_bytes = b"".join(struct.pack("<IIIIIIII", 1, 0, va, pa, fsz, msz, 5, 4) for va, pa, fsz, msz in ph_list)
        return ehdr + ph_bytes + bytes(shstr) + b"".join(sh_entries)

    oob_cases = [
        ("sram_oob.elf", [(".text", 0x00000000, 0x1000), (".oob", 0x20000000, 0x100)], []),
        ("dlm_gap_oob.elf", [(".text", 0x00000000, 0x1000), (".gap", 0x10008000, 0x100)], []),
        ("ilm_lma_overflow.elf", [(".text", 0x00000000, 0xF800), (".data", 0x1000A000, 0x1000)],
         [(0x00000000, 0x00000000, 0xF800, 0xF800), (0x1000A000, 0x0000F800, 0x1000, 0x1000)]),
        ("dlm_ptload_stack_exhaust.elf", [(".text", 0x00000000, 0x1000), (".bss", 0x1000A000, 0x8)],
         [(0x00000000, 0x00000000, 0x1000, 0x1000), (0x1000A000, 0x00001000, 0x0, 0x6000)]),
    ]
    cal_tool = ROOT / "tools" / "sdio_capture_cal.py"
    for fname, secs, phs in oob_cases:
        ef = out_dir / fname
        ef.write_bytes(_mk_synth_elf(secs, phs))
        g7_neg = audit_elf_gate_g7(ef)
        assert not g7_neg["gate_g7_ok"], f"18C OOB ELF {fname} was wrongly accepted: {g7_neg}"
        if fname == "dlm_ptload_stack_exhaust.elf":
            assert g7_neg["stack_headroom_bytes"] == 0, f"Expected 0 stack headroom for full-DATA PT_LOAD: {g7_neg}"

    # 18C Negative Guard 2: Corrupted RX & TX captures must return non-zero exit code from CLI
    bad_rx = out_dir / "bad_rx.bin"
    bad_rx.write_bytes(b"\xFF" * 100)
    cp_rx = subprocess.run([sys.executable, str(cal_tool), "--rx-bin", str(bad_rx)], capture_output=True, text=True)
    assert cp_rx.returncode != 0 and json.loads(cp_rx.stdout)["rx"]["ok"] is False, (cp_rx.returncode, cp_rx.stdout)
    bad_tx = out_dir / "bad_tx.bin"
    bad_tx.write_bytes(b"\xAA" * 512)
    cp_tx = subprocess.run([sys.executable, str(cal_tool), "--tx-bin", str(bad_tx)], capture_output=True, text=True)
    assert cp_tx.returncode != 0 and json.loads(cp_tx.stdout)["tx"]["ok"] is False, (cp_tx.returncode, cp_tx.stdout)

    # 18C Replay Parity Guard: Calibrated profile replayed in real VP matches predicted CMD53 bus busy duration
    cal_prof = cal_res["profile"]
    ul_cal_pkt = tcp_packet(lan_b0, fl_b0["lan_port"], rem_b0, fl_b0["remote_port"], b"C" * 180, ttl=64, flags=0x10)
    ul_cal_wire = _pack_sdio_rx_l3_list([ul_cal_pkt])
    ul_cal_blks = (len(ul_cal_wire) + 511) // 512
    sc_cal = dict(
        sc_b2,
        ul_aggregates=[{
            "batch_id": 0, "arrival_us": 20.0, "first_frame_id": 8500, "expected_frames": 1, "now_tick": 1,
            "src_port": DP_PORT_WIFI_SDIO, "wire_hex": ul_cal_wire.hex(),
        }],
        dl_batches=[],
        sdio_rate_mb_s=cal_prof["sdio_rate_mb_s"],
        sdio_cmd53_us=cal_prof["sdio_cmd53_us"],
        sdio_block_gap_us=cal_prof["sdio_block_gap_us"],
        sdio_chip_sched_us=cal_prof["sdio_chip_sched_us"],
        sdio_turnaround_us=cal_prof["sdio_turnaround_us"],
        sdio_cfm_us=cal_prof["sdio_cfm_us"],
        sdio_cfm_policy=cal_prof["sdio_cfm_policy"],
    )
    r_cal = run_vp_sdio(vp_bin, elf_o2, sc_cal, out_dir, "v096_18c_cal_replay", irq_mode="irq", sim_us=5000.0)
    exp_bus_us = predict_cmd53_dur_us(cal_prof, ul_cal_blks, turnaround=False)
    got_bus_us = float(r_cal["sdio_total_busy_us"])
    assert abs(got_bus_us - exp_bus_us) < 0.05, f"18C calibration replay deviation: got={got_bus_us}, exp={exp_bus_us}"

    # 18C Staged-SDIO Flow-Eviction Guard (-O2/-Os x SYNC/ASYNC/HW_SG): evicted staged frames must punt (action 15)
    for opt_lbl, elf_path in (("O2", elf_o2), ("Os", elf_os)):
        for dmode in (0, 1, 2):
            sc_ev = generate_traffic_scenario("T2", [2, 1], 50, n_flows=2, duration_ms=1)
            sc_ev.update(ul_aggregates=[], dl_batches=[], sdio_init_credits=3,
                         sdio_reserved_credits=2, sdio_cfm_us=1000, dma2_mode=dmode)
            ev_pkts = []
            for idx_i, fi in enumerate((0, 0, 0, 0, 1)):
                fl = sc_ev["flows"][fi]
                pkt = tcp_packet(
                    str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                    WAN_IP_STR, encode_wan_port(fl["idx"], 0), bytes([80 + idx_i]) * 257,
                )
                ev_pkts.append(pkt.hex())
            sc_ev["dl_batches"] = [dict(batch_id=0, arrival_us=10, first_frame_id=100, now_tick=1, l3_hex=ev_pkts)]
            sc_ev["ctrl_events"] = [dict(time_us=200, type="flow_evict", idx=sc_ev["flows"][0]["idx"])]
            r_ev = run_vp_sdio(vp_bin, elf_path, sc_ev, out_dir, f"v096_18c_staged_evict_{opt_lbl}_{dmode}",
                               irq_mode="irq", tick_us=1000, sim_us=20000)
            ev_acts = {x["frame_id"]: x["action_code"] for x in r_ev["frame_completions"]}
            assert r_ev["sim_done"] and r_ev["lifecycle_ok"] and r_ev["dl_count_ok"], (opt_lbl, dmode, r_ev)
            assert r_ev["fw_counters"]["ctrl_events_applied"] == 1 and r_ev["fw_counters"]["fw_ctrl_inv_processed"] == 1
            assert r_ev["dl_fwd_frames"] == 2 and all(ev_acts.get(fid) == 15 for fid in (101, 102, 103)), (opt_lbl, dmode, ev_acts, r_ev["dl_fwd_frames"])

    print(
        f"[V0.9.6 18C] Real-Board CMD53 Capture Calibrator (VP replay={got_bus_us:.2f}us vs {exp_bus_us:.2f}us), "
        f"Staged-Evict 6/6, Bad-Capture RC!=0 & Gate G7 ELF Budget (+4 OOB/Stack Neg) PASS: "
        f"-O2 ILM={g7_o2['ilm_span']}B/{g7_o2['ilm_limit']}B ({g7_o2['ilm_util_pct']}%) stack_hdrm={g7_o2['stack_headroom_bytes']}B | "
        f"-Os ILM={g7_os['ilm_span']}B/{g7_os['ilm_limit']}B ({g7_os['ilm_util_pct']}%) stack_hdrm={g7_os['stack_headroom_bytes']}B"
    )


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("golden", "paths", "split_sweep", "timer_sweep", "v0953_guard", "sdio_cal", "dma2_compare", "cfm_sweep", "sustain_sweep", "hybrid_sweep", "dual_cap_sweep", "v096_guard", "v096_b2_guard", "all"), default="golden")
    ap.add_argument("--duration-ms", type=float, default=12.0)
    ap.add_argument("--irq-mode", choices=("poll", "wfi", "irq"), default="irq")
    ap.add_argument("--tick-us", type=float, default=1000.0)
    ap.add_argument("--bg-cycles", type=int, default=2000)
    ap.add_argument("--sec-hdr-len", type=int, default=8)
    ap.add_argument("--sdio-profile-json", type=str, default="", help="Real-board SDIO timing JSON override")
    ap.add_argument("--json-out", type=str, default="")
    args = ap.parse_args()

    sdio_profile_overrides = load_sdio_profile_json(args.sdio_profile_json)
    vp_bin = build(with_vpp=True)

    summary = {}
    with tempfile.TemporaryDirectory(prefix="u380_sdio_") as td:
        out_dir = Path(td)
        if args.mode in ("golden", "all"):
            test_golden_vectors(vp_bin, out_dir, opts=("O2", "Os"))
            summary["golden"] = "PASS"
        if args.mode in ("paths", "all"):
            summary["paths"] = run_paths_mode(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len,
            )
        if args.mode in ("split_sweep", "all"):
            summary["split_sweep"] = run_split_sweep(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len,
            )
        if args.mode in ("timer_sweep", "all"):
            summary["timer_sweep"] = run_timer_sweep(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len,
            )
        if args.mode in ("v0953_guard", "all"):
            run_v0953_guard(vp_bin, out_dir)
            summary["v0953_guard"] = "PASS"
        if args.mode in ("v096_guard", "all"):
            run_v096_guard(vp_bin, out_dir)
            summary["v096_guard"] = "PASS"
        if args.mode in ("v096_b2_guard", "all"):
            run_v096_b2_guard(vp_bin, out_dir)
            summary["v096_b2_guard"] = "PASS"
        if args.mode == "sdio_cal":
            summary["sdio_cal"] = run_sdio_cal_mode(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len,
            )
        if args.mode == "dma2_compare":
            summary["dma2_compare"] = run_dma2_compare_mode(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len,
            )
        if args.mode == "cfm_sweep":
            summary["cfm_sweep"] = run_cfm_sweep_mode(
                vp_bin, out_dir,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len,
            )
        if args.mode == "sustain_sweep":
            summary["sustain_sweep"] = run_sustain_sweep_mode(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len, sdio_profile_overrides=sdio_profile_overrides,
            )
        if args.mode == "hybrid_sweep":
            summary["hybrid_sweep"] = run_hybrid_sweep_mode(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len, sdio_profile_overrides=sdio_profile_overrides,
            )
        if args.mode == "dual_cap_sweep":
            summary["dual_cap_sweep"] = run_dual_cap_sweep_mode(
                vp_bin, out_dir, duration_ms=args.duration_ms,
                irq_mode=args.irq_mode, tick_us=args.tick_us, bg_cycles=args.bg_cycles,
                sec_hdr_len=args.sec_hdr_len, sdio_profile_overrides=sdio_profile_overrides,
            )

    if args.json_out:
        Path(args.json_out).write_text(json.dumps(summary, indent=2))
    print(f"\n[V0.9.5.3 SDIO Replay] mode={args.mode} ALL PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
