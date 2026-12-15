import argparse,sys,json,ipaddress,os
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('--artifacts',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True);a=p.parse_args();root=Path.cwd();sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import n22_sdio_replay as r
from sdio_models import decode_sdio_tx_adma_aggregate
out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True);rows=[]
for profile in ('natacc_cmdq','natacc_cmdq_dw'):
 for opt in ('O2','Os'):
  for mode in (0,1,2):
   for at in range(126,181,2):
    sc=r.generate_traffic_scenario('T2',[2,1],50,n_flows=2,duration_ms=1);sc.update(ul_aggregates=[],dl_batches=[],static_rules=[],sdio_init_credits=3,sdio_reserved_credits=2,sdio_cfm_us=1000,dma2_mode=mode)
    pkts=[]
    for i,fi in enumerate((0,0,0,0,0,0,1)):
     fl=sc['flows'][fi];pkts.append(r.tcp_packet(str(ipaddress.IPv4Address(fl['remote_ip'])),fl['remote_port'],r.WAN_IP_STR,r.encode_wan_port(fl['idx'],0),bytes([40+i])*257).hex())
    sc['dl_batches']=[dict(batch_id=0,arrival_us=10,first_frame_id=100,now_tick=1,l3_hex=pkts)];sc['ctrl_events']=[dict(time_us=at,type='full_cache_inv')]
    res=r.run_vp_sdio(root/('build/vp-n22/u380_vp.exe' if os.name=='nt' else 'build/vp-n22/u380_vp'),a.artifacts.resolve()/f'sdio_{opt}.elf',sc,out,f'order_{profile}_{opt}_{mode}_{at}',irq_mode='irq',tick_us=0,sim_us=30000,profile=profile,cmdq_copy_delay_us=100,allow_fail=True)
    seen=[f.l3_bytes[-1] for tx in res['tx_completions'] if tx['egress_port']==2 for f in decode_sdio_tx_adma_aggregate(bytes.fromhex(tx['wire_hex'])).frames]
    row=dict(profile=profile,opt=opt,mode=mode,time_us=at,order=seen,sim_done=res['sim_done'],lifecycle=res['lifecycle_ok'],ok=seen==list(range(40,46)) and res['sim_done'] and res['lifecycle_ok'])
    rows.append(row)
    if not row['ok']:print(json.dumps(row),flush=True)
(out/'summary.json').write_text(json.dumps(rows,indent=2));print('failed',sum(not x['ok'] for x in rows),'/',len(rows));sys.exit(any(not x['ok'] for x in rows))
