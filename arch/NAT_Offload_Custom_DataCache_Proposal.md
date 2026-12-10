# LTE Cat.4 MiFi SoC — NAT 硬件卸载与自定义 DataCache 架构提案（V0.2）

| 文档属性 | 内容 |
| :--- | :--- |
| **文档版本** | **V0.2**（已闭环 `reviews/ARCH_REVIEW_20261210.md` B1~B7/G1~G6/M1~M5/S1~S12、`reviews/MEM_OPT_20261210_Entry_Compression.md` D1~D4 及 `ref_code/u560_mifi/` 代码实证） |
| **目标产品** | LTE Cat.4 MiFi SoC（下行 150 Mbps / 上行 50 Mbps，双向峰值 200 Mbps） |
| **多核处理器拓扑** | `Core0 (Andes N45)`：PS + AP 控制面主核；`Core1 (Andes N45)`：独立 PHY 实时核；`Core2 (Andes N22)`：NAT 数据面卸载核（Offload Core） |
| **核心卸载架构** | `Core2 (N22, 200 MHz, 64KB ILM)` + **16KB 4-Way 只读 NAT DataCache（64B Line × 2×32B 表项）** + **8KB FLT** + **12~16KB 专用 UL 索引** + **1KB Client 表** + `SG-DMA (DW_axi_dmac)` |
| **基线参考** | `doc/ZCU102开源RISC-V核推荐.pdf`、`doc/U380_数据面软硬件划分_uni_netbuf全景版_20261111.pptx`、`ref_code/u560_mifi/`（`freertos_bw@051fba8f`） |

---

## 1. 提案背景与双口径算力预算

在双 N45 架构中，若由 **Core0 (N45, PS + AP)** 直接承担 USB RNDIS、Wi-Fi 驱动高频收发中断及 NAT 快路径转发，高频包中断会干扰 LTE L2（1ms TTI）实时调度，且 `ref_code/u560_mifi/03_fastpath/u560_fast_nat_tx.c` 实测表明软件快路径每包查 ARP 均需争抢 `lock_tcpip_core` 全局锁。引入独立卸载小核 **Core2 (N22)** 与**自定义总线级只读 NAT DataCache**，可在极小片上面积代价下实现数据面物理隔离与无锁快路径转发。

### 1.1 双口径算力预算（Typical vs Worst-Case，回应 B1 / M1）

硬件能送达的极限包速率取决于 **64B 最小帧线速**（含 20B 前导/IFG/FCS 按 84B 线上开销计）：下行 150 Mbps ≈ 223 Kpps，加上行纯 ACK（`u560_fast_nat.c:100` 实证纯 ACK 走快路径，约 12.5 Kpps）与小包，双向最坏约 **250~300 Kpps**。

在 200 MHz 主频下，设外部 DDR/PSRAM 单次非缓存访问延迟为 $L$（实测含互联争用通常为 **100 ~ 300 cycles**）。每包串行依赖链原本为“描述符读 ($L$) → NAT 表读 ($L$) → 包头读 ($L$) → 改写与现场 Checksum (~60 cyc) → 编程 DMA”，引入 **M1 描述符批量预取（Core2 固件将下一批 Ring 描述符预取进本地 DLM/ILM，消除 1 项 $L$）** 与 **自定义 DataCache（NAT 表读从 $L$ 降至 3 cyc）** 后：

| 场景口径 | 峰值包率 | 单包周期预算 (@200MHz) | 无 Cache + 无预取 ($3L+60$) | 仅 Cache 命中 ($2L+63$) | **V0.2：Cache + 描述符预取 ($L+63$)** |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Typical（混合流，L=150）** | 80 Kpps | 2,500 cyc | 510 cyc (20%) | 363 cyc (15%) | **213 cyc (8.5%)** |
| **Typical（混合流，L=300）** | 80 Kpps | 2,500 cyc | 960 cyc (38%) | 663 cyc (27%) | **363 cyc (14.5%)** |
| **Worst-Case（64B 线速，L=150）** | 300 Kpps | 667 cyc | 510 cyc (76%) | 363 cyc (54%) | **213 cyc (32%)** |
| **Worst-Case（64B 线速，L=300）** | 300 Kpps | 667 cyc | 960 cyc (**144% 过载**) | 663 cyc (**99% 贴线**) | **363 cyc (54%，留 46% 余量)** |

- **过载丢弃策略**：若极端突发超过 Core2 处理上限，直接在对应入口（USB/Wi-Fi/PDCP）Rx Ring 满时丢包并累加硬件/驱动丢包计数；Punt 慢路径队列满时同样 Drop Newest，绝不反压数据面或阻塞 Core0。

### 1.2 卸载 ROI 预期（回应 G6）

| 评估维度 | 改造前（Core0 纯软件 Path C / Path B） | 改造后（Core2 + 自定义 DataCache + Client 表） |
| :--- | :--- | :--- |
| **Core0 (N45) 转发中断** | 40~80 Kpps 逐包触发 USB/Wi-Fi 收发中断 | 快路径包由 Core2 直接接管，Core0 仅处理慢路径（<1% 流量） |
| **ARP 查表与核心锁竞争** | 每包调用 `etharp_find_addr()` 抢 `lock_tcpip_core` | **0 次**（Core2 单周期直读 1KB 片上 Client 表） |
| **单播 Payload 拷贝** | 依赖 `uni_netbuf` 零拷贝，异常回落拷贝 | 正常单播白名单 **0 拷贝**（仅组播/广播多 LAN 口复制例外） |
| **待确认边界** | Cellular 侧下行 PDCP SDU 若仍经 Core0 拆包，则需与 DPU/DTD 团队确认直投 Core2 队列的硬件路径 | 需在评审会拍板 Cellular 侧 Ring 归属 |

---

## 2. SoC 总体架构与多核职责划分

![LTE Cat.4 MiFi SoC NAT 硬件卸载与自定义 DataCache 总体架构图 V0.2](./nat_offload_arch.svg)

### 2.1 多核与核心模块职责（统一命名为 `Core0 / Core1 / Core2`，回应 S6）

| 核心 / 模块 | 角色定位 | 核心职责与设计边界 |
| :--- | :--- | :--- |
| **Core0 (Andes N45)** | **PS + AP 控制面主核** | 运行 FreeRTOS（LTE PS + light-AP）；处理慢路径 Punt 包（首包 SYN、分片、ICMP Error、DHCP/ARP/DNS、防火墙）；作为 **NAT 热表 / UL 索引 / Client 表唯一写者（Single-Writer）**，在 PMA 中将 128KB 热表划为 **1 条 NAPOT Non-Cacheable 区间**；负责 Free-List 端口分配、定时扫描 8KB FLT 执行老化、RCU 延迟复用槽位。 |
| **Core1 (Andes N45)** | **独立 PHY 实时核** | 专注 LTE/5G PHY 实时处理，与网络数据面物理隔离。 |
| **Core2 (Andes N22)** | **Offload Core（卸载核）** | 标准 RV32IMAC（200 MHz，无 ACE 自定义指令）+ 64KB 本地 ILM；负责快路径分类（含 **TCP 纯 ACK 放行**）、描述符批量预取、查表、TTL 递减、包头改写与 **现场 RFC 1624 增量 Checksum（~20~30 cyc）**。 |
| **自定义 NAT DataCache** | **总线级只读热流缓存** | 16KB 4-Way（64B Line × 2 条 32B 表项 = **512 条流**），带 32/64 项 Tag-Only Staging Buffer（1ms Tick）、`pending_inv_addr` 竞态防护、Tag 奇偶校验、Bypass/Refill 并发队列。 |
| **片上专用表（FLT / UL / Client）** | **容量与活跃度解耦 SRAM** | **8KB FLT**（`4096×16b @10ms`，全覆盖 4096 流活跃度）；**12~16KB 专用 UL 5 元组索引**（不挤占 DataCache）；**1KB Client 表**（外移 `LAN_IP/MAC/Iface`，消 ARP 锁）。 |
| **SG-DMA (`DW_axi_dmac`)** | **零拷贝搬运引擎** | 原生 LLI 链表模式完成 USB RNDIS 44B 头拆包/拼接与单播 Payload 零拷贝搬运（不改 Synopsys RTL）。 |

---

## 3. 32B 统一双向热表、Client 表与索引设计（回应 D1~D4 / B6 / B7）

### 3.1 32B 统一热表项布局（IPv4 与 IPv6 共用 32B 粒度）

采纳 **D1（32B 表项）+ D3（不预存 Checksum Delta，改现场计算）+ D4（`LAN_IP/LAN_MAC` 外移 Client 表）**，并删除冗余 `WAN_Port`（由 `Entry_Idx` 可逆置换反算）。冷控制面字段（`create_time`、`expire_time`、流统计）留在 Core0 私有 DDR 并行数组 `nat_ctrl_meta[4096]`，实现冷热彻底分离：

**IPv4 热表项（32 B，`4096 × 32 B = 128 KB`）**：

| 偏移 | 字段 | 字节 | 说明 |
| :---: | :--- | :---: | :--- |
| `0x00` | `flags` | 1 B | `[0]Valid [1]Static [3:2]Proto(TCP/UDP/ICMP) [5:4]Out_Iface [6]IPv6 [7]Rsvd`（已移除 `Aged_Rep`） |
| `0x01` | `client_idx` | 1 B | 索引片上 Client 表（0~255） |
| `0x02` | `client_gen` | 1 B | 与 `client_entry.gen` 比对，防止终端下线复用 `client_idx` 窗口内旧流误用新 MAC |
| `0x03` | `rsvd0` | 1 B | 对齐保留 |
| `0x04` | `LAN_Port` + `Remote_Port` | 4 B | 内网源端口 (2B) + 对端端口 (2B) |
| `0x08` | `Remote_IP` | 4 B | 对端公网 IPv4（UL 5 元组校验；DL 按 Full-Cone 可配置跳过） |
| `0x0C` | `Reserved` | 20 B | 预留扩展（**严禁放每包计数器**，保持 N22 严格只读） |

**IPv6 统一热表项（32 B，Phase 2 无缝共用同一 stride）**：
- `flags(1B) + client_idx(1B) + client_gen(1B) + rsvd(1B) + LAN_Port(2B) + Remote_Port(2B) + LAN_IPv6_IID(8B) + Remote_IPv6(16B) = 32 B`。
- `/64` LAN 前缀与 WAN 前缀存全局寄存器；因 IPv6 隐私扩展（RFC 4941）单终端可能轮换多个临时 IID，表项直接存 8B IID，`client_idx` 仅用于取 MAC。

### 3.2 片上 Client 表（D4，384 B ~ 1 KB）

```c
/* 放 Core2 本地 SRAM/DLM，单周期读取；Core0 唯一写者（Single-Writer） */
typedef struct __attribute__((packed, aligned(4))) {
    uint8_t  mac[6];      /* 终端 MAC（不压 OUI，兼容 iOS/Android MAC 随机化） */
    uint8_t  iface;       /* 0=USB_RNDIS, 1=WiFi_Main, 2=WiFi_Guest */
    uint8_t  gen;         /* 终端复用代号，每次重分配 +1 */
    uint32_t lan_ip;      /* 当前 LAN IPv4（天然支持主网/访客网多子网） */
    uint32_t flags;       /* [0]valid, [1]ipv6_en 等 */
} nat_client_entry_t;     /* 16 B × 64 终端 = 1 KB */
```

### 3.3 端口分配、可逆置换与专用 UL 5 元组索引（回应 B7 / G4 / 代码实证）

- **替换现有端口分配器**：`ref_code/u560_mifi/01_table/nat.c:56` 原逻辑从 `local_port` 起在 `49152~65535` 线性探测，与 O(1) 索引不兼容。Core0 改为 **Free-List / Bitmap 分配器**：
  - `Entry_Idx 0 ~ 15`：保留给静态端口转发 / DMZ（对齐 `NAT_STATIC_ENTRY_MAX = 16`）；
  - `Entry_Idx 16 ~ 4095`：动态池（4080 条流）。
- **下行 O(1) 可逆伪随机置换（防 G4 端口预测）**：`wan_port = PORT_BASE + (((idx * A) ^ B) & 0xFFF)`（`A` 为奇数，模 4096 存在乘法逆元 `A⁻¹`），Core2 收到下行包后 2 条指令反解 `idx` 直达热表，零 Hash 冲突、同时消除连续端口扫描预测面。
- **专用 UL 5 元组索引 SRAM（回应 B7）**：独立于 DataCache 之外（**12 KB：`4096 × 3B [12b Tag | 12b Entry_Idx]`** 或 **16 KB：`4096 × 4B [16b Tag | 12b Entry_Idx | 4b Flags]`**），以**完整 5 元组**哈希（替代现网 3 元组哈希，防同源多连接挤爆 8-Way 固定桶），命中后回热表比对完整 5 元组。

### 3.4 快路径准入、改写、校验和与分片硬规则（回应 B6 / `代码解读.md`）

1. **快路径准入（按 `u560_fast_nat.c` 实测对齐）**：仅放行非分片 IPv4 TCP/UDP（含 **TCP 纯 ACK 放行**）；`SYN/FIN/RST`、分片、非 IPv4、ICMP Error、`TTL <= 1`（直接丢弃）、未知协议全部 Punt 给 Core0。
2. **现场增量 Checksum（D3，RFC 1624，~20~30 cyc）**：
   - 每方向执行 **6 次 16-bit 替换**：IP 头（源/目 IP 高低字 ×2 + `(TTL, proto)` → `(TTL-1, proto)` ×1）与 L4 头（IP 高低字 ×2 + Port ×1）。
   - **严格改写顺序**：必须先读并锁存包头旧字段算完校验和，**再**写回新 IP / Port / TTL。
   - **UDP / TCP 零校验和特判**：UDP 原校验和为 `0x0000` 必须原样跳过；UDP 计算结果为 `0x0000` 必须强转 `0xFFFF`；TCP `0x0000` 为合法值正常计算。
   - **RNDIS Offload 标志检测**：解析 44B RNDIS Per-Packet-Info，若主机标记 Checksum Offload（包内 L4 校验和为未计算值或伪首部），禁止走增量路径，直接 Punt 或走全量校验。
3. **IP 分片硬约束**：统一判据 `(be16(ip + 6) & 0x3FFF) != 0`（**严禁照抄** `ipv4_nat.c` 漏判 1/256 非首片的 `ipoffset[1] != 0`，**严禁照抄** 多客户端会错投的全局 `nat_entry_cache`），**所有分片一律 Punt 给 Core0**。

---

## 4. V0.2 自定义总线级只读 NAT DataCache 微架构规格（Golden Spec）

### 4.1 存储组织与行内双条目（采纳 D2 方案 A1：64B Line × 2 条目）

- **Main Cache**：**16 KB、4-Way、64 Sets × 64 B Line**。每条 64 B Line 承载 **2 条相邻 32 B 热表项**（`Addr[5]` 选半行），总容量 **512 条双向热流**（匹配 DDR3/DDR4 64B BL8 最小突发效率；若后端确认目标 PSRAM 32B 突发无损且 T0 Trace 显示活跃流 <200，可无缝裁剪为 8 KB / 32B Line）。
- **地址切分与 Set 异或折叠（S4 / M4）**：
  - `Addr[4:0]`：32B 表项内偏移；`Addr[5]`：64B 行内半行选择；
  - `Set Index (6-bit)`：`Addr[11:6] ^ Addr[17:12]`（异或折叠，消除 free-list churn 后的 Conflict Miss 聚集）；
  - `Tag`：`{region_id(1b), Addr[18:12](7b)}`（译码器保证包含性，支持未来双区间不别名）。
- **单口 Tag RAM（1 KB，彻底解决 B3 + M3）**：
  - 64 Sets × 4 Ways × 16-bit 紧凑位域：`[15] Valid(1b) | [14] Parity(1b, M3) | [13:12] RRIP(2b) | [11:8] Rsvd | [7:0] {RegID, Tag}`。
  - **不再存放 TS 与 `Aged_Reported`**，Tag RAM **仅在 Refill 和 INV 时写入**，彻底消除单口 SRAM 每命中读改写冲突；Tag 奇偶校验错误时触发硬件异常/自动按 Miss 处理并置位 `STATUS.PARITY_ERR`，杜绝位翻转引发跨用户错投。

### 4.2 Flow Liveness Table（FLT，8 KB）与双时间基（解决 B2 / B4）

- **FLT 结构**：`4096 × 16-bit = 8 KB` 单口 SRAM，按 `Entry_Idx = (Addr - NAT_BASE) >> 5` 直接索引，覆盖全部 4096 条流。
- **双时间基**：
  - **Tick_10ms（16-bit）→ FLT**：每次查表（无论 Main Hit / Miss、上行 / 下行）均对 `FLT[Entry_Idx]` 写入当前 `Tick_10ms`（仅当 `FLT[idx] != Tick_10ms` 时写，实际写频次极低）。16-bit 补码安全量程 **327.6 s**，完整覆盖现网 **120 s TCP/UDP 空闲超时 + 60 s 回收 + 30 s 刷新保护**。
  - **Tick_1ms（16-bit）→ Staging Buffer**：维持 50~500 ms 准入窗口的毫秒级分辨率。
- **彻底删除 Eviction FIFO / Aging FIFO / `Aged_Reported`**：Core0 通过 APB 窗口定时批量读取 FLT（每 30 s 扫 8 KB 几乎零开销）或结合软件 32-bit 定时器判定真正过期流，消除 `QUERY_TS MISS ≠ 空闲` 的正确性缺陷。

### 4.3 访存准入、替换与并发通道（回应 M2 / G4）

| 命中状态 | 准入判定（1ms Tick） | Main Cache 动作 | Staging Buffer（32/64 项）动作 | 总线返回与 FLT 动作 |
| :--- | :--- | :--- | :--- | :--- |
| **1. Main Hit** | 无需判定 | 仅读 Data RAM（**不写 Tag**），`Addr[5]` 选 32B | 无动作 | 返回目标 Word；更新 `FLT[idx] = Tick_10ms`；`MAIN_HIT++` |
| **2. Main Miss + Staging Hit（准入）** | `(Tick_1ms - Stg.TS) <= PROMOTE_WIN` | 选 Victim Way（空槽优先，否则 RRIP 最远），发起 64B Refill，写 Tag + Parity | 清除该项（`Valid = 0`） | Refill 返回 Word；更新 `FLT[idx]`；`STG_PROMOTE++` |
| **3. Main Miss + Staging Hit（超时）** | `(Tick_1ms - Stg.TS) > PROMOTE_WIN` | 无动作 | 刷新 `Stg.TS = Tick_1ms` | 单笔直通读 DDR；更新 `FLT[idx]`；`STG_EXPIRE++` |
| **4. Double Miss** | 无需判定 | 无动作 | FIFO 轮转登记 `[V=1, Addr[31:6], Tick_1ms]` | 单笔直通读 DDR；更新 `FLT[idx]`；`BYPASS_MISS++` |

- **Bypass 与 Refill 并发（M2）**：AXI4 Master 出口配置独立双响应队列（Refill 队列 + Bypass 队列，各 2 项，~1K Flops），确保 64B Refill 期间不阻塞 Core2 的 Non-Cacheable 描述符预取与包头读写。

### 4.4 `INV_ADDR` 与在飞 Refill 竞态防护（回应 B5 / `MEM_OPT` §6.2 修正）

- **整行失效（方案 i）**：`INV_ADDR` 按 **64 B 行粒度（`Addr[31:6]`）** 同步清除 Main Cache 与 Staging Buffer 中对应行（邻居被驱逐仅代价 1 次 miss，硬件零复杂度）。
- **防“幽灵表项复活”硬件锁存**：
  - 执行 `INV_ADDR` 时，硬件锁存 `pending_inv_addr[31:6]`（**必须按 64B 行粒度匹配**，确保整条在飞 64B Refill 若包含被删半行则整体丢弃不写回 Tag/Data RAM，同时返回错误或触发重新直通读）。
  - 执行 `INV_ALL`（如 WAN IP 变更，回应 G5）时，硬件递增 `flush_epoch[3:0]`，所有在飞 Refill 返回时比对发起时的 epoch，不等则直接丢弃。
- **`CMD_DONE` 时序承诺（S12）**：无在飞 Refill 时 1~2 拍返回；存在在飞 Refill 时最坏等待当前 Refill 完成（≤ $L + 8$ cycles）。

---

## 5. 双核一致性、Punt 慢路径与 MMIO 接口（回应 G1~G5 / S1~S5 / `NOTICE.md`）

### 5.1 显式硬件一致性协议（回应 `NOTICE.md` §5）

`ref_code/u560_mifi/NOTICE.md` §5 证实软件移植时已移除 `nat_lock()`，全靠调用约定维持隐式一致性。本架构强制实施 **硬件级 Single-Writer 协议**：
- **严禁原地修改**：`Valid == 1` 时 Core0 禁止原地改写 32B 表项字段，修改统一走“置 `Valid=0` → `INV_ADDR` 等 `CMD_DONE` → 延迟数 ms（RCU Free-List 队尾）→ 复用写新表项 → 最后置 `Valid=1`”。
- **Core0 内存属性**：128 KB 热表区（`2^17` 对齐）在 Core0 N45 PMA 中划为 **1 条 NAPOT Non-Cacheable 规则**，彻底规避 N45 64B L1 D-Cache 写回引发的 False Sharing 与软件 Clean 遗漏。
- **WAN IP 变更（G5）**：因采用现场计算 Checksum（D3），WAN IP 变更无需重建 Delta，Core0 更新全局 `WAN_IP_REG` 后发 1 次 `INV_ALL` 即可。

### 5.2 Punt 慢路径与防重复建流机制（回应 G1 / G2 / G3）

- **Punt 通道**：在 DDR 划分 Non-Cacheable **Punt Ring**（默认 256 描述符深，Core2 写 / Core0 读），Core2 写入描述符后通过硬件 **Doorbell / IPI 中断**（带中断合并阈值/超时）唤醒 Core0。
- **防 SYN Flood 限速**：Punt 入口加令牌桶限速（如 2,000 pkt/s），超限或 Punt Ring 满时直接 Drop Newest 并计数，保护 Core0 LTE PS 实时性。
- **防并发重复建流（G2）**：Core0 收到首包 Punt 后先在 UL 索引槽位或软件哈希表中置 `Pending` 态并去重，同流后续包在建表完成前由 Core0 队列缓发或合并，杜绝 UL 固定桶重复插入。
- **组播/广播例外（G3）**：下行组播/广播需复制到多 LAN 口，统一 Punt 给 Core0 走软件复制（明确作为单播零拷贝的例外）。

### 5.3 APB / AXI-Lite MMIO 寄存器映射表（`0x00 ~ 0x44`，回应 S1 / S3 / S5）

APB 从口与 200 MHz 主时钟域间采用标准两级同步器（CDC 仅限 APB 边界，内部全同步）：

| 偏移 | 寄存器名 | 权限 | 核心位域与功能 |
| :---: | :--- | :---: | :--- |
| `0x00` | `CTRL` | R/W | `[0]CACHE_EN [1]STAGING_EN [2]BYPASS_CONC_EN [3]CNT_CLR [31]SOFT_RST` |
| `0x04` | `STATUS` | RO / W1C | `[0]CMD_BUSY [1]ERR_WR_PROT [2]PARITY_ERR [7:4]FLUSH_EPOCH` |
| `0x08` | `PROMOTE_WIN` | R/W | `[15:0]` Staging 准入窗口 `X`（单位：1ms Tick） |
| `0x0C` | `TICK_1MS` | R/W | `[15:0]` 1ms 基准（支持软件写值用于仿真加速） |
| `0x10` | `TICK_10MS` | R/W | `[15:0]` 10ms 基准（供 FLT 老化时间比对） |
| `0x14` | `CMD_ADDR` | R/W | 64B 对齐物理地址（`INV_ADDR`） |
| `0x18` | `CMD_CTRL` | R/W | `OPCODE`（`INV_ADDR` / `INV_ALL`）+ `START` / `DONE[8]` |
| `0x1C ~ 0x28` | `NAT_BASE / LIMIT / UL_BASE / WAN_IP` | R/W | 地址译码基址与全局 `WAN_IP` 寄存器 |
| `0x2C` | `INT_EN` | R/W | `[0]ERR_WR_PROT_EN [1]PARITY_ERR_EN`（已与 `INT_STAT` 拆分） |
| `0x30` | `INT_STAT` | R/W1C | 对应中断状态位 |
| `0x34 ~ 0x40` | `PERF_CNT[0..3]` | RO | `Main_Hit` / `Stg_Promote` / `Stg_Expire` / `Bypass_Miss`（32-bit） |
| `0x44` | `VERSION` | RO | 硬件/QEMU/驱动三方同源对齐版本号（如 `0x0002_0000`） |
| `0x2000 ~ 0x3FFF` | `FLT_WINDOW` | RO | 8 KB FLT 映射窗口，供 Core0 定时批量扫描老化 |
| `0x4000 ~ 0x7FFF` | `UL_IDX_WINDOW` | R/W | 12~16 KB 专用 UL 5 元组索引映射窗口（Core0 写 / Core2 读） |

---

## 6. ASIC PPA、SRAM 估算与物理实现（回应 M5）

| 模块 | 实现形态 | 规格计算 | 容量 / 规模 | 备注 |
| :--- | :--- | :--- | :---: | :--- |
| **Core2 指令内存 (ILM)** | Single-Port SRAM | `16K × 32-bit` | **64 KB** | 零等待单周期取指 |
| **Main Cache Data RAM** | Single-Port SRAM | `4 Ways × 64 Sets × 64B` | **16 KB** | 512 流；串行查表省 75% 动态功耗 |
| **Main Cache Tag RAM** | Single-Port SRAM | `64 Sets × 4 Ways × 16-bit` | **1 KB** | 含 1b 奇偶校验，仅 Refill/INV 写 |
| **Flow Liveness Table (FLT)** | Single-Port SRAM | `4096 × 16-bit` | **8 KB** | 10ms Tick，彻底替代双 FIFO |
| **专用 UL 5 元组索引** | Single-Port SRAM | `4096 × 3B / 4B` | **12 ~ 16 KB** | 移出 DataCache，零容量争抢 |
| **片上 Client 表** | SRAM / Flops | `64 × 16B`（或 `32 × 12B`） | **0.4 ~ 1 KB** | 消每包 ARP 查表与 lwIP 核心锁 |
| **Staging + 并发队列 + 控制逻辑** | Flops + Std Cells | 32/64 项 Tag + 双队列 + FSM | **~2K FF + 15~25K Gates** | **RTL 规模修正为 1,500 ~ 2,200 行** |
| **片上 SRAM 合计** | — | — | **101 ~ 106 KB** | 若 T0 实测活跃流 <200 可将 Data RAM 缩至 8KB（合计 93KB） |

---

## 7. 验证路线与现网资产复用（回应 S8 / S9 / S10 / `05_verify/`）

三方（QEMU C 模型、Core0 驱动、Core2 固件）共用同一份 `nat_cache_spec.h` 并校验 `0x44 VERSION` 寄存器：

1. **阶段 0 — FreeRTOS 全端口 Rx 抓包 + Python 周期级模型（回应 S8 / S9）**：
   - 在临界区 `taskENTER_CRITICAL_FROM_ISR` 内**同时锁存时间戳与索引**（`ts = read_us(); idx = g_wr++`），退出临界区后再写入 32B 紧凑记录到 8MB 共享 DDR。
   - 用 Python 周期级模型回放 `.bin` Trace，实测 **活跃流数 CDF（确认 256 vs 512 流收益）**、**Conflict Miss 占比（M4）**、`PROMOTE_WIN` 拐点及 $L=100/200/300$ 下的 300 Kpps 周期余量。
2. **阶段 1 — QEMU 多核行为模型 + Unicorn 校验和差分回归**：
   - QEMU 负责功能闭环、ABI 对拍、`INV_ADDR` 与在飞 Refill 竞态、FLT 老化与 RCU 删表验证。
   - 直接复用 `ref_code/u560_mifi/05_verify/run_fast_nat_checksum_regressions.py` 的测试矩阵（UDP 0/FFFF、TCP 0、TTL 边界、IP/TCP 选项）及 Unicorn **“零读写 Payload”** 内存断言，作为 Core2 固件与 RTL 的等价性黄金基准。
3. **阶段 2 — ZCU102 FPGA 原型（回应 S10）**：
   - AXI 路径延迟注入上调至 **100 ~ 300 cycles**（对齐真实低速 DDR/PSRAM + 互联争用），避免得出过于乐观的命中率与延迟结论。
4. **阶段 3 — ASIC 集成**：复用阶段 2 通过形式验证（`pending_inv_addr` 断言、Tag Parity 断言）与板级回归的 RTL，替换 Foundry SRAM Compiler 宏并接入 MBIST。

---

## 8. 仍需在评审会确认的 4 项工程边界

1. **Cellular 侧收发直通路径（G6）**：下行 PDCP SDU 是否能由硬件/DTD 直接投递至 Core2 队列，还是仍需 Core0 逐包中断转交？
2. **目标 DDR / PSRAM 最小突发宽度（D2）**：确认目标芯片外存最小突发为 64B（维持 A1：64B×2）还是 32B 无损（可切 A2：32B×1）。
3. **AXI4 Master 位宽与 D-Bus 形态**：下游 AXI Master 走 64-bit（8 拍 64B）还是 128-bit（4 拍）；Core2 D-Bus 直连 AHB-Lite 还是转 AXI4。
4. **量产合规清理（`NOTICE.md`）**：在 `ref_code/u560_mifi/` 补齐 Apache-2.0 `LICENSE` 并在 6 个派生文件头注明 NuttX 血统。
