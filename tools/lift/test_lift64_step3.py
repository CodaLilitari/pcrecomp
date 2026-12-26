"""lift64 step 3: popcnt/lzcnt/xgetbv/sfence/vzeroupper, SSE4.1 packed ops,
haddps, 128-bit VEX forms, cpuid AVX masking - compiled and run.

Expected values are computed here from each instruction's definition (Python
ints/floats), never by re-reading the generated C. A ymm form must stay a
RECOMP_TODO: the CPU model has no YMM register to be right with.

Run: python3 tools/lift/test_lift64_step3.py  (needs capstone and a C compiler)
"""
import os, shutil, struct, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from capstone import Cs, CS_ARCH_X86, CS_MODE_64
from lift64_cpu import Lifter
RUNTIME = os.path.normpath(os.path.join(HERE, '..', '..', 'runtime', 'recomp64_cpu'))

def dis(code):
    md = Cs(CS_ARCH_X86, CS_MODE_64); md.detail = True
    return next(iter(md.disasm(code, 0x140001000)))

def lift(code, want, todo=False):
    insn = dis(code)
    assert insn.mnemonic == want, (code.hex(), insn.mnemonic, insn.op_str)
    text = '\n'.join(Lifter(image_size=0x10000, image_base=0x140000000).translate(insn, set()))
    assert ('RECOMP_TODO' in text) == todo, (want, insn.op_str, text)
    return text

def find_cc():
    for n in (os.environ.get('CC'), 'clang', 'cc', 'gcc'):
        if n and shutil.which(n): return shutil.which(n)
    w = r'C:\Program Files\LLVM\bin\clang.exe'
    return w if os.path.isfile(w) else None

def fbits(x): return '%x' % struct.unpack('<I', struct.pack('<f', x))[0]

def main():
    cases = []  # (body, printf, want)
    # popcnt: dest preset with stale high half at 32 bits; flags defined.
    prpop = 'printf("%llx %d %d %d %d %d %d\\n",(unsigned long long)c->rax,(int)c->cf,(int)c->zf,(int)c->of,(int)c->sf,(int)c->pf,(int)c->af);'
    for enc, bits in ((b'\xf3\x0f\xb8\xc1', 32), (b'\xf3\x48\x0f\xb8\xc1', 64)):
        t = lift(enc, 'popcnt')
        for v in (0, 1, 0x8000000000000000, 0x0123456789ABCDEF, 0xFFFFFFFFFFFFFFFF):
            vv = v & ((1 << bits) - 1); n = bin(vv).count('1')
            body = ('c->rax=0xAAAABBBBCCCCDDDDULL; c->rcx=0x%XULL; c->cf=1;c->zf=0;c->of=1;c->sf=1;c->pf=1;c->af=1; %s' % (v, t))
            cases.append((body, prpop, '%x 0 %d 0 0 0 0' % (n, int(vv == 0))))
    # lzcnt
    prlz = 'printf("%llx %d %d\\n",(unsigned long long)c->rax,(int)c->cf,(int)c->zf);'
    def lz(v, bits):
        v &= (1 << bits) - 1
        return bits if v == 0 else bits - v.bit_length()
    for enc, bits in ((b'\xf3\x0f\xbd\xc1', 32), (b'\xf3\x48\x0f\xbd\xc1', 64)):
        t = lift(enc, 'lzcnt')
        for v in (0, 1, 0x80000000, 0x0000000100000000, 0xFFFFFFFFFFFFFFFF):
            vv = v & ((1 << bits) - 1); n = lz(v, bits)
            body = 'c->rax=0xAAAABBBBCCCCDDDDULL; c->rcx=0x%XULL; %s' % (v, t)
            cases.append((body, prlz, '%x %d %d' % (n, int(vv == 0), int(n == 0))))
    # xgetbv + cpuid masking + no-op fences
    t = lift(b'\x0f\x01\xd0', 'xgetbv')
    prxg = 'printf("%llx %llx\\n",(unsigned long long)c->rax,(unsigned long long)c->rdx);'
    for idx, want in ((0, '3 0'), (1, '0 0'), (0xFFFFFFFF, '0 0')):
        cases.append(('c->rax=c->rdx=0xFFFFFFFFFFFFFFFFULL; c->rcx=%du; %s' % (idx, t), prxg, want))
    t = lift(b'\x0f\xa2', 'cpuid')
    cases.append(('c->rax=1; c->rcx=0; %s' % t,
                  'printf("%d %d\\n",(int)((c->rcx>>28)&1),(int)((c->rcx>>12)&1));', '0 0'))
    cases.append(('c->rax=7; c->rcx=0; %s' % t,
                  'printf("%d %d\\n",(int)((c->rbx>>5)&1),(int)((c->rbx>>16)&1));', '0 0'))
    for enc, m in ((b'\x0f\xae\xf8', 'sfence'), (b'\xc5\xf8\x77', 'vzeroupper')):
        t = lift(enc, m)
        cases.append(('c->rax=0x1122334455667788ULL; c->xmm[0].u64[0]=0xAULL; c->xmm[0].u64[1]=0xBULL; %s' % t,
                      'printf("%llx %llx %llx\\n",(unsigned long long)c->rax,(unsigned long long)c->xmm[0].u64[0],(unsigned long long)c->xmm[0].u64[1]);',
                      '1122334455667788 a b'))
    # packed SSE
    prx = 'printf("%llx %llx\\n",(unsigned long long)c->xmm[0].u64[0],(unsigned long long)c->xmm[0].u64[1]);'
    def setx(reg, q0, q1):
        return 'c->xmm[%d].u64[0]=0x%XULL; c->xmm[%d].u64[1]=0x%XULL;' % (reg, q0, reg, q1)
    # pcmpgtq xmm0,xmm1 : [5,-1] > [3,0] -> [-1,0]
    t = lift(b'\x66\x0f\x38\x37\xc1', 'pcmpgtq')
    cases.append((setx(0, 5, 0xFFFFFFFFFFFFFFFF) + setx(1, 3, 0) + t, prx, 'ffffffffffffffff 0'))
    # pmulld: lanes [0x10000,0xFFFFFFFF,3,0x8000] * [0x10000,2,0x11111111,0x10001]
    t = lift(b'\x66\x0f\x38\x40\xc1', 'pmulld')
    a = [0x10000, 0xFFFFFFFF, 3, 0x8000]; b = [0x10000, 2, 0x11111111, 0x10001]
    q = lambda v: v[0] | (v[1] << 32)
    r = [(x * y) & 0xFFFFFFFF for x, y in zip(a, b)]
    cases.append((setx(0, q(a[:2]), q(a[2:])) + setx(1, q(b[:2]), q(b[2:])) + t, prx,
                  '%x %x' % (q(r[:2]), q(r[2:]))))
    # pblendvb xmm2,xmm1[,xmm0]: mask msb picks src byte
    t = lift(b'\x66\x0f\x38\x10\xd1', 'pblendvb')
    dst = list(range(16)); srcb = [100 + i for i in range(16)]
    mask = [0x80 if i % 2 else 0x7F for i in range(16)]
    outb = bytes((srcb[i] if mask[i] & 0x80 else dst[i]) for i in range(16))
    pack = lambda bs: int.from_bytes(bs, 'little')
    body = (setx(2, pack(bytes(dst[:8])), pack(bytes(dst[8:]))) +
            setx(1, pack(bytes(srcb[:8])), pack(bytes(srcb[8:]))) +
            setx(0, pack(bytes(mask[:8])), pack(bytes(mask[8:]))) + t)
    cases.append((body, prx.replace('xmm[0]', 'xmm[2]'), '%x %x' % (pack(outb[:8]), pack(outb[8:]))))
    # pmovzxdq / pmovzxbd
    t = lift(b'\x66\x0f\x38\x35\xc1', 'pmovzxdq')
    cases.append((setx(1, 0x11223344AABBCCDD, 0xDEAD) + t, prx, 'aabbccdd 11223344'))
    t = lift(b'\x66\x0f\x38\x31\xc1', 'pmovzxbd')
    cases.append((setx(1, 0x1122334402FF0180, 0) + t, prx, '100000080 2000000ff'))
    # haddps xmm0,xmm1
    t = lift(b'\xf2\x0f\x7c\xc1', 'haddps')
    body = ('c->xmm[0].f32[0]=1.f;c->xmm[0].f32[1]=2.f;c->xmm[0].f32[2]=3.f;c->xmm[0].f32[3]=4.f;'
            'c->xmm[1].f32[0]=10.f;c->xmm[1].f32[1]=20.f;c->xmm[1].f32[2]=30.f;c->xmm[1].f32[3]=40.f;' + t)
    lo = int(fbits(3.0), 16) | (int(fbits(7.0), 16) << 32)
    hi = int(fbits(30.0), 16) | (int(fbits(70.0), 16) << 32)
    cases.append((body, prx, '%x %x' % (lo, hi)))
    # VEX128: vpxor xmm0,xmm1,xmm2 ; vmovd xmm0,eax ; vpshufd xmm0,xmm1,0x1b
    t = lift(b'\xc5\xf1\xef\xc2', 'vpxor')
    cases.append((setx(0, 0xFF, 0xFF) + setx(1, 0x0123456789ABCDEF, 0xF0F0F0F0F0F0F0F0) +
                  setx(2, 0x0F0F0F0F0F0F0F0F, 0x0123456789ABCDEF) + t, prx,
                  '%x %x' % (0x0123456789ABCDEF ^ 0x0F0F0F0F0F0F0F0F, 0xF0F0F0F0F0F0F0F0 ^ 0x0123456789ABCDEF)))
    t = lift(b'\xc5\xf9\x6e\xc0', 'vmovd')
    cases.append(('c->rax=0xFFFFFFFF89ABCDEFULL; c->xmm[0].u64[0]=c->xmm[0].u64[1]=~0ULL; ' + t, prx, '89abcdef 0'))
    t = lift(b'\xc5\xf9\x70\xc1\x1b', 'vpshufd')
    cases.append((setx(1, 0xBBBBBBBBAAAAAAAA, 0xDDDDDDDDCCCCCCCC) + t, prx,
                  '%x %x' % (0xCCCCCCCCDDDDDDDD, 0xAAAAAAAABBBBBBBB)))
    # ymm stays TODO
    lift(b'\xc5\xfe\x6f\xc2', 'vmovdqu', todo=True)

    cc = find_cc()
    if not cc:
        print('test_lift64_step3: text checks passed; no compiler, %d cases NOT run' % len(cases)); sys.exit(1)
    src = ['#include <stdio.h>', '#include <math.h>', '#include "cpu64.h"',
           'int64_t g_image_delta = 0;', 'int main(void) {']
    for body, prt, _ in cases:
        src.append('{ static CPU cpu; CPU *c = &cpu; %s\n %s }' % (body, prt))
    src.append('return 0; }')
    with tempfile.TemporaryDirectory() as td:
        cp, exe = os.path.join(td, 't.c'), os.path.join(td, 't.exe' if os.name == 'nt' else 't')
        open(cp, 'w').write('\n'.join(src) + '\n')
        cmd = [cc, '-O1', '-I', RUNTIME, cp, '-o', exe] + ([] if os.name == 'nt' else ['-lm'])
        subprocess.check_call(cmd)
        out = subprocess.check_output([exe]).decode().split('\n')
    bad = 0
    for (body, _, want), got in zip(cases, out):
        if got.strip() != want:
            bad += 1; print('FAIL want %s got %s\n  %s' % (want, got.strip(), body[:140]))
    print('test_lift64_step3: %d compiled cases, %d failed' % (len(cases), bad))
    sys.exit(1 if bad else 0)

if __name__ == '__main__':
    main()
