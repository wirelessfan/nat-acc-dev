"""Saved-result acceptance checks for daa4c6a. Exit nonzero on unresolved review gates."""
import json,sys
from pathlib import Path
import os
O=Path(os.environ.get("N22_REVIEW_OUT", Path(__file__).resolve().parent))
fails=[]
def chk(ok,msg):
 print(("PASS " if ok else "FAIL ")+msg)
 if not ok:fails.append(msg)
for opt in ("O2","Os"):
 r=json.loads((O/f"sched_{opt}.json").read_text())
 chk(r["all_pass"],f"original-source scheduler {opt} boot and dedicated phases")
 for bg in (0,2000):
  r=json.loads((O/f"phase_{opt}_{bg}_result.json").read_text())
  ph=r["phase_cycles_per_frame"];d=sum(v for k,v in ph.items() if k!="total")-ph["total"]
  chk(abs(d)<.05,f"mixed USB/SDIO phase conservation {opt} bg={bg}: {d:.6f} cycles/frame")
 s=json.loads((O/f"sdio_{opt}_su.json").read_text())
 actual=max(v for k,v in s.items() if k=="n22_sched_activate_locked" or k.startswith("n22_sched_activate_locked."))
 # Verify the implementation's clone-aware accessor, not the historical exact lookup.
 if os.environ.get("N22_REVIEW_RECORDED") == "1":
  used=s.get("n22_sched_activate_locked",0)
 else:
  import n22_sched_verify as sv
  used=sv.su_max(s,"n22_sched_activate_locked") if hasattr(sv,"su_max") else s.get("n22_sched_activate_locked",0)
 chk(used>=actual,f"19B activator frame lookup {opt}: used={used}, emitted={actual}")
r=json.loads((O/"perf_strict_result.json").read_text())
chk(r["egress_total_mbps"]>=250,f"Suite 16 T4 standard compiler flags: {r['egress_total_mbps']:.6f} Mbps >=250")
a=json.loads((O/"instruction_summary.json").read_text())
t=next(x for x in a if x["name"]=="wait_O2_1005")
w=sum(x["gap_us"] for x in t["long_wfi"] if x["trap_depth"]>0)
r=json.loads((O/"wait_O2_1005_traced_result.json").read_text())
chk(r["cpu_busy_us"]+w<=r["cpu_span_us"]+.05,f"exclusive CPU busy + in-window trapped WFI <= CPU span: {r['cpu_busy_us']:.3f}+{w:.3f}<={r['cpu_span_us']:.3f} us")
print(f"Unresolved saved-result checks: {len(fails)}")
sys.exit(bool(fails))
