"""Reproduce the UL queue, N22 scheduling and saturation comparison."""
import sys
from pathlib import Path as _Path
_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))
import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile

from build_vp import BUILD, build, rv32_compiler


def scenarios():
    # name, frames, MHz, schedule, slots, wake cycles, S2 cycles, DTD us, L3 Mbps
    yield "reference-15us", 16000, 200, "event", 2, 60, 40, 15, 475.2
    schedules = ["serial", "spin", "hybrid", "event"]
    if rv32_compiler():
        schedules.append("rv32")
    else:
        print("RV32 cases skipped. Set N22_GCC to enable the instruction driver.")
    for schedule in schedules:
        for rate in (110, 475.2):
            yield f"{schedule}-{rate}", 16000, 200, schedule, 2, 60, 40, 3, rate
    for depth in (1, 2, 4, 8):
        yield f"depth-{depth}", 16000, 200, "event", depth, 60, 40, 3, 2376
    yield "s2-90", 16000, 200, "event", 2, 60, 90, 3, 110
    for wake in (0, 120, 240):
        for schedule in ("event", "hybrid"):
            yield f"{schedule}-wake-{wake}", 1000, 200, schedule, 2, wake, 40, 3, 110
    for mhz in (200, 225, 250):
        yield f"short-{mhz}", 1000, mhz, "event", 2, 60, 40, 3, 475.2
        for schedule in schedules:
            if schedule not in ("event", "hybrid", "rv32"):
                continue
            if mhz != 200:
                for rate in (110, 475.2):
                    yield f"{schedule}-{rate}-{mhz}", 16000, mhz, schedule, 2, 60, 40, 3, rate
            yield f"front-{schedule}-{mhz}", 16000, mhz, schedule, 2, 60, 40, 0, 2376


def run(binary, folder, scenario):
    name, frames, mhz, schedule, depth, wake, s2, delay, rate = scenario
    output = folder / name
    args = [sys.executable, Path(__file__).with_name("replay.py"), "--vp", binary,
            "--out", output, "--demo", "interleaved", "--packets", frames,
            "--n22-mhz", mhz, "--schedule", schedule, "--dtd-depth", depth,
            "--wake-cycles", wake, "--s2-cycles", s2, "--dtd-us", delay, "--demo-mbps", rate]
    subprocess.run(list(map(str, args)), check=True, stdout=subprocess.DEVNULL)
    report = json.loads((output / "report.json").read_text())
    if (report["forwarded"] != frames or report["dma1_kicks"] != 32 or
            report["trace_read32_ns"] != 150 or report["peak_slots"] > depth):
        raise ValueError(f"Unexpected results in {output}")
    if (rate == 110 or (rate == 475.2 and delay == 3 and schedule != "serial")) and report["max_queue_us"]:
        raise ValueError(f"Unexpected input backlog in {output}")
    if rate == 2376 and delay and depth >= 2:
        if report["dma2_overlap_pct"] < 99 or not report["credit_stalls"]:
            raise ValueError(f"Missing engine overlap or backpressure in {output}")
    fields = ("verified", "n22_mhz", "schedule", "dtd_depth", "wake_cycles", "s2_cycles",
              "dtd_us", "demo_mbps", "output_mbps", "output_kpps", "p99_latency_us", "max_queue_us",
              "p99_dtd_queue_us", "peak_slots", "credit_stalls", "dma2_overlap_pct",
              "n22_active_pct", "n22_p99_active_cycles", "n22_wakes", "n45_chain_budget_pct",
              "dma1_p99_ns", "dma2_p99_ns", "dma2_done_to_doorbell_p99_ns", "buffer_fill_p99_ns",
              "driver_instructions", "driver_polls")
    return {"case": name, **{key: report[key] for key in fields},
            **{key + "_cycles_mean": value for key, value in report["n22_mean_cycles"].items()}}


def main():
    binary = build()
    folder = Path(tempfile.mkdtemp(prefix="n45-", dir=BUILD))
    print(folder, flush=True)
    with (folder / "summary.csv").open("w", encoding="utf-8", newline="") as summary:
        for index, scenario in enumerate(scenarios()):
            row = run(binary, folder, scenario)
            if index == 0:
                writer = csv.DictWriter(summary, fieldnames=list(row))
                writer.writeheader()
            writer.writerow(row)
            summary.flush()
            print(row["case"], row["output_mbps"], "Mbps", row["active_cycles_mean"], "cycles", flush=True)


if __name__ == "__main__":
    main()
