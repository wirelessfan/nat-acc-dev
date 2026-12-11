# U380 5G NR RedCap MiFi — V0.6.3 架构方案（G1 签收闭环版）

> **目标速率**：**5G NR RedCap 双向峰值 — 下行 220 Mbps（27.5 MB/s）+ 上行 110 Mbps（13.75 MB/s）= 330 Mbps（41.25 MB/s）**  
> **核心规格**：**8,192 动态并发流（256 KB 片外只读热表）**、**16 共享终端配额（USB + Ethernet + Wi-Fi）**、**0 KB 硬件 DataCache**、**双轻量 DMA（DMA1 14-bit 预取 + DMA2 64-bit SG-DMA）**、**参数化 `N×M` SoA 软件大象流缓存**  
> **配套交付**：`nat_dataplane_spec_v06_3.h`、`verify_v06_3_ssot.c`、`verify_v06_3_ssot.py`、`Pipeline_Timing_And_Capability_Analysis_V0.6.3.md`、`NAT_Table_Optimization_DeepDive_V0.6.3.md`、`arch_v06_3.zip`、`u380_vp_skeleton.zip`

---

## 1. V0.6.2 评审问题全量闭环清单（1 P0 + 3 MAJOR + Companion Sync）

| 编号 | 级别 | 问题描述 | V0.6.3 闭环措施 |
| :--- | :--- | :--- | :--- |
| **V062-01** | **P0** | `32×4`（128 槽）`sizeof = 4,992 B` 放 DLM `0x0200` 越过 `USB_PING 0x1000` 达 `0x580 B` | ① `u380_mem_map.hpp` 将 `N22_USB_PING_OFFSET` 移至 **`0x2000`**、`PONG` 移至 **`0x6000`**（`0x0200..0x1FFF` 留足 `7,680 B`）；② 头文件 `_Static_assert(NAT_SW_ELEPHANT_SETS <= 32U)` 封顶；③ `u380_mem_map.hpp` 增加编译期 `static_assert(N22_SW_CACHE_OFFSET + sizeof(nat_sw_elephant_cache_t) <= N22_USB_PING_OFFSET)` 并实测 `8×4 / 16×4 / 32×4` 三档全绿 |
| **V062-02** | **MAJOR** | `set_inv_gen` 只覆盖删流/复用，未覆盖 Core0 原地改写（`flags/client_gen/pdn_id` 等） | 头文件新增强制接口 `nat_core0_invalidate_set()`（含 `__ATOMIC_RELEASE` 屏障），明文约定 **Core0 对 `nat_hot_entry_t[idx]` 的任何写操作（删除、复用及任意原地字段修改）完成后必须立即递增 `set_inv_gen[idx & (SETS-1)]`**；`verify_v06_3_ssot.c` 新增原地改写失效回归单测 |
| **V062-03** | **MAJOR** | `u380_vp` 骨架 8 处 V0.6/V0.6.1 注释与参数漂移 | 全仓清理 `README.md`、`u380_mem_map.hpp`、`nat_dma1_tlm.hpp`、`dma2_sg_tlm.hpp`、`core0_n45_stub.hpp`、`core2_n22_stub.hpp` 中全部 `128 KB / 12-bit / 64×24B / V0.6.1` 漂移，统一对齐 V0.6.3 |
| **V062-04** | **MAJOR** | `2-Choice` UL 索引（`4096×2-Way`）在 8,192 流下 $\alpha = 1.0$，溢出路径未定义 | 头文件正式定义 `ul_hash_slot_t`（`[31:16] tag16 | [15:3] idx(13b) | [1] OVERFLOW | [0] VALID`）：当 `b1` 与 `b2` 共 4 槽全满（满载 ~2%）时，Core0 将新流挂入 `b1.slot[0]` 的片外 `next_idx` 冲突链（上限 `NAT_UL_MAX_CHAIN_LEN = 4`）并置 `UL_SLOT_FLAG_OVERFLOW = 1`；N22 片上 4 槽未命中时仅在 `OVERFLOW == 1` 时沿 `next_idx` 追链，否则零 DDR 访存直接 Punt |
| **V062-05** | **MED/LOW** | 随包 DeepDive/Pipeline 文档未同步；`32768..65535` 跨入 IANA 注册端口段 | 同步产出 `NAT_Table_Optimization_DeepDive_V0.6.3.md` 与 `Pipeline_Timing_And_Capability_Analysis_V0.6.3.md`（全口径对齐 8,192 流 / 256 KB / 16 终端）；将 **`32768..65535` 端口分配域（含 `32768..49151`）与 Modem/CGNAT 侧书面确认** 纳入 Gate G2 |

---

## 2. 核心规格总览（5G NR RedCap 330 Mbps）

1. **8,192 动态流（256 KB 片外只读热表）**：`nat_hot_entry_t` 严格 32 B（已删 `csum_delta`，Phase 2 现场 RFC 1624），下行 15-bit 端口 `32768..65535`（`13-bit perm13(idx) | 2-bit port_gen`，`A = 2653`、`A_INV = 6645` 模 8,192 精确互逆）。
2. **DMA1（NATDMA）14-bit 索引预留**：`idx_pack[4]` 保持 32-bit × 4 寄存器，RTL 译码 `NAT_CH1_IDX_MASK = 0x3FFFU`（最高 16,384 流零返工）。
3. **16 共享终端配额（USB + Ethernet + Wi-Fi）**：Core0 统一管理 `uint16_t client_bitmap`（有线接入时第 15 个 Wi-Fi 由 802.11 `Status Code 17` 拒接）；补齐 `DP_PORT_ETHERNET = 3U`；`Client Table = 256 B`、`DMA2 统计 = 384 B`（4-bit 硬件索引）。
4. **参数化 `N×M` SoA 软件大象流缓存（0 门 RTL）**：默认 `16×4 = 64` 槽（2,496 B），可调 `8×4`（1,248 B）或 `32×4`（4,992 B，安全落在 DLM `0x0200..0x1FFF`）；双条件准入（`pkt_len >= 256 B` 且「批内 ≥ 2」或「`FLT` 20 ms 复现」）+ 两级淘汰（死槽优先 → 1-bit Clock）+ Core0 全变更 `nat_core0_invalidate_set()` 无锁一致性。
5. **多 PDN / IMS 语音预留**：`nat_hot_entry_t.flags[5:4]` 预留 `pdn_id`；IMS 语音按 `CID` 走高优直通通道送 Core0，不进 NAT、不吃 150 µs 聚合等待。

---

## 3. 片上 TCM 与共享 SRAM 精确总账（DLM 零重叠验证通过）

### 3.1 N22 私有 TCM（64 KB ILM + 64 KB DLM）

| DLM 地址区间 | 模块 | 实占容量 | 说明 |
| :--- | :--- | ---: | :--- |
| `0x0000 .. 0x01FF` | DMA1 预取 `2 × 8 × 32 B` Ping-Pong | 0.5 KB | Gate G7=1 时放 DLM，否则放共享 SRAM |
| `0x0200 .. 0x1FFF` | **SoA 软件大象流缓存**（`8×4` / `16×4` / `32×4`） | **1.25 / 2.5 / 5.0 KB** | 预留 7.5 KB 窗口，编译期 `static_assert` 锁死防越界 |
| `0x2000 .. 0x5FFF` | USB / DTD **Ping 16 KB** 缓冲 | 16.0 KB | 已后移至 `0x2000`，彻底消除 `32×4` 踩踏 |
| `0x6000 .. 0x9FFF` | USB / DTD **Pong 16 KB** 缓冲 | 16.0 KB | *(若 Ping/Pong 放外部 LLRAM，DLM 可缩至 32 KB)* |
| `0xA000 .. 0xFFFF` | 协议头池 + `pkt_meta_t` + DMA2 LLI + 栈 | ~12.0 KB（留 ~12 KB 余量） | 64 KB DLM 充裕 |

### 3.2 片上共享 SRAM（推荐 64 KB，8,192 流标准版实占 ~48.8 KB）

| 模块 | 8,192 流标准版 | 8,192 流紧凑版 | 归属与权限 |
| :--- | ---: | ---: | :--- |
| **上行 `2-Choice` 索引（含 `OVERFLOW` 位）** | **32.0 KB**（`4096×2-Way×4B`） | 24.0 KB（`8192×3B`） | Core0 写 / N22 读 |
| **FLT 活跃时间戳表** | **16.0 KB**（`8192×2B @ 10ms`） | 8.0 KB（`8192×1B @ 100ms`） | N22 写 / Core0 读清 |
| **Client Table（16 终端）** | **0.25 KB**（`16 × 16 B`） | 0.25 KB | Core0 写 / N22 读 |
| **静态规则 + DMA2 统计（16 终端）+ `set_inv_gen`** | **0.63 KB** | 0.63 KB | 硬件/Core0 维护 |
| **共享 SRAM 合计** | **~48.9 KB（留 64 KB）** | **~32.9 KB（留 48 KB）** | **0 KB 硬件 DataCache** |

---

## 4. 准入门禁清单（G1 ~ G7）

- **G1**：`nat_dataplane_spec_v06_3.h` 通过 `verify_v06_3_ssot.c`（`8×4 / 16×4 / 32×4` 三档 + 32,768 双射 + 原地改写失效 + `2-Choice` 溢出位单测）与 `verify_v06_3_ssot.py`；`u380_vp` 需在含 `libsystemc-dev` 的机器完成实机编译产出 `u380_trace.json`。
- **G2**：产品口径归档（5G NR RedCap 220/110 Mbps、8,192 流、16 共享终端），并**与 Modem/CGNAT 侧书面确认 `32768..65535` 端口分配域**（含 `32768..49151` 是否无业务冲突）。
- **G3~G6**：ZCU102 `L_max` 实测、200 Kpps Policer 验证、QEMU G5 回归、Apache-2.0 `LICENSE` 与 6 NuttX 文件头。
- **G7（Core/SoC 团队）**：RTL 冻结前书面确认 N22 DLM Slave Port（`NAT_CH1_DST_IS_DLM_SLV = 1` 或 `0`）。
