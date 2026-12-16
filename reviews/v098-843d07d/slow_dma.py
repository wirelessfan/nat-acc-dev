"""Independent old/new exact-byte stress with configurable VP DMA bandwidth."""
import argparse
import ipaddress
import json
from pathlib import Path
import subprocess
import sys

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root', type=Path, required=True)
p.add_argument('--base-artifacts', type=Path, required=True)
p.add_argument('--new-artifacts', type=Path, required=True)
p.add_argument('--out-dir', type=Path, required=True)
a = p.parse_args()
root = a.repo_root.resolve()/'u380_vp'
sys.path[:0] = [str(root/'scripts'), str(root/'tools')]
import n22_sdio_replay as r
from v098_stage3_eval import build_scenario_oracle, verify_run_against_oracle, CaseSpec

out = a.out_dir.resolve()
out.mkdir(parents=True, exist_ok=True)
vp = root/('build/vp-n22/u380_vp.exe' if sys.platform=='win32' else 'build/vp-n22/u380_vp')
rows = []
for opt in ('O2', 'Os'):
    for mode in (1, 2):
        sc = r.generate_traffic_scenario('T2', [1], 50, n_flows=4, duration_ms=1)
        sc.update(ul_aggregates=[], dl_batches=[], static_rules=[], dma2_mode=mode)
        for batch in range(8):
            packets = []
            for i in range(12):
                fid = batch*12+i
                flow = sc['flows'][i%4]
                payload = bytes([fid+1])*(20 if i%3==0 else 1420)
                packets.append(r.tcp_packet(str(ipaddress.IPv4Address(flow['remote_ip'])),
                    flow['remote_port'], r.WAN_IP_STR, r.encode_wan_port(flow['idx'],0), payload).hex())
            sc['dl_batches'].append(dict(batch_id=batch,arrival_us=10+batch*40,
                first_frame_id=100+batch*12,now_tick=1,l3_hex=packets))
        scenario = out/f'sc_{mode}.json'
        scenario.write_text(json.dumps(sc),encoding='utf-8')
        oracle = build_scenario_oracle(sc)
        spec = CaseSpec(case_id='slow',group='review',description='',builder=lambda:sc)
        for bandwidth in (20, 50, 100, 200):
            for version, artifacts in (('base', a.base_artifacts), ('new', a.new_artifacts)):
                tag = f'{version}_{opt}_{mode}_{bandwidth}'
                result = out/f'{tag}.json'
                command = [str(vp),'--elf',str(artifacts.resolve()/f'sdio_{opt}.elf'),
                    '--profile','natacc_cmdq_dw','--sdio-replay',str(scenario),
                    '--sdio-out',str(result),'--trace-out',str(out/'trace.json'),
                    '--irq-mode','irq','--tick-us','50','--sim-us','60000',
                    '--dma2-bw-mbps',str(bandwidth)]
                proc = subprocess.run(command,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
                (out/f'{tag}.log').write_bytes(proc.stdout)
                res = json.loads(result.read_text())
                gates = verify_run_against_oracle(spec,res,oracle,'natacc_cmdq_dw',opt)
                row = dict(version=version,opt=opt,mode=mode,bw=bandwidth,rc=proc.returncode,
                    done=res['sim_done'],lifecycle=res['lifecycle_ok'],fwd=res['dl_fwd_frames'],
                    failures=[g for g in gates if not g['passed']])
                row['ok'] = proc.returncode==0 and row['done'] and row['lifecycle'] and not row['failures']
                rows.append(row)
                print(tag,row['ok'],flush=True)
(out/'summary.json').write_text(json.dumps(rows,indent=2),encoding='utf-8')
raise SystemExit(any(not x['ok'] for x in rows))
