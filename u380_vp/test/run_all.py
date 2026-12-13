"""Cross-platform (Windows & Linux) unified regression suite for U380 Virtual Platform."""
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
    py = sys.executable
    gcc = shutil.which("gcc")
    if gcc:
        for sets in (8, 16, 32):
            out_bin = ROOT / "build" / f"test_ssot_{sets}{'.exe' if os.name == 'nt' else ''}"
            out_bin.parent.mkdir(parents=True, exist_ok=True)
            run_step(
                f"1/7 SSOT C11 Verification (SETS={sets})",
                [gcc, "-std=c11", "-Wall", "-Wextra", "-Werror",
                 f"-DNAT_SW_ELEPHANT_SETS={sets}U", f"-I{ROOT / 'include'}",
                 str(ROOT / "test" / "test_ssot.c"), "-o", str(out_bin)],
            )
            run_step(f"1/7 Run SSOT C11 (SETS={sets})", [str(out_bin)])
    else:
        print("\n[SKIP] gcc not found for host C11 SSOT test")

    run_step("2/7 UL Packet Replay Smoke (V0.8.1)",
             [py, str(ROOT / "scripts" / "replay.py")])

    run_step("4/7 Bidi UL+DL+Overflow Smoke (V0.9)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "smoke"])

    run_step("5/7 Bidi 5G NR RedCap 330 Mbps Peak (3000 pkts, V0.9)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "redcap330", "--packets", "3000"])

    if rv32_compiler():
        run_step("3/7 VP++ RV32EMAC Boot & Trap Regression (V0.8.1)",
                 [py, str(ROOT / "scripts" / "n22_elf.py")])
        run_step("6/7 VP++ Real RV32EMAC FW UL Smoke (V0.9)",
                 [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "smoke"])
        run_step("7/7 VP++ Real RV32EMAC FW 16-Flow Interleaved (160 pkts, V0.9)",
                 [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "interleaved", "--packets", "160"])
    else:
        print("\n[SKIP] RISC-V cross compiler not found; set N22_GCC to run VP++ ELF tests")

    print("\nALL REGRESSION TESTS PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
