# V0.9.8 开发任务书：CMD/RSP 流水线与 DW DMA2

最新阶段状态：**825cfb0已通过Windows + Andes GCC14.2.0 24/24全量、336/336顺序矩阵及40/80 µs分立Q1合约，已合并至master `19f4a3a7238cde928eea7d224a97628fc4ef8522`**。[本轮完整验收](../../reviews/v098-825cfb0/README.md)。

Stage3联合复审：[1e38165 Windows1,586/1,586及24/24均通过](../../reviews/v098-1e38165/README.md)。独立发现评测门禁未拒绝坏payload、UL供给漏计和重叠率推导失真3项P1；请在feat/v098-stage3-evaluation修正脚本/报告，暂不冻结或合并Stage3。固件/VP实现与c55483c相同，本轮未发现新的固件回归。

独立缓存实验：[2140d90 Windows24/24通过、稳定热点收益确认](../../reviews/v098-2140d90/README.md)，但热点切换出现target 99%→0%命中P1，建议补有界老化/准入后再决定合入。该缓存分支父提交为未冻结Stage3，后续勿直接merge连带评测提交；本轮缓存实现未合入master。

产品Stage1/2已完成CMD/RSP DL冷miss流水与原生DW后端接入，并保留target兼容。UL及失效重取仍有同步查表路径，40 µs SDIO线缆未提前完成的边界继续明确报告，80 µs全线缆合约独立通过。32KiB DLM/ROM分段仍是拟议目标。

**下一步只做Stage3三路综合评测与资源收口**，从最新master直接切 `feat/v098-stage3-evaluation`，执行[Stage3任务书](12_V098_STAGE3_EVALUATION.md)。不从旧开发分支嵌套派生，不把产品评测与新ROM/DLM布局一起实施。

历史复审：[03a32b6](../../reviews/v098-03a32b6/README.md)、[1386fd8](../../reviews/v098-1386fd8/README.md)、[074bf29](../../reviews/v098-074bf29/README.md)。其中P0/P1修复与测量口径问题已由825cfb0及前置修复闭环；固定历史提交的报告保留用于复现。更早[f79d92b](../../reviews/v098-f79d92b/README.md)、[392f131](../../reviews/v098-392f131/README.md)、[fb5fbfd](../../reviews/v098-fb5fbfd/README.md)属于组件验收历史。

2026-12-15。执行对象：Gemini 开发、GPT Windows 验收、ASIC 接口协作。本文是已授权方向的分步交付建议；接口语义以 [Spec 09](09_N22_CMD_RSP_DMA_SPEC.md) 为准。候选寄存器和性能预算仍需通过实现/测量确认。

## 1. 统一基线与启动方式

当前起点为上述V0.9.8已验收合并及最新origin/master；以下V0.9.7信息保留为历史对照基线：

- 合并提交：`a54ce3eb887d8710336af5d8a2e1964908ee6ca2`。
- 被合入的已验收提交：`2124871e07a47deec1ceeeb2b479ddcd92c77d6b`。
- 验收证据：[2124871 Windows 验收](../../reviews/v097-2124871/README.md)。
- 19/19 全量、失效顺序24/24、兄弟流cache命中均PASS；T4门禁为250 Mbps，本机实测254.26 Mbps。
- 合并后的 firmware/include/src/scripts/tools/test 与2124871逐路径比较完全一致；master同时保留Spec 09、DW参考组件和全部复审材料。本次合并未再次重复运行相同代码的全量回归。

从包含本任务书的最新origin/master开始，使用一个独立开发分支：

```sh
git fetch origin
git switch master
git pull --ff-only origin master
git switch -c feat/v098-stage3-evaluation
```

执行前保存自己的工作区；若同名分支已存在，检查基线后继续，不覆盖现有工作。Stage3从最新master直接切一个分支，不从历史feat/v097或已合并集成分支派生，不新增Batch子分支；评测入口、矩阵、归因报告依序提交。每步提交明确范围、日志和退出码，便于独立复审。GPT验收后按阶段合回master。

本任务书的步骤1–4及产品Stage1/2已有上述实现与验收；以下历史设计要求保留为对照，当前执行优先遵循Stage3任务书。所有候选协作性能目标仍需量化，不由某个Q1角点推定全部达成。

## 2. 优先交付的行为

用户最关心的流水线：

```text
N22 : A miss -> 发布CMD(A) -> 返回 -> B hit -> 转发B -> C hit -> 转发C -> reap RSP(A) -> 续跑A
引擎:             接收A -------------- COPY(entry A) --------------- 发布RSP(A)
```

首条端到端验收在资源不拥塞的Pure L3 profile进行：A的entry fetch注入20 µs延迟，独立流B/C命中cache，B/C实际出口完成时间早于A的RSP_READY。提前预热B/C并记录预热窗口，不把预热包算进正式结果。同流同方向保序；测试输入不能制造本身必须等待A的依赖。

另外关闭已延期问题：SDIO无信用/无TX槽时保存状态并返回，USB等独立出口继续前进。新增DMA队列但保留软件等DONE或信用循环，不算完成本任务。

## 3. 三档任务与明确所有权

沿用现有严格LIFO抢占、单共享向低地址栈、一级非嵌套ISR；无需更换RTOS。

| 任务 | 主要工作 | 状态所有权 |
| --- | --- | --- |
| HIGH_RSP | 小批reap DMA1 RSP、DMA2完成、必要信用/失效事件，唤醒包上下文 | 校验cookie/epoch，产生ready；不在任意回调里修改cache |
| HIGH_DATA | 双向可运行包阶段、cache查询/替换/填充、单一CMD发布、出口提交 | cache单一写入者；UL/DL与不同流有界轮转 |
| MED_CTRL | 普通控制事务、PUNT管理、维护与普通后台负载 | 不持有快路径源槽等待N45 |
| LOW_DIAG | 增量水位扫描、统计、诊断 | 每次有界工作 |

HIGH_RSP与HIGH_DATA可同属HIGH，但**控制失效先于相关新查询/旧RSP填充**是显式依赖，不能依赖同级round-robin或post调用顺序。保留2124871的查询检查点；处理完成后重新验证失效版本和租约代际，禁止旧entry回填复活。

新流水profile中，失效对cache的修改也统一由HIGH_DATA应用；HIGH_RSP只标记失效待处理，控制环consumer在实际应用后推进。V0.9.7旧profile保留原行为作对照，避免迁移时出现两个逻辑写入者。

ISR只清/屏蔽源、记录原因并post。调度锁仅覆盖短共享状态更新；不覆盖硬件等待、整批载荷搬移或不可控长度扫描。建议从“小批最多4个RSP、每次一个包阶段”开始配置，再用周期测量拆分长阶段。任务budget必须实际约束执行，不只做遥测。

在途包、scratch、结果槽、SG/LLI、源owner各自有引用。跨RTC返回的数据使用固定上下文；不得将退出函数的局部栈地址交给DMA。

## 4. 五步交付与逐步验收

### 步骤1：冻结通用队列契约和内存预算

建议首个提交只交付SSOT及接口骨架：

- 新CMD/RSP C11/C++17 SSOT头，沿Spec 09候选布局，显式ABI_VERSION/CAP与状态/错误码。
- CMD/RSP各32项、每项32 B、执行槽默认4、包上下文默认8，深度可配置。字段大小/偏移/对齐静态断言，uint32_t索引回零语义固定。
- 固定上下文/entry结果槽/队列/DW LLI/scratch/stack完整布局图与预算；保留Gate G7和已证实的strict-align参数。
- 新旧profile/ABI识别与拒收路径；不能让旧固件误写新寄存器。
- 文档说明CPU-local到bus地址映射、release/acquire和真实RISC-V IO/fence要求。有cache时说明维护责任；编译器memory clobber不等同硬件屏障。

交付代码建议位置为include/下的新队列SSOT、相关平台布局和专用布局测试，名字由实现统一确定。避免让旧u380_dma2_sg_regs.h同时承担两个不同硬件协议。

验收：Andes O2/Os固件与C++布局一致、区间无重叠、队列/上下文/栈预算可审查、旧19组不退化。先测布局和拒收，不把空驱动标为已实现流水线。

### 步骤2：DMA1通用CMD/RSP引擎，先COPY再CSUM16

- COPY是调度器内部功能，不再把整个设备定义为只能读NAT entry。
- 有限执行槽、后端选择、优先级与同级接收顺序；后端已开始操作有界执行。
- 接收前同时预留执行槽和响应信用。满CMD/RSP时停止接收，绝不覆盖完成；软件未发布请求返回AGAIN。
- 每条已接收命令仅一个最终响应；结果先可见，再发布RSP producer。
- CSUM16按Spec 09网络序、seed、奇数尾规则实现。软件增量checksum保留为成本对照，避免仅为演示把短操作全部卸载。
- 读错/结果写错/RSP写错、乱序/重复/旧epoch、QUIESCE/RESET与未静止内存隔离。超时不意味着DMA已经停止。
- 模型记录真实描述符、操作数、结果访存和HyperRAM争用；硬件执行不能靠N22自旋才能推进。

验收覆盖Q3/Q4/Q5/Q8/Q9相关子集：31/32/33边界、uint32回零、响应预留不变量、COPY/CSUM参考、优先级、错误和迟到响应。先提供独立设备向量，再做固件流水接入。

### 步骤3：固定包上下文与真实WAIT返回——本阶段首要验收里程碑

- 用有限包上下文承载RX_READY、LOOKUP、WAIT_ENTRY、WAIT_COMPUTE、WAIT_DMA2、WAIT_TX_CREDIT、WAIT_TX_SLOT、EGRESS_READY、ERROR等阶段；命名可按实现统一。
- try_submit立即返回；reap按cookie/上下文代际/queue_epoch/流表失效版本/客户端租约校验，再唤醒下一阶段。
- cache miss异步COPY，允许独立流hit越过。多级UL链查询逐次推进；同entry同代际miss可有界去重；同流同方向保序。
- 忙时默认IRQ_ARM=0，主动fetch/reap。每个有界阶段之后检查完成与ready，不用固定Tick代替完成通知。
- 空闲执行arm→屏障→重查全部队列/ready→WFI，醒后disarm/reap。tick=0仍能完成首条及尾批；覆盖ARM/ACK前后竞态。
- SDIO信用、TX槽和载荷DMA等待均保存builder/帧进度并返回；不能递增fsm_yields后仍留在原函数while循环中。
- 信用0x12、watchdog、PUNT和控制失效保持独立进展；出口提交和源引用释放在各自真实完成点执行。
- 初期可继续使用旧DMA2后端经非阻塞适配，以先隔离验证DMA1流水收益，不等步骤4完成才验证Q1。若旧后端能力不足，先完成其必要适配，再宣称此步通过。

强制验收：

| 场景 | 通过条件 |
| --- | --- |
| Q1：A miss20 µs、B/C hit | B/C实际出口先于A的RSP_READY；trace证明无entry忙等 |
| Q2：全miss/有限上下文/同entry | 无覆盖、无死锁、有限背压，同流保序 |
| Q6：fetch在途驱逐/换租约/重建 | 旧RSP不回填、不误转；未受影响流保持命中 |
| Q7：忙时poll与idle IRQ | tick=0、无丢唤醒，首条/尾批均处理 |
| 旧HOL用例 | SDIO等待约3 ms期间，独立USB不再被整个等待时长拖住；默认守卫USB E2E <100 µs，O2/Os均测 |
| 引用闭环 | 源槽/owner/结果槽/在途请求最终全回收；失败无幽灵出口 |

保留 [24项失效顺序矩阵](../../reviews/v097-278a26c/repro_control.py) 和19B兄弟流用例。HOL用例使用 [原脚本](../../reviews/v097-daa4c6a/repro/hol.py)；其byte/lifecycle检查已存在，步骤3需新增延迟硬断言。上述100 µs是该隔离向量的开发验收值，不是所有产品拓扑统一SLA。

### 步骤4：DMA2原生DW AXI DMAC适配

先读 [U380参考组件](../reference/dw_axi_dmac_u380/README.md) 与Spec 09 `8/`9。Linux固定版本链接供寄存器/生命周期设计参考，不引入Linux调度器。

- 原生DW寄存器、通道状态、CHEN write-enable、IRQ mask/status/clear、abort/quiesce。
- 64 B且64 B对齐的LLI，SAR/DAR/LLP高低字顺序、LAST/VALID/IOC、BLOCK_TS=传输次数−1、宽度/尾段处理。
- N22异步submit/reap维护cookie到通道/LLI/代际的请求账本。CMD/RSP软件调度器与DW本身的通道接口分层；不假定DW原生提供相同的通用RSP硬件环。
- 旧16 B SG profile作为回归对照，适配器将其逻辑请求映射为DW LLI；不得只改结构体名字就宣称硬件兼容。
- 22/58等非对齐偏移、奇数长度、guard bytes、pad/USB-term均精确搬运，禁止向上取整破坏相邻字节。
- 单通道错误不污染其他出口；确认物理写静止后才能释放引用。
- 原有reference快照保留来源字节，新平台适配放在自己的实现文件。

验收Q10/Q11，并在两优化等级对拍单传输/SG、不同长度/对齐、读写错误和abort恢复。完整寄存器配置由SSOT约束，能力参数附目标IP变体依据。

### 步骤5：综合性能与资源收口

按相同输入比较：V0.9.7冻结基线、通用队列流水+原DMA2、通用队列+DW DMA2。分别归因调度/软件NAT/搬移/接口与确认开销，不把不同流量窗口的数字直接相减。

保留T1–T4、flow_scale、混合USB/SDIO、PUNT cap1/4/32与N45每包1 ms。增加上下文深度、执行槽、CMD/RSP深度扫描及持续负载尾部增长检查。

Spec 09的200 MHz候选目标继续使用：

| 指标 | 首版量化目标 |
| --- | --- |
| CMD发布 / RSP收割唤醒 | 各平均≤100 core cycles，另报批量值 |
| 高优先级检查点 | 正常负载间隔≤200 core cycles，超预算操作拆步 |
| RSP_READY→resume | T1–T3有工作额度时P99≤2 µs |
| idle完成→软件恢复 | P99≤2 µs，分解IRQ/WFI/调度 |
| 资源 | 无丢响应、信用下溢、覆盖或引用泄漏 |

这些是设计目标，尚未实测达成；报告失败角点及原因，不得通过删除样本/改分母取得通过。

当前bg_cycles=2000是Timer ISR内约10 µs忙等。将“普通后台任务负载”放到MED/LOW有界任务后单独评估2 µs目标；保留原ISR压力模式并如实报告其导致的延迟，不能悄悄换掉原测试负载。

## 5. 统一遥测与复审交付

每次运行至少输出：

- t_publish、t_accept、t_engine_start、t_engine_done、t_rsp_ready、t_reap、t_resume、实际出口完成；附引擎/CPU频率。
- 逐功能发布/接收/最终响应/错误/旧epoch/重复拒收数、CMD/RSP峰值、响应信用保留数、上下文峰值和WAIT原因时长。
- 处理/entry fetch/计算/DMA2重叠，共享HyperRAM忙时和AXI争用。物理访问只计费一次。
- CPU各阶段守恒、忙闲不重叠、测量窗口与确认排空分离；关闭测量时结算仍打开的活动区间。
- 同流顺序、逐字节出口、所有权回收；吞吐以实际出口完成为准。
- Gate G7、内存区间、.su clone帧和允许嵌套调用链、运行栈水位。

每步送审包含commit范围、实际HEAD、可运行命令、退出码、O2/Os日志、输入向量来源和独立预期。Windows最终验收用Andes GCC14.2.0；Debian GCC结果作为交叉验证。保留旧19组全部门禁，新套件单独接入run_all.py。

## 6. 历史首轮给Gemini的任务（已完成，当前执行Stage3任务书）

先交付**步骤1**与**步骤2的COPY最小闭环**，附队列满/响应预留/错误/回零向量。之后马上进入**步骤3的Q1纵向链路**，以真实N22固件证明miss/hit并行；不要等所有计算opcode和DW功能堆齐后才验证流水收益。

后续再完成CSUM16、完整控制失效/错误/idle竞态、SDIO等待让出及DW适配。接口或内存预算变化写回Spec 09和SSOT，保持每一步可构建、可复验。暂不做多核多生产者队列、动态堆、复杂RTOS移植或新Packet Parser硬件化。
