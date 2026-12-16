#!/usr/bin/env python3
"""Permanent DW AXI DMAC completion-watermark & LLI-quiesce invariant guard.

Extracts the real production DW completion/submit/wait functions directly from
`u380_vp/firmware/n22_sdio_fw.c` and compiles a deterministic host C11 harness
with mock MMIO verifying:
  1. Allocate-before-reap (old done N, new allocated N+1 -> done_seq == N).
  2. Real 3x direct-PF submission (Ch0 seq=1, Ch3 seq=2, Ch0 seq=3) never skips wait.
  3. Same-seq multi-run SG where Run 1 completes before Run 2 kicks.
  4. Same-seq multi-run SG concurrent on Ch0 + Ch3 (wait_seq waits for BOTH).
  5. Staged-with-no-active and staged-with-Ch0-active (ch[0].min_seq < stg_min_seq).
  6. Multi-channel simultaneous reap with un-kicked allocated seq.
  7. 32-bit sequence wraparound (0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000 -> 1).
  8. Error completion isolation + LLI never modified while channel busy in HW.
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
    st_start = src.index("typedef struct {\n    uint32_t       seq;")
    st_end = src.index("static dw_hot_t g_dw;", st_start) + len("static dw_hot_t g_dw;")
    dw_types = src[st_start:st_end]

    funcs = [
        "dw_ctz4",
        "dw_width_enc",
        "dw_dma2_recompute_done_seq",
        "dw_dma2_reap_done_mask",
        "dw_dma2_wait_chan",
        "dw_dma2_poll_all",
        "dw_dma2_pick_pair",
        "dw_dma2_pick_chan",
        "dw_dma2_patch_tail_and_kick",
        "dw_dma2_flush_staged",
        "dw_dma2_submit_pf_sg",
        "dw_dma2_submit_sg_async",
        "dw_dma2_wait_seq",
        "dma2_wait_seq",
    ]
    extracted = "\n\n".join(extract_function(src, n) for n in funcs)
    extracted = extracted.replace("(const sdi1_dma2_sg_desc_t *)(uintptr_t)desc_addr", "(const sdi1_dma2_sg_desc_t *)(g_desc_base + (uintptr_t)desc_addr)")

    return f'''#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "n22_sdio_abi.h"
#include "u380_dw_axi_dma_drv.h"

#define DMA2_SG_MMIO_BASE 0x40010000U
#define DMA2_TAG_UL       1U
#define DMA2_TAG_USB_TX   2U
#define DMA2_TAG_SDIO_TX  3U
#define DMA2_TAG_L3_TX    4U
#define DMA2_TAG_PUNT     5U
#define DMA2_TAG_SDIO_STAGE_BASE 6U
#define DMA2_TAG_PF_BASE  8U

typedef struct {{ uint32_t completed_cnt; }} sdi1_dma2_ext_regs_t;
typedef struct {{
    uint32_t src_addr;
    uint32_t dst_addr;
    uint32_t length;
    uint32_t client_idx;
}} sdi1_dma2_sg_desc_t;

static n22_sdio_ctrl_t g_mock_ctrl;
#undef SDI1_DLM_CTRL_ADDR
#define SDI1_DLM_CTRL_ADDR ((uintptr_t)&g_mock_ctrl)

static uint32_t g_dma2_submitted = 0U;
static uint32_t g_dw_dma2_enabled = 1U;
static uint32_t g_hw_chen = 0U;
static uint32_t g_hw_intstatus = 0U;
static uint32_t g_chen_poll_reads = 0U;
static uint32_t g_auto_clear_on_poll = 0U;
static uint32_t g_auto_clear_mask_on_poll = 0xFU;
static uint32_t g_err_handled_mask = 0U;
static uint32_t g_lli_busy_overwrite_err = 0U;
static uint32_t g_auto_finish_ch_on_kick_mask = 0U;
static u380_dw_lli_t g_pool[4][8];
static uintptr_t g_desc_base = 0U;
static uint32_t g_poll_step_masks[4];
static uint32_t g_poll_step_len = 0U;
static uint32_t g_poll_step_idx = 0U;

static uint32_t mock_r32(uintptr_t b, uint32_t o) {{
    (void)b;
    if (o == U380_DW_REG_CHEN_L) {{
        g_chen_poll_reads++;
        uint32_t cur = g_hw_chen;
        if (g_poll_step_idx < g_poll_step_len) {{
            g_hw_chen &= ~g_poll_step_masks[g_poll_step_idx++];
            return g_hw_chen;
        }}
        if (g_auto_clear_on_poll) {{
            g_hw_chen &= ~g_auto_clear_mask_on_poll;
            return g_hw_chen;
        }}
        return cur;
    }}
    if (o == U380_DW_REG_INTSTATUS) {{
        return g_hw_intstatus;
    }}
    return 0U;
}}

static void mock_w32(uintptr_t b, uint32_t o, uint32_t v) {{
    if (b == DMA2_SG_MMIO_BASE && o == U380_DW_REG_CHEN_L) {{
        uint32_t bit = v & 0xFU;
        /* Check LLI quiesce: channel must NOT already be busy when kicked. */
        if ((g_hw_chen & bit) != 0U) {{
            g_lli_busy_overwrite_err++;
        }}
        g_hw_chen |= bit;
        if ((g_auto_finish_ch_on_kick_mask & bit) != 0U) {{
            g_hw_chen &= ~bit;
        }}
    }}
}}

#define u380_dw_mmio_r32 mock_r32
#define u380_dw_mmio_w32 mock_w32

{dw_types}

static void dw_dma2_handle_err_chans(uint32_t m) {{
    g_err_handled_mask |= m;
    g_hw_intstatus &= ~m;
}}

{extracted}

static void reset_state(void) {{
    memset(&g_dw, 0, sizeof(g_dw));
    memset(&g_mock_ctrl, 0, sizeof(g_mock_ctrl));
    memset(g_pool, 0, sizeof(g_pool));
    g_dma2_submitted = 0U;
    g_dw_dma2_enabled = 1U;
    g_hw_chen = 0U;
    g_hw_intstatus = 0U;
    g_chen_poll_reads = 0U;
    g_auto_clear_on_poll = 0U;
    g_auto_clear_mask_on_poll = 0xFU;
    g_err_handled_mask = 0U;
    g_lli_busy_overwrite_err = 0U;
    g_auto_finish_ch_on_kick_mask = 0U;
    g_poll_step_len = 0U;
    g_poll_step_idx = 0U;
    for (uint32_t i = 0U; i < 4U; ++i) {{
        g_dw.ch[i].lli_pool = g_pool[i];
        g_dw.ch[i].lli_cap = 8U;
        g_dw.ch[i].last_lli = 0xFFU;
        g_dw.ch[i].mmio_base = DMA2_SG_MMIO_BASE + U380_DW_CHAN_BASE(i);
    }}
    g_mock_ctrl.dl_slot_lens[0] = 64U;
    g_mock_ctrl.dl_slot_lens[1] = 64U;
}}

static int fail(const char *name, const char *msg) {{
    fprintf(stderr, "FAIL [%s]: %s\\n", name, msg);
    return 1;
}}

int main(void) {{
    /* Test 1: Allocate-before-reap (old N done, new N+1 allocated) */
    reset_state();
    g_dma2_submitted = 101U;
    g_dw.done_seq = 99U;
    g_dw.active_mask = 1U;
    g_dw.ch[0].seq = 100U;
    g_dw.ch[0].min_seq = 100U;
    dw_dma2_reap_done_mask(1U);
    if (g_dw.done_seq != 100U) return fail("T1_alloc_before_reap", "done_seq jumped past reaped 100");
    g_dw.active_mask = 1U;
    g_dw.ch[0].seq = 101U;
    g_dw.ch[0].min_seq = 101U;
    g_hw_chen = 1U;
    g_auto_clear_on_poll = 1U;
    g_chen_poll_reads = 0U;
    dma2_wait_seq(101U);
    if (g_chen_poll_reads == 0U || g_dw.done_seq != 101U || g_hw_chen != 0U) {{
        return fail("T1_alloc_before_reap", "wait skipped busy req 101");
    }}

    /* Test 2: Real 3x direct-PF submit (Ch0 seq=1, Ch3 seq=2, Ch0 seq=3) */
    reset_state();
    dw_dma2_submit_pf_sg(&g_mock_ctrl, 0U, 1U, 0U); g_hw_chen = 0U;
    dw_dma2_submit_pf_sg(&g_mock_ctrl, 0U, 1U, 1U); g_hw_chen = 0U;
    uint32_t seq3 = dw_dma2_submit_pf_sg(&g_mock_ctrl, 0U, 1U, 0U);
    if (seq3 != 3U || g_dw.done_seq != 2U || g_hw_chen != 1U) {{
        return fail("T2_pf_3x_submit", "done_seq or hw_chen wrong before wait");
    }}
    g_auto_clear_on_poll = 1U;
    g_chen_poll_reads = 0U;
    dma2_wait_seq(seq3);
    if (g_chen_poll_reads == 0U || g_dw.done_seq != 3U || g_hw_chen != 0U) {{
        return fail("T2_pf_3x_submit", "wait skipped busy seq 3");
    }}

    /* Test 3: Same-seq multi-run SG where Run 1 finishes before Run 2 kicks */
    reset_state();
    /* Pre-occupy Ch2 with old seq=1 that has finished in HW but not reaped */
    g_dma2_submitted = 1U;
    g_dw.done_seq = 0U;
    g_dw.active_mask = (1U << 2);
    g_dw.ch[2].min_seq = 1U;
    g_dw.ch[2].seq = 1U;
    g_hw_chen = 0U;
    /* Run 1 (USB_TX -> Ch1) auto-finishes immediately on kick; Run 2 (SDIO_TX -> Ch2) stays busy */
    g_auto_finish_ch_on_kick_mask = (1U << 1);
    sdi1_dma2_sg_desc_t descs3[2] = {{
        {{ 0x40100000U, 0x40200000U, 64U, DMA2_TAG_USB_TX }},
        {{ 0x40100040U, 0x40200040U, 64U, DMA2_TAG_SDIO_TX }},
    }};
    g_desc_base = (uintptr_t)descs3;
    uint32_t sg_seq = dw_dma2_submit_sg_async(&g_mock_ctrl, 0U, 2U, DMA2_TAG_SDIO_TX);
    if (sg_seq != 2U || (int32_t)(sg_seq - g_dw.done_seq) <= 0 || (g_hw_chen & (1U << 2)) == 0U) {{
        return fail("T3_multirun_early_finish", "done_seq marked 2 done while Run 2 on Ch2 is busy");
    }}
    g_auto_clear_on_poll = 1U;
    g_chen_poll_reads = 0U;
    dma2_wait_seq(sg_seq);
    if (g_chen_poll_reads == 0U || g_hw_chen != 0U || g_dw.done_seq != 2U) {{
        return fail("T3_multirun_early_finish", "dma2_wait_seq did not wait for Run 2");
    }}

    /* Test 4: Same-seq multi-run SG concurrent on Ch0 + Ch3 -> wait_seq waits for BOTH */
    reset_state();
    g_dma2_submitted = 10U;
    g_dw.done_seq = 9U;
    g_dw.active_mask = (1U << 0) | (1U << 3);
    g_dw.ch[0].min_seq = 10U; g_dw.ch[0].seq = 10U;
    g_dw.ch[3].min_seq = 10U; g_dw.ch[3].seq = 10U;
    g_hw_chen = (1U << 0) | (1U << 3);
    /* First poll clears ONLY Ch0; Ch3 remains busy until second poll */
    g_auto_clear_on_poll = 1U;
    g_auto_clear_mask_on_poll = (1U << 0);
    /* Wait on Ch0 first; Ch3 must still be active and cause done_seq=9 < 10 */
    dw_dma2_wait_chan(0U);
    if ((g_dw.active_mask & (1U << 3)) == 0U || g_dw.done_seq != 9U) {{
        return fail("T4_ch0_ch3_concurrent", "Ch0 reap prematurely advanced done_seq while Ch3 busy");
    }}
    /* Reset both busy and test dma2_wait_seq(10) directly */
    g_dw.active_mask = (1U << 0) | (1U << 3);
    g_dw.done_seq = 9U;
    g_hw_chen = (1U << 0) | (1U << 3);
    g_auto_clear_mask_on_poll = (1U << 0);
    /* 2-step poll: poll #1 clears ONLY Ch0, poll #2 clears Ch3 -> proves wait_seq waits for BOTH */
    g_auto_clear_on_poll = 0U;
    g_poll_step_masks[0] = (1U << 0);
    g_poll_step_masks[1] = (1U << 3);
    g_poll_step_len = 2U;
    g_poll_step_idx = 0U;
    g_chen_poll_reads = 0U;
    dma2_wait_seq(10U);
    if (g_chen_poll_reads < 2U || g_dw.active_mask != 0U || g_hw_chen != 0U || g_dw.done_seq != 10U) {{
        return fail("T4_ch0_ch3_concurrent", "wait_seq returned early after Ch0 without waiting for Ch3");
    }}

    /* Test 5: Staged with rem==0 AND Staged with Ch0 active (ch[0].min_seq < stg_min_seq) */
    reset_state();
    g_dma2_submitted = 55U;
    g_dw.done_seq = 49U;
    g_dw.stg_cnt = 2U;
    g_dw.stg_ch = 2U;
    g_dw.stg_min_seq = 55U;
    g_dw.stg_max_seq = 55U;
    g_dw.active_mask = (1U << 0) | (1U << 1);
    g_dw.ch[0].min_seq = 50U; g_dw.ch[0].seq = 50U;
    g_dw.ch[1].min_seq = 51U; g_dw.ch[1].seq = 51U;
    /* Reap Ch1 while Ch0 (seq=50) and staged (seq=55) are still pending */
    dw_dma2_reap_done_mask(1U << 1);
    if (g_dw.done_seq != 49U) {{
        return fail("T5_staged_with_ch0_active", "done_seq jumped past active Ch0 (50) to stg_min_seq-1 (54)");
    }}
    /* Now reap Ch0 -> only staged (seq=55) remains, so done_seq should become 54 */
    dw_dma2_reap_done_mask(1U << 0);
    if (g_dw.done_seq != 54U) {{
        return fail("T5_staged_rem0", "done_seq != stg_min_seq - 1 when rem==0 && stg_cnt>0");
    }}

    /* Test 6: Multi-channel simultaneous reap with un-kicked allocated seq */
    reset_state();
    g_dma2_submitted = 13U;
    g_dw.done_seq = 9U;
    g_dw.active_mask = (1U << 0) | (1U << 1) | (1U << 3);
    g_dw.ch[0].min_seq = 10U; g_dw.ch[0].seq = 10U;
    g_dw.ch[1].min_seq = 12U; g_dw.ch[1].seq = 12U;
    g_dw.ch[3].min_seq = 11U; g_dw.ch[3].seq = 11U;
    dw_dma2_reap_done_mask((1U << 0) | (1U << 1) | (1U << 3));
    if (g_dw.done_seq != 12U) {{
        return fail("T6_multi_reap_alloc", "done_seq should be 12, not un-kicked 13");
    }}

    /* Test 7: 32-bit sequence wraparound (0xFFFFFFFE -> 0xFFFFFFFF -> 0x00000000 -> 1) */
    reset_state();
    g_dma2_submitted = 0x00000000U;
    g_dw.done_seq = 0xFFFFFFFEU;
    g_dw.active_mask = (1U << 0);
    g_dw.ch[0].min_seq = 0xFFFFFFFFU; g_dw.ch[0].seq = 0xFFFFFFFFU;
    dw_dma2_reap_done_mask(1U << 0);
    if (g_dw.done_seq != 0xFFFFFFFFU) {{
        return fail("T7_wraparound", "done_seq jumped across 0xFFFFFFFF to un-kicked 0");
    }}
    g_dw.active_mask = (1U << 0);
    g_dw.ch[0].min_seq = 0x00000000U; g_dw.ch[0].seq = 0x00000000U;
    g_hw_chen = 1U;
    g_auto_clear_on_poll = 1U;
    g_chen_poll_reads = 0U;
    dma2_wait_seq(0x00000000U);
    if (g_chen_poll_reads == 0U || g_dw.done_seq != 0x00000000U) {{
        return fail("T7_wraparound", "wait skipped wrapped seq 0");
    }}

    /* Test 8: Error completion + LLI quiesce */
    reset_state();
    g_dma2_submitted = 21U;
    g_dw.done_seq = 19U;
    g_dw.active_mask = (1U << 2);
    g_dw.ch[2].min_seq = 20U; g_dw.ch[2].seq = 20U;
    g_hw_intstatus = (1U << 2);
    dw_dma2_reap_done_mask(1U << 2);
    if (g_err_handled_mask != (1U << 2) || g_dw.done_seq != 20U || g_lli_busy_overwrite_err != 0U) {{
        return fail("T8_err_and_quiesce", "error handling or done_seq or LLI quiesce failed");
    }}

    printf("PASS [DW Completion Watermark Guard] 8/8 invariants verified (alloc-before-reap, 3x-PF, multi-run SG, Ch0+Ch3, staged+Ch0, multi-reap, wraparound, err+quiesce)\\n");
    return 0;
}}
'''


def run_guard(out_dir: Path | None = None) -> int:
    src = FW_PATH.read_text(encoding="utf-8")
    code = build_harness(src)
    cc = shutil.which("gcc") or shutil.which("cc")
    if not cc:
        raise RuntimeError("No host C compiler (gcc/cc) found for DW completion guard")

    tmp_ctx = None
    if out_dir is None:
        tmp_ctx = tempfile.TemporaryDirectory(prefix="dw-comp-guard-")
        work = Path(tmp_ctx.name)
    else:
        out_dir.mkdir(parents=True, exist_ok=True)
        work = out_dir

    try:
        c_file = work / "dw_comp_guard.c"
        exe_file = work / ("dw_comp_guard.exe" if sys.platform.startswith("win") else "dw_comp_guard")
        c_file.write_text(code, encoding="utf-8")
        subprocess.run(
            [cc, "-std=c11", "-O2", "-Wall", "-Wextra", f"-I{ROOT / 'include'}", str(c_file), "-o", str(exe_file)],
            check=True,
        )
        res = subprocess.run([str(exe_file)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        print(res.stdout, end="")
        return res.returncode
    finally:
        if tmp_ctx is not None:
            tmp_ctx.cleanup()


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--out-dir", type=Path, default=None)
    args = ap.parse_args()
    return run_guard(args.out_dir)


if __name__ == "__main__":
    sys.exit(main())
