# V0.9.8 P1 CMDQ 高 Miss 路径优化验收报告

- **基线提交**：`origin/master@ff03a80`（含 DW P0 完成水位修复 `4eb6e76`）
- **剖析提交**：`b13db57`（零扰动 CMDQ 高 miss 成本剖析器与基线拆解 `18_V098_P1_CMDQ_COST_BREAKDOWN.md`）
- **优化提交**：`ec1d12b`（CMDQ 高 miss 上下文、对齐头部拷贝、位图分配/唤醒、零拷贝收割与调度热路径优化）
- **开发分支**：`codex/v098-cmdq-miss-opt`
- **环境说明**：本报告数据在 Linux + `riscv64-unknown-elf-gcc 12.2.0` (`-march=rv32emac -mabi=ilp32e`) 实测，文末附 Windows + Andes GCC 14.2.0 复验命令。

---

## 1. 优化内容总览（不改 SSOT/ABI、池深与缓存策略）

基于 `18_V098_P1_CMDQ_COST_BREAKDOWN.md` 的实测瓶颈，实施了 6 项经 A/B 验证成立的热路径优化：

1. **严格对齐（`2 mod 4`）裁剪头部拷贝**：将 `sdi1_dl_miss_ctx_t.hdr_copy[64]` 从偏移 `+64` 调整至 `+62`（与 `tx_scratch + 58U` 同为 `2 mod 4`，结构体总长严格保持 `128 B`），按协议仅保存实际 L3+L4 头部长度（TCP `40 B` / UDP `28 B`，替代固定 `64 B`），并通过单一非内联 `cmdq_copy_hdr_a2` 完成半字对齐 + 32-bit 字拷贝，消除原先 `memcpy` 退化为 16-bit 循环及 3 处内联膨胀。
2. **零栈双拷贝 Park 路径**：将 `cmdq_park_dl_miss` 拆分为冷路径 `noinline cmdq_park_drain_slow` 与 4 参数 `cmdq_park_finish`，调用点直接写入目标 `mc` 槽位，消除原先 `52 B` `dl_miss_req_t` 栈拷贝及 22 参数栈溢出。
3. **O(1)/O(active) 位图分配与精准唤醒**：复用 `sdi1_dl_eslot_meta_t` 既有保留位新增 `uint16_t waiter_mask`（0 B 结构体增长），引入 `g_dl_ctx_used_mask` / `g_dl_eslot_used_mask` / `g_dl_eslot_active_mask` 及零库依赖 `cmdq_ctz16`；`cmdq_handle_async_rsp` 直接按 `waiter_mask` 唤醒等待者，不再全扫描 16 项 `g_dl_ctx_fifo`。
4. **零拷贝 RSP 收割与缓存 `CMD_CONS`**：`cmdq_reap_rsps` / `dma1_read_entry` 改用 `const u380_rsp_desc_t *` 指针直接读取（消除 `-Os` 下 32 B 值拷贝 `memcpy`）；`cmdq_submit_copy` 缓存 `g_cmdq_cmd_cons_cached`，仅在环形队列满时回读 `CMD_CONS` MMIO（`t4_256f_miss` 中 `CMD_CONS` 读从 `256` 降至 `7`，**-97.3%**）。
5. **消除 `.data` 段与减少空轮询**：将 CMDQ 静态全局全部零初始化并紧凑排布（`CMDQ_RING_DEPTH`/`CMDQ_RING_MASK` 改为编译期常量），`HIGH_REAP` 增加 ISR 事件位 `2U` 门控与 `dl_has_runnable_work` 短路，避免空闲/高命中稳态下多余 `RSP_PROD` MMIO 读（`t4_297b_125us` / `sustain` 中 CMDQ MMIO 从 `0.07` 降至 `0.05/frame`）。
6. **负向 A/B 实证（延迟 `CMD_PROD + DOORBELL` 批量发布被证伪并回退）**：在 Pass 3 实测 `CMDQ_PUBLISH_BATCH_MAX = 4` 延迟门铃合并时，虽然 `t4_256f_miss` 的 `n+s` 略降，但延迟了第 2~4 个 miss 的 DMA1 启动，导致 `cache_scale_512f -O2` 实测吞吐回退（`cmdq 203.24 -> 200.21 Mbps`，`cmdq_dw 176.18 -> 172.56 Mbps`）、`t4_297b_125us -O2` 回退（`258.42 -> 254.31 Mbps`）且 `-O2` ILM 膨胀至 `60,620 B`。因此最终保留**立即 `u380_dma_publish_barrier() -> cmd_prod -> doorbell = 1U`** 语义。

---

## 2. 核心 A/B 性能对比（基线 `ff03a80` vs 优化后 `ec1d12b`）

### 2.1 代表性高 Miss 与关键参考场景

| 场景 | 编译 | Profile | `cyc_nat+sched` (Base -> Opt) | 降幅 | `cyc_total` (Base -> Opt) | 降幅 | 实际出向 Mbps (Base -> Opt) | 增益 | CMDQ MMIO/f |
|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| `t4_256f_miss` | `-O2` | `natacc_cmdq` | 1720.3 -> 1475.1 | **-14.26%** | 2669.7 -> 2376.6 | **-10.98%** | 175.14 -> 196.45 | **+21.31** | 1.96 -> 1.50 |
| `t4_256f_miss` | `-O2` | `natacc_cmdq_dw` | 1683.4 -> 1438.5 | **-14.55%** | 2970.1 -> 2666.8 | **-10.21%** | 158.46 -> 176.43 | **+17.98** | 1.97 -> 1.50 |
| `t4_256f_miss` | `-Os` | `natacc_cmdq` | 2019.4 -> 1677.1 | **-16.95%** | 3226.2 -> 2833.3 | **-12.18%** | 146.26 -> 166.48 | **+20.22** | 1.97 -> 1.52 |
| `t4_256f_miss` | `-Os` | `natacc_cmdq_dw` | 1976.0 -> 1634.1 | **-17.30%** | 3538.2 -> 3144.7 | **-11.12%** | 133.51 -> 150.11 | **+16.59** | 1.96 -> 1.52 |
| `cache_scale_512f` | `-O2` | `natacc_cmdq` | 1721.5 -> 1419.2 | **-17.56%** | 2629.4 -> 2272.6 | **-13.57%** | 179.40 -> 207.35 | **+27.94** | 3.72 -> 3.26 |
| `cache_scale_512f` | `-O2` | `natacc_cmdq_dw` | 1723.2 -> 1421.0 | **-17.54%** | 3002.1 -> 2634.0 | **-12.26%** | 157.28 -> 179.10 | **+21.82** | 3.70 -> 3.23 |
| `cache_scale_512f` | `-Os` | `natacc_cmdq` | 2019.4 -> 1637.3 | **-18.92%** | 3131.6 -> 2691.4 | **-14.06%** | 150.82 -> 175.31 | **+24.50** | 3.67 -> 3.38 |
| `cache_scale_512f` | `-Os` | `natacc_cmdq_dw` | 2022.4 -> 1639.9 | **-18.91%** | 3548.3 -> 3107.9 | **-12.41%** | 133.20 -> 151.96 | **+18.76** | 3.69 -> 3.39 |
| `t4_297b_125us` | `-O2` | `natacc_cmdq_dw` | 837.6 -> 829.9 | -0.92% | 1824.5 -> 1806.9 | -0.97% | 255.96 -> 258.42 | **+2.46** | 0.07 -> 0.05 |
| `t4_297b_125us` | `-Os` | `natacc_cmdq_dw` | 983.6 -> 967.0 | -1.69% | 2109.8 -> 2091.2 | -0.88% | 221.88 -> 223.82 | **+1.94** | 0.07 -> 0.05 |
| `sustain_t4_256f_100ms` | `-O2` | `natacc_cmdq_dw` | 883.9 -> 876.7 | -0.82% | 1902.7 -> 1892.5 | -0.54% | 249.49 -> 250.84 | **+1.34** | 0.07 -> 0.05 |
| `micro_ctrl_inv_same_flow_order` | `-O2` | `natacc_cmdq` | 3002.8 -> 2600.4 | **-13.40%** | 33117.8 -> 23759.5 | **-28.26%** | 2.88 -> 3.15 | +0.27 | 6930.7 -> 4761.6 |

- **指标达成度如实评估**：
  - `cache_scale_512f` 全 4 路（`-O2`/`-Os` × `cmdq`/`cmdq_dw`）`cyc_nat+sched` 降幅 **-17.54% ~ -18.92%**（超额达成 `>= 15%` 目标），总周期降幅 **-12.26% ~ -14.06%**（远超 `>= 5%` 目标）。
  - `t4_256f_miss` `-Os` 降幅 **-16.95% / -17.30%**（达标），`-O2` 降幅 **-14.26% / -14.55%**（距 15% 软目标仅差 0.45~0.74 个百分点），总周期降幅 **-10.21% ~ -12.18%**（超额达成 `>= 5%` 目标），实测出向吞吐提升 **+16.59 ~ +21.31 Mbps**。
  - `t4_297b_125us` (`natacc_cmdq_dw -O2`) 从 `255.96 Mbps` 升至 `258.42 Mbps`（**+2.46 Mbps**，为 Andes 250 Mbps 紧门禁增加明显余量）；Suite 24 ASYNC 模式亦稳居 `253.41 Mbps`。

### 2.2 DLM 与 MMIO 访问降幅（`t4_256f_miss -O2 natacc_cmdq`）

- 热点函数：`memcpy`（原 `225.1 cyc/f`）与 `cmdq_park_dl_miss`（原 `136.0 cyc/f`）均退出 Top-6 热点；`drain_dl_miss_ready` 由 `446.2 -> 402.2 cyc/f`。
- DLM 分区访问：`dlm_pkt_ctx` R/W 由 `[28.58, 25.37]` 降至 `[14.30, 15.22]`（**-45.3%**）；`dlm_rsp_ring` 读由 `3.69 -> 2.31`（**-37.4%**）；`NAT+SCHED` 总 DLM 访问由 `481.7 -> 395.8/frame`（**-17.8%**）。
- MMIO 访问：`CMD_CONS` 读 `256 -> 7`（**-97.3%**），`RSP_PROD` 读 `270 -> 264`。

---

## 3. Gate G7 内存预算（Linux GCC 12.2.0）

| 编译 | 指标 | 基线 (`ff03a80`) | 优化后 (`ec1d12b`) | 变化 | 状态 |
|---|---|---:|---:|---:|---|
| `-O2` | `ilm_span` | 60,396 B (92.16%) | **60,368 B (92.11%)** | **-28 B** | PASS |
| `-O2` | `.data` | 20 B | **0 B** | **-20 B** | PASS |
| `-O2` | `dlm_static_span` | 14,656 B | **14,656 B** | **0 B** | PASS |
| `-O2` | `stack_headroom` | 9,920 B | **9,920 B** | **0 B** | PASS |
| `-Os` | `ilm_span` | 38,276 B (58.40%) | 38,584 B (58.87%) | +308 B | PASS |
| `-Os` | `dlm_static_span` | 14,656 B | **14,656 B** | **0 B** | PASS |
| `-Os` | `stack_headroom` | 9,920 B | **9,920 B** | **0 B** | PASS |

---

## 4. 长稳态四分位 P99 与斜率（Stage 3 `cmdq_p1_stage3_after`）

| 场景 | 编译 | Profile | Egress Mbps | 全程 DL P99 (us) | Q1 / Q2 / Q3 / Q4 (us) | 斜率 (us/Q) |
|---|---|---|---:|---:|---|---:|
| `sustain_t2_500ms` | `-O2` | `natacc_cmdq` | 174.98 | 218.3 | 218.3 / 218.3 / 218.3 / 218.3 | +0.0 |
| `sustain_t2_500ms` | `-O2` | `natacc_cmdq_dw` | 174.98 | 218.3 | 218.3 / 218.3 / 218.3 / 218.3 | +0.0 |
| `sustain_t2_500ms` | `-Os` | `natacc_cmdq` | 174.97 | 218.3 | 218.3 / 218.3 / 218.3 / 218.3 | +0.0 |
| `sustain_t2_500ms` | `-Os` | `natacc_cmdq_dw` | 174.97 | 225.7 | 226.2 / 225.7 / 225.7 / 225.7 | -0.2 |
| `sustain_t4_256f_100ms` | `-O2` | `natacc_cmdq` | 289.21 | 846.4 | 952.2 / 269.7 / 269.7 / 269.6 | -227.5 |
| `sustain_t4_256f_100ms` | `-O2` | `natacc_cmdq_dw` | 250.84 | 1467.7 | 1556.6 / 290.4 / 289.8 / 289.7 | -422.3 |
| `sustain_t4_256f_100ms` | `-Os` | `natacc_cmdq` | 248.61 | 1592.2 | 1681.6 / 289.2 / 289.0 / 288.5 | -464.4 |
| `sustain_t4_256f_100ms` | `-Os` | `natacc_cmdq_dw` | 209.56 | 8012.8 | 3681.7 / 5147.4 / 6605.5 / 8067.8 | +1462.0 |

注：`sustain_t4_256f_100ms -Os natacc_cmdq_dw` 在 `330 Mbps` 供给下处于 CPU 饱和态（吞吐由 `207.82` 升至 `209.56 Mbps`），属过载排队斜率；其余 7 路均零漂移或冷启后完全收敛。

---

## 5. 永久边界守卫与全量回归清单

- **新增永久 CMDQ 边界守卫**：`u380_vp/scripts/n22_cmdq_boundary_guard.py`（已接入 Suite 24 `n22_sdio_dw_verify.py`），直接提取生产固件 `n22_sdio_fw.c` 中的真实 CMDQ 结构体与函数，通过 9/9 项核心边界测试：
  1. 批量 1 / 2 / 近满（30–32）/ 尾部短批与缓存 `cmd_cons`；
  2. 同项多等待者去重（`waiter_mask` 唤醒 + FIFO 到达序 + READY 后加入）；
  3. 单次 `cmdq_reap_rsps` 多 RSP 同周期收割；
  4. 满环 + `u32` 序号回绕（`0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000`）；
  5. 在途流/客户端/静态规则/全清失效（`stale`/`inv_dirty` 隔离且不污染 SW cache）；
  6. 错误 RSP 与短字节 RSP 穿插正常 RSP 的隔离；
  7. 忙闲切换 `arm -> fence -> recheck -> WFI` 竞态与空闲期事件位 `2U` 收割；
  8. `queue_epoch` 递增/错 cookie 迟到 RSP 丢弃与 `rsp_cons` 推进；
  9. `cmdq_copy_hdr_a2` 在 `2 mod 4` 对齐及 `0..64 B` 全长度下的逐字节一致性与哨兵保护。
- **全量回归结果**：
  - `python3 u380_vp/scripts/n22_cmdq_boundary_guard.py`：**9/9 PASS**
  - `python3 u380_vp/scripts/n22_dw_completion_guard.py`：**8/8 PASS**
  - `python3 u380_vp/scripts/v098_cmdq_cost_profile.py --out-dir u380_vp/build/cmdq_cost_profile_opt4`：**Gate G7 PASS，双编译 `cal_zero_pert=True`**
  - `python3 u380_vp/scripts/v098_dw_cost_profile.py --out-dir u380_vp/build/dw_cost_profile_chk --cases t4_256f_miss`：**向后兼容 PASS，`full_json_identical=True`**
  - `python3 u380_vp/test/run_all.py`：**24/24 PASS**（含 Suite 23/24 混合 USB P99 `53.26~71.26 us < 100 us`、`T4_297B` O2 `253.41 Mbps` / Os `222.58 Mbps`、`T4_256f_miss` O2 `163.89 Mbps` / Os `138.46 Mbps`）
  - `python3 u380_vp/scripts/v098_stage3_eval.py --self-test`：**PASS**
  - `python3 u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/cmdq_p1_stage3_after`：**2,234/2,234 PASS**

---

## 6. Windows + Andes GCC 14.2.0 复验命令

```powershell
git fetch origin
git checkout codex/v098-cmdq-miss-opt
python u380_vp/scripts/n22_cmdq_boundary_guard.py
python u380_vp/scripts/n22_dw_completion_guard.py
python u380_vp/test/run_all.py
python u380_vp/scripts/v098_stage3_eval.py --self-test
python u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/andes_cmdq_p1_stage3
python u380_vp/scripts/v098_cmdq_cost_profile.py --out-dir u380_vp/build/andes_cmdq_p1_profile
```

验收重点关注：
1. Andes GCC 14.2.0 下 `-O2` ILM 余量（基线 `2,636 B`）与 DLM 静态占用不回退；
2. Suite 24 `DW T4_297B_125us` (`ASYNC -O2`) 在基线 `250.53 Mbps` 基础上保持提升；
3. `t4_256f_miss` / `cache_scale_512f` 高 miss 收益与全部 24/24 + 2,234/2,234 门禁一致通过。
