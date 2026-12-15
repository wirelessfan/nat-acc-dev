#ifndef U380_DMA2_SG_REGS_H
#define U380_DMA2_SG_REGS_H

/**
 * @file u380_dma2_sg_regs.h
 * @brief U380 DMA2 (Data-Plane SG-DMA) Hardware Register & Descriptor SSOT.
 *
 * V0.9.6: Single Source of Truth shared by SystemC/TLM-2.0 VP++ (Dma2SgTlm),
 * RV32EMAC N22 firmware (n22_sdio_fw.c), and RTL/RegGen handoff.
 *
 * All registers are 32-bit little-endian MMIO at DMA2_SG_MMIO_BASE (0x1002_0000).
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Register Byte Offsets ---- */
#define U380_DMA2_REG_CTRL          0x00U /* RW/W1P: [0]=START, [1]=IRQ_EN, [2]=SG_START, [3]=ASYNC */
#define U380_DMA2_REG_STATUS        0x04U /* RO/W1C: [0]=BUSY, [1]=DONE(W1C), [2]=AXI_ERR(W1C), [3]=FIFO_OVF(W1C) */
#define U380_DMA2_REG_SRC_ADDR      0x08U /* RW: Source address (single transfer) */
#define U380_DMA2_REG_DST_ADDR      0x0CU /* RW: Destination address (single transfer) */
#define U380_DMA2_REG_LENGTH        0x10U /* RW: Byte length (single transfer) */
#define U380_DMA2_REG_CLIENT_IDX    0x14U /* RW: Client/Port error-isolation tag (0..30) */
#define U380_DMA2_REG_SG_DESC_ADDR  0x18U /* RW: Base address of u380_dma2_sg_desc_t array */
#define U380_DMA2_REG_SG_DESC_COUNT 0x1CU /* RW: Descriptor count in SG chain (1..64) */
#define U380_DMA2_REG_QUEUE_DEPTH   0x20U /* RO: Pending + in-flight jobs in HW command FIFO */
#define U380_DMA2_REG_COMPLETED_CNT 0x24U /* RO: Monotonic completed DMA2 jobs */
#define U380_DMA2_REG_SG_DESCS_DONE 0x28U /* RO: Monotonic completed SG descriptors */
#define U380_DMA2_REG_ERR_TAG_MASK  0x2CU /* RO/W1C: Per-tag AXI error bitmask (bit=tag&31, bit31=FIFO_OVF) */
#define U380_DMA2_REG_FIFO_OVF_CNT  0x30U /* RO: Rejected submissions when queue_depth >= MAX_QUEUE */
#define U380_DMA2_REG_SPACE_BYTES   0x34U /* Total register map size (52 bytes) */

/* ---- CTRL Bitfields ---- */
#define U380_DMA2_CTRL_START        (1U << 0)
#define U380_DMA2_CTRL_IRQ_EN       (1U << 1)
#define U380_DMA2_CTRL_SG_START     (1U << 2)
#define U380_DMA2_CTRL_ASYNC        (1U << 3)

/* ---- STATUS Bitfields ---- */
#define U380_DMA2_STAT_BUSY         (1U << 0)
#define U380_DMA2_STAT_DONE         (1U << 1)
#define U380_DMA2_STAT_AXI_ERR      (1U << 2)
#define U380_DMA2_STAT_FIFO_OVF     (1U << 3)

/* ---- Hardware Capacity Constants ---- */
#define U380_DMA2_MAX_QUEUE         32U
#define U380_DMA2_MAX_SG_DESCS      64U
#define U380_DMA2_ERR_TAG_OVF_BIT   31U

/* ---- Firmware Per-Port & Prefetch Error Isolation Tags ---- */
#define U380_DMA2_TAG_SYNC          0U
#define U380_DMA2_TAG_USB_TX        1U
#define U380_DMA2_TAG_SDIO_TX       2U
#define U380_DMA2_TAG_L3_TX         3U
#define U380_DMA2_TAG_UL            4U
#define U380_DMA2_TAG_PUNT          5U /* Slow-path PUNT pool copy */
#define U380_DMA2_TAG_PF_BASE       8U /* 8..15: DL header prefetch slots */
#define U380_DMA2_TAG_SDIO_STAGE_BASE 16U /* 16..23: per-slot SDIO WAIT staging tags */

/* ---- 16-Byte Hardware Scatter-Gather Descriptor ---- */
typedef struct u380_dma2_sg_desc {
    uint32_t src_addr;
    uint32_t dst_addr;
    uint32_t length;
    uint32_t client_idx;
} u380_dma2_sg_desc_t;

/* ---- Register File Storage Layout (Host / VP Model) ---- */
typedef struct u380_dma2_regs {
    uint32_t ctrl;          /* 0x00 */
    uint32_t status;        /* 0x04 */
    uint32_t src_addr;      /* 0x08 */
    uint32_t dst_addr;      /* 0x0C */
    uint32_t length;        /* 0x10 */
    uint32_t client_idx;    /* 0x14 */
    uint32_t sg_desc_addr;  /* 0x18 */
    uint32_t sg_desc_count; /* 0x1C */
    uint32_t queue_depth;   /* 0x20 */
    uint32_t completed_cnt; /* 0x24 */
    uint32_t sg_descs_done; /* 0x28 */
    uint32_t err_tag_mask;  /* 0x2C */
    uint32_t fifo_ovf_cnt;  /* 0x30 */
} u380_dma2_regs_t;

/* ---- Volatile MMIO Register Map (Firmware View) ---- */
typedef struct u380_dma2_mmio {
    volatile uint32_t ctrl;          /* 0x00 */
    volatile uint32_t status;        /* 0x04 */
    volatile uint32_t src_addr;      /* 0x08 */
    volatile uint32_t dst_addr;      /* 0x0C */
    volatile uint32_t length;        /* 0x10 */
    volatile uint32_t client_idx;    /* 0x14 */
    volatile uint32_t sg_desc_addr;  /* 0x18 */
    volatile uint32_t sg_desc_count; /* 0x1C */
    volatile uint32_t queue_depth;   /* 0x20 */
    volatile uint32_t completed_cnt; /* 0x24 */
    volatile uint32_t sg_descs_done; /* 0x28 */
    volatile uint32_t err_tag_mask;  /* 0x2C */
    volatile uint32_t fifo_ovf_cnt;  /* 0x30 */
} u380_dma2_mmio_t;

/* ---- Compile-Time ABI / RTL Layout Guards ---- */
#ifdef __cplusplus
#define U380_DMA2_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define U380_DMA2_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

U380_DMA2_STATIC_ASSERT(sizeof(u380_dma2_sg_desc_t) == 16U, "DMA2 SG desc must be 16 bytes");
U380_DMA2_STATIC_ASSERT(sizeof(u380_dma2_regs_t) == U380_DMA2_REG_SPACE_BYTES, "DMA2 regs size mismatch");
U380_DMA2_STATIC_ASSERT(sizeof(u380_dma2_mmio_t) == U380_DMA2_REG_SPACE_BYTES, "DMA2 mmio size mismatch");
U380_DMA2_STATIC_ASSERT(offsetof(u380_dma2_regs_t, ctrl) == U380_DMA2_REG_CTRL, "ctrl offset");
U380_DMA2_STATIC_ASSERT(offsetof(u380_dma2_regs_t, status) == U380_DMA2_REG_STATUS, "status offset");
U380_DMA2_STATIC_ASSERT(offsetof(u380_dma2_regs_t, sg_desc_addr) == U380_DMA2_REG_SG_DESC_ADDR, "sg_desc_addr offset");
U380_DMA2_STATIC_ASSERT(offsetof(u380_dma2_regs_t, queue_depth) == U380_DMA2_REG_QUEUE_DEPTH, "queue_depth offset");
U380_DMA2_STATIC_ASSERT(offsetof(u380_dma2_regs_t, completed_cnt) == U380_DMA2_REG_COMPLETED_CNT, "completed_cnt offset");
U380_DMA2_STATIC_ASSERT(offsetof(u380_dma2_regs_t, err_tag_mask) == U380_DMA2_REG_ERR_TAG_MASK, "err_tag_mask offset");
U380_DMA2_STATIC_ASSERT(offsetof(u380_dma2_regs_t, fifo_ovf_cnt) == U380_DMA2_REG_FIFO_OVF_CNT, "fifo_ovf_cnt offset");

#ifdef __cplusplus
}
#endif

#endif /* U380_DMA2_SG_REGS_H */
