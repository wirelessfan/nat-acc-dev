"""Private VP observer of CPU intervals and DMA spans; no firmware/timing changes."""
import argparse,json,subprocess,shutil,sys
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('--repo-root',type=Path,required=True);p.add_argument('--out-dir',type=Path,required=True);p.add_argument('--source-results',type=Path,required=True);p.add_argument('--skip-build',action='store_true');a=p.parse_args()
root=a.repo_root.resolve()/'u380_vp';out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True);build=root/'build/vp-n22';original=a.source_results.resolve();compiler=shutil.which('g++');assert compiler
if not a.skip_build:
 (out/'n22_vp.cpp').write_text((root/'src/n22_vp.cpp').read_text(),encoding='utf-8',newline='\n')
 s=(root/'src/n22_sdio_host.hpp').read_text();needle='    double total_active_ns = 0.0;';assert s.count(needle)==1
 s=s.replace(needle,needle+'\n    std::vector<std::pair<double,double>> review_cpu_intervals;')
 needle='            flush_phase(ts);\n            total_active_ns +=';assert s.count(needle)==1
 s=s.replace(needle,'            review_cpu_intervals.emplace_back(active_enter_ts.to_seconds()*1e6, ts.to_seconds()*1e6);\n'+needle)
 needle='    if (!out_json_path.empty()) {';assert s.count(needle)==1
 s=s.replace(needle,'    out["review_cpu_intervals"] = host.review_cpu_intervals;\n    out["review_epoch_us"] = epoch_us;\n'+needle)
 (out/'n22_sdio_host.hpp').write_text(s,encoding='utf-8',newline='\n')
 flags=['-DNOMINMAX','-DU380_VPPP','-DWIN32_LEAN_AND_MEAN','-D__always_inline=inline','-DSC_ALLOW_DEPRECATED_IEEE_API','-O1','-DNDEBUG','-std=c++20','-Wa,-mbig-obj','-I'+str(root/'src'),'@CMakeFiles/u380_vp.dir/includes_CXX.rsp']
 subprocess.run([compiler,*flags,'-c',str(out/'n22_vp.cpp'),'-o',str(out/'n22_vp.obj')],cwd=build,check=True)
 objects=(build/'CMakeFiles/u380_vp.dir/objects1.rsp').read_text().split();objects=[x for x in objects if not x.replace('\\','/').endswith('/src/n22_vp.cpp.obj')]
 subprocess.run([compiler,'-DSC_ALLOW_DEPRECATED_IEEE_API','-O3','-DNDEBUG','-Wl,-T,'+str(root/'tools/vp_mingw.ld'),*objects,str(out/'n22_vp.obj'),'@CMakeFiles/u380_vp.dir/linkLibs.rsp','-o',str(out/'u380_vp_observe.exe')],cwd=build,check=True)
def union(xs):
 ys=[]
 for x,y in sorted(xs):
  if y<=x:continue
  if ys and x<=ys[-1][1]:ys[-1][1]=max(y,ys[-1][1])
  else:ys.append([x,y])
 return ys
def size(xs):return sum(y-x for x,y in xs)
def intersection(xs,ys):
 return union([(max(x,a),min(y,b)) for x,y in xs for a,b in ys if max(x,a)<min(y,b)])
rows=[]
for case in ('cache_warm_steady','res_inflight_4','t4_297b_125us'):
 scenario=original/'scenarios'/f'{case}.json';respath=out/f'{case}.json';trace=out/f'{case}_trace.json';delay=25 if case=='res_inflight_4' else 0
 cmd=[str(out/'u380_vp_observe.exe'),'--elf',str(original/'artifacts/sdio_O2.elf'),'--profile','natacc_cmdq_dw','--n22-mhz','200','--sim-us','60000','--irq-mode','irq','--tick-us','50','--sdio-replay',str(scenario),'--sdio-out',str(respath),'--cmdq-copy-delay-us',str(delay),'--cmdq-max-inflight','4','--trace-out',str(trace)]
 r=subprocess.run(cmd,capture_output=True,text=True);assert r.returncode==0,(r.stdout,r.stderr)
 res=json.loads(respath.read_text());base=json.loads((original/'runs'/f'{case}__natacc_cmdq_dw__O2.json').read_text())
 cpu=res.pop('review_cpu_intervals');epoch=res.pop('review_epoch_us');assert res==base,'Observer changed original stats/output'
 end=epoch+res['egress_span_us'];clip=lambda xs:[(max(epoch,x),min(end,y)) for x,y in xs if max(epoch,x)<min(end,y)]
 cpu=union(clip(cpu));events=json.loads(trace.read_text())['traceEvents'];dmas=clip([(e['ts'],e['ts']+e['dur']) for e in events if e.get('tid') in (3,4) and e.get('ph')=='X'])
 du=union(dmas);inter=intersection(cpu,du)
 formula=min(100,max(0,(res['cpu_busy_us']+res['dma_hw_busy_us']-res['egress_span_us'])/res['dma_hw_busy_us']*100))
 rows.append(dict(case=case,production_parity=True,formula_pct=formula,union_overlap_pct=100*size(inter)/size(du),cpu_in_window_us=size(cpu),dma_union_us=size(du),dma_sum_us=size(dmas),overlap_us=size(inter)))
 print(rows[-1],flush=True)
(out/'summary.json').write_text(json.dumps(rows,indent=2),encoding='utf-8')

# A metric advertised as overlap must agree with independently observed interval intersection.
sys.exit(any(abs(r['formula_pct']-r['union_overlap_pct'])>0.1 for r in rows))
