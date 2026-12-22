#!/usr/bin/env python3
"""
export_trace.py -- 运行 nat_demo.exe 的一组 case，把文本输出解析成结构化 JSON，
供 viewer.html 读入并动画展示。

用法：
    python export_trace.py              # 运行默认 case 组，生成 trace_data.js
    python export_trace.py --keep       # 同时保留中间文本 trace.txt

产物：trace_data.js（内容 window.NAT_TRACE = {...};），viewer.html 用 <script> 引入，
file:// 直接打开即可，无需本地服务器。
"""
import json
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
EXE = (HERE / "nat_demo.exe") if (HERE / "nat_demo.exe").exists() else (HERE / "nat_demo")

# 默认 case 组：覆盖 UL/DL 命中、新流建流、校验失败、缓存未命中、2-Choice 溢出链、DMA1 搬运
DEFAULT_CASES = [
    "show clients",
    "show cache",
    "ul 192.168.100.10 49152 8.8.8.8 53 udp",           # P1 UL 命中
    "dl 43728 8.8.8.8 53 udp",                            # P2 DL 命中
    "ul 192.168.100.10 60000 1.1.1.1 443 tcp",           # P3 UL 新流建流
    "dl 43728 1.1.1.1 53 udp",                            # P4 DL 校验失败(防串流)
    "ul 192.168.100.10 3643 198.18.1.221 443 tcp",       # P5 2-Choice 溢出链 HIT
    "ul 192.168.100.40 54000 203.0.113.9 8080 tcp",      # P6 另一 Client(c3) 的 UL 新流建表
    "ul 192.168.100.30 51000 114.114.114.114 80 tcp",    # P7 UL Cache MISS -> DMA1 COPY/REFILL (set2)
    "dl 34712 203.0.113.9 8080 tcp",                      # P8 DL Cache MISS -> DMA1 COPY/REFILL (set1)
    "quit",
]

NODE_RULES = [
    (r"Client 表", "client"),
    (r"UL 2-Choice", "ulindex"),
    (r"SoA 软件缓存|热表读取", "cache"),
    (r"DMA1", "dma1"),
    (r"0-哈希反解", "perm"),
    (r"校验和", "csum"),
    (r"校验失败|校验 :", "verify"),
    (r"改写 :", "rewrite"),
    (r"影响的表", "update"),
    (r"新流|PUNT|建流", "punt"),
    (r"解析五元组|解析 :", "parse"),
    (r"出口", "egress"),
]

BADGE_RULES = [
    (r"校验失败", "FAIL"),
    (r"建流完成|新流", "CREATE"),
    (r"PUNT", "PUNT"),
    (r"HIT", "HIT"),
    (r"MISS", "MISS"),
    (r"回填", "REFILL"),
]


def classify(text):
    for pat, node in NODE_RULES:
        if re.search(pat, text):
            return node
    return "generic"


def badge_of(text):
    for pat, b in BADGE_RULES:
        if re.search(pat, text):
            return b
    return ""


def parse_init(text):
    init = {"clients": [], "flows": [], "cache": [],
            "constants": {"max_flows": 8192, "hot_entry_bytes": 32,
                          "wan_port_base": 32768, "perm_a": 2653,
                          "perm_a_inv": 6645, "perm_b": "0x15A3",
                          "ul_buckets": 4096, "cache_cfg": "8x4 (demo)"}}
    # 热表行: idx wan_port client/gen remote lan_port proto ul_hash_key next
    for m in re.finditer(
        r"^\s*(\d+)\s+(\d+)\s+c(\d+)/g(\d+)\s+(\S+):(\d+)\s+(\d+)\s+(TCP|UDP)\s+(0x[0-9A-Fa-f]+)\s+(\d+)",
        text, re.M):
        init["flows"].append({
            "idx": int(m.group(1)), "wan_port": int(m.group(2)),
            "client": int(m.group(3)), "client_gen": int(m.group(4)),
            "remote_ip": m.group(5), "remote_port": int(m.group(6)),
            "lan_port": int(m.group(7)), "proto": m.group(8),
            "ul_hash_key": m.group(9), "next": int(m.group(10)),
        })
    # Client 行
    for m in re.finditer(
        r"^\s*c(\d+)\s+LAN=(\S+)\s+gen=(\d+)\s+flags=(0x[0-9A-Fa-f]+)\s+MAC=([0-9A-F:]+)",
        text, re.M):
        init["clients"].append({
            "idx": int(m.group(1)), "lan_ip": m.group(2),
            "gen": int(m.group(3)), "flags": m.group(4), "mac": m.group(5),
        })
    # Cache 行
    for m in re.finditer(r"^\s*set(\d+)\s+gen=(\d+)\s+ref=(0x[0-9A-Fa-f]+)\s*:(.*)$", text, re.M):
        entries = re.findall(r"way(\d+)=idx(\d+)\(g(\d+)\)", m.group(4))
        init["cache"].append({
            "set": int(m.group(1)), "gen": int(m.group(2)),
            "ref": m.group(3),
            "ways": [{"way": int(w), "idx": int(i), "gen": int(g)} for w, i, g in entries],
        })
    return init


def extract_refs(text):
    """从步骤文本解析出它访问的实体，供 viewer 高亮右侧表格行。"""
    refs = {}
    node = classify(text)
    # 先解析出 entry_idx（多种写法）
    idx = None
    for pat in [r"entry_idx=(\d+)", r"hot\[(\d+)\]", r"perm13\((\d+)\)",
                r"tag=(\d+)", r"idx=(\d+)"]:
        m = re.search(pat, text)
        if m:
            idx = int(m.group(1)); break
    if node == "client":
        m = re.search(r"idx=(\d+)", text)
        if m: refs["client"] = int(m.group(1))
    if node == "ulindex":
        m = re.search(r"entry_idx=(\d+)", text)
        if m: refs["flow"] = int(m.group(1))
        mb = re.search(r"bucket(\d+)", text)
        if mb: refs["bucket"] = int(mb.group(1))
    if node == "cache":
        ms = re.search(r"set(\d+)", text)
        if ms: refs["cache_set"] = int(ms.group(1))
        if idx is not None: refs["flow"] = idx
    if node in ("perm", "dma1", "verify", "rewrite", "csum", "update", "punt"):
        if idx is not None: refs["flow"] = idx
    return refs


def parse_packets(text):
    packets = []
    # 按包标题切分
    parts = re.split(r"^===== PACKET #(\d+)\s+(\w+)\s+(.+?)\s+=====\s*$", text, flags=re.M)
    # parts: [pre, id, dir, title, body, id, dir, title, body, ...]
    i = 1
    while i + 3 < len(parts):
        pid, direction, title, body = parts[i], parts[i + 1], parts[i + 2], parts[i + 3]
        steps = []
        ctx = {}   # 包内上下文：最近一次解析出的 client/flow/cache_set，供无显式 idx 的步骤沿用
        for m in re.finditer(r"^\s*\[(\d+)\]\s+(.+)$", body, re.M):
            n, raw = int(m.group(1)), m.group(2).strip()
            refs = extract_refs(raw)
            refs = {**ctx, **refs}     # 显式解析优先，否则沿用上下文
            ctx = {**ctx, **refs}
            steps.append({
                "n": n, "text": raw, "node": classify(raw),
                "badge": badge_of(raw), "refs": refs,
            })
        outcome = ""
        om = re.search(r"-->\s*(.+)$", body, re.M)
        if om:
            outcome = om.group(1).strip()
        packets.append({
            "id": int(pid), "dir": direction, "title": title.strip(),
            "steps": steps, "outcome": outcome,
        })
        i += 4
    return packets


def main():
    keep = "--keep" in sys.argv
    if not EXE.exists():
        print(f"ERROR: {EXE} not found, compile first.", file=sys.stderr)
        return 1
    proc = subprocess.run(
        [str(EXE)], input="\n".join(DEFAULT_CASES) + "\n",
        text=True, encoding="utf-8", capture_output=True, cwd=HERE,
    )
    text = proc.stdout
    if keep:
        (HERE / "trace.txt").write_text(text, encoding="utf-8")

    data = {
        "meta": {
            "source": "nat_demo.c / nat_dataplane_spec_v06_3.h",
            "case_list": DEFAULT_CASES,
            "generated_by": "export_trace.py",
        },
        "init": parse_init(text),
        "packets": parse_packets(text),
    }
    js = "window.NAT_TRACE = " + json.dumps(data, ensure_ascii=False, indent=2) + ";\n"
    (HERE / "trace_data.js").write_text(js, encoding="utf-8")
    print(f"OK: {len(data['init']['flows'])} flows, {len(data['init']['clients'])} clients, "
          f"{len(data['init']['cache'])} cache sets, {len(data['packets'])} packets -> trace_data.js")
    return 0


if __name__ == "__main__":
    sys.exit(main())
