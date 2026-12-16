#!/usr/bin/env python3
"""
pe_xrefs.py - the PC side of a Mac-to-PC name match: per-function strings and
calls for a 32-bit exe, from a disasm32 catalog.

Function starts and the call graph come from tools/disasm/disasm32.py's JSON
(entry_kind "start"; aliases fold into the function that holds them). Strings
are NUL-terminated printable runs in the exe's non-code sections; a function
references one when the string's address appears as a little-endian dword in
its bytes (push offset, mov reg/mem, offset), which is how MSVC builds them.

    python tools/disasm/disasm32.py Game.exe -o functions.json
    python tools/pef/pe_xrefs.py Game.exe functions.json -o pc_xrefs.json
"""
import argparse
import bisect
import json
import struct
import sys

import pefile


def collect(exe, catalog):
    pe = pefile.PE(exe)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()
    fns = catalog["functions"]
    starts = sorted(f["address"] for f in fns if f.get("entry_kind", "start") == "start")
    ends = {f["address"]: f["end"] for f in fns}

    def owner(va):
        k = bisect.bisect_right(starts, va) - 1
        return starts[k] if k >= 0 else None

    strings = {}
    for s in pe.sections:
        if s.Characteristics & 0x20:          # IMAGE_SCN_CNT_CODE
            continue
        lo = s.VirtualAddress
        buf = img[lo:lo + max(s.Misc_VirtualSize, s.SizeOfRawData)]
        i = 0
        while i < len(buf):
            if buf[i] == 0:
                i += 1
                continue
            j = buf.find(b"\0", i)
            if j < 0:
                break
            run = buf[i:j]
            if len(run) >= 3 and all(32 <= c < 127 or c in (9, 10, 13) for c in run):
                strings[base + lo + i] = run.decode("latin-1")
            i = j + 1
    keys = set(strings)

    out = {}
    for k, st in enumerate(starts):
        end = min(ends.get(st, st), starts[k + 1] if k + 1 < len(starts) else 1 << 32)
        if end <= st:
            continue
        body = img[st - base:end - base]
        refs = [strings[v] for v in (struct.unpack_from("<I", body, o)[0] for o in range(len(body) - 3))
                if v in keys]
        out[st] = dict(end=end, strings=refs, calls=[])
    for f in fns:
        src = owner(f["address"])
        if src not in out:
            continue
        for t in f.get("calls_to", ()):
            ow = owner(t)
            if ow is not None and ow != src:
                out[src]["calls"].append(ow)
    return base, out


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("exe")
    ap.add_argument("catalog", help="disasm32 functions.json")
    ap.add_argument("-o", "--output", required=True)
    a = ap.parse_args(argv)
    base, out = collect(a.exe, json.load(open(a.catalog)))
    json.dump(dict(image_base=base, functions={str(k): v for k, v in out.items()}), open(a.output, "w"))
    print(f"functions {len(out):,}: with strings {sum(1 for v in out.values() if v['strings']):,}, "
          f"with calls {sum(1 for v in out.values() if v['calls']):,}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
