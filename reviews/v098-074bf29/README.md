# 074bf29 Windows复验：原P0/P1闭环，仍有2项P1

2026-12-16。固定目标 **`074bf2991c2893f664ffa809250754de689fddd1`**，范围`1386fd8..074bf29`。Windows + Andes GCC14.2.0，RV32EMAC/ILP32E，200 MHz，标准strict-align，独立检出原始固件与VP，tracked修改为空。

**24/24全量PASS，上轮Scratch数据损坏P0与mixed延迟P1通过原独立复验。新增控制时序矩阵发现1项P1同流乱序；Q1新增守卫仍取错时间点，4项真实出口/RSP合约检查失败，列为另1项P1。建议先闭环再合并/进入Stage3。** 本轮只上传审查材料，开发分支未合并。

## 1. 已确认修复与通过项

| 检查 | Windows结果 |
| --- | --- |
| `python test/run_all.py` | **24/24 PASS，进程退出0** |
| 原context_pressure dedup / unique | **18/18 + 18/18 PASS，均退出0**；无跨包损坏、20/20输出 |
| 原mixed/wrap，3 profiles | 各12项全部字节/生命周期通过，mixed各6项均<100 µs，退出0 |
| 历史DW暂存故障 | **112/112 PASS** |
| 历史DW租约 / 暂存身份 | **6/6 + 48/48 PASS** |
| 新字节门禁 | Suite23去重、Suite24 Q1/T3真实L3对照均通过；已移除数量相等兜底 |
| 嵌套收割栈水位 | 新profile两优化实测1912–1992 B，剩余7896–7976 B，通过现有4KiB边界检查 |
| `git diff --check 1386fd8..074bf29` | PASS |

原mixed USB P99（µs，SYNC / ASYNC / HW_SG）：

| Profile | O2 | Os |
| --- | --- | --- |
| natacc_target | 53.76 / 52.76 / 53.76 | 62.76 / 63.26 / 62.76 |
| natacc_cmdq | 68.26 / 67.76 / 68.76 | 80.76 / 80.76 / 81.26 |
| natacc_cmdq_dw | 74.26 / 74.76 / 78.26 | 87.76 / 87.26 / 91.26 |

[完整Windows日志](evidence/windows.log)、[环境/哈希/退出码摘要](evidence/metadata.json)。其他通过证据见evidence目录。

## 2. P1-1：Pass0延后队列被refetched路径绕过，造成同SDIO流乱序

位置：[两阶段遍历:2820](https://github.com/wirelessfan/nat-acc-dev/blob/074bf29/u380_vp/firmware/n22_sdio_fw.c#L2820)、[refetched标记:2855](https://github.com/wirelessfan/nat-acc-dev/blob/074bf29/u380_vp/firmware/n22_sdio_fw.c#L2855)、[仅!refetched才延后:2892](https://github.com/wirelessfan/nat-acc-dev/blob/074bf29/u380_vp/firmware/n22_sdio_fw.c#L2892)。

Pass0信用不足时将早到SDIO上下文留在g_dl_ctx_fifo供Pass1暂存。但若此时full_cache_inv到达，后续同流上下文会被标脏并重新拉取entry，设置refetched=1；该帧跳过`pass==0 && !refetched`的延后判断，直接进入SDIO WAIT队列。早到帧直到Pass1才进队，造成后包先发。仅控制缓存失效、流身份与租约均未改变，不能合法重排同流报文。

### 独立复现

[order_matrix.py](order_matrix.py)：6个同一SDIO TCP流的297 B报文 + 1个USB报文，同批@10 µs；载荷尾字节依次40/41/42/43/44/45/46。SDIO信用3、预留2、确认1 ms；CMDQ COPY延迟100 µs；tick=0；无故障注入。按126..180 µs（步长2 µs）投递一次full_cache_inv，其他配置完全不变。

两新profile × O2/Os × SYNC/ASYNC/HW_SG × 28时间点 = **336项**：

- **074bf29：24/336失败，退出1**；12个profile/优化/模式组合均有2个时序点复现。
- **上一提交1386fd8：同矩阵0/336失败，退出0**（同VP，换回上轮原始ELF；本轮未改C++设备模型）。
- 代表`natacc_cmdq/-O2/ASYNC/full_cache_inv@136 µs`：实际SDIO出口顺序 **`[40,43,44,45,41,42]`**，预期`[40,41,42,43,44,45]`。
- `natacc_cmdq_dw/-O2/ASYNC/@136 µs`：实际`[40,42,43,44,45,41]`。
- 代表用例7/7转发、实际L3字节多重集合完全正确，事件已应用/处理各1次，`sim_done=lifecycle_ok=true`。问题是顺序，不是包损坏、计数丢失或信用下溢。

证据：[当前矩阵](evidence/order_matrix.json)、[1386fd8对照](evidence/order_baseline_1386fd8.json)、[代表输入](evidence/order_natacc_cmdq_O2_1_136_scenario.json)、[代表实际出口](evidence/order_natacc_cmdq_O2_1_136_result.json)。

建议：同出口/同流的先前deferred上下文必须作为顺序屏障，对重新拉取entry的后续上下文同样生效；同时保留独立USB可前进的行为。失效重验证与排队位置应分别维护，不能让refetched跳过FIFO约束。把控制事件落在Pass0遍历中间的角点加入Suite23/24，断言实际解码出口的逐流顺序，不能仅比较Counter或完成总数。

## 3. P1-2：Q1“实际出口完成早于RSP_READY”守卫假通过

位置：[_assert_q1_overlap:117](https://github.com/wirelessfan/nat-acc-dev/blob/074bf29/u380_vp/scripts/n22_sdio_cmdq_verify.py#L117)、[USB发送:1587](https://github.com/wirelessfan/nat-acc-dev/blob/074bf29/u380_vp/src/n22_sdio_host.hpp#L1587)、[SDIO发送:1627](https://github.com/wirelessfan/nat-acc-dev/blob/074bf29/u380_vp/src/n22_sdio_host.hpp#L1627)、[COPY完成后再发布响应](https://github.com/wirelessfan/nat-acc-dev/blob/074bf29/u380_vp/src/models/cmd_rsp_dma1_tlm.hpp#L648)。

新守卫有两处语义偏差：

1. `cat=usb_tx/sdio_tx`实际是HyperRamTlm::access_dma产生的**接口取数span**，守卫取的是`ts`，即取数开始。随后还要等待RAM读取、USB传输或SDIO总线CMD53/调度/切向，才是实际出口完成。
2. `CMDQ_COPY.ts + dur`是**COPY引擎结束**，响应尚需经过单写者commit写入RSP槽后推进prod；模型本身已有`t_rsp_ready_ns`记录。该span的ts也是engine_start，不是CMD发布时刻。

因此现有四项Q1虽然PASS，并未证明其文档声明的实际出口合约。它确实证明了部分取数活动与entry等待重叠；该事实与“实际出口完成”应分别报告。

### 精确观测（原40 µs输入，不改固件/时序）

[observe_q1.py](observe_q1.py)在build输出目录复制n22_vp.cpp和n22_sdio_host.hpp，私有编译一个观测VP，仅向JSON增加：

- 每个tx job在总线传输完成后的`review_egress_done_us`及真实frame_ids。
- 直接导出CMDQ模型已存的engine_done与rsp_ready时间。

不新增wait、MMIO或固件逻辑，不改检出的实现源码。四次观测删除新增字段后，**所有原JSON字段、统计、生命周期、线上字节均与原始VP逐字段完全相等**（production_parity=true）。观测VP用于诊断，原24/24验收仍来自未修改VP。

时间单位µs，均为绝对SystemC时间：

| profile / opt | USB B实际完成 | SDIO C实际完成 | A实际RSP_READY | 断言B/C均早于RSP |
| --- | --- | --- | --- | --- |
| cmdq / O2 | 395.658 | **414.706** | 413.028 | FAIL |
| cmdq / Os | 409.158 | **430.206** | 424.358 | FAIL |
| cmdq_dw / O2 | 438.642 | **463.706** | 452.179 | FAIL |
| cmdq_dw / Os | 470.642 | **498.706** | 481.177 | FAIL |

**4/4失败，精确观测脚本退出1。** 例如DW/Os原守卫打印SDIO C=476.0 <“rsp”481.1而PASS，真正SDIO出口完成为498.706，晚于真实RSP_READY 481.177。USB B四项均满足；数据面并非没有并行，失败集中于所声明的SDIO实际出口时间条件。

证据：[精确时间与原始字段一致性](evidence/q1_exact_timestamps.json)、[代表观测输出](evidence/dw_t1_q1_Os_observed.json)、[同输入原VP输出](evidence/dw_t1_q1_Os_result.json)。

建议：正式导出按cookie和frame/req_id关联的真实t_rsp_ready、t_reap/t_resume、t_egress_done，守卫使用实际完成点。保留40 µs输入作为失败角点，分开量化“CPU/接口开始活动重叠”与“实际出口先于RSP”；若增加不同fetch延迟的扫描，应独立命名并报告边界，不能继续把接口读起点写成出口完成。该问题需要将验收声明、测试与产品目标对齐。

## 4. 性能与资源边界

Suite24同流量三路，Mbps（target / cmdq / cmdq_dw）：

| 场景 | O2 | Os |
| --- | --- | --- |
| T2 | 173.31 / 173.31 / 173.01 | 173.09 / 173.09 / 172.78 |
| T4 297B | 282.79 / 282.03 / **253.86** | 254.78 / 245.33 / **227.63** |
| T4 256流miss | 237.37 / 150.69 / **134.23** | 200.77 / 124.86 / **112.52** |

原门禁均通过。Andes Gate G7本机O2 ILM **62832/65536 B（95.87%，剩2704 B）**，Os38652 B（58.98%）；DLM栈headroom9888 B。后续修改保留原门禁；本机O2尺寸高于Linux报告，ROM分段方案仍未实现，不能从目标ROM空间推定当前可链接余量。

## 5. 复跑与下一步

继续在现有feat/v098-integrated-datapath修复同流排序并补齐真实Q1遥测；本轮不进入Stage3。上轮P0数据损坏与mixed门禁修复已经接受，保留其18+18压力、三路mixed/wrap、112故障/6租约/48身份及24套件回归。

在被测u380_vp目录，先全量构建并生成独立ELF（路径参数与历史报告相同）：

```sh
python "$REVIEW_ROOT/reviews/v097-daa4c6a/repro/run.py" --repo-root "$REPO_ROOT" --out-dir "$OUT/independent" --skip-build --steps compile
python "$REVIEW_ROOT/reviews/v098-074bf29/order_matrix.py" --artifacts "$OUT/independent" --out-dir "$OUT/order"
python "$REVIEW_ROOT/reviews/v098-074bf29/observe_q1.py" --repo-root "$REPO_ROOT" --artifacts "$OUT/independent" --out-dir "$OUT/observer"
```

修复前退出码0 / 1 / 1。order_matrix也可用1386fd8的原始O2/Os ELF做对照，预期退出0。observer编译配方针对本次Windows MinGW/SystemC3.0.2，复用被测CMake构建的其余对象，私有替换n22_vp对象，不覆盖原始VP；已构建时可加--skip-build重复观测。所有生成源码、二进制、结果写入OUT，报告只提交脚本及文本证据。

[SHA256SUMS](SHA256SUMS)按提交LF字节覆盖本目录除manifest自身外的文件。本轮未修改性能阈值、未修补产品实现、未合并开发分支。
