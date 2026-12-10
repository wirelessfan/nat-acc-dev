# LTE Cat.4 MiFi SoC — NAT 硬件卸载与自定义 DataCache 架构提案（Proposal）

| 文档属性 | 内容 |
| :--- | :--- |
| **目标产品** | LTE Cat.4 MiFi SoC（下行 150 Mbps / 上行 50 Mbps，双栈峰值 200 Mbps） |
| **多核处理器拓扑** | `Andes N45 (Hart 0)`：PS + AP 控制面主核；`Andes N45 (Hart 1)`：独立 PHY 实时核；`Andes N22 (Hart 2)`：NAT 数据面卸载核（Offload Core） |
| **核心卸载架构** | `N22 (Hart 2, 200 MHz, 64KB ILM)` + **自定义总线级只读 NAT DataCache（16KB 4-Way）** + `SG-DMA (DW_axi_dmac LLI)` |
| **参考基线** | `doc/ZCU102开源RISC-V核推荐.pdf`、`doc/U380_数据面软硬件划分_uni_netbuf全景版_20261111.pptx` |
| **提案用途** | 面向 ASIC 前端/验证/后端与嵌入式软件团队的架构评审、PPA 评估及 QEMU / ZCU102 FPGA 建模对齐基准 |

---

## 1. 提案背景与业务规格约束

在双 N45 架构中，若由 **N45 (Hart 0, PS + AP)** 直接承担 USB RNDIS、Wi-Fi 驱动高频收发中断及 NAT 路由快路径转发，高频包中断会干扰 LTE L2（1ms TTI）实时调度，且数据包搬运会严重污染主核 L1 Cache。引入独立卸载小核 **N22 (Hart 2)** 与**自定义总线级只读 NAT DataCache** 的核心目标，是在极低面积与功耗代价下实现数据面与控制面物理隔离。

- **流量模型与算力预算**：双向峰值速率 200 Mbps；常规大包约 20 Kpps，真实混合流（含 64B TCP ACK / DNS / 心跳）约 40~80 Kpps。N22 (Hart 2) 运行在 200 MHz 时，单包平均处理预算高达 **2,500 Cycles**，算力高度充裕，真正瓶颈在于外存（DDR / PSRAM）访问延迟与总线带宽争用。
- **流表规模与局部性**：MiFi 面向 8~32 终端、IPv4/IPv6 双栈及正反向流表，计入 Hash 装载因子后，完整 NAT 主表规模为 **256KB ~ 384KB**。片上独占 384KB SRAM 的面积与漏电代价过高；但 MiFi 流量符合显著的“二八定律”（约 90% 流量集中在 50~150 条活跃大象流），因此采用 **“主表驻留 DDR + 片上 16KB 定制只读 DataCache”** 架构，以最小面积换取 >90% 查表命中率。
- **工具链与调试统一**：选用同源 Andes N22 (Hart 2) 与双 N45 共用同一条标准 RISC-V JTAG 调试链、编译器及 Trace 生态；通过外挂总线级自定义 DataCache 实现核与缓存解耦，不侵入 CPU 内部流水线。

---

## 2. SoC 总体架构与多核职责划分

卸载子系统作为“三端硬件交换机”，接管 Cellular（与 Hart 0 共享内存 Ring Buffer / MP_FIFO）、USB RNDIS 与 Wi-Fi 之间的快路径转发；Hart 0 仅处理慢路径建链、协议栈及流表生命周期管理。



### 2.1 多核与硬件模块职责边界

| 模块 / 核心 | 角色定位 | 核心职责与设计约束 |
| :--- | :--- | :--- |
| **Andes N45 (Hart 0)** | **PS + AP 控制面主核** | 运行 FreeRTOS（LTE PS + light-AP 协议栈）；处理慢路径（首包 SYN 建链、DHCP/ARP/DNS、路由与防火墙）；作为 **NAT 主表唯一写者（Single-Writer）**，负责建表、预计算增量 Checksum 差值、接收 Eviction/Aging 中断并通过 APB/AXI-Lite MMIO 执行 `QUERY_TS` 与安全删表。 |
| **Andes N45 (Hart 1)** | **独立 PHY 实时核** | 专注 LTE/5G PHY 实时处理，与数据面物理隔离，不受网络中断与缓存污染影响。 |
| **Andes N22 (Hart 2)** | **Offload Core（卸载核）** | 标准 RV32IMAC/EMAC（200 MHz，无 ACE 自定义指令）；配 **64KB 本地 ILM** 单周期零等待取指（无 I-Cache）；负责快路径 5 元组查表、包头改写与软件增量 Checksum 计算。 |
| **自定义 NAT DataCache** | **总线级只读流表缓存** | 挂接在 N22 D-Bus 与 SoC AXI4 Interconnect 之间；16KB 4-Way（64B Line）+ 32 项纯 Tag Staging Buffer + 后台空闲周期老化扫描器 + 地址硬 Bypass + N22 写保护 + N45 APB/AXI-Lite 控制口。 |
| **SG-DMA (`DW_axi_dmac`)** | **零拷贝搬运引擎** | 利用原生 LLI 链表模式完成 USB RNDIS 44B 包头拆包/拼接与 Payload 零拷贝搬运（正常白名单路径 Payload Copy = 0）。 |

### 2.2 Checksum 与 DMA 软硬件划分结论

- **采用 N22 软件计算增量 Checksum（RFC 1624）**：NAT 转发仅修改 IP 与 Port（6~8 字节），N22 纯 RV32I 软件计算 IP + TCP/UDP 增量 Checksum 仅需 **15~25 Cycles**（不足 2,500 Cycles 单包预算的 1%）；若由 Hart 0 建表时预计算 `UL_Csum_Delta` / `DL_Csum_Delta` 存入 64B 流表项，N22 仅需一次加法与进位折叠。无需为 Checksum 采购 Andes ACE 指令授权或换核。
- **不改造 `DW_axi_dmac` 内部通路**：Synopsys `DW_axi_dmac` 无原生内部数据流插件接口。纯 NAT 转发场景直接复用其 LLI 链表即可；未来若需对 1500B 整包计算 Payload Checksum，可在 `DW_axi_dmac` 独立 AXI Master 出口外挂纯被动 **AXI Snooper**（~1K~2K Gates，零延迟侵入、不改 Synopsys RTL）。

---

## 3. 统一双向 NAT 主表与索引优化

本方案保留**上下行合并的统一双向 NAT 主表**（驻留 DDR），并在硬件 Cache 视角下消除双键索引带来的二次访存开销：

### 3.1 合并表项对 16KB DataCache 的三大红利

1. **有效缓存容量翻倍**：TCP 流量天然双向（下行大包 + 上行 ACK）。合并后同一条流的双向流量命中同一条 **64B Cache Line**，16KB Cache 可常驻 **256 条活跃双向流**（分表存储有效容量直接腰斩为 128 条）。
2. **双向老化天然同步**：单条合并表项仅维护一个 `Last_Access_TS`，任意方向有包即刷新时间戳，杜绝“单向下载满速但反方向误老化”。
3. **控制面同步开销减半**：Hart 0 删流只需发 1 次 `INV_ADDR`，后台 Scrubber 扫描及 Eviction/Aging FIFO 上报量减半。

### 3.2 单 WAN 口 O(1) 零 Hash 下行索引 + 紧凑上行索引

利用 MiFi 单 WAN 口（单一公网 IP）与 LTE Cat.4 下行占大头（150M vs 50M）的特征：

- **下行（WAN → LAN）**：Hart 0 分配连续 `WAN_Port` 池（如 `10000 ~ 14095`，共 4096 条流）。N22 收到下行包后直接计算 `idx = wan_port - 10000`，**O(1) 一次访存直达 `NAT_Table[idx]`（64B Line）**，比对 `Remote_IP / Remote_Port / Proto` 即完成转发，零 Hash 冲突、零指针跳转。
- **上行（LAN → WAN）**：维护轻量紧凑 Hash 索引表，每槽位仅 4 字节：`[16b Key_Tag | 12b Entry_Idx | 4b Flags]`。单条 64B Cache Line 可装入 16 个上行索引槽位，局部性极高；取到 `Entry_Idx` 后访问 `NAT_Table[idx]`，且常被下行流量预热在 Cache 中直接命中。
- **冲突与对齐硬约束**：单条表项严格 **64B 且 64B 对齐**；禁用哈希链表（避免 Pointer Chasing），冲突采用 4-Way/8-Way 固定桶开放寻址。

### 3.3 64B 统一双向 NAT 表项参考布局（IPv4）

| 字段 | 字节数 | 说明 |
| :--- | :---: | :--- |
| `Valid / Proto / Out_Iface / Flags` | 4 B | `Valid` 置于首字，便于硬件回填时识别空槽并避免空槽占缓存 |
| `LAN_IP + Remote_IP` | 8 B | 双向共用核心 IP（`WAN_IP` 全局唯一，存寄存器即可） |
| `LAN_Port + WAN_Port + Remote_Port` | 6 B | 双向传输层端口 |
| `LAN_MAC` | 6 B | 下行转发直接改写目的 MAC |
| `UL_Csum_Delta + DL_Csum_Delta` | 8 B | Hart 0 建表预计算增量 Checksum 差值，N22 直接查表累加 |
| `Reserved / VLAN / QoS / 元数据` | 32 B | 预留扩展（若扩展 IPv6 双栈则刚好填满 64B） |

---

## 4. 自定义总线级只读 NAT DataCache 微架构规格（Golden Spec）

为确保 QEMU 行为模型（C）与 ZCU102 FPGA 原型（Verilog RTL）100% 规则对齐，本节定义所有地址映射、状态转移与边界条件。

### 4.1 地址切分、硬 Bypass 与写保护

主 Cache 固定配置为 **16KB、4-Way、64B Line（64 Sets）**，Staging Buffer 为 **32 项全相联纯 Tag 幽灵表**，NAT 主表位于 DDR 物理区间 `[NAT_BASE, NAT_BASE + 512KB)`（若 TCP/UDP 分表且物理不连续，可扩展为 2 组 `[BASE, LIMIT]` 译码寄存器，优先建议 DDR 连续排布）。

- **硬 Bypass 规则**：
  - 命中 `[NAT_BASE, NAT_BASE + 512KB)` 且为 **读请求** → 进入定制 DataCache 流程。
  - 区间外的所有读写请求（数据包 Payload Buffer、Ring 描述符、DMA/外设寄存器）→ **直接 Bypass 到下游 AXI4 Master**，不更新 Tag、Staging 与性能计数器，杜绝大包冲刷热表。
- **N22 写保护规则**：若 N22 误对 `[NAT_BASE, NAT_BASE + 512KB)` 发起写请求，硬件直接 Bypass 并置位 `STATUS.ERR_WR_PROT`（严格贯彻 Single-Writer 原则）。
- **32-bit 物理地址切分**：
  - `Addr[5:0]`：64B Cache Line 内偏移（Offset）
  - `Addr[11:6]`：64 个 Set 索引（Set Index）
  - `Addr[31:12]`：Main Tag（紧凑 Tag RAM 存低 14-bit，覆盖范围充足）
  - `Addr[31:6]`：Staging Tag（26-bit 全相联匹配）
- **Tag RAM 紧凑 32-bit 位域（每 Set 4-Way = 128-bit 单周期并行读）**：
  - `[31]` `Valid (1b)` | `[30]` `Aged_Reported (1b)` | `[29:16]` `Tag (14b)` | `[15:0]` `Last_Access_TS (16b)`

### 4.2 访存准入与替换状态转移表

N22 发起 NAT 区间读请求后，硬件并行查询 Main Cache（目标 Set 的 4 路）与 Staging Buffer（32 项），按以下 4 种分支执行：

| 命中状态 | 准入条件判定 | Main Cache 动作 | Staging Buffer 动作 | 总线与数据返回 | 性能计数器 |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **1. Main Hit** | 无需判定 | `Way.TS = Global_Tick`<br>`Way.Aged_Reported = 0` | 无动作 | 直接从 Data RAM 返回 | `PERF_MAIN_HIT++` |
| **2. Main Miss + Staging Hit（准入）** | `(Global_Tick - Stg.TS) <= PROMOTE_WIN` | **触发晋升（Promote）**：选 Victim Way，发起 64B AXI Refill，写入新 Tag、`TS = Global_Tick`、`Aged_Reported = 0` | 清除该项（`Valid = 0`） | Refill 完成后返回目标 Word | `PERF_STG_PROMOTE++` |
| **3. Main Miss + Staging Hit（超时）** | `(Global_Tick - Stg.TS) > PROMOTE_WIN` | 无动作（不晋升） | 刷新 `Stg.TS = Global_Tick` | 发起单笔非缓存读直通 DDR 返回 | `PERF_STG_EXPIRE++` |
| **4. Double Miss** | 无需判定 | 无动作 | 按 `fifo_ptr` 轮转覆盖写入 `[V=1, Addr[31:6], Global_Tick]`，`fifo_ptr++` | 发起单笔非缓存读直通 DDR 返回 | `PERF_BYPASS_MISS++` |

**Victim Way 受害者选择规则**（触发晋升时在目标 Set 的 4 个 Way 中选择）：
1. **优先填坑**：若存在 `Valid == 0` 的空槽，选编号最小者（Way 0 → Way 3），不写 Eviction FIFO。
2. **按最老时间戳淘汰**：若 4 路全满，计算每路空闲时长 `age[i] = (uint16_t)(Global_Tick - Way[i].TS)`（16-bit 补码减法天然免疫 <32,768 Tick 回绕），选 `age[i]` 最大者（相等时选 Way 编号最小者）。
3. **淘汰上报**：将受害者的 `(Victim_Addr[31:6], Victim_TS)` 压入 16 深 Eviction FIFO。

### 4.3 四个必须定死的边界防坑规则

1. **后台 Scrubber 防刷屏（`Aged_Reported` 标志位）**：200 MHz 下空闲周期顺序扫描 256 条 Tag 全表仅需 **1.3 μs**。当 Scrubber 发现 `Valid == 1 && Aged_Reported == 0 && (Global_Tick - TS) > AGING_THRESH` 时，压入 Aging FIFO 并立即置 `Aged_Reported = 1`，此后跳过该项；仅在 N22 再次命中（硬件清 0）或 Hart 0 执行 `INV_ADDR` 后重置。
2. **FIFO 满时“绝不反压数据面”原则**：Eviction / Aging FIFO 满时，新记录直接丢弃（Drop Newest）并置位粘滞溢出标志 `STATUS.EVICT_OVF` / `STATUS.AGING_OVF`（W1C），严禁阻塞 N22 查表与替换。Hart 0 依靠定时冷表扫描 + `QUERY_TS` 二次确认兜底，一致性零风险。
3. **`INV_ADDR` 与 `QUERY_TS` 覆盖范围**：
   - `INV_ADDR`：必须**同时清除 Main Cache 与 Staging Buffer** 中匹配的 `Addr[31:6]`，防止刚删流残留在 Staging 中触发误晋升。
   - `QUERY_TS`：**仅查 Main Cache**；未命中即返回 `HIT = 0`（即便在 Staging 中也视作未常驻热表，允许按冷表老化）。
4. **单口 Tag RAM 固定优先级仲裁**：严格按 `N22 查表 (最高) > N45 MMIO CMD (次高) > 后台 Scrubber (最低)` 3 选 1 仲裁，保证 Hart 0 的 `CMD_DONE` 在 1~2 拍内返回。

### 4.4 开源 RTL 参考与自研实现策略

| 开源项目 | 语言 / 协议 | 定位 | 本项目工程用法建议 |
| :--- | :--- | :--- | :--- |
| `pulp-platform/axi_llc` | SystemVerilog / Solderpad v0.51 | 工业级 AXI 总线 Cache | 参考其 AXI-Lite 控制口、Flush/Inv 状态机、主通路仲裁与 SRAM 封装规范。 |
| `IObundle/iob-cache` | Verilog / MIT | 轻量可配总线 Cache | 参考其单请求流水线与 AXI4 后端接口，裁剪 Write-Back 后适配 Staging 与时间戳逻辑。 |
| `openhwgroup/cv-hpdcache` | SystemVerilog / Solderpad v2.1 | 高阶非阻塞 L1 D-Cache | 仅作 CMO 维护状态机与 ASIC 级 SV 编码风格参考（不直接魔改）。 |

**落地建议**：因本设计具备“N22 只读（无 Dirty/Write-Back）+ 64B 固定行 + 地址硬 Bypass + 独立 MMIO 控制口”极简特征，建议参考 `iob-cache` 核心状态机与 `axi_llc` 控制口规范后，**直接手写约 600~800 行精简 RTL**，比裁剪通用乱序/写回 Cache 更干净，也更利于后续 DFT 与形式验证。

---

## 5. 双核一致性与同步协议（无 CCI 方案）

在无硬件一致性总线（CCI）前提下，采用 **Single-Writer（单写者）原则** 彻底消除双核写冲突：
- **NAT 规则内容**：仅 **N45 (Hart 0)** 写 DDR 主表；**N22 (Hart 2)** 与自定义 DataCache 严格只读。建议在 Hart 0 PMP/MMU 中将 NAT 主表区间配置为 **Non-Cacheable 或 Write-Through**，彻底消除软件漏做 D-Cache Clean 的风险。
- **流活跃时间戳**：仅自定义 DataCache 硬件在 Tag RAM 维护，绝不回写 DDR；通过异步 FIFO 中断与 `QUERY_TS` 同步给 Hart 0。
- **严禁原地修改**：`Valid == 1` 时禁止 Hart 0 原地改写表项字段（防止 N22 64B Burst Refill 产生撕裂读）；修改统一拆分为“删旧项 → 改写 → 置 `Valid = 1`”。

### 5.1 老化确认与无锁 RCU 安全删表时序

```mermaid
sequenceDiagram
    participant N45 as N45 (Hart 0: PS+AP)
    participant Cache as 自定义 NAT DataCache 硬件
    participant DDR as DDR 统一双向 NAT 主表

    rect rgb(239, 246, 255)
        Note over N45,DDR: 场景 A：老化前二次确认（防误杀常驻大象流）
        Cache-->>N45: 1. Eviction / Aging FIFO 水位线或非空 IRQ
        N45->>Cache: 2. 拟删冷表流前：写 MMIO QUERY_TS(Addr)
        Cache-->>N45: 3. 返回 DONE + HIT/MISS + Last_Access_TS
        Note over N45: 若 HIT 且 TS 新鲜 → 刷新冷表取消删除<br/>若 MISS 或超时 → 进入场景 B
    end

    rect rgb(254, 242, 242)
        Note over N45,DDR: 场景 B：安全删除 / 修改流表（无锁 RCU 延迟复用，杜绝撕裂读）
        N45->>DDR: 1. 置表项 Valid = 0（Non-Cacheable 写或 Clean D-Cache）
        N45->>Cache: 2. 写 MMIO CMD_ADDR + INV_ADDR(START=1)
        Note over Cache: 同步清除 Main Cache & Staging Buffer 对应项<br/>等待当前 N22 查表周期完成
        Cache-->>N45: 3. 置位 CMD_CTRL[8] (INV_DONE = 1)
        Note over N45: 4. 槽位挂入 Free List 队尾，延迟数 ms 后复用
    end
```

### 5.2 APB / AXI-Lite MMIO 寄存器映射表（`0x00 ~ 0x3C`）

| 偏移地址 | 寄存器名 | 权限 | 位域与核心功能 |
| :--- | :--- | :---: | :--- |
| `0x00` | `CTRL` | R/W | `[0] CACHE_EN`, `[1] STAGING_EN`, `[2] SCRUB_EN`, `[3] CNT_CLR`, `[31] SOFT_RST` |
| `0x04` | `STATUS` | RO / W1C | `[0] CMD_BUSY`, `[1] ERR_WR_PROT`, `[2] EVICT_OVF`, `[3] AGING_OVF`, `[15:8] EVICT_FIFO_CNT`, `[23:16] AGING_FIFO_CNT` |
| `0x08` | `PROMOTE_WIN` | R/W | `[15:0]` Staging 准入时间窗口 `X`（单位：Tick） |
| `0x0C` | `AGING_THRESH` | R/W | `[15:0]` 后台扫描器老化超时阈值（单位：Tick） |
| `0x10` | `GLOBAL_TICK` | R/W | `[15:0]` 硬件粗粒度时间基准（支持软件写值用于仿真测试加速） |
| `0x14` | `CMD_ADDR` | R/W | 64B 对齐物理地址（用于 `INV_ADDR` / `QUERY_TS`） |
| `0x18` | `CMD_CTRL` | R/W | `OPCODE`（`INV_ADDR` / `QUERY_TS` / `INV_ALL`）+ `START` / `DONE[8]` / `HIT` |
| `0x1C` | `CMD_RESULT_TS` | RO | `QUERY_TS` 命中时返回的 `Last_Access_TS` |
| `0x20 / 0x24` | `EVICT_FIFO_ADDR / _TS` | RO | 读取 `_TS` 自动 Pop 淘汰队列队首 |
| `0x28` | `AGING_FIFO_ADDR` | RO | 读取此寄存器自动 Pop 老化候选队列队首 |
| `0x2C` | `INT_EN / INT_STAT` | R/W1C | Eviction 水位线中断使能/状态、Aging 非空中断使能/状态 |
| `0x30 ~ 0x3C` | `PERF_CNT[0..3]` | RO | 32-bit 计数器：`Main_Hit` / `Stg_Promote` / `Stg_Expire` / `Bypass_Miss` |

---

## 6. ASIC PPA、SRAM 估算与物理实现要点

按默认推荐配置（16KB 4-Way 主 Cache、64B Line、32 项纯 Tag Staging Buffer、16 深 Eviction/Aging FIFO）评估片上硬件开销：

### 6.1 片上存储与逻辑规模明细

| 模块 | 实现形态 | 规格计算 | 容量 / 规模估算 | 备注 |
| :--- | :--- | :--- | :--- | :--- |
| **N22 指令内存 (ILM)** | Single-Port SRAM | `16K × 32-bit` | **64 KB** | 存放裸机卸载固件，单周期零等待取指 |
| **Main Cache Data RAM** | Single-Port SRAM | `4 Ways × (64 Sets × 64B)` | **16 KB** | 可选 4 个 4KB Bank 或 1 个 16KB 宏（功耗/面积权衡） |
| **Main Cache Tag RAM** | Single-Port SRAM | `64 Sets × 4 Ways × 32-bit` | **1 KB** | 128-bit 宽单周期并行读 4-Way 比对 |
| **Staging Buffer** | Flip-Flop (Reg) | `32 项 × 43-bit`（含 26b Addr） | **~172 B** | 全相联并行比对，约 1.1K ~ 1.4K Flops |
| **Eviction / Aging FIFO** | Flip-Flop (Reg) | `16 × 42b + 16 × 26b` | **~136 B** | 约 0.9K ~ 1.1K Flops |
| **控制逻辑与状态机** | Standard Cells | 译码 / 仲裁 / Scrubber / APB / AXI | **~15K ~ 25K Gates** | 无 Write-Back、无 MSHR，面积极小 |

### 6.2 时钟、低功耗与可测性设计

- **单时钟域**：N22 (Hart 2)、ILM 与自定义 NAT DataCache 统一运行在 **200 MHz 单时钟域**，消除内部 CDC 延迟；外部 1ms / 10ms Tick 脉冲经两级同步器 + 边沿检测生成单拍 `tick_en`。
- **精细功耗门控**：
  - 访问 Bypass 区间或空闲时自动拉低 Data RAM 片选（`CS = 0`）。
  - 推荐采用 **串行查表（Tag First，再读命中 Way 的 Data RAM）**，可节省 **75% Data RAM 动态功耗**，仅增加 1 拍命中延迟（Cat.4 2,500 Cycles 预算下完全无感）。
- **DFT / MBIST 友好**：Tag RAM 与 Data RAM 均通过标准单端口同步 SRAM Wrapper 例化，便于后端直接插 MBIST 与扫描链。

---

## 7. 三阶段验证路线与 FreeRTOS 实测抓包方案

### 7.1 三阶段“同源对齐”演进路线（驱动代码零修改）

三方（QEMU C 模型 `nat_cache_sim.c`、Hart 0 驱动、Hart 2 固件）共用同一份头文件 `nat_cache_spec.h`（定义 `0x00~0x3C` 寄存器偏移、位域掩码与 64B 流表结构）：

1. **阶段 1 — QEMU 多核行为建模**：双 Hart 仿真（Hart 0 = N45 控制面，Hart 2 = N22 卸载核），在 `hw/misc/` 挂载 C 模型实现完整 MMIO 与 Staging/Aging 状态机。跑通“建表 → 查表晋升 → 淘汰回传 → 二次确认 → RCU 安全删表”闭环，并灌入真实 MiFi 抓包 Trace 遍历 `PROMOTE_WIN`（如 50ms / 200ms / 500ms）与容量（8KB / 16KB），输出命中率拐点报表。
2. **阶段 2 — ZCU102 FPGA 原型验证**：先用 Verilator / Vivado Sim 跑与 QEMU 相同的访问 Trace，逐拍比对 Eviction FIFO 与 `PERF_CNT` 输出完全一致后，在 ZCU102 上部署 RISC-V 软核 + 定制 DataCache RTL + SG-DMA 接 PS `S_AXI_HP0`；灌入 150M/50M 双向流，并在 AXI 路径注入 **20~50 cycle 延迟** 模拟真实低速 DDR/PSRAM 争用。
3. **阶段 3 — ASIC 集成与流片**：直接复用阶段 2 验证通过的 RTL 与软件驱动，将 FPGA BRAM 替换为目标工艺 Foundry SRAM Compiler 宏。

### 7.2 FreeRTOS 全端口 Rx 32B 紧凑抓包方案（Trace 采集）

为给阶段 1 QEMU 与阶段 2 FPGA 提供真实 MiFi 流量模型，在现有 FreeRTOS 固件中采用 **“全端口只抓 Rx + 共享 DDR 缓冲区离线 Dump”** 方案：

- **为何只抓全端口 Rx**：每个被转发的包仅经过唯一入站口（上行在 USB / Wi-Fi LAN Rx 触发 SNAT；下行在 LTE WAN Rx 触发 DNAT），全端口只抓 Rx 即可 100% 还原未来 N22 定制 Cache 的真实查表序列，零重复、零遗漏。
- **32B 紧凑结构体**：记录 `ts_us`（统一硬件微秒定时器，严禁使用 1ms 粒度的 `xTaskGetTickCount()`）、5 元组、`pkt_len`、`proto`、`dir_iface`（标识 `WAN_LTE / LAN_USB / LAN_WIFI`）与 `tcp_flags`。40 Kpps 峰值下仅产生 1.28 MB/s，8 MB 预留 DDR 即可无损录制 >6 秒（~26 万包）。
- **无锁极简 Hook**：在 `taskENTER_CRITICAL_FROM_ISR` 临界区内仅执行 `idx = g_trace_wr++`（2~3 条指令），退出临界区后再写入 DDR，缓冲区满直接丢弃绝不反压数据面；录制结束后通过 JTAG / TRACE32 或 USB 离线导出 `.bin` 喂给 QEMU。

---

## 8. ASIC / SW 联合评审待拍板项（Open Items Checklist）

1. **AXI4 Master 位宽与 Refill 拍数**：自定义 DataCache 下游 AXI4 Master 采用 **64-bit（8 拍完成 64B Refill）** 还是 **128-bit（4 拍完成）**？需与 SoC 主 Bus Matrix 位宽对齐。
2. **N22 (Hart 2) D-Bus 接口形态**：N22 数据总线直连 **AHB-Lite** 进入定制 Cache 还是经桥接转 **AXI4**？
3. **Data RAM 访问模式**：采用 **串行读（命中延迟 3 拍，省 75% Data RAM 动态功耗）** 还是 **并行读（命中延迟 2 拍）**？
4. **SRAM Compiler 物理宏选型**：评估目标工艺下 16KB Data RAM（单 16KB 宏 vs 4×4KB Bank）与 1KB Tag RAM（128-bit 宽）的面积、长宽比与功耗。
5. **Hart 0 (N45) 主表内存属性**：确认 N45 PMP/MMU 可将 256~384KB NAT 主表划为独立 **Non-Cacheable / Write-Through** 区间，以简化双核一致性驱动。
6. **TCP / UDP 主表地址布局**：确认固件中 TCP 与 UDP NAT 表在 DDR 中是否连续排布（单组 `[NAT_BASE, +512KB)` 译码区间），以及是否需要按协议区分两套 `AGING_THRESH_TCP` / `AGING_THRESH_UDP`。
