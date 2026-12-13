"""NATACC V0.7. Build, replay Ethernet packets, verify DTD output and report timing."""
import sys
from pathlib import Path as _Path
_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))
import argparse
from collections import Counter
import csv
from ipaddress import IPv4Address
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile

from build_vp import BUILD, build, build_driver
from ul_vectors import ETHERNET, RAW_IP, demo, prepare, reference, seed, validate, write_pcap


def save(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def write_plan(path, wan, mapping, records):
    with path.open("w", encoding="ascii") as plan:
        print(int(wan), len(mapping), file=plan)
        for (src, sport, dst, dport, proto), (index, gen) in mapping.items():
            print(index, gen, int(IPv4Address(src)), sport, int(IPv4Address(dst)), dport, proto,
                  file=plan)
        for stamp, frame in records:
            print(stamp, frame.hex(), file=plan)


def check(folder, expected):
    with (folder / "packets.tsv").open(encoding="ascii") as results:
        rows = list(csv.DictReader(results, delimiter="\t"))
    if len(rows) != len(expected):
        raise ValueError(f"VP returned {len(rows)} decisions for {len(expected)} inputs")

    outputs = []
    for number, (row, (stamp, action, packet)) in enumerate(zip(rows, expected), 1):
        actual = bytes.fromhex(row["l3_hex"])
        decision = "FORWARD" if row["action"] in ("DMA_HIT", "CACHE_HIT") else row["action"]
        if int(row["arrival_us"]) != stamp or decision != action:
            raise ValueError(f"Packet {number}: expected {action} at {stamp} us, got "
                             f"{decision} at {row['arrival_us']} us")
        if actual != packet:
            offset = next((i for i, (a, b) in enumerate(zip(actual, packet)) if a != b),
                          min(len(actual), len(packet)))
            raise ValueError(f"Packet {number}: DTD mismatch at L3 byte {offset}, "
                             f"expected {packet[offset:offset+8].hex()}, got {actual[offset:offset+8].hex()}")
        if actual:
            outputs.append((round(float(row["end_us"])), actual))
    write_pcap(folder / "output.pcap", outputs, RAW_IP)
    return rows, sum(len(packet) for _, packet in outputs)


def expected_burst_ns(direction, size, config):
    """Check the VP against the 32-byte and merged 2 KiB calibration points."""
    bandwidth = config["hyperram_mb_s"]
    if config["timing_model"] == "legacy":
        return config["setup_ns"] + size * 1000 / bandwidth
    reference = config[direction + "_ns"]
    wire_delta = (size - 32) * 1000 / 1536
    if size <= 32:
        return reference + wire_delta
    fraction = (size - 32) / (2048 - 32)
    fitted = (1 - fraction) * reference + fraction * 2048000 / bandwidth
    return max(reference + wire_delta, fitted)


def p99(values):
    return round(sorted(values)[math.ceil(0.99 * len(values)) - 1], 3) if values else 0


def queue_stats(rows, trace, config):
    # Each engine is FIFO and emits spans in completion order. Intersect
    # intervals on the common trace clock, independent of the replay epoch.
    dma = [e for e in trace if e.get("cat") == "dma2"]
    dtd = [e for e in trace if e.get("cat") == "dtd"]
    chain = [e for e in trace if e.get("cat") == "n45_chain"]
    epoch = next(e["ts"] for e in trace if e["name"] == "UL_Start")
    forwarded = [(i, r) for i, r in enumerate(rows) if r["l3_hex"]]
    if len(chain) != len(forwarded):
        raise ValueError("Missing N45 chain completions")
    depth = config["dtd_depth"]
    peak = retired = 0
    last_end = 0.0
    overlap = 0.0
    waits = []
    handoff = []
    fills = []
    for i, ((index, row), move, tx) in enumerate(zip(forwarded, dma, dtd)):
        if tx["args"]["packet"] != index:
            raise ValueError(f"DTD out of order at packet {index + 1}")
        start = move["ts"]
        end = start + move["dur"]
        submit = float(row["submit_us"])
        consume = float(row["dtd_start_us"])
        ready = float(row["buffer_ready_us"])
        if (chain[i]["args"]["packet"] != index or abs(chain[i]["ts"] - epoch - ready) > 1e-6
                or abs(chain[i]["dur"] - config["dtd_us"]) > 1e-6
                or abs(ready + chain[i]["dur"] - float(row["end_us"])) > 1e-6
                or abs(tx["ts"] - epoch - consume) > 1e-6 or ready < consume
                or start < epoch + float(row["start_us"]) - 1e-6 or end > epoch + submit + 1e-6):
            raise ValueError(f"Invalid DMA2 to N45 handoff at packet {index + 1}")
        handoff.append((epoch + submit - end) * 1000)
        fills.append((ready - consume) * 1000)
        if not (float(row["start_us"]) <= submit <= float(row["release_us"])
                and submit <= consume <= float(row["end_us"])
                and max(last_end, end) <= tx["ts"] + 1e-6):
            raise ValueError(f"Invalid DMA2/DTD timeline at packet {index + 1}")
        last_end = tx["ts"] + tx["dur"]
        if abs(float(row["end_us"]) - consume - tx["dur"]) > 1e-6:
            raise ValueError(f"Invalid DTD completion at packet {index + 1}")
        waits.append(consume - submit)
        while retired < i and dtd[retired]["ts"] + dtd[retired]["dur"] <= start + 1e-6:
            retired += 1
        if i - retired >= depth or (i >= depth and tx["args"]["addr"] != dtd[i - depth]["args"]["addr"]):
            raise ValueError("DTD slot recycled before completion or outside ring")
        peak = max(peak, i - retired + 1)
        for j in range(retired, i):
            other = dtd[j]
            if other["ts"] >= end:
                break
            overlap += max(0, min(end, other["ts"] + other["dur"]) - max(start, other["ts"]))
    if len({e["args"]["addr"] for e in dtd[:depth]}) != min(depth, len(dtd)):
        raise ValueError("Aliased DTD ring addresses")
    dma_us = sum(e["dur"] for e in dma)
    dma1 = [e["dur"] * 1000 for e in trace if e.get("cat") == "dma1"]
    return {
        "dma1_p99_ns": p99(dma1), "dma2_p99_ns": p99([e["dur"] * 1000 for e in dma]),
        "dma2_done_to_doorbell_p99_ns": p99(handoff), "buffer_fill_p99_ns": p99(fills),
        "n45_chain_us": round(sum(e["dur"] for e in chain), 6),
        "n45_budget_cycles_per_forward": round(config["dtd_us"] * config["n45_mhz"], 3),
        "peak_slots": peak, "credit_stalls": sum(float(r["credit_us"]) > 0 for r in rows),
        "p99_dtd_queue_us": p99(waits), "dma2_dtd_overlap_us": round(overlap, 3),
        "dma2_overlap_pct": round(100 * overlap / dma_us, 3) if dma_us else 0,
    }


def cycle_stats(rows, elapsed, config):
    mhz = config["n22_mhz"]
    schedule = config["schedule"]
    totals = Counter()
    by_action = {}
    busy = []
    previous = 0
    for row in rows:
        start = float(row["start_us"])
        release = float(row["release_us"])
        if start < max(previous, int(row["arrival_us"])) or release < start:
            raise ValueError("N22 task order violation")
        previous = release
        costs = {key: float(row[key + "_us"]) * mhz for key in
                 ("ingress", "memory", "mmio", "dma1", "dma2", "credit", "serial")}
        costs["wake"] = int(row["wakes"]) * config["wake_cycles"]
        costs["instruction"] = float(row["instruction_us"]) * mhz
        costs["s1"] = 35
        costs["s2"] = config["s2_cycles"] if row["l3_hex"] else 0
        costs["s3"] = 110 if row["l3_hex"] else 0
        # SystemC rounds each timed stage to one picosecond.
        if abs(sum(costs.values()) / mhz - (release - start)) > 0.00001:
            raise ValueError("N22 cycle breakdown does not match task time")
        spin = costs["dma1"] + costs["dma2"] if schedule in ("spin", "hybrid") else 0
        if schedule == "spin":
            spin += costs["credit"]
        sleep = costs["dma1"] + costs["dma2"] + costs["credit"] + costs["serial"] - spin
        active = sum(costs.values()) - costs["ingress"] - sleep
        totals.update(costs)
        totals.update(spin=spin, sleep=sleep, active=active)
        busy.append(active)
        by_action.setdefault(row["action"], []).append(active)
    return {
        "n22_mean_cycles": {k: round(v / len(rows), 3) for k, v in totals.items()},
        "driver_instructions": sum(int(row["instructions"]) for row in rows),
        "driver_polls": sum(int(row["polls"]) for row in rows),
        "driver_instructions_by_action": {
            action: round(sum(int(r["instructions"]) for r in rows if r["action"] == action) / len(values), 3)
            for action, values in by_action.items()
        },
        "n22_p99_active_cycles": p99(busy),
        "n22_active_by_action": {k: round(sum(v) / len(v), 3) for k, v in by_action.items()},
        "n22_active_pct": round(100 * totals["active"] / (elapsed * mhz), 3),
        "n22_wakes": sum(int(r["wakes"]) for r in rows),
        "n22_idle_us": round(elapsed - sum(float(r["release_us"]) - float(r["start_us"])
                                            for r in rows), 3),
    }


def summarize(folder, rows, byte_count, config):
    trace = json.loads((folder / "u380_trace.json").read_text())["traceEvents"]
    counts = Counter(event["cat"] for event in trace if event["ph"] == "X")
    seed_end = next(event["dur"] for event in trace if event.get("cat") == "n45")
    bursts = Counter()
    beats = Counter()
    busy_us = 0.0
    read32_ns = None
    for event in trace:
        if event.get("cat") != "hyperram" or event["ts"] < seed_end:
            continue
        direction = "read" if event["name"] == "HyperRAM_Read" else "write"
        words = event["args"]["beats"]
        if words != (event["args"]["bytes"] + event["args"]["offset"] + 1) // 2:
            raise ValueError("Incorrect HyperRAM x16 beat count")
        expected_ns = expected_burst_ns(direction, 2 * words, config)
        measured_ns = round(event["dur"] * 1000, 3)
        if abs(measured_ns - expected_ns) > 0.00051:
            raise ValueError(f"HyperRAM {direction} duration disagrees with configuration")
        if direction == "read" and event["args"]["bytes"] == 32 and words == 16:
            read32_ns = measured_ns
        bursts[direction] += 1
        beats[direction] += words
        busy_us += event["dur"]
    actions = Counter(row["action"] for row in rows)
    forwarded = actions["DMA_HIT"] + actions["CACHE_HIT"]
    if counts["dma2"] != forwarded or counts["dtd"] != forwarded:
        raise ValueError("DMA2/DTD counts disagree with forwarded packets")
    if config["schedule"] == "rv32":
        drivers = [e["args"] for e in trace if e.get("cat") == "n22_driver"]
        if (len(drivers) != counts["dma1"] + forwarded or any(d["polls"] == 0 for d in drivers)
                or sum(d["instructions"] for d in drivers) != sum(int(r["instructions"]) for r in rows)):
            raise ValueError("RV32 driver instruction or completion count mismatch")
    if bursts["read"] != counts["dma1"] + forwarded:
        raise ValueError("Expected one HyperRAM read per DMA1 fetch and DTD packet")
    if counts["dma1"] and read32_ns is None:
        raise ValueError("Missing 32-byte NAT fetch in trace")
    service = [float(row["end_us"]) - float(row["start_us"]) for row in rows]
    queue = [float(row["start_us"]) - int(row["arrival_us"]) for row in rows]
    elapsed = max(max(float(row["end_us"]), float(row["release_us"])) for row in rows)
    latency = [a + b for a, b in zip(service, queue)]
    stats = queue_stats(rows, trace, config)
    return {
        "verified": len(rows), "actions": dict(actions), "forwarded": forwarded,
        "output_l3_bytes": byte_count, "dma1_kicks": counts["dma1"],
        "dma2_kicks": counts["dma2"], "dtd_packets": counts["dtd"],
        "n45_seed_us": seed_end, "hyperram_bursts": dict(bursts), "hyperram_beats": dict(beats),
        "trace_read32_ns": read32_ns,
        "hyperram_busy_us": round(busy_us, 3),
        "elapsed_us": elapsed, "mean_service_us": round(sum(service) / len(rows), 3),
        "p99_service_us": round(sorted(service)[math.ceil(0.99 * len(rows)) - 1], 3),
        "max_queue_us": round(max(queue), 3),
        "p99_latency_us": p99(latency),
        "output_mbps": round(byte_count * 8 / elapsed, 3),
        "output_kpps": round(forwarded * 1000 / elapsed, 3),
        "n45_chain_budget_pct": round(stats["n45_chain_us"] * 100 / elapsed, 3),
        **stats,
        **cycle_stats(rows, elapsed, config),
    }


def run(args):
    if args.out:
        folder = args.out.resolve()
        folder.mkdir(parents=True, exist_ok=True)
        if any(folder.iterdir()):
            raise ValueError(f"Choose a new or empty output directory: {folder}")
    else:
        runs = BUILD / "replays"
        runs.mkdir(parents=True, exist_ok=True)
        folder = Path(tempfile.mkdtemp(prefix="ul-", dir=runs))
    print(f"Run directory: {folder}", flush=True)

    capture = args.pcap
    if capture is None:
        capture = folder / "demo.pcap"
        generated = demo(args.demo, args.packets)
        if args.demo_mbps is not None:
            bits = 0
            for i, (_, frame) in enumerate(generated):
                generated[i] = (round(bits / args.demo_mbps), frame)
                bits += (len(frame) - 14) * 8
        write_pcap(capture, generated, ETHERNET)
    records, skipped, repaired = prepare(capture, args.lan_ip, args.limit)
    write_pcap(folder / "input.pcap", records, ETHERNET)

    if args.state:
        state = json.loads(args.state.read_text(encoding="utf-8-sig"))
    elif not args.pcap and args.demo == "smoke":
        # Deliberately leave the final ACK unprovisioned.
        state = seed(generated[:-1])
    else:
        state = seed(records)
    mapping = validate(state)
    wan = IPv4Address(state["wan_ip"])
    save(folder / "initial_state.json", state)
    write_plan(folder / "replay.in", wan, mapping, records)
    expected = [(stamp, *reference(frame, mapping, wan)) for stamp, frame in records]
    save(folder / "expected.json", [action for _, action, _ in expected])
    write_pcap(folder / "expected.pcap", ((t, p) for t, _, p in expected if p), RAW_IP)
    config = {"workload": "capture" if args.pcap else args.demo,
              "hyperram_bits": 16,
              "hyperram_mb_s": args.bw, "n45_mhz": args.n45_mhz, "n22_mhz": args.n22_mhz,
              "mode": args.schedule + "_ethernet", "flows": len(mapping), "skipped": skipped,
              "schedule": args.schedule, "dtd_depth": args.dtd_depth, "dtd_us": args.dtd_us,
              "wake_cycles": args.wake_cycles, "s2_cycles": args.s2_cycles,
              "demo_mbps": args.demo_mbps,
              "checksum_repairs": repaired}
    if args.latency_cyc is None:
        config.update(timing_model="d45_32B", read_ns=args.read_ns, write_ns=args.write_ns,
                      merge_bytes=2048)
        timing = ["--read-ns", str(args.read_ns), "--write-ns", str(args.write_ns)]
    else:
        config.update(timing_model="legacy", setup_ns=args.latency_cyc * 5, merge_bytes=256)
        timing = ["--latency-cyc", str(args.latency_cyc)]
    save(folder / "config.json", config)

    binary = args.vp.resolve() if args.vp else build()
    if args.schedule == "rv32":
        timing.extend(["--dma-program", build_driver(folder)])
    subprocess.run([binary, "--replay", "replay.in", *timing, "--n45-mhz", str(args.n45_mhz),
                    "--n22-mhz", str(args.n22_mhz),
                    "--schedule", args.schedule, "--dtd-depth", str(args.dtd_depth),
                    "--dtd-us", str(args.dtd_us), "--wake-cycles", str(args.wake_cycles),
                    "--s2-cycles", str(args.s2_cycles),
                    "--dma2-bw-mbps", str(args.bw)], cwd=folder, check=True)
    rows, byte_count = check(folder, expected)
    report = summarize(folder, rows, byte_count, config)
    save(folder / "report.json", {**config, **report})
    print(f"PASS {len(rows)} decisions, {report['forwarded']} DTD packets, {byte_count} bytes verified")
    print(json.dumps(report, indent=2))
    if skipped or repaired:
        print(f"Skipped: {skipped}, checksum repairs: {repaired}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--pcap", type=Path, help="Ethernet PCAP/PCAPNG")
    source.add_argument("--demo", choices=["smoke", "single-flow", "interleaved"], default="smoke")
    parser.add_argument("--lan-ip", type=IPv4Address, help="select only this IPv4 source")
    parser.add_argument("--state", type=Path, help="initial_state.json; default: seed eligible flows")
    parser.add_argument("--packets", type=int, help="total packets in single-flow or interleaved demo (default 1000)")
    parser.add_argument("--limit", type=int, help="cap selected frames (default 10000 for captures)")
    parser.add_argument("--read-ns", type=float, help="total aligned 32 B HyperRAM read in ns (default 150)")
    parser.add_argument("--write-ns", type=float, help="total aligned 32 B HyperRAM write in ns (default 164)")
    parser.add_argument("--latency-cyc", type=float, help="legacy read/write setup in 5 ns ticks")
    parser.add_argument("--n45-mhz", type=float, default=614)
    parser.add_argument("--n22-mhz", type=float, default=200)
    parser.add_argument("--demo-mbps", type=float, help="pace synthetic input by L3 bits, rounded to us")
    parser.add_argument("--schedule", choices=["serial", "event", "spin", "hybrid", "rv32"], default="event")
    parser.add_argument("--dtd-depth", type=int, default=2, help="slots including in-service descriptor")
    parser.add_argument("--dtd-us", type=float, default=3, help="N45 chain budget after buffer fill (default 3 us)")
    parser.add_argument("--wake-cycles", type=int, default=60, help="modeled cycles per task wake")
    parser.add_argument("--s2-cycles", type=int, default=40, help="descriptor preparation per forward")
    parser.add_argument("--bw", type=float, help="merged 2 KiB HyperRAM MB/s (default 1387)")
    parser.add_argument("--out", type=Path, help="new or empty output directory")
    parser.add_argument("--vp", type=Path, help="use an existing VP executable and skip building")
    args = parser.parse_args()
    if args.demo_mbps is not None and (args.pcap or not 0 < args.demo_mbps < math.inf):
        parser.error("--demo-mbps requires synthetic input and a positive finite bitrate")
    if not 1 <= args.dtd_depth <= 3584 or not 0 <= args.dtd_us < math.inf:
        parser.error("DTD needs 1..3584 slots and a finite nonnegative service time")
    if not all(0 <= cycles <= 0xffffffff for cycles in (args.s2_cycles, args.wake_cycles)):
        parser.error("cycle costs must fit an unsigned 32-bit integer")
    if args.packets is not None and (args.pcap or args.demo == "smoke"):
        parser.error("--packets requires --demo single-flow or interleaved")
    if args.packets is None:
        args.packets = 1000
    if args.limit is None:
        args.limit = 10000 if args.pcap else max(8, args.packets)
    if args.latency_cyc is not None:
        if args.read_ns is not None or args.write_ns is not None:
            parser.error("choose --latency-cyc or nanosecond timing")
        if not math.isfinite(args.latency_cyc) or args.latency_cyc < 0:
            parser.error("legacy latency must be finite and nonnegative")
        if args.bw is None:
            args.bw = 200
    else:
        if args.read_ns is None:
            args.read_ns = 150
        if args.write_ns is None:
            args.write_ns = 164
        if args.bw is None:
            args.bw = 1387
        if args.bw > 1536 or not all(math.isfinite(ns) and ns >= 32000 / 1536
                                    for ns in (args.read_ns, args.write_ns)):
            parser.error("HyperRAM settings exceed the 384 MHz x16 DDR wire rate")
    if args.limit <= 0 or args.packets <= 0 or not math.isfinite(args.bw) or args.bw <= 0:
        parser.error("limit, packets and bw must be positive")
    if not all(0 < mhz <= 1e6 for mhz in (args.n22_mhz, args.n45_mhz)):
        parser.error("core clocks must be positive and within SystemC resolution")
    try:
        run(args)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, subprocess.CalledProcessError) as exc:
        sys.exit(f"FAIL: {exc}")


if __name__ == "__main__":
    main()
