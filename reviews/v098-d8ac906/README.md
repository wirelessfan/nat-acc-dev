# CMDQ P1 修复：Windows + Andes 验收通过并合入

2026-12-16。固定目标 **`d8ac9061d571a7a8a820216d3bcca790a55ede78`**，Windows 11 + Andes GCC 14.2.0、RV32EMAC/ILP32E、200 MHz、strict-align、SystemC 3.0.2。基线 `master@ff03a80`，产品 ELF 源码与已验收 `4eb6e76` 完全相同。

**上轮两项阻断已闭环；本轮未发现新的阻断项。标准全量 24/24、Stage 3 2234/2234、两份旧独立复现及所有额外故障/身份/压力检查通过。** 实现通过合并提交 **`c49589a`** 纳入 master；后续提交只归档审查证据与 P2 交接，不修改已测固件/模型。

## 1. 两项阻断闭环

### owner/SDIO 确认生命周期

MED_UL 的容量复核、共享 `ul_st` 领取与消费者索引发布、控制失效处理和一步解析现在处于同一 scheduler lock 内。所有提前退出路径成对解锁；每帧解锁允许 HIGH 继续前进，硬件 ISR 不受此任务锁屏蔽。`step_ul_aggregate()` 增加 inactive 防御检查。原先锁外领取状态可被 HIGH_DL 对同一 `ul_st` 的推进打断，本次修复覆盖了这段竞争窗口。

上轮 [resource_lifecycle.py](../v098-f218e7e/resource_lifecycle.py) 原样运行于新 ELF：`res_inflight_1` / `res_inflight_16`、`natacc_cmdq_dw -Os`，每个输入执行两次 60 ms、一次 120 ms。**新旧 ELF 共 12 次均退出 0**；新版本每次 `sim_done/lifecycle_ok/ul_count_ok=True`，`owner_err=False`、引用下溢为 0。每个 owner/generation 仅释放一次，无重复；SDIO 三阶段均 **128/128/128 帧**，结束 inflight=0。新旧注入 owner 总数随确认时序变化，检查以各自实际领取身份闭环为准，不要求两个版本总数相同。

Stage 3 的 Os inflight=1/2/4/8/16 全部通过。证据：[旧复现摘要](evidence/resource.json)、[身份与计数细节](evidence/resource-details.json)。

新增永久 Invariant 10 提取真实 MED_UL 与 `drain_ul_step_if_ready()`，检查锁位于领取状态前，并在 mock 解锁点注入 HIGH_DL。**10/10 通过**。其中 UL 解析/释放步骤是 mock，不能把 native 测试说成完整生产 owner 释放或真实 ISR 的证明；实际闭环由上面的真实 VP 输入及全矩阵验证。

### T4 O2 ASYNC 性能

冷路径临时头部移出 `process_dl_batch()`，DW 多通道完成机会式收割与 `dl_push_consumed()` 快慢路径拆分后，原门禁通过：

| 输入口径 | O2 新版本 | Os 新版本 | 原门禁 |
| --- | --- | --- | --- |
| 标准 Suite 24 T4_297B_125us | **253.38 Mbps** | **226.40 Mbps** | ≥250 / ≥200 |
| 标准 Suite 24 T4_256f_miss | **161.70 Mbps** | **138.17 Mbps** | ≥120 / ≥100 |
| Stage 3 T4_297B_125us | **251.039 Mbps** | **227.683 Mbps** | ≥250 / ≥200 |

上轮 [perf_gate.py](../v098-f218e7e/perf_gate.py) 同 VP、同输入、旧/新 ELF 交替、各优化三次，全部通过。Stage 3 基线 O2/Os **250.432/225.040 Mbps**，新版本每次 **251.039/227.683 Mbps**。标准 Suite 24 与 Stage 3 输入分开列，不能混用门限余量；Linux 259.87 Mbps 不能作为 Andes 实测。证据：[独立重复结果](evidence/perf.json)、[完整标准日志](evidence/windows.log)。

## 2. 回归与新增收割检查

| 检查 | Windows + Andes 结果 |
| --- | --- |
| `test/run_all.py` | **24/24 PASS，退出 0** |
| `v098_stage3_eval.py --self-test` | PASS，拒绝字节翻转、丢包、同流乱序及错误恢复 |
| Stage 3 全矩阵 | **2234/2234 PASS，退出 0**；38 用例、210 运行 |
| CMDQ / DW 永久守卫 | **10/10、8/8 PASS** |
| 两份旧 DW completion / submit 复现 | 均退出 0，仍等待未物理完成的新请求 |
| 额外完成水位矩阵 | **1170/1170 PASS** |
| 新增 direct-ASYNC PF 收割矩阵 | **648/648 PASS** |
| 独立 DW 故障 / 租约 / 完整身份 | **112/112、6/6、48/48 PASS** |
| 16-context dedup / unique 压力 | **18/18、18/18 PASS** |
| 头部裁剪边界 | **18/18 PASS**，三 profile × 双优化 × 三 DMA 模式，每次 24 帧，含短包与 IP 选项 |
| CMDQ / DW 成本探针校准 | O2/Os 完整结果 JSON 一致，G7 与校准均通过 |

[async_reap_matrix.py](async_reap_matrix.py) 提取实际 `dw_dma2_submit_async()` 与收割/完成函数，在 mock MMIO 下遍历 Ch0 与其他通道同拍完成、仍 busy 的 peer、错误归属、staged 请求、同序号和 u32 回绕。独立按最早未完成请求计算水位上限，要求新提交仍 pending、错误仅归到已完成通道、不能向 busy 通道重复 kick。该检查专门补充此次新增 direct-PF 机会式收割路径；不替代 VP 的物理 DMA 字节与错误恢复验证。

证据：[Stage 3 摘要](evidence/stage3-summary.json)、[Stage 3 日志](evidence/stage3.log)、[守卫](evidence/guards.log)、[648 项](evidence/async-reap.json)、[1170 项](evidence/watermark.json)、[故障](evidence/fault.json)、[租约](evidence/lease.json)、[身份](evidence/identity.json)、[dedup](evidence/dedup.json)、[unique](evidence/unique.json)、[头部](evidence/headers.json)。

## 3. Andes 收益与剩余限制

同一 VP、同一场景、相同基线/新 ELF 的 CMDQ 成本对照：

| 场景 | 优化 | Profile | NAT+SCHED 降幅 | 总周期降幅 | 实际 Mbps（旧 → 新） |
| --- | --- | --- | --- | --- | --- |
| t4_256f_miss | O2 | cmdq | 17.63% | 13.53% | 170.541 → 196.965 |
| t4_256f_miss | O2 | cmdq_dw | 17.39% | 11.68% | 154.259 → 174.525 |
| t4_256f_miss | Os | cmdq | 20.34% | 14.48% | 142.622 → 166.590 |
| t4_256f_miss | Os | cmdq_dw | 19.81% | 12.99% | 131.174 → 150.625 |
| cache_scale_512f | O2 | cmdq | 19.91% | 15.75% | 173.868 → 206.101 |
| cache_scale_512f | O2 | cmdq_dw | 19.87% | 13.32% | 152.789 → 176.103 |
| cache_scale_512f | Os | cmdq | 21.75% | 16.12% | 146.308 → 174.234 |
| cache_scale_512f | Os | cmdq_dw | 21.74% | 14.18% | 130.679 → 152.143 |

两种高 miss、双优化、两个 CMDQ profile 均达到 NAT+SCHED 降低 15%、总周期降低 5% 的争取目标。[全部 A/B](evidence/ab.json)。数据是现有 phase 归属周期，差分估计不能扩大解释为净指令开销。

500 ms T2 四路 P99 平稳：O2 为 218.317 µs；Os cmdq 为 218.317 µs，DW 为 225.737/225.237/225.237/225.237 µs。100 ms 高 miss DW：O2 吞吐 **244.983 Mbps**，Q1..Q4 P99 **1610.937/292.272/292.872/292.472 µs**；Os 吞吐 **212.617 Mbps**，P99 **3022.537/3743.972/4465.672/5176.972 µs**，端点斜率约 **+718.1 µs/Q**。Os 仍超载积压，不能把有限向量排空描述成 330 Mbps 可持续承载。

Andes 内存和静态栈实测：

| 指标 | ff03a80 基线 | d8ac906 | 变化 |
| --- | --- | --- | --- |
| O2 ILM span | 62,900 B | **63,520 B** | **+620 B**，剩 **2,016 B** |
| Os ILM span | 38,384 B | **39,044 B** | +660 B |
| DLM 静态 | 14,644 B | **14,656 B** | **+12 B** |
| 静态栈余量 | 9,920 B | **9,920 B** | 0 |
| process_dl_batch 单函数静态栈 | — | **928 B / 924 B（O2/Os）** | 与 Linux 880/856 B 分列 |

G7 与动态栈回归均通过，`.data=0`。本批“内存不增长”的争取目标未达到：新增 CMDQ 缓存索引/位图状态有 DLM 代价，锁范围修复、快慢路径拆分及编译器布局有 ILM 代价；本轮接受这部分增长以保留已验证高 miss 收益并闭环正确性/性能硬门禁。未对 +620 B 作逐函数因果分摊，后续以实际 Andes ELF 为预算基准，不继续使用 Linux 余量估算。详见 [G7/校准](evidence/g7-calibration.json) 与 [DW 剖析](evidence/dw-cost.json)。

## 4. 可复跑性与交接

固定检出 `C:/Users/Administrator/AppData/Local/Temp/nat-c842320` 的 HEAD 为 `d8ac906`，无 tracked 修改；dirty=true 来自旧 boot/replay 日志和默认 trace。全量构建产出的 VP SHA-256 与固定 VP **完全一致**，固定 VP 来自同源码的上轮构建；因此构建过程不会替换评测中的二进制。阶段矩阵、旧复现和成本工具使用同一固定副本与独立 ELF；成本工具仅在运行器中替换 build 返回路径，不修改生产源码。元数据见 [metadata.json](evidence/metadata.json)。

固定 VP：`10d66e4df19b1bb5110b97084ac3b63a1f09665202c29f782b16679a19b861ef`。基线 ELF 哈希与上轮已接受记录逐项核对；成本报告的工具 git_rev 不作为基线 ELF 身份。正式全量使用原 `test/run_all.py`，Stage 3 使用原完整 38 用例，无降低门限或替换默认模式。

```powershell
# 在目标源码 checkout 中执行，重新构建时避免并发替换评测用 VP。
py -3.12 u380_vp/test/run_all.py
py -3.12 u380_vp/scripts/v098_stage3_eval.py --self-test
py -3.12 u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/cmdq-p1-accepted
py -3.12 D:/bw/docs/nat_acc/reviews/v098-d8ac906/async_reap_matrix.py --repo-root . --out-dir u380_vp/build/async-reap-independent
```

两份旧复现沿用 [上轮命令](../v098-f218e7e/README.md)，将新 ELF/输出路径改为本轮 `build/review-d8ac906`；修复后均退出 0。本目录只归档文本、精简 JSON、哈希及独立脚本；ELF、大 trace 和工具链保留在 build。上轮拒收报告作为历史证据一起归档，不因修复而覆盖。

下一批按 [P2 任务单](../../u380_vp/docs/20_V098_P2_RESUME_LATENCY_TASKS.md)从合入后的最新 master 切 `codex/v098-resume-latency`，先测 `RSP_READY→N22 resume` 并校准，再给 UL/失效重取异步覆盖设计。P2 实现尚未启动。
