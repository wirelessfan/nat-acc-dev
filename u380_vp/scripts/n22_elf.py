"""Boot a bare-metal N22 ELF with VP++ or run the V0.8.1 boot regression."""
import sys
from pathlib import Path as _Path
_U380_ROOT = _Path(__file__).resolve().parent.parent
for _sub in ("tools", "scripts"):
    if str(_U380_ROOT / _sub) not in sys.path:
        sys.path.insert(0, str(_U380_ROOT / _sub))
import argparse
import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile

from build_vp import BUILD, ROOT, build, n22_toolchain
from vp_plus import REVISION


def firmware(folder, profile):
    compiler, flags = n22_toolchain()
    source = ROOT / "firmware"
    image = folder / "n22_boot.elf"
    layout = ["-Wl,--defsym=natacc=1"] if profile == "natacc_target" else []
    subprocess.run([compiler, *flags, "-Os", "-ffreestanding", "-msmall-data-limit=0",
                    "-mno-relax", "-mno-save-restore", *layout, "-T", source / "n22_boot.ld",
                    source / "n22_boot.S", source / "n22_boot.c", "-o", image], check=True)
    objdump = compiler.with_name(compiler.name.replace("gcc", "objdump"))
    with (folder / "n22_boot.dis").open("wb") as out:
        subprocess.run([objdump, "-d", image], stdout=out, check=True)
    return image


def verify_boot(report, events):
    fetches = [event["args"] for event in events if event.get("cat") == "fetch"]
    base = 0 if report["profile"] == "natacc_target" else 0x00200000
    if report["entry"] != base + 2 or not fetches or fetches[0]["pc"] != report["entry"]:
        raise ValueError("Wrong halfword-aligned start PC")
    if (len(fetches) != report["fetched"] or report["compressed"] == 0 or
            report["minstret"] != report["fetched"] - 4):
        raise ValueError("Instruction accounting mismatch")
    words = report["sram"]
    if words[:8] != [0x4e323243, 2, 0x40001015, 0x801, 4, 0, 0xdecafbad, 0x50415353]:
        raise ValueError("Boot signature, ISA or memory check failed")
    for index, opcode in enumerate((0x00100813, 0x00180513, 0x01042c23, 0x4805)):
        cause, pc = words[8 + 2 * index:10 + 2 * index]
        if cause != 2 or [f["pc"] for f in fetches if f["opcode"] == opcode] != [pc]:
            raise ValueError(f"Unexpected mcause or mepc for opcode {opcode:#x}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--elf", type=Path, help="existing RV32E ELF (default: build the boot test)")
    parser.add_argument("--profile", choices=["u380_silicon", "natacc_target"], default="u380_silicon")
    parser.add_argument("--n22-mhz", type=float, default=200)
    parser.add_argument("--sim-us", type=float, default=100)
    parser.add_argument("--trace-insns", action="store_true", help="trace each fetched instruction")
    parser.add_argument("--until-uart", help="stop when board UART2 transmits this string")
    parser.add_argument("--vp", type=Path, help="use an existing VP++ enabled binary")
    parser.add_argument("--out", type=Path, help="new or empty directory")
    args = parser.parse_args()
    if args.until_uart is not None and (not args.until_uart or not args.elf or args.profile != "u380_silicon"):
        parser.error("--until-uart requires a nonempty marker, --elf and the u380_silicon profile")
    if not (0 < args.n22_mhz <= 1e6 and math.isfinite(args.sim_us) and args.sim_us > 0):
        parser.error("invalid clock or simulation time")
    BUILD.mkdir(exist_ok=True)
    folder = args.out.resolve() if args.out else Path(tempfile.mkdtemp(prefix="n22-", dir=BUILD))
    folder.mkdir(parents=True, exist_ok=True)
    if any(folder.iterdir()):
        parser.error(f"choose a new or empty directory: {folder}")
    print(f"Run directory: {folder}", flush=True)
    image = args.elf.resolve(strict=True) if args.elf else firmware(folder, args.profile)
    vp = args.vp.resolve() if args.vp else build(with_vpp=True)
    command = [vp, "--elf", image, "--profile", args.profile, "--n22-mhz", str(args.n22_mhz),
               "--sim-us", str(args.sim_us)]
    if args.trace_insns or not args.elf:
        command.append("--trace-insns")
    if args.until_uart:
        command.extend(["--until-uart", args.until_uart])
    result = subprocess.run(command, cwd=folder)
    trace = folder / "u380_trace.json"
    if not trace.exists():
        raise RuntimeError(f"VP++ did not produce a trace (exit {result.returncode})")
    events = json.loads(trace.read_text())["traceEvents"]
    summary = next((e for e in events if e.get("cat") == "iss"), None)
    if not summary:
        raise RuntimeError("Missing VP++ execution summary in trace")
    report = {"elf": image.name, "profile": args.profile, "vp_revision": REVISION,
              "elapsed_us": summary["dur"], **summary["args"]}
    (folder / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    passed = report["exit"] == 0
    if args.until_uart:
        passed = report["uart_matched"] and args.until_uart in report["uart"]
    if result.returncode or not report["finished"] or not passed:
        raise RuntimeError("ELF timed out or returned failure, see report.json")
    if not args.elf:
        verify_boot(report, events)
        print("PASS N22 boot, data/BSS, 4 illegal-register traps, MRET and shared SRAM signature")
    elif args.until_uart:
        print(f"PASS N22 UART2 matched {args.until_uart!r}")
    else:
        print("PASS N22 ELF exited with status 0")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as exc:
        sys.exit(f"FAIL: {exc}")
