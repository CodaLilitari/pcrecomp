# PEF tools (classic Mac OS, PowerPC)

Names from a game's Mac port, carried onto its PC exe.

Mac ports of Windows games from the late 1990s and early 2000s shipped as PEF
code fragments (the data fork starts `Joy!peffpwpc`), most of them built with
CodeWarrior. CodeWarrior leaves a traceback table after nearly every function,
and with its default settings that table holds the function's mangled C++
name. So a Mac port is often a fully named build of the same engine the PC exe
was compiled from. Westlake's 2003 Star Wars: Galactic Battlegrounds names
8,359 functions this way, every engine class included (`RGE_*`, `TRIBE_*`, the
AI modules, the UI panels). The PC exe has none.

The two builds share no bytes (different compiler, different CPU), but they
share the program's shape. `match.py` uses that shape to put the Mac names on
the PC functions that pcrecomp's catalog found.

## The pipeline

```
Mac app (data fork)
   | pef.py       container, pidata, loader (imports, exports, relocations),
   |              traceback names -> start, size, mangled, demangled
   | xrefs.py     per function: TOC strings, bl calls, glue imports
   v
mac_xrefs.json                          PC exe
                                           | tools/disasm/disasm32.py -> functions.json
                                           | pe_xrefs.py   per function: strings, calls
                                           v
                                        pc_xrefs.json
   \___________________ match.py ___________________/
                           |
             names.tsv, names.json -> tools/pe/merge_names.py -> the lift
```

```bash
python tools/pef/pef.py "Galactic Battlegrounds"                       # summary
python tools/pef/xrefs.py "Galactic Battlegrounds" -o mac_xrefs.json
python tools/disasm/disasm32.py Battlegrounds.exe -o functions.json
python tools/pef/pe_xrefs.py Battlegrounds.exe functions.json -o pc_xrefs.json
python tools/pef/match.py pc_xrefs.json mac_xrefs.json --tsv names.tsv --names-json names.json
python tools/pe/merge_names.py --source mac=names.json -o merged.json
python tools/pef/pef.py --selftest && python tools/pef/match.py --selftest
```

The self-tests build their own small PEF file and matching problem, so they
need no game files.

## Things that are not like PE

* **Code reaches data through the TOC.** Every function runs with `r2` holding
  the fragment's TOC, found in the main transition vector's second word. A
  string or global is a `lwz rX,d(r2)` of a TOC entry, and the entry's meaning
  comes from the loader's relocations. `run_relocations` executes that
  bytecode and labels each data word: relative to code, relative to data, a
  vtable slot, or an imported symbol.
* **Strings are pooled.** CodeWarrior often loads one base per source file and
  walks its strings with `addi rY,rX,k`, so `xrefs.py` follows data addresses
  through registers within a function.
* **Imports go through glue.** A call into another fragment (CarbonLib,
  DrawSprocket, OpenPlay) is a `bl` to a stub that loads a transition vector
  from the TOC (`lwz r12,d(r2); stw r2,20(r1); lwz r0,0(r12); ...`).
* **Newlines are CR.** CodeWarrior's default `\n` is 0x0D, so strings are
  normalised before they're compared with the PC build's.
* **Pattern-initialized data.** The data section is usually `pidata`, a small
  run-length bytecode that `unpack_pidata` expands.
* **Source order survives, sometimes backwards.** Both compilers emit a source
  file's functions in order, which makes a strong check and lets gaps between
  trusted pairs be filled. One build may lay a file out in reverse: Galactic
  Battlegrounds' Mac Clone Campaigns build does and its base game doesn't, so
  `match.py` accepts either direction locally.

## What it finds

Star Wars: Galactic Battlegrounds, Mac 1.1.1 onto PC v1.1 (first pass):

| | PC functions (disasm32) | Named | Anchors | Call graph | Order fill |
| --- | --- | --- | --- | --- | --- |
| Battlegrounds.exe | 7,393 | 3,308 (44.7%) | 338 | 1,976 | 994 |
| battlegrounds_x1.exe | 7,422 | 2,931 (39.5%) | 323 | 1,735 | 873 |

Not done yet: vtables (`RelocVTable8` marks them on the Mac side), pairing
Westlake's Win32 and DirectX stand-ins (`IDirectDrawSurface_Mac`,
`HDC_Mac`...) with PC imports, and confidence scores.

Demangling uses `tools/cpp/mac_unmangler.py`.
