"""V0.9.4 N22 Real-Board vs. VP++ mcycle/minstret Calibration Harness."""
import sys
from pathlib import Path as _Path

_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))

import argparse
import json
import re
import subprocess
import tempfile
from pathlib import Path

from build_vp import BUILD, ROOT, build, n22_toolchain

KERNELS = [
    ("k0_alu_hash", "ALU/ILM 5-tuple FNV-1a hash"),
    ("k1_csum_snat", "DLM SNAT + RFC1624 IP/TCP csum"),
    ("k2_csum_dnat", "DLM DNAT + RFC1624 IP/TCP csum"),
    ("k3_sw_cache_hit", "DLM SW Elephant Cache lookup hit"),
    ("k4_static_fast_reject", "DLM 256-bit static fast-reject"),
    ("k5_static_collision_16", "DLM 256-bit static 16-rule collision"),
    ("k6_sram_read32", "AXI+SRAM 32-word sequential read"),
    ("k7_dlm_memcpy297", "DLM 297-byte packet copy"),
]
CAL_ITERS = 64


def compile_cal_elf(
    folder: Path,
    opt: str = "-O2",
    profile: str = "natacc_target",
    board_uart_base: str | None = None,
) -> Path:
    compiler, flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    is_board = profile == "u380_silicon"
    suffix = "_u380_silicon" if is_board else "_natacc_target"
    if board_uart_base:
        suffix += "_uart"
    elf = folder / f"n22_board_cal_{opt.lstrip('-')}{suffix}.elf"
    extra: list[str] = []
    if board_uart_base:
        extra.append(f"-DBOARD_UART_BASE={board_uart_base}")
    if is_board:
        extra.append("-DNAT_SW_ELEPHANT_SETS=16U")
        extra.append("-Wl,--defsym=board_silicon=1")
    subprocess.run(
        [
            str(compiler),
            *flags,
            opt,
            "-ffreestanding",
            "-nostdlib",
            "-msmall-data-limit=0",
            "-mno-relax",
            "-mno-save-restore",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wstrict-aliasing=2",
            *extra,
            f"-I{inc_dir}",
            "-T",
            str(fw_dir / "n22_board_cal.ld"),
            str(fw_dir / "n22_ul_start.S"),
            str(fw_dir / "n22_board_cal.c"),
            "-o",
            str(elf),
        ],
        check=True,
    )
    return elf


def run_vp_calibration(
    vp: Path,
    folder: Path,
    opt: str = "-O2",
    n22_mhz: float = 200.0,
    profile: str = "natacc_target",
    board_uart_base: str | None = None,
) -> dict:
    elf = compile_cal_elf(folder, opt=opt, profile=profile, board_uart_base=board_uart_base)
    trace_path = folder / f"cal_trace_{profile}_{opt.lstrip('-')}.json"
    cmd = [
        str(vp),
        "--elf",
        str(elf),
        "--profile",
        profile,
        "--n22-mhz",
        str(n22_mhz),
        "--sim-us",
        "20000",
        "--trace-out",
        str(trace_path),
    ]
    if profile == "u380_silicon" and board_uart_base:
        cmd.extend(["--until-uart", "CAL_DONE"])
    proc = subprocess.run(
        cmd,
        check=True,
        cwd=folder,
        capture_output=True,
        text=True,
    )
    m = re.search(r"^SRAM\s+([0-9a-fA-F ]+)$", proc.stdout, re.MULTILINE)
    if not m:
        raise RuntimeError(f"Could not parse SRAM mailbox from VP++ output:\n{proc.stdout}")
    words = [int(tok, 16) for tok in m.group(1).split()]
    if len(words) < len(KERNELS) * 2:
        raise RuntimeError(f"Expected 16 SRAM words, got {len(words)}")

    results = {}
    for idx, (kname, desc) in enumerate(KERNELS):
        tot_ins = words[2 * idx]
        tot_cyc = words[2 * idx + 1]
        if tot_ins == 0 or tot_cyc == 0:
            raise RuntimeError(f"Calibration kernel {kname} returned zero counters: ins={tot_ins}, cyc={tot_cyc}")
        mean_ins = tot_ins / CAL_ITERS
        mean_cyc = tot_cyc / CAL_ITERS
        results[kname] = {
            "desc": desc,
            "iters": CAL_ITERS,
            "total_minstret": tot_ins,
            "total_mcycle": tot_cyc,
            "mean_minstret": round(mean_ins, 2),
            "mean_mcycle": round(mean_cyc, 2),
            "cpi": round(mean_cyc / mean_ins, 3),
        }

    uart_lines = [line for line in proc.stdout.splitlines() if line.startswith("CAL ")]
    return {
        "opt": opt,
        "profile": profile,
        "n22_mhz": n22_mhz,
        "elf": str(elf),
        "kernels": results,
        "uart_lines": uart_lines,
        "stdout": proc.stdout,
    }


def validate_board_kernels(kernels: dict[str, dict], label: str) -> None:
    expected = {name for name, _ in KERNELS}
    missing = expected.difference(kernels)
    if missing:
        raise ValueError(f"{label}: missing calibration kernels {sorted(missing)}")
    for name in expected:
        sample = kernels[name]
        if sample.get("iters") != CAL_ITERS:
            raise ValueError(f"{label}: {name} requires {CAL_ITERS} iterations")
        for field in ("total_minstret", "total_mcycle"):
            value = sample.get(field)
            if type(value) is not int or value <= 0:
                raise ValueError(f"{label}: invalid {name} {field}={value}")


def parse_board_log(path: Path) -> dict[str, dict]:
    """Parse either JSON (same schema as vp_cal.json) or UART lines:
       CAL <name> iters=<N> minstret=<I> mcycle=<C>"""
    txt = path.read_text(encoding="utf-8")
    if txt.lstrip().startswith("{"):
        data = json.loads(txt)
        kernels = data.get("u380_silicon_kernels", data.get("kernels", data))
        validate_board_kernels(kernels, str(path))
        return kernels
    return parse_uart_text(txt, str(path))


def parse_uart_text(txt: str, label: str = "uart") -> dict[str, dict]:
    parsed: dict[str, dict] = {}
    for line in txt.splitlines():
        m = re.search(r"CAL\s+(\S+)\s+iters=(\d+)\s+minstret=(\d+)\s+mcycle=(\d+)", line)
        if m:
            kname = m.group(1)
            if kname in parsed:
                raise ValueError(f"{label}: duplicate calibration kernel {kname}")
            iters = int(m.group(2))
            ins = int(m.group(3))
            cyc = int(m.group(4))
            parsed[kname] = {
                "iters": iters,
                "total_minstret": ins,
                "total_mcycle": cyc,
                "mean_minstret": round(ins / max(iters, 1), 2),
                "mean_mcycle": round(cyc / max(iters, 1), 2),
                "cpi": round(cyc / max(ins, 1), 3),
            }
    validate_board_kernels(parsed, label)
    return parsed


def compare_board_vs_vp(vp_res: dict, board_kernels: dict[str, dict]) -> dict:
    diffs = {}
    for kname, vp_k in vp_res["kernels"].items():
        bk = board_kernels[kname]
        ins_diff_pct = ((bk["mean_minstret"] - vp_k["mean_minstret"]) / max(vp_k["mean_minstret"], 1e-9)) * 100.0
        cyc_diff_pct = ((bk["mean_mcycle"] - vp_k["mean_mcycle"]) / max(vp_k["mean_mcycle"], 1e-9)) * 100.0
        diffs[kname] = {
            "vp_minstret": vp_k["mean_minstret"],
            "board_minstret": bk["mean_minstret"],
            "minstret_delta_pct": round(ins_diff_pct, 2),
            "vp_mcycle": vp_k["mean_mcycle"],
            "board_mcycle": bk["mean_mcycle"],
            "mcycle_delta_pct": round(cyc_diff_pct, 2),
            "vp_cpi": vp_k["cpi"],
            "board_cpi": bk["cpi"],
        }
    return diffs


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--opt", choices=["O2", "Os"], default="O2")
    parser.add_argument("--n22-mhz", type=float, default=200.0)
    parser.add_argument("--compare-board", type=Path, help="Real-board UART log or JSON to compare against VP++.")
    parser.add_argument(
        "--emit-board-elf",
        action="store_true",
        help="Also compile & verify u380_silicon (32K ILM @ 0x00200000, 8K DLM @ 0x00208000) UART-enabled board ELF.",
    )
    parser.add_argument("--vp", type=Path)
    parser.add_argument("--out", type=Path)
    args = parser.parse_args()
    board_k = parse_board_log(args.compare_board) if args.compare_board else None

    BUILD.mkdir(exist_ok=True)
    folder = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="n22-board-cal-", dir=BUILD))
    folder.mkdir(parents=True, exist_ok=True)
    vp = args.vp.resolve() if args.vp else build(with_vpp=True)

    opt_flag = f"-{args.opt}"
    res = run_vp_calibration(vp, folder, opt=opt_flag, n22_mhz=args.n22_mhz, profile="natacc_target")
    res.pop("stdout", None)

    if args.emit_board_elf or args.compare_board:
        board_res = run_vp_calibration(
            vp,
            folder,
            opt=opt_flag,
            n22_mhz=args.n22_mhz,
            profile="u380_silicon",
            board_uart_base="0x10000020U",
        )
        uart_log = folder / f"u380_silicon_uart_{args.opt}.log"
        if args.compare_board and args.compare_board.resolve() == uart_log:
            uart_log = folder / f"vp_{uart_log.name}"
        uart_log.write_text(board_res["stdout"], encoding="utf-8")
        parsed_uart = parse_uart_text(board_res["stdout"], str(uart_log))
        for kname, _ in KERNELS:
            for field in ("total_minstret", "total_mcycle"):
                if parsed_uart[kname][field] != board_res["kernels"][kname][field]:
                    raise RuntimeError(f"UART vs SRAM mismatch on u380_silicon for {kname} {field}")
        res["board_uart_elf"] = board_res["elf"]
        res["u380_silicon_verified"] = True
        res["u380_silicon_uart_log"] = str(uart_log)
        res["u380_silicon_kernels"] = board_res["kernels"]

    print(f"\n=== N22 Board Calibration Baseline (VP++ {opt_flag} @ {args.n22_mhz:.0f} MHz) ===")
    print(f"{'Kernel':<24} {'minstret':>10} {'mcycle':>10} {'CPI':>8}  Description")
    for kname, _ in KERNELS:
        k = res["kernels"][kname]
        print(f"{kname:<24} {k['mean_minstret']:>10.2f} {k['mean_mcycle']:>10.2f} {k['cpi']:>8.3f}  {k['desc']}")

    if args.emit_board_elf:
        print(f"\nVerified u380_silicon board ELF (0x00200000/0x00208000 + UART2): {res['board_uart_elf']}")

    if board_k is not None:
        # Use the UART-enabled image for both sides of the comparison.
        diffs = compare_board_vs_vp(board_res, board_k)
        res["board_comparison_profile"] = board_res["profile"]
        res["board_comparison"] = diffs
        print(f"\n=== Board vs. VP++ u380_silicon Calibration Diff ({args.compare_board}) ===")
        print(f"{'Kernel':<24} {'VP cyc':>9} {'Brd cyc':>9} {'Delta%':>8} {'VP CPI':>7} {'Brd CPI':>8}")
        for kname, d in diffs.items():
            print(
                f"{kname:<24} {d['vp_mcycle']:>9.2f} {d['board_mcycle']:>9.2f} "
                f"{d['mcycle_delta_pct']:>+7.2f}% {d['vp_cpi']:>7.3f} {d['board_cpi']:>8.3f}"
            )

    output = folder / "vp_cal.json"
    if args.compare_board and args.compare_board.resolve() == output:
        output = folder / "vp_cal_comparison.json"
    output.write_text(json.dumps(res, indent=2), encoding="utf-8")
    print(f"\nPASS [N22 Board Calibration {opt_flag}] 8/8 micro-kernels verified -> {output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
