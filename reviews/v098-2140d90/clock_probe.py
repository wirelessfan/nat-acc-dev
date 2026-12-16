"""Native policy matrix plus working-set shift regression, no firmware changes."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root', type=Path, required=True)
p.add_argument('--out-dir', type=Path, required=True)
a = p.parse_args()
root = a.repo_root.resolve() / 'u380_vp'
out = a.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)
cc = shutil.which('gcc')
assert cc
s = (root / 'firmware/n22_sdio_fw.c').read_text(encoding='utf-8')
start = s.index('static inline void sw_cache_insert(nat_sw_elephant_cache_t *c, uint16_t idx, uint32_t now_tick, const nat_hot_entry_t *e) {')
level = 0
for end in range(s.index('{', start), len(s)):
    level += s[end] == '{'
    level -= s[end] == '}'
    if level == 0:
        break
function = s[start:end + 1]
test = r'''
#include <stdio.h>
#include <string.h>
#include <assert.h>
static void init_cache(nat_sw_elephant_cache_t *c,unsigned rm,unsigned hand){
 memset(c,0,sizeof(*c));c->valid_mask[0]=15;c->ref_mask[0]=rm;c->clock_hand[0]=hand;
 for(unsigned i=0;i<4;i++)c->tag_idx[0][i]=i*NAT_SW_ELEPHANT_SETS;
}
int main(void){
 unsigned checked=0;
 for(unsigned rm=0;rm<16;rm++)for(unsigned hand=0;hand<4;hand++){
  nat_sw_elephant_cache_t a,b;nat_sw_cache_inv_ctrl_t inv;memset(&inv,0,sizeof(inv));init_cache(&a,rm,hand);b=a;
  nat_hot_entry_t e;memset(&e,0,sizeof(e));e.flags=NAT_FLAG_VALID;
  unsigned victim=hand;if(rm!=15)for(unsigned k=0;k<4;k++){unsigned w=(hand+k)&3;if(!(rm&(1u<<w))){victim=w;break;}}
  unsigned expected_ref=rm==15?0:rm&~(1u<<victim);
  nat_sw_cache_insert(&a,&inv,5*NAT_SW_ELEPHANT_SETS,0,&e);sw_cache_insert(&b,5*NAT_SW_ELEPHANT_SETS,0,&e);
  assert(a.tag_idx[0][victim]==5*NAT_SW_ELEPHANT_SETS && b.tag_idx[0][victim]==5*NAT_SW_ELEPHANT_SETS);
  assert(a.ref_mask[0]==expected_ref && b.ref_mask[0]==expected_ref);
  assert(a.clock_hand[0]==((victim+1)&3) && b.clock_hand[0]==((victim+1)&3));checked++;
 }
 printf("SETS=%u full-set ref/hand matrix %u/64 PASS\n",NAT_SW_ELEPHANT_SETS,checked);return 0;
}
'''
source = out / 'clock_matrix.c'
source.write_text('#include "nat_dataplane_spec_v06_3.h"\nstatic nat_sw_cache_thrash_t g_sdio_thrash;\n' + function + '\n' + test, encoding='utf-8', newline='\n')
rows = []
for sets in (8, 16, 32, 64):
    row = {'sets': sets}
    for tag, path in [('matrix', source), ('phase_shift', Path(__file__).with_name('phase_shift.c'))]:
        binary = out / f'{tag}_{sets}.exe'
        subprocess.run([cc, '-std=c11', '-O2', f'-DNAT_SW_ELEPHANT_SETS={sets}', '-I' + str(root / 'include'), str(path), '-o', str(binary)], check=True)
        run = subprocess.run([str(binary)], capture_output=True, text=True)
        row[tag + '_exit'] = run.returncode
        row[tag + '_stdout'] = run.stdout
        print(run.stdout, end='', flush=True)
    rows.append(row)
(out / 'summary.json').write_text(json.dumps(rows, indent=2), encoding='utf-8')
raise SystemExit(any(r['matrix_exit'] or r['phase_shift_exit'] for r in rows))
