# V0.9.8 Stage 3 合并后的优化任务单

> 进度更新：DW P0 `4eb6e76` 与 CMDQ P1 修复 `d8ac906` 均已通过 Windows + Andes 验收并合入；P1 结果见[验收记录](../../reviews/v098-d8ac906/README.md)。当前 Andes O2 ILM span 63,520 B，剩 2,016 B。下一批按[P2 恢复时延任务单](20_V098_P2_RESUME_LATENCY_TASKS.md)从最新 master 开始，先交测量与设计，尚未实现 P2；本文后续旧预算与计划作为历史基线保留。

2026-12-16。执行者：Gemini 开发，Windows + Andes GCC 14.2.0 独立验收。

缓存有界老化 `5fe1090` 与 Stage 3 评测修复 `a4fb2bf` 已合入同一产品基线，组合实现提交为 `a96f575`。从包含本任务单的最新 `origin/master` 开始；首个实现分支建议 `codex/v098-dw-hwsg-opt`。每批完成验收后合回 master，下一批重新从 master 切出，避免继续嵌套开发分支。

本表 P0/P1/P2 为交付优先级，不代表已有同级正确性缺陷。首先做 DW 路径的测量与精简；CMDQ 状态机优化在其验收后开始。暂不并行修改两者，也不把 ROM 分段、调度器重做、队列扩容或 UL 全异步迁移混入首批。

## 任务与交付顺序

| 顺序 / 优先级 | 任务 | 交付与验收 |
| --- | --- | --- |
| 1 / P0 | 固定组合基线，细分 DW 成本 | 一个仅含测量工具/报告的提交：同 scenario、同 ELF、三 profile、O2/Os；列出 LLI 填写、prep/kick/reap、MMIO、fence、轮询等待的次数和周期。阶段忙时不冒充净指令开销。 |
| 2 / P0 | 精简 DW `HW_SG` 描述符与通道操作 | 一个实现提交：减少可证明冗余的描述符写入、寄存器配置与重复状态读取；保持四通道和错误隔离。按下述目标验证，给出反汇编、周期和真实吞吐 A/B。 |
| 3 / P0 | 固化回归与首批报告 | 一个测试/报告提交：原 24 组、Stage 3 全矩阵、独立故障/暂存身份/上下文满压验证；给出收益、回退角点、ILM/DLM/栈变化及可重放命令。验收后合入 master。 |
| 4 / P1 | 降低高 miss 的 CMDQ `cyc_nat + cyc_sched` | 从新的 master 单独切分支，分析并减少重复解析、上下文扫描、发布/收割及调度投递；先优化现有池与 ABI，再论证是否需要批量 doorbell。保持 miss 挂起、hit 前进、去重与同流保序。 |
| 5 / P2 | N22 恢复时延精确测量及后续异步覆盖 | 独立探针构建测 `RSP_READY → N22 resume`，报告跨时钟映射及探针开销；据此再给 UL/失效重取异步化方案，先交设计，不在首批实施。 |

## 首批 DW 优化的具体边界

入口为 `u380_vp/firmware/n22_sdio_fw.c` 的 `dw_hot_t`、`dw_dma2_reap_done_mask()`、`dw_dma2_submit_async()`、`dw_dma2_kick_lli_run()` 及相关原生路径；通用驱动在 `include/u380_dw_axi_dma_drv.h`，寄存器与 LLI 定义在 `include/u380_dw_axi_dmac_ssot.h`。

当前代码**已经具有**预链接 LLI 池、CTL/CFG 模板、合并提交和 `dw_hot_t`。任务 1 先确认仍在热路径发生哪些重复写入和轮询，不能仅重复提出“加入模板”。可优先核查：

1. 地址、长度、终止位变化时，哪些固定字段确实无需重写；哪些字段会被硬件回写，不能复用旧值。
2. 一次完成状态快照能否安全服务多个收割点；中断 W1C 与新完成竞态是否需要重新读取。
3. 通道配置能否在空闲时保留，哪些内容必须在每条命令发布时更新；发布 fence 和 CHEN 写使能合约必须保留。
4. 预链接链表复用、批量 doorbell 与减少轮询是否降低总 CPU 周期，是否把等待转移到其他 phase 或抬高尾延迟。

LLI 必须在对应通道物理完成/停止后才能复用；不得为省周期提前释放源槽、scratch、tag 或 packet context。奇数长度、相邻 guard bytes、LLI_LAST/VALID、跨通道错误与 reset/disable/abort 的物理静止语义不变。保持 Linux v6.12 对齐的错误位定义。

## 首批收益目标与硬门禁

以任务 1 冻结的**同一向量**作分母，分别报告每种优化等级与 DMA 模式。历史 Linux 的 HW_SG `+441..536 cyc/frame` 仅为定位线索，不直接当作 Andes 可全部回收的周期。

- **争取目标**：在代表性 HW_SG 场景中，将 `cmdq_dw - cmdq` 的 `cyc_dma` 差额降低至少 **25%**，对应总 cycles/frame 降低至少 **5%**；CPU 饱和输入应体现真实出口吞吐改善。目标未达时如实报告剩余原因，不为凑结果改变默认 DMA 模式或输入。
- **原性能硬门禁不变**：DW T4_297B O2≥250 / Os≥200 Mbps；T4_256f_miss O2≥120 / Os≥100 Mbps。另核对 T1/T2/T3、ASYNC 和 SYNC，不能通过削弱兼容后端换取 HW_SG 收益。
- **时间合约不变**：mixed USB P99<100 µs；Q1 40 µs 保持原 CPU/提交/接口读与 USB 线缆合约，SDIO 线缆余量如实报告；Q1 80 µs 要求两线缆均先于 miss A 的 RSP_READY。不能互换两组输入或时间戳口径。
- **正确性**：实际线缆逐字节、同流顺序、完成数量、故障中止/恢复与所有权回收全部通过。保留 16-context dedup/unique 满压、中段控制失效、112 项暂存故障、6 项租约与 48 项身份守卫，以及 DW reset/disable/abort/invalid。
- **缓存**：Suite 23/24 stable/shift 守卫继续通过；stable 90/90 且总 DMA1=63，shift≥285/300 且热点 DMA1≤15。不得撤回有界老化或更换缓存策略掩盖 DMA 成本。
- **资源**：Andes O2 当前 ILM span **63,208 / 65,536 B**，仅剩 **2,328 B**。首批目标为 ILM/DLM 不增长；如出现净增长，必须解释必要性并显式列入复审，所有构建仍必须满足 G7。保持 strict-align、ABI、DLM 布局与静态/动态栈验收，不假定尚未落地的 ROM 空间可用。

性能目标不替代安全门禁。即使吞吐提高，若依赖降低故障覆盖、隐藏等待或放宽阈值，该批不予验收。100 ms 超载角点应比较四分位尾延迟斜率及排空跨度，不能仅凭短窗吞吐声称积压已消除。

## 基线材料与复跑

- [缓存修复与 Windows 证据](../../reviews/v098-cache-aging/README.md)
- [Stage 3 Linux 原报告及口径](13_V098_STAGE3_EVALUATION_REPORT.md)：该报告的表格对应缓存合并之前的固件，组合基线结果见合并验收记录。
- [组合基线验收](../../reviews/v098-consolidation/README.md)

```powershell
git fetch origin
git switch master
git pull --ff-only origin master
git switch -c codex/v098-dw-hwsg-opt

python u380_vp/test/run_all.py
python u380_vp/scripts/v098_stage3_eval.py --self-test
python u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/dw-opt-baseline
```

测量工具、独立探针和报告可先行开发；修改固件热路径应在任务 1 的固定基线完成后开始。默认构建保持探针关闭，探针开启/关闭的行为与性能差异需单列校准。提交文本摘要、哈希和脚本，不上传大 trace、ELF 或工具链。
