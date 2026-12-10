# NOTICE — 代码血统与上游对照

本目录下的 NAT 实现派生自 **Apache NuttX**，后续由 BlueWave 做了较大幅度的功能扩展。本文件记录血统、许可归属与实测差异，供合规审查与代码评审使用。

---

## 1. 派生关系

| 本目录文件 | 上游文件 | 关系 |
| :--- | :--- | :--- |
| `01_table/nat.h` | `net/nat/nat.h` | 派生 + 扩展 |
| `01_table/nat.c` | `net/nat/nat.c` | 派生 + 修改 |
| `01_table/ipv4_nat_entry.c` | `net/nat/ipv4_nat_entry.c` | 派生 + 扩展 |
| `02_rewrite/ipv4_nat.c` | `net/nat/ipv4_nat.c` | 派生 + 扩展 |
| `04_ipv6/ipv6_nat.c` | `net/nat/ipv6_nat.c` | 派生 |
| `04_ipv6/ipv6_nat_entry.c` | `net/nat/ipv6_nat_entry.c` | 派生 + 修改 |

| 项 | 值 |
| :--- | :--- |
| 上游仓库 | `https://github.com/apache/nuttx` |
| 上游路径 | `net/nat/` |
| **对照基线 commit** | `c1f0c7d6c29b8524a4e30fac98143152b75fbdc9`（`apache/nuttx` master，2026-12-10 取） |
| 上游许可 | **Apache License 2.0**（文件头 `SPDX-License-Identifier: Apache-2.0`） |

---

## 2. 许可与归属

上游 6 个文件头部为 Apache Software Foundation 版权声明 + `SPDX-License-Identifier: Apache-2.0`。移植到本工程时，文件头被整体替换为：

```
@(#)Copyright(C)2026,BlueWave Technology Co,. LTD.
```

按 Apache-2.0 §4，再分发时需满足：

1. 随分发提供 Apache-2.0 许可证副本（本目录目前**缺** `LICENSE`）；
2. 对被修改的文件加显著修改说明；
3. 保留源文件中的版权、专利、商标与归属声明。

**建议的补齐动作**（不影响功能，但公开仓库中应做）：

- [ ] 在 `ref_code/u560_mifi/` 下放一份 Apache-2.0 `LICENSE`
- [ ] 在上述 6 个派生文件头补一行：`Derived from Apache NuttX (net/nat/xxx.c), Apache-2.0. Modified by BlueWave.`
- [ ] 保留本 `NOTICE.md`

---

## 3. 实测差异（逐行比对）

方法：`diff -w`（忽略空白差异），统计"上游行中仍原样保留的比例"与"本地新增行数"。

| 文件 | 上游行数 | 本地行数 | 上游被改/删 | 本地新增 | **上游保留率** |
| :--- | ---: | ---: | ---: | ---: | ---: |
| `nat.h` | 426 | 715 | 133 | 422 | **69%** |
| `nat.c` | 464 | 479 | 257 | 272 | **45%** |
| `ipv4_nat_entry.c` | 475 | 936 | 125 | 586 | **74%** |
| `ipv4_nat.c` | 807 | 1043 | 262 | 498 | **68%** |

**解读**：底座基本完整（69%~74% 的上游行原样保留），体积增长主要来自**新增**而非重写——`ipv4_nat_entry.c` 新增 586 行、`ipv4_nat.c` 新增 498 行。`nat.c` 是改动最深的（仅 45% 保留），主要因为删除了锁机制并替换了端口/时基实现。

> 对评审的意义：**不能因为"来自 NuttX"就整体视为上游已审代码**——新增的近 1500 行是自研逻辑，需要逐条评审；但也不必从头读，`diff` 能直接定位 delta。

---

## 4. 函数级增删

### 新增（与硬件设计直接相关）

| 函数 | 所在文件 | 作用 |
| :--- | :--- | :--- |
| `ipv4_nat_inbound_lookup_fast()` | `ipv4_nat_entry.c` | **只读查表**，不删/不建/不 refresh，返回局部快照 —— 软件快路径的基础，也是 N22 卸载核的直接原型 |
| `ipv4_nat_outbound_lookup_fast()` | `ipv4_nat_entry.c` | 同上，出向 |
| `ipv4_nat_entry_refresh_fast_hit()` | `ipv4_nat_entry.c` | 快路径命中的轻量续命 |
| `ipv4_nat_fast_entry_copy()` | `ipv4_nat_entry.c` | 表项 → 快照结构体拷贝 |
| `ipv4_nat_try_bounded_evict()` | `ipv4_nat_entry.c` | 有界淘汰：UDP 优先 + 分级候选 + 全表兜底，**不是纯 LRU** |
| `ipv4_nat_static_entry_can_create()` / `_acquire()` | `ipv4_nat_entry.c` | 静态表项配额（端口转发 / DMZ） |
| `ipv4_nat_inbound_miss_log()` / `_miss_reason()` | `ipv4_nat_entry.c` | 入向 miss 诊断（限频日志） |
| `ipv4_nat_filter_ports()` / `ipv4_nat_inbound_filter_allowed()` | `ipv4_nat.c` | 防火墙挂钩点 |
| `nat_timer64_get()` | `nat.c` | 32-bit RTC 秒计数 → 64 位扩展 |
| `nat_idle_hook()` | `nat.c` | 空闲周期触发的过期回收 |

### 新增（仅测试用途，需确认量产关闭）

| 函数 | 说明 |
| :--- | :--- |
| `nat_set_iperf_test_mode()` / `nat_get_iperf_test_mode()` | iperf 测试回退路径，`ipv4_nat_inbound` miss 时会走特殊分支 |

### 删除

| 上游符号 | 说明 |
| :--- | :--- |
| `nat_lock()` / `nat_unlock()`（`rmutex_t g_nat_lock`） | **整表递归互斥锁被移除**，见 §5 |
| `DEFINE_PER_CPU_BMP` | 上游 per-CPU 位图，本地改为单一 `g_nat_bitmap`（单核，影响有限） |
| `nat_disable()` | 被注释掉，当前不支持关闭 NAT |

---

## 5. 并发模型变更（与硬件设计相关，请重点看）

上游用一把递归互斥锁保护整张 NAT 表：

```c
/* apache/nuttx net/nat/nat.c */
static rmutex_t g_nat_lock = NXRMUTEX_INITIALIZER;
```

本地实现中**该锁的定义与全部调用点均已删除**，改由以下方式保护：

- 慢路径（建表/删表/老化）：依赖 lwIP `LOCK_TCPIP_CORE()`，即"所有写者都在 tcpip 线程内"这一约定；
- 快路径（只读查表）：`taskENTER_CRITICAL()` 包住哈希桶遍历 + 快照拷贝。

⚠️ **注释未同步更新**，仍在描述一个已不存在的锁：

| 位置 | 残留注释 |
| :--- | :--- |
| `01_table/ipv4_nat_entry.c:30` | `protected by the existing NAT lock (callers must hold nat_lock())` |
| `01_table/ipv4_nat_entry.c:495` | `This function assumes nat_lock is held by caller` |
| `01_table/ipv4_nat_entry.c:860` | `Caller holds nat_lock()` |
| `04_ipv6/ipv6_nat_entry.c:228` / `:569` | 同上 |

**对硬件卸载的意义**：软件侧的表一致性是**隐式的**——没有任何机制强制"表项不被并发改写"，只靠调用约定。因此 `arch/` 提案中的 **Single-Writer + `INV_ADDR` 协议必须由硬件显式定义**，不能把软件当作参考实现。软件这里恰恰是"没有协议，只有约定"。

---

## 6. 非 NuttX 文件（本工程自研）

以下文件在上游 `net/nat/` 中不存在：

| 文件 | 说明 |
| :--- | :--- |
| `01_table/nat_bitmap.c` / `.h` | 表项池位图分配器（`MAX_ENTRY_NUM=4096`） |
| `02_rewrite/nat_firewall.c` / `.h` | 端口转发 / DMZ / 过滤规则 |
| `01_table/hashtable.h` | 哈希桶宏（疑源自 NuttX `include/nuttx/hashtable.h`，位置与命名有改动，需确认） |
| `01_table/utils.h` | 链表 / 端口步进 / 位运算宏 |
| `03_fastpath/u560_fast_nat*.{c,h}` | Fast NAT 快路径（分类 / 改写 / TX 队列），完全自研 |
| `03_fastpath/lwip_nat.{c,h}` | lwIP 挂接层，完全自研 |
| `05_verify/*` | 校验和差分测试，完全自研 |

---

## 7. 复现方法

```bash
# 取上游
git clone --depth 1 https://github.com/apache/nuttx /tmp/nuttx
# 或按本文基线
curl -sSL -o nat.h https://raw.githubusercontent.com/apache/nuttx/c1f0c7d6c29b8524a4e30fac98143152b75fbdc9/net/nat/nat.h

# 比对（忽略空白）
diff -w /tmp/nuttx/net/nat/ipv4_nat_entry.c 01_table/ipv4_nat_entry.c | less

# 统计
for f in nat.h nat.c ipv4_nat_entry.c ipv4_nat.c; do
  echo -n "$f kept="
  awk -v a=$(wc -l < /tmp/nuttx/net/nat/$f) -v r=$(diff -w /tmp/nuttx/net/nat/$f ./*/$f | grep -c '^<') \
      'BEGIN{printf "%.0f%%\n", (a-r)/a*100}'
done
```

> 若上游后续版本变动导致数字漂移，请更新 §1 的基线 commit 后重跑。
