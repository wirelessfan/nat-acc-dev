# fb5fbfd Windows复验：原四项闭环，扩展边界仍有3项P1

2026-12-15。固定目标 **`fb5fbfdcedede2e3703a53ecd2d1b1387e2e58fc`**，开发分支 `feat/v098-cmd-rsp-dw-dma`。范围为上轮验收 `392f131..fb5fbfd`（含架构文档1a19727）。Windows + Andes GCC 14.2.0，RV32EMAC/ILP32E，原始源码、标准strict-align；独立检出构建，未覆盖固件或设备代码。

**全量22/22 PASS；上轮1P0+3P1的原始复现全部通过。新增扩展测试发现3项P1，建议修复后合并。另有1项P2文档范围说明。** 本次只发布审查材料，不修改实现、不合并开发分支。

## 1. 已通过的验收

| 检查 | 本机结果 |
| --- | --- |
| `test/run_all.py` | **22/22 PASS，退出0**，含-O2/-Os |
| 上轮暂存DMA故障 `wait_safety.py --case fault` | **112/112 PASS，退出0**；无损坏包被成功发出、无缺失逐帧完成 |
| 上轮租约失效 `wait_safety.py --case lease` | **6/6 PASS，退出0**；暂存101/102/103返回PUNT_CLIENT_GEN |
| 上轮DW停机/无效LLI `dw_quiesce.cpp` | reset/disable/abort/invalid **4/4 PASS，均退出0**；changed_before/after均0 |
| 原mixed/wrap | **12/12字节与生命周期PASS**；6项mixed USB P99=54.76–66.26 µs，低于100 µs门禁 |
| wrap 176帧 | 全字节一致；源槽等待194.0–304.6 µs，USB P99=1.34–1.73 ms |
| Suite16 T4标准门禁 | **267.88 Mbps ≥250 Mbps**，DL P99=500.5 µs |
| Suite18C G7 | ILM O2=37380 B、Os=22700 B /65536 B；stack_headroom=11264 B |
| Suite19B | 两优化均通过阶段守恒、TAIL-WFI和INV-ORDER；O2 T1=286.75 Mbps、DL P99=653.1 µs |
| Suite21 | O2/Os USB E2E=23.26/26.76 µs；Q1/Q2/Q6/Q7通过 |
| Suite22 | O2 prep/kick/reap=100/94/73 cyc；Os=151/93/80 cyc，现有错误/abort/unaligned向量通过 |
| `git diff --check 392f131..fb5fbfd` | PASS |

证据：[全量日志](evidence/windows.log)、[故障112项](evidence/fault_safety.json)、[租约6项](evidence/lease_safety.json)、[mixed/wrap](evidence/sdio_wait.json)、[编译与产物摘要](evidence/metadata.json)。DW原复现日志也在evidence目录。

原invalid测试只检查“不报DMA_TRF”，不校验实际硬件错误位，因此其PASS不能覆盖下面P1-2。

## 2. P1-1：暂存帧恢复时的流失效检查实际未生效

代码位置：

- [drain_ctrl_inv_ring:616](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/firmware/n22_sdio_fw.c#L616)
- [恢复前依赖set_inv_gen:1227](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/firmware/n22_sdio_fw.c#L1227)
- [暂存时保存版本:1643](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/firmware/n22_sdio_fw.c#L1643)
- [Host flow_evict:987](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/src/n22_sdio_host.hpp#L987)

恢复逻辑只有在共享SRAM `0xC400` 的set_inv_gen改变后才重读动态流表。当前Host flow_evict/flow_add仅修改表项并投递ctrl_inv_ring；固件drain_ctrl_inv_ring仅失效SW cache，双方都没有更新这块版本数组。比较一直相等，重验证分支永远不进入。租约flags/gen检查已经修好，但不能替代流有效性检查。

### 独立复现

沿用上轮租约用例，仅将200 µs事件改为`flow_evict(idx=100)`：同批4帧SDIO+1帧USB，信用3/预留2，确认1 ms。第一帧SDIO和USB先正常完成，另外3帧进入暂存队列。驱逐后应拒绝恢复旧流帧。

**O2/Os × sync/async/hw_sg，6/6失败，脚本退出1：**

- `ctrl_events_applied=1`、`fw_ctrl_inv_processed=1`，确认事件已送达且被固件处理。
- 实际frame101/102/103均action=7，`dma1_kicks=0`，最终`dl_fwd_frames=5`。
- 期望这3帧返回PUNT_ENTRY(15)，只保留已先完成的两帧转发，`dl_fwd_frames=2`。
- `sim_done/lifecycle_ok/dl_count_ok`仍全true；完整排空与字节正确并不能证明策略失效生效。

脚本：[staged_evict.py](staged_evict.py)，[6项结果](evidence/staged_evict.json)，[代表输入](evidence/evict_O2_1_0_scenario.json)，[代表输出](evidence/evict_O2_1_0_result.json)。

建议：在明确的单写者失效路径推进版本或直接标记受影响的暂存上下文；恢复前先处理控制事件，再核对完整流身份。仅补版本自增仍需防止同idx重建到同client但不同port_gen/tuple时将旧的已改写包放行；同时覆盖同set兄弟流保持前进。静态暂存帧目前跳过流版本检查，静态规则撤销/改写也应纳入同一策略并补守卫。后两种情况是代码审查建议，本报告已执行的独立失败矩阵为动态flow_evict六项。

## 3. P1-2：原生DW LLI_INVALID错误位与固定Linux参考不一致

代码：[SSOT:187](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/include/u380_dw_axi_dmac_ssot.h#L187)、[模型:431](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/src/models/dw_axi_dmac_tlm.hpp#L431)、[驱动reap:655](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/include/u380_dw_axi_dma_drv.h#L655)。

SSOT声明严格对齐Linux v6.12固定提交`adc218676eef25575469234709c2d87185ca223a`，但新定义为`LLI_INVALID_ERR=(1U<<14)`。该版本Linux实际为：

- `DWAXIDMAC_IRQ_INVALID_ERR = BIT(13)`：LLI invalid / shadow register error。
- `DWAXIDMAC_IRQ_MULTIBLKTYPE_ERR = BIT(14)`：multiblock type error。

上游原文：[dw-axi-dmac.h:377](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/drivers/dma/dw-axi-dmac/dw-axi-dmac.h#L377)。U380本地参考旧ALL_ERR仅到bit12，没有证据支持把INVALID放到bit14。

### 两个独立检查均失败

1. [dw_contract.cpp](dw_contract.cpp)向空闲通道注入**字面量bit13**硬件状态（不使用被测宏生成输入）：`macro=16384 expected=8192 reaped=0 in_flight=1`，退出1。当前ALL_ERR=0x5FE0排除了bit13，真实错误无法被reap，账本会滞留。
2. [dw_native_invalid.cpp](dw_native_invalid.cpp)在原SystemC无效LLI复现上增加字面量bit13及非bit14断言：模型实际`intstatus=16384`，退出1。证明不仅驱动，模型也在用同一错误定义自洽通过测试。

建议核对本芯片IP手册与Linux对应profile，将SSOT、模型、IRQ mask、reap映射一并对齐；若目标IP确有差异，应定义明确的硬件profile与依据，不能声称同一套位值严格等于Linux。增加独立字面量寄存器守卫，避免模型和驱动共享错误常量导致假通过。

## 4. P1-3：RESET/CHEN等待耗尽后仍初始化成功并丢弃在途账本

代码：[u380_dw_dmac_init:351](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/include/u380_dw_axi_dma_drv.h#L351)。

新增4096次等待循环没有超时后的失败分支。RESET仍为1或CHEN仍非零时，只要ID匹配，函数仍清空所有channel ledger、写CFG使能并返回U380_DW_OK。物理静止前的软件引用保护因此仍有初始化/复位路径缺口。

[dw_contract.cpp](dw_contract.cpp)用volatile MMIO数组模拟“正确ID、RESET持续置位、CHEN=1”的负向设备响应，不依赖线程、调度或模型计时。初始ledger.in_flight=1。实测：

```text
reset rc=0 expected=-4 reset=1 chen=1 cfg=3 in_flight=0 ok=0
```

退出1。预期返回`U380_DW_ERR_TIMEOUT(-4)`，保持旧在途账本，不进行性能寄存器探测与CFG使能。该测试验证驱动超时分支，不能替代已通过的原SystemC停机时序测试。

建议在成功观测RESET=0且CHEN=0之后才初始化账本；预算耗尽立即失败。补慢读事务超过等待预算、RESET故障保持、旧请求仍占用三种边界。

两个驱动检查是主机C++执行相同inline C逻辑，SystemC错误位检查为主机模型测试；以上三项没有被描述成真实硅片测试。结果见 [dw_contract_results.json](evidence/dw_contract_results.json)。

## 5. P2-1：新增架构文档需标明目标方案与当前实测范围

[架构Rev0.5](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/arch/U380_VP_Architecture_Specification_v0.5.md#L106)将16KB ROM+32KB ILM+32KB DLM写为“定型/统一技术基线”，并把现有ELF总大小直接分摊到ROM/ILM。当前实测profile仍是[u380_mem_map.hpp](https://github.com/wirelessfan/nat-acc-dev/blob/fb5fbfd/u380_vp/include/u380_mem_map.hpp#L24)的64KiB ILM/64KiB DLM，主固件链接DATA=0x1000A000..0x10010000；尚没有ROM分段、ROM patch表及新DLM布局的对应链接验收。

另外，CMD/RSP流水与原生DW的Suite21/22使用各自专用固件；SDIO产品固件仍调用同步dma1_read_entry及旧DMA2 profile。已有组件验收不能直接证明其全部集成后的资源与时延指标。文档“同批及后续USB稳定64 µs以内”也超出了已有176帧wrap结果（本机1.34–1.73 ms）。

建议保留硬件目标方案，明确“拟议/待实现/待验收”；列出每项测量对应的固件、profile、输入规模及内存配置。完成ROM/ILM实际分段与统一集成后再冻结相关预算。本项不否定目标内存方案的可行性。

## 6. 复现入口与下一步

在固定fb5fbfd检出中先运行`python test/run_all.py`（cwd为u380_vp）。使用已上库的编译帮助脚本生成独立O2/Os产物：

```sh
# 从u380_vp目录运行；REPO_ROOT是fb5fbfd检出根目录，OUT是输出目录
python ../reviews/v097-daa4c6a/repro/run.py --repo-root "$REPO_ROOT" --out-dir "$OUT/independent" --skip-build --steps compile
python ../reviews/v098-fb5fbfd/staged_evict.py --artifacts "$OUT/independent" --out-dir "$OUT/evict" --case evict
```

若开发分支尚无本review目录，从master取回`reviews/v098-fb5fbfd`等审查材料，或使用另一个master检出的脚本绝对路径；不改被测固件。staged_evict.py必须在被测检出的u380_vp目录执行。修复前第二条命令应返回1（Failed 6/6）。

主机驱动合约检查，include路径指向fb5fbfd源码：

```sh
g++ -std=c++17 -I"$REPO_ROOT/u380_vp/include" dw_contract.cpp -o dw_contract
./dw_contract lli
./dw_contract reset
```

两项修复前均退出1。模型检查使用SystemC3.0.2，编译同上加`-std=c++20 -DSC_ALLOW_DEPRECATED_IEEE_API -DSC_DISABLE_API_VERSION_CHECK`、src及SystemC include路径，链接systemc-static.a；运行`dw_native_invalid invalid`应退出1。上轮dw_quiesce四项则应继续退出0。

请先修复P1-1/2/3并补入Suite，再保留原112故障、6租约、12 mixed/wrap与全量22组回归；P2同步澄清文档。GPT按同一固定新提交复验后再合并。本次没有新建开发分支，也未调整任何性能门限。

所有证据为文本，不包含ELF/二进制或原始大trace；[SHA256SUMS](SHA256SUMS)覆盖本目录除manifest自身外的文件，按提交的LF字节生成。
