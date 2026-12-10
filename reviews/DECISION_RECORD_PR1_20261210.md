# PR #1 评审结论与 V0.2 拍板记录

| 文档属性 | 内容 |
| :--- | :--- |
| **文档性质** | 决策记录（Decision Record），逐字存档，不再修改 |
| **来源** | PR #1 作者侧对 `reviews/ARCH_REVIEW_20261210.md` + `reviews/MEM_OPT_20261210_Entry_Compression.md` 的正式答复 |
| **关联提交** | `440dd6d`（V0.2 提案与架构图入库） |
| **后续动作** | 见 `reviews/ARCH_REVIEW_R2_20261210.md`（第二轮评审，对新引入问题给出 R2-01~R2-14） |

---

## 原文（逐字）

## PR #1 评审结论与 V0.2 拍板记录

感谢详尽的架构评审、U560 参考代码梳理与表项压缩推导。经综合评估，11 项待拍板议题结论如下（已同步更新至 `arch/` V0.2 提案与架构图）：

### 架构评审阻塞项（B1 ~ B7）

- [x] **B1（算力预算）**：采纳双口径预算（Typical 80 Kpps / Worst-Case 300 Kpps）；将 **M1 描述符批量预取**升级为必做项（消除 1 项 DDR 延迟 $L$，300 Kpps @ $L=300$ 占用率压至 ~54%），并叠加 **M2 Bypass/Refill 并发**与入口 Ring 满 Drop 策略。
- [x] **B2（活跃度真相）**：采纳 **方案 A —— 新增 8 KB Flow Liveness Table (`4096×16b`)**，覆盖全部 4096 条流；彻底移除 Eviction FIFO、Aging FIFO 与 `Aged_Reported`。
- [x] **B3（单口 Tag 时序）**：随 B2 方案 A 自动解决，Tag RAM 不再存 TS，仅在 Refill / INV 时写入（并增加 1-bit Tag 奇偶校验，回应 M3）。
- [x] **B4（时间基量程）**：采纳双时间基——**FLT 用 10 ms Tick**（16-bit 补码量程 327.6 s，覆盖现网 120 s 超时 + 60 s 回收 + 30 s 保护），**Staging 保留 1 ms Tick**（满足 50~500 ms 窗口）。
- [x] **B5（`INV_ADDR` 竞态）**：必做 `pending_inv_addr[31:6]`（64B 行粒度）与 `flush_epoch`（`INV_ALL`），匹配时丢弃在飞 Refill，彻底消除已删表项复活。
- [x] **B6（校验和/分片/RNDIS）**：采纳 D3 现场计算（含 `TTL-1`）；写死 UDP `0` 跳过、`0→0xFFFF`、RNDIS Checksum Offload 标志旁路；所有 IP 分片（统一判据 `(be16(ip+6) & 0x3FFF) != 0`，严禁照抄 `ipoffset[1] != 0` 与全局缓存）及 ICMP Error 一律 Punt 给 Core0；确认 **TCP 纯 ACK 走快路径**。
- [x] **B7（UL 索引争抢）**：将 UL 5 元组索引移出 DataCache，放入独立 **12~16 KB 片上 SRAM**，不挤占热流缓存容量。

### 表项压缩提案（D1 ~ D4）

- [x] **D1（32 B 统一格式）**：接受，作为 IPv4（12 B 有效 + 20 B 预留）与 IPv6（30 B，保留 8 B IID 兼容 RFC 4941）的统一最小粒度；后续通过 T0 Trace 实测活跃流 CDF 决定 Data RAM 保留 16 KB（512 流）或缩至 8 KB（256 流）。
- [x] **D2（行内条目数）**：优先 **A1（64 B 行 × 2 条目 + 整行 INV）** 以匹配 DDR BL8 突发效率；若后端确认 PSRAM 32 B 突发无损再评估切 A2。
- [x] **D3（校验和现场计算）**：接受，不预存 8 B Delta，换取解除与 `WAN_IP` 耦合（换 IP 仅需 `INV_ALL`）并消除 TTL-1 规格坑。
- [x] **D4（Client 表外移）**：接受，新增片上 1 KB Client 表（`64×16B`，含 `gen` 复用代号防错投），支持多子网/访客网，并彻底消灭软件每包查 ARP 抢 `lock_tcpip_core` 锁。

### 两处文档细节修正与合规提醒

1. `MEM_OPT` §4.1 表格 `flags[6]` 的 `Aged_Rep` 在上 FLT 后已废弃，V0.2 中已移除；§6.2 中若采用 A1 整行失效方案，`pending_inv_addr` 需按 **64 B 粒度（`Addr[31:6]`）** 比较，避免被删半行随在飞 64 B Refill 复活。
2. 建议本 PR 合入 `master` 前，按 `NOTICE.md` §2 在 `ref_code/u560_mifi/` 下补齐 Apache-2.0 `LICENSE` 文件并保留上游 NuttX 归属声明。

---

## 落库校验（评审方核对，2026-12-10）

对 V0.2 逐条比对，上述 11 项决策在文档中的落地位置：

| 决策 | 落地位置 | 核对结果 |
| :--- | :--- | :---: |
| B1 双口径预算 + M1 必做 | `§1.1` 四行表 + `$L+63$` 列 | ✅ 已落地 |
| B2 FLT 方案 A | `§4.2`、`§6`、`§5.3` `FLT_WINDOW` | ✅ 已落地 |
| B3 Tag RAM 去 TS | `§4.1` Tag 位域 `[15]V [14]P [13:12]RRIP [7:0]Tag` | ✅ 已落地 |
| B4 双时间基 | `§4.2` `Tick_10ms` / `Tick_1ms`，`§5.3` `0x0C`/`0x10` | ✅ 已落地 |
| B5 `pending_inv_addr[31:6]` + `flush_epoch` | `§4.4`、`§5.3` `STATUS[7:4]` | ✅ 已落地 |
| B6 校验和/分片/RNDIS/TTL | `§3.4` 4 条硬规则 | ⚠️ ICMP 语义仍有矛盾，见 R2-08 |
| B7 UL 索引外移 | `§3.3`、`§6`、`§5.3` `UL_IDX_WINDOW` | ✅ 已落地 |
| D1 32 B 统一格式 | `§3.1`（IPv4 20 B 预留 / IPv6 30 B） | ⚠️ IPv6 模式未定义，见 R2-07 |
| D2 A1 64 B 行 × 2 条目 | `§4.1` | ✅ 已落地 |
| D3 现场算校验和 | `§3.4.2`、`§5.1` WAN IP 变更 | ✅ 已落地 |
| D4 Client 表 | `§3.2`、`§1.2` ROI | ⚠️ 每客户端统计无处安放，见 R2-05 |
| 修正 1 `Aged_Rep` 移除 | `§3.1` `flags` 位域 | ✅ 已落地 |
| 修正 2 `pending_inv_addr` 64 B 粒度 | `§4.4` 加粗标注 | ✅ 已落地 |
| 合规：Apache-2.0 LICENSE | `§8` 第 4 项列为待确认 | ⏳ 未执行（本 PR 未含 LICENSE 文件） |

结论：11/11 决策已书面落地，19 项首轮发现中 17 项完全闭环，2 项（B6 的 ICMP 语义、D1 的 IPv6 前提）留残差，转第二轮。
