#ifndef U380_CMD_RSP_SSOT_H
#define U380_CMD_RSP_SSOT_H

/**
 * @file u380_cmd_rsp_ssot.h
 * @brief V0.9.8 Universal DMA1 CMD/RSP Scheduler Hardware Register, Descriptor & DLM Budget SSOT.
 *
 * Strictly implements Spec 09 (09_N22_CMD_RSP_DMA_SPEC.md):
 *   - 32-byte little-endian CMD descriptor (32 B aligned)
 *   - 32-byte little-endian RSP descriptor (32 B aligned)
 *   - 128-byte MMIO register block at DMA1_NAT_MMIO_BASE (0x5000_0000) under natacc_cmdq profile
 *   - V0.9.8 DLM layout budget & non-overlap static assertions (Gate G7 compliant)
 *   - Shared by SystemC/TLM-2.0 VP++ (C++17), RV32EMAC N22 firmware (C11), and RTL handoff.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Identification & ABI ---- */
#define U380_CMDQ_ID_MAGIC              0x43515331U /* 'CQS1' */
#define U380_CMDQ_ABI_VERSION           1U

/* ---- MMIO Register Byte Offsets (0x00..0x7F, 128 B total) ---- */
#define U380_CMDQ_REG_ID                0x00U /* RO: 0x43515331 */
#define U380_CMDQ_REG_ABI_VERSION       0x04U /* RO: 1 */
#define U380_CMDQ_REG_CAP               0x08U /* RO: feature bits, addr width, max op log2 */
#define U380_CMDQ_REG_CTRL              0x0CU /* RW: [0]=ENABLE, [1]=QUIESCE, [2]=RESET */
#define U380_CMDQ_REG_STATUS            0x10U /* RO: [0]=RUNNING, [1]=QUIESCED, [2]=FAULT */
#define U380_CMDQ_REG_QUEUE_EPOCH       0x14U /* RW (when disabled & quiesced) */
#define U380_CMDQ_REG_CMD_BASE          0x18U /* RW (when disabled, 32 B aligned) */
#define U380_CMDQ_REG_CMD_LOG2_DEPTH    0x1CU /* RW (when disabled, 3..5 => 8/16/32) */
#define U380_CMDQ_REG_CMD_PROD          0x20U /* RW: SW producer index (monotonic u32) */
#define U380_CMDQ_REG_CMD_CONS          0x24U /* RO: HW accept index (monotonic u32) */
#define U380_CMDQ_REG_RSP_BASE          0x28U /* RW (when disabled, 32 B aligned) */
#define U380_CMDQ_REG_RSP_LOG2_DEPTH    0x2CU /* RW (when disabled, 3..5 => 8/16/32) */
#define U380_CMDQ_REG_RSP_PROD          0x30U /* RO: HW publish index (monotonic u32) */
#define U380_CMDQ_REG_RSP_CONS          0x34U /* RW: SW reap index (monotonic u32) */
#define U380_CMDQ_REG_DOORBELL          0x38U /* W1P: notify HW to check CMD_PROD */
#define U380_CMDQ_REG_IRQ_ENABLE        0x3CU /* RW: [0]=RSP_NONEMPTY, [1]=FAULT, [2]=QUIESCED */
#define U380_CMDQ_REG_IRQ_STATUS        0x40U /* RO: [0]=RSP_NONEMPTY(level), [1]=FAULT, [2]=QUIESCED */
#define U380_CMDQ_REG_IRQ_ACK           0x44U /* W1C: clears [1]=FAULT, [2]=QUIESCED (never drops RSP_NONEMPTY) */
#define U380_CMDQ_REG_IRQ_ARM           0x48U /* RW: [0]=ARM idle wakeup (immediate pending if RSP non-empty) */
#define U380_CMDQ_REG_IRQ_THRESHOLD     0x4CU /* RW: coalesce threshold (0 or 1 = immediate) */
#define U380_CMDQ_REG_IRQ_TIMEOUT_CYC   0x50U /* RW: bounded coalesce timeout in engine cycles */
#define U380_CMDQ_REG_MAX_INFLIGHT      0x54U /* RO: internal execution slot capacity (default 4) */
#define U380_CMDQ_REG_FAULT_STATUS      0x58U /* RO: latched queue fault code */
#define U380_CMDQ_REG_FAULT_COOKIE      0x5CU /* RO: cookie associated with latched fault */
#define U380_CMDQ_REG_RESERVED_BASE     0x60U /* RO: 0x60..0x7F read as 0 */
#define U380_CMDQ_REG_SPACE_BYTES       0x80U /* 128 B total */

/* ---- CAP Bitfields ---- */
#define U380_CMDQ_CAP_COPY              (1U << 0)
#define U380_CMDQ_CAP_CSUM16            (1U << 1)
#define U380_CMDQ_CAP_IRQ_COALESCE      (1U << 2)
#define U380_CMDQ_CAP_OOO_RSP           (1U << 3)
#define U380_CMDQ_CAP_ADDR_WIDTH_SHIFT  8U
#define U380_CMDQ_CAP_ADDR_WIDTH_MASK   (0xFFU << U380_CMDQ_CAP_ADDR_WIDTH_SHIFT)
#define U380_CMDQ_CAP_MAX_LEN_L2_SHIFT  16U
#define U380_CMDQ_CAP_MAX_LEN_L2_MASK   (0xFFU << U380_CMDQ_CAP_MAX_LEN_L2_SHIFT)
#define U380_CMDQ_DEFAULT_MAX_LEN_LOG2  16U /* 64 KiB max single operation */
#define U380_CMDQ_DEFAULT_CAP \
    (U380_CMDQ_CAP_COPY | U380_CMDQ_CAP_CSUM16 | U380_CMDQ_CAP_IRQ_COALESCE | U380_CMDQ_CAP_OOO_RSP | \
     (32U << U380_CMDQ_CAP_ADDR_WIDTH_SHIFT) | (U380_CMDQ_DEFAULT_MAX_LEN_LOG2 << U380_CMDQ_CAP_MAX_LEN_L2_SHIFT))

/* ---- CTRL Bitfields ---- */
#define U380_CMDQ_CTRL_ENABLE           (1U << 0)
#define U380_CMDQ_CTRL_QUIESCE          (1U << 1)
#define U380_CMDQ_CTRL_RESET            (1U << 2)

/* ---- STATUS Bitfields ---- */
#define U380_CMDQ_STAT_RUNNING          (1U << 0)
#define U380_CMDQ_STAT_QUIESCED         (1U << 1)
#define U380_CMDQ_STAT_FAULT            (1U << 2)

/* ---- IRQ Bitfields ---- */
#define U380_CMDQ_IRQ_RSP_NONEMPTY      (1U << 0)
#define U380_CMDQ_IRQ_FAULT             (1U << 1)
#define U380_CMDQ_IRQ_QUIESCED          (1U << 2)

/* ---- FAULT_STATUS Bitfields ---- */
#define U380_CMDQ_FAULT_NONE            0U
#define U380_CMDQ_FAULT_CMD_FETCH_ERR   (1U << 0)
#define U380_CMDQ_FAULT_RSP_WRITE_ERR   (1U << 1)
#define U380_CMDQ_FAULT_BAD_RING_CFG    (1U << 2)

/* ---- Ring Depth & Capacity Constants ---- */
#define U380_CMDQ_MIN_LOG2_DEPTH        3U  /* 8 entries */
#define U380_CMDQ_MAX_LOG2_DEPTH        5U  /* 32 entries */
#define U380_CMDQ_DEFAULT_LOG2_DEPTH    5U  /* 32 entries */
#define U380_CMDQ_DEFAULT_DEPTH         (1U << U380_CMDQ_DEFAULT_LOG2_DEPTH)
#define U380_CMDQ_DEFAULT_MAX_INFLIGHT  4U
#define U380_CMDQ_DESC_ALIGN            32U

/* ---- Opcodes (Spec 09 Section 3.4) ---- */
#define U380_CMD_OP_COPY                0x0001U
#define U380_CMD_OP_CSUM16              0x0010U

/* ---- Command Priority Levels (0 = Highest, 1 = Medium, 2 = Low) ---- */
#define U380_CMD_PRIO_HIGH              0U
#define U380_CMD_PRIO_MED               1U
#define U380_CMD_PRIO_LOW               2U
#define U380_CMD_PRIO_MAX               2U

/* ---- RSP Status Codes (Spec 09 Section 3.3) ---- */
#define U380_RSP_OK                     0U
#define U380_RSP_BAD_OPCODE             1U
#define U380_RSP_BAD_DESC               2U
#define U380_RSP_AXI_READ_ERR           3U
#define U380_RSP_AXI_WRITE_ERR          4U
#define U380_RSP_ABORTED                5U
#define U380_RSP_INTERNAL_ERR           6U

/* ---- RSP Detail Diagnostic Codes (0 on success) ---- */
#define U380_RSP_DETAIL_NONE            0U
#define U380_RSP_DETAIL_UNKNOWN_FLAGS   1U
#define U380_RSP_DETAIL_ZERO_LEN        2U
#define U380_RSP_DETAIL_LEN_OVER_MAX    3U
#define U380_RSP_DETAIL_ADDR_OVERFLOW   4U
#define U380_RSP_DETAIL_OVERLAP_RANGE   5U
#define U380_RSP_DETAIL_BAD_PARAM       6U
#define U380_RSP_DETAIL_BAD_PRIO        7U
#define U380_RSP_DETAIL_QUIESCE_ABORT   8U

/* ---- 32-Byte CMD Descriptor (Spec 09 Section 3.2) ---- */
typedef struct u380_cmd_desc {
    uint32_t cookie;      /* 0x00: software request handle with generation */
    uint16_t opcode;      /* 0x04: U380_CMD_OP_* */
    uint8_t  priority;    /* 0x06: 0=HIGH, 1=MED, 2=LOW */
    uint8_t  flags;       /* 0x07: v1 must be 0; unknown bits -> BAD_DESC */
    uint32_t src_addr;    /* 0x08: 32-bit DMA bus source address */
    uint32_t dst_addr;    /* 0x0C: 32-bit DMA bus dst address (0 for CSUM16) */
    uint32_t length;      /* 0x10: valid byte length */
    uint32_t param0;      /* 0x14: CSUM16 initial seed (0 for COPY) */
    uint32_t param1;      /* 0x18: reserved (0 in v1) */
    uint32_t queue_epoch; /* 0x1C: queue reset/reconfigure epoch */
} u380_cmd_desc_t;

/* ---- 32-Byte RSP Descriptor (Spec 09 Section 3.3) ---- */
typedef struct u380_rsp_desc {
    uint32_t cookie;          /* 0x00: echoed verbatim */
    uint32_t queue_epoch;     /* 0x04: echoed verbatim */
    uint32_t status;          /* 0x08: U380_RSP_* */
    uint32_t completed_bytes; /* 0x0C: COPY written bytes / CSUM16 read bytes */
    uint32_t result0;         /* 0x10: CSUM16 folded ~sum in [15:0] */
    uint32_t result1;         /* 0x14: 0 in v1 */
    uint32_t engine_cycles;   /* 0x18: engine execution cycles */
    uint32_t detail;          /* 0x1C: diagnostic detail (0 on OK) */
} u380_rsp_desc_t;

/* ---- Register File Layout (128 B, Host / VP Model View) ---- */
typedef struct u380_cmdq_regs {
    uint32_t id;                /* 0x00 */
    uint32_t abi_version;       /* 0x04 */
    uint32_t cap;               /* 0x08 */
    uint32_t ctrl;              /* 0x0C */
    uint32_t status;            /* 0x10 */
    uint32_t queue_epoch;       /* 0x14 */
    uint32_t cmd_base;          /* 0x18 */
    uint32_t cmd_log2_depth;    /* 0x1C */
    uint32_t cmd_prod;          /* 0x20 */
    uint32_t cmd_cons;          /* 0x24 */
    uint32_t rsp_base;          /* 0x28 */
    uint32_t rsp_log2_depth;    /* 0x2C */
    uint32_t rsp_prod;          /* 0x30 */
    uint32_t rsp_cons;          /* 0x34 */
    uint32_t doorbell;          /* 0x38 */
    uint32_t irq_enable;        /* 0x3C */
    uint32_t irq_status;        /* 0x40 */
    uint32_t irq_ack;           /* 0x44 */
    uint32_t irq_arm;           /* 0x48 */
    uint32_t irq_threshold;     /* 0x4C */
    uint32_t irq_timeout_cyc;   /* 0x50 */
    uint32_t max_inflight;      /* 0x54 */
    uint32_t fault_status;      /* 0x58 */
    uint32_t fault_cookie;      /* 0x5C */
    uint32_t reserved[8];       /* 0x60..0x7F */
} u380_cmdq_regs_t;

/* ---- Volatile MMIO Register Map (Firmware View) ---- */
typedef struct u380_cmdq_mmio {
    volatile uint32_t id;                /* 0x00 */
    volatile uint32_t abi_version;       /* 0x04 */
    volatile uint32_t cap;               /* 0x08 */
    volatile uint32_t ctrl;              /* 0x0C */
    volatile uint32_t status;            /* 0x10 */
    volatile uint32_t queue_epoch;       /* 0x14 */
    volatile uint32_t cmd_base;          /* 0x18 */
    volatile uint32_t cmd_log2_depth;    /* 0x1C */
    volatile uint32_t cmd_prod;          /* 0x20 */
    volatile uint32_t cmd_cons;          /* 0x24 */
    volatile uint32_t rsp_base;          /* 0x28 */
    volatile uint32_t rsp_log2_depth;    /* 0x2C */
    volatile uint32_t rsp_prod;          /* 0x30 */
    volatile uint32_t rsp_cons;          /* 0x34 */
    volatile uint32_t doorbell;          /* 0x38 */
    volatile uint32_t irq_enable;        /* 0x3C */
    volatile uint32_t irq_status;        /* 0x40 */
    volatile uint32_t irq_ack;           /* 0x44 */
    volatile uint32_t irq_arm;           /* 0x48 */
    volatile uint32_t irq_threshold;     /* 0x4C */
    volatile uint32_t irq_timeout_cyc;   /* 0x50 */
    volatile uint32_t max_inflight;      /* 0x54 */
    volatile uint32_t fault_status;      /* 0x58 */
    volatile uint32_t fault_cookie;      /* 0x5C */
    volatile uint32_t reserved[8];       /* 0x60..0x7F */
} u380_cmdq_mmio_t;

/* ---- V0.9.8 Fixed Packet Context States (Spec 09 Section 2) ---- */
#define U380_PKT_STATE_FREE             0U
#define U380_PKT_STATE_RX_READY         1U
#define U380_PKT_STATE_WAIT_ENTRY       2U
#define U380_PKT_STATE_WAIT_COMPUTE     3U
#define U380_PKT_STATE_WAIT_DMA2        4U
#define U380_PKT_STATE_EGRESS_READY     5U
#define U380_PKT_STATE_ERROR            6U

/* ---- V0.9.8 DLM Layout Budget (Gate G7: 64 KiB DLM, DATA/Stack @ 0x1000A000) ---- */
#define U380_DLM_BASE_ADDR              0x10000000U
#define U380_DLM_ENTRY_SLOTS_OFF        0x0000U /* 2 x 8 x 32 B = 512 B fixed entry result slots */
#define U380_DLM_ENTRY_SLOTS_BYTES      512U
#define U380_DLM_SG_BANKS_END_OFF       0x7000U /* Existing SDI1_DLM_SG_DESC_BANK0/1 end at 0x7000 */
#define U380_DLM_CMD_RING_OFF           0x7000U /* 32 x 32 B = 1024 B (32 B aligned) */
#define U380_DLM_CMD_RING_BYTES         (U380_CMDQ_DEFAULT_DEPTH * sizeof(u380_cmd_desc_t))
#define U380_DLM_RSP_RING_OFF           0x7400U /* 32 x 32 B = 1024 B (32 B aligned) */
#define U380_DLM_RSP_RING_BYTES         (U380_CMDQ_DEFAULT_DEPTH * sizeof(u380_rsp_desc_t))
#define U380_DLM_DW_LLI_POOL_OFF        0x7800U /* 32 x 64 B = 2048 B (64 B aligned) */
#define U380_DLM_DW_LLI_POOL_BYTES      2048U
#define U380_DLM_PKT_CTX_POOL_OFF       0x8000U /* 16 x 128 B = 2048 B (64 B aligned) */
#define U380_DLM_PKT_CTX_POOL_BYTES     2048U
#define U380_DLM_DATA_STACK_START_OFF   0xA000U /* Linker DATA/BSS + downward shared stack (24 KiB) */

#define U380_DLM_ENTRY_SLOTS_ADDR       (U380_DLM_BASE_ADDR + U380_DLM_ENTRY_SLOTS_OFF)
#define U380_DLM_CMD_RING_ADDR          (U380_DLM_BASE_ADDR + U380_DLM_CMD_RING_OFF)
#define U380_DLM_RSP_RING_ADDR          (U380_DLM_BASE_ADDR + U380_DLM_RSP_RING_OFF)
#define U380_DLM_DW_LLI_POOL_ADDR       (U380_DLM_BASE_ADDR + U380_DLM_DW_LLI_POOL_OFF)
#define U380_DLM_PKT_CTX_POOL_ADDR      (U380_DLM_BASE_ADDR + U380_DLM_PKT_CTX_POOL_OFF)

/* ---- Hardware Memory Ordering & CPU-Local to DMA-Bus Address Mapping (Spec 09 Sec 5) ----
 *
 * 1. Real RV32 hardware barriers (NOT merely compiler memory clobbers):
 *    - Publish CMD (RAM write -> MMIO CMD_PROD/DOORBELL): u380_dma_publish_barrier() = fence w, o
 *    - Acquire RSP (MMIO RSP_PROD read -> RAM RSP/result read): u380_dma_acquire_barrier() = fence i, r
 *    - Idle ARM-before-recheck (MMIO IRQ_ARM=1 -> recheck MMIO/RAM): u380_dma_io_mb() = fence iorw, iorw
 *    Note: On systems with non-coherent D-cache (not present on N22 TCM DLM/SRAM),
 *    clean source/descriptor lines before publish and invalidate destination/RSP lines before acquire.
 *
 * 2. N22 CPU-local to DMA-bus address view:
 *    - In VP++ natacc_cmdq profile, N22 DLM (0x1000_0000), Shared SRAM (0x2000_0000), and
 *      HyperRAM (0x4000_0000) are 1:1 bus-mapped; silicon profiles with DLM slave aperture
 *      remapping override U380_N22_DLM_DMA_BUS_BASE at compile time.
 */
#ifndef U380_N22_DLM_DMA_BUS_BASE
#define U380_N22_DLM_DMA_BUS_BASE       U380_DLM_BASE_ADDR
#endif
#define U380_N22_DLM_SIZE_BYTES         (64U * 1024U)

static inline uint32_t u380_n22_cpu_to_dma_bus(uint32_t cpu_addr) {
    if (cpu_addr >= U380_DLM_BASE_ADDR &&
        cpu_addr < (U380_DLM_BASE_ADDR + U380_N22_DLM_SIZE_BYTES)) {
        return U380_N22_DLM_DMA_BUS_BASE + (cpu_addr - U380_DLM_BASE_ADDR);
    }
    return cpu_addr;
}

#if defined(__riscv)
static inline void u380_dma_publish_barrier(void) { __asm__ volatile("fence w, o" ::: "memory"); }
static inline void u380_dma_acquire_barrier(void) { __asm__ volatile("fence i, r" ::: "memory"); }
static inline void u380_dma_io_mb(void)           { __asm__ volatile("fence iorw, iorw" ::: "memory"); }
#else
static inline void u380_dma_publish_barrier(void) { __asm__ volatile("" ::: "memory"); }
static inline void u380_dma_acquire_barrier(void) { __asm__ volatile("" ::: "memory"); }
static inline void u380_dma_io_mb(void)           { __asm__ volatile("" ::: "memory"); }
#endif

/* ---- ABI Handshake Helper (Firmware-side capability & version check) ---- */
static inline int u380_cmdq_check_abi(const u380_cmdq_mmio_t *mmio, uint32_t required_caps) {
    if (!mmio) return -1;
    if (mmio->id != U380_CMDQ_ID_MAGIC) return -2;
    if (mmio->abi_version != U380_CMDQ_ABI_VERSION) return -3;
    if ((mmio->cap & required_caps) != required_caps) return -4;
    if (mmio->max_inflight == 0U) return -5;
    return 0;
}

/* ---- Reference RFC 1071 CSUM16 Helper (SSOT for C11/C++17 parity) ---- */
static inline uint16_t u380_cmdq_csum16_ref(const uint8_t *data, uint32_t len, uint32_t seed) {
    /* Pre-fold 32-bit seed into 16-bit one's complement sum to avoid 32-bit wrap carry loss */
    uint32_t sum = (seed & 0xFFFFU) + (seed >> 16);
    sum = (sum & 0xFFFFU) + (sum >> 16);
    uint32_t i = 0U;
    while (i + 1U < len) {
        sum += ((uint32_t)data[i] << 8) | (uint32_t)data[i + 1U];
        sum = (sum & 0xFFFFU) + (sum >> 16);
        i += 2U;
    }
    if (i < len) {
        sum += ((uint32_t)data[i] << 8);
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFU);
}

/* ---- Compile-Time C11 / C++17 ABI, Offset, Alignment & DLM Budget Guards ---- */
#ifdef __cplusplus
#define U380_CMDQ_STATIC_ASSERT(cond, msg) static_assert((cond), msg)
#else
#define U380_CMDQ_STATIC_ASSERT(cond, msg) _Static_assert((cond), msg)
#endif

/* Descriptor sizes & offsets */
U380_CMDQ_STATIC_ASSERT(sizeof(u380_cmd_desc_t) == 32U, "u380_cmd_desc_t must be 32 bytes");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, cookie) == 0x00U, "cmd.cookie offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, opcode) == 0x04U, "cmd.opcode offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, priority) == 0x06U, "cmd.priority offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, flags) == 0x07U, "cmd.flags offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, src_addr) == 0x08U, "cmd.src_addr offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, dst_addr) == 0x0CU, "cmd.dst_addr offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, length) == 0x10U, "cmd.length offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, param0) == 0x14U, "cmd.param0 offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, param1) == 0x18U, "cmd.param1 offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmd_desc_t, queue_epoch) == 0x1CU, "cmd.queue_epoch offset");

U380_CMDQ_STATIC_ASSERT(sizeof(u380_rsp_desc_t) == 32U, "u380_rsp_desc_t must be 32 bytes");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, cookie) == 0x00U, "rsp.cookie offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, queue_epoch) == 0x04U, "rsp.queue_epoch offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, status) == 0x08U, "rsp.status offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, completed_bytes) == 0x0CU, "rsp.completed_bytes offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, result0) == 0x10U, "rsp.result0 offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, result1) == 0x14U, "rsp.result1 offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, engine_cycles) == 0x18U, "rsp.engine_cycles offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_rsp_desc_t, detail) == 0x1CU, "rsp.detail offset");

/* MMIO register map size & offsets */
U380_CMDQ_STATIC_ASSERT(sizeof(u380_cmdq_regs_t) == U380_CMDQ_REG_SPACE_BYTES, "cmdq_regs size mismatch");
U380_CMDQ_STATIC_ASSERT(sizeof(u380_cmdq_mmio_t) == U380_CMDQ_REG_SPACE_BYTES, "cmdq_mmio size mismatch");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, id) == U380_CMDQ_REG_ID, "id offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, abi_version) == U380_CMDQ_REG_ABI_VERSION, "abi_version offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, cap) == U380_CMDQ_REG_CAP, "cap offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, ctrl) == U380_CMDQ_REG_CTRL, "ctrl offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, status) == U380_CMDQ_REG_STATUS, "status offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, queue_epoch) == U380_CMDQ_REG_QUEUE_EPOCH, "queue_epoch offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, cmd_base) == U380_CMDQ_REG_CMD_BASE, "cmd_base offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, cmd_prod) == U380_CMDQ_REG_CMD_PROD, "cmd_prod offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, rsp_base) == U380_CMDQ_REG_RSP_BASE, "rsp_base offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, rsp_prod) == U380_CMDQ_REG_RSP_PROD, "rsp_prod offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, doorbell) == U380_CMDQ_REG_DOORBELL, "doorbell offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, irq_arm) == U380_CMDQ_REG_IRQ_ARM, "irq_arm offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, max_inflight) == U380_CMDQ_REG_MAX_INFLIGHT, "max_inflight offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, fault_status) == U380_CMDQ_REG_FAULT_STATUS, "fault_status offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, fault_cookie) == U380_CMDQ_REG_FAULT_COOKIE, "fault_cookie offset");
U380_CMDQ_STATIC_ASSERT(offsetof(u380_cmdq_regs_t, reserved) == U380_CMDQ_REG_RESERVED_BASE, "reserved offset");

/* DLM layout alignment & non-overlap guards */
U380_CMDQ_STATIC_ASSERT((U380_DLM_ENTRY_SLOTS_OFF & 31U) == 0U, "entry slots must be 32 B aligned");
U380_CMDQ_STATIC_ASSERT((U380_DLM_CMD_RING_OFF & 31U) == 0U, "CMD ring must be 32 B aligned");
U380_CMDQ_STATIC_ASSERT((U380_DLM_RSP_RING_OFF & 31U) == 0U, "RSP ring must be 32 B aligned");
U380_CMDQ_STATIC_ASSERT((U380_DLM_DW_LLI_POOL_OFF & 63U) == 0U, "DW LLI pool must be 64 B aligned");
U380_CMDQ_STATIC_ASSERT((U380_DLM_PKT_CTX_POOL_OFF & 63U) == 0U, "PKT CTX pool must be 64 B aligned");
U380_CMDQ_STATIC_ASSERT(U380_DLM_CMD_RING_OFF >= U380_DLM_SG_BANKS_END_OFF, "CMD ring overlaps SG banks");
U380_CMDQ_STATIC_ASSERT(U380_DLM_CMD_RING_OFF + U380_DLM_CMD_RING_BYTES <= U380_DLM_RSP_RING_OFF, "CMD ring overlaps RSP ring");
U380_CMDQ_STATIC_ASSERT(U380_DLM_RSP_RING_OFF + U380_DLM_RSP_RING_BYTES <= U380_DLM_DW_LLI_POOL_OFF, "RSP ring overlaps DW LLI pool");
U380_CMDQ_STATIC_ASSERT(U380_DLM_DW_LLI_POOL_OFF + U380_DLM_DW_LLI_POOL_BYTES <= U380_DLM_PKT_CTX_POOL_OFF, "DW LLI pool overlaps PKT CTX pool");
U380_CMDQ_STATIC_ASSERT(U380_DLM_PKT_CTX_POOL_OFF + U380_DLM_PKT_CTX_POOL_BYTES <= U380_DLM_DATA_STACK_START_OFF, "PKT CTX pool overlaps DATA/stack");

#ifdef __cplusplus
}
#endif

#endif /* U380_CMD_RSP_SSOT_H */
