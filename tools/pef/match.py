#!/usr/bin/env python3
"""
match.py - carry a Mac (PEF) build's function names onto the PC exe of the
same game.

A Mac port compiled from the same sources is a different compiler on a
different CPU, so nothing matches byte for byte. What survives is the
program's shape:

  1. anchors      a string used by exactly one function on each side pairs
                  those two functions
  2. call graph   from every pair, unmatched callees (then callers) that are
                  one-to-one on both sides pair up; with several, the closest
                  by size ratio, call count and string count, when it is clearly
                  closest both ways
  3. source order both builds emit a source file's functions in the same order,
                  so a pair whose Mac position disagrees with its PC
                  neighbours' is dropped (unless two or more unique strings hold
                  it). Either direction counts: a build may lay a file out
                  backwards (the Mac Clone Campaigns build of Star Wars:
                  Galactic Battlegrounds does, the base game does not)
  4. gap fill     between two trusted neighbours, equal numbers of unmatched
                  functions on both sides pair in order (or reverse order), if
                  every pair's size ratio is plausible

    python tools/pef/match.py pc_xrefs.json mac_xrefs.json --tsv names.tsv --names-json names.json
    python tools/pef/match.py --selftest

--names-json is {"0x00401000": {"name": ..., ...}}, a source for
tools/pe/merge_names.py.
"""
import argparse
import csv
import collections
import json
import math
import sys

PPC_X86_RATIO = 1.45   # CodeWarrior PPC code runs ~1.2-1.8x MSVC x86 for the same function


def canon(s):
    return " ".join(s.replace("\r", " ").replace("\n", " ").split())


def match(pc, mac, log=print, seeds=None):
    pc_str, mac_str = collections.defaultdict(set), collections.defaultdict(set)
    for a, v in pc.items():
        for s in v["strings"]:
            pc_str[canon(s)].add(a)
    for a, v in mac.items():
        for s in v["strings"]:
            mac_str[canon(s)].add(a)

    votes = collections.defaultdict(collections.Counter)
    for s, ps in pc_str.items():
        ms = mac_str.get(s)
        if ms and len(ps) == 1 and len(ms) == 1 and len(s) >= 4:
            votes[next(iter(ps))][next(iter(ms))] += 1
    result, taken = {}, {}
    for p, c in sorted(votes.items(), key=lambda kv: -sum(kv[1].values())):
        (m, n), *rest = c.most_common(2)
        if rest and rest[0][1] == n or m in taken:
            continue
        result[p] = (m, "strings", n)
        taken[m] = p
    log(f"string anchors: {len(result)}")
    # Seeds: pairs already known from elsewhere (an earlier run's best names,
    # vtables, registration tables). They anchor the call graph and the gap
    # fill like string anchors, and the source-order check leaves them alone.
    nseed = 0
    for p, m in (seeds or {}).items():
        if p in pc and m in mac and p not in result and m not in taken:
            result[p] = (m, "seed", 0)
            taken[m] = p
            nseed += 1
    if seeds is not None:
        log(f"seeds: {nseed} of {len(seeds)}")

    pc_callers, mac_callers = collections.defaultdict(set), collections.defaultdict(set)
    for a, v in pc.items():
        for t in set(v["calls"]):
            pc_callers[t].add(a)
    for a, v in mac.items():
        for t in set(v["calls"]):
            mac_callers[t].add(a)

    def size_pc(a):
        return max(1, pc[a]["end"] - a)

    def size_mac(a):
        return max(1, mac[a]["end"] - a)

    def dist(p, m):
        return (abs(math.log(size_mac(m) / size_pc(p) / PPC_X86_RATIO))
                + 0.3 * abs(len(set(pc[p]["calls"])) - len(set(mac[m]["calls"])))
                + 0.3 * abs(len(pc[p]["strings"]) - len(mac[m]["strings"])))

    for rnd in range(1, 41):
        new = {}
        for p, (m, _, _) in list(result.items()):
            for rp, rm in (({t for t in set(pc[p]["calls"]) if t in pc}, {t for t in set(mac[m]["calls"]) if t in mac}),
                           (pc_callers.get(p, set()), mac_callers.get(m, set()))):
                up = [x for x in rp if x not in result and x not in new]
                um = [y for y in rm if y not in taken and y not in new.values()]
                if not up or not um:
                    continue
                if len(up) == 1 and len(um) == 1:
                    cand = [(up[0], um[0])]
                else:
                    cand = []
                    for x in up:
                        ds = sorted((dist(x, y), y) for y in um)
                        if len(ds) == 1 or ds[0][0] + 0.35 < ds[1][0]:
                            y = ds[0][1]
                            back = sorted((dist(z, y), z) for z in up)
                            if back[0][1] == x and (len(back) == 1 or back[0][0] + 0.35 < back[1][0]):
                                cand.append((x, y))
                for x, y in cand:
                    if dist(x, y) < 1.6:
                        new[x] = y
        used = collections.Counter(new.values())
        added = 0
        for x, y in new.items():
            if used[y] == 1 and y not in taken and x not in result:
                result[x] = (y, "callgraph", rnd)
                taken[y] = x
                added += 1
        log(f"call graph round {rnd}: +{added} (total {len(result)})")
        if not added:
            break

    pcs, macs = sorted(pc), sorted(mac)
    pi = {a: i for i, a in enumerate(pcs)}
    mi = {a: i for i, a in enumerate(macs)}

    def consistent(p, m, W=6):
        seq = sorted((pi[q], mi[result[q][0]]) for q in result if q != p and abs(pi[q] - pi[p]) <= 40)
        nb = [x for x in seq if x[0] < pi[p]][-W:] + [x for x in seq if x[0] > pi[p]][:W]
        if len(nb) < 3:
            return None
        best = 0
        for sign in (1, -1):
            best = max(best, sum(1 for qi, qm in nb
                                 if (qi - pi[p]) * (qm - mi[m]) * sign > 0
                                 and abs(qm - mi[m]) <= 3 * abs(qi - pi[p]) + 12))
        return best / len(nb)

    dropped = 0
    for p in sorted(result, key=lambda q: pi[q]):
        m, how, sc = result[p]
        if how == "seed" or (how == "strings" and sc >= 2):
            continue
        c = consistent(p, m)
        if c is not None and c < 0.5:
            del result[p], taken[m]
            dropped += 1
    log(f"source order: dropped {dropped}, kept {len(result)}")

    def size_ok(p, m):
        return abs(math.log(size_mac(m) / size_pc(p) / PPC_X86_RATIO)) < 1.1

    filled_total = 0
    for _ in range(6):
        filled = 0
        trusted = sorted((pi[p], mi[m]) for p, (m, _, _) in result.items())
        for (ap_, am), (bp, bm) in zip(trusted, trusted[1:]):
            if bp <= ap_ or bm == am:
                continue
            up = [pcs[i] for i in range(ap_ + 1, bp) if pcs[i] not in result]
            rng = range(am + 1, bm) if bm > am else range(am - 1, bm, -1)
            um = [macs[i] for i in rng if macs[i] not in taken]
            if up and len(up) == len(um) <= 24 and all(size_ok(x, y) for x, y in zip(up, um)):
                for x, y in zip(up, um):
                    result[x] = (y, "order", len(up))
                    taken[y] = x
                    filled += 1
        filled_total += filled
        if not filled:
            break
    log(f"gap fill: +{filled_total} (total {len(result)})")
    return result


def selftest():
    # six PC functions; the Mac lays the same file out backwards, 1.5x the size
    pc = {0x1000 + 16 * i: dict(end=0x1010 + 16 * i, strings=[], calls=[]) for i in range(6)}
    mac = {0x100 + 24 * i: dict(end=0x118 + 24 * i, strings=[], calls=[], name=f"f{i}", demangled=f"f{i}")
           for i in range(6)}
    pc[0x1000]["strings"] = ["alpha alpha"]
    pc[0x1050]["strings"] = ["omega omega"]
    mac[0x100 + 24 * 5]["strings"] = ["alpha alpha"]
    mac[0x100]["strings"] = ["omega\r omega"]
    r = match(pc, mac, log=lambda *_: None)
    got = {p: m for p, (m, _, _) in r.items()}
    want = {0x1000 + 16 * i: 0x100 + 24 * (5 - i) for i in range(6)}
    assert got == want, {hex(k): hex(v) for k, v in got.items()}
    # seeds stand in for the string anchors: the same answer from two seeds,
    # and a seed survives even where nothing else supports it
    for k in pc:
        pc[k]["strings"] = []
    for k in mac:
        mac[k]["strings"] = []
    r = match(pc, mac, log=lambda *_: None, seeds={0x1000: 0x100 + 24 * 5, 0x1050: 0x100})
    got = {p: m for p, (m, _, _) in r.items()}
    assert got == want, {hex(k): hex(v) for k, v in got.items()}
    assert r[0x1000][1] == "seed" and r[0x1010][1] == "order"
    print("match selftest: OK")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("pc_xrefs", nargs="?", help="pe_xrefs.py output")
    ap.add_argument("mac_xrefs", nargs="?", help="xrefs.py output")
    ap.add_argument("--tsv", help="pc address, mac start, how, score, mangled, demangled, sizes")
    ap.add_argument("--names-json", help="{pc address: {name, mangled, how, score}} for merge_names.py")
    ap.add_argument("--seeds", help="TSV with pc_address and mac_name (mangled) columns: known pairs to start from")
    ap.add_argument("--selftest", action="store_true")
    a = ap.parse_args(argv)
    if a.selftest:
        selftest()
        return 0
    if not (a.pc_xrefs and a.mac_xrefs):
        ap.error("pc_xrefs and mac_xrefs required")
    pc = {int(k): v for k, v in json.load(open(a.pc_xrefs))["functions"].items()}
    mac = {int(k): v for k, v in json.load(open(a.mac_xrefs))["functions"].items()}
    seeds = None
    if a.seeds:
        by_name = collections.defaultdict(list)
        for k, v in mac.items():
            by_name[v["name"].lstrip(".")].append(k)
        seeds = {}
        for row in csv.DictReader(open(a.seeds), delimiter="\t"):
            ms = by_name.get((row.get("mac_name") or row.get("mangled") or "").lstrip("."), [])
            if len(ms) == 1:
                seeds[int(row["pc_address"], 16)] = ms[0]
    r = match(pc, mac, seeds=seeds)
    print(f"named {len(r):,} of {len(pc):,} PC functions ({100 * len(r) / max(1, len(pc)):.1f}%)")
    if a.tsv:
        with open(a.tsv, "w") as f:
            f.write("pc_address\tmac_start\thow\tscore\tmangled\tdemangled\tpc_size\tmac_size\n")
            for p in sorted(r):
                m, how, sc = r[p]
                f.write(f"0x{p:08X}\t0x{m:06X}\t{how}\t{sc}\t{mac[m]['name']}\t{mac[m]['demangled']}\t"
                        f"{pc[p]['end'] - p}\t{mac[m]['end'] - m}\n")
    if a.names_json:
        json.dump({f"0x{p:08X}": dict(name=mac[m]["demangled"], mangled=mac[m]["name"], how=how, score=sc)
                   for p, (m, how, sc) in sorted(r.items())}, open(a.names_json, "w"), indent=1)
    return 0


if __name__ == "__main__":
    sys.exit(main())
