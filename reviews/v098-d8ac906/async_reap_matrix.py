"""Check the production direct-ASYNC PF opportunistic reap against pending work."""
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
root = a.repo_root.resolve() / 'u380_vp'
sys.path.insert(0, str(root / 'scripts'))
import n22_dw_completion_guard as guard

src = (root / 'firmware/n22_sdio_fw.c').read_text(encoding='utf-8')
code = guard.build_harness(src).split('int main(void)')[0]
code += '''
static uint32_t dw_dma2_submit_async_other(n22_sdio_ctrl_t *ctrl,
 uint32_t s, uint32_t d, uint32_t len, uint32_t tag, uint32_t seq) {
 (void)ctrl; (void)s; (void)d; (void)len; (void)tag; (void)seq;
 return 0; /* Non-PF path is outside this probe. */
}
'''
code += guard.extract_function(src, 'dw_dma2_submit_async')
code += r'''
int main(void) {
 const uint32_t bases[] = {0U, 100U, 0xFFFFFFFCU};
 uint32_t count=0, failed=0;
 for (uint32_t b=0;b<3;b++)
 for (uint32_t active=1;active<16;active+=2)
 for (uint32_t done=1;done<16;done+=2) {
  if ((done & active)!=done) continue;
  for (uint32_t staged=0;staged<2;staged++)
  for (uint32_t err=0;err<2;err++)
  for (uint32_t pattern=0;pattern<2;pattern++) {
   reset_state();
   uint32_t base=bases[b], remain=active & ~done;
   g_dw.active_mask=active; g_dw.done_seq=base;
   g_dma2_submitted=base+8U;
   g_hw_chen=active;
   /* Model Ch0 and every selected peer completing at the same poll. */
   g_poll_step_len=1; g_poll_step_masks[0]=done;
   g_hw_intstatus=err ? done : 0;
   for (uint32_t c=0;c<4;c++) {
    g_dw.ch[c].min_seq=base+(pattern ? 1U : c+1U);
    g_dw.ch[c].seq=g_dw.ch[c].min_seq;
   }
   if (staged) { g_dw.stg_cnt=1; g_dw.stg_min_seq=base+6U; }
   uint32_t seq=dw_dma2_submit_async(&g_mock_ctrl,0x40000000U,
       U380_N22_DLM_CPU_BASE+2U,64U,DMA2_TAG_PF_BASE);
   uint32_t earliest=seq;
   if (staged) earliest=base+6U;
   for (uint32_t c=1;c<4;c++) if ((remain & (1U<<c))!=0U) {
    uint32_t s=g_dw.ch[c].min_seq;
    if ((int32_t)(s-earliest)<0) earliest=s;
   }
   uint32_t expected_errors=err ? done : 0U;
   int ok=seq==base+9U && g_dma2_submitted==seq &&
       g_dw.active_mask==(remain|1U) && g_hw_chen==(remain|1U) &&
       g_err_handled_mask==expected_errors &&
       (int32_t)(g_dw.done_seq-base)>=0 &&
       (int32_t)(g_dw.done_seq-earliest)<0 &&
       g_dw.ch[0].seq==seq && g_dw.ch[0].min_seq==seq &&
       g_lli_busy_overwrite_err==0U;
   count++; if (!ok) {
    failed++;
    printf("FAIL base=%u active=%u done=%u staged=%u err=%u pattern=%u watermark=%u earliest=%u\n",
      base,active,done,staged,err,pattern,g_dw.done_seq,earliest);
   }
  }
 }
 printf("ASYNC_PF_REAP_MATRIX cases=%u failed=%u\n",count,failed);
 return failed!=0U;
}
'''
out = a.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)
(out/'probe.c').write_text(code, encoding='utf-8')
cc = shutil.which('gcc') or shutil.which('clang')
if not cc:
    raise RuntimeError('No host C compiler')
subprocess.run([cc, '-std=c11', '-O2', '-I', str(root/'include'),
                str(out/'probe.c'), '-o', str(out/'probe.exe')], check=True)
r = subprocess.run([str(out/'probe.exe')], capture_output=True, text=True)
print(r.stdout, end='')
(out/'summary.json').write_text(json.dumps(dict(exit=r.returncode, output=r.stdout,
    scope='Production direct-PF submit and completion functions; mock MMIO and error handler. '
          'Checks conservative watermark, error channel attribution, still-busy peers, staged work and wrap.'),
    indent=2)+'\n', encoding='utf-8')
raise SystemExit(r.returncode)
