// Screen in memory + VT parser.
//
// Visible rows keep every cell's colors as plain values (no run-length
// compression), so writing a cell costs the same at any width. Rows are
// addressed through an index ring, so scrolling moves indexes, not cells.
#pragma once
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

struct Cell
{
    uint32_t ch;  // code point or cluster id (bits 0-20) + flags (bits 24-31)
    uint32_t fg;  // 0xRRGGBB
    uint32_t bg;
};

enum CellFlags : uint32_t
{
    CF_BOLD = 1u << 24,
    CF_ITALIC = 1u << 25,
    CF_UNDERLINE = 1u << 26,
    CF_STRIKE = 1u << 27,
    CF_WIDE = 1u << 28,       // left half of a double-width character
    CF_WIDE_TAIL = 1u << 29,  // right half (draws nothing)
    CF_FAINT = 1u << 30,      // already applied to fg
    CF_CHAR_MASK = 0x1FFFFF,
};

// in a cell's bg: the default background (an image or glass shows through), not a color a program chose
constexpr uint32_t BG_DEFAULT = 1u << 24;

enum CursorShape { CURSOR_BLOCK = 1, CURSOR_UNDERLINE, CURSOR_BAR };

struct Scheme
{
    // Campbell, Windows Terminal's default scheme
    uint32_t c[16] = { 0x0C0C0C, 0xC50F1F, 0x13A10E, 0xC19C00, 0x0037DA, 0x881798, 0x3A96DD, 0xCCCCCC,
                       0x767676, 0xE74856, 0x16C60C, 0xF9F1A5, 0x3B78FF, 0xB4009E, 0x61D6D6, 0xF2F2F2 };
    uint32_t fg = 0xCCCCCC, bg = 0x0C0C0C;
    uint32_t bright = 0xF2F2F2;  // default text in bold
    uint32_t cursor = 0xCCCCCC, selection = 0x2B5A9E;
    bool operator==(const Scheme&) const = default;
    void Derive()  // what follows from the colors above
    {
        cursor = bright = fg;
        for (int i = 0; i < 8; ++i)
            if (c[i] == fg)
                bright = c[i + 8];
    }
};

struct TerminalModes
{
    bool appCursorKeys = false;   // DECCKM ?1
    bool autowrap = true;         // ?7
    bool cursorVisible = true;    // ?25
    bool altScreen = false;       // ?1049 / ?1047 / ?47
    int mouseTracking = 0;        // 1000 / 1002 / 1003
    bool mouseSgr = false;        // ?1006
    bool focusEvents = false;     // ?1004
    bool bracketedPaste = false;  // ?2004
    bool sync = false;            // ?2026
    bool insert = false;          // IRM (4): printing pushes the rest of the line right
    bool lnm = false;             // LNM (20): line feed also returns to column 0
};

// A program asked the terminal to change its own size (CSI 8 t, DECSLPP, DECSCPP) or font (OSC 50).
// 0 / empty = not asked. The window decides (asks the user) and fits it to the pane.
struct ConfigRequest
{
    int cols = 0, rows = 0;
    double pt = 0;       // font size in points
    std::wstring font;   // font family
};

// What the renderer gets: a consistent copy taken under the lock.
struct Snapshot
{
    int cols = 0, rows = 0;
    int cursorX = 0, cursorY = 0;
    bool cursorVisible = true;
    int cursorShape = CURSOR_BLOCK;
    int cursorBlink = -1;            // what the program asked: -1 nothing (the setting decides), 0 steady, 1 blinking
    unsigned long long lastWrite = 0;  // GetTickCount64 of the last output
    uint32_t bg = 0, cursorColor = 0, selection = 0;
    int scrollback = 0;  // lines of history above (for the scroll bar)
    int viewOffset = 0;  // lines scrolled back
    int trimmed = 0;     // oldest lines already forgotten
    std::vector<Cell> cells;
    // Rows changed since another snapshot of the same terminal: row y changed after snapshot S if
    // rowStamp[y] > S.stamp. stamp 0 / rowStamp empty: no such knowledge (the renderer redoes everything).
    // The terminal fills a snapshot again copying only the rows newer than its own stamp.
    uint64_t terminalId = 0;
    uint64_t stamp = 0;
    std::vector<uint64_t> rowStamp;
};

class Terminal
{
public:
    // FastRun on/off (tests\parse_bench compares the screen with and without it)
    static inline bool fastRun = true;
    // tests\snapshot_test: every partial snapshot fill is checked against a full copy (mismatches counted here)
    static inline bool verifySnapshots = false;
    static inline int snapshotMismatches = 0, snapshotChecks = 0;

    Terminal(int cols, int rows);

    // Feed program output (UTF-8 + escape sequences). Thread-safe.
    void Write(const char* data, size_t len);
    // Replies the parser produced (DSR, DA...), to be sent as input. Taken out after Write.
    std::string TakeReplies();

    void Resize(int cols, int rows);
    // Copies the screen if something changed since `generation`; false = nothing new,
    // or a synchronized update (?2026) is still in progress.
    bool TakeSnapshot(uint64_t& generation, Snapshot& out);
    void SetScheme(const Scheme& s);  // what is already on screen changes too
    void SetCursorShape(int shape);
    void SetHistoryMax(int lines);
    void ScrollView(int lines);  // + = back into history
    void ResetView();

    TerminalModes Modes();
    std::wstring Title();
    void SetTitle(const std::wstring& t);
    bool TakeClipboard(std::wstring& text);  // text a program asked to copy (OSC 52)
    void GetSize(int& cols, int& rows);
    void GetCursor(int& x, int& y);
    void SetCursor(int x, int y);
    // ---- legacy console cell APIs (cmd's cls and color, old TUIs). Coordinates are
    // screen cells; attributes are the classic 16-color WORD (FOREGROUND_RED...).
    void SetLegacyAttributes(uint16_t attr);
    uint16_t LegacyAttributes();
    // fill `len` cells from (x, y) going right and down; which: 1 char, 2 attribute
    int FillCells(int x, int y, int len, int which, wchar_t ch, uint16_t attr);
    // rectangle in / out as CHAR_INFO-like pairs (char, attribute), row by row
    void WriteRect(int left, int top, int right, int bottom, const uint16_t* pairs, int bufW, int& outRight,
                   int& outBottom);
    void ReadRect(int left, int top, int right, int bottom, uint16_t* pairs, int& outRight, int& outBottom);
    // run of chars or attributes from (x, y); type 2 = attributes
    int WriteRun(int x, int y, int type, const wchar_t* chars, const uint16_t* attrs, int n);
    int ReadRun(int x, int y, int type, wchar_t* chars, uint16_t* attrs, int n);
    void ScrollRect(int left, int top, int right, int bottom, bool clip, int cl, int ct, int cr, int cb, int dx,
                    int dy, wchar_t fillCh, uint16_t fillAttr);

    // ---- selection support (absolute lines: 0 = oldest history line)
    void ViewInfo(int& history, int& viewOffset, int& cols, int& rows, int& trimmed);
    int Trimmed();
    std::wstring GetText(int x0, int line0, int x1, int line1);  // inclusive, linear
    void WordAt(int x, int line, int& x0, int& x1);

    // When the console output mode lacks DISABLE_NEWLINE_AUTO_RETURN, LF also returns the carriage.
    std::atomic<bool> lfReturns{ true };
    std::atomic<bool> clipboardChanged{ false };  // set by OSC 52
    std::atomic<bool> titleChanged{ false };
    std::atomic<bool> requestChanged{ false };  // a program asked for other rows/columns/font (TakeRequest)
    // the window tells the terminal its cell size in pixels and its font (answers to CSI 14/16 t, OSC 50 ?)
    void SetPixelInfo(int cellW, int cellH, const std::wstring& font, double pt);
    bool TakeRequest(ConfigRequest& out);  // set by OSC 0/2, cleared by the window

private:
    // all below with _lock held
    Cell* Row(int y) { return _cells->data() + static_cast<size_t>((*_rowMap)[y]) * _cols; }
    // 1 = the text of row y goes on in the next row (it reached the edge with autowrap). Kept by the
    // physical row, so it travels with it when rows scroll.
    uint8_t& Wrapped(int y) { return (*_wrap)[(*_rowMap)[y]]; }
    // How far row y has anything: every cell from End(y) on equals RowBlank(y), so clearing the row or saving it
    // to history only touches [0, End) (a cat on a wide screen no longer costs the whole width per line).
    // Kept by the physical row. Writers that are not tracked call DirtyAll / set End to _cols.
    int& End(int y) { return (*_end)[(*_rowMap)[y]]; }
    Cell& RowBlank(int y) { return (*_rowBlank)[(*_rowMap)[y]]; }
    void Grow(int y, int x) { int& e = End(y); if (x > e) e = x; }
    // row y of the screen changed (for snapshots that copy only changed rows); see Snapshot::rowStamp
    void Dirty(int y) { _rowStamp[y] = _stamp; }
    void DirtyRows(int y0, int y1) { std::fill(_rowStamp.begin() + y0, _rowStamp.begin() + y1 + 1, _stamp); }
    void DirtyAll();
    void ClearRow(int y, int x, int n);  // ClearCells for part of row y, keeping End right
    void WrapToNextLine()  // autowrap: the row continues below
    {
        Wrapped(_y) = 1;
        LineFeed();
        _x = 0;
    }
    void PushHistory(const Cell* row, bool wrapped, int end = 1 << 30);  // end: the row has nothing past it
    void TrimHistory();
    void Reflow(int cols, int rows);  // main screen and history to a new width
    bool LineWrapped(int line);       // absolute line, as LineCells
    void Parse(const uint8_t* p, size_t n);
    size_t Escape(const uint8_t* p, size_t n);  // returns bytes used, 0 = incomplete
    size_t Csi(const uint8_t* p, size_t n);
    size_t FastSgr(const uint8_t* p, size_t n);
    size_t FastRun(const uint8_t* p, size_t n);
    size_t Osc(const uint8_t* p, size_t n);
    void CopyRequest(const char* s, size_t n);
    void FontRequest(const std::string& arg);
    void ColorQuery(const std::string& num, const std::string& arg);
    size_t Dcs(const uint8_t* p, size_t n);
    void Put(uint32_t cp);
    void PutWide(uint32_t cp);
    bool JoinPrevious(uint32_t cp);
    void Control(uint8_t c);
    void LineFeed();
    void ReverseIndex();
    void ScrollUp(int top, int bottom, int n);
    void ScrollDown(int top, int bottom, int n);
    void ClearCells(Cell* c, int n);
    void EraseInDisplay(int mode);
    void EraseInLine(int mode);
    void Sgr(const int* params, const uint8_t* colons, int count);
    void SetMode(int mode, bool priv, bool on);
    void SetAltScreen(bool on, bool saveCursor);
    void UpdateEffectiveColors();
    void ClampCursor();
    void Touch() { ++_generation; }
    const Cell* LineCells(int line, int& len);  // absolute line -> cells (history or screen)
    uint32_t LegacyColor(int consoleIndex) const;
    uint32_t LegacyFg(int i) const { return i == 7 ? _scheme.fg : LegacyColor(i); }
    uint32_t LegacyBg(int i) const { return i == 0 ? _scheme.bg : LegacyColor(i); }
    int NearestLegacy(uint32_t rgb) const;
    uint16_t LegacyOf(uint32_t fg, uint32_t bg) const;
    uint32_t Palette(int i) const;

    std::mutex _lock;
    Scheme _scheme;
    int _cursorShape = CURSOR_BLOCK, _cursorSet = 0;  // default, and what the program asked for (0 = nothing)
    int _cursorBlinkSet = -1;                         // the program asked: -1 nothing, 0 steady, 1 blinking
    unsigned long long _lastWrite = 0;
    int _cols, _rows;
    std::vector<Cell> _mainCells, _altCells;
    std::vector<int> _mainMap, _altMap;
    std::vector<Cell>* _cells;
    std::vector<int>* _rowMap;
    std::vector<uint8_t> _mainWrap, _altWrap;  // by physical row
    std::vector<uint8_t>* _wrap;
    std::vector<int> _mainEnd, _altEnd;          // by physical row, see End()
    std::vector<int>* _end;
    std::vector<Cell> _mainRowBlank, _altRowBlank;
    std::vector<Cell>* _rowBlank;
    std::vector<uint64_t> _rowStamp;  // by screen row: _stamp when it last changed
    uint64_t _stamp = 1;              // goes up after every snapshot fill
    uint64_t _id = 0;                 // tells snapshots of different terminals apart
    std::deque<std::vector<Cell>> _history;  // main screen only, trimmed rows (a wrapped row keeps its full width)
    std::deque<uint8_t> _historyWrap;        // as _history: the line goes on in the next one
    size_t _historyMax = 10000;
    int _trimmed = 0;
    int _viewOffset = 0;

    int _x = 0, _y = 0;
    bool _pendingWrap = false;
    int _top = 0, _bottom = 0;  // scroll region (inclusive)
    struct Saved
    {
        int x = 0, y = 0;
        uint32_t fg, fgBright, bg, flags;
        bool inverse;
        bool g0Dec = false, g1Dec = false;  // character sets (DECSC saves them too)
        int gl = 0;
    } _saved{}, _savedMain{};
    // character sets: G0 / G1 as ASCII or DEC special graphics (line drawing), GL = the one in use (SI / SO)
    bool _g0Dec = false, _g1Dec = false;
    int _gl = 0;
    bool _slowAscii = false;  // DEC graphics or insert mode in use: printable ASCII leaves the hot path
    void UpdateSlow() { _slowAscii = _modes.insert || (_gl ? _g1Dec : _g0Dec); }
    void PutAscii(uint8_t c);
    void InsertCells(int k);  // at the cursor, the rest of the line moves right (CSI @, IRM)
    int ModeState(int mode, bool priv);  // DECRQM: 1 set, 2 reset, 0 not recognized
    void WindowOp(const int* params, int count);  // CSI t
    // what the window says about this terminal (CSI 14/16/18 t, OSC 50 ?)
    int _cellPxW = 0, _cellPxH = 0;
    std::wstring _fontName;
    double _fontPt = 0;
    ConfigRequest _request;
    bool _hasRequest = false;

    uint32_t _fg, _fgBright, _bg;  // logical colors; _fgBright = _fg as shown in bold
    uint32_t _effFg, _effBg;    // after inverse / hidden
    uint32_t _flags = 0;
    bool _inverse = false, _hidden = false;
    uint32_t _lastChar = ' ';
    TerminalModes _modes;
    std::vector<bool> _tabs;

    std::string _carry;   // incomplete sequence / UTF-8 at the end of the last write
    std::string _replies;
    std::wstring _title;
    std::wstring _clipboard;
    bool _hasClipboard = false;
    uint64_t _generation = 1;
    uint64_t _syncSince = 0;
    // The screen as it was when the last synchronized update (?2026) ended. While the parser is busy with the
    // next one (a program that sends frames back to back), the renderer draws this instead of waiting for a
    // moment between frames that may never come.
    Snapshot _ready;
    uint64_t _readyGen = 0;
    bool _hasReady = false;
    bool _tookSinceFrame = true;  // the renderer took a snapshot since the last frame ended: it finds gaps by itself
    void FillSnapshot(Snapshot& out);  // the live screen; _lock held
};

