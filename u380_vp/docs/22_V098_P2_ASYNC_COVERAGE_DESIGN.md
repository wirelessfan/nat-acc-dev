# V0.9.8 P2 — UL Miss 与中途失效重取异步化设计及回归方案

> **状态**：P2 第一批设计文档（**尚未修改固件**；待本批探针与设计评审通过后再按分批计划实施）  
> **数据依据**：`u380_vp/docs/21_V098_P2_RESUME_LATENCY_REPORT.md`（110/110 PASS 冻结基线）  
> **硬件与资源硬约束**：以 Windows + Andes GCC 14.2.0 `d8ac906` (`origin/master@c609343`) 实测为准：
> - **`-O2` ILM 真实剩余仅 `2,016 B`**（`63,520 / 65,536 B`；严禁以 Linux `4,844 B` 估算）
> - DLM 静态占用 `14,656 / 24,576 B`（静态栈余量 `9,920 B >= 4,096 B`）
> - Suite 24 `T4_297B_125us ASYNC -O2` 吞吐门禁 `>= 250 Mbps`（当前 Andes 基线 `253.38 Mbps`，余量 `3.38 Mbps`）
> - 固定不改 ABI、16 上下文固定池大小（`16 × 128 B = 2,048 B`）、CMDQ 深度、缓存策略、接口 credit 语义与默认 DMA2 模式。

---

## 1. 优先级排序与实测动机

根据 `21_V098_P2_RESUME_LATENCY_REPORT.md` 的实测数据，两项异步化工作的投入产出比与风险排序非常清晰：

1. **优先 Batch 2A：中途失效 / 淘汰重取异步化（收益最直接、ILM 增量最小、风险最低）**
   - 实测证据：`micro_ctrl_inv_same_flow_order` 中，失效触发的同步重取（`cookie | 0x80000000U`）将 `WAITER_READY -> RESUME_BEGIN` 推高至 **`526.44 us` p50 / `850.36 us` max (-O2)** 与 **`938.85 us` p50 / `1,266.53 us` max (-Os)**（`micro_ctrl_inv_same_flow_order` 触发 `7` 次 `-O2` / `11` 次 `-Os` 真实 `sync_refetch`）。经精确归因修正后，`cache_scale_512f` 中先前的 `259` 次同步 CMDQ 实为普通 UL 同步查询（`sync_ul_lookup=259`，`sync_refetch=0`），说明高并发混合流下的 UL 同步查询开销同样清晰可见。
   - 架构优势：完全复用现有 DL 16 上下文池、`g_dl_eslot_meta[16]`、去重与保序逻辑，**0 B DLM 上下文池增量**，预计 Andes `-O2` ILM 净增量仅 **`+220 ~ +380 B`**（通过提取公共重入辅助函数可压至 `< 300 B`）。
2. **随后 Batch 2B：UL Miss 异步化（统一 16 上下文池 + 引用计数 owner 租约）**
   - 实测证据：`t2_mixed_4u32f` / `t4_256f_miss` 中 UL miss 目前走同步 CMDQ 阻塞取表项，在混合大流突发时直接占据 `MED_UL` 临界区并拉高混合时延；但 `busy_med_ul_sched_lock` 在 110 次运行中仅触发 `1/256` 次，说明必须在**不破坏 `T4_297B_125us` `-O2` 250 Mbps 门禁**且**不突破 Andes 2,016 B ILM 红线**的前提下精简实现。
   - 架构策略：不新建第二套 16 上下文池，而是复用现有 `U380_DLM_PKT_CTX_POOL_ADDR`（`16 × 128 B`）中的 11 B 保留字段（`rsvd0` / `rsvd1[2]` / `rsvd2`），实施**配额隔离**（UL 最多并发占用 `4` 个上下文，保证 DL 永远享有 `>= 12` 个上下文），并引入轻量 `owner_ref[]` 防止 `MED_UL` / `HIGH_DL` 抢占导致 owner 提前或重复释放。

---

## 2. Batch 2A 设计：中途失效 / 淘汰重取异步化

### 2.1 状态机变迁（零新增状态枚举，复用 `WAIT_ENTRY`）

现有路径在 `drain_dl_miss_ready()` 中检查到 `c->inv_dirty != 0` 或 `em->stale != 0` 时，直接调用同步阻塞的 `cmdq_sync_fetch_entry()`。异步化后改为原地状态回退：

```
WAIT_ENTRY --(RSP ok, !stale)--> READY --(drain_dl_miss_ready 检查)--> [有效] --> NAT改写 + DMA2提交 --> FREE
                                   |
                                   +--(c->inv_dirty || em->stale || cache槽位失效)-->
                                         ├─ refetch_cnt < MAX_ASYNC_REFETCH (2):
                                         │     释放旧 eslot 引用 (ref_cnt--)
                                         │     c->inv_dirty = 0; c->refetch_cnt++
                                         │     尝试挂接同 entry_idx 的新鲜 INFLIGHT eslot (去重)
                                         │       或 申请新 eslot 并异步发布 CMDQ 读表项
                                         │     c->state = SDI1_DL_CTX_WAIT_ENTRY (不出队，保序!)
                                         │     本帧 yield，等待异步 RSP 再次唤醒为 READY
                                         └─ refetch_cnt >= 2 或 CMDQ/eslot 满:
                                               退化为可控兜底（sync_refetch 或按策略 punt），保证有界收敛、绝不死循环
```

### 2.2 关键不变量与边界保护

1. **同流严格保序（Same-Flow Barrier Continuation）**：
   - `c` 退回 `WAIT_ENTRY` 时**保留其在 `g_dl_ctx_fifo[]` 中的原有位置**，不移动到队尾。
   - `drain_dl_miss_ready()` 遇到同流（或同端口保序依赖）前方存在 `WAIT_ENTRY` 上下文时维持既有同流屏障，不越序发射后续同流报文；但对**无关流**允许继续向前推进，彻底消除当前同步阻塞重取对无关流的“队头全停”惩罚。
2. **去重多 waiter 合并**：
   - 当 6 个同流 waiter（如 `micro_ctrl_inv_same_flow_order`）同时因一次控制面失效变为 `inv_dirty=1` 时：第 1 个 waiter 释放旧 eslot 并发起 **1 次**新的异步 CMDQ 读；随后第 2..6 个 waiter 在同次或下次 drain 检查时命中该新鲜 `INFLIGHT` eslot，直接置位 `em->waiter_mask |= (1U << cid)`、递增 `em->ref_cnt`，**将 6 次串行 `100 us` 同步重取合并为 1 次异步重取**。
3. **身份代数与迟到 RSP 隔离**：
   - 严格遵守 `n22_sdio_fw.c` 现有异步 `cookie` 合约：bit 31 固定为 `0`（`0x80000000U` 保留给同步命令）、低 4 bit 为 `eslot_idx`、bit[30:4] 为 27-bit 递增序号：`acookie = ((g_cmdq_async_seq++ & 0x07FFFFFFU) << 4) | ((uint32_t)eid & 0x0FU)`（`g_cmdq_async_seq` 回绕跳过 `0`）；队列代数 `g_cmdq_epoch` 继续独立承载于硬件描述符 `rsp->queue_epoch`，不挤占 `cookie` 位宽。
   - 若旧 eslot 仍有在途硬件 RSP 迟到，`cmdq_handle_async_rsp()` 通过 `rsp->queue_epoch == g_cmdq_epoch`、`eidx = rsp->cookie & 0x0FU` 及 `em->state == SDI1_ESLOT_INFLIGHT && em->cookie == rsp->cookie` 精确校验；旧 eslot `ref_cnt == 0` 且 `stale == 1` 时静默丢弃并回收槽位，绝不误唤醒已迁移到新 eslot 的 waiter。
4. **有界重试上限与故障收口**：
   - 使用 `sdi1_dl_miss_ctx_t.rsvd0`（offset 51）低 2 bit 作为 `refetch_cnt`（`0..2`）。在极端高频连续失效下最多异步重取 2 次，超限后走单次兜底并记录 `refetch_fallback_cnt`，确保无活锁、无饥饿。
   - 若异步重取返回硬件错误（`rsp_status != 0` / AXI err），与现有错误隔离契约一致：设置 `c->err_flag = 1`，仅丢弃/上报该出错报文，释放上下文与 eslot，绝不污染同批次其它健康报文。

---

## 3. Batch 2B 设计：UL Miss 异步化

### 3.1 统一 16 上下文池复用与配额隔离（0 B 新增池内存）

不新增独立 UL 上下文数组，直接复用 `U380_DLM_PKT_CTX_POOL_ADDR`（`16 × 128 B`）与 `g_dl_eslot_meta[16]`：
- **配额隔离**：`UL_ASYNC_MAX_CTX = 4`（由 `g_ul_miss_active_cnt` 严格计数），保证 `DL` 在任何高负载下至少保留 `12` 个上下文（`>= 75%` 池容量），防止 UL 突发反压耗尽 DL 池。
- **字段零膨胀复用**（利用 `sdi1_dl_miss_ctx_t` 现有 11 B 保留槽位，保持 `_Static_assert(sizeof == 128U)` 不变）：
  - `rsvd0`（1 B）：bit[1:0] = `refetch_cnt`，bit[2] = `is_ul`（0=DL, 1=UL），bit[4:3] = `src_port`（UL 源口），bit[7:5] = `dtd_flags`。
  - `rsvd2`（2 B）：UL `owner_id`（`uint16_t`，无损覆盖 `SDI1_AGG_OWNER_COUNT <= 16`）。
  - `rsvd1[0]`（4 B）：完整 32-bit `uint32_t generation`（与 `n22_sdio_abi.h` 中 `sdi1_agg_owner_t.generation` / `sdi1_owner_release_t.generation` 位宽完全一致，严禁截断为 16-bit）。
  - `rsvd1[1]`（4 B）：UL L3 帧在聚合缓冲内的 `frame_ddr_addr`（或偏移）。
  - `hdr_copy[64]`：保存 UL 帧头拷贝，避免恢复时二次回读 DDR 头部。

### 3.2 UL 异步状态机与 DTD / Owner 生命周期闭环

```
MED_UL (持有 n22_sched_lock 单帧窗口):
  1. 解析 ul_st 下一帧 -> 查 SW cache
  2. Cache HIT -> 原地快路径改写 + 提交 DTD (保持现状，零额外开销)
  3. Cache MISS:
     ├─ 若 g_ul_miss_active_cnt < 4 且 ctx/eslot/CMDQ 可用:
     │     分配 ctx (is_ul=1) + 挂接/发布 eslot 异步 CMDQ
     │     owner_ref[owner_id]++  (原子绑定当前 owner_id + generation)
     │     推进 ul_st->cursor 到下一帧 (不阻塞后续同聚合内的命中帧/其他流!)
     │     若 ul_st 本聚合已全部解析完毕:
     │         ul_st->active = 0; owner_ref[owner_id]-- (释放解析器引用)
     │         仅当 owner_ref[owner_id] == 0 时立即归还 owner
     │     n22_sched_unlock() -> 正常退出单帧窗口
     └─ 若 UL 配额满或 CMDQ 满:
           保持 ul_st->cursor 不变，n22_sched_unlock() 后 yield (或仅在无在途时退回同步兜底)

异步恢复 (drain_ul_miss_ready，在 MED_UL 切片入口、按单帧 n22_sched_lock 执行):
  1. 检查 DTD 余量 (*dtd_submitted - ctrl->dtd_retired_cnt < ctrl->dtd_depth)
  2. 从 UL FIFO 取出处于 READY 态的 ctx:
     - 若 inv_dirty / stale -> 复用 Batch 2A 异步重取路径
     - 否则 NAT 改写 + 提交 DTD + 释放 eslot 与 ctx (g_ul_miss_active_cnt--)
     - owner_ref[owner_id]--；若归零且 generation 匹配，执行唯一一次 release_owner(owner_id, generation)
  3. n22_sched_unlock() -> 若 HIGH_DL 就绪立即让出
```

### 3.3 `MED_UL` / `HIGH_DL` 单帧 `n22_sched_lock` 契约与防重复释放证明

P1 复验曾暴露过 `MED_UL` 与 `HIGH_DL` 抢占导致的 owner 重复释放风险。本设计通过三条硬规则彻底消除竞态：

1. **锁边界重校验（Re-verify After Unlock）**：
   - `MED_UL` 每帧循环（`k < 8`）严格维持“加锁 → 处理最多 1 帧（或 1 个 READY UL ctx）→ 解锁 → 检查 `prio_ready_mask[N22_PRIO_HIGH]`”的现有结构。
   - **禁止跨锁缓存任何共享句柄**：解锁后旧任务再次进入下一次迭代时，必须在重新获取 `n22_sched_lock` 后重新读取 `ul_st->active`、`ctrl->ul_agg_cons`、`dtd_submitted - ctrl->dtd_retired_cnt` 以及 `ctx->state`，绝不沿用解锁前的局部指针或旧 `owner_id`/`generation`。
2. **单一权威释放点 + 引用计数租约（`owner_ref[SDI1_AGG_OWNER_COUNT]` + `owner_gen[]`）**：
   - 每个 UL 聚合 owner 出队时置 `owner_ref[oid] = 1`（代表 `ul_st` 解析器持有），记录 `owner_gen[oid] = generation`。
   - 每挂起 1 个 UL miss ctx 执行 `owner_ref[oid]++`；`ul_st` 解析完该聚合执行 `owner_ref[oid]--`；每个 UL ctx 恢复完成（或错误释放）执行 `owner_ref[oid]--`。
   - **唯一释放函数 `ul_owner_put(oid, gen)`** 必须在 `n22_sched_lock` 内调用：断言 `owner_gen[oid] == gen && owner_ref[oid] > 0`，递减至 `0` 时置 `owner_gen[oid] = 0` 并调用底层归还接口。由此从数学上保证任意 `(owner_id, generation)` **恰好释放 1 次，既不会提前释放（仍有 ctx 在途），也不会重复释放**。
3. **跨任务互操作边界**：
   - `HIGH_DL` 的 `drain_ul_step_if_ready()` 同样受 `n22_sched_lock` 保护（或仅在 `HIGH_DL` 自身高优先级不可被 `MED_UL` 抢占的上下文中操作），并统一调用同一 `ul_owner_put()`，杜绝双路径各自归还 owner。

### 3.4 DMA 完成水位与 `arm -> fence -> recheck -> WFI` 唤醒闭环

- **DMA 完成水位三重口径不变**：UL 提交 DTD / DL 提交 DMA2 均继续严格区分 `allocated_seq`（已分配）、`submitted_seq`（已写入硬件门铃）与 `done_seq`（硬件物理完成），并继续由永久守卫 `n22_dw_completion_guard.py`（8 项）验证，杜绝完成水位提前推进。
- **忙/闲唤醒闭环**：
  - **繁忙态**：`HIGH_REAP` 与 `HIGH_DL` 入口常规收割 `RSP_PROD`，任何 UL ctx 变为 `READY` 时 `cmdq_handle_async_rsp()` 仅置位 `n22_sched_post(&g_n22_sched, SDIO_TID_MED_UL, 1U)`，不抢占当前 `HIGH_DL` 帧，保障 DL 时延优先。
  - **空闲态（WFI）**：进入 WFI 前严格执行 `arm CMDQ IRQ -> fence -> recheck (RSP_PROD != rsp_cons || g_dl_miss_ready_cnt > 0 || g_ul_miss_ready_cnt > 0) -> WFI`，消除“RSP 在关中断与 WFI 之间到达”的丢唤醒窗口。

---

## 4. 严格资源预算（锚定真实 Andes GCC 14.2.0 `2,016 B` 余量）

> **硬红线**：Windows + Andes GCC 14.2.0 `-O2` ILM 当前已用 **`63,520 / 65,536 B`**，真实剩余 **`2,016 B`**。所有预算均以此为基准，要求全量完成后仍保留 **`>= 800 B` Andes `-O2` ILM 安全余量**。

| 模块 / 状态项 | 复用现有结构 | 新增静态 DLM (B) | 预计 Andes `-O2` ILM 增量 (B) | 控制手段 |
|---|---|---:|---:|---|
| **Batch 2A：失效/淘汰异步重取** | `dl_ctx_pool[16]` (`rsvd0`), `g_dl_eslot_meta[16]`, `g_dl_ctx_fifo[16]`, `cmdq_handle_async_rsp` | **0 B**（计数器并入既有 stats） | **`+220 ~ +380 B`** | 提取 `dl_ctx_rearm_eslot()` 共用函数，避免在 `drain_dl_miss_ready` 内联展开；标 `noinline` 控代码膨胀 |
| **Batch 2B：UL 异步 miss** | 共享 `dl_ctx_pool[16]` (`is_ul` 配额<=4), `g_dl_eslot_meta[16]`, `cmdq_handle_async_rsp` | **`+80 B`**（`uint8_t owner_ref[16]` 16B + `uint32_t owner_gen[16]` 64B） | **`+650 ~ +950 B`** | 复用公共 `cmdq_attach_or_submit_eslot()`，UL 恢复逻辑拆为 `noinline` 函数，**绝不复制** NAT 改写热路径 |
| **合并总计（2A + 2B）** | 零新增 128B 上下文池，零 ABI 改动 | **`+80 B`**（DLM `14,736 / 24,576 B`） | **`+870 ~ +1,330 B`** | Andes `-O2` ILM 预计 `64,390 ~ 64,850 / 65,536 B`，仍剩余 **`686 ~ 1,146 B`** |
| **触发降级阈值（Go/No-Go）** | — | DLM 增量 `> 256 B` 触发审查 | 若 Batch 2A 后 Andes `-O2` 剩余 `< 1,500 B`，或 2B 后 `< 512 B` | 优先对冷路径（`cmdq_sync_fetch_entry` 废弃分支、诊断打印）应用 `__attribute__((cold, noinline))` 或仅合入 2A、暂缓 2B |

---

## 5. 分批实施计划与永久回归/守卫清单

### 5.1 实施顺序（严禁单批混合大改）

1. **Batch 2A（独立分支 + 独立 Windows + Andes 验收）**：
   - 实施中途失效 / cache 淘汰异步重取（`MAX_ASYNC_REFETCH = 2`）。
   - 验收目标：`micro_ctrl_inv_same_flow_order` `WAITER_READY -> RESUME_BEGIN` p50 从 `526.44 us`（-O2）/ `938.85 us`（-Os）显著下降（目标 `<= 150 us`，合并 6 次串行重取为 1 次）；`sync_refetch` 归零（或仅留有界兜底）；Andes `-O2` ILM 增量 `<= 400 B`；`T4_297B_125us ASYNC -O2 >= 250 Mbps`。
2. **Batch 2B（在 2A 合入 `master` 后新切分支实施）**：
   - 实施 UL miss 异步化（共享 16 上下文池、`UL_ASYNC_MAX_CTX = 4`、`owner_ref[]` 租约）。
   - 验收目标：混合 UL+DL 场景（`t2_mixed_4u32f`、`t4_256f_miss`）UL miss 不再同步阻塞；owner 生命周期 100% 闭合无重复释放；Andes `-O2` ILM 剩余 `>= 512 B`；`T4_297B_125us ASYNC -O2 >= 250 Mbps`。

### 5.2 强制回归与新增永久守卫清单

每批提交前必须全量通过以下门禁（Linux 自测 + Windows/Andes 独立复验）：
- [ ] **基础回归套件**：`u380_vp/test/run_all.py` **24/24 PASS**（含 Suite 24 `T4_297B_125us ASYNC -O2 >= 250 Mbps` / `-Os >= 200 Mbps`）。
- [ ] **Stage 3 全量门禁**：`u380_vp/scripts/v098_stage3_eval.py --self-test` + 全量 **2,234/2,234 PASS**，输入审计 **38/38 PASS**。
- [ ] **既有永久边界守卫**：`n22_dw_completion_guard.py`（8/8 PASS）、`n22_cmdq_boundary_guard.py`（10/10 PASS）。
- [ ] **P2 恢复时延探针守卫**：`v098_resume_latency_profile.py --self-test`（零扰动字节一致 + 已知延迟标定 + 溢出/坏载荷拒收）及全量 **110/110 PASS**（`integrity_ok=True`），与本批冻结基线对比确认无非预期长尾回退。
- [ ] **新增 Batch 2A 守卫（随 2A 上库）**：多 waiter 连续失效合并去重测试、高频失效超 `MAX_ASYNC_REFETCH=2` 有界收敛测试、迟到旧 epoch RSP 丢弃隔离测试。
- [ ] **新增 Batch 2B 守卫（随 2B 上库）**：`MED_UL`/`HIGH_DL` 抢占交叉下的 `owner_ref` 唯一释放矩阵测试（覆盖 1 帧/多帧聚合、UL 配额满背压、DTD 满退让、异步错误释放）、UL 突发下 DL 保留 `>= 12` 上下文无饥饿测试。
