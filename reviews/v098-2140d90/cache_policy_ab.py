"""Independent product A/B: old-hot retention versus new working-set adaptation."""
import argparse,sys,os,json,ipaddress
from pathlib import Path
from collections import Counter
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--repo-root',type=Path,required=True);p.add_argument('--base-artifacts',type=Path,required=True);p.add_argument('--new-artifacts',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True);p.add_argument('--background-hits',type=int,default=0);p.add_argument('--pattern',choices=['shift','stable'],default='shift');a=p.parse_args();root=a.repo_root.resolve()/'u380_vp';sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import n22_sdio_replay as r
from rndis_models import decode_rndis_rx_aggregate
vp=root/('build/vp-n22/u380_vp.exe' if os.name=='nt' else 'build/vp-n22/u380_vp');out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True);rows=[]
sc=r.generate_traffic_scenario('T2',[1],50,n_flows=67 if a.pattern=='stable' else 7,duration_ms=1);sc.update(ul_aggregates=[],dl_batches=[],static_rules=[],dma2_mode=1)
for i,fl in enumerate(sc['flows']):fl['idx']=i*64 if a.pattern=='stable' or i<6 else 1
expected=[]
def batch(bid,at,fis,fid):
 pkts=[]
 for j,fi in enumerate(fis):
  fl=sc['flows'][fi];pkt=r.tcp_packet(str(ipaddress.IPv4Address(fl['remote_ip'])),fl['remote_port'],r.WAN_IP_STR,r.encode_wan_port(fl['idx'],0),(fid+j).to_bytes(4,'little')*64+b'X');pkts.append(pkt.hex());expected.append(r.expected_dnat(pkt,str(ipaddress.IPv4Address(fl['lan_ip'])),fl['lan_port']))
 sc['dl_batches'].append(dict(batch_id=bid,arrival_us=at,first_frame_id=fid,now_tick=bid+1,l3_hex=pkts))
if a.pattern=='stable':
 batch(0,10,(0,1,2),100);batch(1,300,(0,1,2),200)
 for i in range(30):batch(2+i,1000+i*200,(0,1,2,3+2*i,4+2*i),1000+i*5)
else:
 warm=(0,1,2)+((6,)*a.background_hits);batch(0,10,warm,100);batch(1,300,warm,200)
 for i in range(100):batch(2+i,1000+i*200,(3,4,5)+(6,)*a.background_hits,1000+i*(3+a.background_hits))
for version,arts in [('base',a.base_artifacts),('new',a.new_artifacts)]:
 for opt in ('O2','Os'):
  for profile in ('natacc_target','natacc_cmdq','natacc_cmdq_dw'):
   tag=f'{version}_{profile}_{opt}';res=r.run_vp_sdio(vp,arts.resolve()/f'sdio_{opt}.elf',sc,out,tag,irq_mode='irq',tick_us=1000,sim_us=30000,profile=profile,allow_fail=True)
   comps=[c for c in res['frame_completions'] if c['frame_id']>=1000 and (c['frame_id']-1000)%(5 if a.pattern=='stable' else 3+a.background_hits)<3];hits=sum(c['action_code']==7 for c in comps);fetches=sum(c['dma1_kicks'] for c in comps)
   seen=[f.l3_bytes for tx in res['tx_completions'] for f in decode_rndis_rx_aggregate(bytes.fromhex(tx['wire_hex'])).frames]
   row=dict(pattern=a.pattern,background_hits=a.background_hits,version=version,opt=opt,profile=profile,new_hot_hits=hits,new_hot_frames=len(comps),new_hot_hit_pct=100*hits/len(comps),new_hot_dma1_kicks=fetches,total_dma1_kicks=sum(c['dma1_kicks'] for c in res['frame_completions']),dl_p99=res['dl_e2e_p99_us'],bytes_ok=Counter(seen)==Counter(expected),lifecycle_ok=res['lifecycle_ok'],sim_done=res['sim_done'],ok=(hits==90 if a.pattern=='stable' and version=='new' else hits>0 if a.pattern=='shift' else True) and len(comps)==(90 if a.pattern=='stable' else 300) and Counter(seen)==Counter(expected) and res['sim_done'] and res['lifecycle_ok'])
   rows.append(row);print(json.dumps(row),flush=True)
(out/'summary.json').write_text(json.dumps(rows,indent=2),encoding='utf-8');sys.exit(any(not x['ok'] for x in rows))
