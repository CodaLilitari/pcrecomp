#!/usr/bin/env python3
"""
pef.py - classic Mac OS PowerPC (PEF / CFM) container reader.

Mac ports of Windows games shipped as PEF code fragments ("Joy!peffpwpc"), most
of them built with CodeWarrior. CodeWarrior leaves a traceback table after
nearly every function, and with its default settings that table carries the
function's (mangled C++) name. A Mac port is therefore often a fully named
build of the same engine the PC exe was compiled from: Westlake's 2003 Star
Wars: Galactic Battlegrounds names 8,359 functions this way, every engine class
included.

What this reads:
  container   header, sections; pattern-initialized data ("pidata") unpacked
  loader      imported libraries and symbols, exports, main/init/term, and the
              relocation bytecode, run to say which data words point into code,
              into data, or at an imported symbol
  traceback   every traceback table in a code section that carries a name,
              with the function's start (tb_offset) and language

    python tools/pef/pef.py App                 summary
    python tools/pef/pef.py App --names out.tsv names, starts, sizes, demangled
    python tools/pef/pef.py --selftest

A file that came out of a Mac archive as a data fork holds the PEF container;
the resource fork (cfrg) only points at it.
"""
import argparse
import datetime
import os
import struct
import sys

_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(_HERE, "..", "cpp"))

SECTION_KINDS = {0: "code", 1: "data", 2: "pidata", 3: "const", 4: "loader",
                 5: "debug", 6: "exec-data", 7: "exception", 8: "traceback"}
LANGS = {0: "C", 1: "Fortran", 2: "Pascal", 3: "Ada", 4: "PL/I", 5: "Basic",
         6: "Lisp", 7: "Cobol", 8: "Modula2", 9: "C++", 10: "RPG", 11: "PL8",
         12: "Asm"}
MAC_EPOCH = datetime.datetime(1904, 1, 1)


def u32(b, o):
    return struct.unpack_from(">I", b, o)[0]


def u16(b, o):
    return struct.unpack_from(">H", b, o)[0]


# cfront operator names, as CodeWarrior writes them
OPERATORS = {
    "__nw": "operator new", "__dl": "operator delete", "__nwa": "operator new[]",
    "__dla": "operator delete[]", "__as": "operator=", "__eq": "operator==", "__ne": "operator!=",
    "__lt": "operator<", "__gt": "operator>", "__le": "operator<=", "__ge": "operator>=",
    "__pl": "operator+", "__mi": "operator-", "__ml": "operator*", "__dv": "operator/",
    "__md": "operator%", "__vc": "operator[]", "__cl": "operator()", "__rf": "operator->",
    "__apl": "operator+=", "__ami": "operator-=", "__aml": "operator*=", "__adv": "operator/=",
    "__nt": "operator!", "__aa": "operator&&", "__oo": "operator||", "__pp": "operator++",
    "__mm": "operator--", "__ls": "operator<<", "__rs": "operator>>", "__ad": "operator&",
    "__or": "operator|", "__er": "operator^", "__co": "operator~",
}


def _fmt_arg(arg, ud):
    """One parameter type the way C++ is usually written: `const char*`, `void**`,
    `const _GUID&`, `char* const*`, `int (__cdecl*)(int)`."""
    q = ud.Arg.Qualifier
    t = arg.typename
    if isinstance(t, ud.FunctionType):
        params = _fmt_params(t.arg_types, ud)
        member = t.class_type + "::" if t.is_member else ""
        out = "%s (%s %s*)(%s)" % (t.return_type, t.call_conv, member, params)
    else:
        out = t
    applied = False
    for k in arg.qualifiers[::-1]:          # innermost first
        if k == q.CONST:
            out = ("const " + out) if not applied else (out + " const")
        else:
            out += "*" if k == q.POINTER else "&"
        applied = True
    return out


def _fmt_params(args, ud):
    if len(args) == 1 and args[0].typename == "void" and not args[0].qualifiers:
        return ""
    return ", ".join(_fmt_arg(a, ud) for a in args)


def demangle(name):
    """CodeWarrior/cfront names through tools/cpp/mac_unmangler; raw if it can't.

    The unmangler parses; the text is written here, in the usual C++ style
    (`f(const char*, void**)`, `g()`), so that names from every tool that
    demangles compare as plain strings.
    """
    bare = name.lstrip(".")
    try:
        from mac_unmangler import UnmangledDetails as ud
        d = ud(bare)
        if d.function_name == "__ct":
            fn = d.type_name
        elif d.function_name == "__dt":
            fn = "~" + d.type_name
        else:
            fn = OPERATORS.get(d.function_name, d.function_name)
        sig = "%s(%s)%s" % (fn, _fmt_params(d.args, ud) if d.function_name != "__dt" else "",
                            " const" if d.isconst else "")
        if hasattr(d, "namespace"):
            return "%s::%s::%s" % (d.namespace, d.type_name, sig)
        if hasattr(d, "type_name"):
            return "%s::%s" % (d.type_name, sig)
        return sig
    except Exception:  # noqa: BLE001 - not every symbol is mangled
        return bare


# ---------------------------------------------------------------- container

def unpack_pidata(data):
    """Expand a pattern-initialized data section (Mac OS Runtime Architectures, ch. 8)."""
    out = bytearray()
    i = 0

    def arg():
        nonlocal i
        v = 0
        while True:
            c = data[i]
            i += 1
            v = (v << 7) | (c & 0x7F)
            if not c & 0x80:
                return v

    while i < len(data):
        c = data[i]
        i += 1
        op, cnt = c >> 5, c & 0x1F
        if cnt == 0:
            cnt = arg()
        if op == 0:            # zero
            out += bytes(cnt)
        elif op == 1:          # blockCopy
            out += data[i:i + cnt]
            i += cnt
        elif op == 2:          # repeatedBlock: repeatCount+1 copies
            rep = arg()
            blk = data[i:i + cnt]
            i += cnt
            out += blk * (rep + 1)
        elif op in (3, 4):     # interleaveRepeatBlockWithBlockCopy / ...WithZero
            custom, rep = arg(), arg()
            if op == 3:
                common = data[i:i + cnt]
                i += cnt
            else:
                common = bytes(cnt)
            for _ in range(rep):
                out += common
                out += data[i:i + custom]
                i += custom
            out += common
        else:
            raise ValueError(f"bad pidata opcode {op} at {i - 1}")
    return bytes(out)


class Pef:
    """A parsed PEF container. sections[i]['data'] is the in-memory image."""

    def __init__(self, raw):
        if raw[:8] != b"Joy!peff":
            raise ValueError("not a PEF container")
        self.raw = raw
        (_, _, arch, self.format_version, self.timestamp, self.old_def,
         self.old_imp, self.current) = struct.unpack_from(">4s4s4sIIIII", raw, 0)
        self.arch = arch.decode("latin-1")
        nsec, self.inst_sections = struct.unpack_from(">HH", raw, 32)
        self.sections = []
        for i in range(nsec):
            (name_off, def_addr, total, unpacked, packed, coff, kind, share, align,
             _) = struct.unpack_from(">iIIIIIBBBB", raw, 40 + 28 * i)
            packed_bytes = raw[coff:coff + packed]
            if kind == 2:
                img = unpack_pidata(packed_bytes)
            else:
                img = packed_bytes
            if kind in (1, 2) and len(img) < total:
                img = img + bytes(total - len(img))
            self.sections.append(dict(index=i, kind=kind, kind_name=SECTION_KINDS.get(kind, str(kind)),
                                      container_offset=coff, packed=packed, unpacked=unpacked,
                                      total=total, data=img, raw=packed_bytes))
        self.loader = None
        for s in self.sections:
            if s["kind"] == 4:
                self.loader = parse_loader(s["raw"])
        self._relocs = None

    @property
    def when(self):
        return MAC_EPOCH + datetime.timedelta(seconds=self.timestamp)

    def section_of_kind(self, kind):
        return next((s for s in self.sections if s["kind"] == kind), None)

    def relocations(self, section_index=1):
        """{offset: ('S', section) | ('V', section) | ('I', import index)} for a section."""
        if self._relocs is None:
            self._relocs = {}
            for sec, words in (self.loader or {}).get("relocs", []):
                self._relocs[sec] = run_relocations(words)
        return self._relocs.get(section_index, {})

    def toc(self):
        """The fragment's TOC: the second word of the main transition vector."""
        sec, off = self.loader["main"]
        if sec < 0:
            return None
        return u32(self.sections[sec]["data"], off + 4)


# ---------------------------------------------------------------- loader

def parse_loader(ld):
    (main_sec, main_off, init_sec, init_off, term_sec, term_off, nlib, nimp,
     nreloc, reloc_off, str_off, hash_off, hash_pow, nexp) = struct.unpack_from(
        ">iIiIiIIIIIIIII", ld, 0)
    strs = ld[str_off:]

    def cstr(o):
        return strs[o:strs.index(b"\0", o)].decode("latin-1")

    libs = []
    for i in range(nlib):
        name_off, old_imp, cur, count, first, opts, _, _ = struct.unpack_from(
            ">IIIIIBBH", ld, 56 + 24 * i)
        libs.append(dict(name=cstr(name_off), count=count, first=first, weak=bool(opts & 0x40)))
    imp_off = 56 + 24 * nlib
    imports = []
    for i in range(nimp):
        w = u32(ld, imp_off + 4 * i)
        imports.append(dict(name=cstr(w & 0xFFFFFF), cls=(w >> 24) & 0x0F, weak=bool(w & 0x80000000)))
    for lib in libs:
        for s in imports[lib["first"]:lib["first"] + lib["count"]]:
            s["lib"] = lib["name"]
    hdr_off = imp_off + 4 * nimp
    relocs = []
    for i in range(nreloc):
        sec, _, count, first = struct.unpack_from(">HHII", ld, hdr_off + 12 * i)
        start = reloc_off + first
        relocs.append((sec, [u16(ld, start + 2 * k) for k in range(count)]))
    key_off = hash_off + 4 * (1 << hash_pow)
    sym_off = key_off + 4 * nexp
    exports = []
    for i in range(nexp):
        ln = u32(ld, key_off + 4 * i) >> 16
        cls_name, value, sec = struct.unpack_from(">IIh", ld, sym_off + 10 * i)
        no = cls_name & 0xFFFFFF
        exports.append(dict(name=strs[no:no + ln].decode("latin-1"), section=sec, value=value))
    return dict(main=(main_sec, main_off), init=(init_sec, init_off), term=(term_sec, term_off),
                libraries=libs, imports=imports, exports=exports, relocs=relocs)


def run_relocations(words):
    """Run one section's relocation bytecode; see Mac OS Runtime Architectures, ch. 8.

    Returns {byte offset: kind}: ('S', n) the word is relative to section n,
    ('V', n) a vtable slot relative to section n (RelocVTable8), ('I', k) it
    holds imported symbol k. sectionC and sectionD start as sections 0 and 1.
    """
    out = {}
    st = dict(addr=0, imp=0, c=0, d=1)

    decoded = []
    i = 0
    while i < len(words):
        w = words[i]
        if w >> 14 == 0b00:
            decoded.append(("skipd", (w >> 6) & 0xFF, w & 0x3F)); i += 1
        elif w >> 13 == 0b010:
            decoded.append(("run", (w >> 9) & 0xF, (w & 0x1FF) + 1)); i += 1
        elif w >> 13 == 0b011:
            decoded.append(("sm", (w >> 9) & 0xF, w & 0x1FF)); i += 1
        elif w >> 12 == 0b1000:
            decoded.append(("incr", (w & 0xFFF) + 1, 0)); i += 1
        elif w >> 12 == 0b1001:
            decoded.append(("repeat", ((w >> 8) & 0xF) + 1, (w & 0xFF) + 1)); i += 1
        elif w >> 10 == 0b101000:
            decoded.append(("setpos", ((w & 0x3FF) << 16) | words[i + 1], 0)); i += 2
        elif w >> 10 == 0b101001:
            decoded.append(("lgimport", ((w & 0x3FF) << 16) | words[i + 1], 0)); i += 2
        elif w >> 10 == 0b101100:
            decoded.append(("repeat", ((w >> 6) & 0xF) + 1, ((w & 0x3F) << 16) | words[i + 1])); i += 2
        elif w >> 10 == 0b101101:
            decoded.append(("lgsect", (w >> 6) & 0xF, ((w & 0x3F) << 16) | words[i + 1])); i += 2
        else:
            raise ValueError(f"unknown relocation opcode {w:#06x} at word {i}")

    def word(kind):
        out[st["addr"]] = kind
        st["addr"] += 4

    def execute(ins):
        op, a, b = ins
        if op == "skipd":
            st["addr"] += 4 * a
            for _ in range(b):
                word(("S", st["d"]))
        elif op == "run":
            for _ in range(b):
                if a == 0:
                    word(("S", st["c"]))
                elif a == 1:
                    word(("S", st["d"]))
                elif a == 2:                       # TVector12
                    word(("S", st["c"])); word(("S", st["d"])); st["addr"] += 4
                elif a == 3:                       # TVector8
                    word(("S", st["c"])); word(("S", st["d"]))
                elif a == 4:                       # VTable8
                    word(("V", st["d"])); st["addr"] += 4
                elif a == 5:                       # ImportRun
                    word(("I", st["imp"])); st["imp"] += 1
                else:
                    raise ValueError(f"run subopcode {a}")
        elif op == "sm":
            if a == 0:
                word(("I", b)); st["imp"] = b + 1
            elif a == 1:
                st["c"] = b
            elif a == 2:
                st["d"] = b
            elif a == 3:
                word(("S", b))
            else:
                raise ValueError(f"sm subopcode {a}")
        elif op == "incr":
            st["addr"] += a
        elif op == "setpos":
            st["addr"] = a
        elif op == "lgimport":
            word(("I", a)); st["imp"] = a + 1
        elif op == "lgsect":
            if a == 0:
                word(("S", b))
            elif a == 1:
                st["c"] = b
            elif a == 2:
                st["d"] = b

    for k, ins in enumerate(decoded):
        if ins[0] == "repeat":
            block, times = ins[1], ins[2]
            body = decoded[k - block:k]
            for _ in range(times):
                for b in body:
                    execute(b)
        else:
            execute(ins)
    return out


# ---------------------------------------------------------------- traceback

def traceback_names(code):
    """Yield (tb_offset, func_start or None, lang, name) for named traceback tables.

    The AIX/PowerOpen layout CodeWarrior and MrC emit: a zero word, then
    version, language, four flag bytes, fixedparms, floatparms, then optional
    parminfo, tb_offset, hand_mask, ctl_info, and the name (u16 length + text).
    """
    n = len(code)
    o = 0
    while o + 12 <= n:
        if code[o:o + 4] != b"\0\0\0\0" or code[o + 4] != 0:
            o += 4
            continue
        lang = code[o + 5]
        f1, f2, _, _, fixedparms, f5 = code[o + 6:o + 12]
        if lang > 12 or not f2 & 0x40:            # name_present
            o += 4
            continue
        p = o + 12
        if fixedparms or (f5 >> 1):
            p += 4                                 # parminfo
        tboff = None
        if f1 & 0x20:                              # has_tboff
            if p + 4 > n:
                o += 4
                continue
            tboff = u32(code, p)
            p += 4
        if f2 & 0x80:                              # int_hndl
            p += 4
        if f1 & 0x08:                              # has_ctl
            if p + 4 > n or u32(code, p) > 64:
                o += 4
                continue
            p += 4 + 4 * u32(code, p)
        if p + 2 > n:
            o += 4
            continue
        ln = u16(code, p)
        p += 2
        raw = code[p:p + ln]
        if not 1 <= ln <= 1024 or p + ln > n or not all(32 <= c < 127 for c in raw):
            o += 4
            continue
        start = o - tboff if tboff is not None and tboff <= o else None
        yield o, start, LANGS.get(lang, str(lang)), raw.decode("ascii")
        o = (p + ln + 3) & ~3


def names(pef):
    """[(start, tb_offset, size, lang, mangled, demangled)] for the first code section."""
    code = pef.section_of_kind(0)["data"]
    rows = []
    for tb, start, lang, name in traceback_names(code):
        rows.append((start, tb, (tb - start) if start is not None else None, lang, name, demangle(name)))
    return rows


# ---------------------------------------------------------------- selftest

def build_fixture():
    """A two-function PEF: names in traceback tables, a pidata TOC, relocations, an import."""
    def tb(name, size_to_tb):
        nb = name.encode()
        t = struct.pack(">IBBBBBBBB", 0, 0, 9, 0x20, 0x40, 0, 0, 0, 0)
        t += struct.pack(">I", size_to_tb) + struct.pack(">H", len(nb)) + nb
        return t + bytes(-len(t) % 4)

    # function A @0: lwz r3,0(r2); bl B; blr; traceback
    a_body = struct.pack(">I", 0x80620000) + b"BLPL" + struct.pack(">I", 0x4E800020)
    a = a_body + tb("foo__Fv", len(a_body))
    b_start = len(a)
    a = a.replace(b"BLPL", struct.pack(">I", 0x48000001 | (b_start - 4)))
    # function B: lwz r4,4(r2) (an import); blr; traceback
    b_body = struct.pack(">I", 0x80820004) + struct.pack(">I", 0x4E800020)
    code = a + b_body + tb("bar__3BazFi", len(b_body))

    data = bytearray(0x50)
    struct.pack_into(">I", data, 0x10, 0x40)       # TOC[0] -> "Hello PEF" (data-relative)
    struct.pack_into(">I", data, 0x14, 0)          # TOC[1] -> import 0
    struct.pack_into(">II", data, 0x20, 0, 0x10)   # main TVector: code+0, TOC = data+0x10
    data[0x40:0x4A] = b"Hello PEF\0"
    pidata = bytes([0x20, len(data)]) + bytes(data)  # one blockCopy (count in the next byte)

    strs = b"TestLib\0TestFunc\0"
    relocs = [0xA000, 0x0010, 0x4200, 0x4A00, 0xA000, 0x0020, 0x4600]
    nlib, nimp = 1, 1
    head = 56 + 24 * nlib + 4 * nimp + 12
    reloc_off = head
    str_off = reloc_off + 2 * len(relocs)
    hash_off = (str_off + len(strs) + 3) & ~3
    ld = struct.pack(">iIiIiIIIIIIIII", 1, 0x20, -1, 0, -1, 0, nlib, nimp, 1,
                     reloc_off, str_off, hash_off, 0, 0)
    ld += struct.pack(">IIIIIBBH", 0, 0, 0, 1, 0, 0, 0, 0)
    ld += struct.pack(">I", (2 << 24) | 8)
    ld += struct.pack(">HHII", 1, 0, len(relocs), 0)
    ld += b"".join(struct.pack(">H", w) for w in relocs)
    ld += strs
    ld += bytes(hash_off - len(ld)) + bytes(4)

    secs = [(0, code), (2, pidata), (4, ld)]
    off = 40 + 28 * len(secs)
    hdrs, blobs = b"", b""
    for kind, blob in secs:
        total = len(data) if kind == 2 else (len(blob) if kind == 0 else 0)
        unpacked = len(data) if kind == 2 else (len(blob) if kind == 0 else 0)
        hdrs += struct.pack(">iIIIIIBBBB", -1, 0, total, unpacked, len(blob), off + len(blobs), kind, 1, 4, 0)
        blobs += blob
    head = struct.pack(">4s4s4sIIIIIHHI", b"Joy!", b"peff", b"pwpc", 1, 0xBB9414B0, 0, 0, 0, len(secs), 2, 0)
    return head + hdrs + blobs, b_start


def selftest():
    raw, b_start = build_fixture()
    p = Pef(raw)
    assert [s["kind_name"] for s in p.sections] == ["code", "pidata", "loader"]
    assert p.sections[1]["data"][0x40:0x49] == b"Hello PEF"
    rows = names(p)
    assert [(r[0], r[4]) for r in rows] == [(0, "foo__Fv"), (b_start, "bar__3BazFi")], rows
    assert rows[1][5] == "Baz::bar(int)", rows[1][5]
    rel = p.relocations(1)
    assert rel == {0x10: ("S", 1), 0x14: ("I", 0), 0x20: ("S", 0), 0x24: ("S", 1)}, rel
    assert p.toc() == 0x10
    assert [i["name"] for i in p.loader["imports"]] == ["TestFunc"]
    assert p.loader["imports"][0]["lib"] == "TestLib"
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # python -I drops it
    from xrefs import function_refs
    refs = function_refs(p, rows)
    assert refs[0]["strings"] == ["Hello PEF"] and refs[0]["calls"] == [b_start], refs[0]
    assert refs[b_start]["imports"] == ["TestFunc"], refs[b_start]
    print("pef selftest: OK")


# ---------------------------------------------------------------- CLI

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("binary", nargs="?")
    ap.add_argument("--names", metavar="TSV", help="write start, tb offset, size, lang, mangled, demangled")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        selftest()
        return 0
    if not a.binary:
        ap.error("binary required")
    p = Pef(open(a.binary, "rb").read())
    print(f"PEF {p.arch} format {p.format_version}, built {p.when:%Y-%m-%d %H:%M:%S} (Mac local)")
    for s in p.sections:
        print(f"  section {s['index']}: {s['kind_name']:9} packed {s['packed']:>9,}  in memory {len(s['data']):>9,}")
    if p.loader:
        L = p.loader
        print(f"  {len(L['imports'])} imports from {len(L['libraries'])} libraries, {len(L['exports'])} exports, "
              f"main {L['main'][0]}+{L['main'][1]:#x}, TOC data+{p.toc():#x}")
        for lib in L["libraries"]:
            print(f"    {lib['name']}{' (weak)' if lib['weak'] else ''}: {lib['count']}")
        print(f"  relocated words in data: {len(p.relocations(1)):,}")
    rows = names(p)
    print(f"  named functions: {len(rows):,}")
    for r in rows[:8]:
        print(f"    {r[0] if r[0] is not None else '?':>8} {r[5]}")
    if a.names:
        with open(a.names, "w") as f:
            f.write("start\ttraceback\tsize\tlang\tmangled\tdemangled\n")
            for start, tb, size, lang, mg, dm in rows:
                f.write(f"{'' if start is None else hex(start)}\t{tb:#x}\t{'' if size is None else size}\t{lang}\t{mg}\t{dm}\n")
        print(f"  wrote {a.names}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
