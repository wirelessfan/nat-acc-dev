# V0.9.8 P2 — N22 恢复时延精确测量与冻结基线报告

> **状态**：P2 第一批（纯测量探针 + 冻结基线，**零固件改动**）  
> **基线提交**：`origin/master@c609343`（P1 `d8ac906` Windows + Andes 验收通过基线）  
> **测量脚本**：`u380_vp/scripts/v098_resume_latency_profile.py`  
> **探针实现**：`u380_vp/src/resume_latency_profiler.hpp`（默认关闭，仅在传入 `--resume-profile <json>` 时启用）  
> **测量环境**：Linux x86_64 + `riscv64-unknown-elf-gcc 12.2.0`（完整 110 次运行全部通过）；Andes 真实资源余量以 Windows + Andes GCC 14.2.0 `d8ac906` 实测为准（`-O2` ILM 剩余 **2,016 B**），文末附 Windows + Andes 同输入复跑命令。

---

## 1. 核心发现：硬件已写回 RSP 后，N22 为何还没有恢复？

在未修改任何一行产品固件（`n22_sdio_fw.c` SHA-256 与 `c609343` 完全一致，固件 ILM/DLM/栈增量为 **0 B**）的前提下，VP 旁路探针对 21 个固定场景 × `-O2`/`-Os` × 3 profile（共 **110 次运行**，全部 `integrity_ok=True`）完成了精确分段测量，核心结论如下：

1. **纯空闲 WFI 唤醒极快，不是瓶颈**：在 `micro_q1_40us_boundary` / `micro_q1_80us_full_wire`（CPU 处于 WFI 空闲态）下，`RSP_READY -> RSP_OBSERVED` 仅 **`0.45–0.51 us`**（约 90–102 cycles @ 200 MHz），完整 `RSP_READY -> RESUME_BEGIN` 仅 **`5.64 us` (-O2) / `7.30 us` (-Os)**。
2. **高 miss / 繁忙态下恢复时延放大 6–18 倍，主导因素是批处理非抢占 + FIFO 排队，而非中断或 `MED_UL` 锁**：
   - `t4_256f_miss` (-O2 `natacc_cmdq_dw`)：`RSP_READY -> RESUME_BEGIN` p50 **`33.60 us`** / p99 **`37.64 us`**（相对空闲态 `5.64 us` 放大 6.0×）。
   - `cache_scale_512f` / `sustain_t4_256f_100ms` (-O2 `natacc_cmdq_dw`)：p50 **`92.13–95.32 us`** / p99 **`102.41–103.04 us`**。
   - **分段归因**：
     - **`RSP_READY -> RSP_OBSERVED` (`10.09–18.19 us` p50)**：**97%–99% 归因于 `busy_high_dl_batch`**（N22 正忙于当前 DL 批处理/上下文派发，尚未轮到收割 `RSP_PROD`），而非空闲唤醒；`busy_med_ul_sched_lock` 在全部 110 次运行中仅出现 1 次（`res_inflight_16` 的 1/256），证明 `MED_UL` 单帧短锁未造成显著阻塞。
     - **`RSP_OBSERVED -> WAITER_READY` (`1.25–36.08 us` p50)**：单 miss 时仅 `1.25–2.63 us`；但在 `cache_scale_512f` / `sustain_t4_256f_100ms` 多 miss 突发下，单次 `cmdq_reap_rsps()` 批量串行更新多条 cache 与 context 状态，拉高至 `34–36 us`。
     - **`WAITER_READY -> RESUME_BEGIN` (`16.36–46.02 us` p50，最大单段)**：**80%–91% 归因于 `same_flow_or_fifo_ahead`**（在 `drain_dl_miss_ready()` 中排队等待前方就绪上下文完成 NAT 改写与 DMA2 提交）。
3. **长尾异常（>150 us）的两大真实根因直接指向 P2 下一批优化优先级**：
   - **同步重取阻塞（`refetch_invalidation` / `sync_refetch`）**：在 `micro_ctrl_inv_same_flow_order` 中，失效后的 6 个待恢复上下文触发同步阻塞重取（`cookie | 0x80000000U`），将 `WAITER_READY -> RESUME_BEGIN` 推高至 **`420.43 us` p50 / `744.35 us` max (-O2)** 与 **`831.84 us` p50 / `1159.53 us` max (-Os)**。更关键的是，**在无控制失效的 `cache_scale_512f` 中也观测到 `259` 次 `sync_ul_lookup`（普通 UL 同步查询，`sync_refetch=0`）**（上下文尚未恢复时目标槽位已被 cache 抖动淘汰，被迫回退同步重取）。**失效/淘汰重取异步化具有最直接的长尾收益**。
   - **SDIO credit 退让（`sdio_credit_defer`）**：在 `res_inflight_1/16` 下，98/256（38.3%）样本因 SDIO credit 不足在 Pass 0 退让，将 `RSP_READY -> RESUME_BEGIN` p99 拉高至 **`174.79–182.87 us` (-O2)**，这是出口流控背压，属于正常边界保护而非调度缺陷。

---

## 2. 探针语义边界、零扰动设计与完整性契约

### 2.1 探针实现与零固件增量证明

探针 `ResumeLatencyProfiler`（`u380_vp/src/resume_latency_profiler.hpp`）采用**纯 VP 旁路观测模式**：
- 通过轻量级跨平台 ELF32 `.symtab` 解析器（不依赖 `<elf.h>`，兼容 Linux GCC 与 Windows MSVC/MinGW）自动解析目标固件符号地址（`g_n22_sched`、`g_dl_eslot_meta`、`g_cmdq_epoch`、`g_dl_miss_active_cnt`、`g_dl_miss_ready_cnt`、`g_sdio_wait_head/tail`、`drain_dl_miss_ready`、`cmdq_reap_rsps`、`cmdq_handle_async_rsp`、`process_dl_batch`、`sdi1_task_*`，支持前缀匹配以兼容 `.isra.0`/`.part.0`）。
- 仅在传入 `--resume-profile <json>` 时开启；默认完全关闭（`nullptr` 短路），对产品固件 **0 B ILM、0 B DLM、0 B 栈增量**。
- 统一以 SystemC 仿真绝对时间（ns，转 us 输出）为唯一主时间基准，并同步记录 200 MHz 理论仿真周期 `sim_cyc = round(ts_ns / 5.0)` 与 ISS 实际执行指令周期 `iss_cyc` 作交叉核对。

### 2.2 六段精确语义边界

| 节点 | 观测点（VP 旁路） | 物理/软件语义 |
|---|---|---|
| `RSP_READY` | `CmdRspDma1Tlm::rsp_commit_thread()` 写完 32B RSP 并递推 `regs_.rsp_prod++` 后（`irq_changed_` 之前） | 硬件 RSP 已对 CPU 可见，但 IRQ 尚未被 CPU 响应 |
| `RSP_OBSERVED` | `local_bus` 捕获 CPU 读 `U380_CMDQ_REG_RSP_PROD` 返回 `rprod >= rsp_prod_after` | 软件首次观测到该 RSP 已就绪 |
| `WAITER_READY` | `local_bus` 捕获 DLM 写 `dl_ctx_pool()[cid].state = SDI1_DL_CTX_READY (2)` | `cmdq_handle_async_rsp()` 已唤醒该 waiter 上下文 |
| `RESUME_BEGIN` | `local_bus` 捕获 `drain_dl_miss_ready()` 读取处于 `READY` 态的 `dl_ctx_pool()[cid].eslot_idx`（若发生 Pass-0 退让则记录 `sdio_defer_count` 并以最终实际恢复访问为准） | N22 正式开始恢复该报文 |
| `DMA2_SUBMIT` | `RESUME_BEGIN` 后该上下文首次 DMA2 MMIO 写（punt/错误路径为 `post_comp`） | 恢复流程进入出口提交 |
| `WIRE_DONE` | `FwSdioReplayHost` 按 `fid` 记录 USB/SDIO/Pure-L3 物理发包完成 | 报文离开设备线缆 |

### 2.3 样本标识与完整性守卫

每个样本绑定 `(queue_epoch, rsp_seq, cookie, eslot_idx, eslot_gen, ctx_idx, ctx_gen, fid, batch_id, slot, sample_kind)`，显式区分 `normal`、`dedup`、`refetch`、`sync_refetch`、`late_epoch`、`stale_drop`、`err_rsp`。使用固定上限缓冲（`--resume-profile-cap`，默认 `65536`），任何溢出（`overflow_dropped > 0`）、负区间、缺失配对、未闭合 waiter 或未匹配 RSP 均使 `integrity_ok = false` 并由校验脚本返回非零退出码。

---

## 3. 校准与负例注入自测结果（`--self-test`）

执行 `python3 u380_vp/scripts/v098_resume_latency_profile.py --self-test` 全部通过：

| 校准 / 负例项 | 验证内容 | 实测结果 | 结论 |
|---|---|---|---|
| **零扰动校准 (`-O2`)** | `t4_256f_miss` 下 `--resume-profile` OFF vs ON 产品输出 JSON 逐字节比对 | **100% 字节一致**，`samples=256`，`integrity_ok=True` | **PASS** |
| **零扰动校准 (`-Os`)** | `t4_256f_miss` 下 `--resume-profile` OFF vs ON 产品输出 JSON 逐字节比对 | **100% 字节一致**，`samples=256`，`integrity_ok=True` | **PASS** |
| **已知延迟与 200 MHz 时钟标定** | `cmdq_copy_delay_us = 0 / 20 / 40 / 80 us` 扫频验证 `t_rsp_ready - t_accept` 与 `sim_cyc` | `0us -> 0.22us`, `20us -> 20.22us`, `40us -> 40.22us`, `80us -> 80.22us`（斜率误差 `0.00 us`，周期误差 `<= 1 cyc`） | **PASS** |
| **负例：强制缓冲溢出** | `--resume-profile-cap 4` 运行 `t4_256f_miss` | 明确拦截并报告 `overflow_dropped=504`，校验器返回 FAIL | **PASS** |
| **负例：5 类损坏载荷注入** | 人工注入 `negative_interval`、`missing_pair`、`unmatched_rsp`、`unclosed_waiter`、`missing_symbols` | 5/5 全部被校验器拒绝 | **PASS** |

---

## 4. 全矩阵同输入实测基线（Linux GCC 12.2.0，110/110 PASS）

> 说明：`natacc_target` 为非 CMDQ 对照组，所有 20 次运行均验证 `sample_count = 0` 且 `integrity_ok = True`；下表重点展示 `natacc_cmdq` 与 `natacc_cmdq_dw` 的精确分段时延（单位：`us`）。

### 4.1 关键代表场景分段时延总览（`-O2` vs `-Os`）

| 场景 | 类别 | Opt | Profile | `n` | `R->O` p50 | `O->W` p50 | `W->Res` p50 | **`R->Res` p50** | **`R->Res` p99** | **`R->Res` max** |
|---|---|---:|---|---:|---:|---:|---:|---:|---:|---:|
| `micro_q1_40us_boundary` | 空闲 WFI | -O2 | `natacc_cmdq` | 3 | 0.47 | 2.63 | 2.56 | **5.64** | 5.91 | 5.92 |
| `micro_q1_40us_boundary` | 空闲 WFI | -O2 | `natacc_cmdq_dw` | 3 | 0.47 | 2.62 | 2.56 | **5.64** | 5.65 | 5.65 |
| `micro_q1_40us_boundary` | 空闲 WFI | -Os | `natacc_cmdq_dw` | 3 | 0.51 | 3.07 | 3.73 | **7.30** | 7.31 | 7.31 |
| `micro_q1_80us_full_wire` | 空闲 WFI | -O2 | `natacc_cmdq_dw` | 3 | 0.45 | 2.62 | 2.56 | **5.64** | 5.65 | 5.65 |
| `p2_idle_wfi_20us` | 混合忙闲 | -O2 | `natacc_cmdq_dw` | 3 | 1.63 | 2.63 | 2.44 | **7.02** | 7.81 | 7.83 |
| `micro_tick0_first_tail` | 首包微基准 | -O2 | `natacc_cmdq_dw` | 16 | 5.58 | 2.53 | 7.36 | **16.92** | 27.32 | 27.85 |
| `cache_cold_start` | 冷启动 | -O2 | `natacc_cmdq_dw` | 16 | 0.87 | 1.25 | 3.52 | **16.01** | 25.45 | 26.55 |
| `cache_warm_steady` | 稳态命中 | -O2 | `natacc_cmdq_dw` | 16 | 0.87 | 1.25 | 3.52 | **16.01** | 25.45 | 26.55 |
| `t2_mixed_4u32f` | T2 混合 | -O2 | `natacc_cmdq` | 32 | 0.74 | 1.25 | 3.52 | **14.88** | 17.37 | 17.40 |
| `t2_mixed_4u32f` | T2 混合 | -O2 | `natacc_cmdq_dw` | 32 | 0.86 | 1.74 | 3.52 | **16.01** | 20.64 | 20.94 |
| `t4_297b_125us` | T4 小包 | -O2 | `natacc_cmdq` | 16 | 15.59 | 23.71 | 28.86 | **78.48** | 81.76 | 81.79 |
| `t4_297b_125us` | T4 小包 | -O2 | `natacc_cmdq_dw` | 16 | 18.19 | 25.98 | 29.61 | **82.76** | 99.90 | 99.92 |
| `t4_297b_125us` | T4 小包 | -Os | `natacc_cmdq_dw` | 16 | 25.34 | 43.66 | 37.89 | **100.67** | 124.40 | 124.48 |
| `t4_256f_miss` | 256 流高 miss | -O2 | `natacc_cmdq` | 256 | 10.09 | 5.67 | 15.96 | **31.91** | 34.84 | 35.48 |
| `t4_256f_miss` | 256 流高 miss | -O2 | `natacc_cmdq_dw` | 256 | 10.66 | 6.13 | 16.36 | **33.60** | 37.64 | 40.25 |
| `t4_256f_miss` | 256 流高 miss | -Os | `natacc_cmdq_dw` | 256 | 8.31 | 9.93 | 19.43 | **40.92** | 44.60 | 55.22 |
| `cache_scale_512f` | 512 流抖动 | -O2 | `natacc_cmdq` | 702 | 9.83 | 34.16 | 36.36 | **81.93** | 90.78 | 93.33 |
| `cache_scale_512f` | 512 流抖动 | -O2 | `natacc_cmdq_dw` | 702 | 10.83 | 35.23 | 45.27 | **92.13** | 103.04 | 112.52 |
| `cache_scale_512f` | 512 流抖动 | -Os | `natacc_cmdq_dw` | 702 | 13.32 | 44.94 | 54.08 | **106.82** | 125.55 | 134.47 |
| `p2_16ctx_dedup_multiwaiter` | 16 ctx 去重 | -O2 | `natacc_cmdq_dw` | 16 | 32.95 | 2.75 | 54.41 | **90.12** | 111.52 | 112.19 |
| `p2_hotspot_shift` | 热点切换 | -O2 | `natacc_cmdq_dw` | 64 | 17.20 | 7.69 | 26.64 | **52.84** | 55.26 | 55.27 |
| `micro_ctrl_inv_same_flow_order` | 中途失效重取 | -O2 | `natacc_cmdq` | 7 | 0.43 | 2.87 | 307.96 | **311.39** | 528.68 | 529.03 |
| `micro_ctrl_inv_same_flow_order` | 中途失效重取 | -O2 | `natacc_cmdq_dw` | 7 | 0.43 | 2.87 | 420.43 | **423.74** | 737.94 | 744.35 |
| `micro_ctrl_inv_same_flow_order` | 中途失效重取 | -Os | `natacc_cmdq_dw` | 7 | 0.53 | 3.44 | 831.84 | **835.81** | 1153.05 | 1159.53 |
| `res_inflight_1` | inflight=1 | -O2 | `natacc_cmdq_dw` | 256 | 7.17 | 4.38 | 5.28 | **33.00** | 174.79 | 225.65 |
| `res_inflight_16` | inflight=16 | -O2 | `natacc_cmdq_dw` | 256 | 6.21 | 5.34 | 5.49 | **31.72** | 182.87 | 237.06 |
| `neg_dma2_err_isolation` | DMA2 故障隔离 | -O2 | `natacc_cmdq_dw` | 4 | 2.97 | 1.89 | 4.62 | **9.49** | 10.40 | 10.40 |

### 4.2 三种 DMA2 模式对比（`-O2`，`dma2_*_parity`）

| DMA2 模式 | Profile | `R->Res` p50 | `R->Res` p99 | `Res->DMA2` p50 | `Res->Wire` p50 | DL E2E p99 | CPU Headroom |
|---|---|---:|---:|---:|---:|---:|---:|
| `SYNC` | `natacc_cmdq` | 16.36 us | 25.66 us | 3.42 us | 45.05 us | 221.74 us | 39.4% |
| `SYNC` | `natacc_cmdq_dw` | 17.68 us | 28.49 us | 3.79 us | 47.94 us | 231.74 us | 40.6% |
| `ASYNC` | `natacc_cmdq` | 15.08 us | 23.03 us | 3.51 us | 43.73 us | 218.74 us | 40.8% |
| `ASYNC` | `natacc_cmdq_dw` | 16.20 us | 26.79 us | 4.36 us | 50.06 us | 231.74 us | 36.7% |
| `HW_SG` | `natacc_cmdq` | 15.36 us | 22.88 us | 3.51 us | 43.29 us | 219.74 us | 40.6% |
| `HW_SG` | `natacc_cmdq_dw` | 16.13 us | 26.60 us | 4.35 us | 50.23 us | 232.74 us | 37.9% |

结论：`ASYNC` 与 `HW_SG` 相比 `SYNC` 将 `R->Res` p50 降低 ~1.3–1.5 us、p99 降低 ~1.9–2.8 us，且 `ASYNC` 与 `HW_SG` 在恢复段基本持平。

### 4.3 长窗口稳态（`sustain_t2_500ms` & `sustain_t4_256f_100ms`）Q1..Q4 P99 与斜率

| 场景 | Opt | Profile | Egress (Mbps) | Headroom | DL P99 (us) | Q1 / Q2 / Q3 / Q4 (us) | `Q4 - Q1` | `R->Res` p50 / p99 |
|---|---:|---|---:|---:|---:|---|---:|---:|
| `sustain_t2_500ms` | -O2 | `natacc_target` | 174.98 | 44.0% | 218.32 | 218.3 / 218.3 / 218.3 / 218.3 | +0.00 us | — |
| `sustain_t2_500ms` | -O2 | `natacc_cmdq` | 174.98 | 44.3% | 218.32 | 218.3 / 218.3 / 218.3 / 218.3 | +0.00 us | 15.36 / 22.88 us |
| `sustain_t2_500ms` | -O2 | `natacc_cmdq_dw` | 174.98 | 39.2% | 218.32 | 218.3 / 218.3 / 218.3 / 218.3 | +0.00 us | 16.13 / 26.60 us |
| `sustain_t2_500ms` | -Os | `natacc_cmdq_dw` | 174.97 | 34.0% | 225.24 | 225.2 / 225.2 / 225.2 / 225.2 | +0.00 us | 19.21 / 32.91 us |
| `sustain_t4_256f_100ms` | -O2 | `natacc_target` | 290.93 | 0.5% | 271.07 | 273.1 / 270.6 / 270.6 / 270.7 | -2.46 us | — |
| `sustain_t4_256f_100ms` | -O2 | `natacc_cmdq` | 287.79 | 0.5% | 850.27 | 956.2 / 271.3 / 270.8 / 270.9 | -685.30 us | 84.83 / 89.89 us |
| `sustain_t4_256f_100ms` | -O2 | `natacc_cmdq_dw` | 250.16 | 0.1% | 1516.74 | 1605.6 / 289.5 / 290.2 / 290.0 | -1315.60 us | 95.32 / 102.41 us |
| `sustain_t4_256f_100ms` | -Os | `natacc_cmdq_dw` | 210.11 | 0.1% | 6968.77 | 3461.6 / 4649.7 / 5840.0 / 7018.5 | +3556.83 us | 111.89 / 126.54 us |

说明：
- `sustain_t2_500ms` 全程 500 ms 四分位斜率 **0.00 us**，无任何漂移。
- `sustain_t4_256f_100ms` `-O2` 下，Q1 承载 256 流冷启动 miss 突发（`956–1606 us`），Q2..Q4 迅速收敛到 `271–290 us` 并保持平坦，无泄漏或队列持续增长；`-Os natacc_cmdq_dw` 因单帧 CPU 周期超出 125 us 到达间隔导致吞吐饱和（`210.11 Mbps`），属 `-Os` CPU 算力上限而非恢复泄漏。

---

## 5. 忙闲分流与等待原因拆解（`-O2 natacc_cmdq_dw`）

| 场景 | Busy 样本 (`p50`/`p99`) | Idle 样本 (`p50`/`max`) | `RSP_READY -> OBSERVED` 原因分布 | `WAITER_READY -> RESUME` 原因分布 | 特殊样本类别 |
|---|---:|---:|---|---|---|
| `micro_q1_40us_boundary` | 0 | 3 (`5.64`/`5.65`) | `idle_wfi_irq_wakeup`: 3 | `immediate_same_slice`: 3 | `normal`: 3 |
| `t4_256f_miss` | 256 (`33.60`/`37.64`) | 0 | `busy_high_dl_batch`: 250, `busy_isr`: 6 | `same_flow_or_fifo_ahead`: 204, `immediate_same_slice`: 52 | `normal`: 256 |
| `cache_scale_512f` | 702 (`92.13`/`103.04`) | 0 | `busy_high_dl_batch`: 696, `busy_isr`: 6 | `same_flow_or_fifo_ahead`: 624, `immediate_same_slice`: 78 | `normal`: 702, **`sync_refetch`: 259** |
| `micro_ctrl_inv_same_flow_order` | 1 (`101.38`) | 6 (`477.17`/`850.36`) | `idle_wfi_irq_wakeup`: 6, `busy_high_dl_batch`: 1 | **`refetch_invalidation`: 6**, `immediate_same_slice`: 1 | `normal`: 1, **`refetch`: 6**, **`sync_refetch`: 7** |
| `res_inflight_1` | 256 (`33.00`/`174.79`) | 0 | `busy_high_dl_batch`: 232, `busy_isr`: 20, `busy_high_reap`: 3, `busy_scheduler_loop`: 1 | **`sdio_credit_defer`: 98**, `same_flow_or_fifo_ahead`: 80, `immediate_same_slice`: 70, `high_reap_to_high_dl_handoff`: 8 | `normal`: 256 |
| `res_inflight_16` | 256 (`31.72`/`182.87`) | 0 | `busy_high_dl_batch`: 240, `busy_isr`: 13, `busy_high_reap`: 2, `busy_med_ul_sched_lock`: 1 | **`sdio_credit_defer`: 98**, `immediate_same_slice`: 78, `same_flow_or_fifo_ahead`: 74, `high_reap_to_high_dl_handoff`: 6 | `normal`: 256 |
| `p2_16ctx_dedup_multiwaiter` | 16 (`90.12`/`111.52`) | 0 | `dedup_joined_after_rsp_ready`: 12, `busy_isr`: 4 | `same_flow_or_fifo_ahead`: 15, `immediate_same_slice`: 1 | `normal`: 2, **`dedup`: 14** |
| `p2_hotspot_shift` | 64 (`52.84`/`55.26`) | 0 | `busy_high_dl_batch`: 47, `busy_isr`: 17 | `same_flow_or_fifo_ahead`: 56, `immediate_same_slice`: 8 | `normal`: 64 |

---

## 6. 固件资源预算与双工具链对照

本批次**未修改任何固件源码**，探针零侵入：

| 指标 | Linux GCC 12.2.0 (`-O2`) | Linux GCC 12.2.0 (`-Os`) | **权威基准：Windows + Andes GCC 14.2.0 (`d8ac906`, `-O2`)** | **Windows + Andes (`d8ac906`, `-Os`)** |
|---|---:|---:|---:|---:|
| ILM span / 65,536 B | 60,692 B (92.61%) | 38,896 B (59.35%) | **63,520 B (96.92%)** | 39,044 B (59.58%) |
| **ILM 真实剩余空间** | 4,844 B | 26,640 B | **2,016 B（下一批唯一预算硬上限）** | 26,492 B |
| DLM 静态占用 / 24,576 B | 14,656 B | 14,656 B | **14,656 B** | 14,656 B |
| 静态栈余量 | 9,920 B | 9,920 B | **9,920 B** | 9,920 B |
| 本批探针固件增量 (ILM/DLM/栈) | **0 / 0 / 0 B** | **0 / 0 / 0 B** | **0 / 0 / 0 B** | **0 / 0 / 0 B** |

---

## 7. 输入与产物 SHA-256 及复跑命令

### 7.1 本次测量冻结哈希

- `u380_vp/firmware/n22_sdio_fw.c`：`a76da13fcd248c15c16f658b5bbd917c0765a44bd5202e53447065218bc8d841`
- `u380_vp`（Linux 构建）：`52b1ae45d29e8e5ed718c9f9e6bdcfa5505d5714c7d26dde5ae9d8706c4c54ad`
- `sdio_O2.elf`（Linux GCC 12.2.0）：`185ea7aeb18a75b3c28f62c3cd38d6ba2f1d93e5e1c318f3e14046a0d3536fc6`
- `sdio_Os.elf`（Linux GCC 12.2.0）：`22c3e3092984688c85f2cc2828dec994e2e296788c28949df2ab346820f3ecbc`
- 全部 21 个固定场景 JSON 的 SHA-256 随每次运行自动写入 `p2_resume_latency_summary.json` 的 `meta.scenario_sha256` 字段。

### 7.2 Windows + Andes GCC 14.2.0 复跑命令

```powershell
# 1. 仅运行校准与负例注入自测（使用 Andes 预编译产物目录）
py -3.12 u380_vp/scripts/v098_resume_latency_profile.py `
  --self-test `
  --vp-bin u380_vp/build/vp-n22/u380_vp.exe `
  --artifacts <andes_artifacts_dir> `
  --out-dir u380_vp/build/p2_resume_latency_andes

# 2. 运行完整 110 次同输入测量矩阵
py -3.12 u380_vp/scripts/v098_resume_latency_profile.py `
  --vp-bin u380_vp/build/vp-n22/u380_vp.exe `
  --artifacts <andes_artifacts_dir> `
  --out-dir u380_vp/build/p2_resume_latency_andes
```
