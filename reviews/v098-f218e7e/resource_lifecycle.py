"""Repeat resource-sweep lifecycle failures on the same frozen VP and old/new ELF."""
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
rows=[]
for cid in ('res_inflight_1','res_inflight_16'):
    spec=next(s for s in ev.build_case_registry() if s.case_id==cid)
    sc=spec.builder();sp=out/f'{cid}.json';sp.write_text(json.dumps(sc,sort_keys=True),encoding='utf-8')
    oracle=ev.build_scenario_oracle(sc)
    for repeat,sim in enumerate((spec.sim_us,spec.sim_us,2*spec.sim_us)):
        for version,art in (('base',a.base_artifacts),('new',a.new_artifacts)):
            result=out/f'{cid}_{version}_{repeat}.json'
            cmd,rc,_,stdout,stderr,res=ev.run_single_vp(a.vp_bin.resolve(),art.resolve()/'sdio_Os.elf',sp,result,
                profile='natacc_cmdq_dw',irq_mode=spec.irq_mode,tick_us=spec.tick_us,sim_us=sim,
                cmdq_copy_delay_us=spec.cmdq_copy_delay_us,cmdq_max_inflight=spec.cmdq_max_inflight)
            (out/f'{cid}_{version}_{repeat}.log').write_text(stdout+'\n'+stderr,encoding='utf-8')
            gates=ev.evaluate_run_gates(spec,'natacc_cmdq_dw','Os',rc,res,sc,oracle=oracle)
            rows.append(dict(case=cid,version=version,repeat=repeat,sim_us=sim,rc=rc,
                sim_done=res['sim_done'],lifecycle_ok=res['lifecycle_ok'],owner_err=res['owner_err'],
                ref_underflows=res['fw_counters']['fw_ref_underflows'],owner_releases=res['fw_counters']['fw_owner_releases'],
                dl_fwd=res['dl_fwd_frames'],failed_gates=[g for g in gates if not g['passed']],
                passed=all(g['passed'] for g in gates)))
            print(cid,version,repeat,rows[-1]['passed'],rows[-1]['owner_err'],rows[-1]['ref_underflows'],flush=True)
(out/'summary.json').write_text(json.dumps(dict(vp_sha256=hashlib.sha256(a.vp_bin.read_bytes()).hexdigest(),rows=rows),indent=2)+'\n',encoding='utf-8')
raise SystemExit(any(not r['passed'] for r in rows if r['version']=='new'))
