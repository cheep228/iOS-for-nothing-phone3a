"""Scan an llvm-objdump disassembly of XNU for functions that use the GIC base
variables and list loads/stores with writeback (ISV=0 under Gunyah).
usage: gic_wb_scan.py k.dis <hex page of _gicd_base> <hex lo12s comma-sep>"""
import re, sys
dis, page = sys.argv[1], sys.argv[2].lower().lstrip("0x")
fn, body, out = None, [], {}
hdr = re.compile(r"^([0-9a-f]+) <(.+)>:$")
def flush():
    if fn and any(("adrp" in l and page in l) for l in body) and any(re.search(r"#0x(a98|aa0|aa8)]", l) for l in body):
        out[fn] = list(body)
for line in open(dis, errors="replace"):
    line = line.rstrip()
    m = hdr.match(line)
    if m:
        flush(); fn, body = m.group(2), []
    elif line.strip():
        body.append(line)
flush()
wb = re.compile(r"\b(ldr\w*|str\w*|ldp\w*|stp\w*|ld1\w*|st1\w*)\b.*(\]!|\], #|\], x)")
for f, b in out.items():
    hits = [l for l in b if wb.search(l) and "[sp" not in l]
    print(f"{f}: {len(b)} insns, writeback(non-sp)={len(hits)}")
    for h in hits: print("    " + h.strip())
