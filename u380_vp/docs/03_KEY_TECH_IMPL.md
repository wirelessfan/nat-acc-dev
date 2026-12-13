# 03. 关键技术实现（Key Technical Implementations）

## 1. SSOT 唯一事实源与编译期防越界

所有硬件寄存器布局、流表大小、端口编解码公式与软件缓存结构均唯一定义于 `include/nat_dataplane_spec_v06_3.h`：
- **15-bit 可逆端口置换（`32768..65535`）**：上行将 `13-bit entry_idx` 与 `2-bit port_gen` 编码为 `WAN_Port`（`perm13(idx) = ((idx * 2653) & 0x1FFF) ^ 0x15A3`）；下行通过逆元 `6645`（`2653 × 6645 ≡ 1 mod 8192`）在 5 条指令内 O(1) 反解，实现 **0 字节下行哈希表**。
- **DLM 编译期锁死**：`u380_mem_map.hpp` 通过 `static_assert` 强制保证 `N22_SW_CACHE_OFFSET + sizeof(nat_sw_elephant_cache_t) <= N22_USB_PING_OFFSET (0x2000)`，从编译期彻底杜绝 `32×4`（4,992 B）配置越界踩踏 USB 缓冲。

## 2. 上行 2-Choice 哈希索引与有界溢出链

- 片上 `32 KB` 索引表组织为 `4,096 × 2-Way × 4 B`（`ul_hash_slot_t`），总槽位 `8,192`（$\alpha = 1.0$）。
- Core0 建流时计算两个独立 FNV 候选桶 `b0, b1`，优先落入较空桶；当两个候选桶 4 槽全满时，挂接至 `b0.way[0]` 对应的片外 `nat_hot_entry_t.next_idx` 单链，并置位 `UL_SLOT_FLAG_OVERFLOW`（`bit 1`），链长硬性上限 `NAT_UL_MAX_CHAIN_LEN = 4`。
- N22 快路径（`src/ul_replay.cpp`、`src/bidi_replay.cpp`、`firmware/n22_ul_fw.c`）在 2-Choice 4 槽未命中且 `OVERFLOW=1` 时自动执行有界链遍历。

## 3. N22 本地 SoA 软件大象流缓存与全路径失效

- **SoA 布局**：在 N22 DLM `0x0200` 维护参数化 `N-Set × 4-Way`（默认 `16×4 = 2,496 B`）缓存，支持双重准入（`pkt_len >= 256 B` 且 `batch_freq >= 2` 或 `FLT <= 20 ms`）与两级淘汰（Dead-Slot-First + 1-bit Clock）。
- **无锁一致性**：Core0 对热表的**任意写操作**（含删除、复用及原地改写 `flags/client_gen/port_gen/pdn_id`）必须调用 `nat_core0_invalidate_set()`（`__ATOMIC_RELEASE` + 递增 `set_inv_gen[set]`）。

## 4. 真实 RV32EMAC 固件在 `RISC-V VP++` 中的闭环运行

- **RV32E 硬约束与指令检查**：`include/n22_rve.hpp` 在 VP++ 译码层拦截一切读写 `x16–x31` 的普通及压缩展开指令，确保实跑固件严格遵守 N22 `ilp32e` ABI。
- **零固定周期包回放**：`src/n22_vp.cpp` 中的 `FwReplayHost` 将以太网帧写入 N22 DLM `0x1000_2000` 并通过 SRAM 邮箱 `0x2000_F000` 唤醒 `n22_ul_fw.elf`。固件真实执行 S1、SW 缓存查找、DMA1 MMIO 启动与轮询、S3 RFC 1624 校验和增量更新、FLT 写回、DMA2 MMIO 与 DTD 门铃，并返回精确 `minstret` 与 `mcycle`。

## 5. 双平台 SystemC 与工具链适配（Windows & Linux）

- **Windows**：`tools/build_vp.py` 自动从 MSYS2 下载并校验 SystemC 3.0.2（抽取 `.obj` 重打包为静态库 `systemc-static.a`）与 Boost 1.92，`CMakeLists.txt` 使用 `tools/vp_mingw.ld` 解决 MinGW 大对象链接。
- **Linux**：直接复用系统 `libsystemc-dev`（2.3.4，C++17 ABI），`CMakeLists.txt` 自动为 `n22_iss` 注入 `SC_CPLUSPLUS=201703L`，`tools/vp_plus.py` 为 `SC_NAMED_THREAD` 提供 SystemC 2.3.4 / 3.0 双版本兼容宏。
