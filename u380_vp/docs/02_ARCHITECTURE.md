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
