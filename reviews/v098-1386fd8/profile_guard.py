"""Run a published guard on an explicit product backend. cwd=tested u380_vp."""
import argparse,runpy,sys,json
from pathlib import Path
p=argparse.ArgumentParser();p.add_argument('--script',type=Path,required=True);p.add_argument('--profile',choices=['natacc_target','natacc_cmdq','natacc_cmdq_dw'],required=True)
a,remaining=p.parse_known_args();sys.path[:0]=[str(Path.cwd()/'scripts'),str(Path.cwd()/'tools')]
import n22_sdio_replay as replay
original=replay.run_vp_sdio
profile=a.profile
def run(*args,**kwargs):
 kwargs['profile']=profile
 return original(*args,**kwargs)
replay.run_vp_sdio=run
sys.argv=[str(a.script),*remaining]
runpy.run_path(str(a.script),run_name='__main__')
