"""Independent flow-evict/arrival ordering guard. Run from the reviewed u380_vp."""
import argparse
import ipaddress
import json
import os
from pathlib import Path
import sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--artifacts", type=Path, required=True, help="Directory containing compile_review.py's sdio_O2.elf and sdio_Os.elf")
parser.add_argument("--out-dir", type=Path, required=True)
args = parser.parse_args()
root = Path.cwd()
sys.path[:0] = [str(root / "scripts"), str(root / "tools")]
import n22_sdio_replay as replay

out = args.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)
artifacts = args.artifacts.resolve()
vp = root / ("build/vp-n22/u380_vp.exe" if os.name == "nt" else "build/vp-n22/u380_vp")
rows = []
failures = 0
for opt in ("O2", "Os"):
    for port in (0, 1, 2):
        for delta in (0.0, 0.1, 0.5, 1.0):
            scenario = replay.generate_traffic_scenario("T2", [port], 50, n_flows=1, duration_ms=1)
            flow = scenario["flows"][0]
            packet = replay.tcp_packet(
                str(ipaddress.IPv4Address(flow["remote_ip"])), flow["remote_port"],
                replay.WAN_IP_STR, replay.encode_wan_port(flow["idx"], 0), bytes([0x77]) * 100,
            )
            scenario.update(
                ul_aggregates=[], static_rules=[],
                dl_batches=[
                    dict(batch_id=i, arrival_us=t, first_frame_id=100+i, now_tick=1, l3_hex=[packet.hex()])
                    for i, t in enumerate((10, 100, 200+delta))
                ],
                ctrl_events=[dict(time_us=200, type="flow_evict", idx=flow["idx"])],
            )
            result = replay.run_vp_sdio(
                vp, artifacts / f"sdio_{opt}.elf", scenario, out, f"evict_{opt}_p{port}_{delta}",
                irq_mode="irq", sim_us=10000,
            )
            actions = {x["frame_id"]: x["action_code"] for x in result["frame_completions"]}
            valid = (result["lifecycle_ok"] and actions.get(100) == 6 and actions.get(101) == 7
                     and actions.get(102) == 15 and result["dl_fwd_frames"] == 2
                     and result["fw_counters"]["fw_ctrl_inv_processed"] == 1)
            row = dict(opt=opt, port=port, delta_us=delta, actions=actions,
                       dl_fwd_frames=result["dl_fwd_frames"],
                       invalidations=result["fw_counters"]["fw_ctrl_inv_processed"], ok=valid)
            rows.append(row)
            failures += not valid
            print(json.dumps(row), flush=True)
(out / "summary.json").write_text(json.dumps(rows, indent=2), encoding="utf-8")
print(f"Failed {failures}/{len(rows)} independent invalidation-order cases")
sys.exit(1 if failures else 0)
