# 2140d90 缓存优化Windows复审：收益成立，热点切换仍有1项P1

2026-12-16。固定目标 **`2140d90fb3c3d94b6d7db455e13e111d2f8e3339`**，仅审查该提交3文件缓存差异；父提交1e38165的Stage3评测问题仍由独立验收分支处理。Windows + Andes GCC14.2.0，RV32EMAC/ILP32E，200 MHz，标准strict-align，独立检出原始源码。

**标准24/24 PASS，稳定大象流抗老鼠流收益已由独立A/B确认，Andes资源与稳态命中微基准通过；新增热点切换测试发现1项P1适应性回退，建议暂缓合入并补有界老化/准入逃生。** 本轮未发现新的坏包、失效误转或引用泄漏；该P1是缓存性能策略回退，不是数据损坏。

按用户“验收后再决定合入节奏”，本轮只上库审查材料，未合并或拣选缓存代码。

## 1. 已通过的验证

| 检查 | 本机Windows结果 |
| --- | --- |
| `python test/run_all.py` | **24/24 PASS，进程退出0**，含O2/Os及原Q1、顺序、mixed、故障门禁 |
| 新SSOT用例 | SETS=8/16/32/64全部通过 |
| 两份插入实现的满set矩阵 | 每个SETS下ref_mask0..15 × clock_hand0..3，共64项；4档共**256项PASS** |
| DLM/ABI | header结构与共享ABI未改；产品ELF DLM静态增量0 B，stack_headroom9888 B保持 |
| lookup源码 | 未修改；稳态hit微基准前后相同 |
| diff --check | PASS |

满set矩阵从被测固件直接提取sw_cache_insert、同时调用头文件nat_sw_cache_insert，以“从hand起首个ref0、全ref1时统一降级”的独立预期检查victim、ref、hand；没有将另一个实现直接当唯一oracle。[clock_probe.py](clock_probe.py)、[矩阵与热点切换native结果](evidence/native_probe.json)。

### Andes ILM和命中周期

| 项目 | 旧已验收基线 | 2140d90 | 增量 |
| --- | --- | --- | --- |
| O2 ILM span | 63096 B | **63160 B /65536 B** | **+64 B**，剩2376 B |
| Os ILM span | 38644 B | **38656 B /65536 B** | **+12 B**，剩26880 B |
| DLM静态 | 14676 B | 14676 B | **0 B** |
| O2 k3_sw_cache_hit（VP） | 32.17 cyc | 32.17 cyc | 0 |
| Os k3_sw_cache_hit（VP） | 46.05 cyc | 46.05 cyc | 0 |

对照为此前已验收825cfb0 ELF；已核对其firmware/include/src与1e38165/c55483c在缓存补丁之前相同。源路径固定、工具链参数相同，ELF与VP哈希见[metadata](evidence/metadata.json)。G7同时保存text与span，预算剩余按span计算：[O2](evidence/g7_O2.json)、[Os](evidence/g7_Os.json)。

“零hit路径源码改动/稳态hit周期不增”成立；冷插入后第一次真正hit现在需要把ref从0置1，动态访存行为不能由稳态微基准推成任何首次复用都0额外周期。

## 2. 正向收益：稳定三大象流抗60条单包流，独立A/B通过

[cache_policy_ab.py](cache_policy_ab.py)使用相同scenario、同实际VP、分别加载旧/新ELF。3条同set大象流idx=0/64/128，先插入与hit预热晋升，再执行30批，每批3条大象流+2条新单包流，共60条老鼠流。每包297 B，载荷含独立序号，全部输出按独立DNAT字节预期校验。

O2和Os结果一致：

| Profile | 旧大象命中 | 新大象命中 | 旧总DMA1 | 新总DMA1 |
| --- | --- | --- | --- | --- |
| target | 28/90（31.1%） | **90/90（100%）** | 125 | **63** |
| cmdq | 47/90（52.2%） | **90/90（100%）** | 106 | **63** |
| cmdq_dw | 47/90（52.2%） | **90/90（100%）** | 106 | **63** |

新总DMA1=初始3条冷流+60条单包流，符合该向量理论下界。三profile×两优化×旧新，共12运行全部字节、计数、sim_done/lifecycle正确，正向脚本退出0。[稳定热点结果](evidence/stable_ab.json)。这支持本优化对已晋升且持续活跃大象流的收益。

## 3. P1-1：旧大象ref不衰减，新热点可长期挤在唯一试用槽

位置：[头文件满set替换:486](https://github.com/wirelessfan/nat-acc-dev/blob/2140d90/u380_vp/include/nat_dataplane_spec_v06_3.h#L486)、[产品sw_cache_insert:2071](https://github.com/wirelessfan/nat-acc-dev/blob/2140d90/u380_vp/firmware/n22_sdio_fw.c#L2071)。

非破坏扫描保留ref1，且只有所有4路都ref1时才清零；只要3条旧热点留下ref1、剩下一路不断以ref0冷插入，这3条旧流即使再也没有被访问，也不会因冲突访问而降级。3条新热点轮转时，每条在下次访问前已被另两条新热点替换，无法靠真实hit晋升。

### 3.1 头文件最小复现：集合有容量但新工作集无法适应

[phase_shift.c](phase_shift.c)：

1. 3条旧流同set，插入后各hit一次使其ref=1。
2. 停止访问旧流，无表项失效；改为3条不同的新热点循环100轮。
3. 新工作集只有3条，小于4-way容量。

结果：旧策略新热点297 hit /3 miss；新策略 **0 hit /300 miss**，三条旧流仍全部resident、ref_mask=7。SETS=8/16/32/64均复现，native负向脚本退出1。头文件本身没有全局thrash旁路，继续同一序列也不会触发all-ref1降级分支；需要外部失效或额外准入/老化事件才有机会退出。

### 3.2 产品固件复现：无故障/无失效，背景命中抑制全局thrash逃生

真实RV32EMAC场景使用同一产品ELF的三路profile：

- 3条旧热点idx0/64/128预热后停止访问。
- 新热点idx192/256/320仍在同一个set，循环100批，每批各访问1次。
- 另一个set的流idx1每批访问3次，作为正常命中业务；全局miss率约50%，不会将该局部set冲突可靠识别成全局>=75% miss的thrash。
- 每批6帧，单包297 B、200 µs批间隔、1000 µs tick；没有DMA注入、没有flow_evict或full_cache_inv。旧流NAT entry合法存活，只是工作集已切换。

相同输入、相同VP、旧新ELF，O2/Os均为：

| Profile | 旧新热点hit | 新策略热点hit | 旧热点阶段DMA1 | 新策略热点阶段DMA1 |
| --- | --- | --- | --- | --- |
| **natacc_target** | **297/300（99%）** | **0/300（0%）** | **3** | **300** |
| natacc_cmdq | 297/300（99%） | 295/300（98.3%） | 3 | 5 |
| natacc_cmdq_dw | 297/300（99%） | 295/300（98.3%） | 3 | 5 |

所有12个运行均报文逐字节正确、无丢包、sim_done/lifecycle正确。target两优化的实际新热点全为DL_DMA_HIT(6)，背景流仍为DL_CACHE_HIT(7)；这是**100倍fetch增加**及命中率回退，不是转发功能失败。该产品输入的强回退只在target复现，不能外推为cmdq/dw也0%命中；后两者有不同的异步收割/刷新时序。

独立脚本`--pattern shift --background-hits 3`以“新热点300次访问不能一次hit也没有”为最小适应性检查，不强制要求新策略达到旧99%；target两项失败，返回1。[A/B摘要](evidence/working_set_shift.json)、[代表输入](evidence/new_natacc_target_O2_scenario.json)、[新实际输出](evidence/new_natacc_target_O2_result.json)、[旧输出](evidence/base_natacc_target_O2_result.json)。

补充对照：无背景命中时，全局thrash旁路能部分救回target，命中259/300（86.3%）、DMA1=41；旧基线仍297/300。不能以该逃生存在就推定所有混合负载均会恢复。[无背景对照](evidence/working_set_shift_without_background.json)。

### 建议修正方向

保留冷插入ref0与稳定热点保护的收益，但在miss/冲突路径提供**有界的保护降级/再准入机会**，让已经不活跃的旧热点不能无限持有3个受保护way。可用每set冲突预算、有限扫描周期或其他有界准入策略；应明确资源和周期成本，而不是要求每hit加计时器。具体机制由实现选择，不在本review直接改策略。

新增守卫应同时覆盖：稳定3象+鼠洪泛、旧热点停止后的3新热点、含其他set正常命中、4个活跃热点、满ref降级、失效/同tag刷新。报告两类工作负载的收益和代价；不能仅用稳定老热点100%命中作为普遍性能提高结论。

## 4. 合入节奏与分支关系

缓存提交本身仅改3文件，未改ABI/DLM；但其父提交是**尚未冻结的Stage3分支1e38165**，所以从Git祖先关系看，它包含1aa21d3/e978bf7/1e38165评测提交，直接merge整分支会把这些一并带入。

Stage3的评测门禁/供给/重叠率修复继续按[独立报告](../v098-1e38165/README.md)推进，不因本缓存实验重开已验收固件基线。缓存P1处理后，若决定单独合入，应从最新master拣选缓存专属提交（及必要修复），或整理成直接基于master的一条独立分支，保持Stage3不被隐式带入。本轮没有执行上述操作。

本次未用已知有统计/拒收缺口的Stage3 594条门禁替代缓存独立验收。24组原回归和本报告A/B结果是分别实际执行的证据。完整日志：[windows.log](evidence/windows.log)。

## 5. 复跑

在2140d90检出构建VP与新固件，另取c55483c/825cfb0源文件相同的基线ELF（不得拿不同流表或布局的旧版本比较）。独立编译入口：

```sh
python "$REVIEW_ROOT/reviews/v097-daa4c6a/repro/run.py" --repo-root "$NEW_REPO" --out-dir "$OUT/new" --skip-build --steps compile
python "$REVIEW_ROOT/reviews/v097-daa4c6a/repro/run.py" --repo-root "$BASE_REPO" --out-dir "$OUT/base" --skip-build --steps compile
python "$REVIEW_ROOT/reviews/v098-2140d90/cache_policy_ab.py" --repo-root "$NEW_REPO" --base-artifacts "$OUT/base" --new-artifacts "$OUT/new" --out-dir "$OUT/stable" --pattern stable
python "$REVIEW_ROOT/reviews/v098-2140d90/cache_policy_ab.py" --repo-root "$NEW_REPO" --base-artifacts "$OUT/base" --new-artifacts "$OUT/new" --out-dir "$OUT/shift" --pattern shift --background-hits 3
python "$REVIEW_ROOT/reviews/v098-2140d90/clock_probe.py" --repo-root "$NEW_REPO" --out-dir "$OUT/native"
```

正向stable退出0；shift及native退出1表示本报告的适应性问题仍存在。native中满set256项本身通过，失败来自热点切换四项。A/B复现只切换ELF，scenario字节相同、VP相同，输出按独立DNAT预期校验。所有生成文件留在OUT；[SHA256SUMS](SHA256SUMS)覆盖本目录除manifest自身外的提交LF字节。原始大trace/ELF未上传。
