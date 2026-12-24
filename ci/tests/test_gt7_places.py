"""FEAT-RT-172: tools/gt7-places/places.py, on small programs made up here. Nothing of a game is in them."""
import contextlib
import io
import random
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).parents[2] / "tools" / "gt7-places"))
import places  # noqa: E402

CONSTANTS, VARIABLES = 200, 24
CODE, DATA = 0x101000, 0x200000


def exe(code, data):
    """An .exe as Set up makes them: the program's segments 0x10000 above their own addresses."""
    sections = [(b".elf0", 0x10000, code, 0x60000020), (b".elf2", 0x10000 + DATA, data, 0xC0000040)]
    head = bytearray(0x400)
    head[:2], head[0x80:0x84] = b"MZ", b"PE\0\0"
    struct.pack_into("<I", head, 0x3C, 0x80)
    struct.pack_into("<H", head, 0x86, len(sections))
    out, at = b"", len(head)
    for i, (name, rva, content, flags) in enumerate(sections):
        struct.pack_into("<8s4I", head, 0x98 + 40 * i, name, len(content), rva, len(content), at + len(out))
        struct.pack_into("<I", head, 0x98 + 40 * i + 36, flags)
        out += content
    return bytes(head) + out


def body(seed, names):
    """A function: its instructions as bytes, or (bytes before an address, what it is the address of)."""
    rng = random.Random(seed)
    out = [b"\x55", b"\x48\x89\xe5"]
    for _ in range(rng.randrange(45, 90)):
        field, number = struct.pack("<I", 8 * rng.randrange(16, 4000)), struct.pack("<I", rng.randrange(1 << 31))
        out += rng.choice((
            [b"\x48\x8b\x87" + field], [b"\x89\x83" + field], [b"\x81\xc1" + number], [b"\x69\xc1" + number],
            [b"\x48\x8d\x4a" + bytes([rng.randrange(8, 120)])], [b"\xc5\xfa\x59\x8f" + field], [b"\x85\xc0", b"\x75\x00"],
            [(b"\xc5\xfa\x10\x05", f"constant {rng.randrange(CONSTANTS)}")],
            [(b"\x48\x8b\x05", f"variable {rng.randrange(VARIABLES)}")], [(b"\xe8", rng.choice(names))]))
    return out + [b"\x5d", b"\xc3"]


def build(functions, order, variables):
    """The program and where everything in it is: {name: address} and {(name, number of an instruction): address}."""
    at, names, rows = CODE, {}, {}
    for name in order:
        names[name] = at
        for i, part in enumerate(functions[name]):
            rows[name, i] = at
            at += len(part) if isinstance(part, bytes) else len(part[0]) + 4
        at += -at % 16
    for i in range(CONSTANTS):
        names[f"constant {i}"] = at + 4 * i
    for i in range(VARIABLES):
        names[f"variable {i}"] = DATA + variables + 8 * i
    code = bytearray(b"\xcc" * (at + 4 * CONSTANTS))
    for (name, i), start in rows.items():
        part = functions[name][i]
        if not isinstance(part, bytes):
            end = start + len(part[0]) + 4
            part = part[0] + struct.pack("<i", names.get(part[1], CODE) - end)
        code[start:start + len(part)] = part
    for i in range(CONSTANTS):
        struct.pack_into("<f", code, at + 4 * i, 1.5 + i)
    return exe(bytes(code), bytes(variables + 8 * VARIABLES)), names, rows


class DecodeTests(unittest.TestCase):
    def test_sizes_and_addresses(self):
        cases = (
            ("55", None), ("48 89 e5", None), ("41 57", None), ("48 83 ec 28", None), ("66 0f 1f 44 00 00", None),
            ("48 8b 05 10 00 00 00", 0x10), ("c7 05 10 00 00 00 01 00 00 00", 0x10), ("80 3d 10 00 00 00 05", 0x10),
            ("e8 f0 ff ff ff", -0x10), ("0f 85 10 00 00 00", 0x10), ("75 fe", -2), ("ff 25 10 00 00 00", 0x10),
            ("48 b8 01 02 03 04 05 06 07 08", None), ("b8 01 00 00 00", None), ("66 b8 01 00", None),
            ("48 8b 84 88 00 01 00 00", None), ("8b 04 25 00 01 00 00", None), ("4b 8d 44 1b 08", None),
            ("f7 c1 01 00 00 00", None), ("f7 d9", None), ("f6 47 08 10", None), ("66 0f 3a 0f c1 08", None),
            ("c5 fa 10 05 10 00 00 00", 0x10), ("c5 f8 c6 c1 1b", None), ("c4 e2 79 18 05 10 00 00 00", 0x10),
            ("c4 e3 7d 18 c1 01", None), ("c4 41 3a 59 c2", None), ("f3 0f 10 47 10", None), ("f2 0f 78 c1 08 10", None),
            ("c5 fc 77", None), ("0f 0b", None), ("c2 08 00", None), ("f3 48 a5", None))
        for text, target in cases:
            code = bytes.fromhex(text)
            with self.subTest(code=text):
                ins = places.decode(code + bytes(8), 0, 0x5000)
                self.assertEqual(ins.size, len(code))
                self.assertEqual(ins.target, None if target is None else 0x5000 + len(code) + target)

    def test_no_instruction(self):
        for text in ("06", "0f 04", "c4 e4 79 18 05", "e8 00 00"):
            with self.subTest(code=text):
                self.assertIsNone(places.decode(bytes.fromhex(text), 0, 0))

    def test_registers_do_not_count(self):
        one, two = (places.decode(bytes.fromhex(text), 0, 0) for text in ("c5 fa 59 c1", "c4 41 3a 59 c2"))
        self.assertEqual(one.kind, two.kind)
        self.assertNotEqual(one.kind, places.decode(bytes.fromhex("c5 fa 58 c1"), 0, 0).kind)


class FindTests(unittest.TestCase):
    """An update in which functions have moved, changed, gone and come."""

    @classmethod
    def setUpClass(cls):
        names = [f"f{i}" for i in range(110)]
        cls.functions = {name: body(name, names) for name in names}
        cls.functions["f31"] = list(cls.functions["f30"])  # twins
        functions = {name: list(parts) for name, parts in cls.functions.items()}
        cls.spot = next(i for i, part in enumerate(functions["f10"]) if i > 9 and part[:2] == b"\x89\x83")
        functions["f10"][cls.spot] = b"\x89\x83" + struct.pack("<I", 0x7E54)  # another field
        functions["f20"].insert(6, b"\x81\xc1\x99\x99\x99\x19")
        functions.update({f"new{i}": body(f"new{i}", names) for i in range(6)})
        order = names[60:] + ["new0", "new1"] + names[:30] + ["new2"] + names[30:60] + ["new3", "new4", "new5"]
        order.remove("f40")
        cls.folder = tempfile.TemporaryDirectory()
        cls.paths, cls.at = [], []
        for name, made in (("old.exe", build(cls.functions, names, 0x40)), ("new.exe", build(functions, order, 0x90))):
            path = Path(cls.folder.name) / name
            path.write_bytes(made[0])
            cls.paths.append(str(path))
            cls.at.append(made[1:])
        cls.old, cls.new = places.Program(cls.paths[0]), places.Program(cls.paths[1])

    @classmethod
    def tearDownClass(cls):
        for program in (cls.old, cls.new):
            program.data.close()
        cls.folder.cleanup()

    def look(self, *spots):
        """What is found for instructions (name, number) or names."""
        old = [self.at[0][1][spot] if isinstance(spot, tuple) else self.at[0][0][spot] for spot in spots]
        found = places.look_up(self.old, self.new, [places.Place(at, b"", 1, "test") for at in sorted(set(old))])
        return [found[at] for at in old]

    @staticmethod
    def long(part):
        return isinstance(part, bytes) and len(part) > 5

    def row(self, name, wanted):
        return next(i for i, part in enumerate(self.functions[name]) if i > 12 and wanted(part))

    def test_the_same(self):
        spots = [(name, self.row(name, self.long)) for name in ("f5", "f61", "f83")]
        for spot, found in zip(spots, self.look(*spots)):
            self.assertEqual((found.state, found.new), ("same", self.at[1][1][spot]))

    def test_addresses_in_it_have_changed(self):
        spot = ("f5", self.row("f5", lambda part: part[0] == b"\xe8"))
        old = self.at[0][1][spot]
        found = places.look_up(self.old, self.new, [places.Place(old, b"", 5, "test")])[old]
        self.assertEqual((found.state, found.new), ("moved", self.at[1][1][spot]))

    def test_another_field(self):
        found, = self.look(("f10", self.spot))
        self.assertEqual((found.state, found.new), ("changed", self.at[1][1]["f10", self.spot]))
        self.assertIn("fields", found.note)

    def test_code_put_in_before_it(self):
        found, = self.look(("f20", 25))
        self.assertEqual(found.new, self.at[1][1]["f20", 26])

    def test_beginnings_of_functions(self):
        for name, found in zip(("f3", "f77"), self.look("f3", "f77")):
            self.assertEqual((found.state, found.new), ("same", self.at[1][0][name]))

    def test_twins_are_left_to_a_person(self):
        found, = self.look(("f30", 25))
        self.assertEqual(found.state, "about")
        self.assertIn("also at", found.note)

    def test_gone(self):
        found, = self.look(("f40", 25))
        self.assertIn(found.state, ("about", "lost"))

    def test_variables_and_constants_by_who_names_them(self):
        for name, found in zip(("variable 3", "constant 7"), self.look("variable 3", "constant 7")):
            self.assertEqual((found.state, found.new), ("moved", self.at[1][0][name]), found.note)

    def test_nothing_certain_is_wrong(self):
        spots = [(f"f{i}", n) for i in range(0, 110, 3) for n in (0, 14, 33) if i not in (30, 31)]
        for (name, n), found in zip(spots, self.look(*spots)):
            if found.state in ("same", "moved"):
                self.assertEqual(found.new, self.at[1][1][name, n + (name == "f20" and n >= 6)], name)

    def run_main(self, *words):
        out = io.StringIO()
        with mock.patch.object(sys, "argv", ["places.py", *words]), contextlib.redirect_stdout(out):
            code = places.main()
        return code, out.getvalue()

    def test_table(self):
        spot, table = self.row("f5", self.long), Path(self.folder.name) / "out.tsv"
        old, new = (at[1]["f5", spot] for at in self.at)
        code, text = self.run_main("find", *self.paths, f"{old:#x}:6", "--out", str(table), "--bytes")
        self.assertEqual(code, 0, text)
        row = table.read_text(encoding="utf-8").split("\n")[1].split("\t")
        self.assertEqual(row[:5], [f"{old:#x}", f"{new:#x}", "0", "proven", "given"])

    def source(self, name, text):
        path = Path(self.folder.name) / name
        path.write_text(text, encoding="utf-8")
        return str(path)

    def written(self, which, spot, count=6, above=0):
        """A place as patches have it: its address and its bytes."""
        at, program = self.at[which][1][spot], (self.old, self.new)[which]
        return f"{{{at + above:#x}, {{{', '.join(f'{b:#04x}' for b in program.read(at, count))}}}, {count}}}"

    def test_check(self):
        spot = ("f5", self.row("f5", self.long))
        pair = f"{{{self.written(0, spot)}, {self.written(1, spot)}}}"
        both = self.source("both.inl", f"constexpr P k[][2] = {{ // 0x123456\n    {pair},\n}};\n")
        ask = ["--program", self.paths[0], "--program", self.paths[1]]
        code, text = self.run_main("check", both, *ask)
        self.assertEqual((code, text.count("1 of 2 places fit")), (0, 2), text)
        code, text = self.run_main("check", both, *ask[:2])
        self.assertEqual(code, 1)
        self.assertIn("both.inl:2", text)

    def test_addresses_of_the_exe(self):
        spot, table = ("f5", self.row("f5", self.long)), Path(self.folder.name) / "exe.tsv"
        path = self.source("exe.inl", self.written(0, spot, above=0x10000))
        code, text = self.run_main("check", path, "--program", self.paths[0])
        self.assertEqual(code, 0, text)
        code, text = self.run_main("find", *self.paths, path, "--out", str(table), "--bytes")
        self.assertEqual(code, 0, text)
        row = table.read_text(encoding="utf-8").split("\n")[1].split("\t")
        self.assertEqual(row[:2], [f"{at[1][spot] + 0x10000:#x}" for at in self.at])

    def test_check_sees_jumps_into_a_place(self):
        spot = ("f5", next(i for i, part in enumerate(self.functions["f5"]) if i > 4 and part == b"\x75\x00") - 1)
        path = self.source("jump.inl", self.written(0, spot, 9))  # test, jne to what comes next, and that
        code, text = self.run_main("check", path, "--program", self.paths[0])
        self.assertEqual(code, 0, text)  # a jump from inside a place is the place's own
        spot = (spot[0], spot[1] + 1)
        at = self.at[0][1][spot] + 1  # the last byte of the jne and the first of where it goes: only it goes there
        code = ", ".join(f"{b:#04x}" for b in self.old.read(at, 2))
        inner = self.source("inner.inl", f"{{{at:#x}, {{{code}}}, 2}}")
        code, text = self.run_main("check", inner, "--program", self.paths[0])
        self.assertEqual(code, 1, text)
        self.assertIn("into the middle", text)


class SourceTests(unittest.TestCase):
    TEXT = """// 0x111111 is only spoken of
constexpr u64 kOne[] = {0x1f61d40, 0x1d62cc0};
constexpr Code kTwo[][2] = {
    {{0x1441144, {0xfe, 0x88}, 2}, {0x1522039, {0xfe, 0x89}, 2}}, /* 0x222222 */
    {{0x1f1fea2, true}, {0x1d21334, true}},
    {{0x1f25c95, {0x3d}, 1}, {}},
};
constexpr u64 kThree[] = {0x1f1feed, 0x1f1ff95, 0x1f20000};
"""

    def read(self, column):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "patch.inl"
            path.write_text(self.TEXT, encoding="utf-8")
            return places.source_places(str(path), column)

    def test_all(self):
        found = self.read(0)
        self.assertEqual(len(found), 10)
        self.assertEqual((found[2].at, found[2].code, found[2].source), (0x1441144, b"\xfe\x88", "patch.inl:4"))

    def test_columns(self):
        rest = [0x1F25C95, 0x1F1FEED, 0x1F1FF95, 0x1F20000]
        self.assertEqual([place.at for place in self.read(1)], [0x1F61D40, 0x1441144, 0x1F1FEA2] + rest)
        self.assertEqual([place.at for place in self.read(2)], [0x1D62CC0, 0x1522039, 0x1D21334] + rest)


if __name__ == "__main__":
    unittest.main()
