# U380 DW AXI DMAC 参考组件

此目录是用户指定的 U380 DMA 组件原样快照，供 Gemini 实现 DMA2 的寄存器模型、LLI 和非阻塞适配层。实施入口见 [CMD/RSP 与 N22 协作规格](../../docs/09_N22_CMD_RSP_DMA_SPEC.md)。

## 来源与文件

来源项目快照为 fddaef5c936fb8010a87b1a5ee7d72fd11f60b05，组件路径为 Platform/Driver/Device/Bluewave/U380/dma，采集日期为 2026-12-15。三个文件均保留来源字节和注释，摘要见 [PROVENANCE.json](PROVENANCE.json)。

| 文件 | 内容 |
| --- | --- |
| [inc/dw_dma.h](inc/dw_dma.h) | TOP/PSSS/PHYSS 实例、寄存器、能力编码、64 B 对齐 LLI 与 API |
| [src/dw_dma.c](src/dw_dma.c) | 通道配置、单传输、LLI、地址重映射、性能参数、abort 与轮询辅助 |
| [CMakeLists.txt](CMakeLists.txt) | 来源组件的独立静态库定义 |

源码头部自述为经过硅上验证的驱动移植。本次入库验证范围是来源一致性、Andes RV32E 编译和 LLI 布局。新 N22 平台的地址、IRQ 和总线行为需要按规格接入并验证。

## 建议阅读顺序

1. 先看 DW_DMA_LLI_DESC 和公共/通道寄存器定义。
2. 看 axi_chan_cfg_write 的 CH_CFG/CFG2 选择与 CHEN write-enable。
3. 看 lm_cpu_to_dma，再看单传输与 LLI 的发布顺序。
4. 看 IRQ status/clear、channel idle 和 abort，形成 submit/reap 适配层。
5. 对照 Linux 同类驱动以及规格中的平台适配项。

来源代码的 CPU-local/bus 地址表属于 PS/N45。N22 使用独立平台映射。TOP 4、PSSS 4、PHYSS 2 通道是此组件的配置。OSR 字段注释同时记录了候选依据与探测逻辑，能力应与目标 IP 参数一起核对。

RV32 的 64 位 MMIO、BLOCK_TS 对齐取整、LLI 各项 CTL 重新生成、零/奇数长度、错误/停止后的源引用释放，是新适配层重点。源文件的高层同步 memcpy 包含等待，数据面实现采用规格中的异步状态机。

## 与现有 VP 的对应

当前 u380_dma2_sg_regs.h 的 16 B 描述符可由软件转换层生成此目录的 64 B LLI。新 DW profile 对齐原生寄存器语义，现有单调完成数、错误 tag、FIFO 统计由适配层按请求维护。

参考代码作为独立组件放置。工程顶层当前通过既有模型构建，Gemini 在实现 DMA2 DW profile 时增加明确的构建/配置入口。

## Linux 参考

固定 Linux v6.12 commit adc218676eef25575469234709c2d87185ca223a，便于按同一版本对拍。

- [DW AXI DMAC 寄存器及 axi_dma_lli](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/drivers/dma/dw-axi-dmac/dw-axi-dmac.h)
- [通道启动、队列、IRQ/错误与资源回收](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/drivers/dma/dw-axi-dmac/dw-axi-dmac-platform.c)
- [DMAengine submit、issue_pending 与生命周期](https://github.com/torvalds/linux/blob/adc218676eef25575469234709c2d87185ca223a/Documentation/driver-api/dmaengine/client.rst)

此快照保留来源项目的原始声明。Linux 参考通过以上固定版本链接提供；引入其代码时保留相应文件的 SPDX、版权与许可要求。

## 入库验证记录

2026-12-15 使用 Andes riscv32-elf-gcc.gnu.exe 14.2.0、RV32EMAC/ILP32E，按 -O2 与 -Os、C11、-ffreestanding、-fno-builtin、-Wall、-Wextra、-Werror 编译源文件，均通过。

两个优化等级的 C11 和 Windows GCC C++17 独立断言确认 DW_DMA_LLI_DESC 的 sizeof=64、alignof=64，以及 SAR/DAR/BLOCK_TS/LLP/CTL/状态字段偏移。三个来源文件的 SHA-256 与 PROVENANCE.json 一致。目录内 .gitattributes 固定来源文件的字节，便于其他平台复核摘要。
