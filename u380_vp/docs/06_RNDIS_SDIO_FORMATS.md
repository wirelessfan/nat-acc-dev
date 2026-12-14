# V0.9.5 收发格式参考 · USB RNDIS 与 AIC Wi-Fi SDIO

供向量生成、N22 固件解析和出口对拍共用。文中的 RX/TX 以 MiFi SoC 为观察点。UL 从 LAN 到蜂窝网，DL 从蜂窝网到 LAN。USB 的 IN/OUT 以 USB 主机为观察点。所有偏移单位为字节，区间左闭右开，`alignN(x)` 向上取整到 N 的倍数。

| 数据方向 | SoC 入口 | NAT 前后 | SoC 出口 |
|---|---|---|---|
| PC 上行 | USB bulk OUT，RNDIS RX | Ethernet → IPv4 → SNAT | DTD 取 L3，N45 接续 |
| Wi-Fi STA 上行 | SDIO RX，芯片到 SoC | 802.11 → Ethernet → IPv4 → SNAT | 同上 |
| 蜂窝下行 | DTD 侧 L3 | DNAT，查客户端构造 L2 | USB bulk IN 或 SDIO TX |
| USB ↔ Wi-Fi | LAN 入口 | FDB 桥接，绕过 NAT | 另一 LAN 端口 |

下列格式来自《Packet Parser 格式详解》2026-11-08 修订、《AIC WiFi-SDIO 数据通路》《802.11 → 802.3 帧格式转换》、《MIFI 路由器包格式转化全景图》及 SDK v1.2.0 (`aic_lib_reco_updt` / ADMA Scatter-Gather) 实测复核。缓冲所有权与仿真验收见 [uni_netbuf 与数据流建模](07_UNI_NETBUF_AND_REPLAY.md)。

## 1. USB RNDIS

### 1.1 每条数据消息

令 `C` 为消息起点，`M` 为 MessageLength，`E` 为 Ethernet 起点，`L` 为 Ethernet 字节数。消息头是 11 个 LE32。Ethernet II 的 EtherType 与 IP/TCP/UDP 多字节字段按网络序读取。ECM 直接交付 Ethernet，单独选择入口格式。

| 相对 C | 字段 | 解析与生成 |
|---:|---|---|
| 0 | MessageType | 数据消息 1 |
| 4 | MessageLength | 包含头、数据区及计入本条的 pad，决定下一条的位置 |
| 8 | DataOffset | 基准为 C+8，常用值 36，因此 E=C+44 |
| 12 | DataLength | L，含 L2 头，不含 RNDIS 头及帧间补齐 |
| 16 / 20 / 24 | OOBDataOffset / OOBDataLength / NumOOBDataElements | 普通路径为零，扩展信息走慢路径 |
| 28 / 32 | PerPacketInfoOffset / PerPacketInfoLength | 普通路径为零，PPI 交慢路径 |
| 36 / 40 | DeviceVcHandle / Reserved | 生成置零，模型仅接受零值进入快路径 |

以仓库的 44 B 定义为准。[rndis_pkt_hdr_t](../include/nat_dataplane_spec_v06_3.h#L162)

### 1.2 RX 遍历与 TX SG

RX 每次以 USB 实际交付的长度 `T` 为界。以下是模型的解析顺序。

1. 检查 `C ≤ T`，`R=T−C ≥ 44`，再读 Type、M、DataOffset。要求 Type=1，`44 ≤ M ≤ R`。
2. 先验 `DataOffset ≤ M−8`，再求 `D=8+DataOffset`。要求 `D ≥ 44`、`L ≤ M−D`。帧区间为 `[C+D,C+D+L)`。允许头后有空隙。
3. 用宽整数求 `step=align4(M)`。仅当 `M=R` 时，末条可按 M 结束。其余情况要求 `step ≤ R`。下一条从 `C+step` 开始。游标或长度非法时停止本次聚合，记录出错位置，保留已提交的独立帧。
4. 边界可信后才判断 PPI、OOB 和 L2。先保证读得到 14 B Ethernet II 头，再读 EtherType。IPv4 快路径按 IP Total Length 取 L3，限制在 `L−14` 以内。VLAN、短帧等按入口策略分流。独立记录 ETH 最小帧补齐、RNDIS pad、USB 终止开销。

TX SG 为每条消息单独提供 44 B 头、Ethernet 数据和可选帧间 pad。当前实现把下一条消息起点对齐到 **8 B**，`pad=align8(44+L)−(44+L)`，将 pad 加进**前一条** M，DataLength 仍为 L。最后一条无需为了下一条补齐。若整个传输长度恰为 512 B 倍数，参考 TX 路径另发一个终止字节，单独计入总线字节。模型在 USB 适配层按选定策略识别此尾字节，不能把任意残尾吞掉。SG 预算需容纳现有段、本次头和数据、可选 pad 及预留终止段。

### 1.3 两条消息的黄金向量

取无 VLAN、无 FCS 的 L3 长度 297 和 64，L 分别为 311 和 78。两条的 DataOffset 均为 36，附加字段均为零。第一条头的前 16 B 在 RX 最小补齐样例中为 `01 00 00 00 63 01 00 00 24 00 00 00 37 01 00 00`。

| 模型向量 | M₀ / 帧间 pad | 第二条 C | E₀ / E₁ | IP₀ / IP₁ | M₁ | T |
|---|---|---:|---|---|---:|---:|
| RX，pad 在 M₀ 外 | 355 / 1 | 356 | 44 / 400 | 58 / 414 | 122 | 478 |
| TX SG，pad 计入 M₀ | 360 / 5 | 360 | 44 / 404 | 58 / 418 | 122 | 482 |

两种字节流交给 RX 后都应恢复相同的 361 B L3。另测 DataOffset=40 的合法头间隙、DataOffset=0 的非法下界、最后一条短 pad、PPI 慢路径、恰好 512 B 的 TX 终止。RX 步进和 TX 对齐分别测试。

## 2. AIC SDIO RX 聚合

### 2.1 传输和块边界

先看接收通知。忙位 bit7 置位时等待读取，空闲后低 7 位值 ≤ 0x3F 时取块数 × 512 B，否则取长度寄存器值 × 4 B。接收聚合区按 32 B 对齐建模。**512 B 是总线块粒度，内部每块按 4 B 步进。** 传输长度由本次 DMA 有效长度给出，不能用分配容量替代。

| 相对块首 B | 大小 | 字段及用途 |
|---|---:|---|
| 0x00 | 2 | LE16 frmlen，记为 n，排除前导和 pad。0 表示结束 |
| 0x02 | 1 | 低 7 位（`raw & 0x7F`）有效：`0x00` 数据，`0x11` 控制响应，`0x12` TX 完成，`0x13` 日志；bit7 为固件/硬件状态标志（例如 `0x92` 需按 `0x12` 解析），bit4 标识消息族 |
| 0x03 | 1 | 数据块低 6 位 MPDU 计数，高 2 位 AMPDU 计数 |
| 0x04–0x23 | 32 | 数据块 TSF 和接收向量，普通 NAT 可跳过 |
| 0x24 | 4 | LE32 status，解密状态 [4:2]，PHY/FCS 错误 bit7/8，地址不匹配 bit9 |
| 0x28 / 0x2C | 各 4 | PHY 信道信息 |
| 0x30 | 4 | LE32 rx_flags，见下表 |
| 0x34 / 0x38 | 各 4 | pattern 与保留空间 |
| 0x3C | n | 数据块中的 802.11 帧，首地址 F=B+60 |

消息块只读前 4 B，消息体从 B+4 开始。每次先验剩余 `R ≥ 4`，读 n，遇 0 结束。数据取 `h=60`，已识别的消息取 `h=4`。检查 `R ≥ h`、`n ≤ R−h`、`align4(h+n) ≤ R` 后再提交并前进。未知类型无法确认头长时停止并上报。模型要求末块也有完整对齐空间，恰好耗尽 R 时正常结束。保留消息的顺序，尤其要将 0x12 送到 TX 回收队列。任一数据块的解析和逐帧 DMA 读均限于自己的范围。

| rx_flags 位 | 处理 |
|---|---|
| 0 / 1 / 2 / 3 | A-MSDU、802.11 MPDU、四地址、新 peer。首版逐项记录并交慢路径 |
| 5 | 需要重排，交重排队列或 PUNT，同 STA/TID 有序放行 |
| 6 | upload，普通转发要求为 1 |
| 7 | monitor 配置下走专用接收 |
| [15:8] / [23:16] / [31:24] | VIF / STA / 目的 STA 索引。参考实现限 VIF 0..3，0xFF 表示无效或未知 |

### 2.2 从 802.11 得到 Ethernet 视图

先排除接收错误、禁止上送、管理/控制、四地址、MAC 分片、重排和 A-MSDU。仅对普通 Data 或 QoS Data 执行下列换算。FC 为 F+0 的 LE16。地址 A1、A2、A3 从 F+4、+10、+16 开始，各 6 B。SeqCtl 在 F+22，低 4 位是分片号，高 12 位是 SN。MoreFrag 为 FC bit10。三地址 QoS Control 在 F+24，低四位为 TID，bit7 提示 A-MSDU。A-MSDU 另有 `DA6 | SA6 | BE16长度 | 子帧体` 和 4 B 间隔补齐，首版整帧 PUNT。

| ToDS / FromDS | DA / SA | 场景 |
|---|---|---|
| 0 / 0 | A1 / A2 | 直连数据 |
| 1 / 0 | A3 / A2 | STA → AP |
| 0 / 1 | A1 / A3 | AP → STA |
| 1 / 1 | A3 / A4 | 四地址，先分流 |

- H 为 MAC 头长，基本 24 B，四地址加 6，QoS 加 2，存在 HT Control 再加 4。S 为仍保留在帧内的安全头长度。明文 0，WEP 4，TKIP/CCMP/GCMP 通常 8，WAPI 的 18 B 需确认。只接受已确认解密且头尾布局已知的配置。
- 去除配置指定的尾部 FCS/MIC 等得到有效长度 n′。先验 `n′ ≥ H+S+8`，从 `F+H+S` 核对 RFC1042 SNAP 前六字节 `AA AA 03 00 00 00`，再按 BE16 读 `F+H+S+6` 的 EtherType。EAPOL 0x888E 交控制面。普通 IPv4 取 0x0800。
- 保存 DA/SA 后，令 `E=F+H+S−6`。有独占写权限时在 `[E,E+12)` 写 DA/SA，保留原 EtherType。`IP=E+14=F+H+S+8`，`L=n′−H−S+6`。共享只读时用独立 L2 头和原 L3 切片。平台软件缓冲的 +108 / +124 属于另一层内存布局。

### 2.3 混合聚合黄金向量

模型约定无尾部 FCS/MIC，VIF=0，数据块 rx_flags=0x40。第一帧 FC 字节 `08 01`，第二帧 `88 41`，QoS Control=0，status=0x0C，对应已解密且仍有 8 B 安全头的样例。两帧 SNAP 后均接 IPv4。

| B | 内容 | n | 步进 | E | IP | L3 字节 |
|---:|---|---:|---:|---:|---:|---:|
| 0 | 三地址明文，H=24，S=0 | 329 | 392 | 78 | 92 | 297 |
| 392 | 0x12 消息，8 B 模拟完成体 | 8 | 12 | — | — | — |
| 404 | 三地址 QoS，H=26，S=8 | 106 | 168 | 492 | 506 | 64 |
| 572 | 零长度结束标记 | 0 | 停止 | — | — | — |

有效传输共 576 B，或在 512 B 块模式下补至 1024 B。预期两个帧视图、一次完成通知、合计 361 B L3。另测剩余 64 B 而数据 n=32，此时所需 92 B，应停止且无该块提交。

## 3. AIC SDIO TX 聚合（SDK v1.2.0 ADMA Scatter-Gather 修订）

对照恢复源码 (`aic_lib_reco_updt`) 与当前 SDK v1.2.0 驱动，平台已启用 **SDIO ADMA Scatter-Gather**，每帧线上封装在 4 B SDIO 信封与 28 B `hostdesc` 之间固定存在 **4 B 零字段**：

`SDIO 4 B (+0) | Zero 4 B (+4) | hostdesc 28 B (+8) | L3 Data (+36, L−14) | pad4`

- 单帧成员总长：`member_len = align4(36 + l3_len)`（不含 4 B 信封的信封内长度为 `env_len = member_len - 4 = align4(32 + l3_len)`）。
- `hostdesc` 28 B 布局（偏移相对 `+8`）：

| 距 hostdesc 首字节 | 字段 | 长度 B |
|---|---|---:|
| 0 / 2 / 4 | `packet_len = l3_len` / `flags_ext` / `hostid` | 2 / 2 / 4 |
| 8 / 14 / 20 | DA / SA / EtherType 原始两字节 | 6 / 6 / 2 |
| 22 / 23 / 24 / 25 | `ac` / `tid` / `vif_idx` / `staid` | 各 1 |
| 26 | `flags` | 2 |

- **两种芯片 Profile 与信封编码**：
  - **`aic_dw_adma`**（8800DW / 8800DC，50 MHz 4-bit = **25 MB/s** 理论线速）：`env[0..1] = LE16(env_len)`，`env[2] = 0x01`，`env[3] = 0x00`。
  - **`aic_d40l_adma`**（8800D40L / 8800D80，100 MHz 4-bit = **50 MB/s** 理论线速）：`env[0..1] = LE16(env_len)`，`env[2] = 0x01`，`env[3] = CRC-8(env[0..2], poly=0x07, init=0x00)`。
- **ADMA 黄金样例**：
  - `l3_len = 297 B`：`member_len = align4(36 + 297) = 336 B`，`env_len = 332 = 0x014C`；DW 信封为 `4C 01 01 00`，D40L 信封为 `4C 01 01 6E`。
  - `l3_len = 64 B`：`member_len = align4(36 + 64) = 100 B`，`env_len = 96 = 0x0060`。
  - 两帧拼接总有效字节 **`436 B`**，CMD53 按 512 B 块模式尾部补齐至 **`512 B`**。
- **ADMA 约束、信用预留与三阶段回收**：
  - 单次 CMD53 ADMA 链上限 **136 个描述符**（每帧按 header + payload + 可选 pad 拆段，达上限即自动切分下一批），与独立帧数上限并行生效。
  - 参考驱动强制**预留 2 个 TX credit**（固件按 `usable = init + returned - spent - reserved` 严格切分批次，超限前提前分批并等待 `0x12` 回收，绝不依赖宿主 clamp 掩盖超发）。
  - USB 与 SDIO 共享 TX HyperRAM 槽位池采用**独占所有权 + Host→FW 释放环**机制：总线线程读出完整线上字节流并完成传输后才将槽位号归还固件，杜绝环形覆写；任一阶段 DMA2 异常均立即中止本批并本地归还槽位。
  - `uni_netbuf` Type-B 显式跟踪三阶段完成：**Stage 1 DMA2 写毕** → **Stage 2 CMD53 总线发送完成** → **Stage 3 芯片 `0x12` TX confirm 回收**，并在两者之间统计在途帧数与零泄漏检查。

## 4. 黄金向量复现与 SHA-256

以下校验值针对 NAT 之前的合成传输。采用仓库 [tcp_packet 和 eth_frame](../scripts/bidi_replay.py#L31) 的默认字段。源 192.168.1.10 端口 50000，目的 198.51.100.10 端口 443，TCP ACK 载荷依次为 257 和 24 个零字节。ETH DA 为 `02:00:00:00:00:01`，SA 为 `02:00:00:00:00:10`。所有 pad 置零。

SDIO 按 §2.3 排列，A1 填零，A2 取 SA，A3 取 DA。安全头占位、模拟完成消息体和未列明字段全置零。校验范围从首字节到长度列指定的末尾，在任何原位转换之前计算。

| 传输 | 长度 B | SHA-256 / 关键校验特征 |
|---|---:|---|
| RNDIS RX | 478 | `11addd4680c236a2d6e38db8ee99c34fddf5d50969d1e53bdf3b4811605d64e3` |
| RNDIS TX SG 序列化 | 482 | `d84665f9df78e70d5fd3682132866ead0d336ea76d26e4f6005fe319c5e88839` |
| SDIO RX | 576 | `24e49778e2288308e58574812b196c910816452f5f5942f0bf4ec964479c2b50` |
| SDIO ADMA TX (`aic_dw_adma`) | 436 / 512 | 首帧信封 `4C 01 01 00`（`member=336 B`），次帧 `60 00 01 00`（`member=100 B`），CMD53 块对齐 512 B |
| SDIO ADMA TX (`aic_d40l_adma`) | 436 / 512 | 首帧信封 `4C 01 01 6E`（CRC-8 `0x07`），次帧 `60 00 01 <crc8>`，CMD53 块对齐 512 B |
