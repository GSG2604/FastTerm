#include "terminal.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <cwchar>

#include "unicode.h"

namespace
{
    constexpr uint64_t SYNC_TIMEOUT_MS = 500;  // longer than WT's 100 ms: big frames must not tear
    constexpr size_t CARRY_MAX = 8 << 20;  // big copies (OSC 52) arrive in pieces

    std::wstring Utf8ToWide(const char* s, size_t n)
    {
        if (!n)
            return {};
        const int len = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), nullptr, 0);
        std::wstring out(len, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(n), out.data(), len);
        return out;
    }

    // for answers: printable only, so nothing in them can end the sequence or start another
    std::string WideToUtf8(const std::wstring& w)
    {
        std::wstring clean;
        for (wchar_t c : w)
            if (c >= 0x20 && c != 0x7F && !(c >= 0x80 && c <= 0x9F))
                clean.push_back(c);
        if (clean.empty())
            return {};
        const int len = WideCharToMultiByte(CP_UTF8, 0, clean.data(), static_cast<int>(clean.size()), nullptr, 0,
                                            nullptr, nullptr);
        std::string out(len, '\0');
        WideCharToMultiByte(CP_UTF8, 0, clean.data(), static_cast<int>(clean.size()), out.data(), len, nullptr, nullptr);
        return out;
    }
}

uint32_t Terminal::Palette(int i) const
{
    if (i < 16)
        return _scheme.c[i];
    if (i < 232)
    {
        static const uint8_t v[6] = { 0, 95, 135, 175, 215, 255 };
        i -= 16;
        return (v[i / 36] << 16) | (v[(i / 6) % 6] << 8) | v[i % 6];
    }
    const uint32_t g = 8 + 10 * (i - 232);
    return (g << 16) | (g << 8) | g;
}

Terminal::Terminal(int cols, int rows) :
    _scheme([] { Scheme s; s.bg |= BG_DEFAULT; return s; }()),
    _cols(std::max(1, cols)),
    _rows(std::max(1, rows)),
    _fg(_scheme.fg),
    _fgBright(_scheme.bright),
    _bg(_scheme.bg),
    _effFg(_scheme.fg),
    _effBg(_scheme.bg)
{
    static std::atomic<uint64_t> ids{ 0 };
    _id = ++ids;
    const Cell blank{ ' ', _scheme.fg, _scheme.bg };
    _mainCells.assign(static_cast<size_t>(_cols) * _rows, blank);
    _altCells = _mainCells;
    _mainMap.resize(_rows);
    for (int i = 0; i < _rows; ++i)
        _mainMap[i] = i;
    _altMap = _mainMap;
    _mainWrap.assign(_rows, 0);
    _altWrap = _mainWrap;
    _cells = &_mainCells;
    _rowMap = &_mainMap;
    _wrap = &_mainWrap;
    DirtyAll();
    _bottom = _rows - 1;
    _tabs.assign(_cols, false);
    for (int i = 8; i < _cols; i += 8)
        _tabs[i] = true;
}

// ---------------------------------------------------------------- public
void Terminal::Write(const char* data, size_t len)
{
    std::lock_guard lock(_lock);
    _lastWrite = GetTickCount64();  // the cursor holds still while text arrives
    if (!_carry.empty())
    {
        // The last write ended inside a sequence. Join it only with the start of this one (enough to finish
        // it), not with the whole write: copying every big write (TermRender's are MBs) cost a fresh buffer
        // and a full copy each time.
        const size_t take = std::min<size_t>(len, 256);
        std::string buf;
        buf.swap(_carry);
        buf.append(data, take);
        Parse(reinterpret_cast<const uint8_t*>(buf.data()), buf.size());
        if (_carry.size() <= take)
        {
            // finished; what is carried now (if anything) is a piece of this write: parse it from there
            const size_t used = take - _carry.size();
            _carry.clear();
            Parse(reinterpret_cast<const uint8_t*>(data) + used, len - used);
        }
        else
        {
            // still inside the old sequence (a long OSC/DCS): the rest of this write goes after it
            std::string rest;
            rest.swap(_carry);
            rest.append(data + take, len - take);
            Parse(reinterpret_cast<const uint8_t*>(rest.data()), rest.size());
        }
    }
    else
        Parse(reinterpret_cast<const uint8_t*>(data), len);
    if (_carry.size() > CARRY_MAX)
        _carry.clear();  // a never-ending OSC/DCS: drop it
    Touch();
}

std::string Terminal::TakeReplies()
{
    std::lock_guard lock(_lock);
    std::string r;
    r.swap(_replies);
    return r;
}

TerminalModes Terminal::Modes()
{
    std::lock_guard lock(_lock);
    return _modes;
}

std::wstring Terminal::Title()
{
    std::lock_guard lock(_lock);
    return _title;
}

// a title comes from any program: no control characters (C0, DEL, C1) and at most 1024 characters
static std::wstring CleanTitle(const std::wstring& t)
{
    std::wstring out;
    out.reserve(std::min<size_t>(t.size(), 1024));
    for (wchar_t c : t)
    {
        if (out.size() >= 1024)
            break;
        if (c < 0x20 || (c >= 0x7F && c <= 0x9F))
            continue;
        out.push_back(c);
    }
    return out;
}

void Terminal::SetTitle(const std::wstring& t)
{
    std::lock_guard lock(_lock);
    _title = CleanTitle(t);
}

void Terminal::GetSize(int& cols, int& rows)
{
    std::lock_guard lock(_lock);
    cols = _cols;
    rows = _rows;
}

void Terminal::GetCursor(int& x, int& y)
{
    std::lock_guard lock(_lock);
    x = _x;
    y = _y;
}

void Terminal::SetCursor(int x, int y)
{
    std::lock_guard lock(_lock);
    _x = x;
    _y = y;
    _pendingWrap = false;
    ClampCursor();
    Touch();
}

void Terminal::SetScheme(const Scheme& scheme)
{
    Scheme s = scheme;
    s.bg |= BG_DEFAULT;
    std::lock_guard lock(_lock);
    if (s == _scheme)
        return;
    const Scheme old = _scheme;
    _scheme = s;
    auto map = [&](uint32_t& c, bool fg) {
        if (c == (fg ? old.fg : old.bg))
            c = fg ? s.fg : s.bg;
        else if (c == (fg ? old.bg : old.fg))  // inverse video
            c = fg ? s.bg : s.fg;
        else if (fg && c == old.bright)
            c = s.bright;
        else
            for (int i = 0; i < 16; ++i)
                if (c == old.c[i])
                {
                    c = s.c[i];
                    break;
                }
    };
    auto cells = [&](std::vector<Cell>& v) {
        for (auto& c : v)
            map(c.fg, true), map(c.bg, false);
    };
    cells(_mainCells);
    cells(_altCells);
    for (auto& h : _history)
        cells(h);
    for (Saved* sv : { &_saved, &_savedMain })
        map(sv->fg, true), map(sv->fgBright, true), map(sv->bg, false);
    map(_fg, true);
    map(_fgBright, true);
    map(_bg, false);
    DirtyAll();  // the blanks changed color
    UpdateEffectiveColors();
    Touch();
}

void Terminal::SetCursorShape(int shape)
{
    std::lock_guard lock(_lock);
    _cursorShape = shape;
    Touch();
}

void Terminal::SetHistoryMax(int lines)
{
    std::lock_guard lock(_lock);
    _historyMax = static_cast<size_t>(std::max(0, lines));
    TrimHistory();
    _viewOffset = std::min(_viewOffset, static_cast<int>(_history.size()));
    Touch();
}

void Terminal::ScrollView(int lines)
{
    std::lock_guard lock(_lock);
    if (_modes.altScreen)
        return;
    _viewOffset = std::clamp(_viewOffset + lines, 0, static_cast<int>(_history.size()));
    Touch();
}

void Terminal::ResetView()
{
    std::lock_guard lock(_lock);
    if (_viewOffset)
    {
        _viewOffset = 0;
        Touch();
    }
}

bool Terminal::TakeSnapshot(uint64_t& generation, Snapshot& out)
{
    std::lock_guard lock(_lock);
    if (generation == _generation)
        return false;
    if (_modes.sync && GetTickCount64() - _syncSince < SYNC_TIMEOUT_MS)
    {
        // in the middle of a frame: the last complete one, if it is newer than what is on screen
        if (!_hasReady || _readyGen <= generation)
            return false;
        std::swap(out, _ready);  // no copy: the old buffer comes back for the next ready frame
        generation = _readyGen;
        _hasReady = false;
        _tookSinceFrame = true;
        return true;
    }
    generation = _generation;
    _hasReady = false;  // the live screen is newer
    _tookSinceFrame = true;
    FillSnapshot(out);
    return true;
}

void Terminal::FillSnapshot(Snapshot& out)
{
    out.cols = _cols;
    out.rows = _rows;
    out.cursorX = std::min(_x, _cols - 1);
    out.cursorY = _y;
    out.cursorVisible = _modes.cursorVisible && _viewOffset == 0;
    out.cursorShape = _cursorSet ? _cursorSet : _cursorShape;
    out.cursorBlink = _cursorBlinkSet;
    out.lastWrite = _lastWrite;
    out.bg = _scheme.bg;
    out.cursorColor = _scheme.cursor;
    out.selection = _scheme.selection;
    out.scrollback = _modes.altScreen ? 0 : static_cast<int>(_history.size());  // as ViewInfo: the alternate screen has none
    out.trimmed = _trimmed;
    // the same terminal, size and live view as last time: only the rows that changed since then
    const bool partial = out.terminalId == _id && out.stamp != 0 && out.viewOffset == _viewOffset && _viewOffset == 0 &&
                         out.cols == _cols && out.rows == _rows && out.cells.size() == static_cast<size_t>(_cols) * _rows &&
                         _rowStamp.size() == static_cast<size_t>(_rows);
    const uint64_t since = partial ? out.stamp : 0;
    out.viewOffset = _viewOffset;
    out.cells.resize(static_cast<size_t>(_cols) * _rows);
    const Cell blank{ ' ', _scheme.fg, _scheme.bg };
    for (int y = 0; y < _rows; ++y)
    {
        if (partial && _rowStamp[y] <= since)
            continue;
        Cell* dst = out.cells.data() + static_cast<size_t>(y) * _cols;
        const int line = y - _viewOffset;
        if (line >= 0)
            memcpy(dst, Row(line), sizeof(Cell) * _cols);
        else
        {
            const auto& h = _history[_history.size() + line];
            const size_t n = std::min<size_t>(h.size(), _cols);
            memcpy(dst, h.data(), sizeof(Cell) * n);
            std::fill(dst + n, dst + _cols, blank);
        }
    }
    out.terminalId = _id;
    if (_viewOffset == 0 && _rowStamp.size() == static_cast<size_t>(_rows))
    {
        out.rowStamp = _rowStamp;
        out.stamp = _stamp;
    }
    else  // scrolled back: rows are history lines, not tracked
    {
        out.rowStamp.clear();
        out.stamp = 0;
    }
    ++_stamp;  // what changes from now on is newer than this snapshot
    if (verifySnapshots && partial)
    {
        Snapshot full;
        full.cells.resize(out.cells.size());
        for (int y = 0; y < _rows; ++y)
            memcpy(full.cells.data() + static_cast<size_t>(y) * _cols, Row(y), sizeof(Cell) * _cols);
        ++snapshotChecks;
        if (memcmp(full.cells.data(), out.cells.data(), sizeof(Cell) * out.cells.size()) != 0)
            ++snapshotMismatches;
    }
}

void Terminal::Resize(int cols, int rows)
{
    std::lock_guard lock(_lock);
    _hasReady = false;
    cols = std::max(1, cols);
    rows = std::max(1, rows);
    if (cols == _cols && rows == _rows)
        return;
    const Cell blank{ ' ', _scheme.fg, _scheme.bg };
    const bool alt = _modes.altScreen;

    // the alternate screen is cut or padded: the programs there (vim, tmux, htop) draw it again
    {
        std::vector<Cell> nc(static_cast<size_t>(cols) * rows, blank);
        for (int y = 0; y < rows && y < _rows; ++y)
            memcpy(nc.data() + static_cast<size_t>(y) * cols, _altCells.data() + static_cast<size_t>(_altMap[y]) * _cols,
                   sizeof(Cell) * std::min(cols, _cols));
        _altCells.swap(nc);
        _altMap.resize(rows);
        for (int i = 0; i < rows; ++i)
            _altMap[i] = i;
        _altWrap.assign(rows, 0);
        if (alt)
            _y = std::min(_y, rows - 1);
    }

    if (cols != _cols)
        Reflow(cols, rows);  // sets the main screen's cursor (and its pending wrap) where its character went
    else
    {
        // only the height: if the cursor would fall off the bottom, the top rows go into history
        int& cy = alt ? _savedMain.y : _y;
        const int shift = std::max(0, cy - rows + 1);
        std::vector<Cell> nc(static_cast<size_t>(cols) * rows, blank);
        std::vector<uint8_t> nw(rows, 0);
        for (int y = 0; y < shift; ++y)
            PushHistory(_mainCells.data() + static_cast<size_t>(_mainMap[y]) * _cols, _mainWrap[_mainMap[y]] != 0);
        for (int y = 0; y < rows && y + shift < _rows; ++y)
        {
            memcpy(nc.data() + static_cast<size_t>(y) * cols, _mainCells.data() + static_cast<size_t>(_mainMap[y + shift]) * _cols,
                   sizeof(Cell) * cols);
            nw[y] = _mainWrap[_mainMap[y + shift]];
        }
        if (shift + rows < _rows)
            nw[rows - 1] = 0;  // what went on below the new bottom is gone
        _mainCells.swap(nc);
        _mainWrap.swap(nw);
        _mainMap.resize(rows);
        for (int i = 0; i < rows; ++i)
            _mainMap[i] = i;
        cy -= shift;
    }
    TrimHistory();
    _cols = cols;
    _rows = rows;
    _top = 0;
    _bottom = rows - 1;
    if (alt)
        _pendingWrap = false;  // it was the alternate screen's
    _viewOffset = 0;
    _tabs.assign(_cols, false);
    for (int i = 8; i < _cols; i += 8)
        _tabs[i] = true;
    DirtyAll();
    ClampCursor();
    Touch();
}

// The main screen and its history to another width: rows that wrapped are joined into the lines the
// program wrote and cut again at the new width. The cursor stays on the same character.
// Called with the old _cols / _rows still set.
void Terminal::Reflow(int cols, int rows)
{
    const Cell blank{ ' ', _scheme.fg, _scheme.bg };
    const bool alt = _modes.altScreen;
    const int cx = alt ? _savedMain.x : _x, cy = std::clamp(alt ? _savedMain.y : _y, 0, _rows - 1);
    const bool pend = !alt && _pendingWrap;
    auto isBlank = [&](const Cell& c) { return c.ch == ' ' && c.bg == _scheme.bg; };
    const int hist = static_cast<int>(_history.size());
    auto screen = [&](int y) { return _mainCells.data() + static_cast<size_t>(_mainMap[y]) * _cols; };

    // the last row with something, at least the cursor's: the empty rows below it are not lines
    int last = cy;
    for (int y = _rows - 1; y > cy; --y)
    {
        const Cell* r = screen(y);
        if (!std::all_of(r, r + _cols, isBlank))
        {
            last = y;
            break;
        }
    }
    const int total = hist + last + 1;
    auto rowAt = [&](int i, int& len, bool& wrapped) -> const Cell* {
        if (i < hist)
        {
            len = static_cast<int>(_history[i].size());
            wrapped = _historyWrap[i] != 0;
            return _history[i].data();
        }
        len = _cols;
        wrapped = _mainWrap[_mainMap[i - hist]] != 0;
        return screen(i - hist);
    };

    // 1) the lines as written: rows joined while they wrapped
    std::vector<std::vector<Cell>> lines;
    lines.reserve(total);
    std::vector<Cell> cur;
    size_t cursorLine = 0, cursorOff = 0;
    for (int i = 0; i < total; ++i)
    {
        int len = 0;
        bool wrapped = false;
        const Cell* c = rowAt(i, len, wrapped);
        if (i == total - 1)
            wrapped = false;  // nothing kept below it
        if (i == hist + cy)
        {
            cursorLine = lines.size();
            cursorOff = cur.size() + cx + (pend ? 1 : 0);
        }
        if (wrapped)
        {
            // the blank left at the edge when a wide character did not fit there
            int nlen = 0;
            bool nw = false;
            const Cell* next = rowAt(i + 1, nlen, nw);
            if (len > 0 && nlen > 0 && (next[0].ch & CF_WIDE) && (c[len - 1].ch & (CF_CHAR_MASK | CF_WIDE | CF_WIDE_TAIL)) == ' ')
                --len;
            cur.insert(cur.end(), c, c + len);
            continue;
        }
        while (len > 0 && isBlank(c[len - 1]))
            --len;
        cur.insert(cur.end(), c, c + len);
        lines.push_back(std::move(cur));
        cur.clear();
    }

    // 2) each line cut at the new width; a wide character never splits
    std::vector<std::vector<Cell>> out;
    std::vector<uint8_t> outWrap;
    out.reserve(lines.size() + lines.size() / 4);
    int curRow = 0, curCol = 0;
    bool curPend = false;
    for (size_t li = 0; li < lines.size(); ++li)
    {
        const auto& L = lines[li];
        const bool here = li == cursorLine;
        bool placed = false;
        std::vector<Cell> row;
        row.reserve(cols);
        auto flush = [&] {
            row.resize(cols, blank);
            out.push_back(std::move(row));
            outWrap.push_back(1);
            row = {};
            row.reserve(cols);
        };
        for (size_t i = 0; i < L.size(); ++i)
        {
            const bool wide = (L[i].ch & CF_WIDE) && cols >= 2 && i + 1 < L.size();
            if (static_cast<int>(row.size()) >= cols || (wide && static_cast<int>(row.size()) + 2 > cols))
                flush();
            if (here && (i == cursorOff || (wide && i + 1 == cursorOff)))
            {
                curRow = static_cast<int>(out.size());
                curCol = static_cast<int>(row.size());
                placed = true;
            }
            row.push_back(L[i]);
            if (wide)
                row.push_back(L[++i]);  // its right half goes with it
        }
        if (here && !placed)
        {
            // after the text: the cursor may be past its end (spaces not kept, a prompt waiting)
            size_t pos = row.size() + (cursorOff - std::min(cursorOff, L.size()));
            if (pend && pos > 0 && pos % cols == 0)
            {
                curPend = true;  // it was waiting at the edge: it stays at the edge
                --pos;
            }
            while (pos >= static_cast<size_t>(cols))
            {
                flush();
                pos -= cols;
            }
            curRow = static_cast<int>(out.size());
            curCol = static_cast<int>(pos);
        }
        out.push_back(std::move(row));
        outWrap.push_back(0);
    }
    if (out.empty())
    {
        out.emplace_back();
        outWrap.push_back(0);
    }

    // 3) the screen shows the last rows, with the cursor in it; the rest above is history
    const int count = static_cast<int>(out.size());
    const int top = std::clamp(std::min(count - rows, curRow), 0, std::max(0, count - 1));
    _history.clear();
    _historyWrap.clear();
    for (int r = 0; r < top; ++r)
    {
        auto& h = out[r];
        if (!outWrap[r])
            while (!h.empty() && isBlank(h.back()))
                h.pop_back();
        _history.push_back(std::move(h));
        _historyWrap.push_back(outWrap[r]);
    }
    _mainCells.assign(static_cast<size_t>(cols) * rows, blank);
    _mainWrap.assign(rows, 0);
    _mainMap.resize(rows);
    for (int y = 0; y < rows; ++y)
    {
        _mainMap[y] = y;
        const int r = top + y;
        if (r >= count)
            continue;
        const size_t n = std::min<size_t>(out[r].size(), cols);
        std::copy(out[r].begin(), out[r].begin() + n, _mainCells.begin() + static_cast<size_t>(y) * cols);
        _mainWrap[y] = y < rows - 1 ? outWrap[r] : 0;  // the bottom one: what followed it did not fit
    }
    const int ny = std::clamp(curRow - top, 0, rows - 1), nx = std::clamp(curCol, 0, cols - 1);
    if (alt)
        _savedMain.x = nx, _savedMain.y = ny;
    else
        _x = nx, _y = ny, _pendingWrap = curPend;
}

// ---------------------------------------------------------------- parser
void Terminal::Parse(const uint8_t* p, size_t n)
{
    size_t i = 0;
    while (i < n)
    {
        uint8_t c = p[i];
        if (c >= 0x20 && c < 0x7F)
        {
            if (_slowAscii) [[unlikely]]  // DEC line drawing or insert mode
            {
                PutAscii(c);
                ++i;
                continue;
            }
            // hot path: printable ASCII, straight into the cell array
            do
            {
                if (_pendingWrap)
                {
                    _pendingWrap = false;
                    if (_modes.autowrap)
                        WrapToNextLine();
                }
                Cell& cell = Row(_y)[_x];
                if (cell.ch & (CF_WIDE | CF_WIDE_TAIL)) [[unlikely]]
                {
                    if ((cell.ch & CF_WIDE) && _x + 1 < _cols)
                        Row(_y)[_x + 1].ch = ' ';
                    if ((cell.ch & CF_WIDE_TAIL) && _x > 0)
                        Row(_y)[_x - 1].ch = ' ';
                }
                cell.ch = c | _flags;
                cell.fg = _effFg;
                cell.bg = _effBg;
                Grow(_y, _x + 1);
                Dirty(_y);
                if (_x + 1 >= _cols)
                    _pendingWrap = true;
                else
                    ++_x;
                ++i;
            } while (i < n && (c = p[i]) >= 0x20 && c < 0x7F);
            _lastChar = p[i - 1];
            continue;
        }
        if (c == 0x1B)
        {
            if (i + 2 < n && p[i + 1] == '[')
            {
                if (const size_t used = _slowAscii ? 0 : FastRun(p + i, n - i))
                {
                    i += used;
                    continue;
                }
                if (const size_t used = FastSgr(p + i, n - i))
                {
                    i += used;
                    continue;
                }
            }
            const size_t used = Escape(p + i, n - i);
            if (!used)
            {
                _carry.assign(reinterpret_cast<const char*>(p + i), n - i);
                return;
            }
            i += used;
            continue;
        }
        if (c >= 0x80)
        {
            size_t len = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
            uint32_t cp = 0xFFFD;
            if (len > 1)
            {
                if (i + len > n)
                {
                    _carry.assign(reinterpret_cast<const char*>(p + i), n - i);
                    return;
                }
                cp = c & (0x7F >> len);
                bool ok = true;
                for (size_t k = 1; k < len; ++k)
                {
                    const uint8_t b = p[i + k];
                    if ((b & 0xC0) != 0x80)
                    {
                        ok = false;
                        len = k;
                        break;
                    }
                    cp = (cp << 6) | (b & 0x3F);
                }
                if (!ok || cp > 0x10FFFF)
                    cp = 0xFFFD;
            }
            i += len;
            if (cp >= 0x2500 && cp < 0x2600)  // box drawing + blocks: always one cell
            {
                Put(cp);
                continue;
            }
            if (cp >= 0x1FB00 && cp < 0x1FC00)  // sextants
            {
                Put(cp);
                continue;
            }
            const int w = CharWidth(cp);
            // zero-width characters and emoji may extend the previous cell
            if ((w == 0 || cp >= 0x1F000 || (cp >= 0x2190 && cp < 0x2C00)) && JoinPrevious(cp))
                continue;
            if (w == 1)
                Put(cp);
            else if (w == 2)
                PutWide(cp);
            continue;
        }
        Control(c);
        ++i;
    }
}

// DEC special graphics (ESC ( 0): what 0x5F-0x7E stand for
static uint32_t DecGraphics(uint8_t c)
{
    static const uint16_t map[32] = { 0x00A0, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0,
                                      0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C,
                                      0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534,
                                      0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7 };
    return c >= 0x5F && c <= 0x7E ? map[c - 0x5F] : c;
}

void Terminal::PutAscii(uint8_t c)
{
    Put((_gl ? _g1Dec : _g0Dec) ? DecGraphics(c) : c);
}

void Terminal::InsertCells(int k)
{
    k = std::min(k, _cols - _x);
    if (k <= 0)
        return;
    Cell* row = Row(_y);
    memmove(row + _x + k, row + _x, sizeof(Cell) * (_cols - _x - k));
    End(_y) = std::min(_cols, std::max(End(_y), _x) + k);
    ClearRow(_y, _x, k);
}

void Terminal::Put(uint32_t cp)
{
    if (_pendingWrap)
    {
        _pendingWrap = false;
        if (_modes.autowrap)
            WrapToNextLine();
    }
    if (_modes.insert)
        InsertCells(1);
    Cell& cell = Row(_y)[_x];
    if (cell.ch & (CF_WIDE | CF_WIDE_TAIL))
    {
        if ((cell.ch & CF_WIDE) && _x + 1 < _cols)
            Row(_y)[_x + 1].ch = ' ';
        if ((cell.ch & CF_WIDE_TAIL) && _x > 0)
            Row(_y)[_x - 1].ch = ' ';
    }
    cell = { cp | _flags, _effFg, _effBg };
    Grow(_y, std::min(_x + 2, _cols));  // +2: a wide one it broke leaves a space on the right
    Dirty(_y);
    if (_x + 1 >= _cols)
        _pendingWrap = true;
    else
        ++_x;
    _lastChar = cp;
}

void Terminal::PutWide(uint32_t cp)
{
    if (_cols < 2)
        return Put(cp);
    if (_pendingWrap || _x + 1 >= _cols)
    {
        _pendingWrap = false;
        if (_modes.autowrap)
        {
            if (_x + 1 >= _cols)
                Row(_y)[_x] = { ' ', _effFg, _effBg }, Grow(_y, _cols), Dirty(_y);  // no room: Reflow drops this cell before a wide one
            WrapToNextLine();
        }
        else
            _x = _cols - 2;
    }
    if (_modes.insert)
        InsertCells(2);
    Cell* row = Row(_y);
    row[_x] = { cp | _flags | CF_WIDE, _effFg, _effBg };
    row[_x + 1] = { CF_WIDE_TAIL, _effFg, _effBg };
    Grow(_y, std::min(_x + 3, _cols));
    Dirty(_y);
    _x += 2;
    if (_x >= _cols)
    {
        _x = _cols - 1;
        _pendingWrap = true;
    }
    _lastChar = cp;
}

// Adds `cp` to the character before the cursor when both form one cluster
// (combining marks, ZWJ sequences, skin tones, flags, U+FE0F).
bool Terminal::JoinPrevious(uint32_t cp)
{
    int x = _pendingWrap ? _x : _x - 1;
    if (x < 0)
        return false;
    Cell* row = Row(_y);
    if ((row[x].ch & CF_WIDE_TAIL) && x > 0)
        --x;
    Cell& c = row[x];
    const uint32_t prev = c.ch & CF_CHAR_MASK;
    const Join kind = JoinKind(prev, cp);
    if (kind == Join::None)
        return false;
    auto seq = ClusterText(prev);
    seq.push_back(static_cast<char32_t>(cp));
    const uint32_t id = InternCluster(seq);
    if (!id)
        return true;  // too long or table full: the rest of the sequence is dropped
    c.ch = (c.ch & ~CF_CHAR_MASK) | id;
    Dirty(_y);
    if (kind == Join::AppendWide && !(c.ch & CF_WIDE) && !_pendingWrap && x + 1 < _cols)
    {
        if ((row[x + 1].ch & CF_WIDE) && x + 2 < _cols)
            row[x + 2].ch = ' ';
        c.ch |= CF_WIDE;
        row[x + 1] = { CF_WIDE_TAIL, c.fg, c.bg };
        Grow(_y, std::min(x + 3, _cols));
        if (_x + 1 >= _cols)
            _pendingWrap = true;
        else
            ++_x;
    }
    return true;
}

void Terminal::Control(uint8_t c)
{
    switch (c)
    {
    case '\r':
        _x = 0;
        _pendingWrap = false;
        break;
    case '\n':
    case '\v':
    case '\f':
        LineFeed();
        if (_modes.lnm || lfReturns.load(std::memory_order_relaxed))
            _x = 0;
        _pendingWrap = false;
        break;
    case '\b':
        if (_pendingWrap)
            _pendingWrap = false;
        else if (_x > 0)
            --_x;
        break;
    case '\t':
    {
        int x = _x + 1;
        while (x < _cols - 1 && !_tabs[x])
            ++x;
        _x = std::min(x, _cols - 1);
        _pendingWrap = false;
        break;
    }
    case 0x0E:  // SO: G1 in use
    case 0x0F:  // SI: G0 in use
        _gl = c == 0x0E;
        UpdateSlow();
        break;
    default:
        break;  // BEL and the rest: nothing to draw
    }
}

void Terminal::LineFeed()
{
    if (_y == _bottom)
        ScrollUp(_top, _bottom, 1);
    else if (_y < _rows - 1)
        ++_y;
}

void Terminal::ReverseIndex()
{
    if (_y == _top)
        ScrollDown(_top, _bottom, 1);
    else if (_y > 0)
        --_y;
}

void Terminal::ClearCells(Cell* c, int n)
{
    const Cell blank{ ' ', _fg, _bg };
    std::fill(c, c + n, blank);
}

void Terminal::ClearRow(int y, int x, int n)
{
    Dirty(y);
    const Cell blank{ ' ', _fg, _bg };
    Cell* row = Row(y);
    int& e = End(y);
    Cell& rb = RowBlank(y);
    if (rb.ch == blank.ch && rb.fg == blank.fg && rb.bg == blank.bg)
    {
        if (x + n >= e)  // from x on everything is blank now: only [x, End) needs writing
        {
            std::fill(row + x, row + std::max(x, e), blank);
            e = std::min(e, x);
        }
        else
            std::fill(row + x, row + x + n, blank);
    }
    else if (x == 0 && n >= _cols)
    {
        std::fill(row, row + _cols, blank);
        e = 0;
        rb = blank;
    }
    else
    {
        std::fill(row + x, row + x + n, blank);
        e = std::max(e, x + n);
    }
}

void Terminal::DirtyAll()
{
    _mainEnd.assign(_rows, _cols);
    _altEnd.assign(_rows, _cols);
    _mainRowBlank.assign(_rows, Cell{ ' ', _scheme.fg, _scheme.bg });
    _altRowBlank = _mainRowBlank;
    _end = _modes.altScreen ? &_altEnd : &_mainEnd;
    _rowBlank = _modes.altScreen ? &_altRowBlank : &_mainRowBlank;
    _rowStamp.assign(_rows, _stamp);
}

void Terminal::ScrollUp(int top, int bottom, int n)
{
    n = std::min(n, bottom - top + 1);
    if (n <= 0)
        return;
    auto& map = *_rowMap;
    // lines leaving the whole main screen go to history
    if (!_modes.altScreen && top == 0 && bottom == _rows - 1)
    {
        for (int k = 0; k < n; ++k)
        {
            // cells from End on are the row's blank: when that blank is a plain space, the trim starts there
            const Cell& b = RowBlank(k);
            const bool plain = b.ch == ' ' && b.bg == _scheme.bg;
            PushHistory(Row(k), Wrapped(k), plain ? End(k) : _cols);
        }
        TrimHistory();
        if (_viewOffset)
            _viewOffset = std::min<int>(_viewOffset + n, static_cast<int>(_history.size()));
    }
    std::rotate(map.begin() + top, map.begin() + top + n, map.begin() + bottom + 1);
    DirtyRows(top, bottom);
    for (int y = bottom - n + 1; y <= bottom; ++y)
    {
        ClearRow(y, 0, _cols);
        Wrapped(y) = 0;
    }
    if (top > 0)
        Wrapped(top - 1) = 0;  // what went on below it scrolled away
}

// a row leaving the screen; a wrapped one keeps all its cells (spaces at the edge are part of the text)
void Terminal::PushHistory(const Cell* row, bool wrapped, int end)
{
    int len = wrapped ? _cols : std::min(end, _cols);
    if (!wrapped)
        while (len > 0 && row[len - 1].ch == ' ' && row[len - 1].bg == _scheme.bg)
            --len;
    _history.emplace_back(row, row + len);
    _historyWrap.push_back(wrapped ? 1 : 0);
}

void Terminal::TrimHistory()
{
    while (_history.size() > _historyMax)
    {
        _history.pop_front();
        _historyWrap.pop_front();
        ++_trimmed;
    }
}

void Terminal::ScrollDown(int top, int bottom, int n)
{
    n = std::min(n, bottom - top + 1);
    if (n <= 0)
        return;
    auto& map = *_rowMap;
    std::rotate(map.begin() + top, map.begin() + bottom + 1 - n, map.begin() + bottom + 1);
    DirtyRows(top, bottom);
    for (int y = top; y < top + n; ++y)
    {
        ClearRow(y, 0, _cols);
        Wrapped(y) = 0;
    }
    Wrapped(bottom) = 0;  // what went on below it was pushed out
}

void Terminal::EraseInDisplay(int mode)
{
    if (mode == 0)
    {
        ClearRow(_y, _x, _cols - _x);
        Wrapped(_y) = 0;
        for (int y = _y + 1; y < _rows; ++y)
            ClearRow(y, 0, _cols), Wrapped(y) = 0;
    }
    else if (mode == 1)
    {
        for (int y = 0; y < _y; ++y)
            ClearRow(y, 0, _cols), Wrapped(y) = 0;
        ClearRow(_y, 0, std::min(_x + 1, _cols));
    }
    else if (mode == 2)
    {
        for (int y = 0; y < _rows; ++y)
            ClearRow(y, 0, _cols), Wrapped(y) = 0;
    }
    else if (mode == 3)
    {
        _trimmed += static_cast<int>(_history.size());
        DirtyRows(0, _rows - 1);  // a view scrolled back shows other lines now
        _history.clear();
        _historyWrap.clear();
        _viewOffset = 0;
    }
}

void Terminal::EraseInLine(int mode)
{
    Cell* row = Row(_y);
    if (mode == 0)
        ClearRow(_y, _x, _cols - _x), Wrapped(_y) = 0;
    else if (mode == 1)
        ClearRow(_y, 0, std::min(_x + 1, _cols));
    else if (mode == 2)
        ClearRow(_y, 0, _cols), Wrapped(_y) = 0;
}

void Terminal::ClampCursor()
{
    _x = std::clamp(_x, 0, _cols - 1);
    _y = std::clamp(_y, 0, _rows - 1);
}

void Terminal::UpdateEffectiveColors()
{
    // bold brightens the 8 basic colors and the default one, faint goes halfway to the background
    uint32_t fg = (_flags & CF_BOLD) ? _fgBright : _fg;
    if (_flags & CF_FAINT)
        fg = ((fg >> 1) & 0x7F7F7F) + ((_bg >> 1) & 0x7F7F7F);
    _effFg = _inverse ? _bg : fg;
    _effBg = _inverse ? fg : _bg;
    if (_hidden)
        _effFg = _effBg;
}

size_t Terminal::Escape(const uint8_t* p, size_t n)
{
    if (n < 2)
        return 0;
    switch (p[1])
    {
    case '[':
        return Csi(p, n);
    case ']':
        return Osc(p, n);
    case 'P':  // DCS
    case '_':  // APC
    case '^':  // PM
    case 'X':  // SOS
        return Dcs(p, n);
    case '7':
        _saved = { _x, _y, _fg, _fgBright, _bg, _flags, _inverse, _g0Dec, _g1Dec, _gl };
        return 2;
    case '8':
        _x = _saved.x, _y = _saved.y, _fg = _saved.fg, _fgBright = _saved.fgBright, _bg = _saved.bg,
        _flags = _saved.flags;
        _inverse = _saved.inverse;
        _g0Dec = _saved.g0Dec, _g1Dec = _saved.g1Dec, _gl = _saved.gl;
        UpdateSlow();
        if (!_fg && !_bg)
            _fg = _scheme.fg, _fgBright = _scheme.bright, _bg = _scheme.bg;
        UpdateEffectiveColors();
        _pendingWrap = false;
        ClampCursor();
        return 2;
    case 'M':
        ReverseIndex();
        _pendingWrap = false;
        return 2;
    case 'D':
        LineFeed();
        _pendingWrap = false;
        return 2;
    case 'E':
        LineFeed();
        _x = 0;
        _pendingWrap = false;
        return 2;
    case 'H':
        _tabs[_x] = true;
        return 2;
    case 'c':  // RIS
    {
        const bool alt = _modes.altScreen;
        if (alt)
            SetAltScreen(false, false);
        _modes = TerminalModes{};
        _g0Dec = _g1Dec = false, _gl = 0;
        UpdateSlow();
        _cursorSet = 0;
        _cursorBlinkSet = -1;
        _fg = _scheme.fg, _fgBright = _scheme.bright, _bg = _scheme.bg, _flags = 0, _inverse = _hidden = false;
        UpdateEffectiveColors();
        _top = 0, _bottom = _rows - 1;
        _x = _y = 0;
        _pendingWrap = false;
        EraseInDisplay(2);
        EraseInDisplay(3);
        return 2;
    }
    case '(':
    case ')':
    case '*':
    case '+':
    case '#':
    case ' ':
    case '%':
        if (n < 3)
            return 0;
        if (p[1] == '(' || p[1] == ')')  // G0 / G1: DEC special graphics ('0') or ASCII (anything else)
        {
            (p[1] == '(' ? _g0Dec : _g1Dec) = p[2] == '0';
            UpdateSlow();
        }
        if (p[1] == '#' && p[2] == '8')  // DECALN: fill with E
        {
            DirtyAll();
            for (int y = 0; y < _rows; ++y)
                for (int x = 0; x < _cols; ++x)
                    Row(y)[x] = { 'E', _scheme.fg, _scheme.bg };
        }
        return 3;
    default:
        return 2;  // ESC = / ESC > / ESC \ and unknown: ignored
    }
}

// ESC [ digits/; m with only 0, 38;2;r;g;b, 48;2;r;g;b, 39, 49. Anything else (or an
// incomplete sequence) returns 0 and goes through the general CSI parser.
// What TermRender (and programs like it) send, cell after cell: an optional 24-bit color (ESC[38;2;r;g;bm,
// ESC[48;2;r;g;bm or both in one), one glyph of one cell (printable ASCII or U+2500..U+25FF: box drawing and
// blocks, 1-3 bytes of UTF-8), and cursor jumps forward (ESC[nC). Written straight into the row in one loop:
// the row is found once, numbers are read in a line, no state machine. Anything else (another SGR, a wide
// glyph or a wide cell under it, the end of the row, bold/faint/inverse/hidden, a piece cut at the end of the
// write) stops it where it is and the general parser goes on from there, so the screen ends up the same.
// Returns the bytes used (0: nothing here for it).
size_t Terminal::FastRun(const uint8_t* p, size_t n)
{
    if (!fastRun || _pendingWrap || _inverse || _hidden || (_flags & (CF_BOLD | CF_FAINT)) || _x < 0 || _x >= _cols)
        return 0;
    Cell* row = Row(_y);
    int* end = &End(_y);
    int e = *end;  // kept in a register; stored back on a row change and at the end
    uint64_t* rs = &_rowStamp[_y];
    const uint64_t stamp = _stamp;
    const int cols = _cols;
    const uint32_t flags = _flags;
    int x = _x, y = _y;
    uint32_t fg = _fg, fgBright = _fgBright, bg = _bg, last = 0;
    bool colors = false, wrote = false, wrap = false;
    size_t i = 0;
    while (i < n)
    {
        uint8_t c = p[i];
        if (c == 0x1B && i + 48 <= n && p[i + 1] == '[' && (p[i + 2] == '3' || p[i + 2] == '4') && p[i + 3] == '8' &&
            p[i + 4] == ';' && p[i + 5] == '2' && p[i + 6] == ';')
        {
            // the exact shapes TermRender sends: ESC[38;2;r;g;bm, ESC[48;2;r;g;bm, ESC[38;2;r;g;b;48;2;r;g;bm,
            // read with no loops (48 bytes are there: the longest is 37)
            size_t j = i + 7;
            auto num = [&](uint32_t& out) {
                unsigned d = p[j] - '0';
                if (d > 9)
                    return false;
                uint32_t v = d;
                ++j;
                if ((d = p[j] - '0') <= 9)
                {
                    v = v * 10 + d, ++j;
                    if ((d = p[j] - '0') <= 9)
                        v = v * 10 + d, ++j;
                }
                out = v;
                return v <= 255;
            };
            uint32_t r, g, b;
            if (!num(r) || p[j] != ';' || (++j, !num(g)) || p[j] != ';' || (++j, !num(b)))
                break;
            const uint32_t rgb1 = (r << 16) | (g << 8) | b;
            const bool first38 = p[i + 2] == '3';
            if (p[j] == 'm')
            {
                if (first38)
                    fg = fgBright = rgb1;
                else
                    bg = rgb1;
                colors = true;
                i = j + 1;
                continue;
            }
            if (!first38 || p[j] != ';' || p[j + 1] != '4' || p[j + 2] != '8' || p[j + 3] != ';' || p[j + 4] != '2' ||
                p[j + 5] != ';')
                break;
            j += 6;
            if (!num(r) || p[j] != ';' || (++j, !num(g)) || p[j] != ';' || (++j, !num(b)) || p[j] != 'm')
                break;
            fg = fgBright = rgb1;
            bg = (r << 16) | (g << 8) | b;
            colors = true;
            i = j + 1;
            continue;
        }
        if (c == 0x1B)
        {
            if (i + 2 >= n || p[i + 1] != '[')
                break;
            // up to 10 numbers of 1-3 digits split by ';', then the final byte
            int v[10];
            int count = 0;
            size_t j = i + 2;
            bool ok = true;
            for (;;)
            {
                int num = 0, digits = 0;
                while (j < n && p[j] >= '0' && p[j] <= '9' && digits < 4)
                    num = num * 10 + (p[j++] - '0'), ++digits;
                if (j >= n || digits == 4 || count == 10)
                {
                    ok = false;
                    break;
                }
                v[count++] = num;
                if (p[j] != ';')
                    break;
                ++j;
            }
            if (!ok)
                break;
            const uint8_t final = p[j];
            if (final == 'm')
            {
                uint32_t nfg = fg, nfgb = fgBright, nbg = bg;
                for (int k = 0; k < count && ok; k += 5)
                {
                    if (k + 4 < count && (v[k] == 38 || v[k] == 48) && v[k + 1] == 2 && v[k + 2] <= 255 &&
                        v[k + 3] <= 255 && v[k + 4] <= 255)
                    {
                        const uint32_t rgb = (static_cast<uint32_t>(v[k + 2]) << 16) | (v[k + 3] << 8) | v[k + 4];
                        if (v[k] == 38)
                            nfg = nfgb = rgb;
                        else
                            nbg = rgb;
                    }
                    else
                        ok = false;  // another SGR (reset, attributes...): the general parser
                }
                if (!ok)
                    break;
                fg = nfg, fgBright = nfgb, bg = nbg;
                colors = true;
                i = j + 1;
                continue;
            }
            if (final == 'C' && count == 1)
            {
                x = std::min(x + (v[0] > 0 ? v[0] : 1), cols - 1);  // as CUF: no wrap, stops at the edge
                i = j + 1;
                continue;
            }
            if (final == 'H' && count <= 2)
            {
                // as CUP: row;column from 1 (0 or missing = 1), kept inside the screen
                y = std::clamp((v[0] > 0 ? v[0] : 1) - 1, 0, _rows - 1);
                x = std::clamp((count > 1 && v[1] > 0 ? v[1] : 1) - 1, 0, cols - 1);
                row = Row(y);
                *end = e;
                end = &End(y);
                e = *end;
                rs = &_rowStamp[y];
                i = j + 1;
                continue;
            }
            break;
        }
        uint32_t cp;
        size_t len;
        if (c >= 0x20 && c < 0x7F)
            cp = c, len = 1;
        else if (c == 0xE2 && i + 2 < n && p[i + 1] >= 0x94 && p[i + 1] <= 0x97 && (p[i + 2] & 0xC0) == 0x80)
            cp = 0x2000 | ((p[i + 1] & 0x3F) << 6) | (p[i + 2] & 0x3F), len = 3;  // U+2500..U+25FF: always one cell
        else
            break;
        Cell& cell = row[x];
        if (cell.ch & (CF_WIDE | CF_WIDE_TAIL))
            break;
        cell.ch = cp | flags;
        cell.fg = fg;  // no bold/faint/inverse/hidden here: the effective colors are these
        cell.bg = bg;
        if (x >= e)
            e = x + 1;
        *rs = stamp;
        last = cp;
        wrote = true;
        i += len;
        if (x + 1 >= cols)
        {
            wrap = true;  // as Put: the cursor stays on the last column until the next glyph
            break;
        }
        ++x;
    }
    *end = e;
    if (!i)
        return 0;
    _x = x;
    _y = y;
    _pendingWrap = wrap;
    if (colors)
    {
        _fg = fg, _fgBright = fgBright, _bg = bg;
        _effFg = fg, _effBg = bg;
    }
    if (wrote)
        _lastChar = last;
    return i;
}

size_t Terminal::FastSgr(const uint8_t* p, size_t n)
{
    int vals[16];
    int count = 0;
    int cur = 0;
    size_t i = 2;
    for (;; ++i)
    {
        if (i >= n)
            return 0;
        const uint8_t c = p[i];
        if (c >= '0' && c <= '9')
            cur = cur * 10 + (c - '0');
        else if (c == ';')
        {
            if (count == 15)
                return 0;
            vals[count++] = cur;
            cur = 0;
        }
        else if (c == 'm')
        {
            vals[count++] = cur;
            break;
        }
        else
            return 0;
    }
    uint32_t fg = _fg, fgBright = _fgBright, bg = _bg;
    bool reset = false;
    for (int k = 0; k < count;)
    {
        const int v = vals[k];
        if ((v == 38 || v == 48) && k + 4 < count && vals[k + 1] == 2)
        {
            if (vals[k + 2] > 255 || vals[k + 3] > 255 || vals[k + 4] > 255)
                return 0;
            const uint32_t rgb = (static_cast<uint32_t>(vals[k + 2]) << 16) | (vals[k + 3] << 8) | vals[k + 4];
            if (v == 38)
                fg = fgBright = rgb;
            else
                bg = rgb;
            k += 5;
        }
        else if (v == 0)
        {
            reset = true;
            fg = _scheme.fg, fgBright = _scheme.bright, bg = _scheme.bg;
            ++k;
        }
        else if (v == 39)
            fg = _scheme.fg, fgBright = _scheme.bright, ++k;
        else if (v == 49)
            bg = _scheme.bg, ++k;
        else
            return 0;
    }
    if (reset)
    {
        _flags = 0;
        _inverse = _hidden = false;
    }
    _fg = fg;
    _fgBright = fgBright;
    _bg = bg;
    if (_inverse || _hidden || (_flags & (CF_BOLD | CF_FAINT)))
        UpdateEffectiveColors();
    else
    {
        _effFg = fg;
        _effBg = bg;
    }
    return i + 1;
}

size_t Terminal::Osc(const uint8_t* p, size_t n)
{
    size_t end = 0, used = 0;
    for (size_t i = 2; i < n; ++i)
    {
        if (p[i] == 0x07)
        {
            end = i;
            used = i + 1;
            break;
        }
        if (p[i] == 0x1B)
        {
            if (i + 1 >= n)
                return 0;
            end = i;
            used = i + (p[i + 1] == '\\' ? 2 : 1);
            break;
        }
    }
    if (!used)
        return 0;
    const char* s = reinterpret_cast<const char*>(p + 2);
    const size_t len = end - 2;
    size_t semi = 0;
    while (semi < len && s[semi] != ';')
        ++semi;
    if (semi < len)
    {
        const std::string num(s, semi);
        if (num == "0" || num == "2")
        {
            _title = CleanTitle(Utf8ToWide(s + semi + 1, std::min<size_t>(len - semi - 1, 4096)));
            titleChanged = true;
        }
        else if (num == "52")
            CopyRequest(s + semi + 1, len - semi - 1);
        else if (num == "50")
            FontRequest(std::string(s + semi + 1, std::min<size_t>(len - semi - 1, 256)));
        else if (num == "8")
            ;  // hyperlinks: the text shows as plain text (opening them is not done yet)
        else
            ColorQuery(num, std::string(s + semi + 1, len - semi - 1));
    }
    return used;
}

// OSC 52 ; targets ; base64. Only writing: a program reading the clipboard ("?") gets no answer.
void Terminal::CopyRequest(const char* s, size_t n)
{
    size_t i = 0;
    while (i < n && s[i] != ';')
        ++i;
    if (i >= n)
        return;
    std::string out;
    uint32_t acc = 0;
    int bits = 0;
    for (++i; i < n; ++i)
    {
        const char c = s[i];
        int v;
        if (c >= 'A' && c <= 'Z')
            v = c - 'A';
        else if (c >= 'a' && c <= 'z')
            v = c - 'a' + 26;
        else if (c >= '0' && c <= '9')
            v = c - '0' + 52;
        else if (c == '+')
            v = 62;
        else if (c == '/')
            v = 63;
        else if (c == '=')
            break;
        else if (c == '\r' || c == '\n')
            continue;
        else
            return;  // "?" or not base64
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8)
        {
            bits -= 8;
            out.push_back(static_cast<char>((acc >> bits) & 255));
        }
    }
    if (out.empty())
        return;
    _clipboard = Utf8ToWide(out.data(), out.size());
    _hasClipboard = true;
    clipboardChanged = true;
}

// OSC 50 ; font ST (xterm): "?" asks which one; otherwise "[xft:]Family[:size=N]", "size=N" or just "N" (points).
// Nothing changes here: the window asks the user and fits it to the pane (TakeRequest).
void Terminal::FontRequest(const std::string& arg)
{
    if (arg == "?")
    {
        char size[32];
        snprintf(size, sizeof(size), ":size=%g", _fontPt);
        _replies += "\x1b]50;" + WideToUtf8(_fontName) + size + "\x1b\\";
        return;
    }
    std::string a = arg.rfind("xft:", 0) == 0 ? arg.substr(4) : arg;
    double pt = 0;
    std::string family;
    size_t at = 0;
    while (at <= a.size())
    {
        const size_t colon = std::min(a.find(':', at), a.size());
        const std::string part = a.substr(at, colon - at);
        if (part.rfind("size=", 0) == 0)
            pt = atof(part.c_str() + 5);
        else if (!part.empty() && family.empty() && part.find('=') == std::string::npos)
        {
            char* end = nullptr;
            const double v = strtod(part.c_str(), &end);
            if (end && !*end)
                pt = v;
            else
                family = part;
        }
        at = colon + 1;
    }
    if (pt > 0 && pt <= 200)
        _request.pt = pt;
    family.erase(std::remove_if(family.begin(), family.end(), [](char c) { return static_cast<uint8_t>(c) < 0x20 || c == 0x7F; }),
                 family.end());
    if (!family.empty())
        _request.font = Utf8ToWide(family.data(), std::min<size_t>(family.size(), 64));
    if (_request.pt > 0 || !_request.font.empty())
    {
        _hasRequest = true;
        requestChanged = true;
    }
}

// CSI t (XTWINOPS): sizes are answered; a new size is a request for the window (TakeRequest). The window itself
// never moves or grows: the pane keeps its size and the font changes so the grid fits.
void Terminal::WindowOp(const int* params, int count)
{
    const int op = count > 0 && params[0] > 0 ? params[0] : 0;
    auto arg = [&](int k) { return k < count && params[k] > 0 ? params[k] : 0; };
    switch (op)
    {
    case 8:  // rows ; columns (0 = as now)
        if (arg(1) || arg(2))
        {
            _request.rows = arg(1);
            _request.cols = arg(2);
            _hasRequest = true;
            requestChanged = true;
        }
        break;
    case 14:  // text area in pixels: CSI 4 ; height ; width t
        if (_cellPxW > 0)
            _replies += "\x1b[4;" + std::to_string(_rows * _cellPxH) + ";" + std::to_string(_cols * _cellPxW) + "t";
        break;
    case 16:  // cell in pixels: CSI 6 ; height ; width t
        if (_cellPxW > 0)
            _replies += "\x1b[6;" + std::to_string(_cellPxH) + ";" + std::to_string(_cellPxW) + "t";
        break;
    case 18:  // text area in cells: CSI 8 ; rows ; columns t
    case 19:
        _replies += "\x1b[" + std::string(op == 18 ? "8;" : "9;") + std::to_string(_rows) + ";" +
                    std::to_string(_cols) + "t";
        break;
    default:
        if (op >= 24)  // DECSLPP: lines per page
        {
            _request.rows = op;
            _hasRequest = true;
            requestChanged = true;
        }
        break;  // 1-7 (move, raise...), 9-11, 20-23 (titles): not for programs here
    }
}

int Terminal::ModeState(int mode, bool priv)
{
    auto st = [](bool on) { return on ? 1 : 2; };
    if (!priv)
        return mode == 4 ? st(_modes.insert) : mode == 20 ? st(_modes.lnm) : 0;
    switch (mode)
    {
    case 1: return st(_modes.appCursorKeys);
    case 7: return st(_modes.autowrap);
    case 25: return st(_modes.cursorVisible);
    case 47:
    case 1047:
    case 1049: return st(_modes.altScreen);
    case 1000:
    case 1002:
    case 1003: return st(_modes.mouseTracking == mode);
    case 1004: return st(_modes.focusEvents);
    case 1006: return st(_modes.mouseSgr);
    case 2004: return st(_modes.bracketedPaste);
    case 2026: return st(_modes.sync);
    default: return 0;
    }
}

void Terminal::SetPixelInfo(int cellW, int cellH, const std::wstring& font, double pt)
{
    std::lock_guard lock(_lock);
    _cellPxW = cellW, _cellPxH = cellH;
    _fontName = font;
    _fontPt = pt;
}

bool Terminal::TakeRequest(ConfigRequest& out)
{
    std::lock_guard lock(_lock);
    if (!_hasRequest)
        return false;
    out = _request;
    _request = {};
    _hasRequest = false;
    return true;
}

bool Terminal::TakeClipboard(std::wstring& text)
{
    std::lock_guard lock(_lock);
    if (!_hasClipboard)
        return false;
    text.swap(_clipboard);
    _clipboard.clear();
    _hasClipboard = false;
    return true;
}

void Terminal::ColorQuery(const std::string& num, const std::string& arg)
{
    auto reply = [&](const std::string& head, uint32_t c) {
        char buf[64];
        const unsigned r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
        snprintf(buf, sizeof(buf), "rgb:%02x%02x/%02x%02x/%02x%02x", r, r, g, g, b, b);
        _replies += "\x1b]" + head + ";" + buf + "\x1b\\";
    };
    if (num == "10" || num == "12")
    {
        if (arg == "?")
            reply(num, _scheme.fg);
    }
    else if (num == "11")
    {
        if (arg == "?")
            reply(num, _scheme.bg);
    }
    else if (num == "4")
    {
        const size_t semi = arg.find(';');
        if (semi != std::string::npos && arg.substr(semi + 1) == "?")
        {
            const int i = atoi(arg.c_str());
            if (i >= 0 && i < 256)
                reply("4;" + std::to_string(i), Palette(i));
        }
    }
}

size_t Terminal::Dcs(const uint8_t* p, size_t n)
{
    for (size_t i = 2; i + 1 < n; ++i)
        if (p[i] == 0x1B && p[i + 1] == '\\')
            return i + 2;
    return 0;
}

size_t Terminal::Csi(const uint8_t* p, size_t n)
{
    int params[32];
    uint8_t colon[32];  // 1 = this parameter followed a ':' (sub-parameter)
    int count = 0;
    int cur = -1;
    uint8_t priv = 0, inter = 0;
    bool nextIsColon = false;
    size_t i = 2;
    if (i < n && p[i] >= '<' && p[i] <= '?')
        priv = p[i++];
    for (; i < n; ++i)
    {
        const uint8_t c = p[i];
        if (c >= '0' && c <= '9')
        {
            cur = (cur < 0 ? 0 : cur) * 10 + (c - '0');
            if (cur > 65535)
                cur = 65535;
        }
        else if (c == ';' || c == ':')
        {
            if (count < 32)
            {
                colon[count] = nextIsColon;
                params[count++] = cur;
            }
            cur = -1;
            nextIsColon = c == ':';
        }
        else if (c >= 0x20 && c <= 0x2F)
            inter = c;
        else if (c >= 0x40 && c <= 0x7E)
        {
            if (count < 32 && (cur >= 0 || count > 0))
            {
                colon[count] = nextIsColon;
                params[count++] = cur;
            }
            break;
        }
        else if (c < 0x20)
            Control(c);  // controls inside a sequence are executed
        else
            return i + 1;  // malformed: drop it
    }
    if (i >= n)
        return 0;
    const uint8_t final = p[i];
    const size_t used = i + 1;
    auto P = [&](int k, int def) { return (k < count && params[k] > 0) ? params[k] : def; };
    auto P0 = [&](int k) { return (k < count && params[k] > 0) ? params[k] : 0; };

    if (priv == '?')
    {
        if (final == 'h' || final == 'l')
            for (int k = 0; k < count; ++k)
                SetMode(params[k], true, final == 'h');
        else if (inter == '$' && final == 'p')  // DECRQM: is this mode on?
            _replies += "\x1b[?" + std::to_string(P0(0)) + ";" + std::to_string(ModeState(P0(0), true)) + "$y";
        else if (final == 'n' && P0(0) == 6)  // DECXCPR: cursor position (with the page, always 1)
            _replies += "\x1b[?" + std::to_string(_y + 1) + ";" + std::to_string(std::min(_x, _cols - 1) + 1) + ";1R";
        return used;
    }
    if (priv == '>')
    {
        if (final == 'c')
            _replies += "\x1b[>0;10;1c";
        else if (final == 'q' && P0(0) == 0)  // XTVERSION
            _replies += "\x1bP>|FastTerm\x1b\\";
        return used;  // modifyOtherKeys and the rest: ignored
    }
    if (priv)
        return used;
    if (inter)
    {
        if (inter == '!' && final == 'p')  // DECSTR soft reset
        {
            _modes.cursorVisible = true;
            _modes.autowrap = true;
            _modes.insert = false;
            _g0Dec = _g1Dec = false, _gl = 0;
            UpdateSlow();
            _top = 0, _bottom = _rows - 1;
            _fg = _scheme.fg, _fgBright = _scheme.bright, _bg = _scheme.bg, _flags = 0, _inverse = _hidden = false;
            UpdateEffectiveColors();
        }
        if (inter == '$' && final == 'p')  // DECRQM for ANSI modes (IRM 4, LNM 20)
            _replies += "\x1b[" + std::to_string(P0(0)) + ";" + std::to_string(ModeState(P0(0), false)) + "$y";
        if (inter == '$' && final == '|' && P0(0) > 0)  // DECSCPP: columns per page
        {
            _request.cols = P0(0);
            _hasRequest = true;
            requestChanged = true;
        }
        if (inter == ' ' && final == 'q')  // DECSCUSR: shape, and odd = blinking, even = steady
        {
            const int n = P0(0);
            _cursorSet = n == 0 ? 0 : n <= 2 ? CURSOR_BLOCK : n <= 4 ? CURSOR_UNDERLINE : n <= 6 ? CURSOR_BAR : _cursorSet;
            if (n <= 6)
                _cursorBlinkSet = n == 0 ? -1 : (n & 1) ? 1 : 0;
        }
        return used;
    }

    switch (final)
    {
    case 'm':
        Sgr(params, colon, count);
        return used;
    case 'H':
    case 'f':
        _y = P(0, 1) - 1;
        _x = P(1, 1) - 1;
        break;
    case 'A':
        _y = std::max(_y >= _top ? _top : 0, _y - P(0, 1));
        break;
    case 'B':
    case 'e':
        _y = std::min(_y <= _bottom ? _bottom : _rows - 1, _y + P(0, 1));
        break;
    case 'C':
    case 'a':
        _x += P(0, 1);
        break;
    case 'D':
        _x -= P(0, 1);
        break;
    case 'E':
        _y = std::min(_rows - 1, _y + P(0, 1));
        _x = 0;
        break;
    case 'F':
        _y = std::max(0, _y - P(0, 1));
        _x = 0;
        break;
    case 'G':
    case '`':
        _x = P(0, 1) - 1;
        break;
    case 'd':
        _y = P(0, 1) - 1;
        break;
    case 'J':
        EraseInDisplay(P0(0));
        return used;
    case 'K':
        EraseInLine(P0(0));
        return used;
    case 'X':
        ClearRow(_y, _x, std::min(P(0, 1), _cols - _x));
        return used;
    case '@':
        InsertCells(P(0, 1));
        break;
    case 'P':
    {
        const int k = std::min(P(0, 1), _cols - _x);
        Cell* row = Row(_y);
        memmove(row + _x, row + _x + k, sizeof(Cell) * (_cols - _x - k));
        ClearRow(_y, _cols - k, k);
        break;
    }
    case 'L':
        if (_y >= _top && _y <= _bottom)
            ScrollDown(_y, _bottom, P(0, 1));
        _x = 0;
        break;
    case 'M':
        if (_y >= _top && _y <= _bottom)
        {
            // like ScrollUp but never into history
            const int k = std::min(P(0, 1), _bottom - _y + 1);
            auto& map = *_rowMap;
            std::rotate(map.begin() + _y, map.begin() + _y + k, map.begin() + _bottom + 1);
            DirtyRows(_y, _bottom);
            for (int y = _bottom - k + 1; y <= _bottom; ++y)
                ClearRow(y, 0, _cols);
        }
        _x = 0;
        break;
    case 'S':
        ScrollUp(_top, _bottom, P(0, 1));
        return used;
    case 'T':
        ScrollDown(_top, _bottom, P(0, 1));
        return used;
    case 'I':
        for (int k = P(0, 1); k > 0; --k)
        {
            int x = _x + 1;
            while (x < _cols - 1 && !_tabs[x])
                ++x;
            _x = std::min(x, _cols - 1);
        }
        break;
    case 'Z':
        for (int k = P(0, 1); k > 0; --k)
        {
            int x = _x - 1;
            while (x > 0 && !_tabs[x])
                --x;
            _x = std::max(x, 0);
        }
        break;
    case 'g':
        if (P0(0) == 3)
            std::fill(_tabs.begin(), _tabs.end(), false);
        else
            _tabs[std::min(_x, _cols - 1)] = false;
        return used;
    case 'b':  // REP: repeat the last character
        for (int k = std::min(P(0, 1), _cols * _rows); k > 0; --k)
            CharWidth(_lastChar) == 2 ? PutWide(_lastChar) : Put(_lastChar);
        return used;
    case 'r':
    {
        const int top = P(0, 1) - 1, bottom = P(1, _rows) - 1;
        if (top < bottom && bottom < _rows)
        {
            _top = top;
            _bottom = bottom;
            _x = _y = 0;
        }
        break;
    }
    case 's':
        _saved = { _x, _y, _fg, _fgBright, _bg, _flags, _inverse };
        return used;
    case 'u':
        _x = _saved.x, _y = _saved.y;
        break;
    case 'n':
        if (P0(0) == 5)
            _replies += "\x1b[0n";
        else if (P0(0) == 6)
            _replies += "\x1b[" + std::to_string(_y + 1) + ";" + std::to_string(std::min(_x, _cols - 1) + 1) + "R";
        return used;
    case 'c':
        if (P0(0) == 0)
            _replies += "\x1b[?61;6;7;22;23;24;28;32;42c";
        return used;
    case 'h':
    case 'l':
        for (int k = 0; k < count; ++k)
            SetMode(params[k], false, final == 'h');
        return used;
    case 't':
        WindowOp(params, count);
        return used;
    default:
        return used;
    }
    _pendingWrap = false;
    ClampCursor();
    return used;
}

void Terminal::Sgr(const int* params, const uint8_t* colon, int count)
{
    if (count == 0)
    {
        _fg = _scheme.fg, _fgBright = _scheme.bright, _bg = _scheme.bg, _flags = 0, _inverse = _hidden = false;
        UpdateEffectiveColors();
        return;
    }
    for (int k = 0; k < count; ++k)
    {
        const int v = params[k] < 0 ? 0 : params[k];
        switch (v)
        {
        case 0:
            _fg = _scheme.fg, _fgBright = _scheme.bright, _bg = _scheme.bg, _flags = 0, _inverse = _hidden = false;
            break;
        case 1: _flags |= CF_BOLD; break;
        case 2: _flags |= CF_FAINT; break;
        case 3: _flags |= CF_ITALIC; break;
        case 4:
            if (k + 1 < count && colon[k + 1])
            {
                ++k;
                if (params[k] > 0)
                    _flags |= CF_UNDERLINE;
                else
                    _flags &= ~CF_UNDERLINE;
            }
            else
                _flags |= CF_UNDERLINE;
            break;
        case 7: _inverse = true; break;
        case 8: _hidden = true; break;
        case 9: _flags |= CF_STRIKE; break;
        case 21: _flags |= CF_UNDERLINE; break;
        case 22: _flags &= ~(CF_BOLD | CF_FAINT); break;
        case 23: _flags &= ~CF_ITALIC; break;
        case 24: _flags &= ~CF_UNDERLINE; break;
        case 27: _inverse = false; break;
        case 28: _hidden = false; break;
        case 29: _flags &= ~CF_STRIKE; break;
        case 39: _fg = _scheme.fg, _fgBright = _scheme.bright; break;
        case 49: _bg = _scheme.bg; break;
        case 38:
        case 48:
        case 58:
        {
            uint32_t color = 0;
            bool ok = false;
            if (k + 1 < count && colon[k + 1])
            {
                // 38:2::r:g:b, 38:2:r:g:b or 38:5:n
                int sub[6];
                int ns = 0;
                while (k + 1 < count && colon[k + 1] && ns < 6)
                    sub[ns++] = params[++k];
                if (ns >= 2 && sub[0] == 5)
                    color = Palette(std::clamp(sub[1], 0, 255)), ok = true;
                else if (ns >= 4 && sub[0] == 2)
                {
                    const int* rgb = ns >= 5 ? sub + 2 : sub + 1;
                    color = (std::clamp(rgb[0], 0, 255) << 16) | (std::clamp(rgb[1], 0, 255) << 8) |
                            std::clamp(rgb[2], 0, 255);
                    ok = true;
                }
            }
            else if (k + 1 < count)
            {
                const int mode = params[k + 1];
                if (mode == 5 && k + 2 < count)
                {
                    color = Palette(std::clamp(params[k + 2], 0, 255));
                    ok = true;
                    k += 2;
                }
                else if (mode == 2 && k + 4 < count)
                {
                    color = (std::clamp(params[k + 2], 0, 255) << 16) | (std::clamp(params[k + 3], 0, 255) << 8) |
                            std::clamp(params[k + 4], 0, 255);
                    ok = true;
                    k += 4;
                }
                else
                    k = count;
            }
            if (ok && v == 38)
                _fg = _fgBright = color;
            else if (ok && v == 48)
                _bg = color;
            break;
        }
        default:
            if (v >= 30 && v <= 37)
                _fg = _scheme.c[v - 30], _fgBright = _scheme.c[v - 30 + 8];
            else if (v >= 40 && v <= 47)
                _bg = _scheme.c[v - 40];
            else if (v >= 90 && v <= 97)
                _fg = _fgBright = _scheme.c[v - 90 + 8];
            else if (v >= 100 && v <= 107)
                _bg = _scheme.c[v - 100 + 8];
            break;  // blink, fonts, etc.: ignored
        }
    }
    UpdateEffectiveColors();
}

void Terminal::SetMode(int mode, bool priv, bool on)
{
    if (!priv)
    {
        if (mode == 4)
            _modes.insert = on, UpdateSlow();
        else if (mode == 20)
            _modes.lnm = on;
        return;
    }
    switch (mode)
    {
    case 1: _modes.appCursorKeys = on; break;
    case 7: _modes.autowrap = on; break;
    case 25: _modes.cursorVisible = on; break;
    case 47:
    case 1047: SetAltScreen(on, false); break;
    case 1049: SetAltScreen(on, true); break;
    case 1000:
    case 1002:
    case 1003: _modes.mouseTracking = on ? mode : 0; break;
    case 1006: _modes.mouseSgr = on; break;
    case 1004: _modes.focusEvents = on; break;
    case 2004: _modes.bracketedPaste = on; break;
    case 2026:
        if (!on && _modes.sync)
        {
            // A frame is complete. If the renderer took nothing since the previous one ended, it cannot find a gap
            // between frames (the parser never stops): keep this one for it. Otherwise it keeps up by itself and
            // the copy (the whole screen) would only slow the parser down.
            if (!_tookSinceFrame)
            {
                FillSnapshot(_ready);
                _readyGen = _generation;
                _hasReady = true;
            }
            _tookSinceFrame = false;
        }
        _modes.sync = on;
        if (on)
            _syncSince = GetTickCount64();
        break;
    default: break;
    }
}

void Terminal::SetAltScreen(bool on, bool saveCursor)
{
    if (on == _modes.altScreen)
        return;
    if (on)
    {
        if (saveCursor)
            _savedMain = { _x, _y, _fg, _fgBright, _bg, _flags, _inverse };
        _cells = &_altCells;
        _rowMap = &_altMap;
        _wrap = &_altWrap;
        _end = &_altEnd;
        _rowBlank = &_altRowBlank;
        _modes.altScreen = true;
        _viewOffset = 0;
        for (int y = 0; y < _rows; ++y)
            ClearRow(y, 0, _cols), Wrapped(y) = 0;
    }
    else
    {
        _cells = &_mainCells;
        _rowMap = &_mainMap;
        _wrap = &_mainWrap;
        _end = &_mainEnd;
        _rowBlank = &_mainRowBlank;
        _modes.altScreen = false;
        DirtyRows(0, _rows - 1);  // the main screen is back
        if (saveCursor)
        {
            _x = _savedMain.x, _y = _savedMain.y;
            _fg = _savedMain.fg, _fgBright = _savedMain.fgBright, _bg = _savedMain.bg;
            _flags = _savedMain.flags, _inverse = _savedMain.inverse;
            UpdateEffectiveColors();
            ClampCursor();
        }
    }
    _pendingWrap = false;
}

// ---------------------------------------------------------------- legacy console cell APIs
// console color order is BGR (1 = blue, 4 = red); ANSI order is RGB (1 = red, 4 = blue)
uint32_t Terminal::LegacyColor(int c) const
{
    const int ansi = (c & 8) | ((c & 1) << 2) | (c & 2) | ((c & 4) >> 2);
    return _scheme.c[ansi];
}

uint16_t Terminal::LegacyOf(uint32_t fg, uint32_t bg) const
{
    const int f = fg == _scheme.fg ? 7 : NearestLegacy(fg), b = bg == _scheme.bg ? 0 : NearestLegacy(bg);
    return static_cast<uint16_t>(f | (b << 4));
}

int Terminal::NearestLegacy(uint32_t rgb) const
{
    int best = 0, bestD = 1 << 30;
    for (int c = 0; c < 16; ++c)
    {
        const uint32_t p = LegacyColor(c);
        const int dr = int((p >> 16) & 255) - int((rgb >> 16) & 255);
        const int dg = int((p >> 8) & 255) - int((rgb >> 8) & 255);
        const int db = int(p & 255) - int(rgb & 255);
        const int d = dr * dr + dg * dg + db * db;
        if (d < bestD)
            bestD = d, best = c;
    }
    return best;
}

namespace
{
    constexpr uint16_t LVB_REVERSE = 0x4000, LVB_UNDERSCORE = 0x8000;
}

void Terminal::SetLegacyAttributes(uint16_t attr)
{
    std::lock_guard lock(_lock);
    _fg = _fgBright = LegacyFg(attr & 15);
    _flags &= ~(CF_BOLD | CF_FAINT);
    _bg = LegacyBg((attr >> 4) & 15);
    _inverse = attr & LVB_REVERSE;
    _flags = (attr & LVB_UNDERSCORE) ? (_flags | CF_UNDERLINE) : (_flags & ~CF_UNDERLINE);
    UpdateEffectiveColors();
}

uint16_t Terminal::LegacyAttributes()
{
    std::lock_guard lock(_lock);
    return static_cast<uint16_t>(LegacyOf(_fg, _bg));
}

int Terminal::FillCells(int x, int y, int len, int which, wchar_t ch, uint16_t attr)
{
    std::lock_guard lock(_lock);
    DirtyAll();  // console cell APIs: not tracked row by row
    if (x < 0 || y < 0 || y >= _rows || x >= _cols || len <= 0)
        return 0;
    const uint32_t fg = LegacyFg(attr & 15), bg = LegacyBg((attr >> 4) & 15);
    int done = 0;
    while (len > 0 && y < _rows)
    {
        Cell* row = Row(y);
        for (; x < _cols && len > 0; ++x, --len, ++done)
        {
            if (which == 1)
                row[x].ch = (row[x].ch & ~(CF_CHAR_MASK | CF_WIDE | CF_WIDE_TAIL)) | (ch ? ch : ' ');
            else
            {
                row[x].fg = fg;
                row[x].bg = bg;
            }
        }
        if (which == 1 && x >= _cols)  // written up to the edge by hand (cls): no longer text that went on
            Wrapped(y) = 0;
        x = 0;
        ++y;
    }
    Touch();
    return done;
}

void Terminal::WriteRect(int left, int top, int right, int bottom, const uint16_t* pairs, int bufW, int& outRight,
                         int& outBottom)
{
    std::lock_guard lock(_lock);
    DirtyAll();  // console cell APIs: not tracked row by row
    const int r = std::min(right, _cols - 1), b = std::min(bottom, _rows - 1);
    for (int y = std::max(0, top); y <= b; ++y)
    {
        Cell* row = Row(y);
        Wrapped(y) = 0;  // cells put in place, not text that flowed
        for (int x = std::max(0, left); x <= r; ++x)
        {
            const uint16_t* ci = pairs + 2 * (static_cast<size_t>(y - top) * bufW + (x - left));
            const uint16_t a = ci[1];
            row[x] = { (ci[0] ? ci[0] : ' ') | ((a & LVB_UNDERSCORE) ? CF_UNDERLINE : 0u),
                       (a & LVB_REVERSE) ? LegacyBg((a >> 4) & 15) : LegacyFg(a & 15),
                       (a & LVB_REVERSE) ? LegacyFg(a & 15) : LegacyBg((a >> 4) & 15) };
        }
    }
    outRight = r;
    outBottom = b;
    Touch();
}

void Terminal::ReadRect(int left, int top, int right, int bottom, uint16_t* pairs, int& outRight, int& outBottom)
{
    std::lock_guard lock(_lock);
    const int w = right - left + 1;
    const int r = std::min(right, _cols - 1), b = std::min(bottom, _rows - 1);
    for (int y = top; y <= bottom; ++y)
        for (int x = left; x <= right; ++x)
        {
            uint16_t* ci = pairs + 2 * (static_cast<size_t>(y - top) * w + (x - left));
            if (y < 0 || x < 0 || y >= _rows || x >= _cols)
            {
                ci[0] = ' ';
                ci[1] = 7;
                continue;
            }
            const Cell& c = Row(y)[x];
            const uint32_t cp = c.ch & CF_CHAR_MASK;
            ci[0] = static_cast<uint16_t>(cp && cp < 0x10000 ? cp : ' ');
            ci[1] = static_cast<uint16_t>(LegacyOf(c.fg, c.bg));
        }
    outRight = r;
    outBottom = b;
}

int Terminal::WriteRun(int x, int y, int type, const wchar_t* chars, const uint16_t* attrs, int n)
{
    std::lock_guard lock(_lock);
    DirtyAll();  // console cell APIs: not tracked row by row
    int done = 0;
    while (n > 0 && y >= 0 && y < _rows && x >= 0)
    {
        Cell* row = Row(y);
        for (; x < _cols && n > 0; ++x, --n, ++done)
        {
            if (type == 2)
            {
                const uint16_t a = attrs[done];
                row[x].fg = LegacyFg(a & 15);
                row[x].bg = LegacyBg((a >> 4) & 15);
            }
            else
                row[x].ch = (row[x].ch & ~(CF_CHAR_MASK | CF_WIDE | CF_WIDE_TAIL)) | (chars[done] ? chars[done] : ' ');
        }
        x = 0;
        ++y;
    }
    Touch();
    return done;
}

int Terminal::ReadRun(int x, int y, int type, wchar_t* chars, uint16_t* attrs, int n)
{
    std::lock_guard lock(_lock);
    int done = 0;
    while (n > 0 && y >= 0 && y < _rows && x >= 0)
    {
        const Cell* row = Row(y);
        for (; x < _cols && n > 0; ++x, --n, ++done)
        {
            if (type == 2)
                attrs[done] = static_cast<uint16_t>(LegacyOf(row[x].fg, row[x].bg));
            else
            {
                const uint32_t cp = row[x].ch & CF_CHAR_MASK;
                chars[done] = static_cast<wchar_t>(cp && cp < 0x10000 ? cp : ' ');
            }
        }
        x = 0;
        ++y;
    }
    return done;
}

void Terminal::ScrollRect(int left, int top, int right, int bottom, bool clip, int cl, int ct, int cr, int cb, int dx,
                          int dy, wchar_t fillCh, uint16_t fillAttr)
{
    std::lock_guard lock(_lock);
    DirtyAll();  // console cell APIs: not tracked row by row
    // what may change: the clip rectangle (or the whole screen), always inside the screen
    int L = 0, T = 0, R = _cols - 1, B = _rows - 1;
    if (clip)
        L = std::max(L, cl), T = std::max(T, ct), R = std::min(R, cr), B = std::min(B, cb);
    left = std::max(left, 0), top = std::max(top, 0), right = std::min(right, _cols - 1),
    bottom = std::min(bottom, _rows - 1);
    if (left > right || top > bottom || L > R || T > B)
        return;
    const int w = right - left + 1, h = bottom - top + 1;
    std::vector<Cell> src(static_cast<size_t>(w) * h);
    for (int y = 0; y < h; ++y)
        memcpy(src.data() + static_cast<size_t>(y) * w, Row(top + y) + left, sizeof(Cell) * w);
    const Cell fill{ static_cast<uint32_t>(fillCh ? fillCh : ' '), LegacyFg(fillAttr & 15),
                     LegacyBg((fillAttr >> 4) & 15) };
    for (int y = T; y <= B; ++y)  // moved by hand: no longer text that flowed
        Wrapped(y) = 0;
    // 1) the source area is filled
    for (int y = std::max(top, T); y <= std::min(bottom, B); ++y)
        for (int x = std::max(left, L); x <= std::min(right, R); ++x)
            Row(y)[x] = fill;
    // 2) the copy lands at the destination
    for (int y = 0; y < h; ++y)
    {
        const int ty = dy + y;
        if (ty < T || ty > B)
            continue;
        for (int x = 0; x < w; ++x)
        {
            const int tx = dx + x;
            if (tx >= L && tx <= R)
                Row(ty)[tx] = src[static_cast<size_t>(y) * w + x];
        }
    }
    Touch();
}

// ---------------------------------------------------------------- selection support
int Terminal::Trimmed()
{
    std::lock_guard lock(_lock);
    return _trimmed;
}

void Terminal::ViewInfo(int& history, int& viewOffset, int& cols, int& rows, int& trimmed)
{
    std::lock_guard lock(_lock);
    trimmed = _trimmed;
    history = _modes.altScreen ? 0 : static_cast<int>(_history.size());
    viewOffset = _viewOffset;
    cols = _cols;
    rows = _rows;
}

const Cell* Terminal::LineCells(int line, int& len)
{
    const int hist = _modes.altScreen ? 0 : static_cast<int>(_history.size());
    if (line < 0)
    {
        len = 0;
        return nullptr;
    }
    if (line < hist)
    {
        len = static_cast<int>(_history[line].size());
        return _history[line].data();
    }
    const int y = line - hist;
    if (y >= _rows)
    {
        len = 0;
        return nullptr;
    }
    len = _cols;
    return Row(y);
}

std::wstring Terminal::GetText(int x0, int line0, int x1, int line1)
{
    std::lock_guard lock(_lock);
    if (line1 < line0 || (line1 == line0 && x1 < x0))
        std::swap(x0, x1), std::swap(line0, line1);
    std::wstring out;
    for (int line = line0; line <= line1; ++line)
    {
        int len = 0;
        const Cell* c = LineCells(line, len);
        const int a = line == line0 ? x0 : 0;
        const int b = line == line1 ? std::min(x1, len - 1) : len - 1;
        std::wstring text;
        for (int x = a; x <= b && c; ++x)
        {
            if (c[x].ch & CF_WIDE_TAIL)
                continue;
            const uint32_t cp = c[x].ch & CF_CHAR_MASK;
            AppendUtf16(text, cp ? cp : ' ');
        }
        const bool goesOn = line != line1 && LineWrapped(line);
        if (!goesOn)  // a row that wrapped keeps its spaces: they are in the middle of the text
            while (!text.empty() && text.back() == L' ')
                text.pop_back();
        else if (int nlen = 0; !text.empty() && text.back() == L' ' && b == len - 1)
        {
            // except the blank left at the edge because the wide character that follows did not fit
            const Cell* next = LineCells(line + 1, nlen);
            if (next && nlen > 0 && (next[0].ch & CF_WIDE))
                text.pop_back();
        }
        out += text;
        if (line != line1 && !goesOn)
            out += L"\r\n";
    }
    return out;
}

bool Terminal::LineWrapped(int line)
{
    const int hist = _modes.altScreen ? 0 : static_cast<int>(_history.size());
    if (line < 0)
        return false;
    if (line < hist)
        return _historyWrap[line] != 0;
    const int y = line - hist;
    return y < _rows && Wrapped(y) != 0;
}

void Terminal::WordAt(int x, int line, int& x0, int& x1)
{
    std::lock_guard lock(_lock);
    int len = 0;
    const Cell* c = LineCells(line, len);
    x0 = x1 = x;
    if (!c || x >= len)
        return;
    auto isWord = [&](int i) {
        const uint32_t cp = c[i].ch & CF_CHAR_MASK;
        return ((c[i].ch & CF_WIDE_TAIL) || cp > ' ') && !wcschr(L"()[]{}<>\"'`,;|", static_cast<wchar_t>(cp < 0x10000 ? cp : 'a'));
    };
    if (!isWord(x))
        return;
    while (x0 > 0 && isWord(x0 - 1))
        --x0;
    while (x1 + 1 < len && isWord(x1 + 1))
        ++x1;
}
