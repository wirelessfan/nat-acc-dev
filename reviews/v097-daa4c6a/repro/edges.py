"""Independent original-source verification for daa4c6a. No diagnostic include overrides."""
import sys,json,subprocess,copy
from pathlib import Path
import os
R=Path.cwd();sys.path[:0]=[str(R/"scripts"),str(R/"tools")]
import n22_sdio_replay as sr
O=Path(os.environ.get("N22_REVIEW_OUT", Path(__file__).resolve().parent));VP=R/("build/vp-n22/u380_vp.exe" if os.name == "nt" else "build/vp-n22/u380_vp")
rows=[]
for opt in ("O2","Os"):
 p=subprocess.run([str(VP),"--elf",str(O/f"sched_{opt}.elf"),"--profile","natacc_target","--sched-verify-out",str(O/f"sched_{opt}.json"),"--trace-out",str(O/f"sched_{opt}_trace.json"),"--sim-us","5000"],capture_output=True,text=True)
 rep=json.loads((O/f"sched_{opt}.json").read_text())
 assert p.returncode==0 and rep["all_pass"],rep
 for bg in (0,2000):
  sc=sr.generate_traffic_scenario("T2",[1,2,1,2],50,n_flows=32,duration_ms=4)
  r=sr.run_vp_sdio(VP,O/f"sdio_{opt}.elf",sc,O,f"phase_{opt}_{bg}",irq_mode="irq",tick_us=1000,bg_cycles=bg,sim_us=100000)
  pc=r["phase_cycles_per_frame"]
  delta=(sum(v for k,v in pc.items() if k!="total")-pc["total"])*r["total_frames"]/200
  row=dict(name=f"phase_{opt}_{bg}",phase_err_us=delta,headroom=r["cpu_headroom_pct"],fw=r["fw_counters"])
  rows.append(row);print(json.dumps(row),flush=True)
 for at in (900,1005,1050):
  sc=sr.generate_traffic_scenario("T2",[2],50,n_flows=1,duration_ms=1)
  frames=[f for b in sc["dl_batches"] for f in b["l3_hex"]][:2]
  sc.update(ul_aggregates=[],dl_batches=[dict(batch_id=0,arrival_us=at,first_frame_id=1000,now_tick=1,l3_hex=frames)],sdio_init_credits=3,sdio_reserved_credits=2,sdio_cfm_us=1000)
  name=f"wait_{opt}_{at}"
  r=sr.run_vp_sdio(VP,O/f"sdio_{opt}.elf",sc,O,name,irq_mode="irq",tick_us=1000,sim_us=100000)
  row=dict(name=name,busy_us=r["cpu_busy_us"],headroom=r["cpu_headroom_pct"],credit_wait=r["fw_sdio_credit_wait_us"],fw=r["fw_counters"])
  rows.append(row);print(json.dumps(row),flush=True)
(O/"edges_summary.json").write_text(json.dumps(rows,indent=2))
