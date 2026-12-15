# daa4c6a Windows 复验

2026-12-15。分支 feat/v097-n22-rtc-sched，HEAD `daa4c6aa9c8cb2ba2bf95474e43a61ba56e309fd`。复审增量 `372cba0..daa4c6a`。Windows + Andes GCC 14.2.0，RV32EMAC / ILP32E / 200 MHz。

**结论：P0 启动陷阱已闭环；本轮仍有 3 项 P1、1 项 P2，暂不建议合并。已约定的 SDIO 等待阻塞单列为 V0.9.8 遗留。**

## 验证结果

| 验证 | 结果 |
| --- | --- |
| 原始源码全量 run_all.py | 前 15 组通过；第 16 组 T4 吞吐门禁失败，退出码 1 |
| Suite 17 单独执行 | PASS，包括 cap=1/4/32 × O2/Os PUNT 隔离 |
| Suite 18 单独执行 | PASS，含首包建流、SDIO watchdog、Gate G7 |
| Suite 19 单独执行 | PASS，含 O2/Os 19A 和全 SDIO T1–T3 19B |
| 独立调度器启动与共享栈测试 | O2/Os 均 PASS，pass_mask=0x1f，C ISR 深度 1、任务/VP trap 深度 3 |
| 独立混合 USB+SDIO T2 计时 | O2 PASS；Os 在 bg=0/2000 均有守恒误差 |
| 独立尾部任务 WFI 计时 | FAIL，休眠区间计入 CPU busy |
| git diff --check | PASS |

所有正式复验均使用原始 daa4c6a 源码，没有上轮 volatile 诊断头覆盖。`perf.py` 另生成一份取消 strict-align 的**诊断编译**用于定位，它不计入正式通过结果。

主工作区仍在 master@7c8cda2，未修改源文件、合并、提交或推送。独立 checkout 的 HEAD 为 daa4c6a。

## 已闭环：P0 Andes 奇地址半字写启动陷阱

调度状态改为字字段，加上统一 `-mstrict-align` 后，标准固件与带 .su 的构建都能正常启动。第 15 组、19A、19B 均通过。异常 fail-fast 和统一裸机参数也已加入。本轮未再遇到上次的奇地址 sh 启动死循环。

## P1-1：Windows 既有 T4 吞吐门禁未通过

位置：[n22_sdio_replay.py:1544](https://github.com/wirelessfan/nat-acc-dev/blob/daa4c6a/u380_vp/scripts/n22_sdio_replay.py#L1544)。

全量在 Suite 16 Guard 3D 的 T4_297B_125us 断言失败：

- 6 ms 输入，4 个 SDIO 客户端，16 流，125 µs 合批，DMA2 async，IRQ 模式。
- 正式统一编译参数：`244.733110 Mbps < 250 Mbps`。
- DL P99 410.033 µs，lifecycle_ok=true，收发计数通过。失败项为吞吐门禁。
- `perf.py` 独立重跑得到相同值，复现稳定。
- 仅取消 strict-align 的诊断编译为 245.641599 Mbps，仍未过门禁。因此不能把问题简单归于严格对齐参数，更不建议直接取消对齐保护作为修复。

建议定位调度、NAT、收割等额外周期并恢复既有性能门禁。若需要改变性能预算，应单独说明编译器与基准变化，不能继续声称 Windows 19/19 PASS。

日志：windows.log、perf.log、perf_strict_result.json。

## P1-2：混合接口 Os 收尾仍丢失未闭合活跃区间，阶段不守恒

位置：

- [reaper_thread 关机:2367](https://github.com/wirelessfan/nat-acc-dev/blob/daa4c6a/u380_vp/src/n22_sdio_host.hpp#L2367)
- [统计导出:2444](https://github.com/wirelessfan/nat-acc-dev/blob/daa4c6a/u380_vp/src/n22_sdio_host.hpp#L2444)

独立 T2，4 用户 / 32 流，USB/SDIO 各半，4 ms，IRQ + 1 ms Tick。使用 compile_fw_with_su() 原始固件：

| 优化 / 后台周期 | cpu_busy_us | 六阶段总时间 | 差值 |
| --- | ---: | ---: | ---: |
| O2 / 0 | 1757.948038 | 1757.948038 | ≈0 |
| O2 / 2000 | 1809.638038 | 1809.638038 | ≈0 |
| Os / 0 | 2121.986373 | 2139.218038 | +17.231665 µs |
| Os / 2000 | 2177.601373 | 2194.628038 | +17.026665 µs |

六阶段按 cycles/frame × total_frames / 200 折算为 µs。Os 误差约 30 cycles/frame，显著超过新守卫的 0.05 cycles/frame。

代码在宿主完成后设 shutdown、固定等待 2 µs 即 sc_stop；报告直接读取 total_active_ns，未结算当前仍打开的活跃区间和阶段。嵌套 trap 修复后，该终止边界依然存在。指令跟踪确认 Os/bg2000 停止时：

- 最后 PC `0xea0`，位于 `n22_sched_activate_locked.constprop.0.isra.0+0x42`。
- 尚有 1 层 trap 未退出，固件仍在执行调度尾部。
- 宿主返回 rc=0，但阶段守恒失败。

现有 19B 全 SDIO 场景通过，没有覆盖本次混合接口终止时机。

建议增加明确的固件退出/排空握手并设置有界超时；在选定统计结束点统一关闭或裁剪当前活动区间和阶段，区分测量窗口与关机诊断开销。报告不能只依赖宿主“所有帧完成”就假定固件已经返回。加入本次 mixed USB/SDIO × O2/Os × bg0/bg2000 交叉守卫。

材料：edges.py、edges_summary.json、instruction_audit.py、instruction_summary.json。

## P1-3：trap 栈非空就拒绝 active=0，把尾部任务的 WFI 计为 CPU 忙时

位置：[handle_active_flag:767](https://github.com/wirelessfan/nat-acc-dev/blob/daa4c6a/u380_vp/src/n22_sdio_host.hpp#L767)。

新增逻辑仅在 `trap_stack.empty()` 时接受固件 active=0。当前 HIGH_DL 可以在 QK trap 尾部运行，它的信用等待函数会清 active 并执行 WFI。此时 C ISR 已结束、CPU 已休眠，但外层 trap 尚未 mret，宿主仍保持 is_active=true。

独立原始固件复现：

- 无 UL，2 个 SDIO DL 包；初始信用 3、预留 2、确认延迟 1 ms。
- 第一 Tick 触发 LOW_DIAG，在其执行中于 1005 µs 投递 DL 批次，引发尾部 HIGH_DL。
- 指令跟踪记录 `process_dl_batch+0x2896` 的 WFI，绝对时间 `1207.620850 → 2166.015000 µs`，间隔 **958.394150 µs**，当时 trap 深度 1。
- 该 WFI 完整位于 CPU 测量窗内。
- 宿主仍报告 `cpu_busy_us=1304.995848`、`cpu_span_us=2000.910000`。
- 忙时 + 仅这一个 WFI 区间 = 2263.389998 µs，已经超过整个 CPU 窗口，证明忙闲发生重叠计费。Sched 阶段也被相应膨胀。

同参数在 900 µs（未处于 LOW 的 trap 尾部）到包时 busy 约 297 µs；1005/1050 µs 时升至约 1305/1260 µs。Os 同样复现该差异。相邻到包时机出现近 1 ms CPU busy 跳变，不能用于 async DMA/CMD-RSP 的余量比较。

建议把“正在执行实际硬件 ISR”和“尚有 trap 保存帧”分开建模。尾部任务/WFI 应遵循固件 active 请求；嵌套 ISR 只覆盖其实际执行区间，再恢复尾部任务此前的忙闲状态。该计时修复可以独立完成，不需要等待 V0.9.8 全部 FSM 改造。

材料：wait_*、instruction_summary.json、assert_review.py。

## P2-1：静态栈计算仍漏读 GCC clone 帧

位置：[n22_sched_verify.py:181](https://github.com/wirelessfan/nat-acc-dev/blob/daa4c6a/u380_vp/scripts/n22_sched_verify.py#L181)。

新公式改善了上轮最大单函数帧估算，但仍以完全匹配函数名 + 缺省 0 读取 .su。Windows GCC 实际输出：

| 项目 | O2 .su 真实名称 / 帧 | 公式取值 |
| --- | --- | ---: |
| 激活器 | n22_sched_activate_locked.constprop.isra / 32 B | 0 B，且公式使用两次 |
| SDIO finalize | finalize_sdio_tx.part.0 / 36 B | 0 B |
| USB finalize | finalize_usb_tx.part.0 / 16 B | 0 B |
| 主分派器 | n22_sched_run_once.constprop / 20 B | 未列入链 |

Os 激活器同样为 clone 名称，漏读 32 B。实际汇编函数名带 .0 后缀，.su 中的名字也不能按纯源函数名直接读取。

本机 19B 的当前公式值为 O2 1688 B、Os 1720 B，实测各产品场景最大 1472 B / 1496 B，尚未溢出。不能把“当前样本水位低于公式结果”当作完整最坏上界证明。

建议识别 .constprop/.isra/.part 克隆，结合实际调用链与静态任务入口计算上界。真正内联消失的函数可按已验证内联处理；不能将存在于 .su 的 clone 静默当 0。补齐 run_once、tail 和可调用 helper 路径。增加“必要帧取数非缺失”的守卫。

材料：compile_summary.json、sdio_*_su.json、.su 与 .dis 文件。

## 已知遗留：SDIO 缺信用阻塞 USB

同意将“可挂起包上下文 + 异步 CMD/RSP + WAIT 返回”作为 V0.9.8 步骤 3 的实现范围，并保留为明确遗留限制。原隔离复现本轮仍为：

| 优化 | USB 单独 | SDIO 缺信用时 USB |
| --- | ---: | ---: |
| O2 | 23.259 µs | 3031.259 µs |
| Os | 25.759 µs | 3044.259 µs |

全部报文字节与生命周期正确。hol.py 保留了交叉用例。

该项可以在清楚记录版本能力边界后纳入 V0.9.8，但本轮新增/残留的计时误差和现有 Windows 门禁失败仍需先修。进入 V0.9.8 前同步 master@7c8cda2 的 Spec 09 与 DMA2 参考驱动。

## 建议处理顺序

1. 修正终止统计快照与尾部 WFI 忙闲归属。
2. 修正 .su clone 取数与嵌套调用链预算。
3. 定位并恢复 Suite 16 T4 性能门禁，使用标准严格对齐参数。
4. 原始修复提交重跑 Windows 全量 19/19，以及本包的混合接口/尾部 WFI 独立守卫。
5. 通过后再进入 V0.9.8 包上下文、CMD/RSP 收割和 DW DMA2 适配。保留原 HOL 验收，不把计数 fsm_yields 当成真实让出。

## 复验材料与运行

工作目录为目标 checkout 的 u380_vp。使用预先构建的 build/vp-n22/u380_vp.exe，依次运行：

```powershell
py -3.12 <本目录>/compile_review.py
py -3.12 <本目录>/edges.py
py -3.12 <本目录>/instruction_audit.py
py -3.12 <本目录>/perf.py
py -3.12 <本目录>/hol.py
py -3.12 <本目录>/assert_review.py
```

assert_review.py 针对保存结果执行门禁，本次返回非零；原始调度器启动会 PASS，未闭环计时、性能及栈取数检查会 FAIL。perf.py 中 non_strict_diagnostic 仅是编译参数定位对照，不是推荐构建。

windows.log 为原始全量失败记录；suite17/18/19.log 为单独补跑记录。reviewed.patch 为本次增量，review_metadata.json 为环境与退出码。

未修改源码或执行合并。运行脚本使用原始分支固件，正式结果中没有诊断头或修补后的固件副本。
