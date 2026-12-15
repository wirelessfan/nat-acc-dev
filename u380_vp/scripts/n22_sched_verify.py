"""V0.9.7 VP++ N22 3-Level RTC Scheduler & 1-Level ISR Preemption Verification (Suite 19A)."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
from build_vp import build, n22_toolchain  # noqa: E402
from sdio_capture_cal import audit_elf_gate_g7  # noqa: E402


def parse_stack_usage(su_path: Path) -> dict[str, int]:
    """Parse GCC -fstack-usage (.su) file into {func_name: frame_bytes}."""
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


def compile_sched_fw(work: Path, opt: str) -> tuple[Path, dict[str, int]]:
    compiler, base_flags = n22_toolchain()
    fw_dir = ROOT / "firmware"
    inc_dir = ROOT / "include"
    obj_s = work / f"start_{opt}.o"
    obj_c = work / f"sched_fw_{opt}.o"
    elf = work / f"n22_sched_test_fw_{opt}.elf"

    subprocess.run(
        [compiler, *base_flags, f"-{opt}", "-c", str(fw_dir / "n22_ul_start.S"), "-o", str(obj_s)],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, f"-{opt}", "-ffreestanding", "-Wall", "-Wextra", "-Werror",
            "-fstack-usage", f"-I{inc_dir}",
            "-c", str(fw_dir / "n22_sched_test_fw.c"), "-o", str(obj_c),
        ],
        check=True,
    )
    subprocess.run(
        [
            compiler, *base_flags, f"-{opt}",
            "-Wl,-T", str(fw_dir / "n22_ul_fw.ld"), "-Wl,--gc-sections",
            str(obj_s), str(obj_c), "-o", str(elf),
        ],
        check=True,
    )
    su_file = obj_c.with_suffix(".su")
    return elf, parse_stack_usage(su_file)


def verify_trace_preemption_sequence(trace: list[dict]) -> None:
    """Assert Phase 2 trace shows LOW_BEGIN -> ISR_MEI -> LOW_END -> HIGH_BEGIN -> HIGH_END -> MED_BEGIN."""
    p2_tags = [ev["tag"] for ev in trace if ev["val"] == 2]
    # Tags: 1=HIGH_B, 2=HIGH_E, 3=MED_B, 4=MED_E, 5=LOW_B, 6=LOW_E, 7=ISR_MEI, 8=ISR_MTI
    expected_prefix = [5, 7, 6, 1, 2, 3, 4]
    if p2_tags[:len(expected_prefix)] != expected_prefix:
        raise AssertionError(
            f"Phase 2 preemption trace mismatch: got prefix {p2_tags[:10]}, expected {expected_prefix}"
        )


def run_opt(vp_bin: Path, opt: str) -> dict:
    with TemporaryDirectory(prefix=f"u380_sched_{opt}_") as td:
        work = Path(td)
        elf, su = compile_sched_fw(work, opt)
        g7 = audit_elf_gate_g7(elf)
        if not g7["gate_g7_ok"]:
            raise AssertionError(f"Gate G7 failed for sched_test_fw -{opt}: {g7}")

        out_json = work / f"sched_{opt}.json"
        trace_json = work / f"trace_{opt}.json"
        cmd = [
            str(vp_bin),
            "--elf", str(elf),
            "--profile", "natacc_target",
            "--sched-verify-out", str(out_json),
            "--trace-out", str(trace_json),
            "--sim-us", "5000",
            "--n22-mhz", "200",
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0 or not out_json.is_file():
            raise AssertionError(
                f"VP sched verify failed (-{opt}, rc={res.returncode}):\n{res.stdout}\n{res.stderr}"
            )
        rep = json.loads(out_json.read_text(encoding="utf-8"))

        # Strict assertions on all 5 phases
        assert rep["finished"] and rep["all_pass"], f"all_pass=False (-{opt}): {rep}"
        assert rep["pass_mask"] == 0x1F, f"pass_mask=0x{rep['pass_mask']:x} (-{opt})"

        p1 = rep["phase1"]
        assert p1["order_ok"] == 1 and p1["bounded_slices"] == 3, f"Phase 1 fail: {p1}"

        p2 = rep["phase2"]
        st = rep["phase5_stack"]
        assert p2["high_ran_right_after_low"] == 1, f"Phase 2 HIGH preemption fail: {p2}"
        assert p2["med_ran_after_high"] == 1, f"Phase 2 MED order fail: {p2}"
        assert p2["simul_both_handled"] == 1, f"Phase 2 simultaneous MEI+MTI fail: {p2}"
        assert p2["mepc_regs_intact"] == 1, f"Phase 2 register/mepc integrity fail: {p2}"
        assert st["stack_bottom"] < p2["isr_sp"] < p2["low_sp"] < st["stack_top"], (
            f"Shared downward stack invariant violated: bot=0x{st['stack_bottom']:x} "
            f"isr_sp=0x{p2['isr_sp']:x} low_sp=0x{p2['low_sp']:x} top=0x{st['stack_top']:x}"
        )
        verify_trace_preemption_sequence(rep["trace"])

        p3 = rep["phase3"]
        assert p3["vp_race_injected"] == 64, f"Phase 3 injected={p3['vp_race_injected']}"
        assert p3["isr_posts"] == 64 and p3["task_handled"] == 64, f"Phase 3 wakeup loss: {p3}"
        assert p3["wfi_entries"] > 0, f"Phase 3 WFI not entered: {p3}"
        assert p3["mti_handled"] > 0, f"Phase 3 MTI not handled: {p3}"

        p4 = rep["phase4"]
        assert p4["fsm_yields"] == 1 and p4["fsm_resumes"] == 1, f"Phase 4 FSM fail: {p4}"
        assert p4["other_runs_while_waiting"] > 0, f"Phase 4 blocking spin detected: {p4}"

        tel = rep["telemetry"]
        assert tel["irq_nest_max_fw"] == 1 and tel["vp_irq_nest_max"] == 1, f"Non-nested ISR violated: {tel}"
        assert tel["irq_preempt_posts_fw"] >= 1, f"No ISR preemption post recorded: {tel}"

        # Static -fstack-usage vs runtime watermark cross-check
        max_task_su = max((su.get(k, 0) for k in ("task_high", "task_med", "task_low", "task_fsm")), default=0)
        isr_su = 48 + su.get("n22_irq_handler", 0)  # 48 B _n22_trap_entry frame + C handler
        static_est = su.get("main", 0) + max_task_su + isr_su + 64
        assert st["stack_used_bytes"] >= 64 and st["stack_free_bytes"] >= 2048, f"Stack watermark fail: {st}"
        assert st["stack_used_bytes"] <= static_est + 128, (
            f"Runtime stack ({st['stack_used_bytes']}B) unexpectedly exceeded static bound ({static_est}B): su={su}"
        )

        print(
            f"[19A PASS -{opt}] P1-P5=0x{rep['pass_mask']:x} | "
            f"stack(downward): low_sp=0x{p2['low_sp']:x} isr_sp=0x{p2['isr_sp']:x} "
            f"used={st['stack_used_bytes']}B free={st['stack_free_bytes']}B (static_su={su}) | "
            f"irq_nest(fw/vp)={tel['irq_nest_max_fw']}/{tel['vp_irq_nest_max']} "
            f"irq_max={tel['irq_max_cycles_fw']}cyc({tel['vp_irq_max_ns']:.0f}ns) "
            f"worst_slice={tel['worst_slice_cycles_fw']}cyc | "
            f"race={p3['task_handled']}/{p3['vp_race_injected']} wfi={p3['wfi_entries']} | "
            f"fsm_other_runs={p4['other_runs_while_waiting']} | "
            f"G7 ILM={g7['ilm_bytes']}B"
        )
        return {"report": rep, "stack_usage": su, "gate_g7": g7}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--opt", choices=["O2", "Os", "both"], default="both")
    args = parser.parse_args()

    vp_bin = build(with_vpp=True)
    opts = ["O2", "Os"] if args.opt == "both" else [args.opt]
    for opt in opts:
        run_opt(vp_bin, opt)
    return 0


if __name__ == "__main__":
    sys.exit(main())
