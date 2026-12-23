# portguard.py: holds GT7's data ports (UDP 33739 and 33741) so that no TEST game can feed the belt tensioner, seat or pedals; it only reads and drops.
# Lets go while the player's own copy runs (any "Gran Turismo 7.exe" outside \ab\), so their game has the ports. Log: portguard.log
import socket,time,ctypes as C,ctypes.wintypes as W,sys
k=C.windll.kernel32; ps=C.windll.psapi; k.OpenProcess.restype=W.HANDLE; k.QueryFullProcessImageNameW.argtypes=[W.HANDLE,W.DWORD,W.LPWSTR,C.POINTER(W.DWORD)]; k.CloseHandle.argtypes=[W.HANDLE]
def games():
    a=(W.DWORD*8192)(); n=W.DWORD(); ps.EnumProcesses(a,C.sizeof(a),C.byref(n)); r=[]
    for p in a[:n.value//4]:
        h=k.OpenProcess(0x1000,False,p)
        if h:
            b=C.create_unicode_buffer(1024); z=W.DWORD(1024)
            if k.QueryFullProcessImageNameW(h,0,b,C.byref(z)) and b.value.lower().endswith('gran turismo 7.exe'): r.append(b.value.lower())
            k.CloseHandle(h)
    return r
def say(t): print(time.strftime('%H:%M:%S'),t,flush=True)
S={}; own=False; bad=set()
while True:
    o=any('\\ab\\' not in g for g in games())
    if o!=own: own=o; say("the player's game runs: ports let go" if o else "the player's game has ended")
    for p in(33739,33741):
        if own:
            if p in S: S.pop(p).close()
        elif p not in S:
            s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)
            try: s.setsockopt(socket.SOL_SOCKET,socket.SO_EXCLUSIVEADDRUSE,1); s.bind(('0.0.0.0',p)); s.setblocking(False); S[p]=s; bad.discard(p); say('holding %d'%p)
            except OSError as e: s.close(); (p in bad) or (bad.add(p),say('cannot hold %d yet: %s'%(p,e)))
        else:
            for _ in range(50):
                try: d,a=S[p].recvfrom(2048); S.setdefault('seen',set()); key=(p,a[0],d[:1]); (key in S['seen']) or (S['seen'].add(key),say('asked on %d by %s:%d with %r'%(p,a[0],a[1],d[:8])))
                except OSError: break
    time.sleep(.5)
