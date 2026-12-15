"""V0.9.8 Universal DMA1 CMD/RSP Scheduler & RV32EMAC Verification Suite (Suite 20)."""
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


def compile_cmdq_fw(work: Path, opt: str) -> tuple[Path, dict[str, int]]:
    compiler, base_flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    obj_s = work / f"start_cmdq_{opt}.o"
    obj_c = work / f"n22_cmdq_test_fw_{opt}.o"
    elf = work / f"n22_cmdq_test_fw_{opt}.elf"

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
            "-c", str(fw_dir / "n22_cmdq_test_fw.c"), "-o", str(obj_c),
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
        raise RuntimeError("Host gcc not found for C11 CMD/RSP SSOT check")
    ext = ".exe" if os.name == "nt" else ""
    bin_c11 = work / f"test_cmdq_ssot_c11{ext}"
    subprocess.run(
        [gcc, "-std=c11", "-Wall", "-Wextra", "-Werror",
         f"-I{ROOT / 'include'}", str(ROOT / "test" / "test_cmdq_ssot.c"),
         "-o", str(bin_c11)],
        check=True,
    )
    subprocess.run([str(bin_c11)], check=True)

    gxx = shutil.which("g++")
    if gxx:
        bin_cpp17 = work / f"test_cmdq_ssot_cpp17{ext}"
        subprocess.run(
            [gxx, "-x", "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
             f"-I{ROOT / 'include'}", str(ROOT / "test" / "test_cmdq_ssot.c"),
             "-o", str(bin_cpp17)],
            check=True,
        )
        subprocess.run([str(bin_cpp17)], check=True)


def run_vp_cmdq(
    vp_bin: Path,
    elf: Path,
    work: Path,
    tag: str,
    profile: str,
    max_inflight: int = 4,
    copy_delay_us: float = 20.0,
    seed_idx: int = 0,
    sim_us: float = 2000.0,
    expect_ok: bool = True,
) -> dict:
    out_json = work / f"cmdq_{tag}.json"
    trace_json = work / f"cmdq_{tag}_trace.json"
    cmd = [
        str(vp_bin),
        "--elf", str(elf),
        "--profile", profile,
        "--irq-mode", "irq",
        "--tick-us", "0",
        "--sim-us", str(sim_us),
        "--cmdq-max-inflight", str(max_inflight),
        "--cmdq-copy-delay-us", str(copy_delay_us),
        "--cmdq-seed-idx", hex(seed_idx),
        "--cmdq-verify-out", str(out_json),
        "--trace-out", str(trace_json),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if expect_ok and res.returncode != 0:
        raise AssertionError(
            f"VP CMDQ run '{tag}' failed (rc={res.returncode}):\n"
            f"STDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
    if not expect_ok and res.returncode == 0:
        raise AssertionError(
            f"VP CMDQ negative run '{tag}' unexpectedly passed!\nSTDOUT:\n{res.stdout}"
        )
    if not out_json.is_file():
        raise AssertionError(f"Missing CMDQ report JSON: {out_json} (rc={res.returncode})\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}")
    return json.loads(out_json.read_text(encoding="utf-8"))


def assert_full_cmdq_pass(rep: dict, tag: str, max_inflight: int, copy_delay_us: float) -> None:
    assert rep["finished"] is True, f"[{tag}] firmware did not finish"
    assert rep["all_pass"] is True, (
        f"[{tag}] pass_mask=0x{rep['pass_mask']:x} fail_stage={rep['fail_stage']} "
        f"fail_detail=0x{rep['fail_detail']:x}"
    )
    assert rep["abi_check_rc"] == 0, f"[{tag}] abi_check_rc={rep['abi_check_rc']}"
    if max_inflight >= 2 and copy_delay_us > 0.0:
        assert rep["p2_csum_before_copy"] == 1, f"[{tag}] expected CSUM16 OOO before slow COPY"
    if max_inflight >= 3:
        assert rep["p2_prio_order_ok"] == 1, f"[{tag}] expected HIGH prio before LOW"
    assert rep["p3_csum_tests_passed"] == 6, f"[{tag}] p3_csum_tests_passed={rep['p3_csum_tests_passed']}"
    assert rep["p4_cmds_completed"] == 33, f"[{tag}] p4_cmds_completed={rep['p4_cmds_completed']}"
    assert rep["p4_max_unconsumed_rsp"] == 32, f"[{tag}] p4_max_unconsumed_rsp={rep['p4_max_unconsumed_rsp']}"
    assert rep["p5_wrap_completed"] == 10, f"[{tag}] p5_wrap_completed={rep['p5_wrap_completed']}"
    assert rep["p6_wfi_immediate_ok"] == 1, f"[{tag}] p6_wfi_immediate_ok failed"
    assert rep["p6_wfi_already_pend_ok"] == 1, f"[{tag}] p6_wfi_already_pend_ok failed"
    assert rep["p6_wfi_coalesce_tail_ok"] == 1, f"[{tag}] p6_wfi_coalesce_tail_ok failed"
    assert rep["p6_irq_count"] >= 3, f"[{tag}] p6_irq_count={rep['p6_irq_count']}"
    assert rep["p7_bad_opcode_ok"] == 1, f"[{tag}] p7_bad_opcode_ok failed"
    assert rep["p7_bad_desc_ok"] == 1, f"[{tag}] p7_bad_desc_ok failed"
    assert rep["p7_axi_rw_err_ok"] == 1, f"[{tag}] p7_axi_rw_err_ok failed"
    assert rep["p7_quiesce_abort_ok"] == 1, f"[{tag}] p7_quiesce_abort_ok failed"
    assert rep["p7_rsp_write_fault_ok"] == 1, f"[{tag}] p7_rsp_write_fault_ok failed"
    assert rep["p8_pub_cycles_avg"] <= 100, f"[{tag}] pub_cycles_avg={rep['p8_pub_cycles_avg']} > 100"
    assert rep["p8_reap_cycles_avg"] <= 100, f"[{tag}] reap_cycles_avg={rep['p8_reap_cycles_avg']} > 100"
    assert rep["stack_free_bytes"] >= 2048, f"[{tag}] stack_free_bytes={rep['stack_free_bytes']} < 2048"
    hw = rep["hw_metrics"]
    assert hw["peak_rsp_depth"] == 32, f"[{tag}] peak_rsp_depth={hw['peak_rsp_depth']}"
    assert hw["bad_opcode_cnt"] >= 1 and hw["bad_desc_cnt"] >= 1 and hw["axi_err_cnt"] >= 2
    assert hw["irq_wakeup_cnt"] >= 3


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sweep-inflight", action="store_true", default=True)
    args = parser.parse_args()

    vp_bin = build(with_vpp=True)

    with TemporaryDirectory(prefix="u380_cmdq_") as tmp:
        work = Path(tmp)

        print("[1/5] Host C11 & C++17 CMD/RSP SSOT ABI/Layout/DLM-Budget verification...", flush=True)
        run_host_ssot_checks(work)

        print("[2/5] Compiling RV32EMAC n22_cmdq_test_fw.c (-O2 & -Os) + Gate G7 audit...", flush=True)
        elf_o2, su_o2 = compile_cmdq_fw(work, "O2")
        elf_os, su_os = compile_cmdq_fw(work, "Os")
        g7_o2 = audit_elf_gate_g7(elf_o2)
        g7_os = audit_elf_gate_g7(elf_os)
        print(
            f"  [G7] -O2 ilm={g7_o2['ilm_bytes']}B dlm={g7_o2['dlm_static_bytes']}B ok={g7_o2['gate_g7_ok']} max_su={max(su_o2.values(), default=0)}B | "
            f"-Os ilm={g7_os['ilm_bytes']}B dlm={g7_os['dlm_static_bytes']}B ok={g7_os['gate_g7_ok']} max_su={max(su_os.values(), default=0)}B",
            flush=True,
        )

        print("[3/5] Negative ABI rejection check on legacy --profile natacc_target...", flush=True)
        neg = run_vp_cmdq(
            vp_bin, elf_o2, work, tag="neg_legacy",
            profile="natacc_target", expect_ok=False,
        )
        assert neg["finished"] is True and neg["abi_check_rc"] == -2 and neg["pass_mask"] == 0, (
            f"Unexpected negative ABI result: {neg}"
        )
        print(f"  [PASS] natacc_target cleanly rejected with abi_check_rc={neg['abi_check_rc']}", flush=True)

        print("[4/5] Full Phases 1..8 CMD/RSP verification (-O2 & -Os, wraparound 0xFFFFFFFC, 20us OOO)...", flush=True)
        for opt, elf in (("O2", elf_o2), ("Os", elf_os)):
            rep = run_vp_cmdq(
                vp_bin, elf, work, tag=f"full_{opt}",
                profile="natacc_cmdq", max_inflight=4,
                copy_delay_us=20.0, seed_idx=0xFFFFFFFC,
            )
            assert_full_cmdq_pass(rep, f"full_{opt}", max_inflight=4, copy_delay_us=20.0)
            print(
                f"  [PASS] -{opt}: pass_mask=0x{rep['pass_mask']:02x} "
                f"ooo_csum_first={rep['p2_csum_before_copy']} prio_ok={rep['p2_prio_order_ok']} "
                f"csum_tests={rep['p3_csum_tests_passed']}/6 credits={rep['p4_cmds_completed']} "
                f"wrap={rep['p5_wrap_completed']} irqs={rep['p6_irq_count']} "
                f"pub={rep['p8_pub_cycles_avg']}cyc reap={rep['p8_reap_cycles_avg']}cyc "
                f"stack_used={rep['stack_used_bytes']}B free={rep['stack_free_bytes']}B",
                flush=True,
            )

        if args.sweep_inflight:
            print("[5/5] Sweeping MAX_INFLIGHT = 1, 2, 8 on natacc_cmdq (-O2)...", flush=True)
            for depth in (1, 2, 8):
                rep = run_vp_cmdq(
                    vp_bin, elf_o2, work, tag=f"inflight_{depth}",
                    profile="natacc_cmdq", max_inflight=depth,
                    copy_delay_us=20.0, seed_idx=0xFFFFFFFE,
                )
                assert_full_cmdq_pass(rep, f"inflight_{depth}", max_inflight=depth, copy_delay_us=20.0)
                print(
                    f"  [PASS] MAX_INFLIGHT={depth}: peak_inflight={rep['hw_metrics']['peak_inflight']} "
                    f"ooo_csum_first={rep['p2_csum_before_copy']} prio_ok={rep['p2_prio_order_ok']} "
                    f"pub={rep['p8_pub_cycles_avg']}cyc reap={rep['p8_reap_cycles_avg']}cyc",
                    flush=True,
                )

    print("\n[PASS] Suite 20 (V0.9.8 Universal DMA1 CMD/RSP Scheduler) verified.", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
