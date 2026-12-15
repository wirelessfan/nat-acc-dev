"""Independent review for daa4c6a. Run from the reviewed checkout's u380_vp."""
import sys,json,subprocess
from pathlib import Path
import os
R=Path.cwd();sys.path[:0]=[str(R/"tools"),str(R/"scripts")]
import n22_sched_verify as sv
from build_vp import n22_toolchain
O=Path(os.environ.get("N22_REVIEW_OUT", Path(__file__).resolve().parent))
cc,flags=n22_toolchain()
rows=[]
for opt in ("O2","Os"):
 for src,tag in (("n22_sdio_fw.c","sdio"),("n22_sched_test_fw.c","sched")):
  elf,su=sv.compile_fw_with_su(O,src,tag,opt)
  (O/f"{tag}_{opt}_su.json").write_text(json.dumps(su,indent=2))
  dis=subprocess.check_output([str(cc).replace("gcc","objdump"),"-d",str(elf)],text=True)
  (O/f"{tag}_{opt}.dis").write_text(dis)
  rows.append({"opt":opt,"src":src,"elf":str(elf),"act_functions":{k:v for k,v in su.items() if "activate" in k},"stack_top_functions":sorted(su.items(),key=lambda kv:kv[1],reverse=True)[:12]})
(O/"compile_summary.json").write_text(json.dumps(rows,indent=2))
print(json.dumps(rows,indent=2))
