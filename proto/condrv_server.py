"""Prototype: OUR process is the console server (no conhost / OpenConsole / ConPTY).

Opens \\Device\\ConDrv\\Server, starts a program attached to it and answers the
console driver's messages itself. Only the minimum to see output: writes are
collected, a few queries get plausible answers, everything else "succeeds".

  condrv_server.py cmd /c dir
  condrv_server.py --quiet <program...>       only statistics (for speed tests)

Protocol from Microsoft's terminal repo (MIT): dep/Console/condrv.h,
src/server/{DeviceHandle,ConDrvDeviceComm,IoSorter,IoDispatchers,ApiSorter}.cpp
"""
import ctypes
import ctypes.wintypes as wt
import struct
import subprocess
import sys
import threading
import time

k32 = ctypes.WinDLL("kernel32", use_last_error=True)
ntdll = ctypes.WinDLL("ntdll")

# ---------------------------------------------------------------- driver constants
def ctl(fn, method):
    return (0x50 << 16) | (fn << 2) | method  # FILE_DEVICE_CONSOLE, FILE_ANY_ACCESS


IOCTL_READ_IO = ctl(1, 2)
IOCTL_COMPLETE_IO = ctl(2, 3)
IOCTL_READ_INPUT = ctl(3, 3)
IOCTL_SET_SERVER_INFORMATION = ctl(7, 3)

IO_CONNECT, IO_DISCONNECT, IO_CREATE_OBJECT, IO_CLOSE_OBJECT = 1, 2, 3, 4
IO_RAW_WRITE, IO_RAW_READ, IO_USER_DEFINED, IO_RAW_FLUSH = 5, 6, 7, 8

L1, L2, L3 = 1 << 24, 2 << 24, 3 << 24
API = {L1 + 0: "GetCP", L1 + 1: "GetMode", L1 + 2: "SetMode", L1 + 3: "GetNumberOfInputEvents",
       L1 + 4: "GetConsoleInput", L1 + 5: "ReadConsole", L1 + 6: "WriteConsole", L1 + 7: "NotifyLastClose",
       L1 + 8: "GetLangId", L1 + 9: "MapBitmap",
       L2 + 0: "FillConsoleOutput", L2 + 1: "GenerateCtrlEvent", L2 + 2: "SetActiveScreenBuffer",
       L2 + 3: "FlushInputBuffer", L2 + 4: "SetCP", L2 + 5: "GetCursorInfo", L2 + 6: "SetCursorInfo",
       L2 + 7: "GetScreenBufferInfo", L2 + 8: "SetScreenBufferInfo", L2 + 9: "SetScreenBufferSize",
       L2 + 10: "SetCursorPosition", L2 + 11: "GetLargestWindowSize", L2 + 12: "ScrollScreenBuffer",
       L2 + 13: "SetTextAttribute", L2 + 14: "SetWindowInfo", L2 + 15: "ReadConsoleOutputString",
       L2 + 16: "WriteConsoleInput", L2 + 17: "WriteConsoleOutput", L2 + 18: "WriteConsoleOutputString",
       L2 + 19: "ReadConsoleOutput", L2 + 20: "GetTitle", L2 + 21: "SetTitle"}

STATUS_SUCCESS = 0
STATUS_UNSUCCESSFUL = 0xC0000001
STATUS_NOT_IMPLEMENTED = 0xC0000002


class UNICODE_STRING(ctypes.Structure):
    _fields_ = [("Length", wt.USHORT), ("MaximumLength", wt.USHORT), ("Buffer", wt.LPWSTR)]


class OBJECT_ATTRIBUTES(ctypes.Structure):
    _fields_ = [("Length", wt.ULONG), ("RootDirectory", wt.HANDLE), ("ObjectName", ctypes.POINTER(UNICODE_STRING)),
                ("Attributes", wt.ULONG), ("SecurityDescriptor", ctypes.c_void_p),
                ("SecurityQualityOfService", ctypes.c_void_p)]


class IO_STATUS_BLOCK(ctypes.Structure):
    _fields_ = [("Status", ctypes.c_void_p), ("Information", ctypes.c_size_t)]


class CD_IO_BUFFER_DESCRIPTOR(ctypes.Structure):
    _fields_ = [("Data", ctypes.c_void_p), ("Size", wt.ULONG), ("Offset", wt.ULONG)]


class CD_IO_COMPLETE(ctypes.Structure):
    _fields_ = [("Identifier", ctypes.c_uint64), ("Status", ctypes.c_int64), ("Information", ctypes.c_size_t),
                ("Write", CD_IO_BUFFER_DESCRIPTOR)]


class CD_IO_OPERATION(ctypes.Structure):
    _fields_ = [("Identifier", ctypes.c_uint64), ("Buffer", CD_IO_BUFFER_DESCRIPTOR)]


DESC = struct.Struct("<QQQIIII")  # Identifier, Process, Object, Function, InputSize, OutputSize, Reserved
assert DESC.size == 40 and ctypes.sizeof(CD_IO_COMPLETE) == 40 and ctypes.sizeof(CD_IO_OPERATION) == 24


def nt_open(name, access, parent=None, options=0):
    us = UNICODE_STRING(len(name) * 2, len(name) * 2 + 2, name)
    oa = OBJECT_ATTRIBUTES(ctypes.sizeof(OBJECT_ATTRIBUTES), parent, ctypes.pointer(us), 0x40, None, None)
    iosb = IO_STATUS_BLOCK()
    h = wt.HANDLE()
    st = ntdll.NtOpenFile(ctypes.byref(h), wt.DWORD(access), ctypes.byref(oa), ctypes.byref(iosb), 7, options)
    if st:
        raise OSError(f"NtOpenFile({name}) status 0x{st & 0xffffffff:08x}")
    return h


k32.DeviceIoControl.argtypes = [wt.HANDLE, wt.DWORD, ctypes.c_void_p, wt.DWORD, ctypes.c_void_p, wt.DWORD,
                                ctypes.POINTER(wt.DWORD), ctypes.c_void_p]


# ---------------------------------------------------------------- the server
class Server:
    def __init__(self, cols=120, rows=30, quiet=False):
        self.cols, self.rows, self.quiet = cols, rows, quiet
        self.h = nt_open("\\Device\\ConDrv\\Server", 0x10000000)  # GENERIC_ALL
        self.event = k32.CreateEventW(None, True, False, None)
        info = ctypes.c_void_p(self.event)
        self._ioctl(IOCTL_SET_SERVER_INFORMATION, ctypes.byref(info), ctypes.sizeof(info), None, 0)
        # GENERIC_READ|GENERIC_WRITE|SYNCHRONIZE, FILE_SYNCHRONOUS_IO_NONALERT
        self.reference = nt_open("\\Reference", 0xC0100000, parent=self.h, options=0x20)
        self.msg = ctypes.create_string_buffer(40 + 8 + 1024)
        self.next_handle = 100
        self.modes = {}
        self.inputs = {2}  # object ids that are input handles
        self.out = bytearray()
        self.stats = {"msgs": 0, "writes": 0, "bytes": 0, "apis": {}}
        self.t_first = self.t_last = None
        self.clients = 0
        self.done = threading.Event()

    def _ioctl(self, code, inb, inlen, outb, outlen):
        n = wt.DWORD()
        if k32.DeviceIoControl(self.h, code, inb, inlen, outb, outlen, ctypes.byref(n), None):
            return True
        err = ctypes.get_last_error()
        if err == 997:  # ERROR_IO_PENDING (the server handle is not synchronous)
            k32.WaitForSingleObjectEx(self.h, 0xFFFFFFFF, False)
            return True
        raise ctypes.WinError(err)

    def read_input(self, ident, offset, size):
        buf = ctypes.create_string_buffer(size)
        op = CD_IO_OPERATION(ident, CD_IO_BUFFER_DESCRIPTOR(ctypes.cast(buf, ctypes.c_void_p), size, offset))
        self._ioctl(IOCTL_READ_INPUT, ctypes.byref(op), ctypes.sizeof(op), None, 0)
        return buf.raw

    def got_output(self, data):
        now = time.perf_counter()
        if self.t_first is None:
            self.t_first = now
        self.t_last = now
        self.stats["writes"] += 1
        self.stats["bytes"] += len(data)
        if not self.quiet:
            self.out += data

    def serve(self):
        reply = None
        keep = []  # buffers referenced by the pending reply
        while True:
            try:
                if reply is None:
                    self._ioctl(IOCTL_READ_IO, None, 0, self.msg, len(self.msg))
                else:
                    self._ioctl(IOCTL_READ_IO, ctypes.byref(reply), ctypes.sizeof(reply), self.msg, len(self.msg))
            except OSError as e:
                if not self.quiet:
                    print("ReadIo terminó:", e)
                break
            keep = []
            ident, proc, obj, fn, insize, outsize, _ = DESC.unpack_from(self.msg.raw, 0)
            self.stats["msgs"] += 1
            reply = CD_IO_COMPLETE(ident, STATUS_SUCCESS, 0, CD_IO_BUFFER_DESCRIPTOR(None, 0, 0))

            if fn == IO_CONNECT:
                self.clients += 1
                conn = ctypes.create_string_buffer(struct.pack("<QQQ", 1, 2, 3), 24)  # process, input, output ids
                self.modes[2], self.modes[3] = 0x1F7, 0x7
                keep.append(conn)
                reply.Information = 24
                reply.Write = CD_IO_BUFFER_DESCRIPTOR(ctypes.cast(conn, ctypes.c_void_p), 24, 0)
            elif fn == IO_DISCONNECT:
                self.clients -= 1
                if self.clients <= 0:
                    self.done.set()
            elif fn == IO_CREATE_OBJECT:
                otype, share, access = struct.unpack_from("<III", self.msg.raw, 40)
                self.next_handle += 1
                is_input = otype == 1 or (otype == 4 and not access & 0x40000000)
                kind = 0x1F7 if is_input else 0x7
                if is_input:
                    self.inputs.add(self.next_handle)
                self.modes[self.next_handle] = kind
                reply.Information = self.next_handle
            elif fn == IO_CLOSE_OBJECT:
                pass
            elif fn == IO_RAW_WRITE:
                data = self.read_input(ident, 0, insize)
                self.got_output(data)
                reply.Information = insize
            elif fn == IO_RAW_READ:
                reply.Information = 0  # no keyboard yet: end of file
            elif fn == IO_RAW_FLUSH:
                pass
            elif fn == IO_USER_DEFINED:
                api, dsize = struct.unpack_from("<II", self.msg.raw, 40)
                u = bytearray(self.msg.raw[48:48 + dsize])
                name = API.get(api, hex(api))
                self.stats["apis"][name] = self.stats["apis"].get(name, 0) + 1
                status = self.api(name, u, obj, ident, insize, dsize)
                ub = ctypes.create_string_buffer(bytes(u), max(1, dsize))
                keep.append(ub)
                reply.Status = status
                reply.Write = CD_IO_BUFFER_DESCRIPTOR(ctypes.cast(ub, ctypes.c_void_p), dsize, 0)
                if name == "WriteConsole" and status == STATUS_SUCCESS:
                    reply.Information = struct.unpack_from("<I", u, 0)[0]
            else:
                reply.Status = STATUS_UNSUCCESSFUL
            self._keep = keep

    def api(self, name, u, obj, ident, insize, dsize):
        if name == "GetCP":
            struct.pack_into("<I", u, 0, 65001)
        elif name == "GetMode":
            struct.pack_into("<I", u, 0, self.modes.get(obj, 0x7))
        elif name == "SetMode":
            self.modes[obj] = struct.unpack_from("<I", u, 0)[0]
        elif name == "WriteConsole":
            unicode = u[4]
            off = dsize + 8
            data = self.read_input(ident, off, insize - off)
            self.got_output(data.decode("utf-16-le", "replace").encode() if unicode else data)
            struct.pack_into("<I", u, 0, insize - off)
        elif name == "GetScreenBufferInfo":
            c, r = self.cols, self.rows
            # Size, Cursor, ScrollPosition, Attributes, CurrentWindowSize, MaximumWindowSize
            struct.pack_into("<hhhhhhHhhhh", u, 0, c, r, 0, 0, 0, 0, 7, c, r, c, r)
        elif name == "GetLargestWindowSize":
            struct.pack_into("<hh", u, 0, self.cols, self.rows)
        elif name == "GetCursorInfo":
            struct.pack_into("<IB", u, 0, 25, 1)
        elif name == "GetLangId":
            struct.pack_into("<H", u, 0, 0x0C0A)
        elif name == "GetNumberOfInputEvents":
            if obj not in self.inputs:
                return 0xC0000008  # STATUS_INVALID_HANDLE: it is an output
            struct.pack_into("<I", u, 0, 0)
        elif name in ("ReadConsole", "GetConsoleInput"):
            return STATUS_NOT_IMPLEMENTED
        return STATUS_SUCCESS


# ---------------------------------------------------------------- start a client on our server
class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wt.DWORD), ("lpReserved", wt.LPWSTR), ("lpDesktop", wt.LPWSTR), ("lpTitle", wt.LPWSTR),
                ("dwX", wt.DWORD), ("dwY", wt.DWORD), ("dwXSize", wt.DWORD), ("dwYSize", wt.DWORD),
                ("dwXCountChars", wt.DWORD), ("dwYCountChars", wt.DWORD), ("dwFillAttribute", wt.DWORD),
                ("dwFlags", wt.DWORD), ("wShowWindow", wt.WORD), ("cbReserved2", wt.WORD),
                ("lpReserved2", ctypes.c_void_p), ("hStdInput", wt.HANDLE), ("hStdOutput", wt.HANDLE),
                ("hStdError", wt.HANDLE)]


class STARTUPINFOEXW(ctypes.Structure):
    _fields_ = [("StartupInfo", STARTUPINFOW), ("lpAttributeList", ctypes.c_void_p)]


class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wt.HANDLE), ("hThread", wt.HANDLE), ("dwProcessId", wt.DWORD), ("dwThreadId", wt.DWORD)]


class PSEUDOCONSOLE(ctypes.Structure):  # winconpty.h: what an HPCON points to
    _fields_ = [("hSignal", wt.HANDLE), ("hPtyReference", wt.HANDLE), ("hConPtyProcess", wt.HANDLE)]


def spawn(server, argv):
    sig_r, sig_w = wt.HANDLE(), wt.HANDLE()
    k32.CreatePipe(ctypes.byref(sig_r), ctypes.byref(sig_w), None, 0)
    me = wt.HANDLE()
    k32.DuplicateHandle(k32.GetCurrentProcess(), k32.GetCurrentProcess(), k32.GetCurrentProcess(),
                        ctypes.byref(me), 0, False, 2)
    pc = PSEUDOCONSOLE(sig_w, server.reference, me)
    size = ctypes.c_size_t()
    k32.InitializeProcThreadAttributeList(None, 1, 0, ctypes.byref(size))
    attrs = ctypes.create_string_buffer(size.value)
    k32.InitializeProcThreadAttributeList(attrs, 1, 0, ctypes.byref(size))
    k32.UpdateProcThreadAttribute.argtypes = [ctypes.c_void_p, wt.DWORD, ctypes.c_size_t, ctypes.c_void_p,
                                              ctypes.c_size_t, ctypes.c_void_p, ctypes.c_void_p]
    if not k32.UpdateProcThreadAttribute(attrs, 0, 0x00020016, ctypes.byref(pc), ctypes.sizeof(ctypes.c_void_p),
                                         None, None):
        raise ctypes.WinError(ctypes.get_last_error())
    si = STARTUPINFOEXW()
    si.StartupInfo.cb = ctypes.sizeof(STARTUPINFOEXW)
    si.StartupInfo.dwFlags = 0x100  # STARTF_USESTDHANDLES with null handles: use the console's
    si.lpAttributeList = ctypes.cast(attrs, ctypes.c_void_p)
    pi = PROCESS_INFORMATION()
    k32.CreateProcessW.argtypes = [wt.LPCWSTR, wt.LPWSTR, ctypes.c_void_p, ctypes.c_void_p, wt.BOOL, wt.DWORD,
                                   ctypes.c_void_p, wt.LPCWSTR, ctypes.c_void_p, ctypes.c_void_p]
    if not k32.CreateProcessW(None, ctypes.create_unicode_buffer(subprocess.list2cmdline(argv)), None, None, False,
                              0x00080000, None, None, ctypes.byref(si), ctypes.byref(pi)):
        raise ctypes.WinError(ctypes.get_last_error())
    spawn._keep = (pc, attrs, sig_r, sig_w, me)
    return pi


def main():
    args = sys.argv[1:]
    quiet = False
    if args and args[0] == "--quiet":
        quiet, args = True, args[1:]
    srv = Server(quiet=quiet)
    th = threading.Thread(target=srv.serve, daemon=True)
    th.start()
    t0 = time.perf_counter()
    pi = spawn(srv, args or ["cmd", "/c", "echo hola desde nuestro servidor de consola && ver"])
    k32.WaitForSingleObject(pi.hProcess, 600000)
    code = wt.DWORD()
    k32.GetExitCodeProcess(pi.hProcess, ctypes.byref(code))
    srv.done.wait(2)
    el = time.perf_counter() - t0
    if not quiet:
        sys.stdout.write("----- salida recibida -----\n")
        sys.stdout.write(srv.out.decode("utf-8", "replace"))
        sys.stdout.write("\n----- fin -----\n")
    s = srv.stats
    span = (srv.t_last - srv.t_first) if srv.t_first else 0
    print(f"código de salida {code.value}, {el:.2f} s total, {s['msgs']} mensajes, {s['writes']} escrituras, "
          f"{s['bytes'] / 1e6:.2f} MB" + (f", {s['bytes'] / 1e6 / span:.1f} MB/s entre la primera y la última"
                                          if span > 0.01 else ""))
    print("llamadas:", dict(sorted(s["apis"].items(), key=lambda kv: -kv[1])))


if __name__ == "__main__":
    main()
