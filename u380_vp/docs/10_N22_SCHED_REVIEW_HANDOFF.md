# N22 调度器复审与后续 CMD/RSP 实施入口

聊天历史丢失后，从 [Gemini 交接说明](../../reviews/v097-daa4c6a/README.md) 开始。

最新验收结论见 [2124871 Windows验收通过](../../reviews/v097-2124871/README.md)：全量19/19、独立失效顺序矩阵24/24及兄弟流命中均通过，上轮P1/P2闭环，可合并开发分支。历史 [278a26c复审](../../reviews/v097-278a26c/README.md) 保留问题复现脚本和对照证据。

**当前执行状态：** V0.9.7已于master@a54ce3e合并。下一阶段直接阅读 [V0.9.8开发任务书](11_V098_IMPLEMENTATION_PLAN.md)，从最新master启动一个独立分支。

V0.9.8 Batch1–3的当前复审见 [f79d92b报告与独立复现](../../reviews/v098-f79d92b/README.md)，未通过阶段验收，保留开发分支修复。

最新V0.9.8复审见 [392f131报告](../../reviews/v098-392f131/README.md)：原四项闭环、Windows22/22通过，新增暂存安全和DW状态边界问题仍待修复。历史报告只适用于对应提交。

该目录包含 `daa4c6a` 的 Windows + Andes GCC 14.2.0 复审、可运行复现脚本、失败门禁证据，以及 `278a26c` 后续修复的待验收范围。报告是历史测量，不能替代后续提交的独立复验。

调度器代码现已合入master；[feat/v097-n22-rtc-sched](https://github.com/wirelessfan/nat-acc-dev/tree/feat/v097-n22-rtc-sched)保留为历史开发记录，不再作为V0.9.8派生基线。

下一阶段依据 [09_N22_CMD_RSP_DMA_SPEC.md](09_N22_CMD_RSP_DMA_SPEC.md)，在固定包上下文、主动收割/空闲 IRQ 唤醒、单一 cache 写入者与真实 WAIT 返回的约束下实现流水线。
