"""Independent staged identity/static-rule matrix. Run from tested u380_vp."""
import argparse,copy,ipaddress,json,os,sys
from collections import Counter
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--artifacts',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True)
a=p.parse_args();root=Path.cwd();sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import n22_sdio_replay as r
from sdio_models import decode_sdio_tx_adma_aggregate
from rndis_models import decode_rndis_rx_aggregate
out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True)
vp=root/('build/vp-n22/u380_vp.exe' if os.name=='nt' else 'build/vp-n22/u380_vp')
rows=[]
cases=('remote_replace','lan_replace','port_gen','full_cache','static_remove','static_remap','static_unchanged','sibling')
for opt in ('O2','Os'):
 for mode in (0,1,2):
  for case in cases:
   sc=r.generate_traffic_scenario('T2',[2,2,1] if case=='sibling' else [2,1],50,n_flows=3 if case=='sibling' else 2,duration_ms=1)
   sc.update(ul_aggregates=[],dl_batches=[],sdio_init_credits=4 if case=='sibling' else 3,sdio_reserved_credits=2,sdio_cfm_us=1000,dma2_mode=mode)
   rule=dict(wan_port=9000,lan_port=8000,proto=1,client_idx=0,flags=1,client_gen=1)
   expected={};reject={};allids=[]
   def packet(fi,fid,static=False):
    fl=sc['flows'][fi];wan=9000 if static else r.encode_wan_port(fl['idx'],0)
    pkt=r.tcp_packet(str(ipaddress.IPv4Address(fl['remote_ip'])),fl['remote_port'],r.WAN_IP_STR,wan,bytes([fid%256])*257)
    expected[fid]=r.expected_dnat(pkt,str(ipaddress.IPv4Address(fl['lan_ip'])),8000 if static else fl['lan_port'])
    allids.append(fid);return pkt.hex()
   if case=='sibling':
    sc['flows'][1]['idx']=sc['flows'][0]['idx']+64
    sc['dl_batches']=[dict(batch_id=0,arrival_us=10,first_frame_id=100,now_tick=1,l3_hex=[packet(0,100),packet(1,101)]),dict(batch_id=1,arrival_us=100,first_frame_id=110,now_tick=1,l3_hex=[packet(0,110),packet(1,111),packet(0,112),packet(2,113)])]
    event=dict(time_us=200,type='flow_evict',idx=sc['flows'][0]['idx']);reject={110:15,112:15}
   else:
    static=case.startswith('static_')
    if static:sc['static_rules']=[rule]
    sc['dl_batches']=[dict(batch_id=0,arrival_us=10,first_frame_id=100,now_tick=1,l3_hex=[packet(fi,100+i,static and fi==0) for i,fi in enumerate((0,0,0,0,1))])]
    if static:
     rules=[] if case=='static_remove' else [dict(rule,lan_port=8001)] if case=='static_remap' else [rule,dict(rule,wan_port=9001)]
     event=dict(time_us=200,type='static_update',static_rules=rules)
     if case!='static_unchanged':reject={fid:15 for fid in (101,102,103)}
    elif case=='full_cache':event=dict(time_us=200,type='full_cache_inv')
    else:
     fl=copy.deepcopy(sc['flows'][0]);fl.update({'remote_ip':fl['remote_ip']+10} if case=='remote_replace' else {'lan_port':fl['lan_port']+10} if case=='lan_replace' else {'port_gen':1})
     event=dict(time_us=200,type='flow_add',flow=fl);reject={fid:12 if case=='port_gen' else 15 for fid in (101,102,103)}
   sc['ctrl_events']=[event];tag=f'{case}_{opt}_{mode}'
   got=r.run_vp_sdio(vp,a.artifacts.resolve()/f'sdio_{opt}.elf',sc,out,tag,irq_mode='irq',tick_us=1000,sim_us=20000,allow_fail=True, profile="natacc_cmdq_dw")
   actions={x['frame_id']:x['action_code'] for x in got['frame_completions']};seen=[];decok=True
   for tx in got['tx_completions']:
    wire=bytes.fromhex(tx['wire_hex']);dec=decode_sdio_tx_adma_aggregate(wire) if tx['egress_port']==2 else decode_rndis_rx_aggregate(wire)
    decok &= dec.error_offset is None;seen.extend(x.l3_bytes for x in dec.frames)
   wanted=Counter(v for fid,v in expected.items() if fid not in reject)
   good=(got['sim_done'] and got['lifecycle_ok'] and got['dl_count_ok'] and len(actions)==len(allids) and got['fw_counters']['ctrl_events_applied']==1 and got['fw_counters']['fw_ctrl_inv_processed']==1 and all(actions.get(fid)==act for fid,act in reject.items()) and got['dl_fwd_frames']==len(allids)-len(reject) and Counter(seen)==wanted and decok)
   if case=='sibling':good &= actions.get(111)==7
   row=dict(case=case,opt=opt,mode=mode,actions=actions,expected_reject=reject,bytes_ok=Counter(seen)==wanted,dl_fwd=got['dl_fwd_frames'],sim_done=got['sim_done'],lifecycle_ok=got['lifecycle_ok'],ok=bool(good))
   rows.append(row)
   print(json.dumps(row),flush=True)
(out/'summary.json').write_text(json.dumps(rows,indent=2),encoding='utf-8')
failed=sum(not x['ok'] for x in rows);print(f'Failed {failed}/{len(rows)} staged identity/static cases');sys.exit(bool(failed))
