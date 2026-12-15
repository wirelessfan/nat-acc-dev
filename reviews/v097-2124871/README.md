# 2124871 Windows 验收通过

后续执行状态：V0.9.7已于master@a54ce3e合并。下一阶段从 [V0.9.8开发任务书](../../u380_vp/docs/11_V098_IMPLEMENTATION_PLAN.md) 开始；下文保留本次验收时的结果与边界。

2026-12-15。目标提交 [2124871e07a47deec1ceeeb2b479ddcd92c77d6b](https://github.com/wirelessfan/nat-acc-dev/commit/2124871)，增量 278a26c..2124871。Windows + Andes GCC 14.2.0，Python 3.12.10，RV32EMAC / ILP32E / 200 MHz，使用原始源码和标准 strict-align 参数，无诊断覆盖。

**结论：本轮 V0.9.7 验收通过，上轮 P1 控制失效顺序与 P2 参数问题均闭环。未发现本轮新增合并阻塞问题，可合并开发分支。**

本次只上传验收记录，未把 feat/v097-n22-rtc-sched 合入 master。历史复审的失败结论适用于相应旧提交，不代表当前2124871仍失败。

## 实际运行结果

| 检查 | Windows 结果 |
| --- | --- |
| python test/run_all.py | **19/19 PASS**，退出码0 |
| 上库统一独立流程 compile/edges/instructions/perf/hol/assert | **PASS**，未解决检查项0，退出码0 |
| repro_control.py：三出口 × O2/Os × 四入包时序 | **24/24 PASS**，退出码0 |
| 19B 兄弟流精准失效守卫 | O2/Os 均通过；目标流PUNT_ENTRY(15)，兄弟流保持DL_CACHE_HIT(7) |
| 19B 400 µs确认延迟守卫 | O2/Os 均61次stalls，信用等待均超过5000 µs |
| mixed USB/SDIO T2 × O2/Os × bg0/bg2000 | 六阶段误差绝对值 <2e-12 µs，满足原门禁 |
| T4 297 B / 125 µs / DMA2 async | **254.256068 Mbps ≥250 Mbps**，DL P99约419.05 µs |
| .su clone查找 | O2/Os激活器均32 B，未缺失 |
| diff --check | PASS |

标准项目全量保留全部既有吞吐和时延门限，没有降低门限以获取通过。

## P1：控制失效顺序闭环

审查确认两层保护均已加入：

- IRQ投递、主循环轮询和DL尾部再投递，在失效待处理时优先安排HIGH_REAP。
- 已在ready中的DL任务仍会在处理前检查失效；帧级cache查表前、MED_UL锁内以及信用等待泵送UL前也有失效检查点。
- drain_ctrl_inv_ring保持noinline，静态栈估算加入相应调用帧。

独立原用例原封不动重跑，三出口为Pure L3、USB RNDIS、SDIO；delta为0/0.1/0.5/1.0 µs。

| 用例阶段 | 24项均满足的结果 |
| --- | --- |
| 第一包预热 | DL_DMA_HIT(6) |
| 第二包cache命中 | DL_CACHE_HIT(7) |
| flow_evict后第三包 | PUNT_ENTRY(15) |
| 实际出口转发数 | 2帧 |
| 已处理失效数 | 1项 |

相较278a26c的15/24失败，本轮0/24失败。完整矩阵见 [control_matrix.json](evidence/control_matrix.json)。项目19B另外验证未受影响兄弟流仍命中，避免通过全cache清空掩盖问题。

## P2：400 µs参数与等待角点闭环

项目19B现在使用模型识别的sdio_cfm_us=400.0，并检查信用等待和stalls。Windows实测：

| 优化 | 确认延迟 | stalls | 固件信用等待 | CPU余量 |
| --- | ---: | ---: | ---: | ---: |
| O2 | 400 µs | 61 | 12662.52 µs | 85.86% |
| Os | 400 µs | 61 | 12523.79 µs | 82.70% |

[guard_key.json](evidence/guard_key.json)保留独立“错误键/正确键”对照。脚本有意生成错误键是定位对照；项目19B已使用正确键。

## 共享栈与忙闲计量

全量19B产品场景的运行水位：

| 优化 | T1/T2/T3最大实测水位 | 当前静态公式边界 |
| --- | ---: | ---: |
| O2 | 1484 B | 1836 B |
| Os | 1488 B | 1840 B |

19A的C ISR最大嵌套深度为1，任务抢占深度和VP trap深度为3，64次WFI竞态注入全部处理。当前构建与运行结果通过栈门禁，不代表任意未来调用图的形式化最坏栈证明。

独立尾部WFI用例O2的busy为294.606660 µs，测得休眠959.149150 µs，二者之和小于2000.890000 µs的CPU窗口。休眠未再与busy重叠计费。

## 仍保留的版本能力边界

按既定范围，SDIO缺信用或槽位不足时的同步等待，仍会阻塞其他DL业务，延期到V0.9.8固定包上下文与异步状态机改造。本轮独立HOL用例仍复现：

| 优化 | USB单独E2E | SDIO缺信用时USB E2E |
| --- | ---: | ---: |
| O2 | 21.759 µs | 3031.759 µs |
| Os | 24.259 µs | 3044.759 µs |

全部出口字节与生命周期正确。这是已约定遗留，不纳入本轮P1失效顺序问题，也没有宣称V0.9.7已完成真正的CMD/RSP流水线。

## 后续开发入口

1. 可将已验收的2124871调度器分支合入master，避免继续叠套开发分支。
2. V0.9.8从合并后的master出发，依据 [Spec 09](../../u380_vp/docs/09_N22_CMD_RSP_DMA_SPEC.md)。
3. 固定包上下文、CMD/RSP异步提交/完成分派、WAIT返回、忙时主动fetch与空闲IRQ_ARM/WFI是下一阶段主线。
4. cache替换/填充由数据任务单一写入；失效检查点和本轮24项矩阵继续保留。
5. DMA2按 [DW AXI DMA参考](../../u380_vp/reference/dw_axi_dmac_u380/README.md)适配，不将现有VP自定义16 B SG接口直接称为DW兼容。
6. 将已延期的跨出口HOL用例纳入V0.9.8等待让出验收。

不要回退严格对齐、阶段守恒、clone帧取数或放松性能门禁。

## 复验入口与证据

复现脚本无需再复制一份：

- [统一独立脚本入口](../v097-daa4c6a/repro/run.py)
- [24项失效矩阵](../v097-278a26c/repro_control.py)
- [确认参数对照](../v097-278a26c/repro_guard_key.py)

命令、目标checkout和输出目录参数见 [原交接说明](../v097-daa4c6a/README.md)。各提交使用独立输出目录，不混用旧ELF和结果。

[evidence/windows.log](evidence/windows.log)为本轮完整Windows日志；[metadata.json](evidence/metadata.json)记录提交和退出码；其余JSON为独立运行结果摘要。日志仅脱去本机路径，数值不变。SHA256.json按仓库LF文本字节计算。
