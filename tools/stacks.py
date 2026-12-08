"""Call stacks of every thread of a running (hung) process, with symbols.  stacks.py PID [symbol dir]"""
import ctypes as C
import ctypes.wintypes as W
import os
import sys

pid = int(sys.argv[1])
symdir = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build")
k, d = C.WinDLL("kernel32", use_last_error=True), C.WinDLL("dbghelp", use_last_error=True)
for f in ("OpenProcess", "OpenThread", "CreateToolhelp32Snapshot"):
    getattr(k, f).restype = C.c_void_p


class ADDR(C.Structure):
    _fields_ = [("Offset", C.c_uint64), ("Segment", W.WORD), ("Mode", C.c_int)]


class FRAME(C.Structure):
    _fields_ = [("pc", ADDR), ("ret", ADDR), ("frame", ADDR), ("stack", ADDR), ("bstore", ADDR),
                ("func", C.c_void_p), ("params", C.c_uint64 * 4), ("far", W.BOOL), ("virt", W.BOOL),
                ("res", C.c_uint64 * 3), ("kd", C.c_byte * 256)]


class SYM(C.Structure):
    _fields_ = [("size", W.ULONG), ("ti", W.ULONG), ("r", C.c_uint64 * 2), ("idx", W.ULONG), ("sz", W.ULONG),
                ("base", C.c_uint64), ("flags", W.ULONG), ("value", C.c_uint64), ("addr", C.c_uint64),
                ("reg", W.ULONG), ("scope", W.ULONG), ("tag", W.ULONG), ("nlen", W.ULONG), ("maxlen", W.ULONG),
                ("name", C.c_char * 512)]


class LINE(C.Structure):
    _fields_ = [("size", W.DWORD), ("key", C.c_void_p), ("line", W.DWORD), ("file", C.c_char_p), ("addr", C.c_uint64)]


class TE(C.Structure):
    _fields_ = [("size", W.DWORD), ("u", W.DWORD), ("tid", W.DWORD), ("pid", W.DWORD), ("a", W.LONG), ("b", W.LONG),
                ("f", W.DWORD)]


hp = C.c_void_p(k.OpenProcess(0x1FFFFF, False, pid))
d.SymSetOptions(0x10 | 0x2 | 0x4)
assert d.SymInitialize(hp, symdir.encode(), True)
d.SymFunctionTableAccess64.restype = C.c_void_p
d.SymGetModuleBase64.restype = C.c_uint64
d.SymFromAddr.argtypes = [C.c_void_p, C.c_uint64, C.c_void_p, C.c_void_p]
d.SymGetLineFromAddr64.argtypes = [C.c_void_p, C.c_uint64, C.c_void_p, C.c_void_p]

snap = C.c_void_p(k.CreateToolhelp32Snapshot(4, 0))
te = TE(size=C.sizeof(TE))
ok = k.Thread32First(snap, C.byref(te))
while ok:
    if te.pid == pid:
        ht = C.c_void_p(k.OpenThread(0x1FFFFF, False, te.tid))
        k.SuspendThread(ht)
        raw = C.create_string_buffer(1232 + 16)
        addr = (C.addressof(raw) + 15) & ~15
        C.c_uint32.from_address(addr + 48).value = 0x10000B
        print("--- hilo", te.tid)
        if k.GetThreadContext(ht, C.c_void_p(addr)):
            f = FRAME()
            f.pc.Offset = C.c_uint64.from_address(addr + 248).value
            f.stack.Offset = C.c_uint64.from_address(addr + 152).value
            f.frame.Offset = C.c_uint64.from_address(addr + 160).value
            f.pc.Mode = f.stack.Mode = f.frame.Mode = 3
            for _ in range(24):
                if not d.StackWalk64(0x8664, hp, ht, C.byref(f), C.c_void_p(addr), None,
                                     d.SymFunctionTableAccess64, d.SymGetModuleBase64, None) or not f.pc.Offset:
                    break
                s = SYM(size=88, maxlen=500)
                disp = C.c_uint64()
                name = s.name.decode() if d.SymFromAddr(hp, f.pc.Offset, C.byref(disp), C.byref(s)) else hex(f.pc.Offset)
                ln = LINE(size=C.sizeof(LINE))
                dd = W.DWORD()
                where = ""
                if d.SymGetLineFromAddr64(hp, f.pc.Offset, C.byref(dd), C.byref(ln)) and ln.file:
                    where = f"  {os.path.basename(ln.file.decode(errors='replace'))}:{ln.line}"
                print("   ", name[:90] + where)
        k.ResumeThread(ht)
        k.CloseHandle(ht)
    ok = k.Thread32Next(snap, C.byref(te))
