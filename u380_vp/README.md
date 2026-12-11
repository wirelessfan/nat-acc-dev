# U380 5G NR RedCap MiFi — SystemC / TLM-2.0 虚拟原型（VP）Skeleton 工程

本目录为 **U380 V0.6.3 零硬件 Cache 双轻量 DMA + 软件大象流缓存架构** 的纯开源 SystemC / TLM-2.0 虚拟原型骨架工程，可直接独立入库，用于：
1. **Day 1 立刻出图**：开箱内置 Core2（N22）行为状态机 + DMA1（NATDMA）+ DMA2（SG-DMA）+ HyperRAM 争用模型 + USB RNDIS 节拍发生器，编译运行即可导出 **Perfetto 5 泳道交互时序图（`u380_trace.json`）**；
2. **无缝替换真实核跑 ELF**：`cores/` 下的 `Core0 (N45)` 与 `Core2 (N22)` 预留标准 TLM-2.0 Initiator Socket 与中断口，可直接接入开源 **`RISC-V VP++`（RV32IMAC / RV64GC）**、`Xilinx libsystemctlm-soc` 或 Verilator **lowRISC Ibex**，运行真实 FreeRTOS 与 `nat_dataplane_spec_v06_3.h` 快路径固件；
3. **平滑扩展外设**：已预留 `SDIO Wi-Fi`（本地桥接 / 突发注入）与 `Cellular DTD`（含 `CID/PDN_ID` 预留 IMS 语音高优队列）TLM-2.0 外设骨架。

## 目录结构

```text
u380_vp/
├── CMakeLists.txt                   # 标准 CMake 构建脚本（C++17 + SystemC 2.3.x / 3.0）
├── Makefile                         # 轻量 Makefile（无 CMake 时可直接 make）
├── README.md
├── include/
│   ├── nat_dataplane_spec_v06_3.h   # V0.6.3 SSOT 唯一事实源头文件（8,192 流 / 16 终端 / 软件缓存）
│   ├── u380_mem_map.hpp             # 统一 32-bit SoC 地址空间、IRQ 映射与 DLM/SRAM 编译期越界断言
│   └── perfetto_tracer.hpp          # 零依赖 Perfetto / Chrome Trace JSON 5 泳道导出器
├── models/
│   ├── axi_xbar_tlm.hpp             # TLM-2.0 AXI Crossbar（地址译码 + QoS 优先级）
│   ├── hyperram_tlm.hpp             # HyperRAM/DDR 延迟与带宽排队模型（L=100~300 cyc）
│   ├── nat_dma1_tlm.hpp             # DMA1 (NATDMA): 0x24 MMIO + 14-bit idx + Outstanding>=4 32B 预取 + IRQ1
│   ├── dma2_sg_tlm.hpp              # DMA2 (SG-DMA): 16 KB 零拷贝搬移 + 16x24B (384 B) 统计钩子 + IRQ2
│   ├── usb_rndis_tlm.hpp            # USB RNDIS 16 KB Ping-Pong 发生器（预留 .pcap / TAP 接口）
│   ├── sdio_wifi_tlm.hpp            # SDIO Wi-Fi 虚拟外设骨架（预留本地桥接与 Policer 测试）
│   └── cellular_dtd_tlm.hpp         # Cellular DTD 虚拟外设骨架（预留多 PDN / IMS 高优队列）
├── cores/
│   ├── core0_n45_stub.hpp           # Core0 (N45) 控制面占位（初始化 256 KB 热表 / 256 B Client 表 / RCU）
│   └── core2_n22_stub.hpp           # Core2 (N22) 行为状态机（SW 大象流缓存 + S1 → DMA1 → S2 并发 → IRQ1 → S3 → DMA2）
└── src/
    └── sc_main.cpp                  # 顶层装配与 CLI 参数（支持扫描 L / DMA2 带宽 / 速率）
```

## 快速编译与运行（Ubuntu 22.04 / 24.04）

### 1. 安装 SystemC（任选其一）
```bash
# 方式 A：Ubuntu 官方包（最快）
sudo apt-get update && sudo apt-get install -y g++ cmake make libsystemc-dev

# 方式 B：从 Accellera 源码编译 SystemC 2.3.4 / 3.0.0 到 /opt/systemc
# export SYSTEMC_HOME=/opt/systemc
```

### 2. 编译与运行
```bash
cd u380_vp
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)

# 运行 5G NR RedCap 上行 110 Mbps 仿真（L = 300 cyc, DMA2 = 200 MB/s），导出 Perfetto 轨迹
./build/u380_vp --sim-us 3000 --latency-cyc 300 --dma2-bw-mbps 200 --trace-out u380_trace.json
```

### 3. 查看 5 泳道交互时序图
打开浏览器访问 `https://ui.perfetto.dev`，将生成的 `u380_trace.json` 拖入页面即可交互缩放查看 `USB_RNDIS`、`N22_CORE2`、`DMA1_NAT`、`DMA2_SGDMA`、`CELL_DTD` 五条泳道的纳秒级并发重叠与总线争用毛刺。

## 接入真实 RISC-V 固件（`RISC-V VP++` 集成指引）

1. 使用标准 RV32 工具链编译 N22 固件（关闭 Andes 专有指令以兼容开源 ISS）：
   ```bash
   riscv32-unknown-elf-gcc -march=rv32imac -mabi=ilp32 -O2 -Iinclude ...
   ```
2. 将 `cores/core2_n22_stub.hpp` 中的 `Core2N22Stub` 替换为 `RISC-V VP++` 的 `ISS`（`rv32imac`），将其 `instr_mem` / `data_mem` TLM-2.0 Initiator Socket 绑定到 `axi_xbar_tlm`，并将 `irq1_dma1` / `irq2_dma2` / `irq_usb` 接到 PLIC 即可。
3. N22 固件在 `S1 / S2 / S3` 入口出口向虚拟打点寄存器 `TRACE_MMIO_BASE (0x5005_0000)` 写事件码，即可与硬件外设共享同一份 Perfetto 时间轴。
