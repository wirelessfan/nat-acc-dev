# 1e38165 Stage3 Windows复审：标准全过，评测门禁与统计仍有3项P1

2026-12-16。固定目标 **`1e38165f5fb0ebe680994e2b6968abf3755adb1e`**，提交范围c55483c..1e38165（1aa21d3、e978bf7、1e38165）。Windows + Andes GCC14.2.0，RV32EMAC/ILP32E，200 MHz，独立检出原始源码。核对firmware/include/src/test/tools与c55483c逐路径完全一致。

**Windows Stage3 1,586/1,586 PASS，原24/24全量PASS；Stage3扩展验收发现3项P1：损坏输出仍被评测器接受、UL供给漏计、CPU/DMA重叠率算法失真。建议修正评测脚本及报告后再冻结Stage3。** 本轮没有发现或宣称新的固件坏包回归；暂不合并Stage3分支，master只发布审查材料，已验收产品基线不回退。

## 1. 已通过与实际覆盖

| 检查 | Windows + Andes结果 |
| --- | --- |
| 原Stage3入口，默认全部组 | **1,586/1,586 PASS，进程退出0** |
| 实际覆盖 | **9组、38个唯一case、210个profile/opt运行**；提交报告的“36用例”需更正 |
| 原`test/run_all.py` | **24/24 PASS，进程退出0** |
| 同流量执行 | 每case保存一个确定性scenario，三路使用同一ELF和scenario哈希；同源码已确认 |
| 固件/设备模型变更 | 无；本轮只有评测脚本和报告2个文件 |
| Gate G7 | O2 `.text`=63076 B，ILM span=63096 B/65536 B，按span剩**2440 B**；Os `.text`=38624 B、span=38644 B；DLM静态14676 B、stack_headroom9888 B |
| diff --check | PASS |

本机三路吞吐，target / cmdq / cmdq_dw，Mbps：

| 场景 | O2 | Os |
| --- | --- | --- |
| T1 delayed ACK | 326.061 / 326.047 / 325.953 | 325.980 / 325.980 / 325.859 |
| T2 mixed | 174.631 / 174.623 / 174.546 | 174.559 / 174.559 / 174.834 |
| T4 297B | 283.967 / 281.770 / **255.085** | 255.609 / 246.138 / **228.945** |
| T4 256流miss | 239.122 / 170.794 / **148.245** | 204.894 / 142.816 / **126.011** |
| 500ms T2 | 174.976 / 174.976 / 174.975 | 174.975 / 174.975 / 174.972 |

原门限保持不变，以上通过；三路长窗结果的性能事实可以保留，但下述统计/正确性结论必须修正。[原始Stage3摘要](evidence/stage3_summary.json)、[CSV](evidence/stage3_summary.csv)、[Stage3日志](evidence/stage3.log)、[24套件日志](evidence/windows.log)、[环境与哈希](evidence/metadata.json)。路径已替换为占位符，不含二进制或大trace。

## 2. P1-1：评测正确性门禁没有独立输入预期，损坏载荷仍返回成功

位置：[evaluate_run_gates:806](https://github.com/wirelessfan/nat-acc-dev/blob/1e38165/u380_vp/scripts/v098_stage3_eval.py#L806)、[三路数量/字节对拍:1213](https://github.com/wirelessfan/nat-acc-dev/blob/1e38165/u380_vp/scripts/v098_stage3_eval.py#L1213)、[故障校验:451](https://github.com/wirelessfan/nat-acc-dev/blob/1e38165/u380_vp/scripts/v098_stage3_eval.py#L451)。

- 普通场景只核对host自报ABI/排空/生命周期、错误数、后端启用与部分性能阈值；三路转发数相等不保证输出符合输入。
- DMA2三模式、同set冲突及两项Q1显式启用三路DL字节Counter对拍；即使三路都输出同一坏字节，互相比仍相等。多数正常/长窗/资源/PUNT场景没有输入导出的逐字节预期与实际线序断言。
- negative_faults只要求错误计数>=1、恢复frame204/205的action成功及封装可解码，没有核对成功出口/恢复批次的真实L3内容。合法封装内的坏payload可通过。该缺口也不应由旧Suite24的其他输入代为背书。
- Pure L3和UL字节未纳入此处`_decode_all_dl_l3`的USB/SDIO DL对拍；不能将该对拍写成全路径字节验证。

### 独立mutation检查：已知损坏结果必须被拒绝

[mutate_payload.py](mutate_payload.py)先运行**未修改的真实VP与ELF**，仅在评测器接收其JSON时，将一帧实际输出L3的最后一个载荷字节异或1；封装仍合法可解码，不动转发数、生命周期、时间、吞吐或其他字段。三个profile选择同一确定性L3包，使三路“共同错误”也可被检测。该测试验证评测器拒收能力，不用于宣称真实固件输出损坏。

| 用例（O2） | 注入损坏运行数 | 原评测器结果 |
| --- | --- | --- |
| t2_mixed_4u32f | 3 profile各1帧 | **26/26 PASS，退出0** |
| dma2_hw_sg_parity | 3 profile各1帧，三路同样改坏 | **25/25 PASS，退出0** |
| neg_dma2_err_isolation | 2新profile各1帧 | **5/5 PASS，退出0** |

合计**8个已知损坏运行全部被接受**。独立复现脚本以此为失败，分别返回1。[变更字节与门禁结果](evidence/mutation_results.json)，对应日志在evidence目录。

建议：从输入包、流/静态规则、租约与明确预期action派生独立UL/DL/PUNT字节和逐流顺序预期；默认正常输入应保证预期转发数，故障场景允许明确中止，但任何成功出口都必须属于正确预期集合，恢复批次必须实际逐字节正确。三路对拍保留为补充，不能代替独立oracle。给门禁本身加入字节翻转、丢包、乱序、损坏恢复批次等负向自检，必须以非零拒绝。

## 3. P1-2：供给统计漏掉真实wire_hex UL，报告负载被低估

位置：[compute_offered_stats:142](https://github.com/wirelessfan/nat-acc-dev/blob/1e38165/u380_vp/scripts/v098_stage3_eval.py#L142)。函数只识别UL `l3_hex`或`raw_hex`，但正常生成器实际使用`wire_hex` + `expected_frames` + `src_port`，因此UL帧数与L3字节被记为0；下行仍被统计。时间范围也取聚合arrival而非已透传的原始逐帧arrival，混合了不同输入窗口。

[offered_audit.py](offered_audit.py)直接解码保存的scenario（USB RNDIS / SDIO RX / Pure L3），独立计算真实帧数与L3字节，**27/38场景失配，退出1**：

| 场景 | 原脚本帧数 | 真实UL+DL帧数 | 原“总供给”Mbps | 按原始入包窗口的真实总供给Mbps |
| --- | --- | --- | --- | --- |
| t2_mixed_4u32f | 189（UL=0） | 143+189=332 | 100.772 | **176.122** |
| sustain_t2_500ms | 7814（UL=0） | 5860+7814=13674 | 100.029 | **175.042** |
| sustain_t4_256f_100ms | 9259（UL=0） | 4630+9259=13889 | 220.119 | **330.048** |

T4真实输入L3共4,125,033 B，原脚本只计2,749,923 B。报告中“供给220.1 Mbps而出口更高但仍积压”的表述来自漏计，并不代表系统超额转发。实际出口吞吐仍由host计算，本问题没有推翻其出口数值；需要修正的是offer、比例解释和供给/完成对照。

证据：[38项输入解码审计](evidence/offered_audit.json)、[审计日志](evidence/offered.log)。

建议：按实际格式解码UL输入，只累计L3（不要用USB/SDIO封装字节替代）；使用同一原始入包时间基准，明确首/末包离散窗口定义。正常全部转发场景应硬核对输入L3总数/字节与最终完成。修复后重生成CSV/报告，保留错误前后的数值说明。tail_stretch分母目前是聚合输入跨度、分子是epoch至末出口，需单独命名并说明，不应暗称同窗净服务拉伸。

## 4. P1-3：总忙时相加减不是CPU/DMA实际重叠率

位置：[extract_row:922](https://github.com/wirelessfan/nat-acc-dev/blob/1e38165/u380_vp/scripts/v098_stage3_eval.py#L922)、[报告§5](https://github.com/wirelessfan/nat-acc-dev/blob/1e38165/u380_vp/docs/13_V098_STAGE3_EVALUATION_REPORT.md#L171)。

公式为`max(0,(cpu_busy_us + dma_hw_busy_us - egress_span_us)/dma_hw_busy_us)`并上限截100。问题：

1. 即使CPU/DMA使用同一窗口，缺少两者忙时并集，不能从两个总时长唯一恢复交集；窗口中同时空闲时，该表达式最多是一个特定假设下的下界，不能称实测重叠率。
2. host的cpu_busy含CPU窗口/排空活动，DMA忙时已裁剪到出口窗口，两项不完全同窗。
3. dma_hw_busy_us是DMA1与DMA2各span时长之和，含多通道并发重叠，不能直接当作单个资源忙时并集。
4. CPU busy包含轮询等待；即使实际区间相交100%，也不等于NAT有效处理与搬移并行100%，更不是吞吐改善量。

### 原结果一致的私有区间观测

[observe_overlap.py](observe_overlap.py)在OUT内复制编译n22_vp对象，新增CPU on/off区间到JSON；DMA1/DMA2使用原Perfetto span，双方均裁剪至同一epoch..末出口窗口，再计算DMA区间并集与CPU区间交集。没有固件改动、wait/MMIO改动。删除新增观测字段后，**三个用例全部原JSON统计与线上字节逐字段相同**（production_parity=true）。

| cmdq_dw / O2 | 原公式“重叠率” | 实际CPU busy∩DMA union / DMA union | DMA求和µs | DMA并集µs |
| --- | --- | --- | --- | --- |
| cache_warm_steady | **0.00%** | **100.00%** | 756.060 | 650.875 |
| res_inflight_4 | 98.41% | 100.00% | 6954.083 | 6555.434 |
| t4_297b_125us | 89.36% | 100.00% | 1252.918 | 1082.404 |

所有三个都与原公式不一致，独立审计退出1。[区间统计](evidence/overlap_observer.json)、[观测日志](evidence/overlap_observer.log)。该观测是host模型CPU-active与DMA-active相交，不冒充CPU有效指令执行；应以此区分“资源同时活跃”和“有效工作并行”。

建议正式存储裁剪区间、区分DMA1/各DMA2通道、定义并集或按engine加权的指标，再与CPU实际工作phase取交集；若不增加区间数据，就撤回/重命名该推导字段并明确不能量化真实重叠。不要用当前96.8%–100%数字作为异步流水收益证明；Q1精确时间合约可继续单独保留。

报告“所有场景DMA仅5%–18%、瓶颈100%在CPU”同样过度外推：本机resource_sweep的cmdq_dw O2 DMA busy约**92.0%–92.3%**，报告自身也指出COPY引擎串行平台化。应分别报告copy_delay=0高miss CPU开销与人为25 µs串行引擎延迟角点，不把所有场景归为单一根因。各phase是忙时计账，包括部分等待，不能由phase标签直接推定某段计算或MMIO的净指令成本。

## 5. P2：评测入口与报告完整性补强

- `--profiles natacc_cmdq_dww --cases t2_mixed_4u32f --opts O2`拼错profile后，run_profiles为空；**没有运行任何VP，仍报告Gate G7 1/1 PASS、返回0**。[空运行证据](evidence/empty_profiles.json)。应拒绝未知profile/opt/group/case，空profile交集必须显式skip或报错，最终不能以G7充当业务通过。
- 实际metadata有38个case、210次运行，报告为36个case，修正覆盖数量与清单。
- `--trace`为false时未传trace-out，VP仍会按默认路径写u380_trace.json；本机执行中观察到该文件，不能把metadata.trace_enabled=false等同于tracing没有输出开销。若需关闭trace，应显式控制模型或重命名为“指定独立trace输出路径”；生成文件留在OUT目录。
- run_single_vp没有在执行前删除旧JSON，复跑失败时存在读旧文件的风险；应使用每次唯一结果路径或执行前清理并验证新结果。本报告未宣称已在真实VP发生陈旧结果假通过。
- 27/38漏计之外，warm-up当前只按完成列表前25%排除cache统计，没有将吞吐/尾延迟统一切到稳态窗口；长窗只报告全局P99/峰值，缺少队列随时间曲线。应缩小“零尾部漂移”的表述范围或补分段尾延迟/积压与投递时间序列。现有20/100/500 ms数据支持这些有限向量下的稳定结果，不是任意持续负载保证。
- G7脚本摘要`ilm_free_bytes`以`.text`大小计算，实际地址span比.text大20 B；可同时报告text与span，预算剩余用span口径（Andes剩2440 B）。

## 6. Gemini下一步与复跑

继续在`feat/v098-stage3-evaluation`修正评测脚本/报告，保持固件与模型基线不变，除非确有新增精确遥测必要且另行说明。先补输入oracle及负向自检，再修供给/窗口、重叠定义，重生成Linux与Windows摘要；保留原24组门禁与性能阈值。修正后按固定新提交再验收，本轮不将Stage3声明为已冻结。

先执行原Stage3入口（OUT为输出目录，REPO_ROOT为1e38165检出，REVIEW_ROOT为含本报告的master检出）：

```sh
python "$REPO_ROOT/u380_vp/scripts/v098_stage3_eval.py" --out-dir "$OUT/eval"
python "$REVIEW_ROOT/reviews/v098-1e38165/mutate_payload.py" --repo-root "$REPO_ROOT" --artifacts "$OUT/eval/artifacts" --out-dir "$OUT/mutate" --case dma2_hw_sg_parity
python "$REVIEW_ROOT/reviews/v098-1e38165/offered_audit.py" --repo-root "$REPO_ROOT" --eval-dir "$OUT/eval" --out-dir "$OUT/offered"
python "$REVIEW_ROOT/reviews/v098-1e38165/observe_overlap.py" --repo-root "$REPO_ROOT" --source-results "$OUT/eval" --out-dir "$OUT/observer"
```

本次退出码依次0 / 1 / 1 / 1。mutation另支持t2_mixed_4u32f和neg_dma2_err_isolation；返回1表示评测器错误接受了注入坏payload。observer编译配方针对Windows MinGW/SystemC3.0.2，复用CMake原对象，只私有替换n22_vp对象；所有输出在OUT，不覆盖原VP；已构建可加--skip-build。offered和mutation可在相应Linux工具链环境复跑。

本报告包含脚本、精简文本摘要/日志，不上传ELF/大trace。[SHA256SUMS](SHA256SUMS)按提交LF字节覆盖除manifest自身外的全部文件。Stage3代码未合入；master保留c55483c已验收产品实现。
