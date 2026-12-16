# V0.9.8 Stage 3 Evaluation Report

- **Git HEAD**: `a96f575953708aaf953f41fa8bb977886a80dacf` (`HEAD`, dirty=True)
- **Host**: `Windows-11-10.0.26200-SP0` (AMD64)
- **Compiler**: `riscv32-elf-gcc.gnu.exe (2026-03-22_nds32le-elf-mculib-v5e-51225d7bd) 14.2.0`
- **VP Binary SHA256**: `1cb1a6cc60d3426c...`
- **Coverage**: 9 groups, 38 unique cases, 210 profile x opt runs
- **Per-Run Trace Saved**: `False` (VP default u380_trace.json confined to runs/)

## Gate G7 ELF Budget Audit (64 KiB ILM / 64 KiB DLM)

| Opt | ELF SHA256 (16B) | `.text` ILM (B) | ILM Span (B) | ILM Span Free (B) | DLM Static (B) | Stack Headroom (B) | Gate G7 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | --- |
| `-O2` | `3559efb2c6e431ec` | 63188 | 63208 | 2328 | 14676 | 9888 | PASS |
| `-Os` | `7a06ea347c491846` | 38692 | 38712 | 26824 | 14676 | 9888 | PASS |

## 3-Way Same-Traffic Summary

| Case | Group | Opt | Profile | Egress Mbps | Offered Mbps | Egress/Offer Span | Headroom % | Cyc/Frm (NAT/DMA/Sched) | SW Hit% | DL P99 µs | USB P99 µs | SDIO P99 µs | Status |
| --- | --- | --- | --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | --- |
| `t1_delay_ack` | normal_load | `-O2` | `natacc_target` | 326.06 | 331.0 | 1.01x | 33.9 | 3234 (554/576/1639) | 96.8 | 238.3 | 237.5 | 235.7 | PASS |
| `t1_delay_ack` | normal_load | `-O2` | `natacc_cmdq` | 326.05 | 331.0 | 1.01x | 32.3 | 3311 (587/572/1683) | 96.8 | 249.6 | 247.8 | 250.3 | PASS |
| `t1_delay_ack` | normal_load | `-O2` | `natacc_cmdq_dw` | 325.95 | 331.0 | 1.02x | 26.4 | 3601 (587/1032/1515) | 96.8 | 263.5 | 261.6 | 263.5 | PASS |
| `t1_delay_ack` | normal_load | `-Os` | `natacc_target` | 325.98 | 331.0 | 1.02x | 22.3 | 3802 (571/692/1978) | 96.8 | 246.7 | 246.7 | 244.7 | PASS |
| `t1_delay_ack` | normal_load | `-Os` | `natacc_cmdq` | 325.98 | 331.0 | 1.02x | 21.8 | 3829 (607/688/1969) | 96.8 | 264.1 | 262.0 | 263.5 | PASS |
| `t1_delay_ack` | normal_load | `-Os` | `natacc_cmdq_dw` | 325.86 | 331.0 | 1.02x | 15.4 | 4142 (607/1217/1752) | 96.8 | 278.1 | 274.8 | 290.6 | PASS |
| `t1_per_pkt_ack` | normal_load | `-O2` | `natacc_target` | 327.29 | 331.4 | 1.01x | 25.4 | 2726 (564/532/1236) | 97.6 | 239.0 | 239.1 | 235.2 | PASS |
| `t1_per_pkt_ack` | normal_load | `-O2` | `natacc_cmdq` | 327.29 | 331.4 | 1.01x | 25.1 | 2735 (585/529/1220) | 97.3 | 240.9 | 244.4 | 235.7 | PASS |
| `t1_per_pkt_ack` | normal_load | `-O2` | `natacc_cmdq_dw` | 327.05 | 331.4 | 1.01x | 15.6 | 3085 (585/958/1139) | 97.3 | 257.7 | 260.9 | 256.4 | PASS |
| `t1_per_pkt_ack` | normal_load | `-Os` | `natacc_target` | 327.03 | 331.4 | 1.01x | 14.7 | 3119 (572/653/1409) | 97.6 | 246.3 | 246.9 | 245.2 | PASS |
| `t1_per_pkt_ack` | normal_load | `-Os` | `natacc_cmdq` | 326.99 | 331.4 | 1.01x | 13.7 | 3156 (595/652/1415) | 97.3 | 246.9 | 249.9 | 245.2 | PASS |
| `t1_per_pkt_ack` | normal_load | `-Os` | `natacc_cmdq_dw` | 326.37 | 331.4 | 1.01x | 6.2 | 3434 (601/1140/1192) | 97.3 | 305.1 | 305.1 | 263.6 | PASS |
| `t2_mixed_4u32f` | normal_load | `-O2` | `natacc_target` | 174.63 | 176.1 | 1.01x | 38.6 | 4450 (557/622/2644) | 90.4 | 126.0 | 116.1 | 126.0 | PASS |
| `t2_mixed_4u32f` | normal_load | `-O2` | `natacc_cmdq` | 174.62 | 176.1 | 1.01x | 38.1 | 4488 (648/612/2594) | 90.4 | 128.3 | 126.7 | 133.3 | PASS |
| `t2_mixed_4u32f` | normal_load | `-O2` | `natacc_cmdq_dw` | 174.55 | 176.1 | 1.01x | 28.7 | 5171 (648/1159/2733) | 90.4 | 146.3 | 138.2 | 156.5 | PASS |
| `t2_mixed_4u32f` | normal_load | `-Os` | `natacc_target` | 174.56 | 176.1 | 1.01x | 24.4 | 5479 (582/747/3401) | 90.4 | 126.0 | 116.1 | 146.3 | PASS |
| `t2_mixed_4u32f` | normal_load | `-Os` | `natacc_cmdq` | 174.56 | 176.1 | 1.01x | 24.8 | 5454 (681/735/3277) | 90.4 | 146.3 | 139.2 | 156.5 | PASS |
| `t2_mixed_4u32f` | normal_load | `-Os` | `natacc_cmdq_dw` | 174.83 | 176.1 | 1.01x | 19.9 | 5794 (681/1357/2998) | 90.4 | 156.5 | 151.2 | 159.3 | PASS |
| `t3_mixed_16u128f` | normal_load | `-O2` | `natacc_target` | 129.47 | 131.5 | 1.02x | 54.5 | 4477 (603/673/2579) | 47.8 | 211.9 | 201.8 | 221.7 | PASS |
| `t3_mixed_16u128f` | normal_load | `-O2` | `natacc_cmdq` | 129.47 | 131.5 | 1.01x | 48.3 | 5087 (1109/597/2735) | 47.8 | 241.9 | 231.8 | 242.4 | PASS |
| `t3_mixed_16u128f` | normal_load | `-O2` | `natacc_cmdq_dw` | 129.46 | 131.5 | 1.02x | 41.0 | 5807 (1109/1196/2854) | 47.8 | 262.8 | 262.8 | 262.2 | PASS |
| `t3_mixed_16u128f` | normal_load | `-Os` | `natacc_target` | 129.45 | 131.5 | 1.02x | 48.1 | 5111 (666/801/2905) | 47.8 | 221.4 | 209.3 | 221.7 | PASS |
| `t3_mixed_16u128f` | normal_load | `-Os` | `natacc_cmdq` | 129.45 | 131.5 | 1.02x | 36.1 | 6289 (1219/722/3578) | 47.8 | 262.8 | 262.8 | 262.2 | PASS |
| `t3_mixed_16u128f` | normal_load | `-Os` | `natacc_cmdq_dw` | 129.44 | 131.5 | 1.02x | 29.2 | 6971 (1219/1371/3617) | 47.8 | 286.9 | 286.9 | 285.2 | PASS |
| `t4_297b_125us` | normal_load | `-O2` | `natacc_target` | 283.97 | 330.8 | 1.17x | 1.2 | 1641 (519/534/301) | 98.1 | 591.8 | 0.0 | 591.8 | PASS |
| `t4_297b_125us` | normal_load | `-O2` | `natacc_cmdq` | 281.77 | 330.8 | 1.17x | 1.2 | 1654 (542/514/310) | 98.1 | 514.9 | 0.0 | 514.9 | PASS |
| `t4_297b_125us` | normal_load | `-O2` | `natacc_cmdq_dw` | 255.09 | 330.8 | 1.30x | 1.1 | 1831 (542/680/325) | 98.1 | 503.6 | 0.0 | 503.6 | PASS |
| `t4_297b_125us` | normal_load | `-Os` | `natacc_target` | 255.81 | 330.8 | 1.29x | 1.1 | 1826 (552/615/335) | 98.1 | 420.1 | 0.0 | 420.1 | PASS |
| `t4_297b_125us` | normal_load | `-Os` | `natacc_cmdq` | 246.14 | 330.8 | 1.34x | 1.0 | 1899 (576/632/358) | 98.1 | 564.8 | 0.0 | 564.8 | PASS |
| `t4_297b_125us` | normal_load | `-Os` | `natacc_cmdq_dw` | 228.94 | 330.8 | 1.45x | 1.0 | 2044 (576/742/394) | 98.1 | 566.4 | 0.0 | 566.4 | PASS |
| `t4_256f_miss` | normal_load | `-O2` | `natacc_target` | 239.12 | 330.9 | 1.38x | 0.7 | 1955 (579/521/492) | 53.9 | 288.9 | 105.8 | 288.9 | PASS |
| `t4_256f_miss` | normal_load | `-O2` | `natacc_cmdq` | 170.60 | 330.9 | 1.94x | 0.5 | 2753 (1059/520/746) | 53.9 | 2126.6 | 2053.7 | 2126.6 | PASS |
| `t4_256f_miss` | normal_load | `-O2` | `natacc_cmdq_dw` | 148.21 | 330.9 | 2.23x | 0.1 | 3185 (1059/972/713) | 53.9 | 3010.1 | 2943.7 | 3010.1 | PASS |
| `t4_256f_miss` | normal_load | `-Os` | `natacc_target` | 204.45 | 330.9 | 1.62x | 0.1 | 2303 (643/678/541) | 53.9 | 593.4 | 541.0 | 593.4 | PASS |
| `t4_256f_miss` | normal_load | `-Os` | `natacc_cmdq` | 142.72 | 330.9 | 2.32x | 0.1 | 3308 (1172/682/922) | 53.9 | 3375.4 | 3322.5 | 3375.4 | PASS |
| `t4_256f_miss` | normal_load | `-Os` | `natacc_cmdq_dw` | 125.79 | 330.9 | 2.63x | 0.1 | 3757 (1172/1156/886) | 53.9 | 4540.3 | 4439.2 | 4540.3 | PASS |
| `topo_pure_l3` | topology | `-O2` | `natacc_target` | 175.52 | 176.1 | 1.00x | 45.2 | 3960 (557/472/2536) | 90.4 | 151.8 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-O2` | `natacc_cmdq` | 175.52 | 176.1 | 1.00x | 43.9 | 4061 (631/470/2564) | 90.4 | 171.8 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-O2` | `natacc_cmdq_dw` | 175.45 | 176.1 | 1.00x | 42.7 | 4147 (631/859/2262) | 90.4 | 182.3 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-Os` | `natacc_target` | 175.47 | 176.1 | 1.00x | 38.9 | 4420 (582/572/2800) | 90.4 | 157.8 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-Os` | `natacc_cmdq` | 175.47 | 176.1 | 1.00x | 35.0 | 4700 (662/566/3008) | 90.4 | 184.8 | 0.0 | 0.0 | PASS |
| `topo_pure_l3` | topology | `-Os` | `natacc_cmdq_dw` | 175.38 | 176.1 | 1.00x | 30.6 | 5023 (662/1011/2886) | 90.4 | 196.8 | 0.0 | 0.0 | PASS |
| `topo_usb_only` | topology | `-O2` | `natacc_target` | 173.76 | 176.1 | 1.01x | 46.0 | 3931 (557/533/2391) | 90.4 | 236.6 | 236.6 | 0.0 | PASS |
| `topo_usb_only` | topology | `-O2` | `natacc_cmdq` | 173.76 | 176.1 | 1.01x | 47.4 | 3830 (649/523/2208) | 90.4 | 247.4 | 247.4 | 0.0 | PASS |
| `topo_usb_only` | topology | `-O2` | `natacc_cmdq_dw` | 173.72 | 176.1 | 1.01x | 39.7 | 4392 (649/959/2334) | 90.4 | 253.7 | 253.7 | 0.0 | PASS |
| `topo_usb_only` | topology | `-Os` | `natacc_target` | 173.72 | 176.1 | 1.01x | 39.4 | 4416 (582/637/2635) | 90.4 | 236.6 | 236.6 | 0.0 | PASS |
| `topo_usb_only` | topology | `-Os` | `natacc_cmdq` | 173.72 | 176.1 | 1.01x | 36.6 | 4618 (682/629/2743) | 90.4 | 250.7 | 250.7 | 0.0 | PASS |
| `topo_usb_only` | topology | `-Os` | `natacc_cmdq_dw` | 173.67 | 176.1 | 1.01x | 30.1 | 5096 (682/1136/2710) | 90.4 | 270.2 | 270.2 | 0.0 | PASS |
| `topo_sdio_d40l_only` | topology | `-O2` | `natacc_target` | 173.68 | 176.1 | 1.01x | 47.0 | 3863 (557/618/2178) | 90.4 | 243.5 | 0.0 | 243.5 | PASS |
| `topo_sdio_d40l_only` | topology | `-O2` | `natacc_cmdq` | 173.68 | 176.1 | 1.01x | 45.6 | 3966 (652/608/2190) | 90.4 | 260.0 | 0.0 | 260.0 | PASS |
| `topo_sdio_d40l_only` | topology | `-O2` | `natacc_cmdq_dw` | 173.58 | 176.1 | 1.01x | 38.5 | 4482 (652/1130/2191) | 90.4 | 260.0 | 0.0 | 260.0 | PASS |
| `topo_sdio_d40l_only` | topology | `-Os` | `natacc_target` | 173.65 | 176.1 | 1.01x | 35.3 | 4715 (582/771/2772) | 90.4 | 243.5 | 0.0 | 243.5 | PASS |
| `topo_sdio_d40l_only` | topology | `-Os` | `natacc_cmdq` | 173.65 | 176.1 | 1.01x | 33.0 | 4879 (685/760/2830) | 90.4 | 280.7 | 0.0 | 280.7 | PASS |
| `topo_sdio_d40l_only` | topology | `-Os` | `natacc_cmdq_dw` | 173.33 | 176.1 | 1.02x | 23.6 | 5580 (685/1352/2944) | 90.4 | 280.7 | 0.0 | 280.7 | PASS |
| `topo_dw_chip_25mbs` | topology | `-O2` | `natacc_target` | 173.82 | 176.1 | 1.01x | 42.4 | 4191 (557/641/2412) | 90.4 | 255.9 | 218.3 | 255.9 | PASS |
| `topo_dw_chip_25mbs` | topology | `-O2` | `natacc_cmdq` | 173.82 | 176.1 | 1.01x | 39.7 | 4391 (650/629/2526) | 90.4 | 267.7 | 218.3 | 272.2 | PASS |
| `topo_dw_chip_25mbs` | topology | `-O2` | `natacc_cmdq_dw` | 173.78 | 176.1 | 1.01x | 35.3 | 4710 (650/1150/2323) | 90.4 | 280.7 | 229.1 | 286.2 | PASS |
| `topo_dw_chip_25mbs` | topology | `-Os` | `natacc_target` | 173.78 | 176.1 | 1.01x | 29.6 | 5123 (582/784/3056) | 90.4 | 255.9 | 218.3 | 258.2 | PASS |
| `topo_dw_chip_25mbs` | topology | `-Os` | `natacc_cmdq` | 173.78 | 176.1 | 1.01x | 29.1 | 5160 (683/773/2995) | 90.4 | 283.2 | 233.2 | 287.7 | PASS |
| `topo_dw_chip_25mbs` | topology | `-Os` | `natacc_cmdq_dw` | 173.75 | 176.1 | 1.01x | 24.2 | 5517 (683/1382/2742) | 90.4 | 296.2 | 246.1 | 301.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-O2` | `natacc_target` | 175.22 | 180.2 | 1.03x | 46.5 | 3806 (576/730/1915) | 71.7 | 214.0 | 197.0 | 208.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-O2` | `natacc_cmdq` | 175.22 | 180.2 | 1.03x | 40.6 | 4223 (846/727/2052) | 71.7 | 233.2 | 220.6 | 233.2 | PASS |
| `dma2_sync_parity` | dma2_modes | `-O2` | `natacc_cmdq_dw` | 174.75 | 180.2 | 1.03x | 33.5 | 4745 (846/1137/2164) | 71.7 | 242.7 | 227.1 | 242.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-Os` | `natacc_target` | 174.65 | 180.2 | 1.03x | 29.9 | 5003 (614/902/2782) | 71.7 | 219.2 | 204.6 | 219.2 | PASS |
| `dma2_sync_parity` | dma2_modes | `-Os` | `natacc_cmdq` | 174.62 | 180.2 | 1.03x | 27.1 | 5204 (910/898/2676) | 71.7 | 262.2 | 238.2 | 248.7 | PASS |
| `dma2_sync_parity` | dma2_modes | `-Os` | `natacc_cmdq_dw` | 174.26 | 180.2 | 1.03x | 23.9 | 5439 (910/1351/2466) | 71.7 | 265.8 | 247.2 | 259.2 | PASS |
| `dma2_async_parity` | dma2_modes | `-O2` | `natacc_target` | 175.39 | 180.2 | 1.03x | 47.8 | 3708 (576/632/1915) | 71.7 | 214.0 | 197.0 | 206.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-O2` | `natacc_cmdq` | 175.39 | 180.2 | 1.03x | 41.6 | 4146 (850/611/2087) | 71.7 | 230.7 | 218.3 | 230.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-O2` | `natacc_cmdq_dw` | 174.74 | 180.2 | 1.03x | 33.5 | 4741 (850/1135/2157) | 71.7 | 242.7 | 226.7 | 242.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-Os` | `natacc_target` | 174.79 | 180.2 | 1.03x | 30.7 | 4939 (614/816/2804) | 71.7 | 218.3 | 202.6 | 217.7 | PASS |
| `dma2_async_parity` | dma2_modes | `-Os` | `natacc_cmdq` | 174.76 | 180.2 | 1.03x | 28.4 | 5106 (913/792/2679) | 71.7 | 247.2 | 231.6 | 247.2 | PASS |
| `dma2_async_parity` | dma2_modes | `-Os` | `natacc_cmdq_dw` | 174.31 | 180.2 | 1.03x | 24.0 | 5431 (913/1315/2488) | 71.7 | 265.8 | 243.2 | 258.7 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-O2` | `natacc_target` | 175.21 | 180.2 | 1.03x | 47.0 | 3766 (576/653/1952) | 71.7 | 214.0 | 197.0 | 207.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-O2` | `natacc_cmdq` | 175.20 | 180.2 | 1.03x | 41.1 | 4185 (850/620/2117) | 71.7 | 231.2 | 218.6 | 231.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-O2` | `natacc_cmdq_dw` | 174.86 | 180.2 | 1.03x | 32.5 | 4808 (850/1165/2194) | 71.7 | 245.2 | 229.7 | 245.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-Os` | `natacc_target` | 174.75 | 180.2 | 1.03x | 30.4 | 4963 (614/803/2842) | 71.7 | 218.3 | 202.1 | 217.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-Os` | `natacc_cmdq` | 174.72 | 180.2 | 1.03x | 28.3 | 5114 (913/769/2710) | 71.7 | 247.2 | 232.1 | 247.2 | PASS |
| `dma2_hw_sg_parity` | dma2_modes | `-Os` | `natacc_cmdq_dw` | 174.29 | 180.2 | 1.03x | 21.3 | 5623 (913/1373/2616) | 71.7 | 265.8 | 245.7 | 261.2 | PASS |
| `cache_cold_start` | cache_scale | `-O2` | `natacc_target` | 172.41 | 192.7 | 1.12x | 32.5 | 4412 (597/643/2567) | 50.0 | 116.1 | 103.7 | 105.3 | PASS |
| `cache_cold_start` | cache_scale | `-O2` | `natacc_cmdq` | 170.28 | 192.7 | 1.13x | 23.6 | 5112 (1070/625/2757) | 50.0 | 128.3 | 125.2 | 128.3 | PASS |
| `cache_cold_start` | cache_scale | `-O2` | `natacc_cmdq_dw` | 170.28 | 192.7 | 1.13x | 12.8 | 5778 (1070/1257/2792) | 50.0 | 156.5 | 136.7 | 156.5 | PASS |
| `cache_cold_start` | cache_scale | `-Os` | `natacc_target` | 172.41 | 192.7 | 1.12x | 18.1 | 5356 (651/777/3211) | 50.0 | 116.1 | 109.7 | 110.8 | PASS |
| `cache_cold_start` | cache_scale | `-Os` | `natacc_cmdq` | 170.28 | 192.7 | 1.13x | 8.5 | 6062 (1166/769/3337) | 50.0 | 156.5 | 136.2 | 156.5 | PASS |
| `cache_cold_start` | cache_scale | `-Os` | `natacc_cmdq_dw` | 168.60 | 192.7 | 1.14x | 8.9 | 6095 (1166/1445/2687) | 50.0 | 156.5 | 147.7 | 156.5 | PASS |
| `cache_warm_steady` | cache_scale | `-O2` | `natacc_target` | 174.63 | 176.1 | 1.01x | 38.7 | 4440 (552/616/2644) | 100.0 | 126.0 | 116.1 | 126.0 | PASS |
| `cache_warm_steady` | cache_scale | `-O2` | `natacc_cmdq` | 174.62 | 176.1 | 1.01x | 39.0 | 4422 (598/615/2577) | 100.0 | 126.7 | 125.2 | 128.3 | PASS |
| `cache_warm_steady` | cache_scale | `-O2` | `natacc_cmdq_dw` | 174.55 | 176.1 | 1.01x | 30.4 | 5042 (598/1160/2654) | 100.0 | 146.3 | 136.7 | 156.5 | PASS |
| `cache_warm_steady` | cache_scale | `-Os` | `natacc_target` | 174.56 | 176.1 | 1.01x | 24.6 | 5463 (573/742/3399) | 100.0 | 126.0 | 116.1 | 126.0 | PASS |
| `cache_warm_steady` | cache_scale | `-Os` | `natacc_cmdq` | 174.56 | 176.1 | 1.01x | 24.0 | 5508 (623/741/3389) | 100.0 | 146.3 | 136.2 | 156.5 | PASS |
| `cache_warm_steady` | cache_scale | `-Os` | `natacc_cmdq_dw` | 174.83 | 176.1 | 1.01x | 20.3 | 5766 (623/1365/3022) | 100.0 | 156.5 | 147.7 | 156.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-O2` | `natacc_target` | 77.45 | 80.8 | 1.04x | 32.0 | 3363 (565/574/1751) | 25.8 | 116.5 | 95.1 | 116.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-O2` | `natacc_cmdq` | 76.93 | 80.8 | 1.05x | 12.6 | 4306 (1088/663/1907) | 50.0 | 180.0 | 161.6 | 180.0 | PASS |
| `cache_same_set_conflict` | cache_scale | `-O2` | `natacc_cmdq_dw` | 75.92 | 80.8 | 1.06x | 3.7 | 4856 (1088/1598/1505) | 50.0 | 211.5 | 188.6 | 211.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-Os` | `natacc_target` | 77.16 | 80.8 | 1.05x | 24.2 | 3763 (685/740/1788) | 25.8 | 131.5 | 108.1 | 131.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-Os` | `natacc_cmdq` | 76.08 | 80.8 | 1.06x | 6.7 | 4696 (1261/911/1781) | 50.0 | 211.5 | 191.1 | 211.5 | PASS |
| `cache_same_set_conflict` | cache_scale | `-Os` | `natacc_cmdq_dw` | 75.57 | 80.8 | 1.07x | 0.0 | 5098 (1261/1952/1102) | 50.0 | 246.0 | 218.6 | 246.0 | PASS |
| `cache_scale_64f` | cache_scale | `-O2` | `natacc_target` | 291.30 | 330.4 | 1.13x | 1.0 | 1608 (538/437/338) | 100.0 | 271.0 | 272.5 | 261.0 | PASS |
| `cache_scale_64f` | cache_scale | `-O2` | `natacc_cmdq` | 277.15 | 330.4 | 1.19x | 1.0 | 1690 (590/438/363) | 100.0 | 671.0 | 671.0 | 659.5 | PASS |
| `cache_scale_64f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 215.47 | 330.4 | 1.53x | 0.6 | 2186 (590/931/361) | 100.0 | 1020.0 | 1021.6 | 1010.2 | PASS |
| `cache_scale_64f` | cache_scale | `-Os` | `natacc_target` | 252.68 | 330.4 | 1.31x | 0.6 | 1861 (575/556/383) | 100.0 | 292.1 | 298.0 | 281.1 | PASS |
| `cache_scale_64f` | cache_scale | `-Os` | `natacc_cmdq` | 239.34 | 330.4 | 1.38x | 0.6 | 1966 (632/556/424) | 100.0 | 936.9 | 937.9 | 936.7 | PASS |
| `cache_scale_64f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 183.58 | 330.4 | 1.80x | 0.5 | 2570 (632/1136/431) | 100.0 | 3154.0 | 3161.2 | 3150.2 | PASS |
| `cache_scale_128f` | cache_scale | `-O2` | `natacc_target` | 289.73 | 330.4 | 1.14x | 1.0 | 1617 (550/440/332) | 100.0 | 273.1 | 279.0 | 267.5 | PASS |
| `cache_scale_128f` | cache_scale | `-O2` | `natacc_cmdq` | 263.87 | 330.4 | 1.25x | 0.7 | 1782 (652/441/385) | 100.0 | 1118.9 | 1122.4 | 1110.9 | PASS |
| `cache_scale_128f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 206.37 | 330.4 | 1.60x | 0.5 | 2284 (652/936/388) | 100.0 | 1691.0 | 1692.3 | 1681.2 | PASS |
| `cache_scale_128f` | cache_scale | `-Os` | `natacc_target` | 250.04 | 330.4 | 1.32x | 0.6 | 1881 (589/561/382) | 100.0 | 299.4 | 304.1 | 293.4 | PASS |
| `cache_scale_128f` | cache_scale | `-Os` | `natacc_cmdq` | 226.41 | 330.4 | 1.46x | 0.6 | 2080 (701/560/456) | 100.0 | 1622.3 | 1622.3 | 1617.4 | PASS |
| `cache_scale_128f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 175.94 | 330.4 | 1.88x | 0.4 | 2682 (701/1135/469) | 100.0 | 3929.5 | 3936.7 | 3925.7 | PASS |
| `cache_scale_256f` | cache_scale | `-O2` | `natacc_target` | 285.86 | 330.4 | 1.16x | 0.7 | 1643 (568/450/330) | 100.0 | 279.7 | 280.9 | 269.4 | PASS |
| `cache_scale_256f` | cache_scale | `-O2` | `natacc_cmdq` | 239.06 | 330.4 | 1.38x | 0.6 | 1969 (772/447/438) | 100.0 | 2011.3 | 2011.3 | 1999.9 | PASS |
| `cache_scale_256f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 190.32 | 330.4 | 1.74x | 0.5 | 2478 (772/944/444) | 100.0 | 3022.3 | 3023.2 | 3012.0 | PASS |
| `cache_scale_256f` | cache_scale | `-Os` | `natacc_target` | 245.38 | 330.4 | 1.35x | 0.6 | 1917 (613/572/382) | 100.0 | 305.9 | 310.4 | 299.4 | PASS |
| `cache_scale_256f` | cache_scale | `-Os` | `natacc_cmdq` | 203.94 | 330.4 | 1.62x | 0.5 | 2311 (836/571/534) | 100.0 | 2985.1 | 2984.8 | 2985.1 | PASS |
| `cache_scale_256f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 162.50 | 330.4 | 2.03x | 0.4 | 2905 (836/1132/545) | 100.0 | 5470.5 | 5476.7 | 5465.7 | PASS |
| `cache_scale_512f` | cache_scale | `-O2` | `natacc_target` | 270.70 | 330.4 | 1.22x | 0.7 | 1736 (614/494/332) | 37.6 | 281.7 | 283.2 | 271.7 | PASS |
| `cache_scale_512f` | cache_scale | `-O2` | `natacc_cmdq` | 174.17 | 330.4 | 1.90x | 0.4 | 2709 (1191/542/622) | 41.1 | 4498.1 | 4501.6 | 4490.1 | PASS |
| `cache_scale_512f` | cache_scale | `-O2` | `natacc_cmdq_dw` | 146.03 | 330.4 | 2.26x | 0.4 | 3235 (1190/1054/628) | 41.1 | 7661.0 | 7661.0 | 7652.0 | PASS |
| `cache_scale_512f` | cache_scale | `-Os` | `natacc_target` | 230.95 | 330.4 | 1.43x | 0.6 | 2038 (679/622/383) | 37.2 | 305.9 | 310.4 | 299.4 | PASS |
| `cache_scale_512f` | cache_scale | `-Os` | `natacc_cmdq` | 146.41 | 330.4 | 2.26x | 0.4 | 3227 (1319/692/782) | 41.1 | 7402.5 | 7402.5 | 7391.5 | PASS |
| `cache_scale_512f` | cache_scale | `-Os` | `natacc_cmdq_dw` | 124.88 | 330.4 | 2.65x | 0.3 | 3786 (1319/1221/789) | 41.1 | 10872.2 | 10868.5 | 10872.2 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-O2` | `natacc_target` | 175.47 | 180.2 | 1.03x | 68.0 | 2221 (562/636/548) | 85.8 | 214.0 | 197.0 | 203.7 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-O2` | `natacc_cmdq` | 175.46 | 180.2 | 1.03x | 64.9 | 2442 (699/617/642) | 85.8 | 224.7 | 217.7 | 224.7 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-O2` | `natacc_cmdq_dw` | 175.02 | 180.2 | 1.03x | 56.9 | 3006 (699/1153/671) | 85.8 | 237.2 | 227.6 | 237.2 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-Os` | `natacc_target` | 175.01 | 180.2 | 1.03x | 61.9 | 2659 (589/798/709) | 85.8 | 218.3 | 199.6 | 212.2 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-Os` | `natacc_cmdq` | 175.00 | 180.2 | 1.03x | 57.7 | 2951 (739/774/861) | 85.8 | 238.7 | 228.1 | 238.7 | PASS |
| `micro_tick0_first_tail` | micro_timing | `-Os` | `natacc_cmdq_dw` | 174.46 | 180.2 | 1.03x | 48.9 | 3570 (739/1376/887) | 85.8 | 265.8 | 243.7 | 251.7 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-O2` | `natacc_cmdq` | 19.89 | 32.7 | 1.64x | 63.0 | 5047 (1127/876/1699) | 40.0 | 112.2 | 33.7 | 112.2 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-O2` | `natacc_cmdq_dw` | 20.96 | 32.7 | 1.56x | 51.8 | 6342 (1127/2083/1988) | 40.0 | 96.2 | 41.2 | 96.2 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-Os` | `natacc_cmdq` | 19.48 | 32.7 | 1.68x | 53.6 | 6441 (1323/1226/2493) | 40.0 | 118.7 | 38.2 | 118.7 | PASS |
| `micro_q1_40us_boundary` | micro_timing | `-Os` | `natacc_cmdq_dw` | 20.27 | 32.7 | 1.61x | 42.0 | 7868 (1323/2551/2648) | 40.0 | 106.2 | 47.2 | 106.2 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-O2` | `natacc_cmdq` | 18.52 | 32.7 | 1.76x | 65.2 | 5063 (1127/876/1842) | 40.0 | 135.2 | 34.7 | 135.2 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-O2` | `natacc_cmdq_dw` | 18.04 | 32.7 | 1.81x | 57.7 | 6305 (1127/2083/1870) | 40.0 | 144.2 | 45.7 | 144.2 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-Os` | `natacc_cmdq` | 18.01 | 32.7 | 1.81x | 56.8 | 6445 (1323/1231/2476) | 40.0 | 144.7 | 43.2 | 144.7 | PASS |
| `micro_q1_80us_full_wire` | micro_timing | `-Os` | `natacc_cmdq_dw` | 17.19 | 32.7 | 1.90x | 50.0 | 7802 (1323/2551/2496) | 40.0 | 161.2 | 61.2 | 161.2 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-O2` | `natacc_cmdq` | 2.88 | 0.0 | 1.00x | 79.9 | 33224 (1933/29283/1246) | 0.0 | 4746.7 | 636.3 | 4746.7 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-O2` | `natacc_cmdq_dw` | 2.81 | 0.0 | 1.00x | 77.8 | 37400 (1934/33440/1264) | 0.0 | 4877.7 | 743.3 | 4877.7 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-Os` | `natacc_cmdq` | 2.77 | 0.0 | 1.00x | 76.5 | 40388 (1865/35534/2093) | 0.0 | 4974.7 | 846.8 | 4974.7 | PASS |
| `micro_ctrl_inv_same_flow_order` | micro_timing | `-Os` | `natacc_cmdq_dw` | 2.75 | 0.0 | 1.00x | 75.8 | 41726 (1865/36860/2105) | 0.0 | 5005.7 | 851.8 | 5005.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-O2` | `natacc_target` | 3.81 | 0.0 | 1.00x | 97.3 | 3369 (481/1030/1109) | 60.0 | 2085.2 | 53.3 | 2085.2 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-O2` | `natacc_cmdq` | 3.76 | 0.0 | 1.00x | 96.3 | 4707 (1566/1206/1217) | 0.0 | 2126.7 | 68.3 | 2126.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-O2` | `natacc_cmdq_dw` | 3.72 | 0.0 | 1.00x | 95.3 | 5978 (1566/2464/1234) | 0.0 | 2149.7 | 78.3 | 2149.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-Os` | `natacc_target` | 3.79 | 0.0 | 1.00x | 96.5 | 4334 (596/1352/1530) | 60.0 | 2097.7 | 62.3 | 2097.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-Os` | `natacc_cmdq` | 3.73 | 0.0 | 1.00x | 95.3 | 6017 (1854/1626/1702) | 0.0 | 2148.7 | 80.8 | 2148.7 | PASS |
| `micro_mixed_usb_isolation` | micro_timing | `-Os` | `natacc_cmdq_dw` | 3.69 | 0.0 | 1.00x | 94.2 | 7415 (1854/3013/1714) | 0.0 | 2173.2 | 91.3 | 2173.2 | PASS |
| `slow_punt_cap1` | slow_path | `-O2` | `natacc_target` | 173.85 | 178.3 | 1.01x | 44.2 | 3936 (532/579/2270) | 95.2 | 218.3 | 218.3 | 205.7 | PASS |
| `slow_punt_cap1` | slow_path | `-O2` | `natacc_cmdq` | 173.85 | 178.3 | 1.01x | 45.8 | 3826 (574/575/2120) | 95.2 | 223.2 | 218.3 | 227.7 | PASS |
| `slow_punt_cap1` | slow_path | `-O2` | `natacc_cmdq_dw` | 173.80 | 178.3 | 1.01x | 39.0 | 4327 (573/1086/2112) | 95.2 | 236.2 | 229.1 | 242.2 | PASS |
| `slow_punt_cap1` | slow_path | `-Os` | `natacc_target` | 173.80 | 178.3 | 1.01x | 30.9 | 4894 (553/720/2952) | 95.2 | 218.3 | 218.3 | 215.7 | PASS |
| `slow_punt_cap1` | slow_path | `-Os` | `natacc_cmdq` | 173.80 | 178.3 | 1.01x | 30.1 | 4951 (599/713/2966) | 95.2 | 239.7 | 230.1 | 242.7 | PASS |
| `slow_punt_cap1` | slow_path | `-Os` | `natacc_cmdq_dw` | 173.75 | 178.3 | 1.01x | 29.3 | 5013 (600/1308/2441) | 95.2 | 257.7 | 253.7 | 257.7 | PASS |
| `slow_punt_cap4` | slow_path | `-O2` | `natacc_target` | 173.85 | 178.3 | 1.01x | 53.0 | 3978 (533/581/2285) | 95.2 | 218.3 | 218.3 | 207.2 | PASS |
| `slow_punt_cap4` | slow_path | `-O2` | `natacc_cmdq` | 173.85 | 178.3 | 1.01x | 54.3 | 3865 (576/577/2131) | 95.2 | 223.2 | 218.3 | 228.7 | PASS |
| `slow_punt_cap4` | slow_path | `-O2` | `natacc_cmdq_dw` | 173.80 | 178.3 | 1.01x | 48.7 | 4338 (579/1085/2093) | 95.2 | 236.2 | 229.1 | 244.2 | PASS |
| `slow_punt_cap4` | slow_path | `-Os` | `natacc_target` | 173.80 | 178.3 | 1.01x | 41.6 | 4944 (555/723/2967) | 95.2 | 218.3 | 218.3 | 216.7 | PASS |
| `slow_punt_cap4` | slow_path | `-Os` | `natacc_cmdq` | 173.80 | 178.3 | 1.01x | 40.9 | 5003 (601/716/2983) | 95.2 | 239.7 | 230.1 | 243.7 | PASS |
| `slow_punt_cap4` | slow_path | `-Os` | `natacc_cmdq_dw` | 173.75 | 178.3 | 1.01x | 39.5 | 5115 (606/1307/2507) | 95.2 | 259.7 | 253.7 | 259.7 | PASS |
| `slow_punt_cap32` | slow_path | `-O2` | `natacc_target` | 173.85 | 178.3 | 1.01x | 70.7 | 4120 (551/576/2316) | 95.2 | 218.3 | 218.3 | 207.2 | PASS |
| `slow_punt_cap32` | slow_path | `-O2` | `natacc_cmdq` | 173.85 | 178.3 | 1.01x | 71.5 | 4010 (593/572/2164) | 95.2 | 223.2 | 218.3 | 228.7 | PASS |
| `slow_punt_cap32` | slow_path | `-O2` | `natacc_cmdq_dw` | 173.81 | 178.3 | 1.01x | 68.5 | 4432 (588/1086/2077) | 95.2 | 236.2 | 229.1 | 244.2 | PASS |
| `slow_punt_cap32` | slow_path | `-Os` | `natacc_target` | 173.80 | 178.3 | 1.01x | 63.5 | 5140 (569/722/3029) | 95.2 | 218.3 | 218.3 | 216.7 | PASS |
| `slow_punt_cap32` | slow_path | `-Os` | `natacc_cmdq` | 173.80 | 178.3 | 1.01x | 63.0 | 5206 (615/715/3052) | 95.2 | 239.7 | 230.1 | 243.7 | PASS |
| `slow_punt_cap32` | slow_path | `-Os` | `natacc_cmdq_dw` | 173.75 | 178.3 | 1.01x | 62.2 | 5318 (616/1307/2578) | 95.2 | 259.7 | 253.7 | 259.7 | PASS |
| `sustain_t2_20ms` | sustained | `-O2` | `natacc_target` | 174.65 | 176.1 | 1.01x | 41.3 | 4282 (553/632/2506) | 94.2 | 218.3 | 218.3 | 204.2 | PASS |
| `sustain_t2_20ms` | sustained | `-O2` | `natacc_cmdq` | 174.65 | 176.1 | 1.01x | 40.3 | 4355 (609/624/2528) | 94.2 | 219.2 | 218.3 | 225.2 | PASS |
| `sustain_t2_20ms` | sustained | `-O2` | `natacc_cmdq_dw` | 174.61 | 176.1 | 1.01x | 37.0 | 4601 (609/1148/2250) | 94.2 | 230.6 | 229.1 | 239.2 | PASS |
| `sustain_t2_20ms` | sustained | `-Os` | `natacc_target` | 174.61 | 176.1 | 1.01x | 28.3 | 5234 (575/787/3158) | 94.2 | 218.3 | 218.3 | 213.7 | PASS |
| `sustain_t2_20ms` | sustained | `-Os` | `natacc_cmdq` | 174.61 | 176.1 | 1.01x | 29.2 | 5169 (636/774/3040) | 94.2 | 235.2 | 231.1 | 241.2 | PASS |
| `sustain_t2_20ms` | sustained | `-Os` | `natacc_cmdq_dw` | 174.55 | 176.1 | 1.01x | 26.1 | 5395 (636/1380/2668) | 94.2 | 252.7 | 244.6 | 254.2 | PASS |
| `sustain_t2_100ms` | sustained | `-O2` | `natacc_target` | 175.01 | 175.2 | 1.00x | 40.4 | 4355 (548/628/2587) | 98.8 | 218.3 | 218.3 | 204.2 | PASS |
| `sustain_t2_100ms` | sustained | `-O2` | `natacc_cmdq` | 175.01 | 175.2 | 1.00x | 40.4 | 4355 (560/625/2578) | 98.8 | 218.3 | 218.3 | 204.7 | PASS |
| `sustain_t2_100ms` | sustained | `-O2` | `natacc_cmdq_dw` | 174.99 | 175.2 | 1.00x | 37.8 | 4547 (560/1143/2252) | 98.8 | 219.2 | 218.3 | 219.2 | PASS |
| `sustain_t2_100ms` | sustained | `-Os` | `natacc_target` | 174.99 | 175.2 | 1.00x | 28.1 | 5256 (567/784/3191) | 98.8 | 218.3 | 218.3 | 213.7 | PASS |
| `sustain_t2_100ms` | sustained | `-Os` | `natacc_cmdq` | 174.99 | 175.2 | 1.00x | 27.9 | 5272 (579/775/3203) | 98.8 | 218.3 | 218.3 | 214.2 | PASS |
| `sustain_t2_100ms` | sustained | `-Os` | `natacc_cmdq_dw` | 174.97 | 175.2 | 1.00x | 27.8 | 5277 (579/1379/2611) | 98.8 | 229.7 | 218.3 | 229.7 | PASS |
| `sustain_t2_500ms` | sustained | `-O2` | `natacc_target` | 174.98 | 175.0 | 1.00x | 40.2 | 4376 (548/627/2610) | 99.8 | 218.3 | 218.3 | 204.2 | PASS |
| `sustain_t2_500ms` | sustained | `-O2` | `natacc_cmdq` | 174.98 | 175.0 | 1.00x | 40.4 | 4362 (550/625/2595) | 99.8 | 218.3 | 218.3 | 204.7 | PASS |
| `sustain_t2_500ms` | sustained | `-O2` | `natacc_cmdq_dw` | 174.97 | 175.0 | 1.00x | 37.9 | 4541 (550/1143/2257) | 99.8 | 219.2 | 218.3 | 219.2 | PASS |
| `sustain_t2_500ms` | sustained | `-Os` | `natacc_target` | 174.97 | 175.0 | 1.00x | 27.9 | 5270 (565/783/3207) | 99.8 | 218.3 | 218.3 | 213.7 | PASS |
| `sustain_t2_500ms` | sustained | `-Os` | `natacc_cmdq` | 174.97 | 175.0 | 1.00x | 27.5 | 5303 (568/775/3245) | 99.8 | 218.3 | 218.3 | 214.2 | PASS |
| `sustain_t2_500ms` | sustained | `-Os` | `natacc_cmdq_dw` | 174.97 | 175.0 | 1.00x | 28.0 | 5267 (568/1379/2613) | 99.8 | 229.7 | 218.3 | 229.7 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-O2` | `natacc_target` | 290.66 | 330.0 | 1.14x | 0.4 | 1627 (550/434/349) | 98.2 | 271.8 | 272.8 | 261.3 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-O2` | `natacc_cmdq` | 285.30 | 330.0 | 1.16x | 0.4 | 1659 (571/434/359) | 98.2 | 1824.4 | 1825.2 | 1813.7 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-O2` | `natacc_cmdq_dw` | 221.95 | 330.0 | 1.49x | 0.1 | 2139 (571/928/343) | 98.2 | 4130.4 | 4134.1 | 4122.7 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-Os` | `natacc_target` | 254.86 | 330.0 | 1.29x | 0.1 | 1863 (582/553/381) | 98.2 | 288.3 | 289.2 | 278.2 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-Os` | `natacc_cmdq` | 248.84 | 330.0 | 1.33x | 0.1 | 1908 (604/553/402) | 98.2 | 2849.6 | 2849.6 | 2838.6 | PASS |
| `sustain_t4_256f_100ms` | sustained | `-Os` | `natacc_cmdq_dw` | 189.23 | 330.0 | 1.74x | 0.1 | 2509 (604/1135/406) | 98.2 | 25102.3 | 25104.1 | 25091.3 | PASS |
| `res_inflight_1` | resource_sweep | `-O2` | `natacc_cmdq` | 77.85 | 254.9 | 3.27x | 3.4 | 5574 (2189/1390/1235) | 0.0 | 5450.9 | 4161.9 | 5450.9 | PASS |
| `res_inflight_1` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 75.85 | 254.9 | 3.36x | 1.8 | 5817 (2099/2113/942) | 0.0 | 5602.6 | 4287.9 | 5602.6 | PASS |
| `res_inflight_1` | resource_sweep | `-Os` | `natacc_cmdq` | 75.81 | 254.9 | 3.36x | 1.2 | 5858 (2440/1491/1154) | 0.0 | 5640.6 | 4323.4 | 5649.3 | PASS |
| `res_inflight_1` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.28 | 254.9 | 3.63x | 0.0 | 6396 (2348/2235/1064) | 0.0 | 6033.8 | 4728.2 | 6066.7 | PASS |
| `res_inflight_2` | resource_sweep | `-O2` | `natacc_cmdq` | 77.69 | 254.9 | 3.28x | 3.8 | 5567 (2201/1383/1247) | 0.0 | 5474.9 | 4160.4 | 5474.9 | PASS |
| `res_inflight_2` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 75.94 | 254.9 | 3.36x | 1.7 | 5814 (2091/2111/959) | 0.0 | 5594.7 | 4279.1 | 5594.7 | PASS |
| `res_inflight_2` | resource_sweep | `-Os` | `natacc_cmdq` | 75.87 | 254.9 | 3.36x | 1.3 | 5848 (2445/1460/1182) | 0.0 | 5592.6 | 4317.6 | 5612.3 | PASS |
| `res_inflight_2` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.45 | 254.9 | 3.62x | 0.0 | 6380 (2331/2231/1059) | 0.0 | 6054.2 | 4765.1 | 6058.1 | PASS |
| `res_inflight_4` | resource_sweep | `-O2` | `natacc_cmdq` | 77.69 | 254.9 | 3.28x | 3.8 | 5567 (2201/1383/1247) | 0.0 | 5474.9 | 4160.4 | 5474.9 | PASS |
| `res_inflight_4` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 75.94 | 254.9 | 3.36x | 1.7 | 5814 (2091/2111/959) | 0.0 | 5594.7 | 4279.1 | 5594.7 | PASS |
| `res_inflight_4` | resource_sweep | `-Os` | `natacc_cmdq` | 75.87 | 254.9 | 3.36x | 1.3 | 5848 (2445/1460/1182) | 0.0 | 5592.6 | 4317.6 | 5612.3 | PASS |
| `res_inflight_4` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.45 | 254.9 | 3.62x | 0.0 | 6380 (2331/2231/1059) | 0.0 | 6054.2 | 4765.1 | 6058.1 | PASS |
| `res_inflight_8` | resource_sweep | `-O2` | `natacc_cmdq` | 77.69 | 254.9 | 3.28x | 3.8 | 5567 (2201/1383/1247) | 0.0 | 5474.9 | 4160.4 | 5474.9 | PASS |
| `res_inflight_8` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 75.94 | 254.9 | 3.36x | 1.7 | 5814 (2091/2111/959) | 0.0 | 5594.7 | 4279.1 | 5594.7 | PASS |
| `res_inflight_8` | resource_sweep | `-Os` | `natacc_cmdq` | 75.87 | 254.9 | 3.36x | 1.3 | 5848 (2445/1460/1182) | 0.0 | 5592.6 | 4317.6 | 5612.3 | PASS |
| `res_inflight_8` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.45 | 254.9 | 3.62x | 0.0 | 6380 (2331/2231/1059) | 0.0 | 6054.2 | 4765.1 | 6058.1 | PASS |
| `res_inflight_16` | resource_sweep | `-O2` | `natacc_cmdq` | 77.69 | 254.9 | 3.28x | 3.8 | 5567 (2201/1383/1247) | 0.0 | 5474.9 | 4160.4 | 5474.9 | PASS |
| `res_inflight_16` | resource_sweep | `-O2` | `natacc_cmdq_dw` | 75.94 | 254.9 | 3.36x | 1.7 | 5814 (2091/2111/959) | 0.0 | 5594.7 | 4279.1 | 5594.7 | PASS |
| `res_inflight_16` | resource_sweep | `-Os` | `natacc_cmdq` | 75.87 | 254.9 | 3.36x | 1.3 | 5848 (2445/1460/1182) | 0.0 | 5592.6 | 4317.6 | 5612.3 | PASS |
| `res_inflight_16` | resource_sweep | `-Os` | `natacc_cmdq_dw` | 70.45 | 254.9 | 3.62x | 0.0 | 6380 (2331/2231/1059) | 0.0 | 6054.2 | 4765.1 | 6058.1 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-O2` | `natacc_cmdq` | 9.84 | 12.8 | 1.09x | 80.5 | 4370 (1163/828/1293) | 33.3 | 59.2 | 24.5 | 59.2 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-O2` | `natacc_cmdq_dw` | 9.69 | 12.8 | 1.11x | 74.9 | 5701 (1163/2015/1432) | 33.3 | 71.2 | 31.0 | 71.2 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-Os` | `natacc_cmdq` | 9.76 | 12.8 | 1.10x | 75.6 | 5503 (1367/1150/1939) | 33.3 | 70.2 | 28.0 | 70.2 | PASS |
| `neg_dma2_err_isolation` | negative_faults | `-Os` | `natacc_cmdq_dw` | 9.57 | 12.8 | 1.12x | 69.4 | 7036 (1367/2467/1953) | 33.3 | 83.2 | 36.0 | 83.2 | PASS |

## Gate Results (2234/2234 PASS)

All configured independent-oracle, parity, and performance gates PASSED.
