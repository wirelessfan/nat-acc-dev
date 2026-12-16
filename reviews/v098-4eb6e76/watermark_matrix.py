"""Independent reference matrix for production completion-watermark fast paths."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root', type=Path, required=True)
p.add_argument('--out-dir', type=Path, required=True)
a = p.parse_args()
root = a.repo_root.resolve()/'u380_vp'
sys.path.insert(0,str(root/'scripts'))
import n22_dw_completion_guard as guard

out = a.out_dir.resolve()
out.mkdir(parents=True,exist_ok=True)
code = guard.build_harness((root/'firmware/n22_sdio_fw.c').read_text(encoding='utf-8'))
code = code[:code.index('int main(void)')]+r'''
int main(void) {
 uint32_t cases=0, failed=0;
 const uint32_t bases[]={0U,100U,0xFFFFFFFCU};
 for (uint32_t b=0;b<3;b++)
 for (uint32_t act=1;act<16;act++)
 for (uint32_t done=1;done<16;done++) {
  if ((done & act)!=done) continue;
  for (uint32_t pattern=0;pattern<2;pattern++)
  for (uint32_t stage=0;stage<3;stage++) {
   reset_state();
   uint32_t base=bases[b];
   g_dw.active_mask=act;g_dw.done_seq=base;
   g_dma2_submitted=base+9U; /* allocated but un-kicked */
   for (uint32_t c=0;c<4;c++) {
    g_dw.ch[c].min_seq=base+(pattern ? 1U : c+1U);
    g_dw.ch[c].seq=g_dw.ch[c].min_seq;
   }
   if (stage) {
    g_dw.stg_cnt=1;g_dw.stg_min_seq=base+(stage==1 ? 6U:1U);
   }
   uint32_t rem=act & ~done;
   uint32_t expected=base, have_pending=0, min_distance=0;
   if (stage) {have_pending=1;min_distance=g_dw.stg_min_seq-base;}
   for (uint32_t c=0;c<4;c++) if (rem & (1U<<c)) {
    uint32_t distance=g_dw.ch[c].min_seq-base;
    if (!have_pending || distance<min_distance) min_distance=distance;
    have_pending=1;
   }
   if (have_pending) expected=base+min_distance-1U;
   else for (uint32_t c=0;c<4;c++) if (done & (1U<<c)) {
    uint32_t seq=g_dw.ch[c].seq;
    if ((int32_t)(seq-expected)>0) expected=seq;
   }
   dw_dma2_reap_done_mask(done);cases++;
   if (g_dw.done_seq!=expected || g_dw.active_mask!=rem) {
    printf("FAIL base=%u act=%u done=%u pattern=%u stage=%u got=%u expected=%u\n",
           base,act,done,pattern,stage,g_dw.done_seq,expected);failed++;
   }
  }
 }
 printf("Watermark matrix cases=%u failed=%u\n",cases,failed);
 return failed!=0;
}
'''
(out/'matrix.c').write_text(code,encoding='utf-8')
cc=shutil.which('gcc')
assert cc
exe=out/('matrix.exe' if sys.platform=='win32' else 'matrix')
subprocess.run([cc,'-std=c11','-O2','-I',str(root/'include'),str(out/'matrix.c'),'-o',str(exe)],check=True)
r=subprocess.run([str(exe)],stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
text=r.stdout.decode('utf-8')
print(text,end='')
(out/'summary.json').write_text(json.dumps(dict(exit=r.returncode,output=text),indent=2)+'\n',encoding='utf-8')
raise SystemExit(r.returncode)
