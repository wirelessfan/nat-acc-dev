"""Reproduce Suite 16 T4 acceptance; optional compiler-flag diagnostic."""
import sys,json,subprocess
from pathlib import Path
import os
R=Path.cwd();sys.path[:0]=[str(R/"scripts"),str(R/"tools")]
import n22_sdio_replay as s
from build_vp import n22_toolchain
O=Path(os.environ.get("N22_REVIEW_OUT", Path(__file__).resolve().parent))
cc,flags=n22_toolchain()
rows=[]
for align in (("strict", "non_strict_diagnostic") if os.environ.get("N22_REVIEW_NONSTRICT") == "1" else ("strict",)):
 if align=="strict":
  elf=s.build_sdio_fw(O,"O2")
 else:
  elf=O/"n22_sdio_fw_O2_non_strict.elf"
  ff=[f for f in flags if f!="-mstrict-align"]+["-mno-strict-align"]
  subprocess.run([str(cc),*ff,"-O2","-ffreestanding","-nostdlib","-msmall-data-limit=0","-mno-relax","-mno-save-restore","-Wall","-Wextra","-Werror","-Wstrict-aliasing=2",f"-I{R/'include'}","-T",str(R/"firmware/n22_ul_fw.ld"),str(R/"firmware/n22_ul_start.S"),str(R/"firmware/n22_sdio_fw.c"),"-o",str(elf)],check=True)
 sc=s.generate_traffic_scenario("T4",[2]*4,125,n_flows=16,duration_ms=6,sdio_chip_profile=1)
 sc["dma2_mode"]=1
 rep=s.run_vp_sdio(R/("build/vp-n22/u380_vp.exe" if os.name == "nt" else "build/vp-n22/u380_vp"),elf,sc,O,"perf_"+align,irq_mode="irq",sim_us=40000,allow_fail=True)
 row=dict(mode=align,mbps=rep["egress_total_mbps"],headroom=rep["cpu_headroom_pct"],dl_p99=rep["dl_e2e_p99_us"],lifecycle_ok=rep["lifecycle_ok"],phase=rep["phase_cycles_per_frame"],abi_ok=rep["abi_ok"],fw=rep["fw_counters"])
 rows.append(row);print(json.dumps(row),flush=True)
(O/"perf_summary.json").write_text(json.dumps(rows,indent=2))
