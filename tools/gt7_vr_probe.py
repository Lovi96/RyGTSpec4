"""Turns GT7's own headset-less VR mode on or off in the running game (research tool, Windows).

GT7 1.71 (CUSA24769) keeps the PS4's PSVR path. Its frame loop (0x304f4a0) also has a mode that needs
no headset: request 1 at FrameManager+0x174 sets "VR on" and "no headset", and the head pose getter
(0x3456bf0) then answers a fixed, tracked pose. See docs/dev/GT7-VR.md.

    python tools/gt7_vr_probe.py check "E:/RyGT/Gran Turismo 7.exe"   # the file only, nothing runs
    python tools/gt7_vr_probe.py status | on | off | watch            # the running game

It writes the same fields as the game's own switch (0x30550c0), and only when the code it relies on is
byte for byte the one it knows. Before "on" it also changes two bytes of code in memory (EYE_SURFACE),
without which the game crashes in stereo. Closing the game undoes everything.
"""
import ctypes
import struct
import sys
import time
from ctypes import wintypes

EXE = "Gran Turismo 7.exe"
SLIDE = 0x10000  # the converted executable keeps the ELF's layout at +0x10000

# ELF address -> bytes there. Any difference: another version, nothing is touched.
KNOWN = {
    0x30550C0: "554889e54157415641554154535041 89f6".replace(" ", ""),  # the VR switch
    0x3052973: "418b8774010000 83f801".replace(" ", ""),  # the frame loop reads the request
    0x3052D7F: "b001eb0231c0",  # ... and turns the headset-less mode on or off
    0x3456BF0: "554889e54157415641554154534881ec48060000",  # the head pose getter
}
# The interface draws the second eye to the surface at +0x790 of its drawing context, but this version
# only ever sets that to null. Both eyes use the first one (+0x780) instead: the low byte of the offset.
EYE_SURFACE = {
    0x1A1597A: "498d8690070000",  # lea rax, [r14 + 0x790]
    0x1947A56: "488bb090070000",  # mov rsi, [rax + 0x790]
}
MANAGER = 0x6DA01E8  # -> object, +0xc8 -> FrameManager
VR_ON, VR_FLAT, NO_HEADSET = 0x62DF608, 0x62DF609, 0x62DF60A
TRACKED, WANTS_STEREO = 0x640C200, 0x640C201
# In the FrameManager. A display request left at 0 is taken after the VR one and turns VR off again.
REQUEST, DISPLAY_REQUEST, STATE = 0x174, 0x164, 0x160
OTHER_REQUESTS = (0x16C, 0x170)


def check_file(path):
    with open(path, "rb") as f:
        data = f.read()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    if data[:2] != b"MZ" or data[pe:pe + 4] != b"PE\0\0":
        raise SystemExit("not a Windows executable: " + path)
    count, optional = struct.unpack_from("<H", data, pe + 6)[0], struct.unpack_from("<H", data, pe + 20)[0]
    sections = [struct.unpack_from("<IIII", data, pe + 24 + optional + i * 40 + 8) for i in range(count)]
    good = True
    for va, code in (KNOWN | EYE_SURFACE).items():
        want, rva = bytes.fromhex(code), va + SLIDE
        have = b""
        for vsize, start, rsize, raw in sections:
            if start <= rva < start + rsize:
                have = data[raw + rva - start:raw + rva - start + len(want)]
        good &= have == want
        print(f"{va:#x}: {'ok' if have == want else 'DIFFERENT ' + have.hex()}")
    return good


class Game:
    def __init__(self, write):
        k = self.k = ctypes.WinDLL("kernel32", use_last_error=True)
        p = ctypes.WinDLL("psapi", use_last_error=True)
        k.OpenProcess.restype = wintypes.HANDLE
        k.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        for f in (k.ReadProcessMemory, k.WriteProcessMemory):
            f.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p]
        p.EnumProcessModules.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD, ctypes.c_void_p]
        p.GetModuleBaseNameW.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.LPWSTR, wintypes.DWORD]
        pids, used = (wintypes.DWORD * 8192)(), wintypes.DWORD()
        p.EnumProcesses(pids, ctypes.sizeof(pids), ctypes.byref(used))
        access = 0x0410 | (0x0028 if write else 0)  # query + read, and write
        for pid in pids[:used.value // 4]:
            h = k.OpenProcess(access, False, pid)
            if not h:
                continue
            module, need, name = ctypes.c_void_p(), wintypes.DWORD(), ctypes.create_unicode_buffer(260)
            if p.EnumProcessModules(h, ctypes.byref(module), ctypes.sizeof(module), ctypes.byref(need)):
                p.GetModuleBaseNameW(h, module, name, 260)
            if name.value.lower() == EXE.lower():
                self.h, self.pid, self.base = h, pid, module.value + SLIDE
                break
            k.CloseHandle(wintypes.HANDLE(h))
        else:
            raise SystemExit(EXE + " is not running")
        for va, code in KNOWN.items():
            want = bytes.fromhex(code)
            if self.read(self.base + va, len(want)) != want:
                raise SystemExit(f"code at {va:#x} is not the known GT7 1.71 one; nothing was changed")

    def read(self, address, size):
        buffer = ctypes.create_string_buffer(size)
        if not self.k.ReadProcessMemory(self.h, address, buffer, size, None):
            raise SystemExit(f"cannot read {address:#x}")
        return buffer.raw

    def write(self, address, data):
        if not self.k.WriteProcessMemory(self.h, address, data, len(data), None):
            raise SystemExit(f"cannot write {address:#x}")

    def byte(self, va):
        return self.read(self.base + va, 1)[0]

    def manager(self):
        at = struct.unpack("<Q", self.read(self.base + MANAGER, 8))[0]
        at = struct.unpack("<Q", self.read(at + 0xC8, 8))[0] if at else 0
        if not at:
            raise SystemExit("the game has not started its renderer yet")
        return at

    def status(self):
        on, flat = self.byte(VR_ON), self.byte(VR_FLAT)
        mode = "off" if not on else "flat (cinema)" if flat else "STEREO"
        return (f"VR {mode} | headset-less {self.byte(NO_HEADSET)} | tracked {self.byte(TRACKED)} | "
                f"scene wants stereo {self.byte(WANTS_STEREO)}")

    def number(self, address):
        return struct.unpack("<i", self.read(address, 4))[0]

    def share_eye_surface(self):
        todo = []
        for va, code in EYE_SURFACE.items():
            old = bytes.fromhex(code)
            new = old[:3] + b"\x80" + old[4:]
            have = self.read(self.base + va, len(old))
            if have not in (old, new):
                raise SystemExit(f"code at {va:#x} is not the known one; nothing was changed")
            if have == old:
                todo.append(va)
        for va in todo:
            self.write(self.base + va + 3, b"\x80")
            if self.read(self.base + va + 3, 1) != b"\x80":
                raise SystemExit(f"could not change the code at {va:#x}; VR was not requested")

    def switch(self, on):
        at = self.manager()
        if self.byte(VR_ON) == int(on) and self.byte(NO_HEADSET) == int(on):
            return True
        if on:
            self.share_eye_surface()
        for _ in range(500):  # as 0x30550c0: only when no other change is pending
            if self.read(at + STATE, 1) == b"\0":
                break
            time.sleep(0.01)
        else:
            raise SystemExit("another display change is pending; VR was not requested")
        if self.number(at + DISPLAY_REQUEST) not in (-1, 0) or any(
                self.number(at + o) != -1 for o in OTHER_REQUESTS):
            raise SystemExit("another display change is requested; VR was not requested")
        self.write(at + STATE, b"\1")  # claimed, as the game does (it uses an atomic exchange)
        self.write(at + DISPLAY_REQUEST, struct.pack("<i", -1))
        self.write(at + REQUEST, struct.pack("<i", 1 if on else 0))
        self.write(at + STATE, b"\2")
        for _ in range(300):
            if self.byte(VR_ON) == int(on) and self.byte(NO_HEADSET) == int(on):
                return True
            time.sleep(0.01)
        return False


def main():
    command = sys.argv[1] if len(sys.argv) > 1 else "status"
    if command == "check" and len(sys.argv) == 3:
        sys.exit(0 if check_file(sys.argv[2]) else 1)
    if command not in ("status", "on", "off", "watch"):
        raise SystemExit(__doc__)
    game = Game(write=command in ("on", "off"))
    if command in ("on", "off"):
        print("switched" if game.switch(command == "on") else "the game did not take the change")
    print(game.status())
    last = ""
    while command == "watch":
        now = game.status()
        if now != last:
            print(time.strftime("%H:%M:%S"), now, flush=True)
            last = now
        time.sleep(0.1)


if __name__ == "__main__":
    main()
