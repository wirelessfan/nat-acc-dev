# 278a26c Windows 验收：暂缓合并

后续修复 [2124871 已通过Windows验收](../v097-2124871/README.md)，本页P1/P2已闭环。本页保留旧提交的复现证据，不再作为当前分支的阻塞结论。

2026-12-15。目标 `278a26c4ceb81902f52b0ac0c89b96dfe82b8ce7`，增量 `daa4c6a..278a26c`。Windows + Andes GCC 14.2.0，RV32EMAC / ILP32E，200 MHz。原始源码，无诊断头覆盖，保留标准 strict-align 编译。

**项目全量 19/19 PASS，上轮独立 6 项失败检查全部闭环；扩展验收发现新的 P1 失效顺序回退，另有 1 项 P2 测试配置问题，暂不合并。**

## 给 Gemini 的下一步

1. 保留 278a26c 已通过的修复，不回退计时、clone 帧识别或性能门禁。
2. 修复下述 P1：已发布的控制失效必须在相关报文的新 cache 查询前生效。不能依赖同优先级 round-robin 的偶然顺序。
3. 把 repro_control.py 的三出口 × 两优化 × 四时序矩阵加入回归，并继续跑 Windows 19/19。
4. 修正新增 19B 守卫的参数名称和实际确认延迟断言。
5. 当前仍在 feat/v097-n22-rtc-sched；本次只上传验收报告/复现代码，没有把调度器分支合入 master。通过后再推进 Spec 09 的 V0.9.8 异步包上下文。

上轮完整背景在 [v097-daa4c6a/README.md](../v097-daa4c6a/README.md)，后续 CMD/RSP 在 [Spec 09](../../u380_vp/docs/09_N22_CMD_RSP_DMA_SPEC.md)。

## 已通过的验收

| 项目 | 本轮结果 |
| --- | --- |
| python test/run_all.py | 19/19 PASS，退出码 0 |
| T4 既有门禁 | 254.710891 Mbps ≥250 Mbps；DL P99 约419.1 µs |
| mixed USB/SDIO T2，O2/Os，bg0/bg2000 | 六阶段误差约0，均通过原独立门禁 |
| 尾部 WFI | O2 credit-wait 用例 busy 从约1305 µs 降至294.477 µs，959.194 µs 休眠未再计入 busy |
| .su clone 识别 | O2/Os 激活器均正确取32 B，19B 公式边界1828 B |
| 19B 产品场景运行栈水位 | O2 最大1476 B，Os 最大1492 B，低于当前公式边界 |
| 独立上轮检查脚本 | 0 项失败，退出0 |
| diff --check | PASS |

仍不宣称任意调用图/编译器组合下的形式化最坏栈证明。当前允许的嵌套路径、实际构建及运行水位已按本轮回归检查。

## P1：失效与 DL 同时 ready 时，先处理报文导致陈旧 cache 误转

代码位置：

- [外部 IRQ 同时 post HIGH_REAP/HIGH_DL](https://github.com/wirelessfan/nat-acc-dev/blob/278a26c/u380_vp/firmware/n22_sdio_fw.c#L375)
- [HIGH_REAP 消费失效](https://github.com/wirelessfan/nat-acc-dev/blob/278a26c/u380_vp/firmware/n22_sdio_fw.c#L2273)
- [HIGH_DL 开始处理前未确保失效已排空](https://github.com/wirelessfan/nat-acc-dev/blob/278a26c/u380_vp/firmware/n22_sdio_fw.c#L2293)
- [调度器同级 round-robin](https://github.com/wirelessfan/nat-acc-dev/blob/278a26c/u380_vp/include/n22_rtc_sched.h#L218)

本次优化让外部 ISR 直接同时投递 task0 HIGH_REAP 和 task1 HIGH_DL。两者同属 HIGH，轮转游标可能先选 DL。DL cache-hit 路径不会重新读取已经被清掉 VALID 的 HyperRAM entry；如果失效尚未消费，它仍按旧 cache 转发。最终失效统计仍为1，不能靠最终计数检测误转。

### 独立输入

每个用例只有一个流，无 UL、无静态规则，三个 DL 包：

- 10 µs：首包 DMA 查表，预期 DL_DMA_HIT(6)。
- 100 µs：预热后命中，预期 DL_CACHE_HIT(7)。
- 200 µs：Core0 执行 flow_evict 并发布 ctrl_inv_ring/门铃。
- 200 + delta µs：第三包，delta 取 0 / 0.1 / 0.5 / 1.0。

0.1/0.5 µs 用例明确在驱逐发布后才到包，非驱逐前已开始处理的在途包。要求第三包 PUNT_ENTRY(15)，实际转发2帧。

24 项矩阵覆盖两优化等级、Pure L3/USB/SDIO 三出口、四个 delta：

| 优化 / 出口 | delta 0 / 0.1 / 0.5 | delta1 |
| --- | --- | --- |
| O2，Pure L3 | 第三包均错误DL_CACHE_HIT(7)，转发3帧 | 正确PUNT_ENTRY(15) |
| O2，USB | 同上 | 正确 |
| O2，SDIO | 同上 | 正确 |
| Os，Pure L3 | 正确 | 正确 |
| Os，USB | 错误DL_CACHE_HIT(7)，转发3帧 | 正确 |
| Os，SDIO | 同上 | 正确 |

**278a26c：15/24 FAIL；daa4c6a ELF 对照：24/24 PASS。** 对照使用同一新 VP 宿主、同一场景，仅切换两版本原始编译 ELF，隔离固件调度差异。生命周期、计数排空正常，控制失效最终均消费1项；问题是失效前错误的查表顺序与多转发1帧。

O2/Pure L3/delta0.5 的指令跟踪显示（绝对VP时间，epoch约160 µs）：

| 时刻 | 执行 |
| --- | --- |
| 360.020 µs | trap进入，控制失效已发布 |
| 360.900 µs | 后续trap进入，DL已就绪 |
| 362.405 µs | sdi1_task_high_dl |
| 362.665 µs | process_dl_batch，第三包使用旧cache |
| 372.761 µs | sdi1_task_high_reap，失效在误转后才被消费 |

修复可以在数据面 cache 查询入口建立失效检查点，或保证控制失效 gate 排空后才将相关数据阶段置ready。单纯“先post HIGH_REAP，再post HIGH_DL”不足以确保执行顺序。保留短临界区与共享资源所有权，避免通过长时间全局关中断处理。

返测必须同时检查逐包 action、出口帧数和失效计数，保持未受影响流能够继续命中；不仅检查所有工作最终排空。

## P2：新增 tail-WFI 守卫写了未被模型识别的参数名

位置：[n22_sched_verify.py:302](https://github.com/wirelessfan/nat-acc-dev/blob/278a26c/u380_vp/scripts/n22_sched_verify.py#L302)。

脚本设 `sdio_cfm_delay_us=400`，模型实际加载 `sdio_cfm_us`（[n22_sdio_host.hpp:127](https://github.com/wirelessfan/nat-acc-dev/blob/278a26c/u380_vp/src/n22_sdio_host.hpp#L127)）。场景生成器已有 sdio_cfm_us=15，未知键被忽略，故此守卫并未使用声称的400 µs确认延迟。

独立参数对拍：

| 优化 | 实际确认延迟 | 固件信用等待 | stalls |
| --- | ---: | ---: | ---: |
| O2，原错误键 | 15 µs | 484.471 µs | 13 |
| O2，正确键 | 400 µs | 12664.980 µs | 61 |
| Os，原错误键 | 15 µs | 469.326 µs | 13 |
| Os，正确键 | 400 µs | 12527.650 µs | 61 |

两种配置均有等待，不能说原守卫完全没触发信用等待；遗漏的是规定的延迟角点。正确400 µs对照生命周期正常，CPU余量约85.9%/82.9%。尾部WFI功能修复另由上库独立指令跟踪用例实证通过，因此该项属于测试配置问题。

建议修正名称，断言实际profile字段/等待确实触发。未知场景键的拒绝或告警可另行完善。

## 已延期的 HOL 限制

SDIO 缺信用占着 HIGH_DL 阻塞后续USB仍按上轮约定留到 V0.9.8 固定包上下文/FSM改造。本轮不把它重复列为新的合并阻塞项，也不把 fsm_yields 计数解释成已实现异步让出。

## 如何复现

脚本均不改固件源码。先用 [上轮统一入口](../v097-daa4c6a/repro/run.py) 为目标checkout生成 ELF：

```sh
python /path/to/master/reviews/v097-daa4c6a/repro/run.py --repo-root /path/to/target-checkout --out-dir /path/to/results --steps compile
```

然后切到目标checkout的 u380_vp 运行：

```sh
python /path/to/master/reviews/v097-278a26c/repro_control.py --artifacts /path/to/results --out-dir /path/to/control-results
python /path/to/master/reviews/v097-278a26c/repro_guard_key.py --artifacts /path/to/results --out-dir /path/to/key-results
```

repro_control.py 是验收断言，278a26c 返回1、15/24失败；修复后应返回0、24/24通过。repro_guard_key.py 用于两种参数的定位对照，会输出实际参数值与等待量，不替代主验收。

Windows 用 py -3.12；Linux 用 python3。最终性能门禁仍需 Windows + Andes GCC 14.2.0。切换版本请使用各自独立输出目录，勿混用ELF与结果。

[evidence](evidence/) 提供全量日志、矩阵结果、旧版对照和上轮独立验收摘要。日志仅脱去本机安装/工作区路径，数值未改。SHA256.json 按仓库LF文本字节校验。

本轮未合并或修补开发分支，只提交验收材料，便于 Gemini 直接接手。
