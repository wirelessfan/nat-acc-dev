"""Product exact-byte pressure across short TCP/UDP, IP options, and DMA modes."""
import argparse
from collections import Counter
import ipaddress
import json
from pathlib import Path
import struct
import sys

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--repo-root',type=Path,required=True)
p.add_argument('--artifacts',type=Path,required=True)
p.add_argument('--vp-bin',type=Path,required=True)
p.add_argument('--out-dir',type=Path,required=True)
a=p.parse_args()
root=a.repo_root.resolve()/'u380_vp'
sys.path[:0]=[str(root/'scripts'),str(root/'tools')]
import n22_sdio_replay as r
from bidi_replay import ipv4_checksum
from n22_sdio_cmdq_verify import _decode_all_dl_l3

def dnat(packet,flow):
    b=bytearray(packet);ihl=(b[0]&15)*4
    b[8]-=1;b[16:20]=int(flow['lan_ip']).to_bytes(4,'big')
    b[ihl+2:ihl+4]=int(flow['lan_port']).to_bytes(2,'big')
    b[10:12]=b'\0\0';b[10:12]=ipv4_checksum(bytes(b[:ihl])).to_bytes(2,'big')
    off=ihl+(16 if b[9]==6 else 6)
    if b[9]==6 or int.from_bytes(b[off:off+2],'big'):
        b[off:off+2]=b'\0\0'
        pseudo=b[12:20]+struct.pack('!BBH',0,b[9],len(b)-ihl)
        checksum=ipv4_checksum(bytes(pseudo)+bytes(b[ihl:]))
        b[off:off+2]=(checksum or 0xffff).to_bytes(2,'big')
    return bytes(b)

out=a.out_dir.resolve();out.mkdir(parents=True,exist_ok=True)
rows=[]
for profile in ('natacc_target','natacc_cmdq','natacc_cmdq_dw'):
    for opt in ('O2','Os'):
        for mode in (0,1,2):
            sc=r.generate_traffic_scenario('T2',[1,2],50,n_flows=24,duration_ms=1)
            sc.update(ul_aggregates=[],dl_batches=[],static_rules=[],dma2_mode=mode)
            expected=[];pkts=[]
            for i,f in enumerate(sc['flows']):
                udp=i%2!=0;f['proto']=2 if udp else 1
                n=(0,1,2,7,19,23,24,25,31,63,65,257)[i%12]
                payload=bytes([i+1])*n
                build=r.udp_packet if udp else r.tcp_packet
                pkt=build(str(ipaddress.IPv4Address(f['remote_ip'])),f['remote_port'],r.WAN_IP_STR,r.encode_wan_port(f['idx'],0),payload)
                # Exercise options while keeping the L4 checksum inside the
                # existing product's 64-byte prefetch capacity (IHL <= 44).
                extra=(0,4,12,24)[(i//2)%4]
                if extra:
                    hdr=bytearray(pkt[:20]);hdr[0]=0x45+extra//4
                    hdr[2:4]=(len(pkt)+extra).to_bytes(2,'big');hdr[10:12]=b'\0\0'
                    hdr.extend(b'\x01'*extra)
                    hdr[10:12]=ipv4_checksum(bytes(hdr)).to_bytes(2,'big')
                    pkt=bytes(hdr)+pkt[20:]
                pkts.append(pkt.hex());expected.append((f['dst_port'],dnat(pkt,f)))
            for batch in range(2):
                sc['dl_batches'].append(dict(batch_id=batch,arrival_us=10+batch*80,
                    first_frame_id=100+batch*12,now_tick=1,l3_hex=pkts[batch*12:batch*12+12]))
            tag=f'{profile}_{opt}_{mode}'
            res=r.run_vp_sdio(a.vp_bin.resolve(),a.artifacts.resolve()/f'sdio_{opt}.elf',sc,out,tag,
                irq_mode='irq',tick_us=0,sim_us=60000,profile=profile,cmdq_copy_delay_us=300,allow_fail=True)
            seen=_decode_all_dl_l3(res)
            ok=res['sim_done'] and res['lifecycle_ok'] and res['dl_fwd_frames']==24 and Counter(seen)==Counter(expected)
            row=dict(profile=profile,opt=opt,mode=mode,sim_done=res['sim_done'],lifecycle_ok=res['lifecycle_ok'],
                forwarded=res['dl_fwd_frames'],bytes_ok=Counter(seen)==Counter(expected),peak_ctx=res['fw_counters']['fw_cmdq_peak_ctx'],ok=bool(ok))
            rows.append(row);print(json.dumps(row),flush=True)
(out/'summary.json').write_text(json.dumps(rows,indent=2)+'\n',encoding='utf-8')
raise SystemExit(any(not row['ok'] for row in rows))
