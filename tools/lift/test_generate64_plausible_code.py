"""generate64.plausible_code must see past long opening instructions.

A leaf allocator wrapper can begin lea/mov/lea/jmp: twenty bytes before the
third instruction ends. A 16-byte lookahead decoded only two instructions
and rejected such a real entry when it was reached through an allocator
function pointer.

Run: python3 tools/lift/test_generate64_plausible_code.py (needs capstone)
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from generate64 import plausible_code

BASE = 0x140001000
CODE = {
    BASE: (b'\x48\x8d\x0d\x00\x00\x00\x00'      # lea rcx, [rip]
           b'\x41\xb8\x98\x0a\x00\x00'          # mov r8d, 0xa98
           b'\x48\x8d\x15\x00\x00\x00\x00'      # lea rdx, [rip]
           b'\xe9\x00\x00\x00\x00'              # jmp next
           b'\xcc' * 16),
    BASE + 0x100: b'\xcc' * 32,
    # a complete two-instruction tail leaf in its own 16-byte slot
    BASE + 0x200: (b'\x48\x8b\x01'              # mov rax, [rcx]
                   b'\xff\x60\x28'              # jmp [rax + 0x28]
                   + b'\xcc' * 10),
    # two ordinary instructions and then padding is not a whole leaf
    BASE + 0x300: (b'\x48\x8b\x01'              # mov rax, [rcx]
                   b'\x48\x8b\x00'              # mov rax, [rax]
                   + b'\xcc' * 10),
}

def read_va(va, n):
    return CODE[va][:n]

assert plausible_code(read_va, BASE), "long lea/mov/lea entry was rejected"
assert not plausible_code(read_va, BASE + 0x100), "padding was accepted as code"
assert plausible_code(read_va, BASE + 0x200), "two-instruction tail leaf was rejected"
assert not plausible_code(read_va, BASE + 0x300), "truncated leaf was accepted as code"
print('test_generate64_plausible_code: ok')
