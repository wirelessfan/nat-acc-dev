#!/usr/bin/env python3
"""Permanent CMDQ high-miss boundary & invariant guard.

Extracts the real production CMDQ functions directly from
`u380_vp/firmware/n22_sdio_fw.c` and compiles a deterministic host C11 harness
with mock MMIO + DLM verifying all required boundary invariants:
  1. Batch sizes 1 / 2 / near-ring-capacity (30-32) / partial tail & cached cmd_cons.
  2. Same-entry multi-waiter dedup (waiter_mask wake in arrival order + late READY join).
  3. Multiple RSPs in a single reap / same-cycle completion (single RSP_CONS update).
  4. Full CMD/RSP ring + u32 index wraparound (0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000).
  5. Mid-flight flow / client / static / full invalidation (stale + inv_dirty + no cache poison).
  6. Error RSP interleaved with normal RSPs (status err & short completed_bytes isolated).
  7. Busy/idle transition RSP arrival (arm -> fence -> recheck race + idle event-bit 2U reap).
  8. Late / stale RSP after epoch bump or cookie mismatch (dropped safely, rsp_cons advances).
  9. Strict-align 2-mod-4 trimmed header copy (cmdq_copy_hdr_a2) across lengths 0..64 with canaries.
 10. MED_UL vs HIGH_DL preemption atomicity (sdi1_task_med_ul lock + drain_ul_step_if_ready):
     zero duplicate (owner_id, generation) releases and zero leaked UL owners.
"""
from __future__ import annotations

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FW_PATH = ROOT / "firmware" / "n22_sdio_fw.c"


def extract_function(src: str, name: str) -> str:
    m = re.search(r"^static [^\n]*\b" + re.escape(name) + r"\([^;]*?\)\s*\{", src, re.M)
    if not m:
        raise RuntimeError(f"Function not found in {FW_PATH}: {name}")
    start = src.index("{", m.start())
    depth = 1
    end = start + 1
    while depth:
        ch = src[end]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
        end += 1
    return src[m.start():end]


def build_harness(src: str) -> str:
    # Extract exact production typedefs & CMDQ globals
    ty_start = src.index("typedef struct {\n    uint32_t fid;")
    ty_end = src.index("static nat_sw_elephant_cache_t *g_sw_cache_global = 0;", ty_start)
    ty_end += len("static nat_sw_elephant_cache_t *g_sw_cache_global = 0;")
    cmdq_types_and_globals = src[ty_start:ty_end]

    funcs = [
        "cmdq_ctz16",
        "cmdq_copy_hdr_a2",
        "cmdq_has_rsp",
        "cmdq_handle_async_rsp",
        "cmdq_reap_rsps",
        "cmdq_submit_copy",
        "cmdq_find_active_eslot_for_idx",
        "cmdq_alloc_eslot",
        "cmdq_alloc_ctx",
        "cmdq_park_finish",
        "drain_ctrl_inv_ring",
        "drain_ul_step_if_ready",
        "sdi1_task_med_ul",
    ]
    med_ul_src = extract_function(src, "sdi1_task_med_ul")
    lock_pos = med_ul_src.find("n22_sched_lock(")
    deq_pos = med_ul_src.find("if (!ul_st->active)")
    if lock_pos < 0 or deq_pos < 0 or lock_pos > deq_pos:
        raise RuntimeError(
            "Invariant 10 violation: sdi1_task_med_ul must acquire n22_sched_lock() "
            "before dequeuing ul_st (!ul_st->active) to prevent HIGH_DL preemption race"
        )
    extracted = "\n\n".join(extract_function(src, n) for n in funcs)

    # Redirect fixed hardware/DLM addresses in extracted code to host mock buffers
    replacements = [
        ("(u380_cmd_desc_t *)(uintptr_t)U380_DLM_CMD_RING_ADDR", "g_mock_cmd_ring"),
        ("(const u380_rsp_desc_t *)(uintptr_t)U380_DLM_RSP_RING_ADDR", "(const u380_rsp_desc_t *)g_mock_rsp_ring"),
        ("(const volatile nat_client_entry_t *)(uintptr_t)(SRAM_BASE + SRAM_CLIENT_OFFSET)", "(const volatile nat_client_entry_t *)g_mock_clients"),
        ("(const volatile nat_static_rule_t *)(uintptr_t)(SRAM_BASE + SRAM_STATIC_OFFSET)", "(const volatile nat_static_rule_t *)g_mock_srules"),
    ]
    for old, new in replacements:
        extracted = extracted.replace(old, new)

    return f'''#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nat_dataplane_spec_v06_3.h"
#include "n22_sdio_abi.h"
#include "u380_cmd_rsp_ssot.h"

typedef uint16_t __attribute__((__may_alias__)) u16_alias_t;
typedef uint32_t __attribute__((__may_alias__)) u32_alias_t;

#define SDI1_DL_CTX_COUNT 16U
#define SDI1_DL_CTX_FREE       0U
#define SDI1_DL_CTX_WAIT_ENTRY 1U
#define SDI1_DL_CTX_READY      2U
#define SDI1_ESLOT_FREE        0U
#define SDI1_ESLOT_INFLIGHT    1U
#define SDI1_ESLOT_READY       2U
#define SDI1_ESLOT_ERR         3U
#define DDR_NAT_HOT_BASE       0x80000000U
#define SRAM_BASE              0x20000000U
#define SRAM_CLIENT_OFFSET     0x00001000U
#define SRAM_STATIC_OFFSET     0x00002000U

static uint32_t g_sw_cache_insert_cnt = 0U;
static uint16_t g_sw_cache_last_idx   = 0xFFFFU;

typedef struct {{
    uint32_t count;
    uint32_t cached_gen;
    uint32_t refresh_cnt;
}} sdi1_static_cache_t;

typedef struct {{
    uint8_t  is_static;
    uint8_t  client_idx;
    uint8_t  inv_dirty;
    uint16_t entry_idx;
}} sdio_wait_frame_t;

static sdio_wait_frame_t g_sdio_wait_q[SDI1_SDIO_WAIT_SLOT_COUNT];
static uint32_t g_sdio_wait_head = 0U;
static uint32_t g_sdio_wait_tail = 0U;

static u380_cmdq_mmio_t g_mock_mmio;
static u380_cmd_desc_t  g_mock_cmd_ring[U380_CMDQ_DEFAULT_DEPTH];
static u380_rsp_desc_t  g_mock_rsp_ring[U380_CMDQ_DEFAULT_DEPTH];
static nat_hot_entry_t  g_mock_eslots[SDI1_DL_CTX_COUNT];
static nat_client_entry_t g_mock_clients[16];
static n22_sdio_ctrl_t  g_mock_ctrl;
static nat_sw_elephant_cache_t g_mock_cache;
static sdi1_static_cache_t g_mock_sc;

static uint32_t g_mock_auto_drain_on_full = 0U;
static uint32_t g_mock_full_stalls = 0U;


static inline void set_phase(uint32_t p) {{ (void)p; }}

static inline void sw_cache_insert(nat_sw_elephant_cache_t *c, uint16_t idx, uint32_t now_tick, const nat_hot_entry_t *e) {{
    (void)now_tick;
    uint32_t set = idx & (NAT_SW_ELEPHANT_SETS - 1U);
    c->valid_mask[set] |= 1U;
    c->tag_idx[set][0] = idx;
    c->data[set][0] = *e;
    g_sw_cache_insert_cnt++;
    g_sw_cache_last_idx = idx;
}}

static void static_cache_refresh(sdi1_static_cache_t *sc, uint32_t count, uint32_t gen) {{
    sc->count = count;
    sc->cached_gen = gen;
    sc->refresh_cnt++;
}}

{cmdq_types_and_globals}

static sdi1_dl_miss_ctx_t g_mock_ctx_pool[SDI1_DL_CTX_COUNT];

static inline u380_cmdq_mmio_t *cmdq_mmio(void) {{
    if (g_mock_auto_drain_on_full) {{
        uint32_t inflight = (uint32_t)(g_cmdq_cmd_prod - g_mock_mmio.cmd_cons);
        if (inflight >= CMDQ_RING_DEPTH) {{
            g_mock_full_stalls++;
            g_mock_mmio.cmd_cons += 4U;
        }}
    }}
    return &g_mock_mmio;
}}
static inline sdi1_dl_miss_ctx_t *dl_ctx_pool(void) {{ return g_mock_ctx_pool; }}
static inline nat_hot_entry_t *dl_eslot_buf(uint32_t eidx) {{ return &g_mock_eslots[eidx]; }}

/* --- Invariant 10: MED_UL vs HIGH_DL preemption & UL owner lifecycle mocks --- */
typedef struct ul_parser_state_s {{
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
}} ul_parser_state_t;

typedef struct {{
    uint32_t dummy;
}} tx_pool_state_t;

typedef struct {{
    n22_sdio_ctrl_t         *ctrl;
    nat_sw_elephant_cache_t *sw_cache;
    sdi1_static_cache_t     *sc;
    tx_pool_state_t         *tx_pool;
    ul_parser_state_t       *ul_st;
    uint32_t                *dtd_slot_cursor;
    uint32_t                *dtd_submitted;
    uint32_t                 is_active;
}} sdi1_sched_ctx_t;

enum {{
    N22_PRIO_HIGH = 0,
    N22_PRIO_MED  = 1,
    N22_PRIO_LOW  = 2,
    SDIO_TID_HIGH_DL = 1,
    SDIO_TID_MED_UL  = 2,
}};

typedef struct {{
    uint32_t prio_ready_mask[3];
    uint32_t fsm_yields;
    int      lock_depth;
}} mock_n22_sched_t;

static mock_n22_sched_t g_n22_sched;
static sdi1_sched_ctx_t *g_t10_ctx = NULL;
static int g_t10_in_high_dl = 0;
static int g_t10_preempt_enable = 0;
static uint32_t g_t10_med_steps = 0U;
static uint32_t g_t10_high_steps = 0U;
static uint32_t g_t10_bad_lock_steps = 0U;
static uint32_t g_t10_bad_inactive_steps = 0U;
static uint32_t g_t10_bad_gen_rels = 0U;
static uint32_t g_t10_rel_cnt[8];
static uint32_t g_t10_total_frames = 0U;
static uint32_t g_t10_post_med_cnt = 0U;

static int drain_ul_step_if_ready(n22_sdio_ctrl_t *ctrl, ul_parser_state_t *ul_st,
                                  nat_sw_elephant_cache_t *cache,
                                  uint32_t *dtd_slot_cursor, uint32_t *dtd_submitted);

static inline void sdi1_mark_active(sdi1_sched_ctx_t *ctx) {{ ctx->is_active = 1U; }}
static inline int sdio_wait_ready(n22_sdio_ctrl_t *ctrl, tx_pool_state_t *pool) {{
    (void)ctrl; (void)pool; return 0;
}}
static inline void n22_sched_post(mock_n22_sched_t *s, uint32_t tid, uint32_t ev) {{
    (void)s; (void)ev;
    if (tid == SDIO_TID_MED_UL) g_t10_post_med_cnt++;
}}
static inline void n22_sched_lock(mock_n22_sched_t *s) {{
    s->lock_depth++;
}}
static inline void n22_sched_unlock(mock_n22_sched_t *s) {{
    s->lock_depth--;
    if (s->lock_depth == 0 && g_t10_preempt_enable && !g_t10_in_high_dl && g_t10_ctx != NULL) {{
        g_t10_in_high_dl = 1;
        /* Simulate HIGH_DL preempting MED_UL right at unlock boundary and calling drain_ul_step_if_ready */
        drain_ul_step_if_ready(g_t10_ctx->ctrl, g_t10_ctx->ul_st, g_t10_ctx->sw_cache,
                               g_t10_ctx->dtd_slot_cursor, g_t10_ctx->dtd_submitted);
        g_t10_in_high_dl = 0;
    }}
}}
static void step_ul_aggregate(n22_sdio_ctrl_t *ctrl, ul_parser_state_t *st,
                              nat_sw_elephant_cache_t *cache, uint32_t *dtd_slot_cursor,
                              uint32_t *dtd_submitted) {{
    (void)ctrl; (void)cache;
    if (!g_t10_in_high_dl) {{
        g_t10_med_steps++;
        if (g_n22_sched.lock_depth != 1) g_t10_bad_lock_steps++;
    }} else {{
        g_t10_high_steps++;
    }}
    if (!st->active) {{
        g_t10_bad_inactive_steps++;
        return;
    }}
    if (st->cursor < st->valid_bytes) {{
        st->cursor += 64U;
        st->frames_parsed++;
        g_t10_total_frames++;
        (*dtd_slot_cursor)++;
        (*dtd_submitted)++;
        /* Retire immediately so DTD depth doesn't stall test */
        ctrl->dtd_retired_cnt = *dtd_submitted;
    }}
    if (st->cursor >= st->valid_bytes) {{
        if (st->owner_id < 8U && st->generation == (100U + st->owner_id)) {{
            g_t10_rel_cnt[st->owner_id]++;
        }} else {{
            g_t10_bad_gen_rels++;
        }}
        st->active = 0;
    }}
}}

{extracted}

static void reset_all(void) {{
    memset(&g_mock_mmio, 0, sizeof(g_mock_mmio));
    memset(g_mock_cmd_ring, 0, sizeof(g_mock_cmd_ring));
    memset(g_mock_rsp_ring, 0, sizeof(g_mock_rsp_ring));
    memset(g_mock_eslots, 0, sizeof(g_mock_eslots));
    memset(g_mock_clients, 0, sizeof(g_mock_clients));
    memset(&g_mock_ctrl, 0, sizeof(g_mock_ctrl));
    memset(&g_mock_cache, 0, sizeof(g_mock_cache));
    memset(&g_mock_sc, 0, sizeof(g_mock_sc));
    memset(g_mock_ctx_pool, 0, sizeof(g_mock_ctx_pool));
    memset(g_dl_eslot_meta, 0, sizeof(g_dl_eslot_meta));
    memset(g_dl_ctx_fifo, 0, sizeof(g_dl_ctx_fifo));
    memset(g_sdio_wait_q, 0, sizeof(g_sdio_wait_q));
    g_sdio_wait_head = 0U;
    g_sdio_wait_tail = 0U;

    g_cmdq_cmd_prod = 0U;
    g_cmdq_cmd_cons_cached = 0U;
    g_cmdq_rsp_cons = 0U;
    g_cmdq_epoch = 1U;
    g_cmdq_async_seq = 1U;
    g_cmdq_sync_seq = 1U;
    g_dl_deferred_cons = 0U;
    g_dl_ctx_used_mask = 0U;
    g_dl_eslot_used_mask = 0U;
    g_dl_eslot_active_mask = 0U;
    g_cmdq_enabled = 1U;
    g_dl_ctx_fifo_cnt = 0U;
    g_dl_miss_active_cnt = 0U;
    g_dl_miss_ready_cnt = 0U;
    g_cmdq_irq_armed = 0U;
    g_sw_cache_global = &g_mock_cache;

    for (uint32_t i = 0U; i < SDI1_DL_CTX_COUNT; ++i) {{
        g_mock_ctx_pool[i].state = SDI1_DL_CTX_FREE;
        g_dl_eslot_meta[i].state = SDI1_ESLOT_FREE;
        g_dl_eslot_meta[i].entry_idx = 0xFFFFU;
    }}
    g_mock_clients[1].flags = 1U;
    g_mock_clients[1].client_gen = 7U;
    g_mock_clients[2].flags = 1U;
    g_mock_clients[2].client_gen = 9U;
    g_sw_cache_insert_cnt = 0U;
    g_sw_cache_last_idx = 0xFFFFU;
    g_mock_auto_drain_on_full = 0U;
    g_mock_full_stalls = 0U;

}}

static void push_rsp(uint32_t cookie, uint32_t status, uint32_t bytes, uint32_t epoch) {{
    uint32_t p = g_mock_mmio.rsp_prod;
    u380_rsp_desc_t *r = &g_mock_rsp_ring[p & CMDQ_RING_MASK];
    memset(r, 0, sizeof(*r));
    r->cookie = cookie;
    r->status = status;
    r->completed_bytes = bytes;
    r->queue_epoch = epoch;
    g_mock_mmio.rsp_prod = p + 1U;
}}

static int park_one(uint16_t entry_idx, uint32_t frame_id) {{
    int cid = cmdq_alloc_ctx();
    if (cid < 0) return -1;
    sdi1_dl_miss_ctx_t *mc = &g_mock_ctx_pool[cid];
    mc->fid = frame_id;
    mc->entry_idx = entry_idx;
    int ae = cmdq_find_active_eslot_for_idx(entry_idx);
    if (!cmdq_park_finish(&g_mock_ctrl, mc, (uint32_t)cid, ae)) return -1;
    return cid;
}}

#define CHECK(cond, msg) do {{ if (!(cond)) {{ fprintf(stderr, "FAIL: %s (line %d)\\n", msg, __LINE__); return 1; }} }} while (0)

int main(void) {{
    /* 1. Batch sizes 1 / 2 / near-ring-capacity (30-32) / partial tail */
    {{
        const uint32_t sizes[] = {{ 1U, 2U, 30U, 31U, 32U, 5U }};
        for (uint32_t si = 0U; si < 6U; ++si) {{
            reset_all();
            uint32_t n = sizes[si];
            for (uint32_t k = 0U; k < n; ++k) {{
                cmdq_submit_copy(&g_mock_ctrl, DDR_NAT_HOT_BASE + (k << 5),
                                 SDI1_DLM_CMDQ_ESLOTS_ADDR, sizeof(nat_hot_entry_t),
                                 0x100U + k, U380_CMD_PRIO_HIGH, 1);
            }}
            CHECK(g_cmdq_cmd_prod == n, "T1 cmd_prod mismatch");
            CHECK(g_mock_mmio.cmd_prod == n, "T1 mmio cmd_prod mismatch");
            CHECK(g_mock_mmio.doorbell == 1U, "T1 doorbell not rung");
            CHECK(g_mock_ctrl.fw_cmdq_submitted == n, "T1 submitted mismatch");
            CHECK(g_mock_ctrl.fw_cmdq_inflight == n, "T1 inflight mismatch");
            CHECK(g_mock_cmd_ring[(n - 1U) & CMDQ_RING_MASK].cookie == (0x100U + n - 1U), "T1 last ring cookie");
        }}
    }}

    /* 2. Same-entry multi-waiter dedup (waiter_mask + FIFO + late READY join) */
    {{
        reset_all();
        int c0 = park_one(42U, 100U);
        int c1 = park_one(42U, 101U);
        int c2 = park_one(42U, 102U);
        int c3 = park_one(42U, 103U);
        CHECK(c0 == 0 && c1 == 1 && c2 == 2 && c3 == 3, "T2 ctx alloc order");
        CHECK(g_mock_ctrl.fw_cmdq_submitted == 1U, "T2 dedup must submit once");
        CHECK(g_mock_ctrl.fw_cmdq_dedup_hits == 3U, "T2 dedup_hits == 3");
        CHECK(g_dl_eslot_meta[0].ref_cnt == 4U, "T2 ref_cnt == 4");
        CHECK(g_dl_eslot_meta[0].waiter_mask == 0x000FU, "T2 waiter_mask == 0xF");
        CHECK(g_dl_miss_ready_cnt == 0U, "T2 ready_cnt == 0 before RSP");

        g_mock_eslots[0].flags = NAT_FLAG_VALID;
        g_mock_eslots[0].client_idx = 1U;
        g_mock_eslots[0].client_gen = 7U;
        push_rsp(g_dl_eslot_meta[0].cookie, U380_RSP_OK, sizeof(nat_hot_entry_t), g_cmdq_epoch);
        uint32_t r = cmdq_reap_rsps(&g_mock_ctrl, &g_mock_cache);
        CHECK(r == 1U, "T2 reaped 1");
        CHECK(g_dl_eslot_meta[0].waiter_mask == 0U, "T2 waiter_mask cleared");
        CHECK(g_dl_miss_ready_cnt == 4U, "T2 all 4 waiters ready");
        for (int i = 0; i < 4; ++i) {{
            CHECK(g_mock_ctx_pool[i].state == SDI1_DL_CTX_READY, "T2 waiter state READY");
            CHECK(g_mock_ctx_pool[i].err_flag == 0U, "T2 waiter err_flag == 0");
            CHECK(g_dl_ctx_fifo[i] == (uint8_t)i, "T2 FIFO arrival order");
        }}
        CHECK(g_sw_cache_insert_cnt == 1U && g_sw_cache_last_idx == 42U, "T2 SW cache inserted once");

        /* 5th waiter joins AFTER eslot is already READY */
        int c4 = park_one(42U, 104U);
        CHECK(c4 == 4, "T2 5th waiter ctx");
        CHECK(g_mock_ctrl.fw_cmdq_submitted == 1U, "T2 5th waiter no new submit");
        CHECK(g_mock_ctx_pool[4].state == SDI1_DL_CTX_READY, "T2 5th waiter immediate READY");
        CHECK(g_dl_miss_ready_cnt == 5U, "T2 ready_cnt == 5");
    }}

    /* 3. Multiple RSPs in a single reap / same-cycle completion */
    {{
        reset_all();
        for (uint16_t k = 0U; k < 6U; ++k) {{
            int cid = park_one((uint16_t)(100U + k), 200U + k);
            CHECK(cid == (int)k, "T3 park");
            g_mock_eslots[k].flags = NAT_FLAG_VALID;
            g_mock_eslots[k].client_idx = 1U;
            g_mock_eslots[k].client_gen = 7U;
            push_rsp(g_dl_eslot_meta[k].cookie, U380_RSP_OK, sizeof(nat_hot_entry_t), g_cmdq_epoch);
        }}
        uint32_t r = cmdq_reap_rsps(&g_mock_ctrl, &g_mock_cache);
        CHECK(r == 6U, "T3 reaped 6 in one call");
        CHECK(g_cmdq_rsp_cons == 6U && g_mock_mmio.rsp_cons == 6U, "T3 rsp_cons == 6");
        CHECK(g_dl_miss_ready_cnt == 6U, "T3 6 ready");
        CHECK(g_mock_ctrl.fw_cmdq_inflight == 0U, "T3 inflight == 0");
    }}

    /* 4. Full CMD/RSP ring + u32 index wraparound (0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000) */
    {{
        reset_all();
        g_cmdq_cmd_prod = 0xFFFFFFFEU;
        g_cmdq_cmd_cons_cached = 0xFFFFFFFEU;
        g_mock_mmio.cmd_prod = 0xFFFFFFFEU;
        g_mock_mmio.cmd_cons = 0xFFFFFFFEU;
        g_cmdq_rsp_cons = 0xFFFFFFFEU;
        g_mock_mmio.rsp_prod = 0xFFFFFFFEU;
        g_mock_mmio.rsp_cons = 0xFFFFFFFEU;
        g_mock_auto_drain_on_full = 1U;

        for (uint32_t k = 0U; k < 36U; ++k) {{
            cmdq_submit_copy(&g_mock_ctrl, DDR_NAT_HOT_BASE + (k << 5),
                             SDI1_DLM_CMDQ_ESLOTS_ADDR, sizeof(nat_hot_entry_t),
                             0x80000000U | (k + 1U), U380_CMD_PRIO_HIGH, 0);
            push_rsp(0x80000000U | (k + 1U), U380_RSP_OK, sizeof(nat_hot_entry_t), g_cmdq_epoch);
        }}
        CHECK(g_cmdq_cmd_prod == 34U, "T4 cmd_prod wrapped to 34");
        CHECK(g_mock_full_stalls >= 1U, "T4 exercised full-ring slow path across wrap");
        uint32_t r = cmdq_reap_rsps(&g_mock_ctrl, &g_mock_cache);
        CHECK(r == 36U, "T4 reaped 36 across u32 wrap");
        CHECK(g_cmdq_rsp_cons == 34U && g_mock_mmio.rsp_cons == 34U, "T4 rsp_cons wrapped to 34");
    }}

    /* 5. Mid-flight invalidation: flow / client / static / full flush */
    {{
        reset_all();
        int c0 = park_one(10U, 300U);
        int c1 = park_one(20U, 301U);
        CHECK(c0 == 0 && c1 == 1, "T5 park");
        /* Push FLOW invalidation for entry 10 */
        g_mock_ctrl.ctrl_inv_ring[0].op = SDI1_INV_OP_FLOW_ENTRY;
        g_mock_ctrl.ctrl_inv_ring[0].arg0 = 10U;
        g_mock_ctrl.ctrl_inv_prod = 1U;
        drain_ctrl_inv_ring(&g_mock_ctrl, &g_mock_cache, &g_mock_sc);
        CHECK(g_dl_eslot_meta[0].stale == 1U && g_mock_ctx_pool[0].inv_dirty == 1U, "T5 flow inv marked slot 0");
        CHECK(g_dl_eslot_meta[1].stale == 0U && g_mock_ctx_pool[1].inv_dirty == 0U, "T5 slot 1 untouched");

        /* Complete slot 0: must NOT poison SW cache, must increment stale_drops */
        g_mock_eslots[0].flags = NAT_FLAG_VALID;
        g_mock_eslots[0].client_idx = 1U;
        g_mock_eslots[0].client_gen = 7U;
        push_rsp(g_dl_eslot_meta[0].cookie, U380_RSP_OK, sizeof(nat_hot_entry_t), g_cmdq_epoch);
        cmdq_reap_rsps(&g_mock_ctrl, &g_mock_cache);
        CHECK(g_sw_cache_insert_cnt == 0U, "T5 stale eslot must not insert into SW cache");
        CHECK(g_mock_ctrl.fw_cmdq_stale_drops == 1U, "T5 stale_drops == 1");

        /* Push CLIENT lease invalidation while slot 1 is INFLIGHT */
        g_mock_ctrl.ctrl_inv_ring[1].op = SDI1_INV_OP_CLIENT_LEASE;
        g_mock_ctrl.ctrl_inv_ring[1].arg0 = 1U;
        g_mock_ctrl.ctrl_inv_prod = 2U;
        drain_ctrl_inv_ring(&g_mock_ctrl, &g_mock_cache, &g_mock_sc);
        CHECK(g_dl_eslot_meta[1].stale == 1U && g_mock_ctx_pool[1].inv_dirty == 1U, "T5 client inv marked inflight slot 1");

        /* Push STATIC_RULES + FULL_FLUSH */
        g_mock_ctrl.ctrl_inv_ring[2].op = SDI1_INV_OP_STATIC_RULES;
        g_mock_ctrl.ctrl_inv_ring[2].arg0 = 3U;
        g_mock_ctrl.ctrl_inv_ring[2].arg1 = 5U;
        g_mock_ctrl.ctrl_inv_ring[3].op = SDI1_INV_OP_FULL_CACHE;
        g_mock_ctrl.ctrl_inv_prod = 4U;
        drain_ctrl_inv_ring(&g_mock_ctrl, &g_mock_cache, &g_mock_sc);
        CHECK(g_mock_sc.refresh_cnt >= 1U && g_mock_sc.cached_gen == 5U, "T5 static cache refreshed");
        CHECK(g_mock_ctrl.ctrl_inv_cons == 4U, "T5 inv ring drained");
    }}

    /* 6. Error RSP interleaved with normal RSPs */
    {{
        reset_all();
        int c0 = park_one(50U, 400U);
        int c1 = park_one(51U, 401U);
        int c2 = park_one(52U, 402U);
        CHECK(c0 == 0 && c1 == 1 && c2 == 2, "T6 park");
        for (int i = 0; i < 3; ++i) {{
            g_mock_eslots[i].flags = NAT_FLAG_VALID;
            g_mock_eslots[i].client_idx = 1U;
            g_mock_eslots[i].client_gen = 7U;
        }}
        push_rsp(g_dl_eslot_meta[0].cookie, U380_RSP_OK, sizeof(nat_hot_entry_t), g_cmdq_epoch);
        push_rsp(g_dl_eslot_meta[1].cookie, (U380_RSP_OK + 1U), sizeof(nat_hot_entry_t), g_cmdq_epoch);
        push_rsp(g_dl_eslot_meta[2].cookie, U380_RSP_OK, sizeof(nat_hot_entry_t) - 4U, g_cmdq_epoch);
        uint32_t r = cmdq_reap_rsps(&g_mock_ctrl, &g_mock_cache);
        CHECK(r == 3U, "T6 reaped 3");
        CHECK(g_mock_ctrl.fw_cmdq_errs == 2U, "T6 2 errors counted");
        CHECK(g_dl_eslot_meta[0].state == SDI1_ESLOT_READY && g_mock_ctx_pool[0].err_flag == 0U, "T6 healthy slot 0 isolated");
        CHECK(g_dl_eslot_meta[1].state == SDI1_ESLOT_ERR && g_mock_ctx_pool[1].err_flag == 1U, "T6 bus err slot 1");
        CHECK(g_dl_eslot_meta[2].state == SDI1_ESLOT_ERR && g_mock_ctx_pool[2].err_flag == 1U, "T6 short bytes slot 2");
        CHECK(g_sw_cache_insert_cnt == 1U && g_sw_cache_last_idx == 50U, "T6 only healthy entry cached");
    }}

    /* 7. Busy/idle transition RSP arrival (arm -> fence -> recheck + idle event-bit 2U) */
    {{
        reset_all();
        int c0 = park_one(77U, 500U);
        CHECK(c0 == 0, "T7 park");
        CHECK(cmdq_has_rsp() == 0, "T7 no rsp yet");
        /* Simulate sdi1_allow_sleep: arm -> fence -> RSP arrives before recheck */
        g_mock_mmio.irq_arm = 1U;
        g_cmdq_irq_armed = 1U;
        u380_dma_io_mb();
        push_rsp(g_dl_eslot_meta[0].cookie, U380_RSP_OK, sizeof(nat_hot_entry_t), g_cmdq_epoch);
        CHECK(cmdq_has_rsp() == 1, "T7 recheck caught RSP before WFI");
        g_mock_mmio.irq_arm = 0U;
        g_cmdq_irq_armed = 0U;
        CHECK(cmdq_reap_rsps(&g_mock_ctrl, &g_mock_cache) == 1U, "T7 reaped after aborting sleep");
    }}

    /* 8. Late / stale RSP after epoch bump or cookie mismatch even when active_cnt == 0 */
    {{
        reset_all();
        g_cmdq_epoch = 2U;
        g_dl_miss_active_cnt = 0U;
        push_rsp(0x00000010U, U380_RSP_OK, sizeof(nat_hot_entry_t), 1U); /* old epoch */
        push_rsp(0x00000020U, U380_RSP_OK, sizeof(nat_hot_entry_t), 2U); /* free slot */
        uint32_t r = cmdq_reap_rsps(&g_mock_ctrl, &g_mock_cache);
        CHECK(r == 2U, "T8 reaped 2 stale RSPs even at active_cnt == 0");
        CHECK(g_mock_ctrl.fw_cmdq_stale_drops == 2U, "T8 stale_drops == 2");
        CHECK(g_mock_ctrl.fw_cmdq_reaped == 0U, "T8 fw_cmdq_reaped unchanged");
        CHECK(g_dl_miss_ready_cnt == 0U, "T8 ready_cnt unchanged");
        CHECK(g_cmdq_rsp_cons == 2U && g_mock_mmio.rsp_cons == 2U, "T8 rsp_cons advanced cleanly");
    }}

    /* 9. Strict-align 2-mod-4 trimmed header copy (cmdq_copy_hdr_a2) across lengths 0..64 */
    {{
        uint8_t src_buf[80] __attribute__((aligned(4)));
        uint8_t dst_buf[80] __attribute__((aligned(4)));
        for (uint32_t i = 0U; i < 80U; ++i) src_buf[i] = (uint8_t)(0x31U + i * 7U);
        for (uint32_t len = 0U; len <= 64U; ++len) {{
            memset(dst_buf, 0xA5, sizeof(dst_buf));
            /* Both src_buf+2 and dst_buf+2 are strictly 2 mod 4 */
            cmdq_copy_hdr_a2(dst_buf + 2U, src_buf + 2U, len);
            CHECK(dst_buf[0] == 0xA5 && dst_buf[1] == 0xA5, "T9 leading canary intact");
            CHECK(memcmp(dst_buf + 2U, src_buf + 2U, len) == 0, "T9 byte-exact parity");
            for (uint32_t j = 2U + len; j < 80U; ++j) {{
                CHECK(dst_buf[j] == 0xA5, "T9 trailing canary intact");
            }}
        }}
    }}

    /* 10. MED_UL vs HIGH_DL preemption atomicity & UL owner lifecycle (zero dup/leak) */
    {{
        reset_all();
        memset(&g_n22_sched, 0, sizeof(g_n22_sched));
        memset(g_t10_rel_cnt, 0, sizeof(g_t10_rel_cnt));
        g_t10_med_steps = 0U;
        g_t10_high_steps = 0U;
        g_t10_bad_lock_steps = 0U;
        g_t10_bad_inactive_steps = 0U;
        g_t10_bad_gen_rels = 0U;
        g_t10_total_frames = 0U;
        g_t10_post_med_cnt = 0U;
        g_t10_in_high_dl = 0;
        g_t10_preempt_enable = 1;

        ul_parser_state_t ul_st;
        memset(&ul_st, 0, sizeof(ul_st));
        tx_pool_state_t tx_pool;
        memset(&tx_pool, 0, sizeof(tx_pool));
        uint32_t dtd_cursor = 0U, dtd_sub = 0U;
        sdi1_sched_ctx_t sctx = {{
            .ctrl = &g_mock_ctrl,
            .sw_cache = &g_mock_cache,
            .sc = &g_mock_sc,
            .tx_pool = &tx_pool,
            .ul_st = &ul_st,
            .dtd_slot_cursor = &dtd_cursor,
            .dtd_submitted = &dtd_sub,
            .is_active = 0U,
        }};
        g_t10_ctx = &sctx;
        g_mock_ctrl.dtd_depth = 4U;
        g_mock_ctrl.dtd_retired_cnt = 0U;
        for (uint32_t i = 0U; i < 8U; ++i) {{
            g_mock_ctrl.owners[i].base_addr = 0x40200000U + i * 0x1000U;
            g_mock_ctrl.ul_agg_ring[i].owner_id = i;
            g_mock_ctrl.ul_agg_ring[i].generation = 100U + i;
            g_mock_ctrl.ul_agg_ring[i].valid_bytes = 128U; /* 2 frames per owner */
            g_mock_ctrl.ul_agg_ring[i].first_frame_id = i * 2U;
            g_mock_ctrl.ul_agg_ring[i].now_tick = 10U + i;
            g_mock_ctrl.ul_agg_ring[i].src_port = 0U;
        }}
        g_mock_ctrl.ul_agg_cons = 0U;
        g_mock_ctrl.ul_agg_prod = 8U;

        for (uint32_t iter = 0U; iter < 16U && (ul_st.active || g_mock_ctrl.ul_agg_cons != g_mock_ctrl.ul_agg_prod); ++iter) {{
            sdi1_task_med_ul(1U, &sctx);
            CHECK(g_n22_sched.lock_depth == 0, "T10 lock_depth balanced after sdi1_task_med_ul");
        }}
        CHECK(g_mock_ctrl.ul_agg_cons == 8U && ul_st.active == 0, "T10 all 8 UL owners drained");
        CHECK(g_t10_total_frames == 16U, "T10 all 16 UL frames parsed");
        CHECK(g_t10_med_steps > 0U && g_t10_high_steps > 0U, "T10 both MED_UL and preempting HIGH_DL stepped");
        CHECK(g_t10_bad_lock_steps == 0U, "T10 every MED_UL step held n22_sched_lock");
        CHECK(g_t10_bad_inactive_steps == 0U, "T10 no inactive ul_st stepped");
        CHECK(g_t10_bad_gen_rels == 0U, "T10 no corrupted owner/gen release");
        for (uint32_t i = 0U; i < 8U; ++i) {{
            CHECK(g_t10_rel_cnt[i] == 1U, "T10 exact-once (owner_id, generation) release");
        }}
        g_t10_preempt_enable = 0;
        g_t10_ctx = NULL;
    }}

    printf("CMDQ_BOUNDARY_GUARD_PASS (10/10 invariants verified against production firmware)\\n");
    return 0;
}}
'''


def run_guard() -> int:
    src = FW_PATH.read_text(encoding="utf-8")
    harness_c = build_harness(src)
    cc = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise RuntimeError("No host C compiler found (cc/gcc/clang)")
    with tempfile.TemporaryDirectory(prefix="u380_cmdq_guard_") as td:
        c_path = Path(td) / "guard.c"
        bin_path = Path(td) / "guard"
        c_path.write_text(harness_c, encoding="utf-8")
        cmd = [
            cc, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            f"-I{ROOT / 'include'}",
            str(c_path), "-o", str(bin_path),
        ]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(res.stdout + res.stderr)
            return res.returncode
        run = subprocess.run([str(bin_path)], capture_output=True, text=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    return run_guard()


if __name__ == "__main__":
    raise SystemExit(main())
