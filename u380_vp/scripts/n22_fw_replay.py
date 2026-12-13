"""V0.9 Real RV32EMAC N22 C Firmware Packet Replay inside JKU RISC-V VP++ (S1+SW Cache+DMA1+S3+DMA2+DTD)."""
import sys
from pathlib import Path as _Path
_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))
import argparse
import json
import subprocess
import sys
import tempfile
from ipaddress import IPv4Address
from pathlib import Path

from build_vp import BUILD, ROOT, build, n22_toolchain
from replay import write_plan
import ul_vectors


def compile_ul_firmware(folder: Path) -> Path:
    compiler, flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    elf = folder / "n22_ul_fw.elf"
    subprocess.run([
        str(compiler), *flags, "-O2", "-ffreestanding", "-nostdlib",
        "-msmall-data-limit=0", "-mno-relax", "-mno-save-restore",
        "-Wall", "-Wextra", "-Werror",
        f"-I{inc_dir}", "-T", str(fw_dir / "n22_ul_fw.ld"),
        str(fw_dir / "n22_ul_start.S"), str(fw_dir / "n22_ul_fw.c"),
        "-o", str(elf),
    ], check=True)
    return elf


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--demo", choices=["smoke", "single-flow", "interleaved"], default="smoke")
    parser.add_argument("--packets", type=int, default=64)
    parser.add_argument("--n22-mhz", type=float, default=200.0)
    parser.add_argument("--sim-us", type=float, default=50000.0)
    parser.add_argument("--vp", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    BUILD.mkdir(exist_ok=True)
    folder = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix=f"n22-fw-{args.demo}-", dir=BUILD))
    folder.mkdir(parents=True, exist_ok=True)
    print(f"Run directory: {folder}", flush=True)

    elf = compile_ul_firmware(folder)
    vp = args.vp.resolve() if args.vp else build(with_vpp=True)

    # Reuse exact V0.8.1 UL vectors & independent Python reference model!
    records = ul_vectors.demo(args.demo, args.packets)
    state = ul_vectors.seed(records[:-1] if args.demo == "smoke" else records)
    mapping = ul_vectors.validate(state)
    wan = IPv4Address(state["wan_ip"])
    expected = [ul_vectors.reference(frame, mapping, wan) for _, frame in records]
    replay_in = folder / "replay.in"
    write_plan(replay_in, wan, mapping, records)

    results_tsv = folder / "packets.tsv"
    trace_json = folder / "u380_trace.json"
    cmd = [
        str(vp), "--elf", str(elf), "--profile", "natacc_target",
        "--replay", str(replay_in), "--results-out", str(results_tsv),
        "--trace-out", str(trace_json), "--n22-mhz", str(args.n22_mhz),
        "--sim-us", str(args.sim_us),
    ]
    subprocess.run(cmd, check=True, cwd=folder)

    # Verify byte-for-byte against independent Python reference model
    rows = results_tsv.read_text(encoding="utf-8").splitlines()
    assert len(rows) - 1 == len(expected), f"Row count mismatch: {len(rows)-1} vs {len(expected)}"
    actions = {}
    inst_by_act = {}
    cyc_by_act = {}
    total_bytes = 0
    total_dma1 = 0
    for i, line in enumerate(rows[1:]):
        cols = line.split("\t")
        arr_us, st_us, end_us, act, l3_hex, ins, cyc, d1 = cols
        exp_act, exp_l3 = expected[i]
        if exp_act == "FORWARD":
            if act not in ("DMA_HIT", "CACHE_HIT"):
                raise ValueError(f"Packet {i}: expected forward, got={act}")
        elif act != exp_act:
            raise ValueError(f"Packet {i}: action mismatch got={act} exp={exp_act}")
        got_l3 = bytes.fromhex(l3_hex) if l3_hex else b""
        if got_l3 != exp_l3:
            raise ValueError(f"Packet {i} ({act}): L3 byte mismatch got={len(got_l3)}B exp={len(exp_l3)}B")
        actions[act] = actions.get(act, 0) + 1
        inst_by_act.setdefault(act, []).append(int(ins))
        cyc_by_act.setdefault(act, []).append(int(cyc))
        total_bytes += len(got_l3)
        total_dma1 += int(d1)

    report = {
        "mode": f"vp++_rv32emac_fw_{args.demo}",
        "n22_mhz": args.n22_mhz,
        "verified_packets": len(expected),
        "verified_l3_bytes": total_bytes,
        "dma1_kicks": total_dma1,
        "actions": actions,
        "mean_minstret_by_action": {k: round(sum(v) / len(v), 1) for k, v in inst_by_act.items()},
        "mean_mcycle_by_action": {k: round(sum(v) / len(v), 1) for k, v in cyc_by_act.items()},
    }
    (folder / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"PASS [VP++ RV32EMAC FW / {args.demo}] {len(expected)} packets, {total_bytes} L3 bytes byte-verified!")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        sys.exit(f"FAIL: {exc}")
