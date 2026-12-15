/**
 * @file n22_pipe_fw.c
 * @brief V0.9.8 Step 3 RV32EMAC Firmware: Fixed Packet Context Pool & Non-Blocking CMD/RSP Pipeline.
 *
 * Implements:
 *   - 3-tier RTC scheduler ownership (HIGH_RSP / HIGH_DATA / MED_CTRL / LOW_DIAG)
 *   - Fixed 16 x 128 B packet context pool @ U380_DLM_PKT_CTX_POOL_ADDR (0x10008000)
 *   - Fixed 16 x 32 B entry result slots  @ U380_DLM_ENTRY_SLOTS_ADDR  (0x10000000)
 *   - Single-writer SW Elephant Cache     @ 0x10000200 (16 sets x 4 ways)
 *   - Non-blocking DMA1 COPY on miss (yields WAIT_ENTRY, zero busy-wait), cache-hit bypass
 *   - Same-entry dedup + strict same-flow in-order resume + bounded backpressure
 *   - Mid-flight control invalidation (FLOW_EVICT / CLIENT_GEN / FULL_REBUILD) -> stale RSP rejected
 *   - Real DNAT + RFC1624 incremental IPv4/TCP checksum + real DMA2 2-desc SG egress
 *   - Q7 busy-mode active polling (IRQ_ARM=0) + idle arm -> fence -> recheck -> WFI (tick=0)
 */

#include <stdint.h>
#include "nat_dataplane_spec_v06_3.h"
#include "u380_cmd_rsp_ssot.h"
#include "u380_dma2_sg_regs.h"
#include "n22_rtc_sched.h"
#include "n22_pipe_verify_abi.h"

/* ---- Hardware MMIO & Memory Map ---- */
#define DMA1_CMDQ_BASE          0x50000000U
#define DMA2_SG_BASE            0x50010000U
#define TRACE_EXIT_MMIO         0x50050000U
#define LOCAL_IRQ_ACK_MMIO      0x100015FCU
#define DDR_NAT_HOT_BASE_ADDR   0x40000000U
#define SRAM_CLIENT_TABLE_ADDR  0x2000C000U
#define DLM_SW_CACHE_ADDR       0x10002800U /* Dedicated 10 KiB region [0x2800..0x5000) for 64x4=256-slot SW Cache */
#define FAULT_UNMAPPED_ADDR     0x30000000U

#define PIPE_TID_HIGH_RSP       0U
#define PIPE_TID_HIGH_DATA      1U
#define PIPE_TID_MED_CTRL       2U
#define PIPE_TID_LOW_DIAG       3U

#define PIPE_EV_WORK            (1U << 0)
#define PIPE_EV_IRQ             (1U << 1)

#define PIPE_QUEUE_EPOCH        1U

/* ---- Compact SoA 64-set x 4-way (256-slot) SW Elephant Cache in DLM (single writer: HIGH_DATA) ---- */
#define PIPE_CACHE_SETS         64U
#define PIPE_CACHE_WAYS         4U

typedef struct __attribute__((aligned(32))) {
    uint16_t        tag_idx[PIPE_CACHE_SETS][PIPE_CACHE_WAYS];
    uint8_t         valid_mask[PIPE_CACHE_SETS];
    uint8_t         rr_way[PIPE_CACHE_SETS];
    uint16_t        rsvd_pad[PIPE_CACHE_SETS];
    nat_hot_entry_t entry[PIPE_CACHE_SETS][PIPE_CACHE_WAYS];
} pipe_sw_cache_t;

_Static_assert(sizeof(pipe_sw_cache_t) <= 10240U,
               "pipe_sw_cache_t (64x4=256 slots) must fit within 10 KiB DLM [0x2800..0x5000)");

/* ---- Per-Entry-Slot In-Flight State (16 slots) ---- */
typedef struct {
    uint32_t in_use;
    uint32_t entry_idx;
    uint32_t gen;
    uint32_t cookie;
    uint32_t rsp_ready;
    uint32_t rsp_status;
    uint32_t rsp_detail;
    uint32_t stale;
    uint32_t filled_cache;
    uint32_t refcnt;
    uint32_t inject_bad_addr;
} entry_slot_meta_t;

/* ---- Global Static State (in DLM DATA/BSS @ 0x1000A000) ---- */
static n22_sched_t       g_sched;
static entry_slot_meta_t g_eslots[N22_PIPE_ENTRY_SLOT_COUNT];
static uint32_t          g_free_ctx_mask;
static uint32_t          g_free_eslot_mask;
static uint32_t          g_active_ctx_cnt;
static uint32_t          g_peak_active_ctx;
static uint32_t          g_cmd_prod;
static uint32_t          g_rsp_cons;
static uint32_t          g_eslot_gen;
static uint32_t          g_ctx_gen;
static uint32_t          g_arrival_seq;
static uint32_t          g_full_inv_epoch;
static uint32_t          g_dma2_submitted;
static uint32_t          g_dma2_reaped;
static uint32_t          g_completed_pkts;
static volatile uint32_t g_ctrl_inv_flagged;
static volatile uint32_t g_pipe_done;
static uint32_t          g_med_punt_pending;
static nat_sw_cache_thrash_t g_pipe_thrash;

static inline u380_cmdq_mmio_t *cmdq_mmio(void) {
    return (u380_cmdq_mmio_t *)(uintptr_t)DMA1_CMDQ_BASE;
}

static inline u380_dma2_mmio_t *dma2_mmio(void) {
    return (u380_dma2_mmio_t *)(uintptr_t)DMA2_SG_BASE;
}

static inline n22_pipe_ctrl_t *pipe_ctrl(void) {
    return (n22_pipe_ctrl_t *)(uintptr_t)N22_PIPE_CTRL_ADDR;
}

static inline n22_pkt_ctx_t *pkt_ctx_pool(void) {
    return (n22_pkt_ctx_t *)(uintptr_t)U380_DLM_PKT_CTX_POOL_ADDR;
}

static inline nat_hot_entry_t *entry_slot_buf(uint32_t slot) {
    return (nat_hot_entry_t *)(uintptr_t)(U380_DLM_ENTRY_SLOTS_ADDR + slot * 32U);
}

static inline pipe_sw_cache_t *sw_cache(void) {
    return (pipe_sw_cache_t *)(uintptr_t)DLM_SW_CACHE_ADDR;
}

static inline volatile nat_client_entry_t *client_table(void) {
    return (volatile nat_client_entry_t *)(uintptr_t)SRAM_CLIENT_TABLE_ADDR;
}

static inline u380_cmd_desc_t *cmd_ring(void) {
    return (u380_cmd_desc_t *)(uintptr_t)U380_DLM_CMD_RING_ADDR;
}

static inline u380_rsp_desc_t *rsp_ring(void) {
    return (u380_rsp_desc_t *)(uintptr_t)U380_DLM_RSP_RING_ADDR;
}

/* Explicit word/byte helpers to prevent -Os implicit memcpy/memset calls */
static void zero_words_u32(volatile uint32_t *dst, uint32_t words) {
    for (uint32_t i = 0U; i < words; ++i) {
        dst[i] = 0U;
    }
}

static void copy_entry_32b(nat_hot_entry_t *dst, const nat_hot_entry_t *src) {
    const uint32_t *s = (const uint32_t *)src;
    uint32_t *d = (uint32_t *)dst;
    for (uint32_t i = 0U; i < 8U; ++i) {
        d[i] = s[i];
    }
}

/* ---- RFC 1624 Incremental Checksum Helpers ---- */
static inline uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline void wr_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v & 0xFFU);
}

static inline uint16_t csum16_update_u16(uint16_t old_csum, uint16_t old_val, uint16_t new_val) {
    uint32_t sum = (uint32_t)(~old_csum & 0xFFFFU);
    sum += (uint32_t)(~old_val & 0xFFFFU);
    sum += (uint32_t)new_val;
    while (sum >> 16) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)(~sum & 0xFFFFU);
}

static inline uint16_t csum16_update_u32(uint16_t old_csum, uint32_t old_val, uint32_t new_val) {
    uint16_t c = csum16_update_u16(old_csum, (uint16_t)(old_val >> 16), (uint16_t)(new_val >> 16));
    return csum16_update_u16(c, (uint16_t)(old_val & 0xFFFFU), (uint16_t)(new_val & 0xFFFFU));
}

/* ---- SW Elephant Cache (64x4 = 256-slot SoA, Single Writer: HIGH_DATA) ---- */
static const nat_hot_entry_t *cache_lookup(uint32_t entry_idx) {
    pipe_sw_cache_t *c = sw_cache();
    uint32_t set = entry_idx & (PIPE_CACHE_SETS - 1U);
    uint8_t vm = c->valid_mask[set];
    for (uint32_t w = 0U; w < PIPE_CACHE_WAYS; ++w) {
        if ((vm & (1U << w)) && c->tag_idx[set][w] == (uint16_t)entry_idx) {
            const nat_hot_entry_t *ent = &c->entry[set][w];
            uint8_t cidx = ent->client_idx;
            if (cidx < NAT_MAX_CLIENTS) {
                volatile nat_client_entry_t *cl = &client_table()[cidx];
                if ((cl->flags & 1U) && cl->client_gen == ent->client_gen) {
                    nat_sw_cache_thrash_note(&g_pipe_thrash, 1);
                    return ent;
                }
            }
            /* Stale client_gen -> evict lazily */
            c->valid_mask[set] &= (uint8_t)~(1U << w);
            nat_sw_cache_thrash_note(&g_pipe_thrash, 0);
            return (const nat_hot_entry_t *)0;
        }
    }
    nat_sw_cache_thrash_note(&g_pipe_thrash, 0);
    return (const nat_hot_entry_t *)0;
}

static int cache_insert(uint32_t entry_idx, const nat_hot_entry_t *e, int force_admit) {
    pipe_sw_cache_t *c = sw_cache();
    uint32_t set = entry_idx & (PIPE_CACHE_SETS - 1U);
    uint8_t vm = c->valid_mask[set];
    if (!nat_sw_cache_thrash_allow_insert(&g_pipe_thrash, vm, force_admit)) {
        return 0;
    }
    uint32_t target = PIPE_CACHE_WAYS;
    for (uint32_t w = 0U; w < PIPE_CACHE_WAYS; ++w) {
        if ((vm & (1U << w)) && c->tag_idx[set][w] == (uint16_t)entry_idx) {
            target = w;
            break;
        }
        if ((vm & (1U << w)) == 0U && target == PIPE_CACHE_WAYS) {
            target = w;
        }
    }
    if (target == PIPE_CACHE_WAYS) {
        target = c->rr_way[set] & (PIPE_CACHE_WAYS - 1U);
        c->rr_way[set] = (uint8_t)((target + 1U) & (PIPE_CACHE_WAYS - 1U));
    }
    c->valid_mask[set] |= (uint8_t)(1U << target);
    c->tag_idx[set][target] = (uint16_t)entry_idx;
    copy_entry_32b(&c->entry[set][target], e);
    return 1;
}

static void cache_evict_entry(uint32_t entry_idx) {
    pipe_sw_cache_t *c = sw_cache();
    uint32_t set = entry_idx & (PIPE_CACHE_SETS - 1U);
    uint8_t vm = c->valid_mask[set];
    for (uint32_t w = 0U; w < PIPE_CACHE_WAYS; ++w) {
        if ((vm & (1U << w)) && c->tag_idx[set][w] == (uint16_t)entry_idx) {
            c->valid_mask[set] &= (uint8_t)~(1U << w);
        }
    }
}

static void cache_evict_client(uint32_t client_idx) {
    pipe_sw_cache_t *c = sw_cache();
    for (uint32_t s = 0U; s < PIPE_CACHE_SETS; ++s) {
        uint8_t vm = c->valid_mask[s];
        if (!vm) continue;
        for (uint32_t w = 0U; w < PIPE_CACHE_WAYS; ++w) {
            if ((vm & (1U << w)) && c->entry[s][w].client_idx == client_idx) {
                vm &= (uint8_t)~(1U << w);
            }
        }
        c->valid_mask[s] = vm;
    }
}

static void cache_evict_all(void) {
    pipe_sw_cache_t *c = sw_cache();
    for (uint32_t s = 0U; s < PIPE_CACHE_SETS; ++s) {
        c->valid_mask[s] = 0U;
    }
}

/* ---- Context & Entry Slot Allocators ---- */
static uint32_t alloc_pkt_ctx(void) {
    if (g_free_ctx_mask == 0U) return 0xFFFFFFFFU;
    for (uint32_t i = 0U; i < N22_PIPE_PKT_CTX_COUNT; ++i) {
        if (g_free_ctx_mask & (1U << i)) {
            g_free_ctx_mask &= ~(1U << i);
            g_active_ctx_cnt++;
            if (g_active_ctx_cnt > g_peak_active_ctx) {
                g_peak_active_ctx = g_active_ctx_cnt;
            }
            return i;
        }
    }
    return 0xFFFFFFFFU;
}

static void free_pkt_ctx(uint32_t cid) {
    n22_pkt_ctx_t *ctx = &pkt_ctx_pool()[cid];
    ctx->state = U380_PKT_STATE_FREE;
    ctx->entry_slot = 0xFFFFFFFFU;
    g_free_ctx_mask |= (1U << cid);
    if (g_active_ctx_cnt > 0U) g_active_ctx_cnt--;
}

static uint32_t alloc_entry_slot(void) {
    if (g_free_eslot_mask == 0U) return 0xFFFFFFFFU;
    for (uint32_t i = 0U; i < N22_PIPE_ENTRY_SLOT_COUNT; ++i) {
        if (g_free_eslot_mask & (1U << i)) {
            g_free_eslot_mask &= ~(1U << i);
            return i;
        }
    }
    return 0xFFFFFFFFU;
}

static void release_entry_slot_ref(uint32_t sid) {
    if (sid >= N22_PIPE_ENTRY_SLOT_COUNT) return;
    entry_slot_meta_t *es = &g_eslots[sid];
    if (es->refcnt > 0U) es->refcnt--;
    if (es->refcnt == 0U && es->in_use) {
        es->in_use = 0U;
        es->rsp_ready = 0U;
        es->stale = 0U;
        es->filled_cache = 0U;
        g_free_eslot_mask |= (1U << sid);
    }
}

static uint32_t find_inflight_eslot(uint32_t entry_idx) {
    for (uint32_t i = 0U; i < N22_PIPE_ENTRY_SLOT_COUNT; ++i) {
        if (g_eslots[i].in_use && !g_eslots[i].inject_bad_addr &&
            g_eslots[i].entry_idx == entry_idx && !g_eslots[i].stale) {
            return i;
        }
    }
    return 0xFFFFFFFFU;
}

/* ---- DNAT + RFC1624 Rewrite & Real DMA2 2-Desc SG Egress ---- */
static void submit_dnat_dma2_egress(uint32_t cid, const nat_hot_entry_t *e, uint32_t action) {
    n22_pkt_ctx_t *ctx = &pkt_ctx_pool()[cid];
    volatile nat_client_entry_t *cl = &client_table()[e->client_idx];
    uint32_t new_dst_ip = cl->lan_ip;
    uint16_t new_dst_port = e->lan_port;

    uint8_t *hdr_dlm = (uint8_t *)(uintptr_t)(N22_PIPE_DLM_HDR_STAGING + cid * 64U);
    const volatile uint8_t *rx_ddr = (const volatile uint8_t *)(uintptr_t)ctx->rx_ddr_addr;

    /* Copy 40-byte IPv4 (20 B) + TCP (20 B) header into DLM staging slot */
    for (uint32_t i = 0U; i < 40U; ++i) {
        hdr_dlm[i] = rx_ddr[i];
    }

    /* IPv4 TTL decrement (byte 8) + dst IP rewrite (bytes 16..19) + IPv4 csum (bytes 10..11) */
    uint16_t old_ttl_proto = rd_be16(&hdr_dlm[8]);
    uint8_t  old_ttl = hdr_dlm[8];
    uint8_t  new_ttl = (old_ttl > 1U) ? (uint8_t)(old_ttl - 1U) : 1U;
    hdr_dlm[8] = new_ttl;
    uint16_t new_ttl_proto = rd_be16(&hdr_dlm[8]);

    uint32_t old_dst_ip = rd_be32(&hdr_dlm[16]);
    wr_be32(&hdr_dlm[16], new_dst_ip);

    uint16_t ip_csum = rd_be16(&hdr_dlm[10]);
    ip_csum = csum16_update_u16(ip_csum, old_ttl_proto, new_ttl_proto);
    ip_csum = csum16_update_u32(ip_csum, old_dst_ip, new_dst_ip);
    wr_be16(&hdr_dlm[10], ip_csum);

    /* TCP dst port rewrite (bytes 22..23) + TCP csum (bytes 36..37) */
    uint16_t old_dst_port = rd_be16(&hdr_dlm[22]);
    wr_be16(&hdr_dlm[22], new_dst_port);

    uint16_t tcp_csum = rd_be16(&hdr_dlm[36]);
    tcp_csum = csum16_update_u32(tcp_csum, old_dst_ip, new_dst_ip);
    tcp_csum = csum16_update_u16(tcp_csum, old_dst_port, new_dst_port);
    wr_be16(&hdr_dlm[36], tcp_csum);

    /* Build 2-descriptor hardware DMA2 SG chain in DLM */
    u380_dma2_sg_desc_t *sg = (u380_dma2_sg_desc_t *)(uintptr_t)(N22_PIPE_DLM_DMA2_SG_BASE + cid * 32U);
    sg[0].src_addr   = u380_n22_cpu_to_dma_bus((uint32_t)(uintptr_t)hdr_dlm);
    sg[0].dst_addr   = ctx->egress_ddr_addr;
    sg[0].length     = 40U;
    sg[0].client_idx = (uint32_t)e->client_idx;

    uint32_t payload_len = (ctx->pkt_len > 40U) ? (ctx->pkt_len - 40U) : 0U;
    sg[1].src_addr   = ctx->rx_ddr_addr + 40U;
    sg[1].dst_addr   = ctx->egress_ddr_addr + 40U;
    sg[1].length     = payload_len;
    sg[1].client_idx = (uint32_t)e->client_idx;

    u380_dma_publish_barrier();

    u380_dma2_mmio_t *d2 = dma2_mmio();
    d2->sg_desc_addr  = u380_n22_cpu_to_dma_bus((uint32_t)(uintptr_t)sg);
    d2->sg_desc_count = (payload_len > 0U) ? 2U : 1U;
    d2->client_idx    = (uint32_t)e->client_idx;
    d2->ctrl          = U380_DMA2_CTRL_SG_START | U380_DMA2_CTRL_ASYNC | U380_DMA2_CTRL_IRQ_EN;

    g_dma2_submitted++;
    ctx->dma2_job_seq = g_dma2_submitted;
    ctx->action = action;
    ctx->state = U380_PKT_STATE_WAIT_DMA2;
}

/* ---- Control Invalidation Drain (Single Writer: HIGH_DATA ONLY) ---- */
static void drain_ctrl_invalidations(void) {
    n22_pipe_ctrl_t *ctrl = pipe_ctrl();
    while (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
        uint32_t idx = ctrl->ctrl_inv_cons & (N22_PIPE_MAX_CTRL_INV - 1U);
        n22_pipe_ctrl_inv_t inv = ctrl->ctrl_inv_ring[idx];

        if (inv.kind == N22_PIPE_INV_FLOW_EVICT) {
            cache_evict_entry(inv.entry_idx);
            for (uint32_t s = 0U; s < N22_PIPE_ENTRY_SLOT_COUNT; ++s) {
                if (g_eslots[s].in_use && g_eslots[s].entry_idx == inv.entry_idx) {
                    g_eslots[s].stale = 1U;
                }
            }
        } else if (inv.kind == N22_PIPE_INV_CLIENT_GEN) {
            if (inv.client_idx < NAT_MAX_CLIENTS) {
                client_table()[inv.client_idx].client_gen = (uint8_t)inv.new_client_gen;
                cache_evict_client(inv.client_idx);
            }
        } else if (inv.kind == N22_PIPE_INV_FULL_REBUILD) {
            cache_evict_all();
            g_full_inv_epoch++;
            for (uint32_t s = 0U; s < N22_PIPE_ENTRY_SLOT_COUNT; ++s) {
                if (g_eslots[s].in_use) {
                    g_eslots[s].stale = 1U;
                }
            }
        }
        ctrl->ctrl_inv_cons++;
    }
    g_ctrl_inv_flagged = 0U;
}

/* ---- Task 0: HIGH_RSP (Reap DMA1 RSP + DMA2 done + Flag Ctrl Inv; NEVER touches SW cache) ---- */
static void task_high_rsp(uint32_t events, void *arg) {
    (void)events;
    (void)arg;
    n22_pipe_ctrl_t *ctrl = pipe_ctrl();
    u380_cmdq_mmio_t *cq = cmdq_mmio();
    u380_dma2_mmio_t *d2 = dma2_mmio();
    ctrl->high_rsp_runs++;

    /* Busy-mode polling discipline: keep IRQ_ARM=0 while actively running */
    cq->irq_arm = 0U;

    /* 1. Reap small batch (up to 8) of DMA1 RSP descriptors */
    uint32_t rsp_prod = cq->rsp_prod;
    if (rsp_prod != g_rsp_cons) {
        u380_dma_acquire_barrier();
        uint32_t reaped = 0U;
        while (g_rsp_cons != rsp_prod && reaped < 16U) {
            uint32_t ridx = g_rsp_cons & (U380_CMDQ_DEFAULT_DEPTH - 1U);
            u380_rsp_desc_t r = rsp_ring()[ridx];
            g_rsp_cons++;
            reaped++;
            ctrl->dma1_rsps_reaped++;

            if (r.queue_epoch != PIPE_QUEUE_EPOCH) continue;
            uint32_t sid = r.cookie & 0xFFU;
            uint32_t gen = (r.cookie >> 8) & 0xFFFFU;
            if (sid < N22_PIPE_ENTRY_SLOT_COUNT && g_eslots[sid].in_use && g_eslots[sid].gen == gen) {
                g_eslots[sid].rsp_ready  = 1U;
                g_eslots[sid].rsp_status = r.status;
                g_eslots[sid].rsp_detail = r.detail;
            }
        }
        cq->rsp_cons = g_rsp_cons;
        n22_sched_post(&g_sched, PIPE_TID_HIGH_DATA, PIPE_EV_WORK);
        if (cq->rsp_prod != g_rsp_cons) {
            n22_sched_post(&g_sched, PIPE_TID_HIGH_RSP, PIPE_EV_WORK);
        }
    }

    /* 2. Reap completed DMA2 egress jobs & free packet contexts */
    uint32_t d2_done = d2->completed_cnt;
    if (d2_done != g_dma2_reaped) {
        uint32_t cyc = n22_sched_mcycle();
        n22_pkt_ctx_t *pool = pkt_ctx_pool();
        for (uint32_t cid = 0U; cid < N22_PIPE_PKT_CTX_COUNT; ++cid) {
            if (pool[cid].state == U380_PKT_STATE_WAIT_DMA2 &&
                pool[cid].dma2_job_seq <= d2_done) {
                uint32_t pid = pool[cid].pkt_id;
                n22_pipe_pkt_res_t *res = &ctrl->pkt_res[pid];
                res->action        = pool[cid].action;
                res->is_warmup     = pool[cid].is_warmup;
                res->entry_idx     = pool[cid].entry_idx;
                res->cookie        = pool[cid].cookie;
                res->dma2_job_seq  = pool[cid].dma2_job_seq;
                res->t_publish_cyc = pool[cid].t_publish_cyc;
                res->t_egress_cyc  = cyc;
                res->done          = 1U;
                g_completed_pkts++;
                free_pkt_ctx(cid);
            }
        }
        g_dma2_reaped = d2_done;
        if (d2->status & U380_DMA2_STAT_DONE) {
            d2->status = U380_DMA2_STAT_DONE;
        }
        /* Freed contexts may unblock backpressured RX */
        if (ctrl->rx_cons != ctrl->rx_prod) {
            n22_sched_post(&g_sched, PIPE_TID_HIGH_DATA, PIPE_EV_WORK);
        }
        if (g_completed_pkts >= ctrl->target_rx_count &&
            ctrl->ctrl_inv_cons >= ctrl->target_ctrl_inv_count &&
            g_active_ctx_cnt == 0U &&
            g_free_eslot_mask == ((1U << N22_PIPE_ENTRY_SLOT_COUNT) - 1U)) {
            n22_sched_post(&g_sched, PIPE_TID_LOW_DIAG, PIPE_EV_WORK);
        }
    }

    /* 3. Flag pending control invalidations (NEVER modify SW cache here!) */
    if (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
        g_ctrl_inv_flagged = 1U;
        n22_sched_post(&g_sched, PIPE_TID_HIGH_DATA, PIPE_EV_WORK);
    }

    /* 4. Check for new RX work */
    if (ctrl->rx_cons != ctrl->rx_prod) {
        n22_sched_post(&g_sched, PIPE_TID_HIGH_DATA, PIPE_EV_WORK);
    }
}

/* ---- Task 1: HIGH_DATA (Single Writer to SW Elephant Cache + Single CMD Publisher) ---- */
static void task_high_data(uint32_t events, void *arg) {
    (void)events;
    (void)arg;
    n22_pipe_ctrl_t *ctrl = pipe_ctrl();
    u380_cmdq_mmio_t *cq = cmdq_mmio();
    n22_pkt_ctx_t *pool = pkt_ctx_pool();
    ctrl->high_data_runs++;

    /* Step A: Apply any pending control invalidations BEFORE any lookup or cache fill */
    if (g_ctrl_inv_flagged || ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
        drain_ctrl_invalidations();
    }

    /* Step B: Resume ready WAIT_ENTRY contexts in strict arrival_seq order (preserves per-flow order) */
    for (;;) {
        uint32_t best_cid = 0xFFFFFFFFU;
        uint32_t best_seq = 0xFFFFFFFFU;
        for (uint32_t cid = 0U; cid < N22_PIPE_PKT_CTX_COUNT; ++cid) {
            if (pool[cid].state == U380_PKT_STATE_WAIT_ENTRY) {
                uint32_t sid = pool[cid].entry_slot;
                if (sid < N22_PIPE_ENTRY_SLOT_COUNT && g_eslots[sid].rsp_ready) {
                    if (pool[cid].arrival_seq < best_seq) {
                        best_seq = pool[cid].arrival_seq;
                        best_cid = cid;
                    }
                }
            }
        }
        if (best_cid == 0xFFFFFFFFU) break;

        n22_pkt_ctx_t *ctx = &pool[best_cid];
        uint32_t sid = ctx->entry_slot;
        entry_slot_meta_t *es = &g_eslots[sid];
        ctx->t_resume_cyc = n22_sched_mcycle();

        if (es->rsp_status != U380_RSP_OK) {
            /* Fault path: zero ghost egress, reclaim context + entry slot */
            ctrl->fault_punts++;
            n22_pipe_pkt_res_t *res = &ctrl->pkt_res[ctx->pkt_id];
            res->action        = N22_PIPE_ACT_PUNT_FAULT;
            res->is_warmup     = ctx->is_warmup;
            res->entry_idx     = ctx->entry_idx;
            res->cookie        = ctx->cookie;
            res->dma2_job_seq  = 0U;
            res->t_publish_cyc = ctx->t_publish_cyc;
            res->t_egress_cyc  = ctx->t_resume_cyc;
            res->done          = 1U;
            g_completed_pkts++;
            release_entry_slot_ref(sid);
            free_pkt_ctx(best_cid);
            g_med_punt_pending++;
            n22_sched_post(&g_sched, PIPE_TID_MED_CTRL, PIPE_EV_WORK);
            continue;
        }

        const nat_hot_entry_t *e = entry_slot_buf(sid);
        uint32_t is_stale = es->stale || (ctx->start_full_inv_epoch != g_full_inv_epoch);
        if (!is_stale) {
            if ((e->flags & NAT_FLAG_VALID) == 0U || e->client_idx >= NAT_MAX_CLIENTS) {
                is_stale = 1U;
            } else {
                volatile nat_client_entry_t *cl = &client_table()[e->client_idx];
                if ((cl->flags & 1U) == 0U || cl->client_gen != e->client_gen) {
                    is_stale = 1U;
                }
            }
        }

        if (is_stale) {
            /* Q6: Reject stale RSP — do NOT fill SW Elephant Cache, zero ghost egress */
            ctrl->stale_rsp_rejected++;
            n22_pipe_pkt_res_t *res = &ctrl->pkt_res[ctx->pkt_id];
            res->action        = N22_PIPE_ACT_PUNT_STALE;
            res->is_warmup     = ctx->is_warmup;
            res->entry_idx     = ctx->entry_idx;
            res->cookie        = ctx->cookie;
            res->dma2_job_seq  = 0U;
            res->t_publish_cyc = ctx->t_publish_cyc;
            res->t_egress_cyc  = ctx->t_resume_cyc;
            res->done          = 1U;
            g_completed_pkts++;
            release_entry_slot_ref(sid);
            free_pkt_ctx(best_cid);
            g_med_punt_pending++;
            n22_sched_post(&g_sched, PIPE_TID_MED_CTRL, PIPE_EV_WORK);
            continue;
        }

        /* Valid fresh entry: single writer fills SW Elephant Cache once per entry slot
         * (with thrash-aware bypass; deduped flows with refcnt > 1 are always admitted). */
        if (!es->filled_cache) {
            if (cache_insert(ctx->entry_idx, e, (es->refcnt > 1U) ? 1 : 0)) {
                ctrl->cache_fills++;
            }
            es->filled_cache = 1U;
        }

        submit_dnat_dma2_egress(best_cid, e, N22_PIPE_ACT_FWD_MISS);
        ctx->entry_slot = 0xFFFFFFFFU;
        release_entry_slot_ref(sid);
    }

    /* Step C: Admit new RX packets from rx_ring (non-blocking: miss yields, hits continue!) */
    uint32_t published_any = 0U;
    while (ctrl->rx_cons != ctrl->rx_prod) {
        if (g_free_ctx_mask == 0U) {
            ctrl->backpressure_stalls++;
            break;
        }
        uint32_t ridx = ctrl->rx_cons & (N22_PIPE_MAX_PKTS - 1U);
        n22_pipe_rx_desc_t rx = ctrl->rx_ring[ridx];
        uint32_t inject_bad = (rx.flags & 2U) ? 1U : 0U;

        /* 1. Check same-entry in-flight dedup (also enforces strict per-flow ordering) */
        uint32_t inflight_sid = inject_bad ? 0xFFFFFFFFU : find_inflight_eslot(rx.entry_idx);
        if (inflight_sid != 0xFFFFFFFFU) {
            uint32_t cid = alloc_pkt_ctx();
            n22_pkt_ctx_t *ctx = &pool[cid];
            ctx->state                = U380_PKT_STATE_WAIT_ENTRY;
            ctx->ctx_gen              = ++g_ctx_gen;
            ctx->pkt_id               = rx.pkt_id;
            ctx->entry_idx            = rx.entry_idx;
            ctx->rx_ddr_addr          = N22_PIPE_RX_POOL_BASE + rx.pkt_id * N22_PIPE_PKT_STRIDE;
            ctx->egress_ddr_addr      = N22_PIPE_EGRESS_POOL_BASE + rx.pkt_id * N22_PIPE_PKT_STRIDE;
            ctx->pkt_len              = rx.pkt_len;
            ctx->is_warmup            = (rx.flags & 1U) ? 1U : 0U;
            ctx->inject_bad_addr      = 0U;
            ctx->entry_slot           = inflight_sid;
            ctx->cookie               = g_eslots[inflight_sid].cookie;
            ctx->start_full_inv_epoch = g_full_inv_epoch;
            ctx->arrival_seq          = ++g_arrival_seq;
            ctx->dma2_job_seq         = 0U;
            ctx->t_publish_cyc        = n22_sched_mcycle();

            g_eslots[inflight_sid].refcnt++;
            ctrl->dma1_dedup_hits++;
            g_sched.fsm_yields++;
            ctrl->rx_cons++;
            continue;
        }

        /* 2. Lookup SW Elephant Cache (fast hit path — bypasses DMA1 completely!) */
        const nat_hot_entry_t *cached = inject_bad ? (const nat_hot_entry_t *)0
                                                   : cache_lookup(rx.entry_idx);
        if (cached != (const nat_hot_entry_t *)0) {
            uint32_t cid = alloc_pkt_ctx();
            n22_pkt_ctx_t *ctx = &pool[cid];
            ctx->state                = U380_PKT_STATE_RX_READY;
            ctx->ctx_gen              = ++g_ctx_gen;
            ctx->pkt_id               = rx.pkt_id;
            ctx->entry_idx            = rx.entry_idx;
            ctx->rx_ddr_addr          = N22_PIPE_RX_POOL_BASE + rx.pkt_id * N22_PIPE_PKT_STRIDE;
            ctx->egress_ddr_addr      = N22_PIPE_EGRESS_POOL_BASE + rx.pkt_id * N22_PIPE_PKT_STRIDE;
            ctx->pkt_len              = rx.pkt_len;
            ctx->is_warmup            = (rx.flags & 1U) ? 1U : 0U;
            ctx->inject_bad_addr      = 0U;
            ctx->entry_slot           = 0xFFFFFFFFU;
            ctx->cookie               = 0U;
            ctx->start_full_inv_epoch = g_full_inv_epoch;
            ctx->arrival_seq          = ++g_arrival_seq;
            ctx->t_publish_cyc        = 0U;

            ctrl->cache_hits++;
            submit_dnat_dma2_egress(cid, cached, N22_PIPE_ACT_FWD_HIT);
            ctrl->rx_cons++;
            continue;
        }

        /* 3. Cache MISS: allocate entry slot & check CMD ring space before consuming RX */
        uint32_t used_cmds = g_cmd_prod - cq->cmd_cons;
        if (g_free_eslot_mask == 0U || used_cmds >= U380_CMDQ_DEFAULT_DEPTH) {
            ctrl->backpressure_stalls++;
            break;
        }

        uint32_t cid = alloc_pkt_ctx();
        uint32_t sid = alloc_entry_slot();
        uint32_t gen = (++g_eslot_gen) & 0xFFFFU;
        if (gen == 0U) gen = (++g_eslot_gen) & 0xFFFFU;
        uint32_t cookie = (gen << 8) | (sid & 0xFFU);

        entry_slot_meta_t *es = &g_eslots[sid];
        es->in_use          = 1U;
        es->entry_idx       = rx.entry_idx;
        es->gen             = gen;
        es->cookie          = cookie;
        es->rsp_ready       = 0U;
        es->rsp_status      = 0U;
        es->rsp_detail      = 0U;
        es->stale           = 0U;
        es->filled_cache    = 0U;
        es->refcnt          = 1U;
        es->inject_bad_addr = inject_bad;

        n22_pkt_ctx_t *ctx = &pool[cid];
        ctx->state                = U380_PKT_STATE_WAIT_ENTRY;
        ctx->ctx_gen              = ++g_ctx_gen;
        ctx->pkt_id               = rx.pkt_id;
        ctx->entry_idx            = rx.entry_idx;
        ctx->rx_ddr_addr          = N22_PIPE_RX_POOL_BASE + rx.pkt_id * N22_PIPE_PKT_STRIDE;
        ctx->egress_ddr_addr      = N22_PIPE_EGRESS_POOL_BASE + rx.pkt_id * N22_PIPE_PKT_STRIDE;
        ctx->pkt_len              = rx.pkt_len;
        ctx->is_warmup            = (rx.flags & 1U) ? 1U : 0U;
        ctx->inject_bad_addr      = inject_bad;
        ctx->entry_slot           = sid;
        ctx->cookie               = cookie;
        ctx->start_full_inv_epoch = g_full_inv_epoch;
        ctx->arrival_seq          = ++g_arrival_seq;
        ctx->dma2_job_seq         = 0U;
        ctx->t_publish_cyc        = n22_sched_mcycle();

        /* Publish 32 B DMA1 COPY command (DDR nat_hot_entry -> DLM entry result slot) */
        u380_cmd_desc_t *cd = &cmd_ring()[g_cmd_prod & (U380_CMDQ_DEFAULT_DEPTH - 1U)];
        cd->cookie      = cookie;
        cd->opcode      = U380_CMD_OP_COPY;
        cd->priority    = U380_CMD_PRIO_HIGH;
        cd->flags       = 0U;
        cd->src_addr    = inject_bad ? FAULT_UNMAPPED_ADDR
                                     : (DDR_NAT_HOT_BASE_ADDR + rx.entry_idx * 32U);
        cd->dst_addr    = u380_n22_cpu_to_dma_bus(U380_DLM_ENTRY_SLOTS_ADDR + sid * 32U);
        cd->length      = 32U;
        cd->param0      = 0U;
        cd->param1      = 0U;
        cd->queue_epoch = PIPE_QUEUE_EPOCH;

        g_cmd_prod++;
        published_any = 1U;
        ctrl->cache_misses++;
        ctrl->dma1_cmds_issued++;
        g_sched.fsm_yields++;
        ctrl->rx_cons++;
        /* Non-blocking: immediately continue loop so subsequent cache-hit packets execute NOW! */
    }

    if (published_any) {
        u380_dma_publish_barrier();
        cq->cmd_prod = g_cmd_prod;
        cq->doorbell = 1U;
    }

    if (g_completed_pkts >= ctrl->target_rx_count &&
        ctrl->ctrl_inv_cons >= ctrl->target_ctrl_inv_count &&
        g_active_ctx_cnt == 0U &&
        g_free_eslot_mask == ((1U << N22_PIPE_ENTRY_SLOT_COUNT) - 1U)) {
        n22_sched_post(&g_sched, PIPE_TID_LOW_DIAG, PIPE_EV_WORK);
    }
}

/* ---- Task 2: MED_CTRL (PUNT / Control Accounting) ---- */
static void task_med_ctrl(uint32_t events, void *arg) {
    (void)events;
    (void)arg;
    n22_pipe_ctrl_t *ctrl = pipe_ctrl();
    ctrl->med_ctrl_runs++;
    g_med_punt_pending = 0U;
    n22_sched_post(&g_sched, PIPE_TID_LOW_DIAG, PIPE_EV_WORK);
}

/* ---- Task 3: LOW_DIAG (Bounded Watermark & Resource Closure Telemetry) ---- */
static void task_low_diag(uint32_t events, void *arg) {
    (void)events;
    (void)arg;
    n22_pipe_ctrl_t *ctrl = pipe_ctrl();
    ctrl->low_diag_runs++;

    uint32_t su_used = 0U, su_free = 0U;
    n22_stack_watermark_query(&su_used, &su_free, (uint32_t *)0);
    ctrl->stack_used_bytes = su_used;
    ctrl->stack_free_bytes = su_free;

    if (g_completed_pkts >= ctrl->target_rx_count &&
        ctrl->ctrl_inv_cons >= ctrl->target_ctrl_inv_count &&
        g_active_ctx_cnt == 0U &&
        g_free_eslot_mask == ((1U << N22_PIPE_ENTRY_SLOT_COUNT) - 1U)) {
        g_pipe_done = 1U;
    }
}

/* ---- Hardware Machine External Interrupt Handler (1-level non-nested) ---- */
void n22_irq_handler(void) {
    uint32_t mcause = 0U;
    __asm__ volatile("csrr %0, mcause" : "=r"(mcause));
    if ((mcause & 0x80000000U) == 0U) {
        /* Unexpected synchronous trap -> record and halt */
        n22_pipe_ctrl_t *ctrl = pipe_ctrl();
        ctrl->fail_stage = 0xEEU;
        ctrl->fail_detail = mcause;
        *(volatile uint32_t *)(uintptr_t)TRACE_EXIT_MMIO = 1U;
        for (;;) { __asm__ volatile("wfi"); }
    }

    uint32_t t0 = n22_sched_irq_enter(&g_sched);
    n22_pipe_ctrl_t *ctrl = pipe_ctrl();
    u380_cmdq_mmio_t *cq = cmdq_mmio();
    ctrl->irq_count++;

    /* Disarm idle IRQ on wakeup (switch back to busy-mode active polling) */
    cq->irq_arm = 0U;
    if (cq->irq_status & (U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED)) {
        cq->irq_ack = U380_CMDQ_IRQ_FAULT | U380_CMDQ_IRQ_QUIESCED;
    }

    /* Ack DMA2 level DONE IRQ before mret so task_high_rsp runs without re-entry */
    u380_dma2_mmio_t *d2 = dma2_mmio();
    if (d2->status & U380_DMA2_STAT_DONE) {
        d2->status = U380_DMA2_STAT_DONE;
    }

    /* Clear host doorbell pending flag */
    if (ctrl->host_irq_pending) {
        ctrl->host_irq_pending = 0U;
    }

    /* Ack local external IRQ bridge */
    *(volatile uint32_t *)(uintptr_t)LOCAL_IRQ_ACK_MMIO = 1U;

    /* Post HIGH_RSP (and HIGH_DATA if RX/ctrl arrived) */
    n22_sched_post_from_isr(&g_sched, PIPE_TID_HIGH_RSP, PIPE_EV_IRQ);
    if (ctrl->rx_cons != ctrl->rx_prod || ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
        n22_sched_post_from_isr(&g_sched, PIPE_TID_HIGH_DATA, PIPE_EV_IRQ);
    }

    n22_sched_on_irq_exit(&g_sched, t0);
}

void n22_sched_irq_tail(void) {
    n22_sched_on_trap_tail(&g_sched);
}

/* ---- Hardware Initialization ---- */
static void cmdq_init_hw(void) {
    u380_cmdq_mmio_t *cq = cmdq_mmio();
    cq->ctrl = U380_CMDQ_CTRL_RESET;
    cq->queue_epoch    = PIPE_QUEUE_EPOCH;
    cq->cmd_base       = u380_n22_cpu_to_dma_bus(U380_DLM_CMD_RING_ADDR);
    cq->cmd_log2_depth = U380_CMDQ_DEFAULT_LOG2_DEPTH;
    cq->rsp_base       = u380_n22_cpu_to_dma_bus(U380_DLM_RSP_RING_ADDR);
    cq->rsp_log2_depth = U380_CMDQ_DEFAULT_LOG2_DEPTH;
    cq->cmd_prod       = 0U;
    cq->rsp_cons       = 0U;
    cq->irq_threshold  = 1U;
    cq->irq_timeout_cyc = 0U;
    cq->irq_arm        = 0U;
    cq->irq_enable     = U380_CMDQ_IRQ_RSP_NONEMPTY | U380_CMDQ_IRQ_FAULT;
    cq->ctrl           = U380_CMDQ_CTRL_ENABLE;
}

static uint32_t count_bits_16(uint32_t mask) {
    uint32_t c = 0U;
    for (uint32_t i = 0U; i < 16U; ++i) {
        if (mask & (1U << i)) c++;
    }
    return c;
}

/* ---- Entry Point ---- */
int main(void) {
    n22_pipe_ctrl_t *ctrl = pipe_ctrl();

    /* Initialize static pools */
    zero_words_u32((volatile uint32_t *)(uintptr_t)U380_DLM_PKT_CTX_POOL_ADDR,
                   U380_DLM_PKT_CTX_POOL_BYTES / 4U);
    zero_words_u32((volatile uint32_t *)(uintptr_t)U380_DLM_ENTRY_SLOTS_ADDR,
                   U380_DLM_ENTRY_SLOTS_BYTES / 4U);
    zero_words_u32((volatile uint32_t *)(uintptr_t)DLM_SW_CACHE_ADDR,
                   sizeof(pipe_sw_cache_t) / 4U);
    zero_words_u32((volatile uint32_t *)g_eslots, sizeof(g_eslots) / 4U);

    g_free_ctx_mask   = (1U << N22_PIPE_PKT_CTX_COUNT) - 1U;
    g_free_eslot_mask = (1U << N22_PIPE_ENTRY_SLOT_COUNT) - 1U;
    g_active_ctx_cnt  = 0U;
    g_peak_active_ctx = 0U;
    g_cmd_prod        = 0U;
    g_rsp_cons        = 0U;
    g_eslot_gen       = 0U;
    g_ctx_gen         = 0U;
    g_arrival_seq     = 0U;
    g_full_inv_epoch  = 1U;
    g_dma2_submitted  = 0U;
    g_dma2_reaped     = 0U;
    g_completed_pkts  = 0U;
    g_ctrl_inv_flagged = 0U;
    g_pipe_done       = 0U;
    g_med_punt_pending = 0U;

    /* Initialize 3-tier RTC scheduler */
    n22_sched_init(&g_sched);
    n22_sched_register(&g_sched, PIPE_TID_HIGH_RSP,  N22_PRIO_HIGH, 8U,  task_high_rsp,  (void *)0);
    n22_sched_register(&g_sched, PIPE_TID_HIGH_DATA, N22_PRIO_HIGH, 16U, task_high_data, (void *)0);
    n22_sched_register(&g_sched, PIPE_TID_MED_CTRL,  N22_PRIO_MED,  4U,  task_med_ctrl,  (void *)0);
    n22_sched_register(&g_sched, PIPE_TID_LOW_DIAG,  N22_PRIO_LOW,  2U,  task_low_diag,  (void *)0);

    /* Configure DMA1 CMD/RSP hardware */
    cmdq_init_hw();

    /* Install trap vector and enable Machine External Interrupt (mie.MEIE = bit 11) */
    extern void _n22_trap_entry(void);
    __asm__ volatile("csrw mtvec, %0" :: "r"((uint32_t)(uintptr_t)_n22_trap_entry));
    __asm__ volatile("csrs mie, %0" :: "r"(1U << 11));
    n22_irq_enable();

    /* Signal VP++ host that firmware is armed and ready */
    ctrl->fw_ready = 1U;

    u380_cmdq_mmio_t *cq = cmdq_mmio();
    u380_dma2_mmio_t *d2 = dma2_mmio();

    /* Main event-driven RTC loop with Q7 arm -> fence -> recheck -> WFI */
    while (!g_pipe_done) {
        /* Active busy-mode polling while work is pending */
        if (cq->rsp_prod != g_rsp_cons || d2->completed_cnt != g_dma2_reaped ||
            ctrl->rx_cons != ctrl->rx_prod || ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod) {
            n22_sched_post(&g_sched, PIPE_TID_HIGH_RSP, PIPE_EV_WORK);
        }

        if (n22_sched_any_ready_nolock(&g_sched)) {
            n22_sched_run_once(&g_sched);
            continue;
        }

        if (g_pipe_done) break;

        /* Q7 Idle Entry: disable MIE -> arm IRQ -> fence iorw,iorw -> recheck -> WFI */
        uint32_t prev_mstatus = n22_irq_save();
        cq->irq_arm = 1U;
        ctrl->irq_arm_count++;
        u380_dma_io_mb();

        uint32_t has_work = n22_sched_any_ready_nolock(&g_sched) ||
                            (cq->rsp_prod != g_rsp_cons) ||
                            (d2->completed_cnt != g_dma2_reaped) ||
                            (ctrl->rx_cons != ctrl->rx_prod) ||
                            (ctrl->ctrl_inv_cons != ctrl->ctrl_inv_prod);
        if (has_work) {
            cq->irq_arm = 0U;
            n22_irq_restore(prev_mstatus);
            n22_sched_post(&g_sched, PIPE_TID_HIGH_RSP, PIPE_EV_WORK);
            continue;
        }

        g_sched.wfi_count++;
        ctrl->wfi_count = g_sched.wfi_count;
        __asm__ volatile("wfi" ::: "memory");
        n22_irq_restore(prev_mstatus);
    }

    /* Final resource closure & telemetry snapshot */
    uint32_t su_used = 0U, su_free = 0U;
    n22_stack_watermark_query(&su_used, &su_free, (uint32_t *)0);
    ctrl->dma1_busy_wait_cycles = 0U;
    ctrl->free_ctx_end          = count_bits_16(g_free_ctx_mask);
    ctrl->free_entry_slots_end  = count_bits_16(g_free_eslot_mask);
    ctrl->inflight_end          = g_cmd_prod - g_rsp_cons;
    ctrl->src_slots_unreclaimed = ctrl->rx_prod - ctrl->rx_cons;
    ctrl->peak_active_ctx       = g_peak_active_ctx;
    ctrl->wfi_count             = g_sched.wfi_count;
    ctrl->fsm_yields            = g_sched.fsm_yields;
    ctrl->stack_used_bytes      = su_used;
    ctrl->stack_free_bytes      = su_free;
    u380_dma_io_mb();
    ctrl->done_magic            = N22_PIPE_DONE_MAGIC;

    *(volatile uint32_t *)(uintptr_t)TRACE_EXIT_MMIO = 0U;
    for (;;) { __asm__ volatile("wfi"); }
    return 0;
}
