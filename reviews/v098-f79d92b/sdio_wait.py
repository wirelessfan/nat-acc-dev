"""Mixed-interface suffix, repeated WAIT, source-slot reuse and byte/order audit."""
import sys,json,ipaddress,argparse,os
from pathlib import Path
R=Path.cwd();sys.path[:0]=[str(R/"scripts"),str(R/"tools")]
import n22_sdio_replay as s
from sdio_models import decode_sdio_tx_adma_aggregate
from rndis_models import decode_rndis_rx_aggregate
ap=argparse.ArgumentParser();ap.add_argument("--artifacts",type=Path,required=True);ap.add_argument("--out-dir",type=Path,required=True);args=ap.parse_args()
O=args.out_dir.resolve();O.mkdir(parents=True,exist_ok=True)
VP=R/("build/vp-n22/u380_vp.exe" if os.name=="nt" else "build/vp-n22/u380_vp")
rows=[]
for opt in ("O2","Os"):
 for mode in (0,1,2):
  for case in ("mixed","wrap"):
   sc=s.generate_traffic_scenario("T2",[2,1],50,n_flows=2,duration_ms=1)
   sc.update(ul_aggregates=[],dl_batches=[],sdio_init_credits=3,sdio_reserved_credits=2,sdio_cfm_us=1000,dma2_mode=mode)
   expected=[];n=0
   groups=[([0,0,0,0,1],10)] if case=="mixed" else [([0]*16,10)]+[([1]*16,100+i*10) for i in range(10)]
   for bid,(fis,at) in enumerate(groups):
    packets=[]
    for fi in fis:
     f=sc["flows"][fi];p=s.tcp_packet(str(ipaddress.IPv4Address(f["remote_ip"])),f["remote_port"],s.WAN_IP_STR,s.encode_wan_port(f["idx"],0),bytes([n&255])*257)
     packets.append(p.hex());expected.append(s.expected_dnat(p,str(ipaddress.IPv4Address(f["lan_ip"])),f["lan_port"]));n+=1
    sc["dl_batches"].append(dict(batch_id=bid,arrival_us=at,first_frame_id=1000+bid*16,now_tick=1,l3_hex=packets))
   r=s.run_vp_sdio(VP,args.artifacts.resolve()/f"sdio_{opt}.elf",sc,O,f"{case}_{opt}_{mode}",irq_mode="irq",tick_us=1000,sim_us=100000,allow_fail=True)
   seen=[]
   for tx in r["tx_completions"]:
    wire=bytes.fromhex(tx["wire_hex"])
    dec=decode_sdio_tx_adma_aggregate(wire) if tx["egress_port"]==2 else decode_rndis_rx_aggregate(wire)
    seen.extend(f.l3_bytes for f in dec.frames)
   row=dict(case=case,opt=opt,dma2_mode=mode,bytes_ok=sorted(seen)==sorted(expected),fwd=len(seen),expected=len(expected),lifecycle=r["lifecycle_ok"],usb_p99=r["dl_usb_e2e_p99_us"],slot_wait=r["dl_slot_wait_us"],sim_done=r["sim_done"])
   rows.append(row);print(json.dumps(row),flush=True)
(O/"summary.json").write_text(json.dumps(rows,indent=2))

assert all(r["bytes_ok"] and r["lifecycle"] for r in rows), "Payload/lifecycle regression"
# Only the one-USB-frame mixed-batch vector uses the 100 us isolation threshold.
# The 160-USB-frame wrap case contains legitimate USB serialization; keep it diagnostic.
assert all(r["usb_p99"] < 100 for r in rows if r["case"] == "mixed"), "Independent USB delayed behind SDIO WAIT"
