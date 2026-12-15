# 03a32b6 Windows阶段验收通过并合入master

2026-12-15。固定验收提交 **`03a32b610f857e6c13e5c19428b0ed3592d5bac4`**，范围fb5fbfd..03a32b6。Windows + Andes GCC 14.2.0 / RV32EMAC / ILP32E / 200 MHz，原始源码、标准strict-align，独立检出无tracked修改。

**22/22全量通过，上轮3项P1与1项P2闭环；新增48项暂存身份/静态规则交叉用例全部通过。本轮范围内未发现阻塞合并的问题。** 按此前统一回master的要求，已合并至 **`ab676927402169bb26434071d5b331bb527b3a6a`**。合并后firmware/include/src/scripts/tools/test及架构文档与03a32b6逐路径比较一致；审查材料单独提交，未重写实现或调整门禁。

## 1. 上轮问题验收

| 问题 | 独立复验结果 |
| --- | --- |
| P1-1 暂存流驱逐未生效 | 原[staged_evict.py](../v098-fb5fbfd/staged_evict.py) **6/6 PASS，退出0**；控制事件已处理，暂存101/102/103返回PUNT_ENTRY(15)，仅先完成的SDIO和USB两帧转发 |
| P1-2 原生DW错误位 | 原[dw_contract.cpp](../v098-fb5fbfd/dw_contract.cpp) lli模式退出0；macro=8192、reaped=1、status=LLI_ERR、in_flight=0。SystemC无效LLI状态=8192，无bit14与DMA_TRF |
| P1-3 RESET等待超时 | 同一独立脚本reset模式退出0；rc=-4、reset=1、chen=1、cfg=0、in_flight=1，保留旧账本 |
| P2-1 架构说明范围 | 文档已区分拟议16KB ROM+32KB ILM+32KB DLM与当前64KiB ILM/64KiB DLM；明确组件固件、SDIO产品固件和mixed/wrap测量范围 |

DW reset/disable/abort/invalid四项SystemC检查全部退出0；changed_before=changed_after=0。合约测试为主机执行inline驱动逻辑，SystemC为模型测试，本轮不包含实际硅片运行。证据：[dw_results.json](evidence/dw_results.json)。

## 2. 新增48项身份与静态规则矩阵

脚本：[staged_identity.py](staged_identity.py)。O2/Os × sync/async/hw_sg × 下列8种场景，**48/48 PASS、退出0**：

| 场景 | 断言 |
| --- | --- |
| 同idx替换remote_ip | 旧暂存帧返回PUNT_ENTRY(15)，不使用新流身份放行旧改写包 |
| 同idx替换lan_port | 同上 |
| 同idx修改port_gen | 旧暂存帧返回PUNT_PORT_GEN(12) |
| full_cache_inv，流身份未变 | 恢复转发，出口字节不变 |
| 静态规则删除 | 旧暂存帧返回PUNT_ENTRY(15) |
| 静态规则映射lan_port改变 | 同上，不按旧目标转发 |
| 原规则不变，添加另一规则 | 原暂存帧继续正常转发 |
| 同set两流，驱逐其中一流 | 仅受影响帧PUNT；兄弟流保持action=7，继续转发 |

每项同时断言控制事件确已处理、逐帧完成数、转发数、sim_done/lifecycle、出口L3字节集合与独立DNAT预期完全一致。结果：[staged_identity.json](evidence/staged_identity.json)。这是有界场景交叉验证，不表示穷举所有并发时序。

## 3. 全量与历史回归

| 检查 | 本机结果 |
| --- | --- |
| `python test/run_all.py` | **22/22 PASS，进程退出0**，含-O2/-Os |
| 上轮暂存DMA故障 | **112/112 PASS**，无坏包成功输出或缺失逐帧完成 |
| 上轮租约失效 | **6/6 PASS** |
| 原mixed/wrap | **12/12 PASS**；mixed USB P99=55.26–66.26 µs、源槽等待0；176帧wrap全部字节一致，USB P99=1.34–1.72 ms、源槽等待196.2–302.4 µs |
| 原独立失效顺序矩阵 | **24/24 PASS**，三出口×两优化×四时序 |
| Suite16 T4_297B_125us | **269.61 Mbps ≥250 Mbps**；DL P99=456.3 µs、P99.9=477.9 µs，仍属CPU-bound |
| Suite18C | Staged-Evict 6/6；G7 ILM O2=38268 B、Os=23208 B /65536 B；stack_headroom=10496 B |
| Suite19B | O2 T1=286.75 Mbps / P99=653.1 µs；Os=286.76 Mbps /652.9 µs；阶段守恒、TAIL-WFI、INV-ORDER=12/12+sibling通过 |
| Suite21 | 两优化Q1/Q2/Q6/Q7及HOL通过；具体时序见完整日志 |
| Suite22 | C11/C++17 BIT13/RESET_TO通过；O2 prep/kick/reap=100/95/73 cyc，Os=151/93/80 cyc；unaligned6/6、错误隔离、abort静止、IRQ通过 |
| `git diff --check` | PASS |

[完整Windows日志](evidence/windows.log)、[元数据/ELF与VP哈希](evidence/metadata.json)、[故障](evidence/fault_safety.json)、[租约](evidence/lease_safety.json)、[mixed/wrap](evidence/sdio_wait.json)、[24项顺序](evidence/control_order.json)、[原6项驱逐](evidence/staged_evict.json)。

## 4. 从哪里继续

V0.9.8步骤1–4当前交付作为阶段基线合并，**不等同于统一产品数据面已切换异步CMD/RSP和原生DW**。Suite20/21/22分别验证队列、包上下文流水和DW组件；n22_sdio_fw仍保留同步dma1_read_entry及旧DMA2后端。这一范围已在架构文档中澄清。

后续从最新origin/master起步，按[任务书步骤5](../../u380_vp/docs/11_V098_IMPLEMENTATION_PLAN.md)继续：

1. 先在SDIO产品固件接入已验证的固定包上下文与CMD/RSP状态机，保留旧DMA2后端做同流量对照；在真实USB/SDIO混合流量证明A miss等待期间B/C hit先完成。
2. 再接入原生DW后端，保持旧后端作为回归对照；验收逐出口错误隔离、物理静止、owner/源槽/LLI闭环和完成至恢复时延。
3. 用同一输入完成T1–T4、cache压力、PUNT cap1/4/32、持续负载与队列深度扫描，归因吞吐与P99/P99.9；2 µs协作目标需单独测量，不能从组件PASS推定达成。

ROM分段、Patch表与32KiB DLM仍是独立待实现目标；先冻结真实布局再做链接与预算验收。不要同时把产品流水接入与新内存布局合成一个难以定位回归的大补丁。

## 5. 复跑

在03a32b6检出中运行全量（cwd为u380_vp）。独立编译入口沿用上库脚本：

```sh
python ../reviews/v097-daa4c6a/repro/run.py --repo-root "$REPO_ROOT" --out-dir "$OUT/independent" --skip-build --steps compile
python ../reviews/v098-fb5fbfd/staged_evict.py --artifacts "$OUT/independent" --out-dir "$OUT/evict" --case evict
python ../reviews/v098-03a32b6/staged_identity.py --artifacts "$OUT/independent" --out-dir "$OUT/identity"
python ../reviews/v098-392f131/wait_safety.py --artifacts "$OUT/independent" --out-dir "$OUT/fault" --case fault
python ../reviews/v098-392f131/wait_safety.py --artifacts "$OUT/independent" --out-dir "$OUT/lease" --case lease
```

脚本也可从另一个最新master检出用绝对路径调用；cwd必须指向被测u380_vp，先由全量构建正确VP。DW独立脚本和编译方式沿用[上轮报告](../v098-fb5fbfd/README.md#6-复现入口与下一步)，本次应全部退出0。

本目录只保存文本证据，不上传ELF或大trace；[SHA256SUMS](SHA256SUMS)按提交的LF字节覆盖除manifest自身以外的全部文件。代码合并无冲突且与已测提交一致，合并后的文档提交没有重复运行同一实现的全量测试。
