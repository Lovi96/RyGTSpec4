"""go.py <renderer.prx> [vr]: fastest way into a race (title -> map -> quick race), prints when each stage was reached; leaves the game there.
Keys and pictures go straight to the window (no helper processes), every wait ends as soon as its stage is there."""
import sys, time, json, subprocess, glob, os
args = sys.argv[1:]; sys.argv = ['drive.py', 'none']
exec(open(r'C:\gt7-collect\tour\drive.py').read())
from PIL import Image, ImageChops, ImageStat
S = os.environ["TEMP"] + "\\"
def small(i): return i.resize((64, 36)).convert('L')
keep = lambda i: small(i)
def picked(i, places): # the arrow lies on the picked item: which of the (x, y) places (in 1280x720) has it, or None
    i = i.resize((1280, 720)); n = []
    for x, y in places: n.append(sum(min(p) > 190 for p in i.crop((x, y, x + 12, y + 14)).getdata()))
    b = max(range(len(n)), key=n.__getitem__); return b if n[b] >= 60 and sorted(n)[-2] < n[b] * 0.6 else None
REGIONS = [(x, 342) for x in (307, 640, 973)]
TIMES = [(640 + round((k - 2) * 174.9), 601) for k in range(5)]
def crop(i): w, h = i.size; n = h * 16 // 9; return i.crop(((w - n) // 2, 0, (w + n) // 2, h)) if w > 2 * h else i
title, themap = [small(crop(Image.open(S + f).convert('RGB'))) for f in ('a1.png', 'b1.png')]
mine = None
def grab():
    if mine and json.load(open(STATE)).get('pid') != mine: os._exit(3)
    w = window()
    if not w or not w[2] or not w[3]: return None
    _, h, x, y = w; dc = u.GetWindowDC(h); m = g.CreateCompatibleDC(dc); b = g.CreateCompatibleBitmap(dc, x, y); o = g.SelectObject(m, b)
    u.PrintWindow(h, m, 3); head = (C.c_byte * 40)()
    C.memmove(head, __import__('struct').pack('<IiiHHIIiiII', 40, x, -y, 1, 32, 0, 0, 0, 0, 0, 0), 40)
    d = C.create_string_buffer(x * y * 4); g.GetDIBits(m, b, 0, y, d, head, 0); g.SelectObject(m, o)
    g.DeleteObject(W.HGDIOBJ(b)); g.DeleteDC(W.HDC(m)); u.ReleaseDC(W.HWND(h), W.HDC(dc))
    return keep(crop(Image.frombuffer('RGB', (x, y), d, 'raw', 'BGRX', 0, 1)))
def key(name):
    if mine and json.load(open(STATE)).get('pid') != mine: os._exit(3) # another run took over
    w = window()
    if not w: return
    vk = KEYS[name]; sc = u.MapVirtualKeyW(vk, 0); ext = 1 << 24 if name in ('up', 'down', 'left', 'right') else 0
    u.PostMessageW(w[1], 0x100, vk, 1 | sc << 16 | ext); time.sleep(0.1); u.PostMessageW(w[1], 0x101, vk, 0xC0000001 | sc << 16 | ext)
def near(i, ref, lim=14): return i is not None and ImageStat.Stat(ImageChops.difference(i, ref)).mean[0] < lim
class Lost(Exception): pass
def run():
    global t0, log
    t0 = time.time()
    r = subprocess.run([sys.executable, r'C:\gt7-collect\tour\drive.py', 'start', args[0], args[1] if len(args) > 1 else '1'], capture_output=True, text=True)
    if r.returncode: sys.exit(r.stdout + r.stderr)
    st = json.load(open(STATE)); log = st['log']
    global mine; mine = st['pid']
    def has(text): return any(text in open(f, errors='ignore').read() for f in glob.glob(log + r'\*') if os.path.isfile(f))
    def stage(name, done, limit, press=None, every=1.0):
        t = time.time(); p = 0; limit *= float(os.environ.get('GO_SLOW', 1))
        while time.time() - t < limit:
            if done(): print(f'{name} {time.time() - t0:.1f} s', flush=True); return
            if press and time.time() - p > every: key(press); p = time.time()
            time.sleep(0.1)
        subprocess.run([sys.executable, r'C:\gt7-collect\tour\drive.py', 'shot', r'C:\gt7-collect\tour\vrtest\lost.png'])
        raise Lost(name)
    stage('window', window, 60)
    stage('map', lambda: near(grab(), themap), 60, 'cross')
    def leave_map():
        return has('GT7 in a race')
    key('left'); time.sleep(0.4)
    # TRACK=americas|europe|asia (which circles of World Circuits), TIME=0..4 (the conditions, left to right; default: the game's own pick)
    if os.environ.get('TRACK'):
        def pick(name, places, want): # presses only what the screen shows to be needed; None = the game's own pick
            global keep
            t = time.time(); seen = None
            while time.time() - t < 90: # a busy drive: the map's picture can take over 25 s
                keep = lambda i: i
                i = grab(); keep = lambda i: small(i)
                at = picked(i, places) if i else None
                if at is not None and at == seen:
                    if want is None or at == want:
                        i.resize((1280, 720)).save(r'C:\gt7-collect\tour\vrtest\go-' + name + '.png'); print(f'{name} {at}', end='; ', flush=True); return
                    key('right' if want > at else 'left'); at = None
                seen = at; time.sleep(0.35)
            subprocess.run([sys.executable, r'C:\gt7-collect\tour\drive.py', 'shot', r'C:\gt7-collect\tour\vrtest\lost.png'])
            raise Lost(name)
        def until(places, every): # cross until the next screen with such items is there
            global keep
            t = time.time(); p = time.time()
            while time.time() - t < 40:
                keep = lambda i: i
                i = grab(); keep = lambda i: small(i)
                if i and picked(i, places) is not None: return
                if time.time() - p > every: key('cross'); p = time.time()
                time.sleep(0.3)
            raise Lost('conditions')
        key('cross'); pick('region', REGIONS, dict(americas=0, europe=1, asia=2, tokyo=2, sunday=1, any0=0, any1=1, any2=2)[os.environ['TRACK']])
        key('cross'); time.sleep(1.5)
        if os.environ['TRACK'] == 'tokyo': # East Clockwise, its long straight; needs SHADGT_VR_DEV_ALL_TRACKS=1 in a test build
            time.sleep(1.5)
            for k, w in (('right', .6), ('right', .6), ('up', .6), ('cross', 3.5), ('cross', 3), ('right', .6), ('cross', 2)): key(k); time.sleep(w)
        if os.environ['TRACK'].startswith('any'): # MOVES="right up ..." over the map, LAYOUT=<n> to the right; needs all tracks open
            shot = lambda n: subprocess.run([sys.executable, r'C:\gt7-collect\tour\drive.py', 'shot', r'C:\gt7-collect\tour\vrtest\any-%s.png' % n], capture_output=True)
            time.sleep(2)
            for k in os.environ.get('MOVES', '').split(): key(k); time.sleep(.7)
            if os.environ.get('TO'): # TO="x y" of the track's label (its left edge, 1280x720): steers there by looking at the arrow
                def arrow(): # where the white arrow lies: the densest 14x16 spot of pure white with a black rim, left part of a label
                    global keep
                    keep = lambda i: i
                    i = grab(); keep = lambda i: small(i)
                    if not i: return None
                    i = i.resize((1280, 720)); q = [(sum(min(p) > 190 for p in i.crop((x, y, x + 12, y + 14)).getdata()), n) for n, (x, y) in enumerate(LABELS)]
                    q.sort(reverse=True); return q[0][1] if q[0][0] >= 60 and q[1][0] < q[0][0] * .75 else None
                LABELS = [tuple(int(v) for v in l.split()[:2]) for l in open(r'C:\gt7-collect\labels%s.txt' % os.environ['TRACK'][-1]) if l.strip()]
                LABELS = [(x + 38, y + 28) for x, y in LABELS]; goal = int(os.environ['TO']); tried = {}
                for _ in range(40):
                    at = arrow()
                    if at == goal: break
                    if at is None: time.sleep(.3); tried[None] = tried.get(None, 0) + 1; (tried[None] % 8 == 7) and key('left'); continue
                    dx, dy = LABELS[goal][0] - LABELS[at][0], LABELS[goal][1] - LABELS[at][1]
                    w = [('right' if dx > 0 else 'left', abs(dx)), ('down' if dy > 0 else 'up', abs(dy) * 1.8)]; w.sort(key=lambda v: -v[1])
                    w = [k for k, _ in w] + [k for k in ('up', 'down', 'left', 'right') if k not in (w[0][0], w[1][0])]
                    k = min(w, key=lambda k: (tried.get((at, k), 0), w.index(k))); tried[(at, k)] = tried.get((at, k), 0) + 1
                    key(k); time.sleep(.6)
                else: raise Lost('track')
            shot('map'); key('cross'); time.sleep(4.5)
            shot('layout'); key('cross'); time.sleep(3.5) # the event page, with Quick Race picked; then the layouts
            for _ in range(int(os.environ.get('LAYOUT', 0))): key('right'); time.sleep(.6)
            shot('event')
        if os.environ['TRACK'] == 'sunday': # the user's race: Sunday Cup, Lago Maggiore's short layout at dawn
            slow = float(os.environ.get('GO_WAIT', 1)); time.sleep(1.5 * slow + (4 if slow > 1 else 0))
            def at_bar(): # the arrow on the credits icon in the top bar: a cross there opens the credits
                global keep
                keep = lambda i: i
                i = grab(); keep = lambda i: small(i)
                return bool(i) and picked(i, [(508, 32), (508, 90)]) == 0
            for k, w in (('right', .6), ('up', .7)): key(k); time.sleep(w * slow)
            for _ in range(3):
                if not at_bar(): break
                print('off the bar', end='; ', flush=True); key('down'); time.sleep(1)
            else: raise Lost('track')
            for k, w in (('cross', 3.5), ('right', .7), ('cross', 2.5)): key(k); time.sleep(w * slow)
            def at_times():
                global keep
                keep = lambda i: i
                i = grab(); keep = lambda i: small(i)
                return bool(i) and (picked(i, TIMES) is not None or ImageStat.Stat(small(i)).mean[0] < 25) # the race loads
            # The layout screen can come up late, with nothing picked: then cross does nothing there.
            for _ in range(12 if slow > 1 else 0): # only with the slow training build: elsewhere it does harm
                if at_times() or has('GT7 in a race'): break
                if at_bar(): key('down'); time.sleep(1); continue
                print('nudge', end='; ', flush=True); key('right'); time.sleep(.8); key('cross'); time.sleep(3)
            else:
                if slow > 1: raise Lost('conditions')
            subprocess.run([sys.executable, r'C:\gt7-collect\tour\drive.py', 'shot', r'C:\gt7-collect\tour\vrtest\go-time.png'], capture_output=True)
        else:
            until(TIMES, 2.5)
            pick('time', TIMES, int(os.environ['TIME']) if os.environ.get('TIME') else None)
            import shutil; shutil.copy(r'C:\gt7-collect\tour\vrtest\go-time.png', r'C:\gt7-collect\tour\vrtest\go-time-%s%s.png' % (os.environ['TRACK'], os.environ.get('TIME', '')))
    stage('pre-race menu', leave_map, 60, 'cross')
    stage('race', lambda: has('race starts'), 60, 'cross')
    if len(args) < 2 or args[1] != '0': stage('eyes', lambda: has('eye pictures in the headset'), 60)
    st['race'] = True; json.dump(st, open(STATE, 'w'))
for attempt in (1, 2):
    try: run(); break
    except Lost as e:
        if mine and json.load(open(STATE)).get('pid') != mine: os._exit(3)
        subprocess.run([sys.executable, r'C:\gt7-collect\tour\drive.py', 'shot', r'C:\gt7-collect\tour\vrtest\lost.png'], capture_output=True)
        print(f'lost before "{e}", attempt {attempt} (vrtest/lost.png)', flush=True)
        subprocess.run([sys.executable, r'C:\gt7-collect\tour\drive.py', 'stop'], capture_output=True)
        time.sleep(3)
else: sys.exit('never reached a race')
