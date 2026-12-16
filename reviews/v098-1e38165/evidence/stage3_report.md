# V0.9.8 Stage 3 Evaluation Report

- **Git HEAD**: `1e38165f5fb0ebe680994e2b6968abf3755adb1e` (`HEAD`, dirty=True)
- **Host**: `Windows-11-10.0.26200-SP0` (AMD64)
- **Compiler**: `riscv32-elf-gcc.gnu.exe (2026-03-22_nds32le-elf-mculib-v5e-51225d7bd) 14.2.0`
- **VP Binary SHA256**: `7ee76fb91636f762...`
- **Trace Enabled**: `False`

## Gate G7 ELF Budget Audit (64 KiB ILM / 64 KiB DLM)

| Opt | ELF SHA256 (16B) | ILM Used (B) | ILM Free (B) | DLM Static (B) | Stack Headroom (B) | Gate G7 |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| `-O2` | `96fcee985548ab61` | 63076 | 2460 | 14676 | 9888 | PASS |
| `-Os` | `3f3843f5cdb8059d` | 38624 | 26912 | 14676 | 9888 | PASS |

## 3-Way Same-Traffic Summary

| Case | Group | Opt | Profile | Egress Mbps | Offered Mbps | TailStretch | Headroom % | Cyc/Frm (NAT/DMA/Sched) | SW Hit% | DL P99 µs | USB P99 µs | SDIO P99 µs | Status |
| --- | --- | --- | --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | --- |
| `t1_delay_ack` | normal_load | `-O2` | `natacc_target` | 326.06 | 220.8 | 1.01x | 33.9 | 3234 (554/576/1638) | 96.8 | 238.3 | 237.5 | 235.7 | PASS |
| `t1_delay_ack` | normal_load | `-O2` | `natacc_cmdq` | 326.05 | 220.8 | 1.01x | 32.4 | 3306 (587/573/1677) | 96.8 | 250.8 | 248.3 | 250.8 | PASS |
| `t1_delay_ack` | normal_load | `-O2` | `natacc_cmdq_dw` | 325.95 | 220.8 | 1.02x | 26.4 | 3600 (587/1032/1515) | 96.8 | 263.5 | 261.6 | 263.5 | PASS |
| `t1_delay_ack` | normal_load | `-Os` | `natacc_target` | 325.98 | 220.8 | 1.02x | 22.3 | 3801 (571/692/1978) | 96.8 | 246.7 | 246.7 | 244.7 | PASS |
| `t1_delay_ack` | normal_load | `-Os` | `natacc_cmdq` | 325.98 | 220.8 | 1.02x | 21.8 | 3828 (607/688/1969) | 96.8 | 263.8 | 261.5 | 263.5 | PASS |
| `t1_delay_ack` | normal_load | `-Os` | `natacc_cmdq_dw` | 325.86 | 220.8 | 1.02x | 15.4 | 4141 (607/1217/1752) | 96.8 | 278.1 | 274.8 | 290.6 | PASS |
| `t1_per_pkt_ack` | normal_load | `-O2` | `natacc_target` | 327.29 | 221.8 | 1.02x | 25.4 | 2726 (564/531/1236) | 97.6 | 239.0 | 239.1 | 235.2 | PASS |
| `t1_per_pkt_ack` | normal_load | `-O2` | `natacc_cmdq` | 327.29 | 221.8 | 1.02x | 25.1 | 2736 (585/529/1220) | 97.3 | 240.9 | 244.4 | 235.7 | PASS |
| `t1_per_pkt_ack` | normal_load | `-O2` | `natacc_cmdq_dw` | 327.05 | 221.8 | 1.02x | 15.6 | 3085 (585/958/1139) | 97.3 | 257.7 | 260.9 | 256.4 | PASS |
| `t1_per_pkt_ack` | normal_load | `-Os` | `natacc_target` | 327.03 | 221.8 | 1.02x | 14.7 | 3118 (572/653/1408) | 97.6 | 246.2 | 246.8 | 245.2 | PASS |
| `t1_per_pkt_ack` | normal_load | `-Os` | `natacc_cmdq` | 326.99 | 221.8 | 1.02x | 13.8 | 3151 (595/652/1410) | 97.3 | 246.9 | 249.9 | 245.2 | PASS |
| `t1_per_pkt_ack` | normal_load | `-Os` | `natacc_cmdq_dw` | 326.37 | 221.8 | 1.02x | 6.2 | 3436 (601/1139/1194) | 97.3 | 265.7 | 265.7 | 263.6 | PASS |
| `t2_mixed_4u32f` | normal_load | `-O2` | `natacc_target` | 174.63 | 100.8 | 1.01x | 38.6 | 4450 (557/622/2644) | 90.4 | 126.0 | 116.1 | 126.0 | PASS |
| `t2_mixed_4u32f` | normal_load | `-O2` | `natacc_cmdq` | 174.62 | 100.8 | 1.01x | 38.1 | 4487 (648/611/2594) | 90.4 | 128.3 | 126.7 | 133.3 | PASS |
| `t2_mixed_4u32f` | normal_load | `-O2` | `natacc_cmdq_dw` | 174.55 | 100.8 | 1.01x | 28.7 | 5170 (648/1159/2733) | 90.4 | 146.3 | 138.2 | 156.5 | PASS |
| `t2_mixed_4u32f` | normal_load | `-Os` | `natacc_target` | 174.56 | 100.8 | 1.01x | 24.4 | 5476 (581/747/3399) | 90.4 | 126.0 | 116.1 | 146.3 | PASS |
| `t2_mixed_4u32f` | normal_load | `-Os` | `natacc_cmdq` | 174.56 | 100.8 | 1.01x | 24.8 | 5452 (681/735/3276) | 90.4 | 146.3 | 139.2 | 156.5 | PASS |
| `t2_mixed_4u32f` | normal_load | `-Os` | `natacc_cmdq_dw` | 174.83 | 100.8 | 1.01x | 19.9 | 5794 (681/1358/2997) | 90.4 | 156.5 | 151.2 | 159.3 | PASS |
| `t3_mixed_16u128f` | normal_load | `-O2` | `natacc_target` | 129.47 | 80.5 | 1.02x | 54.5 | 4475 (602/672/2578) | 47.8 | 211.9 | 201.8 | 221.7 | PASS |
| `t3_mixed_16u128f` | normal_load | `-O2` | `natacc_cmdq` | 129.47 | 80.5 | 1.01x | 48.4 | 5084 (1108/597/2735) | 47.8 | 241.9 | 231.8 | 241.9 | PASS |
| `t3_mixed_16u128f` | normal_load | `-O2` | `natacc_cmdq_dw` | 129.46 | 80.5 | 1.02x | 41.0 | 5805 (1108/1196/2854) | 47.8 | 262.8 | 262.8 | 262.2 | PASS |
| `t3_mixed_16u128f` | normal_load | `-Os` | `natacc_target` | 129.45 | 80.5 | 1.02x | 48.1 | 5107 (662/799/2907) | 47.8 | 221.4 | 208.8 | 221.7 | PASS |
| `t3_mixed_16u128f` | normal_load | `-Os` | `natacc_cmdq` | 129.45 | 80.5 | 1.02x | 36.2 | 6286 (1218/722/3575) | 47.8 | 262.8 | 262.8 | 262.2 | PASS |
| `t3_mixed_16u128f` | normal_load | `-Os` | `natacc_cmdq_dw` | 129.44 | 80.5 | 1.02x | 28.6 | 7030 (1218/1371/3676) | 47.8 | 286.9 | 286.9 | 285.2 | PASS |
| `t4_297b_125us` | normal_load | `-O2` | `natacc_target` | 283.97 | 221.2 | 1.17x | 1.2 | 1641 (519/534/301) | 98.1 | 591.8 | 0.0 | 591.8 | PASS |
| `t4_297b_125us` | normal_load | `-O2` | `natacc_cmdq` | 281.77 | 221.2 | 1.18x | 1.2 | 1654 (542/514/310) | 98.1 | 514.9 | 0.0 | 514.9 | PASS |
| `t4_297b_125us` | normal_load | `-O2` | `natacc_cmdq_dw` | 255.09 | 221.2 | 1.30x | 1.1 | 1831 (542/680/325) | 98.1 | 503.6 | 0.0 | 503.6 | PASS |
| `t4_297b_125us` | normal_load | `-Os` | `natacc_target` | 255.61 | 221.2 | 1.30x | 1.1 | 1827 (551/618/334) | 98.1 | 429.1 | 0.0 | 429.1 | PASS |
| `t4_297b_125us` | normal_load | `-Os` | `natacc_cmdq` | 246.14 | 221.2 | 1.35x | 1.0 | 1899 (576/632/358) | 98.1 | 564.3 | 0.0 | 564.3 | PASS |
| `t4_297b_125us` | normal_load | `-Os` | `natacc_cmdq_dw` | 228.94 | 221.2 | 1.45x | 1.0 | 2044 (576/742/394) | 98.1 | 566.3 | 0.0 | 566.3 | PASS |
| `t4_256f_miss` | normal_load | `-O2` | `natacc_target` | 239.12 | 222.4 | 1.40x | 0.8 | 1954 (578/521/491) | 53.9 | 288.9 | 112.3 | 288.9 | PASS |
| `t4_256f_miss` | normal_load | `-O2` | `natacc_cmdq` | 170.79 | 222.4 | 1.95x | 0.6 | 2747 (1058/520/741) | 53.9 | 2124.6 | 2050.2 | 2124.6 | PASS |
| `t4_256f_miss` | normal_load | `-O2` | `natacc_cmdq_dw` | 148.25 | 222.4 | 2.25x | 0.1 | 3184 (1058/972/714) | 53.9 | 3008.1 | 2941.7 | 3008.1 | PASS |
| `t4_256f_miss` | normal_load | `-Os` | `natacc_target` | 204.89 | 222.4 | 1.63x | 0.1 | 2298 (640/676/542) | 53.9 | 576.9 | 523.0 | 576.9 | PASS |
| `t4_256f_miss` | normal_load | `-Os` | `natacc_cmdq` | 142.82 | 222.4 | 2.34x | 0.1 | 3306 (1171/681/921) | 53.9 | 3369.9 | 3316.0 | 3369.9 | PASS |
| `t4_256f_miss` | normal_load | `-Os` | `natacc_cmdq_dw` | 126.01 | 222.4 | 2.65x | 0.1 | 3750 (1171/1155/883) | 53.9 | 4525.6 | 4425.2 | 4525.6 | PASS |
| `topo_pure_l3` | topology | `-O2` | `natacc_target` | 175.52 | 100.5 | 1.00x | 45.2 | 3961 (557/472/2536) | 90.4 | 151.8 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-O2` | `natacc_cmdq` | 175.52 | 100.5 | 1.00x | 43.9 | 4061 (630/470/2564) | 90.4 | 171.8 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-O2` | `natacc_cmdq_dw` | 175.45 | 100.5 | 1.00x | 42.7 | 4147 (630/859/2262) | 90.4 | 182.3 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-Os` | `natacc_target` | 175.47 | 100.5 | 1.00x | 38.8 | 4425 (581/572/2806) | 90.4 | 157.8 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-Os` | `natacc_cmdq` | 175.47 | 100.5 | 1.00x | 35.0 | 4699 (662/566/3008) | 90.4 | 184.3 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-Os` | `natacc_cmdq_dw` | 175.38 | 100.5 | 1.00x | 30.6 | 5022 (662/1011/2885) | 90.4 | 196.8 | 0.0 | 0.0 | PASS |
| `topo_usb_only` | topology | `-O2` | `natacc_target` | 173.76 | 100.8 | 1.02x | 46.0 | 3931 (557/533/2391) | 90.4 | 236.6 | 236.6 | 0.0 | PASS |
| `topo_usb_only` | topology | `-O2` | `natacc_cmdq` | 173.76 | 100.8 | 1.02x | 47.4 | 3830 (648/523/2209) | 90.4 | 247.4 | 247.4 | 0.0 | PASS |
| `topo_usb_only` | topology | `-O2` | `natacc_cmdq_dw` | 173.72 | 100.8 | 1.02x | 39.7 | 4391 (648/959/2334) | 90.4 | 253.7 | 253.7 | 0.0 | PASS |
| `topo_usb_only` | topology | `-Os` | `natacc_target` | 173.72 | 100.8 | 1.02x | 39.4 | 4417 (581/638/2636) | 90.4 | 236.6 | 236.6 | 0.0 | PASS |
| `topo_usb_only` | topology | `-Os` | `natacc_cmdq` | 173.72 | 100.8 | 1.02x | 36.6 | 4617 (681/629/2742) | 90.4 | 250.7 | 250.7 | 0.0 | PASS |
| `topo_usb_only` | topology | `-Os` | `natacc_cmdq_dw` | 173.67 | 100.8 | 1.02x | 30.1 | 5095 (681/1136/2710) | 90.4 | 270.2 | 270.2 | 0.0 | PASS |
| `topo_sdio_d40l_only` | topology | `-O2` | `natacc_target` | 173.68 | 100.8 | 1.02x | 47.0 | 3863 (557/618/2178) | 90.4 | 243.5 | 0.0 | 243.5 | PASS |
| `topo_sdio_d40l_only` | topology | `-O2` | `natacc_cmdq` | 173.68 | 100.8 | 1.02x | 45.6 | 3965 (651/608/2190) | 90.4 | 260.0 | 0.0 | 260.0 | PASS |
| `topo_sdio_d40l_only` | topology | `-O2` | `natacc_cmdq_dw` | 173.58 | 100.8 | 1.02x | 38.5 | 4482 (651/1130/2191) | 90.4 | 260.0 | 0.0 | 260.0 | PASS |
| `topo_sdio_d40l_only` | topology | `-Os` | `natacc_target` | 173.65 | 100.8 | 1.02x | 35.3 | 4714 (581/771/2772) | 90.4 | 243.5 | 0.0 | 243.5 | PASS |
| `topo_sdio_d40l_only` | topology | `-Os` | `natacc_cmdq` | 173.65 | 100.8 | 1.02x | 33.0 | 4878 (685/760/2829) | 90.4 | 280.7 | 0.0 | 280.7 | PASS |
| `topo_sdio_d40l_only` | topology | `-Os` | `natacc_cmdq_dw` | 173.33 | 100.8 | 1.02x | 23.6 | 5578 (685/1352/2942) | 90.4 | 280.7 | 0.0 | 280.7 | PASS |
| `topo_dw_chip_25mbs` | topology | `-O2` | `natacc_target` | 173.82 | 100.8 | 1.01x | 42.4 | 4190 (557/641/2412) | 90.4 | 255.9 | 218.3 | 255.9 | PASS |
| `topo_dw_chip_25mbs` | topology | `-O2` | `natacc_cmdq` | 173.82 | 100.8 | 1.01x | 39.7 | 4391 (650/629/2525) | 90.4 | 268.2 | 218.3 | 272.2 | PASS |
| `topo_dw_chip_25mbs` | topology | `-O2` | `natacc_cmdq_dw` | 173.78 | 100.8 | 1.01x | 35.3 | 4710 (650/1150/2322) | 90.4 | 280.7 | 229.1 | 286.2 | PASS |
| `topo_dw_chip_25mbs` | topology | `-Os` | `natacc_target` | 173.78 | 100.8 | 1.01x | 29.6 | 5122 (581/785/3056) | 90.4 | 255.9 | 218.3 | 258.2 | PASS |
| `topo_dw_chip_25mbs` | topology | `-Os` | `natacc_cmdq` | 173.78 | 100.8 | 1.01x | 29.1 | 5160 (683/773/2994) | 90.4 | 283.2 | 233.2 | 287.7 | PASS |
| `topo_dw_chip_25mbs` | topology | `-Os` | `natacc_cmdq_dw` | 173.75 | 100.8 | 1.02x | 24.3 | 5515 (683/1382/2740) | 90.4 | 296.2 | 246.1 | 301.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-O2` | `natacc_target` | 175.22 | 104.7 | 1.05x | 46.5 | 3802 (575/730/1912) | 71.7 | 214.0 | 197.0 | 208.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-O2` | `natacc_cmdq` | 175.22 | 104.7 | 1.05x | 40.6 | 4222 (845/726/2052) | 71.7 | 233.2 | 220.6 | 233.2 | PASS |
| `dma2_sync_parity` | dma2_modes | `-O2` | `natacc_cmdq_dw` | 174.75 | 104.7 | 1.06x | 33.5 | 4744 (845/1137/2164) | 71.7 | 242.7 | 227.1 | 242.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-Os` | `natacc_target` | 174.65 | 104.7 | 1.06x | 29.9 | 4997 (612/902/2778) | 71.7 | 218.7 | 204.1 | 218.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-Os` | `natacc_cmdq` | 174.62 | 104.7 | 1.06x | 27.1 | 5200 (909/898/2671) | 71.7 | 248.7 | 234.1 | 248.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-Os` | `natacc_cmdq_dw` | 174.26 | 104.7 | 1.06x | 23.9 | 5438 (909/1352/2464) | 71.7 | 265.8 | 247.2 | 259.2 | PASS |
| `dma2_async_parity` | dma2_modes | `-O2` | `natacc_target` | 175.39 | 104.7 | 1.05x | 47.8 | 3707 (575/632/1914) | 71.7 | 214.0 | 197.0 | 206.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-O2` | `natacc_cmdq` | 175.39 | 104.7 | 1.05x | 41.7 | 4143 (849/611/2085) | 71.7 | 230.7 | 218.3 | 230.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-O2` | `natacc_cmdq_dw` | 174.74 | 104.7 | 1.06x | 33.5 | 4740 (849/1135/2157) | 71.7 | 242.7 | 226.7 | 242.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-Os` | `natacc_target` | 174.79 | 104.7 | 1.06x | 30.7 | 4937 (612/816/2804) | 71.7 | 218.3 | 202.6 | 217.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-Os` | `natacc_cmdq` | 174.76 | 104.7 | 1.06x | 28.4 | 5106 (912/793/2680) | 71.7 | 246.7 | 231.6 | 246.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-Os` | `natacc_cmdq_dw` | 174.31 | 104.7 | 1.06x | 24.1 | 5427 (912/1316/2483) | 71.7 | 265.8 | 243.2 | 258.7 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-O2` | `natacc_target` | 175.21 | 104.7 | 1.05x | 47.0 | 3765 (575/653/1952) | 71.7 | 214.0 | 197.0 | 207.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-O2` | `natacc_cmdq` | 175.20 | 104.7 | 1.05x | 41.2 | 4184 (849/620/2118) | 71.7 | 231.2 | 218.6 | 231.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-O2` | `natacc_cmdq_dw` | 174.86 | 104.7 | 1.06x | 32.5 | 4806 (849/1164/2194) | 71.7 | 245.2 | 229.7 | 245.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-Os` | `natacc_target` | 174.75 | 104.7 | 1.06x | 30.5 | 4957 (612/800/2840) | 71.7 | 218.3 | 201.6 | 217.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-Os` | `natacc_cmdq` | 174.72 | 104.7 | 1.06x | 28.4 | 5107 (912/768/2705) | 71.7 | 247.2 | 231.6 | 247.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-Os` | `natacc_cmdq_dw` | 174.29 | 104.7 | 1.06x | 21.4 | 5617 (912/1371/2614) | 71.7 | 265.8 | 245.7 | 260.7 | PASS |
| `cache_cold_start` | cache_scale | `-O2` | `natacc_target` | 172.41 | 108.0 | 1.13x | 32.5 | 4411 (596/643/2567) | 50.0 | 116.1 | 103.7 | 105.3 | PASS |
| `cache_cold_start` | cache_scale | `-O2` | `natacc_cmdq` | 170.28 | 108.0 | 1.15x | 23.6 | 5116 (1068/623/2766) | 50.0 | 128.3 | 125.2 | 128.3 | PASS |
| `cache_cold_start` | cache_scale | `-O2` | `natacc_cmdq_dw` | 170.28 | 108.0 | 1.15x | 12.8 | 5777 (1068/1257/2793) | 50.0 | 156.5 | 136.7 | 156.5 | PASS |
| `cache_cold_start` | cache_scale | `-Os` | `natacc_target` | 172.41 | 108.0 | 1.13x | 18.0 | 5359 (647/777/3212) | 50.0 | 116.1 | 109.2 | 111.8 | PASS |
| `cache_cold_start` | cache_scale | `-Os` | `natacc_cmdq` | 170.28 | 108.0 | 1.15x | 8.5 | 6059 (1165/769/3335) | 50.0 | 156.5 | 136.2 | 156.5 | PASS |
| `cache_cold_start` | cache_scale | `-Os` | `natacc_cmdq_dw` | 168.56 | 108.0 | 1.16x | 9.0 | 6092 (1165/1444/2686) | 50.0 | 156.5 | 147.7 | 156.5 | PASS |
| `cache_warm_steady` | cache_scale | `-O2` | `natacc_target` | 174.63 | 100.8 | 1.01x | 38.7 | 4440 (552/616/2644) | 100.0 | 126.0 | 116.1 | 126.0 | PASS |
| `cache_warm_steady` | cache_scale | `-O2` | `natacc_cmdq` | 174.62 | 100.8 | 1.01x | 39.0 | 4423 (597/615/2578) | 100.0 | 126.7 | 125.2 | 128.3 | PASS |
| `cache_warm_steady` | cache_scale | `-O2` | `natacc_cmdq_dw` | 174.55 | 100.8 | 1.01x | 30.4 | 5042 (597/1160/2654) | 100.0 | 146.3 | 136.7 | 156.5 | PASS |
| `cache_warm_steady` | cache_scale | `-Os` | `natacc_target` | 174.56 | 100.8 | 1.01x | 24.6 | 5464 (572/742/3399) | 100.0 | 126.0 | 116.1 | 126.0 | PASS |
| `cache_warm_steady` | cache_scale | `-Os` | `natacc_cmdq` | 174.56 | 100.8 | 1.01x | 24.0 | 5508 (622/741/3389) | 100.0 | 146.3 | 136.2 | 156.5 | PASS |
| `cache_warm_steady` | cache_scale | `-Os` | `natacc_cmdq_dw` | 174.83 | 100.8 | 1.01x | 20.3 | 5766 (622/1365/3022) | 100.0 | 156.5 | 147.7 | 156.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-O2` | `natacc_target` | 77.43 | 80.8 | 1.04x | 31.6 | 3384 (579/578/1753) | 23.3 | 117.5 | 96.1 | 117.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-O2` | `natacc_cmdq` | 76.92 | 80.8 | 1.05x | 16.0 | 4187 (1087/662/1786) | 50.0 | 180.0 | 161.6 | 180.0 | PASS |
| `cache_same_set_conflict` | cache_scale | `-O2` | `natacc_cmdq_dw` | 75.92 | 80.8 | 1.06x | 3.6 | 4862 (1087/1598/1516) | 50.0 | 212.0 | 189.1 | 212.0 | PASS |
| `cache_same_set_conflict` | cache_scale | `-Os` | `natacc_target` | 77.14 | 80.8 | 1.05x | 23.1 | 3780 (700/742/1787) | 23.3 | 132.5 | 109.1 | 132.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-Os` | `natacc_cmdq` | 76.08 | 80.8 | 1.06x | 6.5 | 4705 (1260/911/1800) | 50.0 | 212.0 | 191.6 | 212.0 | PASS |
| `cache_same_set_conflict` | cache_scale | `-Os` | `natacc_cmdq_dw` | 75.55 | 80.8 | 1.07x | 0.0 | 5100 (1260/1952/1072) | 50.0 | 246.5 | 218.6 | 246.5 | PASS |
| `cache_scale_64f` | cache_scale | `-O2` | `natacc_target` | 291.14 | 220.5 | 1.14x | 1.1 | 1608 (538/436/339) | 100.0 | 271.5 | 272.2 | 260.7 | PASS |
| `cache_scale_64f` | cache_scale | `-O2` | `natacc_cmdq` | 277.32 | 220.5 | 1.19x | 1.0 | 1689 (590/437/362) | 100.0 | 671.0 | 671.0 | 659.5 | PASS |
| `cache_scale_64f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 215.46 | 220.5 | 1.53x | 0.6 | 2186 (590/931/361) | 100.0 | 1020.5 | 1022.6 | 1011.1 | PASS |
| `cache_scale_64f` | cache_scale | `-Os` | `natacc_target` | 252.68 | 220.5 | 1.31x | 0.6 | 1861 (575/556/382) | 100.0 | 289.2 | 298.0 | 278.2 | PASS |
| `cache_scale_64f` | cache_scale | `-Os` | `natacc_cmdq` | 239.10 | 220.5 | 1.38x | 0.6 | 1968 (632/557/424) | 100.0 | 942.0 | 942.9 | 939.8 | PASS |
| `cache_scale_64f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 183.60 | 220.5 | 1.80x | 0.5 | 2569 (632/1136/431) | 100.0 | 3151.0 | 3158.2 | 3147.2 | PASS |
| `cache_scale_128f` | cache_scale | `-O2` | `natacc_target` | 289.02 | 220.5 | 1.14x | 1.1 | 1620 (549/441/335) | 100.0 | 272.9 | 279.0 | 267.5 | PASS |
| `cache_scale_128f` | cache_scale | `-O2` | `natacc_cmdq` | 263.82 | 220.5 | 1.25x | 0.7 | 1782 (652/442/385) | 100.0 | 1118.9 | 1121.9 | 1110.4 | PASS |
| `cache_scale_128f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 206.31 | 220.5 | 1.60x | 0.5 | 2284 (652/936/388) | 100.0 | 1691.5 | 1694.2 | 1682.7 | PASS |
| `cache_scale_128f` | cache_scale | `-Os` | `natacc_target` | 250.04 | 220.5 | 1.32x | 0.6 | 1881 (588/562/382) | 100.0 | 298.8 | 303.8 | 289.9 | PASS |
| `cache_scale_128f` | cache_scale | `-Os` | `natacc_cmdq` | 226.36 | 220.5 | 1.46x | 0.6 | 2080 (700/561/456) | 100.0 | 1628.8 | 1628.8 | 1623.9 | PASS |
| `cache_scale_128f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 175.99 | 220.5 | 1.88x | 0.4 | 2681 (700/1135/468) | 100.0 | 3926.0 | 3933.2 | 3922.2 | PASS |
| `cache_scale_256f` | cache_scale | `-O2` | `natacc_target` | 285.86 | 220.5 | 1.16x | 0.7 | 1643 (568/451/330) | 100.0 | 279.9 | 281.6 | 270.1 | PASS |
| `cache_scale_256f` | cache_scale | `-O2` | `natacc_cmdq` | 239.07 | 220.5 | 1.38x | 0.6 | 1968 (772/447/438) | 100.0 | 2011.3 | 2011.3 | 1999.9 | PASS |
| `cache_scale_256f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 190.30 | 220.5 | 1.74x | 0.5 | 2478 (772/945/445) | 100.0 | 3019.0 | 3024.0 | 3012.5 | PASS |
| `cache_scale_256f` | cache_scale | `-Os` | `natacc_target` | 245.75 | 220.5 | 1.35x | 0.6 | 1914 (612/570/382) | 100.0 | 302.9 | 304.1 | 293.4 | PASS |
| `cache_scale_256f` | cache_scale | `-Os` | `natacc_cmdq` | 204.16 | 220.5 | 1.62x | 0.5 | 2308 (835/571/533) | 100.0 | 2988.3 | 2987.3 | 2988.3 | PASS |
| `cache_scale_256f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 162.58 | 220.5 | 2.03x | 0.4 | 2904 (835/1132/545) | 100.0 | 5456.0 | 5462.2 | 5451.2 | PASS |
| `cache_scale_512f` | cache_scale | `-O2` | `natacc_target` | 268.96 | 220.5 | 1.23x | 0.7 | 1748 (627/492/331) | 40.6 | 283.1 | 286.3 | 274.8 | PASS |
| `cache_scale_512f` | cache_scale | `-O2` | `natacc_cmdq` | 173.69 | 220.5 | 1.90x | 0.4 | 2717 (1193/542/627) | 41.1 | 4521.1 | 4524.6 | 4513.1 | PASS |
| `cache_scale_512f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 145.71 | 220.5 | 2.27x | 0.4 | 3242 (1193/1054/633) | 41.1 | 7689.5 | 7689.5 | 7680.5 | PASS |
| `cache_scale_512f` | cache_scale | `-Os` | `natacc_target` | 231.91 | 220.5 | 1.43x | 0.6 | 2030 (674/617/384) | 42.0 | 303.5 | 304.1 | 293.4 | PASS |
| `cache_scale_512f` | cache_scale | `-Os` | `natacc_cmdq` | 146.13 | 220.5 | 2.26x | 0.4 | 3233 (1321/692/785) | 41.1 | 7423.5 | 7423.5 | 7412.5 | PASS |
| `cache_scale_512f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 124.75 | 220.5 | 2.65x | 0.3 | 3790 (1321/1220/792) | 41.1 | 10883.2 | 10881.0 | 10883.2 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-O2` | `natacc_target` | 175.47 | 104.7 | 1.05x | 68.1 | 2220 (561/635/548) | 85.8 | 214.0 | 197.0 | 203.7 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-O2` | `natacc_cmdq` | 175.46 | 104.7 | 1.05x | 64.9 | 2442 (698/618/642) | 85.8 | 224.7 | 217.7 | 224.7 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-O2` | `natacc_cmdq_dw` | 175.02 | 104.7 | 1.05x | 56.9 | 3002 (698/1152/670) | 85.8 | 237.2 | 227.6 | 237.2 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-Os` | `natacc_target` | 175.01 | 104.7 | 1.05x | 61.9 | 2659 (588/799/709) | 85.8 | 218.3 | 199.6 | 212.2 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-Os` | `natacc_cmdq` | 175.00 | 104.7 | 1.05x | 57.7 | 2950 (738/775/861) | 85.8 | 238.7 | 228.1 | 238.7 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-Os` | `natacc_cmdq_dw` | 174.46 | 104.7 | 1.06x | 49.0 | 3568 (738/1376/886) | 85.8 | 265.8 | 243.7 | 251.7 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-O2` | `natacc_cmdq` | 19.89 | 32.7 | 1.64x | 62.9 | 5048 (1125/876/1704) | 40.0 | 112.2 | 33.7 | 112.2 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-O2` | `natacc_cmdq_dw` | 20.96 | 32.7 | 1.56x | 51.5 | 6384 (1125/2083/1967) | 40.0 | 96.2 | 41.2 | 96.2 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-Os` | `natacc_cmdq` | 19.48 | 32.7 | 1.68x | 53.9 | 6397 (1321/1226/2526) | 40.0 | 118.7 | 38.2 | 118.7 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-Os` | `natacc_cmdq_dw` | 20.27 | 32.7 | 1.61x | 42.0 | 7864 (1321/2551/2646) | 40.0 | 106.2 | 47.2 | 106.2 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-O2` | `natacc_cmdq` | 18.52 | 32.7 | 1.76x | 64.9 | 5104 (1125/876/1749) | 40.0 | 135.2 | 34.7 | 135.2 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-O2` | `natacc_cmdq_dw` | 18.04 | 32.7 | 1.81x | 57.7 | 6306 (1125/2083/1872) | 40.0 | 144.2 | 45.7 | 144.2 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-Os` | `natacc_cmdq` | 18.01 | 32.7 | 1.81x | 56.5 | 6489 (1321/1231/2525) | 40.0 | 144.7 | 43.2 | 144.7 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-Os` | `natacc_cmdq_dw` | 17.19 | 32.7 | 1.90x | 50.3 | 7749 (1321/2551/2441) | 40.0 | 161.2 | 61.2 | 161.2 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-O2` | `natacc_cmdq` | 2.88 | 0.0 | 1.00x | 79.9 | 33224 (1915/29302/1246) | 0.0 | 4746.7 | 636.3 | 4746.7 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-O2` | `natacc_cmdq_dw` | 2.81 | 0.0 | 1.00x | 77.8 | 37400 (1915/33458/1264) | 0.0 | 4877.7 | 743.3 | 4877.7 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-Os` | `natacc_cmdq` | 2.77 | 0.0 | 1.00x | 76.5 | 40389 (1865/35554/2074) | 0.0 | 4974.7 | 846.8 | 4974.7 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-Os` | `natacc_cmdq_dw` | 2.75 | 0.0 | 1.00x | 75.8 | 41725 (1865/36879/2086) | 0.0 | 5005.7 | 851.8 | 5005.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-O2` | `natacc_target` | 3.81 | 0.0 | 1.00x | 97.3 | 3369 (481/1030/1109) | 60.0 | 2085.2 | 53.3 | 2085.2 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-O2` | `natacc_cmdq` | 3.76 | 0.0 | 1.00x | 96.3 | 4707 (1566/1206/1218) | 0.0 | 2127.2 | 68.3 | 2127.2 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-O2` | `natacc_cmdq_dw` | 3.72 | 0.0 | 1.00x | 95.3 | 5977 (1566/2463/1234) | 0.0 | 2149.7 | 78.3 | 2149.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-Os` | `natacc_target` | 3.79 | 0.0 | 1.00x | 96.5 | 4332 (593/1352/1530) | 60.0 | 2097.7 | 62.3 | 2097.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-Os` | `natacc_cmdq` | 3.73 | 0.0 | 1.00x | 95.3 | 6016 (1854/1627/1700) | 0.0 | 2148.7 | 80.8 | 2148.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-Os` | `natacc_cmdq_dw` | 3.69 | 0.0 | 1.00x | 94.2 | 7413 (1854/3013/1712) | 0.0 | 2173.2 | 91.3 | 2173.2 | PASS |
| `slow_punt_cap1` | slow_path | `-O2` | `natacc_target` | 173.85 | 102.9 | 1.01x | 44.2 | 3937 (532/579/2271) | 95.2 | 218.3 | 218.3 | 205.7 | PASS |
| `slow_punt_cap1` | slow_path | `-O2` | `natacc_cmdq` | 173.85 | 102.9 | 1.01x | 45.8 | 3826 (574/575/2120) | 95.2 | 223.2 | 218.3 | 227.7 | PASS |
| `slow_punt_cap1` | slow_path | `-O2` | `natacc_cmdq_dw` | 173.80 | 102.9 | 1.01x | 39.0 | 4326 (573/1085/2111) | 95.2 | 236.2 | 229.1 | 242.2 | PASS |
| `slow_punt_cap1` | slow_path | `-Os` | `natacc_target` | 173.80 | 102.9 | 1.01x | 30.9 | 4894 (552/721/2952) | 95.2 | 218.3 | 218.3 | 215.7 | PASS |
| `slow_punt_cap1` | slow_path | `-Os` | `natacc_cmdq` | 173.80 | 102.9 | 1.01x | 29.0 | 5031 (599/714/3044) | 95.2 | 239.7 | 230.6 | 243.2 | PASS |
| `slow_punt_cap1` | slow_path | `-Os` | `natacc_cmdq_dw` | 173.75 | 102.9 | 1.02x | 29.3 | 5013 (600/1308/2440) | 95.2 | 257.7 | 253.7 | 257.7 | PASS |
| `slow_punt_cap4` | slow_path | `-O2` | `natacc_target` | 173.85 | 102.9 | 1.01x | 53.0 | 3978 (533/581/2286) | 95.2 | 218.3 | 218.3 | 207.2 | PASS |
| `slow_punt_cap4` | slow_path | `-O2` | `natacc_cmdq` | 173.85 | 102.9 | 1.01x | 54.3 | 3865 (575/576/2131) | 95.2 | 223.2 | 218.3 | 228.7 | PASS |
| `slow_punt_cap4` | slow_path | `-O2` | `natacc_cmdq_dw` | 173.80 | 102.9 | 1.01x | 48.8 | 4336 (579/1084/2091) | 95.2 | 236.2 | 229.1 | 244.2 | PASS |
| `slow_punt_cap4` | slow_path | `-Os` | `natacc_target` | 173.80 | 102.9 | 1.01x | 41.6 | 4943 (554/723/2967) | 95.2 | 218.3 | 218.3 | 216.7 | PASS |
| `slow_punt_cap4` | slow_path | `-Os` | `natacc_cmdq` | 173.80 | 102.9 | 1.01x | 39.9 | 5082 (601/717/3061) | 95.2 | 239.7 | 230.6 | 244.2 | PASS |
| `slow_punt_cap4` | slow_path | `-Os` | `natacc_cmdq_dw` | 173.75 | 102.9 | 1.02x | 39.5 | 5114 (606/1307/2507) | 95.2 | 259.7 | 253.7 | 259.7 | PASS |
| `slow_punt_cap32` | slow_path | `-O2` | `natacc_target` | 173.85 | 102.9 | 1.01x | 70.7 | 4121 (551/576/2317) | 95.2 | 218.3 | 218.3 | 207.2 | PASS |
| `slow_punt_cap32` | slow_path | `-O2` | `natacc_cmdq` | 173.85 | 102.9 | 1.01x | 71.5 | 4010 (593/572/2164) | 95.2 | 223.2 | 218.3 | 228.7 | PASS |
| `slow_punt_cap32` | slow_path | `-O2` | `natacc_cmdq_dw` | 173.81 | 102.9 | 1.01x | 68.5 | 4430 (588/1085/2076) | 95.2 | 236.2 | 229.1 | 244.2 | PASS |
| `slow_punt_cap32` | slow_path | `-Os` | `natacc_target` | 173.80 | 102.9 | 1.01x | 63.5 | 5140 (568/722/3029) | 95.2 | 218.3 | 218.3 | 216.7 | PASS |
| `slow_punt_cap32` | slow_path | `-Os` | `natacc_cmdq` | 173.80 | 102.9 | 1.01x | 62.4 | 5286 (615/716/3129) | 95.2 | 239.7 | 230.6 | 244.2 | PASS |
| `slow_punt_cap32` | slow_path | `-Os` | `natacc_cmdq_dw` | 173.75 | 102.9 | 1.02x | 62.2 | 5318 (616/1307/2578) | 95.2 | 259.7 | 253.7 | 259.7 | PASS |
| `sustain_t2_20ms` | sustained | `-O2` | `natacc_target` | 174.65 | 100.7 | 1.01x | 41.3 | 4282 (553/632/2506) | 94.2 | 218.3 | 218.3 | 204.2 | PASS |
| `sustain_t2_20ms` | sustained | `-O2` | `natacc_cmdq` | 174.65 | 100.7 | 1.01x | 40.3 | 4355 (609/624/2528) | 94.2 | 219.2 | 218.3 | 225.7 | PASS |
| `sustain_t2_20ms` | sustained | `-O2` | `natacc_cmdq_dw` | 174.61 | 100.7 | 1.01x | 37.0 | 4601 (609/1148/2250) | 94.2 | 230.6 | 229.1 | 239.2 | PASS |
| `sustain_t2_20ms` | sustained | `-Os` | `natacc_target` | 174.61 | 100.7 | 1.01x | 28.3 | 5233 (574/786/3158) | 94.2 | 218.3 | 218.3 | 213.7 | PASS |
| `sustain_t2_20ms` | sustained | `-Os` | `natacc_cmdq` | 174.61 | 100.7 | 1.01x | 29.2 | 5167 (636/774/3039) | 94.2 | 234.7 | 230.6 | 241.2 | PASS |
| `sustain_t2_20ms` | sustained | `-Os` | `natacc_cmdq_dw` | 174.55 | 100.7 | 1.01x | 26.1 | 5394 (636/1380/2667) | 94.2 | 252.7 | 244.6 | 254.2 | PASS |
| `sustain_t2_100ms` | sustained | `-O2` | `natacc_target` | 175.01 | 100.2 | 1.00x | 40.4 | 4355 (548/628/2587) | 98.8 | 218.3 | 218.3 | 204.2 | PASS |
| `sustain_t2_100ms` | sustained | `-O2` | `natacc_cmdq` | 175.01 | 100.2 | 1.00x | 40.4 | 4355 (560/625/2578) | 98.8 | 218.3 | 218.3 | 204.7 | PASS |
| `sustain_t2_100ms` | sustained | `-O2` | `natacc_cmdq_dw` | 174.99 | 100.2 | 1.00x | 37.8 | 4547 (560/1143/2252) | 98.8 | 219.2 | 218.3 | 219.2 | PASS |
| `sustain_t2_100ms` | sustained | `-Os` | `natacc_target` | 174.99 | 100.2 | 1.00x | 28.1 | 5256 (567/784/3191) | 98.8 | 218.3 | 218.3 | 213.7 | PASS |
| `sustain_t2_100ms` | sustained | `-Os` | `natacc_cmdq` | 174.99 | 100.2 | 1.00x | 27.9 | 5272 (579/775/3202) | 98.8 | 218.3 | 218.3 | 214.2 | PASS |
| `sustain_t2_100ms` | sustained | `-Os` | `natacc_cmdq_dw` | 174.97 | 100.2 | 1.00x | 27.8 | 5277 (579/1379/2611) | 98.8 | 229.7 | 218.3 | 229.7 | PASS |
| `sustain_t2_500ms` | sustained | `-O2` | `natacc_target` | 174.98 | 100.0 | 1.00x | 40.2 | 4376 (548/627/2610) | 99.8 | 218.3 | 218.3 | 204.2 | PASS |
| `sustain_t2_500ms` | sustained | `-O2` | `natacc_cmdq` | 174.98 | 100.0 | 1.00x | 40.4 | 4362 (550/625/2595) | 99.8 | 218.3 | 218.3 | 204.7 | PASS |
| `sustain_t2_500ms` | sustained | `-O2` | `natacc_cmdq_dw` | 174.97 | 100.0 | 1.00x | 37.9 | 4541 (550/1143/2257) | 99.8 | 219.2 | 218.3 | 219.2 | PASS |
| `sustain_t2_500ms` | sustained | `-Os` | `natacc_target` | 174.97 | 100.0 | 1.00x | 27.9 | 5270 (565/783/3207) | 99.8 | 218.3 | 218.3 | 213.7 | PASS |
| `sustain_t2_500ms` | sustained | `-Os` | `natacc_cmdq` | 174.97 | 100.0 | 1.00x | 27.5 | 5303 (568/775/3245) | 99.8 | 218.3 | 218.3 | 214.2 | PASS |
| `sustain_t2_500ms` | sustained | `-Os` | `natacc_cmdq_dw` | 174.97 | 100.0 | 1.00x | 28.0 | 5267 (568/1379/2613) | 99.8 | 229.7 | 218.3 | 229.7 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-O2` | `natacc_target` | 290.70 | 220.1 | 1.14x | 0.4 | 1627 (550/434/349) | 98.2 | 272.0 | 273.0 | 261.5 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-O2` | `natacc_cmdq` | 285.30 | 220.1 | 1.16x | 0.4 | 1659 (571/434/359) | 98.2 | 1822.4 | 1824.2 | 1812.7 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-O2` | `natacc_cmdq_dw` | 221.93 | 220.1 | 1.49x | 0.1 | 2139 (571/928/343) | 98.2 | 4146.7 | 4151.7 | 4140.4 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-Os` | `natacc_target` | 254.86 | 220.1 | 1.30x | 0.1 | 1863 (582/553/381) | 98.2 | 288.1 | 289.1 | 278.1 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-Os` | `natacc_cmdq` | 248.96 | 220.1 | 1.33x | 0.1 | 1907 (604/553/402) | 98.2 | 2846.1 | 2846.1 | 2835.1 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-Os` | `natacc_cmdq_dw` | 189.25 | 220.1 | 1.75x | 0.1 | 2509 (604/1135/406) | 98.2 | 25088.3 | 25089.1 | 25077.3 | PASS |
| `res_inflight_1` | resource_sweep | `-O2` | `natacc_cmdq` | 77.85 | 254.9 | 3.27x | 3.4 | 5574 (2189/1390/1235) | 0.0 | 5450.9 | 4161.9 | 5450.9 | PASS |
| `res_inflight_1` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 75.85 | 254.9 | 3.36x | 1.7 | 5819 (2099/2113/956) | 0.0 | 5602.5 | 4287.9 | 5602.5 | PASS |
| `res_inflight_1` | resource_sweep | `-Os` | `natacc_cmdq` | 75.76 | 254.9 | 3.36x | 1.2 | 5858 (2459/1438/1167) | 0.0 | 5602.6 | 4325.0 | 5622.3 | PASS |
| `res_inflight_1` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.39 | 254.9 | 3.62x | 0.0 | 6386 (2345/2235/1051) | 0.0 | 6023.8 | 4721.7 | 6053.6 | PASS |
| `res_inflight_2` | resource_sweep | `-O2` | `natacc_cmdq` | 77.88 | 254.9 | 3.27x | 3.9 | 5541 (2200/1378/1229) | 0.0 | 5457.1 | 4147.9 | 5457.1 | PASS |
| `res_inflight_2` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 76.12 | 254.9 | 3.35x | 1.8 | 5799 (2090/2104/951) | 0.0 | 5587.3 | 4287.9 | 5587.3 | PASS |
| `res_inflight_2` | resource_sweep | `-Os` | `natacc_cmdq` | 76.46 | 254.9 | 3.33x | 1.2 | 5806 (2445/1445/1155) | 0.0 | 5577.6 | 4281.6 | 5597.3 | PASS |
| `res_inflight_2` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.50 | 254.9 | 3.62x | 0.0 | 6376 (2329/2231/1056) | 0.0 | 6047.5 | 4757.6 | 6051.4 | PASS |
| `res_inflight_4` | resource_sweep | `-O2` | `natacc_cmdq` | 77.88 | 254.9 | 3.27x | 3.9 | 5541 (2200/1378/1229) | 0.0 | 5457.1 | 4147.9 | 5457.1 | PASS |
| `res_inflight_4` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 76.12 | 254.9 | 3.35x | 1.8 | 5799 (2090/2104/951) | 0.0 | 5587.3 | 4287.9 | 5587.3 | PASS |
| `res_inflight_4` | resource_sweep | `-Os` | `natacc_cmdq` | 76.46 | 254.9 | 3.33x | 1.2 | 5806 (2445/1445/1155) | 0.0 | 5577.6 | 4281.6 | 5597.3 | PASS |
| `res_inflight_4` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.50 | 254.9 | 3.62x | 0.0 | 6376 (2329/2231/1056) | 0.0 | 6047.5 | 4757.6 | 6051.4 | PASS |
| `res_inflight_8` | resource_sweep | `-O2` | `natacc_cmdq` | 77.88 | 254.9 | 3.27x | 3.9 | 5541 (2200/1378/1229) | 0.0 | 5457.1 | 4147.9 | 5457.1 | PASS |
| `res_inflight_8` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 76.12 | 254.9 | 3.35x | 1.8 | 5799 (2090/2104/951) | 0.0 | 5587.3 | 4287.9 | 5587.3 | PASS |
| `res_inflight_8` | resource_sweep | `-Os` | `natacc_cmdq` | 76.46 | 254.9 | 3.33x | 1.2 | 5806 (2445/1445/1155) | 0.0 | 5577.6 | 4281.6 | 5597.3 | PASS |
| `res_inflight_8` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.50 | 254.9 | 3.62x | 0.0 | 6376 (2329/2231/1056) | 0.0 | 6047.5 | 4757.6 | 6051.4 | PASS |
| `res_inflight_16` | resource_sweep | `-O2` | `natacc_cmdq` | 77.88 | 254.9 | 3.27x | 3.9 | 5541 (2200/1378/1229) | 0.0 | 5457.1 | 4147.9 | 5457.1 | PASS |
| `res_inflight_16` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 76.12 | 254.9 | 3.35x | 1.8 | 5799 (2090/2104/951) | 0.0 | 5587.3 | 4287.9 | 5587.3 | PASS |
| `res_inflight_16` | resource_sweep | `-Os` | `natacc_cmdq` | 76.46 | 254.9 | 3.33x | 1.2 | 5806 (2445/1445/1155) | 0.0 | 5577.6 | 4281.6 | 5597.3 | PASS |
| `res_inflight_16` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.50 | 254.9 | 3.62x | 0.0 | 6376 (2329/2231/1056) | 0.0 | 6047.5 | 4757.6 | 6051.4 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-O2` | `natacc_cmdq` | 9.84 | 12.8 | 1.09x | 80.5 | 4370 (1162/828/1295) | 33.3 | 59.2 | 24.5 | 59.2 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-O2` | `natacc_cmdq_dw` | 9.69 | 12.8 | 1.11x | 74.9 | 5701 (1162/2016/1431) | 33.3 | 71.2 | 31.0 | 71.2 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-Os` | `natacc_cmdq` | 9.76 | 12.8 | 1.10x | 75.7 | 5499 (1366/1150/1936) | 33.3 | 70.2 | 28.0 | 70.2 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-Os` | `natacc_cmdq_dw` | 9.57 | 12.8 | 1.12x | 69.5 | 7032 (1366/2468/1948) | 33.3 | 83.2 | 36.0 | 83.2 | PASS |

## Gate Results (1586/1586 PASS)

All configured correctness, parity, and performance gates PASSED.
