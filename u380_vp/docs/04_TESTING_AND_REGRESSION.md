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

## 2. 一键全量回归（16 组测试套件）

在仓库根目录执行：

```bash
# Linux
python3 u380_vp/test/run_all.py

# Windows PowerShell
py -3.12 u380_vp/test/run_all.py
```

> **完整性强制策略**：默认情况下，`run_all.py` 要求主机 `gcc` 与 RISC-V 交叉编译器均就绪，16 组测试必须全部通过才会返回退出码 `0`；缺少工具链会直接返回非零失败码，杜绝“跳过关键测试却报全部通过”的假绿。仅在明确只需跑行为模型时，可显式传入 `--allow-skip-fw`（此时输出标注 `PARTIAL PASS (FW SKIPPED)`）。

## 3. 回归测试矩阵（V0.9.3）

| 编号 | 测试脚本 / 目标 | 验证内容 | 关键验收指标 |
|---|---|---|---|
| 1/10 | `test/test_ssot.c` (`SETS=8/16/32`) | C11 SSOT 结构体布局、32,768 端口双射、上行溢出、原地失效、DLM 越界断言 | `-Wall -Wextra -Werror` 零警告通过 |
| 2/10 | `scripts/replay.py` | V0.8.1 行为模型 UL 8 包回放 + DTD/N45 链 | `8 decisions, 5 DTD packets, 969 B` 逐字节一致 |
| 3/10 | `scripts/bidi_replay.py --mode smoke` | UL+DL、2-Choice 溢出链、非法 TCP/UDP、静态 8080 & 45000 端口优先映射、非本机 WAN IP 校验 | 15/15 包逐字节一致，`PUNT_HEADER=3`, `DL_STATIC_HIT=2`, `OVERFLOW_DMA_HIT=1` |
| 4/10 | `scripts/bidi_replay.py --mode contention` | UL/DL 独立队列、同时到包突发、DTD/N45 反压、DL 抢占与深度 65 缓冲隔离 | `dtd15+depth1` 触发 `dl_preemptions>0`，深度 65 无串包 |
| 5/10 | `scripts/bidi_replay.py --mode redcap330 --packets 3000` | 5G NR RedCap 330 Mbps 峰值（行为模型，2:1 DL:UL，含 DTD+N45 链） | `330.095 Mbps`，3,000 包（4.38 MB）逐字节一致，`dtd=1000, n45=1000` |
| 6/10 | `scripts/n22_elf.py` | VP++ RV32EMAC 启动、`.data/.bss`、4 项非法 x16 异常、`MRET` 与 SRAM 签名 | `PASS` |
| 7/10 | `scripts/n22_fw_replay.py --demo smoke --opt O2 --check-negative --check-dma-err` | 真实 N22 上行 C 固件 8 包回放 + 负向自测 + DMA2 AXI_ERR 恢复 | 负向 `completed=0/N` 拒收 + DMA2 故障恢复 + 8 包逐字节一致 |
| 8/10 | `scripts/n22_fw_replay.py --demo interleaved --packets 160` (`-O2` & `-Os`) | 真实 N22 上行 C 固件 16 流交织 160 包双优化等级 + 周期分解 | `-O2` 与 `-Os` 均 160/160 包（47,520 B）逐字节一致 |
| 9/10 | `scripts/n22_bidi_fw_replay.py --mode smoke/contention` (`-O2` + DMA2 Err + ABI 负测 & `-Os`) | V0.9.3 N22 原生 DLM 环调度、DL 抢占、DMA2 跨包流水、静态规则快拒、slot-64 越界隔离 | `BID3` ABI 握手与 UL-only 拒收通过；`-O2`/`-Os` 15/15 逐字节一致；`dl_preemptions=60`；66 UL + 10 DL 无串包 |
| 10/10 | `scripts/n22_bidi_fw_replay.py --mode redcap330 --pkt-bytes 297 --packets 480 --n22-mhz 200 --static-rules 16` | V0.9.3 单核全双向 C 固件 330 Mbps @ 297 B, 200 MHz, **16 条满表静态规则** (`-O2` & `-Os`) | `-O2` 330.24 Mbps（真实可调度余量 26.5%），`-Os` 330.13 Mbps（余量 5.5%），480/480 逐字节一致 |

## 4. 进阶压测与 Perfetto 时序查看

```bash
# V0.9.3 静态规则满表扫频（0/1/4/8/16 条，297 B @ 200 MHz，3,000 包）
python3 u380_vp/scripts/n22_bidi_fw_replay.py --mode static_sweep --pkt-bytes 297 --packets 3000 --n22-mhz 200 --opt O2
python3 u380_vp/scripts/n22_bidi_fw_replay.py --mode static_sweep --pkt-bytes 297 --packets 3000 --n22-mhz 200 --opt Os

# V0.9.3 真实 N22 全双向 C 固件 5 包长 × 3 主频 330 Mbps 压测矩阵（16 条静态规则）
python3 u380_vp/scripts/n22_bidi_fw_replay.py --mode matrix --packets 480 --opt O2 --static-rules 16

# V0.9.3 探索模式（关闭 SLA 断言，饱和时输出 INFO 而非 PASS）
python3 u380_vp/scripts/n22_bidi_fw_replay.py --mode redcap330 --pkt-bytes 297 --packets 300 --n22-mhz 200 --dtd-us 30 --no-assert-sustains --opt O2

# 16,000 包真实 N22 上行 C 固件长稳压测
python3 u380_vp/scripts/n22_fw_replay.py --demo interleaved --packets 16000 --opt O2 --sim-us 500000
```

所有运行均在 `u380_vp/build/` 下生成独立输出目录，包含 `report.json`、`packets.tsv` 与 `u380_trace.json`。将 `u380_trace.json` 拖入 `https://ui.perfetto.dev` 即可查看多泳道纳秒级时序与总线争用详情。

## V0.9.4 Patch 1 新增回归套件（11/13 ~ 13/13）

- **11/13 PCAP/PCAPNG 保真校验 & IMIX + 微突发 + 256-bit 全碰撞边界**：
  - `n22_bidi_fw_replay.py --mode pcap`：纯 Python `.pcap` / `.pcapng` 解析器（完整解析 IDB `if_tsresol` 十进制/二进制时间分辨率与 `if_tsoffset`，支持 `DLT_EN10MB` / `DLT_RAW` / `DLT_LINUX_SLL` / `DLT_LINUX_SLL2`）；内置无损原地 DL 重写（保留 TCP Options、序列号及 UDP `0x0000` 校验和）与自动保真自测（10 µs 纳秒级 PCAPNG 间隔 + 169 B 含选项 TCP + UDP 零校验和）。默认 CI 使用仓库内合成的 `synthetic_imix.pcap`（JSON 中显式标注 `is_synthetic: true`），真实抓包可通过 `--pcap <file>` 接入。
  - `n22_bidi_fw_replay.py --mode imix`：40% 64 B / 30% 576 B / 30% 1460 B 混合包长 + 周期性 16 包微突发，并包含 `--static-rules-collision` 256-bit 位图全碰撞压力边界用例。
- **12/13 大并发流表（16..1024 Flows 预热稳态）与精确 Trap 切分中断开销**：
  - `n22_bidi_fw_replay.py --mode flow_scale` 将 `--warmup-packets` 加在 `--packets` 之前。CI 跑 256 + 600 包，长稳评估用 `--warmup-packets 1024 --packets 3072`。吞吐、CPU 周期、余量、排队和 `unique_flows_touched` 覆盖整轮。稳态命中率、DMA1/包和 `unique_flows_touched_steady` 排除预热。
  - `n22_bidi_fw_replay.py --mode irq_eval`：在 ISS `InstructionPort` 精确捕获 `mtvec` 陷阱入口至 `MRET` 退出全区间归属至 `ISR` 阶段，逐包 `minstret`/`mcycle` 与 `cpu_busy_us` 同步按阶段累计（彻底隔离后台负载，回归自动断言 `bg2k` 与 `bg10k` 下同包 `minstret`/`mcycle` 偏差为 `0`），并断言时间守恒 `|sum_pkt_busy_us + scheduler_us + isr_us - cpu_busy_us| <= 0.05`。
- **13/13 N22 实板 `mcycle`/`minstret` 对照校准套件（`u380_silicon` 地址图验证）**：
  - `n22_board_cal.py --emit-board-elf` 在 `--opt O2` 与 `--opt Os` 下均使用独立链接脚本 `n22_board_cal.ld`（`board_silicon=1` 时切换至 `u380_silicon` 32K ILM `0x00200000` / 8K DLM `0x00208000` + UART2 `0x10000020`），并在 VP++ `--profile u380_silicon --until-uart CAL_DONE` 上自动装载运行，逐项核对 8 条 UART `CAL` 输出与 SRAM 的 `minstret` 和 `mcycle`。

## V0.9.5.1 新增回归套件（14/14）

- **14/14 RNDIS 聚合包回放、`uni_netbuf` Type-B 生命周期与批量调度/中断合并**：
  - `scripts/rndis_models.py`：纯 Python RNDIS 44 B 头部封包/拆包独立参考实现，自动校验 478 B RX 聚合与 482 B TX SG 聚合两条 Golden 向量（还原同一组 297 B + 64 B IPv4 TCP 包）及 5 项边界用例（`DataOffset=40`、`DataOffset=0` 拒收、截断短尾保留已提交帧、OOB/PPI 慢路径、整 512 B + 1 B USB 终止字节）。
  - `scripts/n22_rndis_replay.py --mode all --opt O2 --packets 480`（含 `-Os` Golden & Backpressure 复验）：
    - **Golden**：真实 RV32EMAC 固件（`firmware/n22_rndis_fw.c`，`'RND1'` ABI）执行 UL 478 B/482 B + 边界聚合拆包与 DL 482 B / 513 B（整 512 B + 1 B 终止）RNDIS TX SG 封装，逐字节核对输出，并校验 6/6 `owner` 释放与 8/8 `free_owners` 无泄漏。
    - **Backpressure**：16 帧 UL 聚合在 `dtd_depth=2` 下中段暂停/恢复、并发 DL 批次抢占（`dl_preemptions=2`）与 DMA2 `AXI_ERR` 注入恢复，全部 15 UL + 8 DL 帧逐字节一致且 `free_owners=8/8`。
    - **Batch/IRQ Coalescing**：对比 `poll_b1/b8/b16`、`wfi_b16`、`irq_pkt_b1`、`irq_batch_b4/b8/b16` 与 `irq_b16_1ms2k`，分解输出 `Unwrap` / `NAT` / `Encap` / `DMA` / `Sched` / `ISR` 六维周期与 L3/USB 线速率。
  - **V0.9.5.1 Patch 1 专项守卫与四级业务模型（`-O2` & `-Os`）**：
    - `p0_p1_guard`：复现并守卫全部 3 项 P0（80 帧同时到达 DL 64 槽信用反压零串包、16×1460 B 单批超 16 KiB 自动拆分为 15,198 B + 9,118 B 两批、12.44 µs 无 Tick `IRQ+WFI` 零丢唤醒）与 P1（DL 全 PUNT 吞吐严格报 `0.0 Mbps`、UL 声明 17 帧实收 16 帧返回非零失败码、全路径 DMA2 返回值检查、复用 `compile_firmware()` 统一裸机 `-mno-save-restore` 编译参数）。
    - `tiers`：四级产品与压力基线（T1 满速、T1 每包 ACK、T2 4 用户 32 流、T3 16 用户 128 流、T4 297 B 极限包率压力），动态合批（最大 16 帧 / 16 KiB / 50 µs 超时）并逐帧字节校验，输出实际转发 L3 goodput、USB MB/s、UL/DL P99/P99.9 延迟、SW Cache 命中率、DMA1/帧、峰值槽位与反压次数。
  - **V0.9.5.1 Patch 2 事务提交、延迟归因与逐 Owner 校验加固（`-O2` & `-Os`）**：
    - **P0-1 DL DMA2 事务式逐帧提交**：`process_dl_batch()` 改为先写入当前帧头部与载荷，成功后再补写帧间 pad 并原子更新前一帧 `MessageLength`，任一步 DMA2 失败均不污染前序帧；`finalize_dl_tx_agg()` 在 512 B 整倍数的 1 B USB 终止字节写入失败时直接中止发布并递增 `fw_tx_aborts`，且宿主 `dl_l3_bytes` 严格绑定实际发布的 `tx_comp`（`p0_p1_guard` 覆盖 3 帧中段头/载荷故障注入还原干净 715 B 2 帧聚合，以及 512 B USB-term 故障零发布校验）。
    - **P1-1 / P1-2 业务流量与首帧超时合批**：T1/T1_ack1 改为精确反向 ACK 配比、独立逐流 TCP `seq`/`ack` 与共同时间窗（命中 DL 220 + UL 110 Mbps）；动态合批改为无前瞻首帧定时器模型（`[0, 20, 100]` @ `50 µs` 严格在 `50 µs` / `150 µs` 触发），并透传逐帧原始到达时间 `frame_arrivals_us` 同步上报 `mean_agg_wait_us` 与真实端到端 `ul_e2e_p99_us` / `dl_e2e_p99_us`。
    - **P1-3 / P2 逐 Owner 计数与尾批补齐**：宿主按 `(owner_id, generation)` 独立核对 `expected_frames`、`frames_parsed` 与 `comp_ring` 计数（拒绝 `[17]`、`[17, 15]`、`[0, 0]` 假通过）；`batch_eval` 自动补齐非整除尾批（如 `1000` 包 @ `batch=16` 精确生成 1,000 帧）。

## V0.9.5.2 新增回归套件（15/15，含 Patch 1 加固守卫）

- **15/15 SDIO Wi-Fi ADMA 聚合、三阶段生命周期、双芯片 Profile 与多口路由**：
  - `scripts/sdio_models.py`：纯 Python SDIO RX（60 B 数据头 / 4 B 消息头 / 7-bit 类型掩码 `raw_btype & 0x7F` 兼容 `0x92 -> 0x12` / 802.11+CCMP+SNAP）与修订后 ADMA TX（`SDIO 4 B | Zero 4 B | HostDesc 28 B | L3 | pad4`、`aic_dw_adma` `0x00` vs `aic_d40l_adma` CRC-8 `poly 0x07`、136 描述符上限、512 B 块尾补齐）独立参考实现与负向守卫自测。
  - `scripts/n22_sdio_replay.py --mode golden`（`-O2` 与 `-Os` 双优化等级，真实 RV32EMAC 固件 `firmware/n22_sdio_fw.c`，`'SDI1'` ABI），覆盖 9 项回归守卫（1A..1I）：
    - **1A 双芯片黄金向量 & 接口侧 HyperRAM 仲裁**：验证 576 B RX 聚合（SHA-256 `24e49778...`）+ `0x12` TX 完成消息透传 + 436 B / 512 B ADMA TX 封装（DW `4C 01 01 00`、D40L `4C 01 01 6E`）逐字节一致，校验 `uni_netbuf` 三阶段完成零泄漏与 `hyperram_if_dma_busy_us > 0`。
    - **1B ADMA 切分与 2-Credit 预留背压**：验证超 136 ADMA 描述符自动切批（`splits=4`）与 2-credit 预留背压等待（`cred_stalls=4, min_cred=2, underflows=0`）。
    - **1C 多口同时路由**：同一批次内按 `clients[idx].dst_port` 同时输出 USB RNDIS、SDIO ADMA 与 Pure L3 三类端口并逐字节校验。
    - **1D 真实 IRQ 中断模式 & `0x92` 7-bit 掩码**：开启 `irq + 1 ms tick + 1% bg`，验证 `mtvec` 初始化与 `n22_irq_handler` 真实触发（`ext_irq > 0, timer_irq > 0, isr_cyc > 0`），同时验证带 bit7 置位的 `0x92` RX 完成消息被正确识别为 `0x12`。
    - **1E 严格信用切分守卫（P0-3）**：`init_credits=4, reserved=2` 下发 8 帧，验证固件严格按可用信用 2 帧切批（`batches=4, peak_inflight=2, min_cred=2, underflows=0`），无宿主 clamp 假通过。
    - **1F 共享 TX 槽位独占回收守卫（P0-2）**：同轮混合 1 帧 USB 与 8 帧 SDIO 突发，验证 Host→FW `tx_slot_rel_ring` 释放环与总线发完后再读回字节流，确认 `tx_slot_err=False` 零覆写。
    - **1G 真实 136-Descriptor ADMA 硬件边界（P2）**：单轮 70×64 B 下行帧触发纯 ADMA 136 描述符硬上限（128 槽 DL 环），验证精确切分为 `67 + 3` 帧（`adma_descs=[135, 7]`）。
    - **1H 全路径 DMA2 故障注入（P1-4）**：注入 SDIO 尾补齐 DMA2 `AXI_ERR` 与 Pure L3 DMA2 `AXI_ERR`，验证固件即时中止批次、释放 TX 槽位并递增 `fw_tx_aborts`（无半包发布、无槽位泄漏）。
    - **1I 因果 TCP ACK 与首帧定时器守卫（P1-2）**：验证 T1 480 帧精确生成 48 个反向 ACK 且零未来确认/零停滞，同时验证 `[0, 20, 100]` 类首帧 50 µs 聚合超时触发准确。
  - **独立性能评估入口（默认产品参数 `irq + 1 ms tick + 1% bg + 8 B Wi-Fi sec hdr`）**：`--mode paths`（四路径对照）、`--mode split_sweep`（USB/Wi-Fi `25/75`、`50/50`、`62.5/37.5`、`75/25` 固定客户端分流扫描）、`--mode timer_sweep`（`0 / 50 / 125 / 150 / 500 µs` 聚合定时器扫描）。
  - **V0.9.5.2 Patch 2 独立交叉回归守卫（2A..2F，`-O2` & `-Os`）**：
    - **2A V0.9.2 15 包 Smoke 跨口迁移（P0-1）**：将 V0.9.2 15 包混合向（含 TCP `data_offset` 异常、UDP `ulen` 不一致、非本机 WAN IP）分别通过 USB RNDIS、SDIO ADMA 与 Pure L3 跑入共享 `SDI1` 固件，断言第 11、12、15 包全部返回 `PUNT_HEADER`（`dl_fwd_frames=6`），且 6 条转发 L3 逐字节一致。
    - **2B 无效客户端与 `client_gen` 代际失配守卫（P0-2）**：将目标客户端置为 `flags=0` 或写入过期 `client_gen`，验证 UL / DL 动态 / DL 静态三条路径均返回 `SDI1_ACT_PUNT_CLIENT_GEN (16)`，零错误转发。
    - **2C 中段 DMA2 故障 `hostid` 精确匹配 & 尾补齐中止闭环（P1-1 / P1-3）**：3 帧中段 DMA2 故障下，校验线缆解析出的 `HostDesc.hostid` 与 Stage-3 确认集合严格等于 `[1, 2]`（`hostid_err=False`）；512 B 块尾补齐故障下，校验固件显式回送 `SDI1_TX_ABORT_FLAG` 并由宿主关闭挂起记录（`tx_aborted_batches=1, unclosed_tx_reqs=0`）。
    - **2D 严格 `rx_0x12` 确认模式守卫（P1-2）**：开启 `sdio_cfm_mode="rx_0x12"` 且无 RX `0x12` 消息时，验证宿主定时器不自动代确认（`stage2=3, stage3=0, timer_cfm=0, lifecycle_ok=False`）；注入 1 条 RX `0x12` 后正常推进至 `stage3=3, rx_0x12=1, timer_cfm=0, lifecycle_ok=True`。
    - **2E 固件信用等待遥测 & 三时间窗拆分（P1-4 / P1-5）**：在 `init_credits=4, reserved=2` 背压下，验证固件 `SDI1_PHASE_CREDIT_WAIT/DONE` 真实上报 `fw_sdio_credit_wait_us > 0` 并计入 `sdio_credit_wait_us`；同时校验 `egress_span_us`（含首帧聚合等待）、`cpu_span_us`（仅含活跃 CPU 区间）与 `cfm_drain_span_us`（收尾确认排空窗）三窗严格独立。
    - **2F T2 / T3 多用户常规产品回归**：在标准产品参数（D40L `50 µs`、IRQ + 1 ms tick + 1% bg + 8 B sec hdr）下纳入 `T2`（4 用户 / 32 流）与 `T3`（16 用户 / 128 流）常规回归守卫并逐帧 L3 校验。
  - **V0.9.5.2 Patch 3 冻结前精修守卫（`-O2` & `-Os`）**：
    - **P1-1 严格 `0x12` 逐 `hostid` 匹配（2D 升级）**：`sdi1_cfm_msg_t` 透传最多 32 个小端 `uint32_t hostid` 载荷与格式异常标志；宿主侧改为按 `inflight_hostid_map` 逐 `hostid` 核销，支持乱序确认（`[2]` 后 `[1]`），并对全零载荷、1 B 短包畸形消息、未知 `hostid` 与重复 `hostid` 分别计数拒收（`sdio_cfm_malformed_msgs` / `sdio_cfm_unknown_hostids` / `sdio_cfm_dup_hostids`），不触发错误信用回充。
    - **P1-2 静态端口映射客户端租约代际绑定（2B 升级）**：`nat_static_rule_t` 第 7 字节由保留位升级为 `client_gen`（保持 8 B 布局不变），明确静态规则与客户端租约代际绑定；固件 DL 静态命中路径统一校验 `flags & 1` 与 `client_gen == rule.client_gen`，2B 守卫在 `flags=0` 与 `client_gen` 失配两种场景下均覆盖 UL / DL 动态 / DL 静态三条路径并断言返回 `SDI1_ACT_PUNT_CLIENT_GEN (16)`。
    - **P1-3 总线利用率出口时间窗统一（2G 新增）**：`HalfDuplexBus` 记录每次传输的 `[start_us, end_us]` 区间，`sdio_busy_us` / `usb_busy_us` / `dma_hw_busy_us` 均严格裁剪至 `[epoch_us, egress_end_us]` 出口窗内再除以 `egress_span_us`（同时保留 `sdio_total_busy_us` / `usb_total_busy_us` 全程总忙时）；2G 守卫断言出口完成后追加两条 `0x11` 控制响应时，`egress_span_us`、`sdio_busy_us` 与 `sdio_busy_pct` 零偏移。

## V0.9.5.3 新增回归套件（16/16：真实 SDIO 时序标定、异步 DMA2 / 硬件 SG 对比与统一资源统计窗口）

- **16/16 V0.9.5.3 专项守卫（`scripts/n22_sdio_replay.py --mode v0953_guard`，`-O2` & `-Os`）**：
  - **3A P2 统一出口时间窗全资源不变性守卫**：`HyperRamTlm` 记录逐笔访问区间 `busy_ns_in_window(epoch_ns, egress_end_ns, if_dma_only)`，`HalfDuplexBus` 记录逐笔字节区间 `bus_bytes_in_window(epoch_us, egress_end_us)`，将 `sdio_busy_pct`、`sdio_bus_mb_s`、`usb_wire_mb_s`、`hyperram_busy_pct` 与 `hyperram_if_dma_busy_pct` 全部严格统一裁剪至 `[epoch_us, egress_end_us]` 出口窗（同时保留 `*_total_*` 全程统计字段）；3A 断言出口结束后追加两条 `0x11` 控制消息时上述指标偏移 `< 1e-6`。
  - **3B P0 真实 SDIO 时序开销分解 & 真实带内 `0x12` 确认注入**：扩展 `HalfDuplexBus::transfer_ex` 建模 CMD53 固定开销（`sdio_cmd53_us`）、512 B 块间间隙（`sdio_block_gap_us`）、半双工 RX↔TX 翻转开销（`sdio_turnaround_us`）与芯片调度开销（`sdio_chip_sched_us`），并新增 `sdio_rx_0x12_inject` 由芯片模型在 `sdio_cfm_us` 后生成真实带内 `0x12` RX 确认聚合参与半双工 SDIO 总线 + HyperRAM IF-DMA + N22 拆包竞争（固件同步修复信用等待期间排空带内 `0x12` 的死锁防护）。
  - **3C P1 `sync_dma2` / `async_dma2` / `hw_sg` 逐字节一致性 & 故障注入恢复**：向后兼容扩展 `Dma2SgTlm`（32 深硬件异步命令队列 + 16 B 硬件 SG 描述符链引擎）与 `n22_sdio_fw.c`（`dma2_mode=0/1/2`：同步基线、异步 FIFO + 4 槽 DLM 预取、四体两帧前瞻硬件 SG），在 `-O2` 与 `-Os` 下验证三模式 UL DTD L3 与 DL USB/SDIO/PureL3 出口字节流 100% 一致，验证 `hw_sg` 门铃次数显著下降，并验证异步与硬件 SG 模式下中段 DMA2 故障注入均可干净中止且下一批无损恢复。
  - **3D P1 产品级稳态验收**：覆盖 `T1 D40L 125 µs`、`T1 每包 ACK 125 µs`、`T2 4u/32f`、`T3 16u/128f`、`T4 297 B` 与 `DW 62.5/37.5` 稳态零泄漏验收。
- **独立量化评估入口**：
  - `python3 u380_vp/scripts/n22_sdio_replay.py --mode sdio_cal --duration-ms 20.0`：D40L（`100 / 125 / 150 µs`）与 DW（`62.5/37.5` & `75/25`）跨 4 组真实板级时序角点（`Ideal_V0952` / `Typical_Real` / `Mod_Heavy` / `Worst_Heavy`）的可用带宽标定扫描。
  - `python3 u380_vp/scripts/n22_sdio_replay.py --mode dma2_compare --duration-ms 20.0`：同流量下 `sync_dma2` vs `async_dma2` vs `hw_sg` 跨 `T1 / T1_ack1 / T2 / T3 / T4` 周期、CPU 余量、门铃次数与 P99 延迟对照。
  - **Patch 1 复现守卫（P0-1..P0-3 / P1-1..P1-3 / P2 / 3E 确认边界）**：
    - `P0-1`：`128+2` 帧 DL 源槽回绕逐字节校验（`160 B / 1460 B` × `USB / SDIO` × `async / hw_sg` × `-O2 / -Os`），`fw_dl_frames_consumed` 严格按 DMA2 完成序号延迟推进。
    - `P0-2`：`HW-SG` 第二帧 PUNT（`[正常, TTL=1, 正常, 正常]`）bank 切换与 3/4 转发逐字节校验（`-O2 / -Os`）。
    - `P0-3` / `P1-1`：`Dma2SgTlm` 新增 `err_tag_mask`（`0x2C`, RO/W1C）与 `fifo_ovf_cnt`（`0x30`, RO）并强制 `MAX_QUEUE = 32` 溢出拦截（P2）；USB+SDIO 混合批次错误严格按出口标签隔离，单帧预取错误不污染后续批次。
    - `P1-2` / `P1-3`：512 B 块间隙修正为 `max(0, N - 1)` 计费（1 块 `0.0 µs`、4 块 `1.5 µs`）；Guard 3D 补齐吞吐与 P99 显式门限（`T4` 显式标注 `[CPU-BOUND]`）。
    - `3E` & `--mode cfm_sweep`：支持 4 种 `0x12` 确认策略（`per_batch` / `coalesced` / `piggyback` / `piggyback_hybrid`），在纯 DL、稀疏 UL、低信用耗尽（`8/2`）与尾批确认边界下零死锁闭环，并提供 `20 / 100 / 500 ms` 长稳对比扫描。
  - **Patch 2 Piggyback 闭环与边界扫描（`P2-P0` / `P2-P1-1` / `P2-P1-2` + 3 组产品边界扫描）**：
    - `P2-P0`：`n22_sdio_host.hpp` 改为按成员声明长度（与固件 `n22_sdio_fw.c` 严格一致的 4 B 对齐步进）遍历定位 RX 有效区末端，插入 `0x12` 确认后重建 4 B 零结束符与 512 B 块填充；守卫在 `-O2/-Os` × `piggyback/piggyback_hybrid` 四组合下验证“无结束符且 TCP 载荷末 4 B 全零”与“268 B 有效聚合补齐至 512 B”双用例零载荷损坏、信用 32/32 与 `lifecycle_ok=True`。
    - `P2-P1-1`：`HalfDuplexBus` 精确统计 Piggyback 触发的额外 512 B 块及对应线缆与块间隙开销（`sdio_cfm_piggyback_extra_blocks / data_us / gap_us / us`），并纳入 `sdio_cfm_bus_pct`（同时拆分导出 `sdio_cfm_standalone_bus_pct` 与 `sdio_cfm_piggyback_bus_pct`）；守卫验证 `508 B -> 520 B` 精确计入 `+1` 块与 `10.54 µs`。
    - `P2-P1-2`：纯 `piggyback` 策略在 `sdio_cfm_timeout_us > 0` 时与 `piggyback_hybrid` 一致启用有界确认超时；守卫验证 `150 µs` 超时对比 `2000 µs` 上行到达时均触发 `sdio_cfm_timeout_flushes >= 1`。
    - 新增三组产品边界扫描入口：`--mode sustain_sweep`（固定 `DL:UL=2:1`，`240–290 Mbps` 稳态可持续吞吐扫描）、`--mode hybrid_sweep`（`timeout_us ∈ {150,300,500,750,1000}` × `low_credit ∈ {2,4,6,8}` 20 点联合参数扫描）与 `--mode dual_cap_sweep`（USB + D40L `0%–50%` 16 客户端分流扫描，定量定位 330 Mbps 无积压最小 USB 分流占比）。

## V0.9.6 Batch 1 新增回归套件（17/17：DMA2 寄存器 SSOT、在线控制面变更与 PUNT 慢路径背压隔离）

- **17/17 V0.9.6 专项守卫（`scripts/n22_sdio_replay.py --mode v096_guard`，`-O2` & `-Os`）**：
  - **C1 DMA2 HW-SG 寄存器 SSOT & 实板 SDIO JSON 校准**：抽离 VP++/固件/RTL 共用的 `include/u380_dma2_sg_regs.h`（含 16 B SG 描述符、`0x00–0x30` 寄存器偏移与 `_Static_assert` 布局守卫）；`n22_sdio_replay.py` 新增 `--sdio-profile-json` 实板时序覆盖入口与模板 `tools/sdio_d40l_typical_profile.json`。
  - **C2 Core0 ↔ Core2 在线动态变更与 SW Cache 精准失效**：新增 `ctrl_inv_ring[32]` 控制面失效环（`FLOW_ENTRY / CLIENT_LEASE / STATIC_RULES / FULL_CACHE`）与宿主 `ctrl_plane_thread`，在跑流期间验证在线删流、增流、客户端 `client_gen` 租约切换与静态规则热更新逐帧动作码精确命中且零缓存陈旧误转。
  - **C3 N22 → N45 PUNT 慢路径环路背压与抗洪泛隔离（17B / 17C）**：新增 `punt_ring[32]`（可配 `punt_ring_cap` 与 N45 消费时延 `punt_n45_service_us`），满环时非阻塞尾丢（`fw_punt_ring_drops`）保证 N22 快路径零阻塞；在紧环（4 槽 + 250 µs 慢 N45）与 12 ms D40L 125 µs 洪泛叠加场景下，验证快路径 100% 转发、信用 32/32 与 DL P99 `< 800 µs`。

## V0.9.6 Batch 2 新增回归套件（18/18：事件驱动首包建流、SDIO 容错看门狗、实板抓包校准与 Gate G7 门禁）

- **Batch 1 收口补丁（`17G` 独立有界慢路径 PUNT 缓冲池）**：在 HyperRAM 划分 `SDI1_PUNT_POOL_BASE = 0x401C0000`（32 槽 × 2 KiB = 64 KiB），`sdi1_push_punt` 通过 `dma2_copy_punt`（`U380_DMA2_TAG_PUNT=5`）拷贝完成后立即释放快路径 DL 源槽与 UL owner；`17G` 在 20 ms 混合 USB+SDIO、N45 1 ms/包、`punt_ring_cap ∈ {1, 4, 32}`、`-O2/-Os` 组合下验证快路径零源槽队头阻塞（`dl_slot_wait_us == 0.0`）与 N45 原包逐字节一致。
- **18/18 V0.9.6 Batch 2 专项守卫（`scripts/n22_sdio_replay.py --mode v096_b2_guard`，`-O2` & `-Os`）**：
  - **18A 事件驱动首包 PUNT → N45 建流 → 快路径切入闭环**：`FwSdioReplayHost` 支持 `punt_auto_install`，N45 消费 UL 首包 PUNT 后自动提取五元组、执行幂等 `install_flow_entry` 并推送 `ctrl_inv_ring`，覆盖并发首包去重（`n45_flows_dedup`）、双向上下行切快路径逐字节校验、`cap=1` 尾丢重试建流及 `flow_evict` 后再建流全生命周期。
  - **18B SDIO 丢失 `0x12` 确认看门狗回收与混合控制帧/畸形 RX 容错**：新增 `sdio_drop_cfm_hostids` 故障注入与 `sdio_cfm_watchdog_us` 看门狗信用/hostid 回收（拦截晚到重复 `0x12` 防双倍返还信用）；固件加固 `post_cfm_msg` 防 `0x11`/`0x13` 日志洪泛挤丢 `0x12` 并检查 `body_avail` 边界；验证 `0x11`、`200 B 0x13`、正常数据帧与截断畸形 RX 聚合混排下零 owner 泄漏且后续聚合无损恢复。
  - **18C 实板 CMD53 抓包校准工具 & Gate G7 ELF 预算门禁**：新增跨平台纯 Python 工具 `tools/sdio_capture_cal.py`（支持实板 RX/TX CMD53 二进制审计、实测时序最小二乘拟合输出 `--sdio-profile-json` 及 ELF32 节区扫描），自动校核 `-O2`/`-Os` 固件 ILM（≤ 64 KiB）、DLM 固定区零重叠与 ≥ 4 KiB 栈裕量。
