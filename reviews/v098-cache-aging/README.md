# Cache 有界老化修复与 Windows 验收

2026-12-16。分支 `codex/cache-probation-aging`，直接基于 `master@5b0bacf`。

**原 P1 热点切换停滞已闭环：稳定热点收益保留，新热点恢复到 96%–98.3% 命中。Windows + Andes GCC 14.2.0 标准 24/24 PASS，新增正式 Suite 23/24 守卫也全部 PASS。代码已准备好供复审，本分支尚未合入 master。**

## 改动来源与边界

复用了 Gemini 在 `feat/v098-cache-probation-aging` 的两个独立提交：

| 来源 | 本分支提交 | 内容 |
| --- | --- | --- |
| `3c8a44c` | `91e5377` | 冷插入 ref=0、优先淘汰未引用路，保留稳定热点收益 |
| `b293f65` | `e378b9c` | 每 set 有界冲突老化，解除旧热点长期占位 |
| GPT 补充 | `53da246` | 修正配置宏作用域，限制 aging epoch 为 1..255，补充计数边界单测 |
| GPT 补充 | `31f6869` | 三 profile × 双优化的产品级稳定/切换守卫，接入 Suite 23/24；新增配置编译矩阵 |

Stage 3 评测代码与分支保持独立。本分支没有引入其评测脚本变动。

策略复用现有 `rsvd_pad[set]` 字节记录冲突年龄：当满 set 存在受保护路、需要替换未引用路时，计入一次已准入替换；累计默认 **8 次**后清除保护位并重置年龄。活跃流通过实际命中重新晋升；全路受保护时仍立即降级并替换，空槽填入时重新开始预算。计数器不由同 tag 刷新、拒收的过期填充或其他 set 的访问推进。

这是按**已准入的替换冲突次数**老化，未承诺固定微秒内完成热点切换，也未保证所有负载下均优于原 CLOCK。两份插入实现保持同步，lookup 源码未改。

额外修复的宏问题：原 `NAT_SW_CACHE_AGING_EPOCH` 默认值嵌在 `#ifndef NAT_SW_ELEPHANT_WAYS` 内，显式定义 WAYS 会导致默认 epoch 未定义。现已独立定义，并静态拒绝 0 和 256 等超出字节计数范围的配置，避免溢出后失去老化能力。

## 实际产品 A/B

使用同一个 VP、同一确定性输入，分别加载旧基线与新 ELF；`-O2/-Os`、三 profile 全部校验 DNAT 后的线缆字节、完成数量及 `sim_done/lifecycle_ok`。旧基线 ELF 来自已验收 `825cfb0`，其 firmware/include/src 与本次 `master@5b0bacf` 完全相同。ELF 和 VP 的 SHA-256 见 [metadata](evidence/metadata.json)。

两优化等级得到相同命中与 DMA1 计数：

| 向量 / Profile | 旧 CLOCK | 本次修复 |
| --- | --- | --- |
| 稳定三热点 + 60 条单包流 / target | 28/90 命中，总 DMA1=125 | **90/90，总 DMA1=63** |
| 同上 / cmdq、cmdq_dw | 47/90 命中，总 DMA1=106 | **90/90，总 DMA1=63** |
| 三旧热点退出、三新热点轮转，带其他 set 背景命中 / target | 297/300 命中，热点 DMA1=3 | **288/300（96%），热点 DMA1=12** |
| 同上 / cmdq、cmdq_dw | 297/300 命中，热点 DMA1=3 | **295/300（98.3%），热点 DMA1=5** |

`2140d90` 的 target 在上述带背景切换向量中为 **0/300 命中、热点 DMA1=300**，见[原复审](../v098-2140d90/README.md)。有界老化消除了持续停滞；与原 CLOCK 相比仍多出少量切换期 miss，这是本策略保留稳定热点保护的代价。

不带其他 set 背景命中的切换向量也通过：target 288/300、cmdq/cmdq_dw 295/300。三组 A/B 共 **36 次运行**，全部字节与生命周期检查通过。

证据：[稳定热点](evidence/stable-ab.json)、[带背景热点切换](evidence/shift-background-ab.json)、[无背景热点切换](evidence/shift-plain-ab.json)。

## 回归与资源

| 检查 | 本机结果 |
| --- | --- |
| Windows + Andes GCC 14.2.0，RV32EMAC/ILP32E，200 MHz，strict-align | 标准 **24/24 PASS**，退出 0 |
| 增强后的 Suite 23、Suite 24 正式入口 | 两入口分别退出 0，含全部原守卫与新增缓存向量 |
| 新产品守卫：stable/shift × target/cmdq/cmdq_dw × O2/Os | **12/12 PASS**，stable 要求 90/90 且总 DMA1=63；shift 要求至少 285/300 且热点 DMA1≤15 |
| SETS=8/16/32/64 满 set ref/hand 矩阵，两插入实现 | **256/256 PASS**；各档 native 切换 288 hits / 12 misses |
| C11/C++17 × WAYS=1/2/4/8 × epoch=默认/1/8/255/0/256 | **48/48 PASS**，其中 16 个非法配置均编译拒绝 |
| SSOT 的精确 epoch 边界、跨 set 隔离、same-tag 刷新、过期填充 | PASS，已纳入 Suite 1，显式 WAYS=4 配置也纳入 |
| DW T4_297B_125us | O2 **253.86 Mbps ≥250**；Os **227.04 Mbps ≥200** |
| DW T4_256f_miss | O2 **134.05 Mbps ≥120**；Os **112.42 Mbps ≥100** |
| 稳态 k3_sw_cache_hit | O2 **32.17 cyc**、Os **46.05 cyc**，与旧基线相同 |

“稳态 hit 周期不变”限于该微基准；冷插入后第一次复用会设置 ref，不能据此断言每种命中路径都零增量。

| Gate G7 | master 基线 | 本次 | 增量 |
| --- | --- | --- | --- |
| O2 ILM span | 63,096 B | **63,208 / 65,536 B** | +112 B，剩 **2,328 B** |
| Os ILM span | 38,644 B | **38,712 / 65,536 B** | +68 B |
| DLM 静态 | 14,676 B | 14,676 B | **0 B** |
| stack_headroom | 9,888 B | 9,888 B | 0 B |

ILM 数字包含 span 内 `.data` 装载镜像；独立 `.text` 为 O2 63,188 B / Os 38,692 B。[G7 完整记录](evidence/g7.json)。

标准全量在实现提交 `53da246` 运行；随后 `31f6869` 仅增加测试与配置复现脚本，并完整复跑增强后的 Suite 23/24。两者产品固件与模型完全相同。结果日志：[全量 24](evidence/standard-24.log)、[Suite 23](evidence/suite23-expanded.log)、[Suite 24](evidence/suite24-expanded.log)、[产品守卫](evidence/product-guards.json)、[native](evidence/native-probe.json)、[配置矩阵](evidence/config-probe.json)。仓库仅保存文本证据，不包含 ELF 或大 trace。

## Gemini 接手入口与复跑

从 `codex/cache-probation-aging` 开始，先读本文件，再看 `53da246` 的配置边界与 `31f6869` 的 `test_cache_protection_and_shift()`。这两项是对 Gemini `b293f65` 的补充；后续缓存调整应同时维持稳定热点与热点切换门禁，比较两份插入实现，并继续核对 Andes O2 ILM span。

```powershell
git fetch origin
git switch --track origin/codex/cache-probation-aging
python u380_vp/test/run_all.py

# 配置编译边界，需 host gcc / g++ 在 PATH
python reviews/v098-cache-aging/config_probe.py --repo-root . --out-dir u380_vp/build/cache-config

# 现有独立实现矩阵与切换复现
python reviews/v098-2140d90/clock_probe.py --repo-root . --out-dir u380_vp/build/cache-native
```

产品快速复跑可分别运行 `u380_vp/scripts/n22_sdio_cmdq_verify.py` 和 `u380_vp/scripts/n22_sdio_dw_verify.py`；两者默认覆盖双优化。独立旧/新 ELF A/B 使用 `reviews/v098-2140d90/cache_policy_ab.py` 的 `--base-artifacts` / `--new-artifacts` 参数，稳定向量 `--pattern stable`，切换向量 `--pattern shift --background-hits 3`。
