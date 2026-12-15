"""Run unchanged product Q1 cases and independently check formal telemetry."""
import argparse,json,os,sys
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--repo-root',type=Path,required=True);p.add_argument('--artifacts',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True);a=p.parse_args()
root=a.repo_root.resolve()/'u380_vp';sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import n22_sdio_replay as replay
import n22_sdio_cmdq_verify as cmdq
import n22_sdio_dw_verify as dw
out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True)
vp=root/('build/vp-n22/u380_vp.exe' if os.name=='nt' else 'build/vp-n22/u380_vp')
rows=[]
def check(res,profile,opt,delay):
 traces=res['cmdq_traces'];assert len(traces)==3
 # Each of the three cold COPY requests has a unique cookie, exactly one response.
 assert len({t['cookie'] for t in traces})==3 and all(t['status']==0 for t in traces)
 for t in traces:
  keys=('t_publish_us','t_accept_us','t_engine_start_us','t_engine_done_us','t_rsp_ready_us')
  vals=[t[k] for k in keys];assert vals==sorted(vals),(profile,opt,vals)
 last=max(traces,key=lambda t:t['t_engine_start_us']);assert last['t_engine_start_us']>200
 comp={c['frame_id']:c for c in res['frame_completions']}
 tx={fid:t for t in res['tx_completions'] for fid in t['frame_ids']}
 rsp=last['t_rsp_ready_us']
 for fid in (102,103,104):
  assert comp[fid]['tx_req_id']==tx[fid]['req_id']
  assert tx[fid]['t_submit_us']<=tx[fid]['t_bus_start_us']<tx[fid]['t_egress_done_us']
 for fid in (103,104):
  assert comp[fid]['t_comp_us']<rsp and tx[fid]['t_submit_us']<rsp and tx[fid]['t_bus_start_us']<rsp
 assert tx[103]['t_egress_done_us']<rsp<comp[102]['t_comp_us']<tx[102]['t_egress_done_us']
 margin=rsp-tx[104]['t_egress_done_us']
 if delay==80:assert margin>0
 assert res['sim_done'] and res['lifecycle_ok'] and res['fw_counters']['fw_timer_irq_count']==0
 row=dict(profile=profile,opt=opt,copy_delay_us=delay,cookie_a=last['cookie'],t_engine_done_a=last['t_engine_done_us'],t_rsp_ready_a=rsp,t_usb_b=tx[103]['t_egress_done_us'],t_sdio_c=tx[104]['t_egress_done_us'],t_sdio_a=tx[102]['t_egress_done_us'],sdio_margin_us=margin,full_wire_overlap=margin>0,ok=True)
 rows.append(row);print(json.dumps(row),flush=True)
for opt in ('O2','Os'):
 elf=a.artifacts.resolve()/f'sdio_{opt}.elf'
 cmdq.test_q1_mixed_bypass_and_tick0_wfi(vp,elf,out,opt)
 dw.test_dw_t1_q1_bypass_wfi(vp,elf,out,opt)
 for profile,tag in [('natacc_cmdq','cmdq_t1_q1_bypass'),('natacc_cmdq_dw','dw_t1_q1')]:
  res=json.loads((out/f'{tag}_{opt}_result.json').read_text());check(res,profile,opt,40)
  cmdq.test_q1_full_wire_overlap_80us(vp,elf,out,opt,profile=profile)
  res=json.loads((out/f'q1_80us_{profile}_{opt}_result.json').read_text());check(res,profile,opt,80)
(out/'summary.json').write_text(json.dumps(rows,indent=2),encoding='utf-8')
