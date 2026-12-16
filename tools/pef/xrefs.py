#!/usr/bin/env python3
"""
xrefs.py - per-function references in a PEF code fragment.

For every named function (pef.names), what it touches:

  strings   C strings it reaches through the TOC: `lwz rX,d(r2)` of an entry
            that points into data, `addi rX,r2,d` into TOC-resident data, and
            `addi rY,rX,k` off a register already holding a data address
            (CodeWarrior pools a file's strings and walks them from one base)
  calls     direct `bl` targets inside the fragment, by function start
  imports   imported symbols called through cross-fragment glue
            (lwz r12,d(r2); stw r2,20(r1); lwz r0,0(r12); ...) or loaded

Strings use '\\n' for line breaks: CodeWarrior's default newline is CR, so
they compare with a PC build's strings after this normalisation.

    python tools/pef/xrefs.py App -o app_xrefs.json
"""
import argparse
import bisect
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from pef import Pef, names, u32  # noqa: E402


def cstring_at(data, off, minlen=3):
    if off < 0 or off >= len(data):
        return None
    end = data.find(b"\0", off)
    if end < 0 or end - off < minlen or end - off > 2000:
        return None
    s = data[off:end]
    if not all(32 <= c < 127 or c in (9, 10, 13) for c in s):
        return None
    return s.decode("latin-1").replace("\r", "\n")


def function_refs(pef, rows):
    code = pef.section_of_kind(0)["data"]
    data = pef.sections[1]["data"]
    rel = pef.relocations(1)
    imports = pef.loader["imports"]
    toc = pef.toc()

    def toc_entry(d):
        o = toc + d
        r = rel.get(o)
        if r is None:
            return None
        if r[0] == "I":
            return ("import", imports[r[1]]["name"])
        return ("code" if r[1] == 0 else "data", u32(data, o))

    funcs = sorted((r[0], r[1]) for r in rows if r[0] is not None)
    starts = [f[0] for f in funcs]

    def owner(pc):
        k = bisect.bisect_right(starts, pc) - 1
        return funcs[k][0] if k >= 0 and pc < funcs[k][1] + 4 else None

    glue = {}
    for o in range(0, len(code) - 24, 4):
        if u32(code, o) >> 16 == 0x8182 and u32(code, o + 4) == 0x90410014 and u32(code, o + 8) == 0x800C0000:
            e = toc_entry(struct.unpack(">h", code[o + 2:o + 4])[0])
            if e and e[0] == "import":
                glue[o] = e[1]

    out = {}
    for st, tb in funcs:
        strings, calls, imps = [], [], []
        regs = {}
        for o in range(st, tb, 4):
            w = u32(code, o)
            op = w >> 26
            rd = (w >> 21) & 31
            ra = (w >> 16) & 31
            simm = struct.unpack(">h", code[o + 2:o + 4])[0]
            if op == 32 and ra == 2:                          # lwz rD,d(r2)
                e = toc_entry(simm)
                regs.pop(rd, None)
                if e and e[0] == "data":
                    regs[rd] = e[1]
                    s = cstring_at(data, e[1])
                    if s:
                        strings.append(s)
                elif e and e[0] == "import":
                    imps.append(e[1])
            elif op == 14:                                    # addi rD,rA,simm
                if ra == 2:
                    base = toc
                elif ra != 0 and ra in regs:
                    base = regs[ra]
                else:
                    regs.pop(rd, None)
                    continue
                s = cstring_at(data, base + simm)
                if s and (ra == 2 or simm != 0):
                    strings.append(s)
                regs[rd] = base + simm
            elif op == 31 and ((w >> 1) & 0x3FF) == 444 and ((w >> 11) & 31) == rd:
                if rd in regs:                                # mr rA,rS
                    regs[ra] = regs[rd]
                else:
                    regs.pop(ra, None)
            elif op in (15, 32, 33, 34, 35, 40, 41, 42, 43):  # lis / loads overwrite rD
                regs.pop(rd, None)
            if op == 18 and (w & 3) == 1:                     # bl
                li = w & 0x03FFFFFC
                if li & 0x02000000:
                    li -= 0x04000000
                t = o + li
                if t in glue:
                    imps.append(glue[t])
                else:
                    ow = owner(t)
                    if ow is not None:
                        calls.append(ow)
                for r in [r for r in regs if 3 <= r <= 12]:   # volatile across a call
                    del regs[r]
        out[st] = dict(end=tb, strings=strings, calls=calls, imports=imps)
    return out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("binary")
    ap.add_argument("-o", "--output", required=True, help="JSON: {start: {name, demangled, end, strings, calls, imports}}")
    a = ap.parse_args(argv)
    p = Pef(open(a.binary, "rb").read())
    rows = names(p)
    refs = function_refs(p, rows)
    meta = {r[0]: r for r in rows if r[0] is not None}
    out = {}
    for st, v in refs.items():
        out[str(st)] = dict(name=meta[st][4], demangled=meta[st][5], **v)
    json.dump(dict(toc=p.toc(), functions=out), open(a.output, "w"))
    print(f"functions {len(out):,}: with strings {sum(1 for v in out.values() if v['strings']):,}, "
          f"with calls {sum(1 for v in out.values() if v['calls']):,}, "
          f"with imports {sum(1 for v in out.values() if v['imports']):,}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
