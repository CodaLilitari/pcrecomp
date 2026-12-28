# PCRecomp integration branch

Use this branch to test the fork's pending changes together. Pin a full commit
ID in a consuming project so a later merge cannot silently change its build.
Keep the previous revision and its measurements until that project's checks
pass with the new revision.

| Branch | Purpose |
| --- | --- |
| [main](https://github.com/CodaLilitari/pcrecomp/tree/main) | Mirror of accepted upstream work |
| [integration](https://github.com/CodaLilitari/pcrecomp/tree/integration) | Upstream plus contributions tested together |
| [x64-incremental](https://github.com/CodaLilitari/pcrecomp/tree/x64-incremental) | Separate incremental-link recovery, x64 lifting and Windows exception handling |

## First checkpoint

The base is [sp00nznet/pcrecomp at a21419f](https://github.com/sp00nznet/pcrecomp/commit/a21419f672449b719a658c2edcc6c2bac198eaab).
The history retains the submitted heads of [pull requests 401 through 427](https://github.com/sp00nznet/pcrecomp/pulls?q=is%3Apr+author%3ACodaLilitari)
as they stood at integration time. Inclusion here says nothing about upstream acceptance.

| Area | Pull requests |
| --- | --- |
| Files, profiles, registry, resources, local memory, MMIO | 401, 404, 410, 412, 414, 418, 419, 427 |
| Input, messages, display, DirectDraw, GDI and Linux x86 tests | 408, 411, 413, 415, 416, 417, 420, 425 |
| Calls, function recovery, tables, control flow and exceptions | 402, 407, 421, 423, 424, 426 |
| Differential testing and x87 state | 403, 405, 406, 409, 422 |

[406](https://github.com/sp00nznet/pcrecomp/pull/406) already contains
[409](https://github.com/sp00nznet/pcrecomp/pull/409). The shared-entry tests
exercise skipped inputs, strict completion and exact memory comparison
together. The screen test checks both keypad messages and Windows popup text.

Additional changes here cover portable test directories and SDL setup, the
flags test stack on 64-bit hosts, and a 32-bit memory checksum in the 16-bit
verifier. The x64 verifier uses the header staging and compiler detection from
[be3d03d](https://github.com/CodaLilitari/pcrecomp/commit/be3d03d5a9b5fddbcbab9bd8744616e1087ca1cf).
The specialized x64 runtime stays on its own branch.

## Win16 follow-up

The [first checkpoint](https://github.com/CodaLilitari/pcrecomp/commit/1e52b912c765e875af082d49f9aef6f91f95cbce)
remains available for tested 32-bit builds. The Win16 NE lifter now includes
[PR 428](https://github.com/sp00nznet/pcrecomp/pull/428).
A word comparison can use an internal segment selector even when the bytes
on disk hold a link in a relocation chain. Resolve the immediate separately
from a relocation on the memory address. The code change in that
merge is confined to the NE lifter and its regression test.

Run `python3 -B tools/lift/test_ne_cmp.py` for the comparison cases.
`python3 -B tools/ne/test_ne_codemap.py` also runs a synthetic code map.
Its optional comparisons with local exports can report skips.

[PR 429](https://github.com/sp00nznet/pcrecomp/pull/429) preserves a Win16
global handle when growth fits in a single selector. Larger tiled blocks
still use consecutive selectors. On Windows with LLVM, run
`python -B tools/ne/test_globalrealloc.py` to exercise the host with a
synthetic heap. Set `RECOMP_CC` to the path to `clang.exe` if needed.

This follow-up includes PRs 401 through 429. The Win32 runtime and
32-bit lifting code match the first checkpoint. Consumers can keep that
pin until they need the Win16 changes or another tested update.

## Rechecking the combination

Run from the repository root with Python, Capstone, Unicorn and a C compiler.
The two Linux host runs also need SDL2, SDL2_ttf and development libraries for
both target architectures. Use a private temporary directory for the builds.

```sh
set -e
export TMPDIR="$(mktemp -d)"
for test in tools/disasm/test_*.py tools/lift/test_*.py
do
    python3 -B "$test"
done
python3 -B tools/lift/difftest.py
python3 -B tools/lift/difftest.py --self-check
python3 -B tools/lift/sse_selftest.py
HLE_BASED=0 sh runtime/win32hle/build_selftests.sh
HLE_BASED=1 sh runtime/win32hle/build_selftests.sh
```

On Windows use the MinGW-w64 POSIX toolchain with the compatibility headers
in `runtime/win32hle/win` for the host tests. The hardware x64 verifier uses
MSVC and MASM. Set `VCVARS64` to the path to `vcvars64.bat` for a custom install.
See [the tool guide](TOOLS.md) for individual commands. These checks use
synthetic fixtures. A project's own lift, host and gameplay checks remain
separate.
