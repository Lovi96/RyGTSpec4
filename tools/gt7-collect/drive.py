"""Drives the test copy only: start <renderer.prx> <vr 0|1> | key <name> [hold s] | shot <file> [scale] | stop"""
import ctypes as C, ctypes.wintypes as W, os, subprocess, sys, time, shutil, json
G = r'C:\gt7-collect\tour\ab'; STATE = r'C:\gt7-collect\tour\drive.json'
u, g, k = C.windll.user32, C.windll.gdi32, C.windll.kernel32
u.SetProcessDPIAware()
for f, a in ((u.GetWindowDC, [W.HWND]), (g.CreateCompatibleDC, [W.HDC]), (g.CreateCompatibleBitmap, [W.HDC, C.c_int, C.c_int]), (g.SelectObject, [W.HDC, W.HANDLE])):
    f.restype = W.HANDLE; f.argtypes = a
u.PrintWindow.argtypes = [W.HWND, W.HDC, W.UINT]
g.GetDIBits.argtypes = [W.HDC, W.HANDLE, W.UINT, W.UINT, C.c_void_p, C.c_void_p, W.UINT]
u.PostMessageW.argtypes = [W.HWND, W.UINT, W.WPARAM, W.LPARAM]
KEYS = dict(cross=0x4E, circle=0x42, triangle=0x43, square=0x56, options=0x0D, up=0x26, down=0x28, left=0x25, right=0x27, r2=0x4F, l2=0x45, l1=0x51, r1=0x55)
def pid(): return json.load(open(STATE))['pid']
def window():
    p, best = pid(), []
    @C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
    def each(h, _):
        q = W.DWORD(); u.GetWindowThreadProcessId(W.HWND(h), C.byref(q))
        if q.value == p and u.IsWindowVisible(W.HWND(h)):
            r = W.RECT(); u.GetClientRect(W.HWND(h), C.byref(r)); best.append((r.right * r.bottom, h, r.right, r.bottom))
        return True
    u.EnumWindows(each, 0)
    return max(best) if best else None
a = sys.argv[1:]
if a[0] == 'start':
    import time as _t
    _end = _t.time() + 40  # the one before may still be closing
    try: _old = pid()
    except Exception: _old = 0
    while _old and (str(_old).encode() + b' ') in subprocess.run(['tasklist', '/FI', 'PID eq %d' % _old], capture_output=True).stdout:
        if _t.time() > _end: sys.exit('par: its game is still running: not started')
        _t.sleep(0.3)
    shutil.copyfile(a[1], G + r'\libs\libSceVideoOut.prx')
    log = G + r'\logs\drive-' + time.strftime('%H%M%S'); os.mkdir(log)
    e = dict({'RYGT_RIG_PORTS': '10000'}, **os.environ) # no test may reach the belt tensioner, seat, fans or pedal
    e = dict(e, RYGT_LOG_DIRECTORY=log, SHADGT_GAME='gt7', SHADGT_SCRIPTS='0', RYTY_INTEROP_BASE='8000000000',
             RYGT_NATIVE_INPLACE_RANGES='1020000000+412000,200000000+8000000', RYGT_NATIVE_INPLACE_FROM='e000000000', RYGT_NEO='1', SHADGT_VR=a[2], SHADGT_VR_TEST=r'C:\gt7-collect\tour\vrtest\words', SHADGT_VR_WATCH=r'C:\gt7-collect\tour\vrtest\watch')
    p = subprocess.Popen([G + r'\Gran Turismo 7.exe'], cwd=G, env=e, stdout=open(log + r'\out.txt', 'wb'), stderr=open(log + r'\err.txt', 'wb'))
    subprocess.Popen([sys.executable, r'C:\gt7-collect\tomonitor2.py', str(p.pid)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, stdin=subprocess.DEVNULL)
    json.dump(dict(pid=p.pid, log=log), open(STATE, 'w')); print(p.pid, log)
elif a[0] == 'key':
    _, h, _, _ = window(); vk = KEYS[a[1]]; sc = u.MapVirtualKeyW(vk, 0)
    ext = 1 << 24 if a[1] in ('up', 'down', 'left', 'right') else 0
    _hold = float(a[2]) if len(a) > 2 else 0.12; _until = time.time() + _hold
    u.PostMessageW(h, 0x100, vk, 1 | sc << 16 | ext)
    while (_left := _until - time.time()) > 0: # a held key again and again: the game forgets it when it loses the focus
        time.sleep(min(_left, 0.25))
        if _hold > 1 and _left > 0.25: u.PostMessageW(h, 0x100, vk, 1 | sc << 16 | ext)
    u.PostMessageW(h, 0x101, vk, 0xC0000001 | sc << 16 | ext)
elif a[0] == 'shot':
    from PIL import Image
    w = window()
    if not w: sys.exit('no window')
    _, h, x, y = w; dc = u.GetWindowDC(h); m = g.CreateCompatibleDC(dc); b = g.CreateCompatibleBitmap(dc, x, y); g.SelectObject(m, b)
    u.PrintWindow(h, m, 3)
    head = (C.c_byte * 40)(); C.memmove(head, C.create_string_buffer(__import__('struct').pack('<IiiHHIIiiII', 40, x, -y, 1, 32, 0, 0, 0, 0, 0, 0)), 40)
    d = C.create_string_buffer(x * y * 4); g.GetDIBits(m, b, 0, y, d, head, 0)
    i = Image.frombuffer('RGB', (x, y), d, 'raw', 'BGRX', 0, 1); i = i.crop(((x - y * 16 // 9) // 2, 0, (x + y * 16 // 9) // 2, y)) if x > 2 * y and len(a) < 3 else i; i.thumbnail((1280, 1280)) if len(a) < 3 else None; i.save(a[1]); print(x, y, i.size)
elif a[0] == 'close': # as the window's X: the game ends by itself (the recording build writes its profile then)
    u.PostMessageW(window()[1], 0x10, 0, 0)
elif a[0] == 'stop':
    subprocess.run(['taskkill', '/F', '/PID', str(pid())])
