# 04 · 测试矩阵、跨平台构建与一键回归

## 1. 环境准备（Windows & Linux）

### Windows（MSYS2 UCRT64 + AndeSight / 交叉 GCC）
- 安装 Python 3.10+、CMake、MSYS2 UCRT64（`gcc`、`binutils`、`mingw32-make`、`curl`、`tar`）。
- 首次运行会自动下载并校验 MSYS2 SystemC 3.0.2（C++20 ABI）、JKU RISC-V VP++、Boost 1.92 与 `nlohmann/json` 到 `u380_vp/build/`。
- RISC-V 交叉编译器自动探测顺序：`N22_GCC` 环境变量 → 本机 AndeSight `nds32le-elf-mculib-v5e` → `PATH` 中的 `riscv32/64-unknown-elf-gcc`。

### Linux / Debian 12（有管理员权限）
```bash
sudo apt-get update && sudo apt-get install -y \
  g++ cmake make libsystemc-dev libboost-iostreams-dev nlohmann-json3-dev \
  gcc-riscv64-unknown-elf
```

### Linux / Debian 12（无 `sudo` 管理员权限构建方式）
当工作站或 CI 容器无 root 权限时，可在用户目录（例如 `$HOME/.local`）完成全部依赖安装：
1. **SystemC 2.3.4 / 3.0.x**：下载 Accellera 源码并安装到用户前缀：
   ```bash
   cmake -S systemc-3.0.0 -B build-sc -DCMAKE_INSTALL_PREFIX=$HOME/.local -DCMAKE_CXX_STANDARD=17
   cmake --build build-sc -j$(nproc) && cmake --install build-sc
   export SYSTEMC_HOME=$HOME/.local
   export CMAKE_PREFIX_PATH=$HOME/.local:$CMAKE_PREFIX_PATH
   export LD_LIBRARY_PATH=$HOME/.local/lib:$LD_LIBRARY_PATH
   ```
2. **Boost iostreams 与 nlohmann/json**：解压头文件/编译 `libboost_iostreams` 至 `$HOME/.local`（`CMAKE_PREFIX_PATH` 自动发现）。
3. **RISC-V 裸机交叉编译器**：解压 xPack `xpack-riscv-none-elf-gcc` 或 SiFive / Andes 预编译包至 `$HOME/toolchains/`，并通过环境变量指定：
   ```bash
   export N22_GCC=$HOME/toolchains/riscv-none-elf-gcc/bin/riscv-none-elf-gcc
   ```

## 2. 一键全量回归（8 组测试套件）

在仓库根目录执行：

```bash
# Linux
python3 u380_vp/test/run_all.py

# Windows PowerShell
py -3.12 u380_vp/test/run_all.py
```

> **完整性强制策略**：默认情况下，`run_all.py` 要求主机 `gcc` 与 RISC-V 交叉编译器均就绪，8 组测试必须全部通过才会返回退出码 `0`；缺少工具链会直接返回非零失败码，杜绝“跳过关键测试却报全部通过”的假绿。仅在明确只需跑行为模型时，可显式传入 `--allow-skip-fw`（此时输出标注 `PARTIAL PASS (FW SKIPPED)`）。

## 3. 回归测试矩阵（V0.9.1）

| 编号 | 测试脚本 / 目标 | 验证内容 | 关键验收指标 |
|---|---|---|---|
| 1/8 | `test/test_ssot.c` (`SETS=8/16/32`) | C11 SSOT 结构体布局、32,768 端口双射、上行溢出、原地失效、DLM 越界断言 | `-Wall -Wextra -Werror` 零警告通过 |
| 2/8 | `scripts/replay.py` | V0.8.1 行为模型 UL 8 包回放 + DTD/N45 链 | `8 decisions, 5 DTD packets, 969 B` 逐字节一致 |
| 3/8 | `scripts/bidi_replay.py --mode smoke` | UL+DL、2-Choice 溢出链、非法 TCP 首部长度、UDP 长度不匹配、静态 8080 端口映射 | 13/13 包逐字节一致，`PUNT_HEADER=2`, `DL_STATIC_HIT=1`, `OVERFLOW_DMA_HIT=1` |
| 4/8 | `scripts/bidi_replay.py --mode contention` | UL/DL 独立队列、同时到包突发、DTD/N45 反压与 DL 抢占 | `dtd_events=60`, `n45_events=60`, `dtd15+depth1` 触发 `dl_preemptions>0` 且 TSV SHA-256 明确变化 |
| 5/8 | `scripts/bidi_replay.py --mode redcap330 --packets 3000` | 5G NR RedCap 330 Mbps 峰值（2:1 DL:UL，含 DTD+N45 链） | `330.095 Mbps`，3,000 包（4.38 MB）逐字节一致，`dtd=1000, n45=1000` |
| 6/8 | `scripts/n22_elf.py` | VP++ RV32EMAC 启动、`.data/.bss`、4 项非法 x16 异常、`MRET` 与 SRAM 签名 | `PASS` |
| 7/8 | `scripts/n22_fw_replay.py --demo smoke --opt O2 --check-negative` | 真实 N22 C 固件 8 包回放 + **负向自测（加载非回放 ELF 必须返回非零）** | 负向退出码非零 + 8 包 969 B 逐字节一致 |
| 8/8 | `scripts/n22_fw_replay.py --demo interleaved --packets 160` (`-O2` & `-Os`) | 真实 N22 C 固件 16 流交织 160 包双优化等级 + ILM/DLM/MMIO/DMA 周期分解 | `-O2` 与 `-Os` 均 160/160 包（47,520 B）逐字节一致 |

## 4. 进阶压测与 Perfetto 时序查看

```bash
# 16,000 包真实 N22 C 固件长稳压测
python3 u380_vp/scripts/n22_fw_replay.py --demo interleaved --packets 16000 --opt O2 --sim-us 500000

# 16 流行为模型多调度策略评估矩阵
python3 u380_vp/scripts/evaluate_ul.py
```

所有运行均在 `u380_vp/build/` 下生成独立输出目录，包含 `report.json`、`packets.tsv` 与 `u380_trace.json`。将 `u380_trace.json` 拖入 `https://ui.perfetto.dev` 即可查看多泳道纳秒级时序与总线争用详情。
