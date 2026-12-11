# U380 5G NR RedCap MiFi — V0.6.2 架构方案（8,192 流 / 16 终端 / 软件大象流缓存定型版）

> **目标速率**：**5G NR RedCap 双向峰值 — 下行 220 Mbps（27.5 MB/s）+ 上行 110 Mbps（13.75 MB/s）= 330 Mbps（41.25 MB/s）**  
> **核心规格**：**8,192 动态并发流（256 KB 片外只读热表）**、**16 共享终端配额（USB + Ethernet + Wi-Fi）**、**0 KB 硬件 DataCache**、**双轻量 DMA（DMA1 14-bit 预取 + DMA2 64-bit SG-DMA）**、**参数化 `N×M` SoA 软件大象流缓存**  
> **配套交付**：`nat_dataplane_spec_v06_2.h`、`verify_v06_2_ssot.c`、`verify_v06_2_ssot.py`、`Pipeline_Timing_And_Capability_Analysis_V0.6.md`、`NAT_Table_Optimization_DeepDive_V0.6.md`、`arch_v06_2.zip`

---

## 1. 版本演进矩阵（V0.1 → V0.6.2）

| 版本 | 核心路线 | 硬件 Cache | 关键里程碑 |
| :--- | :--- | ---: | :--- |
| **V0.1 ~ V0.2** | 64B→32B 热表 + Bus-Level Cache | 16.5 KB | 闭环 PR #1 11/11 决策；暴露 2048 流抖动痛点 |
| **V0.3 ~ V0.4** | 零 Cache 直读 + N22 通用格式二传手 | 0 KB | 裁减 16.5 KB Cache；建立 `16 B pkt_meta_t` 三段中继 |
| **V0.5 ~ V0.6** | 双轻量 DMA（DAE）+ G1 阻塞项闭环 | 0 KB | 免疫 P4 抖动；修正逆元、删校验和差量、新增 G7 与 C/Py SSOT |
| **V0.6.2（当前）** | **8,192 流 + 16 共享终端 + 参数化软件大象流缓存** | **0 KB** | **NR RedCap 330 Mbps 定型：15-bit 端口 `32768..65535`、DMA1 14-bit 位宽、Ethernet 接入、SoA 64 槽 Clock 缓存** |

---

## 2. V0.6.2 核心规格定型（相对 V0.6 的 5 项关键升级）

1. **8,192 动态流容量（应对 8~16 台含 PC/网盘/P2P 并发）**：
   - 片外统一双向只读热表扩至 **`8,192 × 32 B = 256 KB`**（256 KB 对齐）；
   - 下行采用 **15-bit 动态端口段 `32768 .. 65535`**（`13-bit perm13(idx) << 2 | 2-bit port_gen`），完整保留 2-bit `port_gen` 防端口复用保护，模 8,192 精确逆元 `NAT_PERM13_A = 2653U`、`NAT_PERM13_A_INV = 6645U`（`2653 × 6645 = 17,629,185 = 2152 × 8192 + 1`），编译期 `_Static_assert` 锁死。
2. **DMA1（NATDMA）RTL 预留 14-bit 索引位宽**：
   - `idx_pack[4]` 保持 32-bit × 4 寄存器布局不变（低/高 16-bit 各放 1 个索引），硬件地址译码直接支持 **14-bit（`NAT_CH1_IDX_MASK = 0x3FFFU`，最高 16,384 流）**，后续 SKU 在 4,096 / 8,192 间切换硬件零返工。
3. **16 共享终端配额（USB + Ethernet + Wi-Fi）**：
   - `NAT_MAX_CLIENTS = 16U`，三类 LAN 端口共享 16 个槽位（USB + Ethernet 已占 2 槽时，第 15 个 Wi-Fi 终端由 Core0 在 802.11 关联阶段回 `Status Code 17` 拒接；默认支持有线优先抢占策略）；
   - `dp_port_id_t` 补齐 `DP_PORT_ETHERNET = 3U`（标准 14 B 帧头，LAN 互访同样走 `PKT_META_FLAG_LOCAL_BRIDGE` 零 NAT 本地桥接）；
   - `Client Table` 压至 **`256 B`**（`16 × 16 B`），`DMA2 每终端统计累加器` 压至 **`384 B`**（`16 × 24 B`，4-bit 硬件索引）。
4. **参数化 `N-Set × M-Way` SoA 软件大象流本地缓存（0 门 RTL）**：
   - **硬件干苦力（DMA1 并发预取 + DMA2 搬 16 KB），软件做聪明事（N22 DLM 维护大象流缓存）**；
   - 默认 **`16-Set × 4-Way = 64` 槽**（SoA 分离存储零填充浪费，仅占 **`2,496 B`** DLM + `64 B` 共享 SRAM `set_inv_gen[16]`），编译期可无痛调为 `8×4`（32 槽, 1,248 B）或 `32×4`（128 槽, 4,992 B）；
   - **双条件准入**（`pkt_len >= 256 B` 且「批内频次 ≥ 2」或「复用片上 `FLT` 20 ms 内复现」），**两级淘汰**（① 优先回收空槽/失效死槽；② 1-bit Clock 二次机会）；
   - **批内去重 + 保序联动**：全命中时 **0 次 DMA1 / 0 次 IRQ1 / 0 次 HyperRAM 32 B 随机读**，330 Mbps（27.5 Kpps）下 N22 占用压至 **~2.1%**（查 4 路仅占 0.17% CPU）；混合批先锁存 `set_inv_gen` 快照再踢去重后的 Miss 给 DMA1，期间并行执行全批 S2 与 Hit 包 S3，最后按原包序统一踢 DMA2。
5. **多 PDN / IMS 语音预留**：
   - `nat_hot_entry_t.flags[5:4]` 预留 `NAT_FLAG_PDN_ID_SHIFT`（默认 0）；IMS 语音（VoNR/VoLTE）在 DTD 入口按 `CID` 走高优先级通道直投 Core0，不进 NAT、不吃 150 µs 聚合等待。

---

## 3. 片上 TCM 与共享 SRAM 精确总账（8,192 流 / 16 终端）

### 3.1 N22 私有 TCM（不随 4,096 → 8,192 膨胀）

| 分区 | 用途 | 实占容量 | 推荐硬件规格 |
| :--- | :--- | ---: | :--- |
| **N22 ILM** | 快路径 + RNDIS / SDIO / Eth / DTD 固件 | ~35~45 KB | **64 KB** |
| **N22 DLM** | USB/DTD `2 × 16 KB` Ping-Pong 缓冲 | 32.0 KB | **64 KB**（实占 ~47 KB，留 ~17 KB 余量） |
| | DMA1 预取 `2 × 8 × 32 B` Ping-Pong | 0.5 KB | *(若 32 KB Ping-Pong 放外部 LLRAM，则 DLM 仅需 32 KB)* |
| | SoA 软件大象流缓存（`16×4 = 64` 槽） | 2.5 KB | |
| | 协议头池 + `pkt_meta_t` + DMA2 LLI + 栈 | ~12.0 KB | |

### 3.2 片上共享 SRAM（Core0 与 N22 共享）

| 模块 | 8,192 流标准版 | 8,192 流紧凑版 | 归属与权限 |
| :--- | ---: | ---: | :--- |
| **上行 5 元组索引（`2-Choice` 防碰撞）** | **32.0 KB**（`4096×2-Way×4B`） | 24.0 KB（`8192×3B`） | Core0 写 / N22 读 |
| **FLT 活跃时间戳表** | **16.0 KB**（`8192×2B @ 10ms`） | 8.0 KB（`8192×1B @ 100ms`） | N22 写 / Core0 读清 |
| **Client Table（16 终端）** | **0.25 KB**（`16 × 16 B`） | 0.25 KB | Core0 写 / N22 读 |
| **静态规则（16 条）+ DMA2 统计（16 终端）+ `set_inv_gen`** | **0.56 KB** | 0.56 KB | 硬件/Core0 维护 |
| **共享 SRAM 合计** | **~48.8 KB（建议留 64 KB）** | **~32.8 KB（留 48 KB）** | **0 KB 硬件 DataCache** |

---

## 4. 5G NR RedCap 性能与准入门禁（G1 ~ G7）

- **330 Mbps 大象流稳态（27.5 Kpps, FTP / 百度网盘 / iperf / Speedtest）**：N22 CPU **~2.1%**，HyperRAM 32 B 随机读表 **≈ 0**，DMA2 独享 200~250 MB/s 连续突发。
- **100 Kpps 混合多端**：N22 CPU **10.8%（Path A）/ 12.3%（Path B）**。
- **300 Kpps P4 抖动（2,048+ 流）**：未命中流自动走 DMA1 异步预取，N22 CPU **32.2% / 36.7%**，结构性免疫 Thrashing，零丢包。
- **G1 ~ G7 门禁**：G1 通过 `verify_v06_2_ssot.c`（32,768/32,768 双射 + 16×4 / 8×4 SoA Clock 单测）与 `verify_v06_2_ssot.py`（8,192/8,192 直接解析 C 头文件）；G7 确认 N22 DLM Slave Port（`NAT_CH1_DST_IS_DLM_SLV`）。
