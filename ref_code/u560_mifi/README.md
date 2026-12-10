# ref_code / u560_mifi — NAT 参考代码

从 **U560 MiFi FreeRTOS 工程**抽取的 NAT 相关实现，供 NAT 硬件卸载与自定义 DataCache 设计（`arch/`）参考。

| 项 | 内容 |
| :--- | :--- |
| **来源仓库** | `D:\bw\freertos_bw` |
| **基线 commit** | `051fba8f`（2026-12-09，`Merge branch 'feat/power-key-double-click' into 'master'`） |
| **抽取日期** | 2026-12-10 |
| **抽取原则** | 只取与"表结构 / 查表 / 端口分配 / 包头改写 / 校验和 / 老化 / 快路径分类 / 校验方法"直接相关的文件；**源码字节未做任何修改**，便于与上游 `git diff` 对齐 |
| **编译期事实** | `LWIP_IPV6=1`、`CONFIG_NET_NAT_HASH=1`、`CONFIG_NAT_ENTRY_PEER_INFO` 已定义、**`CONFIG_NET_NAT44_SYMMETRIC` 未定义**（即现网是 Full-Cone 语义）、`U560_FAST_NAT_FORWARD_ENABLE=0`（快路径当前只做分类统计，不真转发） |

> 阅读指引见 **`代码解读.md`**。那份文档按"硬件设计者需要什么"组织，不是按源码目录组织。
>
> **代码血统**：`01_table/`、`02_rewrite/`、`04_ipv6/` 下的 6 个核心文件派生自 **Apache NuttX**（Apache-2.0），其余为自研。派生关系、许可归属、逐行差异与函数级增删见 **`NOTICE.md`**。

---

## 目录

### `01_table/` — 表结构与查表（硬件表项的软件原型）

| 文件 | 为什么需要 |
| :--- | :--- |
| `nat.h` | **最核心**。`ipv4_nat_entry` / `ipv6_nat_entry` / `ipv4_nat_fast_entry_t` 定义、超时常量、端口范围、`chksum_adjust` 宏、`MANIP_*` 宏。64B 表项的字段来源全在这里。 |
| `nat_bitmap.h` | `MAX_ENTRY_NUM=4096`、entry 池与容量换算表（含"4096 条 + 1024 桶 = 平均链长 4"的原始推导）。 |
| `hashtable.h` | `GOLDEN_RATIO_32` 乘法哈希 + `dq` 链式桶。硬件若改用 5 元组哈希，这里是软件侧的对照基准。 |
| `utils.h` | `NET_PORT_NEXT_NH` 端口步进宏、`dq`/`sq` 链表操作、`LOG2_FLOOR`。读上面几个文件的前置依赖。 |
| `ipv4_nat_entry.c` | 建表 / 查表 / 刷新 / 淘汰 / 回收 / **`*_lookup_fast()`（只读快照版）** 的完整实现。`ipv4_nat_try_bounded_evict()` 是"有界淘汰"的原始算法。 |
| `nat.c` | **端口分配器** `nat_port_select_without_stack()`（49152–65535，从 `local_port` 线性探测）+ `nat_port_inuse()` + `nat_timer64_get()` 64 位时基。硬件改用 O(1) 索引后必须替换这个分配器。 |

### `02_rewrite/` — 包头改写与校验和（硬件要逐拍复刻的逻辑）

| 文件 | 为什么需要 |
| :--- | :--- |
| `net_chksum.c` | `net_chksum_adjust()` = **RFC 3022 §4.2 增量校验和**的参考实现。硬件的"一次加法 + 进位折叠"就是它。 |
| `ipv4_nat.c` | inbound/outbound 的 TCP/UDP/ICMP 改写全流程；`ipv4_nat_ip_adjust()` / `ipv4_nat_port_adjust()` 是硬件改写单元的直接原型；**含 TTL 处理与分片分支**。 |
| `nat_firewall.h` / `.c` | 入向静态映射（端口转发 / DMZ）与过滤规则。决定"入向 miss 之后能不能建表"，即 punt 路径的边界。 |

### `03_fastpath/` — 现有软件快路径（Offload 的软件参照物）

| 文件 | 为什么需要 |
| :--- | :--- |
| `u560_fast_nat.c` | **分类器**：哪些包允许走快路径、哪些必须回落到协议栈。这份判断表就是硬件卸载的准入条件清单。 |
| `u560_fast_nat_tx.c` | **改写的第二种实现**（独立于 `ipv4_nat.c`），含 `u560_checksum_replace_word()`（RFC 1624）、TTL 递减、UDP 零校验和处理、MAC 改写。 |
| `u560_fast_nat.h` / `_priv.h` | 接口、tuple/route 结构、**27 项统计计数器**（可直接作为硬件性能计数器的需求清单）。 |
| `lwip_nat.c` / `lwip_nat.h` | 与 lwIP 的挂接点（`ip4_nat_forward` / `ip4_nat_recv`），说明软件侧 NAT 的调用时机。 |

### `04_ipv6/` — 双栈（`LWIP_IPV6=1`，是活代码）

| 文件 | 为什么需要 |
| :--- | :--- |
| `ipv6_nat_entry.c` | `ipv6_nat_entry` 的实际字段与宽度 → 用于核对"IPv6 表项能否塞进 64B"。 |
| `ipv6_nat.c` | IPv6 改写与扩展头/分片处理。 |

### `05_verify/` — 校验和差分测试（可直接复用于 RTL 验证）

| 文件 | 为什么需要 |
| :--- | :--- |
| `run_fast_nat_checksum_regressions.py` | ARM32 + Unicorn 差分测试框架。用**独立逐字节参考实现**重算校验和并比对整帧；并用内存 hook **证明改写过程从不读写 payload**——这正是"Payload Copy = 0"的机器可验证证据。 |
| `fast_nat_checksum_regressions.c` | 测试主体。覆盖 TCP/UDP、双向、IP/TCP 选项长度、零/奇数/偶数 payload、TTL 边界、UDP 关闭校验和、UDP 负零、TCP 零校验和、帧对齐。 |

### `06_docs/` — 上游原始设计文档

| 文件 | 说明 |
| :--- | :--- |
| `u560_nat详解.md` | 软件 NAT 全景：模块结构、哈希、Bridge 联动、分片、淘汰、端口分配、场景举例。**先读这份再读代码**。 |
| `u560_fast_nat_design.md` | Fast NAT（Path B）设计文档 v4，含 3 个 High 阻塞点的分析过程与 TX ownership 语义。 |
| `fast_nat_async_tx_ownership.md` | TX 所有权/回收语义专文。 |

---

## 没有抽的东西（以及原因）

| 未抽 | 原因 |
| :--- | :--- |
| `ipv6_nat_entry.c` 的哈希细节、`nat.c` 的 `nat_idle_hook` 调度 | 与硬件设计无关，属软件调度细节 |
| `nat_bitmap.c` | 纯 entry 池位图分配，硬件用固定索引替代 |
| `tb/verilator/nat_fwd_uc.c` | 由 `asm.py` 生成的 39 条微码二进制数组，无源码可读；若需要，应去 `nat_emu/src/plugins/nat_fwd.uc` 取源 |
| `uni_netbuf` / `virtio_netif` / `usb_rndis_netif` | 属 buffer 与驱动层，与 NAT 表/改写无关 |
