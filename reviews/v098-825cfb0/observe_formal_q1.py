"""Observe Q1 exact timestamps using a private Windows VP build; no firmware changes."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root', type=Path, required=True)
p.add_argument('--artifacts', type=Path, required=True)
p.add_argument('--out-dir', type=Path, required=True)
p.add_argument('--skip-build', action='store_true')
a = p.parse_args()
root = a.repo_root.resolve() / 'u380_vp'
build = root / 'build/vp-n22'
out = a.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)
if os.name != 'nt':
    p.error('Observer build recipe targets the Windows MinGW acceptance build.')
compiler = shutil.which('g++')
assert compiler
if not a.skip_build:
    (out / 'n22_vp.cpp').write_text((root / 'src/n22_vp.cpp').read_text(), encoding='utf-8', newline='\n')
    s = (root / 'src/n22_sdio_host.hpp').read_text()
    needle = 'tx_completions[job.tx_comp_idx]["wire_hex"] = bytes_to_hex(ptr, safe_bytes);'
    assert s.count(needle) == 2
    s = s.replace(needle, needle + '\n                tx_completions[job.tx_comp_idx]["review_egress_done_us"] = sc_core::sc_time_stamp().to_seconds() * 1e6;\n                tx_completions[job.tx_comp_idx]["review_frame_ids"] = job.frame_ids;')
    needle = '    if (!out_json_path.empty()) {'
    assert s.count(needle) == 1
    code = '\n'.join([
        '    if (cmdq_dma1 != nullptr) {',
        '        out["review_cmdq_trace"] = nlohmann::json::array();',
        '        for (const auto& t : cmdq_dma1->metrics().traces) {',
        '            out["review_cmdq_trace"].push_back({{"cookie",t.cookie},{"t_engine_start_us",t.t_engine_start_ns/1000.0},{"t_engine_done_us",t.t_engine_done_ns/1000.0},{"t_rsp_ready_us",t.t_rsp_ready_ns/1000.0}});',
        '        }', '    }', ''])
    s = s.replace(needle, code + needle)
    (out / 'n22_sdio_host.hpp').write_text(s, encoding='utf-8', newline='\n')
    flags = ['-DNOMINMAX', '-DU380_VPPP', '-DWIN32_LEAN_AND_MEAN', '-D__always_inline=inline', '-DSC_ALLOW_DEPRECATED_IEEE_API', '-O1', '-DNDEBUG', '-std=c++20', '-Wa,-mbig-obj', '-I' + str(root / 'src'), '@CMakeFiles/u380_vp.dir/includes_CXX.rsp']
    subprocess.run([compiler, *flags, '-c', str(out / 'n22_vp.cpp'), '-o', str(out / 'n22_vp.obj')], cwd=build, check=True)
    objects = (build / 'CMakeFiles/u380_vp.dir/objects1.rsp').read_text().split()
    objects = [x for x in objects if not x.replace('\\', '/').endswith('/src/n22_vp.cpp.obj')]
    subprocess.run([compiler, '-DSC_ALLOW_DEPRECATED_IEEE_API', '-O3', '-DNDEBUG', '-Wl,-T,' + str(root / 'tools/vp_mingw.ld'), *objects, str(out / 'n22_vp.obj'), '@CMakeFiles/u380_vp.dir/linkLibs.rsp', '-o', str(out / 'u380_vp_observe.exe')], cwd=build, check=True)
sys.path[:0] = [str(root / 'scripts'), str(root / 'tools')]
from n22_sdio_cmdq_verify import test_q1_mixed_bypass_and_tick0_wfi
from n22_sdio_dw_verify import test_dw_t1_q1_bypass_wfi
rows = []
for opt in ('O2', 'Os'):
    for profile, tag, test in [('natacc_cmdq', 'cmdq_t1_q1_bypass', test_q1_mixed_bypass_and_tick0_wfi), ('natacc_cmdq_dw', 'dw_t1_q1', test_dw_t1_q1_bypass_wfi)]:
        elf = a.artifacts.resolve() / f'sdio_{opt}.elf'
        test(build / 'u380_vp.exe', elf, out, opt)
        standard = json.loads((out / f'{tag}_{opt}_result.json').read_text())
        output = out / f'{tag}_{opt}_observed.json'
        cmd = [str(out / 'u380_vp_observe.exe'), '--elf', str(elf), '--profile', profile, '--n22-mhz', '200', '--sim-us', '10000', '--irq-mode', 'irq', '--sdio-replay', str(out / f'{tag}_{opt}_scenario.json'), '--sdio-out', str(output), '--cmdq-copy-delay-us', '40', '--cmdq-max-inflight', '4', '--trace-out', str(out / f'{tag}_{opt}_observed_trace.json')]
        completed = subprocess.run(cmd, capture_output=True, text=True)
        assert completed.returncode == 0, (completed.stdout, completed.stderr)
        got = json.loads(output.read_text())
        assert len(got['review_cmdq_trace']) == 3
        times = {fid: tx['review_egress_done_us'] for tx in got['tx_completions'] for fid in tx['review_frame_ids']}
        ts = got['review_cmdq_trace'][-1]
        row = dict(profile=profile, opt=opt, t_engine_done_a=ts['t_engine_done_us'], t_rsp_ready_a=ts['t_rsp_ready_us'], t_usb_b=times[103], t_sdio_c=times[104], t_sdio_a=times[102], ok=times[103] < ts['t_rsp_ready_us'] and times[104] < ts['t_rsp_ready_us'])
        del got['review_cmdq_trace']
        for tx in got['tx_completions']:
            del tx['review_frame_ids']
            del tx['review_egress_done_us']
        row['full_wire_overlap'] = row.pop('ok')
        row['formal_timestamp_parity'] = all(got['tx_completions'][i]['t_egress_done_us'] == times[fid] for i, tx in enumerate(got['tx_completions']) for fid in tx['frame_ids']) and got['cmdq_traces'][-1]['t_rsp_ready_us'] == ts['t_rsp_ready_us']
        assert row['formal_timestamp_parity']
        row['production_parity'] = got == standard
        assert row['production_parity'], 'Observer changed a production output or statistic'
        row['ok'] = row['production_parity'] and row['formal_timestamp_parity']
        rows.append(row)
        print(json.dumps(row), flush=True)
(out / 'summary.json').write_text(json.dumps(rows, indent=2), encoding='utf-8')
# 40us is a reported boundary, so only observation/production parity is the gate.
sys.exit(any(not x['production_parity'] or not x['formal_timestamp_parity'] for x in rows))
