#!/usr/bin/env python3
"""ME3 (2026-12-14): report-only map of the guest code that writes the D3D device (TU6), for CaptureDelta's watch-chunk
audit (work/performance_plan_1214.md item 1). Writes NO watch list: a coverage table + the unresolved paths.

The device pointer is the global 0x83A5F1A8 (lis rX,0x83A6 / lwz rY,-0xE58(rX); work/me3_perf_map/render.tsv row 74,
anchors 82B654B4 and 82AC3E70). For every function that loads it, and for every function that gets a device-derived
value as an argument (direct calls, tail calls, the render/sampler state tables 0x839A31D8 / 0x839A3698), a may-dataflow
over the PowerPC code (all paths, register sets, stack spills) finds the stores through a device-derived base:
  proven   device + constant offset, size known (D-form, indexed with a constant, stmw, dcbz, VMX128);
  unresolved  device + unknown index (dx), bulk calls (memcpy / memset with dev in r3), indirect calls with the device
           as an argument, computed jumps with the device live, the device pointer stored to non-stack memory (aliases).
Each store is mapped to CaptureDelta's 41 compared chunks (backend/queued.cpp: 0x480..0x77F, 10112..11007, 12160..13063
of the 13064-byte snapshot), boundary crossings mark both chunks. Functions Renut replaces natively (their guest body
does not run with Renut on) are listed apart: their host code must mark (me2_watch.h) itself.

  python -I tools/callgraph.py build
  python -I tools/me3/devwriters_map.py [--out work/me3_perf_map/devwriters]   # from me3-nx
"""
import argparse
import bisect
import collections
import json
import os
import re
import struct
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BASE = 0x82000000
DEV_GLOBAL = 0x83A5F1A8
SNAPSHOT = 13064
FLOAT_LO, FLOAT_HI = 0x780, 0x2780          # VertexShaderF + PixelShaderF: compared by m_Pending groups, not chunks
UNREAD_END = 0x480
PRIV_LO, PRIV_HI = 11008, 12160
STATE_TABLES = ((0x839A31D8, 101), (0x839A3698, 20))
MEMFUNCS = {0x8332DD70: 'memcpy', 0x8335AC08: 'memset?', 0x831478E8: 'XMemCpy'}
D3D_LO, D3D_HI = 0x82E70000, 0x82EA0000     # refined at run time from the known D3D functions
CAP = 6
SAVE_REST_LO, SAVE_REST_HI = 0x8332DC00, 0x8332DD68  # the register save / restore helpers (TU6)


def chunk_offsets():
    """The 41 compared chunks as (index in the compared list, device offset, size)."""
    head = [i * 64 for i in range(UNREAD_END // 64, FLOAT_LO // 64)]
    tail = []
    at = FLOAT_HI
    while at < SNAPSHOT:
        if not (at >= PRIV_LO and at + 64 <= PRIV_HI):
            tail.append(at)
        at += 64
    offs = head + tail
    assert len(offs) == 41, len(offs)
    return [(k, o, min(64, SNAPSHOT - o)) for k, o in enumerate(offs)]


CHUNKS = chunk_offsets()
CHUNK_AT = {o: k for k, o, _ in CHUNKS}


def region(off):
    if off < 0:
        return 'negative'
    if off < UNREAD_END:
        return 'head-unread'
    if off < FLOAT_LO:
        return 'compared'
    if off < FLOAT_HI:
        return 'float-consts'
    if PRIV_LO <= off < PRIV_HI:
        return 'private-unread'
    if off < SNAPSHOT:
        return 'compared'
    if off < 0x6080:
        return 'beyond-snapshot'
    return 'outside-device'


def chunks_of(off, size):
    """Compared-chunk indexes that bytes [off, off + size) touch."""
    out = set()
    for b in range(off & ~63, off + size, 64):
        if b in CHUNK_AT and region(b) == 'compared':
            out.add(CHUNK_AT[b])
    return out


# ---------------------------------------------------------------- values
# A register / stack slot holds a frozenset of tags:
#   ('c', v)   constant;  ('d', off) device + off;  ('dx', off) device + off + unknown;  ('ld', off) loaded from dev+off
def add_vals(a, imm):
    out = set()
    for t in a:
        if t[0] == 'c':
            out.add(('c', (t[1] + imm) & 0xFFFFFFFF))
        elif t[0] == 'd':
            out.add(('d', t[1] + imm))
        elif t[0] == 'dx':
            out.add(t)  # absorbing: a pointer walk keeps its lowest known offset (termination in loops)
    return out


def has_dev(vals):
    return any(t[0] in ('d', 'dx') for t in vals)


def cap(vals):
    """Monotone widening: any dx (or more than CAP values) folds every device tag into one ('dx', lowest offset)."""
    d = [t[1] for t in vals if t[0] in ('d', 'dx')]
    if d and (len(vals) > CAP or any(t[0] == 'dx' for t in vals)):
        return frozenset([('dx', min(d))] + [t for t in vals if t[0] not in ('d', 'dx')][:CAP])
    if len(vals) <= CAP:
        return frozenset(vals)
    return frozenset(list(vals)[:0])


class State:
    __slots__ = ('r', 'sp', 'slots', 'ctr')

    def __init__(self, r=None, sp=0, slots=None, ctr=frozenset()):
        self.r = r or {}
        self.sp = sp
        self.slots = slots or {}
        self.ctr = ctr

    def copy(self):
        return State(dict(self.r), self.sp, dict(self.slots), self.ctr)

    def get(self, i):
        return self.r.get(i, frozenset())

    def set(self, i, v):
        v = cap(v)
        if v:
            self.r[i] = v
        else:
            self.r.pop(i, None)

    def merge(self, o):
        """self |= o; True if self grew."""
        grew = False
        for k, v in o.r.items():
            cur = self.r.get(k, frozenset())
            n = cap(cur | v)
            if n != cur:
                self.r[k] = n
                grew = True
        if self.sp != o.sp and self.sp is not None:
            self.sp = None
            self.slots = {}
            grew = True
        if self.sp is not None:
            for k, v in o.slots.items():
                cur = self.slots.get(k, frozenset())
                n = cap(cur | v)
                if n != cur:
                    self.slots[k] = n
                    grew = True
        n = cap(self.ctr | o.ctr)
        if n != self.ctr:
            self.ctr = n
            grew = True
        return grew


def simm(w):
    d = w & 0xFFFF
    return d - 0x10000 if d & 0x8000 else d


# D-form stores: opcode -> (size, update)
DSTORE = {36: (4, 0), 37: (4, 1), 38: (1, 0), 39: (1, 1), 44: (2, 0), 45: (2, 1), 52: (4, 0), 53: (4, 1),
          54: (8, 0), 55: (8, 1)}
FP_DSTORE = {52, 53, 54, 55}
# X-form stores: xo -> (size, update); vector sizes are 16 (aligned down for stvx)
XSTORE = {151: (4, 0), 183: (4, 1), 215: (1, 0), 247: (1, 1), 407: (2, 0), 439: (2, 1), 149: (8, 0), 181: (8, 1),
          663: (4, 0), 695: (4, 1), 727: (8, 0), 759: (8, 1), 983: (4, 0), 662: (4, 0), 918: (2, 0), 660: (8, 0),
          231: (16, 0), 487: (16, 0), 135: (1, 0), 167: (2, 0), 199: (4, 0), 647: (16, 0), 679: (16, 0),
          903: (16, 0), 935: (16, 0), 150: (4, 0), 214: (8, 0)}
XSTORE_FP_OR_VEC = {663, 695, 727, 759, 983, 231, 487, 135, 167, 199, 647, 679, 903, 935}
VMX128_STORE = {0x183: 4, 0x1C3: 16, 0x3C3: 16, 0x503: 16, 0x543: 16, 0x703: 16, 0x743: 16}
X_RA_WRITERS = {28, 60, 444, 412, 124, 316, 284, 476, 24, 536, 792, 824, 27, 539, 794, 26, 58, 954, 922, 986}
X_NO_GPR = {0, 32, 4, 68, 598, 854, 278, 246, 86, 54, 470, 982, 144, 467, 146, 178, 1014, 103, 359, 7, 39, 71, 6, 38,
            519, 551, 775, 807, 535, 599, 210, 242}
X_UPDATE_LOAD = {55, 119, 311, 375, 53, 373, 567, 631}
X_LOAD_GPR = {23: 4, 87: 1, 279: 2, 343: 2, 21: 8, 341: 4, 534: 4, 790: 2, 20: 4, 84: 8}
VOLATILE = (0, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12)


class Analyzer:
    def __init__(self, img, starts, hooked_replaced):
        self.img = img
        self.starts = starts
        self.alias_globals = {DEV_GLOBAL}
        self.hooked_replaced = hooked_replaced
        self.returns_dev = set()
        # results
        self.stores = collections.defaultdict(list)       # func -> [(insn, off, size, kind, ctx)]
        self.dx = collections.defaultdict(list)           # func -> [(insn, base_off, size, ctx)]
        self.bulk = collections.defaultdict(list)         # func -> [(insn, callee, off, len, ctx)]
        self.indirect = collections.defaultdict(list)     # func -> [(insn, args, ctr, ctx)]
        self.jumps = collections.defaultdict(list)        # func -> [(insn, regs)]
        self.escapes = collections.defaultdict(list)      # func -> [(insn, where)]
        self.calls_out = collections.defaultdict(set)     # (callee, argsig) contexts
        self.devloads = collections.defaultdict(int)      # func -> device-global loads

    def word(self, a):
        return struct.unpack_from('>I', self.img, a - BASE)[0]

    def fend(self, f):
        i = bisect.bisect_right(self.starts, f)
        return self.starts[i] if i < len(self.starts) else f + 0x1000

    def analyze(self, f, seed, ctx):
        """seed: dict reg -> frozenset. ctx: a label (who seeded it)."""
        end = self.fend(f)
        self.r3_seeded = 3 in seed
        st0 = State()
        for k, v in seed.items():
            st0.set(k, v)
        states = {f: st0}
        work = [f]
        seen_insn = set()
        rec = set()
        while work:
            a = work.pop()
            st = states[a].copy()
            succ = self.step(f, a, end, st, ctx, rec)
            seen_insn.add(a)
            for s in succ:
                if not (f <= s < end):
                    continue
                if s not in states:
                    states[s] = st.copy()
                    work.append(s)
                elif states[s].merge(st):
                    work.append(s)
        return seen_insn

    def record(self, rec, key, lst, item):
        if key not in rec:
            rec.add(key)
            lst.append(item)

    def store(self, f, a, base_vals, d, size, kind, ctx, rec, stored=None, st=None, ra=None):
        for t in base_vals:
            if t[0] == 'd':
                self.record(rec, ('s', a, t[1] + d), self.stores[f], (a, t[1] + d, size, kind, ctx))
            elif t[0] == 'dx':
                self.record(rec, ('x', a, t[1] + d), self.dx[f], (a, t[1] + d, size, ctx))
        if stored is not None and has_dev(stored):
            if ra == 1 and st is not None and st.sp is not None:
                return  # spill: handled by caller
            where = sorted('%s:%X' % (t[0], t[1]) for t in base_vals) or ['?']
            self.record(rec, ('e', a), self.escapes[f], (a, ' '.join(where)))
            for t in base_vals:
                if t[0] == 'c' and 0x82000000 <= (t[1] + d) & 0xFFFFFFFF < 0x84000000:
                    self.alias_globals.add((t[1] + d) & 0xFFFFFFFF)

    def call(self, f, a, target, st, ctx, rec, tail=False):
        if SAVE_REST_LO <= target < SAVE_REST_HI:
            return  # __savegprlr / __restgprlr / __savefpr / __restfpr: no argument register changes
        args = {}
        for r in range(3, 11):
            v = st.get(r)
            dv = frozenset(t for t in v if t[0] in ('d', 'dx', 'c'))
            if has_dev(dv):
                args[r] = dv
        if target in MEMFUNCS:  # bulk: the destination only (a device source is a read); never seeded
            ln = [t[1] for t in st.get(5) if t[0] == 'c']
            for t in st.get(3):
                if t[0] in ('d', 'dx'):
                    self.record(rec, ('b', a, t), self.bulk[f],
                                (a, MEMFUNCS[target], t[0], t[1], ln[0] if len(ln) == 1 else None, ctx))
        elif args:
            sig = tuple(sorted((r, tuple(sorted(v))) for r, v in args.items()))
            self.calls_out[target].add((sig, '%08X@%08X' % (f, a)))
        if not tail:
            for r in VOLATILE:
                st.r.pop(r, None)
            if target in self.returns_dev:
                st.set(3, {('d', 0)})

    def step(self, f, a, end, st, ctx, rec):
        w = self.word(a)
        op = w >> 26
        rt = (w >> 21) & 31
        ra = (w >> 16) & 31
        rb = (w >> 11) & 31
        nxt = [a + 4]
        if op == 14 or op == 12 or op == 13:  # addi / addic
            if op == 14 and ra == 0:
                st.set(rt, {('c', simm(w) & 0xFFFFFFFF)})
            else:
                st.set(rt, add_vals(st.get(ra), simm(w)))
            return nxt
        if op == 15:  # addis
            if ra == 0:
                st.set(rt, {('c', (simm(w) << 16) & 0xFFFFFFFF)})
            else:
                st.set(rt, add_vals(st.get(ra), simm(w) << 16))
            return nxt
        if op in (24, 25):  # ori / oris: rA = rS | imm
            imm = (w & 0xFFFF) << (16 if op == 25 else 0)
            src = st.get(rt)
            if imm == 0:
                st.set(ra, src)
            else:
                st.set(ra, {('c', t[1] | imm) for t in src if t[0] == 'c'})
            return nxt
        if op in (20, 21, 23, 26, 27, 28, 29, 30):
            st.set(ra, set())
            return nxt
        if op in (7, 8):
            st.set(rt, set())
            return nxt
        if op in (32, 33, 34, 35, 40, 41, 42, 43, 58):  # GPR loads
            d = simm(w) if op != 58 else simm(w) & ~3
            base = st.get(ra) if ra else frozenset([('c', 0)])
            v = set()
            if op in (32, 33) or (op == 58 and (w & 3) in (0, 1)):
                for t in base:
                    if t[0] == 'c' and ((t[1] + d) & 0xFFFFFFFF) in self.alias_globals:
                        v.add(('d', 0))
                        self.devloads[f] += 1
                    elif t[0] == 'd':
                        v.add(('ld', t[1] + d))
                if ra == 1 and st.sp is not None:
                    v |= st.slots.get(st.sp + d, frozenset())
            upd = op in (33, 35, 41, 43) or (op == 58 and (w & 3) == 1)
            if upd and ra:
                st.set(ra, add_vals(st.get(ra), d))
            st.set(rt, v)
            return nxt
        if op == 46:  # lmw
            for r in range(rt, 32):
                v = frozenset()
                if ra == 1 and st.sp is not None:
                    v = st.slots.get(st.sp + simm(w) + 4 * (r - rt), frozenset())
                st.set(r, v)
            return nxt
        if op in (48, 49, 50, 51):  # fp loads (update forms move rA)
            if op in (49, 51) and ra:
                st.set(ra, add_vals(st.get(ra), simm(w)))
            return nxt
        if op in DSTORE or op == 62 or op == 47:
            if op == 62:
                d = simm(w) & ~3
                size, upd = 8, (w & 3) == 1
            elif op == 47:
                d = simm(w)
                size, upd = 4 * (32 - rt), 0
            else:
                d = simm(w)
                size, upd = DSTORE[op]
            base = st.get(ra) if ra else frozenset([('c', 0)])
            stored = None if op in FP_DSTORE else st.get(rt)
            if op == 47:
                stored = frozenset().union(*[st.get(r) for r in range(rt, 32)])
            kind = {36: 'stw', 37: 'stwu', 38: 'stb', 39: 'stbu', 44: 'sth', 45: 'sthu', 52: 'stfs', 53: 'stfsu',
                    54: 'stfd', 55: 'stfdu', 62: 'std', 47: 'stmw'}[op]
            if ra == 1 and st.sp is not None:
                if op == 47:
                    for r in range(rt, 32):
                        st.slots[st.sp + d + 4 * (r - rt)] = st.get(r)
                elif stored is not None:
                    v = frozenset(t for t in stored if t[0] in ('d', 'dx'))
                    if v:
                        st.slots[st.sp + d] = v
                    else:
                        st.slots.pop(st.sp + d, None)
                if upd and op == 37:
                    st.sp = st.sp + d
                return nxt
            self.store(f, a, base, d, size, kind, ctx, rec, stored, st, ra)
            if upd and ra:
                st.set(ra, add_vals(st.get(ra), d))
            return nxt
        if op == 31:
            xo = (w >> 1) & 0x3FF
            xo9 = (w >> 1) & 0x1FF
            if xo in XSTORE or xo == 1014:
                if xo == 1014:
                    size = 128 if (w >> 21) & 1 else 32
                    kind = 'dcbz128' if size == 128 else 'dcbz'
                    upd = 0
                else:
                    size, upd = XSTORE[xo]
                    kind = 'x%d' % xo
                va = st.get(ra) if ra else frozenset([('c', 0)])
                vb = st.get(rb)
                base = set()
                for x in va:
                    for y in vb:
                        if x[0] == 'c' and y[0] == 'c':
                            base.add(('c', (x[1] + y[1]) & 0xFFFFFFFF))
                        elif x[0] in ('d', 'dx') and y[0] == 'c':
                            base.add((x[0], x[1] + (y[1] if y[1] < 0x80000000 else y[1] - 0x100000000)))
                        elif y[0] in ('d', 'dx') and x[0] == 'c':
                            base.add((y[0], y[1] + (x[1] if x[1] < 0x80000000 else x[1] - 0x100000000)))
                for x in list(va) + list(vb):
                    if x[0] in ('d', 'dx') and not any(b[0] in ('d', 'dx') for b in base):
                        base.add(('dx', x[1]))
                if xo == 1014 or kind in ('x231', 'x487'):
                    al = size if xo == 1014 else 16
                    base = {(t[0], t[1] & ~(al - 1)) if t[0] == 'd' else t for t in base}
                stored = None if (xo in XSTORE_FP_OR_VEC or xo == 1014) else st.get(rt)
                self.store(f, a, base, 0, size, kind, ctx, rec, stored, st, ra if not upd else -1)
                if upd and ra:
                    st.set(ra, base)
                return nxt
            if xo == 444 and rt == rb:  # mr rA, rS
                st.set(ra, st.get(rt))
                return nxt
            if xo == 467:  # mtspr
                spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
                if spr == 9:
                    st.ctr = frozenset(st.get(rt))
                return nxt
            if xo9 == 266:  # add
                va, vb = st.get(ra), st.get(rb)
                v = set()
                for x in va:
                    for y in vb:
                        if x[0] == 'c' and y[0] == 'c':
                            v.add(('c', (x[1] + y[1]) & 0xFFFFFFFF))
                        elif x[0] in ('d', 'dx') and y[0] == 'c':
                            v.add((x[0], x[1] + (y[1] if y[1] < 0x80000000 else y[1] - 0x100000000)))
                        elif y[0] in ('d', 'dx') and x[0] == 'c':
                            v.add((y[0], y[1] + (x[1] if x[1] < 0x80000000 else x[1] - 0x100000000)))
                for x in list(va) + list(vb):
                    if x[0] in ('d', 'dx') and not any(t[0] in ('d', 'dx') for t in v):
                        v.add(('dx', x[1]))
                st.set(rt, v)
                return nxt
            if xo9 == 40:  # subf rT = rB - rA
                v = set()
                for y in st.get(rb):
                    if y[0] in ('d', 'dx'):
                        cs = [x[1] for x in st.get(ra) if x[0] == 'c']
                        v.add(('d', y[1] - cs[0]) if len(cs) == 1 and y[0] == 'd' else ('dx', y[1]))
                st.set(rt, v)
                return nxt
            if xo in X_LOAD_GPR:
                va = st.get(ra) if ra else frozenset([('c', 0)])
                v = set()
                for x in va:
                    for y in st.get(rb):
                        if x[0] == 'c' and y[0] == 'c' and ((x[1] + y[1]) & 0xFFFFFFFF) in self.alias_globals:
                            v.add(('d', 0))
                            self.devloads[f] += 1
                st.set(rt, v)
                return nxt
            if xo in X_UPDATE_LOAD:
                st.set(ra, {('dx', t[1]) for t in st.get(ra) if t[0] in ('d', 'dx')})
                if xo not in (567, 631):
                    st.set(rt, set())
                return nxt
            if xo in X_RA_WRITERS or ((w >> 2) & 0x1FF) == 413:
                st.set(ra, set())
                return nxt
            if xo in X_NO_GPR:
                return nxt
            st.set(rt, set())
            return nxt
        if op == 4:
            k = w & 0x7F3
            if k in VMX128_STORE:
                va = st.get(ra) if ra else frozenset([('c', 0)])
                base = set()
                for x in va:
                    for y in st.get(rb):
                        if x[0] in ('d', 'dx') and y[0] == 'c':
                            base.add((x[0], x[1] + y[1]))
                        elif y[0] in ('d', 'dx') and x[0] == 'c':
                            base.add((y[0], y[1] + x[1]))
                for x in list(va) + list(st.get(rb)):
                    if x[0] in ('d', 'dx') and not any(b[0] in ('d', 'dx') for b in base):
                        base.add(('dx', x[1]))
                size = VMX128_STORE[k]
                base = {(t[0], t[1] & ~15) if (t[0] == 'd' and size == 16 and k in (0x1C3, 0x3C3)) else t
                        for t in base}
                self.store(f, a, base, 0, size, 'vmx128_%X' % k, ctx, rec)
            return nxt
        if op == 18:  # b / bl
            li = w & 0x03FFFFFC
            if li & 0x02000000:
                li -= 0x04000000
            tgt = (li if (w & 2) else a + li) & 0xFFFFFFFF
            if w & 1:
                self.call(f, a, tgt, st, ctx, rec)
                return nxt
            if f <= tgt < end:
                return [tgt]
            self.call(f, a, tgt, st, ctx, rec, tail=True)
            return []
        if op == 16:  # bc
            bo = rt
            bd = w & 0xFFFC
            if bd & 0x8000:
                bd -= 0x10000
            tgt = (bd if (w & 2) else a + bd) & 0xFFFFFFFF
            if w & 1:
                self.call(f, a, tgt, st, ctx, rec)
                return nxt
            if (bo & 0x14) == 0x14:
                return [tgt]
            return [tgt, a + 4]
        if op == 19:
            xo = (w >> 1) & 0x3FF
            bo = rt
            if xo == 16:  # bclr
                if not self.r3_seeded and any(t == ('d', 0) for t in st.get(3)):
                    self.returns_dev.add(f)
                return [] if (bo & 0x14) == 0x14 else nxt
            if xo == 528:  # bcctr
                devregs = {r: st.get(r) for r in range(3, 11) if has_dev(st.get(r))}
                if w & 1:
                    if devregs:
                        args = ' '.join('r%d=%s' % (r, ','.join('%s:%X' % t for t in sorted(v)))
                                        for r, v in devregs.items())
                        ctr = ','.join('%s:%X' % t for t in sorted(st.ctr)) or '?'
                        self.record(rec, ('i', a), self.indirect[f], (a, args, ctr, ctx))
                    for r in VOLATILE:
                        st.r.pop(r, None)
                    return nxt
                live = {r: v for r, v in st.r.items() if has_dev(v)}
                if live:
                    self.record(rec, ('j', a), self.jumps[f], (a, ' '.join('r%d' % r for r in sorted(live))))
                return [] if (bo & 0x14) == 0x14 else nxt
            return nxt
        return nxt


def find_refs(an, starts, globals_):
    """Functions with lis rX,hi(G) ... D-form load/addi/store d=lo(G) through rX, for each global G."""
    pairs = {(((x + 0x8000) >> 16) & 0xFFFF, x - (((x + 0x8000) >> 16) << 16)) for x in globals_}
    refs = collections.Counter()
    for f in starts:
        end = an.fend(f)
        lis = {}
        for x in range(f, min(end, f + 0x40000), 4):
            w = an.word(x)
            op = w >> 26
            if op == 15 and ((w >> 16) & 31) == 0:
                lis[(w >> 21) & 31] = w & 0xFFFF
            elif op in (32, 14, 36, 58) and lis.get((w >> 16) & 31) is not None and \
                    (lis[(w >> 16) & 31], simm(w)) in pairs:
                refs[f] += 1
    return refs


def load_hooks():
    """Guest functions whose body Renut replaces when it is active (their guest stores do not run)."""
    app = os.path.join(ROOT, 'app')
    files = ['src/renut_engine/gpu/d3d/hooks/device.cpp', 'src/renut_engine/gpu/d3d/hooks/draw.cpp',
             'src/renut_engine/gpu/d3d/hooks/resource.cpp', 'src/renut_engine/gpu/d3d/hooks/shader.cpp',
             'me3_src/me3_hooks.cpp']
    pat = re.compile(r'^\s*(BANJO_RENUT_HOOK(?:_RAW)?(?:_SHARED)?)\((sub_[0-9A-F]{8})[,)]', re.M)
    out = {}
    for f in files:
        t = open(os.path.join(app, f), encoding='utf-8', errors='replace').read()
        for m in pat.finditer(t):
            out[int(m.group(2)[4:], 16)] = '%s %s' % (m.group(1), f.split('/')[-1])
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--image', default=os.path.join(ROOT, 'out', 'default_image.bin'))
    ap.add_argument('--callgraph', default=os.path.join(ROOT, 'out', 'callgraph.json'))
    ap.add_argument('--out', default=os.path.join(os.path.dirname(ROOT), 'work', 'me3_perf_map', 'devwriters'))
    ap.add_argument('--d3d-funcs', default=os.path.join(ROOT, 'out', 'd3d', 'me3_d3d_funcs.toml'))
    a = ap.parse_args()
    img = open(a.image, 'rb').read()
    g = json.load(open(a.callgraph))
    starts = sorted(int(n[4:], 16) for n in g if n.startswith('sub_'))
    lo_text, hi_text = starts[0], starts[-1] + 0x1000
    hooks = load_hooks()
    names = {}
    for line in open(a.d3d_funcs, encoding='utf-8'):
        m = re.match(r'0x([0-9A-F]{8}) = \{ name = "(\w+)"', line)
        if m:
            names[int(m.group(1), 16)] = m.group(2)
    an = Analyzer(img, starts, set(hooks))

    # 1) the device-pointer loads: lis rX,0x83A6 then a D-form load with displacement -0xE58 from rX (whole function)
    raw_refs = find_refs(an, starts, {DEV_GLOBAL})
    anchors = {0x82B654B4: None, 0x82AC3E70: None}
    for x in anchors:
        f = starts[bisect.bisect_right(starts, x) - 1]
        anchors[x] = (f, raw_refs.get(f, 0))
    print('raw device-global refs: %d sites in %d functions; anchors %s' % (
        sum(raw_refs.values()), len(raw_refs),
        ', '.join('%08X in sub_%08X (%d)' % (x, f, n) for x, (f, n) in anchors.items())))

    # 2) seeds: every function with a raw ref (no args); the state-table setters (r3 = device)
    seeds = collections.defaultdict(set)   # func -> {(sig, ctx)}
    for f in raw_refs:
        seeds[f].add(((), 'global'))
    table_funcs = set()
    for tab, n in STATE_TABLES:
        for i in range(n):  # records {getter, setter, default} (tools/me3/gen_state_census.py)
            for p in struct.unpack_from('>II', img, tab + 12 * i - BASE):
                if ('sub_%08X' % p) in g:
                    table_funcs.add(p)
                    seeds[p].add((((3, (('d', 0),)),), 'state-table %08X' % tab))
    print('state-table setters seeded: %d' % len(table_funcs))

    # 3) fixpoint: analyse each (func, seed); callees reached with device args get new seeds; alias globals re-run
    done = set()
    scanned = {DEV_GLOBAL}
    rounds = 0
    while True:
        rounds += 1
        before = (len(done), len(an.alias_globals), len(an.returns_dev))
        pending = [(f, s) for f, ss in seeds.items() for s in ss if (f, s[0]) not in done]
        for f, (sig, ctx) in pending:
            done.add((f, sig))
            seed = {r: frozenset(v) for r, v in sig}
            an.analyze(f, seed, ctx)
        for callee, ctxs in list(an.calls_out.items()):
            if not (lo_text <= callee < hi_text):
                continue
            sigs = {}
            for sig, who in ctxs:
                sigs.setdefault(sig, who)
            if len(sigs) > 24:  # many contexts: fold into one dx seed per arg register
                regs = collections.defaultdict(set)
                for sig in sigs:
                    for r, v in sig:
                        regs[r] |= set(v)
                merged = tuple(sorted((r, tuple(sorted(cap(v)))) for r, v in regs.items()))
                sigs = {merged: 'folded %d contexts' % len(ctxs)}
            for sig, who in sigs.items():
                seeds[callee].add((sig, 'arg from ' + who))
        # alias globals found (the device pointer stored to a global): seed the functions that load them too
        new = an.alias_globals - scanned
        if new:
            scanned |= new
            for f in find_refs(an, starts, new):
                seeds[f].add(((), 'alias global'))
        after = (len(done), len(an.alias_globals), len(an.returns_dev))
        if after == before and not [(f, s) for f, ss in seeds.items() for s in ss if (f, s[0]) not in done]:
            break
        if rounds > 40:
            print('warning: fixpoint not reached after 40 rounds')
            break
    print('analysed %d (function, seed) contexts in %d rounds; %d functions; alias globals: %s' % (
        len(done), rounds, len({f for f, _ in done}),
        ' '.join('%08X' % x for x in sorted(an.alias_globals))))

    # 4) hypothetical: D3D-range functions never seeded, analysed with r3 = device (report apart)
    d3d_lo = min(names) & ~0xFFFF if names else D3D_LO
    d3d_hi = (max(names) + 0x10000) & ~0xFFFF if names else D3D_HI
    seeded = {f for f, _ in done}
    hyp = Analyzer(img, starts, set(hooks))
    hyp.alias_globals = set(an.alias_globals)
    hyp_funcs = [f for f in starts if d3d_lo <= f < d3d_hi and f not in seeded]
    for f in hyp_funcs:
        hyp.analyze(f, {3: frozenset([('d', 0)])}, 'hypothetical r3=device')

    write_report(a.out, an, hyp, hooks, names, raw_refs, anchors, table_funcs, (d3d_lo, d3d_hi), g)


def fname(f, names, hooks):
    s = 'sub_%08X' % f
    if f in names:
        s += ' ' + names[f]
    if f in hooks:
        s += ' [HOOKED: %s]' % hooks[f]
    return s


def write_report(out, an, hyp, hooks, names, raw_refs, anchors, table_funcs, d3d_range, g):
    os.makedirs(out, exist_ok=True)
    fanin = collections.Counter()
    for n, info in g.items():
        for c in info['calls']:
            fanin[c] += 1
    # chunk coverage
    cov = collections.defaultdict(lambda: collections.defaultdict(set))  # chunk -> kind -> funcs
    reg_counts = collections.Counter()
    rows = []
    for f, lst in an.stores.items():
        for (ins, off, size, kind, ctx) in lst:
            r = region(off)
            reg_counts[r] += 1
            ch = chunks_of(off, size) if r == 'compared' or region(off + size - 1) == 'compared' else set()
            cross = (off >> 6) != ((off + size - 1) >> 6)
            replaced = f in hooks
            for c in ch:
                cov[c]['replaced' if replaced else 'guest'].add(f)
            rows.append((f, ins, off, size, kind, r, ' '.join(str(c) for c in sorted(ch)), 'cross' if cross else '',
                         'replaced' if replaced else '', ctx))
    for f, lst in an.dx.items():
        for (ins, off, size, ctx) in lst:
            rows.append((f, ins, off, size, 'dx', 'dx-base:' + region(off), '', '', 'replaced' if f in hooks else '',
                         ctx))
    with open(os.path.join(out, 'stores.tsv'), 'w', encoding='utf-8', newline='\n') as o:
        o.write('func\tinsn\toff\tsize\tkind\tregion\tcompared_chunks\tline_cross\trenut_replaced\tseed\n')
        for r in sorted(rows):
            o.write('sub_%08X\t%08X\t0x%X\t%d\t%s\t%s\t%s\t%s\t%s\t%s\n' % r)
    hrows = []
    for f, lst in hyp.stores.items():
        for (ins, off, size, kind, ctx) in lst:
            ch = chunks_of(off, size)
            hrows.append((f, ins, off, size, kind, region(off), ' '.join(str(c) for c in sorted(ch))))
    with open(os.path.join(out, 'hypothetical_d3d_r3.tsv'), 'w', encoding='utf-8', newline='\n') as o:
        o.write('# D3D-range functions (%08X-%08X) not reached with a device argument, analysed with r3 = device\n'
                % d3d_range)
        o.write('func\tinsn\toff\tsize\tkind\tregion\tcompared_chunks\n')
        for r in sorted(hrows):
            o.write('sub_%08X\t%08X\t0x%X\t%d\t%s\t%s\t%s\n' % r)
    L = []
    L.append('# TU6 device writer map (report only), generated by tools/me3/devwriters_map.py')
    L.append('')
    L.append('Device global 0x%08X; snapshot %d bytes; 41 compared chunks.' % (DEV_GLOBAL, SNAPSHOT))
    L.append('Raw device-global references: %d sites in %d functions. Anchors: %s.' % (
        sum(raw_refs.values()), len(raw_refs),
        ', '.join('%08X in sub_%08X (%d refs)' % (x, f, n) for x, (f, n) in anchors.items())))
    L.append('State-table setters seeded with r3 = device: %d. Alias globals (device pointer stored to a global): %s.'
             % (len(table_funcs), ' '.join('%08X' % x for x in sorted(an.alias_globals))))
    L.append('Proven device stores by region: ' + ', '.join('%s %d' % kv for kv in sorted(reg_counts.items())))
    L.append('')
    L.append('## Coverage of the 41 compared chunks')
    L.append('')
    L.append('| # | offset | proven guest writers (body runs) | Renut-replaced guest writers | top writers |')
    L.append('|---:|---|---:|---:|---|')
    for k, o, s in CHUNKS:
        gw = cov[k]['guest']
        rw = cov[k]['replaced']
        top = sorted(gw, key=lambda f: -fanin['sub_%08X' % f])[:4]
        L.append('| %d | 0x%04X (%d)+%d | %d | %d | %s |' % (k, o, o, s, len(gw), len(rw),
                                                           ', '.join('sub_%08X' % f for f in top)))
    L.append('')

    def section(title, d, fmt):
        n = sum(len(v) for v in d.values())
        L.append('## %s: %d sites in %d functions' % (title, n, len(d)))
        L.append('')
        for f in sorted(d):
            for item in d[f][:12]:
                L.append('- %s: %s' % (fname(f, names, hooks), fmt(item)))
            if len(d[f]) > 12:
                L.append('- %s: ... %d more' % (fname(f, names, hooks), len(d[f]) - 12))
        L.append('')
    section('Unresolved: device + unknown index (dx)', an.dx,
            lambda i: '%08X base +0x%X size %d (%s)' % (i[0], i[1], i[2], i[3]))
    section('Unresolved: bulk calls with a device destination', an.bulk,
            lambda i: '%08X %s %s+0x%X len %s (%s)' % (i[0], i[1], i[2], i[3], i[4], i[5]))
    section('Unresolved: indirect calls with a device argument', an.indirect,
            lambda i: '%08X %s ctr=%s (%s)' % i)
    section('Unresolved: computed jumps with the device live', an.jumps, lambda i: '%08X live %s' % i)
    section('Unresolved: device pointer stored to non-stack memory', an.escapes, lambda i: '%08X at %s' % i)
    L.append('## Functions that return the device: ' + ' '.join('sub_%08X' % f for f in sorted(an.returns_dev)))
    L.append('')
    hyp_c = collections.defaultdict(set)
    for f, lst in hyp.stores.items():
        for (ins, off, size, kind, ctx) in lst:
            for c in chunks_of(off, size):
                hyp_c[f].add(c)
    L.append('## Hypothetical (D3D-range functions not reached with a device arg, r3 = device): %d functions touch '
             'compared chunks' % len(hyp_c))
    L.append('')
    for f in sorted(hyp_c):
        L.append('- %s fan-in %d: chunks %s' % (fname(f, names, hooks), fanin['sub_%08X' % f],
                                                 ' '.join(str(c) for c in sorted(hyp_c[f]))))
    L.append('')
    open(os.path.join(out, 'report.md'), 'w', encoding='utf-8', newline='\n').write('\n'.join(L) + '\n')
    print('wrote %s (report.md, stores.tsv, hypothetical_d3d_r3.tsv)' % out)


if __name__ == '__main__':
    main()
