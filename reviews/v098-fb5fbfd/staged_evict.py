"""Independent staged-SDIO flow-eviction closure checks; run from u380_vp."""
import argparse
from collections import Counter
import ipaddress
import json
import os
from pathlib import Path
import sys

ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument("--artifacts", type=Path, required=True)
ap.add_argument("--out-dir", type=Path, required=True)
ap.add_argument("--case", choices=("evict",), required=True)
args = ap.parse_args()
root = Path.cwd()
sys.path[:0] = [str(root/"scripts"), str(root/"tools")]
import n22_sdio_replay as replay
from sdio_models import decode_sdio_tx_adma_aggregate
from rndis_models import decode_rndis_rx_aggregate

out = args.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)
vp = root/("build/vp-n22/u380_vp.exe" if os.name == "nt" else "build/vp-n22/u380_vp")
rows = []
for opt in ("O2", "Os"):
    modes = (0, 1, 2) if args.case == "evict" else (1, 2)
    for mode in modes:
        faults = (0,) if args.case == "evict" else range(8, 36)
        for nth in faults:
            sc = replay.generate_traffic_scenario("T2", [2, 1], 50, n_flows=2, duration_ms=1)
            sc.update(ul_aggregates=[], dl_batches=[], sdio_init_credits=3,
                      sdio_reserved_credits=2, sdio_cfm_us=1000, dma2_mode=mode)
            packets, expected = [], []
            for i, fi in enumerate((0, 0, 0, 0, 1)):
                flow = sc["flows"][fi]
                packet = replay.tcp_packet(
                    str(ipaddress.IPv4Address(flow["remote_ip"])), flow["remote_port"],
                    replay.WAN_IP_STR, replay.encode_wan_port(flow["idx"], 0), bytes([80+i])*257,
                )
                packets.append(packet.hex())
                expected.append(replay.expected_dnat(
                    packet, str(ipaddress.IPv4Address(flow["lan_ip"])), flow["lan_port"],
                ))
            sc["dl_batches"] = [dict(batch_id=0, arrival_us=10, first_frame_id=100, now_tick=1, l3_hex=packets)]
            if args.case == "evict":
                sc["ctrl_events"] = [dict(time_us=200, type="flow_evict", idx=sc["flows"][0]["idx"])]
            else:
                sc["inject_dma2_err_nth"] = nth
            tag = f"{args.case}_{opt}_{mode}_{nth}"
            result = replay.run_vp_sdio(
                vp, args.artifacts.resolve()/f"sdio_{opt}.elf", sc, out, tag,
                irq_mode="irq", tick_us=1000, sim_us=20000, allow_fail=True,
            )
            actions = {x["frame_id"]: x["action_code"] for x in result["frame_completions"]}
            seen = []
            decode_ok = True
            for tx in result["tx_completions"]:
                wire = bytes.fromhex(tx["wire_hex"])
                dec = (decode_sdio_tx_adma_aggregate(wire) if tx["egress_port"] == 2
                       else decode_rndis_rx_aggregate(wire))
                decode_ok &= dec.error_offset is None
                seen.extend(frame.l3_bytes for frame in dec.frames)
            corrupt = sum((Counter(seen) - Counter(expected)).values())
            passed = (result["sim_done"] and result["lifecycle_ok"] and result["dl_count_ok"]
                      and len(actions) == 5 and corrupt == 0 and decode_ok
                      and result["fw_counters"]["ctrl_events_applied"] == 1
                      and result["fw_counters"]["fw_ctrl_inv_processed"] == 1)
            if args.case == "evict":
                passed &= all(actions.get(fid) == 15 for fid in (101, 102, 103))
                passed &= result["dl_fwd_frames"] == 2
            row = dict(case=args.case, opt=opt, mode=mode, nth=nth, actions=actions,
                       sim_done=result["sim_done"], lifecycle_ok=result["lifecycle_ok"],
                       dl_frames_done=result["dl_frames_done"], dl_fwd=result["dl_fwd_frames"],
                       completed=len(actions), corrupt_outputs=corrupt,
                       unclosed_tx_reqs=result["unclosed_tx_reqs"],
                       ctrl_applied=result["fw_counters"]["ctrl_events_applied"],
                       inv_processed=result["fw_counters"]["fw_ctrl_inv_processed"],
                       errors=result["fw_counters"]["fw_dma_err_count"],
                       aborts=result["fw_counters"]["fw_tx_aborts"], ok=bool(passed))
            rows.append(row)
            if not passed:
                print(json.dumps(row), flush=True)
(out/"summary.json").write_text(json.dumps(rows, indent=2), encoding="utf-8")
failed = sum(not row["ok"] for row in rows)
print(f"Failed {failed}/{len(rows)} {args.case} safety cases")
sys.exit(1 if failed else 0)
