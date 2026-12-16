/**
 * @file n22_sdio_fw.c
 * @brief V0.9.5.2 Patch 1 Real RV32EMAC N22 Firmware for SDIO Wi-Fi (DW/D40L ADMA) + USB RNDIS Dual-Interface Replay ('SDI1').
 *
 * Executes real packet unwrapping, 802.11->IPv4 parsing, 2-Choice NAT + 64-Slot SW Cache +
 * 256-bit Static-Rule Fast-Reject, DMA1/DMA2 transfers, and per-client egress encapsulation:
 *   - DP_PORT_DTD (0): Pure L3 baseline
 *   - DP_PORT_USB_RNDIS (1): RNDIS TX SG (44 B hdr + 14 B Eth + L3, 8 B align + 1 B USB term)
 *   - DP_PORT_WIFI_SDIO (2): AIC SDIO ADMA TX (SDIO 4 B [DW 0x00 / D40L CRC-8 0x07] + Zero 4 B +
 *                            HostDesc 28 B + L3 + pad4, 512 B block align, 136 ADMA desc cap,
 *                            strict usable TX credit accounting & exclusive TX slot ownership)
 */

#include <stdint.h>
#include <stddef.h>
#include "nat_dataplane_spec_v06_3.h"
#include "n22_sdio_abi.h"
#include "u380_dma2_sg_regs.h"
#include "n22_rtc_sched.h"
#include "u380_cmd_rsp_ssot.h"
#include "u380_dw_axi_dma_drv.h"

/* Bare-metal SoC Memory Map (exact match to u380_mem_map.hpp) */
#define N22_DLM_BASE            0x10000000U
#define N22_NAT_PP_ADDR         (N22_DLM_BASE + 0x0000U)
#define N22_SW_CACHE_ADDR       (N22_DLM_BASE + 0x0200U)
#define N22_STATIC_CACHE_ADDR   (N22_DLM_BASE + 0x1600U)
#define ONCHIP_SRAM_BASE        0x20000000U
#define SRAM_BASE               ONCHIP_SRAM_BASE
#define SRAM_UL_IDX_OFFSET      0x00004000U
#define SRAM_CLIENT_OFFSET      0x0000C000U
#define SRAM_STATIC_OFFSET      0x0000C100U
#define DDR_NAT_HOT_BASE        0x40000000U
#define DMA1_NAT_MMIO_BASE      0x50000000U
#define DMA2_SG_MMIO_BASE       0x50010000U
#define DTD_BASE                0x50040000U
#define TRACE_MMIO_BASE         0x500F0000U
#define DP_PORT_DTD             DP_PORT_CELL_DTD
#define DP_PORT_WIFI_SDIO       DP_PORT_SDIO_WIFI

typedef struct {
    volatile uint32_t ctrl;
    volatile uint32_t status;
    volatile uint32_t src_addr;
    volatile uint32_t dst_addr;
    volatile uint32_t length;
    volatile uint32_t client_idx;
} dma2_regs_t;

#define REG32(addr) (*(volatile uint32_t *)(uintptr_t)(addr))
#define TRACE_ACTIVE_ADDR (N22_DLM_BASE + 0x15F0U)
#define TRACE_PHASE_ADDR  (N22_DLM_BASE + 0x15F8U)
#define TRACE_IRQACK_ADDR (N22_DLM_BASE + 0x15FCU)

typedef uint32_t __attribute__((may_alias)) u32_alias_t;
typedef uint16_t __attribute__((may_alias)) u16_alias_t;

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d ^ (uintptr_t)s) & 3U) == 0U && n >= 4U) {
        while (((uintptr_t)d & 3U) != 0U) { *d++ = *s++; n--; }
        u32_alias_t *dw = (u32_alias_t *)d;
        const u32_alias_t *sw = (const u32_alias_t *)s;
        while (n >= 16U) {
            dw[0] = sw[0]; dw[1] = sw[1]; dw[2] = sw[2]; dw[3] = sw[3];
            dw += 4; sw += 4; n -= 16U;
        }
        while (n >= 4U) { *dw++ = *sw++; n -= 4U; }
        d = (uint8_t *)dw;
        s = (const uint8_t *)sw;
    } else if ((((uintptr_t)d ^ (uintptr_t)s) & 1U) == 0U && n >= 2U) {
        if (((uintptr_t)d & 1U) != 0U) { *d++ = *s++; n--; }
        u16_alias_t *dh = (u16_alias_t *)d;
        const u16_alias_t *sh = (const u16_alias_t *)s;
        while (n >= 2U) { *dh++ = *sh++; n -= 2U; }
        d = (uint8_t *)dh;
        s = (const uint8_t *)sh;
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int v, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = (uint8_t)v;
    return dst;
}

static inline uint32_t read_mcycle(void) {
    uint32_t v;
    __asm__ volatile("csrr %0, mcycle" : "=r"(v));
    return v;
}

static inline void set_phase(uint32_t ph) { REG32(TRACE_PHASE_ADDR) = ph; }
static inline uint32_t align4(uint32_t x) { return (x + 3U) & ~3U; }
static inline uint32_t align8(uint32_t x) { return (x + 7U) & ~7U; }
static inline uint32_t align512(uint32_t x) { return (x + 511U) & ~511U; }

/* Byte-wise volatile stores prevent Andes GCC 14.2 from coalescing into unaligned sw/sh */
static inline uint16_t rd_be16(const uint8_t *p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void wr_be16(uint8_t *p, uint16_t v) {
    volatile uint8_t *vp = (volatile uint8_t *)p;
    vp[0] = (uint8_t)(v >> 8);
    vp[1] = (uint8_t)(v & 0xFFU);
}
static inline void wr_be32(uint8_t *p, uint32_t v) {
    volatile uint8_t *vp = (volatile uint8_t *)p;
    vp[0] = (uint8_t)(v >> 24);
    vp[1] = (uint8_t)(v >> 16);
    vp[2] = (uint8_t)(v >> 8);
    vp[3] = (uint8_t)(v & 0xFFU);
}
static inline uint16_t rd_le16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void wr_le16(uint8_t *p, uint16_t v) {
    volatile uint8_t *vp = (volatile uint8_t *)p;
    vp[0] = (uint8_t)(v & 0xFFU);
    vp[1] = (uint8_t)(v >> 8);
}
static inline void wr_le32(uint8_t *p, uint32_t v) {
    volatile uint8_t *vp = (volatile uint8_t *)p;
    vp[0] = (uint8_t)(v & 0xFFU);
    vp[1] = (uint8_t)((v >> 8) & 0xFFU);
    vp[2] = (uint8_t)((v >> 16) & 0xFFU);
    vp[3] = (uint8_t)((v >> 24) & 0xFFU);
}

/* Strictly 2-byte-aligned big-endian helpers (safe under -mstrict-align for tx_scratch+58 L3 headers) */
static inline uint16_t rd_be16_a2(const uint8_t *p) {
    uint16_t v = *(const u16_alias_t *)p;
    return (uint16_t)((v >> 8) | (v << 8));
}
static inline uint32_t rd_be32_a2(const uint8_t *p) {
    uint32_t hi = *(const u16_alias_t *)(p + 0U);
    uint32_t lo = *(const u16_alias_t *)(p + 2U);
    hi = ((hi >> 8) | ((hi & 0xFFU) << 8));
    lo = ((lo >> 8) | ((lo & 0xFFU) << 8));
    return (hi << 16) | lo;
}
static inline void wr_be16_a2(uint8_t *p, uint16_t v) {
    *(u16_alias_t *)p = (uint16_t)((v >> 8) | (v << 8));
}
static inline void wr_be32_a2(uint8_t *p, uint32_t v) {
    uint16_t hi = (uint16_t)(v >> 16);
    uint16_t lo = (uint16_t)v;
    *(u16_alias_t *)(p + 0U) = (uint16_t)((hi >> 8) | (hi << 8));
    *(u16_alias_t *)(p + 2U) = (uint16_t)((lo >> 8) | (lo << 8));
}

static uint8_t k_crc8_poly07_lut[256] = {
    0x00U, 0x07U, 0x0EU, 0x09U, 0x1CU, 0x1BU, 0x12U, 0x15U, 0x38U, 0x3FU, 0x36U, 0x31U, 0x24U, 0x23U, 0x2AU, 0x2DU,
    0x70U, 0x77U, 0x7EU, 0x79U, 0x6CU, 0x6BU, 0x62U, 0x65U, 0x48U, 0x4FU, 0x46U, 0x41U, 0x54U, 0x53U, 0x5AU, 0x5DU,
    0xE0U, 0xE7U, 0xEEU, 0xE9U, 0xFCU, 0xFBU, 0xF2U, 0xF5U, 0xD8U, 0xDFU, 0xD6U, 0xD1U, 0xC4U, 0xC3U, 0xCAU, 0xCDU,
    0x90U, 0x97U, 0x9EU, 0x99U, 0x8CU, 0x8BU, 0x82U, 0x85U, 0xA8U, 0xAFU, 0xA6U, 0xA1U, 0xB4U, 0xB3U, 0xBAU, 0xBDU,
    0xC7U, 0xC0U, 0xC9U, 0xCEU, 0xDBU, 0xDCU, 0xD5U, 0xD2U, 0xFFU, 0xF8U, 0xF1U, 0xF6U, 0xE3U, 0xE4U, 0xEDU, 0xEAU,
    0xB7U, 0xB0U, 0xB9U, 0xBEU, 0xABU, 0xACU, 0xA5U, 0xA2U, 0x8FU, 0x88U, 0x81U, 0x86U, 0x93U, 0x94U, 0x9DU, 0x9AU,
    0x27U, 0x20U, 0x29U, 0x2EU, 0x3BU, 0x3CU, 0x35U, 0x32U, 0x1FU, 0x18U, 0x11U, 0x16U, 0x03U, 0x04U, 0x0DU, 0x0AU,
    0x57U, 0x50U, 0x59U, 0x5EU, 0x4BU, 0x4CU, 0x45U, 0x42U, 0x6FU, 0x68U, 0x61U, 0x66U, 0x73U, 0x74U, 0x7DU, 0x7AU,
    0x89U, 0x8EU, 0x87U, 0x80U, 0x95U, 0x92U, 0x9BU, 0x9CU, 0xB1U, 0xB6U, 0xBFU, 0xB8U, 0xADU, 0xAAU, 0xA3U, 0xA4U,
    0xF9U, 0xFEU, 0xF7U, 0xF0U, 0xE5U, 0xE2U, 0xEBU, 0xECU, 0xC1U, 0xC6U, 0xCFU, 0xC8U, 0xDDU, 0xDAU, 0xD3U, 0xD4U,
    0x69U, 0x6EU, 0x67U, 0x60U, 0x75U, 0x72U, 0x7BU, 0x7CU, 0x51U, 0x56U, 0x5FU, 0x58U, 0x4DU, 0x4AU, 0x43U, 0x44U,
    0x19U, 0x1EU, 0x17U, 0x10U, 0x05U, 0x02U, 0x0BU, 0x0CU, 0x21U, 0x26U, 0x2FU, 0x28U, 0x3DU, 0x3AU, 0x33U, 0x34U,
    0x4EU, 0x49U, 0x40U, 0x47U, 0x52U, 0x55U, 0x5CU, 0x5BU, 0x76U, 0x71U, 0x78U, 0x7FU, 0x6AU, 0x6DU, 0x64U, 0x63U,
    0x3EU, 0x39U, 0x30U, 0x37U, 0x22U, 0x25U, 0x2CU, 0x2BU, 0x06U, 0x01U, 0x08U, 0x0FU, 0x1AU, 0x1DU, 0x14U, 0x13U,
    0xAEU, 0xA9U, 0xA0U, 0xA7U, 0xB2U, 0xB5U, 0xBCU, 0xBBU, 0x96U, 0x91U, 0x98U, 0x9FU, 0x8AU, 0x8DU, 0x84U, 0x83U,
    0xDEU, 0xD9U, 0xD0U, 0xD7U, 0xC2U, 0xC5U, 0xCCU, 0xCBU, 0xE6U, 0xE1U, 0xE8U, 0xEFU, 0xFAU, 0xFDU, 0xF4U, 0xF3U
};
static inline uint8_t crc8_poly07_3b(uint8_t b0, uint8_t b1, uint8_t b2) {
    uint8_t crc = k_crc8_poly07_lut[b0];
    crc = k_crc8_poly07_lut[crc ^ b1];
    return k_crc8_poly07_lut[crc ^ b2];
}

static inline uint32_t fnv1a_byte(uint32_t h, uint8_t b) { return (h ^ b) * 16777619U; }

static inline uint32_t hash_tuple(uint32_t lan_ip, uint32_t rem_ip, uint16_t lan_port,
                                  uint16_t rem_port, uint8_t proto, uint32_t seed) {
    uint32_t h = seed;
    h = fnv1a_byte(h, (uint8_t)(lan_ip >> 24));
    h = fnv1a_byte(h, (uint8_t)(lan_ip >> 16));
    h = fnv1a_byte(h, (uint8_t)(lan_ip >> 8));
    h = fnv1a_byte(h, (uint8_t)(lan_ip));
    h = fnv1a_byte(h, (uint8_t)(rem_ip >> 24));
    h = fnv1a_byte(h, (uint8_t)(rem_ip >> 16));
    h = fnv1a_byte(h, (uint8_t)(rem_ip >> 8));
    h = fnv1a_byte(h, (uint8_t)(rem_ip));
    h = fnv1a_byte(h, (uint8_t)(lan_port >> 8));
    h = fnv1a_byte(h, (uint8_t)(lan_port));
    h = fnv1a_byte(h, (uint8_t)(rem_port >> 8));
    h = fnv1a_byte(h, (uint8_t)(rem_port));
    h = fnv1a_byte(h, proto);
    return h ^ (h >> 16);
}

static inline uint16_t csum_update_u16(uint16_t old_csum, uint16_t old_val, uint16_t new_val) {
    uint32_t sum = ((uint32_t)(~old_csum) & 0xFFFFU) + ((uint32_t)(~old_val) & 0xFFFFU) + (uint32_t)new_val;
    sum = (sum & 0xFFFFU) + (sum >> 16);
    sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFFU);
}

static inline uint16_t csum_update_u32(uint16_t old_csum, uint32_t old_val, uint32_t new_val) {
    uint16_t c = csum_update_u16(old_csum, (uint16_t)(old_val >> 16), (uint16_t)(new_val >> 16));
    return csum_update_u16(c, (uint16_t)(old_val & 0xFFFFU), (uint16_t)(new_val & 0xFFFFU));
}

/* ==================== V0.9.8 Universal DMA1 CMD/RSP Async Pipeline ==================== */
#define SDI1_DL_CTX_COUNT       16U /* U380_DLM_PKT_CTX_POOL_BYTES / 128U */
#define SDI1_DL_CTX_FREE        0U
#define SDI1_DL_CTX_WAIT_ENTRY  1U
#define SDI1_DL_CTX_READY       2U

#define SDI1_ESLOT_FREE         0U
#define SDI1_ESLOT_INFLIGHT     1U
#define SDI1_ESLOT_READY        2U
#define SDI1_ESLOT_ERR          3U

typedef struct {
    uint32_t fid;             /* 0 */
    uint32_t batch_id;        /* 4 */
    uint32_t dl_ddr;          /* 8 */
    uint32_t now_tick;        /* 12 */
    uint32_t src_ip;          /* 16 */
    uint32_t dst_ip;          /* 20 */
    uint32_t l3_len;          /* 24 */
    uint32_t ip_tot_len;      /* 28 */
    uint16_t entry_idx;       /* 32 */
    uint16_t src_port;        /* 34 */
    uint16_t dst_port;        /* 36 */
    uint16_t slot;            /* 38 */
    uint8_t  state;           /* 40 */
    uint8_t  eslot_idx;       /* 41 */
    uint8_t  hdr_fetch;       /* 42 */
    uint8_t  ihl;             /* 43 */
    uint8_t  ip_proto;        /* 44 */
    uint8_t  nat_proto;       /* 45 */
    uint8_t  ttl;             /* 46 */
    uint8_t  pgen;            /* 47 */
    uint8_t  inv_dirty;       /* 48 */
    uint8_t  err_flag;        /* 49 */
    uint8_t  dma1_kicks;      /* 50 */
    uint8_t  rsvd0;           /* 51 */
    uint32_t rsvd1[2];        /* 52..59 */
    uint16_t rsvd2;           /* 60..61 */
    uint8_t  hdr_copy[64];    /* 62..125 (2 mod 4, matches tx_scratch + 58U) */
    uint16_t hdr_tail_pad;    /* 126..127 */
} sdi1_dl_miss_ctx_t;

_Static_assert(sizeof(sdi1_dl_miss_ctx_t) == 128U, "sdi1_dl_miss_ctx_t must be 128 bytes");

typedef struct {
    uint16_t entry_idx;
    uint8_t  state;
    uint8_t  stale;
    uint8_t  ref_cnt;
    uint8_t  rsvd0;
    uint16_t waiter_mask;
    uint32_t cookie;
} sdi1_dl_eslot_meta_t;

#define CMDQ_RING_DEPTH ((uint32_t)U380_CMDQ_DEFAULT_DEPTH)
#define CMDQ_RING_MASK  ((uint32_t)(U380_CMDQ_DEFAULT_DEPTH - 1U))

static uint32_t                 g_cmdq_cmd_prod = 0U;
static uint32_t                 g_cmdq_cmd_cons_cached = 0U;
static uint32_t                 g_cmdq_rsp_cons = 0U;
static uint32_t                 g_cmdq_epoch = 0U;
static uint32_t                 g_cmdq_async_seq = 0U;
static uint32_t                 g_cmdq_sync_seq = 0U;
static uint32_t                 g_dl_deferred_cons = 0U;
static sdi1_dl_eslot_meta_t     g_dl_eslot_meta[SDI1_DL_CTX_COUNT];
static uint8_t                  g_dl_ctx_fifo[SDI1_DL_CTX_COUNT];
static uint16_t                 g_dl_ctx_used_mask = 0U;
static uint16_t                 g_dl_eslot_used_mask = 0U;
static uint16_t                 g_dl_eslot_active_mask = 0U;
static uint8_t                  g_cmdq_enabled = 0U;
static uint8_t                  g_dl_ctx_fifo_cnt = 0U;
static uint8_t                  g_dl_miss_active_cnt = 0U;
static uint8_t                  g_dl_miss_ready_cnt = 0U;
static uint8_t                  g_cmdq_irq_armed = 0U;
static nat_sw_elephant_cache_t *g_sw_cache_global = 0;

static inline uint32_t cmdq_ctz16(uint32_t m) {
    uint32_t n = 0U;
    if ((m & 0x00FFU) == 0U) { n += 8U; m >>= 8U; }
    if ((m & 0x000FU) == 0U) { n += 4U; m >>= 4U; }
    if ((m & 0x0003U) == 0U) { n += 2U; m >>= 2U; }
    if ((m & 0x0001U) == 0U) { n += 1U; }
    return n;
}

/* Strict-align 2-mod-4 header copy (matches tx_scratch+58U and mc->hdr_copy@+62) */
static __attribute__((noinline)) void cmdq_copy_hdr_a2(uint8_t *dst, const uint8_t *src, uint32_t len) {
    if (__builtin_expect(len >= 4U, 1)) {
        *(u16_alias_t *)dst = *(const u16_alias_t *)src;
        uint32_t off = 2U;
        while (off + 4U <= len) {
            *(u32_alias_t *)(dst + off) = *(const u32_alias_t *)(src + off);
            off += 4U;
        }
        if (off + 2U <= len) {
            *(u16_alias_t *)(dst + off) = *(const u16_alias_t *)(src + off);
            off += 2U;
        }
        if (off < len) dst[off] = src[off];
        return;
    }
    for (uint32_t i = 0U; i < len; ++i) dst[i] = src[i];
}

static inline u380_cmdq_mmio_t *cmdq_mmio(void) {
    return (u380_cmdq_mmio_t *)(uintptr_t)DMA1_NAT_MMIO_BASE;
}
static inline sdi1_dl_miss_ctx_t *dl_ctx_pool(void) {
    return (sdi1_dl_miss_ctx_t *)(uintptr_t)U380_DLM_PKT_CTX_POOL_ADDR;
}
static inline nat_hot_entry_t *dl_eslot_buf(uint32_t eidx) {
    return (nat_hot_entry_t *)(uintptr_t)(SDI1_DLM_CMDQ_ESLOTS_ADDR + (eidx << 5));
}
static inline int cmdq_has_rsp(void) {
    return (__builtin_expect(g_dl_miss_active_cnt != 0U, 0)) &&
           (cmdq_mmio()->rsp_prod != g_cmdq_rsp_cons);
}

static inline void dl_account_consumed(n22_sdio_ctrl_t *ctrl, uint32_t cnt) {
    if (cnt == 0U) return;
    if (__builtin_expect(g_dl_miss_active_cnt == 0U, 1)) {
        ctrl->fw_dl_frames_consumed = ctrl->fw_dl_frames_consumed + cnt;
    } else {
        g_dl_deferred_cons += cnt;
    }
}

static inline void dl_flush_deferred_consumed(n22_sdio_ctrl_t *ctrl) {
    if (g_dl_miss_active_cnt == 0U && g_dl_deferred_cons > 0U) {
        ctrl->fw_dl_frames_consumed = ctrl->fw_dl_frames_consumed + g_dl_deferred_cons;
        g_dl_deferred_cons = 0U;
    }
}

/* Forward declaration for SW cache insert from async RSP reaper */
static inline void sw_cache_insert(nat_sw_elephant_cache_t *c, uint16_t idx, uint32_t now_tick, const nat_hot_entry_t *e);

static void cmdq_init(n22_sdio_ctrl_t *ctrl) {
    u380_cmdq_mmio_t *m = cmdq_mmio();
    g_cmdq_enabled = 0U;
    g_dl_ctx_fifo_cnt = 0U;
    g_dl_miss_active_cnt = 0U;
    g_dl_miss_ready_cnt = 0U;
    g_dl_deferred_cons = 0U;
    ctrl->fw_cmdq_enabled = 0U;
    ctrl->fw_cmdq_inflight = 0U;

    if (u380_cmdq_check_abi(m, U380_CMDQ_CAP_COPY) != 0) {
        return;
    }

    m->ctrl = U380_CMDQ_CTRL_RESET;
    u380_dma_io_mb();
    while ((m->status & U380_CMDQ_STAT_QUIESCED) == 0U) { }

    m->cmd_base        = u380_n22_cpu_to_dma_bus(U380_DLM_CMD_RING_ADDR);
    m->cmd_log2_depth  = U380_CMDQ_DEFAULT_LOG2_DEPTH;
    m->rsp_base        = u380_n22_cpu_to_dma_bus(U380_DLM_RSP_RING_ADDR);
    m->rsp_log2_depth  = U380_CMDQ_DEFAULT_LOG2_DEPTH;
    g_cmdq_epoch       = 1U;
    m->queue_epoch     = g_cmdq_epoch;
    m->irq_threshold   = 1U;
    m->irq_timeout_cyc = 0U;
    m->irq_enable      = U380_CMDQ_IRQ_RSP_NONEMPTY;
    m->irq_arm         = 0U;
    u380_dma_io_mb();
    m->ctrl            = U380_CMDQ_CTRL_ENABLE;
    u380_dma_io_mb();

    g_cmdq_cmd_prod        = m->cmd_prod;
    g_cmdq_cmd_cons_cached = m->cmd_cons;
    g_cmdq_rsp_cons        = m->rsp_cons;
    g_cmdq_async_seq       = 1U;
    g_cmdq_sync_seq        = 1U;
    g_dl_ctx_used_mask     = 0U;
    g_dl_eslot_used_mask   = 0U;
    g_dl_eslot_active_mask = 0U;

    sdi1_dl_miss_ctx_t *pool = dl_ctx_pool();
    for (uint32_t i = 0U; i < SDI1_DL_CTX_COUNT; ++i) {
        pool[i].state = SDI1_DL_CTX_FREE;
        g_dl_eslot_meta[i].state       = SDI1_ESLOT_FREE;
        g_dl_eslot_meta[i].stale       = 0U;
        g_dl_eslot_meta[i].ref_cnt     = 0U;
        g_dl_eslot_meta[i].waiter_mask = 0U;
        g_dl_eslot_meta[i].cookie      = 0U;
        g_dl_eslot_meta[i].entry_idx   = 0xFFFFU;
    }

    g_cmdq_enabled = 1U;
    ctrl->fw_cmdq_enabled = 1U;
}

static void cmdq_handle_async_rsp(n22_sdio_ctrl_t *ctrl, nat_sw_elephant_cache_t *cache,
                                  const u380_rsp_desc_t *rsp) {
    if (rsp->queue_epoch != g_cmdq_epoch) {
        ctrl->fw_cmdq_stale_drops++;
        return;
    }
    uint32_t eidx = rsp->cookie & 0x0FU;
    sdi1_dl_eslot_meta_t *em = &g_dl_eslot_meta[eidx];
    if (em->state != SDI1_ESLOT_INFLIGHT || em->cookie != rsp->cookie) {
        ctrl->fw_cmdq_stale_drops++;
        return;
    }

    ctrl->fw_cmdq_reaped++;
    if (ctrl->fw_cmdq_inflight > 0U) {
        ctrl->fw_cmdq_inflight = ctrl->fw_cmdq_inflight - 1U;
    }

    if (rsp->status != U380_RSP_OK || rsp->completed_bytes != sizeof(nat_hot_entry_t)) {
        em->state = SDI1_ESLOT_ERR;
        ctrl->fw_cmdq_errs++;
    } else {
        em->state = SDI1_ESLOT_READY;
        if (em->stale) {
            ctrl->fw_cmdq_stale_drops++;
        } else if (cache != 0) {
            const nat_hot_entry_t *ent = dl_eslot_buf(eidx);
            const volatile nat_client_entry_t *clients =
                (const volatile nat_client_entry_t *)(uintptr_t)(SRAM_BASE + SRAM_CLIENT_OFFSET);
            const volatile nat_client_entry_t *cl = &clients[ent->client_idx & 0x0FU];
            if ((ent->flags & NAT_FLAG_VALID) && (cl->flags & 1U) && cl->client_gen == ent->client_gen) {
                sw_cache_insert(cache, em->entry_idx, 0U, ent);
            }
        }
    }

    uint32_t wm = (uint32_t)em->waiter_mask;
    if (wm != 0U) {
        sdi1_dl_miss_ctx_t *pool = dl_ctx_pool();
        uint8_t err_f = (em->state == SDI1_ESLOT_ERR) ? 1U : 0U;
        em->waiter_mask = 0U;
        do {
            uint32_t cid = (uint32_t)cmdq_ctz16(wm);
            wm &= wm - 1U;
            sdi1_dl_miss_ctx_t *c = &pool[cid];
            c->state = SDI1_DL_CTX_READY;
            c->err_flag = err_f;
            g_dl_miss_ready_cnt++;
        } while (wm != 0U);
    }
}

static uint32_t cmdq_reap_rsps(n22_sdio_ctrl_t *ctrl, nat_sw_elephant_cache_t *cache) {
    if (!g_cmdq_enabled) return 0U;
    u380_cmdq_mmio_t *m = cmdq_mmio();
    uint32_t cons = g_cmdq_rsp_cons;
    uint32_t rprod = m->rsp_prod;
    if (rprod == cons) return 0U;

    const u380_rsp_desc_t *rsp_ring = (const u380_rsp_desc_t *)(uintptr_t)U380_DLM_RSP_RING_ADDR;
    uint32_t mask = CMDQ_RING_MASK;
    uint32_t reaped = 0U;
    u380_dma_acquire_barrier();
    do {
        const u380_rsp_desc_t *rsp = &rsp_ring[cons & mask];
        cons++;
        if ((rsp->cookie & 0x80000000U) == 0U) {
            cmdq_handle_async_rsp(ctrl, cache, rsp);
        }
        reaped++;
    } while (cons != rprod);
    g_cmdq_rsp_cons = cons;
    m->rsp_cons = cons;
    u380_dma_io_mb();
    return reaped;
}

static void cmdq_submit_copy(n22_sdio_ctrl_t *ctrl, uint32_t src_addr, uint32_t dst_addr,
                             uint32_t len, uint32_t cookie, uint8_t prio, int track_inflight) {
    u380_cmdq_mmio_t *m = cmdq_mmio();
    uint32_t prod = g_cmdq_cmd_prod;
    if (__builtin_expect((uint32_t)(prod - g_cmdq_cmd_cons_cached) >= CMDQ_RING_DEPTH, 0)) {
        for (;;) {
            g_cmdq_cmd_cons_cached = m->cmd_cons;
            if ((uint32_t)(prod - g_cmdq_cmd_cons_cached) < CMDQ_RING_DEPTH) break;
            cmdq_reap_rsps(ctrl, g_sw_cache_global);
        }
    }
    u380_cmd_desc_t *cmd_ring = (u380_cmd_desc_t *)(uintptr_t)U380_DLM_CMD_RING_ADDR;
    u380_cmd_desc_t *d = &cmd_ring[prod & CMDQ_RING_MASK];
    d->cookie      = cookie;
    d->opcode      = U380_CMD_OP_COPY;
    d->priority    = prio;
    d->flags       = 0U;
    d->src_addr    = u380_n22_cpu_to_dma_bus(src_addr);
    d->dst_addr    = u380_n22_cpu_to_dma_bus(dst_addr);
    d->length      = len;
    d->param0      = 0U;
    d->param1      = 0U;
    d->queue_epoch = g_cmdq_epoch;
    prod++;
    g_cmdq_cmd_prod = prod;
    u380_dma_publish_barrier();
    m->cmd_prod = prod;
    m->doorbell = 1U;
    ctrl->fw_cmdq_submitted++;
    if (track_inflight) {
        ctrl->fw_cmdq_inflight = ctrl->fw_cmdq_inflight + 1U;
    }
}

static inline int cmdq_find_active_eslot_for_idx(uint16_t idx) {
    uint32_t m = (uint32_t)g_dl_eslot_active_mask;
    while (m != 0U) {
        uint32_t e = (uint32_t)cmdq_ctz16(m);
        m &= m - 1U;
        if (g_dl_eslot_meta[e].entry_idx == idx) {
            return (int)e;
        }
    }
    return -1;
}

static inline int cmdq_alloc_eslot(void) {
    uint32_t m = (~(uint32_t)g_dl_eslot_used_mask) & 0xFFFFU;
    if (m == 0U) return -1;
    return (int)cmdq_ctz16(m);
}

static inline int cmdq_alloc_ctx(void) {
    uint32_t m = (~(uint32_t)g_dl_ctx_used_mask) & 0xFFFFU;
    if (m == 0U) return -1;
    return (int)cmdq_ctz16(m);
}

/* ==================== DMA1 & DMA2 MMIO Drivers ==================== */
static inline int dma1_read_entry(uint16_t idx, uint32_t dlm_dst_addr) {
    if (__builtin_expect(g_cmdq_enabled != 0U, 0)) {
        n22_sdio_ctrl_t *ctrl = (n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR;
        u380_cmdq_mmio_t *m = cmdq_mmio();
        const u380_rsp_desc_t *rsp_ring = (const u380_rsp_desc_t *)(uintptr_t)U380_DLM_RSP_RING_ADDR;
        uint32_t scookie = 0x80000000U | (g_cmdq_sync_seq++ & 0x7FFFFFFFU);
        if (g_cmdq_sync_seq == 0U) g_cmdq_sync_seq = 1U;
        uint32_t src_addr = DDR_NAT_HOT_BASE + ((uint32_t)idx << 5);
        cmdq_submit_copy(ctrl, src_addr, dlm_dst_addr, sizeof(nat_hot_entry_t),
                         scookie, U380_CMD_PRIO_HIGH, 0);
        for (;;) {
            uint32_t rprod = m->rsp_prod;
            if (rprod == g_cmdq_rsp_cons) continue;
            u380_dma_acquire_barrier();
            while (g_cmdq_rsp_cons != rprod) {
                const u380_rsp_desc_t *rsp = &rsp_ring[g_cmdq_rsp_cons & CMDQ_RING_MASK];
                uint32_t rcookie = rsp->cookie;
                uint32_t repoch  = rsp->queue_epoch;
                uint32_t rstat   = rsp->status;
                uint32_t rbytes  = rsp->completed_bytes;
                int is_sync_hit  = (rcookie == scookie && repoch == g_cmdq_epoch);
                if (!is_sync_hit && (rcookie & 0x80000000U) == 0U) {
                    cmdq_handle_async_rsp(ctrl, g_sw_cache_global, rsp);
                }
                g_cmdq_rsp_cons++;
                m->rsp_cons = g_cmdq_rsp_cons;
                if (is_sync_hit) {
                    ctrl->fw_cmdq_reaped++;
                    if (rstat != U380_RSP_OK || rbytes != sizeof(nat_hot_entry_t)) {
                        ctrl->fw_cmdq_errs++;
                        return -1;
                    }
                    return 0;
                }
            }
        }
    }
    nat_prefetch_dma_regs_t *dma1 = (nat_prefetch_dma_regs_t *)DMA1_NAT_MMIO_BASE;
    __asm__ volatile("" ::: "memory");
    dma1->hot_table_base = DDR_NAT_HOT_BASE;
    dma1->tcm_dst_base   = dlm_dst_addr;
    dma1->batch_count    = 1U;
    dma1->idx_pack[0]    = (uint32_t)idx & 0x3FFFU;
    __asm__ volatile("" ::: "memory");
    dma1->ctrl           = 1U;
    while ((dma1->status & 0x6U) == 0U) { }
    uint32_t st = dma1->status;
    dma1->status = st & 0x6U;
    __asm__ volatile("" ::: "memory");
    return (st & 0x4U) ? -1 : 0;
}

/* V0.9.6: Bind firmware DMA2 types & error-isolation tags to u380_dma2_sg_regs.h SSOT */
typedef u380_dma2_sg_desc_t sdi1_dma2_sg_desc_t;
typedef u380_dma2_mmio_t    sdi1_dma2_ext_regs_t;

#define DMA2_TAG_SYNC    U380_DMA2_TAG_SYNC
#define DMA2_TAG_USB_TX  U380_DMA2_TAG_USB_TX
#define DMA2_TAG_SDIO_TX U380_DMA2_TAG_SDIO_TX
#define DMA2_TAG_L3_TX   U380_DMA2_TAG_L3_TX
#define DMA2_TAG_UL      U380_DMA2_TAG_UL
#define DMA2_TAG_PUNT    U380_DMA2_TAG_PUNT
#define DMA2_TAG_PF_BASE U380_DMA2_TAG_PF_BASE
#define DMA2_TAG_SDIO_STAGE_BASE U380_DMA2_TAG_SDIO_STAGE_BASE

static uint32_t g_dma2_call_cnt = 0U;
static uint32_t g_dma2_submitted = 0U;

/* ---- V0.9.8 Stage 2: Native DW AXI DMAC Product Backend (4-Channel Prepare/Kick) ---- */
_Static_assert((SDI1_DLM_DW_LLI_CH1_ADDR & (U380_DW_DMAC_LLI_ALIGN - 1U)) == 0U, "DW LLI CH1 must be 64B aligned");
_Static_assert((SDI1_DLM_DW_LLI_CH2_ADDR & (U380_DW_DMAC_LLI_ALIGN - 1U)) == 0U, "DW LLI CH2 must be 64B aligned");
_Static_assert((SDI1_DLM_DW_LLI_CH3_ADDR & (U380_DW_DMAC_LLI_ALIGN - 1U)) == 0U, "DW LLI CH3 must be 64B aligned");
_Static_assert((SDI1_DLM_DW_LLI_CH0_ADDR & (U380_DW_DMAC_LLI_ALIGN - 1U)) == 0U, "DW LLI CH0 must be 64B aligned");
_Static_assert(SDI1_DLM_DW_LLI_CH1_ADDR + SDI1_DLM_DW_LLI_CH1_CAP * U380_DW_DMAC_LLI_SIZE <= U380_DLM_PKT_CTX_POOL_ADDR,
               "DW LLI CH1 overlaps PktCtx pool");
_Static_assert(SDI1_DLM_CMDQ_SYNC_SLOT + 32U <= SDI1_DLM_DW_LLI_CH2_ADDR,
               "CMDQ sync slot overlaps DW LLI CH2");
_Static_assert(SDI1_DLM_DW_LLI_CH2_ADDR + SDI1_DLM_DW_LLI_CH2_CAP * U380_DW_DMAC_LLI_SIZE <= SDI1_DLM_DW_LLI_CH3_ADDR,
               "DW LLI CH2 overlaps CH3");
_Static_assert(SDI1_DLM_DW_LLI_CH3_ADDR + SDI1_DLM_DW_LLI_CH3_CAP * U380_DW_DMAC_LLI_SIZE <= SDI1_DLM_DW_LLI_CH0_ADDR,
               "DW LLI CH3 overlaps CH0");
_Static_assert(SDI1_DLM_DW_LLI_CH0_ADDR + SDI1_DLM_DW_LLI_CH0_CAP * U380_DW_DMAC_LLI_SIZE <=
               (U380_DLM_BASE_ADDR + U380_DLM_DATA_STACK_START_OFF),
               "DW LLI CH0 overflows into DATA/stack region");

static uint8_t            g_dw_dma2_enabled = 0U;
static u380_dw_dmac_ctx_t g_dw_dma2;

/* Single compact hot-state struct in DLM: all fields reachable via 1 base register (RV32E-friendly!) */
typedef struct {
    uint32_t       seq;
    uint32_t       min_seq;
    uint32_t       tag;
    uintptr_t      mmio_base;
    u380_dw_lli_t *lli_pool;
    uint8_t        mode;
    uint8_t        last_lli;
    uint8_t        lli_cap;
    uint8_t        rsv;
} dw_ch_t; /* 24 B per channel -> 4 channels = 96 B (net -20 B DLM vs parallel arrays) */

typedef struct {
    uint8_t        active_mask;
    uint8_t        stg_cnt;
    uint8_t        stg_ch;
    uint8_t        pad0;
    uint32_t       done_seq;
    uint32_t       last_dl_seq;
    uint32_t       err_tag_mask;
    uint32_t       stg_tag;
    uint32_t       stg_min_seq;
    uint32_t       stg_max_seq;
    u380_dw_lli_t *stg_ptr;
    uint32_t       cfg_single_l;
    uint32_t       cfg_single_h;
    uint32_t       cfg_lli_l;
    uint32_t       cfg_lli_h;
    uint32_t       ctl_h_base;
    uint32_t       ctl_h_valid;
    uint32_t       ctl_h_last;
    uint32_t       ctl_l_w[4];
    dw_ch_t        ch[4];
} dw_hot_t;

static dw_hot_t g_dw;

/* Zero-memory-load inline helpers (avoid .rodata ILM->AXI crossbar loads) */
static inline uint32_t dw_ctz4(uint32_t m) {
    return (m & 1U) ? 0U : (m & 2U) ? 1U : (m & 4U) ? 2U : 3U;
}

static inline uint32_t dw_width_enc(uint32_t m) {
    if (__builtin_expect((m & 7U) == 0U, 1)) return U380_DW_TR_WIDTH_64;
    if ((m & 1U) != 0U) return U380_DW_TR_WIDTH_8;
    return ((m & 3U) == 0U) ? U380_DW_TR_WIDTH_32 : U380_DW_TR_WIDTH_16;
}

static inline uint32_t dw_ctl_l_for_w(uint32_t ctl_base, uint32_t w) {
    return ctl_base | (w << U380_DW_CTL_L_SRC_WIDTH_POS) | (w << U380_DW_CTL_L_DST_WIDTH_POS);
}

static inline u380_dw_lli_t *dw_dma2_lli_pool(uint32_t ch, uint32_t *out_cap) {
    switch (ch) {
        case 1U: *out_cap = SDI1_DLM_DW_LLI_CH1_CAP; return (u380_dw_lli_t *)(uintptr_t)SDI1_DLM_DW_LLI_CH1_ADDR;
        case 2U: *out_cap = SDI1_DLM_DW_LLI_CH2_CAP; return (u380_dw_lli_t *)(uintptr_t)SDI1_DLM_DW_LLI_CH2_ADDR;
        case 3U: *out_cap = SDI1_DLM_DW_LLI_CH3_CAP; return (u380_dw_lli_t *)(uintptr_t)SDI1_DLM_DW_LLI_CH3_ADDR;
        default: *out_cap = SDI1_DLM_DW_LLI_CH0_CAP; return (u380_dw_lli_t *)(uintptr_t)SDI1_DLM_DW_LLI_CH0_ADDR;
    }
}

static __attribute__((noinline)) void dw_dma2_init(n22_sdio_ctrl_t *ctrl) {
    g_dw_dma2_enabled = 0U;
    g_dw.active_mask  = 0U;
    g_dw.done_seq     = 0U;
    g_dw.last_dl_seq  = 0U;
    g_dw.err_tag_mask = 0U;
    g_dw.stg_cnt      = 0U;
    g_dw.stg_ch       = 0U;
    g_dw.stg_tag      = 0U;
    g_dw.stg_min_seq  = 0U;
    g_dw.stg_max_seq  = 0U;
    g_dw.stg_ptr      = (u380_dw_lli_t *)0;
    for (uint32_t c = 0U; c < U380_DW_DMAC_DEFAULT_CHANS; ++c) {
        dw_ch_t *ch = &g_dw.ch[c];
        ch->seq       = 0U;
        ch->min_seq   = 0U;
        ch->tag       = 0U;
        ch->mode      = U380_DW_MODE_NONE;
        ch->last_lli  = 0xFFU;
        ch->mmio_base = DMA2_SG_MMIO_BASE + U380_DW_CHAN_BASE(c);
    }
    ctrl->fw_dw_enabled      = 0U;
    ctrl->fw_dw_kicks        = 0U;
    ctrl->fw_dw_single_xfers = 0U;
    ctrl->fw_dw_lli_chains   = 0U;
    ctrl->fw_dw_lli_descs    = 0U;
    ctrl->fw_dw_errs         = 0U;

    if (u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_ID) != U380_DW_DMAC_ID_VAL ||
        u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_COMPVER) != U380_DW_DMAC_COMPVER_VAL) {
        return;
    }
    if (u380_dw_dmac_init(&g_dw_dma2, DMA2_SG_MMIO_BASE, U380_DW_DMAC_DEFAULT_CHANS, 1U, 0U) != U380_DW_OK) {
        return;
    }

    /* Pre-compute invariant M2M CFG/CTL templates */
    u380_dw_encode_cfg(&g_dw_dma2, U380_DW_DIR_M2M, U380_DW_MBLK_CONTIGUOUS, 0U,
                       g_dw_dma2.ch[0].perf.osr_lmt, &g_dw.cfg_single_l, &g_dw.cfg_single_h);
    u380_dw_encode_cfg(&g_dw_dma2, U380_DW_DIR_M2M, U380_DW_MBLK_LLI, 0U,
                       g_dw_dma2.ch[0].perf.osr_lmt, &g_dw.cfg_lli_l, &g_dw.cfg_lli_h);
    uint32_t ctl_l_base = 0U;
    u380_dw_build_ctl(U380_DW_DIR_M2M, 0U, &g_dw_dma2.ch[0].perf, 0U, 0U, 0U,
                      &ctl_l_base, &g_dw.ctl_h_base);
    for (uint32_t w = 0U; w < 4U; ++w) {
        g_dw.ctl_l_w[w] = dw_ctl_l_for_w(ctl_l_base, w);
    }
    g_dw.ctl_h_valid = g_dw.ctl_h_base | U380_DW_CTL_H_LLI_VALID;
    g_dw.ctl_h_last  = g_dw.ctl_h_valid | U380_DW_CTL_H_LLI_LAST | U380_DW_CTL_H_IOC_BLKTFR;

    /* Pre-zero and pre-link all 4 static 64 B-aligned LLI pools once at boot */
    for (uint32_t c = 0U; c < U380_DW_DMAC_DEFAULT_CHANS; ++c) {
        uint32_t cap = 0U;
        u380_dw_lli_t *pool = dw_dma2_lli_pool(c, &cap);
        dw_ch_t *ch = &g_dw.ch[c];
        ch->lli_pool = pool;
        ch->lli_cap  = (uint8_t)cap;
        uint32_t *wp = (uint32_t *)(void *)pool;
        uint32_t words = cap * (U380_DW_DMAC_LLI_SIZE / 4U);
        for (uint32_t w = 0U; w < words; ++w) wp[w] = 0U;
        for (uint32_t k = 0U; k < cap; ++k) {
            pool[k].llp_l = (k + 1U < cap)
                                ? u380_dw_n22_cpu_to_bus((uint32_t)(uintptr_t)&pool[k + 1U])
                                : 0U;
            pool[k].ctl_h = g_dw.ctl_h_valid;
        }

        uintptr_t ch_base = ch->mmio_base;
        uint32_t irq_mask = U380_DW_IRQ_ALL_ERR | U380_DW_IRQ_CH_ABORTED;
        u380_dw_mmio_w32(ch_base, U380_DW_CH_INTCLEAR, U380_DW_IRQ_ALL);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_INTSTATUS_ENA, irq_mask);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_INTSIGNAL_ENA, 0U);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_SAR_H, 0U);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_DAR_H, 0U);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_LLP_H, 0U);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CTL_H, g_dw.ctl_h_base);
    }

    g_dw_dma2_enabled = 1U;
    ctrl->fw_dw_enabled = 1U;
}

static __attribute__((noinline)) void dw_dma2_handle_err_chans(uint32_t err_chans) {
    n22_sdio_ctrl_t *ctrl = (n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR;
    while (err_chans != 0U) {
        uint32_t c = dw_ctz4(err_chans);
        err_chans &= (err_chans - 1U);
        dw_ch_t *ch = &g_dw.ch[c];
        uintptr_t ch_base = ch->mmio_base;
        uint32_t istat = u380_dw_mmio_r32(ch_base, U380_DW_CH_INTSTATUS);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_INTCLEAR, U380_DW_IRQ_ALL);
        if ((istat & (U380_DW_IRQ_ALL_ERR | U380_DW_IRQ_CH_ABORTED)) != 0U) {
            g_dw.err_tag_mask |= (1U << (ch->tag & 31U));
            ctrl->fw_dw_errs++;
        }
    }
}

static __attribute__((noinline)) void dw_dma2_recompute_done_seq(uint32_t done_mask) {
    dw_hot_t *dw = &g_dw;
    uint32_t act = dw->active_mask;
    if ((act | dw->stg_cnt) == 0U) {
        while (done_mask != 0U) {
            uint32_t c = dw_ctz4(done_mask);
            done_mask &= (done_mask - 1U);
            uint32_t s = dw->ch[c].seq;
            if ((int32_t)(s - dw->done_seq) > 0) dw->done_seq = s;
        }
        return;
    }
    uint32_t has = (dw->stg_cnt != 0U);
    uint32_t mn  = dw->stg_min_seq;
    while (act != 0U) {
        uint32_t c = dw_ctz4(act);
        act &= (act - 1U);
        uint32_t s = dw->ch[c].min_seq;
        if (!has || (int32_t)(s - mn) < 0) { mn = s; has = 1U; }
    }
    dw->done_seq = mn - 1U;
}

static __attribute__((noinline)) void dw_dma2_reap_done_mask(uint32_t done_mask) {
    dw_hot_t *dw = &g_dw;
    u380_dw_io_fence_ir();
    uint32_t err_chans = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_INTSTATUS) & done_mask;
    if (__builtin_expect(err_chans != 0U, 0)) {
        dw_dma2_handle_err_chans(err_chans);
    }
    uint32_t rem = (uint32_t)dw->active_mask & ~done_mask;
    dw->active_mask = (uint8_t)rem;
    if (__builtin_expect(dw->stg_cnt == 0U, 1)) {
        if (__builtin_expect(rem == 0U, 1)) {
            if (__builtin_expect((done_mask & (done_mask - 1U)) == 0U, 1)) {
                uint32_t s = dw->ch[dw_ctz4(done_mask)].seq;
                if ((int32_t)(s - dw->done_seq) > 0) dw->done_seq = s;
                return;
            }
        } else if (__builtin_expect((rem & (rem - 1U)) == 0U, 1)) {
            dw->done_seq = dw->ch[dw_ctz4(rem)].min_seq - 1U;
            return;
        }
    }
    dw_dma2_recompute_done_seq(done_mask);
}

static inline void dw_dma2_wait_chan(uint32_t ch) {
    uint32_t bit = 1U << ch;
    if ((g_dw.active_mask & bit) == 0U) return;
    uint32_t chen;
    while (((chen = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L)) & bit) != 0U) { }
    uint32_t done = g_dw.active_mask & ~chen;
    if (__builtin_expect(done == 0U, 0)) done = bit;
    dw_dma2_reap_done_mask(done);
}

static __attribute__((noinline)) void dw_dma2_wait_chans_mask(uint32_t mask) {
    if (mask & (1U << 3)) dw_dma2_wait_chan(3U);
    if (mask & (1U << 0)) dw_dma2_wait_chan(0U);
}

static __attribute__((noinline)) void dw_dma2_poll_all(void) {
    uint32_t act = g_dw.active_mask;
    if (act == 0U) return;
    uint32_t chen = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L);
    uint32_t done = act & ~chen;
    if (done != 0U) {
        dw_dma2_reap_done_mask(done);
    }
}

static inline uint32_t dw_dma2_pick_pair(uint32_t primary, uint32_t secondary) {
    uint32_t pbit = 1U << primary;
    uint32_t sbit = 1U << secondary;
    uint32_t act = g_dw.active_mask;
    if (__builtin_expect((act & pbit) == 0U, 1)) return primary;
    if ((act & sbit) == 0U) return secondary;
    dw_dma2_poll_all();
    act = g_dw.active_mask;
    if ((act & pbit) == 0U) return primary;
    if ((act & sbit) == 0U) return secondary;
    return primary;
}

static inline uint32_t dw_dma2_pick_chan(uint32_t tag) {
    if (__builtin_expect(tag == DMA2_TAG_SDIO_TX, 1)) {
        return dw_dma2_pick_pair(2U, 1U);
    }
    if (__builtin_expect(tag >= DMA2_TAG_PF_BASE, 0)) {
        uint32_t act = g_dw.active_mask;
        return ((act & 1U) == 0U) ? 0U : (((act & 8U) == 0U) ? 3U : 0U);
    }
    if (tag == DMA2_TAG_USB_TX || tag == DMA2_TAG_L3_TX) return 1U;
    if (tag >= DMA2_TAG_SDIO_STAGE_BASE) return 2U;
    if (tag == DMA2_TAG_UL) return dw_dma2_pick_pair(3U, 0U);
    if (tag == DMA2_TAG_PUNT) return 3U;
    uint32_t act = g_dw.active_mask;
    return ((act & 1U) == 0U) ? 0U : (((act & 8U) == 0U) ? 3U : 0U);
}

static inline void dw_dma2_patch_tail_and_kick(
    n22_sdio_ctrl_t *ctrl, dw_hot_t *dw, dw_ch_t *c,
    uint32_t ch_idx, uint32_t n, uint32_t min_seq, uint32_t max_seq, uint32_t tag) {
    uint32_t new_last = n - 1U;
    uint32_t prev = c->last_lli;
    u380_dw_lli_t *pool = c->lli_pool;
    if (__builtin_expect(new_last != prev, 0)) {
        if (prev != 0xFFU) {
            pool[prev].llp_l = u380_dw_n22_cpu_to_bus((uint32_t)(uintptr_t)&pool[prev + 1U]);
            pool[prev].ctl_h = dw->ctl_h_valid;
        }
        pool[new_last].llp_l = 0U;
        pool[new_last].ctl_h = dw->ctl_h_last;
        c->last_lli = (uint8_t)new_last;
    }

    uintptr_t ch_base = c->mmio_base;
    u380_dw_mmio_w32(ch_base, U380_DW_CH_LLP_L, u380_dw_n22_cpu_to_bus((uint32_t)(uintptr_t)pool));
    if (__builtin_expect(c->mode != U380_DW_MODE_LLI, 0)) {
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CFG_L, dw->cfg_lli_l);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CFG_H, dw->cfg_lli_h);
        c->mode = U380_DW_MODE_LLI;
    }
    uint32_t bit = 1U << ch_idx;
    dw->active_mask |= (uint8_t)bit;
    c->min_seq = min_seq;
    c->seq     = max_seq;
    c->tag     = tag;
    ctrl->fw_dw_kicks++;
    ctrl->fw_dw_lli_chains++;
    ctrl->fw_dw_lli_descs += n;

    u380_dw_io_fence_wo();
    u380_dw_mmio_w32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L,
                     bit | (bit << U380_DW_CHEN_WE_SHIFT_8CH));
}

static __attribute__((noinline)) void dw_dma2_flush_staged(n22_sdio_ctrl_t *ctrl) {
    dw_hot_t *dw = &g_dw;
    uint32_t n = dw->stg_cnt;
    if (n == 0U) return;
    uint32_t ch = dw->stg_ch;
    dw->stg_cnt = 0U;
    dw_dma2_patch_tail_and_kick(ctrl, dw, &dw->ch[ch], ch, n, dw->stg_min_seq, dw->stg_max_seq, dw->stg_tag);
}

static __attribute__((noinline)) uint32_t dw_dma2_completed_cnt(void) {
    dw_dma2_poll_all();
    dw_hot_t *dw = &g_dw;
    if ((dw->active_mask | dw->stg_cnt) == 0U) return g_dma2_submitted;
    return dw->done_seq;
}

static inline void dw_dma2_kick_single_inline(
    n22_sdio_ctrl_t *ctrl, uint32_t ch_idx,
    uint32_t src_addr, uint32_t dst_addr, uint32_t len,
    uint32_t tag, uint32_t seq) {
    dw_hot_t *dw = &g_dw;
    if (__builtin_expect(dw->stg_cnt != 0U && dw->stg_ch == ch_idx, 0)) {
        dw_dma2_flush_staged(ctrl);
    }
    uint32_t src_bus  = u380_dw_n22_cpu_to_bus(src_addr);
    uint32_t dst_bus  = u380_dw_n22_cpu_to_bus(dst_addr);
    uint32_t w_enc    = dw_width_enc(src_bus | dst_bus | len);
    uint32_t block_ts = (len >> w_enc) - 1U;
    uint32_t ctl_l    = dw->ctl_l_w[w_enc];

    dw_dma2_wait_chan(ch_idx);

    dw_ch_t *c = &dw->ch[ch_idx];
    uintptr_t ch_base = c->mmio_base;
    u380_dw_mmio_w32(ch_base, U380_DW_CH_SAR_L, src_bus);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_DAR_L, dst_bus);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_BLOCK_TS, block_ts);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_CTL_L, ctl_l);
    if (__builtin_expect(c->mode != U380_DW_MODE_SINGLE, 0)) {
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CTL_H, dw->ctl_h_base);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CFG_L, dw->cfg_single_l);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CFG_H, dw->cfg_single_h);
        c->mode = U380_DW_MODE_SINGLE;
    }

    uint32_t bit = 1U << ch_idx;
    dw->active_mask |= (uint8_t)bit;
    c->min_seq = seq;
    c->seq     = seq;
    c->tag     = tag;
    ctrl->fw_dw_kicks++;
    ctrl->fw_dw_single_xfers++;

    u380_dw_io_fence_wo();
    u380_dw_mmio_w32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L,
                     bit | (bit << U380_DW_CHEN_WE_SHIFT_8CH));
}

static __attribute__((noinline)) int dw_dma2_xfer_other(
    n22_sdio_ctrl_t *ctrl, uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t tag) {
    dw_hot_t *dw = &g_dw;
    uint32_t ch_idx = dw_dma2_pick_chan(tag);
    uint32_t bit = 1U << ch_idx;
    if (__builtin_expect(dw->stg_cnt != 0U && dw->stg_ch == ch_idx, 0)) {
        dw_dma2_flush_staged(ctrl);
    }
    uint32_t src_bus  = u380_dw_n22_cpu_to_bus(src_addr);
    uint32_t dst_bus  = u380_dw_n22_cpu_to_bus(dst_addr);
    uint32_t w_enc    = dw_width_enc(src_bus | dst_bus | len);
    uint32_t block_ts = (len >> w_enc) - 1U;
    uint32_t ctl_l    = dw->ctl_l_w[w_enc];

    if (__builtin_expect((dw->active_mask & bit) != 0U, 0)) {
        dw_dma2_wait_chan(ch_idx);
    }

    dw_ch_t *c = &dw->ch[ch_idx];
    uintptr_t ch_base = c->mmio_base;
    u380_dw_mmio_w32(ch_base, U380_DW_CH_SAR_L, src_bus);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_DAR_L, dst_bus);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_BLOCK_TS, block_ts);
    u380_dw_mmio_w32(ch_base, U380_DW_CH_CTL_L, ctl_l);
    if (__builtin_expect(c->mode != U380_DW_MODE_SINGLE, 0)) {
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CTL_H, dw->ctl_h_base);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CFG_L, dw->cfg_single_l);
        u380_dw_mmio_w32(ch_base, U380_DW_CH_CFG_H, dw->cfg_single_h);
        c->mode = U380_DW_MODE_SINGLE;
    }
    g_dma2_submitted++;
    ctrl->fw_dma2_kicks++;
    ctrl->fw_dw_kicks++;
    ctrl->fw_dw_single_xfers++;

    u380_dw_io_fence_wo();
    u380_dw_mmio_w32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L, bit | (bit << U380_DW_CHEN_WE_SHIFT_8CH));
    while ((u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L) & bit) != 0U) { }
    u380_dw_io_fence_ir();
    uint32_t err = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_INTSTATUS) & bit;
    if (__builtin_expect(err != 0U, 0)) {
        c->tag = tag;
        dw_dma2_handle_err_chans(err);
        dw->err_tag_mask &= ~(1U << (tag & 31U));
        return -1;
    }
    return 0;
}

static __attribute__((noinline)) int dw_dma2_xfer(
    n22_sdio_ctrl_t *ctrl, uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t tag) {
    if (__builtin_expect(tag != DMA2_TAG_UL, 0)) {
        return dw_dma2_xfer_other(ctrl, src_addr, dst_addr, len, tag);
    }
    dw_hot_t *dw = &g_dw;
    uint32_t src_bus, dst_bus, w_enc;
    if (__builtin_expect(len == 64U && ((src_addr | dst_addr) & 7U) == 0U, 1)) {
        src_bus = src_addr;
        dst_bus = u380_dw_n22_cpu_to_bus(dst_addr);
        w_enc   = U380_DW_TR_WIDTH_64;
    } else {
        src_bus = u380_dw_n22_cpu_to_bus(src_addr);
        dst_bus = u380_dw_n22_cpu_to_bus(dst_addr);
        w_enc   = dw_width_enc(src_bus | dst_bus | len);
    }
    if (__builtin_expect((dw->active_mask & 8U) != 0U, 0)) {
        dw_dma2_wait_chans_mask(8U);
    }
    uintptr_t ch3 = DMA2_SG_MMIO_BASE + U380_DW_CHAN_BASE(3U);
    u380_dw_mmio_w32(ch3, U380_DW_CH_SAR_L, src_bus);
    u380_dw_mmio_w32(ch3, U380_DW_CH_DAR_L, dst_bus);
    u380_dw_mmio_w32(ch3, U380_DW_CH_BLOCK_TS, (len >> w_enc) - 1U);
    u380_dw_mmio_w32(ch3, U380_DW_CH_CTL_L, dw->ctl_l_w[w_enc]);
    if (__builtin_expect(dw->ch[3].mode != U380_DW_MODE_SINGLE, 0)) {
        u380_dw_mmio_w32(ch3, U380_DW_CH_CTL_H, dw->ctl_h_base);
        u380_dw_mmio_w32(ch3, U380_DW_CH_CFG_L, dw->cfg_single_l);
        u380_dw_mmio_w32(ch3, U380_DW_CH_CFG_H, dw->cfg_single_h);
        dw->ch[3].mode = U380_DW_MODE_SINGLE;
    }
    g_dma2_submitted++;
    ctrl->fw_dma2_kicks++;
    ctrl->fw_dw_kicks++;
    ctrl->fw_dw_single_xfers++;

    u380_dw_io_fence_wo();
    u380_dw_mmio_w32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L, 0x0808U);
    while ((u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L) & 8U) != 0U) { }
    u380_dw_io_fence_ir();
    uint32_t err = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_INTSTATUS) & 8U;
    if (__builtin_expect(err != 0U, 0)) {
        dw->ch[3].tag = DMA2_TAG_UL;
        dw_dma2_handle_err_chans(err);
        dw->err_tag_mask &= ~(1U << (DMA2_TAG_UL & 31U));
        return -1;
    }
    return 0;
}

static __attribute__((noinline)) int dw_dma2_xfer2_ul(
    n22_sdio_ctrl_t *ctrl,
    uint32_t src0, uint32_t dst0, uint32_t len0,
    uint32_t src1, uint32_t dst1, uint32_t len1) {
    dw_hot_t *dw = &g_dw;
    if (__builtin_expect((dw->active_mask & 0x9U) != 0U, 0)) {
        dw_dma2_wait_chans_mask(dw->active_mask & 0x9U);
    }
    uint32_t s0 = src0 + (U380_N22_DLM_BUS_BASE - U380_N22_DLM_CPU_BASE);
    uint32_t d0 = dst0;
    uint32_t w0 = dw_width_enc(s0 | d0 | len0);
    uintptr_t ch3 = DMA2_SG_MMIO_BASE + U380_DW_CHAN_BASE(3U);
    u380_dw_mmio_w32(ch3, U380_DW_CH_SAR_L, s0);
    u380_dw_mmio_w32(ch3, U380_DW_CH_DAR_L, d0);
    u380_dw_mmio_w32(ch3, U380_DW_CH_BLOCK_TS, (len0 >> w0) - 1U);
    u380_dw_mmio_w32(ch3, U380_DW_CH_CTL_L, dw->ctl_l_w[w0]);
    if (__builtin_expect(dw->ch[3].mode != U380_DW_MODE_SINGLE, 0)) {
        u380_dw_mmio_w32(ch3, U380_DW_CH_CTL_H, dw->ctl_h_base);
        u380_dw_mmio_w32(ch3, U380_DW_CH_CFG_L, dw->cfg_single_l);
        u380_dw_mmio_w32(ch3, U380_DW_CH_CFG_H, dw->cfg_single_h);
        dw->ch[3].mode = U380_DW_MODE_SINGLE;
    }

    uint32_t s1 = src1;
    uint32_t d1 = dst1;
    uint32_t w1 = ((len1 & 1U) != 0U) ? 0U : dw_width_enc(s1 | d1 | len1);
    uintptr_t ch0 = DMA2_SG_MMIO_BASE + U380_DW_CHAN_BASE(0U);
    u380_dw_mmio_w32(ch0, U380_DW_CH_SAR_L, s1);
    u380_dw_mmio_w32(ch0, U380_DW_CH_DAR_L, d1);
    u380_dw_mmio_w32(ch0, U380_DW_CH_BLOCK_TS, (len1 >> w1) - 1U);
    u380_dw_mmio_w32(ch0, U380_DW_CH_CTL_L, dw->ctl_l_w[w1]);
    if (__builtin_expect(dw->ch[0].mode != U380_DW_MODE_SINGLE, 0)) {
        u380_dw_mmio_w32(ch0, U380_DW_CH_CTL_H, dw->ctl_h_base);
        u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_L, dw->cfg_single_l);
        u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_H, dw->cfg_single_h);
        dw->ch[0].mode = U380_DW_MODE_SINGLE;
    }

    g_dma2_submitted += 2U;
    ctrl->fw_dma2_kicks += 2U;
    ctrl->fw_dw_kicks += 2U;
    ctrl->fw_dw_single_xfers += 2U;

    u380_dw_io_fence_wo();
    u380_dw_mmio_w32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L, 0x0909U);
    while ((u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L) & 0x9U) != 0U) { }
    u380_dw_io_fence_ir();
    uint32_t err = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_INTSTATUS) & 0x9U;
    if (__builtin_expect(err != 0U, 0)) {
        dw->ch[3].tag = DMA2_TAG_UL;
        dw->ch[0].tag = DMA2_TAG_UL;
        dw_dma2_handle_err_chans(err);
        dw->err_tag_mask &= ~(1U << (DMA2_TAG_UL & 31U));
        return -1;
    }
    return 0;
}

static inline void dw_dma2_stage_append(n22_sdio_ctrl_t *ctrl, uint32_t src_addr, uint32_t dst_addr,
                                        uint32_t len, uint32_t tag, uint32_t seq) {
    dw_hot_t *dw = &g_dw;
    if (__builtin_expect(dw->stg_cnt != 0U && dw->stg_tag != tag, 0)) {
        dw_dma2_flush_staged(ctrl);
    }
    if (dw->stg_cnt == 0U) {
        uint32_t ch = dw_dma2_pick_chan(tag);
        dw_dma2_wait_chan(ch);
        dw->stg_ch      = (uint8_t)ch;
        dw->stg_tag     = tag;
        dw->stg_min_seq = seq;
        dw->stg_ptr     = dw->ch[ch].lli_pool;
    }
    u380_dw_lli_t *it = dw->stg_ptr++;
    uint32_t src_bus  = u380_dw_n22_cpu_to_bus(src_addr);
    uint32_t dst_bus  = u380_dw_n22_cpu_to_bus(dst_addr);
    uint32_t w_enc    = dw_width_enc(src_bus | dst_bus | len);
    it->sar_l         = src_bus;
    it->dar_l         = dst_bus;
    it->block_ts      = (len >> w_enc) - 1U;
    it->ctl_l         = dw->ctl_l_w[w_enc];
    dw->stg_cnt++;
    dw->stg_max_seq   = seq;
}

static __attribute__((noinline)) uint32_t dw_dma2_submit_async_other(
    n22_sdio_ctrl_t *ctrl, uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t tag, uint32_t seq) {
    if (tag == DMA2_TAG_SDIO_TX || tag == DMA2_TAG_USB_TX) {
        dw_dma2_stage_append(ctrl, src_addr, dst_addr, len, tag, seq);
        if (g_dw.stg_cnt >= 6U) dw_dma2_flush_staged(ctrl);
        return seq;
    }
    uint32_t ch = dw_dma2_pick_chan(tag);
    dw_dma2_kick_single_inline(ctrl, ch, src_addr, dst_addr, len, tag, seq);
    return seq;
}

static __attribute__((noinline)) uint32_t dw_dma2_submit_async(
    n22_sdio_ctrl_t *ctrl, uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t tag) {
    dw_hot_t *dw = &g_dw;
    uint32_t seq = ++g_dma2_submitted;
    ctrl->fw_dma2_kicks++;

    if (__builtin_expect(tag < DMA2_TAG_PF_BASE, 0)) {
        return dw_dma2_submit_async_other(ctrl, src_addr, dst_addr, len, tag, seq);
    }
    uint32_t s = src_addr;
    uint32_t d = dst_addr + (U380_N22_DLM_BUS_BASE - U380_N22_DLM_CPU_BASE);
    uint32_t block_ts, ctl_l;
    if (__builtin_expect(((len & 1U) == 0U) && ((d & 2U) != 0U), 1)) {
        block_ts = (len >> 1) - 1U;
        ctl_l    = dw->ctl_l_w[U380_DW_TR_WIDTH_16];
    } else {
        uint32_t w = dw_width_enc(s | d | len);
        block_ts = (len >> w) - 1U;
        ctl_l    = dw->ctl_l_w[w];
    }
    if (__builtin_expect((dw->active_mask & 1U) != 0U, 1)) {
        uint32_t chen;
        while (((chen = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L)) & 1U) != 0U) { }
        uint32_t done = (uint32_t)dw->active_mask & ~chen;
        if (__builtin_expect(done == 1U, 1)) {
            u380_dw_io_fence_ir();
            uint32_t err0 = u380_dw_mmio_r32(DMA2_SG_MMIO_BASE, U380_DW_REG_INTSTATUS) & 1U;
            if (__builtin_expect(err0 != 0U, 0)) {
                dw_dma2_handle_err_chans(err0);
            }
            dw->active_mask &= (uint8_t)~1U;
            if ((dw->active_mask | dw->stg_cnt) == 0U) {
                uint32_t s0 = dw->ch[0].seq;
                if ((int32_t)(s0 - dw->done_seq) > 0) dw->done_seq = s0;
            }
        } else {
            dw_dma2_reap_done_mask(done);
        }
    }
    uintptr_t ch0 = DMA2_SG_MMIO_BASE + U380_DW_CHAN_BASE(0U);
    u380_dw_mmio_w32(ch0, U380_DW_CH_SAR_L, s);
    u380_dw_mmio_w32(ch0, U380_DW_CH_DAR_L, d);
    u380_dw_mmio_w32(ch0, U380_DW_CH_BLOCK_TS, block_ts);
    u380_dw_mmio_w32(ch0, U380_DW_CH_CTL_L, ctl_l);
    if (__builtin_expect(dw->ch[0].mode != U380_DW_MODE_SINGLE, 0)) {
        u380_dw_mmio_w32(ch0, U380_DW_CH_CTL_H, dw->ctl_h_base);
        u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_L, dw->cfg_single_l);
        u380_dw_mmio_w32(ch0, U380_DW_CH_CFG_H, dw->cfg_single_h);
        dw->ch[0].mode = U380_DW_MODE_SINGLE;
    }
    dw->active_mask |= 1U;
    dw->ch[0].min_seq = seq;
    dw->ch[0].seq     = seq;
    dw->ch[0].tag     = tag;
    ctrl->fw_dw_kicks++;
    ctrl->fw_dw_single_xfers++;
    u380_dw_io_fence_wo();
    u380_dw_mmio_w32(DMA2_SG_MMIO_BASE, U380_DW_REG_CHEN_L, 0x0101U);
    return seq;
}

static __attribute__((noinline)) uint32_t dw_dma2_submit_sdio_tx3(
    n22_sdio_ctrl_t *ctrl,
    uint32_t s1, uint32_t cur_ddr, uint32_t l1,
    uint32_t s2, uint32_t l2) {
    dw_hot_t *dw = &g_dw;
    uint32_t seq1 = g_dma2_submitted + 1U;
    if (__builtin_expect(dw->stg_cnt != 0U && dw->stg_tag != DMA2_TAG_SDIO_TX, 0)) {
        dw_dma2_flush_staged(ctrl);
    }
    if (dw->stg_cnt == 0U) {
        uint32_t act = dw->active_mask;
        uint32_t ch;
        if ((act & 4U) == 0U) {
            ch = 2U;
        } else if ((act & 2U) == 0U) {
            ch = 1U;
        } else {
            dw_dma2_poll_all();
            act = dw->active_mask;
            ch = ((act & 4U) == 0U) ? 2U : (((act & 2U) == 0U) ? 1U : 2U);
            dw_dma2_wait_chan(ch);
        }
        dw->stg_ch      = (uint8_t)ch;
        dw->stg_tag     = DMA2_TAG_SDIO_TX;
        dw->stg_min_seq = seq1;
        dw->stg_ptr     = dw->ch[ch].lli_pool;
    }

    u380_dw_lli_t *it = dw->stg_ptr;
    uint32_t cnt      = dw->stg_cnt;
    uint32_t cur_seq  = seq1;

    uint32_t sb1 = s1 + (U380_N22_DLM_BUS_BASE - U380_N22_DLM_CPU_BASE);
    uint32_t w1  = ((l1 & 1U) == 0U) ? U380_DW_TR_WIDTH_16 : U380_DW_TR_WIDTH_8;
    it->sar_l    = sb1;
    it->dar_l    = cur_ddr;
    it->block_ts = (l1 >> w1) - 1U;
    it->ctl_l    = dw->ctl_l_w[w1];
    it++;
    cnt++;

    if (l2 > 0U) {
        cur_seq++;
        uint32_t d2 = cur_ddr + l1;
        uint32_t w2 = ((l2 & 1U) != 0U) ? U380_DW_TR_WIDTH_8 : dw_width_enc(s2 | d2 | l2);
        it->sar_l    = s2;
        it->dar_l    = d2;
        it->block_ts = (l2 >> w2) - 1U;
        it->ctl_l    = dw->ctl_l_w[w2];
        it++;
        cnt++;
    }
    uint32_t added = (cur_seq - seq1) + 1U;
    g_dma2_submitted = cur_seq;
    ctrl->fw_dma2_kicks += added;
    dw->last_dl_seq = cur_seq;
    if (cnt >= 8U) {
        uint32_t ch = dw->stg_ch;
        dw->stg_cnt = 0U;
        dw_dma2_patch_tail_and_kick(ctrl, dw, &dw->ch[ch], ch, cnt, dw->stg_min_seq, cur_seq, DMA2_TAG_SDIO_TX);
    } else {
        dw->stg_ptr     = it;
        dw->stg_cnt     = (uint8_t)cnt;
        dw->stg_max_seq = cur_seq;
    }
    return seq1;
}

/* Direct zero-copy HW_SG DL header prefetch (1 or 2 frames -> direct LLI fill, no sg_pf_banks copy!) */
static __attribute__((noinline)) uint32_t dw_dma2_submit_pf_sg(
    n22_sdio_ctrl_t *ctrl, uint32_t first_slot, uint32_t ngrp, uint32_t nb) {
    dw_hot_t *dw = &g_dw;
    uint32_t seq = ++g_dma2_submitted;
    ctrl->fw_dma2_kicks++;
    ctrl->fw_dma2_sg_chains++;
    ctrl->fw_dma2_sg_descs += ngrp;

    uint32_t act = dw->active_mask;
    uint32_t ch = ((act & 1U) == 0U) ? 0U : (((act & 8U) == 0U) ? 3U : 0U);
    if (__builtin_expect((act & (1U << ch)) != 0U, 0)) {
        dw_dma2_wait_chan(ch);
    }
    dw_ch_t *c = &dw->ch[ch];
    u380_dw_lli_t *it = c->lli_pool;
    uint32_t ctl16 = dw->ctl_l_w[U380_DW_TR_WIDTH_16];
    uint32_t dst_cur = u380_dw_n22_cpu_to_bus(SDI1_DLM_TX_SCRATCH_ADDR + (nb << 8) + 58U);
    for (uint32_t g = 0U; g < ngrp; ++g) {
        uint32_t sg_sl = (first_slot + g) & SDI1_DL_SLOT_MASK;
        uint32_t sg_l  = (uint32_t)ctrl->dl_slot_lens[sg_sl];
        it->sar_l      = SDI1_DL_RX_POOL_BASE + (sg_sl << 11);
        it->dar_l      = dst_cur;
        if (__builtin_expect(sg_l >= 64U, 1)) {
            it->block_ts = 31U;
            it->ctl_l    = ctl16;
        } else if ((sg_l & 1U) == 0U) {
            it->block_ts = (sg_l >> 1) - 1U;
            it->ctl_l    = ctl16;
        } else {
            it->block_ts = sg_l - 1U;
            it->ctl_l    = dw->ctl_l_w[U380_DW_TR_WIDTH_8];
        }
        dst_cur += 128U;
        it++;
    }
    dw_dma2_patch_tail_and_kick(ctrl, dw, c, ch, ngrp, seq, seq, DMA2_TAG_PF_BASE);
    return seq;
}

/* Single-pass fused HW_SG descriptor -> DW LLI filler & kicker (zero double-scan, zero nested calls) */
static __attribute__((noinline)) uint32_t dw_dma2_submit_sg_async(
    n22_sdio_ctrl_t *ctrl, uint32_t desc_addr, uint32_t desc_count, uint32_t tag) {
    dw_hot_t *dw = &g_dw;
    const sdi1_dma2_sg_desc_t *p = (const sdi1_dma2_sg_desc_t *)(uintptr_t)desc_addr;
    const sdi1_dma2_sg_desc_t *end_all = p + desc_count;
    uint32_t seq = ++g_dma2_submitted;
    ctrl->fw_dma2_kicks++;
    ctrl->fw_dma2_sg_chains++;
    ctrl->fw_dma2_sg_descs += desc_count;

    const uint32_t *ctl_w = dw->ctl_l_w;
    uint32_t kicked_runs = 0U;

    while (p < end_all) {
        if (__builtin_expect(p->length == 0U, 0)) {
            p++;
            continue;
        }
        uint32_t run_tag = p->client_idx;
        if (__builtin_expect(run_tag == 0U, 0)) run_tag = tag;
        uint32_t ch = dw_dma2_pick_chan(run_tag);
        if (__builtin_expect(dw->stg_cnt != 0U && dw->stg_ch == ch, 0)) {
            dw_dma2_flush_staged(ctrl);
        }
        if (__builtin_expect((dw->active_mask & (1U << ch)) != 0U, 0)) {
            dw_dma2_wait_chan(ch);
        }

        dw_ch_t *c = &dw->ch[ch];
        u380_dw_lli_t *pool = c->lli_pool;
        u380_dw_lli_t *it = pool;
        u380_dw_lli_t *pool_end = pool + c->lli_cap;
        const sdi1_dma2_sg_desc_t *q = p;
        do {
            uint32_t len = q->length;
            if (__builtin_expect(len != 0U, 1)) {
                uint32_t nt = q->client_idx;
                if (__builtin_expect(nt != run_tag, 0)) {
                    if (nt != 0U || tag != run_tag) break;
                }
                uint32_t src = u380_dw_n22_cpu_to_bus(q->src_addr);
                uint32_t dst = u380_dw_n22_cpu_to_bus(q->dst_addr);
                uint32_t w   = dw_width_enc(src | dst | len);
                it->sar_l    = src;
                it->dar_l    = dst;
                it->block_ts = (len >> w) - 1U;
                it->ctl_l    = ctl_w[w];
                it++;
            }
            q++;
        } while (q < end_all && it < pool_end);

        uint32_t n = (uint32_t)(it - pool);
        if (__builtin_expect(n > 0U, 1)) {
            if (__builtin_expect(kicked_runs != 0U && (int32_t)(dw->done_seq - seq) >= 0, 0)) {
                dw->done_seq = seq - 1U;
            }
            dw_dma2_patch_tail_and_kick(ctrl, dw, c, ch, n, seq, seq, run_tag);
            kicked_runs = 1U;
        }
        p = q;
    }
    return seq;
}

static __attribute__((noinline)) void dw_dma2_wait_seq(uint32_t seq) {
    dw_hot_t *dw = &g_dw;
    if (__builtin_expect((dw->active_mask & 1U) != 0U && dw->ch[0].seq == seq, 1)) {
        dw_dma2_wait_chan(0U);
        if (__builtin_expect((int32_t)(seq - dw->done_seq) <= 0, 1)) return;
    }
    if (__builtin_expect((dw->active_mask & 8U) != 0U && dw->ch[3].seq == seq, 0)) {
        dw_dma2_wait_chan(3U);
        if (__builtin_expect((int32_t)(seq - dw->done_seq) <= 0, 1)) return;
    }
    if (__builtin_expect(dw->stg_cnt != 0U &&
        (int32_t)(seq - dw->stg_min_seq) >= 0 &&
        (int32_t)(seq - dw->stg_max_seq) <= 0, 0)) {
        dw_dma2_flush_staged((n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR);
    }
    uint32_t act = dw->active_mask;
    while (act != 0U) {
        uint32_t c = dw_ctz4(act);
        act &= (act - 1U);
        if ((int32_t)(seq - dw->ch[c].min_seq) >= 0 &&
            (int32_t)(seq - dw->ch[c].seq) <= 0) {
            dw_dma2_wait_chan(c);
        }
    }
}

static __attribute__((noinline)) void dw_dma2_wait_all(void) {
    dw_hot_t *dw = &g_dw;
    if (dw->stg_cnt != 0U) {
        dw_dma2_flush_staged((n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR);
    }
    uint32_t act = dw->active_mask;
    while (act != 0U) {
        uint32_t c = dw_ctz4(act);
        act &= (act - 1U);
        dw_dma2_wait_chan(c);
    }
}

static __attribute__((noinline)) int dw_dma2_fence_tag(uint32_t tag) {
    dw_hot_t *dw = &g_dw;
    if (dw->stg_cnt != 0U && dw->stg_tag == tag) {
        dw_dma2_flush_staged((n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR);
    }
    uint32_t act = dw->active_mask;
    while (act != 0U) {
        uint32_t c = dw_ctz4(act);
        act &= (act - 1U);
        if (dw->ch[c].tag == tag) {
            dw_dma2_wait_chan(c);
        }
    }
    uint32_t tbit = 1U << (tag & 31U);
    if (__builtin_expect((dw->err_tag_mask & tbit) != 0U, 0)) {
        dw->err_tag_mask &= ~tbit;
        return -1;
    }
    return 0;
}

static inline uint32_t dma2_maybe_inject_err(n22_sdio_ctrl_t *ctrl, uint32_t dst_addr) {
    uint32_t nth = ctrl->inject_dma2_err_nth;
    if (nth != 0U) {
        g_dma2_call_cnt++;
        if (g_dma2_call_cnt == nth) return 0x90000000U;
    }
    return dst_addr;
}

static inline uint32_t dma2_completed_cnt(void) {
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        if ((g_dw.active_mask | g_dw.stg_cnt) == 0U) return g_dma2_submitted;
        return dw_dma2_completed_cnt();
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    return dma2->completed_cnt;
}

static inline int dma2_consume_tag_err(uint32_t tag) {
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        if (__builtin_expect(g_dw.err_tag_mask == 0U, 1)) return 0;
        uint32_t tbit = 1U << (tag & 31U);
        if (g_dw.err_tag_mask & tbit) {
            g_dw.err_tag_mask &= ~tbit;
            return -1;
        }
        return 0;
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    uint32_t tbit = 1U << (tag & 31U);
    uint32_t em = dma2->err_tag_mask;
    if (em & tbit) {
        dma2->err_tag_mask = tbit; /* W1C only this tag */
        __asm__ volatile("" ::: "memory");
        return -1;
    }
    return 0;
}

static inline int dma2_xfer(uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t tag) {
    if (len == 0U) return 0;
    n22_sdio_ctrl_t *ctrl = (n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR;
    dst_addr = dma2_maybe_inject_err(ctrl, dst_addr);
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        return dw_dma2_xfer(ctrl, src_addr, dst_addr, len, tag);
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    __asm__ volatile("" ::: "memory");
    dma2->src_addr   = src_addr;
    dma2->dst_addr   = dst_addr;
    dma2->length     = len;
    dma2->client_idx = tag;
    __asm__ volatile("" ::: "memory");
    dma2->ctrl       = 1U;
    g_dma2_submitted++;
    ctrl->fw_dma2_kicks++;
    while (dma2->completed_cnt < g_dma2_submitted) { }
    dma2->status = 0x2U; /* W1C STAT_DONE only; preserve other tags' error bits */
    __asm__ volatile("" ::: "memory");
    return dma2_consume_tag_err(tag);
}

static inline uint32_t dma2_submit_async(uint32_t src_addr, uint32_t dst_addr, uint32_t len, uint32_t tag) {
    if (len == 0U) return g_dma2_submitted;
    n22_sdio_ctrl_t *ctrl = (n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR;
    dst_addr = dma2_maybe_inject_err(ctrl, dst_addr);
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        return dw_dma2_submit_async(ctrl, src_addr, dst_addr, len, tag);
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    while (dma2->queue_depth >= 24U) { }
    __asm__ volatile("" ::: "memory");
    dma2->src_addr   = src_addr;
    dma2->dst_addr   = dst_addr;
    dma2->length     = len;
    dma2->client_idx = tag;
    __asm__ volatile("" ::: "memory");
    dma2->ctrl       = 0x9U; /* START | ASYNC_EN */
    g_dma2_submitted++;
    ctrl->fw_dma2_kicks++;
    return g_dma2_submitted;
}

static inline uint32_t dma2_submit_sg_async(uint32_t desc_addr, uint32_t desc_count, uint32_t tag) {
    if (desc_count == 0U) return g_dma2_submitted;
    n22_sdio_ctrl_t *ctrl = (n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR;
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        return dw_dma2_submit_sg_async(ctrl, desc_addr, desc_count, tag);
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    while (dma2->queue_depth >= 24U) { }
    __asm__ volatile("" ::: "memory");
    dma2->sg_desc_addr  = desc_addr;
    dma2->sg_desc_count = desc_count;
    dma2->client_idx    = tag;
    __asm__ volatile("" ::: "memory");
    dma2->ctrl          = 0xCU; /* SG_START | ASYNC_EN */
    g_dma2_submitted++;
    ctrl->fw_dma2_kicks++;
    ctrl->fw_dma2_sg_chains++;
    ctrl->fw_dma2_sg_descs += desc_count;
    return g_dma2_submitted;
}

static inline void dma2_wait_seq(uint32_t seq) {
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        if ((int32_t)(seq - g_dw.done_seq) > 0) dw_dma2_wait_seq(seq);
        return;
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    while (dma2->completed_cnt < seq) { }
}

static inline void dma2_wait_all(void) {
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        dw_dma2_wait_all();
        return;
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    while (dma2->completed_cnt < g_dma2_submitted) { }
    __asm__ volatile("" ::: "memory");
}

static inline int dma2_fence_tag(uint32_t tag) {
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        return dw_dma2_fence_tag(tag);
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    while (dma2->completed_cnt < g_dma2_submitted) { }
    dma2->status = 0x2U; /* W1C STAT_DONE only */
    __asm__ volatile("" ::: "memory");
    return dma2_consume_tag_err(tag);
}

/* V0.9.5.3 Patch 1 (P0-1): defer fw_dl_frames_consumed until DMA2 completes reading dl_ddr.
 * V0.9.8: Bounded per-frame SDIO WAIT staging ring (64 frames in HyperRAM SDI1_SDIO_WAIT_POOL_BASE).
 * Blocked SDIO frames stage their already-DNATed L3 payload into HyperRAM and release their DL RX
 * slot immediately, so:
 *   1) Independent USB/PureL3 frames in the SAME batch bypass SDIO credit/TX-slot WAIT (zero HOL).
 *   2) Subsequent batches never stall on DL RX ring wrap-around behind waiting SDIO frames.
 *   3) Normal fast path (empty wait queue) has zero deferred-consume overhead. */
#define SDIO_WAIT_STATE_COPYING 1U
#define SDIO_WAIT_STATE_READY   2U
#define SDIO_WAIT_STATE_ERROR   3U

typedef struct {
    uint32_t fid;
    uint32_t batch_id;
    uint32_t l3_len;
    uint32_t wslot;
    uint32_t stage_seq;
    uint32_t remote_ip;
    uint32_t static_gen;
    uint16_t client_idx;
    uint16_t entry_idx;
    uint16_t remote_port;
    uint16_t lan_port;
    uint16_t wan_port;
    uint8_t  client_gen;
    uint8_t  nat_proto;
    uint8_t  port_gen;
    uint8_t  act;
    uint8_t  dma1_kicks;
    uint8_t  stage_state;
    uint8_t  stage_tag;
    uint8_t  is_static;
    uint8_t  inv_dirty;
} sdio_wait_frame_t;

static sdio_wait_frame_t g_sdio_wait_q[SDI1_SDIO_WAIT_SLOT_COUNT];
static uint32_t          g_sdio_wait_head = 0U;
static uint32_t          g_sdio_wait_tail = 0U;
static uint32_t          g_sdio_wait_copying_cnt = 0U;

static inline void sdio_wait_sync_counters(n22_sdio_ctrl_t *ctrl) {
    ctrl->fw_sdio_wait_depth   = (uint32_t)(g_sdio_wait_tail - g_sdio_wait_head);
    ctrl->fw_sdio_wait_copying = g_sdio_wait_copying_cnt;
}

static void sdio_wait_reap_tag(n22_sdio_ctrl_t *ctrl, uint8_t tag) {
    if (g_sdio_wait_copying_cnt == 0U) return;
    uint32_t max_seq = 0U;
    uint32_t found = 0U;
    for (uint32_t pos = g_sdio_wait_head; pos != g_sdio_wait_tail; ++pos) {
        sdio_wait_frame_t *wf = &g_sdio_wait_q[pos & SDI1_SDIO_WAIT_SLOT_MASK];
        if (wf->stage_state == SDIO_WAIT_STATE_COPYING && wf->stage_tag == tag) {
            found = 1U;
            if (wf->stage_seq != 0U && (max_seq == 0U || (int32_t)(wf->stage_seq - max_seq) > 0)) {
                max_seq = wf->stage_seq;
            }
        }
    }
    if (!found) return;
    if (max_seq != 0U) {
        dma2_wait_seq(max_seq);
    } else {
        dma2_wait_all();
    }
    int err = dma2_consume_tag_err(tag);
    uint8_t next_st = (err != 0) ? SDIO_WAIT_STATE_ERROR : SDIO_WAIT_STATE_READY;
    for (uint32_t pos = g_sdio_wait_head; pos != g_sdio_wait_tail; ++pos) {
        sdio_wait_frame_t *wf = &g_sdio_wait_q[pos & SDI1_SDIO_WAIT_SLOT_MASK];
        if (wf->stage_state == SDIO_WAIT_STATE_COPYING && wf->stage_tag == tag) {
            wf->stage_state = next_st;
            wf->stage_seq   = 0U;
            if (g_sdio_wait_copying_cnt > 0U) g_sdio_wait_copying_cnt--;
        }
    }
    sdio_wait_sync_counters(ctrl);
}

static void sdio_wait_reap_all_staging(n22_sdio_ctrl_t *ctrl) {
    if (g_sdio_wait_copying_cnt == 0U) return;
    uint32_t err_mask = 0U;
    for (uint32_t t = 0U; t < 8U; ++t) {
        if (dma2_consume_tag_err(DMA2_TAG_SDIO_STAGE_BASE + t) != 0) {
            err_mask |= (1U << t);
        }
    }
    for (uint32_t pos = g_sdio_wait_head; pos != g_sdio_wait_tail; ++pos) {
        sdio_wait_frame_t *wf = &g_sdio_wait_q[pos & SDI1_SDIO_WAIT_SLOT_MASK];
        if (wf->stage_state == SDIO_WAIT_STATE_COPYING) {
            uint32_t tidx = (uint32_t)(wf->stage_tag - DMA2_TAG_SDIO_STAGE_BASE) & 7U;
            wf->stage_state = (err_mask & (1U << tidx)) ? SDIO_WAIT_STATE_ERROR : SDIO_WAIT_STATE_READY;
            wf->stage_seq   = 0U;
            if (g_sdio_wait_copying_cnt > 0U) g_sdio_wait_copying_cnt--;
        }
    }
    sdio_wait_sync_counters(ctrl);
}

typedef struct {
    uint32_t fid;
    uint32_t l3_len;
    uint32_t cur_ddr;
    uint32_t req_id;
    uint8_t  act;
    uint8_t  dma1_kicks;
} sdio_wait_comp_t;

static sdio_wait_comp_t g_sdio_wait_pend[32];
static uint32_t         g_sdio_wait_pend_cnt = 0U;

typedef struct {
    uint32_t seq;
    uint32_t cnt;
} dl_cons_ent_t;

static inline void dl_drain_consumed(n22_sdio_ctrl_t *ctrl, dl_cons_ent_t *q,
                                     uint32_t *head, uint32_t *tail) {
    if (*head == *tail) return;
    uint32_t done = dma2_completed_cnt();
    while (*head != *tail && q[*head & 31U].seq <= done) {
        dl_account_consumed(ctrl, q[*head & 31U].cnt);
        (*head)++;
    }
}

static __attribute__((noinline)) void dl_push_consumed_slow(
    n22_sdio_ctrl_t *ctrl, dl_cons_ent_t *q,
    uint32_t *head, uint32_t *tail,
    uint32_t seq, uint32_t cnt) {
    if (g_dw_dma2_enabled == 0U) {
        uint32_t done = dma2_completed_cnt();
        while (*head != *tail && q[*head & 31U].seq <= done) {
            dl_account_consumed(ctrl, q[*head & 31U].cnt);
            (*head)++;
        }
        if (*head == *tail && done >= seq) {
            dl_account_consumed(ctrl, cnt);
            return;
        }
    } else {
        dl_drain_consumed(ctrl, q, head, tail);
    }
    if (*head != *tail) {
        uint32_t last = (*tail - 1U) & 31U;
        if (q[last].seq >= seq) {
            q[last].cnt += cnt;
            return;
        }
    }
    if ((*tail - *head) >= 32U) {
        dma2_wait_seq(q[*head & 31U].seq);
        dl_drain_consumed(ctrl, q, head, tail);
    }
    q[*tail & 31U].seq = seq;
    q[*tail & 31U].cnt = cnt;
    (*tail)++;
}

static inline void dl_push_consumed(n22_sdio_ctrl_t *ctrl, dl_cons_ent_t *q,
                                    uint32_t *head, uint32_t *tail,
                                    uint32_t seq, uint32_t cnt) {
    if (__builtin_expect(cnt == 0U, 0)) return;
    uint32_t h = *head;
    uint32_t t = *tail;
    if (__builtin_expect(g_dw_dma2_enabled != 0U && (t - h) < 16U, 0)) {
        if (h != t) {
            uint32_t last = (t - 1U) & 31U;
            if (q[last].seq >= seq) {
                q[last].cnt += cnt;
                return;
            }
        }
        q[t & 31U].seq = seq;
        q[t & 31U].cnt = cnt;
        *tail = t + 1U;
        return;
    }
    dl_push_consumed_slow(ctrl, q, head, tail, seq, cnt);
}

static inline void dl_drain_all_consumed(n22_sdio_ctrl_t *ctrl, dl_cons_ent_t *q,
                                         uint32_t *head, uint32_t *tail) {
    while (*head != *tail) {
        dma2_wait_seq(q[*head & 31U].seq);
        dl_drain_consumed(ctrl, q, head, tail);
    }
}

/* ==================== Trap Handler & IRQ Setup ==================== */
void n22_irq_handler(uint32_t mcause);
extern void _n22_trap_entry(void);

enum {
    SDIO_TID_HIGH_REAP = 0,
    SDIO_TID_HIGH_DL   = 1,
    SDIO_TID_MED_UL    = 2,
    SDIO_TID_LOW_DIAG  = 3
};

static n22_sched_t g_n22_sched;

void n22_sched_irq_tail(void);
void n22_sched_irq_tail(void) {
    if (n22_sched_has_tail_ready(&g_n22_sched)) {
        set_phase(SDI1_PHASE_TAIL_ENTER);
        n22_sched_activate_locked(&g_n22_sched, 1, 0);
    }
}

void n22_irq_handler(uint32_t mcause) {
    n22_sdio_ctrl_t *ctrl = (n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR;
    uint32_t c0 = n22_sched_irq_enter(&g_n22_sched);
    uint32_t code = mcause & 0x7FFFFFFFU;
    if ((mcause & 0x80000000U) == 0U) {
        /* Fail fast on unexpected synchronous exception instead of looping mret */
        REG32(TRACE_MMIO_BASE) = 0xDEAD0000U | (code & 0xFFFFU);
        for (;;) { __asm__ volatile("nop"); }
    }
    if (code == 11U) {
        ctrl->fw_ext_irq_count++;
        REG32(TRACE_IRQACK_ADDR) = 1U;
        uint32_t posted = 0U;
        if (__builtin_expect(g_cmdq_irq_armed != 0U, 0)) {
            cmdq_mmio()->irq_arm = 0U;
            u380_dma_io_mb();
            g_cmdq_irq_armed = 0U;
        }
        if (__builtin_expect(g_cmdq_enabled != 0U &&
                             (g_dl_miss_active_cnt != 0U || ctrl->fw_cmdq_inflight != 0U), 0)) {
            if (cmdq_mmio()->rsp_prod != g_cmdq_rsp_cons || g_dl_miss_ready_cnt > 0U) {
                n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_HIGH_REAP, 2U);
                posted = 1U;
            }
        }
        uint32_t inv_pending = (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod);
        if (ctrl->tx_slot_rel_cons != ctrl->tx_slot_rel_prod || inv_pending) {
            n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_HIGH_REAP, 1U);
            posted = 1U;
        }
        if (!inv_pending && ctrl->dl_batch_cons != ctrl->dl_batch_prod) {
            n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_HIGH_DL, 1U);
            posted = 1U;
        }
        if (__builtin_expect(g_sdio_wait_head != g_sdio_wait_tail, 0)) {
            n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_HIGH_REAP, 1U);
            posted = 1U;
        }
        if (ctrl->ul_agg_cons != ctrl->ul_agg_prod) {
            n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_MED_UL, 1U);
            posted = 1U;
        }
        if (!posted) {
            /* Fallback for DTD retirement while ul_st->active or SDIO credit return */
            n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_HIGH_REAP, 1U);
        }
    } else if (code == 7U) {
        ctrl->fw_timer_irq_count++;
        REG32(TRACE_IRQACK_ADDR) = 2U;
        uint32_t bg = ctrl->bg_work_cycles;
        if (bg > 0U) {
            uint32_t target = read_mcycle() + bg;
            while ((int32_t)(read_mcycle() - target) < 0) {
                __asm__ volatile("nop");
            }
        }
        n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_HIGH_REAP, 1U);
        n22_sched_post_from_isr(&g_n22_sched, SDIO_TID_LOW_DIAG, 1U);
    }
    ctrl->fw_isr_cycles += n22_sched_on_irq_exit(&g_n22_sched, c0);
}

static inline void irq_setup(uint32_t flags) {
    uintptr_t vec = (uintptr_t)_n22_trap_entry;
    __asm__ volatile("csrw mtvec, %0" : : "r"(vec));
    if (flags & 2U) {
        uint32_t mie = (1U << 11) | (1U << 7);
        uint32_t mstatus_mie = (1U << 3);
        __asm__ volatile("csrw mie, %0" : : "r"(mie));
        __asm__ volatile("csrs mstatus, %0" : : "r"(mstatus_mie));
    } else if (flags & 1U) {
        uint32_t mie = (1U << 11) | (1U << 7);
        __asm__ volatile("csrw mie, %0" : : "r"(mie));
        __asm__ volatile("csrc mstatus, %0" : : "r"(1U << 3));
    } else {
        __asm__ volatile("csrw mie, zero");
        __asm__ volatile("csrc mstatus, %0" : : "r"(1U << 3));
    }
}

/* Race-free WFI helpers: mask MIE and re-check condition before WFI */
static inline void fw_wait_tx_slot_release(n22_sdio_ctrl_t *ctrl) {
    if ((ctrl->irq_ctrl_flags & 3U) != 0U) {
        REG32(TRACE_ACTIVE_ADDR) = 0U;
        if (ctrl->irq_ctrl_flags & 2U) __asm__ volatile("csrci mstatus, 8");
        if (!ctrl->shutdown && ctrl->tx_slot_rel_cons == ctrl->tx_slot_rel_prod) {
            ctrl->fw_wfi_count++;
            __asm__ volatile("wfi");
        }
        if (ctrl->irq_ctrl_flags & 2U) __asm__ volatile("csrsi mstatus, 8");
        if (ctrl->irq_ctrl_flags == 1U) REG32(TRACE_IRQACK_ADDR) = 3U;
        REG32(TRACE_ACTIVE_ADDR) = 1U;
        set_phase(SDI1_PHASE_SCHED);
    }
}

static inline void fw_wait_sdio_credit(n22_sdio_ctrl_t *ctrl, uint32_t spent) {
    if ((ctrl->irq_ctrl_flags & 3U) != 0U) {
        REG32(TRACE_ACTIVE_ADDR) = 0U;
        if (ctrl->irq_ctrl_flags & 2U) __asm__ volatile("csrci mstatus, 8");
        uint32_t init_c = ctrl->sdio_init_credits ? ctrl->sdio_init_credits : 32U;
        uint32_t res_c  = ctrl->sdio_reserved_credits;
        uint32_t total_avail = init_c + ctrl->sdio_credits_returned;
        uint32_t free_c = (total_avail > spent) ? (total_avail - spent) : 0U;
        if (!ctrl->shutdown && free_c <= res_c && ctrl->ul_agg_cons == ctrl->ul_agg_prod) {
            ctrl->fw_wfi_count++;
            __asm__ volatile("wfi");
        }
        if (ctrl->irq_ctrl_flags & 2U) __asm__ volatile("csrsi mstatus, 8");
        if (ctrl->irq_ctrl_flags == 1U) REG32(TRACE_IRQACK_ADDR) = 3U;
        REG32(TRACE_ACTIVE_ADDR) = 1U;
        set_phase(SDI1_PHASE_SCHED);
    }
}

/* ==================== 64-Slot SW Cache + 256-Bit Static Rule Fast-Reject ==================== */
typedef struct {
    uint32_t cached_gen;
    uint32_t count;
    uint32_t port_mask[8];
    uint16_t wan_port[NAT_MAX_STATIC_RULES];
    uint16_t lan_port[NAT_MAX_STATIC_RULES];
    uint8_t  proto[NAT_MAX_STATIC_RULES];
    uint8_t  client_idx[NAT_MAX_STATIC_RULES];
    uint8_t  flags[NAT_MAX_STATIC_RULES];
    uint8_t  client_gen[NAT_MAX_STATIC_RULES];
} sdi1_static_cache_t;

static void static_cache_refresh(sdi1_static_cache_t *sc, uint32_t count, uint32_t gen) {
    const volatile nat_static_rule_t *srules =
        (const volatile nat_static_rule_t *)(uintptr_t)(SRAM_BASE + SRAM_STATIC_OFFSET);
    if (count > NAT_MAX_STATIC_RULES) count = NAT_MAX_STATIC_RULES;
    for (uint32_t i = 0; i < 8U; ++i) sc->port_mask[i] = 0U;
    sc->count = count;
    sc->cached_gen = gen;
    for (uint32_t i = 0; i < count; ++i) {
        uint16_t wp = srules[i].wan_port;
        sc->wan_port[i]   = wp;
        sc->lan_port[i]   = srules[i].lan_port;
        sc->proto[i]      = srules[i].proto;
        sc->client_idx[i] = srules[i].client_idx;
        sc->flags[i]      = srules[i].flags;
        sc->client_gen[i] = srules[i].client_gen;
        if (sc->flags[i] & 1U) {
            uint8_t b = (uint8_t)((wp ^ (wp >> 8)) & 0xFFU);
            sc->port_mask[b >> 5] |= (1U << (b & 31U));
        }
    }
}

/* V0.9.6: Core0 -> Core2 live control-plane invalidation handler */
static __attribute__((noinline)) void drain_ctrl_inv_ring(
    n22_sdio_ctrl_t *ctrl,
    nat_sw_elephant_cache_t *cache,
    sdi1_static_cache_t *sc
) {
    while (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
        uint32_t ridx = ctrl->ctrl_inv_cons & SDI1_CTRL_INV_RING_MASK;
        uint32_t op   = ctrl->ctrl_inv_ring[ridx].op;
        uint32_t arg0 = ctrl->ctrl_inv_ring[ridx].arg0;
        uint32_t arg1 = ctrl->ctrl_inv_ring[ridx].arg1;
        __asm__ volatile("" ::: "memory");
        if (op == SDI1_INV_OP_FLOW_ENTRY) {
            uint16_t idx = (uint16_t)arg0;
            uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
            uint8_t vm = cache->valid_mask[set];
            for (uint32_t w = 0U; w < NAT_SW_ELEPHANT_WAYS; ++w) {
                uint8_t bit = (uint8_t)(1U << w);
                if ((vm & bit) && cache->tag_idx[set][w] == idx) {
                    cache->valid_mask[set] &= (uint8_t)(~bit);
                    cache->ref_mask[set]   &= (uint8_t)(~bit);
                    ctrl->fw_sw_cache_evictions++;
                }
            }
            for (uint32_t pos = g_sdio_wait_head; pos != g_sdio_wait_tail; ++pos) {
                sdio_wait_frame_t *wf = &g_sdio_wait_q[pos & SDI1_SDIO_WAIT_SLOT_MASK];
                if (!wf->is_static && wf->entry_idx == idx) {
                    wf->inv_dirty = 1U;
                }
            }
            if (__builtin_expect(g_cmdq_enabled != 0U && g_dl_miss_active_cnt > 0U, 0)) {
                for (uint32_t e = 0U; e < SDI1_DL_CTX_COUNT; ++e) {
                    if (g_dl_eslot_meta[e].state != SDI1_ESLOT_FREE && g_dl_eslot_meta[e].entry_idx == idx) {
                        g_dl_eslot_meta[e].stale = 1U;
                    }
                }
                sdi1_dl_miss_ctx_t *cp = dl_ctx_pool();
                for (uint32_t k = 0U; k < g_dl_ctx_fifo_cnt; ++k) {
                    sdi1_dl_miss_ctx_t *c = &cp[g_dl_ctx_fifo[k]];
                    if (c->entry_idx == idx) c->inv_dirty = 1U;
                }
            }
        } else if (op == SDI1_INV_OP_CLIENT_LEASE) {
            uint8_t cidx = (uint8_t)(arg0 & 0x0FU);
            for (uint32_t s = 0U; s < NAT_SW_ELEPHANT_SETS; ++s) {
                uint8_t vm = cache->valid_mask[s];
                if (!vm) continue;
                for (uint32_t w = 0U; w < NAT_SW_ELEPHANT_WAYS; ++w) {
                    uint8_t bit = (uint8_t)(1U << w);
                    if ((vm & bit) && cache->data[s][w].client_idx == cidx) {
                        cache->valid_mask[s] &= (uint8_t)(~bit);
                        cache->ref_mask[s]   &= (uint8_t)(~bit);
                        ctrl->fw_sw_cache_evictions++;
                    }
                }
            }
            for (uint32_t pos = g_sdio_wait_head; pos != g_sdio_wait_tail; ++pos) {
                sdio_wait_frame_t *wf = &g_sdio_wait_q[pos & SDI1_SDIO_WAIT_SLOT_MASK];
                if ((wf->client_idx & 0x0FU) == cidx) {
                    wf->inv_dirty = 1U;
                }
            }
            if (__builtin_expect(g_cmdq_enabled != 0U && g_dl_miss_active_cnt > 0U, 0)) {
                for (uint32_t e = 0U; e < SDI1_DL_CTX_COUNT; ++e) {
                    if (g_dl_eslot_meta[e].state == SDI1_ESLOT_INFLIGHT) {
                        g_dl_eslot_meta[e].stale = 1U;
                    } else if (g_dl_eslot_meta[e].state == SDI1_ESLOT_READY &&
                               (dl_eslot_buf(e)->client_idx & 0x0FU) == cidx) {
                        g_dl_eslot_meta[e].stale = 1U;
                    }
                }
                sdi1_dl_miss_ctx_t *cp = dl_ctx_pool();
                for (uint32_t k = 0U; k < g_dl_ctx_fifo_cnt; ++k) {
                    cp[g_dl_ctx_fifo[k]].inv_dirty = 1U;
                }
            }
        } else if (op == SDI1_INV_OP_STATIC_RULES) {
            static_cache_refresh(sc, arg0, arg1);
            ctrl->fw_static_rule_reloads++;
            for (uint32_t pos = g_sdio_wait_head; pos != g_sdio_wait_tail; ++pos) {
                sdio_wait_frame_t *wf = &g_sdio_wait_q[pos & SDI1_SDIO_WAIT_SLOT_MASK];
                if (wf->is_static) {
                    wf->inv_dirty = 1U;
                }
            }
        } else if (op == SDI1_INV_OP_FULL_CACHE) {
            for (uint32_t s = 0U; s < NAT_SW_ELEPHANT_SETS; ++s) {
                uint8_t vm = cache->valid_mask[s];
                for (uint32_t w = 0U; w < NAT_SW_ELEPHANT_WAYS; ++w) {
                    if (vm & (1U << w)) ctrl->fw_sw_cache_evictions++;
                }
                cache->valid_mask[s] = 0U;
                cache->ref_mask[s]   = 0U;
                cache->clock_hand[s] = 0U;
                cache->rsvd_pad[s]   = 0U;
            }
            for (uint32_t pos = g_sdio_wait_head; pos != g_sdio_wait_tail; ++pos) {
                g_sdio_wait_q[pos & SDI1_SDIO_WAIT_SLOT_MASK].inv_dirty = 1U;
            }
            if (__builtin_expect(g_cmdq_enabled != 0U && g_dl_miss_active_cnt > 0U, 0)) {
                for (uint32_t e = 0U; e < SDI1_DL_CTX_COUNT; ++e) {
                    if (g_dl_eslot_meta[e].state != SDI1_ESLOT_FREE) {
                        g_dl_eslot_meta[e].stale = 1U;
                    }
                }
                sdi1_dl_miss_ctx_t *cp = dl_ctx_pool();
                for (uint32_t k = 0U; k < g_dl_ctx_fifo_cnt; ++k) {
                    cp[g_dl_ctx_fifo[k]].inv_dirty = 1U;
                }
            }
        }
        ctrl->fw_ctrl_inv_processed++;
        ctrl->ctrl_inv_cons = ctrl->ctrl_inv_cons + 1U;
    }
}

static nat_sw_cache_thrash_t g_sdio_thrash;

static inline int sw_cache_lookup(nat_sw_elephant_cache_t *c, uint16_t idx, uint32_t now_tick, nat_hot_entry_t *out) {
    (void)now_tick;
    uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    uint8_t vm = c->valid_mask[set];
    if (__builtin_expect(vm != 0U, 1)) {
        const uint16_t *tags = c->tag_idx[set];
        for (uint32_t w = 0; w < NAT_SW_ELEPHANT_WAYS; ++w) {
            uint8_t bit = (uint8_t)(1U << w);
            if ((vm & bit) && tags[w] == idx) {
                if (!(c->ref_mask[set] & bit)) c->ref_mask[set] |= bit;
                *out = c->data[set][w];
                if (__builtin_expect((g_sdio_thrash.win_misses | g_sdio_thrash.bypass_active) != 0U, 0)) {
                    nat_sw_cache_thrash_note(&g_sdio_thrash, 1);
                }
                return 1;
            }
        }
    }
    nat_sw_cache_thrash_note(&g_sdio_thrash, 0);
    return 0;
}

static inline const nat_hot_entry_t *sw_cache_lookup_ptr(nat_sw_elephant_cache_t *c, uint16_t idx) {
    uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    uint8_t vm = c->valid_mask[set];
    if (__builtin_expect(vm != 0U, 1)) {
        const uint16_t *tags = c->tag_idx[set];
        uint32_t w = 4U;
        if ((vm & 1U) && tags[0] == idx) w = 0U;
        else if ((vm & 2U) && tags[1] == idx) w = 1U;
        else if ((vm & 4U) && tags[2] == idx) w = 2U;
        else if ((vm & 8U) && tags[3] == idx) w = 3U;
        if (__builtin_expect(w < 4U, 1)) {
            uint8_t bit = (uint8_t)(1U << w);
            if (!(c->ref_mask[set] & bit)) c->ref_mask[set] |= bit;
            if (__builtin_expect((g_sdio_thrash.win_misses | g_sdio_thrash.bypass_active) != 0U, 0)) {
                nat_sw_cache_thrash_note(&g_sdio_thrash, 1);
            }
            return &c->data[set][w];
        }
    }
    nat_sw_cache_thrash_note(&g_sdio_thrash, 0);
    return (const nat_hot_entry_t *)0;
}

static inline void sw_cache_insert(nat_sw_elephant_cache_t *c, uint16_t idx, uint32_t now_tick, const nat_hot_entry_t *e) {
    (void)now_tick;
    uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    uint8_t vm = c->valid_mask[set];
    if (!nat_sw_cache_thrash_allow_insert(&g_sdio_thrash, vm, 0)) {
        return;
    }
    uint32_t victim = 0U;
    int found = 0;
    int same_tag = 0;
    for (uint32_t w = 0; w < NAT_SW_ELEPHANT_WAYS; ++w) {
        if ((vm & (1U << w)) == 0U) { victim = w; found = 1; break; }
        if (c->tag_idx[set][w] == idx) { victim = w; found = 1; same_tag = 1; break; }
    }
    if (!found) {
        const uint8_t full_mask = (uint8_t)((1U << NAT_SW_ELEPHANT_WAYS) - 1U);
        uint8_t rm   = (uint8_t)(c->ref_mask[set] & full_mask);
        uint8_t hand = c->clock_hand[set] & (NAT_SW_ELEPHANT_WAYS - 1U);
        if (rm == full_mask) {
            /* All ways are protected elephants: demote once and evict at clock_hand */
            c->ref_mask[set] = 0U;
            c->rsvd_pad[set] = 0U;
            victim = hand;
            c->clock_hand[set] = (uint8_t)((hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U));
        } else {
            /* Non-destructive unreferenced-first scan: evict probation/mouse way (ref==0)
             * without clearing ref_mask on protected elephant ways */
            for (uint32_t step = 0; step < NAT_SW_ELEPHANT_WAYS; ++step) {
                uint8_t bit = (uint8_t)(1U << hand);
                if ((rm & bit) == 0U) {
                    victim = hand;
                    c->clock_hand[set] = (uint8_t)((hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U));
                    break;
                }
                hand = (uint8_t)((hand + 1U) & (NAT_SW_ELEPHANT_WAYS - 1U));
            }
            /* Bounded per-set conflict aging: demote protected ways after
             * NAT_SW_CACHE_AGING_EPOCH conflicts so stale elephants yield on
             * working-set shift while active elephants immediately re-promote. */
            if (rm != 0U) {
                uint8_t age = (uint8_t)(c->rsvd_pad[set] + 1U);
                if (age >= NAT_SW_CACHE_AGING_EPOCH) {
                    c->ref_mask[set] = 0U;
                    c->clock_hand[set] = (uint8_t)victim;
                    age = 0U;
                }
                c->rsvd_pad[set] = age;
            }
        }
    } else if (!same_tag) {
        c->rsvd_pad[set] = 0U;
    }
    uint8_t vbit = (uint8_t)(1U << victim);
    c->valid_mask[set] |= vbit;
    /* Probationary cold-insert: cold miss enters with ref=0 so 1-pkt mice yield
     * immediately on the next conflict; hit or same-tag refresh promotes ref=1. */
    if (same_tag) {
        c->ref_mask[set] |= vbit;
    } else {
        c->ref_mask[set] &= (uint8_t)(~vbit);
    }
    c->tag_idx[set][victim] = idx;
    c->data[set][victim]    = *e;
}

static inline int sdi1_is_punt_action(uint32_t act) {
    return (act == SDI1_ACT_PUNT_TTL || act == SDI1_ACT_PUNT_TCP_CTRL ||
            act == SDI1_ACT_PUNT_INDEX || act == SDI1_ACT_PUNT_PORT_RANGE ||
            act == SDI1_ACT_PUNT_PORT_GEN || act == SDI1_ACT_PUNT_HEADER ||
            act == SDI1_ACT_PUNT_ENTRY || act == SDI1_ACT_PUNT_CLIENT_GEN ||
            act == SDI1_ACT_PUNT_PROTO_EXT);
}

static inline int dma2_copy_punt(n22_sdio_ctrl_t *ctrl, uint32_t src_addr, uint32_t dst_addr, uint32_t len) {
    if (len == 0U) return -1;
    if (__builtin_expect(g_dw_dma2_enabled != 0U, 0)) {
        return dw_dma2_xfer(ctrl, src_addr, dst_addr, len, DMA2_TAG_PUNT);
    }
    sdi1_dma2_ext_regs_t *dma2 = (sdi1_dma2_ext_regs_t *)DMA2_SG_MMIO_BASE;
    while (dma2->queue_depth >= 24U) { }
    __asm__ volatile("" ::: "memory");
    dma2->src_addr   = src_addr;
    dma2->dst_addr   = dst_addr;
    dma2->length     = len;
    dma2->client_idx = DMA2_TAG_PUNT;
    __asm__ volatile("" ::: "memory");
    dma2->ctrl       = 0x9U; /* START | ASYNC_EN: safe across sync/async/hw_sg modes */
    g_dma2_submitted++;
    uint32_t seq = g_dma2_submitted;
    ctrl->fw_dma2_kicks++;
    while ((int32_t)(dma2->completed_cnt - seq) < 0) { }
    __asm__ volatile("" ::: "memory");
    return dma2_consume_tag_err(DMA2_TAG_PUNT);
}

static inline uint32_t sdi1_push_punt(n22_sdio_ctrl_t *ctrl, uint32_t fid, uint32_t is_dl,
                                      uint32_t act, uint32_t pkt_len, uint32_t src_ddr_addr,
                                      uint32_t owner_id, uint32_t src_slot_id, uint32_t src_gen) {
    (void)src_slot_id;
    (void)src_gen;
    uint32_t cap = ctrl->punt_ring_cap;
    if (cap == 0U || cap > SDI1_PUNT_RING_SIZE) cap = SDI1_PUNT_RING_SIZE;
    uint32_t pidx = ctrl->punt_prod & SDI1_PUNT_RING_MASK;
    if ((uint32_t)(ctrl->punt_prod - ctrl->punt_cons) >= cap ||
        ctrl->punt_slot_held[pidx] != 0U ||
        pkt_len == 0U || pkt_len > SDI1_PUNT_SLOT_BYTES) {
        /* Non-blocking tail-drop under N45 slow-path congestion or oversize so fast-path never stalls */
        ctrl->fw_punt_ring_drops++;
        return 0U;
    }
    /* Copy original packet into dedicated bounded slow-path PUNT buffer pool BEFORE releasing fast-path slot */
    uint32_t punt_ddr = SDI1_PUNT_POOL_BASE + pidx * SDI1_PUNT_SLOT_BYTES;
    if (dma2_copy_punt(ctrl, src_ddr_addr, punt_ddr, pkt_len) != 0) {
        ctrl->fw_punt_ring_drops++;
        return 0U;
    }
    uint32_t pgen = ctrl->punt_slot_gen[pidx] + 1U;
    ctrl->punt_slot_gen[pidx]  = pgen;
    ctrl->punt_slot_held[pidx] = 1U;
    ctrl->punt_ring[pidx].frame_id    = fid;
    ctrl->punt_ring[pidx].is_dl       = is_dl;
    ctrl->punt_ring[pidx].action_code = act;
    ctrl->punt_ring[pidx].pkt_len     = pkt_len;
    ctrl->punt_ring[pidx].ddr_addr    = punt_ddr;
    ctrl->punt_ring[pidx].owner_id    = owner_id;
    ctrl->punt_ring[pidx].slot_id     = pidx;
    ctrl->punt_ring[pidx].generation  = pgen;
    __asm__ volatile("" ::: "memory");
    ctrl->punt_prod = ctrl->punt_prod + 1U;
    ctrl->fw_punt_enqueued++;
    return 1U;
}

static inline void post_comp(n22_sdio_ctrl_t *ctrl, uint32_t fid, uint32_t oid, uint32_t gen,
                             uint32_t is_dl, uint32_t act, uint32_t out_len, uint32_t ddr_addr,
                             uint32_t dma1_kicks, uint32_t tx_req_id, uint32_t egress_port) {
    uint32_t cp = ctrl->comp_prod;
    while ((uint32_t)(cp - ctrl->comp_cons) >= SDI1_COMP_RING_SIZE) { }
    volatile sdi1_frame_comp_t *ce = &ctrl->comp_ring[cp & SDI1_COMP_RING_MASK];
    ce->frame_id    = fid;
    ce->owner_id    = oid;
    ce->generation  = gen;
    ce->is_dl       = is_dl;
    ce->action_code = act;
    ce->out_len     = out_len;
    ce->ddr_addr    = ddr_addr;
    ce->dma1_kicks  = dma1_kicks;
    ce->tx_req_id   = tx_req_id;
    ce->egress_port = egress_port;
    __asm__ volatile("" ::: "memory");
    ctrl->comp_prod = cp + 1U;
}

static inline void post_owner_rel(n22_sdio_ctrl_t *ctrl, uint32_t oid, uint32_t gen,
                                  uint32_t frames_parsed, uint32_t err_offset,
                                  uint32_t msg_cnt, uint32_t pad_bytes) {
    if (ctrl->owners[oid].refs == 0U) {
        ctrl->fw_ref_underflows++;
    } else {
        ctrl->owners[oid].refs = ctrl->owners[oid].refs - 1U;
    }
    if (ctrl->owners[oid].refs == 0U) {
        ctrl->owners[oid].frames_parsed = frames_parsed;
        ctrl->owners[oid].err_offset    = err_offset;
        ctrl->owners[oid].state         = SDI1_OWNER_FREE;
        while ((uint32_t)(ctrl->owner_rel_prod - ctrl->owner_rel_cons) >= SDI1_OWNER_REL_RING_SIZE) { }
        uint32_t ridx = ctrl->owner_rel_prod & SDI1_OWNER_REL_RING_MASK;
        ctrl->owner_rel_ring[ridx].owner_id      = oid;
        ctrl->owner_rel_ring[ridx].generation    = gen;
        ctrl->owner_rel_ring[ridx].frames_parsed = frames_parsed;
        ctrl->owner_rel_ring[ridx].err_offset    = err_offset;
        ctrl->owner_rel_ring[ridx].msg_count     = msg_cnt;
        ctrl->owner_rel_ring[ridx].pad_bytes     = pad_bytes;
        __asm__ volatile("" ::: "memory");
        ctrl->owner_rel_prod = ctrl->owner_rel_prod + 1U;
        ctrl->fw_owner_releases++;
    }
}

static inline void post_tx_comp(n22_sdio_ctrl_t *ctrl, uint32_t req_id, uint32_t tx_slot,
                                uint32_t batch_id, uint32_t egress_port, uint32_t frame_cnt,
                                uint32_t valid_bytes, uint32_t bus_bytes, uint32_t adma_descs,
                                uint32_t pad_bytes, uint32_t first_hostid) {
    while ((uint32_t)(ctrl->tx_comp_prod - ctrl->tx_comp_cons) >= SDI1_TX_COMP_RING_SIZE) { }
    uint32_t tidx = ctrl->tx_comp_prod & SDI1_TX_COMP_RING_MASK;
    ctrl->tx_comp_ring[tidx].req_id       = req_id;
    ctrl->tx_comp_ring[tidx].tx_slot      = tx_slot;
    ctrl->tx_comp_ring[tidx].batch_id     = batch_id;
    ctrl->tx_comp_ring[tidx].egress_port  = egress_port;
    ctrl->tx_comp_ring[tidx].frame_count  = frame_cnt;
    ctrl->tx_comp_ring[tidx].valid_bytes  = valid_bytes;
    ctrl->tx_comp_ring[tidx].bus_bytes    = bus_bytes;
    ctrl->tx_comp_ring[tidx].adma_descs   = adma_descs;
    ctrl->tx_comp_ring[tidx].pad_bytes    = pad_bytes;
    ctrl->tx_comp_ring[tidx].first_hostid = first_hostid;
    __asm__ volatile("" ::: "memory");
    ctrl->tx_comp_prod = ctrl->tx_comp_prod + 1U;
}

static inline void post_cfm_msg(n22_sdio_ctrl_t *ctrl, uint32_t oid, uint32_t gen,
                                uint32_t msg_type, uint32_t body_len, uint32_t body_avail, const uint8_t *body) {
    if (msg_type == 0x12U) {
        /* Never silently drop critical 0x12 TX credit confirms under 0x11/0x13 log bursts */
        while ((uint32_t)(ctrl->cfm_msg_prod - ctrl->cfm_msg_cons) >= SDI1_CFM_MSG_RING_SIZE) { }
    }
    if ((uint32_t)(ctrl->cfm_msg_prod - ctrl->cfm_msg_cons) < SDI1_CFM_MSG_RING_SIZE) {
        uint32_t idx = ctrl->cfm_msg_prod & SDI1_CFM_MSG_RING_MASK;
        volatile sdi1_cfm_msg_t *m = &ctrl->cfm_msg_ring[idx];
        m->owner_id   = oid;
        m->generation = gen;
        m->msg_type   = msg_type;
        m->body_len   = body_len;
        uint32_t hcnt = 0U;
        uint32_t flg  = 0U;
        if (msg_type == 0x12U) {
            if (body_len < 4U || (body_len & 3U) != 0U ||
                body_len > body_avail || (body_len >> 2) > SDI1_CFM_MSG_MAX_HOSTIDS) {
                flg |= SDI1_CFM_MSG_FLAG_MALFORMED;
            } else {
                hcnt = body_len >> 2;
                for (uint32_t k = 0U; k < hcnt; ++k) {
                    m->hostids[k] = rd_le32(body + (k << 2));
                }
            }
        }
        m->hostid_count = hcnt;
        m->flags        = flg;
        __asm__ volatile("" ::: "memory");
        ctrl->cfm_msg_prod = ctrl->cfm_msg_prod + 1U;
    }
    ctrl->fw_sdio_rx_msgs++;
}

/* ==================== Exclusive TX Slot Allocator & Real SDIO Credit Tracker ==================== */
typedef struct {
    uint32_t busy_mask;
    uint32_t rr_cursor;
    uint32_t req_cursor;
    uint32_t hostid_cursor;
    uint32_t sdio_credits_spent;
} tx_pool_state_t;

static inline void tx_slot_drain_releases(n22_sdio_ctrl_t *ctrl, tx_pool_state_t *pool) {
    while (ctrl->tx_slot_rel_cons != ctrl->tx_slot_rel_prod) {
        uint32_t ridx = ctrl->tx_slot_rel_cons & SDI1_TX_SLOT_REL_RING_MASK;
        uint32_t slot = ctrl->tx_slot_rel_ring[ridx];
        if (slot < SDI1_AGG_OWNER_COUNT) {
            pool->busy_mask &= ~(1U << slot);
        }
        ctrl->tx_slot_rel_cons = ctrl->tx_slot_rel_cons + 1U;
    }
}

static uint32_t tx_slot_alloc(n22_sdio_ctrl_t *ctrl, tx_pool_state_t *pool) {
    int stalled = 0;
    while (1) {
        tx_slot_drain_releases(ctrl, pool);
        for (uint32_t k = 0; k < SDI1_AGG_OWNER_COUNT; ++k) {
            uint32_t s = (pool->rr_cursor + k) & SDI1_AGG_OWNER_MASK;
            if ((pool->busy_mask & (1U << s)) == 0U) {
                pool->busy_mask |= (1U << s);
                pool->rr_cursor = (s + 1U) & SDI1_AGG_OWNER_MASK;
                return s;
            }
        }
        if (!stalled) {
            ctrl->fw_tx_slot_stalls++;
            stalled = 1;
        }
        if (ctrl->shutdown) return 0U;
        g_n22_sched.fsm_yields++;
        fw_wait_tx_slot_release(ctrl);
    }
}

static inline void tx_slot_release_local(tx_pool_state_t *pool, uint32_t slot) {
    if (slot < SDI1_AGG_OWNER_COUNT) {
        pool->busy_mask &= ~(1U << slot);
    }
}

static inline uint32_t sdio_usable_credits(n22_sdio_ctrl_t *ctrl, const tx_pool_state_t *pool) {
    uint32_t init_c = ctrl->sdio_init_credits ? ctrl->sdio_init_credits : 32U;
    uint32_t res_c  = ctrl->sdio_reserved_credits;
    uint32_t total_avail = init_c + ctrl->sdio_credits_returned;
    uint32_t free_c = (total_avail > pool->sdio_credits_spent) ? (total_avail - pool->sdio_credits_spent) : 0U;
    return (free_c > res_c) ? (free_c - res_c) : 0U;
}

static inline int tx_slot_has_free(n22_sdio_ctrl_t *ctrl, tx_pool_state_t *pool) {
    tx_slot_drain_releases(ctrl, pool);
    return (pool->busy_mask & ((1U << SDI1_AGG_OWNER_COUNT) - 1U)) != ((1U << SDI1_AGG_OWNER_COUNT) - 1U);
}

static inline int sdio_wait_ready(n22_sdio_ctrl_t *ctrl, tx_pool_state_t *pool) {
    if (__builtin_expect(g_sdio_wait_head == g_sdio_wait_tail, 1)) return 0;
    const sdio_wait_frame_t *wf = &g_sdio_wait_q[g_sdio_wait_head & SDI1_SDIO_WAIT_SLOT_MASK];
    if (wf->stage_state == SDIO_WAIT_STATE_ERROR || wf->inv_dirty) return 1;
    const volatile nat_client_entry_t *clients =
        (const volatile nat_client_entry_t *)(uintptr_t)(SRAM_BASE + SRAM_CLIENT_OFFSET);
    const volatile nat_client_entry_t *cl = &clients[wf->client_idx & 0x0FU];
    if (!(cl->flags & 1U) || cl->client_gen != wf->client_gen || (uint32_t)cl->dst_port != DP_PORT_WIFI_SDIO) return 1;
    return (sdio_usable_credits(ctrl, pool) > 0U) && tx_slot_has_free(ctrl, pool);
}

static inline int dl_has_runnable_work(n22_sdio_ctrl_t *ctrl, tx_pool_state_t *pool) {
    if (ctrl->dl_batch_cons != ctrl->dl_batch_prod) return 1;
    if (__builtin_expect(g_dl_miss_ready_cnt != 0U, 0)) return 1;
    if (__builtin_expect(g_cmdq_enabled != 0U && cmdq_has_rsp(), 0)) return 1;
    if (ctrl->dl_batch_cons != ctrl->dl_batch_prod) return 1;
    return sdio_wait_ready(ctrl, pool);
}

/* ==================== Per-Port DL TX Aggregate Builders ==================== */
typedef struct {
    uint32_t has_slot;
    uint32_t tx_slot;
    uint32_t tx_base;
    uint32_t req_id;
    uint32_t tx_off;
    uint32_t fwd_cnt;
    uint32_t segs;
    uint32_t pad_bytes;
    /* USB RNDIS state */
    uint32_t prev_hdr_ddr;
    uint32_t prev_base_m;
    uint32_t prev_pad;
    /* SDIO ADMA state */
    uint32_t first_hostid;
} tx_builder_t;

static void tx_builder_init(n22_sdio_ctrl_t *ctrl, tx_builder_t *b, tx_pool_state_t *pool, uint32_t hostid_base) {
    b->tx_slot      = tx_slot_alloc(ctrl, pool);
    b->has_slot     = 1U;
    b->tx_base      = SDI1_TX_AGG_POOL_BASE + b->tx_slot * SDI1_AGG_SLOT_BYTES;
    b->req_id       = pool->req_cursor++;
    b->tx_off       = 0U;
    b->fwd_cnt      = 0U;
    b->segs         = 0U;
    b->pad_bytes    = 0U;
    b->prev_hdr_ddr = 0U;
    b->prev_base_m  = 0U;
    b->prev_pad     = 0U;
    b->first_hostid = hostid_base;
}

static void tx_builder_abort(tx_builder_t *b, tx_pool_state_t *pool) {
    if (b->has_slot) {
        tx_slot_release_local(pool, b->tx_slot);
        b->has_slot = 0U;
    }
    b->fwd_cnt = 0U;
}

static void finalize_usb_tx(n22_sdio_ctrl_t *ctrl, tx_builder_t *b, uint32_t batch_id, tx_pool_state_t *pool) {
    if (!b->has_slot) return;
    if (b->fwd_cnt == 0U) {
        tx_builder_abort(b, pool);
        return;
    }
    if (ctrl->dma2_mode != SDI1_DMA2_MODE_SYNC) {
        set_phase(SDI1_PHASE_DMA);
        if (dma2_fence_tag(DMA2_TAG_USB_TX) != 0) {
            uint32_t ab_req = b->req_id, ab_slot = b->tx_slot, ab_cnt = b->fwd_cnt;
            ctrl->fw_dma_err_count++;
            ctrl->fw_tx_aborts++;
            tx_builder_abort(b, pool);
            set_phase(SDI1_PHASE_SCHED);
            post_tx_comp(ctrl, ab_req, ab_slot, batch_id,
                         DP_PORT_USB_RNDIS | SDI1_TX_ABORT_FLAG,
                         ab_cnt, 0U, 0U, 0U, 0U, 0U);
            return;
        }
    }
    uint32_t valid_b = b->tx_off;
    uint32_t bus_b   = valid_b;
    if (ctrl->usb_term_policy && (valid_b & 511U) == 0U) {
        set_phase(SDI1_PHASE_DMA);
        if (dma2_xfer(SDI1_DLM_ZERO_PAD_ADDR, b->tx_base + valid_b, 1U, DMA2_TAG_USB_TX) != 0) {
            uint32_t ab_req  = b->req_id;
            uint32_t ab_slot = b->tx_slot;
            uint32_t ab_cnt  = b->fwd_cnt;
            ctrl->fw_dma_err_count++;
            ctrl->fw_tx_aborts++;
            tx_builder_abort(b, pool);
            set_phase(SDI1_PHASE_SCHED);
            post_tx_comp(ctrl, ab_req, ab_slot, batch_id,
                         DP_PORT_USB_RNDIS | SDI1_TX_ABORT_FLAG,
                         ab_cnt, 0U, 0U, 0U, 0U, 0U);
            return;
        }
        bus_b += 1U;
        b->segs += 1U;
    }
    set_phase(SDI1_PHASE_SCHED);
    ctrl->fw_dl_tx_batches++;
    ctrl->fw_usb_tx_batches++;
    post_tx_comp(ctrl, b->req_id, b->tx_slot, batch_id, DP_PORT_USB_RNDIS,
                 b->fwd_cnt, valid_b, bus_b, b->segs, b->pad_bytes, 0U);
    b->has_slot = 0U; /* Ownership transferred to Host until tx_slot_rel_ring returns it */
    b->fwd_cnt  = 0U;
}

static inline void flush_sdio_wait_pend_err(n22_sdio_ctrl_t *ctrl) {
    if (__builtin_expect(g_sdio_wait_pend_cnt != 0U, 0)) {
        for (uint32_t k = 0U; k < g_sdio_wait_pend_cnt; ++k) {
            post_comp(ctrl, g_sdio_wait_pend[k].fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR,
                      0U, 0U, g_sdio_wait_pend[k].dma1_kicks, 0xFFFFFFFFU, DP_PORT_WIFI_SDIO);
        }
        g_sdio_wait_pend_cnt = 0U;
    }
}

static void finalize_sdio_tx(n22_sdio_ctrl_t *ctrl, tx_builder_t *b, uint32_t batch_id, tx_pool_state_t *pool) {
    if (!b->has_slot) return;
    if (b->fwd_cnt == 0U) {
        flush_sdio_wait_pend_err(ctrl);
        tx_builder_abort(b, pool);
        return;
    }
    if (ctrl->dma2_mode != SDI1_DMA2_MODE_SYNC) {
        set_phase(SDI1_PHASE_DMA);
        if (dma2_fence_tag(DMA2_TAG_SDIO_TX) != 0) {
            uint32_t ab_req = b->req_id, ab_slot = b->tx_slot, ab_cnt = b->fwd_cnt;
            ctrl->fw_dma_err_count++;
            ctrl->fw_tx_aborts++;
            tx_builder_abort(b, pool);
            set_phase(SDI1_PHASE_SCHED);
            flush_sdio_wait_pend_err(ctrl);
            post_tx_comp(ctrl, ab_req, ab_slot, batch_id,
                         DP_PORT_WIFI_SDIO | SDI1_TX_ABORT_FLAG,
                         ab_cnt, 0U, 0U, 0U, 0U, 0U);
            return;
        }
    }
    uint32_t valid_b = b->tx_off;
    uint32_t bus_b   = align512(valid_b);
    uint32_t tail_p  = bus_b - valid_b;
    if (tail_p > 0U) {
        /* Zero-fill 512 B block tail pad in chunks of 64 B */
        set_phase(SDI1_PHASE_DMA);
        uint32_t rem = tail_p;
        uint32_t off = valid_b;
        while (rem > 0U) {
            uint32_t chunk = (rem > 64U) ? 64U : rem;
            if (dma2_xfer(SDI1_DLM_ZERO_PAD_ADDR, b->tx_base + off, chunk, DMA2_TAG_SDIO_TX) != 0) {
                uint32_t ab_req  = b->req_id;
                uint32_t ab_slot = b->tx_slot;
                uint32_t ab_cnt  = b->fwd_cnt;
                ctrl->fw_dma_err_count++;
                ctrl->fw_tx_aborts++;
                tx_builder_abort(b, pool);
                set_phase(SDI1_PHASE_SCHED);
                flush_sdio_wait_pend_err(ctrl);
                post_tx_comp(ctrl, ab_req, ab_slot, batch_id,
                             DP_PORT_WIFI_SDIO | SDI1_TX_ABORT_FLAG,
                             ab_cnt, 0U, 0U, 0U, 0U, 0U);
                return;
            }
            off += chunk;
            rem -= chunk;
        }
        b->segs += 1U; /* 1 tail pad ADMA descriptor */
        b->pad_bytes += tail_p;
    }
    set_phase(SDI1_PHASE_SCHED);
    ctrl->fw_dl_tx_batches++;
    ctrl->fw_sdio_tx_batches++;
    pool->sdio_credits_spent += b->fwd_cnt;
    if (__builtin_expect(g_sdio_wait_pend_cnt != 0U, 0)) {
        for (uint32_t k = 0U; k < g_sdio_wait_pend_cnt; ++k) {
            post_comp(ctrl, g_sdio_wait_pend[k].fid, 0xFFFFFFFFU, 0U, 1U, g_sdio_wait_pend[k].act,
                      g_sdio_wait_pend[k].l3_len, g_sdio_wait_pend[k].cur_ddr, g_sdio_wait_pend[k].dma1_kicks,
                      g_sdio_wait_pend[k].req_id, DP_PORT_WIFI_SDIO);
        }
        g_sdio_wait_pend_cnt = 0U;
    }
    post_tx_comp(ctrl, b->req_id, b->tx_slot, batch_id, DP_PORT_WIFI_SDIO,
                 b->fwd_cnt, valid_b, bus_b, b->segs, b->pad_bytes, b->first_hostid);
    b->has_slot = 0U; /* Ownership transferred to Host until tx_slot_rel_ring returns it */
    b->fwd_cnt  = 0U;
}

static void finalize_pure_l3_tx(n22_sdio_ctrl_t *ctrl, tx_builder_t *b, uint32_t batch_id, tx_pool_state_t *pool) {
    if (!b->has_slot) return;
    if (b->fwd_cnt == 0U) {
        tx_builder_abort(b, pool);
        return;
    }
    if (ctrl->dma2_mode != SDI1_DMA2_MODE_SYNC) {
        set_phase(SDI1_PHASE_DMA);
        if (dma2_fence_tag(DMA2_TAG_L3_TX) != 0) {
            uint32_t ab_req = b->req_id, ab_slot = b->tx_slot, ab_cnt = b->fwd_cnt;
            ctrl->fw_dma_err_count++;
            ctrl->fw_tx_aborts++;
            tx_builder_abort(b, pool);
            set_phase(SDI1_PHASE_SCHED);
            post_tx_comp(ctrl, ab_req, ab_slot, batch_id,
                         DP_PORT_DTD | SDI1_TX_ABORT_FLAG,
                         ab_cnt, 0U, 0U, 0U, 0U, 0U);
            return;
        }
    }
    set_phase(SDI1_PHASE_SCHED);
    ctrl->fw_dl_tx_batches++;
    post_tx_comp(ctrl, b->req_id, b->tx_slot, batch_id, DP_PORT_DTD,
                 b->fwd_cnt, b->tx_off, b->tx_off, b->segs, 0U, 0U);
    b->has_slot = 0U;
    b->fwd_cnt  = 0U;
}

/* ==================== DL Batch Processing (Multi-Port Routing) ==================== */
typedef struct ul_parser_state_s ul_parser_state_t;
static int drain_ul_step_if_ready(n22_sdio_ctrl_t *ctrl, ul_parser_state_t *ul_st,
                                  nat_sw_elephant_cache_t *cache,
                                  uint32_t *dtd_slot_cursor, uint32_t *dtd_submitted);

static __attribute__((noinline)) void drain_sdio_wait_q(
    n22_sdio_ctrl_t *ctrl,
    nat_sw_elephant_cache_t *cache,
    sdi1_static_cache_t *sc,
    tx_pool_state_t *pool
) {
    if (g_sdio_wait_head == g_sdio_wait_tail) return;
    if (__builtin_expect(ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod, 0)) {
        drain_ctrl_inv_ring(ctrl, cache, sc);
    }
    uint32_t usable_c = sdio_usable_credits(ctrl, pool);
    const volatile nat_client_entry_t *clients =
        (const volatile nat_client_entry_t *)(uintptr_t)(SRAM_BASE + SRAM_CLIENT_OFFSET);

    set_phase(SDI1_PHASE_CREDIT_DONE);
    const uint32_t dmode = ctrl->dma2_mode;
    uint32_t sdio_max_f = ctrl->sdio_max_frames ? ctrl->sdio_max_frames : 32U;
    if (sdio_max_f > 32U) sdio_max_f = 32U;
    uint32_t sdio_max_d = ctrl->sdio_adma_max_descs ? ctrl->sdio_adma_max_descs : SDI1_ADMA_MAX_DESCS;

    tx_builder_t sdio_b;
    sdio_b.has_slot = 0U;
    sdio_b.fwd_cnt  = 0U;
    uint32_t cur_batch_id = g_sdio_wait_q[g_sdio_wait_head & SDI1_SDIO_WAIT_SLOT_MASK].batch_id;
    uint32_t slot_busy_seq[8] = {0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
    uint32_t tslot_idx = 0U;
    g_sdio_wait_pend_cnt = 0U;

    while (g_sdio_wait_head != g_sdio_wait_tail) {
        if (__builtin_expect(ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod, 0)) {
            drain_ctrl_inv_ring(ctrl, cache, sc);
        }
        sdio_wait_frame_t *wf = &g_sdio_wait_q[g_sdio_wait_head & SDI1_SDIO_WAIT_SLOT_MASK];

        /* P0-1: Ensure staging DMA completed and succeeded before recovery */
        if (wf->stage_state == SDIO_WAIT_STATE_COPYING) {
            set_phase(SDI1_PHASE_DMA);
            sdio_wait_reap_tag(ctrl, wf->stage_tag);
            set_phase(SDI1_PHASE_CREDIT_DONE);
        }
        if (wf->stage_state == SDIO_WAIT_STATE_ERROR) {
            ctrl->fw_dma_err_count++;
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, wf->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR,
                      0U, 0U, wf->dma1_kicks, 0xFFFFFFFFU, DP_PORT_WIFI_SDIO);
            g_sdio_wait_head++;
            sdio_wait_sync_counters(ctrl);
            continue;
        }

        /* P1-1: Re-validate client lease & dst_port before egress commit */
        const volatile nat_client_entry_t *cl = &clients[wf->client_idx & 0x0FU];
        if (!(cl->flags & 1U) || cl->client_gen != wf->client_gen ||
            (uint32_t)cl->dst_port != DP_PORT_WIFI_SDIO) {
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, wf->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_PUNT_CLIENT_GEN,
                      0U, 0U, wf->dma1_kicks, 0xFFFFFFFFU, 0U);
            g_sdio_wait_head++;
            sdio_wait_sync_counters(ctrl);
            continue;
        }

        /* P1-1: If dynamic flow or static rule was invalidated while staged, re-verify full identity */
        if (!wf->is_static && wf->inv_dirty && wf->entry_idx < NAT_MAX_FLOWS) {
            nat_hot_entry_t rechk;
            set_phase(SDI1_PHASE_DMA);
            int rerr = dma1_read_entry(wf->entry_idx, (uint32_t)(uintptr_t)&rechk);
            set_phase(SDI1_PHASE_CREDIT_DONE);
            if (rerr != 0) {
                ctrl->fw_dma_err_count++;
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, wf->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR,
                          0U, 0U, (uint8_t)(wf->dma1_kicks + 1U), 0xFFFFFFFFU, DP_PORT_WIFI_SDIO);
                g_sdio_wait_head++;
                sdio_wait_sync_counters(ctrl);
                continue;
            }
            uint8_t eproto = (uint8_t)((rechk.flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT);
            if (!(rechk.flags & NAT_FLAG_VALID) || eproto != wf->nat_proto ||
                rechk.remote_ip != wf->remote_ip || rechk.remote_port != wf->remote_port ||
                rechk.lan_port != wf->lan_port ||
                rechk.client_idx != wf->client_idx || rechk.client_gen != wf->client_gen) {
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, wf->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_PUNT_ENTRY,
                          0U, 0U, (uint8_t)(wf->dma1_kicks + 1U), 0xFFFFFFFFU, 0U);
                g_sdio_wait_head++;
                sdio_wait_sync_counters(ctrl);
                continue;
            }
            if ((rechk.port_gen & 0x3U) != wf->port_gen) {
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, wf->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_PUNT_PORT_GEN,
                          0U, 0U, (uint8_t)(wf->dma1_kicks + 1U), 0xFFFFFFFFU, 0U);
                g_sdio_wait_head++;
                sdio_wait_sync_counters(ctrl);
                continue;
            }
            wf->inv_dirty = 0U;
        } else if (wf->is_static && (wf->inv_dirty || sc->cached_gen != wf->static_gen)) {
            int smatch = 0;
            for (uint32_t si = 0U; si < sc->count; ++si) {
                if ((sc->flags[si] & 1U) && sc->wan_port[si] == wf->wan_port &&
                    sc->proto[si] == wf->nat_proto && sc->lan_port[si] == wf->lan_port &&
                    sc->client_idx[si] == wf->client_idx && sc->client_gen[si] == wf->client_gen) {
                    smatch = 1;
                    break;
                }
            }
            if (!smatch) {
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, wf->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_PUNT_ENTRY,
                          0U, 0U, wf->dma1_kicks, 0xFFFFFFFFU, 0U);
                g_sdio_wait_head++;
                sdio_wait_sync_counters(ctrl);
                continue;
            }
            wf->static_gen = sc->cached_gen;
            wf->inv_dirty  = 0U;
        }

        uint32_t l3_len     = wf->l3_len;
        uint32_t raw_len    = 36U + l3_len;
        uint32_t member_len = align4(raw_len);
        uint32_t p4         = member_len - raw_len;
        uint32_t env_len    = member_len - 4U;

        if (sdio_b.has_slot && sdio_b.fwd_cnt > 0U &&
            (align512(sdio_b.tx_off + member_len) > SDI1_AGG_SLOT_BYTES ||
             (sdio_b.segs + 2U + 1U) > sdio_max_d ||
             sdio_b.fwd_cnt >= sdio_max_f ||
             sdio_b.fwd_cnt >= usable_c ||
             g_sdio_wait_pend_cnt >= 32U)) {
            finalize_sdio_tx(ctrl, &sdio_b, cur_batch_id, pool);
            g_sdio_wait_pend_cnt = 0U;
            ctrl->fw_sdio_tx_splits++;
            usable_c = sdio_usable_credits(ctrl, pool);
        }

        if (usable_c <= sdio_b.fwd_cnt || (!sdio_b.has_slot && !tx_slot_has_free(ctrl, pool))) {
            break;
        }

        if (!sdio_b.has_slot) {
            tx_builder_init(ctrl, &sdio_b, pool, pool->hostid_cursor);
            cur_batch_id = wf->batch_id;
        }

        set_phase(SDI1_PHASE_ENCAP);
        if (dmode != SDI1_DMA2_MODE_SYNC && slot_busy_seq[tslot_idx] != 0U) {
            dma2_wait_seq(slot_busy_seq[tslot_idx]);
        }
        uint32_t tx_scratch_addr = SDI1_DLM_TX_SCRATCH_ADDR + (tslot_idx << 7);
        uint8_t *tx_scratch = (uint8_t *)(uintptr_t)tx_scratch_addr;

        volatile uint8_t *pfx = (volatile uint8_t *)(tx_scratch + 22U);
        uint8_t e0 = (uint8_t)(env_len & 0xFFU);
        uint8_t e1 = (uint8_t)((env_len >> 8) & 0x0FU);
        uint8_t e2 = 0x01U;
        uint8_t e3 = (ctrl->sdio_chip_profile == SDI1_CHIP_D40L_ADMA) ? crc8_poly07_3b(e0, e1, e2) : 0x00U;
        pfx[0] = e0; pfx[1] = e1; pfx[2] = e2; pfx[3] = e3;
        pfx[4] = 0U; pfx[5] = 0U; pfx[6] = 0U; pfx[7] = 0U;

        uint8_t *hd_raw = tx_scratch + 30U;
        volatile uint8_t *hd = (volatile uint8_t *)hd_raw;
        uint32_t hid = pool->hostid_cursor;
        wr_le16(hd_raw + 0U, (uint16_t)l3_len);
        wr_le16(hd_raw + 2U, 0U);
        wr_le32(hd_raw + 4U, hid);
        hd[8U]  = cl->lan_mac[0]; hd[9U]  = cl->lan_mac[1]; hd[10U] = cl->lan_mac[2];
        hd[11U] = cl->lan_mac[3]; hd[12U] = cl->lan_mac[4]; hd[13U] = cl->lan_mac[5];
        hd[14U] = 0x02U; hd[15U] = 0x00U; hd[16U] = 0x00U;
        hd[17U] = 0x00U; hd[18U] = 0x00U; hd[19U] = 0x01U;
        hd[20U] = 0x08U; hd[21U] = 0x00U;
        hd[22U] = 0U; hd[23U] = 0U; hd[24U] = 0U; hd[25U] = (uint8_t)(wf->client_idx + 1U);
        wr_le16(hd_raw + 26U, 0U);

        set_phase(SDI1_PHASE_DMA);
        uint32_t cur_ddr  = sdio_b.tx_base + sdio_b.tx_off;
        uint32_t wait_ddr = SDI1_SDIO_WAIT_POOL_BASE + wf->wslot * SDI1_SDIO_WAIT_SLOT_BYTES;
        int derr = 0;
        if (dmode == SDI1_DMA2_MODE_SYNC) {
            derr = dma2_xfer(tx_scratch_addr + 22U, cur_ddr, 36U, DMA2_TAG_SDIO_TX);
            if (derr == 0) {
                derr = dma2_xfer(wait_ddr, cur_ddr + 36U, l3_len, DMA2_TAG_SDIO_TX);
            }
            if (derr == 0 && p4 > 0U) {
                derr = dma2_xfer(SDI1_DLM_ZERO_PAD_ADDR, cur_ddr + raw_len, p4, DMA2_TAG_SDIO_TX);
            }
        } else {
            uint32_t sq = dma2_submit_async(tx_scratch_addr + 22U, cur_ddr, 36U, DMA2_TAG_SDIO_TX);
            slot_busy_seq[tslot_idx] = sq;
            dma2_submit_async(wait_ddr, cur_ddr + 36U, l3_len, DMA2_TAG_SDIO_TX);
            if (p4 > 0U) {
                dma2_submit_async(SDI1_DLM_ZERO_PAD_ADDR, cur_ddr + raw_len, p4, DMA2_TAG_SDIO_TX);
            }
        }
        g_sdio_wait_head++;
        sdio_wait_sync_counters(ctrl);
        tslot_idx = (tslot_idx + 1U) & 7U;

        if (derr != 0) {
            ctrl->fw_dma_err_count++;
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, wf->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, wf->dma1_kicks, 0xFFFFFFFFU, DP_PORT_WIFI_SDIO);
            continue;
        }
        if (sdio_b.fwd_cnt == 0U) sdio_b.first_hostid = hid;
        pool->hostid_cursor = hid + 1U;
        sdio_b.tx_off    += member_len;
        sdio_b.segs      += 2U;
        sdio_b.pad_bytes += p4;
        sdio_b.fwd_cnt   += 1U;
        g_sdio_wait_pend[g_sdio_wait_pend_cnt].fid        = wf->fid;
        g_sdio_wait_pend[g_sdio_wait_pend_cnt].l3_len     = l3_len;
        g_sdio_wait_pend[g_sdio_wait_pend_cnt].cur_ddr    = cur_ddr;
        g_sdio_wait_pend[g_sdio_wait_pend_cnt].req_id     = sdio_b.req_id;
        g_sdio_wait_pend[g_sdio_wait_pend_cnt].act        = wf->act;
        g_sdio_wait_pend[g_sdio_wait_pend_cnt].dma1_kicks = wf->dma1_kicks;
        g_sdio_wait_pend_cnt++;
    }

    if (sdio_b.has_slot) {
        finalize_sdio_tx(ctrl, &sdio_b, cur_batch_id, pool);
    }
    if (dmode != SDI1_DMA2_MODE_SYNC) {
        dma2_wait_all();
    }
    g_sdio_wait_pend_cnt = 0U;
    if (g_sdio_wait_head != g_sdio_wait_tail && sdio_usable_credits(ctrl, pool) == 0U) {
        set_phase(SDI1_PHASE_CREDIT_WAIT);
    }
}

static __attribute__((noinline)) uint32_t drain_dl_miss_ready(
    n22_sdio_ctrl_t *ctrl,
    nat_sw_elephant_cache_t *cache,
    sdi1_static_cache_t *sc,
    tx_pool_state_t *pool,
    ul_parser_state_t *ul_st,
    uint32_t *dtd_slot_cursor,
    uint32_t *dtd_submitted
) {
    if (!g_cmdq_enabled) return 0U;
    if (g_dl_miss_ready_cnt == 0U) {
        cmdq_reap_rsps(ctrl, cache);
        if (g_dl_miss_ready_cnt == 0U) return 0U;
    }

    const volatile nat_client_entry_t *clients =
        (const volatile nat_client_entry_t *)(uintptr_t)(SRAM_BASE + SRAM_CLIENT_OFFSET);
    const uint32_t dmode = ctrl->dma2_mode;
    uint8_t *rx_scratch = (uint8_t *)(uintptr_t)SDI1_DLM_RX_SCRATCH_ADDR;
    uint32_t slot_busy_seq[8] = {0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
    uint32_t sdio_max_f = ctrl->sdio_max_frames ? ctrl->sdio_max_frames : 32U;
    uint32_t sdio_max_d = ctrl->sdio_adma_max_descs ? ctrl->sdio_adma_max_descs : SDI1_ADMA_MAX_DESCS;

    tx_builder_t usb_b, sdio_b, l3_b;
    usb_b.has_slot = 0U; usb_b.fwd_cnt = 0U;
    sdio_b.has_slot = 0U; sdio_b.fwd_cnt = 0U;
    l3_b.has_slot = 0U; l3_b.fwd_cnt = 0U;
    uint32_t last_usb_bid = 0U, last_sdio_bid = 0U, last_l3_bid = 0U;

    sdi1_dl_miss_ctx_t *cpool = dl_ctx_pool();
    uint32_t drained = 0U;

    /* Pass 0: emit all unblocked frames (including independent USB) before
     * Pass 1 stages credit-blocked SDIO frames into g_sdio_wait_q. Preserves
     * strict per-port & per-flow FIFO ordering while preventing USB HOL. */
    for (uint32_t pass = 0U; pass < 2U; ++pass) {
      uint32_t new_cnt = 0U;
      uint32_t deferred_sdio = 0U;
      for (uint32_t k = 0U; k < g_dl_ctx_fifo_cnt; ++k) {
        uint8_t cid = g_dl_ctx_fifo[k];
        sdi1_dl_miss_ctx_t *c = &cpool[cid];
        if (c->state != SDI1_DL_CTX_READY) {
            g_dl_ctx_fifo[new_cnt++] = cid;
            continue;
        }

        if (__builtin_expect(ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod, 0)) {
            drain_ctrl_inv_ring(ctrl, cache, sc);
        }

        uint32_t eidx = (uint32_t)c->eslot_idx;
        sdi1_dl_eslot_meta_t *em = &g_dl_eslot_meta[eidx];
        uint32_t act = SDI1_ACT_PUNT_ENTRY;
        uint32_t lan_ip = 0U;
        uint16_t lan_port = 0U;
        uint8_t  client_idx = 0U;
        uint8_t  stg_client_gen = 0U;
        uint8_t  dma1_kicks = c->dma1_kicks;
        nat_hot_entry_t entry;
        const nat_hot_entry_t *ep = (const nat_hot_entry_t *)0;
        int entry_ok = 0;

        set_phase(SDI1_PHASE_NAT);
        if (c->inv_dirty || em->stale) {
            /* Re-fetch fresh entry after mid-flight invalidation; never trust stale result */
            set_phase(SDI1_PHASE_DMA);
            int rerr = dma1_read_entry(c->entry_idx, (uint32_t)(uintptr_t)&entry);
            set_phase(SDI1_PHASE_NAT);
            dma1_kicks++;
            if (rerr != 0) {
                ctrl->fw_dma_err_count++;
                act = SDI1_ACT_DMA_ERR;
            } else {
                ep = &entry;
                entry_ok = 1;
            }
        } else if (c->err_flag || em->state == SDI1_ESLOT_ERR) {
            ctrl->fw_dma_err_count++;
            act = SDI1_ACT_DMA_ERR;
        } else {
            ep = dl_eslot_buf(eidx);
            entry_ok = 1;
        }

        if (entry_ok) {
            uint8_t eproto = (uint8_t)((ep->flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT);
            if (!(ep->flags & NAT_FLAG_VALID) || eproto != c->nat_proto ||
                ep->remote_ip != c->src_ip || ep->remote_port != c->src_port) {
                act = SDI1_ACT_PUNT_ENTRY;
            } else if ((ep->port_gen & 0x3U) != c->pgen) {
                act = SDI1_ACT_PUNT_PORT_GEN;
            } else {
                client_idx = ep->client_idx;
                const volatile nat_client_entry_t *cl_chk = &clients[client_idx & 0x0FU];
                if (!(cl_chk->flags & 1U) || cl_chk->client_gen != ep->client_gen) {
                    act = SDI1_ACT_PUNT_CLIENT_GEN;
                } else {
                    lan_ip         = cl_chk->lan_ip;
                    lan_port       = ep->lan_port;
                    stg_client_gen = ep->client_gen;
                    act            = SDI1_ACT_DL_DMA_HIT;
                }
            }
        }

        if (pass == 0U && act == SDI1_ACT_DL_DMA_HIT) {
            const volatile nat_client_entry_t *cl_pre = &clients[client_idx & 0x0FU];
            if ((uint32_t)cl_pre->dst_port == DP_PORT_WIFI_SDIO) {
                uint32_t usable_pre = sdio_usable_credits(ctrl, pool);
                if (deferred_sdio != 0U || g_sdio_wait_head != g_sdio_wait_tail ||
                    usable_pre <= sdio_b.fwd_cnt) {
                    c->dma1_kicks = dma1_kicks;
                    g_dl_ctx_fifo[new_cnt++] = cid;
                    deferred_sdio++;
                    continue;
                }
            }
        }

        if (act != SDI1_ACT_DL_DMA_HIT) {
            if (sdi1_is_punt_action(act)) {
                sdi1_push_punt(ctrl, c->fid, 1U, act, c->l3_len, c->dl_ddr,
                               0xFFFFFFFFU, c->slot, ctrl->dl_slot_gen[c->slot]);
            }
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, act, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, 0U);
        } else {
            uint32_t hdr_fetch = (uint32_t)c->hdr_fetch;
            uint32_t l3_len    = c->l3_len;
            uint32_t ihl       = (uint32_t)c->ihl;
            uint8_t  ip_proto  = c->ip_proto;
            uint32_t tslot_idx = (dmode == SDI1_DMA2_MODE_SYNC) ? 0U : (drained & 7U);
            if (dmode != SDI1_DMA2_MODE_SYNC && slot_busy_seq[tslot_idx] != 0U) {
                dma2_wait_seq(slot_busy_seq[tslot_idx]);
                slot_busy_seq[tslot_idx] = 0U;
            }
            uint32_t tx_scratch_addr = SDI1_DLM_TX_SCRATCH_ADDR + (tslot_idx << 7);
            uint8_t *tx_scratch      = (uint8_t *)(uintptr_t)tx_scratch_addr;
            uint8_t *l3              = tx_scratch + 58U;
            cmdq_copy_hdr_a2(l3, c->hdr_copy, hdr_fetch);

            /* DNAT + RFC 1624 incremental checksum update */
            uint16_t old_ip_csum = rd_be16_a2(l3 + 10U);
            l3[8] = (uint8_t)(c->ttl - 1U);
            wr_be32_a2(l3 + 16U, lan_ip);
            uint32_t ip_delta = ((~c->dst_ip) >> 16) + ((~c->dst_ip) & 0xFFFFU) +
                                (lan_ip >> 16) + (lan_ip & 0xFFFFU);
            uint32_t s_ip = ((uint32_t)(~old_ip_csum) & 0xFFFFU) + 0xFEFFU + ip_delta;
            s_ip = (s_ip & 0xFFFFU) + (s_ip >> 16);
            s_ip = (s_ip & 0xFFFFU) + (s_ip >> 16);
            wr_be16_a2(l3 + 10U, (uint16_t)(~s_ip));

            wr_be16_a2(l3 + ihl + 2U, lan_port);
            if (ip_proto == 6U) {
                uint16_t old_l4 = rd_be16_a2(l3 + ihl + 16U);
                uint32_t s_l4 = ((uint32_t)(~old_l4) & 0xFFFFU) + ip_delta +
                                ((uint32_t)(~c->dst_port) & 0xFFFFU) + (uint32_t)lan_port;
                s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                wr_be16_a2(l3 + ihl + 16U, (uint16_t)(~s_l4));
            } else {
                uint16_t old_l4 = rd_be16_a2(l3 + ihl + 6U);
                if (old_l4 != 0U) {
                    uint32_t s_l4 = ((uint32_t)(~old_l4) & 0xFFFFU) + ip_delta +
                                    ((uint32_t)(~c->dst_port) & 0xFFFFU) + (uint32_t)lan_port;
                    s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                    s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                    uint16_t nc = (uint16_t)(~s_l4);
                    wr_be16_a2(l3 + ihl + 6U, (nc == 0U) ? 0xFFFFU : nc);
                }
            }

            set_phase(SDI1_PHASE_ENCAP);
            const volatile nat_client_entry_t *cl = &clients[client_idx & 0x0FU];
            uint32_t dst_port_id = (uint32_t)cl->dst_port;

            if (dst_port_id == DP_PORT_WIFI_SDIO) {
                uint32_t raw_len    = 36U + l3_len;
                uint32_t member_len = align4(raw_len);
                uint32_t p4         = member_len - raw_len;
                uint32_t env_len    = member_len - 4U;
                uint32_t usable_c   = sdio_usable_credits(ctrl, pool);

                if (sdio_b.has_slot && sdio_b.fwd_cnt > 0U &&
                    (align512(sdio_b.tx_off + member_len) > SDI1_AGG_SLOT_BYTES ||
                     (sdio_b.segs + 3U) > sdio_max_d ||
                     sdio_b.fwd_cnt >= sdio_max_f ||
                     sdio_b.fwd_cnt >= usable_c)) {
                    finalize_sdio_tx(ctrl, &sdio_b, last_sdio_bid, pool);
                    ctrl->fw_sdio_tx_splits++;
                    usable_c = sdio_usable_credits(ctrl, pool);
                    set_phase(SDI1_PHASE_ENCAP);
                }

                uint32_t sdio_blocked = (g_sdio_wait_head != g_sdio_wait_tail) ||
                                        (usable_c <= sdio_b.fwd_cnt);
                if (sdio_blocked) {
                    if (sdio_b.has_slot && sdio_b.fwd_cnt > 0U) {
                        finalize_sdio_tx(ctrl, &sdio_b, last_sdio_bid, pool);
                        ctrl->fw_sdio_tx_splits++;
                        usable_c = sdio_usable_credits(ctrl, pool);
                    }
                    if (usable_c <= sdio_b.fwd_cnt) ctrl->fw_sdio_credit_stalls++;
                    if ((uint32_t)(g_sdio_wait_tail - g_sdio_wait_head) >= SDI1_SDIO_WAIT_SLOT_COUNT) {
                        set_phase(SDI1_PHASE_CREDIT_WAIT);
                        while (sdio_usable_credits(ctrl, pool) == 0U && !ctrl->shutdown) {
                            if (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
                                drain_ctrl_inv_ring(ctrl, cache, sc);
                            }
                            if (drain_ul_step_if_ready(ctrl, ul_st, cache, dtd_slot_cursor, dtd_submitted)) {
                                continue;
                            }
                            g_n22_sched.fsm_yields++;
                            fw_wait_sdio_credit(ctrl, pool->sdio_credits_spent);
                        }
                        drain_sdio_wait_q(ctrl, cache, sc, pool);
                        set_phase(SDI1_PHASE_ENCAP);
                    }
                    if ((uint32_t)(g_sdio_wait_tail - g_sdio_wait_head) < SDI1_SDIO_WAIT_SLOT_COUNT) {
                        uint32_t wslot = g_sdio_wait_tail & SDI1_SDIO_WAIT_SLOT_MASK;
                        uint32_t wait_ddr = SDI1_SDIO_WAIT_POOL_BASE + wslot * SDI1_SDIO_WAIT_SLOT_BYTES;
                        uint8_t  stage_tag = (uint8_t)(DMA2_TAG_SDIO_STAGE_BASE + (wslot & 7U));
                        set_phase(SDI1_PHASE_DMA);
                        int werr = dma2_xfer(tx_scratch_addr + 58U, wait_ddr, hdr_fetch, stage_tag);
                        if (werr == 0 && l3_len > hdr_fetch) {
                            werr = dma2_xfer(c->dl_ddr + hdr_fetch, wait_ddr + hdr_fetch, l3_len - hdr_fetch, stage_tag);
                        }
                        if (werr != 0) {
                            ctrl->fw_dma_err_count++;
                            set_phase(SDI1_PHASE_SCHED);
                            post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_WIFI_SDIO);
                        } else {
                            sdio_wait_frame_t *wf = &g_sdio_wait_q[wslot];
                            wf->fid         = c->fid;
                            wf->batch_id    = c->batch_id;
                            wf->l3_len      = l3_len;
                            wf->wslot       = wslot;
                            wf->stage_seq   = 0U;
                            wf->remote_ip   = c->src_ip;
                            wf->static_gen  = 0U;
                            wf->client_idx  = (uint16_t)client_idx;
                            wf->entry_idx   = c->entry_idx;
                            wf->remote_port = c->src_port;
                            wf->lan_port    = lan_port;
                            wf->wan_port    = c->dst_port;
                            wf->client_gen  = stg_client_gen;
                            wf->nat_proto   = c->nat_proto;
                            wf->port_gen    = c->pgen;
                            wf->act         = (uint8_t)act;
                            wf->dma1_kicks  = dma1_kicks;
                            wf->stage_state = SDIO_WAIT_STATE_READY;
                            wf->stage_tag   = stage_tag;
                            wf->is_static   = 0U;
                            wf->inv_dirty   = 0U;
                            g_sdio_wait_tail++;
                            sdio_wait_sync_counters(ctrl);
                            g_n22_sched.fsm_yields++;
                        }
                        goto miss_ctx_release;
                    }
                }

                if (!sdio_b.has_slot) {
                    tx_builder_init(ctrl, &sdio_b, pool, pool->hostid_cursor);
                    set_phase(SDI1_PHASE_ENCAP);
                }
                last_sdio_bid = c->batch_id;

                uint8_t e0 = (uint8_t)(env_len & 0xFFU);
                uint8_t e1 = (uint8_t)((env_len >> 8) & 0x0FU);
                uint8_t e2 = 0x01U;
                uint8_t e3 = (ctrl->sdio_chip_profile == SDI1_CHIP_D40L_ADMA) ? crc8_poly07_3b(e0, e1, e2) : 0x00U;
                uint32_t hid = pool->hostid_cursor;
                const volatile uint32_t *cl_w = (const volatile uint32_t *)(const volatile void *)cl;
                uint32_t mac03 = cl_w[1];
                uint32_t mac45 = cl_w[2] & 0xFFFFU;
                *(u16_alias_t *)(tx_scratch + 22U) = (uint16_t)e0 | ((uint16_t)e1 << 8);
                *(u32_alias_t *)(tx_scratch + 24U) = (uint32_t)e2 | ((uint32_t)e3 << 8);
                *(u16_alias_t *)(tx_scratch + 28U) = 0U;
                *(u16_alias_t *)(tx_scratch + 30U) = (uint16_t)l3_len;
                *(u16_alias_t *)(tx_scratch + 32U) = 0U;
                *(u16_alias_t *)(tx_scratch + 34U) = (uint16_t)hid;
                *(u16_alias_t *)(tx_scratch + 36U) = (uint16_t)(hid >> 16);
                *(u16_alias_t *)(tx_scratch + 38U) = (uint16_t)mac03;
                *(u32_alias_t *)(tx_scratch + 40U) = (mac03 >> 16) | (mac45 << 16);
                *(u32_alias_t *)(tx_scratch + 44U) = 0x00000002U;
                *(u32_alias_t *)(tx_scratch + 48U) = 0x00080100U;
                *(u32_alias_t *)(tx_scratch + 52U) = ((uint32_t)(uint8_t)(client_idx + 1U) << 24);
                *(u16_alias_t *)(tx_scratch + 56U) = 0U;

                set_phase(SDI1_PHASE_DMA);
                uint32_t cur_ddr  = sdio_b.tx_base + sdio_b.tx_off;
                uint32_t seg1_len = 36U + hdr_fetch;
                int derr = 0;
                if (dmode == SDI1_DMA2_MODE_SYNC) {
                    derr = dma2_xfer(tx_scratch_addr + 22U, cur_ddr, seg1_len, DMA2_TAG_SDIO_TX);
                    if (derr == 0 && l3_len > hdr_fetch) {
                        derr = dma2_xfer(c->dl_ddr + hdr_fetch, cur_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_SDIO_TX);
                    }
                    if (derr == 0 && p4 > 0U) {
                        derr = dma2_xfer(SDI1_DLM_ZERO_PAD_ADDR, cur_ddr + raw_len, p4, DMA2_TAG_SDIO_TX);
                    }
                } else {
                    if (__builtin_expect(g_dw_dma2_enabled != 0U && ctrl->inject_dma2_err_nth == 0U, 0)) {
                        if (p4 > 0U) *(volatile uint32_t *)(uintptr_t)(cur_ddr + member_len - 4U) = 0U;
                        slot_busy_seq[tslot_idx] = dw_dma2_submit_sdio_tx3(
                            ctrl,
                            tx_scratch_addr + 22U, cur_ddr, seg1_len,
                            c->dl_ddr + hdr_fetch, (l3_len > hdr_fetch) ? (l3_len - hdr_fetch) : 0U);
                    } else {
                        slot_busy_seq[tslot_idx] = dma2_submit_async(tx_scratch_addr + 22U, cur_ddr, seg1_len, DMA2_TAG_SDIO_TX);
                        if (l3_len > hdr_fetch) {
                            dma2_submit_async(c->dl_ddr + hdr_fetch, cur_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_SDIO_TX);
                        }
                        if (p4 > 0U) {
                            dma2_submit_async(SDI1_DLM_ZERO_PAD_ADDR, cur_ddr + raw_len, p4, DMA2_TAG_SDIO_TX);
                        }
                    }
                }
                if (derr != 0) {
                    ctrl->fw_dma_err_count++;
                    set_phase(SDI1_PHASE_SCHED);
                    post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_WIFI_SDIO);
                } else {
                    if (sdio_b.fwd_cnt == 0U) sdio_b.first_hostid = hid;
                    pool->hostid_cursor = hid + 1U;
                    sdio_b.tx_off    += member_len;
                    sdio_b.segs      += 2U;
                    sdio_b.pad_bytes += p4;
                    sdio_b.fwd_cnt   += 1U;
                    set_phase(SDI1_PHASE_SCHED);
                    post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, act, l3_len, cur_ddr, dma1_kicks, sdio_b.req_id, DP_PORT_WIFI_SDIO);
                }
            } else if (dst_port_id == DP_PORT_USB_RNDIS) {
                uint32_t eth_len = 14U + l3_len;
                uint32_t base_m  = 44U + eth_len;
                if (!usb_b.has_slot) {
                    tx_builder_init(ctrl, &usb_b, pool, 0U);
                    set_phase(SDI1_PHASE_ENCAP);
                }
                uint32_t pad_before = (usb_b.prev_hdr_ddr != 0U) ? usb_b.prev_pad : 0U;
                uint32_t projected  = usb_b.tx_off + pad_before + base_m;
                uint32_t term_extra = (ctrl->usb_term_policy && (projected & 511U) == 0U) ? 1U : 0U;
                if (usb_b.fwd_cnt > 0U && (projected + term_extra) > SDI1_AGG_SLOT_BYTES) {
                    finalize_usb_tx(ctrl, &usb_b, last_usb_bid, pool);
                    ctrl->fw_usb_tx_splits++;
                    tx_builder_init(ctrl, &usb_b, pool, 0U);
                    pad_before = 0U;
                    set_phase(SDI1_PHASE_ENCAP);
                }
                last_usb_bid = c->batch_id;

                uint32_t aligned     = align8(base_m);
                uint32_t cur_pad     = aligned - base_m;
                uint32_t cur_hdr_ddr = usb_b.tx_base + usb_b.tx_off + pad_before;

                u32_alias_t *hdr32 = (u32_alias_t *)tx_scratch;
                hdr32[0] = 1U; hdr32[1] = base_m; hdr32[2] = 36U; hdr32[3] = eth_len;
                hdr32[4] = 0U; hdr32[5] = 0U;     hdr32[6] = 0U;  hdr32[7] = 0U;
                hdr32[8] = 0U; hdr32[9] = 0U;     hdr32[10] = 0U;

                volatile uint8_t *vtx = (volatile uint8_t *)tx_scratch;
                vtx[44U] = cl->lan_mac[0]; vtx[45U] = cl->lan_mac[1];
                vtx[46U] = cl->lan_mac[2]; vtx[47U] = cl->lan_mac[3];
                vtx[48U] = cl->lan_mac[4]; vtx[49U] = cl->lan_mac[5];
                vtx[50U] = 0x02U; vtx[51U] = 0x00U; vtx[52U] = 0x00U;
                vtx[53U] = 0x00U; vtx[54U] = 0x00U; vtx[55U] = 0x01U;
                vtx[56U] = 0x08U; vtx[57U] = 0x00U;

                set_phase(SDI1_PHASE_DMA);
                uint32_t seg1_len = 58U + hdr_fetch;
                uint32_t segs_add = 1U;
                int derr = 0;
                if (dmode == SDI1_DMA2_MODE_SYNC) {
                    derr = dma2_xfer(tx_scratch_addr, cur_hdr_ddr, seg1_len, DMA2_TAG_USB_TX);
                    if (derr == 0 && l3_len > hdr_fetch) {
                        derr = dma2_xfer(c->dl_ddr + hdr_fetch, cur_hdr_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_USB_TX);
                        segs_add += 1U;
                    }
                    if (derr == 0 && usb_b.prev_hdr_ddr != 0U && pad_before > 0U) {
                        derr = dma2_xfer(SDI1_DLM_ZERO_PAD_ADDR, usb_b.tx_base + usb_b.tx_off, pad_before, DMA2_TAG_USB_TX);
                        if (derr == 0) {
                            wr_le32(rx_scratch, usb_b.prev_base_m + pad_before);
                            derr = dma2_xfer(SDI1_DLM_RX_SCRATCH_ADDR, usb_b.prev_hdr_ddr + 4U, 4U, DMA2_TAG_USB_TX);
                        }
                        if (derr == 0) {
                            usb_b.pad_bytes += pad_before;
                            segs_add += 1U;
                        }
                    }
                } else {
                    uint32_t sq = dma2_submit_async(tx_scratch_addr, cur_hdr_ddr, seg1_len, DMA2_TAG_USB_TX);
                    if (l3_len > hdr_fetch) {
                        dma2_submit_async(c->dl_ddr + hdr_fetch, cur_hdr_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_USB_TX);
                        segs_add += 1U;
                    }
                    if (usb_b.prev_hdr_ddr != 0U && pad_before > 0U) {
                        dma2_submit_async(SDI1_DLM_ZERO_PAD_ADDR, usb_b.tx_base + usb_b.tx_off, pad_before, DMA2_TAG_USB_TX);
                        wr_le32(tx_scratch + 124U, usb_b.prev_base_m + pad_before);
                        sq = dma2_submit_async(tx_scratch_addr + 124U, usb_b.prev_hdr_ddr + 4U, 4U, DMA2_TAG_USB_TX);
                        usb_b.pad_bytes += pad_before;
                        segs_add += 1U;
                    }
                    slot_busy_seq[tslot_idx] = sq;
                }
                if (derr != 0) {
                    ctrl->fw_dma_err_count++;
                    set_phase(SDI1_PHASE_SCHED);
                    post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_USB_RNDIS);
                } else {
                    usb_b.tx_off       = (cur_hdr_ddr - usb_b.tx_base) + base_m;
                    usb_b.segs        += segs_add;
                    usb_b.prev_hdr_ddr = cur_hdr_ddr;
                    usb_b.prev_base_m  = base_m;
                    usb_b.prev_pad     = cur_pad;
                    usb_b.fwd_cnt     += 1U;
                    set_phase(SDI1_PHASE_SCHED);
                    post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, act, l3_len, cur_hdr_ddr, dma1_kicks, usb_b.req_id, DP_PORT_USB_RNDIS);
                }
            } else {
                if (!l3_b.has_slot) {
                    tx_builder_init(ctrl, &l3_b, pool, 0U);
                    set_phase(SDI1_PHASE_ENCAP);
                }
                if (l3_b.fwd_cnt > 0U && (l3_b.tx_off + align4(2U + l3_len)) > SDI1_AGG_SLOT_BYTES) {
                    finalize_pure_l3_tx(ctrl, &l3_b, last_l3_bid, pool);
                    tx_builder_init(ctrl, &l3_b, pool, 0U);
                    set_phase(SDI1_PHASE_ENCAP);
                }
                last_l3_bid = c->batch_id;
                uint32_t cur_ddr = l3_b.tx_base + l3_b.tx_off;
                set_phase(SDI1_PHASE_DMA);
                int derr = 0;
                if (dmode == SDI1_DMA2_MODE_SYNC) {
                    derr = dma2_xfer(tx_scratch_addr + 58U, cur_ddr, hdr_fetch, DMA2_TAG_L3_TX);
                    if (derr == 0 && l3_len > hdr_fetch) {
                        derr = dma2_xfer(c->dl_ddr + hdr_fetch, cur_ddr + hdr_fetch, l3_len - hdr_fetch, DMA2_TAG_L3_TX);
                    }
                } else {
                    slot_busy_seq[tslot_idx] = dma2_submit_async(tx_scratch_addr + 58U, cur_ddr, hdr_fetch, DMA2_TAG_L3_TX);
                    if (l3_len > hdr_fetch) {
                        dma2_submit_async(c->dl_ddr + hdr_fetch, cur_ddr + hdr_fetch, l3_len - hdr_fetch, DMA2_TAG_L3_TX);
                    }
                }
                if (derr != 0) {
                    ctrl->fw_dma_err_count++;
                    set_phase(SDI1_PHASE_SCHED);
                    post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_DTD);
                } else {
                    l3_b.tx_off  += align4(l3_len);
                    l3_b.segs    += 1U;
                    l3_b.fwd_cnt += 1U;
                    set_phase(SDI1_PHASE_SCHED);
                    post_comp(ctrl, c->fid, 0xFFFFFFFFU, 0U, 1U, act, l3_len, cur_ddr, dma1_kicks, l3_b.req_id, DP_PORT_DTD);
                }
            }
        }

miss_ctx_release:
        c->state = SDI1_DL_CTX_FREE;
        g_dl_ctx_used_mask &= (uint16_t)(~(1U << cid));
        if (g_dl_miss_ready_cnt > 0U) g_dl_miss_ready_cnt--;
        if (g_dl_miss_active_cnt > 0U) g_dl_miss_active_cnt--;
        if (em->ref_cnt > 0U) em->ref_cnt--;
        if (em->ref_cnt == 0U) {
            g_dl_eslot_active_mask &= (uint16_t)(~(1U << eidx));
            if (em->state != SDI1_ESLOT_INFLIGHT) {
                em->state = SDI1_ESLOT_FREE;
                em->stale = 0U;
                em->waiter_mask = 0U;
                em->entry_idx = 0xFFFFU;
                g_dl_eslot_used_mask &= (uint16_t)(~(1U << eidx));
            }
        }
        dl_account_consumed(ctrl, 1U);
        drained++;
      }

      g_dl_ctx_fifo_cnt = new_cnt;
      if (usb_b.has_slot)  finalize_usb_tx(ctrl, &usb_b, last_usb_bid, pool);
      if (sdio_b.has_slot) finalize_sdio_tx(ctrl, &sdio_b, last_sdio_bid, pool);
      if (l3_b.has_slot)   finalize_pure_l3_tx(ctrl, &l3_b, last_l3_bid, pool);
      if (deferred_sdio == 0U) break;
    }
    if (dmode != SDI1_DMA2_MODE_SYNC) {
        dma2_wait_all();
    }
    dl_flush_deferred_consumed(ctrl);
    return drained;
}

static __attribute__((noinline)) int cmdq_park_drain_slow(
    n22_sdio_ctrl_t *ctrl,
    nat_sw_elephant_cache_t *cache,
    sdi1_static_cache_t *sc,
    tx_pool_state_t *pool,
    ul_parser_state_t *ul_st,
    uint32_t *dtd_slot_cursor,
    uint32_t *dtd_submitted,
    tx_builder_t *usb_b,
    tx_builder_t *sdio_b,
    tx_builder_t *l3_b,
    uint32_t dmode,
    sdi1_dma2_sg_desc_t **sg_banks,
    uint32_t sg_bank,
    uint32_t *sg_cnt,
    uint32_t *sg_bank_seq,
    dl_cons_ent_t *dl_cons_q,
    uint32_t *dl_cons_head,
    uint32_t *dl_cons_tail,
    uint32_t *hw_sg_pending_cons,
    uint32_t batch_id,
    uint16_t entry_idx,
    const uint8_t *l3,
    uint32_t save_hdr,
    int *out_cid
) {
    uint16_t cur_hdr_raw[33];
    uint8_t *cur_hdr = (uint8_t *)&cur_hdr_raw[1];
    cmdq_copy_hdr_a2(cur_hdr, l3, save_hdr);
    if (dmode == SDI1_DMA2_MODE_HW_SG && *sg_cnt > 0U) {
        sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], *sg_cnt, 0U);
        dl_push_consumed(ctrl, dl_cons_q, dl_cons_head, dl_cons_tail, sg_bank_seq[sg_bank], *hw_sg_pending_cons);
        *hw_sg_pending_cons = 0U;
        *sg_cnt = 0U;
    }
    if (usb_b->has_slot)  finalize_usb_tx(ctrl, usb_b, batch_id, pool);
    if (sdio_b->has_slot) finalize_sdio_tx(ctrl, sdio_b, batch_id, pool);
    if (l3_b->has_slot)   finalize_pure_l3_tx(ctrl, l3_b, batch_id, pool);
    if (dmode != SDI1_DMA2_MODE_SYNC) {
        dma2_wait_all();
        dl_drain_all_consumed(ctrl, dl_cons_q, dl_cons_head, dl_cons_tail);
    }
    while (g_dl_miss_active_cnt >= SDI1_DL_CTX_COUNT || g_dl_deferred_cons >= 64U) {
        cmdq_reap_rsps(ctrl, cache);
        if (g_dl_miss_ready_cnt > 0U) {
            drain_dl_miss_ready(ctrl, cache, sc, pool, ul_st, dtd_slot_cursor, dtd_submitted);
        }
    }
    int cid = cmdq_alloc_ctx();
    if (cid >= 0) {
        cmdq_copy_hdr_a2(dl_ctx_pool()[cid].hdr_copy, cur_hdr, save_hdr);
    }
    *out_cid = cid;
    return cmdq_find_active_eslot_for_idx(entry_idx);
}

static __attribute__((noinline)) int cmdq_park_finish(
    n22_sdio_ctrl_t *ctrl,
    sdi1_dl_miss_ctx_t *mc,
    uint32_t cid,
    int active_e
) {
    int eid = active_e;
    int need_submit = 0;
    if (eid < 0) {
        eid = cmdq_alloc_eslot();
        need_submit = 1;
    }
    if (eid < 0) return 0;

    sdi1_dl_eslot_meta_t *em = &g_dl_eslot_meta[eid];
    mc->eslot_idx  = (uint8_t)eid;
    mc->inv_dirty  = 0U;
    mc->err_flag   = 0U;
    mc->dma1_kicks = need_submit ? 1U : 0U;
    g_dl_ctx_used_mask |= (uint16_t)(1U << cid);

    if (need_submit) {
        uint32_t acookie = ((g_cmdq_async_seq++ & 0x07FFFFFFU) << 4) | ((uint32_t)eid & 0x0FU);
        if (g_cmdq_async_seq == 0U) g_cmdq_async_seq = 1U;
        g_dl_eslot_used_mask   |= (uint16_t)(1U << eid);
        g_dl_eslot_active_mask |= (uint16_t)(1U << eid);
        em->entry_idx   = mc->entry_idx;
        em->state       = SDI1_ESLOT_INFLIGHT;
        em->stale       = 0U;
        em->ref_cnt     = 1U;
        em->waiter_mask = (uint16_t)(1U << cid);
        em->cookie      = acookie;
        mc->state       = SDI1_DL_CTX_WAIT_ENTRY;
        set_phase(SDI1_PHASE_DMA);
        cmdq_submit_copy(ctrl, DDR_NAT_HOT_BASE + ((uint32_t)mc->entry_idx << 5),
                         SDI1_DLM_CMDQ_ESLOTS_ADDR + ((uint32_t)eid << 5),
                         sizeof(nat_hot_entry_t), acookie, U380_CMD_PRIO_HIGH, 1);
        set_phase(SDI1_PHASE_SCHED);
    } else {
        em->ref_cnt++;
        ctrl->fw_cmdq_dedup_hits++;
        if (em->state == SDI1_ESLOT_INFLIGHT) {
            em->waiter_mask |= (uint16_t)(1U << cid);
            mc->state = SDI1_DL_CTX_WAIT_ENTRY;
        } else {
            mc->state = SDI1_DL_CTX_READY;
            mc->err_flag = (em->state == SDI1_ESLOT_ERR) ? 1U : 0U;
            g_dl_miss_ready_cnt++;
        }
        set_phase(SDI1_PHASE_SCHED);
    }
    g_dl_ctx_fifo[g_dl_ctx_fifo_cnt++] = (uint8_t)cid;
    g_dl_miss_active_cnt++;
    if (g_dl_miss_active_cnt > ctrl->fw_cmdq_peak_ctx) {
        ctrl->fw_cmdq_peak_ctx = g_dl_miss_active_cnt;
    }
    return 1;
}

static void process_dl_batch(n22_sdio_ctrl_t *ctrl, nat_sw_elephant_cache_t *cache,
                             sdi1_static_cache_t *sc, tx_pool_state_t *pool,
                             ul_parser_state_t *ul_st,
                             uint32_t *dtd_slot_cursor, uint32_t *dtd_submitted) {
    if (ctrl->dl_batch_cons == ctrl->dl_batch_prod) return;

    uint32_t bidx = ctrl->dl_batch_cons & SDI1_DL_BATCH_RING_MASK;
    uint32_t first_slot = ctrl->dl_batch_ring[bidx].first_slot;
    uint32_t count      = ctrl->dl_batch_ring[bidx].frame_count;
    uint32_t first_fid  = ctrl->dl_batch_ring[bidx].first_frame_id;
    uint32_t now_tick   = ctrl->dl_batch_ring[bidx].now_tick;
    uint32_t batch_id   = ctrl->dl_batch_ring[bidx].batch_id;

    const uint32_t dmode = ctrl->dma2_mode;
    uint8_t *rx_scratch = (uint8_t *)(uintptr_t)SDI1_DLM_RX_SCRATCH_ADDR;
    const volatile nat_client_entry_t *clients =
        (const volatile nat_client_entry_t *)(uintptr_t)(SRAM_BASE + SRAM_CLIENT_OFFSET);

    if (ctrl->static_rule_gen != sc->cached_gen) {
        static_cache_refresh(sc, ctrl->static_rule_count, ctrl->static_rule_gen);
    }

    uint32_t sdio_max_f = ctrl->sdio_max_frames ? ctrl->sdio_max_frames : 32U;
    uint32_t sdio_max_d = ctrl->sdio_adma_max_descs ? ctrl->sdio_adma_max_descs : SDI1_ADMA_MAX_DESCS;

    tx_builder_t usb_b, sdio_b, l3_b;
    usb_b.has_slot = 0U; usb_b.fwd_cnt = 0U;
    sdio_b.has_slot = 0U; sdio_b.fwd_cnt = 0U;
    l3_b.has_slot = 0U; l3_b.fwd_cnt = 0U;

    /* V0.9.5.3: 8 x 128 B DLM TX scratch slots (4 ping-pong banks of 2 frames) + 4 HW-SG desc banks */
    uint32_t slot_busy_seq[8] = {0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U};
    uint32_t async_hdr_seq = 0U;
    uint32_t sg_bank = 0U;
    uint32_t sg_cnt = 0U;
    uint32_t sg_bank_seq[4] = {0U, 0U, 0U, 0U};
    uint32_t sg_pf_seq = 0U;
    uint32_t hw_sg_pending_cons = 0U;
    dl_cons_ent_t dl_cons_q[32];
    uint32_t dl_cons_head = 0U, dl_cons_tail = 0U;
    sdi1_dma2_sg_desc_t *sg_banks[4] = {
        (sdi1_dma2_sg_desc_t *)(uintptr_t)(SDI1_DLM_SG_DESC_BANK0 + 0x000U),
        (sdi1_dma2_sg_desc_t *)(uintptr_t)(SDI1_DLM_SG_DESC_BANK0 + 0x200U),
        (sdi1_dma2_sg_desc_t *)(uintptr_t)(SDI1_DLM_SG_DESC_BANK1 + 0x000U),
        (sdi1_dma2_sg_desc_t *)(uintptr_t)(SDI1_DLM_SG_DESC_BANK1 + 0x200U)
    };
    sdi1_dma2_sg_desc_t *sg_pf_banks[4] = {
        sg_banks[0] + 28, sg_banks[1] + 28, sg_banks[2] + 28, sg_banks[3] + 28
    };

    if (dmode == SDI1_DMA2_MODE_ASYNC && count > 0U) {
        uint32_t s0 = first_slot & SDI1_DL_SLOT_MASK;
        uint32_t l0 = (uint32_t)ctrl->dl_slot_lens[s0];
        uint32_t h0 = (l0 < 64U) ? l0 : 64U;
        set_phase(SDI1_PHASE_DMA);
        async_hdr_seq = dma2_submit_async(SDI1_DL_RX_POOL_BASE + s0 * SDI1_DL_SLOT_BYTES,
                                          SDI1_DLM_TX_SCRATCH_ADDR + 58U, h0, DMA2_TAG_PF_BASE);
    } else if (dmode == SDI1_DMA2_MODE_HW_SG && count > 0U) {
        uint32_t grp0 = (count < 2U) ? count : 2U;
        if (__builtin_expect(g_dw_dma2_enabled != 0U && ctrl->inject_dma2_err_nth == 0U, 0)) {
            set_phase(SDI1_PHASE_DMA);
            sg_pf_seq = dw_dma2_submit_pf_sg(ctrl, first_slot, grp0, 0U);
        } else {
            sdi1_dma2_sg_desc_t *hdesc = sg_pf_banks[0];
            for (uint32_t g = 0U; g < grp0; ++g) {
                uint32_t sg_sl = (first_slot + g) & SDI1_DL_SLOT_MASK;
                uint32_t sg_l  = (uint32_t)ctrl->dl_slot_lens[sg_sl];
                uint32_t sg_h  = (sg_l < 64U) ? sg_l : 64U;
                uint32_t d_addr = SDI1_DLM_TX_SCRATCH_ADDR + (g << 7) + 58U;
                hdesc[g].src_addr   = SDI1_DL_RX_POOL_BASE + sg_sl * SDI1_DL_SLOT_BYTES;
                hdesc[g].dst_addr   = dma2_maybe_inject_err(ctrl, d_addr);
                hdesc[g].length     = sg_h;
                hdesc[g].client_idx = DMA2_TAG_PF_BASE + g;
            }
            set_phase(SDI1_PHASE_DMA);
            sg_pf_seq = dma2_submit_sg_async((uint32_t)(uintptr_t)hdesc, grp0, DMA2_TAG_PF_BASE);
        }
    }

    for (uint32_t i = 0; i < count; ++i) {
        uint32_t fid  = first_fid + i;
        uint32_t slot = (first_slot + i) & SDI1_DL_SLOT_MASK;
        uint32_t l3_len = (uint32_t)ctrl->dl_slot_lens[slot];
        uint32_t dl_ddr = SDI1_DL_RX_POOL_BASE + slot * SDI1_DL_SLOT_BYTES;
        uint32_t hdr_fetch = (l3_len < 64U) ? l3_len : 64U;

        uint32_t tslot_idx = (dmode == SDI1_DMA2_MODE_SYNC) ? 0U
                           : (dmode == SDI1_DMA2_MODE_ASYNC) ? (i & 7U)
                           : ((sg_bank << 1) | (i & 1U));
        uint32_t tx_scratch_addr = SDI1_DLM_TX_SCRATCH_ADDR + (tslot_idx << 7);
        uint8_t *tx_scratch = (uint8_t *)(uintptr_t)tx_scratch_addr;
        uint32_t cur_pf_done_seq = g_dma2_submitted;

        set_phase(SDI1_PHASE_DMA);
        if (dmode == SDI1_DMA2_MODE_SYNC) {
            if (dma2_xfer(dl_ddr, tx_scratch_addr + 58U, hdr_fetch, DMA2_TAG_PF_BASE) != 0) {
                ctrl->fw_dma_err_count++;
                dl_account_consumed(ctrl, 1U);
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, 0U, 0xFFFFFFFFU, 0U);
                goto dl_frame_done;
            }
        } else if (dmode == SDI1_DMA2_MODE_ASYNC) {
            uint32_t cur_hdr_seq = async_hdr_seq;
            cur_pf_done_seq = cur_hdr_seq;
            if (i + 1U < count) {
                uint32_t nslot_idx = (i + 1U) & 7U;
                if (slot_busy_seq[nslot_idx] != 0U) dma2_wait_seq(slot_busy_seq[nslot_idx]);
                uint32_t s1 = (first_slot + i + 1U) & SDI1_DL_SLOT_MASK;
                uint32_t l1 = (uint32_t)ctrl->dl_slot_lens[s1];
                uint32_t h1 = (l1 < 64U) ? l1 : 64U;
                async_hdr_seq = dma2_submit_async(SDI1_DL_RX_POOL_BASE + s1 * SDI1_DL_SLOT_BYTES,
                                                  SDI1_DLM_TX_SCRATCH_ADDR + (nslot_idx << 7) + 58U, h1,
                                                  DMA2_TAG_PF_BASE + nslot_idx);
            }
            if (!g_dw_dma2_enabled || (i + 1U >= count)) {
                dma2_wait_seq(cur_hdr_seq);
            }
            if (dma2_consume_tag_err(DMA2_TAG_PF_BASE + (i & 7U)) != 0) {
                ctrl->fw_dma_err_count++;
                dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, cur_hdr_seq, 1U);
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, 0U, 0xFFFFFFFFU, 0U);
                goto dl_frame_done;
            }
        } else {
            /* HW-SG mode: 4-bank x 2-frame ping-pong; queue next bank prefetch BEFORE waiting on current */
            if ((i & 1U) == 0U) {
                uint32_t cur_pf = sg_pf_seq;
                cur_pf_done_seq = cur_pf;
                if (i + 2U < count) {
                    uint32_t nb = (sg_bank + 1U) & 3U;
                    if (sg_bank_seq[nb] != 0U) dma2_wait_seq(sg_bank_seq[nb]);
                    uint32_t ngrp = count - (i + 2U);
                    if (ngrp > 2U) ngrp = 2U;
                    if (__builtin_expect(g_dw_dma2_enabled != 0U && ctrl->inject_dma2_err_nth == 0U, 0)) {
                        sg_pf_seq = dw_dma2_submit_pf_sg(ctrl, first_slot + i + 2U, ngrp, nb);
                    } else {
                        sdi1_dma2_sg_desc_t *hdesc = sg_pf_banks[nb];
                        for (uint32_t g = 0U; g < ngrp; ++g) {
                            uint32_t sg_sl = (first_slot + i + 2U + g) & SDI1_DL_SLOT_MASK;
                            uint32_t sg_l  = (uint32_t)ctrl->dl_slot_lens[sg_sl];
                            uint32_t sg_h  = (sg_l < 64U) ? sg_l : 64U;
                            uint32_t d_addr = SDI1_DLM_TX_SCRATCH_ADDR + (((nb << 1) | g) << 7) + 58U;
                            hdesc[g].src_addr   = SDI1_DL_RX_POOL_BASE + sg_sl * SDI1_DL_SLOT_BYTES;
                            hdesc[g].dst_addr   = dma2_maybe_inject_err(ctrl, d_addr);
                            hdesc[g].length     = sg_h;
                            hdesc[g].client_idx = DMA2_TAG_PF_BASE + ((nb << 1) | g);
                        }
                        sg_pf_seq = dma2_submit_sg_async((uint32_t)(uintptr_t)hdesc, ngrp, DMA2_TAG_PF_BASE);
                    }
                }
                dma2_wait_seq(cur_pf);
            }
            if (dma2_consume_tag_err(DMA2_TAG_PF_BASE + tslot_idx) != 0) {
                ctrl->fw_dma_err_count++;
                hw_sg_pending_cons++;
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, 0U, 0xFFFFFFFFU, 0U);
                goto dl_frame_done;
            }
        }

        set_phase(SDI1_PHASE_NAT);
        uint8_t *l3 = tx_scratch + 58U;
        uint32_t act = SDI1_ACT_PUNT_HEADER;
        uint32_t dma1_kicks = 0U;
        uint32_t lan_ip = 0U;
        uint16_t lan_port = 0U;
        uint8_t  client_idx = 0U;
        uint8_t  stg_client_gen  = 0U;
        uint16_t stg_entry_idx   = 0xFFFFU;
        uint32_t stg_remote_ip   = 0U;
        uint32_t stg_static_gen  = 0U;
        uint16_t stg_remote_port = 0U;
        uint16_t stg_wan_port    = 0U;
        uint8_t  stg_nat_proto   = 0U;
        uint8_t  stg_port_gen    = 0U;
        uint8_t  stg_is_static   = 0U;
        uint32_t ip_tot_len = 0U;
        uint32_t cached_cl_w2 = 0U;

        if (l3_len >= 20U && hdr_fetch >= 20U && (l3[0] >> 4) == 4U) {
            uint32_t ihl = (uint32_t)(l3[0] & 0x0FU) * 4U;
            uint16_t ttl_proto_le = *(const u16_alias_t *)(l3 + 8U);
            uint8_t ttl = (uint8_t)(ttl_proto_le & 0xFFU);
            uint8_t ip_proto = (uint8_t)(ttl_proto_le >> 8);
            uint16_t frag = rd_be16_a2(l3 + 6U);
            ip_tot_len = rd_be16_a2(l3 + 2U);
            uint32_t dst_ip = rd_be32_a2(l3 + 16U);

            if (ihl < 20U || ihl > ip_tot_len || ip_tot_len > l3_len || (frag & 0x3FFFU) != 0U) {
                act = SDI1_ACT_PUNT_HEADER;
            } else if (ttl <= 1U) {
                act = SDI1_ACT_PUNT_TTL;
            } else if (dst_ip != ctrl->wan_ip) {
                act = SDI1_ACT_PUNT_HEADER;
            } else if (ip_proto == 6U || ip_proto == 17U) {
                int l4_ok = 0;
                if (ip_proto == 6U) {
                    if (ihl + 20U <= ip_tot_len && ihl + 20U <= hdr_fetch) {
                        uint32_t tcp_doff = (uint32_t)(l3[ihl + 12U] >> 4) * 4U;
                        if (tcp_doff < 20U || ihl + tcp_doff > ip_tot_len) {
                            act = SDI1_ACT_PUNT_HEADER;
                        } else if ((l3[ihl + 13U] & 0x07U) != 0U) {
                            act = SDI1_ACT_PUNT_TCP_CTRL;
                        } else {
                            l4_ok = 1;
                        }
                    }
                } else {
                    if (ihl + 8U <= ip_tot_len && ihl + 8U <= hdr_fetch) {
                        uint16_t ulen = rd_be16_a2(l3 + ihl + 4U);
                        if (ulen < 8U || (uint32_t)ulen != (ip_tot_len - ihl)) {
                            act = SDI1_ACT_PUNT_HEADER;
                        } else {
                            l4_ok = 1;
                        }
                    }
                }

                if (l4_ok) {
                    uint8_t nat_proto = (ip_proto == 6U) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
                    uint32_t src_ip   = rd_be32_a2(l3 + 12U);
                    uint16_t src_port = rd_be16_a2(l3 + ihl);
                    uint16_t dst_port = rd_be16_a2(l3 + ihl + 2U);

                    if (__builtin_expect(ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod, 0)) {
                        drain_ctrl_inv_ring(ctrl, cache, sc);
                    }
                    int static_hit = 0;
                    if (sc->count > 0U) {
                        uint8_t b = (uint8_t)((dst_port ^ (dst_port >> 8)) & 0xFFU);
                        if ((sc->port_mask[b >> 5] & (1U << (b & 31U))) != 0U) {
                            for (uint32_t si = 0; si < sc->count; ++si) {
                                if ((sc->flags[si] & 1U) && sc->wan_port[si] == dst_port && sc->proto[si] == nat_proto) {
                                    client_idx = sc->client_idx[si];
                                    const volatile nat_client_entry_t *cl_chk = &clients[client_idx & 0x0FU];
                                    uint32_t cl_w2 = ((const volatile uint32_t *)(const volatile void *)cl_chk)[2];
                                    if (((cl_w2 >> 24) & 1U) == 0U || ((cl_w2 >> 16) & 0xFFU) != sc->client_gen[si]) {
                                        act = SDI1_ACT_PUNT_CLIENT_GEN;
                                    } else {
                                        cached_cl_w2   = cl_w2;
                                        lan_ip         = cl_chk->lan_ip;
                                        lan_port       = sc->lan_port[si];
                                        stg_client_gen = sc->client_gen[si];
                                        stg_entry_idx  = 0xFFFFU;
                                        stg_wan_port   = dst_port;
                                        stg_nat_proto  = nat_proto;
                                        stg_static_gen = sc->cached_gen;
                                        stg_is_static  = 1U;
                                        act            = SDI1_ACT_DL_STATIC_HIT;
                                    }
                                    static_hit = 1;
                                    break;
                                }
                            }
                        }
                    }

                    if (!static_hit) {
                        if (dst_port < NAT_WAN_PORT_BASE) {
                            act = SDI1_ACT_PUNT_PORT_RANGE;
                        } else {
                            uint16_t idx = 0U;
                            uint8_t  pgen = 0U;
                            nat_decode_wan_port(dst_port, &idx, &pgen);
                            nat_hot_entry_t entry;
                            const nat_hot_entry_t *ep = (const nat_hot_entry_t *)0;
                            int active_e = (__builtin_expect(g_dl_miss_active_cnt != 0U, 0))
                                         ? cmdq_find_active_eslot_for_idx(idx) : -1;
                            if (__builtin_expect(active_e < 0, 1)) {
                                ep = sw_cache_lookup_ptr(cache, idx);
                            }
                            int from_cache = (ep != (const nat_hot_entry_t *)0);
                            if (__builtin_expect(!from_cache, 0)) {
                                if (g_cmdq_enabled) {
                                    uint32_t save_hdr = ihl + ((ip_proto == 6U) ? 20U : 8U);
                                    if (save_hdr > hdr_fetch) save_hdr = hdr_fetch;
                                    int did_drain = 0;
                                    int cid = -1;
                                    if (__builtin_expect(g_dl_miss_active_cnt >= SDI1_DL_CTX_COUNT || g_dl_deferred_cons >= 64U, 0)) {
                                        did_drain = 1;
                                        active_e = cmdq_park_drain_slow(
                                            ctrl, cache, sc, pool, ul_st, dtd_slot_cursor, dtd_submitted,
                                            &usb_b, &sdio_b, &l3_b, dmode, sg_banks, sg_bank,
                                            &sg_cnt, sg_bank_seq, dl_cons_q, &dl_cons_head, &dl_cons_tail,
                                            &hw_sg_pending_cons, batch_id, idx, l3, save_hdr, &cid);
                                    } else {
                                        cid = cmdq_alloc_ctx();
                                    }
                                    int park_rc = 0;
                                    if (cid >= 0) {
                                        sdi1_dl_miss_ctx_t *mc = &dl_ctx_pool()[cid];
                                        mc->fid        = fid;
                                        mc->batch_id   = batch_id;
                                        mc->dl_ddr     = dl_ddr;
                                        mc->now_tick   = now_tick;
                                        mc->src_ip     = src_ip;
                                        mc->dst_ip     = dst_ip;
                                        mc->l3_len     = l3_len;
                                        mc->ip_tot_len = ip_tot_len;
                                        mc->entry_idx  = idx;
                                        mc->src_port   = src_port;
                                        mc->dst_port   = dst_port;
                                        mc->slot       = (uint16_t)slot;
                                        mc->hdr_fetch  = (uint8_t)save_hdr;
                                        mc->ihl        = (uint8_t)ihl;
                                        mc->ip_proto   = ip_proto;
                                        mc->nat_proto  = nat_proto;
                                        mc->ttl        = ttl;
                                        mc->pgen       = pgen;
                                        if (!did_drain) {
                                            cmdq_copy_hdr_a2(mc->hdr_copy, l3, save_hdr);
                                        }
                                        if (cmdq_park_finish(ctrl, mc, (uint32_t)cid, active_e)) {
                                            park_rc = did_drain ? 2 : 1;
                                        }
                                    }
                                    if (park_rc != 0) {
                                        if (park_rc == 2) {
                                            /* Nested drain reused DLM TX scratch slots 0..7 and waited
                                             * all prior DMA2 ops. Reset busy seqs and re-prefetch any
                                             * future slots from the still-pinned DL RX pool. */
                                            for (uint32_t si = 0U; si < 8U; ++si) slot_busy_seq[si] = 0U;
                                            for (uint32_t bi = 0U; bi < 4U; ++bi) sg_bank_seq[bi] = 0U;
                                            if (dmode == SDI1_DMA2_MODE_ASYNC && (i + 1U) < count) {
                                                uint32_t nslot_idx = (i + 1U) & 7U;
                                                uint32_t s1 = (first_slot + i + 1U) & SDI1_DL_SLOT_MASK;
                                                uint32_t l1 = (uint32_t)ctrl->dl_slot_lens[s1];
                                                uint32_t h1 = (l1 < 64U) ? l1 : 64U;
                                                set_phase(SDI1_PHASE_DMA);
                                                async_hdr_seq = dma2_submit_async(
                                                    SDI1_DL_RX_POOL_BASE + s1 * SDI1_DL_SLOT_BYTES,
                                                    SDI1_DLM_TX_SCRATCH_ADDR + (nslot_idx << 7) + 58U, h1,
                                                    DMA2_TAG_PF_BASE + nslot_idx);
                                                set_phase(SDI1_PHASE_SCHED);
                                            } else if (dmode == SDI1_DMA2_MODE_HW_SG) {
                                                set_phase(SDI1_PHASE_DMA);
                                                if ((i & 1U) == 0U && (i + 1U) < count) {
                                                    uint32_t s1 = (first_slot + i + 1U) & SDI1_DL_SLOT_MASK;
                                                    uint32_t l1 = (uint32_t)ctrl->dl_slot_lens[s1];
                                                    uint32_t h1 = (l1 < 64U) ? l1 : 64U;
                                                    uint32_t t1 = (sg_bank << 1) | 1U;
                                                    sdi1_dma2_sg_desc_t *h0 = sg_pf_banks[sg_bank];
                                                    h0[0].src_addr   = SDI1_DL_RX_POOL_BASE + s1 * SDI1_DL_SLOT_BYTES;
                                                    h0[0].dst_addr   = dma2_maybe_inject_err(ctrl, SDI1_DLM_TX_SCRATCH_ADDR + (t1 << 7) + 58U);
                                                    h0[0].length     = h1;
                                                    h0[0].client_idx = DMA2_TAG_PF_BASE + t1;
                                                    uint32_t pf1 = dma2_submit_sg_async((uint32_t)(uintptr_t)h0, 1U, DMA2_TAG_PF_BASE);
                                                    dma2_wait_seq(pf1);
                                                }
                                                uint32_t next_start = ((i & 1U) == 0U) ? (i + 2U) : (i + 1U);
                                                if (next_start < count) {
                                                    uint32_t nb = (sg_bank + 1U) & 3U;
                                                    uint32_t ngrp = count - next_start;
                                                    if (ngrp > 2U) ngrp = 2U;
                                                    sdi1_dma2_sg_desc_t *hdesc = sg_pf_banks[nb];
                                                    for (uint32_t g = 0U; g < ngrp; ++g) {
                                                        uint32_t sg_sl = (first_slot + next_start + g) & SDI1_DL_SLOT_MASK;
                                                        uint32_t sg_l  = (uint32_t)ctrl->dl_slot_lens[sg_sl];
                                                        uint32_t sg_h  = (sg_l < 64U) ? sg_l : 64U;
                                                        uint32_t d_addr = SDI1_DLM_TX_SCRATCH_ADDR + (((nb << 1) | g) << 7) + 58U;
                                                        hdesc[g].src_addr   = SDI1_DL_RX_POOL_BASE + sg_sl * SDI1_DL_SLOT_BYTES;
                                                        hdesc[g].dst_addr   = dma2_maybe_inject_err(ctrl, d_addr);
                                                        hdesc[g].length     = sg_h;
                                                        hdesc[g].client_idx = DMA2_TAG_PF_BASE + ((nb << 1) | g);
                                                    }
                                                    sg_pf_seq = dma2_submit_sg_async((uint32_t)(uintptr_t)hdesc, ngrp, DMA2_TAG_PF_BASE);
                                                }
                                                set_phase(SDI1_PHASE_SCHED);
                                            }
                                        }
                                        goto dl_frame_done;
                                    }
                                }
                                set_phase(SDI1_PHASE_DMA);
                                int err = dma1_read_entry(idx, (uint32_t)(uintptr_t)&entry);
                                set_phase(SDI1_PHASE_NAT);
                                dma1_kicks = 1U;
                                if (err != 0) {
                                    act = SDI1_ACT_DMA_ERR;
                                } else {
                                    sw_cache_insert(cache, idx, now_tick, &entry);
                                }
                                ep = &entry;
                            } else if (__builtin_expect(g_dl_miss_active_cnt != 0U, 0)) {
                                ctrl->fw_cmdq_bypass_hits++;
                            }
                            if (act != SDI1_ACT_DMA_ERR) {
                                uint8_t eproto = (uint8_t)((ep->flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT);
                                if (!(ep->flags & NAT_FLAG_VALID) || eproto != nat_proto ||
                                    ep->remote_ip != src_ip || ep->remote_port != src_port) {
                                    act = SDI1_ACT_PUNT_ENTRY;
                                } else if ((ep->port_gen & 0x3U) != pgen) {
                                    act = SDI1_ACT_PUNT_PORT_GEN;
                                } else {
                                    client_idx = ep->client_idx;
                                    const volatile nat_client_entry_t *cl_chk = &clients[client_idx & 0x0FU];
                                    uint32_t cl_w2 = ((const volatile uint32_t *)(const volatile void *)cl_chk)[2];
                                    if (((cl_w2 >> 24) & 1U) == 0U || ((cl_w2 >> 16) & 0xFFU) != ep->client_gen) {
                                        act = SDI1_ACT_PUNT_CLIENT_GEN;
                                    } else {
                                        cached_cl_w2    = cl_w2;
                                        lan_ip          = cl_chk->lan_ip;
                                        lan_port        = ep->lan_port;
                                        stg_client_gen  = ep->client_gen;
                                        stg_entry_idx   = idx;
                                        stg_remote_ip   = src_ip;
                                        stg_remote_port = src_port;
                                        stg_nat_proto   = nat_proto;
                                        stg_port_gen    = pgen;
                                        stg_is_static   = 0U;
                                        act = from_cache ? SDI1_ACT_DL_CACHE_HIT : SDI1_ACT_DL_DMA_HIT;
                                    }
                                }
                            }
                        }
                    }

                    if (act == SDI1_ACT_DL_CACHE_HIT || act == SDI1_ACT_DL_DMA_HIT || act == SDI1_ACT_DL_STATIC_HIT) {
                        uint16_t old_ip_csum = rd_be16_a2(l3 + 10U);
                        l3[8] = (uint8_t)(ttl - 1U);
                        wr_be32_a2(l3 + 16U, lan_ip);
                        uint32_t ip_delta = ((~dst_ip) >> 16) + ((~dst_ip) & 0xFFFFU) +
                                            (lan_ip >> 16) + (lan_ip & 0xFFFFU);
                        uint32_t s_ip = ((uint32_t)(~old_ip_csum) & 0xFFFFU) + 0xFEFFU + ip_delta;
                        s_ip = (s_ip & 0xFFFFU) + (s_ip >> 16);
                        s_ip = (s_ip & 0xFFFFU) + (s_ip >> 16);
                        wr_be16_a2(l3 + 10U, (uint16_t)(~s_ip));

                        wr_be16_a2(l3 + ihl + 2U, lan_port);
                        if (ip_proto == 6U) {
                            uint16_t old_l4 = rd_be16_a2(l3 + ihl + 16U);
                            uint32_t s_l4 = ((uint32_t)(~old_l4) & 0xFFFFU) + ip_delta +
                                            ((uint32_t)(~dst_port) & 0xFFFFU) + (uint32_t)lan_port;
                            s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                            s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                            wr_be16_a2(l3 + ihl + 16U, (uint16_t)(~s_l4));
                        } else {
                            uint16_t old_l4 = rd_be16_a2(l3 + ihl + 6U);
                            if (old_l4 != 0U) {
                                uint32_t s_l4 = ((uint32_t)(~old_l4) & 0xFFFFU) + ip_delta +
                                                ((uint32_t)(~dst_port) & 0xFFFFU) + (uint32_t)lan_port;
                                s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                                s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                                uint16_t nc = (uint16_t)(~s_l4);
                                wr_be16_a2(l3 + ihl + 6U, (nc == 0U) ? 0xFFFFU : nc);
                            }
                        }
                    }
                }
            }
        }

        if (act != SDI1_ACT_DL_CACHE_HIT && act != SDI1_ACT_DL_DMA_HIT && act != SDI1_ACT_DL_STATIC_HIT) {
            if (sdi1_is_punt_action(act)) {
                sdi1_push_punt(ctrl, fid, 1U, act, l3_len, dl_ddr,
                               0xFFFFFFFFU, slot, ctrl->dl_slot_gen[slot]);
            }
            if (dmode == SDI1_DMA2_MODE_SYNC) {
                dl_account_consumed(ctrl, 1U);
            } else if (dmode == SDI1_DMA2_MODE_ASYNC) {
                dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, cur_pf_done_seq, 1U);
            } else {
                hw_sg_pending_cons++;
            }
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, act, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, 0U);
            goto dl_frame_done;
        }

        set_phase(SDI1_PHASE_ENCAP);
        const volatile nat_client_entry_t *cl = &clients[client_idx & 0x0FU];
        uint32_t dst_port_id = (uint32_t)cl->dst_port;

        if (dst_port_id == DP_PORT_WIFI_SDIO) {
            /* Revised AIC SDIO ADMA TX layout: [SDIO 4B | Zero 4B | HostDesc 28B | L3 | pad4] */
            uint32_t raw_len    = 36U + l3_len;
            uint32_t member_len = align4(raw_len);
            uint32_t p4         = member_len - raw_len;
            uint32_t env_len    = member_len - 4U;

            /* Enforce real usable TX credits (init + returned - spent - reserved) */
            uint32_t usable_c = sdio_usable_credits(ctrl, pool);
            if (__builtin_expect(sdio_b.has_slot && sdio_b.fwd_cnt > 0U &&
                (align512(sdio_b.tx_off + member_len) > SDI1_AGG_SLOT_BYTES ||
                 (sdio_b.segs + 2U + 1U) > sdio_max_d ||
                 sdio_b.fwd_cnt >= sdio_max_f ||
                 sdio_b.fwd_cnt >= usable_c), 0)) {
                if (dmode == SDI1_DMA2_MODE_HW_SG && sg_cnt > 0U) {
                    sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], sg_cnt, DMA2_TAG_SDIO_TX);
                    dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, sg_bank_seq[sg_bank], hw_sg_pending_cons);
                    hw_sg_pending_cons = 0U;
                    sg_cnt = 0U;
                }
                finalize_sdio_tx(ctrl, &sdio_b, batch_id, pool);
                dl_drain_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail);
                ctrl->fw_sdio_tx_splits++;
                usable_c = sdio_usable_credits(ctrl, pool);
                set_phase(SDI1_PHASE_ENCAP);
            }

            /* Non-blocking per-frame SDIO WAIT staging:
             * If older SDIO frames are waiting, OR credits are exhausted, OR no TX slot is free,
             * stage ONLY this SDIO frame into HyperRAM SDI1_SDIO_WAIT_POOL_BASE, release its DL RX
             * slot immediately, and continue processing remaining frames (e.g. USB) in this batch! */
            uint32_t sdio_blocked = (g_sdio_wait_head != g_sdio_wait_tail) ||
                                    (usable_c <= sdio_b.fwd_cnt);
            if (__builtin_expect(sdio_blocked, 0)) {
                if (sdio_b.has_slot && sdio_b.fwd_cnt > 0U) {
                    if (dmode == SDI1_DMA2_MODE_HW_SG && sg_cnt > 0U) {
                        sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], sg_cnt, DMA2_TAG_SDIO_TX);
                        dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, sg_bank_seq[sg_bank], hw_sg_pending_cons);
                        hw_sg_pending_cons = 0U;
                        sg_cnt = 0U;
                    }
                    finalize_sdio_tx(ctrl, &sdio_b, batch_id, pool);
                    ctrl->fw_sdio_tx_splits++;
                    usable_c = sdio_usable_credits(ctrl, pool);
                }
                if (usable_c <= sdio_b.fwd_cnt) ctrl->fw_sdio_credit_stalls++;

                /* If bounded 64-slot SDIO wait pool is full, drain at least 1 credit before staging */
                if ((uint32_t)(g_sdio_wait_tail - g_sdio_wait_head) >= SDI1_SDIO_WAIT_SLOT_COUNT) {
                    if (dmode == SDI1_DMA2_MODE_HW_SG && sg_cnt > 0U) {
                        sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], sg_cnt, 0U);
                        dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, sg_bank_seq[sg_bank], hw_sg_pending_cons);
                        hw_sg_pending_cons = 0U;
                        sg_cnt = 0U;
                    }
                    if (dmode != SDI1_DMA2_MODE_SYNC) {
                        dma2_wait_all();
                        sdio_wait_reap_all_staging(ctrl);
                        dl_drain_all_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail);
                    }
                    set_phase(SDI1_PHASE_CREDIT_WAIT);
                    while (sdio_usable_credits(ctrl, pool) == 0U && !ctrl->shutdown) {
                        if (__builtin_expect(ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod, 0)) {
                            drain_ctrl_inv_ring(ctrl, cache, sc);
                        }
                        if (drain_ul_step_if_ready(ctrl, ul_st, cache, dtd_slot_cursor, dtd_submitted)) {
                            continue;
                        }
                        g_n22_sched.fsm_yields++;
                        fw_wait_sdio_credit(ctrl, pool->sdio_credits_spent);
                    }
                    drain_sdio_wait_q(ctrl, cache, sc, pool);
                    set_phase(SDI1_PHASE_ENCAP);
                }

                if ((uint32_t)(g_sdio_wait_tail - g_sdio_wait_head) < SDI1_SDIO_WAIT_SLOT_COUNT) {
                    uint32_t wslot = g_sdio_wait_tail & SDI1_SDIO_WAIT_SLOT_MASK;
                    uint32_t wait_ddr = SDI1_SDIO_WAIT_POOL_BASE + wslot * SDI1_SDIO_WAIT_SLOT_BYTES;
                    uint8_t  stage_tag = (uint8_t)(DMA2_TAG_SDIO_STAGE_BASE + (wslot & 7U));
                    set_phase(SDI1_PHASE_DMA);
                    if (g_sdio_wait_copying_cnt != 0U) {
                        /* Reap any prior in-flight staging frame sharing this tag before reusing it */
                        sdio_wait_reap_tag(ctrl, stage_tag);
                    }
                    int werr = 0;
                    uint32_t stage_seq = 0U;
                    uint8_t  stage_st  = SDIO_WAIT_STATE_READY;
                    if (dmode == SDI1_DMA2_MODE_SYNC) {
                        werr = dma2_xfer(tx_scratch_addr + 58U, wait_ddr, hdr_fetch, stage_tag);
                        if (werr == 0 && l3_len > hdr_fetch) {
                            werr = dma2_xfer(dl_ddr + hdr_fetch, wait_ddr + hdr_fetch, l3_len - hdr_fetch, stage_tag);
                        }
                        dl_account_consumed(ctrl, 1U);
                    } else if (dmode == SDI1_DMA2_MODE_ASYNC) {
                        uint32_t sq = dma2_submit_async(tx_scratch_addr + 58U, wait_ddr, hdr_fetch, stage_tag);
                        slot_busy_seq[tslot_idx] = sq;
                        stage_seq = sq;
                        uint32_t dl_done_seq = cur_pf_done_seq;
                        if (l3_len > hdr_fetch) {
                            dl_done_seq = dma2_submit_async(dl_ddr + hdr_fetch, wait_ddr + hdr_fetch, l3_len - hdr_fetch, stage_tag);
                            stage_seq = dl_done_seq;
                        }
                        stage_st = SDIO_WAIT_STATE_COPYING;
                        dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, dl_done_seq, 1U);
                    } else {
                        sdi1_dma2_sg_desc_t *sd = sg_banks[sg_bank];
                        sd[sg_cnt].src_addr   = tx_scratch_addr + 58U;
                        sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, wait_ddr);
                        sd[sg_cnt].length     = hdr_fetch;
                        sd[sg_cnt].client_idx = stage_tag;
                        sg_cnt++;
                        if (l3_len > hdr_fetch) {
                            sd[sg_cnt].src_addr   = dl_ddr + hdr_fetch;
                            sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, wait_ddr + hdr_fetch);
                            sd[sg_cnt].length     = l3_len - hdr_fetch;
                            sd[sg_cnt].client_idx = stage_tag;
                            sg_cnt++;
                        }
                        stage_st = SDIO_WAIT_STATE_COPYING;
                        hw_sg_pending_cons++;
                    }
                    if (werr != 0) {
                        ctrl->fw_dma_err_count++;
                        set_phase(SDI1_PHASE_SCHED);
                        post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_WIFI_SDIO);
                        goto dl_frame_done;
                    }
                    sdio_wait_frame_t *wf = &g_sdio_wait_q[wslot];
                    wf->fid         = fid;
                    wf->batch_id    = batch_id;
                    wf->l3_len      = l3_len;
                    wf->wslot       = wslot;
                    wf->stage_seq   = stage_seq;
                    wf->remote_ip   = stg_remote_ip;
                    wf->static_gen  = stg_static_gen;
                    wf->client_idx  = (uint16_t)client_idx;
                    wf->entry_idx   = stg_entry_idx;
                    wf->remote_port = stg_remote_port;
                    wf->lan_port    = lan_port;
                    wf->wan_port    = stg_wan_port;
                    wf->client_gen  = stg_client_gen;
                    wf->nat_proto   = stg_nat_proto;
                    wf->port_gen    = stg_port_gen;
                    wf->act         = (uint8_t)act;
                    wf->dma1_kicks  = (uint8_t)dma1_kicks;
                    wf->stage_state = stage_st;
                    wf->stage_tag   = stage_tag;
                    wf->is_static   = stg_is_static;
                    wf->inv_dirty   = 0U;
                    g_sdio_wait_tail++;
                    if (stage_st == SDIO_WAIT_STATE_COPYING) {
                        g_sdio_wait_copying_cnt++;
                    }
                    sdio_wait_sync_counters(ctrl);
                    g_n22_sched.fsm_yields++;
                    if (usable_c <= sdio_b.fwd_cnt) {
                        set_phase(SDI1_PHASE_CREDIT_WAIT);
                    }
                    set_phase(SDI1_PHASE_SCHED);
                    goto dl_frame_done;
                }
            }

            if (!sdio_b.has_slot) {
                tx_builder_init(ctrl, &sdio_b, pool, pool->hostid_cursor);
                set_phase(SDI1_PHASE_ENCAP);
            }

            /* Assemble 36 B SDIO ADMA prefix + 28 B HostDesc at tx_scratch + 22 (strictly aligned halfword/word stores) */
            uint8_t e0 = (uint8_t)(env_len & 0xFFU);
            uint8_t e1 = (uint8_t)((env_len >> 8) & 0x0FU);
            uint8_t e2 = 0x01U;
            uint8_t e3 = (ctrl->sdio_chip_profile == SDI1_CHIP_D40L_ADMA) ? crc8_poly07_3b(e0, e1, e2) : 0x00U;
            uint32_t hid = pool->hostid_cursor;
            const volatile uint32_t *cl_w = (const volatile uint32_t *)(const volatile void *)cl;
            uint32_t mac03 = cl_w[1];
            uint32_t mac45 = cached_cl_w2 & 0xFFFFU;
            *(u16_alias_t *)(tx_scratch + 22U) = (uint16_t)e0 | ((uint16_t)e1 << 8);
            *(u32_alias_t *)(tx_scratch + 24U) = (uint32_t)e2 | ((uint32_t)e3 << 8);
            *(u16_alias_t *)(tx_scratch + 28U) = 0U;
            *(u16_alias_t *)(tx_scratch + 30U) = (uint16_t)l3_len;
            *(u16_alias_t *)(tx_scratch + 32U) = 0U;
            *(u16_alias_t *)(tx_scratch + 34U) = (uint16_t)hid;
            *(u16_alias_t *)(tx_scratch + 36U) = (uint16_t)(hid >> 16);
            *(u16_alias_t *)(tx_scratch + 38U) = (uint16_t)mac03;
            *(u32_alias_t *)(tx_scratch + 40U) = (mac03 >> 16) | (mac45 << 16);
            *(u32_alias_t *)(tx_scratch + 44U) = 0x00000002U;
            *(u32_alias_t *)(tx_scratch + 48U) = 0x00080100U;
            *(u32_alias_t *)(tx_scratch + 52U) = ((uint32_t)(uint8_t)(client_idx + 1U) << 24);
            *(u16_alias_t *)(tx_scratch + 56U) = 0U;

            set_phase(SDI1_PHASE_DMA);
            uint32_t cur_ddr = sdio_b.tx_base + sdio_b.tx_off;
            uint32_t seg1_len = 36U + hdr_fetch;
            int derr = 0;
            if (dmode == SDI1_DMA2_MODE_SYNC) {
                derr = dma2_xfer(tx_scratch_addr + 22U, cur_ddr, seg1_len, DMA2_TAG_SDIO_TX);
                if (derr == 0 && l3_len > hdr_fetch) {
                    derr = dma2_xfer(dl_ddr + hdr_fetch, cur_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_SDIO_TX);
                }
                if (derr == 0 && p4 > 0U) {
                    derr = dma2_xfer(SDI1_DLM_ZERO_PAD_ADDR, cur_ddr + raw_len, p4, DMA2_TAG_SDIO_TX);
                }
                dl_account_consumed(ctrl, 1U);
            } else if (dmode == SDI1_DMA2_MODE_ASYNC) {
                uint32_t dl_done_seq;
                if (__builtin_expect(g_dw_dma2_enabled != 0U && ctrl->inject_dma2_err_nth == 0U, 0)) {
                    if (p4 > 0U) *(volatile uint32_t *)(uintptr_t)(cur_ddr + member_len - 4U) = 0U;
                    slot_busy_seq[tslot_idx] = dw_dma2_submit_sdio_tx3(
                        ctrl,
                        tx_scratch_addr + 22U, cur_ddr, seg1_len,
                        dl_ddr + hdr_fetch, (l3_len > hdr_fetch) ? (l3_len - hdr_fetch) : 0U);
                    dl_done_seq = (l3_len > hdr_fetch) ? g_dw.last_dl_seq : cur_pf_done_seq;
                } else {
                    uint32_t sq = dma2_submit_async(tx_scratch_addr + 22U, cur_ddr, seg1_len, DMA2_TAG_SDIO_TX);
                    slot_busy_seq[tslot_idx] = sq;
                    dl_done_seq = cur_pf_done_seq;
                    if (l3_len > hdr_fetch) {
                        dl_done_seq = dma2_submit_async(dl_ddr + hdr_fetch, cur_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_SDIO_TX);
                    }
                    if (p4 > 0U) {
                        dma2_submit_async(SDI1_DLM_ZERO_PAD_ADDR, cur_ddr + raw_len, p4, DMA2_TAG_SDIO_TX);
                    }
                }
                dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, dl_done_seq, 1U);
            } else {
                sdi1_dma2_sg_desc_t *sd = sg_banks[sg_bank];
                sd[sg_cnt].src_addr   = tx_scratch_addr + 22U;
                sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, cur_ddr);
                sd[sg_cnt].length     = seg1_len;
                sd[sg_cnt].client_idx = DMA2_TAG_SDIO_TX;
                sg_cnt++;
                if (l3_len > hdr_fetch) {
                    sd[sg_cnt].src_addr   = dl_ddr + hdr_fetch;
                    sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, cur_ddr + seg1_len);
                    sd[sg_cnt].length     = l3_len - hdr_fetch;
                    sd[sg_cnt].client_idx = DMA2_TAG_SDIO_TX;
                    sg_cnt++;
                }
                if (p4 > 0U) {
                    if (__builtin_expect(g_dw_dma2_enabled != 0U && ctrl->inject_dma2_err_nth == 0U, 0)) {
                        *(volatile uint32_t *)(uintptr_t)(cur_ddr + member_len - 4U) = 0U;
                    } else {
                        sd[sg_cnt].src_addr   = SDI1_DLM_ZERO_PAD_ADDR;
                        sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, cur_ddr + raw_len);
                        sd[sg_cnt].length     = p4;
                        sd[sg_cnt].client_idx = DMA2_TAG_SDIO_TX;
                        sg_cnt++;
                    }
                }
                hw_sg_pending_cons++;
            }
            if (derr != 0) {
                ctrl->fw_dma_err_count++;
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, dst_port_id);
                goto dl_frame_done;
            }
            if (sdio_b.fwd_cnt == 0U) sdio_b.first_hostid = hid;
            pool->hostid_cursor = hid + 1U;
            sdio_b.tx_off    += member_len;
            sdio_b.segs      += 2U; /* 2 ADMA SG descriptors per frame */
            sdio_b.pad_bytes += p4;
            sdio_b.fwd_cnt   += 1U;
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, act, l3_len, cur_ddr, dma1_kicks, sdio_b.req_id, DP_PORT_WIFI_SDIO);

        } else if (dst_port_id == DP_PORT_USB_RNDIS) {
            /* USB RNDIS TX SG: 44 B RNDIS + 14 B Eth + L3 (8 B inter-frame align) */
            uint32_t eth_len = 14U + l3_len;
            uint32_t base_m  = 44U + eth_len;
            if (!usb_b.has_slot) {
                tx_builder_init(ctrl, &usb_b, pool, 0U);
                set_phase(SDI1_PHASE_ENCAP);
            }
            uint32_t pad_before = (usb_b.prev_hdr_ddr != 0U) ? usb_b.prev_pad : 0U;
            uint32_t projected  = usb_b.tx_off + pad_before + base_m;
            uint32_t term_extra = (ctrl->usb_term_policy && (projected & 511U) == 0U) ? 1U : 0U;
            if (usb_b.fwd_cnt > 0U && (projected + term_extra) > SDI1_AGG_SLOT_BYTES) {
                if (dmode == SDI1_DMA2_MODE_HW_SG && sg_cnt > 0U) {
                    sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], sg_cnt, DMA2_TAG_USB_TX);
                    dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, sg_bank_seq[sg_bank], hw_sg_pending_cons);
                    hw_sg_pending_cons = 0U;
                    sg_cnt = 0U;
                }
                finalize_usb_tx(ctrl, &usb_b, batch_id, pool);
                dl_drain_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail);
                ctrl->fw_usb_tx_splits++;
                tx_builder_init(ctrl, &usb_b, pool, 0U);
                pad_before = 0U;
                set_phase(SDI1_PHASE_ENCAP);
            }

            uint32_t aligned     = align8(base_m);
            uint32_t cur_pad     = aligned - base_m;
            uint32_t cur_hdr_ddr = usb_b.tx_base + usb_b.tx_off + pad_before;

            u32_alias_t *hdr32 = (u32_alias_t *)tx_scratch;
            hdr32[0] = 1U; hdr32[1] = base_m; hdr32[2] = 36U; hdr32[3] = eth_len;
            hdr32[4] = 0U; hdr32[5] = 0U;     hdr32[6] = 0U;  hdr32[7] = 0U;
            hdr32[8] = 0U; hdr32[9] = 0U;     hdr32[10] = 0U;

            volatile uint8_t *vtx = (volatile uint8_t *)tx_scratch;
            vtx[44U] = cl->lan_mac[0]; vtx[45U] = cl->lan_mac[1];
            vtx[46U] = cl->lan_mac[2]; vtx[47U] = cl->lan_mac[3];
            vtx[48U] = cl->lan_mac[4]; vtx[49U] = cl->lan_mac[5];
            vtx[50U] = 0x02U; vtx[51U] = 0x00U; vtx[52U] = 0x00U;
            vtx[53U] = 0x00U; vtx[54U] = 0x00U; vtx[55U] = 0x01U;
            vtx[56U] = 0x08U; vtx[57U] = 0x00U;

            set_phase(SDI1_PHASE_DMA);
            uint32_t seg1_len = 58U + hdr_fetch;
            uint32_t segs_add = 1U;
            int derr = 0;
            if (dmode == SDI1_DMA2_MODE_SYNC) {
                derr = dma2_xfer(tx_scratch_addr, cur_hdr_ddr, seg1_len, DMA2_TAG_USB_TX);
                if (derr == 0 && l3_len > hdr_fetch) {
                    derr = dma2_xfer(dl_ddr + hdr_fetch, cur_hdr_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_USB_TX);
                    segs_add += 1U;
                }
                dl_account_consumed(ctrl, 1U);
                if (derr != 0) {
                    ctrl->fw_dma_err_count++;
                    set_phase(SDI1_PHASE_SCHED);
                    post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, dst_port_id);
                    goto dl_frame_done;
                }
                if (usb_b.prev_hdr_ddr != 0U && pad_before > 0U) {
                    if (dma2_xfer(SDI1_DLM_ZERO_PAD_ADDR, usb_b.tx_base + usb_b.tx_off, pad_before, DMA2_TAG_USB_TX) != 0) {
                        ctrl->fw_dma_err_count++;
                        set_phase(SDI1_PHASE_SCHED);
                        post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, dst_port_id);
                        goto dl_frame_done;
                    }
                    wr_le32(rx_scratch, usb_b.prev_base_m + pad_before);
                    if (dma2_xfer(SDI1_DLM_RX_SCRATCH_ADDR, usb_b.prev_hdr_ddr + 4U, 4U, DMA2_TAG_USB_TX) != 0) {
                        ctrl->fw_dma_err_count++;
                        set_phase(SDI1_PHASE_SCHED);
                        post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, dst_port_id);
                        goto dl_frame_done;
                    }
                    usb_b.pad_bytes += pad_before;
                    segs_add += 1U;
                }
            } else if (dmode == SDI1_DMA2_MODE_ASYNC) {
                uint32_t sq = dma2_submit_async(tx_scratch_addr, cur_hdr_ddr, seg1_len, DMA2_TAG_USB_TX);
                uint32_t dl_done_seq = cur_pf_done_seq;
                if (l3_len > hdr_fetch) {
                    dl_done_seq = dma2_submit_async(dl_ddr + hdr_fetch, cur_hdr_ddr + seg1_len, l3_len - hdr_fetch, DMA2_TAG_USB_TX);
                    segs_add += 1U;
                }
                if (usb_b.prev_hdr_ddr != 0U && pad_before > 0U) {
                    dma2_submit_async(SDI1_DLM_ZERO_PAD_ADDR, usb_b.tx_base + usb_b.tx_off, pad_before, DMA2_TAG_USB_TX);
                    wr_le32(tx_scratch + 124U, usb_b.prev_base_m + pad_before);
                    sq = dma2_submit_async(tx_scratch_addr + 124U, usb_b.prev_hdr_ddr + 4U, 4U, DMA2_TAG_USB_TX);
                    usb_b.pad_bytes += pad_before;
                    segs_add += 1U;
                }
                slot_busy_seq[tslot_idx] = sq;
                dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, dl_done_seq, 1U);
            } else {
                sdi1_dma2_sg_desc_t *sd = sg_banks[sg_bank];
                sd[sg_cnt].src_addr   = tx_scratch_addr;
                sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, cur_hdr_ddr);
                sd[sg_cnt].length     = seg1_len;
                sd[sg_cnt].client_idx = DMA2_TAG_USB_TX;
                sg_cnt++;
                if (l3_len > hdr_fetch) {
                    sd[sg_cnt].src_addr   = dl_ddr + hdr_fetch;
                    sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, cur_hdr_ddr + seg1_len);
                    sd[sg_cnt].length     = l3_len - hdr_fetch;
                    sd[sg_cnt].client_idx = DMA2_TAG_USB_TX;
                    sg_cnt++;
                    segs_add += 1U;
                }
                if (usb_b.prev_hdr_ddr != 0U && pad_before > 0U) {
                    sd[sg_cnt].src_addr   = SDI1_DLM_ZERO_PAD_ADDR;
                    sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, usb_b.tx_base + usb_b.tx_off);
                    sd[sg_cnt].length     = pad_before;
                    sd[sg_cnt].client_idx = DMA2_TAG_USB_TX;
                    sg_cnt++;
                    wr_le32(tx_scratch + 124U, usb_b.prev_base_m + pad_before);
                    sd[sg_cnt].src_addr   = tx_scratch_addr + 124U;
                    sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, usb_b.prev_hdr_ddr + 4U);
                    sd[sg_cnt].length     = 4U;
                    sd[sg_cnt].client_idx = DMA2_TAG_USB_TX;
                    sg_cnt++;
                    usb_b.pad_bytes += pad_before;
                    segs_add += 1U;
                }
                hw_sg_pending_cons++;
            }
            usb_b.tx_off       = (cur_hdr_ddr - usb_b.tx_base) + base_m;
            usb_b.segs        += segs_add;
            usb_b.prev_hdr_ddr = cur_hdr_ddr;
            usb_b.prev_base_m  = base_m;
            usb_b.prev_pad     = cur_pad;
            usb_b.fwd_cnt     += 1U;
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, act, l3_len, cur_hdr_ddr, dma1_kicks, usb_b.req_id, DP_PORT_USB_RNDIS);

        } else {
            /* Pure L3 baseline (dst_port == 0) */
            if (!l3_b.has_slot) {
                tx_builder_init(ctrl, &l3_b, pool, 0U);
                set_phase(SDI1_PHASE_ENCAP);
            }
            if (l3_b.fwd_cnt > 0U && (l3_b.tx_off + align4(2U + l3_len)) > SDI1_AGG_SLOT_BYTES) {
                if (dmode == SDI1_DMA2_MODE_HW_SG && sg_cnt > 0U) {
                    sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], sg_cnt, DMA2_TAG_L3_TX);
                    dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, sg_bank_seq[sg_bank], hw_sg_pending_cons);
                    hw_sg_pending_cons = 0U;
                    sg_cnt = 0U;
                }
                finalize_pure_l3_tx(ctrl, &l3_b, batch_id, pool);
                dl_drain_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail);
                tx_builder_init(ctrl, &l3_b, pool, 0U);
                set_phase(SDI1_PHASE_ENCAP);
            }
            uint32_t cur_ddr = l3_b.tx_base + l3_b.tx_off;
            set_phase(SDI1_PHASE_DMA);
            int derr = 0;
            if (dmode == SDI1_DMA2_MODE_SYNC) {
                derr = dma2_xfer(tx_scratch_addr + 58U, cur_ddr, hdr_fetch, DMA2_TAG_L3_TX);
                if (derr == 0 && l3_len > hdr_fetch) {
                    derr = dma2_xfer(dl_ddr + hdr_fetch, cur_ddr + hdr_fetch, l3_len - hdr_fetch, DMA2_TAG_L3_TX);
                }
                dl_account_consumed(ctrl, 1U);
            } else if (dmode == SDI1_DMA2_MODE_ASYNC) {
                uint32_t sq = dma2_submit_async(tx_scratch_addr + 58U, cur_ddr, hdr_fetch, DMA2_TAG_L3_TX);
                slot_busy_seq[tslot_idx] = sq;
                uint32_t dl_done_seq = cur_pf_done_seq;
                if (l3_len > hdr_fetch) {
                    dl_done_seq = dma2_submit_async(dl_ddr + hdr_fetch, cur_ddr + hdr_fetch, l3_len - hdr_fetch, DMA2_TAG_L3_TX);
                }
                dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, dl_done_seq, 1U);
            } else {
                sdi1_dma2_sg_desc_t *sd = sg_banks[sg_bank];
                sd[sg_cnt].src_addr   = tx_scratch_addr + 58U;
                sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, cur_ddr);
                sd[sg_cnt].length     = hdr_fetch;
                sd[sg_cnt].client_idx = DMA2_TAG_L3_TX;
                sg_cnt++;
                if (l3_len > hdr_fetch) {
                    sd[sg_cnt].src_addr   = dl_ddr + hdr_fetch;
                    sd[sg_cnt].dst_addr   = dma2_maybe_inject_err(ctrl, cur_ddr + hdr_fetch);
                    sd[sg_cnt].length     = l3_len - hdr_fetch;
                    sd[sg_cnt].client_idx = DMA2_TAG_L3_TX;
                    sg_cnt++;
                }
                hw_sg_pending_cons++;
            }
            if (derr != 0) {
                ctrl->fw_dma_err_count++;
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_DTD);
                goto dl_frame_done;
            }
            l3_b.tx_off  += align4(l3_len);
            l3_b.segs    += 1U;
            l3_b.fwd_cnt += 1U;
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, 0xFFFFFFFFU, 0U, 1U, act, l3_len, cur_ddr, dma1_kicks, l3_b.req_id, DP_PORT_DTD);
        }

dl_frame_done:
        if (dmode == SDI1_DMA2_MODE_HW_SG && (((i & 1U) == 1U) || (i + 1U == count))) {
            if (sg_cnt > 0U) {
                set_phase(SDI1_PHASE_DMA);
                sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], sg_cnt, 0U);
                dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, sg_bank_seq[sg_bank], hw_sg_pending_cons);
                hw_sg_pending_cons = 0U;
                sg_cnt = 0U;
                set_phase(SDI1_PHASE_SCHED);
            } else if (hw_sg_pending_cons > 0U) {
                dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, g_dma2_submitted, hw_sg_pending_cons);
                hw_sg_pending_cons = 0U;
            }
            sg_bank = (sg_bank + 1U) & 3U;
        }
        if (dmode != SDI1_DMA2_MODE_SYNC && (dl_cons_tail - dl_cons_head) >= 8U) {
            dl_drain_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail);
        }
    }

    if (dmode == SDI1_DMA2_MODE_HW_SG) {
        if (sg_cnt > 0U) {
            set_phase(SDI1_PHASE_DMA);
            sg_bank_seq[sg_bank] = dma2_submit_sg_async((uint32_t)(uintptr_t)sg_banks[sg_bank], sg_cnt, 0U);
            dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, sg_bank_seq[sg_bank], hw_sg_pending_cons);
            hw_sg_pending_cons = 0U;
            sg_cnt = 0U;
            set_phase(SDI1_PHASE_SCHED);
        } else if (hw_sg_pending_cons > 0U) {
            dl_push_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail, g_dma2_submitted, hw_sg_pending_cons);
            hw_sg_pending_cons = 0U;
        }
    }

    if (usb_b.has_slot)  finalize_usb_tx(ctrl, &usb_b, batch_id, pool);
    if (sdio_b.has_slot) finalize_sdio_tx(ctrl, &sdio_b, batch_id, pool);
    if (l3_b.has_slot)   finalize_pure_l3_tx(ctrl, &l3_b, batch_id, pool);

    if (dmode != SDI1_DMA2_MODE_SYNC) {
        dma2_wait_all();
        sdio_wait_reap_all_staging(ctrl);
        dl_drain_all_consumed(ctrl, dl_cons_q, &dl_cons_head, &dl_cons_tail);
    }

    ctrl->dl_batch_cons = ctrl->dl_batch_cons + 1U;
}

/* ==================== UL Aggregate Unwrap + SNAT + DTD ==================== */
struct ul_parser_state_s {
    int      active;
    uint32_t owner_id;
    uint32_t generation;
    uint32_t base_addr;
    uint32_t valid_bytes;
    uint32_t cursor;
    uint32_t first_frame_id;
    uint32_t now_tick;
    uint32_t src_port;
    uint32_t frames_parsed;
    uint32_t msg_count;
    uint32_t pad_bytes;
    uint32_t err_offset;
};

static void ul_process_l3_and_dtd(n22_sdio_ctrl_t *ctrl, ul_parser_state_t *st,
                                  nat_sw_elephant_cache_t *cache, uint32_t *dtd_slot_cursor,
                                  uint32_t *dtd_submitted, uint32_t fid,
                                  uint8_t *l3_ptr, uint32_t l3_in_scratch,
                                  uint32_t l3_ddr_addr, uint32_t l3_avail) {
    set_phase(SDI1_PHASE_NAT);
    uint32_t act = SDI1_ACT_PUNT_HEADER;
    uint32_t dma1_kicks = 0U;
    uint32_t ip_tot_len = 0U;
    uint8_t  client_idx = 0U;

    if (l3_avail >= 20U && l3_in_scratch >= 20U && (l3_ptr[0] >> 4) == 4U) {
        uint32_t ihl      = (uint32_t)(l3_ptr[0] & 0x0FU) * 4U;
        uint8_t  ip_proto = l3_ptr[9];
        uint8_t  ttl      = l3_ptr[8];
        uint16_t frag     = rd_be16(l3_ptr + 6U);
        ip_tot_len        = rd_be16(l3_ptr + 2U);

        if (ihl < 20U || ihl > ip_tot_len || ip_tot_len > l3_avail || (frag & 0x3FFFU) != 0U) {
            act = SDI1_ACT_PUNT_HEADER;
        } else if (ttl <= 1U) {
            act = SDI1_ACT_PUNT_TTL;
        } else if (ip_proto == 6U || ip_proto == 17U) {
            int l4_ok = 0;
            if (ip_proto == 6U) {
                if (ihl + 20U <= ip_tot_len && ihl + 20U <= l3_in_scratch) {
                    uint32_t tcp_doff = (uint32_t)(l3_ptr[ihl + 12U] >> 4) * 4U;
                    if (tcp_doff < 20U || ihl + tcp_doff > ip_tot_len) {
                        act = SDI1_ACT_PUNT_HEADER;
                    } else if ((l3_ptr[ihl + 13U] & 0x07U) != 0U) {
                        act = SDI1_ACT_PUNT_TCP_CTRL;
                    } else {
                        l4_ok = 1;
                    }
                }
            } else {
                if (ihl + 8U <= ip_tot_len && ihl + 8U <= l3_in_scratch) {
                    uint16_t ulen = rd_be16(l3_ptr + ihl + 4U);
                    if (ulen < 8U || (uint32_t)ulen != (ip_tot_len - ihl)) {
                        act = SDI1_ACT_PUNT_HEADER;
                    } else {
                        l4_ok = 1;
                    }
                }
            }

            if (l4_ok) {
                uint8_t  nat_proto = (ip_proto == 6U) ? NAT_PROTO_TCP : NAT_PROTO_UDP;
                uint32_t src_ip    = rd_be32(l3_ptr + 12U);
                uint32_t dst_ip    = rd_be32(l3_ptr + 16U);
                uint16_t src_port  = rd_be16(l3_ptr + ihl);
                uint16_t dst_port  = rd_be16(l3_ptr + ihl + 2U);

                uint32_t h1 = hash_tuple(src_ip, dst_ip, src_port, dst_port, nat_proto, 2166136261U);
                uint32_t b1 = h1 & 0xFFFU;
                uint16_t tag16 = (uint16_t)((h1 >> 16) ^ (h1 & 0xFFFFU));

                const volatile ul_hash_bucket_t *ul_idx =
                    (const volatile ul_hash_bucket_t *)(uintptr_t)(SRAM_BASE + SRAM_UL_IDX_OFFSET);
                const volatile nat_client_entry_t *clients =
                    (const volatile nat_client_entry_t *)(uintptr_t)(SRAM_BASE + SRAM_CLIENT_OFFSET);

                int matched = 0;
                int is_ovf = 0;
                int from_cache = 0;
                uint16_t match_idx = 0U;
                nat_hot_entry_t entry;
                const nat_hot_entry_t *matched_ep = (const nat_hot_entry_t *)0;
                uint32_t matched_clip = 0U;

                for (uint32_t bi = 0; bi < 2U && !matched; ++bi) {
                    uint32_t b = (bi == 0U)
                               ? b1
                               : (hash_tuple(src_ip, dst_ip, src_port, dst_port, nat_proto, 0x9E3779B9U) & 0xFFFU);
                    for (uint32_t w = 0; w < NAT_UL_BUCKET_WAYS && !matched; ++w) {
                        uint32_t sv = ul_idx[b].way[w];
                        if (!nat_ul_slot_is_valid(sv)) continue;
                        if (nat_ul_slot_tag(sv) != tag16 && !nat_ul_slot_has_overflow(sv)) continue;

                        uint16_t cur_i = nat_ul_slot_idx(sv);
                        uint32_t hops = 0U;
                        while (cur_i != 0xFFFFU && hops < 8U) {
                            const nat_hot_entry_t *ep = sw_cache_lookup_ptr(cache, cur_i);
                            int fc = (ep != (const nat_hot_entry_t *)0);
                            if (!fc) {
                                set_phase(SDI1_PHASE_DMA);
                                int err = dma1_read_entry(cur_i, (uint32_t)(uintptr_t)&entry);
                                set_phase(SDI1_PHASE_NAT);
                                dma1_kicks++;
                                if (err != 0) { act = SDI1_ACT_DMA_ERR; break; }
                                sw_cache_insert(cache, cur_i, st->now_tick, &entry);
                                ep = &entry;
                            }
                            uint8_t epr = (uint8_t)((ep->flags & NAT_FLAG_PROTO_MASK) >> NAT_FLAG_PROTO_SHIFT);
                            if (ep->ul_hash_key == h1 && (ep->flags & NAT_FLAG_VALID) &&
                                epr == nat_proto && ep->remote_ip == dst_ip &&
                                ep->lan_port == src_port && ep->remote_port == dst_port &&
                                clients[ep->client_idx & 0x0FU].lan_ip == src_ip) {
                                uint32_t clip = src_ip;
                                matched = 1;
                                is_ovf = (hops > 0U);
                                from_cache = fc;
                                match_idx = cur_i;
                                client_idx = ep->client_idx;
                                matched_ep = ep;
                                matched_clip = clip;
                                break;
                            }
                            cur_i = ep->next_idx;
                            hops++;
                        }
                    }
                }

                if (matched) {
                    const volatile nat_client_entry_t *cl_chk = &clients[client_idx & 0x0FU];
                    uint32_t cl_w2 = ((const volatile uint32_t *)(const volatile void *)cl_chk)[2];
                    if (((cl_w2 >> 24) & 1U) == 0U || ((cl_w2 >> 16) & 0xFFU) != matched_ep->client_gen || matched_clip != src_ip) {
                        act = SDI1_ACT_PUNT_CLIENT_GEN;
                    } else {
                        uint16_t wan_port = nat_encode_wan_port(match_idx, matched_ep->port_gen);
                        uint32_t wan_ip   = ctrl->wan_ip;

                        uint16_t old_ip_csum = rd_be16(l3_ptr + 10U);
                        l3_ptr[8] = (uint8_t)(ttl - 1U);
                        wr_be32(l3_ptr + 12U, wan_ip);
                        uint32_t ip_delta = ((~src_ip) >> 16) + ((~src_ip) & 0xFFFFU) +
                                            (wan_ip >> 16) + (wan_ip & 0xFFFFU);
                        uint32_t s_ip = ((uint32_t)(~old_ip_csum) & 0xFFFFU) + 0xFEFFU + ip_delta;
                        s_ip = (s_ip & 0xFFFFU) + (s_ip >> 16);
                        s_ip = (s_ip & 0xFFFFU) + (s_ip >> 16);
                        wr_be16(l3_ptr + 10U, (uint16_t)(~s_ip));

                        wr_be16(l3_ptr + ihl, wan_port);
                        if (ip_proto == 6U) {
                            uint16_t old_l4 = rd_be16(l3_ptr + ihl + 16U);
                            uint32_t s_l4 = ((uint32_t)(~old_l4) & 0xFFFFU) + ip_delta +
                                            ((uint32_t)(~src_port) & 0xFFFFU) + (uint32_t)wan_port;
                            s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                            s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                            wr_be16(l3_ptr + ihl + 16U, (uint16_t)(~s_l4));
                        } else {
                            uint16_t old_l4 = rd_be16(l3_ptr + ihl + 6U);
                            if (old_l4 != 0U) {
                                uint32_t s_l4 = ((uint32_t)(~old_l4) & 0xFFFFU) + ip_delta +
                                                ((uint32_t)(~src_port) & 0xFFFFU) + (uint32_t)wan_port;
                                s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                                s_l4 = (s_l4 & 0xFFFFU) + (s_l4 >> 16);
                                uint16_t nc = (uint16_t)(~s_l4);
                                wr_be16(l3_ptr + ihl + 6U, (nc == 0U) ? 0xFFFFU : nc);
                            }
                        }
                        if (is_ovf) act = from_cache ? SDI1_ACT_OVERFLOW_CACHE_HIT : SDI1_ACT_OVERFLOW_DMA_HIT;
                        else        act = from_cache ? SDI1_ACT_CACHE_HIT : SDI1_ACT_DMA_HIT;
                    }
                } else if (act != SDI1_ACT_DMA_ERR) {
                    act = SDI1_ACT_PUNT_INDEX;
                }
            }
        }
    }

    if (act != SDI1_ACT_CACHE_HIT && act != SDI1_ACT_DMA_HIT &&
        act != SDI1_ACT_OVERFLOW_CACHE_HIT && act != SDI1_ACT_OVERFLOW_DMA_HIT) {
        if (sdi1_is_punt_action(act)) {
            uint32_t punt_len = (ip_tot_len >= 20U && ip_tot_len <= l3_avail) ? ip_tot_len : l3_avail;
            sdi1_push_punt(ctrl, fid, 0U, act, punt_len, l3_ddr_addr,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
        }
        set_phase(SDI1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, act, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_DTD);
        return;
    }

    set_phase(SDI1_PHASE_DMA);
    uint32_t dslot   = (*dtd_slot_cursor) & SDI1_UL_DTD_SLOT_MASK;
    uint32_t dst_ddr = SDI1_UL_DTD_POOL_BASE + dslot * SDI1_UL_DTD_SLOT_BYTES;
    uint32_t hdr_copy = (ip_tot_len < l3_in_scratch) ? ip_tot_len : l3_in_scratch;
    int derr = 0;
    if (__builtin_expect(g_dw_dma2_enabled != 0U && ctrl->dma2_mode != SDI1_DMA2_MODE_SYNC && ip_tot_len > hdr_copy, 0)) {
        derr = dw_dma2_xfer2_ul(ctrl,
                                (uint32_t)(uintptr_t)l3_ptr, dma2_maybe_inject_err(ctrl, dst_ddr), hdr_copy,
                                l3_ddr_addr + hdr_copy, dma2_maybe_inject_err(ctrl, dst_ddr + hdr_copy),
                                ip_tot_len - hdr_copy);
    } else if (ctrl->dma2_mode == SDI1_DMA2_MODE_HW_SG && ip_tot_len > hdr_copy) {
        sdi1_dma2_sg_desc_t *ud = (sdi1_dma2_sg_desc_t *)(uintptr_t)SDI1_DLM_SG_DESC_BANK0;
        ud[0].src_addr   = (uint32_t)(uintptr_t)l3_ptr;
        ud[0].dst_addr   = dma2_maybe_inject_err(ctrl, dst_ddr);
        ud[0].length     = hdr_copy;
        ud[0].client_idx = DMA2_TAG_UL;
        ud[1].src_addr   = l3_ddr_addr + hdr_copy;
        ud[1].dst_addr   = dma2_maybe_inject_err(ctrl, dst_ddr + hdr_copy);
        ud[1].length     = ip_tot_len - hdr_copy;
        ud[1].client_idx = DMA2_TAG_UL;
        dma2_submit_sg_async(SDI1_DLM_SG_DESC_BANK0, 2U, DMA2_TAG_UL);
        derr = dma2_fence_tag(DMA2_TAG_UL);
    } else if (ctrl->dma2_mode == SDI1_DMA2_MODE_ASYNC && ip_tot_len > hdr_copy) {
        dma2_submit_async((uint32_t)(uintptr_t)l3_ptr, dst_ddr, hdr_copy, DMA2_TAG_UL);
        dma2_submit_async(l3_ddr_addr + hdr_copy, dst_ddr + hdr_copy, ip_tot_len - hdr_copy, DMA2_TAG_UL);
        derr = dma2_fence_tag(DMA2_TAG_UL);
    } else {
        derr = dma2_xfer((uint32_t)(uintptr_t)l3_ptr, dst_ddr, hdr_copy, DMA2_TAG_UL);
        if (derr == 0 && ip_tot_len > hdr_copy) {
            derr = dma2_xfer(l3_ddr_addr + hdr_copy, dst_ddr + hdr_copy, ip_tot_len - hdr_copy, DMA2_TAG_UL);
        }
    }
    if (derr != 0) {
        ctrl->fw_dma_err_count++;
        set_phase(SDI1_PHASE_SCHED);
        post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_DMA_ERR, 0U, 0U, dma1_kicks, 0xFFFFFFFFU, DP_PORT_DTD);
        return;
    }

    ctrl->dtd_doorbell_pkt_idx = fid;
    __asm__ volatile("" ::: "memory");
    REG32(DTD_BASE + 0x00U) = dst_ddr;
    REG32(DTD_BASE + 0x04U) = ip_tot_len;
    REG32(DTD_BASE + 0x08U) = 0U;
    REG32(DTD_BASE + 0x0CU) = 1U;
    (*dtd_slot_cursor)++;
    (*dtd_submitted)++;

    set_phase(SDI1_PHASE_SCHED);
    post_comp(ctrl, fid, st->owner_id, st->generation, 0U, act, ip_tot_len, dst_ddr, dma1_kicks, 0xFFFFFFFFU, DP_PORT_DTD);
}

static void step_ul_aggregate(n22_sdio_ctrl_t *ctrl, ul_parser_state_t *st,
                              nat_sw_elephant_cache_t *cache, uint32_t *dtd_slot_cursor,
                              uint32_t *dtd_submitted) {
    if (__builtin_expect(!st->active, 0)) return;
    uint8_t *rx_scratch = (uint8_t *)(uintptr_t)SDI1_DLM_RX_SCRATCH_ADDR;
    uint32_t T = st->valid_bytes;
    uint32_t C = st->cursor;
    uint32_t R = (C <= T) ? (T - C) : 0U;

    if (R == 0U) {
        set_phase(SDI1_PHASE_SCHED);
        post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                       st->err_offset, st->msg_count, st->pad_bytes);
        st->active = 0;
        return;
    }

    if (st->src_port == DP_PORT_WIFI_SDIO) {
        /* AIC SDIO RX aggregate unwrap: 60 B data / 4 B msg (7-bit type mask) */
        set_phase(SDI1_PHASE_DMA);
        uint32_t fetch = (R < 160U) ? R : 160U;
        if (dma2_xfer(st->base_addr + C, SDI1_DLM_RX_SCRATCH_ADDR, fetch, DMA2_TAG_UL) != 0) {
            ctrl->fw_dma_err_count++;
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        set_phase(SDI1_PHASE_UNWRAP);
        if (R < 4U) {
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        uint16_t n         = rd_le16(rx_scratch + 0U);
        uint8_t  raw_btype = rx_scratch[2U];
        uint8_t  btype     = (uint8_t)(raw_btype & 0x7FU); /* 7-bit type mask (0x92 -> 0x12) */
        if (n == 0U) {
            /* Zero-length terminator -> normal end */
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        uint32_t h = 0U;
        if (btype == 0x00U) h = 60U;
        else if (btype == 0x11U || btype == 0x12U || btype == 0x13U) h = 4U;
        else {
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        uint32_t step = align4(h + (uint32_t)n);
        if (R < h || (uint32_t)n > (R - h) || step > R) {
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        st->pad_bytes += (step - (h + (uint32_t)n));
        st->cursor = C + step;

        if (btype != 0x00U) {
            st->msg_count++;
            post_cfm_msg(ctrl, st->owner_id, st->generation, btype, n, (fetch > 4U) ? (fetch - 4U) : 0U, rx_scratch + 4U);
            return;
        }

        uint32_t fid = st->first_frame_id + st->frames_parsed;
        st->frames_parsed++;
        ctrl->fw_ul_frames_parsed++;

        uint32_t status   = rd_le32(rx_scratch + 0x24U);
        uint32_t rx_flags = rd_le32(rx_scratch + 0x30U);
        const uint8_t *f  = rx_scratch + 60U;

        if ((status & 0x0380U) != 0U || (rx_flags & 0x40U) == 0U || (rx_flags & 0x2FU) != 0U || n < 24U) {
            sdi1_push_punt(ctrl, fid, 0U, SDI1_ACT_PUNT_PROTO_EXT, (uint32_t)n, st->base_addr + C + 60U,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_PUNT_PROTO_EXT, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
            return;
        }
        uint8_t fc0 = f[0], fc1 = f[1];
        uint8_t ftype = (uint8_t)((fc0 >> 2) & 0x03U);
        uint8_t subtype = (uint8_t)((fc0 >> 4) & 0x0FU);
        uint8_t to_ds = (uint8_t)(fc1 & 0x01U);
        uint8_t from_ds = (uint8_t)((fc1 >> 1) & 0x01U);
        uint8_t more_frag = (uint8_t)((fc1 >> 2) & 0x01U);
        uint8_t prot = (uint8_t)((fc1 >> 6) & 0x01U);
        uint8_t order = (uint8_t)((fc1 >> 7) & 0x01U);
        uint16_t seq_ctl = rd_le16(f + 22U);

        if (ftype != 2U || (to_ds && from_ds) || more_frag || (seq_ctl & 0x0FU) != 0U) {
            sdi1_push_punt(ctrl, fid, 0U, SDI1_ACT_PUNT_PROTO_EXT, (uint32_t)n, st->base_addr + C + 60U,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_PUNT_PROTO_EXT, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
            return;
        }
        uint32_t is_qos = (subtype & 0x08U) ? 1U : 0U;
        if (is_qos && n >= 26U && (f[24] & 0x80U)) {
            sdi1_push_punt(ctrl, fid, 0U, SDI1_ACT_PUNT_PROTO_EXT, (uint32_t)n, st->base_addr + C + 60U,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_PUNT_PROTO_EXT, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
            return;
        }
        uint32_t hlen = 24U + (is_qos ? 2U : 0U) + ((is_qos && order) ? 4U : 0U);
        uint32_t slen = prot ? 8U : 0U;
        uint32_t snap_off = hlen + slen;
        if ((uint32_t)n < snap_off + 8U) {
            sdi1_push_punt(ctrl, fid, 0U, SDI1_ACT_PUNT_PROTO_EXT, (uint32_t)n, st->base_addr + C + 60U,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_PUNT_PROTO_EXT, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
            return;
        }
        if (f[snap_off] != 0xAAU || f[snap_off + 1U] != 0xAAU || f[snap_off + 2U] != 0x03U ||
            f[snap_off + 3U] != 0U || f[snap_off + 4U] != 0U || f[snap_off + 5U] != 0U ||
            f[snap_off + 6U] != 0x08U || f[snap_off + 7U] != 0x00U) {
            sdi1_push_punt(ctrl, fid, 0U, SDI1_ACT_PUNT_PROTO_EXT, (uint32_t)n, st->base_addr + C + 60U,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_PUNT_PROTO_EXT, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
            return;
        }
        uint32_t l3_rel = 60U + snap_off + 8U;
        uint32_t l3_avail = (uint32_t)n - (snap_off + 8U);
        uint32_t l3_in_s = (fetch > l3_rel) ? (fetch - l3_rel) : 0U;
        if (l3_in_s < 40U && l3_avail > l3_in_s && l3_avail >= 28U) {
            /* Fetch 64 B of L3 if 802.11+sec+SNAP pushed L3 past initial 160 B fetch */
            set_phase(SDI1_PHASE_DMA);
            uint32_t need = (l3_avail < 64U) ? l3_avail : 64U;
            if (dma2_xfer(st->base_addr + C + l3_rel, SDI1_DLM_RX_SCRATCH_ADDR, need, DMA2_TAG_UL) != 0) {
                ctrl->fw_dma_err_count++;
                set_phase(SDI1_PHASE_SCHED);
                post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_DMA_ERR, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
                return;
            }
            ul_process_l3_and_dtd(ctrl, st, cache, dtd_slot_cursor, dtd_submitted, fid,
                                  rx_scratch, need, st->base_addr + C + l3_rel, l3_avail);
        } else {
            ul_process_l3_and_dtd(ctrl, st, cache, dtd_slot_cursor, dtd_submitted, fid,
                                  rx_scratch + l3_rel, l3_in_s, st->base_addr + C + l3_rel, l3_avail);
        }
        return;
    }

    if (st->src_port == DP_PORT_USB_RNDIS) {
        /* USB RNDIS RX aggregate unwrap */
        set_phase(SDI1_PHASE_DMA);
        uint32_t fetch = (R < 128U) ? R : 128U;
        if (dma2_xfer(st->base_addr + C, SDI1_DLM_RX_SCRATCH_ADDR, fetch, DMA2_TAG_UL) != 0) {
            ctrl->fw_dma_err_count++;
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        set_phase(SDI1_PHASE_UNWRAP);
        if (R < 44U) {
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        uint32_t mtype  = rd_le32(rx_scratch + 0U);
        uint32_t mlen   = rd_le32(rx_scratch + 4U);
        uint32_t doff   = rd_le32(rx_scratch + 8U);
        uint32_t dlen   = rd_le32(rx_scratch + 12U);
        uint32_t oob_l  = rd_le32(rx_scratch + 20U);
        uint32_t ppi_l  = rd_le32(rx_scratch + 32U);
        uint32_t step   = align4(mlen);
        if (mtype != 1U || mlen < 44U || mlen > R || doff > (mlen - 8U)) {
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        uint32_t D = 8U + doff;
        if (D < 44U || dlen > (mlen - D) || (mlen != R && step > R)) {
            st->err_offset = C;
            ctrl->fw_ul_agg_errors++;
            set_phase(SDI1_PHASE_SCHED);
            post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                           st->err_offset, st->msg_count, st->pad_bytes);
            st->active = 0;
            return;
        }
        st->cursor = (mlen == R) ? (C + mlen) : (C + step);
        uint32_t fid = st->first_frame_id + st->frames_parsed;
        st->frames_parsed++;
        ctrl->fw_ul_frames_parsed++;
        if (oob_l != 0U || ppi_l != 0U || dlen < 14U) {
            uint32_t p_addr = (dlen > 0U) ? (st->base_addr + C + D) : (st->base_addr + C);
            uint32_t p_len  = (dlen > 0U) ? dlen : mlen;
            sdi1_push_punt(ctrl, fid, 0U, SDI1_ACT_PUNT_PROTO_EXT, p_len, p_addr,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_PUNT_PROTO_EXT, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
            return;
        }
        uint32_t l3_rel = D + 14U;
        uint32_t l3_avail = dlen - 14U;
        uint32_t l3_in_s = (fetch > l3_rel) ? (fetch - l3_rel) : 0U;
        if (rx_scratch[D + 12U] != 0x08U || rx_scratch[D + 13U] != 0x00U) {
            sdi1_push_punt(ctrl, fid, 0U, SDI1_ACT_PUNT_PROTO_EXT, dlen, st->base_addr + C + D,
                           st->owner_id, 0xFFFFFFFFU, st->generation);
            set_phase(SDI1_PHASE_SCHED);
            post_comp(ctrl, fid, st->owner_id, st->generation, 0U, SDI1_ACT_PUNT_PROTO_EXT, 0U, 0U, 0U, 0xFFFFFFFFU, DP_PORT_DTD);
            return;
        }
        ul_process_l3_and_dtd(ctrl, st, cache, dtd_slot_cursor, dtd_submitted, fid,
                              rx_scratch + l3_rel, l3_in_s, st->base_addr + C + l3_rel, l3_avail);
        return;
    }

    /* Pure L3 baseline (src_port == 0): [LE16 l3_len | LE16 rsvd | L3 bytes | pad4] */
    set_phase(SDI1_PHASE_DMA);
    uint32_t fetch = (R < 68U) ? R : 68U;
    if (dma2_xfer(st->base_addr + C, SDI1_DLM_RX_SCRATCH_ADDR, fetch, DMA2_TAG_UL) != 0) {
        ctrl->fw_dma_err_count++;
        st->err_offset = C;
        ctrl->fw_ul_agg_errors++;
        set_phase(SDI1_PHASE_SCHED);
        post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                       st->err_offset, st->msg_count, st->pad_bytes);
        st->active = 0;
        return;
    }
    set_phase(SDI1_PHASE_UNWRAP);
    uint16_t l3_len = rd_le16(rx_scratch);
    if (l3_len == 0U || (4U + (uint32_t)l3_len) > R) {
        set_phase(SDI1_PHASE_SCHED);
        post_owner_rel(ctrl, st->owner_id, st->generation, st->frames_parsed,
                       st->err_offset, st->msg_count, st->pad_bytes);
        st->active = 0;
        return;
    }
    st->cursor = C + align4(4U + (uint32_t)l3_len);
    uint32_t fid = st->first_frame_id + st->frames_parsed;
    st->frames_parsed++;
    ctrl->fw_ul_frames_parsed++;
    ul_process_l3_and_dtd(ctrl, st, cache, dtd_slot_cursor, dtd_submitted, fid,
                          rx_scratch + 4U, fetch - 4U, st->base_addr + C + 4U, l3_len);
}

/* ==================== Main Firmware Entry ==================== */
static int drain_ul_step_if_ready(n22_sdio_ctrl_t *ctrl, ul_parser_state_t *ul_st,
                                  nat_sw_elephant_cache_t *cache,
                                  uint32_t *dtd_slot_cursor, uint32_t *dtd_submitted) {
    uint32_t dtd_inflight = (*dtd_submitted) - ctrl->dtd_retired_cnt;
    uint32_t dtd_can_push = (dtd_inflight < ctrl->dtd_depth);
    if (!dtd_can_push) return 0;
    if (!ul_st->active) {
        if (ctrl->ul_agg_cons == ctrl->ul_agg_prod) return 0;
        uint32_t uidx = ctrl->ul_agg_cons & SDI1_AGG_OWNER_MASK;
        ul_st->owner_id       = ctrl->ul_agg_ring[uidx].owner_id;
        ul_st->generation     = ctrl->ul_agg_ring[uidx].generation;
        ul_st->base_addr      = ctrl->owners[ul_st->owner_id].base_addr;
        ul_st->valid_bytes    = ctrl->ul_agg_ring[uidx].valid_bytes;
        ul_st->cursor         = 0U;
        ul_st->first_frame_id = ctrl->ul_agg_ring[uidx].first_frame_id;
        ul_st->now_tick       = ctrl->ul_agg_ring[uidx].now_tick;
        ul_st->src_port       = ctrl->ul_agg_ring[uidx].src_port;
        ul_st->frames_parsed  = 0U;
        ul_st->msg_count      = 0U;
        ul_st->pad_bytes      = 0U;
        ul_st->err_offset     = 0xFFFFFFFFU;
        ul_st->active         = 1;
        ctrl->ul_agg_cons     = ctrl->ul_agg_cons + 1U;
    }
    step_ul_aggregate(ctrl, ul_st, cache, dtd_slot_cursor, dtd_submitted);
    return 1;
}

typedef struct {
    n22_sdio_ctrl_t         *ctrl;
    nat_sw_elephant_cache_t *sw_cache;
    sdi1_static_cache_t     *sc;
    tx_pool_state_t         *tx_pool;
    ul_parser_state_t       *ul_st;
    uint32_t                *dtd_slot_cursor;
    uint32_t                *dtd_submitted;
    uint32_t                 is_active;
} sdi1_sched_ctx_t;

static inline void sdi1_sync_sched_telemetry(n22_sdio_ctrl_t *ctrl, int scan_stack) {
    ctrl->fw_sched_high_runs         = g_n22_sched.prio_runs[N22_PRIO_HIGH];
    ctrl->fw_sched_med_runs          = g_n22_sched.prio_runs[N22_PRIO_MED];
    ctrl->fw_sched_low_runs          = g_n22_sched.prio_runs[N22_PRIO_LOW];
    ctrl->fw_sched_worst_slice_cyc   = g_n22_sched.worst_slice_cycles;
    ctrl->fw_sched_irq_max_cyc       = g_n22_sched.irq_max_cycles;
    ctrl->fw_sched_irq_nest_max      = g_n22_sched.irq_nest_max;
    ctrl->fw_sched_irq_preempt_posts = g_n22_sched.irq_preempt_posts;
    ctrl->fw_sched_fsm_yields        = g_n22_sched.fsm_yields;
    if (scan_stack) {
        uint32_t used_b = 0U, free_b = 0U;
        n22_stack_watermark_query(&used_b, &free_b, 0);
        ctrl->fw_sched_stack_used_bytes = used_b;
        ctrl->fw_sched_stack_free_bytes = free_b;
    }
}

static inline void sdi1_mark_active(sdi1_sched_ctx_t *ctx) {
    if (!ctx->is_active) {
        REG32(TRACE_ACTIVE_ADDR) = 1U;
        set_phase(SDI1_PHASE_SCHED);
        ctx->is_active = 1U;
    }
}

static void sdi1_task_high_reap(uint32_t events, void *arg) {
    sdi1_sched_ctx_t *ctx = (sdi1_sched_ctx_t *)arg;
    n22_sdio_ctrl_t *ctrl = ctx->ctrl;

    tx_slot_drain_releases(ctrl, ctx->tx_pool);
    if (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
        sdi1_mark_active(ctx);
        drain_ctrl_inv_ring(ctrl, ctx->sw_cache, ctx->sc);
    }
    if (__builtin_expect(g_cmdq_enabled != 0U &&
                         (g_dl_miss_active_cnt != 0U || (events & 2U) != 0U || ctrl->fw_cmdq_inflight != 0U), 0)) {
        if (cmdq_reap_rsps(ctrl, ctx->sw_cache) != 0U) {
            sdi1_mark_active(ctx);
        }
    }
    if (dl_has_runnable_work(ctrl, ctx->tx_pool)) {
        n22_sched_post(&g_n22_sched, SDIO_TID_HIGH_DL, 1U);
    }
    uint32_t has_ul = (ctx->ul_st->active || (ctrl->ul_agg_cons != ctrl->ul_agg_prod));
    uint32_t dtd_can_push = ((*ctx->dtd_submitted - ctrl->dtd_retired_cnt) < ctrl->dtd_depth);
    if (has_ul && dtd_can_push) {
        n22_sched_post(&g_n22_sched, SDIO_TID_MED_UL, 1U);
    }
}

static void sdi1_task_high_dl(uint32_t events, void *arg) {
    (void)events;
    sdi1_sched_ctx_t *ctx = (sdi1_sched_ctx_t *)arg;
    n22_sdio_ctrl_t *ctrl = ctx->ctrl;

    if (!dl_has_runnable_work(ctrl, ctx->tx_pool)) return;
    sdi1_mark_active(ctx);

    uint32_t dtd_can_push = ((*ctx->dtd_submitted - ctrl->dtd_retired_cnt) < ctrl->dtd_depth);
    if (ctx->ul_st->active && !dtd_can_push) ctrl->fw_dl_preemptions++;

    if (__builtin_expect(ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod, 0)) {
        drain_ctrl_inv_ring(ctrl, ctx->sw_cache, ctx->sc);
    }

    /* First drain any staged SDIO WAIT frames if credits & TX slots are available */
    if (__builtin_expect(sdio_wait_ready(ctrl, ctx->tx_pool), 0)) {
        drain_sdio_wait_q(ctrl, ctx->sw_cache, ctx->sc, ctx->tx_pool);
    }
    /* Drain any ready async CMD/RSP DL miss contexts in strict arrival order */
    if (__builtin_expect(g_dl_miss_active_cnt != 0U, 0)) {
        cmdq_reap_rsps(ctrl, ctx->sw_cache);
        if (g_dl_miss_ready_cnt != 0U) {
            drain_dl_miss_ready(ctrl, ctx->sw_cache, ctx->sc, ctx->tx_pool,
                                ctx->ul_st, ctx->dtd_slot_cursor, ctx->dtd_submitted);
        }
    }
    /* Bounded RTC slice: process 1 DL batch, then yield back to scheduler */
    if (ctrl->dl_batch_cons != ctrl->dl_batch_prod) {
        process_dl_batch(ctrl, ctx->sw_cache, ctx->sc, ctx->tx_pool,
                         ctx->ul_st, ctx->dtd_slot_cursor, ctx->dtd_submitted);
    }
    /* Opportunistically reap & drain if a fast RSP completed during the batch */
    if (__builtin_expect(g_dl_miss_active_cnt != 0U, 0)) {
        cmdq_reap_rsps(ctrl, ctx->sw_cache);
        if (g_dl_miss_ready_cnt != 0U) {
            drain_dl_miss_ready(ctrl, ctx->sw_cache, ctx->sc, ctx->tx_pool,
                                ctx->ul_st, ctx->dtd_slot_cursor, ctx->dtd_submitted);
        }
    }

    /* Inline fast slot release; gate HIGH_DL behind HIGH_REAP when invalidations are pending */
    if (ctrl->tx_slot_rel_cons != ctrl->tx_slot_rel_prod) {
        tx_slot_drain_releases(ctrl, ctx->tx_pool);
    }
    if (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
        n22_sched_post(&g_n22_sched, SDIO_TID_HIGH_REAP, 1U);
    } else if (dl_has_runnable_work(ctrl, ctx->tx_pool)) {
        n22_sched_post(&g_n22_sched, SDIO_TID_HIGH_DL, 1U);
    }
}

static void sdi1_task_med_ul(uint32_t events, void *arg) {
    (void)events;
    sdi1_sched_ctx_t *ctx = (sdi1_sched_ctx_t *)arg;
    n22_sdio_ctrl_t *ctrl = ctx->ctrl;
    ul_parser_state_t *ul_st = ctx->ul_st;

    uint32_t has_ul = (ul_st->active || (ctrl->ul_agg_cons != ctrl->ul_agg_prod));
    if (!has_ul) return;

    uint32_t dtd_can_push = ((*ctx->dtd_submitted - ctrl->dtd_retired_cnt) < ctrl->dtd_depth);
    if (!dtd_can_push) {
        /* Non-blocking FSM yield: keep ul_st saved and return to scheduler */
        g_n22_sched.fsm_yields++;
        return;
    }

    sdi1_mark_active(ctx);
    /* Bounded UL mini-batch (up to 8 frames per RTC slice); per-frame lock/unlock
     * preserves 1-frame HIGH preemption latency while amortizing dispatch overhead. */
    for (uint32_t k = 0U; k < 8U; ++k) {
        /* Protect dtd_can_push, ul_st dequeue, and shared DMA2/SW-cache window atomically
         * against HIGH_DL preemption (hardware ISRs still preempt immediately). */
        n22_sched_lock(&g_n22_sched);
        if ((*ctx->dtd_submitted - ctrl->dtd_retired_cnt) >= ctrl->dtd_depth) {
            n22_sched_unlock(&g_n22_sched);
            break;
        }
        if (!ul_st->active) {
            if (ctrl->ul_agg_cons == ctrl->ul_agg_prod) {
                n22_sched_unlock(&g_n22_sched);
                break;
            }
            uint32_t uidx = ctrl->ul_agg_cons & SDI1_AGG_OWNER_MASK;
            ul_st->owner_id       = ctrl->ul_agg_ring[uidx].owner_id;
            ul_st->generation     = ctrl->ul_agg_ring[uidx].generation;
            ul_st->base_addr      = ctrl->owners[ul_st->owner_id].base_addr;
            ul_st->valid_bytes    = ctrl->ul_agg_ring[uidx].valid_bytes;
            ul_st->cursor         = 0U;
            ul_st->first_frame_id = ctrl->ul_agg_ring[uidx].first_frame_id;
            ul_st->now_tick       = ctrl->ul_agg_ring[uidx].now_tick;
            ul_st->src_port       = ctrl->ul_agg_ring[uidx].src_port;
            ul_st->frames_parsed  = 0U;
            ul_st->msg_count      = 0U;
            ul_st->pad_bytes      = 0U;
            ul_st->err_offset     = 0xFFFFFFFFU;
            ul_st->active         = 1;
            ctrl->ul_agg_cons     = ctrl->ul_agg_cons + 1U;
        }
        if (__builtin_expect(ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod, 0)) {
            drain_ctrl_inv_ring(ctrl, ctx->sw_cache, ctx->sc);
        }
        step_ul_aggregate(ctrl, ul_st, ctx->sw_cache, ctx->dtd_slot_cursor, ctx->dtd_submitted);
        n22_sched_unlock(&g_n22_sched);

        if (g_n22_sched.prio_ready_mask[N22_PRIO_HIGH] != 0U) break;
        if ((*ctx->dtd_submitted - ctrl->dtd_retired_cnt) >= ctrl->dtd_depth) break;
        if (!ul_st->active && ctrl->ul_agg_cons == ctrl->ul_agg_prod) break;
    }

    if (__builtin_expect(sdio_wait_ready(ctrl, ctx->tx_pool), 0)) {
        n22_sched_post(&g_n22_sched, SDIO_TID_HIGH_DL, 1U);
    }
    /* Re-post self if more UL frames remain and DTD has headroom */
    uint32_t more_ul = (ul_st->active || (ctrl->ul_agg_cons != ctrl->ul_agg_prod));
    uint32_t more_dtd = ((*ctx->dtd_submitted - ctrl->dtd_retired_cnt) < ctrl->dtd_depth);
    if (more_ul && more_dtd) {
        n22_sched_post(&g_n22_sched, SDIO_TID_MED_UL, 1U);
    } else if (more_ul && !more_dtd) {
        g_n22_sched.fsm_yields++;
    }
}

/* Bounded incremental stack watermark scanner (256 words ~= 4-5 us per LOW slice)
 * so LOW diagnostics never inflate HIGH fast-path RTC dispatch latency. */
static const uint32_t *g_wm_scan_ptr = 0;
static uint32_t        g_wm_scan_active = 0U;
static uint32_t        g_wm_tick_div = 0U;

static void sdi1_task_low_diag(uint32_t events, void *arg) {
    (void)events;
    sdi1_sched_ctx_t *ctx = (sdi1_sched_ctx_t *)arg;
    sdi1_sync_sched_telemetry(ctx->ctrl, 0);

    const uint32_t *bot = (const uint32_t *)__bss_end;
    const uint32_t *top = (const uint32_t *)__stack_top;
    if (!g_wm_scan_active) {
        /* Start an incremental watermark scan on tick #1 and every 4th tick thereafter */
        if ((g_wm_tick_div++ & 3U) != 1U) {
            return;
        }
        g_wm_scan_ptr = bot;
        g_wm_scan_active = 1U;
    }

    uint32_t budget = 256U;
    while (budget > 0U && g_wm_scan_ptr < top && *g_wm_scan_ptr == N22_STACK_WATERMARK_MAGIC) {
        ++g_wm_scan_ptr;
        --budget;
    }

    if (g_wm_scan_ptr >= top || *g_wm_scan_ptr != N22_STACK_WATERMARK_MAGIC) {
        uint32_t lowest = (uint32_t)(uintptr_t)g_wm_scan_ptr;
        uint32_t top_a  = (uint32_t)(uintptr_t)top;
        uint32_t bot_a  = (uint32_t)(uintptr_t)bot;
        ctx->ctrl->fw_sched_stack_used_bytes = (top_a >= lowest) ? (top_a - lowest) : 0U;
        ctx->ctrl->fw_sched_stack_free_bytes = (lowest >= bot_a) ? (lowest - bot_a) : 0U;
        g_wm_scan_ptr = bot;
        g_wm_scan_active = 0U;
    } else {
        /* More stack words left to scan: yield back to scheduler, resume in next LOW slice */
        n22_sched_post(&g_n22_sched, SDIO_TID_LOW_DIAG, 1U);
    }
}

static int sdi1_allow_sleep(void *arg) {
    sdi1_sched_ctx_t *ctx = (sdi1_sched_ctx_t *)arg;
    n22_sdio_ctrl_t *ctrl = ctx->ctrl;
    if (ctrl->shutdown) return 0;
    if (ctrl->tx_slot_rel_cons != ctrl->tx_slot_rel_prod) return 0;
    if (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) return 0;
    if (dl_has_runnable_work(ctrl, ctx->tx_pool)) return 0;
    uint32_t has_ul = (ctx->ul_st->active || (ctrl->ul_agg_cons != ctrl->ul_agg_prod));
    uint32_t dtd_can_push = ((*ctx->dtd_submitted - ctrl->dtd_retired_cnt) < ctrl->dtd_depth);
    if (has_ul && dtd_can_push) return 0;
    if (__builtin_expect(g_dl_miss_active_cnt != 0U, 0)) {
        if (cmdq_has_rsp() || g_dl_miss_ready_cnt > 0U) return 0;
        cmdq_mmio()->irq_arm = 1U;
        g_cmdq_irq_armed = 1U;
        u380_dma_io_mb();
        if (cmdq_has_rsp()) {
            cmdq_mmio()->irq_arm = 0U;
            g_cmdq_irq_armed = 0U;
            return 0;
        }
    }
    return 1;
}

static void sdi1_on_wfi(void *arg) {
    sdi1_sched_ctx_t *ctx = (sdi1_sched_ctx_t *)arg;
    ctx->ctrl->fw_wfi_count++;
}

int main(void) {
    n22_sdio_ctrl_t *ctrl = (n22_sdio_ctrl_t *)(uintptr_t)SDI1_DLM_CTRL_ADDR;

    uint8_t *zpad = (uint8_t *)(uintptr_t)SDI1_DLM_ZERO_PAD_ADDR;
    for (uint32_t i = 0; i < 64U; ++i) zpad[i] = 0U;

#if NAT_SW_ELEPHANT_SETS > 32U
    static nat_sw_elephant_cache_t g_sw_cache_10k;
    nat_sw_elephant_cache_t *sw_cache_ptr = &g_sw_cache_10k;
#else
    nat_sw_elephant_cache_t *sw_cache_ptr = (nat_sw_elephant_cache_t *)(uintptr_t)N22_SW_CACHE_ADDR;
#endif
    for (uint32_t s = 0; s < NAT_SW_ELEPHANT_SETS; ++s) {
        sw_cache_ptr->valid_mask[s] = 0U;
        sw_cache_ptr->ref_mask[s]   = 0U;
        sw_cache_ptr->clock_hand[s] = 0U;
        sw_cache_ptr->rsvd_pad[s]   = 0U;
    }
    g_sw_cache_global = sw_cache_ptr;
    cmdq_init(ctrl);
    dw_dma2_init(ctrl);

    sdi1_static_cache_t sc;
    sc.cached_gen = 0U;
    sc.count = 0U;
    static_cache_refresh(&sc, ctrl->static_rule_count, ctrl->static_rule_gen);

    irq_setup(ctrl->irq_ctrl_flags);

    ul_parser_state_t ul_st;
    ul_st.active = 0;
    uint32_t dtd_slot_cursor = 0U;
    uint32_t dtd_submitted   = 0U;

    tx_pool_state_t tx_pool;
    tx_pool.busy_mask          = 0U;
    tx_pool.rr_cursor          = 0U;
    tx_pool.req_cursor         = 0U;
    tx_pool.hostid_cursor      = 1U;
    tx_pool.sdio_credits_spent = 0U;

    sdi1_sched_ctx_t sctx;
    sctx.ctrl            = ctrl;
    sctx.sw_cache        = sw_cache_ptr;
    sctx.sc              = &sc;
    sctx.tx_pool         = &tx_pool;
    sctx.ul_st           = &ul_st;
    sctx.dtd_slot_cursor = &dtd_slot_cursor;
    sctx.dtd_submitted   = &dtd_submitted;
    sctx.is_active       = 0U;

    n22_sched_init(&g_n22_sched);
    n22_sched_register(&g_n22_sched, SDIO_TID_HIGH_REAP, N22_PRIO_HIGH, 1U, sdi1_task_high_reap, &sctx);
    n22_sched_register(&g_n22_sched, SDIO_TID_HIGH_DL,   N22_PRIO_HIGH, 1U, sdi1_task_high_dl,   &sctx);
    n22_sched_register(&g_n22_sched, SDIO_TID_MED_UL,    N22_PRIO_MED,  1U, sdi1_task_med_ul,    &sctx);
    n22_sched_register(&g_n22_sched, SDIO_TID_LOW_DIAG,  N22_PRIO_LOW,  1U, sdi1_task_low_diag,  &sctx);
    n22_sched_post(&g_n22_sched, SDIO_TID_LOW_DIAG, 1U);
    n22_sched_run_once(&g_n22_sched);

    ctrl->fw_abi_bytes = (uint32_t)sizeof(n22_sdio_ctrl_t);
    __asm__ volatile("" ::: "memory");
    ctrl->fw_ready = FW_SDIO_READY_MAGIC;
    REG32(TRACE_ACTIVE_ADDR) = 0U;

    while (!ctrl->shutdown) {
        if (n22_sched_run_once(&g_n22_sched)) {
            continue;
        }

        /* Poll hardware rings for newly arrived work (supports poll, wfi, and irq modes) */
        uint32_t posted = 0U;
        uint32_t inv_pending = (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod);
        if (ctrl->tx_slot_rel_cons != ctrl->tx_slot_rel_prod || inv_pending || cmdq_has_rsp()) {
            n22_sched_post(&g_n22_sched, SDIO_TID_HIGH_REAP, 1U);
            posted = 1U;
        }
        if (!inv_pending && dl_has_runnable_work(ctrl, &tx_pool)) {
            n22_sched_post(&g_n22_sched, SDIO_TID_HIGH_DL, 1U);
            posted = 1U;
        }
        uint32_t has_ul = (ul_st.active || (ctrl->ul_agg_cons != ctrl->ul_agg_prod));
        uint32_t dtd_can_push = ((dtd_submitted - ctrl->dtd_retired_cnt) < ctrl->dtd_depth);
        if (has_ul && dtd_can_push) {
            n22_sched_post(&g_n22_sched, SDIO_TID_MED_UL, 1U);
            posted = 1U;
        }
        if (posted) continue;

        if (sctx.is_active) {
            REG32(TRACE_ACTIVE_ADDR) = 0U;
            sctx.is_active = 0U;
        }
        if (ctrl->irq_ctrl_flags & 2U) {
            n22_sched_idle_wfi(&g_n22_sched, sdi1_allow_sleep, sdi1_on_wfi, &sctx);
            if (__builtin_expect(g_cmdq_irq_armed != 0U, 0)) {
                cmdq_mmio()->irq_arm = 0U;
                u380_dma_io_mb();
                g_cmdq_irq_armed = 0U;
            }
        } else if (ctrl->irq_ctrl_flags & 1U) {
            if (sdi1_allow_sleep(&sctx)) {
                ctrl->fw_wfi_count++;
                __asm__ volatile("wfi" ::: "memory");
            }
            if (__builtin_expect(g_cmdq_irq_armed != 0U, 0)) {
                cmdq_mmio()->irq_arm = 0U;
                u380_dma_io_mb();
                g_cmdq_irq_armed = 0U;
            }
            REG32(TRACE_IRQACK_ADDR) = 3U;
        }
    }

    if (sctx.is_active) REG32(TRACE_ACTIVE_ADDR) = 0U;
    sdi1_sync_sched_telemetry(ctrl, 1);
    REG32(TRACE_MMIO_BASE) = 0U;
    return 0;
}
