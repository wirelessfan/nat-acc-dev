/*
 * DW AXI DMAC driver for the U380 PS (N45) bring-up.
 *
 * Freestanding port of the silicon-validated DW AXI DMAC driver.
 * Register semantics, including the CHx_CFG vs
 * CHx_CFG2 selection by channel/handshake count, the lm_cpu_to_dma remap,
 * and the burst/width encodings, are unchanged from the proven source.
 * Platform glue is replaced by local equivalents:
 *   - io_in/out32/64        -> volatile accessors (no basic_io.h)
 *   - IRQ registration      -> plain handler storage; tests poll
 *                              dw_dma_is_idle(), PLIC wiring is out of
 *                              scope for this component
 *   - usleep                -> removed; callers bound waits with PLMT
 *                              ticks so an unhung bus cannot wedge them
 *   - memset/string.h       -> explicit zeroing (no libc)
 */
#ifndef __DW_DMA_H__
#define __DW_DMA_H__

#include <stdint.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

typedef void (*axi_dma_int_handler)(u32 intStatus);
typedef unsigned int lli_desc_address_t;

/* U380 DMA device map.
 * Bases: PERIPH 0x62000000 + 0x11000, PSSS 0x70000000 + 0x180000,
 * PHYSS 0x80000000 + 0x210000. Clock control: SOC_CU (0x60110000) +
 * TOP_DMA_CLK_CTRL(index 58) * 8. */
#define PLAT_TOP_DMA_BASE     0x62011000u
#define PLAT_PSSS_DMA_BASE    0x70180000u
#define PLAT_PHYSS_DMA_BASE   0x80210000u
#define PLAT_SOC_CU_BASE      0x60110000u
#define PLAT_TOP_DMA_CLK_CTRL_IDX 58u
#define PLAT_TOP_DMA_CLK_CTRL (PLAT_SOC_CU_BASE + PLAT_TOP_DMA_CLK_CTRL_IDX * 8u)

/* CPU-local -> bus (global) view of the PS local memories, matching the
 * validated remap table. HyperRAM at 0xA0000000 is not in the table:
 * both views share the same address (passthrough). */
#define PLAT_ILM_LOC  0x00500000u
#define PLAT_ILM_GLO  0x70000000u
#define PLAT_ILM_SIZE 0x30000u    /* 192K */
#define PLAT_DLM_LOC  0x00580000u
#define PLAT_DLM_GLO  0x70040000u
#define PLAT_DLM_SIZE 0x20000u    /* 128K */

/* Bus (SYS) view of the PS L2RAM. The address map gives 0x7FFD0000 while
 * the validated remap table used 0x7FF10000; dma_test probes which
 * view actually aliases the PS-local L2 and installs the winner with
 * lm_cpu_to_dma_set_l2_base() before any DMA runs. The driver falls back
 * to the address-map value when no probe result is installed. */
#define PLAT_L2_LOC     0x20010000u
#define PLAT_L2_GLO_ADDRMAP 0x7FFD0000u
#define PLAT_L2_GLO_REMAP 0x7FF10000u
#define PLAT_L2_GLO     PLAT_L2_GLO_ADDRMAP
#define PLAT_L2_SIZE    0x30000u    /* 192K */

#define COMMON_REG_LEN  0x100
#define CHAN_REG_LEN    0x100

/* Common registers offset */
#define DMAC_ID              0x000
#define DMAC_COMPVER         0x008
#define DMAC_CFG             0x010
#define DMAC_CHEN            0x018
#define DMAC_CHEN_L          0x018
#define DMAC_CHEN_H          0x01C
#define DMAC_CHSUSPREG       0x020
#define DMAC_CHABORTREG      0x028
#define DMAC_INTSTATUS       0x030
#define DMAC_COMMON_INTCLEAR 0x038
#define DMAC_RESET           0x058

/* Channel registers offset */
#define CH_SAR               0x000
#define CH_DAR               0x008
#define CH_BLOCK_TS          0x010
#define CH_CTL               0x018
#define CH_CTL_L             0x018
#define CH_CTL_H             0x01C
#define CH_CFG               0x020
#define CH_CFG_L             0x020
#define CH_CFG_H             0x024
#define CH_LLP               0x028
#define CH_STATUS            0x030
#define CH_SWHSSRC           0x038
#define CH_SWHSDST           0x040
#define CH_BLK_TFR_RESUMEREQ 0x048
#define CH_AXI_ID            0x050
#define CH_AXI_QOS           0x058
#define CH_SSTAT             0x060
#define CH_DSTAT             0x068
#define CH_INTSTATUS_ENA     0x080
#define CH_INTSTATUS         0x088
#define CH_INTSIGNAL_ENA     0x090
#define CH_INTCLEAR          0x098

/* DMAC_CFG */
#define DMAC_EN_POS 0
#define DMAC_EN_MASK (1u << DMAC_EN_POS)
#define INT_EN_POS 1
#define INT_EN_MASK (1u << INT_EN_POS)

/* DMAC_CHEN */
#define DMAC_CHAN_EN_SHIFT     0
#define DMAC_CHAN_EN_WE_SHIFT  8
#define DMAC_CHAN_EN2_WE_SHIFT 16

/* CH_CTL_H */
#define CH_CTL_H_ARLEN_EN (1u << 6)
#define CH_CTL_H_ARLEN_POS 7
#define CH_CTL_H_AWLEN_EN (1u << 15)
#define CH_CTL_H_AWLEN_POS 16
#define CH_CTL_H_LLI_LAST  (1u << 30)
#define CH_CTL_H_LLI_VALID (1u << 31)

/* CH_CTL_L */
#define CH_CTL_L_DST_MSIZE_POS  18
#define CH_CTL_L_SRC_MSIZE_POS  14
#define CH_CTL_L_DST_WIDTH_POS  11
#define CH_CTL_L_SRC_WIDTH_POS  8
#define CH_CTL_L_DST_INC_POS    6
#define CH_CTL_L_SRC_INC_POS    4

enum {
    DWAXIDMAC_ARWLEN_1  = 0,
    DWAXIDMAC_ARWLEN_2  = 1,
    DWAXIDMAC_ARWLEN_4  = 3,
    DWAXIDMAC_ARWLEN_8  = 7,
    DWAXIDMAC_ARWLEN_16 = 15,
    DWAXIDMAC_ARWLEN_32 = 31,
    DWAXIDMAC_ARWLEN_64 = 63,
    DWAXIDMAC_ARWLEN_128 = 127,
    DWAXIDMAC_ARWLEN_256 = 255
};

/* Sentinel for the tfr functions' axi_burst_len param: do NOT set
 * ARLEN_EN/AWLEN_EN (fields stay 0). Per the SG2002 TRM the hardware then
 * picks any burst length <= DMAX_CHx_MAX_AMBA_BURST_LENGTH - use this to
 * probe the IP's true maximum burst instead of guessing ARLEN values. */
#define DWAXIDMAC_AXILEN_HW 0xFFu

typedef enum dmac_burst_trans_length {
    DWAXIDMAC_BURST_TRANS_LEN_1 = 0,
    DWAXIDMAC_BURST_TRANS_LEN_4,
    DWAXIDMAC_BURST_TRANS_LEN_8,
    DWAXIDMAC_BURST_TRANS_LEN_16,
    DWAXIDMAC_BURST_TRANS_LEN_32,
    DWAXIDMAC_BURST_TRANS_LEN_64,
    DWAXIDMAC_BURST_TRANS_LEN_128,
    DWAXIDMAC_BURST_TRANS_LEN_256,
    DWAXIDMAC_BURST_TRANS_LEN_512,
    DWAXIDMAC_BURST_TRANS_LEN_1024
} dmac_burst_trans_length_t;

typedef enum dmac_transfer_width {
    DWAXIDMAC_TR_WIDTH_LEN_8 = 0,
    DWAXIDMAC_TR_WIDTH_LEN_16,
    DWAXIDMAC_TR_WIDTH_LEN_32,
    DWAXIDMAC_TR_WIDTH_LEN_64
} dmac_transfer_width_t;

enum {
    DWAXIDMAC_CH_CTL_L_INC = 0,
    DWAXIDMAC_CH_CTL_L_NOINC
};

/* CH_CFG_H */
#define CH_CFG_H_PRIORITY_POS   17
#define CH_CFG_H_DST_PER_POS    12
#define CH_CFG_H_SRC_PER_POS    7
#define CH_CFG_H_HS_SEL_DST_POS 4
#define CH_CFG_H_HS_SEL_SRC_POS 3
#define CH_CFG_H_TT_FC_POS      0
enum {
    DWAXIDMAC_HS_SEL_HW = 0,
    DWAXIDMAC_HS_SEL_SW
};
enum {
    DWAXIDMAC_TT_FC_MEM_TO_MEM_DMAC = 0,
    DWAXIDMAC_TT_FC_MEM_TO_PER_DMAC,
    DWAXIDMAC_TT_FC_PER_TO_MEM_DMAC,
    DWAXIDMAC_TT_FC_PER_TO_PER_DMAC,
    DWAXIDMAC_TT_FC_PER_TO_MEM_SRC,
    DWAXIDMAC_TT_FC_PER_TO_PER_SRC,
    DWAXIDMAC_TT_FC_MEM_TO_PER_DST,
    DWAXIDMAC_TT_FC_PER_TO_PER_DST
};

/* CH_CFG_L */
#define CH_CFG_L_DST_MULTBLK_TYPE_POS 2
#define CH_CFG_L_SRC_MULTBLK_TYPE_POS 0
/* CH_CFG2 */
#define CH_CFG2_L_SRC_PER_POS 4
#define CH_CFG2_L_DST_PER_POS 11
#define CH_CFG2_H_TT_FC_POS 0
#define CH_CFG2_H_HS_SEL_SRC_POS 3
#define CH_CFG2_H_HS_SEL_DST_POS 4

/* CHx_CFG outstanding-request-limit fields (values = requests - 1, 0..15).
 * Verified against the SG2002 TRM v1.02 (sophgo-doc, Table 11.25 CHx_CFG
 * @0x120, p.197) of the same Synopsys DW_axi_dmac IP in the same 8-channel
 * register-map variant used here: SRC_OSR_LMT at 64-bit CFG[58:55] and
 * DST_OSR_LMT at CFG[62:59] (= CFG_H bits [26:23]/[30:27]), R/W, reset 0,
 * "Limit = field + 1, max 16 outstanding". No U380 document we hold names
 * the location, so dw_axi_dma_probe_osr_lmt() still confirms it by
 * write/readback before the fields are trusted; until probed they stay at
 * reset (0 = 1 outstanding), which is the behavior the 2026-09-28 matrix
 * ran with. See u380_arch/DMA_OUTSTANDING.md. */
#define CH_CFG_H_SRC_OSR_LMT_POS 23u
#define CH_CFG_H_DST_OSR_LMT_POS 27u
#define CH_CFG_L_SRC_OSR_LMT_POS 20u
#define CH_CFG_L_DST_OSR_LMT_POS 24u
#define CH_CFG_OSR_LMT_NONE  0u /* not probed / not present */
#define CH_CFG_OSR_LMT_CFG_H 1u
#define CH_CFG_OSR_LMT_CFG_L 2u

enum {
    DWAXIDMAC_MBLK_TYPE_CONTIGUOUS = 0,
    DWAXIDMAC_MBLK_TYPE_RELOAD,
    DWAXIDMAC_MBLK_TYPE_SHADOW_REG,
    DWAXIDMAC_MBLK_TYPE_LL
};

enum {
    DWAXIDMAC_IRQ_NONE     = 0,
    DWAXIDMAC_IRQ_BLOCK_TRF = (1u << 0),
    DWAXIDMAC_IRQ_DMA_TRF   = (1u << 1),
    DWAXIDMAC_IRQ_ALL_ERR   = 0x1FE0u
};

typedef enum {
    MEMORY_TO_DEV,
    DEV_TO_MEMORY,
    MEMORY_TO_MEMORY
} TRF_WAY;

typedef struct dev_config {
    uint32_t dev_id;
    uint32_t chan_id;
    uint32_t irqn;
    uint32_t per_id;
} DEV_CONFIG;

/* DMA device ids */
#define DEV_TOP_DMA_ID   0u
#define DEV_PSSS_DMA_ID  1u
#define DEV_PHYSS_DMA_ID 2u
#define DEV_INSTANCE_NUM 3u

/* Channel counts per device: TOP 4, PSSS 4, PHYSS 2 */
#define DEV_TOP_DMA_CHAN_NUM  4u
#define DEV_PSSS_DMA_CHAN_NUM 4u
#define DEV_PHYSS_DMA_CHAN_NUM 2u
#define DEV_DMA_CHAN_NUM_MAX  4u
#define DEV_TOP_DMA_REQ_NUM   20u
#define DEV_PSSS_DMA_REQ_NUM  4u
#define DEV_PHYSS_DMA_REQ_NUM 0u

struct axi_dma_chan_config {
    u8 dst_multblk_type;
    u8 src_multblk_type;
    u8 dst_per;
    u8 src_per;
    u8 tt_fc;
    u8 prior;
    u8 hs_sel_dst;
    u8 hs_sel_src;
    u8 rd_uid;
    u8 wr_uid;
    u8 src_osr_lmt; /* outstanding read requests - 1; 0 = 1 (reset) */
    u8 dst_osr_lmt; /* outstanding write requests - 1; 0 = 1 (reset) */
};

struct axi_dma_chan_ctl {
    u8 arlen;
    u8 awlen;
    u8 dst_msize;
    u8 src_msize;
    u8 dst_tr_width;
    u8 src_tr_width;
};

struct axi_dma_hw_desc {
    u32 src;
    u32 dst;
    u32 len;
    u32 direction;
    u32 ioc_en;
};

typedef struct axi_dma_chan {
    void *chip;
    u8 *chan_regs;
    u32 id;
    u32 irq;
    u32 inten;
    axi_dma_int_handler handler;
    /* persistent perf state (set via dw_axi_dma_set_perf(); the tfr calls
     * no longer touch ARLEN/AWLEN or OSR_LMT so these stick). */
    u8 perf_axi_burst_len; /* CHx_CTL_H ARLEN/AWLEN value; 0xFF = HW-chosen */
    u8 perf_osr_lmt;       /* SRC/DST OSR_LMT register value (0 = 1 outst.) */
    u8 perf_valid;         /* perf registers programmed at least once */
} DW_DMA_CHAN;

typedef struct axi_dma_chip {
    u8 *regs;
    u32 reg_map_8_channels;
    u32 hw_handshake_16_interfaces;
    u32 hasInit;
    u8 osr_cfg; /* CH_CFG_OSR_LMT_* : where the OSR_LMT fields live */
    DW_DMA_CHAN chan[DEV_DMA_CHAN_NUM_MAX];
} DW_DMA_C;

/* LLI descriptor layout, 64B aligned */
typedef struct axi_dma_lli_desc {
    u32 CHx_SAR_L;
    u32 CHx_SAR_H;
    u32 CHx_DAR_L;
    u32 CHx_DAR_H;
    u32 CHx_BLOCK_TS;
    u32 Reserved0;
    u32 CHx_LLP_L;
    u32 CHx_LLP_H;
    u32 CHx_CTL_L;
    u32 CHx_CTL_H;
    u32 CHx_SSTAT;
    u32 CHx_DSTAT;
    u32 CHx_LLP_STATUS_L;
    u32 CHx_LLP_STATUS_H;
    u32 Reserved1;
    u32 Reserved2;
} __attribute__((aligned(64))) DW_DMA_LLI_DESC;

/* API */
void dw_axi_dma_reset(u32 dev_id);
void dw_axi_dma_init(u32 dev_id);
void dw_axi_dma_chan_init(DEV_CONFIG *config);
void dw_axi_chan_disable(DEV_CONFIG *config);
void dw_axi_chan_irq_clear(DEV_CONFIG *config, u32 irq_mask);
u32  dw_axi_dma_get_cur_src_addr(DEV_CONFIG *config);
u32  dw_axi_dma_get_cur_dst_addr(DEV_CONFIG *config);
u32  dw_axi_dma_get_block_ts(DEV_CONFIG *config);
u32  dw_axi_dma_irq_read(DEV_CONFIG *config);

/* axi_burst_len: CHx_CTL_H ARLEN/AWLEN field value (= beats - 1, e.g.
 * DWAXIDMAC_ARWLEN_16; the reference code hardcoded ARWLEN_4). Must stay
 * within the burst the SRC/DST_MSIZE chunk can hold (docx configs keep
 * MSIZE=0x7=256 transactions for every AXI length up to 16 beats).
 * osr_lmt: outstanding AXI request limit - 1 programmed to both SRC and
 * DST OSR_LMT (needs dw_axi_dma_probe_osr_lmt() to have found the field;
 * 0 = 1 outstanding = pre-probe behavior). */
/* Original (pre-2026-09-29) signatures - restored for backward
 * compatibility. ARLEN/AWLEN and OSR_LMT are NOT written here anymore;
 * they come from the channel's persistent perf state set by
 * dw_axi_dma_set_perf() (chan_init defaults to ARWLEN_4 / 1 outstanding,
 * which is exactly what the original code programmed every call). */
void dw_axi_dma_single_mode_tfr(DEV_CONFIG *config,
                                struct axi_dma_hw_desc *desc,
                                dmac_burst_trans_length_t dma_burst_size,
                                dmac_transfer_width_t dma_tfr_size);

void dw_axi_dma_lli_tfr(DEV_CONFIG *config,
                        struct axi_dma_hw_desc *desc,
                        lli_desc_address_t lli_mem_location,
                        u32 itemNum,
                        dmac_burst_trans_length_t dma_burst_size,
                        dmac_transfer_width_t dma_tfr_size,
                        u32 cyclic_mode);

/* Explicit-perf variants (outstanding matrix etc.). These program
 * ARLEN/AWLEN and OSR_LMT for this transfer AND leave the values in the
 * channel's persistent state. */
void dw_axi_dma_single_mode_tfr_ex(DEV_CONFIG *config,
                                   struct axi_dma_hw_desc *desc,
                                   dmac_burst_trans_length_t dma_burst_size,
                                   dmac_transfer_width_t dma_tfr_size,
                                   u8 axi_burst_len, u8 osr_lmt);

void dw_axi_dma_lli_tfr_ex(DEV_CONFIG *config,
                           struct axi_dma_hw_desc *desc,
                           lli_desc_address_t lli_mem_location,
                           u32 itemNum,
                           dmac_burst_trans_length_t dma_burst_size,
                           dmac_transfer_width_t dma_tfr_size,
                           u32 cyclic_mode,
                           u8 axi_burst_len, u8 osr_lmt);

/* Per-channel perf setup - the standalone performance-parameter interface.
 * Programs ARLEN/AWLEN (CHx_CTL_H) and SRC/DST OSR_LMT (CHx_CFG) once;
 * subsequent original-signature tfr calls keep using them. Channel must be
 * idle. axi_burst_len: beats-1 (0xFF = HW-chosen); osr_lmt: limit-1. */
void dw_axi_dma_set_perf(DEV_CONFIG *config, u8 axi_burst_len, u8 osr_lmt);

/* ---- high-level sync copy channel (saves CPU MIPS per transfer) ----
 * dw_dma_syncch_init: bring the channel up once (dma init, chan init,
 * OSR probe, perf programming). dw_dma_memcpy_sync then runs a blocking
 * M2M copy per call - no descriptor/DEV_CONFIG plumbing on the hot path.
 * Addresses and bytes must be aligned to the transfer-width granularity
 * (1 << width bytes: 1/2/4/8 for TR_WIDTH 8/16/32/64): the block size is
 * rounded up to whole beats, so a smaller contract would over-transfer
 * past the buffer end. Returns 0 on success, -1 uninit/range, -2
 * alignment, -3 timeout. */
int dw_dma_syncch_init(uint16_t chan_id, uint32_t dev_id,
                       uint8_t axi_burst_len, uint8_t osr_lmt,
                       dmac_burst_trans_length_t msize,
                       dmac_transfer_width_t width);
int dw_dma_memcpy_sync(uint16_t chan_id, uint32_t dst_addr,
                       uint32_t src_addr, uint32_t bytes);

/* Locate the CHx_CFG OSR_LMT fields by write/readback (channel disabled,
 * register restored afterwards). Returns the resolved CH_CFG_OSR_LMT_*
 * location and stores it in the chip state; CH_CFG_OSR_LMT_NONE = neither
 * candidate location reads back and OSR stays at reset (1 outstanding). */
u32 dw_axi_dma_probe_osr_lmt(u32 dev_id);

/* Poll helpers: dw_dma_is_idle() returns non-zero once the channel has
 * self-disabled (transfer completed). The caller owns the timeout budget. */
u32 dw_dma_is_idle(DEV_CONFIG *config);
void dw_axi_dma_chan_abort(DEV_CONFIG *config);

/* Register base for a device (0 on invalid id). Lets the bring-up test
 * probe DMAC_ID/COMPVER under its own fault guard before configuring. */
u32 dw_dma_reg_base(u32 dev_id);

/* CPU-local address -> DMA-view address (ILM/DLM remap; L2 uses the
 * runtime-probed base; other ranges are identity). */
u32 lm_cpu_to_dma(u32 cpu_addr);

/* Install the bus-view base for the PS L2RAM (see PLAT_L2_GLO_*). */
void lm_cpu_to_dma_set_l2_base(u32 bus_base);

#endif /* __DW_DMA_H__ */
