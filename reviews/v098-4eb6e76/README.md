# DW P0 完成水位修复：Windows 验收通过并合入

2026-12-16。固定目标 **`4eb6e762df6a3f9c743d48b3c6fb753d60726802`**，Windows + Andes GCC 14.2.0、RV32EMAC/ILP32E、200 MHz、strict-align、SystemC 3.0.2。相对已审查 `d208df5` 的固件与探针补丁重新验证。

**上轮 P1 完成水位缺陷与 P2 探针校验已闭环；本轮未发现新的阻断问题。全量 24/24、Stage 3 2,234/2,234、两份旧独立复现、永久 8 项与额外 1,170 项完成矩阵全部通过。** 按用户既定合入安排，开发分支通过合并提交 **`0c6840e`** 纳入 master；后续提交仅新增验收证据与 P1 交接任务，未开始 CMDQ 优化。

## 1. 缺陷闭环与独立守卫

| 检查 | 本机结果 |
| --- | --- |
| [上轮 completion_probe](../v098-843d07d/completion_probe.py) | **退出 0**：`after_reap=100 allocated=101 old_completed=100 new_wait_calls=1 ok=1` |
| [上轮 submit_probe](../v098-843d07d/submit_probe.py) | **退出 0**：`submitted=3 done_before_wait=2 hardware_busy_mask=1 wait_calls=1 ok=1` |
| 永久 `n22_dw_completion_guard.py` | **8/8 PASS**，已从 Suite 24 正式入口执行 |
| [独立水位矩阵](watermark_matrix.py) | **1,170/1,170 PASS**：所有非空 active/done 子集、同/不同 seq、无/有 staged、三档基点含 u32 回绕，按独立 pending 最小序号/实际完成最大序号计算预期 |
| [探针失败返回码检查](profiler_exit_probe.py) | **3/3 PASS**：正常校准返回 0、G7 拒绝返回 1、仅非性能 JSON 字段变化也返回 1 |
| 真 VP 探针 ON/OFF | O2/Os 完整产品结果 JSON 相同，`full_json_identical=True`、`zero_perturbation=True`，成本脚本退出 0 |

收割路径现在只依据实际完成通道与仍 pending 的最早 seq 更新水位；未 kick 的已分配序号不会因 active 空而被当作完成。同 seq 多 run 在先前 run 已完成时重新阻止等待跳过；Ch0/Ch3 特殊等待不再只等一个通道就返回。

native 提取测试使用 mock MMIO，用于证明软件边界，不代替物理 DMA 测试。永久第 8 项检查的 LLI busy 条件也不应扩大解释成全部描述符内存写入均受动态监控；本次另外保留真实 VP 的错误、暂存、满压与慢 DMA 字节/顺序检查。

## 2. 全量、故障及资源

| 检查 | 本机结果 |
| --- | --- |
| `test/run_all.py` | **24/24 PASS，退出 0**，全部双优化、原门禁不变 |
| `v098_stage3_eval.py --self-test` | PASS |
| Stage 3 全矩阵 | **2,234/2,234 PASS，退出 0**；9 组、38 用例、210 运行 |
| 独立 DW 故障 / 租约 / 暂存完整身份 | **112/112、6/6、48/48 PASS** |
| 独立 16-context 压力 | dedup **18/18**、unique **18/18 PASS**，三 profile / 双优化 / 三模式逐字节 |
| 独立慢 DMA 旧/新 ELF | **32/32 PASS**，双优化 × ASYNC/HW_SG × 20/50/100/200 MB/s × 旧/新；每次 96 帧字节/线序/生命周期正确 |
| Gate G7 | O2 ILM span **62,900 / 65,536 B**（较 master 基线 **-308 B**，剩 **2,636 B**）；Os **38,384 B（-328 B）** |
| DLM / 栈 | 静态 **14,644 B（-32 B）**，stack_headroom **9,920 B（+32 B）** |

标准 Suite 24 实测：

| 用例 | O2 | Os | 原门禁 |
| --- | --- | --- | --- |
| DW T4_297B_125us | **250.53 Mbps** | **224.45 Mbps** | ≥250 / ≥200 |
| DW T4_256f_miss | **137.85 Mbps** | **115.86 Mbps** | ≥120 / ≥100 |

O2 T4 ASYNC 仅高于门限 **0.53 Mbps**，是下一批必须关注的非退化角点。接受本次是因为规定的门禁通过，不代表已有宽裕性能余量。

证据：[全量日志](evidence/windows.log)、[Stage 3 摘要](evidence/stage3-summary.json)、[Stage 3 日志](evidence/stage3.log)、[探针成本/G7](evidence/cost.json)、[完成矩阵](evidence/watermark-matrix.json)、[探针负向返回](evidence/profiler-exit.json)、[故障](evidence/fault.json)、[租约](evidence/lease.json)、[身份](evidence/identity.json)、[dedup](evidence/dedup-pressure.json)、[unique](evidence/unique-pressure.json)、[慢 DMA](evidence/slow-dma.json)。

## 3. Andes 同输入收益与残余角点

旧基线为已验收 `master@51db2aa` 产品 ELF，本轮重新用当前 VP 执行四个代表场景，与新 ELF 共用同一 Stage 3 输入。两个版本的 ELF 与 VP 哈希均持久化；未改输入或切换 DMA 模式。

| 场景 / 优化 | `cmdq_dw - cmdq` DMA 周期差额下降 | DW 总周期下降 | DW 出口 Mbps（旧 → 新） |
| --- | --- | --- | --- |
| 100 ms 256 流 / O2 | **39.9%** | **8.7%** | 221.953 → **243.124** |
| 100 ms 256 流 / Os | **41.7%** | **9.9%** | 189.232 → **209.940** |
| 短突发 256 流 / O2 | **24.3%** | **3.9%** | 148.212 → **154.259** |
| 短突发 256 流 / Os | **30.2%** | **4.1%** | 125.787 → **131.174** |
| 512 流 / O2 | **27.7%** | **4.4%** | 146.031 → **152.789** |
| 512 流 / Os | **30.9%** | **4.5%** | 124.881 → **130.679** |

100 ms O2 Q1..Q4 DL P99 为 **2615.6 / 293.6 / 293.3 / 293.3 µs**；Os 为 **4641.1 / 5787.5 / 6930.5 / 8069.5 µs**，Os 仍有持续积压。不能将 O2 后三分位平坦外推成该输入总供给全部可持续。

Stage 3 T4 ASYNC O2/Os 从 **255.085/228.945** 降至 **250.432/225.040 Mbps**；DMA 周期差额反增约 17.6%/36.3%，总周期约增 1.9%/1.8%。HW_SG 长窗主要目标达成，但短突发 O2 的差额降幅略低于 25%、多个短窗总周期降幅低于 5% 的争取目标，均如实保留。上述是 Stage 3 自己的输入，与标准 Suite 24 的门限行分列。

P2 残差字段现明确标为 `dma_non_spin_est_cyc_per_frame` 并附估计说明；兼容旧字段不再意味着可以把该残差当作精确纯计算。完整 JSON 校准与 G7 已有非零失败合约，独立负向检查确认有效。

## 4. 下一批交接

按[CMDQ P1 任务单](../../u380_vp/docs/17_V098_P1_CMDQ_OPT_TASKS.md)从最新 master 新切分支：先测量上下文/发布/收割成本，再精简重复操作并审慎评估批量 doorbell/RSP_CONS；保持 miss/hit 流水、独立出口前进、同流保序和 arm/fence/recheck/WFI。首批不做队列扩容、ABI 改动或 UL 全异步迁移。

本目录保留可返回非零的独立脚本与精简文本证据，不含 ELF/大 trace。完整 Stage 3 摘要省略逐项通过门禁与命令，保留全部 210 行、门禁总数/失败列表及原 JSON SHA-256。检出无 tracked 修改；metadata 的 dirty=true 来自历史日志和默认 trace 等未跟踪文件。合并没有修改已测固件/模型。
