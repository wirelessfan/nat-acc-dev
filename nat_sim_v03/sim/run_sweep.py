"""
Performance & Cache Keep-vs-Drop Sweep Runner + Decision Matrix Visualizer.

Usage:
  python3 sim/run_sweep.py
  python3 sim/run_sweep.py --trace /path/to/freertos_rx.bin --ddr-l 260 --target-pps 300000
"""

from __future__ import annotations

import argparse
import csv
import os
from typing import List, Dict
import numpy as np
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as mpatches

from nat_model import NatOffloadSubsystem
from trace_format import (
    generate_synthetic_workload,
    read_binary_trace,
    read_csv_trace,
)


def run_standard_sweep(out_dir: str) -> List[Dict[str, object]]:
    os.makedirs(out_dir, exist_ok=True)
    cases = [
        "P1_business_1500b",
        "P2_mixed_typical",
        "P3_adv_64b_hot",
        "P4_adv_64b_thrash",
        "P5_sparse_periodic",
        "P6_lan_burst_620k",
    ]
    l_values = [80, 150, 200, 250, 300, 400]
    cache_sizes = [0, 8, 16]

    rows: List[Dict[str, object]] = []
    # Pre-generate workloads once for determinism
    workloads = {c: generate_synthetic_workload(c, num_packets=25000, seed=42) for c in cases}

    for case in cases:
        events, cfg = workloads[case]
        policer = 300000 if case == "P6_lan_burst_620k" else None
        for l_cyc in l_values:
            for c_kb in cache_sizes:
                sub = NatOffloadSubsystem(
                    mode="v03",
                    cache_kb=c_kb,
                    core2_freq_mhz=200.0,
                    r_cycles=150.0,
                    hdr_ddr_fetches=1.0,
                    policer_pps=policer,
                )
                res = sub.simulate_workload(events, target_pps=cfg["target_pps"], ddr_l_mean=l_cyc)
                rows.append(
                    {
                        "case": case,
                        "cache_kb": c_kb,
                        "ddr_l_cyc": l_cyc,
                        "target_pps": int(res["target_pps"]),
                        "eff_pps": int(res["eff_pps"]),
                        "budget_cyc": round(res["budget_cyc"], 1),
                        "mean_cyc": round(res["mean_cyc"], 1),
                        "p99_cyc": round(res["p99_cyc"], 1),
                        "cpu_util_pct": round(res["cpu_util_pct"], 2),
                        "hit_rate_pct": round(res["hit_rate_pct"], 2),
                        "overload_drop_pct": round(res["overload_drop_pct"], 2),
                        "total_drop_pct": round(res["total_drop_pct"], 2),
                    }
                )

    csv_path = os.path.join(out_dir, "sweep_results.csv")
    with open(csv_path, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
        writer.writeheader()
        writer.writerows(rows)

    print(f"Saved sweep CSV -> {csv_path} ({len(rows)} rows)")
    return rows


def run_flow_count_sweep() -> Dict[str, List[float]]:
    flow_counts = [32, 64, 128, 256, 512, 1024, 2048, 4096]
    out = {
        "flows": flow_counts,
        "zipf_16kb": [],
        "zipf_8kb": [],
        "unif_16kb": [],
    }
    rng = np.random.default_rng(7)
    n_pkts = 25000

    for nf in flow_counts:
        # Zipf 1.15
        ranks = np.arange(1, nf + 1, dtype=np.float64)
        p = 1.0 / np.power(ranks, 1.15)
        p /= p.sum()
        z_flows = rng.choice(nf, size=n_pkts, p=p)
        u_flows = rng.integers(0, nf, size=n_pkts)

        for key, seq, ckb in [
            ("zipf_16kb", z_flows, 16),
            ("zipf_8kb", z_flows, 8),
            ("unif_16kb", u_flows, 16),
        ]:
            sub = NatOffloadSubsystem(mode="v03", cache_kb=ckb)
            for i, fid in enumerate(seq):
                sub.cache.lookup(int(fid), i * 5)
            hr = 100.0 * sub.cache.hits / max(1, sub.cache.hits + sub.cache.misses)
            out[key].append(hr)
    return out


def plot_decision_matrix(rows: List[Dict[str, object]], flow_sweep: Dict[str, List[float]], out_png: str) -> None:
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "axes.edgecolor": "#CCCCCC",
            "axes.linewidth": 0.8,
            "grid.color": "#E5E7EB",
            "grid.linestyle": "--",
            "grid.linewidth": 0.7,
        }
    )

    fig, axes = plt.subplots(2, 2, figsize=(13.5, 9.2), dpi=180)
    fig.patch.set_facecolor("#FFFFFF")
    fig.suptitle(
        "U380 NAT Offload V0.3 — Cache Keep-vs-Drop Quantitative Evaluation (Core2 @ 200 MHz, R = 150 cyc)",
        fontsize=13.5,
        fontweight="bold",
        color="#111827",
        y=0.97,
    )

    # Panel A: 300 Kpps @ 64B (P3_adv_64b_hot) CPU Util vs DDR Latency L
    ax = axes[0, 0]
    colors = {0: "#DC2626", 8: "#D97706", 16: "#059669"}
    labels = {0: "0 KB (Direct Bypass)", 8: "8 KB (256-entry Cache)", 16: "16 KB (512-entry Cache)"}
    for c_kb in [0, 8, 16]:
        sub_r = [r for r in rows if r["case"] == "P3_adv_64b_hot" and r["cache_kb"] == c_kb]
        xs = [r["ddr_l_cyc"] for r in sub_r]
        ys = [r["cpu_util_pct"] for r in sub_r]
        ax.plot(xs, ys, marker="o", linewidth=2.2, color=colors[c_kb], label=labels[c_kb])

    ax.axhline(100.0, color="#991B1B", linestyle="-", linewidth=1.3, label="100% Overload / Drop Cliff")
    ax.axhline(85.0, color="#6B7280", linestyle=":", linewidth=1.2, label="85% Safe Design Margin")
    ax.axvspan(250, 410, color="#FEF3C7", alpha=0.45, zorder=0)
    ax.text(256, 134, "L >= 250 cyc:\n0 KB Overloads\n(Cache Needed)", fontsize=8.5, color="#92400E", fontweight="bold")
    ax.set_title("A. 64B Line-Rate (300 Kpps, Hot Flows): CPU Load vs DDR L", fontsize=10.5, fontweight="bold", pad=8)
    ax.set_xlabel("DDR Contention Read Latency L (cycles @ 200 MHz)", fontsize=9.5)
    ax.set_ylabel("Core2 CPU Utilization (%)", fontsize=9.5)
    ax.set_ylim(0, 160)
    ax.grid(True)
    ax.legend(fontsize=8, loc="upper left", frameon=True, facecolor="#FFFFFF", framealpha=0.9)

    # Panel B: Workload Comparison @ L = 300 cyc
    ax = axes[0, 1]
    sel_cases = [
        ("P1_business_1500b", "P1 Business\n17 Kpps\n(1500B)"),
        ("P2_mixed_typical", "P2 Mixed\n60 Kpps\n(Bimodal)"),
        ("P3_adv_64b_hot", "P3 Adv Hot\n300 Kpps\n(64B, 256f)"),
        ("P4_adv_64b_thrash", "P4 Adv Thrash\n300 Kpps\n(64B, 2048f)"),
    ]
    x = np.arange(len(sel_cases))
    w = 0.25
    for idx, c_kb in enumerate([0, 8, 16]):
        vals = [
            next(r["cpu_util_pct"] for r in rows if r["case"] == ck and r["ddr_l_cyc"] == 300 and r["cache_kb"] == c_kb)
            for ck, _ in sel_cases
        ]
        bars = ax.bar(x + (idx - 1) * w, vals, width=w, color=colors[c_kb], label=labels[c_kb], edgecolor="#FFFFFF")
        for b, v in zip(bars, vals):
            ax.text(b.get_x() + b.get_width() / 2, v + 2.2, f"{v:.0f}%", ha="center", va="bottom", fontsize=7.5, color="#1F2937")

    ax.axhline(100.0, color="#991B1B", linestyle="-", linewidth=1.2)
    ax.axhline(85.0, color="#6B7280", linestyle=":", linewidth=1.1)
    ax.set_xticks(x)
    ax.set_xticklabels([lbl for _, lbl in sel_cases], fontsize=8.5)
    ax.set_title("B. Core2 CPU Load Across Workloads @ L = 300 cyc", fontsize=10.5, fontweight="bold", pad=8)
    ax.set_ylabel("Core2 CPU Utilization (%)", fontsize=9.5)
    ax.set_ylim(0, 130)
    ax.grid(True, axis="y")
    ax.legend(fontsize=8, loc="upper left", frameon=True, facecolor="#FFFFFF")

    # Panel C: Hit Rate vs Active Flow Count
    ax = axes[1, 0]
    fx = flow_sweep["flows"]
    ax.plot(fx, flow_sweep["zipf_16kb"], marker="o", linewidth=2.2, color="#059669", label="16 KB Cache (Zipf a=1.15)")
    ax.plot(fx, flow_sweep["zipf_8kb"], marker="s", linewidth=2.0, color="#D97706", label="8 KB Cache (Zipf a=1.15)")
    ax.plot(fx, flow_sweep["unif_16kb"], marker="^", linewidth=2.0, color="#6366F1", linestyle="--", label="16 KB Cache (Uniform Thrash)")
    ax.axvline(512, color="#059669", linestyle=":", linewidth=1.1)
    ax.text(550, 22, "16 KB Capacity\n(512 entries)", fontsize=8, color="#065F46")
    ax.set_xscale("log", base=2)
    ax.set_xticks(fx)
    ax.set_xticklabels([str(v) for v in fx], fontsize=8.5)
    ax.set_title("C. DataCache Hit Rate vs Active Flow Count (Staging Enabled)", fontsize=10.5, fontweight="bold", pad=8)
    ax.set_xlabel("Concurrent Active Flows (log2 scale)", fontsize=9.5)
    ax.set_ylabel("Cache Hit Rate (%)", fontsize=9.5)
    ax.set_ylim(0, 105)
    ax.grid(True)
    ax.legend(fontsize=8, loc="lower left", frameon=True, facecolor="#FFFFFF")

    # Panel D: 4-Quadrant Keep-vs-Drop Decision Map (L vs Target PPS)
    ax = axes[1, 1]
    l_grid = np.linspace(60, 420, 200)
    pps_grid = np.linspace(10, 350, 200)  # in Kpps
    LL, PP = np.meshgrid(l_grid, pps_grid)
    budget = 200_000.0 / PP  # cycles/pkt (200MHz / Kpps*1000)
    util_nocache = (150.0 + 2.0 * LL) / budget * 100.0

    # Shaded regions: <85% = DROP CACHE (Green), 85-100% = BORDERLINE (Amber), >100% = KEEP CACHE (Red)
    ax.contourf(LL, PP, util_nocache, levels=[0, 85, 100, 500], colors=["#DCFCE7", "#FEF3C7", "#FEE2E2"], alpha=0.85)
    cs = ax.contour(LL, PP, util_nocache, levels=[85, 100], colors=["#B45309", "#B91C1C"], linewidths=[1.5, 2.0])
    ax.clabel(cs, fmt={85: "85% Margin", 100: "100% Drop Cliff"}, fontsize=8.5, inline=True)

    # Mark key reference operating points
    pts = [
        (300, 17, "P1 Business (17 Kpps)\n-> DROP Cache", "#065F46", (295, 115)),
        (300, 60, "P2 Mixed (60 Kpps)\n-> DROP Cache", "#065F46", (150, 75)),
        (150, 300, "64B Line-Rate, Low L\n-> DROP Cache", "#065F46", (68, 225)),
        (300, 300, "64B Line-Rate, High L\n-> KEEP 16.5KB Cache", "#991B1B", (286, 318)),
    ]
    for lx, py, txt, col, xy_txt in pts:
        ax.scatter([lx], [py], color=col, s=55, zorder=5, edgecolor="#FFFFFF", linewidth=1.0)
        ax.annotate(
            txt, xy=(lx, py), xytext=xy_txt,
            fontsize=8, fontweight="bold", color=col,
            arrowprops=dict(arrowstyle="->", color=col, lw=1.0),
        )

    ax.set_title("D. Cache Keep-vs-Drop Decision Map (0 KB No-Cache Feasibility)", fontsize=10.5, fontweight="bold", pad=8)
    ax.set_xlabel("Measured DDR Contention Latency L (cycles @ 200 MHz)", fontsize=9.5)
    ax.set_ylabel("Product Required Peak Rate (Kpps)", fontsize=9.5)
    ax.set_xlim(60, 420)
    ax.set_ylim(10, 350)
    ax.grid(True)

    p_drop = mpatches.Patch(color="#DCFCE7", label="DROP 16.5KB Cache (No-Cache < 85%)")
    p_eval = mpatches.Patch(color="#FEF3C7", label="Evaluate 8KB / Tuning (85% - 100%)")
    p_keep = mpatches.Patch(color="#FEE2E2", label="KEEP 16.5KB Cache (No-Cache > 100%)")
    ax.legend(handles=[p_drop, p_eval, p_keep], fontsize=7.5, loc="lower left", bbox_to_anchor=(0.01, 0.01), frameon=True, facecolor="#FFFFFF", framealpha=0.92)

    plt.tight_layout(rect=[0, 0.01, 1, 0.94])
    plt.savefig(out_png, dpi=180)
    plt.close(fig)
    print(f"Saved decision matrix plot -> {out_png}")


def main() -> None:
    parser = argparse.ArgumentParser(description="NAT Offload V0.3 Cache Sweep & Trace Evaluator")
    parser.add_argument("--trace", type=str, default=None, help="Optional real FreeRTOS .bin or .csv trace")
    parser.add_argument("--ddr-l", type=float, default=300.0, help="Measured DDR contention latency L (cycles)")
    parser.add_argument("--target-pps", type=int, default=300000, help="Target PPS for custom trace replay")
    parser.add_argument("--out-dir", type=str, default="results", help="Output directory for CSV and PNG")
    args = parser.parse_args()

    if args.trace:
        events = read_binary_trace(args.trace) if args.trace.endswith(".bin") else read_csv_trace(args.trace)
        print(f"Replaying real trace: {args.trace} ({len(events)} packets, L={args.ddr_l} cyc, PPS={args.target_pps})")
        for c_kb in [0, 8, 16]:
            sub = NatOffloadSubsystem(mode="v03", cache_kb=c_kb)
            res = sub.simulate_workload(events, target_pps=args.target_pps, ddr_l_mean=args.ddr_l)
            print(
                f"  Cache={c_kb:>2}KB | Hit={res['hit_rate_pct']:5.1f}% | "
                f"Mean={res['mean_cyc']:5.1f} cyc | CPU={res['cpu_util_pct']:6.1f}% | "
                f"Drop={res['total_drop_pct']:5.2f}%"
            )
        return

    rows = run_standard_sweep(args.out_dir)
    flow_sweep = run_flow_count_sweep()
    plot_decision_matrix(rows, flow_sweep, os.path.join(args.out_dir, "nat_cache_decision_matrix.png"))

    print("\n=== Key Baseline Summary @ L = 300 cyc (Core2 @ 200 MHz, R = 150 cyc) ===")
    print(f"{'Case':<20} | {'Cache':<5} | {'Hit%':>6} | {'MeanCyc':>7} | {'Budget':>7} | {'CPU%':>6} | {'Drop%':>6}")
    print("-" * 74)
    for r in rows:
        if r["ddr_l_cyc"] == 300 and r["case"] in (
            "P1_business_1500b", "P2_mixed_typical", "P3_adv_64b_hot", "P4_adv_64b_thrash", "P6_lan_burst_620k"
        ):
            print(
                f"{r['case']:<20} | {r['cache_kb']:>2} KB | {r['hit_rate_pct']:>5.1f}% | "
                f"{r['mean_cyc']:>7.1f} | {r['budget_cyc']:>7.1f} | {r['cpu_util_pct']:>5.1f}% | {r['total_drop_pct']:>5.2f}%"
            )


if __name__ == "__main__":
    main()
