# 825cfb0 Windows联合验收通过：顺序与精确Q1遥测闭环

2026-12-16。固定验收提交 **`825cfb0cef6825dc46d8fef8456d93a09427a0c0`**，修复范围074bf29..825cfb0，产品集成范围d2b01ff..825cfb0（Stage1/2及其修复）。Windows + Andes GCC14.2.0 / RV32EMAC / ILP32E / 200 MHz / 标准strict-align，独立检出原始源码，无tracked修改。

**全量24/24 PASS；上轮2项P1通过独立复验，本轮范围内未发现阻塞合并的问题。** 按此前统一回master的要求，已合并至 **`19f4a3a7238cde928eea7d224a97628fc4ef8522`**；审查证据与Stage3任务书另行提交。合并后实现路径与验收提交逐路径一致，未改门禁、未重写固件。

## 1. 上轮问题闭环

| 问题 | Windows独立验收 |
| --- | --- |
| Pass0/refetched绕过FIFO屏障 | 原[order_matrix.py](../v098-074bf29/order_matrix.py) **336/336 PASS，退出0**；两profile×两优化×三模式×28时点，实际SDIO线序保持40..45，USB为46 |
| Q1时间点混淆/假通过 | 正式导出RSP_READY与总线完成时间；40 µs边界如实保留SDIO未提前完成结果；独立命名80 µs全线缆条件四项通过 |
| 独立观测与正式遥测一致性 | 私有观测VP从真实出口点和模型响应记录读取时间，四项与正式字段完全一致；删除观测字段后原JSON逐字段相同，退出0 |

顺序修复不再以refetched作为延后例外；独立矩阵同时覆盖控制事件落在Pass0遍历中间的时点。[顺序结果](evidence/order_matrix.json)、[原失败输入现在通过的实际输出](evidence/order_natacc_cmdq_O2_1_136_result.json)。

## 2. 精确Q1：40 µs边界与80 µs全线缆合约独立验收

[q1_accept.py](q1_accept.py)运行产品套件原输入，再独立检查：按frame_id/req_id关联完成项与TX，按cookie检查3个COPY请求的唯一响应及发布时间单调性，使用实际RSP_READY而非引擎结束，使用真实总线完成而非接口读启动。tick=0、字节校验及生命周期均通过。

时间单位µs，均为绝对SystemC时间：

| profile / opt | 40 µs：A RSP_READY | USB B完成 | SDIO C完成（提前余量） | 80 µs：A RSP_READY | USB B完成 | SDIO C完成（提前余量） |
| --- | --- | --- | --- | --- | --- | --- |
| cmdq / O2 | 413.018 | 395.658 | 414.706 (**-1.688**) | 452.988 | 396.658 | 437.686 (**+15.302**) |
| cmdq / Os | 424.358 | 409.158 | 430.206 (**-5.848**) | 467.473 | 414.158 | 456.186 (**+11.287**) |
| cmdq_dw / O2 | 452.179 | 438.642 | 463.706 (**-11.527**) | 495.271 | 443.658 | 482.686 (**+12.585**) |
| cmdq_dw / Os | 481.182 | 470.642 | 498.706 (**-17.524**) | 533.833 | 485.158 | 518.686 (**+15.147**) |

- **40 µs**：B/C完成项被host观测、TX提交、接口读启动均早于A真实RSP_READY；USB B线缆提前完成；SDIO C线缆四项均未提前完成，如实报告负余量，不标为全线缆重叠通过。
- **80 µs**：B/C真实线缆均提前完成，四项严格通过；A完成项与实际出口均在其RSP_READY之后。
- 这是两个单独命名输入的实测边界；不将80 µs通过覆盖40 µs失败事实，也不推定所有接口负载/总线参数都有相同重叠余量。Pure L3原20 µs组件Q1仍由Suite21单独验收。

证据：[8项独立合约结果](evidence/q1_exact_timing.json)、[4项正式/独立观测一致性](evidence/q1_observer_parity.json)、[代表40 µs原始输出](evidence/dw_t1_q1_Os_result.json)、[80 µs输出](evidence/q1_80us_natacc_cmdq_dw_Os_result.json)。

[observe_formal_q1.py](observe_formal_q1.py)仅在OUT目录复制编译n22_vp对象，给JSON加观测字段；不改固件、wait或MMIO，不覆盖生产VP。四项formal_timestamp_parity/production_parity均true。正式全量回归使用未修改的生产VP。

**测量边界**：t_bus_start_us当前是接口侧RAM取数开始，不能称为线缆发送开始；t_egress_done_us在USB/SDIO总线传输后。frame_completions.t_comp_us是host读到完成项的时间，包含host轮询量化，不能作为N22精确t_reap/t_resume。现有结果证明上述对应条件，不证明Spec09的所有2 µs响应目标已经满足。

## 3. 历史与全量回归

| 检查 | Windows结果 |
| --- | --- |
| `python test/run_all.py` | **24/24 PASS，进程退出0**，-O2/-Os均覆盖 |
| 原dedup / unique压力 | **18/18 + 18/18 PASS**，20/20实际字节一致，无旧Scratch跨包损坏 |
| 三路mixed/wrap | 各12项字节/生命周期通过；每路6项mixed均<100 µs；176帧wrap逐字节一致 |
| DW历史暂存故障 | **112/112 PASS**，无坏包成功输出、无缺失最终完成 |
| DW租约 / 暂存身份 | **6/6 + 48/48 PASS** |
| Suite23/24新增同流守卫 | 两profile、两优化各18项，通过实际解码线序断言 |
| `git diff --check 074bf29..825cfb0` | PASS |

mixed USB P99（µs，SYNC/ASYNC/HW_SG）：

| Profile | O2 | Os |
| --- | --- | --- |
| target | 53.76 / 52.76 / 53.76 | 62.76 / 63.26 / 62.76 |
| cmdq | 68.76 / 67.76 / 68.76 | 80.76 / 80.76 / 81.26 |
| cmdq_dw | 74.26 / 74.26 / 78.26 | 88.26 / 87.26 / 91.76 |

[完整Windows日志](evidence/windows.log)、[环境/退出码/产物SHA256](evidence/metadata.json)。其余独立输入/结果摘要见evidence目录，脚本入口沿用此前已上库版本。

## 4. 性能与资源

Suite24同流量三路（target / cmdq / cmdq_dw，Mbps）：

| 场景 | O2 | Os |
| --- | --- | --- |
| T2 | 173.31 / 173.31 / 173.01 | 173.09 / 173.09 / 172.78 |
| T4 297B | 282.79 / 282.03 / **253.86** | 254.78 / 245.37 / **227.63** |
| T4 256流miss | 237.37 / 150.57 / **134.10** | 200.77 / 124.88 / **112.52** |

原门禁均通过；嵌套收割运行水位O2=1908–1940 B、Os=1952–1988 B，均通过现有预算。

Andes Gate G7：**O2 ILM=63096/65536 B（96.28%，剩2440 B）**，Os=38644 B（58.97%）；stack_headroom=9888 B。运行嵌套收割水位见完整日志；现有静态/动态栈门禁均通过。本机ILM余量小于Linux报告，后续仪表和评测接入必须保留真实Andes门禁；不能依赖尚未实现的ROM分段或32KiB DLM目标预算。

## 5. 下一阶段：从最新master开始Stage3

产品Stage1/2已接入并验收：同一SDIO ELF支持兼容target、CMD/RSP DL冷miss流水以及原生DW后端。UL查表与失效重取仍保留同步路径，本轮不能称为全部数据面等待已消除。

请Gemini从最新origin/master直接切 `feat/v098-stage3-evaluation`，按[Stage3任务书](../../u380_vp/docs/12_V098_STAGE3_EVALUATION.md)开展三路同流量综合评测。建议依序交付可重放入口、负载/资源矩阵、瓶颈归因报告；保持原24组及独立正确性门禁。ROM分段/新DLM布局不与本阶段合并实施。

不预设所有场景跑满330 Mbps或RSP→恢复≤2 µs；报告高miss成本、持续积压和失败边界。保留40/80 µs两个独立名称，真正t_reap/t_resume需额外N22测量和开销校准。

## 6. 复跑

先在固定825cfb0检出的u380_vp执行全量并生成独立ELF：

```sh
python "$REVIEW_ROOT/reviews/v097-daa4c6a/repro/run.py" --repo-root "$REPO_ROOT" --out-dir "$OUT/independent" --skip-build --steps compile
python "$REVIEW_ROOT/reviews/v098-074bf29/order_matrix.py" --artifacts "$OUT/independent" --out-dir "$OUT/order"
python "$REVIEW_ROOT/reviews/v098-825cfb0/q1_accept.py" --repo-root "$REPO_ROOT" --artifacts "$OUT/independent" --out-dir "$OUT/q1"
python "$REVIEW_ROOT/reviews/v098-825cfb0/observe_formal_q1.py" --repo-root "$REPO_ROOT" --artifacts "$OUT/independent" --out-dir "$OUT/observer"
```

本次均退出0。observer编译配方针对Windows MinGW/SystemC3.0.2，复用已有CMake对象；已构建可加--skip-build。它将40 µs未全线缆重叠标为full_wire_overlap=false，观测一致性ok=true；这不是忽略失败，而是保留明确的40 µs边界与独立80 µs门禁。

合并后代码与已测提交逐路径一致；仅合并与文档更新未重复运行相同实现的全量测试。证据均为文本，不含ELF/大trace；[SHA256SUMS](SHA256SUMS)按提交LF字节覆盖本目录除manifest自身外的文件。
