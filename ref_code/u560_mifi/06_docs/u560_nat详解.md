---
title: U560 NAT 详解
subtitle: 网络地址转换模块 — 架构、接口与场景分析
version: v1.0
date: 2026-05-10
author: BW SDK Team
---

# U560 NAT 详解

## 1 功能描述

### 1.1 概述

U560 的 NAT（Network Address Translation）模块运行在 FreeRTOS + lwIP 平台之上，为嵌入式 CPE 设备提供完整的局域网到广域网的地址转换能力。模块支持 IPv4 NAT44 与 IPv6 NAT66 双栈，采用预分配静态池 + 哈希表的高性能设计，在 2048 条并发 NAT 映射的规模下保持确定性延迟。

核心职责：

- **出站改写**：将 LAN 侧设备的私有 IP:port 替换为 WAN 侧公网 IP:port，使内网设备可访问 Internet
- **入站还原**：将 WAN 侧返回报文的目标 IP:port 还原为内网设备的原始 IP:port，完成双向通信
- **连接追踪**：通过五元组（protocol, local_ip, local_port, external_ip, external_port）维护 NAT 映射表，自动超时回收
- **协议覆盖**：支持 TCP、UDP、ICMP/ICMPv6 三种主要传输协议

### 1.2 设计原则

| 原则 | 实现方式 |
|------|----------|
| 无动态内存分配 | 2048 条 NAT entry 静态预分配，bitmap 管理 |
| 确定性延迟 | O(1) entry 分配（ARM rbit+clz），O(1) 哈希查找 |
| 与 lwIP 非侵入集成 | 通过 `ip4_forward()` / `ip4_input()` hook 点接入，不修改 lwIP 核心逻辑 |
| 双栈统一架构 | NAT44 与 NAT66 共享 bitmap 池、hash 框架、timer 机制 |

---

## 2 模块组件与接口

### 2.1 源码结构

```
Platform/Network/nat/
├── inc/
│   ├── nat.h              # 主头文件：entry 结构体、宏定义、API 声明
│   ├── nat_bitmap.h       # 位图分配器接口
│   ├── hashtable.h        # 通用哈希表（Linux 风格黄金比例哈希）
│   ├── utils.h            # 链表宏、校验和调整、端口轮转、定时器
│   └── atomic_util.h      # 锁原语
├── src/
│   ├── nat.c              # NAT 启停、端口选择、超时回收、64 位定时器
│   ├── nat_bitmap.c       # 位图池管理（ARM 汇编加速）
│   ├── ipv4_nat.c         # NAT44 报文翻译：inbound/outbound TCP/UDP/ICMP
│   ├── ipv4_nat_entry.c   # NAT44 表项生命周期：插入/删除/查找/淘汰/回收
│   ├── ipv6_nat.c         # NAT66 报文翻译：inbound/outbound TCP/UDP/ICMPv6
│   ├── ipv6_nat_entry.c   # NAT66 表项生命周期
│   └── net_chksum.c       # RFC 3022 增量校验和调整
│
Platform/Network/lwip/port/
├── include/
│   ├── lwip_nat.h         # lwIP NAT hook 声明
│   └── lwipopts.h         # CONFIG_NET_NAT 等编译选项
└── lwip_nat.c             # ip4_nat_forward() / ip4_nat_recv() 实现
```

### 2.2 核心数据结构

**NAT44 映射表项**（nat.h）：

```c
struct ipv4_nat_entry {
    hash_node_t hash_inbound;      // 入站哈希链
    hash_node_t hash_outbound;     // 出站哈希链
    uint8_t     protocol;          // L4 协议：IP_PROTO_TCP / UDP / ICMP
    in_addr_t   local_ip;          // LAN 侧 IP
    in_addr_t   external_ip;       // WAN 侧 IP
    uint16_t    local_port;        // LAN 侧端口
    uint16_t    external_port;     // WAN 侧端口
    uint32_t    expire_time;       // 超时时间戳（秒）
};
```

**NAT66 映射表项**（nat.h）：

```c
struct ipv6_nat_entry {
    hash_node_t    hash_inbound;
    hash_node_t    hash_outbound;
    uint8_t        protocol;
    net_ipv6addr_t local_ip;       // uint16_t[8]
    net_ipv6addr_t external_ip;
    uint16_t       local_port;
    uint16_t       external_port;
    uint32_t       expire_time;
};
```

**Entry 统一存储池**（nat_bitmap.c）：

```c
#define MAX_ENTRY_NUM  2048

typedef struct nat_entry_buf {
    union {
        ipv4_nat_entry_t ipv4;
        ipv6_nat_entry_t ipv6;
    } nat_entry;
    uint8_t type;                  // IPv4 / IPv6 标识
} nat_entry_buf_t;

static nat_entry_buf_t g_nat_entry_buf[MAX_ENTRY_NUM];
static Bitmap g_nat_bitmap;       // 位图追踪分配状态
```

### 2.3 哈希表

采用 Linux 内核风格的黄金比例哈希，双表（入站/出站）索引：

```c
#define GOLDEN_RATIO_32  0x61C88647
#define HASH(val, bits)  ((uint32_t)((val) * GOLDEN_RATIO_32) >> (32 - (bits)))

// NAT44: 1024 buckets × 2（入站 + 出站）
DECLARE_HASHTABLE(g_nat_inbound,  CONFIG_NET_NAT_HASH_BITS);  // 2^10 = 1024
DECLARE_HASHTABLE(g_nat_outbound, CONFIG_NET_NAT_HASH_BITS);

// NAT66: 同理
DECLARE_HASHTABLE(g_nat66_inbound,  CONFIG_NET_NAT_HASH_BITS);
DECLARE_HASHTABLE(g_nat66_outbound, CONFIG_NET_NAT_HASH_BITS);
```

- 出站查找键：`(protocol, local_ip, local_port)`
- 入站查找键：`(protocol, external_ip, external_port)`
- 哈希冲突通过链地址法解决（dq_queue_t 双向链表）

### 2.4 关键 API 一览

| API | 所在文件 | 功能说明 |
|-----|---------|---------|
| `nat_enable(netif)` | nat.c | 在指定 netif 上启用 NAT，初始化 bitmap 池 |
| `nat_disable(netif)` | nat.c | 清空所有 entry，清除 NETIF_FLAG_NAT 标志 |
| `nat_port_select(netif, domain, proto, ext_ip, local_port, ext_port)` | nat.c | 在 49152–65535 范围分配空闲外部端口 |
| `nat_idle_hook(arg)` | nat.c | 周期调用，回收超时 NAT entry |
| `nat_timer64_get()` | nat.c | 64 位 RTC 定时器（处理 32 位溢出） |
| `ipv4_nat_outbound(netif, ipv4, manip_type)` | ipv4_nat.c | 出站 NAT44 报文改写 |
| `ipv4_nat_inbound(netif, ipv4, manip_type)` | ipv4_nat.c | 入站 NAT44 报文改写 |
| `ipv4_nat_outbound_entry_find(...)` | ipv4_nat_entry.c | 出站查找 + 自动建表 + 淘汰 |
| `ipv4_nat_inbound_entry_find(...)` | ipv4_nat_entry.c | 入站查找 + 刷新超时 |
| `ipv6_nat_outbound(netif, ipv6, manip_type)` | ipv6_nat.c | 出站 NAT66 报文改写 |
| `ipv6_nat_inbound(netif, ipv6)` | ipv6_nat.c | 入站 NAT66 报文改写 |
| `ip4_nat_forward(p, iphdr, inp, outp)` | lwip_nat.c | lwIP ip4_forward() hook 入口 |
| `ip4_nat_recv(inp, p, iphdr)` | lwip_nat.c | lwIP ip4_input() hook 入口 |

### 2.5 编译配置

| 宏定义 | 默认值 | 说明 |
|--------|--------|------|
| `CONFIG_NET_NAT` | 1 | 启用 NAT 模块 |
| `CONFIG_NET_NAT_HASH` | 1 | 启用哈希表 NAT（必开） |
| `CONFIG_NET_NAT44_SYMMETRIC` | — | 对称 NAT44（存储对端 IP:port） |
| `CONFIG_NET_NAT66_SYMMETRIC` | — | 对称 NAT66 |
| `CONFIG_NET_NAT_HASH_BITS` | 10 | 哈希桶数量 = 2^10 = 1024 |
| `CONFIG_NET_NAT_TCP_EXPIRE_SEC` | 180 | TCP entry 超时（3 分钟） |
| `CONFIG_NET_NAT_UDP_EXPIRE_SEC` | 180 | UDP entry 超时（3 分钟） |
| `CONFIG_NET_NAT_ICMP_EXPIRE_SEC` | 180 | ICMP entry 超时（3 分钟） |
| `CONFIG_NET_DEFAULT_MIN_PORT` | 49152 | 临时端口起始 |
| `CONFIG_NET_DEFAULT_MAX_PORT` | 65535 | 临时端口结束 |
| `MAX_ENTRY_NUM` | 2048 | NAT entry 总池容量 |
| `NAT_ENTRY_RESERVE` | 32 | 关键流预留 entry 数 |
| `BW_NAT_DEBUG` | 0 | 调试打印开关 |

---

## 3 与 Bridge 的联动

### 3.1 双模式架构

U560 的 USB RNDIS 网口支持两种模式，由编译宏 `U560_USB_RNDIS_MODE` 决定：

```
┌─────────────────────────────────────────────────────────────────┐
│                        Bridge 模式（默认）                        │
│                                                                  │
│  USB RNDIS ──┐                                                   │
│              ├── br-lan (192.168.1.1/24, NAT enabled) ── 5G WAN │
│  Ethernet ───┘                                                   │
│                                                                  │
│  所有 LAN 侧接口桥接为一个二层域，NAT 作用在 bridge netif 上      │
├─────────────────────────────────────────────────────────────────┤
│                      Standalone 模式                             │
│                                                                  │
│  USB RNDIS (192.168.7.1/24, NAT enabled) ────── 5G WAN          │
│  Ethernet ─── 独立 netif                                        │
│                                                                  │
│  USB RNDIS 独立启 NAT，不经过 bridge                             │
└─────────────────────────────────────────────────────────────────┘
```

### 3.2 Bridge 模式下的数据流

**出站方向（LAN → WAN）**：

```
USB/ETH 设备发送报文
        │
        ▼
  bridgeif_input()         ← L2 桥接入口，学习源 MAC
        │
        ▼
  目标 MAC 不是本桥？→ FDB 转发到其他桥端口（L2 桥接，不经过 NAT）
        │
        │ 目标 MAC 是本桥（即需要路由到 WAN）
        ▼
  ip4_forward()            ← lwIP IP 转发
        │
        ▼
  ip4_nat_forward()        ← hook：检查 NETIF_FLAG_NAT
        │
        ▼
  ipv4_nat_outbound()      ← 查 NAT 表 → 改写 src IP:port → 调整 checksum
        │
        ▼
  WAN netif output         → 发往 5G 基站
```

**入站方向（WAN → LAN）**：

```
5G WAN 收到报文（目标 = 公网 IP:port）
        │
        ▼
  ip4_input()              ← lwIP IP 输入
        │
        ▼
  ip4_nat_recv()           ← hook：目标 IP 匹配 NAT netif → 入站翻译
        │
        ▼
  ipv4_nat_inbound()       ← 查 NAT 表 → 还原 dst IP:port → 调整 checksum
        │
        ▼
  ip4_forward() → bridge   → FDB 查找目标 MAC → 转发到正确的桥端口
        │
        ▼
  USB 或 ETH 端口输出      → 到达目标 LAN 设备
```

### 3.3 Bridge 配置参数

| 参数 | 值 | 说明 |
|------|-----|------|
| Bridge netif 名称 | `br-lan` | 全局实例 `g_br_lan_netif` |
| Bridge MAC | `02:00:BB:00:00:01` | 固定地址 |
| Bridge IP | `192.168.1.1/24` | LAN 侧网关地址 |
| 最大端口数 | 4 | ETH + USB + 预留 WiFi |
| 动态 FDB 表项 | 16 | MAC 自学习表容量 |
| 静态 FDB 表项 | 128 | 手动配置的转发规则 |
| NAT 标志 | `NETIF_FLAG_NAT (0x80)` | 设置在 bridge netif 上 |

### 3.4 桥端口注册流程

```c
// u560_netif.c — 启动时序
u560_netif_start()
  ├── netif_add(&g_br_lan_netif, ...)     // 创建 bridge netif
  ├── bridgeif_init(&g_br_lan_netif)       // 初始化 bridgeif
  ├── nat_enable(&g_br_lan_netif)          // 在 bridge 上启用 NAT
  └── bridgeif_add_port(bridge, &g_eth_netif)  // 添加 ETH 端口

// usb_rndis_netif.c — USB 连接时
usb_rndis_netif_init()
  └── bridgeif_add_port(bridge_netif, &g_usb_rndis_ctx.netif)  // 添加 USB 端口
```

### 3.5 L2 桥接 vs L3 NAT 转发的边界

| 流量类型 | 处理路径 | 是否经过 NAT |
|---------|---------|-------------|
| USB ↔ ETH（同桥域） | bridgeif L2 转发 | 否 |
| USB/ETH → 5G WAN | ip4_forward → NAT outbound | 是 |
| 5G WAN → USB/ETH | ip4_input → NAT inbound → bridge L2 | 是 |
| ARP/DHCP 广播 | bridgeif 洪泛 | 否 |

---

## 4 重要特征说明

### 4.1 静态预分配 Entry 池

所有 2048 条 NAT entry 在编译期静态分配，运行时通过 bitmap 管理空闲槽位：

```
g_nat_entry_buf[0]    ─── ipv4_nat_entry  ─── hash_inbound → bucket[x]
                                              hash_outbound → bucket[y]

g_nat_entry_buf[1]    ─── ipv6_nat_entry  ─── ...

...

g_nat_entry_buf[2047] ─── (空闲，bitmap 位 = 0)
```

**分配加速**：使用 ARM `rbit` + `clz` 指令在 O(1) 时间内找到 bitmap 中最低的空闲位：

```c
// nat_bitmap.c
asm volatile ("rbit %1,%1\t\n"    // 反转位序
              "clz %0,%1"          // 计算前导零个数 = 最低置位位的索引
              : "=r"(leading_zero_num) : "r"(data) :);
```

### 4.2 增量校验和调整（RFC 3022）

NAT 改写 IP 地址和端口后，不需要重算整包校验和，而是使用增量调整：

```
~old_sum + ~new_value + old_value = ~new_sum
```

修改链：
1. IP header checksum — IP 地址变化后增量修正
2. TCP/UDP checksum — 包含伪首部（src IP + dst IP + proto + length），地址和端口变化后增量修正
3. UDP checksum = 0 时跳过（IPv4 允许 UDP 不校验）

### 4.3 IP 分片快速路径

当检测到非首片分片时，跳过完整的哈希表查找，使用缓存的首片翻译结果：

```c
// ipv4_nat.c — 分片快速路径
if (IS_IPV4_FRAG(ipv4)) {
    // 仅改写 IP 地址，不改端口（端口只在首片中）
    ipv4_nat_ip_adjust(ipv4, NULL, external_ip, cached_local_ip, manip_type);
    return 1;
}
```

- IPv4：`ip_offset & 0x1FFF != 0` 或 MF flag 置位
- IPv6：非首片的扩展头片段

### 4.4 有界淘汰策略

当 entry 池接近满时（`used + 1 + reserve > max`），执行有界淘汰：

```
淘汰策略：
  1. 扫描最多 64 个 hash bucket（不是全表扫描）
  2. 优先淘汰 UDP entry（短生命周期，最适合牺牲）
  3. 跳过未过期的 TCP entry（保护活跃连接）
  4. 预留 32 条 entry 给关键流（NAT_ENTRY_RESERVE）
```

### 4.5 统计与可观测性

每个协议栈（NAT44/NAT66）维护独立的统计上下文：

```c
struct nat44_ctx_s {
    uint32_t used;            // 当前在用 entry 数
    uint32_t max;             // 历史峰值
    uint32_t reserve;         // 预留数
    uint32_t evicted;         // 被淘汰的 entry 总数
    uint32_t rejected;        // 因池满被拒绝的连接数
    uint32_t reclaim_runs;    // 回收定时器运行次数
    uint32_t alloc_attempts;  // 分配尝试次数
};
```

### 4.6 端口分配算法

外部端口从 49152–65535 的 IANA 临时端口范围分配：

- 首选用户指定的 `ext_port`
- 若冲突，在范围内线性探查
- 支持 round-robin 轮转，避免端口耗尽

### 4.7 64 位定时器

嵌入式平台的 `gettimeofday()` 返回 32 位秒数，约 68 天溢出。NAT 模块自行维护 64 位 RTC 定时器：

```c
// nat.c
static uint64_t nat_timer64_offset;
static uint32_t nat_timer32_last;

uint64_t nat_timer64_get(void) {
    uint32_t now = (uint32_t)time(NULL);
    if (now < nat_timer32_last) {
        nat_timer64_offset += (1ULL << 32);  // 处理 32 位溢出
    }
    nat_timer32_last = now;
    return nat_timer64_offset + now;
}
```

---

## 5 Fast NAT 设计（进行中）

### 5.1 动机

当前所有流量走 lwIP 全协议栈（Path C），转发型报文被 TCP 状态机、核心锁、pbuf 分配等拖慢。telemetry 显示 `fast_forward` 类使用量为 0，rx_posted 占用超限 2 倍。

### 5.2 Path B 架构

```
                    ┌──────────────────────────────────┐
                    │      Ingress Normalize/Classify  │
                    │  (netif_input task)               │
                    └──────┬────────────┬───────────────┘
                           │            │
               ┌───────────▼──┐    ┌────▼─────────────┐
               │  Path B      │    │  Path C           │
               │  fast_nat    │    │  lwIP normal path   │
               │              │    │                   │
               │ flow lookup  │    │ 首包建 NAT 表     │
               │ NAT rewrite  │    │ ARP/DHCP/ICMP     │
               │ egress xmit  │    │ 本地投递           │
               └──────┬───────┘    └──────┬────────────┘
                      │                   │
               ┌──────▼───────┐    ┌──────▼────────────┐
               │ USB TX       │    │ lwIP 决策          │
               │ virtio TX    │    │ 更新 NAT 表项      │
               │ (异步队列)   │    │ 供 fastpath 查询   │
               └──────────────┘    └───────────────────┘
```

### 5.3 核心机制

**首包走 lwIP，后续包走 fastpath**：

| 步骤 | Slow Path（首包） | Fast Path（后续包） |
|------|-------------------|---------------------|
| 1 | lwIP 接收 SYN | netif_input task 收到数据包 |
| 2 | TCP 连接建立 | `ipv4_nat_*_lookup_fast()` 查 NAT 表 |
| 3 | `ipv4_nat_outbound_entry_find()` 创建 NAT entry | 复制 entry 快照到栈上局部变量 |
| 4 | 报文改写 + 发送 | 增量修改 IP:port + checksum |
| 5 | — | 分配 `fast_forward` netbuf，memcpy + 投递异步 TX 队列 |

**不进入 fastpath 的条件**：非 IP 包、广播/组播、分片、ICMP、NAT miss（首包）、TCP SYN/FIN/RST、纯 ACK、本机投递。

### 5.4 并发安全

fastpath 使用 `ipv4_nat_*_lookup_fast()` 纯只读查找：

- 不删除过期 entry（跳过）
- 不刷新 expire_time
- `taskENTER_CRITICAL()` 保护遍历 + 快照复制（µs 级关中断窗口）
- 改包基于栈上快照，不持有 hash 表内部指针

### 5.5 预期收益

| 维度 | 当前（Path C） | Fast NAT 后（Path B） |
|------|---------------|----------------------|
| 转发包处理延迟 | ~100µs+ | ~5–10µs |
| rx_posted 占用 | ~480 | ~384 |
| lwIP 核心锁争用 | 每包持锁 | 仅首包 + 控制面 |
| 吞吐量上限 | 受 lwIP 单线程瓶颈 | 大幅提升 |

### 5.6 背压与退化

```
资源紧张时的退化路径：

TX 队列满 → 直接 fallback 到 lwIP，不阻塞 RX
fast_forward soft limit (320) → 日志告警，telemetry 可见
fast_forward hard limit (384) → 停止 fastpath，全部 fallback
lwIP TCP 拥塞控制 → 自然降速，buffer 逐步释放
资源恢复后 → fastpath 自动恢复
```

### 5.7 实施阶段

| 阶段 | 内容 | 验证方式 |
|------|------|---------|
| P0 | `lookup_fast()` + 分类 + 统计（不实际转发） | hit/miss 计数 |
| P1 | UDP fastpath（memcpy + 异步 TX task） | iperf UDP 对比 |
| P2 | TCP 数据包 fastpath | iperf TCP，验证 checksum |
| P3 | 背压 + fallback | 压力测试，观测退化恢复 |
| P4 | USB ↔ virtio 双向 | 端到端吞吐量测试 |

---

## 6 场景举例

### 场景一：USB 主机通过 5G 访问互联网

```
PC (USB RNDIS, IP=192.168.1.100)
    │
    │ 访问 www.example.com (93.184.216.34:80)
    │
    ▼
[USB RNDIS netif] → bridgeif_add_port → br-lan
    │
    ▼
[bridgeif] FDB 查找 → 目标 MAC 是 bridge → ip4_forward()
    │
    ▼
[ip4_nat_forward()] → ipv4_nat_outbound()
    │
    │ 查 NAT 出站表 miss → 创建 entry:
    │   protocol=TCP, local=192.168.1.100:54321, external=10.64.1.2:49152
    │   改写: src 192.168.1.100:54321 → 10.64.1.2:49152
    │   调整: IP checksum + TCP checksum（增量）
    │
    ▼
[5G WAN netif] → 发往基站

--- 返回报文 ---

[5G WAN] 收到 src=93.184.216.34:80, dst=10.64.1.2:49152
    │
    ▼
[ip4_input()] → ip4_nat_recv() → ipv4_nat_inbound()
    │
    │ 查 NAT 入站表 hit:
    │   protocol=TCP, external=10.64.1.2:49152 → local=192.168.1.100:54321
    │   改写: dst 10.64.1.2:49152 → 192.168.1.100:54321
    │
    ▼
[ip4_forward() → bridge] → FDB 查找 → 目标在 USB 端口
    │
    ▼
[USB RNDIS output] → PC 收到响应
```

### 场景二：USB 主机与 ETH 设备互访（同桥域）

```
PC (USB, IP=192.168.1.100)
    │
    │ 访问 192.168.1.200 (ETH 设备)
    │
    ▼
[bridgeif_input()] → FDB 查找目标 MAC
    │
    │ 目标 MAC 在 ETH 端口 → 直接 L2 转发
    │ ★ 不经过 NAT，纯二层桥接
    │
    ▼
[ETH output] → ETH 设备收到报文
```

### 场景三：Fast NAT 转发路径

```
--- 首包（TCP SYN）---
PC → USB → bridgeif → ip4_forward()
    → ip4_nat_forward() → NAT outbound entry find → 创建 entry
    → lwIP TCP 状态机处理 SYN → 建立连接
    → 改写发送

--- 后续数据包（Fast Path B）---
PC → USB → netif_input task
    → u560_fast_nat_classify_and_forward()
        1. classify: 是 IP 包？TCP 有数据？非 SYN/FIN/RST？ ✓
        2. lookup_fast: NAT 表命中，复制快照到栈上 ✓
        3. 分配 fast_forward netbuf, memcpy + NAT 改写
        4. 入异步 TX 队列
        5. release 原 RX netbuf（立即归还池子）
    → TX task 取出 → virtio_net_tx_owned() 发送

--- 速度对比 ---
Path C: ~100µs（lwIP 核心锁 + TCP 状态机 + pbuf 分配 + bridgeif）
Path B: ~5-10µs（hash 查询 + 地址改写 + 队列投递）
```

### 场景四：NAT Entry 超时回收

```
T0: UDP 流量建立 → 创建 entry, expire = T0 + 180s
T1~T5: 持续通信 → 每次命中刷新 expire_time
T6: 通信停止，无新报文
T7 (T6+180s): nat_idle_hook() 周期扫描
    → 发现 entry 过期 → 从 inbound/outbound hash 表删除
    → bitmap 释放槽位 → entry 归入空闲池
```

### 场景五：Entry 池满时的有界淘汰

```
状态：used=2016, reserve=32, max=2048
新 UDP 流到达 → outbound_entry_find()
    → used+1+reserve(32) = 2049 > max(2048)
    → ipv4_nat_try_bounded_evict():
        扫描 64 个 bucket，寻找：
        - 已过期的 entry（优先删除）
        - 即将过期的 UDP entry（次优先）
    → 找到 3 个过期 UDP entry，释放
    → used=2013，空间足够 → 分配成功
    → rejected 计数器不增加
```

---

## 7 附录

### 7.1 相关文档

| 文档 | 路径 | 说明 |
|------|------|------|
| Fast NAT 设计文档 | [u560_fast_nat_design.md](u560_fast_nat_design.md) | Path B 详细设计（draft v4） |
| Netbuf 资源规划 | [netbuf_resource_plan.md](netbuf_resource_plan.md) | fast_forward class 预算配额 |
| 架构图 | [rndis_bridge_web_nat.svg](rndis_bridge_web_nat.svg) | RNDIS + Bridge + NAT 整体架构图 |
| 转发路径图 | [u560_forward_paths.svg](u560_forward_paths.svg) | Path A/B/C 三条转发路径 |

### 7.2 NAT 哈希表与链地址法

NAT entry 采用**链地址法（Separate Chaining）**解决哈希冲突，实现 O(1) 平均查找复杂度。

#### 数据结构概览

![NAT Hash Table - 链地址法](hashtable_chaining.svg)

#### 核心设计要点

**1. 桶数组（Bucket Array）**

```c
#define DECLARE_HASHTABLE(table, bits) hash_head_t table[1 << (bits)]

DECLARE_HASHTABLE(g_nat_outbound, CONFIG_NET_NAT_HASH_BITS);
DECLARE_HASHTABLE(g_nat_inbound,  CONFIG_NET_NAT_HASH_BITS);
```

- 数组大小 `N = 2^bits`，如 `bits=8` 则 `N=256`
- 每个元素是 `dq_queue_t` 双向链表头

**2. 哈希函数 — Golden Ratio**

```c
#define GOLDEN_RATIO_32 0x61C88647
#define HASH(val, bits) ((uint32_t)((val) * GOLDEN_RATIO_32) >> (32 - (bits)))
```

- 采用**黄金比例乘法哈希**，将 32 位 key 均匀散列到桶索引
- 高 32-bits 乘法结果右移取高位，充分利用熵

**3. 链地址法处理冲突**

当两个不同 key 散列到同一桶索引时，它们在桶内形成**双向链表**：

```c
// 插入：头插法 O(1)
#define hashtable_add(table, item, key) \
    dq_addfirst(item, &table[HASH(key, hashtable_bits(table))])

// 删除：双向链表移除 O(1)
#define hashtable_delete(table, item, key) \
    dq_rem(item, &table[HASH(key, hashtable_bits(table))])

// 查找：遍历链表 O(1) avg, O(n) worst
#define hashtable_for_every_possible(table, item, key) \
    sq_for_every(&table[HASH(key, hashtable_bits(table))], item)
```

**4. 嵌入式链表节点 — 节省内存、提高局部性**

```c
struct ipv4_nat_entry {
    hash_node_t hash_inbound;   // dq_entry_t { prev*, next* }
    hash_node_t hash_outbound;  // 同一 entry 同时存在于两个哈希表
    uint8_t     protocol;
    in_addr_t   local_ip, external_ip;
    uint16_t    local_port, external_port;
    uint32_t    expire_time;
};
```

| 设计选择 | 优势 |
|----------|------|
| **节点嵌入结构体** | 无需额外指针指向 entry，节省 8 字节/节点 |
| **双向链表 (dq)** | 删除 O(1)，无需遍历找前驱（对比单向 sq）|
| **双哈希表** | outbound 表按 `(local_ip, local_port)` 索引，inbound 表按 `(external_ip, external_port)` 索引，实现双向快速查找 |

**5. 查找流程**

```
构造 key(protocol + ip + port)
    │
    ▼
HASH(key, bits) → bucket index
    │
    ▼
遍历 bucket 链表 (dq_for_every)
    │
    ├── key 匹配 → 返回 entry (HIT)
    │
    └── 遍历完无匹配 → miss → 创建新 entry
```

#### 性能特征

| 操作 | 平均复杂度 | 最坏复杂度 | 实际表现 |
|------|-----------|-----------|----------|
| 插入 | O(1) | O(1)（头插法） | 头插，无需遍历 |
| 删除 | O(1) | O(1) | 双向链表直接移除 |
| 查找 | O(1) | O(n)（n=链长度） | 负载因子低时接近 O(1) |
| 内存 | O(N+M) | — | N=桶数，M=entry 数 |

> **负载因子控制**：2048 entry / 256 bucket ≈ 8，链长较短，查找效率接近 O(1)。

### 7.3 术语表

| 术语 | 含义 |
|------|------|
| NAT44 | IPv4 到 IPv4 的网络地址转换 |
| NAT66 | IPv6 到 IPv6 的网络地址转换 |
| FDB | Forwarding Database，桥接 MAC 转发表 |
| bitmap | 位图，用于 O(1) 管理 NAT entry 池分配 |
| Path A | L2 桥接路径（bridgeif），同桥域内转发 |
| Path B | Fast NAT 快速转发路径（设计中） |
| Path C | lwIP 全协议栈路径（当前默认） |
| rbit/clz | ARM 指令：位反转 / 计算前导零个数 |
| entry pool | 预分配的 2048 条 NAT 映射表项静态池 |
| chksum_adjust | RFC 3022 增量校验和调整，避免重算整包 |
| 链地址法 | 哈希冲突通过链表存储，每个桶维护一个冲突链 |
| Golden Ratio | 0x61C88647，Linux 内核同款哈希乘数 |

### 7.4 版本历史

| 版本 | 日期 | 说明 |
|------|------|------|
| v1.0 | 2026-05-10 | 初始版本：NAT44/NAT66 架构、Bridge 联动、Fast NAT 设计 |

