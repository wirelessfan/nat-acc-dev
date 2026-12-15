# 1386fd8 联合Windows复审：24/24通过，独立压力发现1P0+1P1

2026-12-15。目标 **`1386fd8e709191b6131f7c2e174e2f70db2bc0e3`**（以metadata中完整hash为准），范围 `d2b01ff..1386fd8`，包括Stage1 `1461f59`及Stage2 `1386fd8`。Windows + Andes GCC14.2.0 / RV32EMAC / ILP32E / 200 MHz / 标准strict-align，独立检出原始源码、无诊断覆盖。

**建议先修复后再推进Stage3。全量24/24 PASS，但独立扩展验收发现1项P0数据损坏及1项P1原mixed延迟门禁回退；另有P2守卫强度/测量范围问题。本轮未合并开发分支。** 最新已验收产品基线仍为master中的03a32b6；本次master只新增审查材料。

## 1. P0-1：包上下文满时嵌套收割破坏当前及预取Scratch，拼接出跨包数据

位置：[cmdq_park_dl_miss:3284](https://github.com/wirelessfan/nat-acc-dev/blob/1386fd8/u380_vp/firmware/n22_sdio_fw.c#L3284)、[仅保存512 B:3298](https://github.com/wirelessfan/nat-acc-dev/blob/1386fd8/u380_vp/firmware/n22_sdio_fw.c#L3298)、[再从原l3指针复制头部:3343](https://github.com/wirelessfan/nat-acc-dev/blob/1386fd8/u380_vp/firmware/n22_sdio_fw.c#L3343)、[8槽访问:3460](https://github.com/wirelessfan/nat-acc-dev/blob/1386fd8/u380_vp/firmware/n22_sdio_fw.c#L3460)、[嵌套收割复用Scratch:2887](https://github.com/wirelessfan/nat-acc-dev/blob/1386fd8/u380_vp/firmware/n22_sdio_fw.c#L2887)。

达到16个上下文时，cmdq_park_dl_miss保存旧512 B Scratch后，原地调用drain_dl_miss_ready收割先前上下文。收割函数使用同一TX Scratch，覆盖当前批次的头部和预取数据。现在Scratch已扩为8×128 B，保存/恢复仍为512 B，只覆盖槽0..3。返回后仍用原l3指针复制到新context；后续prefetch的完成标记也不能证明其内容未被嵌套收割覆盖。

### 独立输入与结果

无故障注入，无控制面变更，全部USB输出，20个合法297 B TCP包，每包载荷模式独立。第一批12帧@10 µs，第二批8帧@100 µs；前16帧同一冷流，后4帧为不同新流。COPY延迟1000 µs用于确保16槽满，max_inflight=4，tick=0。每帧的32 B entry fetch都是真实CMD/RSP，不改设备或固件。

[context_pressure.py](context_pressure.py)对3 profile × O2/Os × SYNC/ASYNC/HW_SG，共18项逐帧完成及实际RNDIS解包字节检查：

| profile / 模式 | 两优化等级结果 |
| --- | --- |
| natacc_target / 全三模式 | 6/6通过，20帧逐字节一致 |
| natacc_cmdq / SYNC | 2/2通过 |
| natacc_cmdq_dw / SYNC | 2/2通过 |
| natacc_cmdq / ASYNC | 2/2失败：转发19/20；1帧损坏、1帧PUNT_HEADER |
| natacc_cmdq_dw / ASYNC | 同上 |
| natacc_cmdq / HW_SG | 2/2失败：转发17/20；1帧损坏、3帧PUNT_HEADER |
| natacc_cmdq_dw / HW_SG | 同上 |

**总计8/18失败，脚本退出1。** 将20帧改为全部不同流作为对照，18/18通过、退出0；这表明有界队列本身能排空，问题发生在同条目去重使16个上下文同时READY、嵌套收割覆盖Scratch的角点。

最小代表`natacc_cmdq_dw/-O2/ASYNC`：

- peak_ctx=16、dedup_hits=15、无DMA或CMDQ错误；`sim_done=true`、`lifecycle_ok=true`，20个frame completion均存在。
- frame116仍以DL_DMA_HIT(6)成功完成，但实际包src_ip是旧流`198.51.100.10`，预期新流`198.51.100.11`。
- 应全为46的257 B载荷中，**前24 B为42，后233 B为46**，即旧frame112的64 B头部/载荷前缀与新frame116剩余源数据拼接。
- frame117返回PUNT_HEADER(13)，并非DMA_ERR(14)；HW_SG下117/118/119均PUNT_HEADER。`fw_dma_err_count=fw_dw_errs=fw_cmdq_errs=0`。

[18项结果](evidence/pressure_dedup.json)、[全独立流对照](evidence/pressure_unique.json)、[代表输入](evidence/pressure_natacc_cmdq_dw_O2_1_scenario.json)、[代表输出](evidence/pressure_natacc_cmdq_dw_O2_1_result.json)、[同输入target输出](evidence/pressure_natacc_target_O2_1_result.json)。

建议：使当前包头/全部在途预取bank拥有明确生命周期，在让出/嵌套drain前将当前包必要状态保存到不被收割复用的位置；收割后恢复或重新预取受影响bank，并同步处理其有效标记与DMA依赖。不能只扩大保存数组就假定所有未来prefetch已安全。将上述去重满16槽后的新流输入加入Suite23/24，检查原包有效性、实际输出字节、20/20完成与转发，不允许无注入时以PUNT_HEADER掩盖损坏。

## 2. P1-1：原混批USB <100 µs门禁在新profile回退

沿用已上库[sdio_wait.py](../v098-f79d92b/sdio_wait.py)，通过[profile_guard.py](profile_guard.py)只切换运行profile，其余输入与断言保持不变。混批4 SDIO+1 USB、信用3/预留2、确认1 ms；无CMDQ人为延迟。原门禁只针对单USB的mixed向量，不对176帧wrap用统一100 µs SLA。

本机相同ELF结果（单位µs）：

| profile | O2 SYNC / ASYNC / HW_SG | Os SYNC / ASYNC / HW_SG | mixed失败 |
| --- | --- | --- | --- |
| natacc_target | 53.76 / 53.26 / 53.76 | 62.26 / 62.76 / 62.26 | 0/6 |
| natacc_cmdq | 98.26 / 97.76 / 98.76 | 113.26 / 113.26 / 113.26 | 3/6 |
| natacc_cmdq_dw | 108.76 / 110.26 / 114.26 | 125.76 / 126.76 / 131.26 | **6/6** |

三个profile的mixed和wrap均字节正确、生命周期闭环。失败是原输入的延迟门禁回退，不是再次等待整段1 ms信用，也不表示源槽重新出现原来的百毫秒HOL。source_slot_wait在mixed仍为0。两新profile运行原脚本均退出1，target退出0。

[三路target](evidence/target_mixed_wrap.json)、[cmdq](evidence/cmdq_mixed_wrap.json)、[cmdq_dw](evidence/dw_mixed_wrap.json)。DW wrap诊断约1.92–2.42 ms，176/176全部字节一致。

建议对冷miss提交/收割、每包封装及独立USB调度的成本拆解优化，保留原mixed向量和100 µs阈值；新Suite24 T4目前验证的是USB完成顺序优先，并没有替代此延迟门禁。若要调整规格须显式说明依据，不能用完成顺序PASS代替时延验收。

## 3. P2-1：部分新守卫不足以支撑“逐字节/真正重叠”结论

- [Suite24 DW-T1:120](https://github.com/wirelessfan/nat-acc-dev/blob/1386fd8/u380_vp/scripts/n22_sdio_dw_verify.py#L120)将`tx_bytes相等 OR frame_completion数量相等`作为通过条件；数量相等不能证明字节一致，应删除该兜底并以逐包L3解码对照消除合法合批差异。
- Suite23 Q2去重/背压测试检查数量和完成顺序，没有逐字节出口预期，因此未发现上面P0。
- Suite24 T3检查错误计数和后续恢复包action，未对整个故障批次的所有成功出口逐字节核验；建议所有成功输出必须属于独立预期集合。
- Q1当前以`frame_completions`顺序证明B/C先于A，没有核对B/C实际出口完成是否早于A的RSP_READY。需要记录t_rsp_ready/t_reap/t_resume/实际出口并加断言，才能按Spec09证明等待与处理重叠；本报告没有把“顺序已过”描述成该时序目标已经实现。
- Suite19B现有栈上界/水位来自其既定场景，不等于cmdq_park_dl_miss嵌套drain的最坏产品路径已测。本次压力结果中的stack水位遥测为0，不能用于证明该角点栈深。应扩充调用链与运行水位场景，但目前没有证据表明已发生栈越界。

这些是验证强度与报告范围问题。P0/P1结论来自上面的真实失败出口/时延，不依赖对测试代码的推测。

## 4. 已通过的结果与性能实测

| 验收 | Windows + Andes结果 |
| --- | --- |
| `python test/run_all.py` | **24/24 PASS，进程退出0**，Suite23/24均通过 |
| DW历史暂存故障 | 112/112 PASS，退出0，无坏包成功发出或缺失逐帧完成 |
| DW暂存流/静态身份矩阵 | 48/48 PASS，退出0 |
| 独立全不同流压力 | 18/18 PASS，退出0 |
| 原target mixed/wrap | 12/12字节/生命周期通过，6项mixed门禁通过 |
| Suite18C Gate G7 | O2 ILM=58848 B/65536 B (89.79%)；Os=37852 B (57.76%)；stack_headroom=9888 B |
| Suite19B | O2 T1=285.98 Mbps、DL P99=639.2 µs；阶段守恒/TAIL-WFI/失效顺序通过 |
| `git diff --check d2b01ff..1386fd8` | PASS |

Suite24同流量三路实测（target / cmdq / cmdq_dw，Mbps）：

| 场景 | O2 | Os |
| --- | --- | --- |
| T2 | 173.31 / 173.31 / 172.98 | 173.12 / 173.09 / 172.78 |
| T4 297B | 281.51 / 281.88 / **252.31** | 254.55 / 245.43 / **227.38** |
| T4 256流miss | 234.67 / 136.34 / **123.53** | 202.65 / 118.46 / **107.37** |

门禁原值不变，全部通过；DW O2 T4距250 Mbps仅2.31 Mbps（约0.9%），后续改动需保留性能回归。高miss拓扑新队列吞吐下降应在Stage3归因，但先关闭上述正确性P0。完整日志：[windows.log](evidence/windows.log)，[产物哈希/环境/退出码](evidence/metadata.json)，[112故障](evidence/dw_fault_safety.json)，[48身份](evidence/dw_staged_identity.json)。

## 5. Gemini从这里继续

继续在现有`feat/v098-integrated-datapath`修复，不启动Stage3大规模扫描、不从旧V0.9.7分支开发。本轮只提交review到master，产品代码尚未合并。

先关闭P0 Scratch所有权与预取恢复，补去重满上下文负向/正向对照；再恢复原mixed门禁并强化新守卫。保留两个优化等级、两个新profile和三模式；112故障/48身份/原wrap及24套件继续通过。以固定新提交再交Windows联合验收，通过后再进入Stage3。

### 可运行复现

先在被测1386fd8检出`u380_vp`执行全量，确保VP已经重建完成，再运行独立脚本。`REVIEW_ROOT`指向含本报告的master检出，`REPO_ROOT`指向被测检出，OUT为临时输出目录；脚本必须从被测u380_vp执行。

```sh
python "$REVIEW_ROOT/reviews/v097-daa4c6a/repro/run.py" --repo-root "$REPO_ROOT" --out-dir "$OUT/independent" --skip-build --steps compile
python "$REVIEW_ROOT/reviews/v098-1386fd8/context_pressure.py" --artifacts "$OUT/independent" --out-dir "$OUT/dedup" --pattern dedup
python "$REVIEW_ROOT/reviews/v098-1386fd8/context_pressure.py" --artifacts "$OUT/independent" --out-dir "$OUT/unique" --pattern unique
python "$REVIEW_ROOT/reviews/v098-1386fd8/profile_guard.py" --script "$REVIEW_ROOT/reviews/v098-f79d92b/sdio_wait.py" --profile natacc_cmdq_dw --artifacts "$OUT/independent" --out-dir "$OUT/dw_wrap"
```

修复前退出码依次为0 / 1 / 0 / 1。profile_guard同样支持natacc_target/natacc_cmdq，也可包装历史wait_safety及staged_identity脚本。所有profile切换仅通过已有CLI，不修改被测源码。Windows使用Python3.12及Andes工具链；Linux可用相应交叉工具链复跑。

本目录只保存文本证据，不含ELF/原始大trace；[SHA256SUMS](SHA256SUMS)按提交LF字节覆盖除manifest自身外的全部文件。
