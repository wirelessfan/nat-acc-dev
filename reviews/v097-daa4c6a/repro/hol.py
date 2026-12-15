"""Independent same-priority RTC/HOL test for original daa4c6a source."""
import sys,json,copy,ipaddress
from pathlib import Path
import os
ROOT=Path.cwd();sys.path[:0]=[str(ROOT/"scripts"),str(ROOT/"tools")]
import n22_sdio_replay as s
from sdio_models import decode_sdio_tx_adma_aggregate
from rndis_models import decode_rndis_rx_aggregate
O=Path(os.environ.get("N22_REVIEW_OUT", Path(__file__).resolve().parent))
rows=[]
for opt in ("O2","Os"):
 for slow in (False,True):
  sc=s.generate_traffic_scenario("T2",[2,1],50,n_flows=2,duration_ms=1)
  sc.update(ul_aggregates=[],dl_batches=[],sdio_init_credits=3,sdio_reserved_credits=2,sdio_cfm_us=1000)
  pkts=[]
  for i,fi in enumerate((0,0,0,0,1)):
   f=sc["flows"][fi]
   p=s.tcp_packet(str(ipaddress.IPv4Address(f["remote_ip"])),f["remote_port"],s.WAN_IP_STR,s.encode_wan_port(f["idx"],0),bytes([80+i])*257)
   pkts.append(p)
  if slow:sc["dl_batches"].append(dict(batch_id=0,arrival_us=10,first_frame_id=100,now_tick=1,l3_hex=[p.hex() for p in pkts[:4]]))
  sc["dl_batches"].append(dict(batch_id=1,arrival_us=100,first_frame_id=200,now_tick=1,l3_hex=[pkts[4].hex()]))
  name=f"hol_{opt}_{'slow_sdio' if slow else 'usb_alone'}"
  r=s.run_vp_sdio(ROOT/("build/vp-n22/u380_vp.exe" if os.name == "nt" else "build/vp-n22/u380_vp"),O/f"sdio_{opt}.elf",sc,O,name,irq_mode="irq",tick_us=1000,sim_us=20000)
  assert r["lifecycle_ok"] and r["dl_count_ok"]
  seen=[]
  for tx in r["tx_completions"]:
   wire=bytes.fromhex(tx["wire_hex"])
   if tx["egress_port"]==2:
    seen.extend(f.l3_bytes for f in decode_sdio_tx_adma_aggregate(wire).frames)
   elif tx["egress_port"]==1:
    seen.extend(f.l3_bytes for f in decode_rndis_rx_aggregate(wire).frames)
  expected=[s.expected_dnat(p,str(ipaddress.IPv4Address(sc["flows"][0 if i<4 else 1]["lan_ip"])),sc["flows"][0 if i<4 else 1]["lan_port"]) for i,p in enumerate(pkts) if slow or i==4]
  assert sorted(seen)==sorted(expected)
  row=dict(opt=opt,slow_sdio=slow,usb_p99_us=r["dl_usb_e2e_p99_us"],yields=r["fw_counters"]["fw_sched_fsm_yields"],credit_stalls=r["fw_counters"]["fw_sdio_credit_stalls"],bytes_ok=True)
  rows.append(row);print(json.dumps(row),flush=True)
(O/"hol_summary.json").write_text(json.dumps(rows,indent=2))
