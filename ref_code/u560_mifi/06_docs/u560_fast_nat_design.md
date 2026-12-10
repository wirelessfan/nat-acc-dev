# U560 Path B: Fast NAT 设计文档

> 版本: draft v4 · 2026-05-10 · 吸收 Round 3 Review 意见后修订
>
> v3→v4 变更：统一 TX ownership 语义、移除 orig_netbuf 递延释放、删除误导性的 install 表述

## 1. 背景与动机

### 1.1 当前问题

所有数据流量都走 **Path C（lwIP normal path）**，即：

```
virtio RX → ISR → rx_sem → netif_input task (prio=5)
                              ↓ LOCK_TCPIP_CORE()
                         ethernet_input()
                         → bridgeif_input() / ip_input()
                         → NAT 改写（outbound/inbound）
                         → bridgeif -> linkoutput() → USB TX
                              ↓ 应用层读数据后
                         pbuf_free → uni_netbuf_release → 归还池子
```

telemetry 观测到的问题：

| 指标 | 观测值 | 含义 |
|------|--------|------|
| rx_posted | 480/935 (51%) | virtio 预投 384 + lwIP 在途 ~96 |
| lwIP 持有 | ~93 | TCP 接收缓冲区，等应用读取 |
| rx_posted main_hard | 224 | 实际占用 480，已超 hard limit 2x |
| fast_forward | 0/935 | 快速转发路径完全未使用 |

**核心矛盾**：转发型流量（USB ↔ 5G）不需要应用层消费，但被 lwIP 全协议栈处理后，buffer 释放依赖应用 task（优先级 2），而网络 task 优先级 5，形成 **生产快、消费慢** 的堆积。

### 1.2 设计目标

实现 **Path B: `u560_fast_nat`**：

- **首包**走 lwIP normal path，建立 NAT 表项（已完成）
- **后续包**在 netif_input task 内直接做 flow 查询 + 地址改写 + 出口投递，**不跑 TCP/IP 协议栈**
- 转发型 buffer 通过 fast_forward class 在快速路径内释放，降低整体占用

### 1.3 预期收益

| 维度 | 当前 | fastpath 后 |
|------|------|-------------|
| 转发包处理延迟 | ~100µs+（lwIP 核心锁 + TCP 状态机） | ~5-10µs（hash 查询 + 地址改写 + 出口投递） |
| rx_posted 占用 | ~480（预投 + lwIP 在途） | ~384（仅预投） |
| fast_forward 占用 | 0 | 动态（转发包暂存，出口释放后归还） |
| lwIP 核心锁争用 | 每包持锁 | 仅首包 + 控制面包 |
| 吞吐量上限 | 受 lwIP 单线程处理瓶颈 | 大幅提升（转发与协议栈解耦） |

## 2. 架构设计

### 2.1 总体数据流

```
                         ┌──────────────────────────────────┐
                         │      Ingress Normalize/Classify  │
                         │  (virtio_netif_input_task)        │
                         └──────┬────────────┬───────────────┘
                                │            │
                    ┌───────────▼──┐    ┌────▼─────────────┐
                    │  Path B      │    │  Path C           │
                    │  fast_nat    │    │  lwIP normal path   │
                    │              │    │                   │
                    │ flow lookup  │    │ 首包建 NAT 表     │
                    │ NAT rewrite  │    │ ARP/DHCP/ICMP     │
                    │ egress xmit  │    │ 本地投递           │
                    │              │    │ 分片/异常          │
                    └──────┬───────┘    └──────┬────────────┘
                           │                   │
                    ┌──────▼───────┐    ┌──────▼────────────┐
                    │ USB TX       │    │ lwIP 决策          │
                    │ virtio TX    │    │ 更新 NAT 表项       │
                    │ (异步队列)   │    │ 供 fastpath 查询    │
                    └──────────────┘    └───────────────────┘
```

### 2.2 模块边界

```
┌─────────────────────────────────────────────────────────────────┐
│ u560_fast_nat.h / u560_fast_nat.c                               │
│                                                                  │
│  u560_fast_nat_init()          — 初始化，创建 TX 队列            │
│  u560_fast_nat_classify(pkt)   — 分类：是否可走 fastpath         │
│  u560_fast_nat_forward(pkt)    — 执行 fastpath 转发              │
│  u560_fast_nat_stats()         — 统计信息（hit/miss/fallback）   │
│                                                                  │
│  依赖：nat.h（NAT 表快照查询）、uni_netbuf.h、TX 队列 + TX task │
│  不依赖：lwIP 核心锁、tcpip thread                               │
└─────────────────────────────────────────────────────────────────┘
```

### 2.3 分类决策流程

netif_input task 从 virtio RX 拿到一个 netbuf 后，**在调用 `ethernet_input()` 之前**插入分类：

```c
// virtio_netif.c 修改后的流程
ret = virtio_net_rx_take(ctx->virtio_dev, &netbuf, &rx_payload, &rx_len);
// ... 现有的统计代码 ...

// ★ 新增：fastpath 分类与转发
fast_nat_result = u560_fast_nat_classify_and_forward(
    netbuf, rx_payload, rx_len, ingress_netif);
if (fast_nat_result == FAST_NAT_HIT) {
    // 已被 fastpath 转发，netbuf 生命由 fastpath 管理
    continue;
}

// 未命中 fastpath，走原有 lwIP normal path
// ... 现有的 pbuf_custom + ethernet_input 代码 ...
```

### 2.4 分类规则

```c
typedef enum {
    FAST_NAT_MISS = 0,    // 不可转发，走 lwIP
    FAST_NAT_HIT,         // 已转发
    FAST_NAT_FALLBACK,    // 尝试转发但失败，fallback 到 lwIP
} fast_nat_result_t;
```

**不走 fastpath 的条件**（fallback 到 lwIP）：

- 非 IP 包（ARP、LLDP、802.1X 等）
- 广播/组播
- IP 分片（`ip_offset & 0x1FFF != 0`或 `MF flag`）
- ICMP（需要协议栈处理）
- NAT 表 miss（首包）
- TCP SYN/FIN/RST（连接管理交给 lwIP）
- 纯 ACK（window=0 或仅 ACK 标志且无数据，交给 lwIP 做 window update）
- 目的是本机（local delivery）

## 3. 代码改动要点

### 3.1 新增文件

| 文件 | 说明 |
|------|------|
| `Platform/Network/lwip/port/include/u560_fast_nat.h` | 接口定义 |
| `Platform/Network/lwip/port/u560_fast_nat.c` | 分类、查表、改写、投递 |

### 3.2 修改文件

#### virtio_netif.c — 插入 fastpath 拦截点

**位置**：`virtio_netif_input_task()` 内循环，约 line 345-412

```c
// 当前代码（简化）：
ret = virtio_net_rx_take(...);
// ... 统计 ...
cookie = ...;
p = pbuf_alloced_custom(...);
LOCK_TCPIP_CORE();
ret = ethernet_input(p, ctx->netif);
UNLOCK_TCPIP_CORE();

// 修改后：
ret = virtio_net_rx_take(...);
// ... 统计 ...

// ★ 新增 fastpath 拦截
fast_nat_result_t fn_result = u560_fast_nat_classify_and_forward(
    netbuf, rx_payload, rx_len, &ctx->netif);
if (fn_result == FAST_NAT_HIT) {
    continue;  // netbuf 已被 fastpath 消费
}
// fallback: 走原有 lwIP 路径（保持不变）
cookie = ...;
p = pbuf_alloced_custom(...);
LOCK_TCPIP_CORE();
...
```

**改动量**：~10 行插入，不修改原有逻辑。fastpath miss/fallback 时行为与当前完全一致。

#### usb_rndis_netif.c — 提供 RX 侧 fastpath 入口

USB RNDIS RX 路径（`usb_rndis_deliver_payload()`）也需要类似的 fastpath 拦截点，使得 `USB → virtio TX` 方向也能快速转发。

**改动**：在 `usb_rndis_deliver_payload()` 的 netif input 调用前插入分类，逻辑与 virtio 侧对称。

### 3.3 新增：NAT 只读查询函数（High 阻塞点 #1）

**问题**：现有 `ipv4_nat_inbound_entry_find()` 和 `ipv4_nat_outbound_entry_find()` **不是纯只读**：
- 两者都会在遍历时**删除过期 entry**（ipv4_nat_entry.c:486, :572）
- outbound 命中时会**刷新 expire_time**（ipv4_nat_entry.c:589）
- fastpath 无锁调用会导致并发删除、链表/hash 遍历破坏、读到已释放 entry

**方案**：新增 `ipv4_nat_*_lookup_fast()` 函数，只查找、不创建、不删除、不 refresh：

```c
// Platform/Network/nat/inc/nat.h 新增声明
// Platform/Network/nat/src/ipv4_nat_entry.c 新增实现

typedef struct {
    in_addr_t  local_ip;
    in_addr_t  external_ip;
    uint16_t   local_port;
    uint16_t   external_port;
    uint8_t    protocol;
    uint32_t   expire_time;  /* 用于 fastpath 判断是否即将过期 */
} ipv4_nat_fast_entry_t;

/*
 * 纯只读查找，不创建、不删除、不 refresh。
 * 找到后复制关键字段到 fast_entry 局部快照，fastpath 基于快照改包。
 * 返回 0 表示命中，-1 表示未命中。
 */
int ipv4_nat_outbound_lookup_fast(
    struct netif *netif,
    uint8_t protocol,
    in_addr_t local_ip, uint16_t local_port,
    in_addr_t peer_ip, uint16_t peer_port,
    ipv4_nat_fast_entry_t *fast_entry);

int ipv4_nat_inbound_lookup_fast(
    uint8_t protocol,
    in_addr_t external_ip, uint16_t external_port,
    in_addr_t peer_ip, uint16_t peer_port,
    ipv4_nat_fast_entry_t *fast_entry);
```

**关键设计**：

1. 遍历 hash bucket 时**不删除过期 entry**，遇到过期直接跳过
2. 命中后**复制字段到调用者提供的局部结构体**，不返回 hash 链表内部指针
3. **不刷新 expire_time**：fastpath 不负责续命，由 lwIP normal path 的正常流量或定时器处理

**并发保护（首版方案）**：

fastpath 在 `lookup_fast()` 内使用 `taskENTER_CRITICAL()` / `taskEXIT_CRITICAL()` 保护整个 hash bucket 遍历 + snapshot 复制。这确保：

- 遍历期间 lwIP 的 tcpip thread 不会被调度（关中断 → 无任务切换）
- 不会读到被半删除的 hash node
- netif_input task 是高优先级任务，关中断窗口极短（一次 hash bucket 遍历 ~µs 级），对系统实时性影响可忽略

fastpath 改包时使用的是**局部快照**（`ipv4_nat_fast_entry_t`），在 `taskEXIT_CRITICAL()` 之后基于快照改包。此时即使原 entry 随后被 lwIP 删除，改包操作仍然安全（因为不引用原 entry 指针）。

**后续优化方向**：用专用 NAT read-write lock 替代关中断，fastpath 读锁、lwIP 写锁，减少中断屏蔽时间。

### 3.4 新增：uni_netbuf reclass 支持（High 阻塞点 #2）

**问题**：当前 uni_netbuf 没有 `set_class()` API，owner enum 中也没有 `FAST_NAT`。

**方案**：fastpath 不原地 reclass，改为分配新的 `fast_forward` netbuf：

```c
// 首版 buffer 策略：
//
// 1. 不复用原始 RX netbuf，不做原地 reclass
// 2. 分配新 netbuf(class=FAST_FORWARD)
// 3. copy Ethernet frame，执行 NAT 改写
// 4. 新 netbuf 入 TX 队列
// 5. 入队成功后 release 原 RX netbuf
//
// 这样不需要 set_class API，也避免原 RX netbuf 与 TX driver
// 之间出现双重 ownership。
```

这样做的优势：
- **不需要新增 API**，uni_netbuf 代码零改动
- `fast_forward` 统计准确反映 memcpy 路径的临时占用
- 原始 RX netbuf 在入队成功后立即释放，`rx_posted` 不被 TX 队列拖长生命周期

**后续零拷贝优化**：只有在确认出口驱动会接管 netbuf ownership 后才能启用。
以 `virtio_net_tx_owned()` 为例：成功返回表示 driver 已接管 netbuf，调用者不得再 release；失败时调用者仍持有 netbuf，必须自行 release 或 fallback。

**owner 扩展**：

如果需要在 telemetry 中区分 fastpath 转发，新增 owner：

```c
// uni_netbuf.h owner enum 新增
UNI_NETBUF_OWNER_FAST_NAT = 7,
UNI_NETBUF_OWNER_COUNT    // 8
```

同时在以下位置同步更新：
- `uni_netbuf.c` 的 `g_uni_netbuf_owner_names[]` 添加 `"fast_nat"`
- `app.py`（bwDiag）的 `NETBUF_OWNER_NAMES` 添加 `"fast_nat"`
- diag binary schema 文档版本递增

如果首版不想改 owner enum，fastpath 阶段将 netbuf owner 设为 `UNI_NETBUF_OWNER_VIRTIO`（virtio→USB 方向）或 `UNI_NETBUF_OWNER_USB`（USB→virtio 方向），与现有 owner 语义兼容。

### 3.5 TX 投递语义（High 阻塞点 #3）

**问题**：现有 TX 路径不能直接用于 fastpath：

- `usb_rndis_linkoutput()` 会分配新 netbuf + memcpy（usb_rndis_netif.c:660-673），零拷贝收益被抵消
- 旧版 USB benchmark/test TX 路径曾同步等待 `tx_done_sem`，会阻塞调用上下文，不适合作为正式 fastpath 发送模型
- `virtio_netif_linkoutput()` 有 reuse 尝试但 fallback 仍分配/copy

**方案：fastpath 使用异步 TX 队列**

```c
// u560_fast_nat.c 内部

static QueueHandle_t g_fast_nat_tx_queue;  // fast_nat_tx_item_t 队列
static TaskHandle_t  g_fast_nat_tx_task;

typedef struct {
    uni_netbuf *netbuf;         // fastpath 分配的新 netbuf（已含改写后的数据）
    struct netif *egress_netif; // 出口 netif，决定 TX 路径
    uint8_t egress_type;        // EGRESS_USB / EGRESS_VIRTIO
} fast_nat_tx_item_t;

// ★ 核心原则：所有可能失败的检查都在不可逆操作之前完成
//
// fastpath 转发决策顺序：
//   1. 分类（只读，不改变任何状态）       → MISS 直接返回，原 netbuf 不动
//   2. lookup_fast（只读，关中断 snapshot） → MISS 直接返回，原 netbuf 不动
//   3. 背压检查（只读）                   → FALLBACK 返回，原 netbuf 不动
//   4. 分配新 netbuf（可能失败）           → 失败则 FALLBACK，原 netbuf 不动
//   5. memcpy + NAT 改写（在新 netbuf 上操作）→ 此时原 netbuf 仍未释放
//   6. xQueueSend（可能失败）             → 失败则释放新 netbuf，FALLBACK，原 netbuf 不动
//   7. 入队成功后立即释放原 netbuf        → 这是第一个不可逆操作
//
// 任何步骤失败，原 netbuf 完好无损，调用者可安全 fallback 到 lwIP 路径。

fast_nat_result_t u560_fast_nat_classify_and_forward(
    uni_netbuf *orig_netbuf,
    const uint8_t *eth_frame, uint16_t frame_len,
    struct netif *ingress_netif)
{
    ipv4_nat_fast_entry_t entry;
    struct netif *egress;
    uni_netbuf *fwd_netbuf;
    fast_nat_tx_item_t item;

    // Step 1-3: 只读检查，不改变任何状态
    if (!fast_nat_classify(eth_frame, frame_len, ingress_netif))
        return FAST_NAT_MISS;

    if (ipv4_nat_outbound_lookup_fast(...) != 0)
        return FAST_NAT_MISS;

    egress = fast_nat_determine_egress(ingress_netif, &entry);
    if (egress == NULL)
        return FAST_NAT_MISS;

    if (fast_nat_check_backpressure())
        return FAST_NAT_FALLBACK;  // 原包不动，调用者 fallback 到 lwIP

    // Step 4: 分配转发用 netbuf
    fwd_netbuf = uni_netbuf_alloc(FORWARD_SIZE, FAST_FORWARD);
    if (fwd_netbuf == NULL)
        return FAST_NAT_FALLBACK;  // 原包不动

    // Step 5: 在新 netbuf 上执行 memcpy + NAT 改写
    fast_nat_prepare_forward(fwd_netbuf, eth_frame, frame_len, &entry);

    // Step 6: 尝试入队（最后一步可能失败的操作）
    item.netbuf = fwd_netbuf;
    item.egress_netif = egress;
    item.egress_type = fast_nat_egress_type(egress);

    if (xQueueSend(g_fast_nat_tx_queue, &item, 0U) != pdPASS) {
        uni_netbuf_release(fwd_netbuf);  // 释放刚分配的 netbuf
        return FAST_NAT_FALLBACK;        // 原包不动，调用者 fallback 到 lwIP
    }

    // Step 7: 入队成功后，原始 RX netbuf 立即归还
    // ★ 调用者收到 FAST_NAT_HIT 后不得再操作 orig_netbuf
    uni_netbuf_release(orig_netbuf);
    return FAST_NAT_HIT;
}

// TX task：根据 egress_type 选择正确的 TX + 回收路径
static void fast_nat_tx_task(void *arg)
{
    fast_nat_tx_item_t item;
    while (1) {
        if (xQueueReceive(g_fast_nat_tx_queue, &item, portMAX_DELAY) != pdPASS)
            continue;

        int tx_ok = fast_nat_do_tx(&item);
        // TX 失败只计统计，不重试

        // ★ 回收语义按出口类型区分：
        // - virtio TX: virtio_net_tx_owned() 成功后接管 item.netbuf，
        //             TX task 不再释放
        // - USB TX:    TX task 完成发送后释放 item.netbuf
        //
        // fastpath 原始 RX netbuf 已在入队成功时立即 release，
        // 不再由 TX task 持有。
        if (item.egress_type == EGRESS_USB) {
            uni_netbuf_release(item.netbuf);
        } else if (tx_ok != 0) {
            uni_netbuf_release(item.netbuf);
        }
    }
}

// ★ fast_nat_do_tx: 根据出口类型提交
static int fast_nat_do_tx(fast_nat_tx_item_t *item)
{
    switch (item->egress_type) {
    case EGRESS_VIRTIO:
        // virtio_net_tx_owned() 成功后接管 netbuf 所有权，并挂入 virtqueue。
        // TX reclaim ISR 完成后 release。调用者成功后不得再 release。
        return virtio_net_tx_owned(
            get_virtio_dev_from_netif(item->egress_netif),
            item->netbuf,
            uni_netbuf_data_len(item->netbuf));

    case EGRESS_USB:
        // USB 路径：构建 RNDIS header + memcpy 到 USB DMA buffer。
        // usb_rndis_direct_send 只负责提交，不接管 fastpath 的
        // 转发 netbuf 所有权；调用者在发送完成后释放 item.netbuf。
        {
            uint8_t *data = uni_netbuf_data(item->netbuf);
            uint16_t len = uni_netbuf_data_len(item->netbuf);
            return usb_rndis_direct_send(data, len);
        }

    default:
        return -1;
    }
}
```

**各出口的处理方式**：

| 出口 | 首版策略 | 阻塞点 | ownership 规则 |
|------|----------|--------|----------------|
| virtio TX | 使用 `fast_forward` netbuf 提交 | 无 | `virtio_net_tx_owned()` 成功后接管 netbuf；失败时 TX task 释放 |
| USB TX | memcpy 到 USB DMA buffer | `tx_done_sem` | USB 不接管 `fast_forward` netbuf；TX task 发送完成后释放 |
| WiFi TX | 待定 | 待定 | WiFi 接入后再评估 |

**USB TX 的 memcpy 不可避免**：
- USB RNDIS 需要 44B header，virtio RX netbuf 的 headroom 可能不够
- fastpath TX task 优先级可低于 netif_input task，等待 `tx_done_sem` 不影响 RX 处理
- 即使有 memcpy，仍比走 lwIP 全协议栈快一个数量级（省去核心锁、TCP 状态机、pbuf 分配）

**TX 队列深度**：
- 建议初始值 64，与 `fast_forward` soft limit (320) 配合
- 队列满时直接 fallback 到 lwIP，不阻塞 RX 路径

### 3.6 不需要改动的部分

| 模块 | 原因 |
|------|------|
| lwIP 核心代码 | fastpath 完全在 lwIP 外部，不侵入协议栈 |
| NAT 表管理 | 首包仍由 lwIP normal path 建表，fastpath 只通过 lookup_fast 读取 |
| bridgeif | L2 桥接仍由 lwIP bridgeif 处理，fastpath 只管 L3 路由转发 |
| telemetry | 框架不变，fast_forward class 的统计自然反映 fastpath 占用 |
| diag binary schema | 如果不改 owner enum，schema 不变 |

## 4. uni_netbuf 生命周期

### 4.1 当前路径（无 fastpath）

```
virtio RX        → rx_posted, owner=VIRTIO
netif_input      → owner=LWIP, 包装为 pbuf_custom
lwIP TCP 处理    → 核心锁内完成
bridgeif/路由    → 确定出口
linkoutput       → 分配新 netbuf(fast_forward), memcpy, 提交 TX
应用层读取       → pbuf_free → uni_netbuf_release → 归还 main pool

总占用: rx_posted(~480) + fast_forward(~0) = ~480
```

### 4.2 fastpath 路径

**virtio RX → USB TX（memcpy 路径）**：

```
virtio RX        → rx_posted, owner=VIRTIO
netif_input      → fastpath 拦截
                 → lookup_fast: 命中 NAT 表，复制快照到栈上
                 → 分配新 netbuf(class=FAST_FORWARD)
                 → memcpy Ethernet frame + NAT 改写
                 → 新 netbuf 入 TX 队列
                 → release 原 netbuf（立即归还 rx_posted）
TX task          → 构建 RNDIS header, EpBufferSend
                 → wait tx_done_sem
                 → release 新 netbuf → 归还 main pool

总占用: rx_posted(~384) + fast_forward(动态, 队列深度) = ~384+队列深度
```

**virtio RX → virtio TX（零拷贝路径，后续优化）**：

```
virtio RX        → rx_posted, owner=VIRTIO
netif_input      → fastpath 拦截
                 → lookup_fast: 命中
                 → NAT 改写（原地修改 IP/port + checksum）
                 → virtio_net_tx_owned() 提交
                 → 成功后不再 release 原 netbuf
TX reclaim ISR   → release 原 netbuf → 归还 main pool
```

关键差异（与 v1 的变更）：

- **不原地 reclass**：原 netbuf 保持 rx_posted，fastpath 通过 allocate + memcpy 使用 fast_forward
- **异步 TX**：netif_input task 不直接调用阻塞的 USB TX，通过队列交给独立 task
- **NAT 快照**：改包基于栈上复制的 entry，不持有 hash 表内部指针

### 4.3 headroom 分析

virtio RX netbuf 布局：

```
[shared headroom budget 128B][virtio hdr 12B][Ethernet frame]
^                             ^               ^
storage                       phys_data       data_ptr
```

USB RNDIS TX 需要：`[RNDIS header 44B][Ethernet frame]`

- virtio hdr 可覆盖区域：12B
- 需要额外 headroom：44B - 12B = 32B
- 剩余 shared headroom：128B（理论上足够）

但实际 USB DMA buffer 由 USB 驱动管理，不一定能直接复用 netbuf 的内存区域。因此 **首版统一使用 memcpy 路径**，后续实测确认 USB 驱动是否能接受外部 buffer 后再优化为零拷贝。

## 5. TCP/NAT 生命周期（Medium 阻塞点 #4）

### 5.1 TCP 包分类

| TCP flags | 数据 | fastpath? | 原因 |
|-----------|------|-----------|------|
| SYN | 无 | 否 | lwIP 建连接 + 建 NAT 表 |
| SYN+ACK | 无 | 否 | 同上 |
| ACK only (window>0) | 无 | **可选** | 纯确认包，可走 fastpath 也可不走；首版走 lwIP |
| ACK+PSH | 有 | **是** | 数据包，fastpath 改地址转发 |
| FIN | 有/无 | 否 | lwIP 需要关闭连接 + 清理 NAT |
| RST | 无 | 否 | lwIP 需要终止连接 |
| 任意+URG | 有 | 否 | 紧急指针需要协议栈处理 |

首版简化：**只有带数据（payload_len > 0）的非 SYN/FIN/RST TCP 包才走 fastpath**。纯 ACK 走 lwIP。

### 5.2 NAT entry 生命周期与 fastpath

```
时间线：
  T0: SYN 到达 → lwIP normal path → 创建 NAT entry → response 走 lwIP
  T1: 数据包到达 → lookup_fast 命中 → fastpath 转发
  T2: 更多数据包 → lookup_fast 命中 → fastpath 转发
  T3: FIN 到达 → lwIP normal path → 连接关闭，但 NAT entry 仍存在（等待超时）
  T4: NAT entry 超时 → lwIP 定时器删除

问题窗口：
  T3→T4 之间，如果对端重传数据包（FIN 丢失场景），lookup_fast 仍会命中已 FIN 的 entry。
  这不是安全问题（fastpath 只做地址改写，不维护 TCP 状态），且对端重传最终会触发 RST。
```

### 5.3 NAT expire_time 续命

- **fastpath 不刷新 expire_time**：lookup_fast 是纯只读
- **续命由 lwIP 负责**：即使数据包被 fastpath 截走，lwIP 仍会收到反向流量（TCP ACK 等），这些反向包经过 lwIP normal path 时会刷新 entry
- **极端场景**：双向所有包都被 fastpath 截走，NAT entry 可能提前过期。此时下一个包 lookup_fast miss，自然 fallback 到 lwIP 重建 entry
- **缓解**：fastpath 可以在每 N 次命中后（如每 100 次），故意放一个包走 lwIP normal path 来刷新 entry。这是一个优化项，首版不做

### 5.4 Checksum 覆盖范围

fastpath 改写 IP 地址和端口后，必须修正：

1. **IPv4 header checksum**：`ipchksum` — IP 地址变化后增量修正
2. **TCP checksum**：`tcpchksum` — 包含 pseudo-header（src IP + dst IP + protocol + TCP length），地址和端口变化后增量修正
3. **UDP checksum**：`udpchksum` — 同 TCP，pseudo-header 包含地址和端口
4. **UDP checksum = 0** 的处理：IPv4 允许 UDP checksum 为 0（表示不校验），此时不需要修正

使用现有 `chksum_adjust` 宏做增量修正，不需要重算整包 checksum。如果硬件支持 TX checksum offload，可以跳过 L4 checksum 修正，在 TX 描述符中标记需要 offload。但当前平台不支持，软件修正即可。

## 6. 背压与资源保护

### 6.1 fast_forward budget 作为背压

```c
// fastpath 投递前检查 egress 能力
if (uni_netbuf_class_used(UNI_NETBUF_CLASS_FAST_FORWARD)
    >= fast_forward_main_hard_limit) {
    // 背压：不再走 fastpath，fallback 到 lwIP
    // lwIP 自身的 TCP 流控会自然限速
    return FAST_NAT_FALLBACK;
}
```

### 6.2 TX 队列满作为背压

```c
if (xQueueSend(g_fast_nat_tx_queue, &item, 0U) != pdPASS) {
    uni_netbuf_release(fwd_netbuf);  // 只释放新分配的转发 netbuf
    stats.backpressure++;
    return FAST_NAT_FALLBACK;        // 原 RX netbuf 不动，可交给 lwIP
}
```

### 6.3 退化策略

当 fastpath 资源紧张时：

1. **TX 队列满**：直接 fallback 到 lwIP，不阻塞 RX
2. **fast_forward soft limit**（320）：开始日志告警，telemetry 可见
3. **fast_forward hard limit**（384）：停止 fastpath 接收新包，全部 fallback 到 lwIP
4. **lwIP 拥塞控制**：TCP 流量自然降速，buffer 逐步释放
5. 恢复后 fastpath 自动恢复

这与 [netbuf_resource_plan.md](netbuf_resource_plan.md) 中提到的 `fast_forward -> normal copy path` 退化策略一致。

## 7. 调试建议

### 7.1 阶段化实现

| 阶段 | 目标 | 验证方式 |
|------|------|---------|
| P0 | 实现 `ipv4_nat_*_lookup_fast()` + fastpath 分类 + 统计（不实际转发） | 计数 hit/miss 比率，确认分类逻辑正确 |
| P1 | UDP fastpath 转发（memcpy + 异步 TX task） | iperf UDP 测试对比 fastpath on/off |
| P2 | TCP 数据包 fastpath | iperf TCP 测试，验证 checksum 和 seq 完整性 |
| P3 | 背压 + fallback | 注入压力，观测退化恢复 |
| P4 | USB ↔ virtio 双向 | 端到端吞吐量测试 |

### 7.2 统计计数器

```c
typedef struct {
    uint32_t classify_calls;      // 总分类调用
    uint32_t classify_not_ip;     // 非 IP 包
    uint32_t classify_broadcast;  // 广播/组播
    uint32_t classify_fragment;   // 分片
    uint32_t classify_icmp;       // ICMP
    uint32_t classify_tcp_ctrl;   // TCP SYN/FIN/RST
    uint32_t classify_tcp_ack;    // 纯 ACK（无数据）
    uint32_t classify_local;      // 本地投递
    uint32_t nat_miss;            // NAT 表未命中（首包）
    uint32_t nat_hit;             // NAT 命中 → 尝试转发
    uint32_t nat_stale;           // NAT 命中但快照已过期
    uint32_t forward_ok;          // 转发成功（入队）
    uint32_t forward_fail_alloc;  // 分配 fast_forward netbuf 失败
    uint32_t forward_fail_queue;  // TX 队列满
    uint32_t fallback_lwip;       // fallback 到 lwIP
    uint32_t backpressure;        // 背压触发
    uint32_t tx_complete;         // TX task 完成数
    uint32_t tx_fail;             // TX task 提交失败数
} u560_fast_nat_stats_t;
```

建议通过 diag binary 新增一个 `OBJECT_FAST_NAT`，在 telemetry 中周期输出。

### 7.3 使用 netbuf_replay 工具验证

启用 fastpath 后，用 bwDiag 导出 netbuf JSONL，用 `tools/netbuf_replay/` 对比：

- `rx_posted` 占用是否从 ~480 下降
- `fast_forward` 占用是否合理波动
- `owner` 维度中 LWIP 占用是否显著降低
- timeline 中 main pool used 的峰值和水位是否改善

### 7.4 功能开关

编译期和运行时双重开关：

```c
// 编译期
#ifndef U560_FAST_NAT_ENABLE
#define U560_FAST_NAT_ENABLE 0
#endif

// 运行期（AT 命令或 IPC 控制）
void u560_fast_nat_set_enabled(bool enabled);
bool u560_fast_nat_is_enabled(void);
```

### 7.5 正确性验证清单

| 测试项 | 方法 |
|--------|------|
| NAT 表 lookup_fast 不影响 lwIP 正常建表 | 抓包确认首包仍走 lwIP |
| checksum 正确 | Wireshark 抓包验证 IP/TCP/UDP checksum |
| TCP 流量不丢包 | iperf TCP 对比 with/without fastpath |
| UDP 吞吐提升 | iperf UDP 对比 |
| NAT entry 过期后 fallback | 长时间 idle 后发包，确认 fallback 正常 |
| FIN 后不误转 | 关闭连接后发包，确认走 lwIP |
| 背压触发后恢复 | 压力测试确认 fallback 和恢复 |
| 双向同时转发 | USB ↔ 5G 双向 iperf |

## 8. 风险与注意事项

### 8.1 NAT 表并发访问

- **风险**：lwIP normal path（tcpip thread, prio=5）和 fastpath（netif_input task, prio=5）并发访问 NAT hash 表
- **缓解**：fastpath 使用 `lookup_fast()`（纯只读、不删除、不 refresh）+ `taskENTER_CRITICAL()` 短暂关中断保护遍历
- **极限场景**：lwIP 核心锁持有期间删除 entry，fastpath 正好在遍历同一 bucket。关中断保证 fastpath 不会被 tcpip thread 抢占，但反之亦然。由于 fastpath 关中断窗口极短（~µs），对 lwIP 性能影响可忽略

### 8.2 checksum 修正

- IP header checksum：地址改写后增量修正
- TCP/UDP checksum：地址 + 端口改写后增量修正（含 pseudo-header）
- UDP checksum=0：跳过（IPv4 允许）
- 使用现有 `chksum_adjust` / `net_chksum_adjust` 宏

### 8.3 与 bridgeif 的边界

- Path A（L2 桥接）仍然由 lwIP bridgeif 处理
- Path B 只处理需要路由 + NAT 的跨域流量（LAN ↔ 5G/WWAN）
- 同桥域内流量（USB ↔ ETH）不需要 NAT，不走 fastpath
- 分类时通过目的 IP 判断：是否需要路由到 5gnet

### 8.4 MTU 与分片

- 当前 MTU = 1500（slot_size = 1664 足够容纳）
- fastpath 不处理分片，分片包自动 fallback 到 lwIP
- 出口 MTU 与入口 MTU 相同（均为 1500），无分片风险

## 9. 与已有设计文档的关系

| 文档 | 与本方案的关系 |
|------|----------------|
| [u560_forward_paths.svg](u560_forward_paths.svg) | 本方案实现其中的 Path B |
| [uni_netbuf设计说明.md](uni_netbuf设计说明.md) | fastpath 遵循统一的 uni_netbuf 生命周期和 ownership 规则 |
| [netbuf_resource_plan.md](netbuf_resource_plan.md) | fastpath 使用 `fast_forward` class 的预算配额 |
| [netbuf_replay_jsonl_format.md](netbuf_replay_jsonl_format.md) | 验证工具的数据源格式 |

## 10. 开放问题（Review 讨论）

1. **headroom 是否足够零拷贝？** 首版统一 memcpy，后续实测 USB 驱动是否接受外部 buffer 后再优化
2. **lookup_fast 并发保护选择？** 推荐 `taskENTER_CRITICAL()`（方案 A），是否可接受？
3. **TCP 纯 ACK 走不走 fastpath？** 首版不走（交给 lwIP），后续可优化
4. **NAT entry 续命问题？** 双向全截走场景下 entry 可能提前过期，是否需要定期放行？
5. **是否需要新增 `UNI_NETBUF_OWNER_FAST_NAT`？** 首版不改 owner enum，后续 telemetry 需要区分时再加
6. **IPv6 fastpath？** lookup_fast 同时实现 IPv6 版本，还是首版只做 IPv4？
7. **TX task 优先级？** 建议低于 netif_input task（prio=4），确认是否合适

## 11. Review 意见追踪

### Round 1

| # | 严重度 | 问题 | 处理 |
|---|--------|------|------|
| 1 | High | NAT 表无锁只读假设不成立（会删过期 entry + refresh） | §3.3 新增 lookup_fast + critical section |
| 2 | High | `uni_netbuf_set_class()` 不存在，无 FAST_NAT owner | §3.4 改为 allocate+memcpy，不 reclass；owner 可选扩展 |
| 3 | High | direct_xmit 零拷贝 TX 语义未闭合（阻塞/队列满） | §3.5 新增异步 TX task + 队列，明确各出口处理方式 |
| 4 | Medium | TCP/NAT 生命周期不完整（纯 ACK、expire refresh、FIN 并发、checksum 覆盖） | §5 完整补充 TCP 分类表、NAT 续命策略、checksum 清单 |
| 5 | Medium | AP Diag Clear 不清 NETBUF 导出缓存 | v2 已修复 |
| 6 | Medium | AP Diag binary frame 不走 IPC serial_rx | v2 已修复（rendered + diag_frame event） |
| 7 | Low | active_terminal() 固定返回 UART3 | v2 已修复（新增 uart_terminal()） |
| 8 | Low | JSONL 文件不应进入仓库 | v2 已修复（.gitignore） |

### Round 2

| # | 严重度 | 问题 | 处理 |
|---|--------|------|------|
| 1 | High | 并发描述自相矛盾："不会 crash"与"关中断兜底"不能同时成立 | §3.3 重写：明确首版就是 taskENTER_CRITICAL 互斥，删除"不会 crash"表述 |
| 2 | High | enqueue_tx 的 fallback 不安全：rewrite/alloc 后 xQueueSend 失败无法回退 lwIP | §3.5 重写决策顺序：所有不可逆操作在入队成功后；每步失败都有明确回收路径 |
| 3 | High | tx_task 无条件 release 不对：virtio/USB ownership 不同 | §3.5 重写：tx_task 按 egress_type 区分处理，明确各出口的 release 语义 |
| 4 | Medium | APDiag 子视图 Clear 按钮直接调 clear_packets()，绕过主窗口 clear_terminal() | apdiag_view 新增 clear_requested 信号，由主窗口 clear_terminal() 统一处理 |
| 5 | Medium | 纯 binary frame 没有独立 IPC 广播，外部 replay 工具收不到 | 新增 `_broadcast_diag_frame()` 发送结构化 `diag_frame` event（含 frame_b64 + snapshot） |

### Round 3

| # | 严重度 | 问题 | 处理 |
|---|--------|------|------|
| 1 | High | `virtio_net_tx_owned()` 实际是 consume ownership，不是 retain；TX task 成功后不能 release | §3.5 改为按出口和返回值处理：virtio 成功不 release，失败 release；USB 始终由 TX task release |
| 2 | High | `orig_netbuf` 同时被描述为入队后 TX task 释放、入队前释放，生命周期冲突 | §3.5 移除 TX item 中的 `orig_netbuf`；入队成功后 fastpath 立即 release 原 RX netbuf |
| 3 | Medium | `u560_fast_nat_install(entry)` 暗示存在第二份 fastpath 表 | §2.2 删除 install/flush 表述，明确 fastpath 直接查询 NAT 表快照 |

---

## 附录A：已踩坑记录 —— USB RNDIS RX zerocopy `slot exhausted`

### A.1 现象

压测一段时间后，现场会出现下面两类日志：

```text
usb rndis: rx zerocopy slot exhausted
usb rndis: rx buffer exhausted
```

随后常伴随：

```text
usb rndis: reset msg packet_filter=0x0000000f
```

表现为 Windows 主机侧认为 RNDIS 数据面异常，主动发起 reset 恢复。

### A.2 第一眼容易误判的方向

最开始容易怀疑：

1. `virtio TX completion` 被 CP/backend 拖住  
2. `virtio_netif` 把 USB RX buffer 借给了 virtio TX zero-copy  
3. Windows 主机驱动本身不稳定

这些方向都可能放大问题，但不是最终根因。

### A.3 第一轮根因：`RX_POSTED` 被 virtio TX zero-copy 复用

早期实现里，USB RNDIS 收到的数据属于：

- `UNI_NETBUF_CLASS_RX_POSTED`

但在 `USB -> 5gnet` normal path 上，`virtio_netif_try_reuse_netbuf()` 会尝试把这个 netbuf 直接复用给 `virtio_net_tx_owned()`。

这会导致：

- USB posted ring 的生命周期  
- 被绑定到 virtio TX reclaim / completion

一旦 backend reclaim 不及时，这些本应用于 USB OUT DMA posted ring 的 buffer 会被长期占住，最终触发：

```text
usb rndis: rx zerocopy slot exhausted
```

#### 第一轮修复

在 `Platform/Network/lwip/port/virtio_netif.c` 中增加限制：

- `UNI_NETBUF_CLASS_RX_POSTED` **禁止**进入 virtio TX reuse 路径
- 这类包一律回退到 copy TX

结论：

- 该修复是必须的
- 但它只能解决“USB RX posted buffer 被借给 virtio TX”的问题
- 不能解决 `RX_POSTED` 在 lwIP 内部长时间滞留的问题

### A.4 第二轮根因：`RX_POSTED` 被直接交给 lwIP custom pbuf

进一步定位后确认，剩余 exhausted 的根因在：

- `Platform/Components/Usb/src/rndis/usb_rndis_core.c`
- `Platform/Components/Usb/src/rndis/usb_rndis_netif.c`

当前 USB RNDIS RX zero-copy 设计中，`RNDIS_RX_DMA_COUNT`（当前 96 个）既承担：

1. **USB OUT DMA posted ring**
2. **上层协议栈 pbuf 数据承载**

原始路径是：

1. USB 完成一个 OUT 包，拿到 `RX_POSTED netbuf`
2. 先尝试 `fast_nat`
3. 如果 `fast_nat miss`
4. 直接把这个 `RX_POSTED netbuf` 作为 `pbuf_alloced_custom()` 的 backing storage 交给 lwIP
5. 只有等 lwIP 最终 `pbuf_free()`，slot 才会回到 USB posted pool

这会导致一个结构性问题：

- `fast_nat hit` 路径：slot 生命周期很短，没问题
- `fast_nat miss / 正常 lwIP 路径`：slot 生命周期取决于 lwIP/TCP/app 上层释放时机

也就是说，**posted ring 本身被 normal path 长时间占住**。  
96 个 slot 很快就会被吃满，随后 USB 无法继续预投递 OUT buffer，于是出现：

```text
usb rndis: rx zerocopy slot exhausted
usb rndis: rx buffer exhausted
```

### A.5 第二轮修复：`RX_POSTED` 只允许做“即时消费”

最终修复策略是：

- `RX_POSTED` **只允许用于 fast path 的即时消费**
- 一旦要进入普通 lwIP 协议栈，必须：
  1. copy 到新的普通 netbuf
  2. 立即释放原 `RX_POSTED`
  3. 再把 copy 后的 netbuf 交给 lwIP

也就是：

- `fastnat hit`：保留 zero-copy 价值
- `fastnat miss`：立刻 copy，posted slot 当场归还

对应代码位置：

- `Platform/Components/Usb/src/rndis/usb_rndis_netif.c`
- `usb_rndis_deliver_payload()`

修复后原则非常明确：

> `RX_POSTED` 不是通用长生命周期数据 buffer。  
> 它的职责是维持 USB OUT posted ring，不允许被 lwIP 慢路径长期持有。

### A.6 代价与取舍

这个修复会带来一个明确代价：

- `USB -> 5gnet` 的 `fastnat miss` 路径，会增加一次 memcpy

但这是有意的工程取舍：

- 用一部分 normal path 性能，换 USB posted ring 的稳定性
- 避免系统因为 posted slot 被吃满而进入 RNDIS reset / link down

在当前架构下，这是正确的取舍。

### A.7 结论：后续开发必须遵守的约束

后续如果继续优化 USB / fast_nat / virtio zero-copy，必须遵守下面这条约束：

> **所有 `UNI_NETBUF_CLASS_RX_POSTED` buffer，只能用于“快速消费并立即归还”的路径。**

禁止再次出现下面两种设计：

1. 把 `RX_POSTED` 借给 `virtio TX owned/reuse`
2. 把 `RX_POSTED` 直接交给 lwIP custom pbuf 长时间持有

否则后续仍然会重新掉回：

```text
rx zerocopy slot exhausted
rx buffer exhausted
```

### A.8 建议的代码审查检查项

以后 review 相关改动时，至少检查：

1. `RX_POSTED` 是否被跨子系统转移 ownership  
2. `RX_POSTED` 是否进入异步 TX 队列  
3. `RX_POSTED` 是否进入 lwIP custom pbuf 生命周期  
4. posted ring 的 free slot 是否只依赖“即时处理路径”释放  
5. 所有 zero-copy 优化是否把“slot 回收时机”作为一等约束

这一节保留在文档中，作为后续 USB/virtio/fast_nat 联调的历史坑记录。

### A.9 数据路径小流程图

下面这个小流程图只描述 `USB RNDIS RX posted` 相关的关键分叉，便于快速判断 slot 生命周期：

```text
                 +----------------------+
                 | USB OUT DMA complete |
                 | acquire RX_POSTED    |
                 +----------+-----------+
                            |
                            v
                 +----------------------+
                 | usb_rndis_deliver_   |
                 | payload()            |
                 +----------+-----------+
                            |
                            v
                 +----------------------+
                 | try fast_nat         |
                 +----+------------+----+
                      |            |
              hit     |            | miss
                      |            |
                      v            v
        +------------------+   +----------------------+
        | fast forward     |   | copy fallback        |
        | consume packet   |   | alloc normal netbuf  |
        +--------+---------+   | memcpy payload       |
                 |             +----------+-----------+
                 |                        |
                 v                        v
        +------------------+   +----------------------+
        | release          |   | release RX_POSTED    |
        | RX_POSTED slot   |   | slot immediately     |
        +--------+---------+   +----------+-----------+
                 |                        |
                 |                        v
                 |             +----------------------+
                 |             | hand copied buffer   |
                 |             | to lwIP normal path     |
                 |             +----------------------+
                 |                        |
                 +-----------+------------+
                             |
                             v
                  +----------------------+
                  | slot back to USB OUT |
                  | posted ring          |
                  +----------------------+
```

可以把这个流程图压缩成一句规则：

> `RX_POSTED` 只负责“即时消费”或“copy 后立即归还”，不能进入长生命周期路径。

也就是说：

- `fastnat hit`：允许 zero-copy 快速消费，然后立即 `slot release`
- `fastnat miss`：必须 `copy fallback`，随后立即 `slot release`
- 禁止把 `RX_POSTED` 直接交给 lwIP custom pbuf
- 禁止把 `RX_POSTED` 借给 virtio TX reuse

只要违反这条规则，最终都可能重新演化成：

```text
rx zerocopy slot exhausted
rx buffer exhausted
```


