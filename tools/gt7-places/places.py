#!/usr/bin/env python3
"""FEAT-RT-172: where a game update has moved the places that patches change, and whether a patch fits a program.

    places.py find <old program> <new program> <what>... [--column N] [--out table.tsv]
    places.py check <source file>... --program <program> [--program <program>]

A program is the .exe that Set up makes, or the eboot.bin it is made from. Addresses are the eboot's, as in the
patches. <what> is an address (0x1f1fea2, or 0x1f1fea2:7 with its number of bytes), a source file with places in
it, or a text file with an address on each line. Python alone is enough; with llvm-objdump changed places are shown
as instructions, not only as bytes. The programs are only read, and nothing of their code is written anywhere but to
the screen. README.md beside this says how to carry patches over to an update with it.
"""

import argparse
import glob
import math
import mmap
import os
import re
import shutil
import struct
import subprocess
import sys
from array import array
from bisect import bisect_left, bisect_right, insort
from collections import Counter, defaultdict
from difflib import SequenceMatcher
from itertools import zip_longest
from typing import NamedTuple, Optional

SHIFT = 0x10000  # the .exe has the eboot's segments this much above their own addresses
BASE = 0x140000000


# ---------------------------------------------------------------- programs

class Program:
    """A game's program, read by the eboot's addresses."""

    def __init__(self, path):
        self.path = path
        with open(path, "rb") as file:
            self.data = mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ)
        self.exe = self.data[:2] == b"MZ"
        # (first address, where in the file, how many bytes, whether it is code)
        self.parts = sorted(self._exe() if self.exe else self._eboot())
        if not any(code for *_, code in self.parts):
            raise SystemExit(f"{path}: no program of a game in it")

    def _exe(self):
        data = self.data
        head = struct.unpack_from("<I", data, 0x3C)[0]
        count = struct.unpack_from("<H", data, head + 6)[0]
        table = head + 24 + struct.unpack_from("<H", data, head + 20)[0]
        for i in range(count):
            name, size, rva, stored, at = struct.unpack_from("<8s4I", data, table + 40 * i)
            flags = struct.unpack_from("<I", data, table + 40 * i + 36)[0]
            if name.startswith(b".elf"):
                yield rva - SHIFT, at, min(size, stored), bool(flags & 0x20000000)

    def _eboot(self):
        data = self.data
        elf = data.find(b"\x7fELF")
        if elf < 0:
            raise SystemExit(f"{self.path}: neither an .exe nor an eboot.bin")
        table, count = struct.unpack_from("<Q", data, elf + 32)[0], struct.unpack_from("<H", data, elf + 56)[0]
        heads = [struct.unpack_from("<IIQQQQQQ", data, elf + table + 56 * i) for i in range(count)]
        wanted = (1, 0x61000010)  # a segment to load, and the one that is read-only after that
        if not elf:
            return [(h[3], h[2], h[5], bool(h[1] & 1)) for h in heads if h[0] in wanted]
        out = []
        for i in range(struct.unpack_from("<H", data, 24)[0]):  # the signed file's own list of segments
            flags, at, size, _ = struct.unpack_from("<4Q", data, 32 + 32 * i)
            segment = heads[flags >> 20 & 0xFFF]
            if flags & 0x800 and segment[0] in wanted:
                out.append((segment[3], at, size, bool(segment[1] & 1)))
        return out

    def _part(self, at):
        i = bisect_right(self.parts, (at, 1 << 62)) - 1
        if i >= 0 and at < self.parts[i][0] + self.parts[i][2]:
            return self.parts[i]
        return None

    def read(self, at, size):
        """The bytes at an address, None where there are not that many."""
        part = self._part(at)
        if not part or at + size > part[0] + part[2]:
            return None
        start = part[1] + at - part[0]
        return self.data[start:start + size]

    def clip(self, low, high):
        """As much of the part that `low` or `high` lies in as is between them: (from, to)."""
        part = self._part((low + high) // 2)
        return (max(low, part[0]), min(high, part[0] + part[2])) if part else (0, 0)

    def is_code(self, at):
        """In a part for code. Those hold constants too, see is_data()."""
        part = self._part(at)
        return bool(part and part[3])

    def find(self, piece, low=None, high=None, most=4):
        """Where a piece of code is: at most `most` addresses, and [] if there are more."""
        out = []
        for start, at, size, code in self.parts:
            if not code:
                continue
            first = at if low is None else max(at, at + low - start)
            last = at + size if high is None else min(at + size, at + high - start)
            hit = self.data.find(piece, first, last) if first < last else -1
            while hit >= 0:
                out.append(hit - at + start)
                if len(out) > most:
                    return []
                hit = self.data.find(piece, hit + 1, last)
        return out


# ---------------------------------------------------------------- instructions

class Ins(NamedTuple):
    """An instruction, as far as finding it again needs it."""
    at: int
    size: int
    kind: tuple     # what stays when registers, fields and addresses change
    sure: tuple     # the same with its field, where that is not on the stack
    target: Optional[int]  # the address it names (a branch, a variable, a constant)
    field: int      # where in the instruction that is written: 0 if it names none
    width: int


# What follows an opcode. M: a ModRM byte; b/z/w/e/v/o: a constant of 1, 4 (2), 2, 3, 4 (8, 2) or 8 bytes; B/Z: both;
# j/J: a branch by 1 or 4 bytes; g/G: ModRM, and a constant for two of the operations; S: SSE4a; p: a prefix; x: none
ONE = ("MMMMbzxxMMMMbzxx" "MMMMbzxxMMMMbzxx" "MMMMbzpxMMMMbzpx" "MMMMbzpxMMMMbzpx"
       "xxxxxxxxxxxxxxxx" "................" "xxxMppppzZbB...." "jjjjjjjjjjjjjjjj"
       "BZxBMMMMMMMMMMMM" "..........x....." "oooo....bz......" "bbbbbbbbvvvvvvvv"
       "BBw.xxBZe.w..bx." "MMMMxxx.MMMMMMMM" "jjjjbbbbJJxj...." "p.pp..gG......MM")
TWO = ("MMMMx.....x.xM.B" "MMMMMMMMMMMMMMMM" "MMMMxxxxMMMMMMMM" "......x.xxxxxxxx"
       "MMMMMMMMMMMMMMMM" "MMMMMMMMMMMMMMMM" "MMMMMMMMMMMMMMMM" "BBBBMMM.SMxxMMMM"
       "JJJJJJJJJJJJJJJJ" "MMMMMMMMMMMMMMMM" "...MBMxx...MBMMM" "MMMMMMMMMMBMMMMM"
       "MMBMBBBM........" "MMMMMMMMMMMMMMMM" "MMMMMMMMMMMMMMMM" "MMMMMMMMMMMMMMMM")
# Opcodes that are several operations, told apart by a part of the ModRM byte.
GROUPS = {0: {0x80, 0x81, 0x83, 0x8F, 0xC0, 0xC1, 0xC6, 0xC7, 0xD0, 0xD1, 0xD2, 0xD3, 0xF6, 0xF7, 0xFE, 0xFF},
          1: {0x00, 0x01, 0x18, 0x71, 0x72, 0x73, 0xAE, 0xBA, 0xC7}, 2: {0xF3}, 3: set()}


def decode(data, i, at):
    """The instruction at data[i], None if there is none. x86-64 as the consoles' compilers write it: SSE4a, AVX and
    AVX2 with it, no AVX-512."""
    first, small, repeat, wide, high, space, vector = i, False, 0, False, False, 0, False
    try:
        op = data[i]
        while op in (0x66, 0xF2, 0xF3) or op < 0x100 and ONE[op] == "p":
            small, repeat = small or op == 0x66, op if op in (0xF2, 0xF3) else repeat
            i += 1
            op = data[i]
        if op & 0xF0 == 0x40:
            wide, high = bool(op & 8), bool(op & 1)
            i += 1
            op = data[i]
        if op in (0xC4, 0xC5):
            vector, last = True, data[i + 1] if op == 0xC5 else data[i + 2]
            if op == 0xC4:
                high, space, wide = not data[i + 1] & 0x20, data[i + 1] & 0x1F, bool(last & 0x80)
            else:
                space = 1
            small, repeat = last & 3 == 1, (0, 0, 0xF3, 0xF2)[last & 3]
            i += 2 if op == 0xC5 else 3
            op = data[i]
            if space not in (1, 2, 3):
                return None
        elif op == 0x0F:
            i += 1
            op, space = data[i], 1
            if op in (0x38, 0x3A):
                i, space = i + 1, 2 if op == 0x38 else 3
                op = data[i]
        i += 1
        follow = ONE[op] if space == 0 else TWO[op] if space == 1 else "M" if space == 2 else "B"
        if follow in "xp":
            return None

        form, field, offset, digit = "", 0, None, -1
        if follow in "MBZgGS":
            second = data[i]
            i += 1
            mode, digit, base = second >> 6, second >> 3 & 7, second & 7
            form = "register"
            if mode != 3:
                form, indexed = "memory", base == 4
                if indexed:
                    base = data[i] & 7
                    i += 1
                if mode == 0 and base == 5:
                    if indexed:
                        offset = struct.unpack_from("<i", data, i)[0]
                    else:
                        form, field = "address", i - first
                    i += 4
                elif mode == 1:
                    offset = struct.unpack_from("<b", data, i)[0]
                    i += 1
                elif mode == 2:
                    offset = struct.unpack_from("<i", data, i)[0]
                    i += 4
                if base in (4, 5) and not high and mode:
                    form, offset = "stack", None

        value = {"b": 1, "B": 1, "w": 2, "e": 3, "o": 8, "z": 2 if small else 4, "Z": 2 if small else 4,
                 "v": 8 if wide else 2 if small else 4, "g": 1 if digit < 2 else 0,
                 "G": 0 if digit > 1 else 2 if small else 4, "S": 2 if small or repeat == 0xF2 else 0,
                 "j": 1, "J": 4}.get(follow, 0)
        constant, width = bytes(data[i:i + value]), 4
        if len(constant) != value or i - first > 15:
            return None
        if follow in "jJ":
            field, width, form, constant = i - first, value, "branch", b""
        i += value
        target = None
        if field:
            near = struct.unpack_from("<b" if width == 1 else "<i", data, first + field)[0]
            target = at + i - first + near
    except (IndexError, struct.error):
        return None

    if space == 0 and (0x50 <= op < 0x60 or 0x90 < op < 0x98 or 0xB0 <= op < 0xC0) or space == 1 and op >> 3 == 0x19:
        op &= 0xF8  # the register is in the opcode
    if form == "branch":  # a short jump may have become a long one
        op, space = (op & 0x0F | 0x80, 1) if space or op < 0x80 else (0xE9 if op == 0xEB else op, 0)
    kind = (vector, space, op, small, repeat, wide, form, constant, digit if op in GROUPS[space] else -1)
    return Ins(at, i - first, kind, kind + (offset,), target, field, width)


def is_filling(ins):
    """What only fills the space up to the next function or loop."""
    space, op = ins.kind[1:3]
    return space == 0 and op in (0x90, 0xCC) or space == 1 and op == 0x1F


def jumps(rows):
    """Where the code jumps to, calls left out."""
    return {ins.target for ins in rows if ins.kind[6] == "branch" and ins.kind[1:3] != (0, 0xE8)}


def function_of(rows, i, jumped):
    """The function that an instruction is in, as far as the list goes: (first, end) numbers. What stands next to it
    in the program says nothing about it: the next update may have put another one there."""
    def begins(k):
        if not k:
            return True
        vector, space, op = rows[k - 1].kind[:3]  # what goes no further: ret, jmp, ud2
        ends = ((0, 0xC2), (0, 0xC3), (0, 0xE9), (0, 0xFF), (1, 0x0B))
        if rows[k].at % 16 or vector or rows[k - 1].kind[6] == "away" or (space, op) not in ends:
            return False
        head = [(row.kind[2], row.size) for row in rows[k:k + 2]]
        # push rbp; mov rbp, rsp. Without that it may also be a block of a function: those are jumped to.
        return head == [(0x50, 1), (0x89, 3)] or rows[k].at not in jumped
    first, end = i, i + 1
    while not begins(first):
        first -= 1
    while end < len(rows) and not begins(end):
        end += 1
    return first, end


def listing(program, low, high):
    """The instructions from about `low` on. The first few may be wrong: they come right by themselves."""
    low, high = program.clip(low, high)
    data = program.read(low, high - low) or b""
    out, i = [], 0
    while i < len(data):
        ins = decode(data, i, low + i)
        if ins and not is_filling(ins):
            if ins.kind[6] == "branch" and not program.is_code(ins.target):
                ins = ins._replace(kind=ins.kind[:6] + ("away",) + ins.kind[7:])  # to Set up's own code, and back
            out.append(ins)
        i += ins.size if ins else 1
    return out


def is_data(program, at):
    """Whether numbers or text are around an address rather than instructions. The parts for code hold both."""
    low, high = program.clip(at - 512, at + 512)
    data, i, wrong = program.read(low, high - low) or b"", 0, 0
    while i < len(data) - 16:
        ins = decode(data, i, low + i)
        wrong += ins is None
        i += ins.size if ins else 1
    return wrong > 3


def around(program, at, before, after):
    """The instructions around an address and the number of the one it lies in; None if that is no code."""
    votes, lists = Counter(), {}
    for more in (0, 3, 7, 11, 13):  # from several starts: the right ones agree
        found = listing(program, at - before - more, at + after)
        i = bisect_right(found, (at, 1 << 30)) - 1
        if i >= 0 and at < found[i].at + found[i].size:
            votes[found[i].at] += 1
            lists.setdefault(found[i].at, (found, i))
    if not votes:
        return None
    start, count = votes.most_common(1)[0]
    return lists[start] if count >= 3 else None


# ---------------------------------------------------------------- the same code in two programs

def rising(pairs):
    """The longest chain of pairs in which both numbers go up."""
    tails, ends, back = [], [], [None] * len(pairs)
    for i, (_, y) in enumerate(pairs):
        k = bisect_left(tails, y)
        if k == len(tails):
            tails.append(y)
            ends.append(i)
        else:
            tails[k], ends[k] = y, i
        back[i] = ends[k - 1] if k else None
    out, i = [], ends[-1] if ends else None
    while i is not None:
        out.append(pairs[i])
        i = back[i]
    return out[::-1]


RUNS = ((6, True), (4, True), (9, False))  # how many instructions in a row, and whether with their fields


def once(rows, length, sure):
    """The runs of instructions that are there once: {run: where}."""
    seen, keys = {}, [row.sure if sure else row.kind for row in rows]
    for i in range(len(keys) - length + 1):
        run = tuple(keys[i:i + length])
        seen[run] = -1 if run in seen else i
    return {run: i for run, i in seen.items() if i >= 0}


class Region:
    """A stretch of the new program's code, made ready to be searched many times."""

    def __init__(self, program, low, high):
        self.rows = listing(program, low, high)
        self.jumped = jumps(self.rows)
        self.runs = {how: once(self.rows, *how) for how in RUNS}
        self.places = defaultdict(list)
        for j, row in enumerate(self.rows):
            self.places[row.kind].append(j)

    def rare(self, kind):
        """How much it says that an instruction is of this kind."""
        return math.log2(2 + len(self.rows) / (1 + len(self.places.get(kind, ()))))


def pair_up(old, region):
    """Which instruction of some old code is which in a region: {number: number}. First runs that both have once, then
    what lies between them."""
    new, pairs = region.rows, {}
    for how in RUNS:
        mine, theirs = once(old, *how), region.runs[how]
        for i, j in rising(sorted((i, theirs[run]) for run, i in mine.items() if run in theirs)):
            for k in range(how[0]):
                pairs.setdefault(i + k, j + k)
        if len(pairs) > len(old) // 3:
            break
    pairs = dict(rising(sorted(pairs.items())))
    chain = sorted(pairs.items())
    for (i, j), (p, q) in zip(chain, chain[1:]):
        a, b = old[i + 1:p], new[j + 1:q]
        if a and b and len(a) * len(b) < 400_000:
            for run in SequenceMatcher(None, [x.kind for x in a], [x.kind for x in b], False).get_matching_blocks():
                if run.size > 1 or len(a) == len(b):
                    for k in range(run.size):
                        pairs[i + 1 + run.a + k] = j + 1 + run.b + k
            if len(a) == len(b):  # the same but for a constant in them
                for k, (x, y) in enumerate(zip(a, b)):
                    if x.kind[:3] == y.kind[:3]:
                        pairs.setdefault(i + 1 + k, j + 1 + k)
    return pairs


def bare(program, ins):
    """An instruction's bytes without the address in them."""
    code = bytearray(program.read(ins.at, ins.size))
    if ins.field:
        code[ins.field:ins.field + ins.width] = bytes(ins.width)
    return bytes(code)


STATES = ("same", "moved", "changed", "about", "lost")  # the same but for addresses in it: moved


class Found(NamedTuple):
    new: Optional[int]
    state: str
    note: str
    old_rows: list = []  # the instructions there, and what they have become
    new_rows: list = []


class Finder:
    """Finds places of the old program in the new one."""

    REACH = 2600     # how much code around a place is compared, bytes to each side
    NEAR = 0x180000  # places this close mostly went the same way

    def __init__(self, old, new):
        self.old, self.new = old, new
        self.shifts = []  # (old address, how far its code went), sorted
        self.regions = {}

    def _region(self, at):
        """The new program's code around an address, at least 64 KB to each side."""
        page = at >> 16
        if page not in self.regions:
            if len(self.regions) > 12:
                self.regions.pop(next(iter(self.regions)))
            self.regions[page] = Region(self.new, (page - 1) << 16, (page + 2) << 16)
        return self.regions[page]

    @staticmethod
    def _plain(rows):
        """The stretches of some code that have no address in them: [(from, to)]."""
        out, start, end = [], rows[0].at, rows[0].at
        for ins in rows:
            if ins.at != end:
                out.append((start, end))
                start = ins.at
            if ins.target is not None:
                out.append((start, ins.at + ins.field))
                start = ins.at + ins.field + ins.width
            end = ins.at + ins.size
        return out + [(start, end)]

    def _pieces(self, rows, middle):
        """Pieces of the code that have no address in them, the nearest first."""
        cuts = [at for low, high in self._plain(rows) for at in range(low, high - 11, 6)]
        for at in sorted(cuts, key=lambda at: abs(at - middle)):
            piece = self.old.read(at, 12)
            if piece and len(set(piece)) > 5:
                yield at, piece

    def _vote(self, rows, middle, low, high, tries):
        """How far the code around a place went, by pieces of it that the new program has within those shifts."""
        votes, best = [], None
        for number, (at, piece) in enumerate(self._pieces(rows, middle)):
            if number >= tries:
                break
            hits = self.new.find(piece, None if low is None else at + low, None if high is None else at + high)
            votes += [(hit - at, 1 / len(hits)) for hit in hits]
            if not votes or number % 4 != 3 and number + 1 < tries:
                continue
            sums = [(sum(w for d, w in votes if abs(d - shift) < 3000), shift) for shift, _ in votes]
            weight, shift = max(sums)
            rest = max((w for w, d in sums if abs(d - shift) >= 6000), default=0)
            best = shift if weight >= 3 and weight >= 2.5 * rest else None
            if best is not None and weight >= 5:
                break
        return best

    def _known(self, middle):
        """The shifts of the places next to one, the nearest first."""
        i = bisect_left(self.shifts, (middle, -1 << 62))
        close = sorted((abs(at - middle), shift) for at, shift in self.shifts[max(0, i - 4):i + 4])
        return [shift for distance, shift in close if distance < self.NEAR]

    def _guesses(self, rows, at):
        """Where to look: shifts, the likeliest first."""
        known = self._known(at)
        for shift in known[:2]:
            found = self._vote(rows, at, shift - 0x30000, shift + 0x30000, 60)
            if found is not None:
                return [found]
        found = self._vote(rows, at, None, None, 40)
        if found is not None:
            return [found]
        out = []
        for shift in known:
            if all(abs(shift - other) > 0x8000 for other in out):
                out.append(shift)
        return out[:3]

    def _alike(self, rows, i, region):
        """The instructions that are most like one, by what is around them: [(how much of it is there, number)]."""
        first, end = function_of(rows, i, self.jumped)
        span = range(max(first, i - 14), min(end, i + 15))
        weight = {k: region.rare(rows[k].kind) * (1 if abs(k - i) < 8 else 0.6) for k in span}
        value = {k: self._value(self.old, rows[k]) for k in span}
        whole = sum(weight.values()) + 6 * sum(v is not None for v in value.values())
        new = region.rows

        def score(j, slack):
            total = 0.0
            for side in (-1, 1):
                q = j
                for k in range(i if side < 0 else i + 1, -1 if side < 0 else len(rows), side):
                    if k not in weight:
                        break
                    if side > 0 and k == i + 1:
                        q = j + 1
                    for step in range(slack + 1):
                        n = q + side * step
                        if 0 <= n < len(new) and new[n].kind == rows[k].kind:
                            total += weight[k]
                            if value[k] is not None and self._value(self.new, new[n]) == value[k]:
                                total += 6
                            q = n + side
                            break
                    else:
                        q += side if not slack else 0
            return total / whole

        rough = sorted(((score(j, 0), j) for j in region.places.get(rows[i].kind, ())), reverse=True)[:60]
        return sorted(((score(j, 3), j) for _, j in rough), reverse=True)

    @staticmethod
    def _value(program, ins):
        """The constant that an instruction reads, if it reads one: it seldom changes, wherever it goes."""
        if ins.target is None or ins.kind[6] != "address" or not program.is_code(ins.target):
            return None  # the constants stand behind the code
        found = program.read(ins.target, 4)
        return found if found and any(found) else None

    def _proof(self, rows, i, region, j, pairs):
        """Whether the function that a place is in is there just once in the new program, and it is this one: True, False
        if too little of it is left to tell, or where else the code is. Games have whole functions twice, and nothing
        in them says which is which."""
        others = region.rows
        (first, end), (new_first, new_end) = function_of(rows, i, self.jumped), function_of(others, j, region.jumped)
        whole = [k for k in pairs if first <= k < end]
        mine = sorted((k for k in whole if new_first <= pairs[k] < new_end), key=lambda k: abs(k - i))
        if not mine or 2 * len(mine) < len(whole):
            return False  # not where the rest of the function is
        stretches, run = [], []
        for k in sorted(mine[:240]):  # what goes on without a gap in both, instruction by instruction the same
            if bare(self.old, rows[k]) != bare(self.new, others[pairs[k]]):
                continue
            if run and (k != run[-1] + 1 or pairs[k] != pairs[run[-1]] + 1 or
                        others[pairs[k]].at - others[pairs[run[-1]]].at != rows[k].at - rows[run[-1]].at):
                stretches.append(run)
                run = []
            run.append(k)
        pieces = [(low, min(high - low, 48), others[pairs[run[0]]].at - rows[run[0]].at)
                  for run in stretches + [run] if run for low, high in self._plain([rows[k] for k in run])]
        elsewhere = Counter()
        for low, size, went in sorted(pieces, key=lambda piece: -piece[1])[:10]:
            if size < 10:
                break
            hits = self.new.find(self.old.read(low, size), most=6)
            if hits == [low + went]:
                return True
            elsewhere.update(others[j].at + hit - low - went for hit in hits if hit != low + went)
        return [at for at, _ in elsewhere.most_common(4)] or False

    def code(self, at, size):
        """A place in code: where it is now and whether it is still the same. None if it is not in code."""
        here = None if is_data(self.old, at) else around(self.old, at, self.REACH, self.REACH)
        if not here:
            return None
        rows, i = here
        self.jumped = jumps(rows)
        inside = at - rows[i].at  # some places are a constant within an instruction
        count = 1
        while rows[i].at + inside + size > rows[i + count - 1].at + rows[i + count - 1].size and i + count < len(rows):
            count += 1
        best = Found(None, "lost", "the code around it was not found (if it is an address at all)")
        for shift in self._guesses(rows, at):
            found = self._there(rows, i, count, inside, size, self._region(at + shift))
            if found.new is not None and STATES.index(found.state) < STATES.index(best.state):
                best = found
            if best.state in STATES[:3]:
                insort(self.shifts, (at, best.new - at))
                break
        return best

    def _there(self, rows, i, count, inside, size, region):
        """A place in one region of the new program."""
        others = region.rows
        if not others:
            return Found(None, "lost", "no code there")

        def result(state, note):
            return Found(others[j].at + inside, state, note, rows[max(0, i - 2):i + count + 2],
                         others[max(0, j - 2):j + count + 2])

        pairs = pair_up(rows, region)
        first, end = function_of(rows, i, self.jumped)
        span = range(max(first, i - 12), min(end, i + 13))
        near = [k for k in span if k in pairs]
        j = pairs.get(i)
        if i == first:  # a function begins where the rest of it is: every one begins alike
            starts = Counter(function_of(others, pairs[k], region.jumped)[0]
                             for k in range(first + 1, min(end, first + 60)) if k in pairs)
            start, votes = starts.most_common(1)[0] if starts else (None, 0)
            if votes >= 5 and (j is None or function_of(others, j, region.jumped)[0] != start):
                j = start
        if j is not None and len(near) >= max(6, 0.6 * len(span)):
            why = f"{len(near)} of the {len(span)} instructions around it found"
            follow = [pairs.get(i + k) for k in range(count)]
        else:
            alike = self._alike(rows, i, region)
            if not alike or alike[0][0] < 0.2:
                if len(near) < 5:
                    return Found(None, "lost", "nothing like it is near where the code around it went")
                k = min(near, key=lambda k: abs(k - i))
                j = min(max(pairs[k] + i - k, 0), len(others) - 1)
                return result("about", "the code around it is here, but nothing like this instruction")
            share, j = alike[0]
            second = next((s for s, q in alike[1:] if abs(q - j) > 3), 0.0)
            why = f"the most alike, {share:.0%} (the next one {second:.0%})"
            follow = [j + k if j + k < len(others) and others[j + k].kind == rows[i + k].kind else None
                      for k in range(count)]
            if share < 0.45 or share < 1.25 * second:
                return result("about", why)
        proof = self._proof(rows, i, region, j, pairs)
        if isinstance(proof, list):
            twins = ", ".join(f"{at + inside:#x}" for at in proof)
            return result("about", f"the same code is also at {twins}: see who uses it")
        together = all(q == j + k for k, q in enumerate(follow))
        if not together or any(bare(self.old, rows[i + k]) != bare(self.new, others[j + k]) for k in range(count)):
            return result("changed", f"other {'registers or fields' if together else 'instructions'}; {why}")
        if not proof:
            return result("about", f"too little code to be sure; {why}")
        if self.old.read(rows[i].at + inside, size) == self.new.read(others[j].at + inside, size):
            return result("same", why)
        return result("moved", f"the same but for addresses in it; {why}")

    def by_users(self, places):
        """Places that others lead to: variables, constants and functions. Everything that names one is looked for, and
        what the same instructions name in the new program is where it is now."""
        wanted, users = defaultdict(set), defaultdict(list)
        for at in places:
            for more in (0, 1, 2, 4):  # a constant may come after the address
                wanted[at - more].add(at)
        for start, file_at, size, is_code in self.old.parts:
            if not is_code:
                continue
            for phase in range(4):
                numbers = array("i")
                length = (size - phase) // 4 * 4
                numbers.frombytes(self.old.data[file_at + phase:file_at + phase + length])
                if sys.byteorder == "big":
                    numbers.byteswap()
                at = start + phase + 4
                for n, near in enumerate(numbers):
                    if near + at + 4 * n in wanted:
                        for place in wanted[near + at + 4 * n]:
                            users[place].append(at + 4 * n - 4)
        out = {}
        for place in places:
            votes, tried = Counter(), 0
            for field in users[place][:90]:
                here = around(self.old, field, 200, 60)
                if not here or here[0][here[1]].target != place or tried >= 12:
                    continue
                tried += 1
                user = here[0][here[1]]
                found = self.code(user.at, user.size)
                if found and found.state in ("same", "moved"):
                    votes[decode(self.new.read(found.new, 16), 0, found.new).target] += 1
            best = votes.most_common(2)
            if not best:
                out[place] = Found(None, "lost", f"{len(users[place])} instructions seem to name it, none found again")
            else:
                new, count = best[0]
                note = f"by {count} of {tried} instructions that name it"
                sure = count >= 2 and count >= 0.7 * sum(votes.values()) or count == tried == 1
                out[place] = Found(new, "moved" if sure else "about", note)
        return out


# ---------------------------------------------------------------- places in source files

class Place(NamedTuple):
    at: int
    code: bytes  # what the source says is there, if it does
    size: int
    source: str
    above: int = 0  # how much higher the source names it: some patches use the .exe's addresses

    def fitting(self, program):
        """This place as a program has it, None if the program has other bytes there."""
        for above in (0, SHIFT):
            if program.read(self.at - above, len(self.code)) == self.code:
                return self._replace(at=self.at - above, above=above)
        return None


NUMBER = r"0x[0-9a-fA-F]{5,8}\b"
CODE = re.compile(r"\s*,\s*\{((?:\s*0x[0-9a-fA-F]{2}\s*,?)+)\}")


def without_comments(text):
    """The text with blanks for its comments, so that places in it keep their lines."""
    return re.sub(r"//[^\n]*|/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)


def source_places(path, column=0):
    """Every address in a source file, with the bytes that are said to be there. With `column` 1 or 2, of two addresses
    that stand together in braces (one for each update) only that one."""
    with open(path, encoding="utf-8", errors="replace") as file:
        text = without_comments(file.read())
    name, found = os.path.basename(path), []
    for m in re.finditer(NUMBER, text):
        code = CODE.match(text, m.end())
        data = bytes(int(x, 16) for x in re.findall(r"0x[0-9a-fA-F]{2}", code.group(1))) if code else b""
        line = text.count("\n", 0, m.start()) + 1
        found.append((m.start(), Place(int(m.group(0), 16), data, max(1, len(data)), f"{name}:{line}")))
    if column:
        found = pick_column(text, found, column)
    return [place for _, place in found]


def pick_column(text, found, column):
    """Drops the other one of two addresses that stand together: {a, b} or {{a, ...}, {b, ...}}."""
    spots, opened, groups = dict(found), [], defaultdict(list)
    for i, c in enumerate(text):
        if c == "{":
            opened.append(i)
        elif c == "}" and opened:
            opened.pop()
        elif i in spots:
            groups[tuple(opened)].append(i)
    drop, inner = set(), defaultdict(list)
    for braces, starts in groups.items():
        if len(starts) == 2:
            drop.add(starts[2 - column])
        elif len(starts) == 1 and len(braces) > 1:
            inner[braces[:-1]].append(starts[0])
    for starts in inner.values():
        if len(starts) == 2:
            drop.add(sorted(starts)[2 - column])
    return [(i, place) for i, place in found if i not in drop]


def wanted_places(what, column, program):
    """The places named on the command line that are in the old program, and those that belong to another one."""
    out, wrong = [], []
    for word in what:
        m = re.fullmatch(r"(0x[0-9a-fA-F]+)(?::(\d+))?", word)
        if m:
            out.append(Place(int(m.group(1), 16), b"", int(m.group(2) or 1), "given"))
            continue
        name = os.path.basename(word)
        if os.path.splitext(word)[1].lower() in (".txt", ".tsv", ".lst"):
            with open(word, encoding="utf-8") as file:
                for number, line in enumerate(file, 1):
                    m = re.match(r"\s*(0x[0-9a-fA-F]+)[\s:,;]*(\d+)?", line)
                    if m:
                        out.append(Place(int(m.group(1), 16), b"", int(m.group(2) or 1), f"{name}:{number}"))
            continue
        for place in source_places(word, column):
            here = place.fitting(program) if place.code else place if program.read(place.at, 1) is not None else None
            if here:
                out.append(here)
            elif place.code:
                wrong.append(place)
    one = {}
    for place in sorted(out, key=lambda p: (p.at, -p.size)):
        one.setdefault(place.at, place)
    return list(one.values()), wrong


# ---------------------------------------------------------------- on the screen

def objdump(program):
    """LLVM's disassembler: on the path, in LLVM_ROOT, or in the toolchain that Set up put beside a game."""
    folder, roots = os.path.dirname(os.path.abspath(program)), [os.environ.get("LLVM_ROOT", "")]
    for at in (folder, os.path.join(folder, "..", "*")):
        roots += glob.glob(os.path.join(at, "toolchains", "llvm", "*"))
    names = [os.path.join(root, "bin", name) for root in roots if root for name in ("llvm-objdump.exe", "llvm-objdump")]
    return shutil.which("llvm-objdump") or next((name for name in names if os.path.isfile(name)), None)


def lines(program, rows, tool):
    """Instructions as text."""
    if not rows:
        return []
    text = {}
    if tool and program.exe:
        ask = [tool, "-d", "--no-show-raw-insn", "-M", "intel", f"--start-address={BASE + SHIFT + rows[0].at:#x}",
               f"--stop-address={BASE + SHIFT + rows[-1].at + rows[-1].size:#x}", program.path]
        got = subprocess.run(ask, capture_output=True, text=True, check=False).stdout
        for m in re.finditer(r"^\s*([0-9a-f]+):\s*(.*?)\s*$", got, re.M):
            text[int(m.group(1), 16) - BASE - SHIFT] = re.sub(r"\s+", " ", re.sub(r"<[^>]*>|\s*#.*", "", m.group(2)))
    return [f"{ins.at:x}: {text.get(ins.at) or program.read(ins.at, ins.size).hex(' ')}" for ins in rows]


def look_up(old, new, places):
    """Finds all places: {address: Found}."""
    finder, results = Finder(old, new), {}
    for place in places:
        results[place.at] = finder.code(place.at, place.size) if old.is_code(place.at) else None
    data, unsure = {at for at, found in results.items() if found is None}, ("lost", "about")
    for place in places:  # once more, now that more of their neighbours are known
        if results[place.at] and results[place.at].state in unsure:
            again = finder.code(place.at, place.size)
            if STATES.index(again.state) < STATES.index(results[place.at].state):
                results[place.at] = again
    rest = [p.at for p in places if results[p.at] is None or results[p.at].state in unsure and not p.code]
    for at, found in finder.by_users(rest).items() if rest else ():
        if found.state == "moved" or results[at] is None:
            results[at] = found
    known = sorted((at, found.new - at) for at, found in results.items() if found.state == "moved" and at in data)
    for at, found in results.items():
        if found.new is None and at in data:  # a variable that nothing names: as far as its neighbours went
            i = bisect_left(known, (at, 0))
            near = sorted((abs(other - at), other, shift) for other, shift in known[max(0, i - 1):i + 1])
            if near and near[0][0] < 0x400 and len({shift for *_, shift in near}) == 1:
                distance, other, shift = near[0]
                note = f"nothing names it; {other:#x}, {distance} bytes away, went this far"
                results[at] = Found(at + shift, "about", note)
    return results


def find(args):
    old, new = Program(args.old), Program(args.new)
    places, wrong = wanted_places(args.what, args.column, old)
    if wrong:
        some = ", ".join(place.source for place in wrong[:6]) + (" ..." if len(wrong) > 6 else "")
        print(f"{len(wrong)} places are left out: the old program has other bytes there ({some})")
    results = look_up(old, new, places)
    tool = None if args.bytes else objdump(args.new) or objdump(args.old)
    count, table = Counter(), ["# old address, new address, bytes, state, where, note (tabs between)"]
    for place in places:
        found = results[place.at]
        count[found.state] += 1
        named, address = f"{place.at + place.above:#x}", "?" if found.new is None else f"{found.new + place.above:#x}"
        sure = found.state in ("same", "moved")
        table.append("\t".join((named, address, str(len(place.code)), "proven" if sure else "look",
                                place.source, f"{found.state}: {found.note}")))
        if sure and not args.all:
            continue
        print(f"{named} > {address:<10} {found.state:<8} {place.source}: {found.note}")
        left, right = lines(old, found.old_rows, tool), lines(new, found.new_rows, tool)
        for a, b in zip_longest(left, right, fillvalue=""):
            print(f"      {a:<62.62} | {b}")
    if args.out:
        with open(args.out, "w", encoding="utf-8", newline="\n") as file:
            file.write("\n".join(table) + "\n")
    print(f"{len(places)} places: {count['same']} the same, {count['moved']} the same but for addresses, "
          f"{count['changed']} changed, {count['about']} about there, {count['lost']} not found")
    return 2 if count["changed"] + count["about"] + count["lost"] else 0


# ---------------------------------------------------------------- check

def jumps_into(program, spots):
    """Jumps and calls of a program that land inside a place, not at its start: [(from, place)]. `spots` is sorted."""
    starts, out = [at for at, _ in spots], []

    def hit(target):
        i = bisect_right(starts, target) - 1
        return spots[i] if i >= 0 and spots[i][0] < target < spots[i][0] + spots[i][1] else None

    def real(at, target):
        here = None if is_data(program, at) else around(program, at, 120, 20)
        return bool(here and here[0][here[1]].at == at and here[0][here[1]].target == target)

    for start, file_at, size, is_code in program.parts:
        if not is_code:
            continue
        data = program.data[file_at:file_at + size]
        for m in re.finditer(rb"[\xe8\xe9]|\x0f[\x80-\x8f]", data):
            if m.end() + 4 > size:
                continue
            at, target = start + m.start(), start + m.end() + 4 + struct.unpack_from("<i", data, m.end())[0]
            spot = hit(target)
            if spot and real(at, target):
                out.append((at, spot[0]))
    for at, size in spots:
        for ins in listing(program, at - 400, at + size + 140):
            short = ins.kind[6] == "branch" and ins.width == 1 and not at <= ins.at < at + size
            if short and at < ins.target < at + size and real(ins.at, ins.target):
                out.append((ins.at, at))
    return sorted(set(out))


def check(args):
    programs, bad, places = [Program(path) for path in args.program], 0, []
    for path in args.source:
        places += [place for place in source_places(path) if place.code]
    fits = [[place.fitting(program) for program in programs] for place in places]
    for place, here in zip(places, fits):
        if not any(here):
            bad += 1
            print(f"{place.source}: {place.at:#x} has other bytes in {'every' if programs[1:] else 'the'} program")
    for number, program in enumerate(programs):
        mine = sorted({(here[number].at, len(here[number].code)) for here in fits if here[number]})
        print(f"{program.path}: {len(mine)} of {len({place.at for place in places})} places fit")
        for (a, size), (b, _) in zip(mine, mine[1:]):
            if a + size > b:
                bad += 1
                print(f"  {a:#x} with its {size} bytes reaches into {b:#x}")
        for at, into in jumps_into(program, [spot for spot in mine if spot[1] > 1]):
            bad += 1
            print(f"  the game jumps from {at:#x} into the middle of {into:#x}")
    print("all right" if not bad else f"{bad} to look at")
    return 1 if bad else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n", maxsplit=1)[0])
    does = parser.add_subparsers(dest="do", required=True)
    one = does.add_parser("find", help="where places of an old program are in a new one")
    one.add_argument("old")
    one.add_argument("new")
    one.add_argument("what", nargs="+", help="addresses, source files, or text files with addresses")
    one.add_argument("--column", type=int, choices=(1, 2), default=0, help="of two addresses side by side, only this one")
    one.add_argument("--out", help="write the result as a table (make.py reads it)")
    one.add_argument("--all", action="store_true", help="also show the places that are the same")
    one.add_argument("--bytes", action="store_true", help="show bytes, do not look for a disassembler")
    two = does.add_parser("check", help="whether the places in source files fit programs")
    two.add_argument("source", nargs="+")
    two.add_argument("--program", action="append", required=True)
    args = parser.parse_args()
    return find(args) if args.do == "find" else check(args)


if __name__ == "__main__":
    sys.exit(main())
