# V0.9.8 P1 CMDQ 高 Miss 路径优化验收报告

> Windows + Andes 验收更新（2026-12-16）：`d8ac906` 两项复验阻断已闭环，全量 **24/24、Stage 3 2234/2234 PASS** 并合入 master。标准 Suite 24 T4 ASYNC O2/Os 为 **253.38/226.40 Mbps**；Andes O2 ILM span **63,520 B，剩 2,016 B**，DLM 静态 **14,656 B**（相对 ff03a80 +12 B），静态栈余量 **9,920 B**。Andes `process_dl_batch` 静态栈 **928/924 B**，不采用下面 Linux 的预算作估算。完整复现、基线与增长说明见[独立验收](../../reviews/v098-d8ac906/README.md)；下文保留开发侧 Linux 结果。

- **基线提交**：`origin/master@ff03a80`（含 DW P0 完成水位修复 `4eb6e76`）
- **剖析提交**：`b13db57`（零扰动 CMDQ 高 miss 成本剖析器与基线拆解 `18_V098_P1_CMDQ_COST_BREAKDOWN.md`）
- **优化与守卫提交**：`ec1d12b`、`f218e7e` 及本轮复验阻断修复提交（修复 Windows + Andes 复验确认的两项 P1 阻断并升级至 10 项永久守卫）
- **开发分支**：`codex/v098-cmdq-miss-opt`
- **环境说明**：本报告数据在 Linux + `riscv64-unknown-elf-gcc 12.2.0` (`-march=rv32emac -mabi=ilp32e`) 实测，文末附 Windows + Andes GCC 14.2.0 复验命令。

---

## 1. 优化内容与复验阻断修复总览（不改 SSOT/ABI、池深与缓存策略）

### 1.1 P1 高 Miss 路径优化（`ec1d12b`）

基于 `18_V098_P1_CMDQ_COST_BREAKDOWN.md` 的实测瓶颈，实施了 6 项经 A/B 验证成立的热路径优化：

1. **严格对齐（`2 mod 4`）裁剪头部拷贝**：将 `sdi1_dl_miss_ctx_t.hdr_copy[64]` 从偏移 `+64` 调整至 `+62`（与 `tx_scratch + 58U` 同为 `2 mod 4`，结构体总长严格保持 `128 B`），按协议仅保存实际 L3+L4 头部长度（TCP `40 B` / UDP `28 B`，替代固定 `64 B`），并通过单一非内联 `cmdq_copy_hdr_a2` 完成半字对齐 + 32-bit 字拷贝，消除原先 `memcpy` 退化为 16-bit 循环及 3 处内联膨胀。
2. **零栈双拷贝 Park 路径**：将 `cmdq_park_dl_miss` 拆分为冷路径 `noinline cmdq_park_drain_slow` 与 4 参数 `cmdq_park_finish`，调用点直接写入目标 `mc` 槽位，消除原先 `52 B` `dl_miss_req_t` 栈拷贝及 22 参数栈溢出。
3. **O(1)/O(active) 位图分配与精准唤醒**：复用 `sdi1_dl_eslot_meta_t` 既有保留位新增 `uint16_t waiter_mask`（0 B 结构体增长），引入 `g_dl_ctx_used_mask` / `g_dl_eslot_used_mask` / `g_dl_eslot_active_mask` 及零库依赖 `cmdq_ctz16`；`cmdq_handle_async_rsp` 直接按 `waiter_mask` 唤醒等待者，不再全扫描 16 项 `g_dl_ctx_fifo`。
4. **零拷贝 RSP 收割与缓存 `CMD_CONS`**：`cmdq_reap_rsps` / `dma1_read_entry` 改用 `const u380_rsp_desc_t *` 指针直接读取（消除 `-Os` 下 32 B 值拷贝 `memcpy`）；`cmdq_submit_copy` 缓存 `g_cmdq_cmd_cons_cached`，仅在环形队列满时回读 `CMD_CONS` MMIO（`t4_256f_miss` 中 `CMD_CONS` 读从 `256` 降至 `7`，**-97.3%**）。
5. **消除 `.data` 段与减少空轮询**：将 CMDQ 静态全局全部零初始化并紧凑排布（`CMDQ_RING_DEPTH`/`CMDQ_RING_MASK` 改为编译期常量），`HIGH_REAP` 增加 ISR 事件位 `2U` 门控与 `dl_has_runnable_work` 短路，避免空闲/高命中稳态下多余 `RSP_PROD` MMIO 读（`t4_297b_125us` / `sustain` 中 CMDQ MMIO 从 `0.07` 降至 `0.05/frame`）。
6. **负向 A/B 实证（延迟 `CMD_PROD + DOORBELL` 批量发布被证伪并回退）**：在 Pass 3 实测 `CMDQ_PUBLISH_BATCH_MAX = 4` 延迟门铃合并时，虽然 `t4_256f_miss` 的 `n+s` 略降，但延迟了第 2~4 个 miss 的 DMA1 启动，导致 `cache_scale_512f -O2` 实测吞吐回退（`cmdq 203.24 -> 200.21 Mbps`，`cmdq_dw 176.18 -> 172.56 Mbps`）、`t4_297b_125us -O2` 回退（`258.42 -> 254.31 Mbps`）且 `-O2` ILM 膨胀至 `60,620 B`。因此最终保留**立即 `u380_dma_publish_barrier() -> cmd_prod -> doorbell = 1U`** 语义。

### 1.2 Windows + Andes 复验两项 P1 阻断根因与修复

针对 `f218e7e` 在 Windows + Andes GCC 14.2.0 复验中暴露的两项阻断，完成根因定位、修复及永久守卫覆盖：

1. **阻断 1 — `DW T4_297B_125us (ASYNC -O2)` 吞吐余量不足（Andes `248.31 < 250 Mbps`）**：
   - **根因**：`process_dl_batch` 展开 miss 路径后 `cur_hdr_raw[33]` 留在热函数栈帧内，且 `dw_dma2_submit_async` / `dl_push_consumed` 在高吞吐 DW ASYNC 路径存在多余通道收割轮询与分支。
   - **修复**：
     - 将 `cur_hdr_raw[33]` 迁入冷路径 `noinline cmdq_park_drain_slow()`，将 `process_dl_batch` 静态栈压至 `880 B (-O2)` / `856 B (-Os)`，同时保留快路径直接写 `mc->...` 与高 miss 收益；
     - `dw_dma2_reap_done_mask` 显式标记 `static __attribute__((noinline))`，在 `dw_dma2_submit_async` 中增加机会式多通道空闲收割（`done = active_mask & ~chen`，单通道快路径内联，多通道完成时调用 `noinline dw_dma2_reap_done_mask(done)`）；
     - 拆分 `dl_push_consumed` 为轻量内联快路径（`g_dw_dma2_enabled != 0U && (t - h) < 16U`）+ `noinline dl_push_consumed_slow()`。
   - **效果**：Suite 24 `DW T4_297B_125us (ASYNC -O2)` 从 `253.41 Mbps` 提升至 **`259.87 Mbps`**（**+6.46 Mbps**，相较 Andes `~5.1 Mbps` 差值具备充分过关余量）；`cmdq_cost_profile` 中 `t4_297b_125us -O2 natacc_cmdq_dw` 从基线 `255.96` / `f218e7e` `258.42` 升至 **`262.19 Mbps`**；DW 成本剖析中 `t4_297b_125us -O2` DMA 周期差额由 `+178.7` 降至 **`+145.4 cyc/f`**。

2. **阻断 2 — `-Os` 压力场景（`res_inflight_1..16`）资源生命周期未闭合与同 `(owner_id, generation)` 重复释放**：
   - **根因**：`sdi1_task_med_ul` 在未持 `n22_sched_lock` 时检查 `if (!ul_st->active)` 并推进 `ul_agg_cons++` 与 `step_ul_aggregate()`；若在出队/推进窗口被 `HIGH_DL` 抢占并调用 `drain_ul_step_if_ready()`，两者会交错推进同一 `ul_st` 状态机，导致同 `(owner_id, generation)` 重复释放与 UL 生命周期未闭合。
   - **修复**：在 `sdi1_task_med_ul` 中将 `dtd_can_push` 检查、`if (!ul_st->active)` 出队与 `ul_agg_cons++`、`drain_ctrl_inv_ring()` 及 `step_ul_aggregate()` 原子包裹在 `n22_sched_lock(&g_n22_sched)` / `n22_sched_unlock(&g_n22_sched)` 内（所有早退 `break` 路径均成对释放锁），并在 `step_ul_aggregate()` 入口增加 `if (__builtin_expect(!st->active, 0)) return;` 防御守卫。
   - **永久守卫**：在 `n22_cmdq_boundary_guard.py` 新增 **Invariant 10**，从生产固件提取真实 `drain_ul_step_if_ready` 与 `sdi1_task_med_ul`，静态断言加锁顺序并在 `n22_sched_unlock` 点动态注入 `HIGH_DL` 抢占（8 个 UL owner / 16 帧），验证每个 `(owner_id, generation)` 严格释放一次（0 重复、0 泄漏、锁深平衡）。

---

## 2. 核心 A/B 性能对比（基线 `ff03a80` vs 最终修复版）

### 2.1 代表性高 Miss 与关键参考场景

| 场景 | 编译 | Profile | `cyc_nat+sched` (Base -> Opt) | 降幅 | `cyc_total` (Base -> Opt) | 降幅 | 实际出向 Mbps (Base -> Opt) | 增益 | CMDQ MMIO/f |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| `t4_256f_miss` | `-O2` | `natacc_cmdq` | 1720.3 -> 1474.4 | **-14.29%** | 2669.7 -> 2375.1 | **-11.03%** | 175.14 -> 196.65 | **+21.51** | 1.96 -> 1.50 |
| `t4_256f_miss` | `-O2` | `natacc_cmdq_dw` | 1683.4 -> 1446.5 | **-14.07%** | 2970.1 -> 2675.4 | **-9.92%** | 158.46 -> 175.84 | **+17.38** | 1.97 -> 1.50 |
| `t4_256f_miss` | `-Os` | `natacc_cmdq` | 2019.4 -> 1672.9 | **-17.16%** | 3226.2 -> 2831.2 | **-12.24%** | 146.26 -> 166.61 | **+20.35** | 1.97 -> 1.52 |
| `t4_256f_miss` | `-Os` | `natacc_cmdq_dw` | 1976.0 -> 1647.9 | **-16.60%** | 3538.2 -> 3152.4 | **-10.90%** | 133.51 -> 149.77 | **+16.26** | 1.96 -> 1.52 |
| `cache_scale_512f` | `-O2` | `natacc_cmdq` | 1721.5 -> 1427.5 | **-17.08%** | 2629.4 -> 2281.1 | **-13.25%** | 179.40 -> 206.58 | **+27.18** | 3.72 -> 3.26 |
| `cache_scale_512f` | `-O2` | `natacc_cmdq_dw` | 1723.2 -> 1430.4 | **-16.99%** | 3002.1 -> 2658.6 | **-11.44%** | 157.28 -> 177.46 | **+20.18** | 3.70 -> 3.22 |
| `cache_scale_512f` | `-Os` | `natacc_cmdq` | 2019.4 -> 1651.0 | **-18.24%** | 3131.6 -> 2706.5 | **-13.57%** | 150.82 -> 174.34 | **+23.52** | 3.67 -> 3.36 |
| `cache_scale_512f` | `-Os` | `natacc_cmdq_dw` | 2022.4 -> 1653.1 | **-18.26%** | 3548.3 -> 3118.8 | **-12.10%** | 133.20 -> 151.44 | **+18.24** | 3.69 -> 3.39 |
| `t4_297b_125us` | `-O2` | `natacc_cmdq_dw` | 837.6 -> 837.5 | -0.01% | 1824.5 -> 1780.4 | **-2.42%** | 255.96 -> 262.19 | **+6.23** | 0.07 -> 0.05 |
| `t4_297b_125us` | `-Os` | `natacc_cmdq_dw` | 983.6 -> 979.5 | -0.42% | 2109.8 -> 2078.3 | **-1.49%** | 221.88 -> 225.19 | **+3.31** | 0.07 -> 0.05 |
| `sustain_t4_256f_100ms` | `-O2` | `natacc_cmdq_dw` | 883.9 -> 883.9 | 0.00% | 1902.7 -> 1897.7 | -0.26% | 249.49 -> 250.16 | **+0.67** | 0.07 -> 0.05 |
| `micro_ctrl_inv_same_flow_order` | `-O2` | `natacc_cmdq` | 3002.8 -> 2597.9 | **-13.48%** | 33117.8 -> 23754.0 | **-28.27%** | 2.88 -> 3.15 | +0.27 | 6930.7 -> 4761.6 |

- **指标达成度如实评估**：
  - `cache_scale_512f` 全 4 路（`-O2`/`-Os` × `cmdq`/`cmdq_dw`）`cyc_nat+sched` 降幅 **-16.99% ~ -18.26%**（超额达成 `>= 15%` 目标），总周期降幅 **-11.44% ~ -13.57%**（远超 `>= 5%` 目标）。
  - `t4_256f_miss` `-Os` 降幅 **-16.60% / -17.16%**（达标），`-O2` 降幅 **-14.07% / -14.29%**（距 15% 软目标差 0.71~0.93 个百分点），总周期降幅 **-9.92% ~ -12.24%**（超额达成 `>= 5%` 目标），实测出向吞吐提升 **+16.26 ~ +21.51 Mbps**。
  - `t4_297b_125us` (`natacc_cmdq_dw -O2`) 从基线 `255.96 Mbps` 升至 **`262.19 Mbps`**（**+6.23 Mbps**）；Suite 24 ASYNC 模式由 `253.41` 升至 **`259.87 Mbps`**（**+6.46 Mbps**），显著拓宽 Andes 250 Mbps 紧门禁余量。

### 2.2 DLM 与 MMIO 访问降幅（`t4_256f_miss -O2 natacc_cmdq`）

- 热点函数：`memcpy`（原 `225.1 cyc/f`）与 `cmdq_park_dl_miss`（原 `136.0 cyc/f`）均退出 Top-6 热点；`drain_dl_miss_ready.isra.0` 由 `446.2 -> 402.9 cyc/f`。
- DLM 分区访问：`dlm_pkt_ctx` R/W 由 `[28.58, 25.37]` 降至 `[14.30, 15.22]`（**-45.3%**）；`dlm_rsp_ring` 读由 `3.69 -> 2.31`（**-37.4%**）；`NAT+SCHED` 总 DLM 访问由 `481.7 -> 396.8/frame`（**-17.6%**）。
- MMIO 访问：`CMD_CONS` 读 `256 -> 7`（**-97.3%**），`RSP_PROD` 读 `270 -> 264`。

---

## 3. Gate G7 内存预算（Linux GCC 12.2.0）

| 编译 | 指标 | 基线 (`ff03a80`) | 优化后（最终版） | 变化 | 状态 |
|---|---|---:|---:|---:|---|
| `-O2` | `ilm_span` | 60,396 B (92.16%) | **60,692 B (92.61%)** | +296 B | PASS |
| `-O2` | `.data` | 20 B | **0 B** | **-20 B** | PASS |
| `-O2` | `dlm_static_span` | 14,656 B | **14,656 B** | **0 B** | PASS |
| `-O2` | `stack_headroom` | 9,920 B | **9,920 B** | **0 B** | PASS |
| `-Os` | `ilm_span` | 38,276 B (58.40%) | 38,896 B (59.35%) | +620 B | PASS |
| `-Os` | `dlm_static_span` | 14,656 B | **14,656 B** | **0 B** | PASS |
| `-Os` | `stack_headroom` | 9,920 B | **9,920 B** | **0 B** | PASS |

注：Linux `-O2` ILM 剩余 `4,844 B`（估算 Andes GCC 14.2.0 剩余约 `2,340 B`），DLM 与栈余量零回退。

---

## 4. 长稳态四分位 P99 与斜率（Stage 3 `cmdq_p1_stage3_fix`）

| 场景 | 编译 | Profile | Egress Mbps | 全程 DL P99 (us) | Q1 / Q2 / Q3 / Q4 (us) | 斜率 (us/Q) |
|---|---|---|---:|---:|---|---:|
| `sustain_t2_500ms` | `-O2` | `natacc_cmdq` | 174.98 | 218.3 | 218.3 / 218.3 / 218.3 / 218.3 | +0.0 |
| `sustain_t2_500ms` | `-O2` | `natacc_cmdq_dw` | 174.98 | 218.3 | 218.3 / 218.3 / 218.3 / 218.3 | +0.0 |
| `sustain_t2_500ms` | `-Os` | `natacc_cmdq` | 174.97 | 218.3 | 218.3 / 218.3 / 218.3 / 218.3 | +0.0 |
| `sustain_t2_500ms` | `-Os` | `natacc_cmdq_dw` | 174.97 | 225.2 | 225.2 / 225.2 / 225.2 / 225.2 | +0.0 |
| `sustain_t4_256f_100ms` | `-O2` | `natacc_cmdq` | 287.79 | 850.3 | 956.2 / 271.3 / 270.8 / 270.9 | -228.4 |
| `sustain_t4_256f_100ms` | `-O2` | `natacc_cmdq_dw` | 250.16 | 1516.7 | 1605.6 / 289.5 / 290.2 / 290.0 | -438.5 |
| `sustain_t4_256f_100ms` | `-Os` | `natacc_cmdq` | 247.04 | 1596.2 | 1684.6 / 288.9 / 289.0 / 289.4 | -465.1 |
| `sustain_t4_256f_100ms` | `-Os` | `natacc_cmdq_dw` | 210.10 | 6968.8 | 3461.6 / 4649.7 / 5840.0 / 7018.5 | +1185.6 |

注：`sustain_t4_256f_100ms -Os natacc_cmdq_dw` 在 `330 Mbps` 供给下处于 CPU 饱和态（吞吐由基线 `207.82` 升至 `210.10 Mbps`，全程 P99 由 `8012.8 us` 降至 `6968.8 us`），属过载排队斜率；其余 7 路均零漂移或冷启后完全收敛。

---

## 5. 永久边界守卫与全量回归清单

- **永久 CMDQ 边界守卫**：`u380_vp/scripts/n22_cmdq_boundary_guard.py`（已接入 Suite 24 `n22_sdio_dw_verify.py`），直接提取生产固件 `n22_sdio_fw.c` 中的真实 CMDQ 与 UL/DL 调度函数，通过 **10/10** 项核心边界测试：
  1. 批量 1 / 2 / 近满（30–32）/ 尾部短批与缓存 `cmd_cons`；
  2. 同项多等待者去重（`waiter_mask` 唤醒 + FIFO 到达序 + READY 后加入）；
  3. 单次 `cmdq_reap_rsps` 多 RSP 同周期收割；
  4. 满环 + `u32` 序号回绕（`0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000`）；
  5. 在途流/客户端/静态规则/全清失效（`stale`/`inv_dirty` 隔离且不污染 SW cache）；
  6. 错误 RSP 与短字节 RSP 穿插正常 RSP 的隔离；
  7. 忙闲切换 `arm -> fence -> recheck -> WFI` 竞态与空闲期事件位 `2U` 收割；
  8. `queue_epoch` 递增/错 cookie 迟到 RSP 丢弃与 `rsp_cons` 推进；
  9. `cmdq_copy_hdr_a2` 在 `2 mod 4` 对齐及 `0..64 B` 全长度下的逐字节一致性与哨兵保护；
  10. `MED_UL` vs `HIGH_DL` 抢占原子性（静态检查 `n22_sched_lock` 先于 `if (!ul_st->active)`，动态在解锁点注入 `HIGH_DL` 抢占，验证 8 个 owner / 16 帧全部严格单次释放、0 重复释放、0 泄漏、锁深平衡）。
- **全量回归结果**：
  - `python3 u380_vp/scripts/n22_cmdq_boundary_guard.py`：**10/10 PASS**
  - `python3 u380_vp/scripts/n22_dw_completion_guard.py`：**8/8 PASS**
  - `python3 u380_vp/scripts/v098_cmdq_cost_profile.py --out-dir u380_vp/build/cmdq_cost_profile_fix`：**Gate G7 PASS，双编译 `cal_zero_pert=True`**
  - `python3 u380_vp/scripts/v098_dw_cost_profile.py --out-dir u380_vp/build/dw_cost_profile_fix --cases t4_256f_miss,t4_297b_125us`：**向后兼容 PASS，`full_json_identical=True`，`zero_perturbation=True`**
  - `python3 u380_vp/test/run_all.py`：**24/24 PASS**（Suite 24 `T4_297B_125us ASYNC` O2 **`259.87 Mbps`** / Os `224.00 Mbps`、`T4_256f_miss` O2 `163.09 Mbps` / Os `137.70 Mbps`、混合 USB P99 `59.76~71.26 us < 100 us`、Suite 19 `process_dl_batch` 静态栈 `880 B (-O2)` / `856 B (-Os)`）
  - `python3 u380_vp/scripts/v098_stage3_eval.py --self-test`：**PASS**
  - `python3 u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/cmdq_p1_stage3_fix`：**2,234/2,234 PASS**（含 `-Os res_inflight_1..16` 全通过）

---

## 6. Windows + Andes GCC 14.2.0 复验命令

```powershell
git fetch origin
git checkout codex/v098-cmdq-miss-opt
git pull --ff-only origin codex/v098-cmdq-miss-opt
python u380_vp/scripts/n22_cmdq_boundary_guard.py
python u380_vp/scripts/n22_dw_completion_guard.py
python u380_vp/test/run_all.py
python u380_vp/scripts/v098_stage3_eval.py --self-test
python u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/andes_cmdq_p1_stage3_fix
python u380_vp/scripts/v098_cmdq_cost_profile.py --out-dir u380_vp/build/andes_cmdq_p1_profile_fix
```

验收重点关注：
1. Suite 24 `DW T4_297B_125us` (`ASYNC -O2`) 在 Andes GCC 14.2.0 下稳定超过 `250 Mbps` 门禁并高于基线 `250.53 Mbps`；
2. Stage 3 全量 `2,234/2,234 PASS`，重点确认 `-Os res_inflight_1..16` 资源生命周期闭合且无重复释放；
3. Andes GCC 14.2.0 下 `-O2` ILM 余量满足 Gate G7 且 DLM 静态占用与栈余量零回退；
4. `t4_256f_miss` / `cache_scale_512f` 高 miss 收益与全部 24/24 + 10/10 CMDQ + 8/8 DW 守卫一致通过。
