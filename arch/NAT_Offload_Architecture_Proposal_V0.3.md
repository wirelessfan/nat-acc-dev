# U380 LTE Cat.4 MiFi NAT 硬件卸载架构提案（V0.3 — 零 Cache 直通版）

> **版本状态**：V0.3（采纳产品线拍板：**不要求 64B 最小帧线速不丢包**，裁减 16.5 KB Bus-Level DataCache）  
> **闭环范围**：全量闭环 R2-01 ~ R2-14（含 1 BLOCKER + 5 MAJOR），冻结 Batch B 头文件 `nat_offload_spec_v03.h`  
> **配套交付**：`nat_offload_spec_v03.h`、`nat_offload_arch_v03.png/.svg`、`nat_sim_v03.zip`

---

## 1. 核心架构拍板：为什么 V0.3 裁减 16.5 KB DataCache？

在产品线明确**不考核 64B 最小帧线速（300 Kpps）不丢包**后，基于 V0.3 仿真框架（Core2 @ 200 MHz，指令基线 `R = 150 cyc`，最坏 DDR 争用 `L = 300 cyc`）的定量结果非常清晰：

- **业务口径（200 Mbps @ 1500B ≈ 17 Kpps）**：0 KB 直通方案单包耗时 `750 cyc`（预算 `11,765 cyc`），Core2 利用率仅 **6.4%**（15.6× 余量）。
- **典型混合负载（60 Kpps，40% 64B ACK + 60% 1500B）**：0 KB 直通方案 Core2 利用率仅 **22.5%**（4.4× 余量）。
- **持续安全上限（85% CPU 安全线 @ L = 300 cyc）**：0 KB 直通方案仍可稳定承载 **226 Kpps**（超过业务峰值 13 倍）；配合 **200 Kpps LAN Rx Ring Policer**，即便面对 620 Kpps 小包突发也不会雪崩。

**直接收益**：
1. **片上 SRAM 净省 16.5 KB**（16 KB Data RAM + 512 B Tag RAM），NAT 专用片上存储压至 **22.6 KB**（含 16 KB 上行索引）。
2. **彻底移除自定义 AXI 总线级只读 Cache Bridge IP**：省去 4-way LRU、Tag Parity（R2-13）、64-entry Staging Buffer（R2-09）、`INV_ADDR/FLUSH_ALL` 状态机及 `flush_epoch`（R2-14），RTL 面积与验证周期大幅压缩，零 Cache 一致性风险。
3. **保留前向逃生口**：在 `nat_offload_spec_v03.h` 中保留 `NAT_DATA_CACHE_KB` 编译宏（默认 `0`），未来若面向更高规格（如 Cat.6/5G）需支持 300+ Kpps 线速，可无痛挂回只读 Cache。

---

## 2. 系统总体拓扑（Zero-Cache Direct-Access）

1. **Core0（Andes N45：PS + AP 控制面）**：
   - 负责首包建流、协议状态机、ICMP/ALG/分片慢路径处理、30 秒周期老化扫描。
   - 通过 **1 个 128 KB NAPOT Non-Cacheable PMA 区域**直接写入 DDR 中的 32B 热表（`nat_hot_entry_t[4096]`），无 N45 L1 64B Cacheline 伪共享风险。
2. **Core2（Andes N22：NAT 数据面卸载核，200 MHz）**：
   - 下行（WAN → LAN）：先查片上 **16 条静态规则表（128 B）**，未命中则按 14-bit WAN 端口 O(1) 反解 `entry_idx + port_gen`，**直接经 Non-Cacheable 总线读 DDR 32B 热表**（仅 1 次 32B 读），校验 `port_gen` 与 `client_gen` 后原地改写包头并写片上 `FLT[idx] = Tick_10ms`。
   - 上行（LAN → WAN）：查片上 **12~16 KB 上行 5 元组索引**定位 `entry_idx`，直读 DDR 32B 热表完成改写。
   - 对 DDR 热表保持**严格只读**，零回写、零总线争用。
3. **SG-DMA（`DW_axi_dmac` + 1.5 KB 硬件统计累加器）**：
   - 描述符携带 `client_idx`，DMA 完成时硬件自动累加 `per_client_cnt[64]`（`rx_bytes/tx_bytes/rx_pkts/tx_pkts`），Core2 零周期开销（R2-05）。
4. **硬件只读时间基准**：
   - `Tick_10ms` / `Tick_1ms` 为硬件自由运行计数器（生产只读，R2-11），供 Core2 写 FLT 与 Core0 时基对齐。

---

## 3. R2 全部 14 项评审意见闭环总表

| R2 编号 | 级别 | 结论 | V0.3 落地设计 |
| :--- | :--- | :--- | :--- |
| **R2-01** | BLOCKER | **闭环** | 复用 `0x03` 字节低 2-bit 作 `port_gen`，WAN 端口扩至 14-bit：`10000 + ((perm12(idx) << 2) \| port_gen)`（`10000~26383`），Core2 校验 `port_gen` 不匹配判 Miss |
| **R2-02** | MAJOR | **闭环** | 采纳指令级估算 `R = 150 cyc`，并在 V0.3 预算表中以 `R=150, L=300` 重新验算通过 |
| **R2-03** | MAJOR | **闭环** | 静态端口转发/DMZ 迁出流表，独立为片上 **16×8B = 128B 静态规则表**，支持任意自定义外部端口与多远端；动态池满额恢复 **4096 条** |
| **R2-04** | MAJOR | **闭环** | Core0 删流时直接清零 `FLT[idx] = 0`（哨兵值）；老化以 Core0 32-bit `last_seen_ms` 为最终裁决，FLT 仅作必要非充分刷新源 |
| **R2-05** | MAJOR | **闭环** | 每客户端统计下沉 SG-DMA 完成累加器（`64×24B = 1.5 KB`，~1.5K 门），热表保持只读 |
| **R2-06** | MAJOR | **闭环** | 预算表正式拆分为业务（17~60 Kpps）与对抗突发（620 Kpps），引入 **200 Kpps LAN Rx Ring Policer** 作正式架构前提 |
| **R2-07** | MEDIUM | **闭环** | IPv6 逐流表列入 V0.3 **负面清单**（Passthrough/NPTv6/464XLAT 走独立路径，不占 32B IPv4 热表） |
| **R2-08** | MEDIUM | **闭环** | `TTL <= 1` 改为 **Punt Core0** 发 ICMP Time Exceeded（仅 Punt Ring 满时降级 Drop）；热表 `flags[3:2]` 仅允许 TCP/UDP |
| **R2-09** | MEDIUM | **消除** | 随 16.5 KB DataCache 裁减，Staging Buffer 整体移除 |
| **R2-10** | LOW | **闭环** | RCU 宽限期正式推导为 `≥ 2×L_max + 32 cyc`（约 10 µs）；明确 `client_gen` / RCU / `port_gen` 三层隔离边界 |
| **R2-11** | LOW | **闭环** | `Tick_1ms / Tick_10ms` 锁定为硬件只读自由运行计数器（仅仿真允许预载） |
| **R2-12** | LOW | **闭环** | 补齐 DDR 总占用清单（~204 KB）与 16B `nat_ctrl_meta_t` 精确布局 |
| **R2-13** | LOW | **消除** | 随 DataCache 裁减，Tag Parity 逻辑整体移除 |
| **R2-14** | LOW | **消除** | 随 DataCache 裁减，Tag RAM / `flush_epoch` / Cache 控制寄存器整体移除 |

---

## 4. 存储器规划（片上 SRAM 与 DDR 清单）

### 4.1 片上 SRAM 占用（相较 V0.2 净省 16.5 KB）

| 模块 | 规格 | 容量 | 归属与访问权限 |
| :--- | :--- | ---: | :--- |
| **FLT（活跃时间戳表）** | `4096 × uint16_t` | **8.0 KB** | Core2 写 `Tick_10ms` / Core0 读与删流清 0 |
| **上行 5 元组索引** | 紧凑 Hash 桶（12~16 KB） | **12.0 ~ 16.0 KB** | Core0 维护 / Core2 查表定位 `entry_idx` |
| **Client Table** | `64 × 16 B` | **1.0 KB** | Core0 维护 / Core2 只读 |
| **静态规则表（R2-03）** | `16 × 8 B` | **0.125 KB** | Core0 维护 / Core2 只读 |
| **SG-DMA 每客户端统计（R2-05）** | `64 × 24 B` | **1.5 KB** | DMA 硬件累加 / Core0 读取 |
| **NAT 专用 SRAM 小计** | — | **22.6 ~ 26.6 KB** | **全部为功能必需（0 KB DataCache）** |
| Core2 指令/数据 TCM | N22 固件与栈 | 64.0 KB | Core2 私有 |
| **片上总计** | — | **86.6 ~ 90.6 KB** | 原 V0.2 为 100.5~105.5 KB（净省 16.5 KB） |

### 4.2 DDR 占用清单（R2-12）

| 区域 | 规格 | 容量 | 缓存属性 |
| :--- | :--- | ---: | :--- |
| **NAT 热表（`nat_hot_entry_t`）** | `4096 × 32 B` | **128 KB** | 1 个 NAPOT Non-Cacheable PMA 区域 |
| **控制面元数据（`nat_ctrl_meta_t`）** | `4096 × 16 B` | **64 KB** | Core0 私有 Cacheable |
| **Punt Ring（Core2 → Core0）** | 256 × 16 B 描述符 | **4 KB** | Non-Cacheable / 显式同步 |
| **DMA / Rx / Tx 描述符环** | 512 × 16 B | **8 KB** | Non-Cacheable |
| **DDR 总计** | — | **204 KB** | — |

---

## 5. 算力预算与反压边界（0 KB Cache，Core2 @ 200 MHz，R = 150 cyc）

| 场景口径 | 目标包率 | 单包预算 | 单包耗时 (`L=300`) | Core2 利用率 | 丢包与保护机制 |
| :--- | ---: | ---: | ---: | ---: | :--- |
| **P1 业务大包（200 Mbps @ 1500B）** | 17 Kpps | 11,765 cyc | 750 cyc | **6.4%** | 0% 丢包（15.6× 余量） |
| **P2 混合典型（40% ACK + 60% 1500B）** | 60 Kpps | 3,333 cyc | 750 cyc | **22.5%** | 0% 丢包（4.4× 余量） |
| **P3 持续安全上限（85% 红线）** | 226 Kpps | 885 cyc | 750 cyc | **84.7%** | 0% 丢包 |
| **P6 LAN 突发攻击（620 Kpps）** | 620 Kpps → 限速 200 Kpps | 1,000 cyc | 750 cyc | **75.0%** | **200 Kpps Policer 受控丢包**，Core2 零雪崩 |

---

## 6. 系统不变量（I1~I8）与 V0.3 负面清单

### 6.1 八条系统不变量（后续任何评审须指明违反哪一条）
- **I1（热表单向写）**：DDR 128 KB 热表仅由 Core0 写，Core2 与 DMA 绝对只读。
- **I2（端口防错投）**：同一 `entry_idx` 连续 4 次复用必须生成 4 个互异的 14-bit WAN 端口（`port_gen` 2-bit 滚动），Core2 强制校验。
- **I3（三层生命周期隔离）**：`client_gen` 保护 `client_idx` 复用；RCU（`≥ 2×L_max + 32 cyc`）保护 `entry_idx` 内存复用；`port_gen` 保护外部 WAN 端口复用。
- **I4（老化唯一终裁）**：`FLT[idx] == 0` 表示新建未命中；Core0 32-bit `last_seen_ms` 是删流的唯一最终裁决源。
- **I5（静态与动态解耦）**：静态转发/DMZ 永不占用 4096 动态槽位，且不绑定 `perm12(idx)` 端口公式。
- **I6（标准协议合规）**：`TTL <= 1` 必须 Punt Core0（严禁默认静默丢弃），热表仅承载 TCP/UDP。
- **I7（统计零侵入）**：每客户端字节/包统计由 SG-DMA 硬件累加，不得引入 Core2 对热表的任何写操作。
- **I8（过载不雪崩）**：LAN Rx Ring 必须部署 ≤ 200 Kpps Policer，任何突发流量不得拖垮 Core2 正常流转发与 Core0 控制面。

### 6.2 V0.3 负面清单（明确不做）
1. **不做** 16.5 KB Bus-Level Read-Only DataCache、Tag RAM、Staging Buffer 及相关 AXI Bridge IP。
2. **不做** IPv6 4096 逐流 NAT 表与 IPv6 分片重组。
3. **不做** 逐流（per-flow）硬件字节/包统计（仅做 64 终端 per-client 统计）。
4. **不做** 128-bit AXI Master 改造与硬件 TCP 状态机（TCP 状态跟踪留 Core0）。

---

## 7. 进入 RTL / 固件开发的准入门禁（G1~G6）

- **G1（接口冻结）**：Core0/Core2/DMA/QEMU 四方签收 `nat_offload_spec_v03.h`，`_Static_assert` 编译通过。
- **G2（产品口径归档）**：产品线“不考 64B 线速不丢包”书面确认归档至仓库 `DECISION_RECORD`。
- **G3（ZCU102 实测 `L_max`）**：实测争用 `L_max`，固化 RCU 宽限期常量 `RCU_GRACE_US`。
- **G4（Policer 验证）**：在 QEMU/原型机验证 620 Kpps LAN 突发下 200 Kpps Policer 保护 Core2 CPU ≤ 75%。
- **G5（静默 Bug 先红后绿）**：`nat_sim_v03` 中的 F1~F5 回归用例已全部通过，移植至 QEMU 持续集成。
- **G6（开源合规）**：合并 PR #1 前补齐根目录 Apache-2.0 `LICENSE` 与 `ref_code/u560_mifi/` 6 个 NuttX 派生文件版权头。
