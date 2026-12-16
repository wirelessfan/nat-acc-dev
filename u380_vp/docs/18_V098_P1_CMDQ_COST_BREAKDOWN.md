# V0.9.8 P1 CMDQ 高 Miss 成本零扰动拆解报告（基线 `master@ff03a80`）

- **日期**：2026-12-16
- **分支**：`codex/v098-cmdq-miss-opt`（基于 `origin/master@ff03a80`）
- **自测环境**：Linux x86_64 + `riscv64-unknown-elf-gcc 12.2.0` + SystemC 2.3.4
- **探针与校准**：在 `u380_vp` 的默认关闭 `--dw-profile` 探针中扩展 CMDQ MMIO 按寄存器统计、DLM 区域（`cmd_ring`/`rsp_ring`/`pkt_ctx`/`eslots`）读写计数、以及按 PC 归属的 `NAT` / `SCHED` 分相周期；配套脚本 `u380_vp/scripts/v098_cmdq_cost_profile.py`。
  - `-O2` 与 `-Os` 零扰动标定：`full_json_identical=True`、`zero_perturbation=True`（探针 ON/OFF 完整结果 JSON 逐字段一致）。
  - Gate G7 基线（Linux GCC 12.2.0）：`-O2 ILM=60,396 B (92.16%)`、`-Os ILM=38,276 B (58.40%)`、DLM `14,644 B`、`stack_headroom=9,920 B`（参考 Windows + Andes 基线：`-O2 ILM=62,900 B`，剩 `2,636 B`）。

---

## 1. 全场景基线对照（同 ELF、同 Stage 3 输入）

> 说明：`d_n+s*` 为扣除估计值（`natacc_cmdq - natacc_target` 的 `cyc_nat + cyc_sched` 差额），用于衡量高 miss 异步流水引入的 CPU 控制面与上下文成本，不作为物理硬件延迟真值。

| 场景 | 编译 | `target` `n+s` | `cmdq` `n+s` | `cmdq_dw` `n+s` | `d_n+s*` (估计) | `cmdq` 总周期 | `cmdq_dw` 总周期 | `cmdq` 出口 (Mbps) | `cmdq_dw` 出口 (Mbps) | `sub/f` | `cmdq_mmio/f` |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`t4_256f_miss`** | `-O2` | `1053.8` | **`1720.3`** | **`1683.4`** | **`+666.5`** | `2669.7` | `2970.1` | `175.14` | `158.46` | `0.46` | `1.96` |
| **`t4_256f_miss`** | `-Os` | `1199.5` | **`2019.4`** | **`1976.0`** | **`+819.9`** | `3226.2` | `3538.2` | `146.26` | `133.51` | `0.46` | `1.97` |
| **`cache_scale_512f`** | `-O2` | `918.2` | **`1721.5`** | **`1723.2`** | **`+803.3`** | `2629.4` | `3002.1` | `179.40` | `157.28` | `0.69` | `3.72` |
| **`cache_scale_512f`** | `-Os` | `1087.8` | **`2019.4`** | **`2022.4`** | **`+931.6`** | `3131.6` | `3548.3` | `150.82` | `133.20` | `0.69` | `3.67` |
| `sustain_t4_256f_100ms` | `-O2` | `875.7` | `907.1` | `883.9` | `+31.4` | `1642.0` | `1902.7` | `287.56` | `249.49` | `0.02` | `0.07` |
| `sustain_t4_256f_100ms` | `-Os` | `985.7` | `1025.9` | `1026.0` | `+40.2` | `1924.3` | `2284.7` | `246.70` | `207.82` | `0.02` | `0.07` |
| `t4_297b_125us` (`ASYNC`) | `-O2` | `796.8` | `834.2` | `837.6` | `+37.4` | `1644.6` | `1824.5` | `283.42` | `255.96` | `0.02` | `0.07` |
| `t4_297b_125us` (`ASYNC`) | `-Os` | `904.4` | `950.1` | `983.6` | `+45.7` | `1915.7` | `2109.8` | `244.03` | `221.88` | `0.02` | `0.08` |
| `t1_delay_ack` | `-O2` | `1974.2` | `2103.5` | `2049.1` | `+129.3` | `3149.5` | `3426.5` | `326.06` | `325.99` | `0.03` | `0.14` |
| `t2_mixed_4u32f` | `-O2` | `3128.1` | `3111.4` | `3166.0` | `-16.6` | `4355.9` | `4857.1` | `174.63` | `174.57` | `0.10` | `0.47` |

---

## 2. 高 Miss 热点精确归因（`cache_scale_512f` 与 `t4_256f_miss`）

在 `cache_scale_512f`（`sub=961, reap=961, dedup=0, peak_ctx=12`）与 `t4_256f_miss`（`sub=256, reap=256, dedup=0, peak_ctx=5`）中，`cmdq` 相比 `target` 多出的 **`+667 ~ +932 cyc/frame`** 几乎全部来自纯 CPU 活跃指令与 DLM 读写，而非 CMDQ MMIO 延迟（CMDQ MMIO 总周期仅 `3.93 ~ 7.44 cyc/frame`）：

| 热点来源（函数 / 机制） | `t4_256f_miss -O2` (`cyc/f`) | `cache_scale_512f -O2` (`cyc/f`) | `cache_scale_512f -Os` (`cyc/f`) | 根因诊断 |
| :--- | :---: | :---: | :---: | :--- |
| **1. `memcpy`（头拷贝 + 32B RSP 拷贝）** | **`225.1`** (`NAT`) | **`246.6`** (`NAT`) | **`456.6`** (`354.4 NAT + 83.0 SCHED`) | `l3 = tx_scratch + 58U`（2B 对齐）与 `mc->hdr_copy`（偏移 64，4B 对齐）错位 2B，导致两次 64B `memcpy` 均退化为逐字节循环；`-Os` 下 `cmdq_reap_rsps` 的 32B 结构体值拷贝 `rsp = rsp_ring[...]` 也调用 `memcpy`。 |
| **2. `cmdq_park_dl_miss` 上下文分配与双拷贝** | **`136.0`** (`118.7 NAT`) | **`170.3`** (`151.3 NAT`) | **`162.8`** (`138.2 NAT`) | 调用前先填 52B 栈结构 `dl_miss_req_t`，再传 22 个参数到 `noinline` 函数二次拷贝进 `mc`；每次 `cmdq_alloc_ctx()`、`cmdq_alloc_eslot()`、`cmdq_find_active_eslot_for_idx()` 均做 16 槽线性扫描。 |
| **3. `cmdq_handle_async_rsp` 全 FIFO 扫描** | **`88.3`** (`SCHED`) | **`131.0`** (`SCHED`) | **`134.2`** (`SCHED`) | 每收到 1 条 RSP 即遍历整个 `g_dl_ctx_fifo[0..cnt-1]` 并解引用 128B `pool[cid]`（`pkt_ctx` DLM 读写高达 `37.9 R / 27.8 W per frame`），即使单 waiter 也要扫描全部在途上下文。 |
| **4. `cmdq_submit_copy` 发布与 `CMD_CONS` 轮询** | **`56.8`** (`DMA`) | **`84.2`** (`DMA`) | `~85` | 每次提交都执行一次 `m->cmd_cons` MMIO 读（`961` 次），未缓存 `cmd_cons`；且为 7 参数非内联调用。 |
| **5. `drain_dl_miss_ready` 恢复与冗余轮询** | **`446.2`** (`148.2 NAT + 82.0 SCHED`) | **`468.8`** (`158.1 NAT + 81.9 SCHED`) | **`404.6`** (`148.0 NAT + 82.3 SCHED`) | 外层 `cmdq_has_rsp()` 读一次 `RSP_PROD`，进入 `drain_dl_miss_ready` 后 `cmdq_reap_rsps()` 再读一次；空轮询估计值在 `cache_scale_512f` 高达 `1,611` 次（`RSP_PROD` 读 `1,948` vs `RSP_CONS` 写 `337`）。 |

---

## 3. 硬件模型合约核对（`cmd_rsp_dma1_tlm.hpp`）与 Commit 2 优化路线

- **硬件模型核对结果**：
  - `CMD_PROD` 写（`0x20`）与 `DOORBELL` 写（`0x38`）均触发 `accept_ev_.notify(SC_ZERO_TIME)`；为严格保持 Spec 09 / ABI 发布契约，**不省略 `DOORBELL` 写，不改变 `publish_barrier -> CMD_PROD -> DOORBELL` 顺序**。
  - `RSP_CONS` 写（`0x34`）在 `cmdq_reap_rsps` 中已按单次收割循环末尾合并写一次（`cache_scale_512f` 中 961 条 RSP 仅写 337 次 `RSP_CONS`，平均每次收割 `2.85` 条），且必须保持在全部 RSP 内容处理完成之后更新。
  - CMDQ MMIO 自身总周期仅 `3.9 ~ 7.4 cyc/frame`，而纯软件冗余（`memcpy` + 线性扫描 + 双重拷贝 + 重复 `RSP_PROD`/`CMD_CONS` 读）高达 **`~500 ~ 750 cyc/frame`**。
- **Commit 2 优先级排序（严格以 ILM/DLM 不增长为目标）**：
  1. **对齐 `hdr_copy` 至 2B 偏移（复用 `sdi1_dl_miss_ctx_t` 既有 `rsvd1` 2B，结构仍严格 128B）+ 严格对齐 32-bit 内联头拷贝**，彻底消除 `cmdq_park_dl_miss` 与 `drain_dl_miss_ready` 中的两次逐字节 `memcpy`。
  2. **`cmdq_reap_rsps` 零拷贝指针读取 RSP（消除 `-Os` 下 32B `memcpy`）+ `sdi1_dl_eslot_meta_t.waiter_mask`（复用 `rsvd`，0B DLM 增量）**，将 `cmdq_handle_async_rsp` 从 O(N) FIFO 扫描降为 O(waiters) 位图直达。
  3. **位图 O(1) 上下文/eslot 分配与活跃查找（`g_dl_ctx_free_mask`、`g_dl_eslot_free_mask`、`g_dl_eslot_active_mask`）**，消除 16 槽线性扫描与 `process_dl_batch` 中的扫描开销。
  4. **缓存 `g_cmdq_cmd_cons_cached` 消除冗余 `CMD_CONS` MMIO 读 + 消除 `cmdq_has_rsp()`/`cmdq_reap_rsps()` 双读 `RSP_PROD`**。
  5. **审慎评估 `process_dl_batch` 内多 miss 合并发布 `CMD_PROD + DOORBELL`**：仅在实测证明显著降低周期且不抬升首 miss 延迟、`T4 ASYNC -O2` 不退化时采用，否则保留逐 miss 即时发布以确保最低首包延迟。
