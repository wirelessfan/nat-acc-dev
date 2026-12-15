"""Independent exact-byte pressure test for integrated product miss contexts."""
import argparse,sys,json,ipaddress,os
from pathlib import Path
from collections import Counter
p=argparse.ArgumentParser();p.add_argument('--artifacts',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True);p.add_argument('--pattern',choices=['dedup','unique'],default='dedup');a=p.parse_args()
root=Path.cwd();sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import n22_sdio_replay as r
from rndis_models import decode_rndis_rx_aggregate
out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True);vp=root/('build/vp-n22/u380_vp.exe' if os.name=='nt' else 'build/vp-n22/u380_vp');rows=[]
for profile in ('natacc_target','natacc_cmdq','natacc_cmdq_dw'):
 for opt in ('O2','Os'):
  for mode in (0,1,2):
   sc=r.generate_traffic_scenario('T2',[1],50,n_flows=20,duration_ms=1)
   sc.update(ul_aggregates=[],dl_batches=[],static_rules=[],dma2_mode=mode)
   expected=[];pkts=[]
   for i in range(20):
    fl=sc['flows'][i if a.pattern=='unique' else (0 if i<16 else i-15)]
    pkt=r.tcp_packet(str(ipaddress.IPv4Address(fl['remote_ip'])),fl['remote_port'],r.WAN_IP_STR,r.encode_wan_port(fl['idx'],0),bytes([i+30])*257)
    pkts.append(pkt.hex());expected.append(r.expected_dnat(pkt,str(ipaddress.IPv4Address(fl['lan_ip'])),fl['lan_port']))
   sc['dl_batches']=[dict(batch_id=0,arrival_us=10,first_frame_id=100,now_tick=1,l3_hex=pkts[:12]),dict(batch_id=1,arrival_us=100,first_frame_id=112,now_tick=1,l3_hex=pkts[12:])]
   tag=f'pressure_{profile}_{opt}_{mode}'
   got=r.run_vp_sdio(vp,a.artifacts.resolve()/f'sdio_{opt}.elf',sc,out,tag,irq_mode='irq',tick_us=0,sim_us=60000,profile=profile,cmdq_copy_delay_us=1000,allow_fail=True)
   seen=[];decode_ok=True
   for tx in got['tx_completions']:
    dec=decode_rndis_rx_aggregate(bytes.fromhex(tx['wire_hex']));decode_ok &= dec.error_offset is None;seen.extend(f.l3_bytes for f in dec.frames)
   bad=sum((Counter(seen)-Counter(expected)).values());missing=sum((Counter(expected)-Counter(seen)).values())
   row=dict(pattern=a.pattern,profile=profile,opt=opt,mode=mode,sim_done=got['sim_done'],lifecycle_ok=got['lifecycle_ok'],dl_fwd=got['dl_fwd_frames'],completed=got['dl_frames_done'],peak_ctx=got['fw_counters']['fw_cmdq_peak_ctx'],corrupt=bad,missing=missing,decode_ok=decode_ok)
   row['ok']=got['sim_done'] and got['lifecycle_ok'] and got['dl_fwd_frames']==20 and bad==missing==0 and decode_ok
   rows.append(row);print(json.dumps(row),flush=True)
(out/'summary.json').write_text(json.dumps(rows,indent=2),encoding='utf-8');sys.exit(any(not x['ok'] for x in rows))
