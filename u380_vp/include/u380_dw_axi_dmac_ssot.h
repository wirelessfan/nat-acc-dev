#ifndef U380_DW_AXI_DMAC_SSOT_H
#define U380_DW_AXI_DMAC_SSOT_H

/**
 * @file u380_dw_axi_dmac_ssot.h
 * @brief V0.9.8 Step 4: Native Synopsys DW AXI DMAC (DMA2) Hardware Register,
 *        64-Byte LLI Descriptor, N22 Bus Remap & RV32 Split-Half MMIO SSOT.
 *
 * Strictly aligns with:
 *   - U380 silicon-validated reference (reference/dw_axi_dmac_u380/inc/dw_dma.h)
 *   - Linux v6.12 dw-axi-dmac (adc218676eef25575469234709c2d87185ca223a)
 *   - Spec 09 Section 8 & 9 (09_N22_CMD_RSP_DMA_SPEC.md)
 *
 * Shared by SystemC/TLM-2.0 VP++ (C++17) and RV32EMAC N22 firmware (C11).
 * Legacy u380_dma2_sg_regs.h remains untouched for V0.9.5-V0.9.7 regression parity.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 1. Instance Geometry & Identification
 * ============================================================================ */
#define U380_DW_DMAC_ID_VAL             0x44574158U /* 'DWAX' */
#define U380_DW_DMAC_COMPVER_VAL        0x3130322AU /* '102*' DW_axi_dmac v1.02a */
#define U380_DW_DMAC_DEFAULT_CHANS      4U          /* U380 TOP/PSSS: 4 channels */
#define U380_DW_DMAC_MAX_CHANS          8U
#define U380_DW_DMAC_COMMON_LEN         0x100U
#define U380_DW_DMAC_CHAN_STRIDE        0x100U
#define U380_DW_DMAC_LLI_ALIGN          64U
#define U380_DW_DMAC_LLI_SIZE           64U

/* ============================================================================
 * 2. Common Register Byte Offsets (0x000..0x0FF)
 * ============================================================================ */
#define U380_DW_REG_ID                  0x000U
#define U380_DW_REG_COMPVER             0x008U
#define U380_DW_REG_CFG                 0x010U
#define U380_DW_REG_CHEN_L              0x018U
#define U380_DW_REG_CHEN_H              0x01CU
#define U380_DW_REG_CHSUSP_L            0x020U
#define U380_DW_REG_CHSUSP_H            0x024U
#define U380_DW_REG_CHABORT_L           0x028U
#define U380_DW_REG_CHABORT_H           0x02CU
#define U380_DW_REG_INTSTATUS           0x030U
#define U380_DW_REG_COMMON_INTCLEAR     0x038U
#define U380_DW_REG_COMMON_INTSTAT_ENA  0x040U
#define U380_DW_REG_COMMON_INTSIG_ENA   0x048U
#define U380_DW_REG_COMMON_INTSTATUS    0x050U
#define U380_DW_REG_RESET               0x058U

/* DMAC_CFG bits */
#define U380_DW_CFG_DMAC_EN             (1U << 0)
#define U380_DW_CFG_INT_EN              (1U << 1)

/* DMAC_CHEN / DMAC_CHABORT write-enable shifts */
#define U380_DW_CHEN_EN_SHIFT           0U
#define U380_DW_CHEN_WE_SHIFT_8CH       8U
#define U380_DW_CHEN_WE_SHIFT_16CH      16U

/* ============================================================================
 * 3. Per-Channel Register Offsets (base = 0x100 + ch * 0x100)
 * ============================================================================ */
#define U380_DW_CHAN_BASE(ch)           (U380_DW_DMAC_COMMON_LEN + ((uint32_t)(ch) * U380_DW_DMAC_CHAN_STRIDE))

#define U380_DW_CH_SAR_L                0x000U
#define U380_DW_CH_SAR_H                0x004U
#define U380_DW_CH_DAR_L                0x008U
#define U380_DW_CH_DAR_H                0x00CU
#define U380_DW_CH_BLOCK_TS             0x010U
#define U380_DW_CH_CTL_L                0x018U
#define U380_DW_CH_CTL_H                0x01CU
#define U380_DW_CH_CFG_L                0x020U
#define U380_DW_CH_CFG_H                0x024U
#define U380_DW_CH_LLP_L                0x028U
#define U380_DW_CH_LLP_H                0x02CU
#define U380_DW_CH_STATUS_L             0x030U
#define U380_DW_CH_STATUS_H             0x034U
#define U380_DW_CH_SWHSSRC              0x038U
#define U380_DW_CH_SWHSDST              0x040U
#define U380_DW_CH_BLK_TFR_RESUME       0x048U
#define U380_DW_CH_AXI_ID               0x050U
#define U380_DW_CH_AXI_QOS              0x058U
#define U380_DW_CH_SSTAT                0x060U
#define U380_DW_CH_DSTAT                0x068U
#define U380_DW_CH_INTSTATUS_ENA        0x080U
#define U380_DW_CH_INTSTATUS            0x088U
#define U380_DW_CH_INTSIGNAL_ENA        0x090U
#define U380_DW_CH_INTCLEAR             0x098U

/* ---- CHx_CTL_L bitfields ---- */
#define U380_DW_CTL_L_SRC_INC_POS       4U
#define U380_DW_CTL_L_DST_INC_POS       6U
#define U380_DW_CTL_L_SRC_WIDTH_POS     8U
#define U380_DW_CTL_L_DST_WIDTH_POS     11U
#define U380_DW_CTL_L_SRC_MSIZE_POS     14U
#define U380_DW_CTL_L_DST_MSIZE_POS     18U

#define U380_DW_INC_INCREMENT           0U
#define U380_DW_INC_NOCHANGE            1U

/* Transfer width encodings: width_bytes = (1u << encoding) */
#define U380_DW_TR_WIDTH_8              0U /* 1 byte  */
#define U380_DW_TR_WIDTH_16             1U /* 2 bytes */
#define U380_DW_TR_WIDTH_32             2U /* 4 bytes */
#define U380_DW_TR_WIDTH_64             3U /* 8 bytes */

/* Burst transaction length (MSIZE) encodings */
#define U380_DW_MSIZE_1                 0U
#define U380_DW_MSIZE_4                 1U
#define U380_DW_MSIZE_8                 2U
#define U380_DW_MSIZE_16                3U
#define U380_DW_MSIZE_32                4U
#define U380_DW_MSIZE_64                5U
#define U380_DW_MSIZE_128               6U
#define U380_DW_MSIZE_256               7U

/* ---- CHx_CTL_H bitfields ---- */
#define U380_DW_CTL_H_ARLEN_EN          (1U << 6)
#define U380_DW_CTL_H_ARLEN_POS         7U
#define U380_DW_CTL_H_AWLEN_EN          (1U << 15)
#define U380_DW_CTL_H_AWLEN_POS         16U
#define U380_DW_CTL_H_IOC_BLKTFR        (1U << 26)
#define U380_DW_CTL_H_LLI_LAST          (1U << 30)
#define U380_DW_CTL_H_LLI_VALID         (1U << 31)

#define U380_DW_AXILEN_HW_CHOSEN        0xFFU

/* ---- CHx_CFG / CHx_CFG2 bitfields ---- */
#define U380_DW_CFG_L_SRC_MBLK_POS      0U
#define U380_DW_CFG_L_DST_MBLK_POS      2U
#define U380_DW_MBLK_CONTIGUOUS         0U
#define U380_DW_MBLK_RELOAD             1U
#define U380_DW_MBLK_SHADOW_REG         2U
#define U380_DW_MBLK_LLI                3U

/* CHx_CFG (<= 8 ch && <= 16 hw handshakes) */
#define U380_DW_CFG_H_TT_FC_POS         0U
#define U380_DW_CFG_H_HS_SEL_SRC_POS    3U
#define U380_DW_CFG_H_HS_SEL_DST_POS    4U
#define U380_DW_CFG_H_SRC_PER_POS       7U
#define U380_DW_CFG_H_DST_PER_POS       12U
#define U380_DW_CFG_H_PRIORITY_POS      17U

/* CHx_CFG2 (> 8 ch || > 16 hw handshakes) */
#define U380_DW_CFG2_L_SRC_PER_POS      4U
#define U380_DW_CFG2_L_DST_PER_POS      11U
#define U380_DW_CFG2_H_TT_FC_POS        0U
#define U380_DW_CFG2_H_HS_SEL_SRC_POS   3U
#define U380_DW_CFG2_H_HS_SEL_DST_POS   4U
#define U380_DW_CFG2_H_PRIORITY_POS     17U

/* OSR_LMT bit positions (probe-verified, SG2002 / DW_axi_dmac v1.02a) */
#define U380_DW_CFG_H_SRC_OSR_LMT_POS   23U
#define U380_DW_CFG_H_DST_OSR_LMT_POS   27U
#define U380_DW_CFG_L_SRC_OSR_LMT_POS   20U
#define U380_DW_CFG_L_DST_OSR_LMT_POS   24U
#define U380_DW_OSR_CFG_NONE            0U
#define U380_DW_OSR_CFG_H               1U
#define U380_DW_OSR_CFG_L               2U

/* TT_FC encodings */
#define U380_DW_TT_FC_M2M_DMAC          0U
#define U380_DW_TT_FC_M2P_DMAC          1U
#define U380_DW_TT_FC_P2M_DMAC          2U
#define U380_DW_TT_FC_P2P_DMAC          3U

#define U380_DW_HS_SEL_HW               0U
#define U380_DW_HS_SEL_SW               1U

/* ---- Channel IRQ Status / Enable / Clear Bits ---- */
#define U380_DW_IRQ_NONE                0x00000000U
#define U380_DW_IRQ_BLOCK_TRF           (1U << 0)
#define U380_DW_IRQ_DMA_TRF             (1U << 1)
#define U380_DW_IRQ_SRC_DEC_ERR         (1U << 5)
#define U380_DW_IRQ_DST_DEC_ERR         (1U << 6)
#define U380_DW_IRQ_SRC_SLV_ERR         (1U << 7)
#define U380_DW_IRQ_DST_SLV_ERR         (1U << 8)
#define U380_DW_IRQ_LLI_RD_DEC_ERR      (1U << 9)
#define U380_DW_IRQ_LLI_WR_DEC_ERR      (1U << 10)
#define U380_DW_IRQ_LLI_RD_SLV_ERR      (1U << 11)
#define U380_DW_IRQ_LLI_WR_SLV_ERR      (1U << 12)
#define U380_DW_IRQ_LLI_INVALID_ERR     (1U << 13) /* Linux v6.12 DWAXIDMAC_IRQ_INVALID_ERR */
#define U380_DW_IRQ_MULTIBLKTYPE_ERR    (1U << 14) /* Linux v6.12 DWAXIDMAC_IRQ_MULTIBLKTYPE_ERR */
#define U380_DW_IRQ_ALL_ERR             0x00007FE0U
#define U380_DW_IRQ_CH_ABORTED          (1U << 31)
#define U380_DW_IRQ_ALL                 (U380_DW_IRQ_BLOCK_TRF | U380_DW_IRQ_DMA_TRF | U380_DW_IRQ_ALL_ERR | U380_DW_IRQ_CH_ABORTED)

/* ============================================================================
 * 4. 64-Byte Aligned LLI Descriptor (Exact Match to DW_DMA_LLI_DESC)
 * ============================================================================ */
#if defined(__cplusplus)
#define U380_DW_ALIGN64 alignas(64)
#else
#define U380_DW_ALIGN64 _Alignas(64)
#endif

typedef struct {
    U380_DW_ALIGN64 uint32_t sar_l;         /* 0x00: Source address [31:0] */
    uint32_t sar_h;         /* 0x04: Source address [63:32] */
    uint32_t dar_l;         /* 0x08: Destination address [31:0] */
    uint32_t dar_h;         /* 0x0C: Destination address [63:32] */
    uint32_t block_ts;      /* 0x10: Source transfer count - 1 */
    uint32_t reserved0;     /* 0x14: Reserved (0) */
    uint32_t llp_l;         /* 0x18: Next LLI bus address [31:0] (64 B aligned) */
    uint32_t llp_h;         /* 0x1C: Next LLI bus address [63:32] */
    uint32_t ctl_l;         /* 0x20: Channel control low */
    uint32_t ctl_h;         /* 0x24: Channel control high (VALID/LAST/IOC/ARLEN/AWLEN) */
    uint32_t sstat;         /* 0x28: Source status */
    uint32_t dstat;         /* 0x2C: Destination status */
    uint32_t llp_status_l;  /* 0x30: LLI status low */
    uint32_t llp_status_h;  /* 0x34: LLI status high */
    uint32_t reserved1;     /* 0x38: Reserved (0) */
    uint32_t reserved2;     /* 0x3C: Reserved (0) */
} u380_dw_lli_t;

/* ============================================================================
 * 5. Compile-Time ABI & Layout Guards (C11 & C++17)
 * ============================================================================ */
#if defined(__cplusplus)
#define U380_DW_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define U380_DW_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

U380_DW_STATIC_ASSERT(sizeof(u380_dw_lli_t) == 64U, "u380_dw_lli_t must be exactly 64 bytes");
#if defined(__cplusplus)
U380_DW_STATIC_ASSERT(alignof(u380_dw_lli_t) == 64U, "u380_dw_lli_t must be 64-byte aligned");
#else
U380_DW_STATIC_ASSERT(_Alignof(u380_dw_lli_t) == 64U, "u380_dw_lli_t must be 64-byte aligned");
#endif
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, sar_l)        == 0x00U, "LLI sar_l offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, sar_h)        == 0x04U, "LLI sar_h offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, dar_l)        == 0x08U, "LLI dar_l offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, dar_h)        == 0x0CU, "LLI dar_h offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, block_ts)     == 0x10U, "LLI block_ts offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, reserved0)    == 0x14U, "LLI reserved0 offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, llp_l)        == 0x18U, "LLI llp_l offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, llp_h)        == 0x1CU, "LLI llp_h offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, ctl_l)        == 0x20U, "LLI ctl_l offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, ctl_h)        == 0x24U, "LLI ctl_h offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, sstat)        == 0x28U, "LLI sstat offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, dstat)        == 0x2CU, "LLI dstat offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, llp_status_l) == 0x30U, "LLI llp_status_l offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, llp_status_h) == 0x34U, "LLI llp_status_h offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, reserved1)    == 0x38U, "LLI reserved1 offset mismatch");
U380_DW_STATIC_ASSERT(offsetof(u380_dw_lli_t, reserved2)    == 0x3CU, "LLI reserved2 offset mismatch");

/* ============================================================================
 * 6. N22 Platform CPU-Local -> Bus Address Remap & RV32 Split-Half MMIO
 * ============================================================================
 * Unlike PS N45 (0x0050_0000 -> 0x7000_0000), N22 NATACC profile uses a
 * dedicated address view:
 *   - N22 DLM  : 0x1000_0000..0x1000_FFFF -> bus base configurable (default 0x1000_0000)
 *   - Shared SRAM: 0x2000_0000..0x2000_FFFF -> passthrough
 *   - HyperRAM : 0x4000_0000..0x407F_FFFF -> passthrough
 */
#ifndef U380_N22_DLM_CPU_BASE
#define U380_N22_DLM_CPU_BASE           0x10000000U
#endif
#ifndef U380_N22_DLM_BUS_BASE
#define U380_N22_DLM_BUS_BASE           0x10000000U
#endif
#ifndef U380_N22_DLM_MAP_SIZE
#define U380_N22_DLM_MAP_SIZE           0x00010000U
#endif

static inline uint32_t u380_dw_n22_cpu_to_bus(uint32_t cpu_addr) {
    if (cpu_addr >= U380_N22_DLM_CPU_BASE &&
        (cpu_addr - U380_N22_DLM_CPU_BASE) < U380_N22_DLM_MAP_SIZE) {
        return U380_N22_DLM_BUS_BASE + (cpu_addr - U380_N22_DLM_CPU_BASE);
    }
    return cpu_addr;
}

/* RV32-safe split 32-bit MMIO accessors (never rely on 64-bit volatile stores) */
static inline uint32_t u380_dw_mmio_r32(uintptr_t base, uint32_t off) {
    return *(const volatile uint32_t *)(base + off);
}

static inline void u380_dw_mmio_w32(uintptr_t base, uint32_t off, uint32_t val) {
    *(volatile uint32_t *)(base + off) = val;
}

/* Write high word first (clearing stale upper 32 bits), then low word */
static inline void u380_dw_mmio_w64_hi_lo(uintptr_t base, uint32_t off, uint32_t lo, uint32_t hi) {
    u380_dw_mmio_w32(base, off + 4U, hi);
    u380_dw_mmio_w32(base, off, lo);
}

/* Write low word first, then high word (e.g. CHx_CTL where VALID is in high word) */
static inline void u380_dw_mmio_w64_lo_hi(uintptr_t base, uint32_t off, uint32_t lo, uint32_t hi) {
    u380_dw_mmio_w32(base, off, lo);
    u380_dw_mmio_w32(base, off + 4U, hi);
}

/* Memory/IO publish barrier before doorbell/kick */
static inline void u380_dw_io_fence_wo(void) {
#if defined(__riscv)
    __asm__ volatile("fence w, o" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

/* Memory/IO acquire barrier after observing completion */
static inline void u380_dw_io_fence_ir(void) {
#if defined(__riscv)
    __asm__ volatile("fence i, r" ::: "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

#ifdef __cplusplus
}
#endif

#endif /* U380_DW_AXI_DMAC_SSOT_H */
