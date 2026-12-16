# 下一批 P1：CMDQ 高 miss 上下文与发布/收割优化

> 完成更新：`d8ac906` 已通过 Windows + Andes 全 24 组、Stage 3 2234/2234 及独立复现验收并合入；详见[验收记录](../../reviews/v098-d8ac906/README.md)。下一批转入[P2 测量与设计](20_V098_P2_RESUME_LATENCY_TASKS.md)。下文保留原 P1 交接要求。

2026-12-16。前置条件：DW P0 修复 `4eb6e76` 通过 Windows + Andes 验收并合回 master。**本文件是交接任务，尚未启动 P1 实现。** 从包含验收记录和本文件的最新 `origin/master` 切出 `codex/v098-cmdq-miss-opt`，不从 DW 开发分支继续派生。

目标是减少已有 DL 异步 miss 流水的每包 CPU 开销，保留“miss 挂起、独立 hit 前进、同流保序、N22 忙时主动收割/空闲中断唤醒”。首批保持现有 SSOT/ABI、16-context 池、CMD/RSP 深度、默认 cache 策略与内存布局，不同时扩大队列或迁移 UL 全异步。

## 三个可复审提交

| 提交 | 任务 | 交付 |
| --- | --- | --- |
| 1：测量 | 冻结合入后的 Andes 基线，细分高 miss 成本 | 同 ELF、同 scenario、target/cmdq/cmdq_dw × O2/Os。量化上下文分配/扫描、entry 去重、CMD 填写/发布、RSP 收割/路由、Pass 0/1 恢复、控制失效重查与调度投递的实际次数/周期。默认关闭探针，校准完整 JSON 一致；采样/扣除值明确标注估计。 |
| 2：实现 | 先减少重复工作，再评估批量发布/收割 | 保留单写者 cache 与包上下文状态机。按测量减少重复解析/拷贝、无效扫描和重复就绪投递；有证据时合并同一就绪窗口的 CMD_PROD/DOORBELL 或 RSP_CONS 更新。逐项列出减少的 RAM/MMIO 操作及新增状态预算。 |
| 3：守卫与报告 | 同输入 A/B 和故障闭环 | 固化新的批处理边界用例；全 24 组、Stage 3 全矩阵及独立复现通过后交付收益与回退表，再合回 master。 |

代码入口：`n22_sdio_fw.c` 的 `cmdq_submit_copy()`、`cmdq_reap_rsps()`、`cmdq_park_dl_miss()`、`drain_dl_miss_ready()` 与 HIGH_REAP/HIGH_DL 任务；发布/收割合约在 `u380_cmd_rsp_ssot.h`，硬件模型在 `cmd_rsp_dma1_tlm.hpp`。先核对模型当前对 CMD_PROD 和 DOORBELL 的实际响应，不能假设省去 doorbell 或延迟写 prod 总是等价。

## 必须保留的协作与资源不变式

- 已接收的 miss 占用固定上下文并提交 fetch，禁止恢复为等待 entry 的循环。上下文满、CMD 满、RSP 信用耗尽或 SDIO 无信用时，保留有界 WAIT 与独立出口前进。
- 同 entry 去重共享 fetch，但每包保留自己的身份、到达顺序和完成责任；不同流可旁路，同流不得越过先前挂起或 Pass 0 延后屏障。中途失效后的 refetch 也必须遵守该屏障。
- 批量发布不能增加首个 miss 的无界攒批等待。首次请求、尾批、任务返回/让出、队列接近满和 WFI 前必须有明确 flush 点。软件索引不代表硬件已接收/完成。
- RSP 必须在内容 acquire 后处理；cookie/generation/错误归属核对完成，才可释放 rsp slot、entry slot 和 packet context。合并写 RSP_CONS 不得造成响应满环死锁；CMD publish fence 与 doorbell 顺序不变。
- 忙时在有界检查点主动收割；空闲保持 `arm → fence → recheck → WFI`。批量处理设定可解释的预算，避免低优先级/UL 长期饥饿，也避免每包重复空跑 HIGH_REAP。
- 新批处理状态不得破坏 DW 已修复的完成水位：已分配、已提交与物理完成分别计账；同 seq 多 run/多通道、staged、回绕和错误完成继续通过永久 8 项与独立守卫。

## 验收输入与目标

固定正式 Stage 3 场景 `t4_256f_miss`、`cache_scale_512f`、`sustain_t4_256f_100ms` 作性能对照；另保留常规 T1/T2/T3、T4 ASYNC、冷启动/稳定热点/热点切换、Q1 40/80 µs、tick=0 首条/尾批、16-context dedup/unique 和中段控制失效。三 profile 同输入，DMA 模式和供给窗口保持一致。

**争取目标**：代表性高 miss 场景的 `cyc_nat + cyc_sched` 降低至少 15%，总 cycles/frame 降低至少 5%；受 CPU 限制的场景报告真实吞吐改善。未达目标如实记录，不能改变输入、默认 DMA 模式或用纯命中负载代替高 miss 验收。长窗同时报告 Q1..Q4 P99 与积压斜率，不把有限报文最终排空称为持续可承载。

**硬门禁**：原 24 组与 Stage 3 的门限不变；DW T4_297B O2≥250 / Os≥200 Mbps，T4_256f_miss O2≥120 / Os≥100；mixed USB P99<100 µs；Q1 的 CPU/提交/接口读与真实线缆各用原口径。逐字节、实际同流出口顺序、owner/源槽/context/eslot/信用/LLI 回收和故障恢复全部通过。

Andes O2 的 T4 ASYNC 当前余量很小，优化应特别核对这条路径，不能只汇报 HW_SG 收益。当前 ILM span 62,900 B（剩 2,636 B），Os span 38,384 B，DLM 静态 14,644 B、栈余量 9,920 B。首批以 ILM/DLM 不增长为目标；新增状态或代码增长需单列预算与必要性，继续通过 strict-align、G7、动态/静态栈界，不预借 ROM 空间。

新增边界至少包括：批次 1/2/环容量附近与尾部不足一批、同 entry 多 waiter、单次多 RSP/同拍完成、满环与 u32 回绕、处理中途 flow/client/static/full invalidation、错误响应夹在正常响应中、忙/闲切换时响应到达，以及超时/恢复后的迟到响应。任何成功出口必须符合输入推导的独立字节真值，不只做后端互相比对。

## 接手与基线

先读 [DW 修复验收](../../reviews/v098-4eb6e76/README.md) 与[总任务单](14_V098_POST_STAGE3_OPTIMIZATION.md)，再记录实际新 master hash：

```powershell
git fetch origin
git switch master
git pull --ff-only origin master
git switch -c codex/v098-cmdq-miss-opt
python u380_vp/test/run_all.py
python u380_vp/scripts/v098_stage3_eval.py --self-test
python u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/cmdq-p1-baseline
```

如当前已有相同源码/工具链的验收产物，可复用并记录源/ELF/VP/输入哈希；代码变化后按受影响范围复跑，交付前完成全部规定检查。只上库脚本、精简文本证据和报告，避免提交 ELF/大 trace。
