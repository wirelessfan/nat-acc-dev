# U380 5G NR RedCap MiFi — SystemC / TLM-2.0 虚拟原型（V0.9）

本工程为 **U380 V0.6.3 / V0.9 零硬件 Cache 双轻量 DMA + 软件大象流缓存架构** 的跨平台（**Windows & Linux**）SystemC / TLM-2.0 虚拟原型与真实 RISC-V VP++（N22 `RV32EMAC`）协同验证平台。

V0.9.5 设计参考：[RNDIS 与 AIC SDIO 字节格式、黄金向量](docs/06_RNDIS_SDIO_FORMATS.md) · [uni_netbuf、数据流与验收方案](docs/07_UNI_NETBUF_AND_REPLAY.md)

## 目录结构

```text
u380_vp/
├── CMakeLists.txt                   # 跨平台 CMake 构建（Linux libsystemc-dev + Win MSYS2 SystemC 3.0.2）
├── Makefile                         # Linux 轻量 Makefile
├── README.md
├── docs/                            # 完整项目文档
│   ├── 01_PROJECT_GOALS.md          # 项目目标与冻结指标
│   ├── 02_ARCHITECTURE.md           # 目录分层、SoC 内存图与双仿真模式架构
│   ├── 03_KEY_TECH_IMPL.md          # SSOT、2-Choice 溢出链、SW 缓存、VP++ 固件闭环与双平台移植
│   ├── 04_TESTING_AND_REGRESSION.md # 环境搭建、一键回归矩阵与压测命令
│   ├── 05_CALIBRATION_AND_BENCHMARKS.md
│   ├── 06_RNDIS_SDIO_FORMATS.md     # 收发格式与黄金向量
│   └── 07_UNI_NETBUF_AND_REPLAY.md  # 缓冲区、回收和双向建模
├── include/                         # SSOT 与公共头文件
│   ├── nat_dataplane_spec_v06_3.h   # V0.6.3 唯一事实源（8,192 流 / 16 终端 / SW 缓存 / 溢出链）
│   ├── u380_mem_map.hpp             # 统一 32-bit SoC 地址图与编译期 DLM/SRAM 越界断言
│   ├── perfetto_tracer.hpp          # Perfetto 5 泳道 JSON 导出器
│   ├── ul_replay.hpp / bidi_replay.hpp / n22_vp.hpp / n22_rve.hpp
├── src/                             # VP 核心源码与 TLM-2.0 模块
│   ├── sc_main.cpp / n22_vp.cpp / n22_dma.cpp / ul_replay.cpp / bidi_replay.cpp
│   ├── models/                      # AXI Crossbar、HyperRAM x16、DMA1、DMA2、USB/SDIO/DTD
│   └── cores/                       # Core0 (N45) & Core2 (N22) 行为核占位
├── firmware/                        # 真实 RV32EMAC N22 裸机固件
│   ├── n22_ul_fw.c / n22_ul_start.S / n22_ul_fw.ld   # 上行快路径 C 固件（VP++ 包级实跑）
│   └── n22_boot.S/.c/.ld / n22_dma.S                 # 启动自测与 RV32E DMA 叶函数
├── tools/                           # 跨平台构建与 VP++ 依赖拉取
│   ├── build_vp.py / vp_plus.py / vp_mingw.ld
├── scripts/                         # 回放、向量生成与量化脚本
│   ├── replay.py / bidi_replay.py / n22_fw_replay.py / n22_elf.py / evaluate_ul.py / ul_vectors.py
└── test/                            # 统一自动化回归测试
    ├── run_all.py                   # 一键运行全部 7 项 C11/VP/VP++ 回归
    └── test_ssot.c                  # SSOT 编译期与 32,768 端口双射单元测试
```

## 快速开始（一键全量回归）

在仓库根目录执行（Windows PowerShell 将 `python3` 替换为 `py -3.12`）：

```bash
python3 u380_vp/test/run_all.py
```

详细环境依赖、架构说明、关键技术细节与单项测试命令，请参阅：
- [01. 项目目标](docs/01_PROJECT_GOALS.md)
- [02. 设计架构](docs/02_ARCHITECTURE.md)
- [03. 关键技术实现](docs/03_KEY_TECH_IMPL.md)
- [04. 测试与回归](docs/04_TESTING_AND_REGRESSION.md)
- [05 · HyperRAM 校准依据、调度矩阵与历史量化基准](docs/05_CALIBRATION_AND_BENCHMARKS.md)
