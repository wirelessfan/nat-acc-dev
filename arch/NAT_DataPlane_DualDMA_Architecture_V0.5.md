# U380 LTE Cat.4 MiFi — V0.5 架构方案：N22 通用数据面二传手 + 双轻量 DMA（零 Cache 掩盖 DDR 延时）

> **核心创新**：**0 KB 硬件 DataCache** + **双轻量 DMA 通道（Ch0 数据搬移 + Ch1 32B 表项预取）** + **Ping-Pong 两阶段流水（DAE 解耦访存-执行）**。  
> **系统价值**：在彻底砍掉 16.5 KB Cache 与一致性复杂度的前提下，将 DDR 读延迟 `L` 100% 隐藏在 N22 计算周期背后；不仅满足业务口径（6.5% CPU），甚至在 2048~4096 条全抖动流下依然免疫，且 99% 以上流量不打扰 Core0/Core1（N45）。  
> **配套交付**：`nat_dataplane_spec_v05.h`（C11 编译校验通过）、`nat_dataplane_arch_v05.png/.svg`、`arch_v05.zip`

---

## 1. 架构核心思想：为什么“双轻量 DMA”优于 16.5 KB Cache？

Andes N22 是顺序发射核，同步 `lw` 读 DDR 时整条流水线必须死等 `L`（最坏 300 cyc = 1.5 µs）。传统解法是加一块 16.5 KB 硬件只读 Cache，但会带来 Tag/Parity/Staging/Flush 状态机、一致性验证风险以及超过 512 条流时的抖动失效（P4 命中率暴跌至 22%）。

**V0.5 用“解耦访存-执行（DAE）”彻底绕开 Cache**：给 N22 配两个极简的专用 DMA 小弟，把 NAT 拆成严格的两阶段异步流水：
- **小弟 1 — DMA Ch1（32B 定长表项预取引擎）**：负责**阶段 1（取表）**。N22 一次算出一个批次（Batch = 4~8 包）的 12-bit `entry_idx` 扔给 Ch1，Ch1 在后台用 **AXI Outstanding ≥ 4** 并发把离散的 32B 热表项从 DDR 拉进 N22 的 **512 B Ping-Pong TCM 缓冲**。
- **小弟 2 — DMA Ch0（数据面 SG-DMA）**：负责**阶段 2 后的搬移与拼装**。表项在 TCM 到位后，N22 零停顿完成校验与包头改写，再由 Ch0 通过 Scatter-Gather 将 `[片上 SRAM 新协议头 + DDR 原 Payload]` 零拷贝拼装发往 USB RNDIS / SDIO / Cellular DTD，并硬件累加 1.5 KB 每客户端统计。

---

## 2. DMA Ch1（32B 定长表项预取引擎）极简硬件规格

Ch1 不需要通用 DMA 的重型 32B 链表描述符，因为长度恒定 32B、目的地址连续，硬件规模仅 **~3–4K 门、0 KB SRAM**：

| 偏移 | 寄存器名 | 权限 | 说明 |
| :--- | :--- | :--- | :--- |
| `0x00` | `CTRL` | RW | `[0]=START(W1P)` 启动本批预取，`[1]=IRQ_EN`，`[7]=SOFT_RST` |
| `0x04` | `STATUS` | RO/W1C | `[0]=BUSY`，`[1]=DONE(W1C)` 本批全部落入 TCM，`[2]=AXI_ERR(W1C)` |
| `0x08` | `HOT_TABLE_BASE` | RW | DDR 128 KB 热表基址（32B 对齐，初始化写一次） |
| `0x0C` | `TCM_DST_BASE` | RW | 本批落点地址（在 `tcm_buf[0]` 与 `tcm_buf[1]` 间乒乓切换） |
| `0x10` | `BATCH_COUNT` | RW | `[3:0]` 本批表项数量（`1..8`） |
| `0x14~0x20` | `IDX_PACK[0..3]` | RW | 4 个 32-bit 寄存器紧凑打包 8 个 12-bit `entry_idx`（每字 2 个：`[11:0]` 与 `[27:16]`） |

**硬件行为**：
1. 收到 `START` 后，内部地址生成器按 `ddr_addr = HOT_TABLE_BASE + (idx[k] << 5)` 自动拼接 32B 对齐读地址，以 **AXI4 Outstanding ≥ 4** 并发向 DDR 发出 `count` 笔 32B 突发读（高 AXI QoS 优先级）。
2. 返回数据按序直接写入 N22 Slave Port 映射的 `TCM_DST_BASE + (k << 5)`（不经过 N22 Cache，天然零一致性问题）。
3. 全部写完后置 `STATUS.DONE = 1`（默认 N22 轮询，零中断开销；可选中断）。

---

## 3. Ping-Pong 两阶段流水线与延迟隐藏证明

N22 私有 TCM 划出 **`nat_tcm_pingpong_t`（`2 × 8 × 32 B = 512 B`）**：

```text
Time --->
Batch N   : [N22 Phase 1: 算8个idx+踢Ch1] -> [Ch1 后台拉8x32B (440 cyc)] -> [N22 Phase 2: 1cyc TCM替换+踢Ch0 (1600 cyc)]
Batch N+1 :                                  [N22 Phase 1: 算8个idx+踢Ch1] -> [Ch1 后台拉8x32B (440 cyc)] -> [N22 Phase 2...]
                                             |<----- 完全与 Batch N 的 Phase 2 重叠，DDR 延时 100% 隐藏! ----->|
```

### 3.1 定量延迟折叠计算（Batch = 8，Core2 @ 200 MHz，最坏 `L = 300 cyc`）
- **N22 单批计算耗时**：
  - Phase 1（拆包 + 算 8 个 `entry_idx` + 写 4 个 `IDX_PACK` 寄存器 + 踢 Ch1）≈ `8 × 25 = 200 cyc`
  - Phase 2（1 周期读 TCM 表项 + 校验 `port_gen/client_gen` + 改写包头/校验和 + 写 `FLT` + 拼目标头 + 踢 Ch0）≈ `8 × 190 = 1,520 cyc`
  - **N22 合计 = `1,720 cyc / 8 包 = 215 cyc/包`**。
- **Ch1 单批 DDR 预取耗时（AXI Outstanding = 4，`L = 300 cyc`）**：
  - 首批 4 笔并发返回 `~300 cyc`，后 4 笔流水返回 `~140 cyc`，合计 **`~440 cyc`**（即使保守按 Outstanding = 2 算也仅 `~1,200 cyc`）。
- **结论**：因为 `T_Ch1 (440 cyc) << T_N22 (1,720 cyc)`，**DDR 延迟 `L` 被 100% 掩盖在 N22 的计算背后**，有效单包周期锁死在 **`~215 cyc/包`**！

### 3.2 三代方案横向对比（Core2 @ 200 MHz，最坏 `L = 300 cyc`）

| 场景 | V0.2（16.5 KB 硬件 Cache） | V0.3（0 KB 同步直读） | **V0.5（0 KB + 双轻量 DMA 流水）** |
| :--- | ---: | ---: | ---: |
| **P1 业务大包（17 Kpps）** | 3.9% CPU | 4.2% CPU | **1.8% CPU** |
| **P2 混合多端（60 Kpps）** | 13.7% CPU | 15.0% CPU | **6.5% CPU** |
| **P3 64B 热流（300 Kpps, 256 流）** | 68.4% CPU | 75.0%~112.5% | **32.2% CPU（0 丢包）** |
| **P4 64B 全抖动（300 Kpps, 2048 流）** | **102.6%（过载丢包）** | 75.0%~112.5% | **32.2% CPU（100% 免疫抖动！）** |
| **本地桥接（SDIO ↔ RNDIS, 100 Kpps）** | — | 6.0% CPU | **6.0% CPU（跳过 Ch1/NAT）** |
| **额外硬件开销** | **16.5 KB SRAM + 复杂 Cache RTL** | 0 | **~3–4K 门 Ch1 + 0.5 KB TCM** |

---

## 4. 关键边界与工程防坑

1. **低负载单包直通（防 Ping 延迟劣化）**：当聚合队列里仅收到 `count == 1` 个包时，绝不等待攒批——N22 直接同步读 1 次 DDR（或立即以 `count = 1` 触发 Ch1），零额外攒批延迟；流量上来后自然滑入 4~8 包 Ping-Pong 满速流水。
2. **统一三段中继（不打扰 N45）**：N22 统一承接 `USB RNDIS ↔ Cellular DTD ↔ SDIO Wi-Fi` 拆包/封装/聚合（150 µs 超时防 Ping 抖动）+ 零 Cache NAT + 200 Kpps Policer；Core0（N45）仅处理低频控制面（OID、SDIO 管理、DHCP/ARP/ICMP、首包建流、TTL≤1 Punt、30s 老化）。
3. **RCU 宽限期更新（闭环 I3）**：因 Ch1 在后台异步拉取 DDR 热表，Core0 删流后的 RCU 宽限期需覆盖“2 个在途 Batch + 2×L_max”，按 `NAT_RCU_GRACE_US = 25 µs` 固化（仍远小于毫秒级，绝不阻塞建流）。
4. **全量 R2 闭环保持不变**：R2-01（14-bit `port_gen`）、R2-03（16 条片上静态规则表 + 4096 动态池）、R2-04（`FLT=0` 哨兵 + Core0 32-bit 软定时器终裁）、R2-05（Ch0 SG-DMA 1.5 KB 每客户端统计）、R2-06（200 Kpps Policer）、R2-08（TTL≤1 Punt）全部原样保留，R2-09/13/14 随硬件 Cache 彻底消除。
