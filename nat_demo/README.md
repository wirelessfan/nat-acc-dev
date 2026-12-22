# NAT 数据面数据结构与算法演示（最小 C 程序）

一个可在 Windows 本机 mingw-w64 gcc 编译、命令行运行的教学 demo。
**预先初始化好状态**（4 个客户端、12 条已建流，含 5 条同桶溢出链；4 组已预热进软件缓存），
敲一条包，程序逐步打印它走过的表、命中/未命中、字段改写和受影响的表。

## 数据结构口径

严格对齐仓库里最新的数据结构定义——经确认，`nat_hot_entry_t` /
`ul_hash_slot_t` / `nat_client_entry_t` 的最新版本仍是
`arch/nat_dataplane_spec_v06_3.h`（V0.9.8 的演进在固件/DMA/调度，未再改这些结构）：

| 结构 | 大小 | 关键字段/编码 |
|---|---|---|
| `nat_hot_entry_t` | 32 B | flags@0x00（bit0=Valid, bit1=Est, bit[3:2]=Proto: 1=TCP/2=UDP）；client_idx@0x01；client_gen@0x02；port_gen@0x03；lan_port@0x04；remote_port@0x06；remote_ip@0x08；rsvd0@0x0C（csum delta 已删除）；ul_hash_key@0x10；next_idx@0x14 |
| `ul_hash_slot_t` | 4 B | `[31:16] tag16 \| [15:3] entry_idx \| [2] rsvd \| [1] OVERFLOW \| [0] VALID` |
| `nat_client_entry_t` | 16 B | lan_ip@0x00；lan_mac@0x04；client_gen@0x0A；flags@0x0B；dst_port@0x0C |
| SoA 大象流缓存 | 演示 8×4 | tag / cached_gen / valid_mask / ref_mask，配合 `set_inv_gen[]` 无锁失效 |

算法同样照抄头文件：

- 15-bit 端口可逆置换：`perm13(idx) = ((idx*2653)&0x1FFF)^0x15A3`，逆元 6645（`(2653*6645) mod 8192 == 1`）
- 端口编码：`wan_port = 32768 + (perm13(idx)<<2 | port_gen)`
- 下行 O(1) 反解：`off = wan_port-32768` → `port_gen = off&3`，`idx = perm13_inv(off>>2)`，零哈希表
- UL 2-Choice 索引：4096 桶 × 2 槽，`tag16` 预过滤 + 完整五元组核验（`client_idx/lan_port/remote_ip/remote_port/proto`），溢出链挂 `h0.slot[0]`（对齐头文件 `b1.slot[0]`，`next_idx` ≤4 跳；demo 用 5 条同桶流实际走了 2 跳）
- Client 代际 + port_gen + set_inv_gen 联合校验（防端口复用串流）

## 编译

```bash
gcc -std=c11 -Wall -Wextra -O2 nat_demo.c -o nat_demo.exe
```

已在 Windows mingw-w64 GCC 与 Linux GCC (`-std=c11 -Wall -Wextra -Werror -O2`) 上验证：零警告、零错误。

## 运行

```bash
./nat_demo.exe
```

进入交互命令行：

```
nat> demo                                          # 自动跑 5 个包（含两个缓存未命中 DMA1 搬运）
nat> show flows | clients | cache                  # 查看各张表
nat> ul 192.168.100.10 49152 8.8.8.8 53 udp          # 上行包
nat> dl 43728 8.8.8.8 53 udp                       # 下行包（wan_port 见 show flows）
nat> help | quit
```

`demo` 演示五条路径：UL 命中、DL 命中（回包端口闭环）、UL 新流（Cache Miss + DMA1 回填 + Core0 建流），以及 UL / DL 两个独立的缓存未命中 DMA1 搬运场景。

## 输出示例（UL 命中）

```
===== PACKET #1  UL  192.168.100.10:49152 -> 8.8.8.8:53 UDP =====
  [1] 解析五元组 ... proto=UDP(flags编码=2)
  [2] Client 表 [SRAM 0xC000] idx=0 : LAN=192.168.100.10 gen=1 flags=Valid  HIT
  [3] UL 2-Choice 索引 [SRAM 0x4000] : bucket1628.way0 -> HIT (entry_idx=3)
  [4] SoA 软件缓存 [DLM 0x200] : set3 way0 tag=3 gen=7  HIT (1-cycle)
  [5] 热表读取 : 命中缓存，无需 DMA1 访问 HyperRAM
  [6] 校验 : flags=0x0B(Valid=1 Est=1 Proto=UDP) client_gen=1/1 port_gen=0 set_inv_gen[3]=7
  [7] 改写 : src_ip 192.168.100.10 -> 10.0.0.5 (WAN)
  [8] 改写 : src_port 49152 -> 43728 = 32768 + (perm13(3)=2740 <<2 | gen0)
  [9] 校验和 : IP.csum 0x1234 -> 0x1A41 (RFC1624 增量示意，TTL-1 折叠)
  [10] 影响的表 : hot[3].lan_port=49152 FLT[3]=1000 cache.ref_mask[3]=0x01
  --> 出口：蜂窝 DTD（纯 L3 载荷）
```

## 动画演示（HTML + SVG）

`viewer.html` 是一个**数据驱动**的可视化界面，把模拟过程的输入和计算结果读入后动画展示：

```bash
python export_trace.py      # 运行 nat_demo.exe 一组 case -> trace_data.js
# 双击 viewer.html 或用浏览器打开（无需服务器，file:// 直接可用）
```

`export_trace.py` 实跑 demo 并把文本输出解析成结构化 JSON（`trace_data.js`），
涵盖初始化状态（热表/Client 表/缓存预热）和 8 个包的完整步骤：

| Case | 覆盖路径 |
|---|---|
| P1 | UL 命中（Client→UL 索引→SoA 缓存 HIT） |
| P2 | DL 命中（perm13 零哈希反解→缓存 HIT→出口） |
| P3 | UL 新流（索引 MISS→PUNT Core0 建流→DMA1 回填） |
| P4 | DL 校验失败（remote_ip 不匹配→防端口复用串流丢弃） |
| P5 | **UL 溢出链命中**：4 槽全满→OVERFLOW 置位→沿 `next_idx` 追 2 跳到 entry_idx=204→缓存 MISS→DMA1 回填 |
| P6 | 另一个 Client（192.168.100.40）的 UL 新流，验证 Client 代际与端口分配 |
| P7 | **UL 缓存未命中**：idx=42 / set2 MISS → DMA1 CMD COPY → RSP 回填 → 校验/改写 |
| P8 | **DL 缓存未命中**：perm13 反解 idx=777 / set1 MISS → DMA1 COPY → 回填 → 下行改写 |

界面组成：

- **① SVG 拓扑**：按与 N22 的距离分层——teal 的 DLM/SoA 缓存（最近/最快/最小）、blue 的 Client 表与 UL 索引、purple 的 FLT、amber 的 HyperRAM 32B 热表（最远/最慢/最大，矩形也最大）；
  两个主力实体是 **Core2 N22**（内含 PARSE / CLIENT / UL-2C / CACHE / PERM13 / VERIFY / REWR / CSUM / FLT / DMA-CMD 小处理块）和 **DMA1**；
  访问表时用虚线从 N22 / DMA1 指向目标表，实线才是数据主路径（输入 → N22 → 出口 / DMA1 ⇄ HyperRAM）；播放时 N22 对应处理块与表同步点亮，绿=命中 / 黄=未命中 / 红=校验失败
- **② 初始化状态**：预置的 12 条流、4 个 Client、4 组缓存预热，直接表格呈现；P5 会在 `next` 列逐级点亮溢出链
- **③ 步骤时间轴**：当前 case 的每一步，可点任意步跳转；右侧显示该步的详细输入/计算结果
- **④ N22 / DMA1 甘特图**：按累计访存周期估算，把每个步骤落到 `N22·PARSE / CLIENT / UL-2C / CACHE / PERM13 / VERIFY / REWR / CSUM / FLT / DMA-CMD / EGRESS` 与 `DMA1·COPY / REFILL` 泳道；色块按 HIT/MISS/FAIL/REFILL 着色，播放头随当前步移动
- 控制：**播放 / 单步 / 重置 / 速度（0.5×~4×）**，下拉切换 case；右上角 **☀ 浅色 / 打印** 切换浅色主题，浏览器打印时自动转浅色并只保留拓扑图和甘特图（A4 横向）

换 case：编辑 `export_trace.py` 的 `DEFAULT_CASES`，重跑脚本，刷新页面即可。

## 边界说明

- 校验和是**增量示意**（演示「改字段后加 delta」的概念），不是完整 RFC 1624 折叠实现
- 软件缓存规模缩到 8×4（量产 64×4），淘汰策略简化为固定 way0 插入
- DMA2 搬运、RTC 调度不在此 demo 范围（见 5 篇技术指南）；溢出链已在 P5 覆盖
- 本程序不产生真实网卡报文，纯内存模型
