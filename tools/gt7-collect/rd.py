"""rd.py: read the running tour copy's memory; R(addr elf, n), P(pointer abs)"""
import ctypes as C, ctypes.wintypes as W, json, struct
k=C.windll.kernel32; k.OpenProcess.restype=W.HANDLE
pid=json.load(open(r'C:\gt7-collect\tour\drive.json'))['pid']; h=k.OpenProcess(0x10|0x400,False,pid)
k.ReadProcessMemory.argtypes=[W.HANDLE,C.c_void_p,C.c_void_p,C.c_size_t,C.c_void_p]
B=0x140010000
def A(a,n):
    b=C.create_string_buffer(n); r=C.c_size_t(); return b.raw[:r.value] if k.ReadProcessMemory(h,a,b,n,C.byref(r)) else None
def R(a,n): return A(B+a,n)
def Q(a,n): return [ (hex(x-B) if B<=x<B+0x7000000 else 'H'+hex(x)) if x>0x10000 else x for x in struct.unpack('<%dQ'%n,R(a,8*n))]
