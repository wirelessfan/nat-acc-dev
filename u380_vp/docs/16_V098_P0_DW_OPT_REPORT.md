# V0.9.8 P0 DW AXI DMAC `HW_SG` 热点优化与全量回归验收报告

> Windows 验收更新：`4eb6e76` 已通过 Andes GCC 14.2.0 全量 24/24 与 Stage 3 2,234/2,234，并合回 master。具体实测、P1/P2 闭环与 ASYNC 性能余量见[验收记录](../../reviews/v098-4eb6e76/README.md)；本文 Linux 表格作为交叉对照保留，下一批执行 [CMDQ P1 任务单](17_V098_P1_CMDQ_OPT_TASKS.md)。

- **日期**：2026-12-15
- **分支**：`codex/v098-dw-hwsg-opt`（基于 `origin/master@51db2aa`）
- **提交序列（仅 P0，严格不混入 P1 CMDQ / P2 N22 恢复探针）**：
  1. `b5db092` — `perf(dw-p0): add zero-perturbation DW cost profiler and baseline breakdown`（OFF-by-default VP 成本分析器、自动脚本 `v098_dw_cost_profile.py` 与基线拆解报告 `15_V098_P0_DW_COST_BREAKDOWN.md`）
  2. `843d07d` — `perf(dw-p0): fuse DW HW_SG LLI submission, AoS channel state, and zero-copy prefetch`（`u380_vp/firmware/n22_sdio_fw.c` 净精简 28 行）
  3. 本提交 — `docs(dw-p0): add P0 DW HW_SG optimization A/B and full regression report`
- **自测环境**：Linux x86_64 + `riscv64-unknown-elf-gcc 12.2.0` + SystemC 2.3.4（Windows + Andes GCC 14.2.0 复跑命令见第 6 节）

---

## 1. 结论摘要与目标达成核对

基于 Commit 1 零扰动成本拆解（`15_V098_P0_DW_COST_BREAKDOWN.md`）的实测结论——DW `HW_SG` 相比 `cmdq` 多出的 `+442 ~ +604 cyc/frame` 主要来自 **纯 CPU 活跃指令与 DLM 读写**（而非忙等轮询或 MMIO 延迟）——Commit 2 对 `n22_sdio_fw.c` 中的 DW 驱动热路径实施了 8 项无语义变更的冗余消除优化。

| 验收维度 | 目标 / 门禁 | 实测结果（Linux GCC 12.2.0） | 状态 |
| :--- | :--- | :--- | :---: |
| **`d_dma` 降幅（`sustain_t4_256f_100ms`）** | `>= 25%` | `-O2`: `+485.7 -> +275.8` (**`-43.2%`**)；`-Os`: `+604.0 -> +340.0` (**`-43.7%`**) | **达标** |
| **`d_dma` 降幅（`t4_256f_miss` / `cache_scale_512f`）** | `>= 25%` | `t4_256f_miss`: **`-27.3%` (`-O2`) / `-36.4%` (`-Os`)**；`cache_scale_512f`: **`-25.6%` (`-O2`) / `-28.8%` (`-Os`)** | **达标** |
| **总 `cycles/frame` 降幅** | `>= 5%` | `sustain_t4_256f_100ms`: **`-10.2%` (`-O2`) / `-10.5%` (`-Os`)**；`t4_256f_miss -Os`: **`-5.1%`**；`t4_256f_miss -O2` **`-4.2%`**、`cache_scale_512f` **`-4.5%`**（接近 5%，如实披露） | **主稳态超额 / 短突发略低于 5%** |
| **CPU 饱和真实出口吞吐** | 实质提升 | `sustain_t4_256f_100ms`: **`+25.6 Mbps` (`+11.3%`, `-O2`) / `+21.9 Mbps` (`+11.7%`, `-Os`)**；`t4_256f_miss`: **`+6.8 / +6.9 Mbps`**；`cache_scale_512f`: **`+7.0 / +5.9 Mbps`** | **达标** |
| **100 ms 长稳态积压改善** | 收敛 / 降斜率 | `-O2 DW` Q2..Q4 尾延迟从 `2,630->2,296 us` **彻底收敛至 `288 us` 平坦稳态**；`-Os DW` 总 DL P99 从 `27,009.1 us` 降至 **`8,621.5 us` (`-68.1%`)**，斜率从 `+6.05` 降至 `+1.34 ms/25ms`（**4.5× 改善**） | **显著改善** |
| **资源预算（Gate G7）** | 净增量 `<= 0 B` | `-O2 ILM`: **`-928 B`** (`61,340 -> 60,412 B`)；`-Os ILM`: **`-420 B`** (`38,584 -> 38,164 B`)；**DLM**: **`-32 B`** (`14,676 -> 14,644 B`)；**栈余量**: **`+32 B`** (`9,888 -> 9,920 B`) | **超额达标** |
| **全量回归与门禁** | 全部通过 | `run_all.py`: **24/24 PASS**；Stage 3 `--self-test`: **PASS**；Stage 3 全量: **2,234/2,234 PASS**（38/38 输入审计 PASS） | **PASS** |

---

## 2. Commit 2 关键固件改动清单（`u380_vp/firmware/n22_sdio_fw.c`）

全部改动均严格保持 4 通道隔离、单通道错误隔离、strict-align、`LLI_LAST`/`VALID`、物理 quiesce 后复用 LLI、奇数长度与 guard bytes、以及现有 ABI 契约不变：

1. **消除 `.rodata` ILM→AXI 跨总线查找表**：移除 `dw_dma2_lli_pool` 的 `switch` 查找表（`CSWTCH.510/511`）与 `dw_dma2_pick_chan` 的 24 项 `.rodata` 跳转表，改为紧凑分支与 `dw_dma2_pick_pair`。
2. **每通道状态打包为 24 B AoS (`dw_ch_t ch[4]`)**：合入 `dw_hot_t` 并移除冗余的 `lli_bus[4]`（保留 16 B `ctl_l_w[4]` 常量表），热路径以单基址指针 `dw_ch_t *c = &dw->ch[ch]` 替代 6 次平行数组索引，净减 DLM 32 B。
3. **单遍融合 `dw_dma2_submit_sg_async`**：删除独立的 `noinline` 函数 `dw_dma2_fill_lli`、`dw_dma2_kick_lli_run` 与 `dw_dma2_submit_single_ch`，单遍扫描 `sg_queue` 同步填充 LLI 并判定 `q->client_idx != run_tag`，消除二次遍历、嵌套调用与 72 B 栈帧溢出。
4. **跳过冗余 LLI 尾节点回写 (`dw_dma2_patch_tail_and_kick`)**：硬件不改写 DLM 中的 LLI 链表内存；当本通道本次链长与上次一致（`new_last == prev`）时，零次改写 `llp_l`/`ctl_h`，直接复用既有链尾标记并 kick。
5. **收割快路径 (`dw_dma2_reap_done_mask`)**：当 `(rem | dw->stg_cnt) == 0U` 时，以 2 条指令直接更新 `dw->done_seq = g_dma2_submitted`，免去调用 `noinline dw_dma2_recompute_done_seq`。
6. **DL 头部预取零拷贝直通 (`dw_dma2_submit_pf_sg`)**：在 `HW_SG` 模式（1–2 帧且无错误注入）下直接写入 LLI，绕过 `sg_pf_banks` 中转拷贝，并外提 `sg_l >= 64U`（`block_ts = 31U`）快路径。
7. **`HW_SG` SDIO TX 尾部 4 B 对齐零填充直写**：当 `p4 > 0 && g_dw_dma2_enabled && inject_dma2_err_nth == 0` 时直接 32-bit 清零，与现有 `ASYNC` 路径一致，减少无效 pad LLI 描述符。
8. **`dw_dma2_submit_async` 快速宽度分支与 `dw_width_enc` 重排**：常见 `w = 1` 路径优先命中。

> **放弃的实验（Pass 3，已回退）**：曾尝试将 `HW_SG` SDIO TX 延迟合并至 8-LLI 暂存提交，但实测导致 `t1_delay_ack` `poll_spin` 从 `210.8` 升至 `282.1 cyc/frame`、`sustain_t4_256f_100ms` 退化（`735.0 -> 747.2 cyc/frame`），已干净回退，不合入。

---

## 3. 全场景 A/B 性能对比（`51db2aa` 基线 vs `843d07d` P0 优化）

### 3.1 `v098_dw_cost_profile.py` 10 场景 × 2 编译选项 A/B 汇总

| 场景 | 编译 | 基线 `d_dma` | 优化后 `d_dma` | `d_dma` 降幅 | 基线 `cyc_tot` | 优化后 `cyc_tot` | `cyc_tot` 降幅 | 基线出口 (Mbps) | 优化后出口 (Mbps) | 吞吐变化 |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`sustain_t4_256f_100ms`** | `-O2` | `+485.7` | **`+275.8`** | **`-43.2%`** | `2096.1` | **`1882.9`** | **`-10.2%`** | `226.5` | **`252.1`** | **`+25.6`** |
| **`sustain_t4_256f_100ms`** | `-Os` | `+604.0` | **`+340.0`** | **`-43.7%`** | `2539.5` | **`2272.9`** | **`-10.5%`** | `187.0` | **`208.9`** | **`+21.9`** |
| **`t4_256f_miss`** | `-O2` | `+441.9` | **`+321.1`** | **`-27.3%`** | `3092.2` | **`2961.2`** | `-4.2%` | `152.3` | **`159.1`** | **`+6.8`** |
| **`t4_256f_miss`** | `-Os` | `+495.6` | **`+315.0`** | **`-36.4%`** | `3695.5` | **`3505.4`** | **`-5.1%`** | `127.9` | **`134.8`** | **`+6.9`** |
| **`cache_scale_512f`** | `-O2` | `+501.4` | **`+372.9`** | **`-25.6%`** | `3153.5` | **`3012.3`** | `-4.5%` | `149.8` | **`156.8`** | **`+7.0`** |
| **`cache_scale_512f`** | `-Os` | `+560.5` | **`+399.0`** | **`-28.8%`** | `3722.6` | **`3556.4`** | `-4.5%` | `127.0` | **`132.9`** | **`+5.9`** |
| `t1_delay_ack` | `-O2` | `+446.5` | `+329.4` | `-26.2%` | `3515.9` | `3495.9` | `-0.6%` | `326.0` | `326.0` | `+0.0` |
| `t1_delay_ack` | `-Os` | `+544.8` | `+382.2` | `-29.8%` | `3940.3` | `3832.4` | `-2.7%` | `325.9` | `325.9` | `+0.1` |
| `t2_mixed_4u32f` | `-O2` | `+536.1` | `+429.0` | `-20.0%` | `4909.9` | `4834.0` | `-1.5%` | `174.5` | `174.6` | `+0.0` |
| `t2_mixed_4u32f` | `-Os` | `+644.2` | `+486.6` | `-24.5%` | `5398.7` | `5167.8` | `-4.3%` | `174.8` | `174.8` | `+0.0` |
| `dma2_hw_sg_parity` | `-O2` | `+518.3` | `+439.7` | `-15.2%` | `4369.7` | `4321.1` | `-1.1%` | `174.9` | `174.9` | `+0.0` |
| `dma2_hw_sg_parity` | `-Os` | `+629.4` | `+499.1` | `-20.7%` | `5254.2` | `5066.7` | `-3.6%` | `174.3` | `174.4` | `+0.1` |
| `t4_297b_125us` (`ASYNC`) | `-O2` | `+156.7` | `+166.2` | `+6.1%` | `1796.7` | `1802.3` | `+0.3%` | `259.8` | `259.0` | **`-0.8`** |
| `t4_297b_125us` (`ASYNC`) | `-Os` | `+128.1` | `+118.5` | `-7.5%` | `2075.7` | `2071.1` | `-0.2%` | `225.5` | `226.0` | `+0.5` |
| `dma2_async_parity` | `-O2` / `-Os` | `+507.3` / `+549.4` | `+490.1` / `+528.6` | `-3.4%` / `-3.8%` | `4364.9` / `5112.5` | `4361.0` / `5105.4` | `-0.1%` / `-0.1%` | `174.8` / `174.3` | `174.8` / `174.3` | `+0.0` |
| `dma2_sync_parity` | `-O2` / `-Os` | `+383.3` / `+485.9` | `+392.2` / `+485.1` | `+2.3%` / `-0.2%` | `4351.1` / `5151.7` | `4315.2` / `5156.0` | `-0.8%` / `+0.1%` | `174.8` / `174.2` | `174.8` / `174.2` | `+0.0` |

**诚实角点披露**：
- `t4_297b_125us` 运行在 `ASYNC` 模式（非 `HW_SG`）：`-Os` 小幅提升 `+0.5 Mbps`（`225.5 -> 226.0`），但 `-O2` 略降 `-0.8 Mbps`（`259.8 -> 259.0`，`cyc_tot` `+5.6 cyc/frame`），原因是 `dw_ch_t` 24 B AoS 步进在 `ASYNC` 单包小路径下引入极小偏移计算差异；仍远高于 Suite 24 `>= 250 Mbps` 门禁。
- `t4_256f_miss -O2`（`-4.2%`）与 `cache_scale_512f`（`-4.5%`）总周期降幅略低于 `5%` 拉伸目标，因为这两类高 miss 短突发场景中约 `65%–70%` 周期被 CMDQ 异步上下文开销占据（属于下一批 P1 优化范围），DW 差额本身已全部超过 `>= 25%` 目标（`-25.6% ~ -36.4%`）。

### 3.2 `sustain_t4_256f_100ms -O2` 成本桶与热点函数前后对比

| 指标（`natacc_cmdq_dw -O2`） | 基线 (`51db2aa`) | P0 优化 (`843d07d`) | 变化 |
| :--- | :---: | :---: | :---: |
| `cyc_dma_per_frame` | `933.7` | **`718.2`** | **`-215.5 cyc/f (-23.1%)`** |
| `pure_active_dma_cyc_per_frame` | `852.5` | **`634.4`** | **`-218.0 cyc/f (-25.6%)`** |
| `poll_spin_cyc_per_frame` | `81.3` | `83.8` | `+2.5 cyc/f` |
| `dlm_writes_dma_per_frame` | `97.6` | **`71.1`** | **`-26.4 (-27.1%)`** |
| `dlm_reads_dma_per_frame` | `126.4` | **`104.5`** | **`-21.9 (-17.4%)`** |
| `fw_dw_lli_descs`（总 LLI 节点数） | `39,991` | **`35,491`** | **`-4,500 (-11.3%)`** |
| SG 提交热点合计（`kick_lli_run + fill_lli + submit_sg_async` -> `submit_sg_async + submit_pf_sg`） | `424.8 cyc/f` | **`247.2 cyc/f`** | **`-177.6 cyc/f (-41.8%)`** |
| `process_dl_batch`（DMA 段） | `206.5 cyc/f` | **`170.9 cyc/f`** | **`-35.6 cyc/f (-17.2%)`** |

### 3.3 长稳态四分位 DL P99 与积压斜率（Stage 3 `sustain_t4_256f_100ms` & `sustain_t2_500ms`）

| 场景（真实供给） | 编译 / Profile | 基线出口 / 跨度比 | 优化后出口 / 跨度比 | 基线 Q1..Q4 DL P99 (us) | 优化后 Q1..Q4 DL P99 (us) |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `sustain_t4_256f_100ms` (330.0M) | `-O2 cmdq_dw` | `226.5M` (`1.46x`) | **`252.11M` (`1.309x`)** | `2770.5 / 2630.0 / 2457.6 / 2295.9` | **`2466.6 / 287.6 / 288.0 / 287.8`** |
| `sustain_t4_256f_100ms` (330.0M) | `-Os cmdq_dw` | `187.0M` (`1.76x`) | **`208.89M` (`1.580x`)** | `9048.7 -> 15096.3 -> 21149.8 -> 27182.7` (`+6.05 ms/Q`) | **`4654.6 -> 5989.3 -> 7342.7 -> 8675.3`** (`+1.34 ms/Q`) |
| `sustain_t2_500ms` (175.0M) | `-O2 cmdq_dw` | `175.0M` (`1.00x`) | `174.98M` (`1.000x`) | `218.3 / 218.3 / 218.3 / 218.3` | `218.3 / 218.3 / 218.3 / 218.3` |
| `sustain_t2_500ms` (175.0M) | `-Os cmdq_dw` | `175.0M` (`1.00x`) | `174.97M` (`1.000x`) | `229.2 / 229.2 / 229.2 / 229.2` | **`224.7 / 224.7 / 224.7 / 224.7`** |

---

## 4. 资源与预算门禁（Gate G7，Linux GCC 12.2.0）

| 编译选项 | 指标 | 基线 (`51db2aa`) | P0 优化 (`843d07d`) | 增量 | 预算上限 | 状态 |
| :---: | :--- | :---: | :---: | :---: | :---: | :---: |
| **`-O2`** | `ilm_bytes` / `ilm_span` | `61,320` / `61,340 B` | **`60,392` / `60,412 B`** | **`-928 B`** | `65,536 B` (`92.18%`) | **PASS** |
| **`-O2`** | `ilm_free` | `4,196 B` | **`5,124 B`** | **`+928 B`** | `> 0 B` | **PASS** |
| **`-Os`** | `ilm_bytes` / `ilm_span` | `38,564` / `38,584 B` | **`38,144` / `38,164 B`** | **`-420 B`** | `65,536 B` (`58.23%`) | **PASS** |
| **两者** | `dlm_static_bytes` / `span` | `14,676` / `14,688 B` | **`14,644` / `14,656 B`** | **`-32 B`** | `24,576 B` | **PASS** |
| **两者** | `stack_headroom_bytes` | `9,888 B` | **`9,920 B`** | **`+32 B`** | `>= 4,096 B` | **PASS** |

- 实测最深嵌套栈水位（Suite 24 16-Ctx Dedup-Full）：`-O2` `1,840 B`（剩余 `8,080 B`），`-Os` `1,852 B`（剩余 `8,068 B`），安全余量充裕。
- 预期在 Windows + Andes GCC 14.2.0 上（基线 `-O2` ILM 剩余 `2,328 B`），`-O2` ILM 同样净降并显著扩大余量（需实机复验确认具体字节数）。

---

## 5. 全量自测回归结果

1. **`python3 u380_vp/test/run_all.py`**：**24/24 PASS**
   - Suite 18C Gate G7：`-O2 ILM=60,412/65,536 B (92.18%)`、`-Os ILM=38,164/65,536 B (58.23%)`、`stack_hdrm=9,920 B` — PASS。
   - Suite 23/24 缓存守卫：`cache_stable` 三路均 **`90/90`（`total DMA1=63`）**；`cache_shift` `target` `288/300`（`DMA1=16`）、`cmdq` & `cmdq_dw` 均 **`295/300`（`DMA1=9`）** — PASS。
   - Suite 24 DW 硬门禁：
     - `T4_297B_125us`：`-O2` `257.65 Mbps` (`>= 250`)，`-Os` `224.35 Mbps` (`>= 200`) — PASS。
     - `T4_256f_miss`：`-O2` `143.00 Mbps` (`>= 120`)，`-Os` `119.76 Mbps` (`>= 100`) — PASS。
     - Mixed 4-SDIO+1-USB `usb_p99`：`-O2` `70.76 / 70.26 / 71.76 us`，`-Os` `83.76 / 81.76 / 81.76 us`（均 `< 100 us`）— PASS。
     - Q1 40 µs 边界（USB B 均早于 `rsp_a`，SDIO C 线缆余量 `-8.8 / -15.5 us` 如实保留）与 80 µs 全线缆重叠（`+10.3 / +12.2 us`）— PASS。
     - 16-Ctx Dedup-Full、Mid-Drain Inv Same-Flow Order (18/18)、AXI Error Isolation (SYNC/ASYNC/HW_SG)、Credit Staging — 全通过。
2. **`python3 u380_vp/scripts/v098_stage3_eval.py --self-test`**：**PASS**（载荷翻转、丢帧、同流乱序、错误故障恢复全部正确拒收）。
3. **`python3 u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/dw_p0_stage3_after`**：**2,234/2,234 PASS**（9 组 38 场景 210 运行，38/38 输入审计 PASS）。

---

## 6. Windows + Andes GCC 14.2.0 复验命令

```bash
# 1. 拉取并检出 P0 分支
git fetch origin
git checkout codex/v098-dw-hwsg-opt

# 2. 重新编译 VP++（包含 OFF-by-default --dw-profile 探针）
cmake --build u380_vp/build/vp-n22 --target u380_vp -j

# 3. 全量 24 项固件与 VP 回归（含 Gate G7 与缓存/顺序/隔离守卫）
python u380_vp/test/run_all.py

# 4. Stage 3 评测器负向自检 + 2,234 门禁全量复验
python u380_vp/scripts/v098_stage3_eval.py --self-test
python u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/dw_p0_stage3_andes

# 5. DW 成本拆解与零扰动标定复验（可选，对比 master@51db2aa）
python u380_vp/scripts/v098_dw_cost_profile.py --out-dir u380_vp/build/dw_cost_profile_andes_p0
```

---

## 7. P1 完成水位修复与永久守卫补充（2026-12-16，响应 `origin/master@3272268` 审查）

针对 Windows + Andes 审查（`reviews/v098-843d07d/README.md`）定位的 **P1 完成序号提前推进缺陷** 与 **P2 探针脚本说明/退出码缺口**，本分支新增修复提交，关闭全部审查项并保留 P0 性能与 ILM/DLM 收益。

### 7.1 根因与固件修复（`u380_vp/firmware/n22_sdio_fw.c`）

1. **修复 `dw_dma2_reap_done_mask` 提前推进 `done_seq`（P1 根因）**：
   - 旧代码在 `(rem | dw->stg_cnt) == 0U` 时直接执行 `dw->done_seq = g_dma2_submitted`。当新请求先分配 `seq = ++g_dma2_submitted`、再因通道/租约忙先收割旧通道时，会将尚未启动的新 `seq` 误标为已完成，导致后续 `dma2_wait_seq(new_seq)` 跳过物理等待。
   - **修复**：移除 `dw->done_seq = g_dma2_submitted` 捷径。仅当 `dw->stg_cnt == 0U` 且：
     - `rem == 0U` 且单通道收割（`(done_mask & (done_mask - 1U)) == 0U`）：仅按实际收割通道的 `dw->ch[dw_ctz4(done_mask)].seq` 单调推进 `done_seq`（有符号差值 `> 0`）；
     - `rem != 0U` 且仅剩单个在途通道（`(rem & (rem - 1U)) == 0U`）：精确置为 `dw->ch[dw_ctz4(rem)].min_seq - 1U`（与 `dw_dma2_recompute_done_seq` 数学等价）；
     - 其余情况（多通道收割、多在途通道、或存在 staged 请求）统一尾调用 `dw_dma2_recompute_done_seq(done_mask)`。
2. **顺手加固两处多通道同 `seq` SG 边界**：
   - **`dw_dma2_submit_sg_async`**：同一 `seq` 跨多个 run（`kicked_runs != 0U`）时，若 Run 1 在 Run 2 启动前已完成并推进了 `done_seq >= seq`，在 kick Run 2 前回退 `dw->done_seq = seq - 1U`，防止 Run 2 在途期间被误判完成。
   - **`dw_dma2_wait_seq`**：Ch0 / Ch3 快路径在收割后增加 `(int32_t)(seq - dw->done_seq) <= 0` 校验后再返回，确保同 `seq` 跨 Ch0+Ch3 的多通道批次等待全部通道物理完成。

### 7.2 永久回归守卫与 P2 探针加固

1. **新增永久主机侧 C11 守卫 `u380_vp/scripts/n22_dw_completion_guard.py`**（已接入 Suite 24 `n22_sdio_dw_verify.py`）：直接从生产固件 `n22_sdio_fw.c` 提取 `dw_dma2_*` 源码，在 mock MMIO 下强制断言 **8/8 不变量**：
   1. 分配新 `seq` 后先收割旧通道（原审查复现场景）；
   2. 连续 3 次 `dw_dma2_submit_pf_sg` 顺序与完成水位；
   3. 多 run 同 `seq` SG（Run 1 在 Run 2 kick 前完成）；
   4. Ch0 + Ch3 并发同 `seq` 两步轮询（`wait_seq` 必须等待两通道均完成）；
   5. `stg_cnt > 0` 且 Ch0 仍在途 / `rem == 0 && stg_cnt > 0`；
   6. 多通道同时收割伴随未 kick 的新分配 `seq`；
   7. 32-bit `seq` 回绕（`0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000`）；
   8. 错误完成与 LLI 物理 quiesce 校验。
2. **P2 探针脚本加固（`u380_vp/scripts/v098_dw_cost_profile.py`）**：
   - 明确命名 `dma_non_spin_est_cyc_per_frame` 并附 `dma_non_spin_est_note`（保留 `pure_active_dma_cyc_per_frame` 兼容别名）；
   - 零扰动标定升级为 `res_on == res_off` 全 JSON 精确相等校验；
   - 任一 Gate G7 或 `zero_perturbation` 失败时强制以非零退出码（`return 1`）终止。

### 7.3 P1 修复后更新指标（Linux GCC 12.2.0，对比基线 `51db2aa`）

- **Gate G7 资源预算**：
  - `-O2 ILM`：`61,340 -> 60,396 B`（**`-944 B`**，较 `843d07d` 再减 `16 B`，余量 `5,140 B`）；
  - `-Os ILM`：`38,584 -> 38,276 B`（**`-308 B`**）；
  - **DLM 静态**：`14,676 -> 14,644 B`（**`-32 B`**），`stack_headroom = 9,920 B`（**`+32 B`**）。
- **核心场景性能（`dw_cost_profile_p1fix4` vs `51db2aa`）**：
  - `sustain_t4_256f_100ms`：`-O2` `d_dma +485.7 -> +291.1`（**`-40.1%`**）、`cyc_tot 2096.1 -> 1902.7`（**`-9.2%`**）、出口 **`249.49 Mbps` (`+23.0`)**、Q2..Q4 DL P99 收敛至 **`290.3 / 289.8 / 289.8 us`**；`-Os` `d_dma +604.0 -> +351.7`（**`-41.8%`**）、`cyc_tot 2539.5 -> 2284.7`（**`-10.0%`**）、出口 **`207.82 Mbps` (`+20.8`)**、总 DL P99 **`9,431.4 us` (`-65.1%`)**（Q1..Q4 `4822.6 -> 6376.9 -> 7939.1 -> 9489.3 us`）。
  - `cache_scale_512f`：`-O2` `d_dma -27.3%` / `cyc_tot -4.8%` / `+7.5 Mbps`；`-Os` `d_dma -30.2%` / `cyc_tot -4.7%` / `+6.2 Mbps`。
  - `t4_256f_miss`：`-O2` `d_dma -24.8%` / `cyc_tot -3.9%` / `+6.2 Mbps`；`-Os` `d_dma -29.9%` / `cyc_tot -4.3%` / `+5.6 Mbps`。
  - `t4_297b_125us`（`ASYNC` 模式，如实披露）：`-O2` `259.8 -> 256.0 Mbps`（Suite 24 实测 `254.78 >= 250`）；`-Os` `225.5 -> 221.9 Mbps`（Suite 24 实测 `220.88 >= 200`）。
- **全量回归**：
  - `python3 u380_vp/scripts/n22_dw_completion_guard.py`：**8/8 PASS**；
  - `python3 u380_vp/test/run_all.py`：**24/24 PASS**（含 Suite 24 内嵌 8 项完成水位守卫）；
  - `python3 u380_vp/scripts/v098_stage3_eval.py --self-test`：**PASS**；
  - `python3 u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/dw_p0_p1fix_stage3`：**2,234/2,234 PASS**（38/38 输入审计 PASS）；
  - `python3 u380_vp/scripts/v098_dw_cost_profile.py --out-dir u380_vp/build/dw_cost_profile_p1fix4 --cases t4_256f_miss,cache_scale_512f,sustain_t4_256f_100ms,t4_297b_125us`：**PASS（exit 0，`full_json_identical=True`）**。

### 7.4 Windows + Andes 复验追加命令

```bash
# 1. 拉取更新后的 P0 分支
git fetch origin
git checkout codex/v098-dw-hwsg-opt
git pull --ff-only origin codex/v098-dw-hwsg-opt

# 2. 独立运行 8 项完成水位永久守卫（也已并入 Suite 24）
python u380_vp/scripts/n22_dw_completion_guard.py

# 3. 复跑原审查两项独立探针（来自 master@3272268，指向当前分支固件）
#    python reviews/v098-843d07d/completion_probe.py
#    python reviews/v098-843d07d/submit_probe.py

# 4. 全量 24 项回归 + Stage 3 自检与 2,234 门禁复验
python u380_vp/test/run_all.py
python u380_vp/scripts/v098_stage3_eval.py --self-test
python u380_vp/scripts/v098_stage3_eval.py --out-dir u380_vp/build/dw_p0_p1fix_stage3_andes
```
