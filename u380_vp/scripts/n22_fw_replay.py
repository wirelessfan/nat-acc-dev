"""V0.9.1 Real RV32EMAC N22 C Firmware Packet Replay inside JKU RISC-V VP++ (S1+SW Cache+DMA1+S3+DMA2+DTD)."""
import sys
from pathlib import Path as _Path
_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))
import argparse
import json
import subprocess
import tempfile
from ipaddress import IPv4Address
from pathlib import Path

from build_vp import BUILD, ROOT, build, n22_toolchain
from replay import write_plan
import ul_vectors


def compile_ul_firmware(folder: Path, opt: str = "-O2") -> Path:
    compiler, flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    elf = folder / f"n22_ul_fw_{opt.lstrip('-')}.elf"
    subprocess.run([
        str(compiler), *flags, opt, "-ffreestanding", "-nostdlib",
        "-msmall-data-limit=0", "-mno-relax", "-mno-save-restore",
        "-Wall", "-Wextra", "-Werror", "-Wstrict-aliasing=2",
        f"-I{inc_dir}", "-T", str(fw_dir / "n22_ul_fw.ld"),
        str(fw_dir / "n22_ul_start.S"), str(fw_dir / "n22_ul_fw.c"),
        "-o", str(elf),
    ], check=True)
    return elf


def verify_false_success_rejected(vp: Path, folder: Path, replay_in: Path) -> None:
    """Negative test: running a non-replay ELF (n22_boot.elf) with --replay MUST exit non-zero."""
    compiler, flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    boot_elf = folder / "n22_boot_neg.elf"
    subprocess.run([
        str(compiler), *flags, "-Os", "-ffreestanding", "-nostdlib",
        "-msmall-data-limit=0", "-mno-relax", "-mno-save-restore",
        "-T", str(fw_dir / "n22_boot.ld"),
        "-Wl,--defsym=N22_ILM_BASE=0x00000000,--defsym=N22_ILM_SIZE=0x10000,"
        "--defsym=N22_DLM_BASE=0x10000000,--defsym=N22_DLM_SIZE=0x10000",
        str(fw_dir / "n22_boot.S"), str(fw_dir / "n22_boot.c"),
        "-o", str(boot_elf),
    ], check=True)
    proc = subprocess.run([
        str(vp), "--elf", str(boot_elf), "--profile", "natacc_target",
        "--replay", str(replay_in), "--results-out", str(folder / "neg_packets.tsv"),
        "--trace-out", str(folder / "neg_trace.json"), "--sim-us", "200",
    ], cwd=folder, capture_output=True, text=True)
    if proc.returncode == 0:
        raise RuntimeError("NEGATIVE TEST FAILED: non-replay ELF returned exit code 0!")
    print(f"PASS [Negative Test] non-replay ELF properly rejected with exit code {proc.returncode}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--demo", choices=["smoke", "single-flow", "interleaved"], default="smoke")
    parser.add_argument("--packets", type=int, default=64)
    parser.add_argument("--n22-mhz", type=float, default=200.0)
    parser.add_argument("--sim-us", type=float, default=50000.0)
    parser.add_argument("--opt", choices=["O2", "Os"], default="O2")
    parser.add_argument("--check-negative", action="store_true")
    parser.add_argument("--vp", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()

    BUILD.mkdir(exist_ok=True)
    folder = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix=f"n22-fw-{args.demo}-", dir=BUILD))
    folder.mkdir(parents=True, exist_ok=True)
    print(f"Run directory: {folder}", flush=True)

    elf = compile_ul_firmware(folder, f"-{args.opt}")
    vp = args.vp.resolve() if args.vp else build(with_vpp=True)

    records = ul_vectors.demo(args.demo, args.packets)
    state = ul_vectors.seed(records[:-1] if args.demo == "smoke" else records)
    mapping = ul_vectors.validate(state)
    wan = IPv4Address(state["wan_ip"])
    expected = [ul_vectors.reference(frame, mapping, wan) for _, frame in records]
    replay_in = folder / "replay.in"
    write_plan(replay_in, wan, mapping, records)

    if args.check_negative:
        verify_false_success_rejected(vp, folder, replay_in)

    results_tsv = folder / "packets.tsv"
    trace_json = folder / "u380_trace.json"
    cmd = [
        str(vp), "--elf", str(elf), "--profile", "natacc_target",
        "--replay", str(replay_in), "--results-out", str(results_tsv),
        "--trace-out", str(trace_json), "--n22-mhz", str(args.n22_mhz),
        "--sim-us", str(args.sim_us),
    ]
    subprocess.run(cmd, check=True, cwd=folder)

    rows = results_tsv.read_text(encoding="utf-8").splitlines()
    assert len(rows) - 1 == len(expected), f"Row count mismatch: {len(rows)-1} vs {len(expected)}"
    actions = {}
    inst_by_act = {}
    cyc_by_act = {}
    dlm_by_act = {}
    mmio_by_act = {}
    dma_poll_by_act = {}
    total_bytes = 0
    total_dma1 = 0
    for i, line in enumerate(rows[1:]):
        cols = line.split("\t")
        arr_us, st_us, end_us, act, l3_hex, ins, cyc, d1 = cols[:8]
        ilm_f = int(cols[8]) if len(cols) > 8 else 0
        dlm_c = float(cols[9]) if len(cols) > 9 else 0.0
        mmio_c = float(cols[10]) if len(cols) > 10 else 0.0
        dpoll_c = float(cols[11]) if len(cols) > 11 else 0.0
        _ = ilm_f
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
        dlm_by_act.setdefault(act, []).append(dlm_c)
        mmio_by_act.setdefault(act, []).append(mmio_c)
        dma_poll_by_act.setdefault(act, []).append(dpoll_c)
        total_bytes += len(got_l3)
        total_dma1 += int(d1)

    def mean_map(d):
        return {k: round(sum(v) / len(v), 1) for k, v in d.items()}

    report = {
        "mode": f"vp++_rv32emac_fw_{args.demo}",
        "opt": args.opt,
        "n22_mhz": args.n22_mhz,
        "verified_packets": len(expected),
        "verified_l3_bytes": total_bytes,
        "dma1_kicks": total_dma1,
        "actions": actions,
        "mean_minstret_by_action": mean_map(inst_by_act),
        "mean_mcycle_by_action": mean_map(cyc_by_act),
        "mean_dlm_cycles_by_action": mean_map(dlm_by_act),
        "mean_mmio_cycles_by_action": mean_map(mmio_by_act),
        "mean_dma_poll_cycles_by_action": mean_map(dma_poll_by_act),
    }
    (folder / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"PASS [VP++ RV32EMAC FW / {args.demo} ({args.opt})] {len(expected)} packets, {total_bytes} L3 bytes byte-verified!")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        sys.exit(f"FAIL: {exc}")
