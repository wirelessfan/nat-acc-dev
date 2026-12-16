# DW P0 优化 Windows 复审：收益确认，完成序号存在一项阻断问题

2026-12-16。审查 `codex/v098-dw-hwsg-opt@d208df581bf1eb4afdabb29a9af94ca343bf250a`（固件实现 `843d07d`），相对 `master@51db2aa`。Windows 11、Andes GCC 14.2.0、RV32EMAC/ILP32E、strict-align、SystemC 3.0.2，真实产品固件。

**标准 24/24、Stage 3 2,234/2,234 及全部扩展数据面向量通过，周期与资源收益确认。但新增 P1：allocate-before-reap 场景提前推进 `done_seq`，新 DMA 尚在途时等待被跳过。建议先修复并增加守卫，再合入与启动 P1 CMDQ 优化。** 本轮仅将 review 材料上库，未合并产品代码。

## 通过的验证与收益

| 项目 | 本机结果 |
| --- | --- |
| `test/run_all.py` | **24/24 PASS，退出 0**，含双优化、三模式、缓存 stable/shift、控制失效、满上下文及 Q1 |
| Stage 3 self-test / 全矩阵 | PASS / **2,234/2,234 PASS**（9 组、38 用例、210 运行），退出 0 |
| 独立 DW 暂存故障 / 租约 / 完整身份 | **112/112、6/6、48/48 PASS**，旧 review 脚本只增加 `profile="natacc_cmdq_dw"` |
| 独立旧/新 ELF 慢 DMA 矩阵 | **32/32 PASS**，O2/Os × ASYNC/HW_SG × 20/50/100/200 MB/s × 旧/新，每次 96 帧逐字节及流内线序正确 |
| 默认关闭的成本探针 | 两优化下 ON/OFF 完整产品结果 JSON **逐字段相同**，不仅三个标量相同 |
| Gate G7 | PASS；DLM 静态 **14,644 B（-32）**，stack_headroom **9,920 B（+32）** |
| Andes O2 ILM span | **63,120 / 65,536 B**，较基线 63,208 减 **88 B**，剩 **2,416 B** |
| Andes Os ILM span | **38,272 B**，较基线 38,712 减 **440 B** |

O2 资源收益明显小于 Linux 所报 -928 B；后续应继续按 Andes 的真实 2,416 B 余量规划。

同 Stage 3 输入、同 VP，旧 ELF 为已验收 master 产品源码，新 ELF 为本轮独立编译产物。Windows A/B 摘要：

| 场景 / 优化 | DMA 周期差额下降 | DW 总 cycles/frame | DW 吞吐 Mbps |
| --- | --- | --- | --- |
| 100 ms 256 流 / O2 | **42.9%** | 2139.1 → **1937.1** | 221.953 → **245.069** |
| 100 ms 256 流 / Os | **43.2%** | 2509.3 → **2253.1** | 189.232 → **210.735** |
| 短突发 256 流 / O2 | **25.9%** | 3185.1 → 3055.6 | 148.212 → **154.451** |
| 短突发 256 流 / Os | **36.2%** | 3756.7 → 3572.8 | 125.787 → **132.230** |
| 512 流 / O2 | **25.6%** | 3234.9 → 3100.8 | 146.031 → **152.306** |
| 512 流 / Os | **29.3%** | 3786.1 → 3626.3 | 124.881 → **130.352** |

100 ms O2 Q1..Q4 DL P99 为 **2640.6 / 291.9 / 291.9 / 292.3 µs**；Os 为 **4537.2 / 5521.9 / 6505.1 / 7484.8 µs**，后者仍在增长。标准 Suite 24 DW T4_297B O2 **254.47≥250**、Os **228.65≥200 Mbps**，短 miss O2 **137.84≥120**、Os **116.46≥100 Mbps**。Stage 3 与 Suite 24 使用各自输入，数值分别保存，不交叉拼接。

证据：[全量](evidence/windows.log)、[Stage 3](evidence/stage3-summary.json)、[Stage 3 日志](evidence/stage3.log)、[A/B](evidence/ab.json)、[成本与 G7](evidence/cost.json)、[故障](evidence/fault.json)、[租约](evidence/lease.json)、[身份](evidence/identity.json)、[慢 DMA](evidence/slow-dma.json)、[环境/哈希](evidence/metadata.json)。Stage 3 JSON 为精简门禁版本，保留 210 行、总数与失败列表。检出目录无 tracked 修改；dirty 仅为历史日志与默认 trace 等未跟踪文件。未上库 ELF 或大 trace。

## P1：收割旧 DMA 时将尚未完成的新序号纳入 done_seq

位置：[reap_done_mask:768](https://github.com/wirelessfan/nat-acc-dev/blob/843d07d/u380_vp/firmware/n22_sdio_fw.c#L768)、[direct PF submit:1243](https://github.com/wirelessfan/nat-acc-dev/blob/843d07d/u380_vp/firmware/n22_sdio_fw.c#L1243)、[SG submit:1285](https://github.com/wirelessfan/nat-acc-dev/blob/843d07d/u380_vp/firmware/n22_sdio_fw.c#L1285)、[wait wrapper:1506](https://github.com/wirelessfan/nat-acc-dev/blob/843d07d/u380_vp/firmware/n22_sdio_fw.c#L1506)。

新快路径在收割后 `rem==0 && stg_cnt==0` 时执行 `dw->done_seq = g_dma2_submitted`。但提交函数在选择/等待通道**之前**已执行 `seq = ++g_dma2_submitted`。因此当前 `active_mask` 为空只表示旧硬件任务都收割，不表示刚分配的序号已完成。

完整可达调用次序：

1. `submit_pf_sg()` 提交 seq=1 到 Ch0；硬件完成，软件尚未收割。
2. 第二次提交 seq=2 到 Ch3；硬件完成，软件仍未收割。
3. 第三次先分配 seq=3，再调用 `wait_chan(0)`，同时收割两个旧通道。
4. `reap_done_mask()` 见无其他 active/staged，写 `done_seq=3`，但旧通道实际仅完成到 2。
5. 提交函数继续 kick seq=3，硬件处于 busy；`dma2_wait_seq(3)` 因 `3 <= done_seq` 直接返回，不进入物理等待。

[submit_probe.py](submit_probe.py)从被测源码提取实际 `submit_pf_sg`、`wait_chan`、`reap_done_mask`、尾部 kick 与 wait wrapper，连续调用三次真实提交函数，仅将 MMIO 替换为确定性寄存器模型：

```text
submitted=3 done_before_wait=3 hardware_busy_mask=1 wait_calls=0 ok=0
```

[completion_probe.py](completion_probe.py)进一步将旧新两份 completion 函数与 wait wrapper 放入相同最小情境，检查旧 N / 已分配 N+1：

```text
51db2aa: after_reap=100 allocated=101 old_completed=100 new_wait_calls=1 ok=1
843d07d: after_reap=101 allocated=101 old_completed=100 new_wait_calls=0 ok=0
```

旧测试退出 0，新测试均退出 1。这不是以构造的 `done_seq` 断言代替提交过程：第二个 probe 实际走了完整提交/收割/kick/wait 路径。该测试是 native 提取与 mock MMIO 证明，**不是**宣称已在本轮真实 VP 向量观察到坏包；32 项额外慢 DMA 流量仍全部正确。但现有消费者可能根据该完成序号跳过 scratch 保护或提前释放 RX 源槽，必须修正完成水位的不变式。

建议：以实际收割的通道完成序号及仍未完成的最早序号推进连续完成水位，显式区分“分配/提交”与“已完成”。可恢复已验证的保守计算再优化；若移动序号分配时点，必须同时覆盖一次 SG 调用拆成多个 tag/run、staged 未 kick、Ch0/Ch3 并发、序号回绕和错误完成，不能仅为 direct-PF 单点特殊处理。

新增守卫至少覆盖：old done/new allocated、同序号 SG 多 run、无活动/有 staged、单/多通道收割、等待不得跳过尚 busy 的请求，以及源槽/LLI 在物理完成前不得复用。完成此修复前，不建议合入或进入下一批 CMDQ 改造。

## P2：成本探针的“纯活跃计算”仍是启发式余项

`DwCostProfiler` 把相同 MMIO 地址、相同 PC、400 ns 内的连续读取归为 spin，其余 DMA phase 减去该数作为 `pure_active_dma_cyc_per_frame`。该规则未穷举多寄存器轮询、跨函数/被中断的等待；poll 统计也不按 DMA phase 独立累计。余项包括首次查询、MMIO、fence 和其他等待，不能称为精确纯计算。

建议把该字段改称“DMA phase 扣除识别到的轮询估计”，单列规则/未分类周期；若要发布精确互斥成本桶，需要按 PC/控制流和同窗口校准。脚本当前仅打印 `zero_perturbation` 与 G7 而不把其失败变为非零，建议加入硬失败条件，并把完整 JSON 行为一致作为校准。本机实际 ON/OFF 完整 JSON 相同，所以该问题没有否定本次总阶段周期与吞吐收益。

## 复跑与交接

在修复分支继续闭环，先跑两个独立 probe，保留现有性能收益后再执行原 24 组与 Stage 3；不要放宽门禁。以下命令中的 `REPO` 指向开发检出，`OUT` 为输出目录：

```powershell
python reviews/v098-843d07d/completion_probe.py --repo-root $REPO --out-dir "$OUT/completion"
python reviews/v098-843d07d/submit_probe.py --repo-root $REPO --out-dir "$OUT/submit"
python reviews/v098-843d07d/slow_dma.py --repo-root $REPO --base-artifacts $BASE_ELF_DIR --new-artifacts $NEW_ELF_DIR --out-dir "$OUT/slow"
```

当前前两项应退出 1，修复后应退出 0；第三项当前退出 0。故障/租约/身份脚本的 DW 适配版本保存在 evidence 内，需从被测 `u380_vp` 目录运行并传 `--artifacts` 与 `--out-dir`（fault/lease 另传 `--case`）。
