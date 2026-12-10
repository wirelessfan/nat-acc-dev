# nat_sim_v03 — U380 NAT Offload V0.3 行为级验证与 Cache 决策仿真框架

## 目录结构
- `sim/trace_format.py`：Stage 0 FreeRTOS 32B 二进制/CSV 抓包格式定义与 P1~P6 标准化流量生成器
- `sim/nat_model.py`：V0.2（缺陷基线）与 V0.3（修复版）行为级 + 周期近似仿真模型（支持 0 / 8 / 16 KB DataCache）
- `sim/test_g5_regression.py`：Gate G5 回归套件（F1~F5 先红后绿验证）
- `sim/run_sweep.py`：P1~P6 参数扫描、真实 Trace 一键回放与 4 象限决策矩阵绘图
- `docs/NAT_Cache_Evaluation_Methodology_V0.3.md`：评估指标、测试 Case 定义、Stage 0 实测规范与 Cache 留删决策规则
- `results/`：基线扫描数据 `sweep_results.csv` 与决策矩阵图 `nat_cache_decision_matrix.png`

## 快速运行
```bash
# 1. 运行 Gate G5 回归测试（验证 V0.2 稳定复现失败 -> V0.3 全部通过）
python3 sim/test_g5_regression.py

# 2. 运行 P1~P6 参数扫描并生成 CSV + 决策矩阵图
python3 sim/run_sweep.py --out-dir results

# 3. 接入 Stage 0 实测 FreeRTOS 32B Trace 与 ZCU102 实测 DDR 延迟 L
python3 sim/run_sweep.py --trace /path/to/freertos_rx.bin --ddr-l 260 --target-pps 300000
```
