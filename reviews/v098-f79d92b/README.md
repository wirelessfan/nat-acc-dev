# V0.9.8 Batch 1–3 / f79d92b Windows 阶段复审

后续状态：[392f131已通过原四项复现与Windows22/22](../v098-392f131/README.md)，本页问题闭环；扩展验收另发现暂存故障/租约与DW状态问题，当前仍暂缓合并。下文保留f79d92b历史证据。

2026-12-15。目标 `f79d92bb2e0c22bb08d105660c366480d9f7ee3e`，范围 `019abd7..f79d92b` 三提交（47af7b3、7a3b443、f79d92b）。Windows + Andes GCC14.2.0 / RV32EMAC / ILP32E / 200 MHz，标准strict-align。原始源文件未修改。

**结论：暂缓合并和步骤4。发现1项P0和3项P1；先修通用RSP并发发布、checksum进位、WAIT隔离范围及既有Windows性能门禁。**

发布报告时远端已出现后续提交941da02（扩大SW cache及批量收割）。本报告只针对固定f79d92b；941da02尚未验收，不应将本轮任何通过/失败数值直接作为其验证结果。修复请基于最新开发分支检查，避免覆盖后续工作，RSP竞争等独立脚本仍应纳入返测。

## 1. 验证状态

| 检查 | 实际结果 |
| --- | --- |
| test/run_all.py | 前15组通过，第16组T4失败，退出1；不能标注Windows21/21 |
| Suite17 / 18 / 19补跑 | 均PASS，退出0 |
| Suite20补跑 | O2/Os及inflight1/2/8均PASS，退出0 |
| Suite21补跑 | O2/Os均PASS，退出0 |
| 独立旧失效矩阵 | 24/24 PASS |
| 独立旧HOL两批次用例 | USB约22.26 /25.76 µs，逐字节和生命周期PASS |
| 独立RSP并发发布 | FAIL，producer=2但仅一槽有响应，退出1 |
| 独立满宽checksum seed | C参考和真实TLM后端均FAIL |
| 独立混合批次/长队列WAIT矩阵 | 12项均字节/生命周期正确；6项混批USB隔离门禁失败，另6项长队列记录到约15 ms源槽等待 |
| diff --check | PASS |

Suite21实测Q1：

| 优化 | B出口完成 | C出口完成 | A RSP_READY |
| --- | ---: | ---: | ---: |
| O2 | 284.78 µs | 296.03 µs | 315.94 µs |
| Os | 310.52 µs | 322.16 µs | 342.08 µs |

证明新验证固件的独立流hit可以越过miss；不能据此认定现有SDIO/USB产品固件已全面使用通用CMD/RSP。当前流水在新的n22_pipe_fw.c中，n22_sdio_fw.c仍有原同步dma1_read_entry()。这是实施范围区别，后续需明确集成里程碑。

## 2. P0-1：多后端并发publish_rsp覆盖同一响应槽

位置：[cmd_rsp_dma1_tlm.hpp:399](https://github.com/wirelessfan/nat-acc-dev/blob/f79d92b/u380_vp/src/models/cmd_rsp_dma1_tlm.hpp#L399)。

COPY worker、CSUM worker和accept线程的立即拒收响应都会调用publish_rsp。函数先以regs_.rsp_prod计算槽位，然后axi_rw写RSP；axi_rw会wait，允许另一SystemC线程在producer尚未递增时进入同一函数。两个响应写入同槽，随后各自递增producer，软件看到一项伪响应/丢失cookie。

独立C++模型用例 rsp_race.cpp，直接使用未修改的CmdRspDma1Tlm：

- CMD cookie101为32 B COPY，cookie202为32 B CSUM16。
- 接受容量4，响应深度32。
- 合法内存后端对RSP写模拟1 µs延迟，其他访存50 ns，制造两个后端发布时间重叠。
- 实测 `rsp_prod=2 slot0=202 slot1=0`，cookie101响应丢失，退出1。
- 此用例只延长合法总线响应，不注入AXI错误或修改被审查代码。跨后端响应竞争属于设备必须处理的正常并发。

建议统一RSP提交仲裁/串行提交器，或明确reserve与commit指针，发布只推进连续已写完的响应。不能简单在写前递增producer，那会提前暴露未完成数据。保持响应信用不变量以及RSP写错后的FAULT/账本/静止语义。立即拒收和abort响应也走同一提交机制。补齐两后端及拒收响应同时完成、slow RSP memory、满环和写错的守卫。

现有Suite20故意把COPY拖慢20 µs，只验证了错开完成的OOO，并未覆盖响应提交重叠。

## 3. P1-1：CSUM16满宽seed首个加法溢出，丢失end-around carry

位置：[u380_cmd_rsp_ssot.h:291](https://github.com/wirelessfan/nat-acc-dev/blob/f79d92b/u380_vp/include/u380_cmd_rsp_ssot.h#L291)，后端调用见 [cmd_rsp_dma1_tlm.hpp:677](https://github.com/wirelessfan/nat-acc-dev/blob/f79d92b/u380_vp/src/models/cmd_rsp_dma1_tlm.hpp#L677)。

Spec09定义param0为32位初始one's-complement累加值。当前uint32_t sum=seed后直接加16位数据，再折叠；seed接近UINT32_MAX时加法先溢出，进位已经丢失。

独立向量：

```text
seed = 0xffffffff
data = ff ff
数学宽累加折叠取反 = 0x0000
当前参考函数与实际TLM结果 = 0x0001
```

csum_seed.c用64位累加作为独立预期，退出1。rsp_race.exe seed模式仅提交一条CSUM16到实际设备，result0=1，退出1，排除RSP并发问题影响。

建议先折叠完整seed再加，或使用足够宽的累加并保留end-around carry。增加0xffff0001/0xffffffff等满宽seed、奇数尾、最大长度。后端与固件共享同一参考函数有利于复用，但不能用它同时构造golden并证明其正确，必须保留独立实现/标准向量。

## 4. P1-2：WAIT仍按批次后缀挂起，混合批次和源池压力继续HOL

位置：

- [保存count-i整个后缀:1469](https://github.com/wirelessfan/nat-acc-dev/blob/f79d92b/u380_vp/firmware/n22_sdio_fw.c#L1469)
- [WAIT队列容量限制/可运行判断:861](https://github.com/wirelessfan/nat-acc-dev/blob/f79d92b/u380_vp/firmware/n22_sdio_fw.c#L861)
- [deferred consumed:313](https://github.com/wirelessfan/nat-acc-dev/blob/f79d92b/u380_vp/firmware/n22_sdio_fw.c#L313)
- [tx_slot_alloc仍循环等待:819](https://github.com/wirelessfan/nat-acc-dev/blob/f79d92b/u380_vp/firmware/n22_sdio_fw.c#L819)

单独后续USB批次在小用例中已改善，这点确认通过。但WAIT上下文保存当前帧到批尾，包含无依赖USB帧；没有逐帧/按流拆分可运行集合。源槽释放仍以保守全序累计，低速未完成SDIO可阻挡后续已完成USB的源槽回收，源池耗尽后新的USB又无法投递。

独立输入都为合法已建流、信用init3/reserve2、确认1 ms，O2/Os × sync/async/hw_sg：

| 场景 | 字节/回收 | USB E2E范围 |
| --- | --- | ---: |
| 同一批次4个SDIO帧后接1个独立USB帧 | 5/5一致，生命周期正常 | 3136.8–3157.8 µs |
| 首批16个SDIO，后续10批×16个USB，超过128源槽 | 176/176一致，生命周期正常 | 15862.7–16163.6 µs |

后一个场景DL源槽累计等待约15375–15591 µs。输入/出口都正确，问题是独立快路径不能在低速WAIT期间持续前进。原Suite21 HOL只覆盖USB位于另一个小批次且源池不满，未覆盖上述边界。

另从代码可见wait_reason=2有判断但未见实际赋值的TX-slot挂起路径，tx_slot_alloc仍在原函数内WFI循环；不应宣称信用和槽位的WAIT都已完成。

建议固定包/每流上下文保存独立进度；批次仅作为输入封装，不把无依赖帧绑在同一个WAIT后缀。可用独立owner/slot完成标记与真正的连续回收前缀、或有界待处理复制池，避免用后续完成数越过尚未释放的源槽。先修所有权后再提升吞吐，防止变成覆写。新增满WAIT队列、源环回绕、混合帧批次、TX槽耗尽、失败/中止和严格同流保序交叉用例。保留逐字节与引用回收断言。

## 5. P1-3：Windows既有T4性能门禁回退

标准原始固件：

- 全量Suite16 Guard3D T4_297B_125us为 **249.253872 Mbps <250 Mbps**，退出1。
- 独立perf.py再次得到相同值；DL P99约412.03 µs，生命周期正常。
- 已冻结2124871同平台为254.256068 Mbps。当前回退约1.97%。

建议定位WAIT调度与额外检查开销，恢复既有门禁。保留strict-align和原阈值，不用Linux的264.66 Mbps替代Andes验收，也不把接近门槛视为通过。

## 6. 还需明确的步骤3范围与守卫

以下为代码审查观察，不额外宣称已构造运行期故障：

- 新流水只实现小型、预解码entry_idx的IPv4/TCP DNAT验证；固定128/256 B、最多64包，不能等同已完成产品UL多级hash链、完整头校验、T1大包和PCAP管线迁移。
- task_high_rsp以DMA2 completed_cnt判断成功，没有读取每请求错误结果；失败DMA2也推进completed_cnt。新增流水必须把载荷失败映射为错误收尾，不能先标FWD再只靠host最终字节比对发现问题。
- HIGH_DATA在一个调用内恢复全部ready context、领取直到上下文满。注册budget=16未限制其逐阶段执行；控制失效仅在任务入口排一次，批内到来的失效需要检查点。后续测RSP_READY→resume和同流异常/重建保序。
- dma1_busy_wait_cycles在退出前直接赋0；它是声明性值，不是独立计时。Q1出口/硬件时间戳能证明该向量流水，不能以该固定值证明全部路径无忙等。
- 目前ctx_gen未成为完整请求匹配的一部分，entry-slot cookie用16位gen。补齐重复/旧epoch/上下文重用的拒绝计数与测试，后续持续负载不能仅靠一次64包短向量说明。
- GateG7有静态布局，Suite21只输出max单函数.su，没有类似Suite19的完整嵌套栈上界；新的上下文/SG/结果区间需保持一致性。

建议先将以上必要安全/范围项写入步骤3交付边界和剩余验收，再进入DW适配，避免同时变更两个硬件接口掩盖根因。

## 7. 复现代码与命令

脚本工作目录为目标checkout的u380_vp。先用旧统一compile入口生成sdio_O2/Os.elf，再运行本目录sdio_wait.py：

```sh
python /path/to/master/reviews/v097-daa4c6a/repro/run.py --repo-root /path/to/target --out-dir /path/to/artifacts --steps compile
python /path/to/master/reviews/v098-f79d92b/sdio_wait.py --artifacts /path/to/artifacts --out-dir /path/to/wait-results
```

sdio_wait.py会输出12项字节/lifecycle/延迟并最后返回非零。6项混批向量只有一个USB包，修复后应USB<100 µs。另6项长队列含160个USB包及实际总线串行开销，作为源槽回收诊断，不套用100 µs门限；应增加同流量无SDIO阻塞的对照，检查额外等待是否由挂起源槽造成。100 µs仅为单包隔离向量验收值，不是任意拥塞负载产品SLA。

C++ RSP模型复现，路径使用绝对路径，SystemC配置沿项目build输出：

```sh
g++ -std=c++20 -DSC_ALLOW_DEPRECATED_IEEE_API -DSC_DISABLE_API_VERSION_CHECK -I<repo>/u380_vp/include -I<repo>/u380_vp/src -I<systemc>/include rsp_race.cpp <systemc>/systemc-static.a -o rsp_race
./rsp_race
./rsp_race seed
gcc -std=c11 -I<repo>/u380_vp/include csum_seed.c -o csum_seed
./csum_seed
```

Windows输出加.exe；Linux使用本机SystemC库链接参数。两个C++模式和C参考在本提交都预期退出1，修复后退出0。RSP竞争模式检查两个不同cookie各有一个实际响应；seed模式检查单请求result0=0。

[evidence](evidence/)保存全量失败日志、补跑17–21日志、Suite21结果、独立RSP/seed日志、WAIT矩阵、24项失效与原HOL对照。路径已脱敏，数值未改。未提交生成ELF/大体积指令跟踪，不修改或合并开发分支。

**下一轮优先：P0 RSP串行发布 → checksum独立golden → WAIT所有权/混批/长队列 → Windows性能恢复；然后再送审步骤4。**
