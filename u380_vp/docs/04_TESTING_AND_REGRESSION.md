# 04. 测试与回归（Testing & Regression）

## 1. 环境准备

### Linux（Ubuntu 22.04+ / Debian 12+）
```bash
sudo apt-get update && sudo apt-get install -y g++ cmake make libsystemc-dev \
  libboost-iostreams-dev nlohmann-json3-dev gcc-riscv64-unknown-elf
```

### Windows（PowerShell + MSYS2 UCRT64）
- 安装 Python 3.10+、CMake、MSYS2 UCRT64（GCC、binutils、`mingw32-make`）；
- 可选设置 `$env:N22_GCC` 指向 AndeSight `riscv32-elf-gcc.exe`（若未设置将自动搜索 `PATH`）；
- 首次构建时 `tools/build_vp.py` 与 `tools/vp_plus.py` 会自动拉取并校验 SystemC 3.0.2、VP++ 与 Boost。

## 2. 一键全量回归

在仓库根目录执行（Windows 将 `python3` 替换为 `py -3.12`）：

```bash
python3 u380_vp/test/run_all.py
```

`run_all.py` 按顺序执行 7 项核心验证，任一项失败立即返回非零退出码：

| 序号 | 测试项 | 覆盖范围与验收标准 |
| :--- | :--- | :--- |
| **1/7** | `test/test_ssot.c`（`SETS=8/16/32`） | 32,768/32,768 WAN 端口双射、UL 溢出位、原地修改失效、DLM 编译期不越界 |
| **2/7** | `scripts/replay.py` | V0.8.1 8 包 UL 冒烟（冷启动、SW 缓存命中、UDP 有/无校验和、3 类 PUNT，969 B 逐字节校验） |
| **3/7** | `scripts/n22_elf.py` | V0.8.1 VP++ RV32EMAC 裸机启动、`.data/.bss`、`x16` 非法寄存器陷阱 `mcause=2` 与 `MRET` |
| **4/7** | `scripts/bidi_replay.py --mode smoke` | 10 包双向冒烟（UL + DL O(1) 反解 + 共享缓存 + 强制 2-Choice 溢出链 + DL PUNT） |
| **5/7** | `scripts/bidi_replay.py --mode redcap330` | 3,000 × 1,460 B 双向满载压测（实测 **UL 110.03 + DL 220.06 = 330.10 Mbps**，全字节校验） |
| **6/7** | `scripts/n22_fw_replay.py --demo smoke` | 真实 RV32EMAC C 固件（`n22_ul_fw.elf`）在 VP++ 中跑通 8 包 UL 冒烟（969 B 逐字节校验） |
| **7/7** | `scripts/n22_fw_replay.py --demo interleaved` | 真实固件跑通 16 流 160 包轮转（32 次 DMA1 + 128 次缓存命中，47,520 B 逐字节校验） |

## 3. 单项量化与 PCAP 回放命令

```bash
# 完整上行调度矩阵量化（serial / event / hybrid / spin / rv32）
python3 u380_vp/scripts/evaluate_ul.py

# 使用本机 Wireshark 上行抓包回放
python3 u380_vp/scripts/replay.py --pcap path/to/uplink.pcapng --lan-ip 192.168.1.12 --limit 1000
```
