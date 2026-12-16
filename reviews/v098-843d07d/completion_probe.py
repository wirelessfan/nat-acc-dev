"""Extract production DW completion code and check allocate-before-reap ordering."""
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
source = (a.repo_root / 'u380_vp/firmware/n22_sdio_fw.c').read_text(encoding='utf-8')
out = a.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)

def function(name):
    match = re.search(r'^static [^\n]*\b' + name + r'\([^;]*?\)\s*\{', source, re.M)
    assert match, name
    start = source.index('{', match.start())
    depth = 1
    end = start + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[match.start():end]

is_new = 'dw_ch_t' in source
fields = ('struct { uint32_t seq, min_seq, tag; } ch[4];' if is_new else
          'uint32_t ch_seq[4], ch_min_seq[4], ch_tag[4];')
seq = 'g_dw.ch[0].seq' if is_new else 'g_dw.ch_seq[0]'
minimum = 'g_dw.ch[0].min_seq' if is_new else 'g_dw.ch_min_seq[0]'
text = '''#include <stdint.h>
#include <stdio.h>
typedef struct { uint32_t completed_cnt; } sdi1_dma2_ext_regs_t;
#define DMA2_SG_MMIO_BASE 0U
#define U380_DW_REG_INTSTATUS 0x30U
typedef struct {
 uint8_t active_mask, stg_cnt;
 uint32_t done_seq, stg_min_seq;
 FIELDS
} dw_hot_t;
static dw_hot_t g_dw;
static uint32_t g_dma2_submitted;
static uint32_t g_dw_dma2_enabled=1, waits;
static inline uint32_t dw_ctz4(uint32_t m) { return __builtin_ctz(m); }
static inline void u380_dw_io_fence_ir(void) {}
static inline uint32_t u380_dw_mmio_r32(uint32_t b, uint32_t off) { (void)b; (void)off; return 0; }
static void dw_dma2_handle_err_chans(uint32_t m) { (void)m; }
static void dw_dma2_wait_seq(uint32_t s) { ++waits; g_dw.done_seq=s; g_dw.active_mask=0; }
'''.replace('FIELDS', fields)
text += '\n'.join(function(n) for n in ('dw_dma2_recompute_done_seq', 'dw_dma2_reap_done_mask', 'dma2_wait_seq'))
text += '''
int main(void) {
 /* A new request allocates N+1 before wait_chan reaps the sole old N.
  * This is the ordering in submit_sg_async and submit_pf_sg. */
 g_dma2_submitted=101U; g_dw.done_seq=99U; g_dw.active_mask=1U;
 SEQ=100U; MINIMUM=100U;
 dw_dma2_reap_done_mask(1U);
 uint32_t after_reap=g_dw.done_seq;
 /* Kick the new request, keep it physically in flight, then wait for it. */
 g_dw.active_mask=1U; SEQ=101U; MINIMUM=101U;
 dma2_wait_seq(101U);
 int ok=after_reap==100U && waits==1U;
 printf("after_reap=%u allocated=101 old_completed=100 new_wait_calls=%u ok=%d\\n",after_reap,waits,ok);
 return !ok;
}
'''.replace('SEQ', seq).replace('MINIMUM', minimum)
(out/'probe.c').write_text(text, encoding='utf-8')
cc = shutil.which('gcc')
assert cc
subprocess.run([cc, '-std=c11', '-O2', str(out/'probe.c'), '-o', str(out/'probe.exe')], check=True)
r = subprocess.run([str(out/'probe.exe')], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
print(r.stdout.decode('utf-8'), end='')
(out/'summary.json').write_text(json.dumps(dict(exit=r.returncode, output=r.stdout.decode('utf-8')), indent=2), encoding='utf-8')
raise SystemExit(r.returncode)
