#!/usr/bin/env python3
"""V0.6.2 Python SSOT verifier: parses constants directly from nat_dataplane_spec_v06_2.h."""
import re
import sys

if len(sys.argv) < 2:
    print("Usage: verify_v06_2_ssot.py <path/to/nat_dataplane_spec_v06_2.h>")
    sys.exit(2)

header = open(sys.argv[1], "r", encoding="utf-8").read()

def get_macro(name: str) -> int:
    m = re.search(rf"#define\s+{name}\s+(0x[0-9A-Fa-f]+|\d+)U?", header)
    if not m:
        raise ValueError(f"Missing macro {name}")
    return int(m.group(1), 0)

FLOWS = get_macro("NAT_MAX_FLOWS")
CLIENTS = get_macro("NAT_MAX_CLIENTS")
A = get_macro("NAT_PERM13_A")
A_INV = get_macro("NAT_PERM13_A_INV")
B = get_macro("NAT_PERM13_B")
BASE = get_macro("NAT_WAN_PORT_BASE")
MASK = get_macro("NAT_ENTRY_IDX_MASK")

assert FLOWS == 8192 and MASK == 0x1FFF
assert CLIENTS == 16
assert ((A * A_INV) & MASK) == 1, f"Inverse mismatch: {(A * A_INV) & MASK}"
assert "ip_csum_delta" not in header and "l4_csum_delta" not in header, "Forbidden csum delta field found"

seen = set()
for idx in range(FLOWS):
    p = (((idx * A) & MASK) ^ B)
    inv = (((p ^ B) * A_INV) & MASK)
    assert inv == idx
    seen.add(p)
assert len(seen) == FLOWS

print(f"V0.6.2 Python SSOT PASS: parsed A={A}, A_INV={A_INV}, B=0x{B:X}, BASE={BASE}, "
      f"FLOWS={FLOWS}, CLIENTS={CLIENTS} directly from C header; {FLOWS}/{FLOWS} OK, 0 csum deltas.")
