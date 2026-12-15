"""Compare the scheduler guard's ignored cfm key with the model's actual key."""
import argparse
import json
import os
from pathlib import Path
import sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--artifacts", type=Path, required=True)
parser.add_argument("--out-dir", type=Path, required=True)
args = parser.parse_args()
root = Path.cwd()
sys.path[:0] = [str(root / "scripts"), str(root / "tools")]
import n22_sdio_replay as replay

out = args.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)
vp = root / ("build/vp-n22/u380_vp.exe" if os.name == "nt" else "build/vp-n22/u380_vp")
rows = []
for opt in ("O2", "Os"):
    for corrected in (False, True):
        scenario = replay.generate_traffic_scenario("T2", [2]*4, 50, n_flows=16, duration_ms=4)
        scenario["sdio_init_credits"] = 4
        scenario["sdio_cfm_us" if corrected else "sdio_cfm_delay_us"] = 400.0
        result = replay.run_vp_sdio(
            vp, args.artifacts.resolve() / f"sdio_{opt}.elf", scenario, out, f"key_{opt}_{corrected}",
            irq_mode="irq", tick_us=1000, sim_us=40000,
        )
        row = dict(opt=opt, corrected=corrected, actual_cfm_us=scenario["sdio_cfm_us"],
                   fw_wait=result["fw_sdio_credit_wait_us"],
                   stalls=result["fw_counters"]["fw_sdio_credit_stalls"],
                   headroom=result["cpu_headroom_pct"], lifecycle_ok=result["lifecycle_ok"])
        rows.append(row)
        print(json.dumps(row), flush=True)
(out / "summary.json").write_text(json.dumps(rows, indent=2), encoding="utf-8")
