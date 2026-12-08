#include "condrv.h"

#include "unicode.h"
#include "terminal.h"

#include <winternl.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "ntdll.lib")

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (static_cast<LONG>(s) >= 0)
#endif

namespace
{
    constexpr DWORD ctl(DWORD fn, DWORD method) { return (0x50u << 16) | (fn << 2) | method; }
    constexpr DWORD IOCTL_READ_IO = ctl(1, 2);
    constexpr DWORD IOCTL_COMPLETE_IO = ctl(2, 3);
    constexpr DWORD IOCTL_READ_INPUT = ctl(3, 3);
    constexpr DWORD IOCTL_WRITE_OUTPUT = ctl(4, 3);
    constexpr DWORD IOCTL_SET_SERVER_INFORMATION = ctl(7, 3);

    enum : uint32_t
    {
        IO_CONNECT = 1, IO_DISCONNECT, IO_CREATE_OBJECT, IO_CLOSE_OBJECT,
        IO_RAW_WRITE, IO_RAW_READ, IO_USER_DEFINED, IO_RAW_FLUSH,
    };

    constexpr uint32_t L1 = 1u << 24, L2 = 2u << 24, L3 = 3u << 24;
    enum : uint32_t
    {
        ApiGetCP = L1, ApiGetMode, ApiSetMode, ApiGetNumberOfInputEvents, ApiGetConsoleInput, ApiReadConsole, ApiWriteConsole,
        ApiNotifyLastClose, ApiGetLangId,
        ApiFillConsoleOutput = L2, ApiGenerateCtrlEvent, ApiSetActiveScreenBuffer, ApiFlushInputBuffer, ApiSetCP,
        ApiGetCursorInfo, ApiSetCursorInfo, ApiGetScreenBufferInfo, ApiSetScreenBufferInfo, ApiSetScreenBufferSize,
        ApiSetCursorPosition, ApiGetLargestWindowSize, ApiScrollScreenBuffer, ApiSetTextAttribute, ApiSetWindowInfo,
        ApiReadConsoleOutputString, ApiWriteConsoleInput, ApiWriteConsoleOutput, ApiWriteConsoleOutputString,
        ApiReadConsoleOutput, ApiGetTitle, ApiSetTitle,
        L3_GetAlias = L3 + 19, L3_GetAliasesLength = L3 + 20, L3_GetAliasExesLength = L3 + 21,
        L3_GetCommandHistoryLength = L3 + 26, L3_GetConsoleWindow = L3 + 31,
        L3_GetConsoleProcessList = L3 + 41,
    };

    constexpr LONG STATUS_OK = 0;
    constexpr LONG STATUS_FAIL = static_cast<LONG>(0xC0000001);
    constexpr LONG STATUS_BAD_HANDLE = static_cast<LONG>(0xC0000008);
    constexpr LONG STATUS_BAD_PARAMETER = static_cast<LONG>(0xC000000D);

#pragma pack(push, 8)
    struct IoDescriptor
    {
        uint64_t Identifier;
        uint64_t Process;
        uint64_t Object;
        uint32_t Function;
        uint32_t InputSize;
        uint32_t OutputSize;
        uint32_t Reserved;
    };
    struct BufferDescriptor
    {
        const void* Data;
        uint32_t Size;
        uint32_t Offset;
    };
    struct IoComplete
    {
        uint64_t Identifier;
        int64_t Status;  // IO_STATUS_BLOCK: NTSTATUS in a pointer-sized union
        uint64_t Information;
        BufferDescriptor Write;
    };
    struct IoOperation
    {
        uint64_t Identifier;
        BufferDescriptor Buffer;
    };
    struct PseudoConsoleHandles  // what an HPCON points to (winconpty.h)
    {
        HANDLE hSignal;
        HANDLE hPtyReference;
        HANDLE hConPtyProcess;
    };
#pragma pack(pop)
    static_assert(sizeof(IoDescriptor) == 40 && sizeof(IoComplete) == 40 && sizeof(IoOperation) == 24);

    constexpr size_t MSG_SIZE = 40 + 8 + 1024;

    HANDLE NtOpen(const wchar_t* name, ACCESS_MASK access, HANDLE parent, ULONG options)
    {
        UNICODE_STRING us;
        us.Buffer = const_cast<wchar_t*>(name);
        us.Length = static_cast<USHORT>(wcslen(name) * 2);
        us.MaximumLength = us.Length + 2;
        OBJECT_ATTRIBUTES oa;
        InitializeObjectAttributes(&oa, &us, OBJ_CASE_INSENSITIVE, parent, nullptr);
        IO_STATUS_BLOCK iosb{};
        HANDLE h = nullptr;
        const auto st = NtOpenFile(&h, access, &oa, &iosb, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   options);
        return NT_SUCCESS(st) ? h : nullptr;
    }

    std::string ToUtf8(const wchar_t* s, size_t n)
    {
        if (!n)
            return {};
        const int len = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
        std::string out(len, '\0');
        WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(n), out.data(), len, nullptr, nullptr);
        return out;
    }

    std::wstring FromCP(UINT cp, const char* s, size_t n)
    {
        if (!n)
            return {};
        const int len = MultiByteToWideChar(cp, 0, s, static_cast<int>(n), nullptr, 0);
        std::wstring out(len, L'\0');
        MultiByteToWideChar(cp, 0, s, static_cast<int>(n), out.data(), len);
        return out;
    }

    FILE* g_log = nullptr;
    void Log(const char* fmt, ...)
    {
        if (!g_log)
            return;
        va_list ap;
        va_start(ap, fmt);
        vfprintf(g_log, fmt, ap);
        va_end(ap);
        fputc(10, g_log);
        fflush(g_log);
    }

    template<typename T>
    T Get(const uint8_t* u, size_t off)
    {
        T v;
        memcpy(&v, u + off, sizeof(T));
        return v;
    }
    template<typename T>
    void Put(uint8_t* u, size_t off, T v)
    {
        memcpy(u + off, &v, sizeof(T));
    }
}

ConsoleServer::ConsoleServer(ConsoleHost& host) :
    _host(host)
{
}

ConsoleServer::~ConsoleServer()
{
    Stop();
}

bool ConsoleServer::Ioctl(DWORD code, void* in, DWORD inLen, void* out, DWORD outLen)
{
    DWORD n = 0;
    Log("ioctl 0x%lx in=%lu out=%lu", code, inLen, outLen);
    if (DeviceIoControl(_server, code, in, inLen, out, outLen, &n, nullptr))
        return true;
    Log("ioctl 0x%lx err=%lu", code, GetLastError());
    if (GetLastError() == ERROR_IO_PENDING)  // the server handle is not synchronous (same as conhost)
    {
        Log("ioctl 0x%lx pending, waiting", code);
        WaitForSingleObjectEx(_server, INFINITE, FALSE);
        Log("ioctl 0x%lx done", code);
        return true;
    }
    return false;
}

bool ConsoleServer::ReadInput(uint64_t id, uint32_t offset, void* dst, uint32_t size)
{
    IoOperation op{ id, { dst, size, offset } };
    return Ioctl(IOCTL_READ_INPUT, &op, sizeof(op), nullptr, 0);
}

bool ConsoleServer::WriteOutput(uint64_t id, uint32_t offset, const void* src, uint32_t size)
{
    IoOperation op{ id, { src, size, offset } };
    return Ioctl(IOCTL_WRITE_OUTPUT, &op, sizeof(op), nullptr, 0);
}

void ConsoleServer::CompleteNow(uint64_t id, LONG status, ULONG_PTR info, const void* u, uint32_t uSize)
{
    IoComplete c{ id, status, info, { u, uSize, 0 } };
    Ioctl(IOCTL_COMPLETE_IO, &c, sizeof(c), nullptr, 0);
}

bool ConsoleServer::Start(const std::wstring& commandLine, const wchar_t* cwd, const std::wstring& env)
{
    wchar_t logPath[MAX_PATH];
    if (GetEnvironmentVariableW(L"FASTTERM_LOG", logPath, MAX_PATH))
        g_log = _wfopen(logPath, L"w");
    _server = NtOpen(L"\\Device\\ConDrv\\Server", GENERIC_ALL, nullptr, 0);
    if (!_server)
        return false;
    _inputEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE info = _inputEvent;  // CD_IO_SERVER_INFORMATION
    if (!Ioctl(IOCTL_SET_SERVER_INFORMATION, &info, sizeof(info), nullptr, 0))
        return false;
    _reference = NtOpen(L"\\Reference", GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, _server,
                        0x20 /* FILE_SYNCHRONOUS_IO_NONALERT */);
    if (!_reference)
        return false;

    // Only programs attached to this console are put in the job (AddClient): what they start
    // breaks away, so a GUI program opened from the tab is not tied to it.
    _job = CreateJobObjectW(nullptr, nullptr);
    if (_job)
    {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
        SetInformationJobObject(_job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
    }

    _outThread = CreateThread(nullptr, 0, [](void* p) -> DWORD {
        static_cast<ConsoleServer*>(p)->OutputLoop();
        return 0;
    }, this, 0, nullptr);
    _thread = CreateThread(nullptr, 0, [](void* p) -> DWORD {
        static_cast<ConsoleServer*>(p)->IoLoop();
        return 0;
    }, this, 0, nullptr);

    // Start the client attached to our server, the same way CreatePseudoConsole's HPCON does it.
    HANDLE sigRead = nullptr, sigWrite = nullptr;
    CreatePipe(&sigRead, &sigWrite, nullptr, 0);
    HANDLE me = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &me, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    PseudoConsoleHandles pc{ sigWrite, _reference, me };  // only read while creating the process
    void* hpc = &pc;

    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<uint8_t> attrs(size);
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size))
        return false;
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_PSEUDOCONSOLE, hpc, sizeof(hpc), nullptr,
                                   nullptr))
        return false;

    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;  // null std handles: the client uses the console's
    si.lpAttributeList = list;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = commandLine;
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE,
                                   EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT,
                                   env.empty() ? nullptr : const_cast<wchar_t*>(env.data()), cwd,
                                   &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(list);
    CloseHandle(sigRead);
    CloseHandle(sigWrite);
    CloseHandle(me);
    Log("CreateProcess ok=%d err=%lu", ok, ok ? 0 : GetLastError());
    if (!ok)
        return false;
    CloseHandle(pi.hThread);
    _clientProcess = pi.hProcess;
    return true;
}

std::vector<DWORD> ConsoleServer::ClientPids()
{
    std::lock_guard lock(_clientLock);
    std::vector<DWORD> pids;
    for (const auto& c : _clients)
        pids.push_back(c.pid);
    return pids;
}

void ConsoleServer::AddClient(DWORD pid)
{
    HANDLE h = OpenProcess(PROCESS_TERMINATE | PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
                           pid);
    if (h && _job)
        AssignProcessToJobObject(_job, h);
    std::lock_guard lock(_clientLock);
    _clients.push_back({ pid, h });
}

bool ConsoleServer::RemoveClient(DWORD pid)
{
    std::lock_guard lock(_clientLock);
    for (auto it = _clients.begin(); it != _clients.end(); ++it)
        if (it->pid == pid)
        {
            if (it->process)
                CloseHandle(it->process);
            _clients.erase(it);
            break;
        }
    return _clients.empty();
}

// A program that ended in the middle of a read (docker exec: its stdin thread) must not stay first in
// the queue: it would swallow the keys of the next reader.
void ConsoleServer::DropPending(DWORD pid)
{
    {
        std::lock_guard lock(_inputLock);
        bool text = false, textLeft = false;
        for (auto it = _pending.begin(); it != _pending.end();)
        {
            const bool mine = it->pid == pid;
            if (it->kind != 2)
                (mine ? text : textLeft) = true;
            it = mine ? _pending.erase(it) : it + 1;
        }
        if (text)
        {
            _cookedReady.clear();
            _cook.active = false;
            if (textLeft && (_inputMode & ENABLE_LINE_INPUT))
                for (const auto& p : _pending)
                    if (p.kind != 2)
                    {
                        CookedBegin(p);
                        break;
                    }
        }
    }
    ServePending();
}

bool ConsoleServer::Close(DWORD graceMs)
{
    auto gone = [&] {
        std::lock_guard lock(_clientLock);
        return _clients.empty();
    };
    auto waitGone = [&](DWORD ms) {
        const auto t0 = GetTickCount64();
        while (!gone() && GetTickCount64() - t0 < ms)
            Sleep(10);
    };
    if (!gone())
    {
        SendCtrl(CTRL_CLOSE_EVENT);
        waitGone(graceMs);
        // what did not leave by itself (and whatever it starts meanwhile)
        for (int pass = 0; pass < 5 && !gone(); ++pass)
        {
            {
                std::lock_guard lock(_clientLock);
                for (const auto& c : _clients)
                    if (c.process)
                        TerminateProcess(c.process, 0);
            }
            waitGone(300);
        }
    }
    return Stop();
}

bool ConsoleServer::Stop()
{
    _stop = true;
    if (_clientProcess)
    {
        TerminateProcess(_clientProcess, 0);
        CloseHandle(_clientProcess);
        _clientProcess = nullptr;
    }
    {
        std::lock_guard lock(_outLock);
        _outStop = true;  // first: the IO thread may be waiting for the queue
    }
    _outCv.notify_all();
    _outDone.notify_all();
    // The driver's READ_IO cannot be canceled: it fails by itself once nothing refers to this
    // console any more, neither our reference nor a program (how conhost ends too).
    if (_reference)
    {
        CloseHandle(_reference);
        _reference = nullptr;
    }
    for (HANDLE* t : { &_outThread, &_thread })
    {
        if (!*t)
            continue;
        if (WaitForSingleObject(*t, 3000) == WAIT_TIMEOUT)
            return false;  // a program we may not end (elevated) still holds the console
        CloseHandle(*t);
        *t = nullptr;
    }
    for (HANDLE* handle : { &_server, &_inputEvent })
        if (*handle)
        {
            CloseHandle(*handle);
            *handle = nullptr;
        }
    {
        std::lock_guard lock(_clientLock);
        for (const auto& c : _clients)
            if (c.process)
                CloseHandle(c.process);
        _clients.clear();
    }
    if (_job)
    {
        // a normal close already ended the console programs: leave alone any that detached
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK;
        SetInformationJobObject(_job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
        CloseHandle(_job);
        _job = nullptr;
    }
    return true;
}

// ---------------------------------------------------------------- output queue
// Program output is copied and the write answered at once; a second thread feeds
// it to the terminal. The program does not wait for our parser on every chunk.
void ConsoleServer::Emit(std::string&& bytes)
{
    if (bytes.empty())
        return;
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    std::unique_lock lock(_outLock);
    _outDone.wait(lock, [&] { return _outBytes < OUT_QUEUE_MAX || _outStop; });  // back pressure
    QueryPerformanceCounter(&t1);
    _qBlockedTicks.fetch_add(t1.QuadPart - t0.QuadPart, std::memory_order_relaxed);
    _outBytes += bytes.size();
    if (static_cast<long long>(_outBytes) > _qPeakBytes.load(std::memory_order_relaxed))
        _qPeakBytes.store(static_cast<long long>(_outBytes), std::memory_order_relaxed);
    _outQueue.push_back({ std::move(bytes), t1.QuadPart });
    lock.unlock();
    _outCv.notify_one();
}

void ConsoleServer::FlushOutput()
{
    std::unique_lock lock(_outLock);
    _outDone.wait(lock, [&] { return (_outQueue.empty() && !_outBusy) || _outStop; });
}

void ConsoleServer::OutputLoop()
{
    std::deque<OutChunk> batch;
    for (;;)
    {
        {
            std::unique_lock lock(_outLock);
            _outCv.wait(lock, [&] { return !_outQueue.empty() || _outStop; });
            if (_outStop)
                return;
            batch.swap(_outQueue);
            _outBusy = true;
        }
        size_t done = 0;
        for (auto& b : batch)
        {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            const long long wait = now.QuadPart - b.t;
            _qWaitTicks.fetch_add(wait, std::memory_order_relaxed);
            _qChunks.fetch_add(1, std::memory_order_relaxed);
            if (wait > _qWaitMax.load(std::memory_order_relaxed))
                _qWaitMax.store(wait, std::memory_order_relaxed);
            _host.Output(b.bytes.data(), b.bytes.size());
            done += b.bytes.size();
        }
        batch.clear();
        {
            std::lock_guard lock(_outLock);
            _outBytes -= done;
            _outBusy = !_outQueue.empty();
        }
        _outDone.notify_all();
    }
}

// ---------------------------------------------------------------- IO thread
void ConsoleServer::IoLoop()
{
    std::vector<uint8_t> msgBuf(MSG_SIZE);
    std::vector<uint8_t> data;
    bool haveReply = false;

    while (!_stop)
    {
        auto reply = reinterpret_cast<IoComplete*>(_reply);
        if (!Ioctl(IOCTL_READ_IO, haveReply ? reply : nullptr, haveReply ? sizeof(IoComplete) : 0, msgBuf.data(),
                   static_cast<DWORD>(msgBuf.size())))
        {
            Log("ReadIo failed err=%lu", GetLastError());
            break;
        }
        haveReply = false;

        IoDescriptor d;
        memcpy(&d, msgBuf.data(), sizeof(d));
        Log("msg fn=%u obj=%llu in=%u out=%u api=0x%08x", d.Function, d.Object, d.InputSize, d.OutputSize,
            d.Function == IO_USER_DEFINED ? Get<uint32_t>(msgBuf.data(), 40) : 0);
        LONG status = STATUS_OK;
        ULONG_PTR info = 0;
        const void* writeData = nullptr;
        uint32_t writeSize = 0;
        bool answer = true;

        switch (d.Function)
        {
        case IO_CONNECT:
            AddClient(static_cast<DWORD>(d.Process));
            // the "process" value comes back in every later message from this client: use its pid
            Put<uint64_t>(_connInfo, 0, d.Process);
            Put<uint64_t>(_connInfo, 8, 2);   // input object
            Put<uint64_t>(_connInfo, 16, 3);  // output object
            _objects[2] = true;
            _objects[3] = false;
            // like conhost: complete the connection explicitly
            CompleteNow(d.Identifier, STATUS_OK, sizeof(_connInfo), _connInfo, sizeof(_connInfo));
            answer = false;
            break;
        case IO_DISCONNECT:
        {
            DropPending(static_cast<DWORD>(d.Process));
            if (RemoveClient(static_cast<DWORD>(d.Process)))
            {
                FlushOutput();
                _host.ClientsGone();
            }
            break;
        }
        case IO_CREATE_OBJECT:
        {
            const auto type = Get<uint32_t>(msgBuf.data(), 40);
            const auto access = Get<uint32_t>(msgBuf.data(), 48);
            const bool isInput = type == 1 || (type == 4 && (access & (GENERIC_READ | GENERIC_WRITE)) == GENERIC_READ);
            const auto id = ++_nextObject;
            _objects[id] = isInput;
            info = id;
            break;
        }
        case IO_CLOSE_OBJECT:
            if (d.Object > 3)
                _objects.erase(d.Object);
            break;
        case IO_RAW_WRITE:
        {
            std::string bytes(d.InputSize, '\0');
            if (d.InputSize && ReadInput(d.Identifier, 0, bytes.data(), d.InputSize))
            {
                if (_outputCP == CP_UTF8)
                    Emit(std::move(bytes));
                else
                {
                    const auto w = FromCP(_outputCP, bytes.data(), bytes.size());
                    Emit(ToUtf8(w.data(), w.size()));
                }
            }
            info = d.InputSize;
            break;
        }
        case IO_RAW_READ:
        {
            Pending p;
            p.id = d.Identifier;
            p.pid = static_cast<DWORD>(d.Process);
            p.kind = 1;
            p.outSize = d.OutputSize;
            std::lock_guard lock(_inputLock);
            if (_inputMode & ENABLE_LINE_INPUT)
                CookedBegin(p);
            if (!TryServe(p))
                _pending.push_back(std::move(p));
            answer = false;
            break;
        }
        case IO_RAW_FLUSH:
        {
            std::lock_guard lock(_inputLock);
            _records.clear();
            ResetEvent(_inputEvent);
            break;
        }
        case IO_USER_DEFINED:
        {
            uint32_t uSize = 0;
            answer = UserDefined(d.Identifier, static_cast<DWORD>(d.Process), d.Object, d.InputSize, d.OutputSize,
                                 msgBuf.data(), status, info, uSize);
            if (answer)
            {
                _replyU.assign(msgBuf.data() + 48, msgBuf.data() + 48 + uSize);
                writeData = _replyU.data();
                writeSize = uSize;
            }
            break;
        }
        default:
            status = STATUS_FAIL;
        }

        if (answer)
        {
            // TODO: passing the reply in the next ReadIo (as conhost does) stalls the client here;
            // completing explicitly works. Find out why, it saves one driver call per message.
            CompleteNow(d.Identifier, status, info, writeData, writeSize);
        }
    }
}

bool ConsoleServer::UserDefined(uint64_t id, DWORD pid, uint64_t object, uint32_t inSize, uint32_t outSize, uint8_t* msg,
                                LONG& status, ULONG_PTR& info, uint32_t& uSize)
{
    const auto api = Get<uint32_t>(msg, 40);
    uSize = std::min<uint32_t>(Get<uint32_t>(msg, 44), 1024);
    uint8_t* u = msg + 48;
    const uint32_t readOffset = uSize + 8;  // client's extra input data starts after header + descriptor
    const uint32_t writeOffset = uSize;     // our extra output data goes after the descriptor
    const auto inExtra = inSize > readOffset ? inSize - readOffset : 0;
    const auto outExtra = outSize > writeOffset ? outSize - writeOffset : 0;
    const auto it = _objects.find(object);
    const bool isInput = it != _objects.end() && it->second;

    switch (api)
    {
    case ApiGetCP:
        Put<uint32_t>(u, 0, u[4] ? _outputCP : _inputCP);
        break;
    case ApiGetMode:
        Put<uint32_t>(u, 0, isInput ? _inputMode : _outputMode);
        break;
    case ApiSetMode:
        if (isInput)
            _inputMode = Get<uint32_t>(u, 0);
        else
            _outputMode = Get<uint32_t>(u, 0);
        break;
    case ApiGetNumberOfInputEvents:
    {
        if (!isInput)
        {
            status = STATUS_BAD_HANDLE;  // Python's stdio init relies on this failing for outputs
            break;
        }
        std::lock_guard lock(_inputLock);
        Put<uint32_t>(u, 0, static_cast<uint32_t>(_records.size()));
        break;
    }
    case ApiGetConsoleInput:
    case ApiReadConsole:
    {
        Pending p;
        p.id = id;
        p.pid = pid;
        p.writeOffset = writeOffset;
        p.outSize = outExtra;
        if (api == ApiGetConsoleInput)
        {
            const auto flags = Get<uint16_t>(u, 4);
            p.kind = 2;
            p.peek = flags & 1;
            p.unicode = u[6];
            Put<uint32_t>(u, 0, 0);
            p.u.assign(u, u + uSize);
            std::lock_guard lock(_inputLock);
            if (TryServe(p))
                return false;  // already completed
            if (flags & 2)     // CONSOLE_READ_NOWAIT
                return true;   // 0 records
            _pending.push_back(std::move(p));
            return false;
        }
        p.kind = 0;
        p.unicode = u[0];
        p.wakeMask = Get<uint32_t>(u, 8);
        {
            const uint32_t exeBytes = Get<uint16_t>(u, 2) * 2u;
            const uint32_t initBytes = p.unicode ? Get<uint32_t>(u, 4) : 0;
            // 64-bit sum: a client sending initBytes near 4 GB wrapped the 32-bit sum past the check
            const uint64_t total = uint64_t(exeBytes) + initBytes;
            if (total && total <= inExtra)
            {
                std::vector<uint8_t> in(static_cast<size_t>(total));
                ReadInput(id, readOffset, in.data(), static_cast<uint32_t>(in.size()));
                p.exe.assign(reinterpret_cast<wchar_t*>(in.data()), exeBytes / 2);
                p.initial.assign(reinterpret_cast<wchar_t*>(in.data() + exeBytes), initBytes / 2);
            }
        }
        Put<uint32_t>(u, 16, 0);
        p.u.assign(u, u + uSize);
        std::lock_guard lock(_inputLock);
        if (_inputMode & ENABLE_LINE_INPUT)
            CookedBegin(p);
        if (!TryServe(p))
            _pending.push_back(std::move(p));
        return false;
    }
    case ApiWriteConsole:
    {
        std::vector<uint8_t> data(inExtra);
        if (inExtra)
            ReadInput(id, readOffset, data.data(), inExtra);
        if (u[4])  // Unicode
        {
            std::wstring w;
            if (_pendingHigh)
                w.push_back(_pendingHigh), _pendingHigh = 0;
            w.append(reinterpret_cast<wchar_t*>(data.data()), inExtra / 2);
            if (!w.empty() && IS_HIGH_SURROGATE(w.back()))
                _pendingHigh = w.back(), w.pop_back();
            Emit(ToUtf8(w.data(), w.size()));
        }
        else if (_outputCP == CP_UTF8)
            Emit(std::string(reinterpret_cast<char*>(data.data()), data.size()));
        else
        {
            const auto w = FromCP(_outputCP, reinterpret_cast<char*>(data.data()), data.size());
            Emit(ToUtf8(w.data(), w.size()));
        }
        Put<uint32_t>(u, 0, inExtra);
        info = inExtra;
        break;
    }
    case ApiGetLangId:
        Put<uint16_t>(u, 0, 0x0409);
        break;
    case ApiSetCP:
        (u[4] ? _outputCP : _inputCP) = Get<uint32_t>(u, 0);
        break;
    case ApiGetCursorInfo:
        Put<uint32_t>(u, 0, 25);
        u[4] = 1;
        break;
    case ApiGetScreenBufferInfo:
        FlushOutput();
    {
        int cols = 0, rows = 0, cx = 0, cy = 0;
        _host.GetSize(cols, rows);
        _host.GetCursor(cx, cy);
        Put<int16_t>(u, 0, cols), Put<int16_t>(u, 2, rows);  // Size
        Put<int16_t>(u, 4, cx), Put<int16_t>(u, 6, cy);      // CursorPosition
        Put<int16_t>(u, 8, 0), Put<int16_t>(u, 10, 0);       // ScrollPosition
        Put<uint16_t>(u, 12, _host.Term().LegacyAttributes());  // Attributes
        Put<int16_t>(u, 14, cols), Put<int16_t>(u, 16, rows);  // CurrentWindowSize
        Put<int16_t>(u, 18, cols), Put<int16_t>(u, 20, rows);  // MaximumWindowSize
        static const COLORREF table[16] = { 0x0C0C0C, 0xDA3700, 0x0EA113, 0xDD963A, 0x1F0FC5, 0x981788, 0x009CC1,
                                            0xCCCCCC, 0x767676, 0xFF783B, 0x0CC616, 0xD6D661, 0x5648E7, 0x9E00B4,
                                            0xA5F1F9, 0xF2F2F2 };
        if (uSize >= 28 + sizeof(table))
            memcpy(u + 28, table, sizeof(table));
        break;
    }
    case ApiSetCursorPosition:
        FlushOutput();
        _host.SetCursor(Get<int16_t>(u, 0), Get<int16_t>(u, 2));
        break;
    case ApiGetLargestWindowSize:
    {
        int cols = 0, rows = 0;
        _host.GetSize(cols, rows);
        Put<int16_t>(u, 0, cols), Put<int16_t>(u, 2, rows);
        break;
    }
    case ApiFlushInputBuffer:
    {
        std::lock_guard lock(_inputLock);
        _records.clear();
        ResetEvent(_inputEvent);
        break;
    }
    case ApiWriteConsoleInput:
    {
        const auto n = inExtra / sizeof(INPUT_RECORD);
        std::vector<INPUT_RECORD> recs(n);
        if (n)
            ReadInput(id, readOffset, recs.data(), static_cast<uint32_t>(n * sizeof(INPUT_RECORD)));
        {
            std::lock_guard lock(_inputLock);
            for (auto& r : recs)
                _records.push_back(r);
            if (!_records.empty())
                SetEvent(_inputEvent);
        }
        ServePending();
        Put<uint32_t>(u, 0, static_cast<uint32_t>(n));
        break;
    }
    case ApiFillConsoleOutput:
    {
        FlushOutput();
        const auto type = Get<uint32_t>(u, 4);
        const auto element = Get<uint16_t>(u, 8);
        wchar_t ch = static_cast<wchar_t>(element);
        if (type == 1)  // CONSOLE_ASCII: a byte in the output code page
        {
            const char b = static_cast<char>(element & 0xFF);
            MultiByteToWideChar(_outputCP == CP_UTF8 ? 1252 : _outputCP, 0, &b, 1, &ch, 1);
        }
        const int n = _host.Term().FillCells(Get<int16_t>(u, 0), Get<int16_t>(u, 2), Get<uint32_t>(u, 12),
                                             type == 3 ? 2 : 1, ch, element);
        Put<uint32_t>(u, 12, static_cast<uint32_t>(n));
        break;
    }
    case ApiSetTextAttribute:
        FlushOutput();
        _host.Term().SetLegacyAttributes(Get<uint16_t>(u, 0));
        break;
    case ApiScrollScreenBuffer:
    {
        FlushOutput();
        const wchar_t fillCh = u[17] ? static_cast<wchar_t>(Get<uint16_t>(u, 22)) : static_cast<wchar_t>(u[22]);
        _host.Term().ScrollRect(Get<int16_t>(u, 0), Get<int16_t>(u, 2), Get<int16_t>(u, 4), Get<int16_t>(u, 6),
                                u[16] != 0, Get<int16_t>(u, 8), Get<int16_t>(u, 10), Get<int16_t>(u, 12),
                                Get<int16_t>(u, 14), Get<int16_t>(u, 18), Get<int16_t>(u, 20), fillCh,
                                Get<uint16_t>(u, 24));
        break;
    }
    case ApiWriteConsoleOutput:
    {
        FlushOutput();
        const int l = Get<int16_t>(u, 0), tp = Get<int16_t>(u, 2), r = Get<int16_t>(u, 4), b = Get<int16_t>(u, 6);
        const int w = r - l + 1, hgt = b - tp + 1;
        // 64-bit: w * hgt * 4 overflowed int for a 65536 x 65536 rectangle (huge allocation, crash)
        if (w <= 0 || hgt <= 0 || uint64_t(w) * hgt * 4 > inExtra)
        {
            status = STATUS_BAD_PARAMETER;
            break;
        }
        std::vector<uint16_t> pairs(static_cast<size_t>(w) * hgt * 2);
        ReadInput(id, readOffset, pairs.data(), static_cast<uint32_t>(pairs.size() * 2));
        if (!u[8])  // ANSI CHAR_INFO: the char is the low byte
            for (size_t i = 0; i < pairs.size(); i += 2)
                pairs[i] &= 0xFF;
        int outR = r, outB = b;
        _host.Term().WriteRect(l, tp, r, b, pairs.data(), w, outR, outB);
        Put<int16_t>(u, 4, static_cast<int16_t>(outR));
        Put<int16_t>(u, 6, static_cast<int16_t>(outB));
        break;
    }
    case ApiReadConsoleOutput:
    {
        FlushOutput();
        const int l = Get<int16_t>(u, 0), tp = Get<int16_t>(u, 2), r = Get<int16_t>(u, 4), b = Get<int16_t>(u, 6);
        const int w = r - l + 1, hgt = b - tp + 1;
        // 64-bit: w * hgt * 4 overflowed int for a 65536 x 65536 rectangle (huge allocation, crash)
        if (w <= 0 || hgt <= 0 || uint64_t(w) * hgt * 4 > outExtra)
        {
            status = STATUS_BAD_PARAMETER;
            break;
        }
        std::vector<uint16_t> pairs(static_cast<size_t>(w) * hgt * 2);
        int outR = r, outB = b;
        _host.Term().ReadRect(l, tp, r, b, pairs.data(), outR, outB);
        if (!u[8])
            for (size_t i = 0; i < pairs.size(); i += 2)
                if (pairs[i] > 0x7F)
                    pairs[i] = '?';
        const auto bytes = static_cast<uint32_t>(pairs.size() * 2);
        WriteOutput(id, writeOffset, pairs.data(), bytes);
        Put<int16_t>(u, 4, static_cast<int16_t>(outR));
        Put<int16_t>(u, 6, static_cast<int16_t>(outB));
        info = bytes;
        break;
    }
    case ApiWriteConsoleOutputString:
    {
        FlushOutput();
        const auto type = Get<uint32_t>(u, 4);
        std::vector<uint8_t> data(inExtra);
        if (inExtra)
            ReadInput(id, readOffset, data.data(), inExtra);
        int n = 0;
        if (type == 3)
            n = _host.Term().WriteRun(Get<int16_t>(u, 0), Get<int16_t>(u, 2), 2, nullptr,
                                      reinterpret_cast<uint16_t*>(data.data()), static_cast<int>(inExtra / 2));
        else
        {
            std::wstring w = type == 1 ? FromCP(_outputCP, reinterpret_cast<char*>(data.data()), data.size())
                                       : std::wstring(reinterpret_cast<wchar_t*>(data.data()), inExtra / 2);
            n = _host.Term().WriteRun(Get<int16_t>(u, 0), Get<int16_t>(u, 2), 1, w.data(), nullptr,
                                      static_cast<int>(w.size()));
        }
        Put<uint32_t>(u, 8, static_cast<uint32_t>(n));
        break;
    }
    case ApiReadConsoleOutputString:
    {
        FlushOutput();
        const auto type = Get<uint32_t>(u, 4);
        const int x = Get<int16_t>(u, 0), y = Get<int16_t>(u, 2);
        uint32_t bytes = 0;
        int n = 0;
        if (type == 3)
        {
            std::vector<uint16_t> attrs(outExtra / 2);
            n = _host.Term().ReadRun(x, y, 2, nullptr, attrs.data(), static_cast<int>(attrs.size()));
            bytes = n * 2;
            if (bytes)
                WriteOutput(id, writeOffset, attrs.data(), bytes);
        }
        else
        {
            std::vector<wchar_t> chars(type == 1 ? outExtra : outExtra / 2);
            n = _host.Term().ReadRun(x, y, 1, chars.data(), nullptr, static_cast<int>(chars.size()));
            if (type == 1)
            {
                std::string a(n, '?');
                for (int i = 0; i < n; ++i)
                    if (chars[i] < 0x80)
                        a[i] = static_cast<char>(chars[i]);
                bytes = n;
                if (bytes)
                    WriteOutput(id, writeOffset, a.data(), bytes);
            }
            else
            {
                bytes = n * 2;
                if (bytes)
                    WriteOutput(id, writeOffset, chars.data(), bytes);
            }
        }
        Put<uint32_t>(u, 8, static_cast<uint32_t>(n));
        info = bytes;
        break;
    }
    case ApiGetTitle:
        FlushOutput();
    {
        const auto title = _host.GetTitle();
        const bool unicode = u[4];
        std::string bytes;
        if (unicode)
            bytes.assign(reinterpret_cast<const char*>(title.data()), title.size() * 2);
        else
            bytes = ToUtf8(title.data(), title.size());
        const auto n = std::min<size_t>(bytes.size(), outExtra);
        if (n)
            WriteOutput(id, writeOffset, bytes.data(), static_cast<uint32_t>(n));
        Put<uint32_t>(u, 0, static_cast<uint32_t>(unicode ? title.size() : bytes.size()));
        info = n;
        break;
    }
    case ApiSetTitle:
        FlushOutput();
    {
        std::vector<uint8_t> data(inExtra);
        if (inExtra)
            ReadInput(id, readOffset, data.data(), inExtra);
        if (u[0])
            _host.SetTitle(std::wstring(reinterpret_cast<wchar_t*>(data.data()), inExtra / 2));
        else
            _host.SetTitle(FromCP(CP_UTF8, reinterpret_cast<char*>(data.data()), data.size()));
        break;
    }
    case L3_GetConsoleWindow:
        Put<uint64_t>(u, 0, reinterpret_cast<uint64_t>(_host.Window()));
        break;
    case L3_GetConsoleProcessList:
    {
        const auto pids = ClientPids();
        const auto n = std::min<size_t>(pids.size(), outExtra / sizeof(DWORD));
        if (n)
            WriteOutput(id, writeOffset, pids.data(), static_cast<uint32_t>(n * sizeof(DWORD)));
        Put<uint32_t>(u, 0, static_cast<uint32_t>(pids.size()));
        info = n * sizeof(DWORD);
        break;
    }
    case L3_GetAlias:
        status = STATUS_FAIL;  // no aliases defined
        break;
    case L3_GetAliasesLength:
    case L3_GetAliasExesLength:
    case L3_GetCommandHistoryLength:
        Put<uint32_t>(u, 0, 0);
        break;
    default:
        // Everything else (fonts, palette, cursor shape, window info, legacy cell reads/writes, ...)
        // is accepted and ignored for now.
        break;
    }
    return true;
}

// ---------------------------------------------------------------- input
bool ConsoleServer::TryServe(Pending& p)
{
    if (p.kind == 2)  // ReadConsoleInput / PeekConsoleInput
    {
        if (_records.empty())
            return false;
        const size_t n = std::min<size_t>(_records.size(), p.outSize / sizeof(INPUT_RECORD));
        if (!n)
            return false;
        std::vector<INPUT_RECORD> out(_records.begin(), _records.begin() + n);
        if (!p.peek)
        {
            _records.erase(_records.begin(), _records.begin() + n);
            if (_records.empty())
                ResetEvent(_inputEvent);
        }
        const auto bytes = static_cast<uint32_t>(n * sizeof(INPUT_RECORD));
        WriteOutput(p.id, p.writeOffset, out.data(), bytes);
        Put<uint32_t>(p.u.data(), 0, static_cast<uint32_t>(n));
        CompleteNow(p.id, STATUS_OK, bytes, p.u.data(), static_cast<uint32_t>(p.u.size()));
        return true;
    }

    // ReadConsole / ReadFile: text
    std::wstring text;
    const bool line = _inputMode & ENABLE_LINE_INPUT;
    if (line)
    {
        if (_cookedReady.empty() && !_cook.active)
            CookedBegin(p);
        while (!_records.empty() && _cookedReady.empty())
        {
            const auto r = _records.front();
            _records.pop_front();
            if (r.EventType != KEY_EVENT || !r.Event.KeyEvent.bKeyDown)
                continue;
            for (WORD rep = 0; rep < std::max<WORD>(1, r.Event.KeyEvent.wRepeatCount); ++rep)
                if (CookedKey(r.Event.KeyEvent))
                    break;
        }
        if (_records.empty())
            ResetEvent(_inputEvent);
        if (_cookedReady.empty())
            return false;
        text.swap(_cookedReady);
        if (p.kind == 0)
            Put<uint32_t>(p.u.data(), 12, _cook.ctrlState);  // ControlKeyState (cmd: Shift+Tab goes back)
        _cook.active = false;
    }
    else
    {
        while (!_records.empty())
        {
            const auto r = _records.front();
            _records.pop_front();
            // a record without key nor character is a NUL typed in VT (Ctrl+Space)
            if (r.EventType == KEY_EVENT && r.Event.KeyEvent.bKeyDown &&
                (r.Event.KeyEvent.uChar.UnicodeChar || (!r.Event.KeyEvent.wVirtualKeyCode && !r.Event.KeyEvent.wVirtualScanCode)))
                text.append(std::max<WORD>(1, r.Event.KeyEvent.wRepeatCount), r.Event.KeyEvent.uChar.UnicodeChar);
        }
        if (!p.unicode && !text.empty() && IS_HIGH_SURROGATE(text.back()))
        {
            INPUT_RECORD r{};
            r.EventType = KEY_EVENT;
            r.Event.KeyEvent.bKeyDown = TRUE;
            r.Event.KeyEvent.wRepeatCount = 1;
            r.Event.KeyEvent.uChar.UnicodeChar = text.back();
            _records.push_front(r);
            text.pop_back();
        }
        if (_records.empty())
            ResetEvent(_inputEvent);
        if (text.empty())
            return false;
    }

    std::string bytes = p.unicode ? std::string(reinterpret_cast<const char*>(text.data()), text.size() * 2)
                                  : ToUtf8(text.data(), text.size());
    if (bytes.size() > p.outSize)  // keep what does not fit for the next read
    {
        size_t keepChars = 0;
        if (p.unicode)
        {
            keepChars = (bytes.size() - p.outSize + 1) / 2;
            bytes.resize((text.size() - keepChars) * 2);
        }
        else
        {
            while (keepChars < text.size() && ToUtf8(text.data(), text.size() - keepChars).size() > p.outSize)
                ++keepChars;
            bytes = ToUtf8(text.data(), text.size() - keepChars);
        }
        const auto rest = text.substr(text.size() - keepChars);
        if (line)
            _cookedReady = rest;
        else
            for (auto it = rest.rbegin(); it != rest.rend(); ++it)
            {
                INPUT_RECORD r{};
                r.EventType = KEY_EVENT;
                r.Event.KeyEvent.bKeyDown = TRUE;
                r.Event.KeyEvent.wRepeatCount = 1;
                r.Event.KeyEvent.uChar.UnicodeChar = *it;
                _records.push_front(r);
            }
    }
    const auto n = static_cast<uint32_t>(bytes.size());
    if (n)
        WriteOutput(p.id, p.writeOffset, bytes.data(), n);
    if (p.kind == 0)
    {
        Put<uint32_t>(p.u.data(), 16, n);  // NumBytes
        CompleteNow(p.id, STATUS_OK, n, p.u.data(), static_cast<uint32_t>(p.u.size()));
    }
    else
        CompleteNow(p.id, STATUS_OK, n, nullptr, 0);
    return true;
}

void ConsoleServer::ServePending()
{
    std::lock_guard lock(_inputLock);
    while (!_pending.empty() && TryServe(_pending.front()))
        _pending.pop_front();
}

void ConsoleServer::CookedEcho(const std::wstring& s)
{
    Emit(ToUtf8(s.data(), s.size()));
}

void ConsoleServer::PushKey(const KEY_EVENT_RECORD& key)
{
    {
        std::lock_guard lock(_inputLock);
        INPUT_RECORD r{};
        r.EventType = KEY_EVENT;
        r.Event.KeyEvent = key;
        _records.push_back(r);
        SetEvent(_inputEvent);
    }
    ServePending();
}

void ConsoleServer::PushText(const std::wstring& text)
{
    {
        std::lock_guard lock(_inputLock);
        for (const auto ch : text)
        {
            INPUT_RECORD r{};
            r.EventType = KEY_EVENT;
            r.Event.KeyEvent.bKeyDown = TRUE;
            r.Event.KeyEvent.wRepeatCount = 1;
            r.Event.KeyEvent.uChar.UnicodeChar = ch;
            _records.push_back(r);
            r.Event.KeyEvent.bKeyDown = FALSE;
            _records.push_back(r);
        }
        if (!_records.empty())
            SetEvent(_inputEvent);
    }
    ServePending();
}

void ConsoleServer::PushMouse(const MOUSE_EVENT_RECORD& m)
{
    {
        std::lock_guard lock(_inputLock);
        INPUT_RECORD r{};
        r.EventType = MOUSE_EVENT;
        r.Event.MouseEvent = m;
        _records.push_back(r);
        SetEvent(_inputEvent);
    }
    ServePending();
}

void ConsoleServer::PushResize(int cols, int rows)
{
    if (!(_inputMode & ENABLE_WINDOW_INPUT))
        return;
    {
        std::lock_guard lock(_inputLock);
        INPUT_RECORD r{};
        r.EventType = WINDOW_BUFFER_SIZE_EVENT;
        r.Event.WindowBufferSizeEvent.dwSize = { static_cast<SHORT>(cols), static_cast<SHORT>(rows) };
        _records.push_back(r);
        SetEvent(_inputEvent);
    }
    ServePending();
}

// Ctrl+C / Ctrl+Break: what the system does for conhost (csrss starts kernelbase!CtrlRoutine in
// every process of the console). kernelbase is mapped at the same address in all processes.
void ConsoleServer::SendCtrl(DWORD event)
{
    static const auto routine = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CtrlRoutine"));
    if (!routine)
        return;
    if (event != CTRL_CLOSE_EVENT)
    {
        std::lock_guard lock(_inputLock);
        _records.clear();
        _cookedLine.clear();
        ResetEvent(_inputEvent);
    }
    if (event != CTRL_CLOSE_EVENT)
    {
        std::lock_guard lock(_inputLock);
        if (_cook.active)
        {
            for (auto it = _pending.begin(); it != _pending.end(); ++it)
                if (it->kind != 2)
                {
                    if (it->kind == 0)
                        CompleteNow(it->id, 0x101 /* STATUS_ALERTED */, 0, it->u.data(),
                                    static_cast<uint32_t>(it->u.size()));
                    else
                        CompleteNow(it->id, 0x101, 0, nullptr, 0);
                    _pending.erase(it);
                    break;
                }
            _cook.active = false;
            _cookedReady.clear();
        }
    }
    for (const DWORD pid : ClientPids())
    {
        HANDLE h = OpenProcess(PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION | PROCESS_VM_OPERATION |
                                   PROCESS_VM_WRITE | PROCESS_VM_READ,
                               FALSE, pid);
        if (!h)
            continue;
        USHORT machine = 0, native = 0;
        if (event == CTRL_CLOSE_EVENT && IsWow64Process2(h, &machine, &native) && machine != IMAGE_FILE_MACHINE_UNKNOWN)
        {
            CloseHandle(h);  // 32 bits: our 64-bit CtrlRoutine address means nothing there
            continue;
        }
        HANDLE t = CreateRemoteThread(h, nullptr, 0, routine, reinterpret_cast<void*>(static_cast<uintptr_t>(event)), 0,
                                      nullptr);
        if (t)
            CloseHandle(t);
        CloseHandle(h);
    }
}

// ---------------------------------------------------------------- line editor (cooked reads)
// Same behavior as conhost's for what cmd and friends rely on: insert / overwrite,
// cursor keys, Home / End / Delete / Backspace, Esc clears, per-program history on
// Up / Down, wakeup characters (cmd's Tab completion) and initial data.

int ConsoleServer::CellWidth(wchar_t c, int col, int cols) const
{
    if (c == L'\t')
        return 8 - (col % 8);
    if (c < L' ')
        return 2;  // shown as ^X
    (void)cols;
    return 1;
}

void ConsoleServer::CookedBegin(const Pending& p)
{
    FlushOutput();  // where the cursor is depends on everything written so far
    _cook = Cooked{};
    _cook.active = true;
    _cook.wakeMask = p.wakeMask;
    _cook.exe = p.exe;
    _cook.line = p.initial;
    _cook.cursor = _cook.line.size();
    int cx = 0, cy = 0, cols = 1, rows = 1;
    _host.GetCursor(cx, cy);
    _host.GetSize(cols, rows);
    // initial data was already printed by the client: the line started that many cells back
    int initialCells = 0;
    for (size_t i = 0; i < _cook.line.size();)
    {
        int w = CellWidth(_cook.line[i], 0, cols);
        if (_cook.line[i] >= L' ')
            i = NextCluster(_cook.line, i, w);
        else
            ++i;
        initialCells += w;
    }
    int pos = cy * cols + cx - initialCells;
    if (pos < 0)
        pos = 0;
    _cook.startX = pos % cols;
    _cook.startY = pos / cols;
    _cook.shown = initialCells;
}

void ConsoleServer::CookedRedraw()
{
    if (!(_inputMode & ENABLE_ECHO_INPUT))
        return;
    int cols = 1, rows = 1;
    _host.GetSize(cols, rows);
    std::wstring out;
    int acc = 0, cursorCells = -1;
    for (size_t i = 0; i < _cook.line.size();)
    {
        const wchar_t c = _cook.line[i];
        const int col = (_cook.startX + acc) % cols;
        size_t next = i + 1;
        int w = CellWidth(c, col, cols);
        if (c == L'\t')
            out.append(w, L' ');
        else if (c < L' ')
            out += L'^', out += static_cast<wchar_t>(c + 64);
        else
        {
            next = NextCluster(_cook.line, i, w);
            out.append(_cook.line, i, next - i);
            if (w == 2 && col == cols - 1)
                ++acc;  // does not fit in the last column: it goes to the next row
        }
        if (cursorCells < 0 && _cook.cursor < next)
            cursorCells = acc;
        acc += w;
        i = next;
    }
    if (cursorCells < 0)
        cursorCells = acc;
    const int total = acc;
    if (_cook.shown > total)
        out.append(_cook.shown - total, L' ');  // blank what the longer line left behind
    const int emitted = std::max(total, _cook.shown);
    const int writeX = _cook.startX, writeY = std::max(0, _cook.startY);
    // the line may have scrolled the screen: the start moves up with it
    if (emitted > 0)
    {
        const int lastRow = writeY + (writeX + emitted - 1) / cols;
        if (lastRow >= rows)
            _cook.startY = writeY - (lastRow - rows + 1);
    }
    _cook.shown = total;
    const int pos = _cook.startX + cursorCells;
    const int cy = std::clamp(_cook.startY + pos / cols, 0, rows - 1), cx = pos % cols;
    std::wstring seq = L"\x1b[" + std::to_wstring(writeY + 1) + L";" + std::to_wstring(writeX + 1) + L"H" + out +
                       L"\x1b[" + std::to_wstring(cy + 1) + L";" + std::to_wstring(cx + 1) + L"H";
    Emit(ToUtf8(seq.data(), seq.size()));
}

bool ConsoleServer::CookedKey(const KEY_EVENT_RECORD& k)
{
    auto& c = _cook;
    if (!c.active)
        return false;
    const wchar_t ch = k.uChar.UnicodeChar;
    const bool ctrl = k.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED);
    auto& hist = _history[c.exe];
    auto isWord = [](wchar_t x) { return x != L' ' && x != L'\t'; };

    // wakeup characters end the read right away (cmd: Tab completion)
    if (ch && ch < L' ' && c.wakeMask && (c.wakeMask & (1u << ch)))
    {
        c.line.erase(c.cursor);  // the tail goes, like conhost
        CookedRedraw();
        _cookedReady = c.line + ch;
        c.ctrlState = k.dwControlKeyState;
        return true;
    }
    switch (ch)
    {
    case L'\r':
    {
        c.cursor = c.line.size();
        CookedRedraw();
        if (_inputMode & ENABLE_ECHO_INPUT)
            Emit("\r\n");
        if (!c.line.empty() && (hist.empty() || hist.back() != c.line))
            hist.push_back(c.line);
        if (hist.size() > 50)
            hist.erase(hist.begin());
        _cookedReady = c.line + L"\r\n";
        c.ctrlState = k.dwControlKeyState;
        return true;
    }
    case L'\b':
        if (c.cursor > 0)
        {
            size_t from = PrevCluster(c.line, c.cursor);
            if (ctrl)  // Ctrl+Backspace: previous word
            {
                while (from > 0 && !isWord(c.line[from]))
                    --from;
                while (from > 0 && isWord(c.line[from - 1]))
                    --from;
            }
            c.line.erase(from, c.cursor - from);
            c.cursor = from;
            CookedRedraw();
        }
        return false;
    case 0x1B:  // Esc: clear the line
        c.line.clear();
        c.cursor = 0;
        c.histPos = -1;
        CookedRedraw();
        return false;
    case 0:
        break;  // keys without a character, below
    default:
        if (ch == 0x7F)
            return false;
        if (c.insert || c.cursor >= c.line.size())
            c.line.insert(c.cursor, 1, ch);
        else
            c.line[c.cursor] = ch;
        ++c.cursor;
        if (!IS_HIGH_SURROGATE(ch))  // the other half comes next
            CookedRedraw();
        return false;
    }

    switch (k.wVirtualKeyCode)
    {
    case VK_LEFT:
        if (c.cursor > 0)
        {
            c.cursor = PrevCluster(c.line, c.cursor);
            if (ctrl)
            {
                while (c.cursor > 0 && !isWord(c.line[c.cursor]))
                    --c.cursor;
                while (c.cursor > 0 && isWord(c.line[c.cursor - 1]))
                    --c.cursor;
            }
        }
        break;
    case VK_RIGHT:
        if (c.cursor < c.line.size())
        {
            int cells;
            c.cursor = NextCluster(c.line, c.cursor, cells);
            if (ctrl)
            {
                while (c.cursor < c.line.size() && isWord(c.line[c.cursor]))
                    ++c.cursor;
                while (c.cursor < c.line.size() && !isWord(c.line[c.cursor]))
                    ++c.cursor;
            }
        }
        break;
    case VK_HOME:
        if (ctrl)
            c.line.erase(0, c.cursor);  // Ctrl+Home: delete to the start
        c.cursor = 0;
        break;
    case VK_END:
        if (ctrl)
            c.line.erase(c.cursor);  // Ctrl+End: delete to the end
        c.cursor = c.line.size();
        break;
    case VK_DELETE:
        if (c.cursor < c.line.size())
        {
            int cells;
            c.line.erase(c.cursor, NextCluster(c.line, c.cursor, cells) - c.cursor);
        }
        break;
    case VK_INSERT:
        c.insert = !c.insert;
        return false;
    case VK_UP:
    case VK_DOWN:
    case VK_PRIOR:
    case VK_NEXT:
    {
        if (hist.empty())
            return false;
        int n = static_cast<int>(hist.size());
        int pos = c.histPos;
        if (k.wVirtualKeyCode == VK_PRIOR)
            pos = 0;
        else if (k.wVirtualKeyCode == VK_NEXT)
            pos = n - 1;
        else if (k.wVirtualKeyCode == VK_UP)
            pos = pos < 0 ? n - 1 : std::max(0, pos - 1);
        else
            pos = pos < 0 ? n - 1 : std::min(n - 1, pos + 1);
        c.histPos = pos;
        c.line = hist[pos];
        c.cursor = c.line.size();
        break;
    }
    default:
        return false;
    }
    CookedRedraw();
    return false;
}
