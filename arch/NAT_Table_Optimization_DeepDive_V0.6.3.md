# U380 5G NR RedCap MiFi — NAT 表存储、寻址、软件大象流缓存与 NATDMA（DMA1）优化专题（V0.6.3）

> **适用基线**：V0.6.3 零硬件 Cache 双轻量 DMA + 软件大象流缓存架构（`nat_dataplane_spec_v06_3.h` SSOT，5G NR RedCap 下行 220 Mbps / 上行 110 Mbps = 双向 330 Mbps）
>
> **覆盖规格**：**8,192 动态并发流（256 KB 片外只读热表）**、**16 共享终端（USB + Ethernet + Wi-Fi）**、16 条静态端口转发/DMZ、Core2（Andes N22 @ 200 MHz）+ DMA1（NATDMA）+ DMA2（SG-DMA）

## 1. 为什么原 64 B/条 方案在 8,192 流下会膨胀到 512 KB

在 V0.1 初始卸载方案（以及现网 U560 NuttX/lwIP 软件参考基线）中，单条流采用 **“大而全的 64 B 单条热表项”** 粗放部署（4,096 流即占 256 KB；当 MiFi 按真实 PC/网盘/P2P 场景扩容至 **8,192 条并发流** 时，将直接膨胀至 **512 KB**）：

1. **U560 现网软件基线对照**：`ref_code/u560_mifi` 中的 `struct ipv4_nat_entry` 占用 **52 B**（含 16 B 侵入式双向哈希链表节点 `hash_inbound` 8 B + `hash_outbound` 8 B，以及 36 B 协议语义与时间戳字段），在硬件总线/Cache Line 对齐（64 B）后自然膨胀为 **64 B/条**。
2. **传统 64 B 热表项的字段冗余**：
   * **重复的终端二/三层信息（\~12 B/条）**：每条流都冗余保存了一份 `LAN_IP (4 B)`、`LAN_MAC (6 B)` 与出口接口号 `Out_Iface (1~2 B)`。实际上 MiFi 最多接入 **16 台共享终端**，同一台 PC 开 500 条 TCP 流，同样的 MAC/IP 在热表里被重复存了 500 遍。
   * **可推导的 WAN 侧信息（\~6 B/条）**：每条流都存了 `WAN_IP (4 B)` 与 `WAN_Port (2 B)`。但同 PDN 拨号下所有流共享同一个全局 `WAN_IP`，且外网端口由本机分配，无需额外占存储。
   * **预计算校验和差量（4 B/条）**：原本存放了 `ip_csum_delta (2 B)` 与 `l4_csum_delta (2 B)`，企图省去现场计算，结果与 `TTL - 1` 及 `WAN_IP` 变更强耦合（一旦拨号重连换 IP，必须暂停快路径重建全表 8,192 条）。
   * **冷控制面与统计字段混排（\~24 B/条）**：把仅在建流/30s 老化才用的 `create_time`、`expire_time`、`last_seen_ms`、流字节/包统计以及双向链表指针 `prev/next` 全部塞进热表，导致 N22 每转一个包就要对片外热表执行“读-改-写”，彻底破坏单写者（Single-Writer）模型。

## 2. 为什么片外可以压缩为 256 KB（8,192 流 × 32 B，较传统减半）

V0.2 → V0.6.3 通过 **“维度归一 + 冷热分离 + 数学编码消除冗余 + 现场算替代预存”** 五项架构手术，在 **8,192 流、16 共享终端、Full-Cone/五元组完整功能零缩水** 的前提下，将单条片外热表项无损压缩至严格对齐的 **32 B**（`8,192 × 32 B = 256 KB`），且片外热表对 N22 变为 **严格只读**。

### 2.1 64 B → 32 B 五大瘦身对照（V0.6.3 规格）

| 优化项 | 原 64 B 热表占用 | V0.6.3 优化方案 | 节省空间与架构红利 |
| ----- | ----- | ----- | ----- |
| **1. 终端信息外移（D4）** | 每条流存 `LAN_IP (4B) + LAN_MAC (6B) + Iface (1B)` | 外移至片上 **`Client Table`（`16 × 16 B = 256 B`）**，热表仅留 `client_idx (1B) + client_gen (1B)` | **省 9 B/条**；消除每包查 ARP 争抢全局锁；支持 USB + Ethernet + Wi-Fi 16 终端统一共享池 |
| **2. WAN 端口/IP 消除** | 每条流存 `WAN_IP (4B) + WAN_Port (2B)` | `WAN_IP` 按 PDN 放全局数组；`WAN_Port` 通过 **15-bit 可逆置换** 由 `13-bit entry_idx + 2-bit port_gen` 现场算得 | **省 6 B/条**；同时实现下行 O(1) 零哈希表反解 |
| **3. 删除校验和差量（D3 / V05-02）** | 预存 `ip_csum_delta (2B) + l4_csum_delta (2B)` | 彻底删除，S3 现场按 **RFC 1624** 增量更新（仅 \~20\~30 cyc） | **省 4 B/条**；彻底解耦 `TTL - 1` 与 `WAN_IP` 变更，换 IP 时 Core0 无需重建 8,192 条热表 |
| **4. 冷控制面与统计剥离** | 热表混放时间戳、老化、统计、双链表指针（\~24 B） | 老化时间移至片上 **`16 KB FLT`（`8192 × uint16_t @ 10ms`）**；建流/TCP 状态留 Core0 私有 DDR `nat_ctrl_meta[8192]`；流量统计由 **DMA2 硬件累加器（`16 × 24 B = 384 B`）** 完成 | **省 \~24 B/条**；N22 对 256 KB 热表 **零写操作**，消除跨核写一致性与脏行回写风险 |
| **5. 静态规则解耦（R2-03）** | 与动态流混用槽位与标志位 | 16 条静态端口转发/DMZ 独立放片上 **`128 B` 小表（`16 × 8 B`）** | 永不挤占 8,192 动态槽位，且不绑定 `perm13(idx)` 端口公式 |

### 2.2 V0.6.3 冻结的 32 B 片外热表布局（`nat_hot_entry_t`）

全表共 `8,192 × 32 B = 256 KB`，32 字节对齐（单次 AXI 32 B 突发完整拉取 1 条流），Core0（N45）唯一写者，N22 / DMA1 严格只读：

| 偏移 | 字段名 | 宽度 | 说明 |
| ----- | ----- | ----- | ----- |
| `0x00` | `flags` | 1 B | `[0]=Valid`，`[1]=Established`，`[3:2]=Proto (1=TCP, 2=UDP)`，`[5:4]=pdn_id`（0=Internet, 1=IMS/VoNR 预留） |
| `0x01` | `client_idx` | 1 B | 指向片上 256 B `Client Table`（`0..15`，4-bit 硬件有效索引） |
| `0x02` | `client_gen` | 1 B | 终端租约代际号，与 `client_table[client_idx].client_gen` 比对防串流 |
| `0x03` | `port_gen` | 1 B | `[1:0]=2-bit` 端口代际号（R2-01），防止端口快速复用窗口内的旧包误投 |
| `0x04` | `lan_port` | 2 B | 内网终端源端口 |
| `0x06` | `remote_port` | 2 B | 外网服务器端口 |
| `0x08` | `remote_ip` | 4 B | 外网服务器 IPv4（上行 5 元组校验；下行 Full-Cone 可配置跳过） |
| `0x0C` | `rsvd0` | 4 B | 保留置 0（V05-02 已清除原校验和差量字段） |
| `0x10` | `ul_hash_key` | 4 B | 上行 5 元组哈希特征键，用于快速冲突筛查 |
| `0x14` | `next_idx` | 2 B | 上行 2-Choice 溢出链指针（`0xFFFF` 表示链尾；上限 `NAT_UL_MAX_CHAIN_LEN = 4` 跳） |
| `0x16` | `rsvd1` | 2 B | 对齐保留 |
| `0x18` | `rsvd2[2]` | 8 B | 预留扩展（严禁放置任何每包写计数器） |

## 3. 上行 NAT 与下行 NAT 索引分流的合理性

### 3.1 核心原则：“数据本体合表（256 KB），查找索引分流”

**256 KB 片外热表本身是上下行共享的同一份物理表**；真正分开设计的是 **上下行的查找索引路径**：
* **下行索引**：**0 字节片上哈希表**，纯数学 15-bit O(1) 反解；
* **上行索引**：**32 KB 片上 2-Choice 5 元组紧凑哈希表（`4096 桶 × 2 路 × 4 B`）**。

三条工程依据：
1. **查找键可控性不对称**：下行目的端口 `WAN_Port` 由本机分配，可直接编码 `13-bit entry_idx + 2-bit port_gen`；上行 5 元组完全由终端应用决定，必须走哈希索引。
2. **协议语义与匹配粒度不同**：下行对齐 Full-Cone NAT（仅校验 `entry_idx + port_gen + proto`），兼容 STUN/P2P 穿透；上行必须执行完整 5 元组精确匹配。
3. **消除双向侵入式指针开销**：避免 16 B 双向链表指针破坏 32 B 热表紧凑度。

### 3.2 Wi-Fi ↔ Wi-Fi / USB / Ethernet 本地互访不过 NAT

**明确结论：全部走纯二层本地桥接（Local Bridge Fast-Path），零 DDR 热表访问。**

| 互访场景 | 是否经过 NAT | 数据面实际转发路径 | N22 / DMA1 开销 |
| ----- | ----- | ----- | ----- |
| **Wi-Fi1 ↔ Wi-Fi2（同 BSS）** | **否** | Wi-Fi 芯片 Intra-BSS 直接环回；上送 N22 时命中片上 `256 B Client Table` 后打标 `PKT_META_FLAG_LOCAL_BRIDGE` 原样转出 | **不启动 DMA1**，不读 256 KB 热表 |
| **Wi-Fi ↔ USB RNDIS ↔ Ethernet** | **否** | 同属 LAN ↔ LAN 二层桥接。N22 在片上完成 `SDIO / RNDIS / Eth` 帧头转换，由 **DMA2（SG-DMA）** 零拷贝搬移 Payload | 零 NAT 表访问、零 Core0 打扰（100 Kpps 占 N22 **6.0%**） |
| **Hairpin NAT（发夹弯）** | **是（慢路径）** | 极低频，直接 Punt 给 Core0（N45）软件协议栈处理 | 不污染快路径 |

## 4. 上行 NAT 2-Choice 哈希索引与溢出路径（LAN → WAN，V0.6.3）

### 4.1 片上 32 KB 2-Choice 索引表（`ul_hash_slot_t`，`4096 × 2-Way`）

* **结构**：`4,096` 个主桶 × `2` 路 × `4 B` = **`32 KB`**，总片上索引槽位 `8,192` 个（与 `NAT_MAX_FLOWS = 8,192` 负载因子 $\alpha = 1.0$）。
* **槽位编码（`ul_hash_slot_t`, 32-bit）**：
  * `[12:0]`：`entry_idx`（13-bit，`0..8191`）
  * `[13]`：`UL_SLOT_FLAG_VALID`（槽位有效）
  * `[14]`：`UL_SLOT_FLAG_OVERFLOW`（**V0.6.3 MAJOR-3 闭环**：当某桶 2 路已满且有新流溢入时，Core0 将新流挂到该路对应 `nat_hot_entry_t.next_idx` 单向链上，并在本槽置 `OVERFLOW = 1`）
  * `[15]`：保留
  * `[31:16]`：`tag16`（16-bit 完整 5 元组二次哈希指纹，冲突误判率 $< 1/65536$）
* **2-Choice 建流与确定性溢出规则**：
  1. Core0 建流时用两个独立哈希选出候选桶 `b0 = h1 & 0xFFF` 和 `b1 = h2 & 0xFFF`，优先插入负载更轻（有空路）的桶，可将 95% 负载下的溢出概率压至极低水平；
  2. 若 `b0` 与 `b1` 的 4 个槽位全部占满（极端满载 $\alpha \to 1.0$），Core0 将新流头插/尾挂至 `b0` 桶 `way0` 指向的片外 `nat_hot_entry_t.next_idx` 溢出链，并置位 `way0.flags |= UL_SLOT_FLAG_OVERFLOW`（硬性限制单链长度 `<= NAT_UL_MAX_CHAIN_LEN = 4` 跳，超过则拒绝建流或触发最老流回收）；
  3. **N22 快路径查询**：先并行比对 `b0`（2 路）与 `b1`（2 路）的 `tag16`；若未命中但 `b0.way0` 置位了 `OVERFLOW`，再走有界片外拉链（最多 4 跳）或直接 Punt Core0，彻底消除满载丢流或死循环风险。

## 5. 下行 NAT 15-bit 可逆置换编解码（WAN → LAN，V0.6.3）

为在 **8,192 流** 规模下继续保留 **O(1) 零冲突寻址**、**防端口扫描预测（G4）** 与 **2-bit 端口复用代际保护（R2-01）**，V0.6.3 将 `13-bit entry_idx` 与 `2-bit port_gen` 编码进 **15-bit WAN 端口空间**（`32768 .. 65535`，跨度 `32,768`）：

* **13-bit 双射线性同余置换**（`nat_dataplane_spec_v06_3.h` 编译期 `_Static_assert` 锁死）：
  * 正向编码（上行）：

    $$\text{perm13}(\text{idx}) = ((\text{idx} \times 2653) \bmod 8192) \oplus \text{0x15A3}$$

    $$\text{wan\_port} = 32768 + \bigl((\text{perm13}(\text{idx}) \ll 2) \mid (\text{port\_gen} \ \& \ 3)\bigr)$$

  * 逆向解码（下行 S1，仅 5 条 RISC-V 指令）：

    $$\text{off} = \text{wan\_port} - 32768,\quad \text{decoded\_gen} = \text{off} \ \& \ 3$$

    $$\text{entry\_idx} = \bigl(((\text{off} \gg 2) \oplus \text{0x15A3}) \times 6645\bigr) \bmod 8192$$

  * 数学保证：$2653 \times 6645 = 17,629,185 = 2152 \times 8192 + 1 \equiv 1 \pmod{8192}$，穷举校验 **32,768 / 32,768 全量双射零冲突**。
* **端口分配域确认（Gate G2 项）**：`32768..65535` 跨入了 IANA Registered Port 区间（`32768..49151`），已纳入 **Gate G2** 与 Modem/CGNAT 侧对齐确认：对于 MiFi 内网发起的外联 NAT 源端口，需确认运营商 CGNAT 与本机控制面服务（如 IMS/VoLTE/TR-069/本地 Web 管理端口）不占用该区间；若需避让，可按需收缩 `port_gen` 至 1-bit（回归 `49152..65535`）。

## 6. DMA1（NATDMA）优化与 N22 访问范式

### 6.1 DMA1（NATDMA）核心规格（V0.6.3 零 RTL 返工）

DMA1 为极简定长 32 B 表项预取引擎（**~3~4K 门，0 KB SRAM，AXI4 只读 Master，AXI Outstanding ≥ 4**）：
* **14-bit 硬件索引预留**：`idx_pack[0..3]` 每个半字由硬件按 `NAT_CH1_IDX_MASK = 0x3FFFU`（14-bit）解包，天然覆盖 8,192 流（13-bit）及未来 16,384 流扩容，无需改 RTL；
* **AXI QoS 提权**：高于 DMA2、仅次于 PHY（200 Kpps 极限带宽仅 `6.4 MB/s`），压平 HyperRAM 排队尾延迟 `L_p99`；
* **与软件大象流缓存互补**：大象流在 N22 本地 DLM 全命中（0 次 DMA1）；长尾/全打散流（P4）由 DMA1 异步预取藏在 S2 背后，两种极端工况全部稳态零丢包。

### 6.2 NATDMA 寄存器编程模型（`nat_prefetch_dma_regs_t`，共 `0x24` 字节）

| 偏移 | 寄存器 | 读写属性 | 位域说明 |
| ----- | ----- | ----- | ----- |
| `0x00` | `ctrl` | W / RW | `[0]=START`，`[1]=IRQ_EN`，`[7]=SOFT_RST` |
| `0x04` | `status` | RO / W1C | `[0]=BUSY`，`[1]=DONE`（W1C），`[2]=AXI_ERR`（W1C） |
| `0x08` | `hot_table_base` | RW | 片外 **256 KB** 热表基地址（32 B 对齐） |
| `0x0C` | `tcm_dst_base` | RW | 本批目的缓冲地址（交替指向 512 B `nat_tcm_pingpong_t` 的 `buf[0]` 或 `buf[1]`） |
| `0x10` | `batch_count` | RW | `[3:0]=count`（取值 `1..8`） |
| `0x14..0x20` | `idx_pack[0..3]` | RW | 打包 8 个 14-bit `entry_idx`（每寄存器低 16-bit 放偶数项 `2k`，高 16-bit 放奇数项 `2k+1`） |

## 7. N22 私有 DLM 软件大象流缓存与跨核一致性（V0.6.3 新增）

为进一步榨干单/多终端大象流（测速、网盘、视频、FTP）的片外访存与功耗，V0.6.3 在 **0 门硬件成本** 下，于 N22 私有 DLM（`0x0200..0x1FFF`）维护参数化 **SoA（Structure-of-Arrays）软件大象流缓存**：

1. **可调规格与 DLM 编译期保护（P0 闭环）**：
   * 支持 `8×4 = 32` 槽（`1,248 B`）、默认 `16×4 = 64` 槽（`2,496 B`）、上限 `32×4 = 128` 槽（`4,992 B`）。
   * USB Ping 缓冲已迁至 DLM `0x2000`（Pong 在 `0x6000`），配合编译期 `_Static_assert(NAT_SW_ELEPHANT_SETS <= 32U)` 与 `u380_mem_map.hpp` 越界断言，杜绝任何参数越界踩内存风险。
2. **双重准入 + 两级淘汰**：
   * **准入**：仅当 `pkt_len >= 256 B` 且满足 `(本批同流出现 >= 2 次 OR 距上次活跃 FLT <= 20 ms)` 时晋升，天然免疫 DNS/SYN Flood/端口扫描污染。
   * **淘汰**：第 1 优先级回收“死槽”（`valid == 0` 或 `cached_gen != set_inv_gen[set]`）；第 2 优先级执行 **1-bit Clock（Second-Chance）**，单指令维护 `ref_bit`，保护持续满载主流不被短时突发误踢。
3. **无锁全写路径失效协议（MAJOR-1 闭环）**：
   * Core0 对片外 256 KB 热表的 **任意写操作**（不仅包含删除与复用，还严格覆盖 **原地改写 `flags` / `client_gen` / `port_gen` / `pdn_id`**）都必须调用 SSOT 封装函数 `nat_core0_invalidate_set(set_inv_gen, entry_idx)`：先执行 `__ATOMIC_RELEASE` 屏障，再递增对应 `set_inv_gen[entry_idx & (SETS-1)]`。
   * N22 侧在发起 DMA1 预取前快照 `gen_snap`，落地写缓存前复核 `gen_snap == set_inv_gen[set]`（`__ATOMIC_ACQUIRE`），命中读时同样校验 `cached_gen == set_inv_gen[set]`，彻底封死原地改写导致的静默错投窗口。
