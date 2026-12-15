"""Run the independent review against an explicit checkout; outputs stay in build/."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--repo-root", type=Path, default=HERE.parents[2])
parser.add_argument("--out-dir", type=Path)
parser.add_argument("--steps", nargs="+", choices=["compile", "edges", "instructions", "perf", "hol", "assert"],
                    default=["compile", "edges", "instructions", "perf", "hol", "assert"])
parser.add_argument("--skip-build", action="store_true")
parser.add_argument("--recorded", action="store_true", help="Check archived daa4c6a evidence, without a toolchain; expected exit 1")
parser.add_argument("--diagnostic-nonstrict", action="store_true", help="Also run the historical non-strict compiler comparison")
args = parser.parse_args()
root = args.repo_root.resolve()
vp = root / "u380_vp"
out = (args.out_dir or vp / "build/review-v097-handoff").resolve()
env = dict(os.environ)
env["PYTHONPATH"] = os.pathsep.join([str(vp / "scripts"), str(vp / "tools"), env.get("PYTHONPATH", "")])
env["PYTHONUTF8"] = "1"
if args.recorded:
    env["N22_REVIEW_OUT"] = str(HERE.parent / "evidence")
    env["N22_REVIEW_RECORDED"] = "1"
    sys.exit(subprocess.run([sys.executable, str(HERE / "assert_review.py")], env=env).returncode)
if not (vp / "scripts/n22_sched_verify.py").is_file():
    parser.error("Target checkout has no V0.9.7 scheduler. Select the scheduler branch and pass --repo-root.")
if HERE.parent == out or HERE.parent in out.parents:
    parser.error("Use a build/ output directory, not the tracked review bundle.")
out.mkdir(parents=True, exist_ok=True)
env["N22_REVIEW_OUT"] = str(out)
env["N22_REVIEW_NONSTRICT"] = "1" if args.diagnostic_nonstrict else "0"
head = subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=root, text=True).strip()
status = subprocess.check_output(["git", "status", "--porcelain", "--untracked-files=no"], cwd=root, text=True)
(out / "target.json").write_text(json.dumps({"head": head, "tracked_changes": status, "steps": args.steps}, indent=2), encoding="utf-8")
print(f"Review target {head}; output {out}", flush=True)
if not args.skip_build:
    subprocess.run([sys.executable, "-c", "from build_vp import build; print(build(with_vpp=True))"], cwd=vp, env=env, check=True)
scripts = {"compile": "compile_review.py", "edges": "edges.py", "instructions": "instruction_audit.py",
           "perf": "perf.py", "hol": "hol.py", "assert": "assert_review.py"}
for step in args.steps:
    print(f"Running {step}", flush=True)
    result = subprocess.run([sys.executable, str(HERE / scripts[step])], cwd=vp, env=env)
    if result.returncode:
        sys.exit(result.returncode)
