"""FEAT-GT7-793: stands in for the four rig programs, on test ports and names only, and says what GT7 sends them.

  python rig_listen.py [seconds] [out.json]      with the game started with
      RYGT_RIG_PORTS=10000 RYGT_RIG_SIMHUB=43760 RYGT_RIG_PEDAL=$rygt-test-core$

Sensit's part asks the game's port 33739 + 10000 with "A", Qubic Manager's 33741 + 10000 with "C"; SimHub's
listens on 43760; Simucube Tuner's is a shared block, a TCP and a UDP port as sc-api describes them. The real
programs are never spoken to: with the ports moved, none of them can hear or be heard."""
import ctypes as C, json, os, socket, struct, sys, threading, time

SHIFT = 10000
KEY = b'Simulator Interface Packet GT7 ver 0.0'[:32]


def salsa20(data, key, nonce):
    k, n = struct.unpack('<8I', key), struct.unpack('<2I', nonce)
    c = struct.unpack('<4I', b'expand 32-byte k')
    out = bytearray()
    for block in range((len(data) + 63) // 64):
        x0 = [c[0], *k[:4], c[1], *n, block, 0, c[2], *k[4:], c[3]]
        x = list(x0)
        def q(a, b, e, d):
            for t, u, v, r in ((b, a, d, 7), (e, b, a, 9), (d, e, b, 13), (a, d, e, 18)):
                s = (x[u] + x[v]) & 0xffffffff
                x[t] ^= (s << r | s >> (32 - r)) & 0xffffffff
        for _ in range(10):
            q(0, 4, 8, 12); q(5, 9, 13, 1); q(10, 14, 2, 6); q(15, 3, 7, 11)
            q(0, 1, 2, 3); q(5, 6, 7, 4); q(10, 11, 8, 9); q(15, 12, 13, 14)
        stream = struct.pack('<16I', *((a + b) & 0xffffffff for a, b in zip(x, x0)))
        out += bytes(a ^ b for a, b in zip(data[block * 64:block * 64 + 64], stream))
    return bytes(out)


def console(letter, port, xor, size, log, stop):
    """One program that knows the console game: asks at `port`, hears at the port after it."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', port + 1 + SHIFT))
    s.settimeout(0.2)
    asked = 0
    while not stop.is_set():
        if time.time() - asked > 1:
            asked = time.time()
            s.sendto(letter, ('127.0.0.1', port + SHIFT))
        try:
            data = s.recv(2048)
        except (TimeoutError, ConnectionResetError):
            continue
        log['times'].append(time.time())
        log['sizes'].add(len(data))
        if len(log['times']) % 30 == 1:  # Python's Salsa20 is slow
            iv = struct.unpack_from('<I', data, 0x40)[0]
            plain = salsa20(data, KEY, struct.pack('<2I', iv ^ xor, iv))
            good = len(data) == size and plain[:4] == b'0S7G'
            log['good' if good else 'bad'] += 1
            if good:
                log['last'] = dict(speed=struct.unpack_from('<f', plain, 0x4c)[0], flags=struct.unpack_from('<H', plain, 0x8e)[0])


def simhub(port, log, stop):
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(('127.0.0.1', port))
    s.settimeout(0.2)
    while not stop.is_set():
        try:
            data = s.recv(2048)
        except (TimeoutError, ConnectionResetError):
            continue
        log['times'].append(time.time())
        log['sizes'].add(len(data))
        log['data'].append(data)


NAMES = ('physics_running:1 telemetry_emulation:1 engine_running:1 abs_active:1 tc_active:1 engine_rpm:9 local_velocity_x:9 '
         'local_velocity_y:9 local_velocity_z:9 local_acceleration_x:9 local_acceleration_y:9 local_acceleration_z:9 '
         'local_rotation_yaw:9 local_rotation_pitch:9 local_rotation_roll:9 local_angular_velocity_yaw:9 '
         'local_angular_velocity_pitch:9 local_angular_velocity_roll:9 wheel_ang_vel_fl:9 wheel_ang_vel_fr:9 '
         'wheel_ang_vel_rl:9 wheel_ang_vel_rr:9 brake_input:9 throttle_input:9 speed:9 engine_max_rpm:4 '
         'shift_light_start_rpm:4 shift_light_end_rpm:4 transmission_gear:2').split()
DEFS = {i + 1: (n.split(':')[0], int(n.split(':')[1])) for i, n in enumerate(NAMES)}


def block(name, data):
    k = C.WinDLL('kernel32', use_last_error=True)
    k.CreateFileMappingW.restype = k.MapViewOfFile.restype = C.c_void_p
    k.CreateFileMappingW.argtypes = [C.c_void_p, C.c_void_p, C.c_uint32, C.c_uint32, C.c_uint32, C.c_wchar_p]
    k.MapViewOfFile.argtypes = [C.c_void_p, C.c_uint32, C.c_uint32, C.c_uint32, C.c_size_t]
    h = k.CreateFileMappingW(C.c_void_p(-1), None, 4, 0, len(data), name)
    if not h or C.get_last_error() == 183:
        raise SystemExit(name + ' is taken')
    at = k.MapViewOfFile(h, 2, 0, 0, len(data))
    C.memmove(at, bytes(data), len(data))
    return at


def bson(b, at=0, array=False):
    end = at + struct.unpack_from('<i', b, at)[0] - 1
    at += 4
    r = {}
    while at < end:
        kind = b[at]; z = b.index(b'\0', at + 1); key = b[at + 1:z].decode(); at = z + 1
        if kind == 2: n = struct.unpack_from('<i', b, at)[0]; r[key] = b[at + 4:at + 3 + n].decode(); at += 4 + n
        elif kind in (3, 4): n = struct.unpack_from('<i', b, at)[0]; r[key] = bson(b, at, kind == 4); at += n
        elif kind == 16: r[key] = struct.unpack_from('<i', b, at)[0]; at += 4
        elif kind == 18: r[key] = struct.unpack_from('<q', b, at)[0]; at += 8
        else: raise ValueError('kind %d' % kind)
    return list(r.values()) if array else r


def document(d):
    out = b''
    for key, v in d.items():
        key = key.encode() + b'\0'
        if isinstance(v, int): out += b'\x10' + key + struct.pack('<i', v)
        elif isinstance(v, str): out += b'\x02' + key + struct.pack('<i', len(v) + 1) + v.encode() + b'\0'
        elif isinstance(v, list): out += b'\x04' + key + document({str(i): x for i, x in enumerate(v)})
        else: out += b'\x03' + key + document(v)
    return struct.pack('<i', len(out) + 5) + out + b'\0'


def tuner(name, log, stop):
    t = socket.socket(); t.bind(('127.0.0.1', 0)); t.listen(1); t.settimeout(0.2)
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(('127.0.0.1', 0)); u.settimeout(0.2)
    ident = os.getpid()
    paths = ['$rygt-test-session-%d$' % ident, '$rygt-test-telemetry-%d$' % ident]
    defs = bytearray(struct.pack('<8I', 1, 2, 65536, 32, 48, len(DEFS), 0, 0))
    for i, (n, kind) in DEFS.items():
        defs += struct.pack('<HHHHI36s', i, 0, kind, 0, 0xffffffff, n.encode())
    block(paths[1], defs.ljust(65536, b'\0'))
    s = bytearray(4096)
    struct.pack_into('<4II', s, 0, 1, ident, 1, 0, 4096)
    s[40:44] = s[88:92] = bytes((127, 0, 0, 1))
    struct.pack_into('<H', s, 44, t.getsockname()[1])
    struct.pack_into('<HHH', s, 92, u.getsockname()[1], 20480, 1400)
    struct.pack_into('<HHi', s, 116, 1, 76, 256)
    struct.pack_into('<3I64s', s, 256, 0x78d38efb, 1, 65536, paths[1].encode())
    block(paths[0], s)
    block(name, struct.pack('<6I64s', 1, 2, ident, 1, 4096, 2, paths[0].encode()).ljust(4096, b'\0'))
    link, order = None, []
    while not stop.is_set():
        if link is None:
            try:
                link, _ = t.accept()
                link.settimeout(2)
                got = b''
                while len(got) < 4 or len(got) < struct.unpack_from('<i', got)[0]: got += link.recv(4096)
                log['command'] = bson(got)
                link.sendall(document({'00type': 2, 'service': 'core', 'result': 0,
                                       'data': {'register': {'controller_id': 4242, 'control': ['telemetry']}}, 'user-data': 0}))
                link.setblocking(False)
            except TimeoutError:
                continue
        try:
            if link.recv(100) == b'':
                log['ended'] = log.get('ended', 0) + 1
                link = None
        except BlockingIOError:
            pass
        except ConnectionResetError:
            log['reset'] = log.get('reset', 0) + 1
            link = None
        try:
            data = u.recv(4096)
        except (TimeoutError, ConnectionResetError):
            continue
        who, flags, action, size = struct.unpack_from('<4H', data)
        if who != 4242 or flags or size != len(data):
            log['bad'] += 1
        elif action == 0x1000:
            group, count, promised = struct.unpack_from('<3H', data, 8)
            order = [DEFS[i] for i in struct.unpack_from('<%dH' % count, data, 14)]
            rank = {1: 0, 9: 2, 4: 3, 2: 4}
            log['registered'].append(count)
            if [rank[k] for _, k in order] != sorted(rank[k] for _, k in order): log['bad'] += 1
        elif action == 0x1001 and order:
            at, values, bits = 12, {}, 0
            flagsword = struct.unpack_from('<I', data, 12)[0]
            for n, kind in order:
                if kind == 1: values[n] = flagsword >> bits & 1; bits += 1
            at = 8 + 8
            for n, kind in order:
                if kind == 1: continue
                f, z = {9: ('<f', 4), 4: ('<h', 2), 2: ('<b', 1)}[kind]
                values[n] = struct.unpack_from(f, data, at)[0]; at += z
            if len(data) - 8 != promised + 4 or at - 8 != promised: log['bad'] += 1
            log['times'].append(time.time())
            log['values'].append(values)


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 30
    stop = threading.Event()
    new = lambda: dict(times=[], sizes=set(), data=[], good=0, bad=0, registered=[], values=[])
    logs = {n: new() for n in ('sensit', 'qubic', 'simhub', 'tuner')}
    jobs = [(console, b'A', 33739, 0xDEADBEAF, 0x128, logs['sensit']), (console, b'C', 33741, 0xDEADBEEF, 0x170, logs['qubic']),
            (simhub, 43760, logs['simhub']), (tuner, '$rygt-test-core$', logs['tuner'])]
    threads = [threading.Thread(target=j[0], args=(*j[1:], stop)) for j in jobs]
    for t in threads: t.start()
    print('listening', flush=True)
    end = time.time() + seconds
    try:
        while time.time() < end and not os.path.exists('rig_listen.stop'): time.sleep(0.2)
    except KeyboardInterrupt:
        pass
    stop.set()
    for t in threads: t.join()
    for n, l in logs.items():
        t = l['times']
        rate = len(t) / (t[-1] - t[0]) if len(t) > 1 else 0
        print(n, len(t), 'packets', '%.1f a second' % rate, 'sizes', sorted(l['sizes']), 'good', l['good'], 'bad', l['bad'],
              l.get('last', ''), {k: l[k] for k in ('command', 'registered', 'ended', 'reset') if l.get(k)})
    if len(sys.argv) > 2:
        json.dump({'simhub': [[t, d.hex()] for t, d in zip(logs['simhub']['times'], logs['simhub']['data'])],
                   'tuner': [[t, v] for t, v in zip(logs['tuner']['times'], logs['tuner']['values'])]}, open(sys.argv[2], 'w'))


main()
