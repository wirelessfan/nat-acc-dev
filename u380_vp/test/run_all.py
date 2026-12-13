"""Cross-platform (Windows & Linux) unified regression suite for U380 Virtual Platform (V0.9.1)."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from build_vp import rv32_compiler  # noqa: E402


def run_step(title: str, cmd: list[str], cwd: Path = ROOT.parent) -> None:
    print(f"\n=== {title} ===", flush=True)
    subprocess.run(cmd, check=True, cwd=cwd)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--allow-skip-fw",
        action="store_true",
        help="Explicitly allow skipping RV32EMAC firmware tests when no RISC-V compiler is installed.",
    )
    args = parser.parse_args()

    py = sys.executable
    gcc = shutil.which("gcc")
    if not gcc:
        print("\n[FAIL] Host gcc not found for C11 SSOT verification.", file=sys.stderr)
        return 1

    for sets in (8, 16, 32):
        out_bin = ROOT / "build" / f"test_ssot_{sets}{'.exe' if os.name == 'nt' else ''}"
        out_bin.parent.mkdir(parents=True, exist_ok=True)
        run_step(
            f"1/8 SSOT C11 Verification (SETS={sets})",
            [gcc, "-std=c11", "-Wall", "-Wextra", "-Werror",
             f"-DNAT_SW_ELEPHANT_SETS={sets}U", f"-I{ROOT / 'include'}",
             str(ROOT / "test" / "test_ssot.c"), "-o", str(out_bin)],
        )
        run_step(f"1/8 Run SSOT C11 (SETS={sets})", [str(out_bin)])

    run_step("2/8 UL Packet Replay Smoke (V0.8.1)",
             [py, str(ROOT / "scripts" / "replay.py")])

    run_step("3/8 Bidi UL+DL+Overflow+StaticRule+ProtoGuard Smoke (V0.9.1)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "smoke"])

    run_step("4/8 Bidi DTD/N45 Backpressure & DL Preemption Contention (V0.9.1)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "contention"])

    run_step("5/8 Bidi 5G NR RedCap 330 Mbps Peak (3000 pkts, V0.9.1)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "redcap330", "--packets", "3000"])

    if not rv32_compiler():
        msg = "RISC-V cross compiler not found (set N22_GCC or install gcc-riscv64-unknown-elf / AndeSight)."
        if args.allow_skip_fw:
            print(f"\n[SKIP] {msg}")
            print("\nPARTIAL PASS (FW SKIPPED BY --allow-skip-fw)")
            return 0
        print(f"\n[FAIL] {msg}\nUse --allow-skip-fw only if intentionally running behavioral-only checks.", file=sys.stderr)
        return 2

    run_step("6/8 VP++ RV32EMAC Boot & Trap Regression (V0.8.1)",
             [py, str(ROOT / "scripts" / "n22_elf.py")])

    run_step("7/8 VP++ Real RV32EMAC FW UL Smoke (-O2 + Negative False-Success Test, V0.9.1)",
             [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "smoke", "--opt", "O2", "--check-negative", "--check-dma-err"])

    run_step("8/8 VP++ Real RV32EMAC FW 16-Flow Interleaved (-O2 & -Os, 160 pkts, V0.9.1)",
             [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "interleaved", "--packets", "160", "--opt", "O2"])
    run_step("8/8 VP++ Real RV32EMAC FW 16-Flow Interleaved (-Os check, 160 pkts, V0.9.1)",
             [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "interleaved", "--packets", "160", "--opt", "Os"])

    print("\nALL 8 REGRESSION SUITES PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
