# 02. 设计架构（Design Architecture）

## 1. 工程目录架构

为方便 Windows / Linux 双平台维护与后续扩展，工程采用标准分层结构：

| 目录 | 职责 | 关键内容 |
| :--- | :--- | :--- |
| `include/` | SSOT 头文件与跨模块接口 | `nat_dataplane_spec_v06_3.h`、`u380_mem_map.hpp`、`perfetto_tracer.hpp`、`ul_replay.hpp`、`bidi_replay.hpp`、`n22_vp.hpp`、`n22_rve.hpp` |
| `src/` | SystemC 顶层、回放引擎与 VP++ 桥接 | `sc_main.cpp`、`n22_vp.cpp`、`n22_dma.cpp`、`ul_replay.cpp`、`bidi_replay.cpp` |
| `src/models/` | TLM-2.0 总线、存储与外设模型 | `axi_xbar_tlm.hpp`、`hyperram_tlm.hpp`、`nat_dma1_tlm.hpp`、`dma2_sg_tlm.hpp`、`usb_rndis_tlm.hpp`、`sdio_wifi_tlm.hpp`、`cellular_dtd_tlm.hpp` |
| `src/cores/` | 行为核与控制面占位 | `core0_n45_stub.hpp`（Single-Writer 建表与链处理）、`core2_n22_stub.hpp`（N22 行为级流水线） |
| `firmware/` | 真实 RV32EMAC N22 裸机固件 | `n22_ul_fw.c`、`n22_ul_start.S`、`n22_ul_fw.ld`、`n22_boot.S/.c/.ld`、`n22_dma.S` |
| `tools/` | 跨平台构建与 VP++ 依赖管理 | `build_vp.py`（自动探测或拉取 Win/Linux 工具链）、`vp_plus.py`、`vp_mingw.ld` |
| `scripts/` | 仿真回放、向量生成与量化脚本 | `replay.py`、`bidi_replay.py`、`n22_fw_replay.py`、`n22_elf.py`、`evaluate_ul.py`、`ul_vectors.py` |
| `test/` | 统一自动化回归与单元测试 | `run_all.py`（一键全量回归）、`test_ssot.c`（C11 编译期与双射测试） |
| `docs/` | 架构与测试文档 | `01_PROJECT_GOALS.md` ~ `04_TESTING_AND_REGRESSION.md` |

## 2. SoC 硬件拓扑与内存视图

N22 调度器当前分支、Windows 复审证据和 CMD/RSP 后续开发交接见 [10_N22_SCHED_REVIEW_HANDOFF.md](10_N22_SCHED_REVIEW_HANDOFF.md)。

V0.9.7已验收合并；下一阶段的实施顺序、任务所有权和逐步验收见 [11_V098_IMPLEMENTATION_PLAN.md](11_V098_IMPLEMENTATION_PLAN.md)。

DMA1 通用 CMD/RSP、DMA2 Synopsys AXI DMAC 与 N22 微秒级协作的下一阶段实施入口见 [09_N22_CMD_RSP_DMA_SPEC.md](09_N22_CMD_RSP_DMA_SPEC.md)。U380 驱动快照及来源位于 [reference/dw_axi_dmac_u380](../reference/dw_axi_dmac_u380/README.md)。下图记录现有回归 profile 的拓扑，新增队列和 LLI 的内存预算按新规格核对。

```text
  [USB RNDIS / SDIO Wi-Fi / Eth] ──► [N22 DLM 64KB: 0x1000_0000]
                                          ├── 0x0000..0x01FF: DMA1 Ping-Pong (512B)
                                          ├── 0x0200..0x1FFF: SoA SW Elephant Cache (<=4992B)
                                          ├── 0x2000..0x5FFF: USB/UL Ping (16KB)
                                          ├── 0x6000..0x9FFF: DL/Pong (16KB)
                                          └── 0xA000..0xFFFF: N22 FW .data/.bss/Stack (24KB)
                                                     │
  [Core0 N45 (Single-Writer)] ────► [AXI Crossbar (QoS: PHY=15 > DMA1=12 > N22=8 > DMA2=4)]
                                         ├── [Shared SRAM 64KB: 0x2000_0000]
                                         │     ├── FLT (16KB) + UL 2-Choice Index (32KB)
                                         │     ├── Client Table (256B) + Static Rules (128B)
                                         │     ├── DMA2 Stats (384B) + set_inv_gen (<=128B)
                                         │     └── FW Mailbox (0xF000) / Boot Mailbox (0xFF00)
                                         ├── [HyperRAM x16: 0x4000_0000]
                                         │     └── 256KB Read-Only Hot Table (8192 x 32B) + Packet Pool
                                         └── [DMA1 (0x5000_0000) / DMA2 (0x5001_0000) / DTD (0x5004_0000)]
```

## 3. 双运行模式设计

1. **行为级流水线模式（默认 / `--replay` / `--bidi-replay`）**：使用 `Core0N45Stub` + `Core2N22Stub` 驱动完整 TLM-2.0 总线与外设，支持高吞吐 3,000~16,000 包压测、5 种调度对比与 Perfetto 5 泳道轨迹导出。
2. **真实 ISS 固件模式（`--elf` + `--profile natacc_target`）**：挂载 JKU `RISC-V VP++` `rv32::ISS`（RV32EMAC，关闭 DMI，保留每条取指与数据访存的真实 TLM 延迟），既支持独立裸机 ELF 启动，也支持通过共享 SRAM 邮箱直接执行真实包级转发固件。

## 4. V0.9.8 架构探索阶段性总结：我们在哪里与要去哪里

本节汇总截至 **2026-12** 的 V0.9.8 阶段架构探索成果、权威验收基线、待评审关键问题与下一阶段演进路线，作为下周架构评审与后续分批落地的统一索引。详细实验与设计见 [14_V098_POST_STAGE3_OPTIMIZATION.md](14_V098_POST_STAGE3_OPTIMIZATION.md)、[16_V098_P0_DW_OPT_REPORT.md](16_V098_P0_DW_OPT_REPORT.md)、[19_V098_P1_CMDQ_OPT_REPORT.md](19_V098_P1_CMDQ_OPT_REPORT.md)、[21_V098_P2_RESUME_LATENCY_REPORT.md](21_V098_P2_RESUME_LATENCY_REPORT.md) 与 [22_V098_P2_ASYNC_COVERAGE_DESIGN.md](22_V098_P2_ASYNC_COVERAGE_DESIGN.md)。

### 4.1 我们在哪里：最新探索架构与已完成里程碑

V0.9.8 围绕 **Core0 N45（Single-Writer 控制面）+ Core2 N22（200 MHz RV32EMAC 零缓存数据面中继）** 与 **双 DMA 异步流水**完成了端到端架构收敛：

- **DMA1 通用 CMD/RSP 异步环**：32 B CMD / 32 B RSP 异步解耦 HyperRAM 256 KB 只读热表查表与大块搬运（支持 OOO `COPY`/`CSUM16` 及多等待者去重），配合 `WAIT` 语义与 3 级 RTC 调度器（`HIGH_REAP`/`HIGH_DL`、`MED_UL`、`LOW_DIAG`）加 WFI 空闲让出，将长延迟 Miss（20 us COPY）与 SDIO Credit 等待（400 us）下的 N22 CPU 阻塞占比分别从 **100.0% 降至 33.3% / 17.8%**。
- **DMA2 原生 Synopsys DW AXI DMAC**：支持 `SYNC` / `ASYNC` / `HW_SG` 64 B LLI 硬件链表模式，将长稳态搬运开销从 N22 轮询中剥离。
- **零缓存 SoA 软件大象流缓存**：在 64 KB DLM 内以固定 16 上下文包池（`16 × 128 B = 2,048 B`）与 `<= 4,992 B` SoA 缓存实现热点锁定与有界老化，兼顾稳态命中率与热点快速切换。

| 阶段 / 批次 | 核心变更 | 关键量化收益与防回退守卫 | 合入状态 |
| :--- | :--- | :--- | :--- |
| **Cache 试用期老化** (`5fe1090`) | 有界老化 + 准入逃生机制 | 稳定大象流 `90/90` 命中（`DMA1=63`）；热点切换命中率从 `0%` 恢复至 `96%–98.3%`（`DMA1 <= 15`） | 已合入 `master` |
| **Stage 3 评估闭环** (`51db2aa`) | 全矩阵功能与抗篡改验收 | Stage 3 `2,234/2,234` PASS；输入审计 `38/38` PASS；坏载荷/错序/非法参数全部拒收 | 已合入 `master` |
| **P0：DW `HW_SG` 优化** (`4eb6e76`) | 精简描述符/MMIO/收割冗余 + 修复完成水位提前推进 | 长稳态 DMA 周期差额降低 **~43%**（目标 `>= 25%`）；Andes `-O2` ILM 净减 `88 B`；新增 8 项 `n22_dw_completion_guard.py` | 已合入 `master` |
| **P1：CMDQ 高 Miss 优化** (`d8ac906`) | 精简上下文/发布/收割路径 + `MED_UL` 单帧锁 `n22_sched_lock` | 高 Miss `cyc_nat+sched` 降低 **17.39%–21.75%**，总周期降低 **11.68%–16.12%**；消除 `owner/generation` 重复释放；新增 10 项 `n22_cmdq_boundary_guard.py` | 已合入 `master@c609343` |
| **P2 Batch 1：恢复时延探针与设计** (`f9189ec`) | 纯 VP 旁路无扰动探针 `--resume-profile` + 110 次实测 + 异步覆盖设计 | 固件 ILM/DLM/栈增量 **0 B**，OFF/ON 产物 JSON **100% 字节一致**，延迟标定误差 **0.00 us**；`110/110` 测量、`24/24` 与 `2,234/2,234` 回归全过 | 待 Windows + Andes 复验合入 (`codex/v098-resume-latency`) |

### 4.2 权威验收基线（Windows + Andes GCC 14.2.0，`master@c609343`）

- **代码与内存边界**：Andes `-O2` ILM 占用 **`63,520 / 65,536 B`（96.92%，仅剩 `2,016 B`）**；`-Os` ILM 占用 `39,044 / 65,536 B`（59.58%，剩 `26,492 B`）；DLM 静态占用 `14,656 / 24,576 B`（`.data = 0 B`），静态栈余量 **`9,920 B`**（门禁 `>= 4,096 B`）。
- **核心吞吐门禁**：Suite 24 `T4_297B_125us ASYNC` 实测 **`253.38 Mbps`（-O2，门禁 `>= 250`，余量 `+3.38 Mbps`）** / **`226.40 Mbps`（-Os，门禁 `>= 200`）**；`T4_256f_miss` 实测 **`161.70 Mbps`（-O2，门禁 `>= 120`）** / **`138.17 Mbps`（-Os，门禁 `>= 100`）**。
- **P2 恢复时延基线（Linux GCC 12.2.0，`-O2 natacc_cmdq_dw`）**：
  - **空闲 WFI 唤醒极快**：`micro_q1_40us/80us` 总恢复时延 `R->Res` 仅 **`5.64 us`（-O2）/ `7.30 us`（-Os）**（`R->O` `0.45–0.51 us`、`O->W` `2.62 us`、`W->Res` `2.56 us`），确认 WFI 中断唤醒并非瓶颈。
  - **高 Miss 繁忙态放大 6–18 倍**：`t4_256f_miss` `R->Res` p50 `33.60 us` / p99 `37.64 us`；`t4_297b_125us` p50 `82.76 us` / p99 `99.90 us`；`cache_scale_512f` p50 `92.13 us` / p99 `103.04 us`；`sustain_t4_256f_100ms` p50 `95.32 us` / p99 `102.41 us`。
  - **等待根因量化**：`R->O` 中 **97%–99%** 为 `busy_high_dl_batch`；`W->Res` 中 **80%–91%** 为 `same_flow_or_fifo_ahead`；`busy_med_ul_sched_lock` 仅在 `res_inflight_16` 出现 `1/256`；长稳态 `sustain_t2_500ms` Q1..Q4 P99 完全平坦（`218.3 us`，`dQ4-Q1 = +0.00 us`），`sustain_t4_256f_100ms` 由 Q1 `1,605.6 us` 收敛至 Q2..Q4 `289.5–290.2 us`。

### 4.3 下周评审聚焦的 4 项关键问题

1. **Andes `-O2` ILM 仅剩 `2,016 B`（96.92%）**：Linux GCC 12.2.0 与 Andes GCC 14.2.0 存在显著指令尺寸差异（Linux 侧看似剩余 `4,844 B`，不可用作预算依据）。后续任何固件特性必须在 Andes `-O2` 下设硬性预算与 Go/No-Go 底线（建议保留 `>= 512 B` 净余量），并同步评估冷路径 `noinline`/`cold` 或 ROM 分流预案。
2. **`T4_297B_125us ASYNC (-O2)` 吞吐余量仅 `+3.38 Mbps`**：当前 `253.38 Mbps` 距 `250 Mbps` 门禁较近，任何热路径分支、状态机检查或锁开销增量都可能触发回退（如 P1 初版曾跌至 `248.31 Mbps`）。新增异步覆盖必须做到热路径近零侵入。
3. **中途失效 / 缓存淘汰触发的 `sync_refetch` 长尾阻塞**：`micro_ctrl_inv_same_flow_order` 实测 `W->Res` p50 **`526.44 us`** / max **`850.36 us`**（-O2），`-Os` 下高达 **`938.85 us` p50 / `1,266.53 us` max**（触发 `7` 次 `-O2` / `11` 次 `-Os` 真实 `sync_refetch`）；另在 `cache_scale_512f` 观测到 **`259` 次 `sync_ul_lookup`**（普通 UL 同步查询，非 DL 淘汰重取），清晰区分了 Batch 2A（中途失效异步重取）与 Batch 2B（UL Miss 异步化）的真实靶点。
4. **跨优先级资源生命周期与 `-Os` 高压饱和边界**：P1 已通过单帧 `n22_sched_lock` 闭环 `MED_UL`/`HIGH_DL` 重复释放问题；若进一步引入 UL Miss 异步化（统一 16 上下文池），需重点评审 `owner_ref[]` 单一释放点与 `n22_sched_lock` 锁粒度，同时明确 `sdio_credit_defer`（`res_inflight_1/16` 占 `38.3%`，属健康出口背压）与真实调度瓶颈的界限。

### 4.4 我们要去哪里：分阶段收敛路线图

1. **近期第一步（立即执行）**：完成 P2 Batch 1（`codex/v098-resume-latency@f9189ec`）Windows + Andes 独立复验与合入，冻结 `--resume-profile` 回归基线。
2. **Batch 2A（最高 ROI，建议优先推进）**：**中途失效 / 缓存淘汰异步重取**。复用原 DL 上下文原地回退至 `WAIT_RSP`（0 B 上下文池 DLM 增量），限制 `MAX_ASYNC_REFETCH=2` 并支持多等待者去重合并（将 `6 × 100 us` 串行阻塞折叠为 1 次异步拉取），预计 Andes `-O2` ILM 增量 `+220..380 B`。
3. **Batch 2B（条件推进，强约束于 ILM 预算）**：**UL Miss 异步化**。在统一 16 上下文池中以 `UL_ASYNC_MAX_CTX=4` 配额复用 `sdi1_dl_miss_ctx_t` 内 11 B 保留字段，DLM 仅增 `+80 B`（`uint8_t owner_ref[16]` + 完整 32-bit `uint32_t owner_gen[16]`），预计 Andes `-O2` ILM 增量 `+650..950 B`；以 Andes `-O2` 实测剩余 ILM `>= 512 B` 且不触碰 `T4 250 Mbps` 门禁作为 Go/No-Go 准入线。
4. **流片前收敛与硬件交接**：完成 Andes 实板硅前/硅后时延与 ILM 标定（对比 VP++ TLM 预测误差）、固化 DMA1 CMD/RSP 与 DW AXI DMAC 硬件契约及 18 项永久自动化守卫（8 项 DW + 10 项 CMDQ），向 RTL/DV 团队完成正式架构交接。
