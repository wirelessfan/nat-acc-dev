# SystemC 建模框架与方法介绍（图解版）

> **适合读者**：3–5 年经验的嵌入式 / SoC / 网络数据面工程师  
> **数据依据**：`u380_vp/docs/02_ARCHITECTURE.md`、`u380_vp/docs/04_TESTING_AND_REGRESSION.md`、`u380_vp/docs/09_N22_CMD_RSP_DMA_SPEC.md`、`u380_vp/docs/20_V098_P2_RESUME_LATENCY_TASKS.md`

## 1. 为什么在 RTL 之前先搭 SystemC 虚拟原型？

U380 数据面涉及 **N22（RV32EMAC，200 MHz，0 KB DataCache）**、**Core0 N45 控制核**、**Shared SRAM**、**HyperRAM x16**、**DMA1 CMD/RSP**、**DMA2 AXI DMAC** 以及 USB RNDIS / SDIO Wi-Fi / Cellular DTD 多外设并发。若等 RTL 就绪后再联调固件调度和缓存策略，定位周期瓶颈与边界竞争的成本过高。

`u380_vp` 采用 **C++17 + SystemC TLM-2.0（LT / 近似周期建模）** 搭建了可执行虚拟原型，用于提前收敛存储布局、校验总线 QoS 争用，并直接运行真实交叉编译的 RV32EMAC 裸机固件。

## 2. 图解 1：四层建模架构

![u380_vp SystemC 四层建模架构框图](assets/sc_01_4layer_arch.svg)

各层职责清晰解耦，便于按需替换模块或升级精度：

| 层级 | 代表文件 | 核心职责 |
| :--- | :--- | :--- |
| 1. 宿主控制与回放层 | `sc_main.cpp`、`ul_replay.cpp`、`bidi_replay.cpp` | CLI 配置、PCAP / 合成流量回放、驱动 `sc_start()`、挂载旁路观测器 `resume_latency_profiler.hpp`（对固件 0 B 扰动） |
| 2. CPU 核模型层 | `core0_n45_stub.hpp`、`core2_n22_stub.hpp`、`n22_vp.cpp` | N45 桩负责 Single-Writer 建表/删流与失效；N22 支持快速行为桩或加载真实 RV32EMAC `.elf`（JKU RISC-V VP++） |
| 3. 片上总线层 | `axi_xbar_tlm.hpp` | 按优先级 QoS（`PHY=15 > DMA1=12 > N22=8 > DMA2=4`）统一计费多主设备并发争用与排队延迟 |
| 4. 存储、DMA 与外设层 | `hyperram_tlm.hpp`、`nat_dma1_tlm.hpp`、`dma2_sg_tlm.hpp`、`usb_rndis_tlm.hpp`、`sdio_wifi_tlm.hpp`、`cellular_dtd_tlm.hpp` | 模拟片外带宽与延迟、DMA1/DMA2 描述符环与状态机，以及外设报文收发时序 |

## 3. 图解 2：单条异步事务的 7 个时间戳打点

为了定量拆分“软件排队”“DMA 搬运”“回执回收”与“报文续跑”各段延迟，模型在旁路观测器中为单条 DMA1 事务记录 7 个时间戳：

![单条 DMA1 异步事务 7 个时间戳打点链路](assets/sc_02_7timestamps.svg)

* **软件侧打点（蓝）**：`① t_publish`（写 CMD 并敲门铃）、`⑥ t_reap`（软件取走回执）、`⑦ t_resume`（对应报文恢复处理）。
* **硬件侧打点（橙）**：`② t_accept`（推进 `CMD_CONS`）、`③ t_start`（启动总线读写）、`④ t_done`（数据写入完成）、`⑤ t_rsp_ready`（发布 `RSP_PROD`）。
* **核心指标**：
  * 提交到硬件接收：`t_accept - t_publish`
  * 总线搬运与排队：`t_done - t_start`
  * 回执可见到软件回收：`t_reap - t_rsp_ready`
  * 端到端异步挂起时长：`t_resume - t_publish`

旁路打点不占用 N22 固件 `.text`/`.bss`/栈空间，也不改变指令执行时序。

## 4. 图解 3：双运行模式（快速桩 vs. 真实 ISS 固件）

![两种 N22 建模运行模式对比](assets/sc_03_dual_mode.svg)

工程同时保留两种 N22 运行模式，按研发阶段分工：

1. **模式 A：行为级快速桩（`core2_n22_stub.hpp`）**
   * 默认 / `--replay` / `--bidi-replay` 启用。
   * 直接用 C++ 模拟查表、报文改写、DMA 状态机与外设交互，仿真速度极快，适合 3,000–16,000 包压测、边界遍历与调度策略横向对比。
   * 局限：无法测量真实代码体积、栈水位和编译器优化差异。
2. **模式 B：真实指令集核（`n22_vp.cpp` + RISC-V VP++）**
   * 通过 `--elf` 与 `--profile natacc_target` 启用。
   * 加载 GCC 交叉编译生成的真实 RV32EMAC `.elf`，关闭 DMI 以保留每条取指和数据访存的真实 TLM 延迟。
   * 用于测量真实的 ILM/DLM 占用、栈水位（`0xA5A5A5A5`）、`-O2`/`-Os` 差异与中断抢占延迟，是性能门禁与容量验收的权威依据。

## 5. 图解 4：四道建模一致性与验收闭环

![u380_vp 建模一致性与验收闭环](assets/sc_04_verify_loop.svg)

为防止虚拟原型与后续真实芯片实现产生偏差，仓库用四道自动化防线锁定一致性：

1. **SSOT 共享头文件**：C11 固件与 C++17 SystemC 模型共用 `nat_dataplane_spec_v06_3.h`，用 `_Static_assert` / `static_assert` 在编译期锁死结构体大小、字段偏移与对齐要求。
2. **RV32E 译码硬拦截**：N22 仅具备 `x0..x15` 寄存器；VP++ 译码层拦截任何对 `x16..x31` 的非法访问并直接报错，杜绝工具链误配置。
3. **黄金向量与永久守卫**：每次修改均需通过统一回归（RNDIS/SDIO SHA-256 黄金向量、8 项 DW 完成水位守卫、10 项 CMDQ 边界守卫）。
4. **双编译器交叉验收**：Linux GCC 12.2.0 负责日常开发与自动化回归，合入主干前须通过 Windows Andes GCC 14.2.0 的最终实测验收。
