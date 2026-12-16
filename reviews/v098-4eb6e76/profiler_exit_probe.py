"""Check real profiler main() rejects G7 and full-JSON calibration failures."""
import argparse
import json
from pathlib import Path
import sys

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root',type=Path,required=True)
p.add_argument('--out-dir',type=Path,required=True)
a=p.parse_args()
sys.path.insert(0,str(a.repo_root.resolve()/'u380_vp/scripts'))
import v098_dw_cost_profile as ev

out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True)
ev.build_vp_bin=lambda **kwargs:Path('unused-vp')
ev.get_compiler_info=lambda:dict(version='mock-for-negative-contract-test')
ev.build_sdio_fw=lambda *args,**kwargs:Path('unused-elf')
ev.load_elf_symbols=lambda p:[]
ev.sha256_file=lambda p:'mock'
rows=[]
for name,g7_ok,perturbed,expected in [('control',True,False,0),('bad_g7',False,False,1),('json_perturbed',True,True,1)]:
 ev.audit_elf_gate_g7=lambda p,ok=g7_ok:dict(gate_g7_ok=ok)
 def run(*args,**kwargs):
  result=dict(cpu_busy_us=10,phase_cycles_per_frame=dict(dma=20),egress_total_mbps=30,marker=0)
  if perturbed and args[4] is not None:result['marker']=1
  return result
 ev.run_vp_profile=run
 # Calibration always runs; no full scenario rows are necessary to test exit.
 sys.argv=['profiler','--cases','','--opts','O2','--out-dir',str(out/name)]
 rc=ev.main()
 rows.append(dict(case=name,exit=rc,expected=expected,ok=rc==expected))
(out/'summary.json').write_text(json.dumps(rows,indent=2)+'\n',encoding='utf-8')
assert all(r['ok'] for r in rows),rows
print('Profiler failure-exit contract: 3/3 PASS')
