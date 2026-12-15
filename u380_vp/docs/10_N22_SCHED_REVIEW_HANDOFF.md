# N22 调度器复审与后续 CMD/RSP 实施入口

聊天历史丢失后，从 [Gemini 交接说明](../../reviews/v097-daa4c6a/README.md) 开始。

最新验收结论见 [278a26c Windows 复审](../../reviews/v097-278a26c/README.md)：全量19/19通过，新增失效顺序交叉用例发现P1回退，附可直接执行的复现脚本和矩阵证据。

该目录包含 `daa4c6a` 的 Windows + Andes GCC 14.2.0 复审、可运行复现脚本、失败门禁证据，以及 `278a26c` 后续修复的待验收范围。报告是历史测量，不能替代后续提交的独立复验。

当前调度器代码位于 [feat/v097-n22-rtc-sched](https://github.com/wirelessfan/nat-acc-dev/tree/feat/v097-n22-rtc-sched)，尚未因上传交接材料而合入 master。

下一阶段依据 [09_N22_CMD_RSP_DMA_SPEC.md](09_N22_CMD_RSP_DMA_SPEC.md)，在固定包上下文、主动收割/空闲 IRQ 唤醒、单一 cache 写入者与真实 WAIT 返回的约束下实现流水线。
