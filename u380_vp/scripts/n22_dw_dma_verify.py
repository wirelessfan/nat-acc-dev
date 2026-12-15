"""V0.9.8 Step 4: Native DW AXI DMAC (Q10/Q11) & Two-Phase Prepare/Kick Verification Suite (Suite 22)."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "scripts"))
from build_vp import build, n22_toolchain  # noqa: E402
from sdio_capture_cal import audit_elf_gate_g7  # noqa: E402


def parse_stack_usage(su_path: Path) -> dict[str, int]:
    usage: dict[str, int] = {}
    if not su_path.is_file():
        return usage
    for line in su_path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.strip().split("\t")
        if len(parts) >= 2:
            func = parts[0].split(":")[-1]
            try:
                usage[func] = max(usage.get(func, 0), int(parts[1]))
            except ValueError:
                pass
    return usage


def compile_dw_fw(work: Path, opt: str) -> tuple[Path, dict[str, int]]:
    compiler, base_flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    obj_s = work / f"start_dw_{opt}.o"
    obj_c = work / f"n22_dw_dma_test_fw_{opt}.o"
    elf = work / f"n22_dw_dma_test_fw_{opt}.elf"

    safe_flags = ["-msmall-data-limit=0", "-mno-relax", "-mno-save-restore"]
    subprocess.run(
        [compiler, *base_flags, *safe_flags, f"-{opt}", "-c",
         str(fw_dir / "n22_ul_start.S"), "-o", str(obj_s)],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, *safe_flags, f"-{opt}",
            "-ffreestanding", "-Wall", "-Wextra", "-Werror",
            "-fstack-usage", f"-I{inc_dir}",
            "-c", str(fw_dir / "n22_dw_dma_test_fw.c"), "-o", str(obj_c),
        ],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, *safe_flags, f"-{opt}",
            "-Wl,-T", str(fw_dir / "n22_ul_fw.ld"),
            "-Wl,--gc-sections", "-Wl,--no-relax",
            str(obj_s), str(obj_c), "-o", str(elf),
        ],
        check=True,
    )
    return elf, parse_stack_usage(obj_c.with_suffix(".su"))


def run_host_ssot_checks(work: Path) -> None:
    gcc = shutil.which("gcc")
    if not gcc:
        raise RuntimeError("Host gcc not found for C11 DW DMAC SSOT check")
    ext = ".exe" if os.name == "nt" else ""
    bin_c11 = work / f"test_dw_dmac_ssot_c11{ext}"
    subprocess.run(
        [gcc, "-std=c11", "-Wall", "-Wextra", "-Werror",
         f"-I{ROOT / 'include'}", str(ROOT / "test" / "test_dw_dmac_ssot.c"),
         "-o", str(bin_c11)],
        check=True,
    )
    subprocess.run([str(bin_c11)], check=True)

    gxx = shutil.which("g++")
    if gxx:
        bin_cpp17 = work / f"test_dw_dmac_ssot_cpp17{ext}"
        subprocess.run(
            [gxx, "-x", "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
             f"-I{ROOT / 'include'}", str(ROOT / "test" / "test_dw_dmac_ssot.c"),
             "-o", str(bin_cpp17)],
            check=True,
        )
        subprocess.run([str(bin_cpp17)], check=True)


def run_vp_dw(vp_bin: Path, elf: Path, work: Path, opt: str, sim_us: float = 15000.0) -> dict:
    out_json = work / f"dw_verify_{opt}.json"
    trace_json = work / f"dw_verify_{opt}_trace.json"
    cmd = [
        str(vp_bin),
        "--elf", str(elf),
        "--profile", "natacc_cmdq_dw",
        "--irq-mode", "irq",
        "--tick-us", "0",
        "--sim-us", str(sim_us),
        "--dw-verify-out", str(out_json),
        "--trace-out", str(trace_json),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(
            f"DW verify failed ({opt}): rc={res.returncode}\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    return json.loads(out_json.read_text(encoding="utf-8"))


def main() -> int:
    ap = argparse.ArgumentParser(description="V0.9.8 Step 4 Native DW AXI DMAC Verification (Suite 22)")
    ap.add_argument("--opt", choices=("O2", "Os", "both"), default="both")
    args = ap.parse_args()

    vp_bin = build(with_vpp=True)
    opts = ("O2", "Os") if args.opt == "both" else (args.opt,)

    with TemporaryDirectory(prefix="u380_dw_verify_") as td:
        work = Path(td)
        run_host_ssot_checks(work)

        for opt in opts:
            elf, su = compile_dw_fw(work, opt)
            g7 = audit_elf_gate_g7(elf)
            if not g7["gate_g7_ok"]:
                raise AssertionError(f"Gate G7 failed on {opt}: {g7}")

            rep = run_vp_dw(vp_bin, elf, work, opt)
            if not rep.get("all_pass", False):
                raise AssertionError(
                    f"DW verify stage failed ({opt}): pass_mask=0x{rep.get('pass_mask', 0):x} "
                    f"fail_stage={rep.get('fail_stage')} fail_detail={rep.get('fail_detail')}"
                )
            assert rep["osr_cfg_detected"] == 1, f"OSR_LMT not detected in CFG_H: {rep}"
            assert rep["cfg2_encode_ok"] == 1
            assert rep["busy_reject_ok"] == 1
            assert rep["unaligned_cases_ok"] == 6
            assert rep["guard_bytes_intact"] == 1
            assert rep["concurrent_ok"] == 1
            assert rep["src_err_isolated_ok"] == 1
            assert rep["dst_err_isolated_ok"] == 1
            assert rep["abort_quiesced_ok"] == 1
            assert rep["abort_no_trailing_wr"] == 1
            assert rep["abort_reuse_ok"] == 1
            assert rep["wfi_irq_count"] >= 1
            assert rep["vp_irq_assert_cnt"] >= 1

            max_su = max(su.values()) if su else 0
            print(
                f"[Suite 22 DW-DMA2 -{opt}] PASS | "
                f"prep={rep['prep_cycles_avg']}cyc kick={rep['kick_cycles_avg']}cyc reap={rep['reap_cycles_avg']}cyc | "
                f"unaligned={rep['unaligned_cases_ok']}/6 guards=OK | "
                f"legacy_sg_lli={rep['legacy_sg_llis_used']} conc=OK | "
                f"err_iso=OK abort_quiesce=OK wfi_irq={rep['wfi_irq_count']} | "
                f"G7: ilm={g7['ilm_bytes']}B stack={rep['stack_used_bytes']}B max_su={max_su}B"
            )

    print("SUITE 22 (V0.9.8 Step 4 Native DW AXI DMAC Q10/Q11 + Prepare/Kick) PASSED!")
    return 0


if __name__ == "__main__":
    sys.exit(main())
