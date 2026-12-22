window.NAT_TRACE = {
  "meta": {
    "source": "nat_demo.c / nat_dataplane_spec_v06_3.h",
    "case_list": [
      "show clients",
      "show cache",
      "ul 192.168.100.10 49152 8.8.8.8 53 udp",
      "dl 43728 8.8.8.8 53 udp",
      "ul 192.168.100.10 60000 1.1.1.1 443 tcp",
      "dl 43728 1.1.1.1 53 udp",
      "ul 192.168.100.10 3643 198.18.1.221 443 tcp",
      "ul 192.168.100.40 54000 203.0.113.9 8080 tcp",
      "ul 192.168.100.30 51000 114.114.114.114 80 tcp",
      "dl 34712 203.0.113.9 8080 tcp",
      "quit"
    ],
    "generated_by": "export_trace.py"
  },
  "init": {
    "clients": [
      {
        "idx": 0,
        "lan_ip": "192.168.100.10",
        "gen": 1,
        "flags": "0x01",
        "mac": "00:00:00:00:00:50"
      },
      {
        "idx": 1,
        "lan_ip": "192.168.100.20",
        "gen": 1,
        "flags": "0x01",
        "mac": "00:00:00:00:00:51"
      },
      {
        "idx": 2,
        "lan_ip": "192.168.100.30",
        "gen": 1,
        "flags": "0x01",
        "mac": "00:00:00:00:00:52"
      },
      {
        "idx": 3,
        "lan_ip": "192.168.100.40",
        "gen": 1,
        "flags": "0x01",
        "mac": "00:00:00:00:00:53"
      }
    ],
    "flows": [
      {
        "idx": 3,
        "wan_port": 43728,
        "client": 0,
        "client_gen": 1,
        "remote_ip": "8.8.8.8",
        "remote_port": 53,
        "lan_port": 49152,
        "proto": "UDP",
        "ul_hash_key": "0x083D080A",
        "next": 65535
      },
      {
        "idx": 17,
        "wan_port": 38456,
        "client": 1,
        "client_gen": 1,
        "remote_ip": "1.1.1.1",
        "remote_port": 443,
        "lan_port": 52000,
        "proto": "TCP",
        "ul_hash_key": "0x00BA0100",
        "next": 65535
      },
      {
        "idx": 42,
        "wan_port": 39812,
        "client": 2,
        "client_gen": 1,
        "remote_ip": "114.114.114.114",
        "remote_port": 80,
        "lan_port": 51000,
        "proto": "TCP",
        "ul_hash_key": "0x72227273",
        "next": 65535
      },
      {
        "idx": 100,
        "wan_port": 59356,
        "client": 0,
        "client_gen": 1,
        "remote_ip": "8.8.4.4",
        "remote_port": 53,
        "lan_port": 49153,
        "proto": "UDP",
        "ul_hash_key": "0x083D0406",
        "next": 65535
      },
      {
        "idx": 200,
        "wan_port": 46124,
        "client": 0,
        "client_gen": 1,
        "remote_ip": "198.18.5.254",
        "remote_port": 443,
        "lan_port": 1242,
        "proto": "TCP",
        "ul_hash_key": "0xC7A905FF",
        "next": 204
      },
      {
        "idx": 201,
        "wan_port": 55960,
        "client": 0,
        "client_gen": 1,
        "remote_ip": "198.18.13.179",
        "remote_port": 443,
        "lan_port": 1545,
        "proto": "TCP",
        "ul_hash_key": "0xC7A90DB2",
        "next": 65535
      },
      {
        "idx": 202,
        "wan_port": 58116,
        "client": 0,
        "client_gen": 1,
        "remote_ip": "198.18.2.223",
        "remote_port": 443,
        "lan_port": 2537,
        "proto": "TCP",
        "ul_hash_key": "0xC7A902DE",
        "next": 65535
      },
      {
        "idx": 203,
        "wan_port": 34928,
        "client": 0,
        "client_gen": 1,
        "remote_ip": "198.18.9.218",
        "remote_port": 443,
        "lan_port": 2863,
        "proto": "TCP",
        "ul_hash_key": "0xC7A909DB",
        "next": 65535
      },
      {
        "idx": 204,
        "wan_port": 57084,
        "client": 0,
        "client_gen": 1,
        "remote_ip": "198.18.1.221",
        "remote_port": 443,
        "lan_port": 3643,
        "proto": "TCP",
        "ul_hash_key": "0xC7A901DC",
        "next": 65535
      },
      {
        "idx": 512,
        "wan_port": 48780,
        "client": 1,
        "client_gen": 1,
        "remote_ip": "9.9.9.9",
        "remote_port": 53,
        "lan_port": 52100,
        "proto": "UDP",
        "ul_hash_key": "0x093C090B",
        "next": 65535
      },
      {
        "idx": 777,
        "wan_port": 34712,
        "client": 3,
        "client_gen": 1,
        "remote_ip": "203.0.113.9",
        "remote_port": 8080,
        "lan_port": 53000,
        "proto": "TCP",
        "ul_hash_key": "0xD4907108",
        "next": 65535
      },
      {
        "idx": 900,
        "wan_port": 60764,
        "client": 2,
        "client_gen": 1,
        "remote_ip": "151.101.1.1",
        "remote_port": 443,
        "lan_port": 51100,
        "proto": "TCP",
        "ul_hash_key": "0x96DE0100",
        "next": 65535
      }
    ],
    "cache": [
      {
        "set": 0,
        "gen": 7,
        "ref": "0x01",
        "ways": [
          {
            "way": 0,
            "idx": 512,
            "gen": 7
          }
        ]
      },
      {
        "set": 1,
        "gen": 7,
        "ref": "0x01",
        "ways": [
          {
            "way": 0,
            "idx": 17,
            "gen": 7
          }
        ]
      },
      {
        "set": 2,
        "gen": 7,
        "ref": "0x00",
        "ways": []
      },
      {
        "set": 3,
        "gen": 7,
        "ref": "0x01",
        "ways": [
          {
            "way": 0,
            "idx": 3,
            "gen": 7
          }
        ]
      },
      {
        "set": 4,
        "gen": 7,
        "ref": "0x01",
        "ways": [
          {
            "way": 0,
            "idx": 100,
            "gen": 7
          }
        ]
      },
      {
        "set": 5,
        "gen": 7,
        "ref": "0x00",
        "ways": []
      },
      {
        "set": 6,
        "gen": 7,
        "ref": "0x00",
        "ways": []
      },
      {
        "set": 7,
        "gen": 7,
        "ref": "0x00",
        "ways": []
      }
    ],
    "constants": {
      "max_flows": 8192,
      "hot_entry_bytes": 32,
      "wan_port_base": 32768,
      "perm_a": 2653,
      "perm_a_inv": 6645,
      "perm_b": "0x15A3",
      "ul_buckets": 4096,
      "cache_cfg": "8x4 (demo)"
    }
  },
  "packets": [
    {
      "id": 1,
      "dir": "UL",
      "title": "192.168.100.10:49152 -> 8.8.8.8:53 UDP",
      "steps": [
        {
          "n": 1,
          "text": "解析五元组 sip=192.168.100.10 sp=49152 dip=8.8.8.8 dp=53 proto=UDP(flags编码=2)",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "Client 表 [SRAM 0xC000] idx=0 : LAN=192.168.100.10 gen=1 flags=Valid  HIT",
          "node": "client",
          "badge": "HIT",
          "refs": {
            "client": 0
          }
        },
        {
          "n": 3,
          "text": "UL 2-Choice 索引 [SRAM 0x4000] : bucket1628.way0 (tag16=0x0808) -> HIT (entry_idx=3)",
          "node": "ulindex",
          "badge": "HIT",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628
          }
        },
        {
          "n": 4,
          "text": "SoA 软件缓存 [DLM 0x200] : set3 way0 tag=3 gen=7  HIT (1-cycle)",
          "node": "cache",
          "badge": "HIT",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628,
            "cache_set": 3
          }
        },
        {
          "n": 5,
          "text": "热表读取 : 命中缓存，无需 DMA1 访问 HyperRAM",
          "node": "cache",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628,
            "cache_set": 3
          }
        },
        {
          "n": 6,
          "text": "校验 : flags=0x0B(Valid=1 Est=1 Proto=UDP) client_gen=1/1 port_gen=0 set_inv_gen[3]=7",
          "node": "verify",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628,
            "cache_set": 3
          }
        },
        {
          "n": 7,
          "text": "改写 : src_ip 192.168.100.10 -> 10.0.0.5 (WAN)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628,
            "cache_set": 3
          }
        },
        {
          "n": 8,
          "text": "改写 : src_port 49152 -> 43728 = 32768 + (perm13(3)=2740 <<2 | gen0)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628,
            "cache_set": 3
          }
        },
        {
          "n": 9,
          "text": "校验和 : IP.csum 0x1234 -> 0x1A41 (RFC1624 增量示意，TTL-1 折叠)",
          "node": "csum",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628,
            "cache_set": 3
          }
        },
        {
          "n": 10,
          "text": "影响的表 : hot[3].lan_port=49152(保持) FLT[3]=1000 cache.ref_mask[3]=0x01",
          "node": "update",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 3,
            "bucket": 1628,
            "cache_set": 3
          }
        }
      ],
      "outcome": "出口：蜂窝 DTD（纯 L3 载荷）"
    },
    {
      "id": 2,
      "dir": "DL",
      "title": "8.8.8.8:53 -> WAN:43728  UDP",
      "steps": [
        {
          "n": 1,
          "text": "解析 : wan_port=43728 remote=8.8.8.8:53",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "0-哈希反解 : off=10960 -> gen=0, enc=2740 -> perm13_inv(2740) -> idx=3",
          "node": "perm",
          "badge": "",
          "refs": {
            "flow": 3
          }
        },
        {
          "n": 3,
          "text": "SoA 软件缓存 [DLM 0x200] : set3 way0  HIT (1-cycle)",
          "node": "cache",
          "badge": "HIT",
          "refs": {
            "flow": 3,
            "cache_set": 3
          }
        },
        {
          "n": 4,
          "text": "校验 : Valid=1 port_gen 0/0 client_gen 1/1 remote 8.8.8.8:53 UDP",
          "node": "verify",
          "badge": "",
          "refs": {
            "flow": 3,
            "cache_set": 3
          }
        },
        {
          "n": 5,
          "text": "Client 表 [SRAM 0xC000] idx=0 : LAN=192.168.100.10 dst_port=0",
          "node": "client",
          "badge": "",
          "refs": {
            "flow": 3,
            "cache_set": 3,
            "client": 0
          }
        },
        {
          "n": 6,
          "text": "改写 : dst_ip 10.0.0.5 -> 192.168.100.10 (LAN), dst_port 43728 -> 49152 (hot.lan_port)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "flow": 3,
            "cache_set": 3,
            "client": 0
          }
        },
        {
          "n": 7,
          "text": "影响的表 : hot[3] FLT[3]=1000 cache.ref_mask[3]=0x01",
          "node": "update",
          "badge": "",
          "refs": {
            "flow": 3,
            "cache_set": 3,
            "client": 0
          }
        }
      ],
      "outcome": "出口：USB RNDIS / SDIO Wi-Fi"
    },
    {
      "id": 3,
      "dir": "UL",
      "title": "192.168.100.10:60000 -> 1.1.1.1:443 TCP",
      "steps": [
        {
          "n": 1,
          "text": "解析五元组 sip=192.168.100.10 sp=60000 dip=1.1.1.1 dp=443 proto=TCP(flags编码=1)",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "Client 表 [SRAM 0xC000] idx=0 : LAN=192.168.100.10 gen=1 flags=Valid  HIT",
          "node": "client",
          "badge": "HIT",
          "refs": {
            "client": 0
          }
        },
        {
          "n": 3,
          "text": "UL 2-Choice 索引 [SRAM 0x4000] : 2 桶 4 槽均未命中 (tag16=0x0101) -> MISS",
          "node": "ulindex",
          "badge": "MISS",
          "refs": {
            "client": 0
          }
        },
        {
          "n": 4,
          "text": "新流 -> PUNT Core0 建表（32B热表 + 2-Choice 槽/溢出链 + set_inv_gen++）",
          "node": "punt",
          "badge": "CREATE",
          "refs": {
            "client": 0
          }
        },
        {
          "n": 5,
          "text": "建流完成 idx=0, 分配外网端口 54924",
          "node": "punt",
          "badge": "CREATE",
          "refs": {
            "client": 0,
            "flow": 0
          }
        },
        {
          "n": 6,
          "text": "SoA 软件缓存 [DLM 0x200] : set0 MISS",
          "node": "cache",
          "badge": "MISS",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        },
        {
          "n": 7,
          "text": "DMA1 CMD COPY [QoS=12] : 读 HyperRAM[0x40000000 + 0*32] -> DLM 结果槽",
          "node": "dma1",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        },
        {
          "n": 8,
          "text": "DMA1 RSP 回收 : 32B 表项落 DLM，回填 SoA 缓存",
          "node": "dma1",
          "badge": "REFILL",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        },
        {
          "n": 9,
          "text": "校验 : flags=0x07(Valid=1 Est=1 Proto=TCP) client_gen=1/1 port_gen=0 set_inv_gen[0]=8",
          "node": "verify",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        },
        {
          "n": 10,
          "text": "改写 : src_ip 192.168.100.10 -> 10.0.0.5 (WAN)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        },
        {
          "n": 11,
          "text": "改写 : src_port 60000 -> 54924 = 32768 + (perm13(0)=5539 <<2 | gen0)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        },
        {
          "n": 12,
          "text": "校验和 : IP.csum 0x1234 -> 0x1338 (RFC1624 增量示意，TTL-1 折叠)",
          "node": "csum",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        },
        {
          "n": 13,
          "text": "影响的表 : hot[0].lan_port=60000(保持) FLT[0]=1000 cache.ref_mask[0]=0x01",
          "node": "update",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 0,
            "cache_set": 0
          }
        }
      ],
      "outcome": "出口：蜂窝 DTD（纯 L3 载荷）"
    },
    {
      "id": 4,
      "dir": "DL",
      "title": "1.1.1.1:53 -> WAN:43728  UDP",
      "steps": [
        {
          "n": 1,
          "text": "解析 : wan_port=43728 remote=1.1.1.1:53",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "0-哈希反解 : off=10960 -> gen=0, enc=2740 -> perm13_inv(2740) -> idx=3",
          "node": "perm",
          "badge": "",
          "refs": {
            "flow": 3
          }
        },
        {
          "n": 3,
          "text": "SoA 软件缓存 [DLM 0x200] : set3 way0  HIT (1-cycle)",
          "node": "cache",
          "badge": "HIT",
          "refs": {
            "flow": 3,
            "cache_set": 3
          }
        },
        {
          "n": 4,
          "text": "校验 : Valid=1 port_gen 0/0 client_gen 1/1 remote 8.8.8.8:53 UDP",
          "node": "verify",
          "badge": "",
          "refs": {
            "flow": 3,
            "cache_set": 3
          }
        },
        {
          "n": 5,
          "text": "校验失败 : 按 Miss/丢弃处理（防端口复用串流）",
          "node": "verify",
          "badge": "FAIL",
          "refs": {
            "flow": 3,
            "cache_set": 3
          }
        }
      ],
      "outcome": ""
    },
    {
      "id": 5,
      "dir": "UL",
      "title": "192.168.100.10:3643 -> 198.18.1.221:443 TCP",
      "steps": [
        {
          "n": 1,
          "text": "解析五元组 sip=192.168.100.10 sp=3643 dip=198.18.1.221 dp=443 proto=TCP(flags编码=1)",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "Client 表 [SRAM 0xC000] idx=0 : LAN=192.168.100.10 gen=1 flags=Valid  HIT",
          "node": "client",
          "badge": "HIT",
          "refs": {
            "client": 0
          }
        },
        {
          "n": 3,
          "text": "UL 2-Choice [SRAM 0x4000] : 4 槽全满 -> h0.slot[0] OVERFLOW 置位，沿 next_idx 片外链追 2 跳 -> entry_idx=204  HIT",
          "node": "ulindex",
          "badge": "HIT",
          "refs": {
            "client": 0,
            "flow": 204
          }
        },
        {
          "n": 4,
          "text": "SoA 软件缓存 [DLM 0x200] : set4 MISS",
          "node": "cache",
          "badge": "MISS",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        },
        {
          "n": 5,
          "text": "DMA1 CMD COPY [QoS=12] : 读 HyperRAM[0x40000000 + 204*32] -> DLM 结果槽",
          "node": "dma1",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        },
        {
          "n": 6,
          "text": "DMA1 RSP 回收 : 32B 表项落 DLM，回填 SoA 缓存",
          "node": "dma1",
          "badge": "REFILL",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        },
        {
          "n": 7,
          "text": "校验 : flags=0x07(Valid=1 Est=1 Proto=TCP) client_gen=1/1 port_gen=0 set_inv_gen[4]=7",
          "node": "verify",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        },
        {
          "n": 8,
          "text": "改写 : src_ip 192.168.100.10 -> 10.0.0.5 (WAN)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        },
        {
          "n": 9,
          "text": "改写 : src_port 3643 -> 57084 = 32768 + (perm13(204)=6079 <<2 | gen0)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        },
        {
          "n": 10,
          "text": "校验和 : IP.csum 0x1234 -> 0x140C (RFC1624 增量示意，TTL-1 折叠)",
          "node": "csum",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        },
        {
          "n": 11,
          "text": "影响的表 : hot[204].lan_port=3643(保持) FLT[204]=1000 cache.ref_mask[4]=0x01",
          "node": "update",
          "badge": "",
          "refs": {
            "client": 0,
            "flow": 204,
            "cache_set": 4
          }
        }
      ],
      "outcome": "出口：蜂窝 DTD（纯 L3 载荷）"
    },
    {
      "id": 6,
      "dir": "UL",
      "title": "192.168.100.40:54000 -> 203.0.113.9:8080 TCP",
      "steps": [
        {
          "n": 1,
          "text": "解析五元组 sip=192.168.100.40 sp=54000 dip=203.0.113.9 dp=8080 proto=TCP(flags编码=1)",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "Client 表 [SRAM 0xC000] idx=3 : LAN=192.168.100.40 gen=1 flags=Valid  HIT",
          "node": "client",
          "badge": "HIT",
          "refs": {
            "client": 3
          }
        },
        {
          "n": 3,
          "text": "UL 2-Choice 索引 [SRAM 0x4000] : 2 桶 4 槽均未命中 (tag16=0xCB00) -> MISS",
          "node": "ulindex",
          "badge": "MISS",
          "refs": {
            "client": 3
          }
        },
        {
          "n": 4,
          "text": "新流 -> PUNT Core0 建表（32B热表 + 2-Choice 槽/溢出链 + set_inv_gen++）",
          "node": "punt",
          "badge": "CREATE",
          "refs": {
            "client": 3
          }
        },
        {
          "n": 5,
          "text": "建流完成 idx=1, 分配外网端口 65528",
          "node": "punt",
          "badge": "CREATE",
          "refs": {
            "client": 3,
            "flow": 1
          }
        },
        {
          "n": 6,
          "text": "SoA 软件缓存 [DLM 0x200] : set1 MISS",
          "node": "cache",
          "badge": "MISS",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        },
        {
          "n": 7,
          "text": "DMA1 CMD COPY [QoS=12] : 读 HyperRAM[0x40000000 + 1*32] -> DLM 结果槽",
          "node": "dma1",
          "badge": "",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        },
        {
          "n": 8,
          "text": "DMA1 RSP 回收 : 32B 表项落 DLM，回填 SoA 缓存",
          "node": "dma1",
          "badge": "REFILL",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        },
        {
          "n": 9,
          "text": "校验 : flags=0x07(Valid=1 Est=1 Proto=TCP) client_gen=1/1 port_gen=0 set_inv_gen[1]=8",
          "node": "verify",
          "badge": "",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        },
        {
          "n": 10,
          "text": "改写 : src_ip 192.168.100.40 -> 10.0.0.5 (WAN)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        },
        {
          "n": 11,
          "text": "改写 : src_port 54000 -> 65528 = 32768 + (perm13(1)=8190 <<2 | gen0)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        },
        {
          "n": 12,
          "text": "校验和 : IP.csum 0x1234 -> 0x8340 (RFC1624 增量示意，TTL-1 折叠)",
          "node": "csum",
          "badge": "",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        },
        {
          "n": 13,
          "text": "影响的表 : hot[1].lan_port=54000(保持) FLT[1]=1000 cache.ref_mask[1]=0x01",
          "node": "update",
          "badge": "",
          "refs": {
            "client": 3,
            "flow": 1,
            "cache_set": 1
          }
        }
      ],
      "outcome": "出口：蜂窝 DTD（纯 L3 载荷）"
    },
    {
      "id": 7,
      "dir": "UL",
      "title": "192.168.100.30:51000 -> 114.114.114.114:80 TCP",
      "steps": [
        {
          "n": 1,
          "text": "解析五元组 sip=192.168.100.30 sp=51000 dip=114.114.114.114 dp=80 proto=TCP(flags编码=1)",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "Client 表 [SRAM 0xC000] idx=2 : LAN=192.168.100.30 gen=1 flags=Valid  HIT",
          "node": "client",
          "badge": "HIT",
          "refs": {
            "client": 2
          }
        },
        {
          "n": 3,
          "text": "UL 2-Choice 索引 [SRAM 0x4000] : bucket13.way0 (tag16=0x7272) -> HIT (entry_idx=42)",
          "node": "ulindex",
          "badge": "HIT",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13
          }
        },
        {
          "n": 4,
          "text": "SoA 软件缓存 [DLM 0x200] : set2 MISS",
          "node": "cache",
          "badge": "MISS",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        },
        {
          "n": 5,
          "text": "DMA1 CMD COPY [QoS=12] : 读 HyperRAM[0x40000000 + 42*32] -> DLM 结果槽",
          "node": "dma1",
          "badge": "",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        },
        {
          "n": 6,
          "text": "DMA1 RSP 回收 : 32B 表项落 DLM，回填 SoA 缓存",
          "node": "dma1",
          "badge": "REFILL",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        },
        {
          "n": 7,
          "text": "校验 : flags=0x07(Valid=1 Est=1 Proto=TCP) client_gen=1/1 port_gen=0 set_inv_gen[2]=7",
          "node": "verify",
          "badge": "",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        },
        {
          "n": 8,
          "text": "改写 : src_ip 192.168.100.30 -> 10.0.0.5 (WAN)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        },
        {
          "n": 9,
          "text": "改写 : src_port 51000 -> 39812 = 32768 + (perm13(42)=1761 <<2 | gen0)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        },
        {
          "n": 10,
          "text": "校验和 : IP.csum 0x1234 -> 0x84AB (RFC1624 增量示意，TTL-1 折叠)",
          "node": "csum",
          "badge": "",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        },
        {
          "n": 11,
          "text": "影响的表 : hot[42].lan_port=51000(保持) FLT[42]=1000 cache.ref_mask[2]=0x01",
          "node": "update",
          "badge": "",
          "refs": {
            "client": 2,
            "flow": 42,
            "bucket": 13,
            "cache_set": 2
          }
        }
      ],
      "outcome": "出口：蜂窝 DTD（纯 L3 载荷）"
    },
    {
      "id": 8,
      "dir": "DL",
      "title": "203.0.113.9:8080 -> WAN:34712  TCP",
      "steps": [
        {
          "n": 1,
          "text": "解析 : wan_port=34712 remote=203.0.113.9:8080",
          "node": "parse",
          "badge": "",
          "refs": {}
        },
        {
          "n": 2,
          "text": "0-哈希反解 : off=1944 -> gen=0, enc=486 -> perm13_inv(486) -> idx=777",
          "node": "perm",
          "badge": "",
          "refs": {
            "flow": 777
          }
        },
        {
          "n": 3,
          "text": "SoA 软件缓存 [DLM 0x200] : set1 MISS",
          "node": "cache",
          "badge": "MISS",
          "refs": {
            "flow": 777,
            "cache_set": 1
          }
        },
        {
          "n": 4,
          "text": "DMA1 CMD COPY : 读 HyperRAM 32B -> DLM 结果槽；回填缓存",
          "node": "dma1",
          "badge": "REFILL",
          "refs": {
            "flow": 777,
            "cache_set": 1
          }
        },
        {
          "n": 5,
          "text": "校验 : Valid=1 port_gen 0/0 client_gen 1/1 remote 203.0.113.9:8080 TCP",
          "node": "verify",
          "badge": "",
          "refs": {
            "flow": 777,
            "cache_set": 1
          }
        },
        {
          "n": 6,
          "text": "Client 表 [SRAM 0xC000] idx=3 : LAN=192.168.100.40 dst_port=0",
          "node": "client",
          "badge": "",
          "refs": {
            "flow": 777,
            "cache_set": 1,
            "client": 3
          }
        },
        {
          "n": 7,
          "text": "改写 : dst_ip 10.0.0.5 -> 192.168.100.40 (LAN), dst_port 34712 -> 53000 (hot.lan_port)",
          "node": "rewrite",
          "badge": "",
          "refs": {
            "flow": 777,
            "cache_set": 1,
            "client": 3
          }
        },
        {
          "n": 8,
          "text": "影响的表 : hot[777] FLT[777]=1000 cache.ref_mask[1]=0x01",
          "node": "update",
          "badge": "",
          "refs": {
            "flow": 777,
            "cache_set": 1,
            "client": 3
          }
        }
      ],
      "outcome": "出口：USB RNDIS / SDIO Wi-Fi"
    }
  ]
};
