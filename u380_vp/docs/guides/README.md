# U380 N22 NAT 数据面技术解读（SVG 图解版）

面向 **嵌入式 / SoC / 网络数据面工程师** 整理的 5 篇独立技术指南。所有架构框图、内存布局、时序图与柱状图均已替换为矢量 SVG（位于 [`assets/`](assets/)），在 GitHub 页面中可直接清晰渲染，也支持打印/导出为 PDF。

## 文档目录

1. [NAT Table 存储优化重构详解](01_nat_table_存储优化重构详解.md) — 四层冷热分离、32 B 热表、2-Choice 4 B 上行索引、`perm13` 端口分配、SoA 大象流缓存与旧版存储问题
2. [DMA1 功能定义、CMD/RSP 与软件编程接口详解](02_dma1_功能定义_cmd_rsp与软件编程接口详解.md) — 旧版预取引擎对比、32 B CMD/RSP 描述符环、提交/回收时序与忙闲中断 Arming
3. [N22 调度框架与核心任务调度策略详解](03_n22_调度框架与核心任务调度策略详解.md) — QK/SRP 三级抢占、四核心任务分工、逐帧锁粒度与共享单栈水位检测
4. [USB RNDIS ↔ DTD 实例剖析、甘特图与 MIPS 开销解读](04_usb_rndis_dtd_实例剖析_甘特图与mips开销解读.md) — 478 B / 482 B 黄金向量对齐、同步阻塞 vs. DMA 异步卸载甘特图、包长与 CPU 占用对比
5. [SystemC 建模框架与方法介绍](05_systemc_建模框架与方法介绍.md) — 四层建模架构、7 时间戳打点链路、双运行模式（快速桩 vs. VP++ 真实 ELF）与四道验收闭环

## 同步动画演示（NAT Cache Hit）

* [UL 上行命中：数据结构与数据流同步动画](assets/u380_nat_cache_hit_ul_v2.svg)
* [DL 下行命中：数据结构与数据流同步动画](assets/u380_nat_cache_hit_dl_v2.svg)

## 配套可运行仿真演示（CLI + SVG 回放）

* [`nat_demo/`](https://github.com/wirelessfan/nat-acc-dev/tree/nat-demo/sim-viewer/nat_demo)（分支 `nat-demo/sim-viewer`，PR #10）：基于 `nat_dataplane_spec_v06_3.h` 的最小可运行 C11 演示与离线 `viewer.html` 动画，覆盖 UL/DL 命中、新流建表、代际防串流及 2-Choice `OVERFLOW` 溢出链实跑。
