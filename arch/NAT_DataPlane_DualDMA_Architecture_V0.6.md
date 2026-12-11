# U380 5G NR RedCap MiFi — V0.6 架构方案（G1 签收候选版）

> **版本定位**：在 V0.5「零 Cache + 双轻量 DMA 流水线（DAE）」正确轨道上，**全量闭环 V05-01 ~ V05-04（4 项 G1 阻塞项）及全部 6 项非阻塞项**，并建立「C 头文件为唯一事实源（SSOT）」的跨语言自动化校验机制。  
> **目标速率**：**5G NR RedCap 双向峰值 — 下行 220 Mbps（27.5 MB/s）+ 上行 110 Mbps（13.75 MB/s）= 330 Mbps（41.25 MB/s）**  
> **配套交付**：`nat_dataplane_spec_v06.h`、`Pipeline_Timing_And_Capability_Analysis_V0.6.md`、`verify_v06_ssot.c`、`verify_v06_ssot.py`、`arch_v06_p1.zip`

---

## 1. 版本演进矩阵（V0.1 → V0.6，闭环 NB-6）

| 版本 | 核心路线 | 硬件 Cache | 关键里程碑 / 修正 |
| :--- | :--- | ---: | :--- |
| **V0.1** | 64B 热表 + Bus-Level Cache 初版 | 16 KB | 建立 Core0/Core1/Core2 三核分工 |
| **V0.2** | 32B 热表压缩 + Client 表 | 16.5 KB | 闭环 PR #1 11/11 决策（B1~B7, D1~D4） |
| **V0.3** | 产品拍板不考 64B 线速 → 零 Cache 直读 | 0 KB | 闭环 R2-01~R2-14，裁减 16.5 KB Cache |
| **V0.4** | N22 升格为 RNDIS↔DTD↔SDIO 通用二传手 | 0 KB | 引入 16B `pkt_meta_t` 三段中继 + SG-DMA 零拷贝 |
| **V0.5** | 双轻量 DMA（Ch0 搬移 + Ch1 32B 预取） | 0 KB | DAE Ping-Pong 隐藏 DDR 延时，结构性免疫 P4 抖动 |
| **V0.6** | **G1 签收候选版（当前，5G NR RedCap 口径）** | **0 KB** | **闭环 V05-01~V05-04 + 6 项非阻塞 + C/Py SSOT 校验 + NR RedCap 330 Mbps 流水线时序** |

---

## 2. 四项 G1 阻塞项闭环说明

### V05-01 [P0]：`NAT_PERM12_A_INV` 数学错误与跨语言单源校验
- **根因**：V0.3~V0.5 头文件误写 `2901U`（`2653 × 2901 mod 4096 = 4065 ≠ 1`），且仿真 `nat_model.py` 独立用 `pow()` 计算逆元，绕过了头文件常量。
- **V0.6 三重闭环**：
  1. 修正头文件 `#define NAT_PERM12_A_INV 2549U`（`2653 × 2549 = 6,762,497 = 1651 × 4096 + 1`）。
  2. 头文件内直接增加**编译期数学 `_Static_assert`**：`((NAT_PERM12_A * NAT_PERM12_A_INV) & 0xFFFU) == 1U` 与奇偶性校验。
  3. 新增 `verify_v06_ssot.c`（穷举 16,384 个 `(idx, port_gen)` 全量双射校验）与 `verify_v06_ssot.py`（Python 仿真直接解析 `nat_dataplane_spec_v06.h` 宏，**禁止独立算逆元**）。

### V05-02 [MAJOR]：彻底删除 `ip_csum_delta` / `l4_csum_delta`（对齐 D3）
- **修正**：删除 `nat_hot_entry_t` 的 `0x0C / 0x0E` 预计算差量字段（置为 `rsvd0 = 0`），Phase 2 现场按 RFC 1624 增量更新校验和（仅增加 ~20~30 cyc，已包含在 R2-02 的 150 cyc 基线内并被 DAE 掩盖）。
- **收益**：彻底解除与 TTL-1（B6）的耦合，且 WAN IP 变更时 Core0 只需改 1 个全局 `wan_ip` 寄存器/变量，**无需重建 4096 条热表（G5）**。

### V05-03 [MAJOR]：修正 P1 业务口径 CPU 占用率（NR RedCap 27.5 Kpps）
- **修正**：在 5G NR RedCap 双向 330 Mbps（1500B 满载 = **27.5 Kpps**）下，包间隔为 `36.4 µs`，在 `150 µs` 聚合超时窗内平均仅到达 **4.1 包**（凑满 8 包需 `291 µs > 150 µs`），因此 P1 仍实际走单包/小批同步或直通路径，**删去不成立的 1.8% 数字**。
- **修正后 P1 数据（27.5 Kpps @ 200 MHz）**：SRAM 包头直通 `500 cyc / 7,273 cyc =` **6.9% CPU**；DDR 包头直通 `750 cyc =` **10.3% CPU**（原 Cat.4 17 Kpps 历史口径为 4.3% / 6.4%）。P2 混合多端（**100 Kpps**，8 包仅需 `80 µs < 150 µs`）、P3、P4 均可正常成批。

### V05-04 [MAJOR]：新增 Gate G7（N22 DLM Slave Port 确认）与片上 SRAM 兜底测算
- **风险**：Andes N22 的 DLM（TCM）并非默认暴露 AXI Slave Port，若芯片集成未开 `DLM_SLV`，Ch1 无法直写 TCM。
- **V0.6 双轨定量方案（新增 Gate G7，归口 Core / SoC 集成团队）**：
  - **路径 A（首选，`NAT_CH1_DST_IS_DLM_SLV = 1`）**：开启 N22 DLM Slave Port，Phase 2 以 1 cyc 读 512 B Ping-Pong，有效耗时 **~215 cyc/包**（100 Kpps P2 占 **10.8%**，300 Kpps P4 占 **32.2%**）。
  - **路径 B（兜底，`NAT_CH1_DST_IS_DLM_SLV = 0`）**：512 B Ping-Pong 放在紧耦合片上 SRAM（按 3~5 cyc/字读延迟，每 32B 表项多 `+24~32 cyc`），有效耗时 **~245 cyc/包**（100 Kpps P2 占 **12.3%**，300 Kpps P4 占 **36.7%**）——**即便没有 DLM Slave Port，双 DMA 架构依然大幅优于 16.5 KB Cache，无悬崖风险！**

---

## 3. 六项非阻塞项闭环清单

1. **NB-1（V0.3 对比列口径统一）**：下表明确区分 DDR 头直通（750 cyc/包，与 V0.3 基线公式逐字一致）与 SRAM 头优化（500 cyc/包），并在表注保留原 Cat.4（17 Kpps 6.4% / 60 Kpps 22.5%）溯源。
2. **NB-2（Ch0 + Ch1 并发总线排队裕量）**：在 Ch1 单批取表预算中计入 `+150 cyc` Ch0 并发争用余量 → `T_Ch1_worst = 440 + 150 = 590 cyc`，仍远小于 `T_Phase2 (1,520 cyc)`，延时隐藏依然成立；在 NR RedCap 330 Mbps 下建议 DMA2（Ch0）有效带宽提升至 **≥ 200~250 MB/s**（64-bit @ 150~200 MHz，详见 `Pipeline_Timing_And_Capability_Analysis_V0.6.md`）。
3. **NB-3（Client 表偏移防漂移）**：`nat_client_entry_t` 固化 `flags @ 0x0B`、`dst_port @ 0x0C` 并加入 `offsetof()` `_Static_assert`。
4. **NB-4（16 包 RNDIS 聚合 → 2 × 8 包 Ch1 子批调度）**：1 个 16 包 RNDIS 聚合包进入 N22 后自动切分为 `sub0 = pkt[0..7]`（填 Ping）与 `sub1 = pkt[8..15]`（填 Pong），单次 USB 中断内即完成 Ping-Pong 预热与满流水切换（头文件增加 `_Static_assert(DP_AGG_MAX_PKTS % NAT_CH1_BATCH_MAX == 0)`）。
5. **NB-5（RCU 宽限期改推导宏）**：头文件由 `NAT_BATCH_MAX_CYC (1720)`、`NAT_DDR_L_MAX_CYC (600)` 与 `NAT_CORE2_FREQ_MHZ (200)` 自动推导 `NAT_RCU_GRACE_CYC = 4672 cyc` → `NAT_RCU_GRACE_US = 24 µs`，后续 ZCU102 实测 `L_max` 后只改 1 个宏。
6. **NB-6（版本演进矩阵）**：已补齐于本文 §1。

---

## 4. 修正后三代方案横向对比（5G NR RedCap 口径：Core2 @ 200 MHz，最坏 `L = 300 cyc`）

| 场景 | V0.2（16.5 KB Cache） | V0.3（0 KB 同步直读，DDR头） | **V0.6 Path A（DLM Slv）** | **V0.6 Path B（片上 SRAM）** |
| :--- | ---: | ---: | ---: | ---: |
| **P1 业务（27.5 Kpps, 330 Mbps, 1500B）** | 6.3% | **10.3%** | **6.9% (SRAM头) / 10.3% (DDR头)** | **6.9% / 10.3%**（同步/小批） |
| **P2 混合（100 Kpps, 8包成批）** | 22.8% | **37.5%** | **10.8%**（215 cyc/包） | **12.3%**（245 cyc/包） |
| **P3 64B 热流（300 Kpps, 256流）** | 68.4% | 112.5%（过载） | **32.2%**（0 丢包） | **36.7%**（0 丢包） |
| **P4 64B 抖动（300 Kpps, 2048流）** | **102.6%（丢包）** | 112.5%（过载） | **32.2%（免疫抖动）** | **36.7%（免疫抖动）** |
| **Ch1 最坏取表耗时（含 Ch0 争用）** | — | — | **~590 cyc ≪ 1,520 cyc** | **~590 cyc ≪ 1,760 cyc** |

> *注（NB-1 历史溯源）*：按同套周期模型（V0.2 456 cyc/包、V0.3 DDR 头 750 cyc/包、V0.6 Path A 215 cyc/包、Path B 245 cyc/包）回推原 LTE Cat.4 口径：P1（17 Kpps, 200 Mbps）对应 3.9% / 6.4% / 4.3%~6.4%；P2（60 Kpps）对应 13.7% / 22.5% / 6.5% / 7.4%。

---

## 5. 准入门禁更新（G1 ~ G7）

- **G1**：`nat_dataplane_spec_v06.h` 通过 `gcc -std=c11 -Wall -Wextra -Werror` 数学断言与 `verify_v06_ssot.c/py` 全量 16,384 端口双射校验。
- **G2~G6**：同 V0.3/V0.5（产品口径归档为 5G NR RedCap 220/110 Mbps、ZCU102 `L_max` 实测、Policer 验证、QEMU G5 先红后绿、Apache-2.0 `LICENSE` 与 6 NuttX 文件头）。
- **G7（新增，归口 Core/SoC 团队）**：RTL 冻结前书面确认 N22 是否开启 `DLM_SLV`（决定 `NAT_CH1_DST_IS_DLM_SLV = 1` 或 `0`）。
