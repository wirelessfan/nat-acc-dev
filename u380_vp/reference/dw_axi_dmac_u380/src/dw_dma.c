/*
 * DW AXI DMAC driver, U380 port. Register logic follows the
 * silicon-validated reference implementation; platform glue (io_in/out,
 * irq_ctrl, usleep, memset) is replaced with freestanding equivalents.
 * Fault-guard-based probing lives in the test, not here: the driver
 * performs plain accesses only.
 */
#include <stdint.h>
#include <stddef.h>

#include "dw_dma.h"

static DW_DMA_C dwdmac[DEV_INSTANCE_NUM];

/* Bus-view base of the PS L2RAM. The address map and the validated
 * remap table disagree (see PLAT_L2_GLO_*); dma_test resolves the actual
 * view at runtime and installs it via lm_cpu_to_dma_set_l2_base(). Defaults
 * to the address-map value. */
static u32 g_l2_dma_base = PLAT_L2_GLO;

void lm_cpu_to_dma_set_l2_base(u32 bus_base)
{
    g_l2_dma_base = bus_base;
}

/* CPU-local -> bus view table (PS N45 columns of the validated remap
 * table; the PHY view differs only in base offsets). The L2 row is handled
 * separately so its bus base can be switched at runtime. */
static const struct {
    uint32_t cpu_begin;
    uint32_t cpu_end;
    uint32_t dma_base;
} g_cpu2dma_remap_table[] = {
    { PLAT_ILM_LOC, PLAT_ILM_LOC + PLAT_ILM_SIZE - 1, PLAT_ILM_GLO },
    { PLAT_DLM_LOC, PLAT_DLM_LOC + PLAT_DLM_SIZE - 1, PLAT_DLM_GLO },
};

uint32_t lm_cpu_to_dma(uint32_t cpu_addr)
{
    if (cpu_addr >= PLAT_L2_LOC &&
        cpu_addr <= PLAT_L2_LOC + PLAT_L2_SIZE - 1u) {
        return g_l2_dma_base + (cpu_addr - PLAT_L2_LOC);
    }
    for (uint32_t i = 0u; i < sizeof(g_cpu2dma_remap_table) /
                            sizeof(g_cpu2dma_remap_table[0]); i++) {
        if (cpu_addr >= g_cpu2dma_remap_table[i].cpu_begin &&
            cpu_addr <= g_cpu2dma_remap_table[i].cpu_end) {
            return g_cpu2dma_remap_table[i].dma_base +
                   (cpu_addr - g_cpu2dma_remap_table[i].cpu_begin);
        }
    }
    return cpu_addr; /* passthrough: includes HyperRAM 0xA000_0000 */
}

static inline void io_w32(uintptr_t addr, u32 val)
{
    *(volatile uint32_t *)addr = val;
}

static inline u32 io_r32(uintptr_t addr)
{
    return *(volatile uint32_t *)addr;
}

static inline void io_w64(uintptr_t addr, u64 val)
{
    *(volatile uint64_t *)addr = val;
}

static inline u64 io_r64(uintptr_t addr)
{
    return *(volatile uint64_t *)addr;
}

static inline void axi_dma_iowrite32(DW_DMA_C *chip, u32 reg, u32 val)
{
    io_w32((uintptr_t)(chip->regs + reg), val);
}

static inline u32 axi_dma_ioread32(DW_DMA_C *chip, u32 reg)
{
    return io_r32((uintptr_t)(chip->regs + reg));
}

static inline void axi_chan_iowrite32(DW_DMA_CHAN *chan, u32 reg, u32 val)
{
    io_w32((uintptr_t)(chan->chan_regs + reg), val);
}

static inline u32 axi_chan_ioread32(DW_DMA_CHAN *chan, u32 reg)
{
    return io_r32((uintptr_t)(chan->chan_regs + reg));
}

static inline void axi_chan_cfg_write(DW_DMA_C *chip, DW_DMA_CHAN *chan,
                                      struct axi_dma_chan_config *config)
{
    u32 cfg_lo, cfg_hi;
    u32 lo_mask, hi_mask;

    cfg_lo = axi_chan_ioread32(chan, CH_CFG_L);
    cfg_hi = axi_chan_ioread32(chan, CH_CFG_H);

    /* CHx_CFG vs CHx_CFG2 layout is selected by channel count and
     * handshake interface count; peripheral ids occupy 5 bits. */
    if (chip->reg_map_8_channels && chip->hw_handshake_16_interfaces) {
        lo_mask = 0xFu;
        cfg_lo = (cfg_lo & ~lo_mask) |
                 (u32)(config->dst_multblk_type << CH_CFG_L_DST_MULTBLK_TYPE_POS) |
                 (u32)(config->src_multblk_type << CH_CFG_L_SRC_MULTBLK_TYPE_POS);
        hi_mask = 0x1FF9Fu;
        cfg_hi = (cfg_hi & ~hi_mask) |
                 (u32)(config->tt_fc << CH_CFG_H_TT_FC_POS) |
                 (u32)(config->hs_sel_src << CH_CFG_H_HS_SEL_SRC_POS) |
                 (u32)(config->hs_sel_dst << CH_CFG_H_HS_SEL_DST_POS) |
                 (u32)(config->src_per << CH_CFG_H_SRC_PER_POS) |
                 (u32)(config->dst_per << CH_CFG_H_DST_PER_POS);
    } else {
        lo_mask = 0xF91Fu;
        cfg_lo = (cfg_lo & ~lo_mask) |
                 (u32)(config->dst_multblk_type << CH_CFG_L_DST_MULTBLK_TYPE_POS) |
                 (u32)(config->src_multblk_type << CH_CFG_L_SRC_MULTBLK_TYPE_POS) |
                 (u32)(config->src_per << CH_CFG2_L_SRC_PER_POS) |
                 (u32)(config->dst_per << CH_CFG2_L_DST_PER_POS);
        hi_mask = 0x1Fu;
        cfg_hi = (cfg_hi & ~hi_mask) |
                 (u32)(config->tt_fc << CH_CFG2_H_TT_FC_POS) |
                 (u32)(config->hs_sel_src << CH_CFG2_H_HS_SEL_SRC_POS) |
                 (u32)(config->hs_sel_dst << CH_CFG2_H_HS_SEL_DST_POS);
    }

    /* OSR_LMT location is resolved by dw_axi_dma_probe_osr_lmt(); without
     * a probe result the fields stay untouched (reset = 1 outstanding). */
    if (chip->osr_cfg == CH_CFG_OSR_LMT_CFG_H) {
        cfg_hi = (cfg_hi & ~((0xFu << CH_CFG_H_SRC_OSR_LMT_POS) |
                             (0xFu << CH_CFG_H_DST_OSR_LMT_POS))) |
                 (u32)(config->src_osr_lmt << CH_CFG_H_SRC_OSR_LMT_POS) |
                 (u32)(config->dst_osr_lmt << CH_CFG_H_DST_OSR_LMT_POS);
    } else if (chip->osr_cfg == CH_CFG_OSR_LMT_CFG_L) {
        cfg_lo = (cfg_lo & ~((0xFu << CH_CFG_L_SRC_OSR_LMT_POS) |
                             (0xFu << CH_CFG_L_DST_OSR_LMT_POS))) |
                 (u32)(config->src_osr_lmt << CH_CFG_L_SRC_OSR_LMT_POS) |
                 (u32)(config->dst_osr_lmt << CH_CFG_L_DST_OSR_LMT_POS);
    }

    axi_chan_iowrite32(chan, CH_CFG_L, cfg_lo);
    axi_chan_iowrite32(chan, CH_CFG_H, cfg_hi);
}

static inline void axi_chan_irq_enable(DW_DMA_CHAN *chan, u32 irq_mask)
{
    axi_chan_iowrite32(chan, CH_INTSTATUS_ENA, irq_mask);
}

static inline void axi_dmac_enable(DW_DMA_C *chip)
{
    u32 val = axi_dma_ioread32(chip, DMAC_CFG);
    val |= DMAC_EN_MASK;
    axi_dma_iowrite32(chip, DMAC_CFG, val);
}

static inline void axi_dmac_irq_enable(DW_DMA_C *chip)
{
    u32 val = axi_dma_ioread32(chip, DMAC_CFG);
    val |= INT_EN_MASK;
    axi_dma_iowrite32(chip, DMAC_CFG, val);
}

uint32_t dw_dma_reg_base(uint32_t dev_id)
{
    switch (dev_id) {
    case DEV_TOP_DMA_ID:  return PLAT_TOP_DMA_BASE;
    case DEV_PSSS_DMA_ID: return PLAT_PSSS_DMA_BASE;
    case DEV_PHYSS_DMA_ID: return PLAT_PHYSS_DMA_BASE;
    default:              return 0u;
    }
}

static void dw_dma_chip_setup(uint32_t dev_id)
{
    DW_DMA_C *dmac = &dwdmac[dev_id];

    if (dev_id == DEV_TOP_DMA_ID) {
        dmac->regs = (u8 *)(uintptr_t)PLAT_TOP_DMA_BASE;
        dmac->reg_map_8_channels = DEV_TOP_DMA_CHAN_NUM <= 8u ? 1u : 0u;
        dmac->hw_handshake_16_interfaces = DEV_TOP_DMA_REQ_NUM <= 16u ? 1u : 0u;
    } else if (dev_id == DEV_PSSS_DMA_ID) {
        dmac->regs = (u8 *)(uintptr_t)PLAT_PSSS_DMA_BASE;
        dmac->reg_map_8_channels = DEV_PSSS_DMA_CHAN_NUM <= 8u ? 1u : 0u;
        dmac->hw_handshake_16_interfaces = DEV_PSSS_DMA_REQ_NUM <= 16u ? 1u : 0u;
    } else {
        dmac->regs = (u8 *)(uintptr_t)PLAT_PHYSS_DMA_BASE;
        dmac->reg_map_8_channels = DEV_PHYSS_DMA_CHAN_NUM <= 8u ? 1u : 0u;
        dmac->hw_handshake_16_interfaces = DEV_PHYSS_DMA_REQ_NUM <= 16u ? 1u : 0u;
    }
}

void dw_axi_dma_reset(u32 dev_id)
{
    DW_DMA_C *dmac = &dwdmac[dev_id];

    dw_dma_chip_setup(dev_id);
    dmac->hasInit = 0u;
    axi_dma_iowrite32(dmac, DMAC_RESET, 1u);
}

void dw_axi_dma_init(u32 dev_id)
{
    DW_DMA_C *dmac = &dwdmac[dev_id];

    dw_dma_chip_setup(dev_id);
    dmac->hasInit = axi_dma_ioread32(dmac, DMAC_CFG);
    if (dmac->hasInit & 0x1u) {
        return;
    }
    axi_dmac_irq_enable(dmac);
    axi_dmac_enable(dmac);
}

void dw_axi_dma_chan_init(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    chan->chip = dmac;
    chan->id = config->chan_id;
    chan->chan_regs = (u8 *)(uintptr_t)(CHAN_REG_LEN * config->chan_id +
                                        COMMON_REG_LEN +
                                        (uintptr_t)dmac->regs);

    /* Default perf = what the original code programmed on every transfer
     * (AR/AWLEN=4, OSR at reset = 1 outstanding) so pre-refactor callers
     * see identical behavior through the restored 4-parameter signature. */
    chan->perf_axi_burst_len = 4u;
    chan->perf_osr_lmt = 0u;
    chan->perf_valid = 0u;
    dw_axi_dma_set_perf(config, 4u, 0u);
}

u32 dw_axi_dma_probe_osr_lmt(u32 dev_id)
{
    DW_DMA_C *dmac = &dwdmac[dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[0];
    u32 orig, test, mask;

    dmac->osr_cfg = CH_CFG_OSR_LMT_NONE;

    /* Both candidates are 4-bit src/dst pairs; the write/readback uses a
     * non-symmetric pattern so a hard-wired 0 field fails the check. The
     * channel is disabled (post reset / between transfers) and the
     * register is restored, so a miss on a wrong-but-writable field is
     * benign - cfg_write() rewrites the whole word on every transfer. */
    mask = (0xFu << CH_CFG_H_SRC_OSR_LMT_POS) |
           (0xFu << CH_CFG_H_DST_OSR_LMT_POS);
    test = (0x5u << CH_CFG_H_SRC_OSR_LMT_POS) |
           (0xAu << CH_CFG_H_DST_OSR_LMT_POS);
    orig = axi_chan_ioread32(chan, CH_CFG_H);
    axi_chan_iowrite32(chan, CH_CFG_H, (orig & ~mask) | test);
    if ((axi_chan_ioread32(chan, CH_CFG_H) & mask) == test) {
        axi_chan_iowrite32(chan, CH_CFG_H, orig);
        dmac->osr_cfg = CH_CFG_OSR_LMT_CFG_H;
        return CH_CFG_OSR_LMT_CFG_H;
    }
    axi_chan_iowrite32(chan, CH_CFG_H, orig);

    mask = (0xFu << CH_CFG_L_SRC_OSR_LMT_POS) |
           (0xFu << CH_CFG_L_DST_OSR_LMT_POS);
    test = (0x5u << CH_CFG_L_SRC_OSR_LMT_POS) |
           (0xAu << CH_CFG_L_DST_OSR_LMT_POS);
    orig = axi_chan_ioread32(chan, CH_CFG_L);
    axi_chan_iowrite32(chan, CH_CFG_L, (orig & ~mask) | test);
    if ((axi_chan_ioread32(chan, CH_CFG_L) & mask) == test) {
        axi_chan_iowrite32(chan, CH_CFG_L, orig);
        dmac->osr_cfg = CH_CFG_OSR_LMT_CFG_L;
        return CH_CFG_OSR_LMT_CFG_L;
    }
    axi_chan_iowrite32(chan, CH_CFG_L, orig);

    return CH_CFG_OSR_LMT_NONE; /* neither candidate: OSR stays at reset */
}

void dw_axi_chan_disable(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];
    u32 val;

    val = axi_dma_ioread32(chan->chip, DMAC_CHEN);
    val &= ~((1u << chan->id) << DMAC_CHAN_EN_SHIFT);
    if (dmac->reg_map_8_channels)
        val |= (1u << chan->id) << DMAC_CHAN_EN_WE_SHIFT;
    else
        val |= (1u << chan->id) << DMAC_CHAN_EN2_WE_SHIFT;
    axi_dma_iowrite32(chan->chip, DMAC_CHEN, val);
}

static void axi_chan_enable(DW_DMA_CHAN *chan)
{
    DW_DMA_C *dmac = (DW_DMA_C *)chan->chip;
    u32 val = axi_dma_ioread32(dmac, DMAC_CHEN);

    if (dmac->reg_map_8_channels)
        val |= (1u << chan->id) << DMAC_CHAN_EN_SHIFT |
               (1u << chan->id) << DMAC_CHAN_EN_WE_SHIFT;
    else
        val |= (1u << chan->id) << DMAC_CHAN_EN_SHIFT |
               (1u << chan->id) << DMAC_CHAN_EN2_WE_SHIFT;
    axi_dma_iowrite32(dmac, DMAC_CHEN, val);
}

void dw_axi_dma_chan_abort(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    dw_axi_chan_disable(config);

    /* CHABORTREG: abort bit at chan->id, write-enable at id+8 (8-channel
     * register map) or id+16 (16-channel map). */
    u32 we_pos = dmac->reg_map_8_channels ? 8u : 16u;
    u32 val = axi_dma_ioread32(chan->chip, DMAC_CHABORTREG);
    val |= (1u << chan->id) | (1u << (chan->id + we_pos));
    axi_dma_iowrite32(chan->chip, DMAC_CHABORTREG, val);

    uint32_t spins = 0u;
    do {
        val = axi_dma_ioread32(chan->chip, DMAC_CHABORTREG);
        val = (val >> chan->id) & 0x1u;
        if (++spins > 0x100000u) {
            break; /* bounded wait */
        }
    } while (val);
}

void dw_axi_chan_irq_clear(DEV_CONFIG *config, u32 irq_mask)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    axi_chan_iowrite32(chan, CH_INTCLEAR, irq_mask);
}

u32 dw_axi_dma_irq_read(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    return axi_chan_ioread32(chan, CH_INTSTATUS);
}

u32 dw_axi_dma_get_cur_src_addr(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    return axi_chan_ioread32(chan, CH_SAR);
}

u32 dw_axi_dma_get_cur_dst_addr(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    return axi_chan_ioread32(chan, CH_DAR);
}

u32 dw_axi_dma_get_block_ts(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    return axi_chan_ioread32(chan, CH_BLOCK_TS);
}

u32 dw_dma_is_idle(DEV_CONFIG *config)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];
    u32 state;

    state = axi_dma_ioread32((DW_DMA_C *)chan->chip, DMAC_CHEN);
    return !((state >> config->chan_id) & 0x1u);
}

static inline u32 meas_tfr_size(u32 req_tfr_size, u32 dma_tfr_width)
{
    u32 length = (u32)1 << dma_tfr_width;
    u32 dma_len = req_tfr_size / length;

    if (req_tfr_size % length != 0u) {
        dma_len += 1u;
    }
    return dma_len - 1u;
}

void dw_axi_dma_single_mode_tfr(DEV_CONFIG *config,
                                struct axi_dma_hw_desc *desc,
                                dmac_burst_trans_length_t dma_burst_size,
                                dmac_transfer_width_t dma_tfr_size)
{
    DW_DMA_C *dmacp = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chanp = &dmacp->chan[config->chan_id];

    dw_axi_dma_single_mode_tfr_ex(config, desc, dma_burst_size, dma_tfr_size,
                                  chanp->perf_axi_burst_len,
                                  chanp->perf_osr_lmt);
}

void dw_axi_dma_single_mode_tfr_ex(DEV_CONFIG *config,
                                   struct axi_dma_hw_desc *desc,
                                   dmac_burst_trans_length_t dma_burst_size,
                                   dmac_transfer_width_t dma_tfr_size,
                                   u8 axi_burst_len, u8 osr_lmt)
{
    struct axi_dma_chan_config cfg;
    u32 ctl_lo, ctl_hi, dma_len;
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];

    /* AXI burst length from axi_burst_len (reference code fixed it at
     * AR/AWLEN=4, which kept every measured transfer 1-outstanding
     * 4-beat regardless of the MSIZE sweep). */
    ctl_lo = (u32)(dma_burst_size << CH_CTL_L_SRC_MSIZE_POS) |
             (u32)(dma_burst_size << CH_CTL_L_DST_MSIZE_POS) |
             (u32)(dma_tfr_size << CH_CTL_L_SRC_WIDTH_POS) |
             (u32)(dma_tfr_size << CH_CTL_L_DST_WIDTH_POS);

    if (desc->direction == MEMORY_TO_MEMORY) {
        ctl_lo |= (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_DST_INC_POS) |
                  (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_SRC_INC_POS);
    } else if (desc->direction == DEV_TO_MEMORY) {
        ctl_lo |= (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_DST_INC_POS) |
                  (u32)(DWAXIDMAC_CH_CTL_L_NOINC << CH_CTL_L_SRC_INC_POS);
    } else {
        ctl_lo |= (u32)(DWAXIDMAC_CH_CTL_L_NOINC << CH_CTL_L_DST_INC_POS) |
                  (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_SRC_INC_POS);
    }

    if (axi_burst_len == DWAXIDMAC_AXILEN_HW) {
        /* No ARLEN/AWLEN_EN: hardware chooses burst length up to the IP
         * parameter DMAX_CHx_MAX_AMBA_BURST_LENGTH. */
        ctl_hi = 0u;
    } else {
        ctl_hi = CH_CTL_H_ARLEN_EN | CH_CTL_H_AWLEN_EN |
                 ((u32)axi_burst_len << CH_CTL_H_ARLEN_POS) |
                 ((u32)axi_burst_len << CH_CTL_H_AWLEN_POS);
    }

    axi_chan_iowrite32(chan, CH_CTL_L, ctl_lo);
    axi_chan_iowrite32(chan, CH_CTL_H, ctl_hi);

    /* Clear the SAR/DAR high halves: their state survives without a
     * controller reset. */
    axi_chan_iowrite32(chan, CH_SAR + 4, 0u);
    axi_chan_iowrite32(chan, CH_DAR + 4, 0u);
    axi_chan_iowrite32(chan, CH_SAR, lm_cpu_to_dma(desc->src));
    axi_chan_iowrite32(chan, CH_DAR, lm_cpu_to_dma(desc->dst));

    cfg.dst_multblk_type = 0u;
    cfg.src_multblk_type = 0u;
    cfg.src_osr_lmt = osr_lmt;
    cfg.dst_osr_lmt = osr_lmt;
    cfg.hs_sel_src = DWAXIDMAC_HS_SEL_HW;
    cfg.hs_sel_dst = DWAXIDMAC_HS_SEL_HW;
    cfg.dst_per = 0u;
    cfg.src_per = 0u;
    cfg.prior = 0u;
    cfg.rd_uid = 0u;
    cfg.wr_uid = 0u;

    if (desc->direction == MEMORY_TO_DEV) {
        cfg.dst_per = (u8)config->per_id;
        cfg.tt_fc = DWAXIDMAC_TT_FC_MEM_TO_PER_DMAC;
    } else if (desc->direction == DEV_TO_MEMORY) {
        cfg.src_per = (u8)config->per_id;
        cfg.tt_fc = DWAXIDMAC_TT_FC_PER_TO_MEM_DMAC;
    } else {
        cfg.tt_fc = DWAXIDMAC_TT_FC_MEM_TO_MEM_DMAC;
    }

    if (cfg.tt_fc < DWAXIDMAC_TT_FC_PER_TO_MEM_SRC) { /* DMA flow control */
        dma_len = meas_tfr_size(desc->len, (u32)dma_tfr_size);
        axi_chan_iowrite32(chan, CH_BLOCK_TS, dma_len);
    }

    chan->perf_axi_burst_len = axi_burst_len;
    chan->perf_osr_lmt = osr_lmt;
    chan->perf_valid = 1u;

    axi_chan_cfg_write(dmac, chan, &cfg);
    axi_chan_enable(chan);
}

/* CHx_CTL bitfield layout as written into LLI descriptors (RV32: low word
 * then high word). */
void dw_axi_dma_lli_tfr(DEV_CONFIG *config,
                        struct axi_dma_hw_desc *desc,
                        lli_desc_address_t lli_mem_location,
                        u32 itemNum,
                        dmac_burst_trans_length_t dma_burst_size,
                        dmac_transfer_width_t dma_tfr_size,
                        u32 cyclic_mode)
{
    DW_DMA_C *dmacp = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chanp = &dmacp->chan[config->chan_id];

    dw_axi_dma_lli_tfr_ex(config, desc, lli_mem_location, itemNum,
                          dma_burst_size, dma_tfr_size, cyclic_mode,
                          chanp->perf_axi_burst_len, chanp->perf_osr_lmt);
}

void dw_axi_dma_lli_tfr_ex(DEV_CONFIG *config,
                           struct axi_dma_hw_desc *desc,
                           lli_desc_address_t lli_mem_location,
                           u32 itemNum,
                           dmac_burst_trans_length_t dma_burst_size,
                           dmac_transfer_width_t dma_tfr_size,
                           u32 cyclic_mode,
                           u8 axi_burst_len, u8 osr_lmt)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];
    struct axi_dma_chan_config cfg;
    DW_DMA_LLI_DESC *lliDesc = (DW_DMA_LLI_DESC *)(uintptr_t)lli_mem_location;
    u32 ctl_lo, ctl_hi, dma_len;

    /* CTL common fields: AR/AWLEN=axi_burst_len (or HW-chosen when
     * axi_burst_len == DWAXIDMAC_AXILEN_HW), msize=burst, width, LLI
     * valid. */
    ctl_lo = (u32)(dma_burst_size << CH_CTL_L_SRC_MSIZE_POS) |
             (u32)(dma_burst_size << CH_CTL_L_DST_MSIZE_POS) |
             (u32)(dma_tfr_size << CH_CTL_L_SRC_WIDTH_POS) |
             (u32)(dma_tfr_size << CH_CTL_L_DST_WIDTH_POS);
    ctl_hi = CH_CTL_H_LLI_VALID;
    if (axi_burst_len != DWAXIDMAC_AXILEN_HW) {
        ctl_hi |= CH_CTL_H_ARLEN_EN | CH_CTL_H_AWLEN_EN |
                  ((u32)axi_burst_len << CH_CTL_H_ARLEN_POS) |
                  ((u32)axi_burst_len << CH_CTL_H_AWLEN_POS);
    }

    for (u32 i = 0u; i < itemNum; i++) {
        lliDesc->CHx_SAR_L = lm_cpu_to_dma(desc[i].src);
        lliDesc->CHx_SAR_H = 0u;
        lliDesc->CHx_DAR_L = lm_cpu_to_dma(desc[i].dst);
        lliDesc->CHx_DAR_H = 0u;

        dma_len = meas_tfr_size(desc[i].len, (u32)dma_tfr_size);
        lliDesc->CHx_BLOCK_TS = dma_len;
        lliDesc->CHx_LLP_L = lm_cpu_to_dma((u32)(uintptr_t)(lliDesc + 1));
        lliDesc->CHx_LLP_H = 0u;

        if (desc[i].direction == MEMORY_TO_DEV) {
            ctl_lo &= ~((1u << CH_CTL_L_DST_INC_POS) |
                        (1u << CH_CTL_L_SRC_INC_POS));
            ctl_lo |= (u32)(DWAXIDMAC_CH_CTL_L_NOINC << CH_CTL_L_DST_INC_POS) |
                      (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_SRC_INC_POS);
        } else if (desc[i].direction == DEV_TO_MEMORY) {
            ctl_lo |= (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_DST_INC_POS) |
                      (u32)(DWAXIDMAC_CH_CTL_L_NOINC << CH_CTL_L_SRC_INC_POS);
        } else {
            ctl_lo |= (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_DST_INC_POS) |
                      (u32)(DWAXIDMAC_CH_CTL_L_INC << CH_CTL_L_SRC_INC_POS);
        }

        if (desc[i].ioc_en) {
            ctl_hi |= 1u << 26; /* IOC_BlkTfr (CHx_CTL_H bit 26) */
        }

        if (i == itemNum - 1u) {
            if (cyclic_mode) {
                /* close the ring: last descriptor points at the first */
                lliDesc->CHx_LLP_L =
                    lm_cpu_to_dma((u32)lli_mem_location);
                lliDesc->CHx_LLP_H = 0u;
                ctl_hi &= ~CH_CTL_H_LLI_LAST;
            } else {
                ctl_hi |= CH_CTL_H_LLI_LAST;
            }
        } else {
            ctl_hi &= ~CH_CTL_H_LLI_LAST;
        }

        lliDesc->CHx_CTL_L = ctl_lo;
        lliDesc->CHx_CTL_H = ctl_hi;
        lliDesc++;
    }

    cfg.dst_multblk_type = DWAXIDMAC_MBLK_TYPE_LL;
    cfg.src_multblk_type = DWAXIDMAC_MBLK_TYPE_LL;
    cfg.src_osr_lmt = osr_lmt;
    cfg.dst_osr_lmt = osr_lmt;
    cfg.hs_sel_src = DWAXIDMAC_HS_SEL_HW;
    cfg.hs_sel_dst = DWAXIDMAC_HS_SEL_HW;
    cfg.src_per = 0u;
    cfg.dst_per = 0u;
    cfg.prior = 0u;
    cfg.rd_uid = (u8)chan->id;
    cfg.wr_uid = (u8)chan->id;

    if (desc->direction == MEMORY_TO_DEV) {
        cfg.tt_fc = DWAXIDMAC_TT_FC_MEM_TO_PER_DST;
    } else if (desc->direction == DEV_TO_MEMORY) {
        cfg.tt_fc = DWAXIDMAC_TT_FC_PER_TO_MEM_SRC;
    } else {
        cfg.tt_fc = DWAXIDMAC_TT_FC_MEM_TO_MEM_DMAC;
    }

    axi_chan_cfg_write(dmac, chan, &cfg);
    axi_chan_iowrite32(chan, CH_LLP, lm_cpu_to_dma((u32)lli_mem_location));
    axi_chan_enable(chan);
}


/* --------------------------------------------------------------- perf */
void dw_axi_dma_set_perf(DEV_CONFIG *config, u8 axi_burst_len, u8 osr_lmt)
{
    DW_DMA_C *dmac = &dwdmac[config->dev_id];
    DW_DMA_CHAN *chan = &dmac->chan[config->chan_id];
    u32 ctl_hi, cfg_lo, cfg_hi;

    if (dw_dma_is_idle(config) == 0u) {
        return; /* programming perf mid-transfer is undefined - ignore */
    }

    /* ARLEN/AWLEN: enable bits + beat count, or HW-chosen (no enable) */
    if (axi_burst_len == DWAXIDMAC_AXILEN_HW) {
        ctl_hi = axi_chan_ioread32(chan, CH_CTL_H) &
                 ~(CH_CTL_H_ARLEN_EN | CH_CTL_H_AWLEN_EN);
    } else {
        ctl_hi = (axi_chan_ioread32(chan, CH_CTL_H) &
                  ~(CH_CTL_H_ARLEN_EN | CH_CTL_H_AWLEN_EN |
                    (0x1Fu << CH_CTL_H_ARLEN_POS) |
                    (0x1Fu << CH_CTL_H_AWLEN_POS))) |
                 CH_CTL_H_ARLEN_EN | CH_CTL_H_AWLEN_EN |
                 ((u32)axi_burst_len << CH_CTL_H_ARLEN_POS) |
                 ((u32)axi_burst_len << CH_CTL_H_AWLEN_POS);
    }
    axi_chan_iowrite32(chan, CH_CTL_H, ctl_hi);

    /* OSR_LMT: location resolved by the probe (CFG_H or CFG_L) */
    if (dmac->osr_cfg == CH_CFG_OSR_LMT_NONE) {
        dw_axi_dma_probe_osr_lmt(config->dev_id);
    }
    if (dmac->osr_cfg == CH_CFG_OSR_LMT_CFG_H) {
        cfg_hi = axi_chan_ioread32(chan, CH_CFG_H);
        cfg_hi = (cfg_hi & ~((0xFu << CH_CFG_H_SRC_OSR_LMT_POS) |
                             (0xFu << CH_CFG_H_DST_OSR_LMT_POS))) |
                 ((u32)osr_lmt << CH_CFG_H_SRC_OSR_LMT_POS) |
                 ((u32)osr_lmt << CH_CFG_H_DST_OSR_LMT_POS);
        axi_chan_iowrite32(chan, CH_CFG_H, cfg_hi);
    } else if (dmac->osr_cfg == CH_CFG_OSR_LMT_CFG_L) {
        cfg_lo = axi_chan_ioread32(chan, CH_CFG_L);
        cfg_lo = (cfg_lo & ~((0xFu << CH_CFG_L_SRC_OSR_LMT_POS) |
                             (0xFu << CH_CFG_L_DST_OSR_LMT_POS))) |
                 ((u32)osr_lmt << CH_CFG_L_SRC_OSR_LMT_POS) |
                 ((u32)osr_lmt << CH_CFG_L_DST_OSR_LMT_POS);
        axi_chan_iowrite32(chan, CH_CFG_L, cfg_lo);
    }

    chan->perf_axi_burst_len = axi_burst_len;
    chan->perf_osr_lmt = osr_lmt;
    chan->perf_valid = 1u;
}

/* -------------------------------------------------- sync copy channel */
typedef struct dw_syncch {
    DEV_CONFIG cfg;
    dmac_burst_trans_length_t msize;
    dmac_transfer_width_t width;
    uint8_t inited;
} DW_SYNCCH;

static DW_SYNCCH g_syncch[DEV_DMA_CHAN_NUM_MAX];

int dw_dma_syncch_init(uint16_t chan_id, uint32_t dev_id,
                       uint8_t axi_burst_len, uint8_t osr_lmt,
                       dmac_burst_trans_length_t msize,
                       dmac_transfer_width_t width)
{
    if (chan_id >= DEV_DMA_CHAN_NUM_MAX) {
        return -1;
    }

    DW_SYNCCH *sc = &g_syncch[chan_id];
    sc->cfg.dev_id = dev_id;
    sc->cfg.chan_id = chan_id;
    sc->cfg.irqn = 26u;
    sc->cfg.per_id = 0u;
    sc->msize = msize;
    sc->width = width;
    sc->inited = 0u;

    dw_axi_dma_init(dev_id);
    /* chan_init before the OSR probe: probe reads chan[0].chan_regs, which
     * only chan_init fills (NULL in .bss otherwise -> load from 0x24,
     * 2026-10-30 board fault). chan_init's internal set_perf runs with
     * osr_cfg at its reset default (leave OSR alone), so this order keeps
     * the probed osr_cfg authoritative for the final set_perf below. */
    dw_axi_dma_chan_init(&sc->cfg);
    (void)dw_axi_dma_probe_osr_lmt(dev_id);
    dw_axi_dma_set_perf(&sc->cfg, axi_burst_len, osr_lmt);
    sc->inited = 1u;
    return 0;
}

int dw_dma_memcpy_sync(uint16_t chan_id, uint32_t dst_addr,
                       uint32_t src_addr, uint32_t bytes)
{
    if (chan_id >= DEV_DMA_CHAN_NUM_MAX) {
        return -1;
    }
    DW_SYNCCH *sc = &g_syncch[chan_id];
    if (sc->inited == 0u) {
        return -1;
    }
    /* meas_tfr_size() rounds BLOCK_TS up to whole transfer-width beats, so
     * anything short of a whole beat would over-transfer past the buffer
     * end. The alignment contract is therefore the width granularity
     * (1 << width bytes), not a fixed 4. */
    u32 gran = 1u << sc->width;
    if (bytes == 0u || (dst_addr & (gran - 1u)) ||
        (src_addr & (gran - 1u)) || (bytes & (gran - 1u))) {
        return -2; /* alignment contract violated */
    }

    struct axi_dma_hw_desc desc;
    desc.src = src_addr;
    desc.dst = dst_addr;
    desc.len = bytes;
    desc.direction = MEMORY_TO_MEMORY;
    desc.ioc_en = 0u;

    dw_axi_chan_irq_clear(&sc->cfg, 0xFFFFFFFFu);
    dw_axi_dma_single_mode_tfr(&sc->cfg, &desc, sc->msize, sc->width);

    /* blocking completion; bounded by iteration count so an unexpected
     * bus wedge cannot spin forever (same intent as dma_test's budget) */
    u32 guard = 0x10000000u;
    while (dw_dma_is_idle(&sc->cfg) == 0u) {
        if (--guard == 0u) {
            dw_axi_dma_chan_abort(&sc->cfg);
            return -3;
        }
    }
    return 0;
}
