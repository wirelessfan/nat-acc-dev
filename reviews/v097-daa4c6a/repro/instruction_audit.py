"""Trace the real firmware's stop point and WFI gaps without modifying source."""
import sys,json,re,bisect,subprocess
from pathlib import Path
import os
R=Path.cwd();O=Path(os.environ.get("N22_REVIEW_OUT", Path(__file__).resolve().parent))
VP=R/("build/vp-n22/u380_vp.exe" if os.name == "nt" else "build/vp-n22/u380_vp")
rows=[]
for tag,opt,bg in (("phase_Os_2000","Os",2000),("wait_O2_1005","O2",0)):
 outfile=O/(tag+"_insns.json")
 p=subprocess.run([str(VP),"--elf",str(O/f"sdio_{opt}.elf"),"--profile","natacc_target","--n22-mhz","200","--sim-us","100000","--irq-mode","irq","--sdio-replay",str(O/(tag+"_scenario.json")),"--sdio-out",str(O/(tag+"_traced_result.json")),"--trace-out",str(outfile),"--trace-insns","--tick-us","1000","--bg-cycles",str(bg)],capture_output=True,text=True)
 assert p.returncode==0,p.stderr+p.stdout
 e=json.loads(outfile.read_text())["traceEvents"]
 ins=[x for x in e if x["name"]=="N22_Fetch"]
 labels=sorted((int(m[1],16),m[2]) for m in re.finditer(r"^([0-9a-f]+) <([^>]+)>:",(O/f"sdio_{opt}.dis").read_text(),re.M))
 addrs=[a for a,_ in labels]
 def label(pc):
  n=bisect.bisect_right(addrs,pc)-1
  return labels[n][1]+"+"+hex(pc-labels[n][0])
 trap=next(a for a,n in labels if n=="_n22_trap_entry")
 depth=0;pending_mret=False;longwfi=[];count=0
 for a,b in zip(ins,ins[1:]):
  pc=a["args"]["pc"];op=a["args"]["opcode"]
  if pending_mret:depth=max(0,depth-1)
  pending_mret=False
  if pc==trap:depth+=1;count+=1
  if op==0x30200073:pending_mret=True
  if op==0x10500073 and b["ts"]-a["ts"]>100:
   longwfi.append(dict(at_us=a["ts"],gap_us=b["ts"]-a["ts"],trap_depth=depth,pc=hex(pc),function=label(pc)))
 rep=json.loads((O/(tag+"_traced_result.json")).read_text())
 row=dict(name=tag,returncode=p.returncode,last_ts=ins[-1]["ts"],last_pc=hex(ins[-1]["args"]["pc"]),last_function=label(ins[-1]["args"]["pc"]),open_trap_depth=depth,trap_count=count,long_wfi=longwfi,busy_us=rep["cpu_busy_us"],phase=rep["phase_cycles_per_frame"],fw=rep["fw_counters"])
 rows.append(row);print(json.dumps(row),flush=True)
(O/"instruction_summary.json").write_text(json.dumps(rows,indent=2))
