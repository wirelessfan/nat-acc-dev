# U380_VP 架构设计规范（Rev 0.5）

| 文档属性 | 内容 |
| --- | --- |
| **文档版本** | Rev 0.5（持续迭代版） |
| **更新日期** | 2026-12-15 |
| **目标芯片** | U380 5G NR RedCap MiFi SoC |
| **核心处理器** | Core0（N45 控制面 @ 614 MHz）+ Core2（Andes N22 RV32EMAC 数据面 @ 200 MHz） |
| **N22 本地存储（目标方案 / 当前 VP 基线）** | **目标芯片方案（拟议/待验收）**：16 KB ROM + 32 KB ILM + 32 KB DLM（48 KB 指令 / 32 KB 数据，64 KB TCM SRAM）；<br>**当前 VP 实测基线**：64 KiB ILM + 64 KiB DLM（`u380_mem_map.hpp`，主固件 `DATA=0x1000A000..0x10010000`） |
| **建模框架** | SystemC / TLM-2.0 + RISC-V VP++（周期级 ISS，关闭 DMI） |
| **工具链支持** | Windows（Andes GCC 14.2.0）与 Linux（GCC）双端一致 |

> **文档定位与范围说明**：本文档汇总 U380_VP 的架构设计、N22 访存时序模型、DMA1 / DMA2 硬件接口需求与存储规划。文中明确区分**当前 VP 已实测基线**（64 KiB ILM / 64 KiB DLM；SDIO 产品固件与 Suite 21/22 独立组件固件分别验收）与**量产芯片目标方案**（拟议 16 KB ROM + 32 KB ILM + 32 KB DLM 及统一集成形态，待 ROM 分段链接与统一集成后最终冻结）。

---

## 1. 架构定位与核心特性

U380_VP 面向 5G NR RedCap MiFi 场景，在**零硬件 DataCache** 与极致片上 SRAM 预算约束下，以单核 Andes N22（200 MHz）统一承接蜂窝空口、USB RNDIS 与 SDIO Wi-Fi 全路径数据转发。

- **极致成本的片上存储架构**：Core2（N22）不配置硬件 DataCache，以 10 KB 片上软件大象流缓存替代传统硬件 Cache 层次；量产目标规划收敛至 **16 KB ROM + 32 KB ILM + 32 KB DLM**（48 KB 指令 / 32 KB 数据，待 ROM 分段与统一链接验收），当前 VP 回归基线采用 64 KiB ILM + 64 KiB DLM。
- **异步 CMD/RSP 非阻塞流水线**：DMA1 抽象为通用异步命令/响应引擎（支持 `COPY` 与 `CSUM16` 乱序完成），配合固定包上下文池，使流表 Miss 自动挂起、独立命中流零阻塞越过。
- **原生 4 通道 DW AXI DMAC 与两阶段驱动**：DMA2 对齐量产 Synopsys 4 通道 `dw_axi_dmac` 寄存器与 64 B 硬件 LLI，采用 `Prepare / Kick / Reap` 解耦驱动，精确支持非对齐偏移、奇数长度搬移与单通道故障隔离。
- **多出口协同与跨链路 HOL 隔离**：统一封装 USB RNDIS、SDIO Wi-Fi ADMA 与蜂窝 DTD；当慢速 SDIO 因信用耗尽阻塞时，按帧非阻塞暂存机制使混批独立 USB 流量 P99 控制在 `54.8–66.3 µs`（Suite 21 独立流水线 `23.3–26.8 µs`，`< 100 µs` 门禁）；176 帧 DL RX 环持续绕回压测下全字节一致、USB P99 为 `1.34–1.73 ms`。

### 1.1 系统核心规格总览

| 规格维度 | 定型指标 | 架构说明 |
| --- | --- | --- |
| **峰值转发吞吐** | **330 Mbps 双向并发** | 下行 220 Mbps + 上行 110 Mbps；297 B 小包压测实测达 274.32 Mbps（超出 250 Mbps 门禁）。 |
| **并发会话与终端** | **8,192 动态流 + 16 终端** | 片外 256 KB 只读热表（8,192×32 B）+ 16 条静态端口转发/DMZ 规则；USB / Wi-Fi / Eth 共享终端池。 |
| **N22 本地存储** | **目标：16 KB ROM + 32 KB ILM + 32 KB DLM**<br>（当前 VP：64 KiB ILM + 64 KiB DLM） | 目标方案为拟议配置（待 ROM 分段、Patch 表与新 DLM 链接验收）；当前 SDIO 固件 ELF 体积在 64 KiB ILM 门禁下实测 `22.7 KB`（`-Os`）~ `40.1 KB`（`-O2`）。 |
| **共享片上存储** | **64 KB Shared SRAM** | 承载 FLT（16 KB）、上行 2-Choice 索引（32 KB）、终端/静态规则表、失效版本号与跨核控制邮箱。 |
| **硬件卸载引擎** | **轻量 DMA1 + 4 通道 DW DMA2** | DMA1（约 3–4K 门、0 KB SRAM）负责异步表项拉取与校验卸载；DMA2 负责多出口载荷零拷贝聚合。 |
| **双模仿真能力** | **行为级 TLM + 周期级 ISS** | 支持万包级总线争用仿真与 Perfetto 五泳道追踪，同时直接加载真实 RV32EMAC 裸机 ELF 逐字节验收。 |

---

## 2. SoC 硬件拓扑、总线 QoS 与 N22 访存周期模型

系统采用**控制面 / 数据面职责分离**架构：Core0（N45，614 MHz）作为唯一写者负责首包建流、流表老化、驱逐与策略控制；Core2（N22，200 MHz）专注无锁快路径转发。全芯片经统一 AXI Crossbar 互联，通过静态 QoS 仲裁保障实时空口与短小流表拉取不被大块载荷搬移抢占。

```mermaid
flowchart TB
    subgraph CPU["处理器子系统"]
        N45["Core0 · N45 (614 MHz)<br/>Single-Writer 控制面 / 建流与失效广播"]
        subgraph N22["Core2 · Andes N22 RV32EMAC (200 MHz, 0 KB D-Cache)"]
            IROM["16 KB ROM + 32 KB ILM<br/>48 KB 指令空间 (0-wait)"]
            DLM["32 KB DLM<br/>32 KB 数据空间 (1-cyc)"]
        end
    end

    XBAR["AXI Crossbar 互联矩阵<br/>静态 QoS 仲裁：PHY(15) > DMA1(12) > N22(8) > DMA2(4)"]

    N45 <--> XBAR
    N22 <--> XBAR

    subgraph TARGETS["存储与外设子系统"]
        SRAM["Shared SRAM (64 KB)<br/>0x2000_0000<br/>FLT / 2-Choice / Client / Mailbox"]
        HRAM["HyperRAM x16 (8 MB)<br/>0x4000_0000 (1387 MB/s)<br/>256 KB 热表 / uni-netbuf / SDIO等待池"]
        DMAS["双异步 DMA 引擎<br/>DMA1 CMD/RSP (0x5000_0000)<br/>DMA2 4-Ch DW AXI DMAC (0x5001_0000)"]
        PERIPH["多出口外设控制器<br/>USB RNDIS / SDIO Wi-Fi / Cellular DTD"]
    end

    XBAR <--> SRAM
    XBAR <--> HRAM
    XBAR <--> DMAS
    XBAR <--> PERIPH
```

### 2.1 AXI 静态 QoS 优先级策略

| 主设备（Master） | AXI QoS | 设计目标 |
| --- | :---: | --- |
| **空口 / 外设 PHY（Cellular DTD / USB / SDIO）** | **15** | 最高优先级，确保空口实时帧与外设 FIFO 零溢出。 |
| **DMA1（通用 CMD/RSP 卸载引擎）** | **12** | 高于 N22 与 DMA2，压平 32 B NAT 热表拉取的 HyperRAM 长尾时延（$L_{P99}$）。 |
| **Core2 N22（外部 AXI 端口）** | **8** | 保障 N22 访问 Shared SRAM（索引表/FLT）与外设 MMIO 响应及时。 |
| **DMA2（4 通道 DW AXI DMAC）** | **4** | 后台大块载荷聚合搬移，充分利用剩余总线带宽而不阻塞关键路径。 |

### 2.2 N22 访存路径与精确周期模型（@ 200 MHz，1 cycle = 5.0 ns）

由于 N22 不配备硬件 DataCache，所有数据访问均不经过缓存行合并或硬件预取，每一条 `lw/lh/lb/sw/sh/sb` 指令的访存延迟都直接计入核执行周期。理解各存储层级的精确周期差异，是数据面数据结构摆放与软件优化的根本依据：

| 访问路径 | 通路特征 | VP 建模参数 | 单次 32-bit 访问时延（@ 200 MHz） | 典型 32 B 连续读取代价 | 架构约束与设计准则 |
| --- | --- | --- | :---: | :---: | --- |
| **N22 → IROM / ILM** | 紧耦合本地指令口（绕过 AXI） | 0-wait，1600 MB/s | **0 额外等待**（1 发射周期） | — | 固件代码、常量查找表（如 CRC-8 256 B LUT）常驻此区，零取指停顿。 |
| **N22 → Local DLM** | 紧耦合本地数据口（绕过 AXI） | 1 cyc (5 ns)，1600 MB/s | **1 cycle**（5.0 ns） | **8 cycles**（8×`lw`） | 最高频访问区：软件大象流缓存、包上下文、CMD/RSP 环、DW LLI 池、栈与包头 Scratch。 |
| **DMA1/2 → DLM Slave** | 经 AXI Crossbar 访问 DLM 从口 | Xbar 5 ns + DLM 5 ns + 传输 | **~2.5 cycles**（4 B） | **~6 cycles**（30 ns，单次 32 B 突发） | DMA 仅允许访问固定静态区，严禁访问软件栈；需经总线地址映射转换。 |
| **N22 → Shared SRAM** | 经 AXI Crossbar 访问片上共享 SRAM | Xbar 5 ns + SRAM 20 ns + 1200 MB/s | **~6 cycles**（28.3 ns） | **~46 cycles**（8 次无合并单拍 `lw`） | **核心敏感区**：单拍访问代价约为 DLM 的 6 倍；仅放低频或跨核共享结构（UL 索引、FLT、`set_inv_gen[]`、Client 表）。 |
| **N22 → 外设 MMIO** | 经 AXI Crossbar 访问寄存器口 | Xbar 5 ns + Reg 5 ns（VP 基线） | **2 cycles**（VP 10 ns）<br>*实板 APB 桥通常 4–8 cyc* | — | 严禁高频轮询 MMIO；CMD 提交采用批量门铃，DMA2 采用 `Prepare / Kick` 剥离 MMIO 写。 |
| **N22 → HyperRAM x16** | 经 AXI Crossbar + 串行化 x16 仲裁器 | Xbar 5 ns + 32 B R/W 150/164 ns，流带宽 1387 MB/s | **~28–31 cycles**（空载 137–155 ns；争用下显著拉长） | **~31 cycles**（单次 32 B）<br>CPU 8×`lw` 高达 **~220+ cycles** | **快路径严禁 N22 直访 HyperRAM**：表项拉取必须走 DMA1 异步 `COPY`，载荷搬移必须走 DMA2 突发传输。 |

#### N22 → Shared SRAM 访存特征与 ASIC 硬件需求

1. **单拍无突发放大效应**：RV32EMAC 核无硬件 D-Cache 与写合并缓冲，N22 对 Shared SRAM 的每次 `lw/lh/sw` 均为独立单拍 AXI 事务。若一次报文转发读取 16 B Client 表项（4×`lw`）、1 个 4 B UL 索引桶、1 个 2 B FLT 时间戳与 1 个 4 B `set_inv_gen[]`，累计 7 次外部访问在 6 cycles/次下即消耗 **~42 cycles**；若未将热表缓存至 1-cycle DLM，每包多出 8–10 次 Shared SRAM 访问将直接吃掉 200 MHz 核 15%–20% 的可用算力。
2. **ASIC 互联与 SRAM 时延需求**：
   - **目标时延**：要求 N22 AXI 主口到 Shared SRAM 的空载单拍读/写往返时延 **≤ 6 cycles @ 200 MHz（≤ 30 ns）**，理想设计争取 **3–4 cycles（15–20 ns）**。
   - **独立 Bank / 无阻塞仲裁**：Shared SRAM 需保证 Core0（N45）慢路径写控制表/邮箱时，不会长时间阻塞 Core2（N22）读 UL 索引与 `set_inv_gen[]`（建议按地址或轮询仲裁，单次写阻塞 ≤ 2 cycles）。
   - **写缓冲（Posted Write）收益**：N22 更新 FLT（2 B 写）与统计计数时，若 AXI 桥支持 Posted Write，可将 N22 侧写停顿压缩至 1–2 cycles（需配合 `fence w, o` 保证跨核可见性）。
   - **DLM Slave 端口并发**：DMA1 回写 32 B Entry / RSP 或 DMA2 读取 64 B LLI 访问 N22 DLM Slave 口时，需提供低冲突仲裁（或双 Bank 交织），避免 DMA 突发长时间阻塞 N22 本地 1-cycle 访存。

---

## 3. 三层存储架构与片上预算

### 3.1 N22 指令空间规划（拟议）：16 KB ROM + 32 KB ILM（总计 48 KB）

> **基线状态说明**：当前 VP 实测配置仍为 `u380_mem_map.hpp` 定义的 **64 KiB ILM + 64 KiB DLM**（主固件 `DATA=0x1000A000..0x10010000`），且尚未建立 ROM/ILM 独立链接分段与 Patch 跳转表验收；下表为面向流片的**拟议切分方案**，待统一集成（产品 SDIO 固件合入异步 CMD/RSP 与原生 DW DMA2）及实际链接脚本验证后最终冻结。

在当前 RV32EMAC 工具链下，SDIO 主数据面固件的指令与只读常量实测体积约 **`37.4–40.1 KB`（`-O2`）** / **`22.7–22.8 KB`（`-Os`）**（Gate G7 门禁为 64 KiB ILM）。基于该体量，拟议将量产芯片指令空间收敛为 **48 KB（16 KB 掩膜 ROM + 32 KB 可写 ILM）**，在容纳 `-O2` 固件的同时将指令侧片上 SRAM 面积压缩一半：

| 指令分区 | 容量 | 访问属性 | 固化 / 加载内容 | 演进与容错机制 |
| --- | :---: | :---: | --- | --- |
| **IROM（ROM Code）** | **16 KB** | 0-wait 只读 | 启动引导与异常向量表、三级 RTC 调度器内核、15-bit 可逆端口置换与 FNV-1a 哈希、RFC 1624 增量校验与 CSUM16 参考实现、D40L 256 B CRC-8 LUT、DMA1 CMD/RSP 与 DMA2 DW AXI DMAC 底层驱动、基础 IPv4/L4 改写原语 | 预留轻量 **ROM Patch 跳转表**（~256–512 B，经 DLM 函数指针表重定向），支持流片后对任意固化函数实施热替换。 |
| **ILM（片上 SRAM）** | **32 KB** | 0-wait 读写 | USB RNDIS / SDIO Wi-Fi（DW & D40L）/ 蜂窝 DTD 协议封装与信用状态机、10 KB 软件大象流缓存准入与抖动旁路策略、控制面失效与 PUNT 背压策略、运行遥测及 ROM Patch 处理函数 | 启动时由 Core0 / Flash 加载；在 `-O2` 下实际占用约 `21.2 KB`，剩余 **~10.8 KB** 用于后续协议扩展与补丁。 |

### 3.2 N22 数据空间规划（拟议）：32 KB DLM（总计 32 KB，1-cycle）

当前 VP 实测使用 **64 KiB DLM**（含仿真控制邮箱与旧 DMA2 工作区，实测栈余量 `11,264 B`）。量产目标方案（拟议/待验收）规划将仿真控制/调试邮箱迁移至 Shared SRAM，并将老旧 16 B SG 工作区完全替换为原生 64 B DW LLI 池，从而将 N22 本地数据空间收敛至 **32 KB DLM（`0x1000_0000..0x1000_7FFF`）**、全量片上 TCM SRAM 收敛至 **64 KB**：

| 存储层级 | 地址区间（量产规划） | 容量 | 功能分配与硬件约束 |
| --- | --- | :---: | --- |
| **N22 DLM** | `0x1000_0000..01FF` | **512 B** | 固定 Entry 结果槽（`2 × 8 × 32 B`），供 DMA1 异步回写流表热项。 |
| **N22 DLM** | `0x1000_0200..28FF` | **9,984 B**（9.75 KB） | SoA 软件大象流缓存（`64 × 4-Way = 256` 并发活跃流，≤ 10 KB 硬预算）。 |
| **N22 DLM** | `0x1000_2900..37FF` | **2.0–3.8 KB** | UL/DL 包头改写 Scratch 缓冲 + 64 B Zero-Pad 源区（用于 SDIO 4 B 零填充与 512 B 块对齐）。 |
| **N22 DLM** | `0x1000_3800..3FFF` | **2,048 B**（2 KB） | DMA1 硬件队列：CMD 环（`32 × 32 B = 1 KB`，32 B 对齐）+ RSP 环（`32 × 32 B = 1 KB`，32 B 对齐）。 |
| **N22 DLM** | `0x1000_4000..47FF` | **2,048 B**（2 KB） | DMA2 DW AXI DMAC 硬件链表池（`32 × 64 B = 2 KB`，64 B 强制对齐）。 |
| **N22 DLM** | `0x1000_4800..4FFF` | **2,048 B**（2 KB） | 固定包上下文池（`16 × 128 B = 2 KB`，64 B 对齐），承载非阻塞流水状态。 |
| **N22 DLM** | `0x1000_5000..6FFF` | **~2.5 KB 已用**<br>（+ 5.4–7.2 KB 余量） | 固件 `.data / .bss`、ROM Patch 跳转指针表及扩展预留区（控制邮箱位于 Shared SRAM）。 |
| **N22 DLM** | `0x1000_7000..7FFF` | **4,096 B**（4 KB） | 向低地址生长的单共享栈（满载实测峰值 `1.35–1.41 KB`，静态最坏上界 `1.85 KB`，> 2× 安全裕度）。 |
| **Shared SRAM** | `0x2000_0000..FFFF` | **64 KB** | FLT（16 KB）+ UL 2-Choice 索引（32 KB）+ 终端表（256 B）+ 静态规则（128 B）+ `set_inv_gen[]` + 统计与跨核控制邮箱。 |
| **HyperRAM x16** | `0x4000_0000..7FFFFF` | **8 MB** | 256 KB 只读热表（`8,192 × 32 B`）+ `uni-netbuf` 包载荷池 + SDIO 非阻塞等待池（`64 × 2 KB = 128 KB`）。 |

> **DLM 占用汇总**：32 KB DLM 实占 **`24.8–26.6 KB`（77.5%–83.1%）**，保留 **`5.4–7.2 KB`** 充裕余量。所有地址偏移与对齐要求在 C11 与 C++17 编译期通过 `static_assert` 强校验锁死。

### 3.3 总线地址转换与 RISC-V 硬件内存序

- **DMA 总线视图统一封装**：固件统一通过 `u380_dlm_to_dma_addr()` 将 N22 CPU 视角本地地址映射为 AXI 总线视角（适配 SoC 集成时的 DLM Slave 基址重映射），严禁将局部栈变量地址传入任何 DMA 描述符。
- **显式硬件屏障**：在三个关键同步点执行真实 RISC-V `fence` 指令——发布 CMD/LLI 前执行 `fence w, o`、收割 RSP/DMA 完成前执行 `fence i, r`、空闲挂起中断并重查全队列前执行 `fence iorw, iorw`，保证弱序总线下的严格可见性。

---

## 4. 零硬件 DataCache NAT 转发引擎与 10 KB 软件缓存

在无硬件 DataCache 的约束下，数据面通过**下行零哈希数学反解、上行片上 2-Choice 索引、本地 10 KB 软件大象流缓存**三级协同，将 90% 以上的稳态查表与改写收敛在 1-cycle DLM 内完成：

1. **15-bit 可逆端口置换（0 字节下行哈希表）**：Core0 分配外网端口（`32768..65535`）时，将 13-bit 热表索引 `entry_idx`（`0..8191`）与 2-bit 代际号 `port_gen` 经仿射双射编码为 `perm13(idx) = ((idx × 2653) & 0x1FFF) ^ 0x15A3`。下行报文到达后，N22 利用模逆元 `6645`（满足 `2653 × 6645 ≡ 1 mod 8192`）仅需 5 条算术指令即可 $O(1)$ 反解热表索引，零哈希表内存、零碰撞。
2. **上行 2-Choice 哈希索引与有界溢出链**：Shared SRAM 划分 32 KB 构建 `4,096 × 2-Way × 4 B` 索引表（8,192 槽，$\alpha = 1.0$）。建流时取两个独立 FNV 候选桶较空者落槽；两桶全满时经片外热表 `next_idx` 挂单链并置溢出标志，链长硬性封顶 4 跳，确保最坏查表时延严格有界。
3. **10 KB SoA 软件大象流缓存与抖动感知旁路**：
   - 采用结构体数组分离（SoA）布局，支持 `8 / 16 / 32 / 64 × 4-Way` 参数化配置；`64 × 4` 配置占用 `9,984 B（≤ 10 KB）`，直接覆盖 **256 条并发活跃流**。
   - 采用包长/频次双重准入与 `Dead-Slot-First + 1-bit Clock` 两级淘汰；在滑动窗口内检测到短流洪峰导致连续 Miss 抖动时，自动触发 **Thrash-Aware Bypass** 旁路写回，消除无效驱逐开销，同时高命中稳态零额外分支损耗。
4. **无锁读写一致性**：Core0 对片外 256 KB 热表的任何修改均以 Release 语义递增 Shared SRAM 中的 `set_inv_gen[set]` 并投递控制失效环；N22 在查表入口与异步流表回填前执行代际复核，彻底杜绝过期表项被并发延迟响应重新激活。

---

## 5. 轻量级三级抢占式 RTC 调度器与无锁一致性

面向 32 KB DLM 与 200 MHz 单核约束，固件摒弃重型多线程 RTOS，采用确定性极高的**三级抢占式 Run-to-Completion（RTC）调度器**：

- **严格 LIFO 单共享栈**：高优先级任务抢占低优先级任务后按后进先出顺序返回，全系统仅需单一向下生长栈。满载压力下实测峰值栈深仅 `1.35–1.41 KB`（静态最坏嵌套上界 `1.85 KB`），在 4 KB 栈预算下仍保有 > 2× 安全余量。
- **一级非嵌套 ISR**：外设/DMA 中断与 1 ms 定时中断在硬件层严格非嵌套（最大嵌套深度为 1）。ISR 仅执行清源、记录事件与投递就绪位图，实测单次耗时 `79–151 cycles`（< 0.8 µs）。
- **有界切片与短临界区**：调度锁仅覆盖极短的位图与环指针更新，绝不跨越硬件等待或载荷搬移；任务遇等待条件（流表 Miss、DMA2 传输、SDIO 缺信用）立即保存固定上下文并返回调度器。

| 软件优先级 | 核心任务 | 主要职责 | 状态所有权与边界 |
| :---: | --- | --- | --- |
| **HIGH** | `HIGH_REAP` / `HIGH_RSP` | 回收 TX 聚合槽、处理控制失效环、批量收割 DMA1 RSP 与 DMA2 完成并唤醒挂起上下文 | 校验 cookie / epoch 并投递就绪事件；不直接改写软件缓存。 |
| **HIGH** | `HIGH_DL` / `HIGH_DATA` | 排空 SDIO 等待队列、驱动双向包状态机、软件缓存查询/回填、发布 CMD 与提交出口 | SW Cache 唯一逻辑写入者；控制失效严格优先于新查询与回填。 |
| **MED** | `MED_UL` / `MED_CTRL` | 有界上行小批（每切片 ≤ 8 帧）、慢路径 PUNT 管理与控制面维护 | 不持有快路径源槽阻塞等待 Core0；DTD 满时立即让出。 |
| **LOW** | `LOW_DIAG` | 增量栈水位巡检、运行遥测汇总与低优诊断 | 有界分步执行，随时可被 HIGH / MED 抢占。 |

---

## 6. DMA1 通用异步 CMD/RSP 引擎特征与硬件需求

DMA1 是面向小粒度异步卸载的轻量级专用引擎（目标面积 **~3–4K 逻辑门、0 KB 内部 SRAM**），通过标准化的 32 B 命令/响应环形队列解耦 N22 核与片外长延迟访存或校验计算。

### 6.1 核心硬件特征

```mermaid
sequenceDiagram
    participant N22 as N22 主核 (固定包上下文)
    participant DMA1 as DMA1 通用引擎 (COPY / CSUM16)
    participant RAM as HyperRAM (256 KB 热表)

    N22->>DMA1: 包 A Miss: 写 CMD(A) + fence w,o + DOORBELL (23 cyc)
    Note over N22: 包 A 挂起，调度器立即切换处理后续包
    DMA1->>RAM: 异步读 32 B NAT 热表 (AXI QoS=12)
    Note over N22: 包 B (Cache Hit) 零阻塞完成转发 (308.4 us)
    Note over N22: 包 C (Cache Hit) 零阻塞完成转发 (319.5 us)
    RAM-->>DMA1: 返回 32 B 热表项
    DMA1->>N22: 写 DLM 固定结果槽 → 单写者串行写 32 B RSP → 推进 RSP_PROD
    N22->>DMA1: 主动收割 RSP(A) (6 cyc) → 校验 epoch/gen → 续跑包 A (339.4 us)
```

1. **MMIO 寄存器空间（128 B，逻辑基址 `0x5000_0000`）**：
   - 标识与能力：`ID (0x43515331)`、`ABI_VERSION (1)`、`CAP`（上报 `COPY`、`CSUM16`、`IRQ_COALESCE`、`OOO_RSP`、32-bit 地址宽度与最大单次长度 `64 KiB`）、`MAX_INFLIGHT`（默认 4，可配 1–16）。
   - 控制与生命周期：`CTRL`（`ENABLE / QUIESCE / RESET`）、`STATUS`（`RUNNING / QUIESCED / FAULT`）、`QUEUE_EPOCH`（停用且静止时可配，用于识别迟到完成）。
   - 环形队列与门铃：`CMD_BASE / CMD_LOG2_DEPTH (3..5)`、`CMD_PROD (SW) / CMD_CONS (HW)`、`RSP_BASE / RSP_LOG2_DEPTH (3..5)`、`RSP_PROD (HW) / RSP_CONS (SW)`、`DOORBELL (W1P)`。
   - 中断与故障定位：`IRQ_ENABLE / IRQ_STATUS / IRQ_ACK (W1C)`、`IRQ_ARM`（空闲唤醒使能）、`IRQ_THRESHOLD / IRQ_TIMEOUT_CYC`（可选完成合并）、`FAULT_STATUS / FAULT_COOKIE`（锁存队列级故障及关联请求）。
2. **32 B 命令（CMD）与 32 B 响应（RSP）描述符（小端、32 B 对齐）**：
   - **CMD 描述符**：`cookie (u32)`、`opcode (u16)`、`priority (u8: 0高/1中/2低)`、`flags (u8: v1 必为 0)`、`src_addr (u32)`、`dst_addr (u32)`、`length (u32)`、`param0 (u32)`、`param1 (u32)`、`queue_epoch (u32)`。
   - **RSP 描述符**：`cookie (u32)`、`queue_epoch (u32)`、`status (u32)`、`completed_bytes (u32)`、`result0 (u32)`、`result1 (u32)`、`engine_cycles (u32)`、`detail (u32)`。
3. **功能后端与乱序并发**：
   - `0x0001 COPY`：精确搬移 `length` 字节（主用于 32 B NAT 热表预取，支持至 64 KiB）；零长度、地址溢出或源/目标区间重叠直接返回 `BAD_DESC`。
   - `0x0010 CSUM16`：网络序 16-bit 反码和，支持全宽 32-bit `param0` 初始 `seed` 预折叠端回进位，奇数尾字节作为高字节补零，最终折叠取反结果写入 `result0[15:0]`。
   - 独立 `COPY` 与 `CSUM16` 后端可并发执行并**乱序完成**；同后端按 `priority` 仲裁（同优先级 FIFO），已启动操作不可抢占且低优先级有界推进。

### 6.2 DMA1 关键硬件需求清单（面向 RTL / ASIC 交付）

| 需求项 | 强制规格与行为要求 |
| --- | --- |
| **响应信用不变量** | 硬件接收 CMD 前必须同时预留内部执行槽与 RSP 槽位信用，严格维持 `(rsp_prod - rsp_cons) + inflight <= rsp_depth`，满环时暂停推进 `CMD_CONS`，**严禁覆盖未收割 RSP**。 |
| **单写者串行 RSP 提交** | 多后端并发完成时，硬件内部必须经**单一写回通道串行提交** 32 B RSP：严格确保结果数据 AXI 写响应返回 → 写入 32 B RSP 项并收到写响应 → 最后递增 `RSP_PROD`，杜绝并发写覆盖与空槽竞态。 |
| **AXI 主口与地址能力** | 32-bit AXI4 Master，支持最高 `QoS = 12`，能同时访问 HyperRAM、Shared SRAM 与 N22 DLM Slave 口；支持单次 32 B 突发读写，无内部大 SRAM 依赖。 |
| **忙/闲自适应中断语义** | 忙时 `IRQ_ARM = 0` 屏蔽完成中断，软件主动批量收割；空闲时执行 `IRQ_ARM = 1 → fence iorw, iorw → 重查队列 → WFI`，若置位 `IRQ_ARM` 时 `RSP` 已非空必须**立即置起中断**，确保无周期 Tick（`tick = 0`）零丢唤醒。`IRQ_ACK` 不得清除未收割的 `RSP_NONEMPTY` 电平状态。 |
| **故障锁存与安全静止** | 单条命令数据读写错误经 RSP 的 `AXI_READ_ERR / AXI_WRITE_ERR` 按 `cookie` 隔离上报；CMD 取指或 RSP 写回自身发生总线错误时锁存 `FAULT_STATUS / FAULT_COOKIE`、停止接收并上报故障中断。`QUIESCE` 必须等待全部在途 AXI 事务物理静止后置位 `QUIESCED`，方可允许软件 `RESET` 与递增 `queue_epoch`。 |
| **软件操作性能约束** | 单次 CMD 发布 **≤ 100 cycles**（VP 实测 **23 cyc `-O2` / 22 cyc `-Os`**），单次 RSP 收割 **≤ 100 cycles**（VP 实测 **6 cyc**），支持单批连续收割最多 16 项。 |

---

## 7. DMA2 原生 4 通道 DW AXI DMAC 特征与硬件需求

DMA2 负责多出口大块包载荷的零拷贝聚合与散聚搬移，直接对齐量产硅片使用的 **Synopsys DesignWare AXI DMAC（`dw_axi_dmac v1.02a`）** 硬件规范，确保虚拟平台驱动与实板驱动代码零重写迁移。

### 7.1 核心硬件特征

1. **标准实例与寄存器布局（逻辑基址 `0x5001_0000`）**：
   - 公共寄存器区（`0x000..0x0FF`）：`ID (0x44574158)`、`COMPVER (0x3130322A)`、`DMAC_CFG`（`DMAC_EN / INT_EN`）、`DMAC_CHEN_L`、`DMAC_CHSUSP_L`、`DMAC_CHABORT_L`、`DMAC_INTSTATUS`、`DMAC_RESET`。
   - 4 个独立通道（基址 `0x100 + ch × 0x100`，`ch = 0..3`）：每通道独立配置 `SAR / DAR`（64-bit）、`BLOCK_TS`（22-bit，编码为源传输拍数 − 1）、`CTL_L / CTL_H`、`CFG_L / CFG_H`、`LLP_L / LLP_H`、`AXI_QOS` 及独立中断控制寄存器（`INTSTATUS_ENA / INTSTATUS / INTSIGNAL_ENA / INTCLEAR`）。
2. **原生 64 B 对齐硬件 LLI 链式散聚**：
   - 片上 DLM 预留 `32 × 64 B = 2 KB` 硬件链表池（强制 64 B 对齐），每节点精确匹配 DW 硬件格式：`SAR (8 B)`、`DAR (8 B)`、`BLOCK_TS (4 B) + RSVD (4 B)`、`LLP (8 B)`、`CTL_L / CTL_H (8 B)`、`SSTAT / DSTAT (8 B)`、`LLP_STATUS (8 B)`、`RSVD (8 B)`。
   - 支持单块直传与多块 LLI 链式散聚（`MBLK = LLI`），通过 `CTL_H` 的 `LLI_VALID`、`LLI_LAST`、`IOC_BLKTFR` 控制链表边界与块完成中断，单次 Kick 即可自动完成整批多帧（包头 + L3 载荷 + 4 B Zero-Pad + 512 B 块尾对齐）的连续硬件搬移。
3. **Prepare / Kick / Reap 解耦两阶段驱动**：

| 驱动阶段 | 职责边界与核心动作 | `-O2` 实测开销 | `-Os` 实测开销 |
| --- | --- | :---: | :---: |
| **1. Prepare** | 从 DLM 静态池分配 64 B LLI 节点、自动拆分非对齐首尾段与主体突发段、填充地址与 `CTL` 控制字并登记软件账本（`cookie → 通道 / LLI / 代际`）；**全程零 MMIO 访问**。 | **106 cyc** | 151 cyc |
| **2. Kick** | 执行 `fence w, o` 确保所有 LLI 写入对总线可见，仅写目标通道 `LLP` 与公共 `DMAC_CHEN_L` 写使能位启动硬件，支持 4 通道并发提交。 | **94 cyc** | 93 cyc |
| **3. Reap** | 读取并清零通道中断状态，校验无 `AXI_ERR` 且通道静止后，安全释放 LLI 节点、更新出口进度并归还源载荷引用。 | **74 cyc** | 66 cyc |

### 7.2 DMA2 关键硬件需求清单（面向 RTL / ASIC 交付）

| 需求项 | 强制规格与行为要求 |
| --- | --- |
| **通道并发与写使能掩码** | 至少 **4 个独立通道**，可并发服务 USB RNDIS、SDIO Wi-Fi、Cellular DTD 及等待池搬移。`CHEN_L / CHSUSP_L / CHABORT_L` 必须支持 `[15:8]` 写使能掩码（WE bits），实现原子单通道启停而不受并发通道状态竞争影响。 |
| **非对齐与奇数长度零污染** | 支持 `TR_WIDTH` 为 `8 / 16 / 32 / 64-bit` 及 `MSIZE` 突发编码（`1..256`）。面对 SDIO 帧前缀（偏移 `+22 B`）、L3 载荷（偏移 `+58 B`）、4 B 零填充及奇数尾长度，硬件必须严格按 `BLOCK_TS` 与 `TR_WIDTH` 精确写入有效字节，**严禁向上取整覆写相邻 guard bytes**。 |
| **AXI 突发与 Outstanding 能力** | 支持 `ARLEN / AWLEN` 可配突发长度及 `OSR_LMT`（Outstanding Request Limit）配置；在 HyperRAM 2048 B 窗口内支持高效大突发搬移（实测流带宽对齐 1387 MB/s），同时受限于低优先级 `QoS = 4` 不抢占空口与 DMA1。 |
| **RV32 分半 64-bit MMIO 兼容** | 所有 64-bit 寄存器对（`SAR / DAR / LLP / CTL / CFG`）须支持 RV32 两次 32-bit 写操作（先低字后高字，高 32 位清零），硬件不得要求单次 64-bit 原子总线写。 |
| **单通道故障隔离与安全中止** | 独立上报 `SRC/DST_DEC_ERR`、`SRC/DST_SLV_ERR`、`LLI_RD/WR_*_ERR` 与 `CH_ABORTED`。任一通道发生 AXI 错误时仅中止该通道并置位本通道错误中断，**不得影响其他通道运行**。软件发起 `CH_ABORT` 后，硬件必须在物理 AXI 读写完全静止后才置位 `CH_ABORTED` 并清除 `CHEN` 位，保障源/目标缓冲区安全回收。 |
| **外设流控与地址视图** | 兼容 `M2M / M2P / P2M` 流控（`TT_FC`）与硬件/软件握手（`CH_CFG / CH_CFG2` 变体参数在硅片定型时经 SSOT 固化）；支持访问 N22 DLM Slave、Shared SRAM 与 HyperRAM 全地址空间。 |

---

## 8. 多出口聚合封装与跨出口队头阻塞（HOL）隔离

数据面统一承接 **USB RNDIS**、**SDIO Wi-Fi ADMA** 与 **蜂窝 DTD / Pure L3** 三类出口，共享 4 槽 16 KiB TX 聚合池：

1. **USB RNDIS 出口**：支持 16 KiB 多帧连续聚合、44 B 标准 RNDIS 包头封装以及 512 B 整倍数 USB 短包终止（ZLP / 1 B 终止）。
2. **SDIO Wi-Fi ADMA 出口**：兼容 DW 与 D40L 芯片封装，每帧组装 36 B 前缀（4 B 帧长/类型/CRC-8 + 4 B 保留 + 28 B HostDesc）+ L3 载荷 + 4 B 零填充并按 512 B 块对齐；D40L CRC-8 采用固化于 IROM 的 256 B 查找表（0 B DLM 占用），大幅削减单帧封装周期。支持 In-band `0x12` 信用确认（独立帧与上行 Piggyback 混合）、150 µs 超时兜底与丢 `0x12` Watchdog 自动恢复。
3. **按帧非阻塞 SDIO 暂存与跨出口 HOL 隔离**：
   - 在 HyperRAM（`0x401D_0000`）划定 **64 × 2 KiB 有界等待池**。仅当 SDIO 信用耗尽或等待队列非空时，将当前已完成 DNAT 的 SDIO 帧异步暂存至等待池并**立即释放 DL RX 源槽**；同批及后续独立 USB 帧完全不受阻塞，直接完成聚合转发。
   - 信用恢复后，等待队列自动跨批次合并装入单个 16 KiB ADMA 突发；若信用充足仅共享 TX 槽短暂繁忙，则直接复用槽位而避免无谓的双次 HyperRAM 拷贝。
   - **实测隔离效果**：在 SDIO 信用停顿 ~3.14 ms 的混批压力下，同批独立 USB 帧端到端 P99 延迟稳定在 **51.8–63.8 µs**（全优化等级均 < 100 µs）；连续 176 帧大流量回绕场景下 DL 源槽等待压缩至 **161–295 µs**，全量报文逐字节精确交付。

---

## 9. 性能基准、资源占用与端到端验证体系

所有实测指标均基于真实 RV32EMAC 裸机固件在关闭 DMI 的周期级 ISS 上获得，覆盖 Windows（Andes GCC 14.2.0）与 Linux（GCC）双端一致验证。

### 9.1 异步卸载在不同负载下的 CPU 占用收益（`-O2` @ 200 MHz）

| 运行场景 | 同步轮询 / 阻塞等待 | 异步 CMD/RSP + 非阻塞 WAIT | 关键收益 |
| --- | :---: | :---: | --- |
| **高命中稳态（93.3% Hit）** | 72.7% | **72.7%** | 零额外软件开销，保持全速转发 |
| **高 Miss 常规（5.8% Hit）** | 86.9% | **86.5%** | 消除表项读取空等，微幅降载 |
| **长延迟 Miss（20 µs COPY）** | 100.0% | **33.3%** | CPU 阻塞占用直降 **66.7 个百分点**，命中流提前越过 |
| **SDIO 信用等待（400 µs）** | 100.0% | **17.8%** | CPU 释放 **82.2%** 算力，可并行服务 USB/上行与控制面 |

### 9.2 当前 VP 实测指标与目标资源预算汇总

> **测量口径说明**：下表性能指标均来自当前 **64 KiB ILM + 64 KiB DLM** VP 实测环境。其中 Suite 16/18C/19B 运行 SDIO 主产品固件（当前仍使用同步 `dma1_read_entry` 与旧 DMA2 profile），Suite 20/21/22 运行各自独立组件验证固件（CMD/RSP 异步流水与原生 DW AXI DMAC）；统一集成后的整机资源与时延将在合入主固件后复测冻结。

| 评估维度 | 实测指标（200 MHz N22） | 对应固件 / Profile 与关键结论 |
| --- | --- | --- |
| **双向峰值吞吐（T1 / DW）** | **321.7–330.2 Mbps**（T1）<br>**316.15 Mbps**（DW 625/375） | 稳定满足 330 Mbps RedCap 峰值并发需求（`-O2` 余量 23.6%，`-Os` 余量 9.0%）。 |
| **小包受限压测（T4 297 B）** | **274.32 Mbps**（DL P99 `538.9 µs`） | 超出 250 Mbps 门禁 24+ Mbps；T2/T3 下行 P99 仅 `246–251 µs`（50 µs 窗下低至 `136 µs`）。 |
| **实时调度与 ISR 响应** | T1 DL P99 **`635.5 µs`**（`< 800 µs`）<br>ISR 最大 **`79–151 cyc`** | 400 µs 信用等待下 CPU 余量达 `86.5%`（`-O2`）/ `84.4%`（`-Os`），阶段守恒误差 `0.0000`。 |
| **跨出口 HOL 隔离** | 混批 USB P99 **`54.8–66.3 µs`**（Suite 21 独立流水 **`23.3–26.8 µs`**）<br>176 帧绕回 USB P99 **`1.34–1.73 ms`**（源槽等待 `194.0–304.6 µs`） | 混批场景满足 `< 100 µs` 门禁；176 帧持续绕回场景 12/12 逐字节与生命周期一致。 |
| **双 DMA 驱动开销** | DMA1 发布/收割 **`23 / 6 cyc`**<br>DMA2 Prepare/Kick/Reap **`106 / 94 / 74 cyc`** | 远优于 ≤ 100 cyc 发布/收割目标，支持批量提交与多通道并发。 |
| **指令空间占用（实测 vs. 目标 48 KB）** | 当前 SDIO 固件 **`37.4–40.1 KB`（`-O2`）**<br>**`22.7–22.8 KB`（`-Os`）** | 当前 VP 门禁为 64 KiB ILM（Gate G7）；16 KB ROM + 32 KB ILM 目标切分待统一集成与 ROM 链接脚本验收后冻结。 |
| **数据空间占用（实测 64 KiB vs. 目标 32 KB）** | 当前 64 KiB DLM 栈余量 **`11.0 KB`**；运行峰值栈深 **`1.37–1.41 KB`**<br>目标 32 KB DLM 预算占用 **`24.8–26.6 KB`**（拟议） | 目标 32 KB DLM 预算（含 10 KB 缓存、CMD/RSP、DW LLI、PktCtx 与 4 KB 栈）待迁移控制邮箱与统一集成后实测冻结。 |

### 9.3 端到端验证与质量门禁体系

1. **编译期契约锁死**：C11 与 C++17 双端校验 15-bit 端口置换全空间双射（`32,768 / 32,768`）、64 B LLI 对齐、32 B CMD/RSP 结构体偏移及 DLM 预算边界，任何越界在编译期即时阻断。
2. **真实硬件约束仿真**：周期级 ISS 关闭 DMI，保留逐条取指与访存延迟；译码层强制拦截非法 `x16–x31` 寄存器指令，固件全量开启 `-mstrict-align`，确保与 Andes N22 实板 ABI 完全兼容。
3. **全场景故障注入与自动化回归**：22 组全量自动化回归套件覆盖控制面并发失效（24 项顺序矩阵与兄弟流命中保护）、DMA1 并发写与满环信用、DMA2 AXI 读写错误与单通道隔离、SDIO 丢 `0x12` 信用恢复、PUNT 洪峰背压及无 Tick 空闲唤醒竞态。
