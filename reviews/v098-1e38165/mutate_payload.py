"""Mutation test for Stage3 evaluator only: corrupt output of an unchanged real VP run."""
import argparse,importlib.util,sys,json,copy,os
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--repo-root',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True);p.add_argument('--artifacts',type=Path,required=True);p.add_argument('--case',choices=['t2_mixed_4u32f','dma2_hw_sg_parity','neg_dma2_err_isolation'],required=True);a=p.parse_args()
root=a.repo_root.resolve()/'u380_vp';sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import v098_stage3_eval as ev
from rndis_models import decode_rndis_rx_aggregate
from sdio_models import decode_sdio_tx_adma_aggregate
orig=ev.run_single_vp;mutations=[]
def poison(*args,**kw):
 cmd,rc,wall,stdout,stderr,res=orig(*args,**kw)
 assert rc==0 and res is not None
 candidates=[]
 for tx in res['tx_completions']:
  port=tx['egress_port'];raw=bytes.fromhex(tx['wire_hex'])
  if port not in (1,2):continue
  dec=decode_rndis_rx_aggregate(raw) if port==1 else decode_sdio_tx_adma_aggregate(raw)
  assert dec.error_offset is None
  for frame in dec.frames:
   l3=frame.l3_bytes
   if len(l3)>40:candidates.append((l3,tx,raw,port))
 assert candidates,'no mutable actual output'
 l3,tx,raw,port=min(candidates,key=lambda c:c[0])
 at=raw.find(l3);assert at>=0
 altered=bytearray(raw);altered[at+len(l3)-1]^=1
 tx['wire_hex']=altered.hex();again=decode_rndis_rx_aggregate(altered) if port==1 else decode_sdio_tx_adma_aggregate(altered)
 assert again.error_offset is None
 mutations.append(dict(profile=kw['profile'],req_id=tx['req_id'],byte_offset=at+len(l3)-1,before=l3[-1],after=altered[at+len(l3)-1]))
 Path(args[3]).write_text(json.dumps(res,indent=2),encoding='utf-8')
 return cmd,rc,wall,stdout,stderr,res
ev.run_single_vp=poison
out=a.out_dir.resolve()
sys.argv=[str(root/'scripts/v098_stage3_eval.py'),'--out-dir',str(out),'--vp-bin',str(root/('build/vp-n22/u380_vp.exe' if os.name=='nt' else 'build/vp-n22/u380_vp')),'--artifacts',str(a.artifacts.resolve()),'--opts','O2','--cases',a.case]
rc=ev.main();(out/'mutations.json').write_text(json.dumps(dict(evaluator_exit_code=rc,mutations=mutations),indent=2),encoding='utf-8')
print('Injected corrupt payloads:',len(mutations),'evaluator rc:',rc,flush=True)
# A guard should reject these known bad outputs. Reproduction exits nonzero when it accepts them.
sys.exit(1 if rc==0 else 0)
