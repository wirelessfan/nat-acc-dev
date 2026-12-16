"""Same-VP old/new repeat of the unchanged Stage3 T4 ASYNC hard gate."""
import argparse
import hashlib
import json
from pathlib import Path
import sys

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root',type=Path,required=True)
p.add_argument('--vp-bin',type=Path,required=True)
p.add_argument('--base-artifacts',type=Path,required=True)
p.add_argument('--new-artifacts',type=Path,required=True)
p.add_argument('--out-dir',type=Path,required=True)
a=p.parse_args()
sys.path.insert(0,str(a.repo_root.resolve()/'u380_vp/scripts'))
import v098_stage3_eval as ev
out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True)
spec=next(s for s in ev.build_case_registry() if s.case_id=='t4_297b_125us')
sc=spec.builder();sp=out/'scenario.json';sp.write_text(json.dumps(sc,sort_keys=True),encoding='utf-8')
oracle=ev.build_scenario_oracle(sc);rows=[]
for opt in ('O2','Os'):
    for repeat in range(3):
        for version,art in (('base',a.base_artifacts),('new',a.new_artifacts)):
            result=out/f'{version}_{opt}_{repeat}.json'
            cmd,rc,_,stdout,stderr,res=ev.run_single_vp(a.vp_bin.resolve(),art.resolve()/f'sdio_{opt}.elf',sp,result,
                profile='natacc_cmdq_dw',irq_mode=spec.irq_mode,tick_us=spec.tick_us,sim_us=spec.sim_us,
                cmdq_copy_delay_us=spec.cmdq_copy_delay_us,cmdq_max_inflight=spec.cmdq_max_inflight)
            gates=ev.evaluate_run_gates(spec,'natacc_cmdq_dw',opt,rc,res,sc,oracle=oracle)
            rows.append(dict(version=version,opt=opt,repeat=repeat,rc=rc,
                mbps=res['egress_total_mbps'],failed_gates=[g for g in gates if not g['passed']],
                passed=all(g['passed'] for g in gates)))
            print(version,opt,repeat,rows[-1]['mbps'],rows[-1]['passed'],flush=True)
(out/'summary.json').write_text(json.dumps(dict(vp_sha256=hashlib.sha256(a.vp_bin.read_bytes()).hexdigest(),
    scenario_sha256=hashlib.sha256(sp.read_bytes()).hexdigest(),rows=rows),indent=2)+'\n',encoding='utf-8')
raise SystemExit(any(not r['passed'] for r in rows if r['version']=='new'))
