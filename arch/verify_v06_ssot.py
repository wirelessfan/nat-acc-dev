"""
Single-Source-of-Truth (SSOT) Header Parser & Cross-Check for nat_dataplane_spec_v06.h.
Never re-computes inverse independently with pow(); parses exact C macros directly!
"""
import re
import sys

HEADER_PATH = sys.argv[1]
txt = open(HEADER_PATH, "r").read()

def get_u32(name: str) -> int:
    m = re.search(rf"#define\s+{name}\s+(0x[0-9A-Fa-f]+|\d+)U?", txt)
    assert m, f"Macro {name} not found in {HEADER_PATH}"
    return int(m.group(1), 0)

A = get_u32("NAT_PERM12_A")
A_INV = get_u32("NAT_PERM12_A_INV")
B = get_u32("NAT_PERM12_B")
BASE = get_u32("NAT_WAN_PORT_BASE")

assert (A * A_INV) % 4096 == 1, f"Header inverse broken: ({A}*{A_INV})%4096={(A*A_INV)%4096}"
for idx in range(4096):
    p12 = ((idx * A) & 0xFFF) ^ B
    rec = (((p12 ^ B) * A_INV) & 0xFFF)
    assert rec == idx, f"Round-trip failed for idx={idx}: got {rec}"

# Verify V05-02: checksum delta fields must NOT exist in nat_hot_entry_t
code_only = re.sub(r"/\*.*?\*/|//[^\n]*", "", txt, flags=re.S)
assert "ip_csum_delta" not in code_only and "l4_csum_delta" not in code_only, "Forbidden csum delta fields still present!"

print(f"Python SSOT PASS: parsed A={A}, A_INV={A_INV}, B={hex(B)}, BASE={BASE} directly from C header; 4096/4096 OK, 0 csum deltas.")
