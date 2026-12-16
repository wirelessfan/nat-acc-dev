"""Audit Stage3 offered-load accounting against actual input packet vectors."""
import argparse,sys,json
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('--repo-root',type=Path,required=True);p.add_argument('--eval-dir',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True);a=p.parse_args();root=a.repo_root.resolve()/'u380_vp';sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import v098_stage3_eval as ev
from rndis_models import decode_rndis_rx_aggregate
from sdio_models import decode_sdio_rx_aggregate
rows=[]
for file in sorted((a.eval_dir/'scenarios').glob('*.json')):
 sc=json.loads(file.read_text());reported=ev.compute_offered_stats(sc);ul=[];times=[]
 for agg in sc.get('ul_aggregates',[]):
  if 'l3_hex' in agg:ul.extend(bytes.fromhex(x) for x in agg['l3_hex'])
  elif 'wire_hex' in agg:
   wire=bytes.fromhex(agg['wire_hex'])
   if agg['src_port']==0:
    pos=0
    while pos<len(wire):
     n=int.from_bytes(wire[pos:pos+4],'little');assert n>=20 and pos+4+n<=len(wire)
     ul.append(wire[pos+4:pos+4+n]);pos+=4+((n+3)//4*4)
    times.extend(agg.get('frame_arrivals_us',[agg['arrival_us']]))
    continue
   dec=(decode_rndis_rx_aggregate if agg['src_port']==1 else decode_sdio_rx_aggregate)(wire)
   assert dec.error_offset is None,(file,dec)
   ul.extend(f.l3_bytes for f in dec.frames)
  else:raise AssertionError((file,agg.keys()))
  times.extend(agg.get('frame_arrivals_us',[agg['arrival_us']]))
 dl=[bytes.fromhex(x) for b in sc.get('dl_batches',[]) for x in b.get('l3_hex',[])]
 for b in sc.get('dl_batches',[]):times.extend(b.get('frame_arrivals_us',[b['arrival_us']]))
 frames=len(ul)+len(dl);nbytes=sum(map(len,ul+dl));same=reported['offered_total_frames']==frames and reported['offered_ul_l3_bytes']+reported['offered_dl_l3_bytes']==nbytes
 rows.append(dict(case=file.stem,reported_total_frames=reported['offered_total_frames'],actual_total_frames=frames,reported_ul_frames=reported['offered_ul_frames'],actual_ul_frames=len(ul),reported_total_l3_bytes=reported['offered_ul_l3_bytes']+reported['offered_dl_l3_bytes'],actual_total_l3_bytes=nbytes,reported_offered_mbps=reported['offered_total_mbps'],actual_original_window_us=max(times)-min(times),actual_offered_mbps=nbytes*8/(max(times)-min(times)) if max(times)>min(times) else 0,ok=same))
print(json.dumps([r for r in rows if r['case'] in ('sustain_t4_256f_100ms','t2_mixed_4u32f','sustain_t2_500ms')],indent=2))
out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True);(out/'summary.json').write_text(json.dumps(rows,indent=2),encoding='utf-8');failed=sum(not x['ok'] for x in rows);print('Failed',failed,'/',len(rows));sys.exit(bool(failed))
