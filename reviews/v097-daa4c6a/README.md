# Gemini 接手入口：N22 V0.9.7 → V0.9.8

**当前实施入口：** V0.9.7已验收并合入master@a54ce3e。Gemini下一阶段请直接阅读 [11_V098_IMPLEMENTATION_PLAN.md](../../u380_vp/docs/11_V098_IMPLEMENTATION_PLAN.md)，从最新master建立独立开发分支。以下旧分支状态仅作历史背景。

**最新状态：** [2124871 Windows验收通过](../v097-2124871/README.md)，19/19与独立失效矩阵24/24均PASS，上轮P1/P2闭环，可合并调度器分支。以下278a26c及更早结论是历史复审记录，下一步从2124871验收页继续。

后续验收已完成：请先阅读 [278a26c Windows 验收与新增失效顺序问题](../v097-278a26c/README.md)。该提交全量19/19和上轮独立检查通过，但新增控制失效/入包交叉矩阵15/24失败，当前仍暂缓合并。下文保留本轮上传时的历史背景。

本文件用于在聊天历史丢失后恢复任务。2026-12-15 上传。**先验收现有 V0.9.7 修复，再做 CMD/RSP 流水线。**

## 从哪里开始

1. 工作代码在 [feat/v097-n22-rtc-sched](https://github.com/wirelessfan/nat-acc-dev/tree/feat/v097-n22-rtc-sched)。上传材料时远端最新为 [278a26c](https://github.com/wirelessfan/nat-acc-dev/commit/278a26c)，不是 daa4c6a。
2. GPT 已复验的问题基线为 [daa4c6a](https://github.com/wirelessfan/nat-acc-dev/commit/daa4c6a)。其完整结果在 [evidence/REVIEW.md](evidence/REVIEW.md)。**278a26c 是后续待独立验收修复，本交付没有声称它通过 Windows 回归。**
3. 先阅读本页，再阅读上面的复审和 [Spec 09](../../u380_vp/docs/09_N22_CMD_RSP_DMA_SPEC.md)。DMA2 驱动参考在 [reference/dw_axi_dmac_u380](../../u380_vp/reference/dw_axi_dmac_u380/README.md)。
4. 本目录的脚本、报告和证据提交到 master，是交接材料。V0.9.7 固件尚未因此合入 master。继续现有开发分支，避免再建立层层嵌套分支。
5. 若远端 HEAD 已超过 278a26c，先检查后续提交，不覆盖已有修复。记录实际 HEAD 和脏工作区状态后再复验。

不要从 master 直接重新开发一份调度器。master 当时为 7c8cda2，只包含 V0.9.6 冻结代码及新 CMD/RSP 规格；调度器实现和修复都在上面的开发分支。

## 最小历史与版本关系

| 提交 | 内容 / 状态 |
| --- | --- |
| 8628651 | 已冻结 V0.9.6；18 个回归组 |
| 7c8cda2 | master 上新增 Spec 09 与实际 U380 DW AXI DMA 参考驱动 |
| f3f6ffb、fe4721b、abc82bb、372cba0 | V0.9.7 调度器、数据面迁移、19A/19B、QK/SRP 风格共享栈抢占 |
| daa4c6a | 修复 Andes 启动陷阱等；GPT Windows 全量在 Suite 16 失败 |
| 278a26c | 后续修复 tail-WFI、关机计时、T4 热路径、.su clone；待 GPT 独立复验 |

N22 为 RV32EMAC / ILP32E，当前 VP profile 是 200 MHz、64 KiB ILM、24 KiB 固件 DATA/stack。不要把该 profile 自动等同于实板地址图；实板校准有独立 profile。

原始需求是 2–3 档任务优先级、单共享向低地址增长栈和一级非嵌套 ISR。V0.9.7 已选择 QK/SRP 风格严格 LIFO 任务抢占；同优先级任务互不抢占，ISR 仅短处理/置事件，尾部可激活更高优先级任务。保留当前模型，不需移植完整 RTOS 或增加每任务独立栈。

## daa4c6a 已确认的结果与待验收点

启动 P0 已闭环。Windows Andes GCC 14.2.0 原始源码前 15 组通过，第 16 组失败；补跑 17/18/19 均通过。

| 优先级 | 问题基线实测 | 278a26c 验收要求 |
| --- | --- | --- |
| P1 | T4 244.733 Mbps，低于现有 250 Mbps 门禁 | 标准严格对齐构建恢复门禁；不能仅降低门限或取消对齐保护 |
| P1 | mixed USB/SDIO T2、Os 的阶段误差约 17 µs | 包完成后固件调度尾部尚在运行时，结束测量也能正确结算；bg0/bg2000 均守恒 |
| P1 | trap 尾部任务 WFI 的 958.394 µs 休眠记入 CPU busy | 实际硬件 ISR 与尚未 mret 的 trap 帧分开；休眠不算忙时 |
| P2 | .su 激活器 clone 真实 32 B 被读成 0 | 识别 .constprop/.isra/.part，并验证实际嵌套调用链和运行水位 |

报告中的“原始源码”指 daa4c6a，不是上轮 372cba0 的 volatile 诊断副本。证据文件的测量结论不会因后续代码修改而自动变成通过。

**已明确延期到 V0.9.8 的限制**：SDIO 缺信用时 HIGH_DL 内循环/WFI，后续 USB 仍被阻塞。独立 HOL 用例 USB 从约 23 µs 增至 3.03 ms，字节及生命周期正确。可记录为 V0.9.7 能力限制，但不能称为真实非阻塞 RTC。脚本 hol.py 保留逐字节交叉用例，当前末级 assert 不把 HOL 阈值作为 V0.9.7 阻塞门禁。

## 先跑复验

### 只看已上传的历史证据

无需交叉工具链，在仓库根目录运行：

```sh
python reviews/v097-daa4c6a/repro/run.py --recorded
```

**预期退出码 1，6 项失败**。这是重放 daa4c6a 已记录的门禁结果，不是重新运行仿真。evidence 中的 *_result.json 是仅保留门禁相关字段的投影；summary 和脱去本机安装路径的日志保留原测量数值。完整输入、报文字节和指令跟踪由下面的脚本重新生成。

上传前已用下述统一入口对未修改的 daa4c6a 完整重跑，重新生成相同的 6 项失败检查，确认脚本不依赖原会话临时变量。证据文件的 SHA-256 清单位于 evidence/SHA256.json，目录固定使用 LF 换行。

### 针对待修复分支重新生成结果

已有工作区先保存自己的改动；以下以新 checkout 为例：

```sh
git clone --branch feat/v097-n22-rtc-sched https://github.com/wirelessfan/nat-acc-dev.git nat-acc-review
cd nat-acc-review
git fetch origin
git log -3 --oneline
```

复验脚本随 master 提供。master 尚未同步到开发分支时，下载本交接目录，或将 master 的 reviews/v097-daa4c6a 目录单独取到本地；不必为运行脚本合并整个未验收分支。也可以在同一台机器保留 master checkout 中的脚本，对另一个 checkout 指定 --repo-root：

```sh
python /path/to/master-checkout/reviews/v097-daa4c6a/repro/run.py --repo-root /path/to/nat-acc-review
```

Windows 使用 py -3.12 或 python。Linux 使用 python3。完整流程会构建 VP、编译 O2/Os、生成混合接口/信用等待/指令跟踪/T4/HOL 向量，最后执行独立断言。默认输出到目标 checkout 的 u380_vp/build/review-v097-handoff，不覆盖已上传证据，不修改固件源码。

- 工具链沿用 tools/build_vp.py 的探测，可按项目配置 N22_GCC。**Windows + Andes GCC 14.2.0 是最终验收环境**；Debian 的通过不能代替它。
- 可用 --out-dir 指定绝对输出目录；不同待验收提交用不同目录，避免混用旧结果。
- --steps compile edges instructions perf hol assert 可分步执行，后续步骤依赖前面生成的 ELF/场景/反汇编。
- 默认只跑标准 strict-align。--diagnostic-nonstrict 只用于历史编译开销定位，不计入正式通过结果。
- 指令审计按 ELF 动态取符号，不要求修复后保持原 PC。跟踪文件可达几十 MB，放在忽略的 build 目录。
- assert_review.py 会调用目标版本的 su_max（若存在）检查 clone 帧取数；它不会永久用已知错误的历史 exact-name lookup 来判定新代码。
- 该断言检查必要的不重叠关系，但不替代全部忙闲计量证明或完整静态调用链审计。

再在待验收 checkout 执行项目原有全量：

```sh
cd u380_vp
python test/run_all.py
```

交付请包括实际 HEAD、工具链版本、命令/退出码、19/19 日志和独立脚本结果，不仅给口头 PASS。保留所有原有门禁。

## V0.9.8 接着做什么

用户希望一个包 cache miss 后立即发异步请求并挂起，让不同流的 cache-hit 包继续处理。DMA1 要升级成通用 CMD/RSP 调度器，COPY 是内部功能，后续 checksum 等也走相同命令机制。DMA2 复用 Synopsys DW AXI DMAC 架构，Linux DMAengine / dw-axi-dmac 可作规范参考。

以 [Spec 09](../../u380_vp/docs/09_N22_CMD_RSP_DMA_SPEC.md) 为实现依据，阅读其中默认容量、描述符、IRQ_ARM、错误、epoch 和验收矩阵。该文档是 Draft 1，性能目标不是实板已测事实。

建议分工：

| 任务层 | 职责 |
| --- | --- |
| HIGH_RSP | 小批收割通用 RSP、DMA2 完成、必要信用/失效，按 cookie 唤醒上下文 |
| HIGH_DATA | UL/DL 可运行阶段、cache 查询/替换/填充、提交命令；双向有界轮转 |
| MED_CTRL | 普通控制事务、PUNT 管理、维护 |
| LOW_DIAG | 增量统计与诊断 |

cache 替换/填充由 HIGH_DATA 单一写入者处理。HIGH_RSP 不在任意回调中直接改共享 cache。仅短状态更新用 sched_lock，不能把等待 DMA/信用的整个包处理圈在锁里。

必须落地的协作：

1. 固定包上下文与固定结果槽。WAIT_ENTRY / WAIT_COMPUTE / WAIT_DMA2 后返回调度器；跨返回的数据不能放在退出函数的栈上。
2. try_submit 满环立即返回，已接收请求预留 RSP 信用。完成按 cookie、上下文代际和 queue epoch 路由。
3. MISS → 发 CMD → 处理其他流 HIT → reap RSP → 校验表项/租约失效版本 → 续包。同流同方向保序，不同流可越过等待包。
4. 忙时 N22 主动 fetch/reap，空闲 arm → 屏障 → 重查队列 → WFI → disarm/reap，避免丢唤醒。
5. DMA2 按实际 DW 通道寄存器和 64 B LLI 适配。现有 VP 自定义 16 B SG 接口不可直接称为 DW 兼容。
6. SDIO 信用不足、TX 槽不足和 DMA 等待都变为持久 FSM；包括已延期的 USB/SDIO HOL 隔离。
7. 实测 publish/engine_done/rsp_ready/reap/resume 与处理/搬运重叠，扫描队列满、乱序、错误、控制失效、同流顺序和 WFI 竞态。

先完成 278a26c 的独立复验闭环，确认合并节奏后推进 V0.9.8。不要重写已有功能、放松性能门禁或把未验收修复并入 master。
