"""lift64: bswap at 32 and 64 bits, compiled and run.

bswap is how a compiler writes htonl/ntohl (and the 64-bit forms) inline.
The 32-bit lifter has had it (lift32_cpu.py, op_bswap32 in recomp32_cpu/cpu.h,
test_bswap.py); the 64-bit lifter emitted RECOMP_TODO for every width.

What has to hold, and what a text-only check cannot see:

  * bytes really reverse, at both widths, in the extended registers too;
  * a 32-bit bswap CLEARS bits 63:32 (it is a 32-bit register write like any
    other), where reversing only the low half in place would leave a stale
    high half for the next address computation;
  * no flag moves - bswap defines none, so a helper that routed through a
    flags_* routine would corrupt a surrounding compare;
  * the 16-bit encoding stays a RECOMP_TODO: it is architecturally undefined,
    so there is no right answer to emit.

Each compiled case lifts one instruction with Lifter.translate, runs the C
from a set register state (built with the host C compiler against cpu64.h)
and compares with the result computed here by reversing the bytes with
int.to_bytes - a different mechanism from the shifts in the C helpers, so the
two cannot share a wrong mask.

Run: python3 tools/lift/test_lift64_bswap.py   (needs capstone and a C compiler)
     CC may name the compiler; otherwise clang/cc/gcc on PATH is used.
"""

import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from capstone import Cs, CS_ARCH_X86, CS_MODE_64

from lift64_cpu import Lifter

RUNTIME = os.path.normpath(os.path.join(HERE, '..', '..', 'runtime', 'recomp64_cpu'))

# (encoding, 64-bit parent field, operand width in bytes)
R32_CASES = (
    (b'\x0f\xc8', 'rax'),          # bswap eax
    (b'\x0f\xc9', 'rcx'),          # bswap ecx
    (b'\x0f\xca', 'rdx'),          # bswap edx
    (b'\x0f\xcb', 'rbx'),          # bswap ebx
    (b'\x41\x0f\xc8', 'r8'),       # bswap r8d
    (b'\x41\x0f\xcf', 'r15'),      # bswap r15d
)
R64_CASES = (
    (b'\x48\x0f\xc8', 'rax'),      # bswap rax
    (b'\x48\x0f\xc9', 'rcx'),      # bswap rcx
    (b'\x49\x0f\xc8', 'r8'),       # bswap r8
    (b'\x49\x0f\xcf', 'r15'),      # bswap r15
)

V32 = (0x01234567, 0x80FF01FE, 0x00000080, 0xFF000001, 0x00000000, 0xFFFFFFFF)
V64 = (0x0123456789ABCDEF, 0x8000000000000001, 0xFF00AA550F0E0D0C,
       0x0000000000000080, 0x0000000000000000, 0xFFFFFFFFFFFFFFFF)
FLAGS = ((1, 0, 1, 0, 1, 0), (0, 1, 0, 1, 0, 1))   # cf zf sf of pf af
SENTINEL = 0x1122334455667788


def swapped(v, width):
    return int.from_bytes((v & ((1 << (width * 8)) - 1)).to_bytes(width, 'big')[::-1], 'big')


def lift(code, want_todo=False):
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    insn = next(iter(md.disasm(code, 0x140001000)))
    assert insn.mnemonic == 'bswap', (code.hex(), insn.mnemonic, insn.op_str)
    text = '\n'.join(Lifter(image_size=0x10000, image_base=0x140000000).translate(insn, set()))
    if want_todo:
        assert 'RECOMP_TODO' in text, (insn.op_str, text)
    else:
        assert 'RECOMP_TODO' not in text, (insn.op_str, text)
    return text


def find_cc():
    for name in (os.environ.get('CC'), 'clang', 'cc', 'gcc'):
        if name and shutil.which(name):
            return shutil.which(name)
    win_clang = r'C:\Program Files\LLVM\bin\clang.exe'
    return win_clang if os.path.isfile(win_clang) else None


def main():
    # Text shape: right helper, right write width, no flag is named.
    for enc, parent in R32_CASES:
        c = lift(enc)
        assert 'op_bswap32(' in c and 'op_bswap64(' not in c, (parent, c)
        assert 'SET32(c->%s,' % parent in c, (parent, c)
        assert 'R32(c->%s)' % parent in c, (parent, c)
    for enc, parent in R64_CASES:
        c = lift(enc)
        assert 'op_bswap64(' in c and 'op_bswap32(' not in c, (parent, c)
        assert 'SET64(c->%s,' % parent in c, (parent, c)
    for enc, _ in R32_CASES + R64_CASES:
        c = lift(enc)
        for f in ('cf', 'zf', 'sf', 'of', 'pf', 'af'):
            assert 'c->%s' % f not in c, (f, c)
    # 16-bit bswap is undefined: it must stay unsupported.
    lift(b'\x66\x0f\xc8', want_todo=True)   # bswap ax
    lift(b'\x66\x41\x0f\xc8', want_todo=True)   # bswap r8w

    cases = []       # (C body, expected line)
    pr = ('printf("%llx %llx %d %d %d %d %d %d\\n",'
          ' (unsigned long long)TARGET, (unsigned long long)c->r11,'
          ' (int)c->cf, (int)c->zf, (int)c->sf, (int)c->of, (int)c->pf, (int)c->af);')
    n = 0
    for enc, parent in R32_CASES:
        text = lift(enc)
        for v in V32:
            fl = FLAGS[n % len(FLAGS)]
            n += 1
            full = 0xAABBCCDD00000000 | v     # stale high half must be cleared
            body = ('c->%s = 0x%XULL; c->r11 = 0x%XULL;'
                    ' c->cf=%d; c->zf=%d; c->sf=%d; c->of=%d; c->pf=%d; c->af=%d; %s'
                    % ((parent, full, SENTINEL) + fl + (text,)))
            want = '%x %x %s' % (swapped(v, 4), SENTINEL, ' '.join(map(str, fl)))
            cases.append((body, pr.replace('TARGET', 'c->%s' % parent), want))
    for enc, parent in R64_CASES:
        text = lift(enc)
        for v in V64:
            fl = FLAGS[n % len(FLAGS)]
            n += 1
            body = ('c->%s = 0x%XULL; c->r11 = 0x%XULL;'
                    ' c->cf=%d; c->zf=%d; c->sf=%d; c->of=%d; c->pf=%d; c->af=%d; %s'
                    % ((parent, v, SENTINEL) + fl + (text,)))
            want = '%x %x %s' % (swapped(v, 8), SENTINEL, ' '.join(map(str, fl)))
            cases.append((body, pr.replace('TARGET', 'c->%s' % parent), want))
    # Round-trip at both widths: swapping twice is the identity.
    for enc, parent, v, w in ((b'\x0f\xc8', 'rax', 0xDEADBEEF, 4),
                              (b'\x49\x0f\xc8', 'r8', 0x0123456789ABCDEF, 8)):
        text = lift(enc)
        body = 'c->%s = 0x%XULL; c->r11 = 0x%XULL; %s %s' % (parent, v, SENTINEL, text, text)
        want = '%x %x 0 0 0 0 0 0' % (v, SENTINEL)
        cases.append((body, pr.replace('TARGET', 'c->%s' % parent), want))

    cc = find_cc()
    if not cc:
        print('test_lift64_bswap: text checks passed; no C compiler found, '
              '%d compiled cases NOT run' % len(cases))
        sys.exit(1)
    src = ['#include <stdio.h>', '#include <math.h>', '#include "cpu64.h"',
           'int64_t g_image_delta = 0;', 'int main(void) {']
    for body, prt, _ in cases:
        src.append('{ static CPU cpu; CPU *c = &cpu; %s\n %s }' % (body, prt))
    src.append('return 0; }')
    with tempfile.TemporaryDirectory() as t:
        c_path = os.path.join(t, 't.c')
        exe = os.path.join(t, 't.exe' if os.name == 'nt' else 't')
        open(c_path, 'w').write('\n'.join(src) + '\n')
        cmd = [cc, '-O1', '-I', RUNTIME, c_path, '-o', exe]
        if os.name != 'nt':
            cmd.append('-lm')
        subprocess.check_call(cmd)
        out = subprocess.check_output([exe]).decode().split('\n')
    bad = 0
    for (body, _, want), got in zip(cases, out):
        if got.strip() != want:
            bad += 1
            print('FAIL: want %s got %s\n  %s' % (want, got.strip(), body[:140]))
    print('test_lift64_bswap: %d compiled cases, %d failed' % (len(cases), bad))
    sys.exit(1 if bad else 0)


if __name__ == '__main__':
    main()
