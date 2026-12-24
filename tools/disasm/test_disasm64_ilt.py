"""disasm64: an incrementally linked image, a function longer than one decode
window, and the switches MSVC x64 writes once a function has several.

Every case came from one shipped game, Star Wars: Bounty Hunter (2024), whose
exe was linked /INCREMENTAL. The image here is built by hand, so nothing of the
game is needed.

Run: python3 tools/disasm/test_disasm64_ilt.py   (needs capstone)
"""

import contextlib
import io
import json
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, '..', 'lift'))

import generate64  # noqa: E402
from disasm64 import Disassembler64, MAX_RUN  # noqa: E402

BASE, TEXT, SIZE = 0x180000000, 0x1000, 0x6000
TINY, LONG, SW1, SW2, SW3, NORET = 0x1100, 0x1200, 0x6000, 0x6200, 0x6300, 0x6400


def rel(op, at, to):
    return op + struct.pack('<i', to - (at + len(op) + 4))


def build(slots=20):
    code, unwind = bytearray(b'\xcc' * SIZE), []

    def put(rva, b):
        code[rva - TEXT:rva - TEXT + len(b)] = b
        return rva + len(b)

    # Sixteen `mov al, 1 ; ret` packed four bytes apart, with no .pdata.
    for i in range(16):
        put(TINY + 4 * i, b'\xb0\x01\xc3')

    # One straight run longer than the decode window.
    n = MAX_RUN // 5 + 500
    long_end = put(LONG, b'\xb8\x01\x02\x03\x04' * n + b'\xc3')
    unwind.append((LONG, long_end))

    # The image base loaded far above, the index widened after its check, and
    # the table inside the .pdata extent.
    at = put(SW1, rel(b'\x4c\x8d\x15', SW1, 0) + b'\x90' * 40)       # lea r10, [base]
    at = put(at, b'\x83\xfe\x03\x77')                                # cmp esi, 3 ; ja
    arms, table = at + 1 + 3 + 8 + 3 + 2, 0x6100
    default = arms + 4 * 6
    at = put(at, bytes([default - (at + 1)]) + b'\x48\x63\xc6'       # movsxd rax, esi
             + b'\x41\x8b\x8c\x82' + struct.pack('<I', table)        # mov ecx, [r10+rax*4+t]
             + b'\x49\x03\xca\xff\xe1')                              # add rcx, r10 ; jmp rcx
    assert at == arms
    for i in range(4):
        at = put(at, b'\xb8' + struct.pack('<I', i) + b'\xc3')
    sw1_end = put(at, b'\x33\xc0\xc3')
    # The next word would pass for a fifth arm, so the check has to be believed.
    put(table, struct.pack('<5I', *(arms + 6 * i for i in range(4)), TINY))
    unwind.append((SW1, table + 16))

    # A byte table in front. In SW2 the check is on the register the index was
    # copied from, before the copy; in SW3 there is no check to see.
    arms2 = {}
    for fn, checked in ((SW2, True), (SW3, False)):
        table = fn + 0x80
        at = put(fn, rel(b'\x48\x8d\x15', fn, 0))                    # lea rdx, [base]
        if checked:
            at = put(at, b'\x41\x8b\xcf\x41\x83\xff\x02\x77\x1e')    # mov ecx, r15d ; cmp r15d, 2 ; ja
        at = put(at, b'\x48\x63\xc1'                                 # movsxd rax, ecx
                 + b'\x0f\xb6\x84\x02' + struct.pack('<I', table + 8)  # movzx eax, byte [rdx+rax+b]
                 + b'\x44\x8b\x84\x82' + struct.pack('<I', table)    # mov r8d, [rdx+rax*4+t]
                 + b'\x4c\x03\xc2\x41\xff\xe0')                      # add r8, rdx ; jmp r8
        arms2[fn] = (at, at + 3)
        at = put(at, b'\xb0\x05\xc3' + b'\xb0\x06\xc3' + b'\x33\xc0\xc3')
        put(table, struct.pack('<2I', *arms2[fn]) + b'\x00\x01\x00')
        unwind.append((fn, table + 11))

    # A call that never returns: int3 follows, and no function.
    unwind.append((NORET, put(NORET, rel(b'\xe8', NORET, TINY))))

    targets = [TINY + 4 * i for i in range(16)] + [LONG, SW1, SW2, SW3]
    for i, t in enumerate(targets[:slots]):
        put(TEXT + 5 + 5 * i, rel(b'\xe9', TEXT + 5 + 5 * i, t))

    rdata_rva = TEXT + SIZE
    pdata = b''.join(struct.pack('<III', b, e, rdata_rva) for b, e in sorted(unwind))
    rdata = b'\x01\0\0\0' + b'\0' * 12 + pdata                       # one plain UNWIND_INFO
    rdata += b'\0' * (0x200 - len(rdata))

    hdr = bytearray(0x400)
    struct.pack_into('<I', hdr, 0x3c, 0x80)
    hdr[0x80:0x84] = b'PE\0\0'
    struct.pack_into('<HH', hdr, 0x84, 0x8664, 2)
    struct.pack_into('<H', hdr, 0x94, 0xF0)
    opt = 0x98
    struct.pack_into('<H', hdr, opt, 0x20b)
    struct.pack_into('<Q', hdr, opt + 24, BASE)
    struct.pack_into('<I', hdr, opt + 56, rdata_rva + 0x1000)
    struct.pack_into('<I', hdr, opt + 108, 16)
    struct.pack_into('<II', hdr, opt + 112 + 3 * 8, rdata_rva + 16, len(pdata))
    for i, (name, rva, size, raw, flags) in enumerate((
            (b'.text', TEXT, SIZE, 0x400, 0x60000020),
            (b'.rdata', rdata_rva, 0x200, 0x400 + SIZE, 0x40000040))):
        struct.pack_into('<8sIIII', hdr, opt + 0xF0 + 40 * i, name, size, rva, size, raw)
        struct.pack_into('<I', hdr, opt + 0xF0 + 40 * i + 36, flags)
    return bytes(hdr) + bytes(code) + rdata, long_end, sw1_end, arms, arms2


img, long_end, sw1_end, arms, arms2 = build()
d = Disassembler64(img)
lo, hi = BASE + TEXT, BASE + TEXT + SIZE

# The linker's table: every slot, and where it goes.
ilt = generate64.ilt_entries(img, BASE, d.pe.secs, lo, hi)
assert len(ilt) == 20 and ilt[BASE + 0x1005] == BASE + TINY, ilt
few = Disassembler64(build(slots=8)[0])
assert generate64.ilt_entries(few.pe.data, BASE, few.pe.secs, lo, hi) == {}

funcs = {f - BASE: v for f, v in d.find_functions().items()}
assert all(funcs[TEXT + 5 + 5 * i]['is_thunk'] for i in range(20))
# Packed leaves are functions of their own, three bytes each.
assert [funcs[TINY + 4 * i]['size'] for i in range(16)] == [3] * 16
# The long run is one function, whole.
assert funcs[LONG]['end'] == BASE + long_end, hex(funcs[LONG]['end'])
assert not [f for f in funcs if LONG < f < long_end]
# The switches: arms found, the tables behind them left out.
assert funcs[SW1]['end'] == BASE + sw1_end, hex(funcs[SW1]['end'])
starts = {BASE + f for f in funcs}
in_sw1 = d.walk(BASE + SW1, starts)[0]
assert all(BASE + arms + 6 * i in in_sw1 for i in range(4))
assert BASE + TINY not in in_sw1
for fn, (a, b) in arms2.items():
    got = d.walk(BASE + fn, starts)[0]
    assert BASE + a in got and BASE + b in got, hex(fn)
    assert funcs[fn]['end'] < BASE + fn + 0x80, hex(funcs[fn]['end'])
assert len(funcs) == 20 + 16 + 5, sorted(map(hex, funcs))

# And the lift: nothing added for the padding after the call.
with tempfile.TemporaryDirectory() as tmp:
    exe, cat, out = (os.path.join(tmp, n) for n in ('a.exe', 'funcs.txt', 'gen'))
    with open(exe, 'wb') as f:
        f.write(img)
    with open(cat, 'w') as f:
        for rva, v in sorted(funcs.items()):
            f.write('0x%X %x %s\n' % (BASE + rva, v['size'], v['name']))
    argv, sys.argv = sys.argv, ['generate64.py', exe, cat, out]
    try:
        with contextlib.redirect_stdout(io.StringIO()):
            generate64.main()
    finally:
        sys.argv = argv
    with open(os.path.join(out, 'recomp_meta.json')) as f:
        meta = json.load(f)
assert (meta['functions'], meta['lift_errors'], meta['recomp_todo_sites']) == (len(funcs), 0, 0), meta
print('test_disasm64_ilt: ok')
