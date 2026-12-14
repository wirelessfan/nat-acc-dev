#!/usr/bin/env python3
"""V0.9.5.2 Real RV32EMAC N22 SDIO Wi-Fi (DW/D40L ADMA) + USB RNDIS Dual-Interface Replay & Benchmark Suite.

Modes:
  --mode golden       Verify RX 576 B golden, TX ADMA DW/D40L 436 B/512 B (CRC-8), 136-desc split,
                      2-credit reservation backpressure, 3-stage uni_netbuf lifecycle, and dual-port routing.
  --mode paths        Four-path comparison (pure_l3, usb_only, sdio_dw_only, sdio_d40l_only, dual_split 50/50)
                      on T1 (330 Mbps) and T2 (175 Mbps).
  --mode split_sweep  Dual-interface fixed client/flow ownership sweep (25/75, 50/50, 75/25 USB/Wi-Fi)
                      for both aic_dw_adma (25 MB/s) and aic_d40l_adma (50 MB/s).
  --mode timer_sweep  Aggregation timer sweep (0, 50, 150, 500 us) quantifying bus efficiency,
                      CPU/USB/SDIO/DMA/HyperRAM busy %, backpressure wait, egress Mbps, and E2E P99/P99.9.
"""

from __future__ import annotations

import argparse
import hashlib
import ipaddress
import json
import random
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
for _sub in ("tools", "scripts"):
    if str(ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(ROOT / _sub))

from bidi_replay import (  # noqa: E402
    encode_wan_port,
    eth_frame,
    expected_dnat,
    expected_snat,
    tcp_packet,
)
from build_vp import BUILD, build  # noqa: E402
from n22_bidi_fw_replay import compile_firmware  # noqa: E402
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
) -> dict:
    sc_path = out_dir / f"{tag}_scenario.json"
    res_path = out_dir / f"{tag}_result.json"
    tr_path = out_dir / f"{tag}_trace.json"
    sc_path.write_text(json.dumps(scenario))

    cmd = [
        str(vp_bin),
        "--elf", str(elf),
        "--profile", "natacc_target",
        "--n22-mhz", str(mhz),
        "--sim-us", str(sim_us),
        "--irq-mode", irq_mode,
        "--sdio-replay", str(sc_path),
        "--sdio-out", str(res_path),
        "--trace-out", str(tr_path),
    ]
    if tick_us > 0.0:
        cmd += ["--tick-us", str(tick_us), "--bg-cycles", str(bg_cycles)]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0 or not res_path.exists():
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
            "remote_ip": ip_u32(f"198.51.100.{10 + fi}"),
            "lan_port": 40000 + fi,
            "remote_port": 443,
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


def _pack_sdio_rx_l3_list(l3_list: list[bytes], sa: bytes = bytes.fromhex("020000000010"), qos: bool = True) -> bytes:
    blocks = []
    for l3 in l3_list:
        f80211 = build_80211_data_frame(l3, da=GW_MAC, sa=sa, qos=qos, protected=False, sec_hdr_len=0)
        blocks.append(SdioRxBlockSpec(SDIO_TYPE_DATA, f80211, status=0x00, rx_flags=0x40))
    return pack_sdio_rx_aggregate(blocks, append_terminator=True, pad_to_512=False).valid_bytes


def test_golden_vectors(vp_bin: Path, out_dir: Path, opts: tuple[str, ...] = ("O2", "Os")) -> None:
    """Suite 1: Real RV32EMAC N22 golden verification for DW, D40L CRC-8, ADMA split, 2-credit BP, and dual-port."""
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

        # ---- 1A: RX 576 B Golden + TX ADMA DW & D40L (436 B / 512 B) ----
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
            assert res["ul_count_ok"] and res["dl_count_ok"] and res["lifecycle_ok"]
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
            print(f"[SDIO Golden] {chip_name} (-{opt}): RX 576B + 0x12 msg + TX ADMA 436B/512B (env={wire[0:4].hex()}) + 3-stage lifecycle PASS")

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
        assert res_bp["sdio_credit_backpressure"] > 0 and res_bp["sdio_credit_wait_us"] > 0.0
        assert res_bp["min_sdio_free_credits"] >= 2
        assert res_bp["sdio_credit_underflows"] == 0
        assert res_bp["stage1_sdio_dma2_frames"] == 40
        assert res_bp["stage2_cmd53_done_frames"] == 40
        assert res_bp["stage3_tx_cfm_done_frames"] == 40
        assert res_bp["end_sdio_inflight_frames"] == 0
        for txc in res_bp["tx_completions"]:
            assert txc["adma_descs"] <= 24
            assert txc["bus_bytes"] % 512 == 0
            decode_sdio_tx_adma_aggregate(bytes.fromhex(txc["wire_hex"]), profile="aic_d40l_adma")
        print(
            f"[SDIO Golden] ADMA split + 2-credit BP (-{opt}): splits={res_bp['fw_counters']['fw_sdio_tx_splits']} "
            f"bp_cnt={res_bp['sdio_credit_backpressure']} bp_wait={res_bp['sdio_credit_wait_us']:.1f}us "
            f"min_cred={res_bp['min_sdio_free_credits']} underflows=0 PASS"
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
        sdio_rx_wire = _pack_sdio_rx_l3_list([ul_l3_sdio], sa=bytes.fromhex("020000000011"), qos=False)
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


def generate_traffic_scenario(
    profile: str,
    client_ports: list[int],
    agg_window_us: float = 50.0,
    n_flows: int = 16,
    duration_ms: float = 12.0,
    sdio_chip_profile: int = 1,
    seed: int = 20260952,
) -> dict:
    rng = random.Random(seed)
    clients, flows = _make_flow_setup(client_ports, n_flows=n_flows)

    if profile == "T1":
        dl_target_mbps, ul_target_mbps = 220.0, 110.0
        dl_data_len, ul_data_len = 1460, 1460
        ack_every = 2
    elif profile == "T2":
        dl_target_mbps, ul_target_mbps = 100.0, 75.0
        dl_data_len, ul_data_len = 800, 800
        ack_every = 0
    else:
        raise ValueError(f"Unknown profile: {profile}")

    dur_us = duration_ms * 1000.0
    ul_events: list[tuple[float, int, bytes]] = []
    dl_events: list[tuple[float, int, bytes]] = []

    if profile == "T1":
        dl_data_mbps = dl_target_mbps - (ul_target_mbps * (40.0 / (2.0 * ul_data_len)))
        ul_data_mbps = ul_target_mbps - (dl_target_mbps * (40.0 / (2.0 * dl_data_len)))
        dl_iat_us = (dl_data_len * 8.0) / dl_data_mbps
        ul_iat_us = (ul_data_len * 8.0) / ul_data_mbps

        seq_ul = [1000 + i * 100000 for i in range(n_flows)]
        seq_dl = [5000 + i * 100000 for i in range(n_flows)]
        t = 10.0
        cnt = 0
        while t < dur_us:
            fi = cnt % n_flows
            fl = flows[fi]
            wp = encode_wan_port(fl["idx"], fl["port_gen"])
            pkt = tcp_packet(
                str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                WAN_IP_STR, wp, bytes([(cnt + 3) & 0xFF]) * (dl_data_len - 40),
                ttl=64, seq=seq_dl[fi], ack=seq_ul[fi],
            )
            seq_dl[fi] += (dl_data_len - 40)
            dl_events.append((t, fi, pkt))
            if cnt % ack_every == 1:
                ack_pkt = tcp_packet(
                    str(ipaddress.IPv4Address(fl["lan_ip"])), fl["lan_port"],
                    str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                    b"", ttl=64, seq=seq_ul[fi], ack=seq_dl[fi],
                )
                ul_events.append((t + 2.0, fi, ack_pkt))
            t += dl_iat_us
            cnt += 1

        t = 12.0
        cnt = 0
        while t < dur_us:
            fi = cnt % n_flows
            fl = flows[fi]
            wp = encode_wan_port(fl["idx"], fl["port_gen"])
            pkt = tcp_packet(
                str(ipaddress.IPv4Address(fl["lan_ip"])), fl["lan_port"],
                str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                bytes([(cnt + 7) & 0xFF]) * (ul_data_len - 40),
                ttl=64, seq=seq_ul[fi], ack=seq_dl[fi],
            )
            seq_ul[fi] += (ul_data_len - 40)
            ul_events.append((t, fi, pkt))
            if cnt % ack_every == 1:
                ack_pkt = tcp_packet(
                    str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                    WAN_IP_STR, wp, b"", ttl=64, seq=seq_dl[fi], ack=seq_ul[fi],
                )
                dl_events.append((t + 2.0, fi, ack_pkt))
            t += ul_iat_us
            cnt += 1
    else:
        size_choices = [40, 220, 820, 1460]
        weights = [0.22, 0.14, 0.24, 0.40]
        mean_b = sum(s * w for s, w in zip(size_choices, weights))
        dl_iat_us = (mean_b * 8.0) / dl_target_mbps
        ul_iat_us = (mean_b * 8.0) / ul_target_mbps
        t = 10.0
        cnt = 0
        while t < dur_us:
            fi = cnt % n_flows
            fl = flows[fi]
            wp = encode_wan_port(fl["idx"], fl["port_gen"])
            sz = rng.choices(size_choices, weights=weights, k=1)[0]
            pkt = tcp_packet(
                str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                WAN_IP_STR, wp, bytes([(cnt + 5) & 0xFF]) * (sz - 40), ttl=64,
            )
            dl_events.append((t, fi, pkt))
            t += dl_iat_us
            cnt += 1
        t = 12.0
        cnt = 0
        while t < dur_us:
            fi = cnt % n_flows
            fl = flows[fi]
            sz = rng.choices(size_choices, weights=weights, k=1)[0]
            pkt = tcp_packet(
                str(ipaddress.IPv4Address(fl["lan_ip"])), fl["lan_port"],
                str(ipaddress.IPv4Address(fl["remote_ip"])), fl["remote_port"],
                bytes([(cnt + 9) & 0xFF]) * (sz - 40), ttl=64,
            )
            ul_events.append((t, fi, pkt))
            t += ul_iat_us
            cnt += 1

    ul_events.sort(key=lambda x: x[0])
    dl_events.sort(key=lambda x: x[0])

    ul_by_port: dict[int, list[tuple[float, int, bytes]]] = {0: [], 1: [], 2: []}
    for ev in ul_events:
        port = flows[ev[1]]["dst_port"]
        ul_by_port[port].append(ev)

    ul_aggs = []
    ul_fid = 0
    ul_bid = 0
    for port in (DP_PORT_PURE_L3, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO):
        evs = ul_by_port[port]
        if not evs:
            continue
        i = 0
        while i < len(evs):
            t0 = evs[i][0]
            grp = [evs[i]]
            est_bytes = len(evs[i][2]) + (64 if port == DP_PORT_WIFI_SDIO else (58 if port == DP_PORT_USB_RNDIS else 0))
            i += 1
            if port != DP_PORT_PURE_L3 and agg_window_us > 0.0:
                while i < len(evs) and (evs[i][0] - t0) <= agg_window_us:
                    add_b = len(evs[i][2]) + (68 if port == DP_PORT_WIFI_SDIO else 64)
                    if est_bytes + add_b > 14800 or len(grp) >= 24:
                        break
                    grp.append(evs[i])
                    est_bytes += add_b
                    i += 1
            l3s = [g[2] for g in grp]
            arr_t = grp[-1][0] if agg_window_us <= 0.0 else min(t0 + agg_window_us, grp[-1][0])
            if port == DP_PORT_USB_RNDIS:
                wire = pack_rndis_rx_aggregate([eth_frame(x) for x in l3s]).wire_bytes
            elif port == DP_PORT_WIFI_SDIO:
                wire = _pack_sdio_rx_l3_list(l3s, qos=True)
            else:
                wire = _pack_pure_l3_list(l3s)
            ul_aggs.append({
                "batch_id": ul_bid,
                "arrival_us": round(arr_t, 3),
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

    dl_batches = []
    dl_fid = 100000
    dl_bid = 0
    i = 0
    while i < len(dl_events):
        t0 = dl_events[i][0]
        grp = [dl_events[i]]
        est_bytes = len(dl_events[i][2]) + 64
        i += 1
        if agg_window_us > 0.0:
            while i < len(dl_events) and (dl_events[i][0] - t0) <= agg_window_us:
                add_b = len(dl_events[i][2]) + 64
                if est_bytes + add_b > 14800 or len(grp) >= 24:
                    break
                grp.append(dl_events[i])
                est_bytes += add_b
                i += 1
        arr_t = grp[-1][0] if agg_window_us <= 0.0 else min(t0 + agg_window_us, grp[-1][0])
        dl_batches.append({
            "batch_id": dl_bid,
            "arrival_us": round(arr_t, 3),
            "first_frame_id": dl_fid,
            "now_tick": 1,
            "l3_hex": [g[2].hex() for g in grp],
            "frame_arrivals_us": [round(g[0], 3) for g in grp],
        })
        dl_fid += len(grp)
        dl_bid += 1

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


def run_paths_mode(vp_bin: Path, out_dir: Path, duration_ms: float) -> list[dict]:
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
    print("\n=== V0.9.5.2 Four-Path Comparison (50 us agg window, 200 MHz -O2) ===")
    print(f"{'Case':<19} {'EgressMbps':>10} {'UL/DL':>13} {'Headrm%':>8} {'USB%':>6} {'SDIO%':>6} {'DMA%':>6} {'RAM%':>6} {'DL_P99us':>9}")
    for name, prof, ports, chip in configs:
        sc = generate_traffic_scenario(prof, ports, agg_window_us=50.0, duration_ms=duration_ms, sdio_chip_profile=chip)
        res = run_vp_sdio(vp_bin, elf, sc, out_dir, name, irq_mode="wfi", sim_us=duration_ms * 1000.0 * 4.0)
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


def run_split_sweep(vp_bin: Path, out_dir: Path, duration_ms: float) -> list[dict]:
    elf = build_sdio_fw(out_dir, opt="O2")
    rows = []
    splits = [
        ("25_75", [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_WIFI_SDIO, DP_PORT_WIFI_SDIO]),
        ("50_50", [DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO]),
        ("75_25", [DP_PORT_USB_RNDIS, DP_PORT_USB_RNDIS, DP_PORT_USB_RNDIS, DP_PORT_WIFI_SDIO]),
    ]
    print("\n=== V0.9.5.2 Dual-Interface Split Sweep (T1 330 Mbps, Fixed Client Ownership, 50 us agg) ===")
    print(f"{'Case':<18} {'EgressMbps':>10} {'DL_USB':>7} {'DL_SDIO':>8} {'Headrm%':>8} {'USB%':>6} {'SDIO%':>6} {'DL_P99us':>9}")
    for chip_id, chip_tag in ((0, "DW"), (1, "D40L")):
        for ratio_tag, ports in splits:
            name = f"T1_{chip_tag}_{ratio_tag}"
            sc = generate_traffic_scenario("T1", ports, agg_window_us=50.0, duration_ms=duration_ms, sdio_chip_profile=chip_id)
            res = run_vp_sdio(vp_bin, elf, sc, out_dir, name, irq_mode="wfi", sim_us=duration_ms * 1000.0 * 4.0)
            assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"]
            s = _row_summary(name, res)
            rows.append(s)
            print(
                f"{name:<18} {s['egress_total_mbps']:>10.2f} {s['egress_dl_usb_mbps']:>7.1f} "
                f"{s['egress_dl_sdio_mbps']:>8.1f} {s['cpu_headroom_pct']:>7.2f}% "
                f"{s['usb_busy_pct']:>5.1f}% {s['sdio_busy_pct']:>5.1f}% {s['dl_e2e_p99_us']:>8.1f}"
            )
    return rows


def run_timer_sweep(vp_bin: Path, out_dir: Path, duration_ms: float) -> list[dict]:
    elf = build_sdio_fw(out_dir, opt="O2")
    rows = []
    timers = [0.0, 50.0, 150.0, 500.0]
    cases = [
        ("T1_D40L_only", "T1", [DP_PORT_WIFI_SDIO] * 4, 1),
        ("T1_DW_only",   "T1", [DP_PORT_WIFI_SDIO] * 4, 0),
        ("T2_DW_only",   "T2", [DP_PORT_WIFI_SDIO] * 4, 0),
    ]
    print("\n=== V0.9.5.2 Aggregation Timer Sweep (0 / 50 / 150 / 500 us) ===")
    print(f"{'Case':<22} {'EgressMbps':>10} {'BusMB/s':>8} {'Eff%':>6} {'BlkEff%':>8} {'SDIO%':>6} {'Headrm%':>8} {'DL_P99':>8} {'DL_P999':>8}")
    for ctag, prof, ports, chip in cases:
        for w_us in timers:
            name = f"{ctag}_{int(w_us)}us"
            sc = generate_traffic_scenario(prof, ports, agg_window_us=w_us, duration_ms=duration_ms, sdio_chip_profile=chip)
            res = run_vp_sdio(vp_bin, elf, sc, out_dir, name, irq_mode="wfi", sim_us=duration_ms * 1000.0 * 4.0)
            assert res["lifecycle_ok"] and res["ul_count_ok"] and res["dl_count_ok"]
            s = _row_summary(name, res)
            rows.append(s)
            print(
                f"{name:<22} {s['egress_total_mbps']:>10.2f} {s['sdio_bus_mb_s']:>8.2f} "
                f"{s['sdio_eff_pct']:>5.1f}% {s['sdio_block_eff_pct']:>7.1f}% "
                f"{s['sdio_busy_pct']:>5.1f}% {s['cpu_headroom_pct']:>7.2f}% "
                f"{s['dl_e2e_p99_us']:>8.1f} {s['dl_e2e_p999_us']:>8.1f}"
            )
    return rows


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--mode", choices=("golden", "paths", "split_sweep", "timer_sweep", "all"), default="golden")
    ap.add_argument("--duration-ms", type=float, default=12.0)
    ap.add_argument("--json-out", type=str, default="")
    args = ap.parse_args()

    vp_bin = build(with_vpp=True)

    summary = {}
    with tempfile.TemporaryDirectory(prefix="u380_sdio_") as td:
        out_dir = Path(td)
        if args.mode in ("golden", "all"):
            test_golden_vectors(vp_bin, out_dir, opts=("O2", "Os"))
            summary["golden"] = "PASS"
        if args.mode in ("paths", "all"):
            summary["paths"] = run_paths_mode(vp_bin, out_dir, duration_ms=args.duration_ms)
        if args.mode in ("split_sweep", "all"):
            summary["split_sweep"] = run_split_sweep(vp_bin, out_dir, duration_ms=args.duration_ms)
        if args.mode in ("timer_sweep", "all"):
            summary["timer_sweep"] = run_timer_sweep(vp_bin, out_dir, duration_ms=args.duration_ms)

    if args.json_out:
        Path(args.json_out).write_text(json.dumps(summary, indent=2))
    print(f"\n[V0.9.5.2 SDIO Replay] mode={args.mode} ALL PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
