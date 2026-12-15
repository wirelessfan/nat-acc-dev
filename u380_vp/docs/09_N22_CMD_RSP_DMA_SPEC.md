# N22 通用 CMD/RSP 调度器与 Synopsys AXI DMA 协作规格

Draft 1，2026-12-15。实施基线为 master@8628651。面向 ASIC、N22 固件及 VP++ 共同实现。本文将 CMD/RSQ 统一记为 CMD/RSP，RSP 表示完成队列。

2026-12-15执行更新：上述为规格发起时基线；V0.9.7已验收并于master@a54ce3e合并。V0.9.8从包含该合并及任务书的最新master启动，具体分步交付和门禁见 [11_V098_IMPLEMENTATION_PLAN.md](11_V098_IMPLEMENTATION_PLAN.md)。本次仅更新执行基线与回归数量，候选接口和性能目标仍待实现验证。

本文给出首版默认值、接口候选布局及验收要求。队列深度和周期预算属于设计取值，实际能力由模型和实板数据校准。ASIC 确定后的寄存器与描述符由同一份 C11/C++17 SSOT 头承载。

## 1. 架构决定

| 模块 | 目标职责 | 首版工作 |
| --- | --- | --- |
| DMA1 通用调度器 | 接收异步命令、分派内部功能、上报完成 | 内部 COPY 搬移功能，增加可配置 checksum 后端 |
| DMA2 | Synopsys DesignWare AXI DMAC 载荷搬移 | 复用 U380 通道寄存器、64 B LLI 和中断语义 |
| N22 | 包状态机、软件缓存、完成分派 | 三档静态优先级、共享向低地址增长栈、一级非嵌套 ISR |
| Core0/N45 | 控制面和慢路径 | 经已有失效环维护表项与租约一致性 |

DMA1 的搬移是通用调度器的内部功能。NAT entry fetch 表达为从热表地址到固定 DLM 结果槽的 32 B COPY。其他搬移与计算由 opcode 选择。

DMA2 的非阻塞软件 API 把请求映射到 DW AXI DMAC 通道与 LLI。统一软件完成事件由适配层生成。现有 VP 的 16 B SG 项、0x34 字节自定义寄存器区和错误 tag 按第 8 节迁移。

```mermaid
flowchart LR
    RX[入口描述符] --> N[N22 包状态机]
    N -->|entry miss 或计算请求| CQ[DMA1 CMD 环]
    CQ --> S[通用命令调度器]
    S --> CP[内部 COPY]
    S --> CS[内部 checksum]
    CP --> RQ[DMA1 RSP 环]
    CS --> RQ
    RQ -->|主动收割或 IRQ 唤醒| N
    N -->|载荷搬移| AD[DMA2 软件适配层]
    AD --> LLI[DW AXI DMAC 通道与 LLI]
    LLI -->|完成或错误| AD
    AD -->|软件完成事件| N
    N --> OUT[DTD / USB / SDIO]
```

DMA1 和 DMA2 可独立进行。二者共享 AXI/HyperRAM 的争用、方向和描述符访存均参与计费。

## 2. N22 执行与包所有权

固定包上下文保存阶段、cookie、流身份、代际、源 owner/slot、结果槽及出口状态。首版默认 8 个上下文，深度可配置并进入压力扫描。

包状态包括 RX_READY、WAIT_ENTRY、WAIT_COMPUTE、WAIT_DMA2、EGRESS_READY、ERROR。进入 WAIT 后处理函数返回调度器，跨调用变量驻留上下文。DMA 目标使用固定 DLM 或可访问 SRAM 结果槽。

| 软件优先级 | 职责 |
| --- | --- |
| 高 | 完成收割、必要缓存失效、信用回收、可运行包阶段 |
| 中 | 普通控制事务、PUNT 管理、定时维护 |
| 低 | 统计、诊断、日志 |

cache 查询、替换与填充由高优先级数据面任务统一写入。ISR 记录原因并唤醒任务。cookie 用于受控请求表查找，下一任务由软件上下文阶段决定。

源报文、scratch、结果槽、LLI 的引用分别跟踪。硬件可能访问的存储持续有效。使用 RSP 前核对 queue_epoch、上下文代际、流表失效版本和客户端租约。过期 entry 丢弃、重新查询或按策略 PUNT。

同流同方向保序，不同流可越过等待报文。同一 entry、同一失效代际的 miss 可合并，关联多个等待包。UL 溢出链保存候选桶、当前索引和进度，每次完成后推进。

## 3. DMA1 CMD/RSP 接口

### 3.1 默认容量

| 参数 | 首版值 |
| --- | --- |
| CMD / RSP 深度 | 各 32，可扫描 8/16/32，均为 2 的幂 |
| CMD / RSP 项大小 | 各 32 B，首地址至少 32 B 对齐 |
| 索引 | 单调 uint32_t，槽位为 index & (depth−1) |
| 初始内部在途容量 | 4，CAP 报告，扫描 1/2/4/8 |
| 队列生产者 | CMD 为 N22，RSP 为调度器 |
| 字节序与地址 | little-endian、32 位 DMA 总线地址 |
| 队列存储 | 引擎可访问的 DLM 或本地 SRAM |

软件通过单一提交器发布 CMD_PROD。多个逻辑任务先进入软件 ready/pending 队列，ISR 发布事件。未来多 CPU 提交采用独立队列或受保护提交接口。

两个硬件环占 2048 B，entry 结果可用 2×8×32=512 B 固定槽。上下文、控制块、checksum 操作数和 DW LLI 单独预算。新 DLM 布局统一提供对齐/区间静态断言及 Gate G7 预算，核对现有 scratch、SG banks 和 DATA/stack。

### 3.2 CMD 候选布局

| 偏移 | 字段 | 语义 |
| --- | --- | --- |
| 0x00 | cookie u32 | 请求标识，关联带复用代际的软件上下文 |
| 0x04 | opcode u16 | 内部功能 |
| 0x06 | priority u8 | 0 最高、1 中、2 低 |
| 0x07 | flags u8 | 首版为 0，未知位报错 |
| 0x08 | src_addr u32 | 源数据或操作数 |
| 0x0C | dst_addr u32 | COPY 目标，checksum 经 RSP 返回时为 0 |
| 0x10 | length u32 | 有效字节数 |
| 0x14 | param0 u32 | 操作参数 |
| 0x18 | param1 u32 | 操作参数 |
| 0x1C | queue_epoch u32 | 队列 reset/reconfigure 代际 |

cookie 在旧请求/完成仍可能存在时保持唯一。上下文代际、流表代际和 queue_epoch 分别校验。描述符携带总线地址，CPU-local 地址由平台转换后发布。

### 3.3 RSP 候选布局

| 偏移 | 字段 | 语义 |
| --- | --- | --- |
| 0x00 | cookie u32 | 原样返回 |
| 0x04 | queue_epoch u32 | 原样返回 |
| 0x08 | status u32 | OK / BAD_OPCODE / BAD_DESC / AXI_READ_ERR / AXI_WRITE_ERR / ABORTED / INTERNAL_ERR |
| 0x0C | completed_bytes u32 | COPY 已完成写入，checksum 已完成读取的字节数 |
| 0x10 | result0 u32 | 操作结果 |
| 0x14 | result1 u32 | 首版为 0 |
| 0x18 | engine_cycles u32 | 引擎执行周期，频率另行报告 |
| 0x1C | detail u32 | 错误阶段等诊断，成功为 0 |

允许不同命令乱序完成，软件按 cookie 路由。RSP 发布表示结果数据已经可见，相关总线响应和错误已确定。部分写目标视为未提交数据，失败后隔离和释放。

### 3.4 首版功能

| opcode | 功能 | 参数与结果 |
| --- | --- | --- |
| 0x0001 | COPY | 精确复制 length 字节，param0/1=0，成功 completed_bytes=length |
| 0x0010 | CSUM16 | param0 为 32 位初始 one's-complement 累加值，param1=0。网络序 16 位字累加，奇数尾作为高字节补零，折叠取反后 result0 低 16 位返回数值 |
| 其他 | 扩展 | 不支持时返回 BAD_OPCODE，CAP 报告实际能力 |

COPY 的零长度、地址溢出、非法区间和重叠源/目标报 BAD_DESC。所有功能检查完整区间。

CSUM16 的 IPv4 checksum 字段由调用者在固定操作数中置零；L4 pseudo-header 可累加为 seed。结果由软件按网络序写入。UDP 原零 checksum 保持、结果零编码为 0xFFFF 及 RFC 1624 增量更新属于上层 NAT 策略。增量更新后端以后可增加独立 opcode。首版比较软件增量更新与 CMD/RSP 的总成本。

### 3.5 分派规则

硬件接收描述符到有限执行槽，按 opcode 进入相应后端待执行集合。空闲后端从该集合选择优先级最高的可执行命令，同优先级按接收顺序。每个后端已经开始的操作执行至完成，低优先级操作有界。硬件 CAP 报告各后端容量和最大单操作长度，软件据此限额提交。

跨命令数据依赖由软件在 RSP 收割后提交下一条。独立 COPY 与 checksum 可重叠。引擎执行槽满时停止接收，软件保留待提交工作并处理其他可运行包。

## 4. DMA1 MMIO 候选布局

VP 新 profile 从 u380_mem_map.hpp 配置 DMA1 逻辑基址，现值为 0x50000000。下表定义相对偏移，实际 ASIC aperture 在平台配置中给出。

| 偏移 | 寄存器 | 语义 |
| --- | --- | --- |
| 0x00 | ID | RO，候选值 0x43515331 |
| 0x04 | ABI_VERSION | RO，首版 1 |
| 0x08 | CAP | 功能、地址宽度等 |
| 0x0C | CTRL | ENABLE、QUIESCE、RESET |
| 0x10 | STATUS | RUNNING、QUIESCED、FAULT |
| 0x14 | QUEUE_EPOCH | 停用且静止时配置 |
| 0x18 / 0x1C | CMD_BASE / CMD_LOG2_DEPTH | 停用时配置 |
| 0x20 / 0x24 | CMD_PROD / CMD_CONS | 软件发布 / 硬件接收进度 |
| 0x28 / 0x2C | RSP_BASE / RSP_LOG2_DEPTH | 停用时配置 |
| 0x30 / 0x34 | RSP_PROD / RSP_CONS | 硬件发布 / 软件收割进度 |
| 0x38 | DOORBELL | W1P，检查 CMD_PROD |
| 0x3C | IRQ_ENABLE | 外设通知使能 |
| 0x40 | IRQ_STATUS | RSP 非空及故障状态 |
| 0x44 | IRQ_ACK | W1C 清可清故障，RSP 非空按指针重新计算 |
| 0x48 | IRQ_ARM | 请求空闲唤醒，已有完成时立即 pending |
| 0x4C / 0x50 | IRQ_THRESHOLD / IRQ_TIMEOUT_CYCLES | 可选完成合并 |
| 0x54 | MAX_INFLIGHT | RO，执行容量 |
| 0x58 / 0x5C | FAULT_STATUS / FAULT_COOKIE | 队列故障与可定位请求 |
| 0x60..0x7F | RESERVED | 读为 0 |

IRQ_ACK 和 RSP_CONS 分开定义，未收割响应保持可观察。新增接口有版本/能力检查和新 profile；旧基线 profile 保留对应回归入口。新固件与模型同时迁移，ABI 不匹配及时拒绝。

## 5. 接收、响应信用与内存顺序

1. 软件确认 CMD 空间，写输入和完整描述符，执行 release/publish 屏障，再更新 CMD_PROD、敲门铃。
2. 硬件观察 producer，读取描述符，在内部执行槽和 RSP 信用都保留后推进 CMD_CONS。
3. 源、目标和操作数从发布到最终完成保持有效。
4. 硬件先完成结果写入，再写完成项，最后发布 RSP_PROD。
5. 软件按 acquire 顺序观察 producer，读取结果并推进任务，处理后发布 RSP_CONS。

响应空间不变量为“已发布未消费 RSP 数 + 已接收未发布完成数 <= RSP 深度”。CMD 空间、执行槽和响应信用分别统计。正常接收的每条命令产生一次最终响应。未发布请求遇满队列返回 AGAIN。

RV32 使用平台 fence/IO 屏障；有非一致 cache 时执行 clean/invalidate。volatile 配合屏障表达顺序。模型按实际时刻体现读取、写入、RSP 发布和 outstanding 争用。

RSP 写本身失败时锁存 FAULT，停止接收，保留账本并通过独立故障状态/IRQ 报告。恢复确认所有总线写静止后，对未完成请求统一失败收尾。

## 6. 超时与重置

软件超时先标记请求，发起查询或 quiesce。硬件可能访问的内存继续保留。queue_epoch 用于识别迟到完成，停止物理写入通过硬件握手确认。

QUIESCE 停止接收，完成或明确终止已接收工作，发布 QUIESCED。RESET 在确认总线静止后重建索引和 epoch。无法静止的事务保留目标隔离，恢复后再释放。

错误按 cookie 定位读取、结果写或执行阶段。未知/重复响应、旧 epoch、上下文代际失配均计数并拒绝推进后续任务。出口与有效吞吐仅在最终成功后提交。

## 7. 主动 fetch 与空闲中断

N22 主动 fetch 包括领取软件 ready 工作、主动收割 RSP、提交 CMD。DMA1 调度器负责从 CMD 环拉取已发布请求。

忙时每轮执行以下有界步骤。

    领取高优先级事件和必要控制失效
    收割 DMA1 RSP 与 DMA2 通道完成
    校验 cookie/代际，形成下一阶段 ready 工作
    提交具备输入和信用的命令
    执行一个有界软件阶段
    在阶段检查点重新检查完成与 ready 集合

忙时默认 IRQ_ARM=0，通过指针主动收割。小批收割和门铃批发布分别量化。某包等待加速器时，其他包继续运行。

空闲路径采用可验证的 arm-before-recheck 顺序。

    保存 mstatus.MIE，暂关全局中断
    IRQ_ARM=1，执行必要屏障
    再查全部 RSP、DMA2 pending、RX 和软件 ready
    有工作则撤销 ARM、恢复原中断状态并继续
    无工作则 WFI
    唤醒后撤销 ARM、恢复原中断状态并收割

ISR 保持一级非嵌套，记录原因并置调度事件。外设清源/屏蔽与控制器 ACK 使用端口规定的顺序。ARM 时已有响应立即触发；ARM 后新响应保持 pending。N22/PLIC/CLIC 端口应验证全局 MIE 暂关而单独 IRQ 使能时 WFI 的唤醒行为，必要时以等价原子 idle 序列实现。

默认空闲模式第一条完成立即通知。可选合并模式以阈值和有界超时通知，尾批也触发。覆盖完成落在 ARM、二次检查、WFI 和 ACK 前后的全部窗口。

## 8. DMA2 复用 DW AXI DMAC

参考代码位于 ../reference/dw_axi_dmac_u380/，原样保留本地 U380 组件的头文件、驱动与 CMake 文件。来源、摘要和适配说明见该目录 README.md / PROVENANCE.json。

| 内容 | 本地依据 | 模型与新驱动要求 |
| --- | --- | --- |
| 公共寄存器 | ID/COMPVER/CFG/CHEN/INTSTATUS/RESET | IP 能力、CHEN write-enable、IRQ 语义 |
| 通道地址 | 0x100 + channel×0x100 | SAR/DAR/BLOCK_TS/CTL/CFG/LLP 与中断寄存器 |
| 单传输 | dw_axi_dma_single_mode_tfr_ex | 非阻塞启动，完成由 poll/IRQ 推进 |
| 链传输 | DW_DMA_LLI_DESC、dw_axi_dma_lli_tfr_ex | 64 B LLI、64 B 对齐、LLP、LAST/VALID |
| 字节数 | meas_tfr_size | BLOCK_TS 为源传输次数减 1，宽度参与换算 |
| burst | ARLEN/AWLEN、MSIZE | AXI beats 与内部 transaction/chunk 编码分别表示 |
| outstanding | OSR_LMT 字段与探测 | 根据已确认的 IP 参数配置，实测验证性能 |
| handshake | CH_CFG/CFG2、peripheral id、TT_FC | 匹配实际 IP 变体 |
| 完成与错误 | INTSTATUS_ENA/INTSTATUS/INTSIGNAL_ENA/INTCLEAR | 每个请求的结果、引用和通道回收 |
| 总线地址 | lm_cpu_to_dma | 给出 N22 专用 CPU-local 到 bus 视图 |
| abort | dw_axi_dma_chan_abort | 有界等待且确认静止后回收 |

### 8.1 64 B LLI

| 偏移 | 字段 |
| --- | --- |
| 0x00 / 0x04 | SAR 低 / 高 |
| 0x08 / 0x0C | DAR 低 / 高 |
| 0x10 / 0x14 | BLOCK_TS / 保留 |
| 0x18 / 0x1C | LLP 低 / 高 |
| 0x20 / 0x24 | CTL 低 / 高 |
| 0x28 / 0x2C | SSTAT / DSTAT |
| 0x30 / 0x34 | LLP_STATUS 低 / 高 |
| 0x38 / 0x3C | 保留 |

DMA2 软件适配层维护 cookie 到通道、LLI 链和请求代际的映射。完成队列可以由软件包装 DW IRQ/poll 结果产生，DW 原生寄存器和 LLI 保持可对拍。

现有 u380_dma2_sg_regs.h 的 16 B SG 项作为旧 VP 接口，由适配器转换成 DW LLI。新增 DW 寄存器 SSOT 和 profile。旧 completed_cnt、error tag、32 深 FIFO 的软件功能分别映射到请求账本、通道及错误结果，避免共享错误位串扰其他出口。

DMA1 COPY 用于 entry/小型操作数任务，DMA2 承担载荷/散片。每次物理访问在对应引擎和共享总线中计费一次。

### 8.2 源码适配要点

- 参考组件的 TOP/PSSS/PHYSS 实例、基址和 ILM/DLM/L2 remap 属于 PS/N45 bring-up。N22 profile 提供独立映射。VP 的逻辑 DMA2 0x50010000 与物理实例地址分别记录。
- 源码注释中的 OSR 字段候选含同类 IP 文档与运行时 readback 推断。可读写行为、实际能力和性能验证分别记录，性能值附硬件配置依据。
- RV32 的 64 位寄存器访问提供分半辅助函数，明确高/低字顺序及高位清零。volatile uint64_t 访问不代表单次原子总线事务。
- meas_tfr_size 会向上取整。新异步层选择合法宽度并拆分尾部，精确保护有效区，覆盖 22/58 偏移、奇数长度与 guard bytes。
- LLI 构造逐项生成 CTL，覆盖 M2M/M2P/P2M、IOC、末项与循环开关，防止相邻项位残留。
- 高层同步 memcpy 和 polling 辅助函数用于参考寄存器流程。数据面采用 submit/reap 状态机，确认硬件完成或静止后归还内存。

## 9. Linux 源码参考

固定参考 Linux v6.12，commit adc218676eef25575469234709c2d87185ca223a。DMAengine 的 pending queue、cookie、issue_pending、完成回调及终止同步流程可作为软件设计参考。U380 的具体寄存器变体依据本地驱动与 IP 配置核对。

| 文件 | 重点 |
| --- | --- |
| drivers/dma/dw-axi-dmac/dw-axi-dmac.h | axi_dma_lli、通道寄存器、CTL/CFG 编码 |
| drivers/dma/dw-axi-dmac/dw-axi-dmac-platform.c | CFG 变体、LLP 发布、启动、IRQ/错误、资源回收 |
| Documentation/driver-api/dmaengine/client.rst | submit、issue_pending、cookie、生命周期 |

N22 用固定池、平台屏障、短临界区和 RTC 事件承接相应机制。引入 Linux 代码时保留文件 SPDX、版权与许可要求。

- [DW AXI DMAC 头文件](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/drivers/dma/dw-axi-dmac/dw-axi-dmac.h)
- [DW AXI DMAC 驱动](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/drivers/dma/dw-axi-dmac/dw-axi-dmac-platform.c)
- [DMAengine client API](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/Documentation/driver-api/dmaengine/client.rst)

## 10. 微秒级协作预算

200 MHz N22 下 1 µs 对应 200 core cycles。下列值作为首版量化目标，报告实测达成情况和配置。

| 项目 | 目标 |
| --- | --- |
| 单条 CMD 发布 | 平均 <=100 core cycles，批量另测 |
| 单条 RSP 收割及唤醒 | 平均 <=100 core cycles |
| 高优先级阶段检查点间隔 | 正常负载 <=200 core cycles，长操作拆步 |
| RSP_READY 到下一软件阶段 | T1–T3 有工作额度时 P99 <=2 µs |
| idle 完成到软件恢复 | P99 <=2 µs，拆分 IRQ/WFI/调度时间 |
| 其他流 hit 越过 miss | 注入慢 fetch 时，hit 先于该 fetch 完成 |
| 资源闭环 | 无响应覆盖、无信用越界、无引用泄漏 |

模型输出 t_publish、t_accept、t_engine_start、t_engine_done、t_rsp_ready、t_reap、t_resume。引擎与 CPU 时钟独立配置。报告 P50/P99/P99.9、最大值、队列峰值、末段增长、CPU idle、IRQ 次数、DMA/计算重叠及 HyperRAM 争用。满队列和 CPU 饱和时报告实际资源限制。

静态栈由 Gate G7 预算，最坏运行栈以 -fstack-usage、调用关系及水位验证。一级 ISR 与共享栈 RTC 任务的严格LIFO抢占分别计量，任务必须在WAIT时返回调度器。

## 11. Gemini 实施顺序

从包含本文及 reference 代码的最新 master 切独立开发分支。先通读本文及参考目录 README，核对候选字段，再按以下批次提交实现和日志。

1. 建立通用 CMD/RSP SSOT，加入 C11/C++17 大小/偏移/对齐守卫、能力与新 ABI 拒收。
2. 升级 DMA1 模型，先 COPY 再 CSUM16，落实接收信用、异步执行、乱序完成、总线争用和错误响应。
3. 接入 N22 固定上下文流水，miss 后返回、忙时主动 fetch/reap、idle 中断唤醒，完成前复核代际。
4. 增加 DW DMA2 profile/适配器，按参考寄存器与 64 B LLI 实现，并保留原回归入口行为。
5. 提交 T1–T4、flow_scale、混合接口和 PUNT 洪泛的字节、周期、延迟、资源预算与重叠数据。

跨加速器请求的状态驻留固定上下文。共享栈只保存当前 RTC 阶段调用现场。计算 opcode 演进与软件优先级配置分别管理。

## 12. 验收向量

| 编号 | 场景 |
| --- | --- |
| Q1 | A miss、不同流 B/C hit，fetch 注入20 µs，B/C 在 A 的 RSP_READY 前完成，CPU 无 entry 忙等 |
| Q2 | 全 miss、相同/独立 idx、有限上下文、去重、批发布与同流保序 |
| Q3 | COPY/checksum 混合、不同延迟、乱序完成、高低优先级饥饿与有界执行 |
| Q4 | CMD/RSP 31/32/33、满队列、响应预留、未接收命令计数 |
| Q5 | uint32_t 回零、cookie/上下文复用、旧 epoch、重复响应 |
| Q6 | fetch 在途删流/换租约/重建/静态更新，拒绝旧 entry 再填入 |
| Q7 | ARM/检查/WFI/ACK 竞态，tick=0，idle 首条完成、合并尾批 |
| Q8 | AXI 读/写/RSP 写错误、部分结果、reset/quiesce、迟到响应 |
| Q9 | checksum 独立参考、奇数尾、网络序、seed、UDP 零及 RFC1624 对照 |
| Q10 | DW 64 B LLI 与对齐、LAST/VALID/IOC、宽度/长度、分半地址、CFG 变体 |
| Q11 | 单传输/SG 字节一致、混合 USB/SDIO、header/payload/pad/term 故障隔离 |
| Q12 | 有界 PUNT cap1/4/32、N45 1 ms、源池回绕、原包字节、DL P99/等待 |
| Q13 | 已冻结19组基线按对应profile通过，新队列独立套件，Andes -O2/-Os与C++布局一致 |
| Q14 | Gate G7、队列/上下文/LLI 静态预算、运行栈水位及 IRQ 轨迹 |

Q1 的20 µs 为测试注入值。性能报告使用实际平台参数，DMA/计算吞吐、CPU 周期及接口带宽分别给出依据。
