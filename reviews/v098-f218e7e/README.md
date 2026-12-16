# P1 CMDQ 高 miss 优化：Windows + Andes 复审未通过

2026-12-16。目标 `f218e7e5e309777076b7d89c2e4e00e0abec8505`，分支 `origin/codex/v098-cmdq-miss-opt`；基线 `master@ff03a80`。**保留高 miss 优化收益，但当前版本有两项阻断，暂不合入 master，不启动 P2。**

本次接续中断的审查，复用已冻结 VP、双优化 ELF 和完整验收产物，再次运行两份独立 A/B 复现及永久守卫。原始完整回归不是本轮重新跑过；其日志和哈希已归档。所有新复现均使用同一 VP、同一输入与原门限，未修改生产源码或默认 DMA 模式。

## 1. [P1] Os 资源压力场景未闭合，出现重复 owner 释放及遗留确认

Stage 3 原有 `res_inflight_1` / `res_inflight_16`、`natacc_cmdq_dw -Os` 两项失败。独立脚本 [resource_lifecycle.py](resource_lifecycle.py) 在同一 VP 上交替运行旧/新 ELF，各执行两次 60 ms 和一次 120 ms；本轮接续再次执行，结果与中断前完全一致。

| 场景 | 旧基线（每次） | 新版本（每次） |
| --- | --- | --- |
| `res_inflight_1` | exit=0，sim_done/lifecycle=True，引用下溢=0 | exit=1，sim_done/lifecycle=False，owner_err=True，引用下溢=1 |
| `res_inflight_16` | exit=0，sim_done/lifecycle=True，引用下溢=0 | exit=1，sim_done/lifecycle=False，ul_count_ok=False |

`inflight=1` 中 `(owner_id=3, generation=3)` 释放记录出现 **2 次**，`fw_owner_releases=36`（基线 34）。SDIO Stage 1/2 均为 128 帧，而确认 Stage 3 只有 **126 帧**，结束时仍有 **2 帧** inflight。`inflight=16` 的确认只有 **123/128 帧**，仍有 **5 帧** inflight。两者 `dl_count_ok=True`、DL 已转发 256 帧、CMDQ inflight=0；不能以转发完成代替所有权和信用闭环。延长窗口没有消除问题。

证据：[接续复现摘要](evidence/resource-repeat.json)、[中断前复现摘要](evidence/resource-repeat-before-resume.json)、[资源细节](evidence/resource-details.json)、[全部失败门禁](evidence/failed-gates.json)。

排查入口为生产固件 `post_owner_rel()`、`step_ul_aggregate()`、`drain_ul_step_if_ready()` 与 DL drain/SDIO 确认交接。`post_owner_rel()` 的零引用分支仍可发布释放记录，现有结果证明发生了重复释放，但**尚未证明是哪条调度路径导致，也不能直接归因于新增位图**。修复应追到首次重复消费/释放或确认身份丢失；仅吞掉下溢计数或忽略重复完成不能满足验收。

修复验收须保持原输入、双优化和三 profile，并检查：每个 owner/generation 恰好一次释放，UL 计数一致，SDIO 三阶段帧数闭合，最终信用/hostid/owner/槽位全部回收，`sim_done/lifecycle_ok=True`。将独立复现加入永久覆盖。

## 2. [P1] Andes O2 的 DW T4 ASYNC 低于原 250 Mbps 硬门禁

标准 `test/run_all.py` 在 Suite 24 失败：`DW-T5-O2 T4_297B_125us` 为 **248.31 Mbps < 250**，退出 1。完整日志见 [windows.log](evidence/windows.log)，未获得 24/24 全通过。

Stage 3 的同类输入与标准 Suite 24 分列；固定同一 VP 后，用 [perf_gate.py](perf_gate.py) 交替运行旧/新 ELF，各优化等级重复三次，接续本轮再跑一次完整矩阵：

| 优化 | Stage 3 旧基线 | Stage 3 新版本 | 门禁 |
| --- | --- | --- | --- |
| O2 | 250.432340 Mbps（三次一致） | **249.179263 Mbps（三次一致）** | ≥250，失败 |
| Os | 225.039755 Mbps（三次一致） | 227.032353 Mbps（三次一致） | ≥200，通过 |

证据：[接续复现摘要](evidence/perf-repeat.json)、[中断前复现摘要](evidence/perf-repeat-before-resume.json)。这是相同模拟输入的确定性回退，不是把 Linux GCC 的 253.41 Mbps 与 Andes 直接作差。需要修复或选择性回退实际导致 ASYNC 退化的改动；原门限、输入和 DMA 模式保持不变。

## 3. 通过项及实际收益

| 检查 | 本机结果 |
| --- | --- |
| Stage 3 全矩阵（固定 VP） | **2226/2234 PASS**，210 次运行；8 个失败门禁来自上述 3 个运行 |
| 标准全量回归 | 前 23 组完成；第 24 组 T4 O2 门禁失败，未完成全套验收 |
| CMDQ 永久守卫 | 接续复跑 **9/9 PASS** |
| DW 完成水位永久守卫 | 接续复跑 **8/8 PASS** |
| Stage 3 self-test | 接续复跑 PASS：拒绝字节翻转、丢包、同流乱序及错误恢复 |
| 独立 DW 故障 / 租约 / 完整身份 | **112/112、6/6、48/48 PASS** |
| 16-context dedup / unique 压力 | **18/18、18/18 PASS** |
| 裁剪头部额外验证 | **18/18 PASS**，三 profile × 双优化 × 三 DMA 模式，每次 24 帧逐字节；包含不同长度与 IP 选项 |
| CMDQ 探针 ON/OFF | O2/Os 完整结果 JSON 相同，zero_perturbation=True |

同一 Andes 工具链、同一 VP、同一场景的高 miss A/B：

| 场景 | 优化 | Profile | NAT+SCHED 降幅 | 总周期降幅 | 实际 Mbps（旧 → 新） |
| --- | --- | --- | --- | --- | --- |
| t4_256f_miss | O2 | cmdq | 17.15% | 13.02% | 170.541 → 195.752 |
| t4_256f_miss | O2 | cmdq_dw | 17.49% | 12.11% | 154.259 → 175.348 |
| t4_256f_miss | Os | cmdq | 20.18% | 14.49% | 142.622 → 166.613 |
| t4_256f_miss | Os | cmdq_dw | 20.59% | 13.40% | 131.174 → 151.306 |
| cache_scale_512f | O2 | cmdq | 20.34% | 15.87% | 173.868 → 206.404 |
| cache_scale_512f | O2 | cmdq_dw | 20.32% | 14.20% | 152.789 → 177.896 |
| cache_scale_512f | Os | cmdq | 22.55% | 16.70% | 146.308 → 175.435 |
| cache_scale_512f | Os | cmdq_dw | 22.54% | 14.94% | 130.679 → 153.497 |

收益达到代表性高 miss 软目标，但不能抵消资源正确性和 T4 ASYNC 硬门禁。数值取自 [A/B 摘要](evidence/ab.json)；成本阶段字段按现有测量口径解释，不当作独立净指令周期。

Gate G7 通过，但 Andes 内存变化与 Linux 报告不同：O2 ILM **62,948 B**（基线 62,900，**+48 B**，剩 **2,588 B**）；Os **38,608 B**（基线 38,384，+224 B）。DLM 静态 **14,656 B**（基线 14,644，**+12 B**），静态栈余量 **9,920 B**。详见 [G7 与校准](evidence/g7-calibration.json)。应按任务单单列增长原因，不能沿用 Linux 的“无增长”结论。

## 4. 复跑与交接

源码在独立 checkout `C:/Users/Administrator/AppData/Local/Temp/nat-c842320`，HEAD 固定为 `f218e7e`，已确认 tracked source 无改动。原有默认 trace/boot 日志等 untracked 文件不参与构建。本机 master 仍为 `ff03a80`；本次仅整理审查目录。

环境：Windows 11 / Python 3.12.10 / Andes GCC 14.2.0 / RV32EMAC、ILP32E、strict-align / SystemC 3.0.2。基线 ELF 来自已验收 `4eb6e76`，已核对该提交与 `ff03a80` 的 firmware/include/src/scripts/test 源码完全相同。基线成本 JSON 的 `git_rev=f218e7e` 是运行工具所在 checkout 的版本，**不代表基线 ELF 源码版本**；身份以独立验收记录及 [metadata.json](evidence/metadata.json) 内的源/ELF 哈希为准。

在目标源码 checkout 执行（本机产物路径；ELF/VP 不入库）：

```powershell
$review = 'D:/bw/docs/nat_acc/reviews/v098-f218e7e'
$build = 'D:/bw/docs/nat_acc/u380_vp/build/review-f218e7e'
$base = 'D:/bw/docs/nat_acc/u380_vp/build/review-4eb6e76/independent'
py -3.12 "$review/perf_gate.py" --repo-root . --vp-bin "$build/u380_vp-frozen.exe" --base-artifacts $base --new-artifacts "$build/independent" --out-dir "$build/repro-perf"
py -3.12 "$review/resource_lifecycle.py" --repo-root . --vp-bin "$build/u380_vp-frozen.exe" --base-artifacts $base --new-artifacts "$build/independent" --out-dir "$build/repro-resource"
```

当前两份复现脚本预期均**退出 1**，表示待审版本仍有失败；修复后应在同输入和门限下退出 0。固定 VP SHA-256：`10d66e4df19b1bb5110b97084ac3b63a1f09665202c29f782b16679a19b861ef`。

修复顺序：先闭环 owner/SDIO 确认生命周期，再恢复 O2 ASYNC 门禁；保留高 miss 收益，补永久回归并更新报告。完成双优化全 24 组、Stage 3 全矩阵和独立复现后再申请合入，随后才交接 P2 恢复时延测量。本轮不修改设计方向、不放宽原验收标准。

归档包含精简 JSON、文本日志、独立脚本和 SHA256SUMS；大 trace、ELF、工具链保留在 build。首次 Stage 3 曾因构建与评测重叠导致 WinError 32，中断产物未作为完整矩阵证据；本报告采用随后固定 VP 完整跑出的 `stage3-frozen`。
