// Console server: our process answers the console driver (\Device\ConDrv) itself.
// No conhost, no ConPTY. Protocol from Microsoft's terminal repo (MIT):
// dep/Console/condrv.h, src/server/*.cpp
#pragma once
#include <windows.h>

#include <atomic>

#include <cstdint>
#include <deque>
#include <functional>
#include <condition_variable>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Terminal;

// What the server needs from the rest of the terminal.
struct ConsoleHost
{
    virtual ~ConsoleHost() = default;
    // UTF-8 text written by a client (WriteConsole / WriteFile). Called on the IO thread.
    virtual void Output(const char* data, size_t len) = 0;
    virtual void SetTitle(const std::wstring& title) = 0;
    virtual std::wstring GetTitle() = 0;
    // Screen geometry and cursor (for GetConsoleScreenBufferInfo).
    virtual void GetSize(int& cols, int& rows) = 0;
    virtual void GetCursor(int& x, int& y) = 0;
    virtual void SetCursor(int x, int y) = 0;
    virtual HWND Window() = 0;
    virtual Terminal& Term() = 0;  // for the legacy cell APIs
    virtual void ClientsGone() = 0;
};

class ConsoleServer
{
public:
    // since the last call: sum and max of the time a chunk waited in the output queue before being parsed,
    // chunks, peak queued bytes, time the program waited because the queue was full (ticks of QPC)
    struct QueueStats
    {
        long long waitTicks, waitMax, chunks, peakBytes, blockedTicks;
    };
    QueueStats TakeQueueStats()
    {
        return { _qWaitTicks.exchange(0), _qWaitMax.exchange(0), _qChunks.exchange(0), _qPeakBytes.exchange(0),
                 _qBlockedTicks.exchange(0) };
    }
    explicit ConsoleServer(ConsoleHost& host);
    ~ConsoleServer();

    // Starts the IO thread and the client program (command line as typed).
    // env: environment block, or empty for ours
    bool Start(const std::wstring& commandLine, const wchar_t* cwd = nullptr, const std::wstring& env = {});
    // Asks every attached program to close (like closing a console window), kills what is left
    // after `graceMs` and stops the server. Blocks: call it off the UI thread.
    // False: a thread is still in use by a program that cannot be ended; keep the object alive.
    bool Close(DWORD graceMs);
    bool Stop();

    // ---- input side (called from the UI thread or from the parser's replies)
    void PushKey(const KEY_EVENT_RECORD& key);                 // a real key press/release
    void PushText(const std::wstring& text);                   // chars as key events (VT replies, paste)
    void PushMouse(const MOUSE_EVENT_RECORD& m);
    void PushResize(int cols, int rows);
    void SendCtrl(DWORD event);  // CTRL_C / CTRL_BREAK / CTRL_CLOSE to every client
    // Input modes the client asked for (to pick VT sequences vs key records).
    DWORD InputMode() const { return _inputMode; }
    DWORD OutputMode() const { return _outputMode; }
    HANDLE ClientProcess() const { return _clientProcess; }

private:
    struct Pending
    {
        uint64_t id = 0;
        DWORD pid = 0;             // who is waiting
        uint32_t kind = 0;         // 0 = ReadConsole, 1 = raw ReadFile, 2 = GetConsoleInput
        bool unicode = false;
        bool peek = false;
        uint32_t outSize = 0;      // bytes available in the client's output buffer
        uint32_t writeOffset = 0;  // where our output goes in it
        std::vector<uint8_t> u;    // API descriptor to send back (ReadConsole / GetConsoleInput)
        uint32_t wakeMask = 0;     // ReadConsole: control chars that end the read (cmd: Tab)
        std::wstring initial;      // ReadConsole: text the client already printed (cmd after completing)
        std::wstring exe;          // whose command history
    };

    // Line editor for cooked reads (ENABLE_LINE_INPUT), like conhost's
    struct Cooked
    {
        bool active = false;
        std::wstring line;
        size_t cursor = 0;
        int startX = 0, startY = 0;  // screen cell where the line starts
        int shown = 0;               // cells the line used last time it was drawn
        uint32_t wakeMask = 0;
        std::wstring exe;
        int histPos = -1;            // -1 = not browsing history
        bool insert = true;
        DWORD ctrlState = 0;         // modifiers of the key that woke the read
    };
    void CookedBegin(const Pending& p);
    bool CookedKey(const KEY_EVENT_RECORD& k);  // true when the read is complete (_cookedReady set)
    void CookedRedraw();
    int CellWidth(wchar_t c, int col, int cols) const;

    void IoLoop();
    bool Ioctl(DWORD code, void* in, DWORD inLen, void* out, DWORD outLen);
    bool ReadInput(uint64_t id, uint32_t offset, void* dst, uint32_t size);
    bool WriteOutput(uint64_t id, uint32_t offset, const void* src, uint32_t size);
    void CompleteNow(uint64_t id, LONG status, ULONG_PTR info, const void* u, uint32_t uSize);

    // returns true when answered now, false when the reply stays pending
    bool UserDefined(uint64_t id, DWORD pid, uint64_t object, uint32_t inSize, uint32_t outSize, uint8_t* msg,
                     LONG& status, ULONG_PTR& info, uint32_t& uSize);
    void DropPending(DWORD pid);     // a client left: nobody waits for its reads any more
    bool TryServe(Pending& p);       // input lock held
    void ServePending();             // input lock taken inside
    void CookedEcho(const std::wstring& s);
    void Emit(std::string&& bytes);  // queue program output for the terminal
    void FlushOutput();              // wait until everything queued is parsed
    void OutputLoop();

    ConsoleHost& _host;
    HANDLE _server = nullptr;
    HANDLE _reference = nullptr;
    HANDLE _inputEvent = nullptr;
    HANDLE _clientProcess = nullptr;
    HANDLE _thread = nullptr;
    HANDLE _outThread = nullptr;
    std::mutex _outLock;
    std::condition_variable _outCv, _outDone;
    struct OutChunk
    {
        std::string bytes;
        long long t;  // QueryPerformanceCounter when it was queued
    };
    std::deque<OutChunk> _outQueue;
    size_t _outBytes = 0;
    // queue stats for FASTTERM_STATS (TakeQueueStats): how long output waits before it is parsed
    std::atomic<long long> _qWaitTicks{ 0 }, _qWaitMax{ 0 }, _qChunks{ 0 }, _qPeakBytes{ 0 }, _qBlockedTicks{ 0 };
    bool _outBusy = false, _outStop = false;
    // Program output accepted but not parsed yet. Small on purpose: a producer that writes faster than we
    // parse (TermRender's frames) should feel it and skip frames, instead of piling up a second of latency
    // here (64 MB took ~170 ms to parse). Still several writes deep, so nothing waits in normal use.
    static constexpr size_t OUT_QUEUE_MAX = 8u << 20;
    std::atomic<bool> _stop{ false };
    struct Client
    {
        DWORD pid;
        HANDLE process;  // null when it could not be opened (elevated)
    };
    std::mutex _clientLock;
    std::vector<Client> _clients;  // programs attached to this console
    HANDLE _job = nullptr;  // kills them if FastTerm itself dies
    std::vector<DWORD> ClientPids();
    void AddClient(DWORD pid);
    bool RemoveClient(DWORD pid);  // true when none is left
    wchar_t _pendingHigh = 0;        // UTF-16 surrogate split between two writes
    uint8_t _reply[64] = {};         // CD_IO_COMPLETE for the next ReadIo
    std::vector<uint8_t> _replyU;    // descriptor it points to
    uint8_t _connInfo[24] = {};

    // handles the driver gave out: object id -> is input
    std::unordered_map<uint64_t, bool> _objects;
    uint64_t _nextObject = 100;
    volatile DWORD _inputMode = ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
                                ENABLE_MOUSE_INPUT | ENABLE_INSERT_MODE | ENABLE_QUICK_EDIT_MODE |
                                ENABLE_EXTENDED_FLAGS;
    volatile DWORD _outputMode = ENABLE_PROCESSED_OUTPUT | ENABLE_WRAP_AT_EOL_OUTPUT |
                                 ENABLE_VIRTUAL_TERMINAL_PROCESSING;
    UINT _inputCP = CP_UTF8, _outputCP = CP_UTF8;
    std::wstring _title;

    // input queue + reads waiting for it
    std::recursive_mutex _inputLock;  // echo -> parser -> VT reply can re-enter
    std::deque<INPUT_RECORD> _records;
    std::wstring _cookedLine;        // (unused, kept for layout)
    Cooked _cook;
    std::unordered_map<std::wstring, std::vector<std::wstring>> _history;
    std::wstring _cookedReady;       // finished lines not yet read
    std::deque<Pending> _pending;
    std::string _rawLeftover;        // UTF-8 bytes that did not fit a raw read
};
