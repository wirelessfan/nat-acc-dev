"""Run the real direct-PF submit/reap/wait code with deterministic mock MMIO."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root', type=Path, required=True)
p.add_argument('--out-dir', type=Path, required=True)
a = p.parse_args()
src = (a.repo_root/'u380_vp/firmware/n22_sdio_fw.c').read_text(encoding='utf-8')
out = a.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)

def function(name):
    m = re.search(r'^static [^\n]*\b'+name+r'\([^;]*?\)\s*\{', src, re.M)
    assert m, name
    end = src.index('{', m.start()) + 1
    depth = 1
    while depth:
        depth += (src[end] == '{') - (src[end] == '}')
        end += 1
    return src[m.start():end]

start = src.index('typedef struct {\n    uint32_t       seq;')
end = src.index('static dw_hot_t g_dw;', start)+len('static dw_hot_t g_dw;')
code = '''#include <stdio.h>
#include <string.h>
#include "n22_sdio_abi.h"
#include "u380_dw_axi_dma_drv.h"
#define DMA2_SG_MMIO_BASE 0x40010000U
#define DMA2_TAG_PF_BASE 8U
typedef struct { uint32_t completed_cnt; } sdi1_dma2_ext_regs_t;
static uint32_t g_dma2_submitted=0, g_dw_dma2_enabled=1;
static uint32_t hw_chen=0, wait_calls=0;
static uint32_t mock_read(uintptr_t b, uint32_t o) {
 (void)b; return o==U380_DW_REG_CHEN_L ? hw_chen : 0;
}
static void mock_write(uintptr_t b, uint32_t o, uint32_t v) {
 if (b==DMA2_SG_MMIO_BASE && o==U380_DW_REG_CHEN_L) hw_chen=v & 15U;
}
#define u380_dw_mmio_r32 mock_read
#define u380_dw_mmio_w32 mock_write
'''+src[start:end]+'''
static void dw_dma2_handle_err_chans(uint32_t m) { (void)m; }
static void dw_dma2_wait_seq(uint32_t seq) {
 ++wait_calls; hw_chen=0; g_dw.active_mask=0; g_dw.done_seq=seq;
}
'''
for name in ('dw_ctz4', 'dw_dma2_recompute_done_seq', 'dw_dma2_reap_done_mask',
             'dw_dma2_wait_chan', 'dw_dma2_patch_tail_and_kick', 'dw_dma2_submit_pf_sg', 'dma2_wait_seq'):
    code += function(name)+'\n'
code += '''
int main(void) {
 static n22_sdio_ctrl_t ctrl;
 static u380_dw_lli_t pool[4][8];
 ctrl.dl_slot_lens[0]=64;
 /* The first two PF submissions used Ch0(seq=1), then Ch3(seq=2).
  * Both completed in hardware, but software has not reaped either yet.
  * A third PF allocates seq=3 before reaping the previous two. */
 for (uint32_t i=0;i<4;i++) {
  g_dw.ch[i].lli_pool=pool[i]; g_dw.ch[i].lli_cap=8;
  g_dw.ch[i].last_lli=0xFFU;
  g_dw.ch[i].mmio_base=DMA2_SG_MMIO_BASE+U380_DW_CHAN_BASE(i);
 }
 dw_dma2_submit_pf_sg(&ctrl,0,1,0); hw_chen=0; /* completion before software reap */
 dw_dma2_submit_pf_sg(&ctrl,0,1,1); hw_chen=0;
 uint32_t seq=dw_dma2_submit_pf_sg(&ctrl,0,1,0);
 uint32_t before=g_dw.done_seq, chen_before=hw_chen;
 dma2_wait_seq(seq);
 int ok=(before < seq && wait_calls==1U);
 printf("submitted=%u done_before_wait=%u hardware_busy_mask=%u wait_calls=%u ok=%d\\n",
        seq,before,chen_before,wait_calls,ok);
 return !ok;
}
'''
(out/'submit.c').write_text(code,encoding='utf-8')
cc=shutil.which('gcc')
assert cc
subprocess.run([cc,'-std=c11','-O2','-I',str(a.repo_root/'u380_vp/include'),str(out/'submit.c'),'-o',str(out/'submit.exe')],check=True)
r=subprocess.run([str(out/'submit.exe')],stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
print(r.stdout.decode(),end='')
(out/'summary.json').write_text(json.dumps(dict(exit=r.returncode,output=r.stdout.decode()),indent=2),encoding='utf-8')
raise SystemExit(r.returncode)
