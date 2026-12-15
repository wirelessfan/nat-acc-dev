# 392f131 Windows阶段复审：原四项闭环，扩展验收暂缓

2026-12-15。目标 `392f1317fbb62b6cdcd9702d26dfb010c1efa7d5`，范围f79d92b..392f131，包含941da02缓存扩容、9f049c2原生DW设备、392f131修复。Windows + Andes GCC14.2.0 / RV32EMAC / ILP32E / 200 MHz，原始源码、标准strict-align，无诊断固件覆盖。

**全量22/22 PASS，上轮1P0+3P1已通过独立复验；扩展验收发现新的1P0+3P1，暂缓合并。**

## 1. 已通过的结果

| 检查 | 本机Windows结果 |
| --- | --- |
| test/run_all.py | 22/22 PASS，退出0 |
| 原并发RSP复现 | producer=2，slot0=101、slot1=202，退出0 |
| 原seed C参考及TLM复现 | 均result=0x0000，退出0 |
| 原mixed/wrap WAIT脚本 | 12/12字节与生命周期通过；6项混批USB延迟门禁通过 |
| T4标准门禁 | **272.926242 Mbps ≥250 Mbps**，DL P99约499.17 µs |
| 原24项失效顺序矩阵 | 24/24 PASS |
| Suite21 O2/Os | Q1/Q2/Q6/Q7及原HOL均PASS |
| Suite22 O2/Os | 现有unaligned、并发、错误、abort、WFI向量PASS |
| diff --check | PASS |

原混批USB延迟O2约51.8 µs、Os约62.8–63.8 µs；176帧wrap向量全部字节一致，源槽等待由约15 ms降到数百µs，证据见 [sdio_wait.json](evidence/sdio_wait.json)。

Suite22本机数据：O2 prep/kick/reap=100/94/78 cycles、Os=151/93/76 cycles；ILM=9324/7548 B，运行水位940/972 B。这些是专用验证固件的结果，不代表SDIO产品固件已整体改用原生DW profile。

## 2. P0-1：SDIO暂存/恢复的DMA故障没有逐帧事务闭环

代码：

- [暂存异步写入:1620附近](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/firmware/n22_sdio_fw.c#L1620)
- [drain_sdio_wait_q:1083](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/firmware/n22_sdio_fw.c#L1083)
- [finalize_sdio_tx错误返回:983](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/firmware/n22_sdio_fw.c#L983)

暂存async/HW-SG分支发起tag0写入后，werr仍为0，没有在真正完成时核对该帧的暂存结果就将帧加入可发送队列。恢复时只fence SDIO_TX tag，无法发现暂存tag0错误，导致错误暂存数据被正常发送。

另一个收尾缺口：恢复帧先加入g_sdio_wait_pend，逐帧post_comp仅在finalize成功分支执行；若payload fence或尾pad失败，函数只发TX_ABORT后返回，待完成列表随后被清零，被中止的帧没有最终frame completion。

### 独立用例

4个SDIO帧+1个USB帧同批，信用3/预留2，确认1 ms。使用现有inject_dma2_err_nth，不改设备或固件。O2/Os × async/hw_sg，分别扫描nth8..35，共112项：

- **12项实际出口出现损坏报文**：两优化等级async的nth10/11/13/14/16/17。sim_done=true、lifecycle_ok=true、errors=0、aborts=0，但逐字节比较发现1帧不属于预期输出集合。
- **68项未正常排空**：缺少至少1个frame completion，20 ms仿真结束仍sim_done=false。host可能仍报lifecycle_ok=true，因为现有lifecycle未涵盖全部暂存/帧账本。
- 合计80/112失败；32项故障被现有其他路径正常隔离。

最小代表：

| 优化/模式/nth | 行为 |
| --- | --- |
| O2或Os / async /10 | 正常转发计数5，错误计数0，但其中1帧字节损坏 |
| O2或Os / async /20 | abort=1、错误=1，只完成4/5帧，sim_done=false |
| O2或Os / hw_sg /14 | 同上，丢失被中止帧完成项 |

脚本 [wait_safety.py](wait_safety.py) 使用独立软件NAT预期和Counter逐包比较，允许故障包被明确中止；禁止坏包当成功输出、禁止无最终完成。见 [fault_safety.json](evidence/fault_safety.json)。

修复建议：

1. 暂存slot区分COPYING/READY/ERROR，绑定每帧序列、错误结果与代际；DMA完成且结果成功后才允许恢复发送。
2. 使用独立错误tag/账本，不能让多个暂存帧共享无法定位的错误状态后忽略；若只能批级识别错误，受影响批次保守失败收尾。
3. finalize成功、payload失败、pad失败、abort全部路径为每个g_sdio_wait_pend项提交一次最终结果，再释放slot/引用。
4. host排空与lifecycle同时核对暂存占用、复制在途、frame最终完成数。即使unclosed_tx_reqs=0也不能掩盖missing frame。
5. 保留当前混批/源槽隔离收益，不通过重新阻塞全部DL来规避错误。

## 3. P1-1：暂存帧恢复不校验客户端租约，失效后仍发送

位置：[sdio_wait_frame_t:309](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/firmware/n22_sdio_fw.c#L309)、[恢复时只读当前client:1142](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/firmware/n22_sdio_fw.c#L1142)。

暂存帧已经DNAT，但尚未提交真实出口。结构体仅保留client_idx、act、fid等，没有原client_gen或流/失效版本。恢复时按client_idx取当前MAC，却不核对flags或租约代际。HIGH_REAP正确排空失效和清cache，也不会撤销这些暂存帧。

独立用例沿用上一节信用配置，200 µs时将client0设flags=0、client_gen=2。最初SDIO帧100和独立USB帧104已发送；101/102/103仍因无信用暂存，待约1–3 ms才恢复。

**O2/Os × sync/async/hw_sg的6/6均错误转发5帧**。101–103全部仍为DL_CACHE_HIT(7)，控制失效已处理1项，错误计数0。预期暂存旧租约帧PUNT_CLIENT_GEN(16)，仅实际转发2帧。这里检查的是尚未发布到接口的暂存帧，不要求取消已交给总线的100/104帧。

建议保存租约和相关失效版本，在暂存恢复提交前复核；失配逐帧punt/error并释放slot，不能把旧L3报文与新client元数据组合。保留兄弟流进展。见 [lease_safety.json](evidence/lease_safety.json)。

## 4. P1-2：DW reset/disable过早暴露idle，之后仍有目标写入

位置：

- [CHEN清零:207](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/src/models/dw_axi_dmac_tlm.hpp#L207)
- [RESET立即reset_state:239](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/src/models/dw_axi_dmac_tlm.hpp#L239)
- [run_block:281](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/src/models/dw_axi_dmac_tlm.hpp#L281)

reset_state清寄存器/CHEN，但并未停止正在wait总线响应的worker；run_block只检查ch_abort_req，不感知reset/CHEN disable。RESET读始终0、CHEN也立即0，软件观察为已空闲后，旧worker仍可继续读写并修改新一代状态。

独立未修改DW模型，256 B搬移，合法内存每次访存1 µs，启动100 ns后执行reset或disable：

| 操作 | 操作后CHEN | 当时已改写字节 | 后续已改写字节 | 结果 |
| --- | ---: | ---: | ---: | --- |
| RESET | 0 | 0 | 256 | FAIL，reset已自清但仍有旧写入 |
| CHEN disable | 0 | 0 | 256 | FAIL，idle观测不代表物理静止 |
| disable+CHABORT | 0 | 0 | 0 | PASS，显式abort路径可停止这条向量 |

该结果不否定Suite22当前显式abort用例；它揭示reset/disable边界尚未安全建模。新driver的is_hw_idle使用CHEN，init又执行无条件reset，不能把这些寄存器值当成普遍的“缓冲可立即回收”保证。

建议在活动时拒绝不允许的reset，或真正排空/停止事务后才自清reset/CHEN；取消待启动事件、隔离reset代际。disable的生效/排空语义与实际IP核对。重用通道/LLI/目标内存前提供明确静止条件，加入reset与复用时刻的尾随写入守卫。见 [dw_quiesce.cpp](dw_quiesce.cpp) 的reset/disable/abort模式。

## 5. P1-3：无效LLI被上报成DMA成功完成

位置：[dw_axi_dmac_tlm.hpp:392](https://github.com/wirelessfan/nat-acc-dev/blob/392f131/u380_vp/src/models/dw_axi_dmac_tlm.hpp#L392)。

遇到LLI_VALID=0，模型直接置DMA_TRF并结束；err_bit保持0，又增加xfers_done。driver reap据此返回COMP_OK和请求的total_bytes，即使数据根本未搬移。固定MAX_LLI_STEPS耗尽也没有明确错误/继续状态，需一并检查。

独立invalid模式下，LLI含合法SAR/DAR、请求256 B、LAST=1但VALID=0：

```text
changed_before=0 changed_after=0 intstatus=2 (DMA_TRF) ok=0
```

不能将“合法硬件停在未就绪LLI”的状态伪装成整个请求成功。应依据目标DW变体实现暂停/待恢复或适当错误，并阻止成功回收账本；完成字节/状态应代表实际执行。补齐VALID/LAST/IOC、链不终止和cycle/超步数的真实设备语义。见 [dw_invalid.log](evidence/dw_invalid.log)。

## 6. 返测次序

1. 先修暂存DMA故障的坏包发布和missing completion，保留逐帧事务/源槽释放安全性。
2. 暂存恢复加入租约/失效复核。
3. DW reset/disable静止与invalid LLI状态修正，明确支持范围。
4. 原始修复提交重跑22/22、既有复现、本文新脚本。Windows最终门禁保持strict-align及原性能阈值。
5. 通过后再收口V0.9.8综合性能与产品通路接入。原生DW当前首先在专用验证固件测试，不将单独Suite22通过解释成全部USB/SDIO固件已迁移。

本轮未修改实现源码，未合并开发分支。发布材料与修复在不同提交，保持可审查。

## 7. 复现命令

先用 [已有统一入口](../v097-daa4c6a/repro/run.py) 的compile步骤，在待验收checkout生成sdio_O2/Os.elf：

```sh
python /path/to/master/reviews/v097-daa4c6a/repro/run.py --repo-root /path/to/target --out-dir /path/to/artifacts --steps compile
cd /path/to/target/u380_vp
python /path/to/master/reviews/v098-392f131/wait_safety.py --artifacts /path/to/artifacts --out-dir /path/to/lease-results --case lease
python /path/to/master/reviews/v098-392f131/wait_safety.py --artifacts /path/to/artifacts --out-dir /path/to/fault-results --case fault
```

392f131上分别退出1、6/6失败和80/112失败；修复后应逐帧完成且错误数据不进入出口。

DW独立模型复现：

```sh
g++ -std=c++20 -DSC_ALLOW_DEPRECATED_IEEE_API -DSC_DISABLE_API_VERSION_CHECK -I<repo>/u380_vp/include -I<repo>/u380_vp/src -I<systemc>/include dw_quiesce.cpp <systemc>/systemc-static.a -o dw_quiesce
./dw_quiesce reset
./dw_quiesce disable
./dw_quiesce abort
./dw_quiesce invalid
```

Windows可加.exe；Linux按本机SystemC库调整链接。前三种模式用于区分reset/disable与显式abort，本机reset/disable/invalid退出1，abort退出0。内存目标故意有正常响应延迟，不注入总线错误，不修改模型。

[evidence](evidence/)保存全量日志、原四项通过、两个安全矩阵和DW独立日志；JSON为实际测量，日志仅脱去本机路径，SHA256按仓库LF字节校验。
