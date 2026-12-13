# NATACC V0.8.1 · N22 RISC-V VP++ 与 UL Packet Replay

在仓库根目录运行 `py -3.12 u380_vp/n22_elf.py`，可编译并执行首份 N22 裸机 ELF。文末列出两套地址图、原版板级 ELF 运行方式及指令计数结果。

## 一条命令跑上行回归

在仓库根目录的 PowerShell 执行。Windows 需要 Python 3.10+、CMake、MSYS2 UCRT64 的 GCC、binutils 和 mingw32-make。首次运行用 curl 和 tar 下载、校验并解包 MSYS2 SystemC 3.0.2 到 `u380_vp/build/`，按该包的 C++20 ABI 编译。Linux 安装下文的 `libsystemc-dev` 后将 `py -3.12` 换成 `python3`。

```powershell
py -3.12 u380_vp/replay.py
```

预期输出为 `PASS 8 decisions, 5 DTD packets, 969 bytes verified`。3 个 TCP 数据包覆盖冷启动、准入和缓存命中，2 个 UDP 包覆盖启用和关闭校验和。TTL=1、TCP SYN、无表项 ACK 各触发一次 PUNT。PUNT 只验证分流决策和 DTD 零输出。程序逐包比较独立 Python 参考模型与 DTD 从 HyperRAM 读回的 L3 数据，动作、顺序或任意字节不符时返回非零并定位首个错误。

## 量化与复跑

```powershell
py -3.12 u380_vp/replay.py --demo interleaved --packets 1000 --n22-mhz 200 --read-ns 150
py -3.12 u380_vp/replay.py --demo interleaved --packets 16000 --n22-mhz 250 --read-ns 150
py -3.12 u380_vp/replay.py --demo interleaved --packets 16000 --demo-mbps 110 --schedule event --dtd-depth 2
py -3.12 u380_vp/replay.py --demo interleaved --packets 16000 --schedule rv32
py -3.12 u380_vp/evaluate_ul.py
```

* `single-flow` 每 20 µs 到达一包，共 1,000 个 297 B 的 TCP/IPv4 包。默认预期 DMA1 两次，后续 998 次软件缓存命中。
* `interleaved` 每 5 µs 到达一个 297 B 的 TCP/IPv4 包，16 流轮转，输入 475.2 Mbps。精确指定合成 L3 速率可用 `--demo-mbps`，累计到达时间四舍五入到 µs。`--packets` 为总包数，默认 1,000（每流 62 或 63 包），16,000 对应每流 1,000 包。每流前两包取热表，预期共启动 DMA1 32 次。测试台输入队列无深度限制，过载会累计等待时间。
* `--n45-mhz` 默认 614。N45 在回放前配置表项，每次阻塞写按一个发起周期加按时钟向上取整的总线等待计时。`n45_seed_us` 单独统计初始化时间。回放中 N45 负责上行缓冲区的链式处理。`--n22-mhz` 默认 200，控制 N22 计算、DLM 延迟及响应采样周期。共享 SRAM 和 AXI 时钟独立。
* `--read-ns` 和 `--write-ns` 是对齐 32 B 的完整 HyperRAM 访问时间，默认读 150 ns、写 164 ns，已含 16 拍数据。共享总线排队、VP 互连和 DLM 写入另计。旧选项 `--latency-cyc` 可复现旧模型（每周期 5 ns 启动开销，默认 200 MB/s、256 B 分块）。可用 `--vp u380_vp/build/vp/u380_vp.exe` 复用已编译版本。
* `report.json` 中 `trace_read32_ns` 来自 Perfetto 里对齐 32 B 读事件，`hyperram_bursts`、`hyperram_beats` 和 `hyperram_busy_us` 仅统计数据面。Perfetto 另含 N45 初始化和片外总线事件。

### HyperRAM x16 校准依据

D45 FPGA 板测按原报告的芯片等比口径换算。依据为 `d45_bringup/docs/MEMCPY_COMPARE.md` §1、§2.1、§2.1.1 和 `logs/suite_20261011_073733/dmatest_report.txt`。HyperBus 时钟按报告的 384 MHz 双沿、16 bit 计算，信令上限 1,536 MB/s。模型独立设置 N45、N22 主频。

| 板测条件 | 报告给出的芯片等比数值 | VP 用法 |
|---|---|---|
| x64 AXI，4 拍，OSR=1，16 KiB 搬运 | 读 210、写 195 MB/s | 32 B 平均间隔约 152.4 / 164.1 ns，短事务按 150 / 164 ns 建模 |
| x64 AXI，8 拍，OSR=4，16 KiB 搬运 | 读写各 1,387 MB/s | `--bw` 默认值，作为连续合并传输的校准点 |
| N45 未缓存 8 B 读 | 131 ns | 仅作 CPU 路径对照 |

短事务取串行 DMA 平均间隔作为估计。配置 B 的 MAX_LEN 为 512 CK，按每周期 4 B 允许合并至 2 KiB。DMA2 按此上限合并相邻数据，每个窗口独立计时，DMA1 逐条预取。设 B 为含首尾不对齐部分的总线覆盖字节数，向上取整到 2 B。B ≤ 32 时从 32 B 时间扣除省去的线速拍数。32 B 至 2 KiB 之间按 32 B 总耗时与 2 KiB 摊销耗时（默认 1,476.568 ns）线性插值，增量传输速度受信令上限约束。中间包长是模型估计，未单独拟合刷新、读写翻转或 OSR 深度曲线。

默认回放的 297 B 包对应 149 拍，DMA2 一次写约 337 ns，DTD 一次读约 325 ns。N22 200 MHz 时，单条热表从 DMA1 发起到落入 DLM 约 185 ns，其中 HyperRAM 读取占 150 ns、两次互连共 10 ns、DLM 写入占 25 ns。

输出目录由程序打印，默认在 `u380_vp/build/replays/` 下逐次创建。指定 `--out` 可写入新目录或空目录。

| 文件 | 用途 |
|---|---|
| `input.pcap`、`initial_state.json`、`config.json` | 归一化 Ethernet 帧、WAN IP 和预置五元组、模型参数与过滤统计 |
| `expected.json`、`expected.pcap` | 期望动作和全量重算校验和的参考 IP 包 |
| `replay.in`、`packets.tsv` | VP 输入及每包到达、开始、完成时间（µs）、动作和 DTD 字节 |
| `output.pcap` | 通过比对的原始 IP 包，时间戳为模拟完成时间，参考包使用输入到达时间 |
| `u380_trace.json`、`report.json` | Perfetto 事件和回放统计 |

## 异步 DTD 与 N22 任务调度

N22 按输入顺序执行。转发包先申请一个 2 KiB HyperRAM 槽，DMA2 完成写入后，N22 写 doorbell。DTD 保存地址、长度、CID、包序号和提交时间，N22 随即可以复用 DLM 接下一包。单个 DTD 消费者按 FIFO 读回、执行固定服务、归还槽位。默认 `--dtd-depth 2` 包含 DMA2 已预留和 DTD 正在使用的槽，合计占用 4 KiB。队列满时在下一次启动 DMA2 前反压。PUNT 跳过队列，测试台等待所有在途包完成后按输入序导出。

默认 `--dtd-us 3`。DTD 从 HyperRAM 读到缓冲区后，立即通知 Core0 N45 执行链式处理。每包预留 3 µs，614 MHz 下相当于 1,842 cycles。Perfetto 的 `N45_UL_Chain` 嵌在同包 `DTD_OUT_Enqueue` 内，完成后回收槽位。按单消费者保守估算，相邻包的读回与链处理串行，DMA2 可与前包 DTD 并行。后续 HW ACC 的内部流水和 N45 实测指令数待校准。`n45_chain_budget_pct` 为预算窗口占比。用 `--dtd-us 0` 隔离前端能力，`--dtd-us 15` 对照旧时间预算。USB 合成模式仍按 16 KiB 整批计时。

| `--schedule` | DMA1/2 完成 | DTD 满 | doorbell 后 |
|---|---|---|---|
| `event`（默认） | 事件唤醒 | 事件唤醒 | 继续下一包 |
| `rv32` | 运行 RV32E 驱动轮询寄存器 | 事件唤醒 | 执行返回指令，继续下一包 |
| `hybrid` | 轮询 | 事件唤醒 | 继续下一包 |
| `spin` | 轮询 | 轮询 | 继续下一包 |
| `serial` | 事件唤醒 | 每次只有一包在途 | 等本包 DTD 完成再唤醒 |

* S1/S2/S3 仍按 35/40/110 cycles 估算。S2 依据热路径 S2+S3 合计 150 cycles 推算，可用 `--s2-cycles 90` 评估更复杂的描述符准备。参考 [V0.6.3 流水线分解 §2](../arch/Pipeline_Timing_And_Capability_Analysis_V0.6.3.md)。
* 每次从空闲或等待事件恢复按 `--wake-cycles 60` 估算。首包直接启动，任务已有积压时无 RX 唤醒费。N22 阻塞访存和完成事件返回按请求发起后整核周期向上取整。hybrid 和 spin 用 4 周期采样代替轮询循环。rv32 逐次执行状态读取，按访问到达外设时的 DONE 位判定。
* `n22_mean_cycles.active` = S1 + S2 + S3 + memory + mmio + wake + spin + instruction。DMA1、DMA2、credit、serial 原始等待合计等于 spin + sleep。rv32 的轮询开销已分入 instruction 和 mmio。sleep 为可释放等待，ingress 为测试台写 DLM 的时间。`n22_active_pct` = 占核周期总数 / (MHz × elapsed_us)。`n22_idle_us` 包括输入空闲和末尾排空。
* 回放零点为 Perfetto 的 `UL_Start`。TSV 内 `start_us` 为开始注入，`submit_us` 为门铃到达，`release_us` 为任务可接下一包，`dtd_start_us` 为 DTD 开始读回，`buffer_ready_us` 为 N45 接手，`end_us` 为链处理完成或 PUNT。服务时间为 end − start，输入排队为 start − arrival，端到端为 end − arrival。吞吐按输出 L3 比特数除以全部包完成并释放任务的时间计算。`dma2_overlap_pct` 为 DMA2 搬运区间与 DTD 服务区间交集占 DMA2 总时长的比例。

### N22 指令执行与 DMA 对齐

`--schedule rv32` 用交叉 GCC 将 [n22_dma.S](firmware/n22_dma.S) 链接为 ELF，提取 .text 到运行目录的 `n22_dma.bin`。优先使用 `N22_GCC` 指定的 GCC，其次为本机 AndeSight 5.4.2 的 `nds32le-elf-mculib-v5e`，最后在 PATH 查找交叉 GCC。Andes 版使用 `-mcpu=n22 -march=rv32emac_zicsr_zifencei -mabi=ilp32e`，通用 GCC 省略 `-mcpu=n22`。当前汇编用 `.option norvc` 固定 32 位指令宽度，按 `-nostdlib` 链接。自动矩阵在找到工具链时加入 rv32 组。

[指令执行器](src/n22_dma.cpp) 从地址 0 运行 DMA 叶函数，仅提供 x0–x15，a0–a5 传递外设地址及传输参数。执行器按指令格式检查实际使用的寄存器，遇到 x16–x31 时报告错误并停止。使用 ADDI、ANDI、LW、SW、BEQ、JAL，RET 返回行为调用方。每条指令按一个发射周期、阻塞访存另计。DMA1 只写单条索引，DMA2 完成后写 W1C 和 DTD 门铃，复用相同的 TLM 总线、DMA 和 HyperRAM。Perfetto 保留每次驱动调用的包号、动态指令数和轮询次数。

V0.8.1 的 VP++ 独立启动入口和回归结果见文末。

### 16 流仿真结果

`evaluate_ul.py` 自动构建，输出各场景报告和 `summary.csv`。以下采用 16,000 包、297 B L3、N45 614 MHz、N22 200 MHz、HyperRAM 32 B 读写 150/164 ns 和 3 µs 链式处理预算。每组含 32 次 DMA1 取表和 15,968 次缓存命中。110 Mbps 每包 4,320 cycles，200 kpps 每包 1,000 cycles。

| 调度 | 110 Mbps 平均占核 cycles/包 | 110 Mbps 占核 | 110 Mbps 端到端 P99 | 200 kpps 输入时输出 | 200 kpps 占核 |
|---|---:|---:|---:|---:|---:|
| serial | 444.16 | 10.28% | 5.984 µs | 396.623 Mbps | 32.06% |
| event | 384.16 | 8.89% | 5.984 µs | 475.194 Mbps | 38.42% |
| hybrid | 432.12 | 10.00% | 5.689 µs | 475.196 Mbps | 43.21% |
| spin | 432.12 | 10.00% | 5.689 µs | 475.196 Mbps | 43.21% |
| rv32 | 450.13 | 10.42% | 5.769 µs | 475.195 Mbps | 45.01% |

1. 在 200 kpps 下，event 的 15 µs 对照输出 154.988 Mbps。3 µs 组的各异步策略均无输入积压及缺槽等待，N45 链预算窗口占 60%。110 Mbps 下该预算占 13.89%。
2. 200 kpps 时两种驱动的 DMA1、DMA2 和缓冲区读回 P99 分别为 185.000、537.811 和 330.033 ns。DMA2 完成至 doorbell 的 P99 为 event 347.189 ns、rv32 92.189 ns。event 保留事件唤醒，rv32 用更多 CPU 时间换取更短的提交间隔。优先用板测校准 IRQ 到任务恢复开销。
3. rv32 热命中驱动执行 82 条指令，其中循环读取状态 22 次，MMIO 额外占用 64 cycles。冷取表另执行 34 条指令，增加 8 次状态读取。对应 16,000 包累计执行 1,313,088 条指令。S1/S2/S3、任务唤醒和外设等待仍需单独计入。当前仅覆盖上行合成热流，未模拟下行抢占。
4. 以 1 µs 间隔施压，event 深度 1/2/4/8 的输出为 520.541/713.465/713.455/713.448 Mbps。双槽达到 300.28 kpps，DMA2 搬运时间有 99.994% 与 DTD 重叠。将链预算设为 0 后，event 和 rv32 的前端输出分别为 423.62 和 464.03 kpps。

## 回放本机 Ethernet 上行包

将 Wireshark 保存的文件路径和本机有线网卡 IPv4 地址代入。PCAPNG 转换使用 Wireshark 的 `editcap`。已筛出上行方向的文件可以省略 `--lan-ip`，省略时所有符合条件的源地址都会作为 LAN 端处理。

```powershell
py -3.12 u380_vp/replay.py --pcap D:\captures\uplink.pcapng --lan-ip 192.168.1.12 --limit 1000
```

默认最多选 10,000 帧。支持无 VLAN 的 Ethernet II、无 IP 选项的未分片 IPv4、TCP（含 TCP 选项）及 UDP。按 IP 总长度裁掉帧尾填充，重算 IPv4 和传输层校验和，保留 IPv4 UDP 零校验和。截断、分片、超 MTU 的 LSO 大包（IP 长度 > 1500 B）和其他协议按原因计入 `skipped`。时间戳以首个选中帧为零点，倒序时间戳按上一帧时间处理。

外部抓包默认按有效数据包五元组预建流。用 `--state <上次输出目录>/initial_state.json` 固定映射，配合该目录的 `input.pcap` 重放同一场景。每项包含 `src/sport/dst/dport/proto/index/port_gen`，协议取 6 或 17，索引 0–8191，代际 0–3。省去某条流可测试 `PUNT_INDEX`。

Core0 按 V0.6.3 头文件装载 Client、UL 索引和热表。两个实验性 FNV 哈希选择较空的候选桶，N22 命中 tag 后再核对热表与 Client 的完整五元组、有效位和代际。支持 16 个 LAN IP，两个桶都满时报告建表失败。动态建流、老化、溢出链和慢路径转发尚未建模。N22 按 RFC 1624 增量改写，DMA2 仅搬运 IP 总长度指定的字节。

## 原有 USB 合成时序模式

直接运行 VP 可执行文件时，默认使用合成 USB 节拍。以下为基础平台说明。

本目录为 **U380 V0.6.3 零硬件 Cache 双轻量 DMA + 软件大象流缓存架构** 的纯开源 SystemC / TLM-2.0 虚拟原型骨架工程，可直接独立入库，用于：
1. **Day 1 立刻出图**：开箱内置 Core2（N22）行为状态机 + DMA1（NATDMA）+ DMA2（SG-DMA）+ HyperRAM 争用模型 + USB RNDIS 节拍发生器，编译运行即可导出 **Perfetto 5 泳道交互时序图（`u380_trace.json`）**；
2. **N22 固件执行接口**。通过独立的 `--elf` 入口将 VP++ RV32E 代理核接入同一 TLM 总线。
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
│   ├── hyperram_tlm.hpp             # HyperRAM x16 突发读写、计时与共享总线排队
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

# 运行 5G NR RedCap 上行 110 Mbps 仿真（HyperRAM x16，32 B 读 150 ns），导出 Perfetto 轨迹
./build/u380_vp --sim-us 3000 --read-ns 150 --trace-out u380_trace.json
```

### 3. 查看 5 泳道交互时序图
打开浏览器访问 `https://ui.perfetto.dev`，将生成的 `u380_trace.json` 拖入页面即可交互缩放查看 `USB_RNDIS`、`N22_CORE2`、`DMA1_NAT`、`DMA2_SGDMA`、`CELL_DTD` 五条泳道的纳秒级并发重叠与总线争用毛刺。

## V0.8.1 · N22 裸机 ELF 启动回归

[顶层装配](src/sc_main.cpp) 在 `--elf` 模式下用 JKU RISC-V VP++ 的 `rv32::ISS`、`ELFLoader` 和 `CombinedMemoryInterface` 执行 hart 2。取指与数据访问经现有 AXI/TLM 总线，关闭 DMI。共享 SRAM、HyperRAM、DMA1、DMA2、DTD 均在同一 SystemC 实例中。启动测试停用合成 USB 和两个行为核，`--elf` 与 `--replay` 互斥。包级回放仍使用上文的行为核或 DMA 叶函数执行器。[接入代码](src/n22_vp.cpp) · [VP++ 固定版本](https://github.com/ics-jku/riscv-vp-plusplus/tree/89f0c8e2d34b060229514e9f36d441ced1f35774)

### 构建与复现

在 `D:\bw\docs\nat_acc` 运行。已验证 Windows、Python 3.12、CMake、MSYS2 UCRT64 GCC、binutils、mingw32-make、curl 和 tar。首次构建自动下载并校验 SystemC 3.0.2、VP++、Boost 1.92 和 nlohmann/json 3.12。适配脚本仅修改 `build/` 下的 VP++ 副本。构建产物为 `build/vp-n22/u380_vp.exe`。[依赖和适配](vp_plus.py)

```powershell
# 编译裸机 C 测试、构建 VP++、运行、核对指令轨迹及 SRAM
py -3.12 u380_vp/n22_elf.py

# 复用已构建的 VP，切换到 NATACC 地址图
py -3.12 u380_vp/n22_elf.py --vp u380_vp/build/vp-n22/u380_vp.exe --profile natacc_target --n22-mhz 250

# 直接运行已有的 U380 板级 ELF，命中串口输出即停
py -3.12 u380_vp/n22_elf.py --elf D:/bw/u380_debug_projects/samples/u380_n22_noos.elf --until-uart "Andes N22 RISC-V Core" --sim-us 500 --trace-insns
```

默认用 AndeSight 5.4.2 的 `nds32le-elf-mculib-v5e`，参数为 `-mcpu=n22 -march=rv32emac_zicsr_zifencei -mabi=ilp32e -nostdlib`。可用 `N22_GCC` 指定交叉 GCC。自测使用独立启动汇编与 C，直接提供 `--elf` 时跳过固件构建。每次打印独立运行目录，可用 `--out` 指定新目录或空目录。查看 `report.json`、Perfetto `u380_trace.json` 和自测生成的 `n22_boot.elf`、`n22_boot.dis`。自测始终记录 PC 和操作码，外部 ELF 使用 `--trace-insns` 开启。[运行及检查脚本](n22_elf.py)

### 地址图与退出协议

| `--profile` | ILM | DLM | 自测入口 |
|---|---|---|---|
| `u380_silicon`（默认） | `0x00200000`，32 KiB | `0x00208000`，8 KiB | `0x00200002` |
| `natacc_target` | `0x00000000`，64 KiB | `0x10000000`，64 KiB | `0x00000002` |

装载器要求 ELF32 小端、RISC-V、RVE 软浮点 ABI，逐个核对 PT_LOAD 范围及可执行入口。按 VMA 装载并补零，LMA 不同时也将初值放入 ILM 供启动代码复制。默认按 32 位写 `0x50050000` 结束，值 0 表示通过。自测把签名和异常信息写到共享 SRAM `0x2000ff00`。[链接脚本](firmware/n22_boot.ld) · [启动和陷阱](firmware/n22_boot.S) · [C 自测](firmware/n22_boot.c)

板级样例会持续等待串口输入，使用 `--until-uart` 时要求实际发出指定字符串，报告中 `uart_matched=true`、`exit=null`。板级模型为启动提供 `mmsc_cfg=0`、`mmisc_ctl` 读写存储和 UART2 发送口（`0x10000020`，始终可发）。收包、中断控制器及 UART 波特率时序待建模。超出仿真窗口、地址图不匹配、非零退出和串口未命中均返回失败。

### 实测结果与计时口径

两套地址图各跑 200、225、250 MHz。每次 `mhartid=2`、`misa=0x40001015`，验证 .data 初值、.bss 清零、CSR 立即数 31 和 `PASS` 签名。对普通指令和压缩展开后的实际寄存器操作数限制为 x0–x15。4 次故意使用 x16 的 rd、rs1、rs2 和压缩指令均记录 `mcause=2` 和正确的 `mepc`，执行 MRET 后继续。板上出现过的 `sw a6,24(s0)` 未改写哨兵 `0xdecafbad`。[RV32E 检查](include/n22_rve.hpp)

| ELF | MHz | 取指 | 其中压缩 | minstret | 模型 mcycle | SystemC 用时 µs |
|---|---:|---:|---:|---:|---:|---:|
| n22_boot，两套地址图 | 200 | 201 | 55 | 197 | 201 | 3.630822 |
| n22_boot，两套地址图 | 225 | 201 | 55 | 197 | 201 | 3.513506 |
| n22_boot，两套地址图 | 250 | 201 | 55 | 197 | 201 | 3.419822 |
| u380_n22_noos，原始入口 `0x002000ee` 至第二行 UART 标记 | 200 | 3862 | 1980 | 3862 | 3862 | 70.036875 |

`minstret` 排除触发异常的指令。当前模型按每次发射 1 周期累计 `mcycle`，`elapsed_us` 另含取指、数据和 MMIO 的 TLM 延迟。ILM 取指也经过通用互连。上述用时只描述启动回归，N22 流水线、片内存储及总线阻塞仍需板测校准。

### 下一步 · DMA 驱动和上行固件

* 测试台负责注入 RX 数据、通知与收集结果，固件通过共享内存和 MMIO 访问 DMA，先跑轮询，再接 IRQ、WFI 和 MRET。总线在寄存器访问、DMA 完成、IRQ 边界同步。共享 DLM 和 MMIO 先走 TLM，避免 DMI 绕开访存计时。
* 将 S1、S2、S3、缓存和门铃逐段迁入固件，删除已迁移阶段的固定周期。用同一套 8 包、16 流 1,000 包和 16,000 包向量验收，检查输出字节、次序、DMA1 取表次数和队列回收。

### 后续时序校准

用同一 ELF 测 ALU、分支、ILM/DLM、MMIO、32 B DMA1、297 B DMA2 和 IRQ 返回。先核定板端 `mcycle` 与核心周期的倍率，再对照 `minstret`、独立时基和 Perfetto；指令发射与总线阻塞各计一次。上一轮上板记录见 `d45_bringup/debug_record/2026-10-24_u380_n22_aice_attach.md`。分别报告 200/225/250 MHz 的每包周期、CPU 占用和 DMA 完成至门铃 P99。

## V0.9 · 真实 RV32EMAC N22 固件包回放 + 下行/双向 330 Mbps 争用 + 2-Choice 溢出链

本版本在保留 V0.8.1 全部上行回放与启动回归零退化的前提下，补齐三项关键能力（同时修复 `vp_plus.py` / `CMakeLists.txt` 对 Linux `libsystemc-dev` 2.3.4 与 Windows SystemC 3.0.2 的双版本兼容）：

### 1. 真实 RV32EMAC N22 C 固件接入 VP++ 包级回放（`n22_fw_replay.py`）

将 S1（Ethernet/IPv4/L4 解析 + 2-Choice 哈希 + 溢出链）、SSOT 软件大象流缓存（`nat_dataplane_spec_v06_3.h`）、DMA1 MMIO 预取、S3 SNAT/RFC 1624 校验和、FLT 更新、DMA2 MMIO 与 DTD 门铃全部迁入真实裸机 C 固件（[n22_ul_fw.c](firmware/n22_ul_fw.c)、[n22_ul_start.S](firmware/n22_ul_start.S)、[n22_ul_fw.ld](firmware/n22_ul_fw.ld)），经 `rv32emac_zicsr_zifencei / ilp32e` 交叉编译后直接在 JKU `RISC-V VP++` `rv32::ISS`（关闭 DMI）中运行，驱动真实 `NatDma1Tlm`、`Dma2SgTlm`、`HyperRamTlm` 与 `CellularDtdTlm`。

```bash
# 8 包冒烟向量（与 V0.8.1 同一套参考模型逐字节比对）
python3 u380_vp/n22_fw_replay.py --demo smoke

# 16 流轮转（160 包：32 次 DMA1 + 128 次软件缓存命中，47,520 B 逐字节校验）
python3 u380_vp/n22_fw_replay.py --demo interleaved --packets 160
```

实测指令数（`-O2`，含轮询等待 DMA1/DMA2 完成与全部快路径逻辑）：`CACHE_HIT` 均值 **782 条指令**（784 mcycle），`DMA_HIT` 均值 **870.8 ~ 935.0 条指令**，`PUNT_TTL` **55 条**，`PUNT_TCP_CONTROL` **68 条**，`PUNT_INDEX` **332 条**。

### 2. 下行 O(1) 反解、双向 330 Mbps 争用与 2-Choice 溢出链（`bidi_replay.py`）

* **2-Choice 溢出链（V0.6.3 MAJOR-3）**：在 [ul_replay.cpp](src/ul_replay.cpp)、[bidi_replay.cpp](src/bidi_replay.cpp) 与 [n22_ul_fw.c](firmware/n22_ul_fw.c) 中统一实现 `UL_SLOT_FLAG_OVERFLOW` → `nat_hot_entry_t.next_idx`（有界 `<= 4` 跳），双候选桶满载时自动挂链与回溯。
* **下行 O(1) 15-bit 反解 + 双向争用**：[bidi_replay.cpp](src/bidi_replay.cpp) 实现下行 `nat_decode_wan_port()`（零哈希表、Full-Cone + `port_gen` + `client_gen` 校验 + DNAT RFC 1624），与上行共享同一 N22 核、DMA1、DMA2、HyperRAM x16 与软件大象流缓存。

```bash
# 10 包双向冒烟（含 UL + DL + 共享缓存命中 + 强制 2-Choice 溢出链 + 端口范围/代际/TTL PUNT）
python3 u380_vp/bidi_replay.py --mode smoke

# 5G NR RedCap 双向峰值（3,000 x 1,460 B，DL 220 Mbps + UL 110 Mbps = 330 Mbps）
python3 u380_vp/bidi_replay.py --mode redcap330 --packets 3000
```

实测 330 Mbps 双向满载（16 终端/流，3,000 包全字节校验通过）：**UL 110.032 Mbps + DL 220.064 Mbps = 330.095 Mbps**，全量仅启动 **32 次 DMA1**（共享软件大象流缓存命中率 **98.93%**），UL P99 **5.608 µs**、DL P99 **5.458 µs**。
