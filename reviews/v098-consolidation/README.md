# V0.9.8 两分支合并验收与下一阶段入口

2026-12-16。按用户要求，将两条已修复分支合回 master：

| 分支 | 纳入提交 | 合并提交 |
| --- | --- | --- |
| `codex/cache-probation-aging` | `5fe1090`，含 Gemini `b293f65` 有界老化与 GPT 配置/回归补充 | `a1e4863` |
| `feat/v098-stage3-evaluation` | `a4fb2bf`，含 Stage 3 三项 P1 与参数校验等修复 | `a96f575` |

两次合并均无冲突。验证固定在组合实现 **`a96f575953708aaf953f41fa8bb977886a80dacf`**；随后的改动仅为本验收证据与下一阶段任务单。旧分支未删除，历史 review 保留，不改写原审查结论。

## Windows + Andes GCC 14.2.0 组合验证

| 项目 | 结果 |
| --- | --- |
| Stage 3 全矩阵 | **2,234/2,234 PASS，退出 0**；9 组、38 个唯一用例、210 次三 profile / 双优化运行 |
| 评测器内置负向自检 | PASS，载荷翻转、丢帧、同流乱序及损坏恢复均被拒绝 |
| 独立旧审查 mutation 脚本 | T2、HW_SG parity、DMA2 故障恢复三场景全部通过拒收检查；共 8 个实际输出篡改运行均被评测器以非零拒绝 |
| 独立供给统计审计 | **38/38 PASS**，UL/DL 数量与 L3 字节符合输入解码 |
| CLI 拒收 | **7/7 PASS**，未知 profile/opt/group/case、空 profile、无交集和 profile 不适用交集均返回 2 |
| 固件/模型一致性 | 与已验收 `53da246` 的 firmware/include/src 完全一致；复用同一套 Andes ELF 与 VP，哈希持久化 |
| 原标准回归 | 该实现此前已 **24/24 PASS**；后加缓存守卫的 Suite 23/24 已分别完整 PASS。本次没有重复执行相同固件的全 24 组，重新执行的是新增 Stage 3 合并矩阵与独立拒收审计 |

标准回归与缓存稳定/切换证据见[缓存验收](../v098-cache-aging/README.md)。其结论继续成立：stable 90/90、总 DMA1=63；shift target 288/300、cmdq/cmdq_dw 295/300；Andes O2 ILM span **63,208 B**，剩 **2,328 B**；DLM 静态 14,676 B，stack_headroom 9,888 B。

### 组合 Stage 3 的 DW 代表角点

| 场景 | O2 吞吐 | Os 吞吐 | 结论 |
| --- | --- | --- | --- |
| T4_297B_125us | **255.085 Mbps** | **228.945 Mbps** | 均通过原 250/200 门禁 |
| T4_256f_miss | **148.212 Mbps** | **125.787 Mbps** | 均通过原 120/100 门禁 |
| T4 256 流 100 ms 超载 | 221.953 Mbps | 189.232 Mbps | 供给约 330 Mbps，仍有积压；Os 出口/输入跨度比 1.744x，作为后续优化角点保留 |

这些值来自 Stage 3 的固定输入，与标准 Suite 24 输入/模式的吞吐值分列，不能交叉拼成一组 A/B。原报告保留其 Linux/旧缓存基线；本次组合结果见 [CSV](evidence/stage3-summary.csv)、[生成报告](evidence/stage3-report.md)、[精简 JSON](evidence/stage3-summary.json) 和[运行日志](evidence/stage3.log)。精简 JSON 保留全部 210 行、门禁总数及失败列表，省略重复命令和逐项通过门禁；原完整 JSON 的 SHA-256 已记录。

复用 ELF 源码来自 `53da246`，产品源与组合实现相同，完整 ELF/VP 哈希见 Stage 3 metadata 和[缓存 metadata](../v098-cache-aging/evidence/metadata.json)。检出目录 `dirty=true` 仅来自遗留启动日志和默认 trace 等未跟踪文件；已检查没有 tracked 修改，未删除这些文件。没有将 ELF 或大 trace 上库。

独立证据：[输入审计](evidence/offered.json)、[mutation](evidence/mutation-summary.json)、[CLI](evidence/cli.json)、[执行记录](evidence/metadata.json)。

## 下一阶段交接

从包含本报告的最新 master 切出新分支。首批按[下一阶段任务单](../../u380_vp/docs/14_V098_POST_STAGE3_OPTIMIZATION.md)执行：

1. 先冻结同流量基线，细分 DW HW_SG 的 descriptor / MMIO / poll / reap 成本。
2. 精简实际冗余操作，争取 DMA 周期差额下降 ≥25%、总 cycles/frame 下降 ≥5%；原性能与安全硬门禁保持。
3. 首批验收合入后，再开 CMDQ 高 miss 状态机优化；精确 N22 恢复探针及 UL 异步化另行交付。

本次只合并并发布任务清单，未提前修改下一阶段固件实现。
