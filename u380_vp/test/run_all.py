"""Cross-platform (Windows & Linux) unified regression suite for U380 Virtual Platform (V0.9.8)."""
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

    for sets in (8, 16, 32, 64):
        out_bin = ROOT / "build" / f"test_ssot_{sets}{'.exe' if os.name == 'nt' else ''}"
        out_bin.parent.mkdir(parents=True, exist_ok=True)
        run_step(
            f"1/24 SSOT C11 Verification (SETS={sets})",
            [gcc, "-std=c11", "-Wall", "-Wextra", "-Werror",
             f"-DNAT_SW_ELEPHANT_SETS={sets}U", "-DNAT_SW_ELEPHANT_WAYS=4U", f"-I{ROOT / 'include'}",
             str(ROOT / "test" / "test_ssot.c"), "-o", str(out_bin)],
        )
        run_step(f"1/24 Run SSOT C11 (SETS={sets})", [str(out_bin)])

    run_step("2/24 UL Packet Replay Smoke (V0.8.1)",
             [py, str(ROOT / "scripts" / "replay.py")])

    run_step("3/24 Bidi UL+DL+Overflow+StaticRule+ProtoGuard Smoke (V0.9.1)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "smoke"])

    run_step("4/24 Bidi DTD/N45 Backpressure & DL Preemption Contention (V0.9.1)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "contention"])

    run_step("5/24 Bidi 5G NR RedCap 330 Mbps Peak (3000 pkts, V0.9.1)",
             [py, str(ROOT / "scripts" / "bidi_replay.py"), "--mode", "redcap330", "--packets", "3000"])

    if not rv32_compiler():
        msg = "RISC-V cross compiler not found (set N22_GCC or install gcc-riscv64-unknown-elf / AndeSight)."
        if args.allow_skip_fw:
            print(f"\n[SKIP] {msg}")
            print("\nPARTIAL PASS (FW SKIPPED BY --allow-skip-fw)")
            return 0
        print(f"\n[FAIL] {msg}\nUse --allow-skip-fw only if intentionally running behavioral-only checks.", file=sys.stderr)
        return 2

    run_step("6/24 VP++ RV32EMAC Boot & Trap Regression (V0.8.1)",
             [py, str(ROOT / "scripts" / "n22_elf.py")])

    run_step("7/24 VP++ Real RV32EMAC FW UL Smoke (-O2 + Negative + DMA2 Err, V0.9.1)",
             [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "smoke", "--opt", "O2", "--check-negative", "--check-dma-err"])

    run_step("8/24 VP++ Real RV32EMAC FW 16-Flow UL Interleaved (-O2 & -Os, 160 pkts, V0.9.1)",
             [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "interleaved", "--packets", "160", "--opt", "O2"])
    run_step("8/24 VP++ Real RV32EMAC FW 16-Flow UL Interleaved (-Os check, 160 pkts, V0.9.1)",
             [py, str(ROOT / "scripts" / "n22_fw_replay.py"), "--demo", "interleaved", "--packets", "160", "--opt", "Os"])

    run_step("9/24 VP++ Real RV32EMAC Full Bidi FW Smoke (-O2 + DMA2 Err & -Os) + Contention (V0.9.3)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "smoke", "--opt", "O2", "--check-dma-err", "--check-negative"])
    run_step("9/24 VP++ Real RV32EMAC Full Bidi FW Smoke (-Os check, V0.9.3)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "smoke", "--opt", "Os"])
    run_step("9/24 VP++ Real RV32EMAC Full Bidi FW Native Scheduling & DL Preemption Contention (V0.9.3)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "contention", "--opt", "O2"])

    run_step("10/24 VP++ Real RV32EMAC Full Bidi FW 5G NR RedCap 330 Mbps @ 297B 200MHz, 16 Static Rules (-O2, V0.9.3)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "redcap330", "--pkt-bytes", "297", "--packets", "480", "--n22-mhz", "200", "--static-rules", "16", "--opt", "O2"])
    run_step("10/24 VP++ Real RV32EMAC Full Bidi FW 5G NR RedCap 330 Mbps @ 297B 200MHz, 16 Static Rules (-Os, V0.9.3)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "redcap330", "--pkt-bytes", "297", "--packets", "480", "--n22-mhz", "200", "--static-rules", "16", "--opt", "Os"])

    run_step("11/24 V0.9.4 Real PCAP Round-Trip & IMIX Micro-Burst + 256-bit Collision Boundary (-O2)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "pcap", "--packets", "480", "--static-rules", "16", "--opt", "O2"])
    run_step("11/24 V0.9.4 IMIX Mixed-Size + 16-Pkt Micro-Burst (-O2)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "imix", "--packets", "600", "--static-rules", "16", "--opt", "O2"])
    run_step("11/24 V0.9.4 IMIX + 256-bit Static-Rule All-Collision Boundary (-O2)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "imix", "--packets", "600", "--static-rules", "16", "--static-rules-collision", "--opt", "O2"])

    run_step("12/24 V0.9.4 Large Concurrent Flow Scale (16..1024 Zipf/Uniform) & WFI/IRQ/Tick Eval (-O2)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "flow_scale", "--warmup-packets", "256", "--packets", "600", "--pkt-bytes", "297", "--static-rules", "16", "--opt", "O2"])
    run_step("12/24 V0.9.4 WFI Idle Yield, Doorbell IRQ & 1 ms Tick Overhead Eval (-O2)",
             [py, str(ROOT / "scripts" / "n22_bidi_fw_replay.py"), "--mode", "irq_eval", "--packets", "480", "--pkt-bytes", "297", "--static-rules", "16", "--opt", "O2"])

    run_step("13/24 V0.9.4 N22 Real-Board vs. VP++ mcycle/minstret Calibration Suite (-O2 + Board ELF & -Os)",
             [py, str(ROOT / "scripts" / "n22_board_cal.py"), "--opt", "O2", "--emit-board-elf"])
    run_step("13/24 V0.9.4 N22 Real-Board vs. VP++ Calibration Suite (-Os)",
             [py, str(ROOT / "scripts" / "n22_board_cal.py"), "--opt", "Os", "--emit-board-elf"])

    run_step("14/24 V0.9.5.1 Patch 2 RNDIS Golden, Backpressure, P0/P1 Guards, T1-T4 Tiers & Batch/IRQ (-O2)",
             [py, str(ROOT / "scripts" / "n22_rndis_replay.py"), "--mode", "all", "--opt", "O2", "--packets", "480"])
    run_step("14/24 V0.9.5.1 Patch 2 RNDIS Golden, P0/P1 Guards & T1-T4 Tiers (-Os check)",
             [py, str(ROOT / "scripts" / "n22_rndis_replay.py"), "--mode", "golden", "--opt", "Os"])
    run_step("14/24 V0.9.5.1 Patch 2 RNDIS P0/P1 Guards (-Os check)",
             [py, str(ROOT / "scripts" / "n22_rndis_replay.py"), "--mode", "p0_p1_guard", "--opt", "Os"])
    run_step("14/24 V0.9.5.1 Patch 2 RNDIS T1-T4 Graded Tiers (-Os check)",
             [py, str(ROOT / "scripts" / "n22_rndis_replay.py"), "--mode", "tiers", "--opt", "Os", "--packets", "480"])

    run_step("15/24 V0.9.5.2 SDIO Python Models & ADMA Golden/Negative Self-Tests",
             [py, str(ROOT / "scripts" / "sdio_models.py")])
    run_step("15/24 V0.9.5.2 SDIO Wi-Fi ADMA (DW & D40L), 3-Stage Lifecycle, Credit BP & Multi-Port Golden (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_sdio_replay.py"), "--mode", "golden"])

    run_step("16/24 V0.9.5.3 Real SDIO Timing + In-Band 0x12, Async/HW-SG DMA2 Parity & Unified Window Guards (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_sdio_replay.py"), "--mode", "v0953_guard"])

    run_step("17/24 V0.9.6 Batch 1: DMA2 SSOT, Live Ctrl-Plane Churn & Bounded PUNT Pool Isolation (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_sdio_replay.py"), "--mode", "v096_guard"])

    run_step("18/24 V0.9.6 Batch 2: Event-Driven PUNT Flow Cutover, SDIO Watchdog/Fault Isolation & Gate G7 (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_sdio_replay.py"), "--mode", "v096_b2_guard"])

    run_step("19/24 V0.9.7 N22 3-Level RTC Scheduler, 1-Level ISR Preemption, Stack Watermark & T1-T3 Guard (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_sched_verify.py"), "--mode", "all", "--opt", "both"])

    run_step("20/24 V0.9.8 Universal DMA1 CMD/RSP Scheduler, COPY/CSUM16 OOO, Credits, Wraparound, WFI/IRQ & Faults (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_cmdq_verify.py")])

    run_step("21/24 V0.9.8 Step 3 Fixed Packet Context Pool, Miss/Hit Non-Blocking Pipeline, Invalidation, WFI & HOL <100us (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_pipe_verify.py")])

    run_step("22/24 V0.9.8 Step 4 Native DW AXI DMAC (Q10/Q11), 64B LLI, Prepare/Kick Driver, Error Isolation & Abort (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_dw_dma_verify.py")])

    run_step("23/24 V0.9.8 Stage 1 Integrated Product Firmware (n22_sdio_fw.c) CMD/RSP Async Pipeline, Q1 Bypass, Dedup, Invalidation, tick=0 WFI & T2/T4 A/B (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_sdio_cmdq_verify.py")])

    run_step("24/24 V0.9.8 Stage 2 Integrated Product Firmware (n22_sdio_fw.c) Native DW AXI DMAC (4-Ch LLI), Parity, Fault Isolation, Credit Staging & 3-Way Perf (-O2 & -Os)",
             [py, str(ROOT / "scripts" / "n22_sdio_dw_verify.py")])

    print("\nALL 24 REGRESSION SUITES PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
