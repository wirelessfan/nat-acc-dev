# 01. 项目目标（Project Goals）

## 1. 背景与定位

`u380_vp` 是 **U380 5G NR RedCap MiFi SoC** 的 SystemC / TLM-2.0 软硬件协同虚拟原型（Virtual Platform）工程。工程围绕 **“零硬件 DataCache + 双轻量 DMA + Core2 (Andes N22) 统一数据面 + 本地软件大象流缓存”** 架构构建，用于在 RTL 冻结与流片前完成时序验证、总线争用量化与真实 N22 固件回归。

## 2. 核心量化目标（V0.6.3 / V0.9 冻结基线）

| 指标维度 | 目标规格 | 说明 |
| :--- | :--- | :--- |
| **峰值吞吐** | **330 Mbps 双向并发** | 下行（DL）220 Mbps + 上行（UL）110 Mbps |
| **并发流容量** | **8,192 动态并发流** | 片外 `256 KB` 只读热表（`8,192 × 32 B`），另有 16 条静态端口转发/DMZ 规则 |
| **共享终端池** | **16 终端** | USB RNDIS + Ethernet + Wi-Fi 统一共享；USB + Eth 占用 2 槽时第 15 个 Wi-Fi 拒绝 |
| **硬件成本约束** | **0 KB 硬件 DataCache** | DMA1（NATDMA）仅 ~3–4K 门、0 KB SRAM；DMA2（SG-DMA）复用 64-bit IP + 384 B 统计 |
| **真实固件闭环** | **RV32EMAC 裸机 C 固件** | 直接在 JKU `RISC-V VP++` `rv32::ISS` 上执行 S1/SW Cache/DMA1/S3/DMA2/DTD，逐字节校验零误差 |
| **跨平台可移植** | **Windows & Linux 双端** | 同时支持 Windows（MSYS2 UCRT64 + SystemC 3.0.2）与 Linux（GCC + `libsystemc-dev` 2.3.4 / 3.0） |

## 3. 阶段演进路线

1. **V0.6.3**：完成 8,192 流 / 16 终端 / 软件大象流缓存 SSOT 头文件（`nat_dataplane_spec_v06_3.h`）与编译期 DLM 越界保护。
2. **V0.8.1**：落地基于 D45 FPGA 板测校准的 HyperRAM x16 模型、异步 DTD 调度、RV32E 汇编 DMA 驱动检查以及 `RISC-V VP++` 裸机启动回归。
3. **V0.9（当前）**：打通 **真实 RV32EMAC N22 上行快路径 C 固件在 VP++ 中的包级回放**、**下行 O(1) 15-bit 反解 + 330 Mbps 双向争用回放** 与 **2-Choice 上行溢出链**，并完成工程化目录重构（`src / test / tools / scripts / docs`）。
