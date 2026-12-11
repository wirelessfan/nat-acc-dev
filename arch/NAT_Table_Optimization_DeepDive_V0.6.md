# U380 5G NR RedCap MiFi — NAT 表存储、寻址与 NATDMA（DMA1）优化专题

> **适用基线**：V0.6 零 Cache 双轻量 DMA 架构（`nat_dataplane_spec_v06.h` SSOT，5G NR RedCap 下行 220 Mbps / 上行 110 Mbps = 双向 330 Mbps）
>
> **覆盖规格**：4,096 动态并发流、64 并发终端、16 条静态端口转发/DMZ、Core2（Andes N22 @ 200 MHz）+ DMA1（NATDMA）+ DMA2（SG-DMA）

## 1. 原来的 256 KB 是如何部署的

在 V0.1 初始卸载方案（以及现网 U560 NuttX/lwIP 软件参考基线）中，片外 DDR/HyperRAM 需要为 4,096 条并发 NAT 流分配 **256 KB** 连续空间，其本质是 **“大而全的 64 B 单条热表项 × 4,096 条”** 粗放部署：

1. **U560 现网软件基线对照**：`ref_code/u560_mifi` 中的 `struct ipv4_nat_entry` 占用 **52 B**（含 16 B 侵入式双向哈希链表节点 `hash_inbound` 8 B + `hash_outbound` 8 B，以及 36 B 协议语义与时间戳字段），在硬件总线/Cache Line 对齐（64 B）后自然膨胀为 **64 B/条**。

2. **V0.1 硬件卸载 256 KB（`4096 × 64 B`）的字段构成**：

   * **重复的终端二/三层信息（\~12 B/条）**：每条流都冗余保存了一份 `LAN_IP (4 B)`、`LAN_MAC (6 B)` 与出口接口号 `Out_Iface (1~2 B)`。实际上 MiFi 最多接入 64 台终端，同一台手机开 100 条 TCP 流，同样的 MAC/IP 在 256 KB 表里被重复存了 100 遍。

   * **可推导的 WAN 侧信息（\~6 B/条）**：每条流都存了 `WAN_IP (4 B)` 与 `WAN_Port (2 B)`。但单 PDN 拨号下所有流共享同一个全局 `WAN_IP`，且外网端口由本机分配，无需额外占存储。

   * **预计算校验和差量（4 B/条）**：原本存放了 `ip_csum_delta (2 B)` 与 `l4_csum_delta (2 B)`，企图省去现场计算，结果与 `TTL - 1` 及 `WAN_IP` 变更强耦合（一旦拨号重连换 IP，必须暂停快路径重建全表 4,096 条）。

   * **冷控制面与统计字段混排（\~24 B/条）**：把仅在建流/30s 老化才用的 `create_time`、`expire_time`、`last_seen_ms`、流字节/包统计以及双向链表指针 `prev/next` 全部塞进热表，导致 N22 每转一个包就要对片外热表执行“读-改-写”，彻底破坏单写者（Single-Writer）模型。

**原 256 KB 部署的核心痛点**：

* 片外容量翻倍，单次 64 B 突发占用双倍 HyperRAM/DDR 带宽；

* 若配合硬件 Cache（如 V0.2 16 KB DataCache），64 B 表项下只能缓存 256 条流，多终端高并发下极易发生 Cache Thrashing；

* 若走传统软件链表寻址，每次哈希冲突追指针都要付出一次片外延迟 `L (100~300 cyc)`，无法稳定支撑 330 Mbps + 小包突发。

## 2. 为什么片外可以优化为 128 KB（同等 4,096 流规格）

V0.2 → V0.6 通过 **“维度归一 + 冷热分离 + 数学编码消除冗余 + 现场算替代预存”** 五项架构手术，在 **4,096 流、64 终端、Full-Cone/五元组完整功能零缩水** 的前提下，将单条片外热表项无损压缩至严格对齐的 **32 B**（`4096 × 32 B = 128 KB`），且片外热表对 N22 变为 **严格只读**。

### 2.1 64 B → 32 B 五大瘦身对照

| 优化项 | 原 64 B 热表占用 | V0.6 优化方案 | 节省空间与架构红利 | 
| ----- | ----- | ----- | ----- | 
| **1. 终端信息外移（D4）** | 每条流存 `LAN_IP (4B) + LAN_MAC (6B) + Iface (1B)` | 外移至片上 **`Client Table`（`64 × 16 B = 1 KB`）**，热表仅留 `client_idx (1B) + client_gen (1B)` | **省 9 B/条**；顺带消除软件快路径每包查 ARP 争抢 `lock_tcpip_core` 全局锁；`client_gen` 防止终端下线重分配后误投旧 MAC | 
| **2. WAN 端口/IP 消除** | 每条流存 `WAN_IP (4B) + WAN_Port (2B)` | `WAN_IP` 放 1 个全局寄存器/变量；`WAN_Port` 通过 **14-bit 可逆置换** 由 `entry_idx + port_gen` 现场算得 | **省 6 B/条**；同时实现下行 O(1) 零哈希表反解 | 
| **3. 删除校验和差量（D3 / V05-02）** | 预存 `ip_csum_delta (2B) + l4_csum_delta (2B)` | 彻底删除，Phase 2 现场按 **RFC 1624** 增量更新（仅 \~20\~30 cyc，被 DMA1 流水完全掩盖） | **省 4 B/条**；彻底解耦 `TTL - 1` 与 `WAN_IP` 变更，换 IP 时 Core0 只改 1 个全局变量，无需重建 4,096 条热表 | 
| **4. 冷控制面与统计剥离** | 热表混放时间戳、老化、统计、双链表指针（\~24 B） | 老化时间移至片上 **`8 KB FLT`（`4096 × uint16_t @ 10ms`）**；建流/TCP 状态留 Core0 私有 DDR `nat_ctrl_meta[4096]`；流量统计由 **DMA2 硬件累加器（`64 × 24 B = 1.5 KB`）** 完成 | **省 \~24 B/条**；N22 对 128 KB 热表 **零写操作**，消除一切跨核写一致性与 Cache 脏行回写风险 | 
| **5. 静态规则解耦（R2-03）** | 与动态流混用槽位与标志位 | 16 条静态端口转发/DMZ 独立放片上 **`128 B` 小表（`16 × 8 B`）** | 永不挤占 4,096 动态槽位，且不绑定 `perm12(idx)` 端口公式 | 

### 2.2 V0.6 冻结的 32 B 片外热表布局（`nat_hot_entry_t`）

全表共 `4096 × 32 B = 128 KB`，32 字节对齐（单次 AXI 32 B 突发完整拉取 1 条流），Core0（N45）唯一写者，N22 / DMA1 严格只读：

| 偏移 | 字段名 | 宽度 | 说明 | 
| ----- | ----- | ----- | ----- | 
| `0x00` | `flags` | 1 B | `[0]=Valid`，`[1]=Established`，`[3:2]=Proto (1=TCP, 2=UDP)` | 
| `0x01` | `client_idx` | 1 B | 指向片上 1 KB `Client Table`（`0..63`） | 
| `0x02` | `client_gen` | 1 B | 终端租约代际号，与 `client_table[client_idx].client_gen` 比对防串流 | 
| `0x03` | `port_gen` | 1 B | `[1:0]=2-bit` 端口代际号（R2-01），防止端口快速复用窗口内的旧包误投 | 
| `0x04` | `lan_port` | 2 B | 内网终端源端口 | 
| `0x06` | `remote_port` | 2 B | 外网服务器端口 | 
| `0x08` | `remote_ip` | 4 B | 外网服务器 IPv4（上行 5 元组校验；下行 Full-Cone 可配置跳过） | 
| `0x0C` | `rsvd0` | 4 B | 保留置 0（V05-02 已清除原校验和差量字段） | 
| `0x10` | `ul_hash_key` | 4 B | 上行 5 元组哈希特征键，用于快速冲突筛查 | 
| `0x14` | `next_idx` | 2 B | 上行哈希冲突拉链指针（`0xFFFF` 表示链尾） | 
| `0x16` | `rsvd1` | 2 B | 对齐保留 | 
| `0x18` | `rsvd2[2]` | 8 B | 预留扩展（严禁放置任何每包写计数器） | 

## 3. 上行 NAT 与下行 NAT 存储（索引）分开的合理性说明

### 3.1 核心原则：“数据本体合表（128 KB），查找索引分流”

首先需要明确：**128 KB 片外热表本身是上下行共享的同一份物理表**（避免同一条流存两份造成 256 KB 膨胀与双表同步竞态）；真正“分开存储与设计”的是 **上下行的查找索引路径**：

* **下行索引**：**0 字节片上哈希表**，纯数学 O(1) 反解；

* **上行索引**：**12\~16 KB 片上 5 元组紧凑哈希表**。

将其分开而非强行统一为一张双向哈希表，有三条硬核工程理由：

1. **查找键（Lookup Key）的数学可控性完全不对称**

   * **下行（WAN → LAN）**：数据包携带的目的端口 `WAN_Port` 是 **本机自己分配的**，天然可控。只要把 `entry_idx` 编码进 `WAN_Port`，下行收到包后 5 条 ALU 指令即可 O(1) 算出物理地址，**零片上索引内存、零哈希冲突、零链表跳转**。

   * **上行（LAN → WAN）**：终端发出的 `(LAN_IP, LAN_Port, Remote_IP, Remote_Port, Proto)` 5 元组完全由外部应用随机决定，无法做算术反推，只能通过哈希索引定位 `entry_idx`。

2. **协议语义与匹配粒度不同**

   * 下行对齐现网 U560 的 **Full-Cone NAT**（`CONFIG_NET_NAT44_SYMMETRIC` 关闭），只需校验 `entry_idx + port_gen + proto`，天然兼容 STUN/P2P 穿透；

   * 上行必须做 **完整 5 元组精确匹配**，防止同一台手机并发多条连接时因短哈希碰撞发生串流。

3. **消除双向侵入式指针开销**

   * 若沿用传统软件栈把上下行哈希链都挂在热表上，每条表项要多吃 16 B 指针（破坏 32 B 紧凑度），还会把下行本可 O(1) 的优势退化成链式查找。索引分流后，下行完全不碰哈希表，上行也只需在 32 B 热表尾部留 2 B `next_idx` 兜底极少数冲突。

### 3.2 WiFi1 ↔ WiFi2（及 WiFi ↔ USB RNDIS）之间是否过 NAT？

**明确结论：不过 NAT！全部走纯二层本地桥接（Local Bridge Fast-Path），零 DDR 热表访问。**

| 互访场景 | 是否经过 NAT | 数据面实际转发路径 | N22 / DMA1 开销 | 
| ----- | ----- | ----- | ----- | 
| **WiFi1 ↔ WiFi2（同 BSS / 同子网）** | **否** | 默认由 Wi-Fi 芯片内部 AP Intra-BSS 直接二层环回转发；即便帧上送到 N22，N22 识别目的 IP 属于 LAN 子网且命中片上 `1 KB Client Table` 后，直接打标 `PKT_META_FLAG_LOCAL_BRIDGE`（`nat_entry_idx = 0xFFFF`），原样二层转出（若开启 AP 隔离/访客网策略则直接丢弃或 Punt Core0） | **不启动 DMA1**，不读 128 KB 热表，不改 IP/Port/TTL | 
| **WiFi (SDIO) ↔ USB (RNDIS)** | **否** | 同属 LAN ↔ LAN 二层桥接。N22 在片上完成 `SDIO ↔ RNDIS` 协议头转换，直接由 **DMA2（SG-DMA）** 零拷贝搬移 Payload | 零 NAT 表访问、零 Core0 打扰（100 Kpps 仅占 N22 **6.0%** CPU） | 
| **罕见例外：Hairpin NAT（发夹弯）** | **是（慢路径）** | 仅当 WiFi1 刻意访问本机 **WAN 公网 IP + 映射端口** 回访 WiFi2 时触发；因极低频，直接 Punt 给 Core0（N45）软件协议栈处理，不增加 N22 快路径分支复杂度 | 不污染快路径 | 

## 4. 上行 NAT 优化后的存储与寻址方式（LAN → WAN）

### 4.1 分层存储布局

* **片上 SRAM — 上行 5 元组紧凑索引表（12 KB 或 16 KB）**：

  * **12 KB 紧凑版**：`4096 × 3 B`，每槽为 `[12b Hash_Tag | 12b entry_idx]`；

  * **16 KB 对齐版（推荐，访存免跨字节拆拼）**：`4096 × 4 B`，每槽为 `[16b Hash_Tag | 12b entry_idx | 4b Flags]`。

  * **关键改进**：使用 **完整 5 元组** 计算哈希（替代现网 3 元组哈希，避免单终端多并发连接把固定桶打爆）；空槽标记为 `0xFFF`，Core0 唯一写者、N22 只读。

* **片上 SRAM — 辅助功能表**：`1 KB Client Table`（`64 × 16 B`）+ `8 KB FLT`（`4096 × 2 B`）。

* **片外 DDR/HyperRAM**：`128 KB` 统一热表 `nat_hot_entry_t[4096]`。

### 4.2 四步流水寻址与改写流程

1. **阶段 S1（片上哈希定位，\~25 cyc/包）**：

   * N22 扫描 DTCM/LLRAM 中 16 KB Ping/Pong 缓冲里的报文头，提取 5 元组 `(LAN_IP, LAN_Port, Remote_IP, Remote_Port, Proto)`；

   * 计算 32-bit 哈希值 `h`，取低 12-bit 作为桶索引 `bucket = h & 0xFFF`，高 16-bit 作为 `tag`；

   * 单周期查片上 UL 索引表：若 `Valid == 0` 或 `tag` 不匹配且无冲突标志，说明为 **首包 Miss**，直接打标 `PKT_META_FLAG_PUNT_CORE0` 送 N45 建流，**绝不触发无意义的片外 DDR 读**；

   * 若命中，取出 12-bit 候选 `entry_idx` 写入 `pkt_meta_t.nat_entry_idx`。

2. **DMA1 异步预取（与 S2 并发重叠）**：

   * N22 凑齐当前子批（最多 8 个 `entry_idx`，16 包 RNDIS 自动拆为 2×8 子批）后，写入 DMA1 寄存器并启动；DMA1 自动计算 `hot_table_base + (entry_idx << 5)`，把最多 `8 × 32 B = 256 B` 表项拉入片上 512 B Ping-Pong 缓冲。

3. **阶段 S3（精确校验与防串流）**：

   * DMA1 完成后，N22 从片上缓冲读取 32 B `nat_hot_entry_t`，校验：`flags.Valid == 1`、`Proto`、`ul_hash_key`、`lan_port`、`remote_port`、`remote_ip`，并核对 `entry.client_gen == client_table[entry.client_idx].client_gen`；

   * 若因极低概率哈希碰撞导致 5 元组不符，检查 `entry.next_idx != 0xFFFF` 走冲突回退（同步直读下一节点或 Punt）。

4. **现场编码与报文改写**：

   * 调用 5 指令内联函数 `nat_encode_wan_port(entry_idx, entry.port_gen)` 现场生成 `WAN_Port`；

   * 读取全局 `wan_ip`，锁存旧头字段后按 **RFC 1624** 现场增量更新 IPv4 + L4 Checksum 与 `TTL - 1`；

   * 回写片上活跃表 `FLT[entry_idx] = Tick_10ms`，通知 DTD / 踢 DMA2 搬运出队。

## 5. 下行 NAT 优化后的存储与寻址方式（WAN → LAN）

### 5.1 零片上哈希表架构

下行路径在片上 **完全不需要任何哈希表**，仅依赖三张极小功能表：

* **静态规则表（`128 B`，`16 × 8 B`）**：承载端口转发 / DMZ，优先匹配；

* **Client Table（`1 KB`，`64 × 16 B`）**：根据 `client_idx` 单周期取出目标终端的 `lan_ip`、`lan_mac[6]`、`client_gen` 和出口类型 `dst_port`（`DP_PORT_USB_RNDIS` 或 `DP_PORT_SDIO_WIFI`）；

* **FLT（`8 KB`）**：单周期回写活跃时间戳。

### 5.2 14-bit WAN 端口可逆置换编解码（V0.6 SSOT）

为兼顾 **O(1) 零冲突寻址**、**防端口扫描预测（G4）** 与 **2-bit 端口复用代际保护（R2-01）**，V0.6 将 `12-bit entry_idx` 与 `2-bit port_gen` 编码进 `14-bit` WAN 端口空间（`10000 .. 26383`，跨度 `16,384`；若需对齐 U560 IANA 临时端口段，只需改 1 个宏 `NAT_WAN_PORT_BASE = 49152U` 即可覆盖 `49152 .. 65535`）：

* **12-bit 双射线性同余置换**（`nat_dataplane_spec_v06.h` 编译期 `_Static_assert` 锁死数学关系）：

  * 正向编码（上行）：
    

    $$
    \text{perm12}(\text{idx}) = ((\text{idx} \times 2653) \bmod 4096) \oplus \text{0x5A3}
    $$

    $$
    \text{wan\_port} = 10000 + \bigl((\text{perm12}(\text{idx}) \ll 2) \mid (\text{port\_gen} \ \& \ 3)\bigr)
    $$

  * 逆向解码（下行 S1，仅 5 条 RISC-V 指令）：
    

    $$
    \text{off} = \text{wan\_port} - 10000,\quad \text{decoded\_gen} = \text{off} \ \& \ 3
    $$

    $$
    \text{entry\_idx} = \bigl(((\text{off} \gg 2) \oplus \text{0x5A3}) \times 2549\bigr) \bmod 4096
    $$

  * 数学保证：$2653 \times 2549 = 6,762,497 = 1651 \times 4096 + 1 \equiv 1 \pmod{4096}$，穷举校验 **16,384 / 16,384 全量双射零冲突**。

### 5.3 四步流水寻址与还原流程

1. **阶段 S1（静态优先 + O(1) 反解，\~25 cyc/包）**：

   * 先快扫片上 16 条静态规则表（128 B），命中则直接按静态映射改写，不碰动态 128 KB 表；

   * 未命中则对报文目的端口执行 `nat_decode_wan_port()`：若超出 `[10000, 26383]` 范围直接 Punt Core0；否则直接得到 `(entry_idx, decoded_gen)`。

2. **DMA1 异步预取（与 S2 并发重叠）**：

   * 打包本批 `entry_idx` 启动 DMA1 预取 32 B 热表项；与此同时，N22 在 S2 并行构造下行目标外设帧头模板（44 B RNDIS 头 / 14 B Eth 头 / SDIO 头）与 DMA2 链表。

3. **阶段 S3（三层代际校验）**：

   * 读片上已落地的 32 B `nat_hot_entry_t`，校验 `flags.Valid == 1`、`entry.port_gen == decoded_gen`、`Proto` 匹配；

   * 用 `entry.client_idx` 查片上 `1 KB Client Table`，校验 `client.flags.Valid == 1` 且 `entry.client_gen == client.client_gen`（任一失败则 Punt Core0 或丢弃，防止旧连接残留包错投到新接入终端）。

4. **现场还原与零拷贝拼装**：

   * 将目的 IP/Port 替换为 `client.lan_ip / entry.lan_port`，填充目的 MAC 为 `client.lan_mac[6]`，`TTL - 1` + RFC 1624 增量 Checksum，更新 `FLT[entry_idx]`；

   * 按 `client.dst_port` 触发 **DMA2（SG-DMA）**，将 `[片上 SRAM 新头] + [片外 HyperRAM/DDR 原 Payload]` 零拷贝拼装发往 USB RNDIS 或 SDIO Wi-Fi。

## 6. DMA1（NATDMA）优化了什么，N22 应该如何访问 NATDMA

### 6.1 DMA1（NATDMA）优化了什么？

DMA1 是一个专为 128 KB NAT 热表定制的 **极简定长 32 B 表项预取引擎（\~3\~4K 门，0 KB SRAM，AXI4 只读 Master）**，它从根本上解决了零 Cache 架构的访存延迟痛点：

1. **用“访存-计算重叠（DAE）”替代 16.5 KB 硬件 Cache，且免疫抖动**

   * V0.2 的 16.5 KB 硬件 DataCache 受限于工作集大小，在 2,048 流高并发抖动（P4）下命中率跌至 **22%**，N22 算力飙升至 **102.6%（丢包）**；

   * DMA1 的延迟隐藏机制 **与并发流数完全无关**——无论 10 条流还是 4,096 条流随机打散，P4 下 N22 稳定在 **32.2%（Path A）/ 36.7%（Path B），零丢包**，同时省去 16.5 KB SRAM、Tag Parity、Staging Buffer 与 `INV_ADDR/INV_ALL` 一致性状态机。

2. **AXI Outstanding ≥ 4 压平延迟，100% 藏在 N22 计算背后**

   * CPU 同步直读 8 条片外热表是串行停顿 `8 × L`（最坏 `2,400 cyc = 12 µs`）；

   * DMA1 并发发出多笔 32 B 对齐突发读（Outstanding ≥ 4），即便叠加上 DMA2 并发总线争用 `+150 cyc`，8 条表项总拉取耗时仅 **`~590 cyc（2.95 µs）`**，远小于 N22 的 S2（`3.2~4.0 µs`）与 Phase 2（`1,520 cyc = 7.6 µs`），N22 零空转等待。

3. **免内存描述符链表，极简 MMIO 打包触发**

   * 通用 SG-DMA 搬运 8 个离散 32 B 表项需要在内存里写 8 个 32 B LLI 描述符（256 B），DMA 自己还得先读 8 次描述符；

   * NATDMA 直接把 8 个 12-bit `entry_idx` 塞进 4 个 32-bit 寄存器（`idx_pack[0..3]`），硬件自动算 `hot_table_base + (idx << 5)` 并顺序写入 256 B 片上 Ping/Pong 槽位，**零链表读开销**。

4. **独立 AXI QoS 提权，无带宽副作用**

   * 即使在 200 Kpps 极限突发下，DMA1 带宽也仅 `200K × 32 B = 6.4 MB/s`，因此可以放心赋予 **高于 DMA2、仅次于 PHY** 的 AXI QoS 优先级，把 HyperRAM 排队尾延迟 `L_p99` 压到最低。

### 6.2 NATDMA 寄存器编程模型（`nat_prefetch_dma_regs_t`，共 `0x24` 字节）

| 偏移 | 寄存器 | 读写属性 | 位域说明 | 
| ----- | ----- | ----- | ----- | 
| `0x00` | `ctrl` | W / RW | `[0]=START`（写 1 脉冲触发整批预取），`[1]=IRQ_EN`（完成中断使能），`[7]=SOFT_RST` | 
| `0x04` | `status` | RO / W1C | `[0]=BUSY`（1=预取在飞），`[1]=DONE`（W1C，批次全部落地），`[2]=AXI_ERR`（W1C，总线错） | 
| `0x08` | `hot_table_base` | RW | 片外 128 KB 热表基地址（32 B 对齐，系统初始化配置 1 次即可） | 
| `0x0C` | `tcm_dst_base` | RW | 本批目的缓冲地址（交替指向 512 B `nat_tcm_pingpong_t` 的 `buf[0]` 或 `buf[1]`） | 
| `0x10` | `batch_count` | RW | `[3:0]=count`（取值 `1..8`，本批有效表项个数） | 
| `0x14..0x20` | `idx_pack[0..3]` | RW | 打包 8 个 12-bit `entry_idx`（每寄存器低 16-bit 放偶数项 `2k`，高 16-bit 放奇数项 `2k+1`） | 

> **Gate G7 目的地址适配**：若芯片集成开启 N22 DLM Slave Port（`NAT_CH1_DST_IS_DLM_SLV = 1`），`tcm_dst_base` 直接指向 N22 本地 DLM（Phase 2 单周期读，\~215 cyc/包）；若未开启（`= 0`），只需将 `tcm_dst_base` 指向紧耦合片上局部 SRAM（3\~5 cyc/字，\~245 cyc/包），**N22 驱动逻辑一行不用改**。

### 6.3 N22 访问 NATDMA 的标准固件范式

N22 访问 NATDMA 遵循 **“低速单包直读绕过 + 批量 Ping-Pong 双缓冲流水”** 两条铁律：

1. **单包直通旁路（`count == 1`）**：低速交互/Ping 场景（如 150 µs 超时仅收到 1 个包）时，N22 直接 CPU 同步读 32 B 热表，省去写寄存器与中断上下文开销。

2. **16 包 RNDIS → 2 × 8 包 Ping-Pong 流水（NB-4）**：当收到大包或聚合包（`2 ≤ count ≤ 16`）时，自动切分为 `sub0 = pkt[0..7]`（落 Ping `buf[0]`）与 `sub1 = pkt[8..15]`（落 Pong `buf[1]`）：

```
/* 1. 系统启动初始化（仅执行 1 次） */
void nat_dma1_init(nat_prefetch_dma_regs_t *ch1, uint32_t ddr_hot_table_pa) {
    ch1->ctrl = NAT_CH1_CTRL_SOFT_RST;
    ch1->hot_table_base = ddr_hot_table_pa;      /* 128 KB 热表基址，32B 对齐 */
    ch1->ctrl = NAT_CH1_CTRL_IRQ_EN;             /* 使能完成中断 IRQ1 */
}

/* 2. 数据面主循环：S1 踢 Ping → S2 并发干活 → IRQ1/DONE 消费 S3（并预踢 Pong） */
void n22_process_subbatch(nat_prefetch_dma_regs_t *ch1,
                          nat_tcm_pingpong_t *pp,
                          pkt_meta_t *meta, uint32_t count, uint32_t bank) {
    uint16_t idx_list[NAT_CH1_BATCH_MAX];
    /* Step A (S1): 片上算 idx（上行查 UL 索引 / 下行 5 指令反解） */
    for (uint32_t i = 0; i < count; i++) {
        idx_list[i] = meta[i].nat_entry_idx;
    }

    /* Step B: 写 6 个 MMIO 寄存器启动 DMA1（零描述符构造） */
    nat_ch1_kick_batch(ch1, (uint32_t)&pp->buf[bank][0], idx_list, count);

    /* Step C (S2): N22 绝不原地死等！立刻并行拆 uni-netbuf / 拼新头模板 / 准备 DMA2 链表 */
    n22_prepare_egress_headers_and_dma2_lli(meta, count);

    /* Step D: 等待 IRQ1 唤醒（或短轮询 STATUS.DONE），清 W1C 标志并检错 */
    while ((ch1->status & NAT_CH1_STAT_DONE) == 0U) { /* WFI 或切去处理另一组缓冲 */ }
    uint32_t st = ch1->status;
    ch1->status = NAT_CH1_STAT_DONE | NAT_CH1_STAT_AXI_ERR; /* W1C */
    if (st & NAT_CH1_STAT_AXI_ERR) {
        /* 异常兜底：整批 Punt Core0 并上报故障计数 */
        return;
    }

    /* Step E (S3): 在片上 pp->buf[bank][0..count-1] 上单周期读表、校验、改写、踢 DMA2 */
    /* 若还有下一子批（如 RNDIS 的 pkt[8..15]），先踢 bank^1 给 DMA1，再进本批 S3！ */
    n22_apply_nat_and_kick_dma2(&pp->buf[bank][0], meta, count);
}

```

**三点固件协同注意事项**：

* **先踢下一批再消费当前批**：对于 16 包 RNDIS，`sub0` 落入 `Ping` 后，N22 先花 \~15 cyc 踢 `sub1` 进 `Pong`，再开始 `sub0` 的 S3 改写（\~1,520 cyc），使 `sub1` 的 DMA1 拉取被 `sub0` 的 S3 100% 隐藏。

* **内存序与 RCU 宽限期**：Core0 删除或复用热表槽位时，必须先清 `Valid = 0` + 内存屏障，再等待推导宏 `NAT_RCU_GRACE_US = 24 µs`（覆盖 2 个在飞批 + 2 倍最坏 `L_max`）后才能重用该 `entry_idx`，确保 DMA1 不会拉到被撕裂的半新半旧表项。

* **无 Cache 无需维护软件 Flush**：因 N22 侧已取消硬件 DataCache 且热表严格只读，N22 消费 `pp->buf[bank]` 前无需任何 `dcache.invalidate` 操作，只要确保编译屏障防止编译器提前加载即可。