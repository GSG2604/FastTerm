// FastTerm: a terminal that is its own console server (no ConPTY).
//
//   fastterm.exe                         opens the default profile
//   fastterm.exe -p NAME                 opens that profile
//   fastterm.exe [--font NAME] [--size PT] [--cols N] [--rows N] program args...
//
// Windows 11 look: tabs in the title bar, own caption buttons (Snap Layouts on
// maximize). Every tab is a Session: its own screen + console server + program.
#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <unordered_map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "chrome.h"
#include "condrv.h"
#include "renderer.h"
#include "settings.h"
#include "settings_ui.h"
#include "terminal.h"

#pragma comment(lib, "dwmapi.lib")

namespace
{
    constexpr UINT WM_APP_TITLE = WM_APP + 1;
    constexpr UINT WM_APP_LOST = WM_APP + 9;  // tests: pretend the GPU was lost
    constexpr UINT WM_APP_CLIP = WM_APP + 4;  // a program asked to copy text (OSC 52)
    constexpr UINT WM_APP_MOVED = WM_APP + 5;  // the list under the pointer moved
    constexpr UINT WM_APP_GONE = WM_APP + 3;  // a session's programs all exited (lParam = session id)
    constexpr UINT WM_APP_REQUEST = WM_APP + 12;  // a program asked for another size or font (lParam = session id)
    constexpr int PAD = 2;
    constexpr UINT_PTR TIMER_SETTINGS = 1;
    constexpr DWORD CLOSE_GRACE_MS = 5000;  // what Windows gives programs when their console closes

    std::wstring Widen(const std::string& s)
    {
        if (s.empty())
            return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        std::wstring w(n, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
        return w;
    }

    bool Down(int vk) { return (GetKeyState(vk) & 0x8000) != 0; }

    DWORD ControlKeyState()
    {
        DWORD s = 0;
        if (Down(VK_LSHIFT) || Down(VK_RSHIFT))
            s |= SHIFT_PRESSED;
        if (Down(VK_LCONTROL))
            s |= LEFT_CTRL_PRESSED;
        if (Down(VK_RCONTROL))
            s |= RIGHT_CTRL_PRESSED;
        if (Down(VK_LMENU))
            s |= LEFT_ALT_PRESSED;
        if (Down(VK_RMENU))
            s |= RIGHT_ALT_PRESSED;
        if (GetKeyState(VK_CAPITAL) & 1)
            s |= CAPSLOCK_ON;
        if (GetKeyState(VK_NUMLOCK) & 1)
            s |= NUMLOCK_ON;
        return s;
    }

    // "C:\Windows\system32\cmd.exe /k ..." -> "cmd"
    std::wstring ProgramName(const std::wstring& cmd)
    {
        std::wstring first;
        if (!cmd.empty() && cmd[0] == L'"')
            first = cmd.substr(1, cmd.find(L'"', 1) - 1);
        else
            first = cmd.substr(0, cmd.find(L' '));
        const auto slash = first.find_last_of(L"\\/");
        if (slash != std::wstring::npos)
            first = first.substr(slash + 1);
        const auto dot = first.rfind(L'.');
        if (dot != std::wstring::npos)
            first = first.substr(0, dot);
        return first.empty() ? L"FastTerm" : first;
    }
}

class App;

// One tab: a screen, a console server and the programs attached to it.
// ---- panes (PANES.md): a tab may show up to 3 columns of up to 3 terminals each. The tab is still
// one Session (the one in App::_sessions); when it has panes its `group` owns the other ones and says
// where each goes. Changed by the UI thread with the sessions lock held (the render thread reads it).
class Session;
// where the panes go (copied freely: the placement engine tries layouts on copies)
struct PaneLayout
{
    static constexpr int MAX_COLS = 3, MAX_ROWS = 3;
    std::vector<std::vector<Session*>> cols;  // all of them, by column, top to bottom
    std::vector<float> colW;                  // share of the width of each column (sum 1)
    std::vector<std::vector<float>> rowH;     // share of the height of each pane in its column
};
struct PaneGroup : PaneLayout
{
    std::vector<std::unique_ptr<Session>> others;  // every pane but the tab's own session
    Session* focus = nullptr;
    ~PaneGroup();
};

class Session final : public ConsoleHost
{
public:
    Session(App* app, int cols, int rows, std::wstring cmd) :
        term(cols, rows),
        server(*this),
        command(std::move(cmd)),
        id(NextId()),
        _app(app)
    {
    }

    void Output(const char* data, size_t len) override;
    void SetTitle(const std::wstring& t) override;
    std::wstring GetTitle() override { return term.Title(); }
    void GetSize(int& cols, int& rows) override { term.GetSize(cols, rows); }
    void GetCursor(int& x, int& y) override { term.GetCursor(x, y); }
    void SetCursor(int x, int y) override;
    HWND Window() override;
    Terminal& Term() override { return term; }
    void ClientsGone() override;

    std::wstring TabTitle()
    {
        if (page)
            return L"Ajustes";
        auto t = term.Title();
        return !t.empty() ? t : !name.empty() ? name : ProgramName(command);
    }

    Terminal term;
    ConsoleServer server;
    std::wstring command;
    const uint64_t id;

    std::wstring profileId, name;   // empty: a program from the command line
    Look look;                      // as last applied from the settings
    Icon icon;
    ULONGLONG started = GetTickCount64();
    bool ended = false;             // failed at once: shown until Enter
    std::unique_ptr<SettingsPage> page;  // the settings tab has no program
    std::unique_ptr<PaneGroup> group;    // the tab has panes (only on the tab's own session)
    RECT paneRc{};                       // where this terminal is drawn (client pixels), set by FitGrid

    // settings of this tab only. Changed by the UI thread with the sessions lock held.
    std::wstring font;
    int fontPx = 16, basePx = 16;  // now, and as the settings say (Ctrl+0)
    std::atomic<int> cellW{ 1 }, cellH{ 2 };
    void SetFont(const std::wstring& name, int px)
    {
        font = name;
        fontPx = px;
        int w, h;
        Renderer::Measure(name, px, w, h);
        cellW = w;
        cellH = h;
        PixelInfo();
    }
    void PixelInfo();  // the terminal learns its cell size and font (CSI 14/16 t, OSC 50 ?); after App

    // a question inside this pane (a program asks for another size, a paste of several lines): only this
    // pane waits for it, the rest of the window goes on. UI thread only.
    struct PaneAsk
    {
        std::wstring title;
        std::vector<std::wstring> lines, buttons;
        int focus = 0, cancel = 0;  // the button Enter takes, and the one Escape takes
        int hot = -1;
        bool press = false;
        std::vector<RECT> btn;      // where the buttons are drawn
        std::function<void(int, bool)> done;  // the button, and the check box
        // optional: a picture of what the button under the pointer (or the chosen one) would do
        int previewH = 0;
        std::function<void(std::vector<UiDraw>&, RECT, int)> preview;
        bool hasCheck = false, check = false;
        std::wstring checkLabel;
        RECT checkRc{};
    };
    std::unique_ptr<PaneAsk> ask;
    int autoMode = -1;  // "Recordar en este panel": the way its program's size requests are met without asking
    // a program asked for fewer rows/columns than the pane holds: the grid stays at that size (0 = follows the
    // pane) and the rest of the pane is left unused. Ctrl+0 lets it follow the pane again.
    int fixedCols = 0, fixedRows = 0;

private:
    static uint64_t NextId()
    {
        static std::atomic<uint64_t> n{ 0 };
        return ++n;
    }
    std::atomic<App*> _app;  // windows are never freed, so this is always valid

public:
    void MoveTo(App* app) { _app = app; }
};

inline PaneGroup::~PaneGroup() = default;

// The only tab of a window, pulled loose while it is still over that window: drawn as a pill in a little
// window of its own (layered, see-through, never takes the mouse) so that it is seen past the window's edges.
class TabGhost
{
public:
    ~TabGhost() { Hide(); }
    void Show(HWND owner, const std::wstring& title, const Icon& icon, uint32_t bg, int w, int h, float scale)
    {
        Hide();
        _w = std::max(1, w);
        _h = std::max(1, h);
        static bool registered = false;
        if (!registered)
        {
            WNDCLASSEXW wc{ sizeof(wc) };
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"FastTermTabGhost";
            RegisterClassExW(&wc);
            registered = true;
        }
        _hwnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"FastTermTabGhost",
                                L"", WS_POPUP, 0, 0, _w, _h, owner, nullptr, GetModuleHandleW(nullptr), nullptr);
        HDC screen = GetDC(nullptr);
        _dc = CreateCompatibleDC(screen);
        ReleaseDC(nullptr, screen);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = _w;
        bi.bmiHeader.biHeight = -_h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        _bmp = CreateDIBSection(_dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        _old = SelectObject(_dc, _bmp);
        ID2D1Factory* f = nullptr;
        ID2D1DCRenderTarget* rt = nullptr;
        IDWriteFactory* dw = nullptr;
        IDWriteTextFormat* fmt = nullptr;
        D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &f);
        DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(&dw));
        const auto props = D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_DEFAULT,
                                                        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96, 96);
        if (f && SUCCEEDED(f->CreateDCRenderTarget(&props, &rt)))
        {
            const RECT r{ 0, 0, _w, _h };
            rt->BindDC(_dc, &r);
            rt->BeginDraw();
            rt->Clear(D2D1::ColorF(0, 0, 0, 0));
            auto color = [](uint32_t c, float a = 1.0f) {
                return D2D1::ColorF(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, a);
            };
            ID2D1SolidColorBrush* brush = nullptr;
            rt->CreateSolidColorBrush(color(bg), &brush);
            const float rad = 8.0f * scale;
            const auto pill = D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, _w - 0.5f, _h - 0.5f), rad, rad);
            rt->FillRoundedRectangle(pill, brush);
            brush->SetColor(color(0xFFFFFF, 0.18f));
            rt->DrawRoundedRectangle(pill, brush, 1.0f);
            float x = 12.0f * scale;
            const float sz = 16.0f * scale;
            if (icon && icon->size > 0)
            {
                ID2D1Bitmap* b = nullptr;
                const auto bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                if (SUCCEEDED(rt->CreateBitmap(D2D1::SizeU(icon->size, icon->size), icon->px.data(), icon->size * 4, bp, &b)))
                {
                    rt->DrawBitmap(b, D2D1::RectF(x, (_h - sz) / 2, x + sz, (_h + sz) / 2), 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                    b->Release();
                }
                x += sz + 8.0f * scale;
            }
            const bool light = (((bg >> 16) & 255) * 3 + ((bg >> 8) & 255) * 6 + (bg & 255)) > 1400;
            if (dw && SUCCEEDED(dw->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                                     DWRITE_FONT_STRETCH_NORMAL, 12.0f * scale, L"es-es", &fmt)))
            {
                fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                brush->SetColor(color(light ? 0x1B1B1B : 0xFFFFFF));
                rt->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), fmt, D2D1::RectF(x, 0, _w - 12.0f * scale, float(_h)), brush,
                              D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (brush)
                brush->Release();
            rt->EndDraw();
        }
        if (fmt)
            fmt->Release();
        if (rt)
            rt->Release();
        if (dw)
            dw->Release();
        if (f)
            f->Release();
    }
    void Move(POINT topLeft)
    {
        if (!_hwnd)
            return;
        POINT src{ 0, 0 };
        SIZE sz{ _w, _h };
        BLENDFUNCTION bf{ AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
        UpdateLayeredWindow(_hwnd, nullptr, &topLeft, &sz, _dc, &src, 0, &bf, ULW_ALPHA);
        if (!IsWindowVisible(_hwnd))
            ShowWindow(_hwnd, SW_SHOWNOACTIVATE);
    }
    void Hide()
    {
        if (_hwnd)
            DestroyWindow(_hwnd), _hwnd = nullptr;
        if (_dc)
        {
            SelectObject(_dc, _old);
            DeleteObject(_bmp);
            DeleteDC(_dc);
            _dc = nullptr;
        }
    }
    bool Shown() const { return _hwnd != nullptr; }

private:
    HWND _hwnd = nullptr;
    HDC _dc = nullptr;
    HBITMAP _bmp = nullptr;
    HGDIOBJ _old = nullptr;
    int _w = 1, _h = 1;
};

// One window. All of them live in this process and share the UI thread, so a tab can go
// from one to another. Objects stay until the process ends (a session may still point here).
class App
{
public:

    // ---- called from sessions (their IO / output threads)
    void Wake() { SetEvent(_wake); }
    HWND Hwnd() const { return _hwnd; }
    int Dpi() const { return _dpi; }
    void CountOutput(size_t len, long long ticks)
    {
        _stWrites.fetch_add(1, std::memory_order_relaxed);
        _stBytes.fetch_add(len, std::memory_order_relaxed);
        _stParseTicks.fetch_add(ticks, std::memory_order_relaxed);
    }

    // everything but the sessions; not shown yet
    bool CreateWin(const std::wstring& font, int fontPt)
    {
        _wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        _ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        _hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, L"FastTerm", L"FastTerm", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1000,
                                600, nullptr, nullptr, s_inst, this);
        if (!_hwnd)
            return false;
        BOOL dark = TRUE;
        DwmSetWindowAttribute(_hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
        SetWindowPos(_hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
        _dpi = GetDpiForWindow(_hwnd);
        _font = font;
        _startFontPx = std::max(1, MulDiv(fontPt, _dpi, 72));
        s_apps.push_back(this);
        _renderThread = CreateThread(nullptr, 0, [](void* p) -> DWORD {
            static_cast<App*>(p)->RenderLoop();
            return 0;
        }, this, 0, nullptr);
        WaitForSingleObject(_ready, 10000);
        if (!_renderOk)
        {
            MessageBoxW(_hwnd, L"No se pudo iniciar Direct3D 11, ni con la tarjeta gráfica ni por software.", L"FastTerm", MB_ICONERROR);
            return false;
        }
        SetTimer(_hwnd, TIMER_SETTINGS, 1000, nullptr);
        return true;
    }

    // cmd: program from the command line, or empty; profile: name or id, or empty
    static int Main(HINSTANCE inst, int cols, int rows, const std::wstring& cmd, const std::wstring& profile,
                    const std::wstring& font, int fontPt, bool onlySettings)
    {
        s_inst = inst;
        _defaultCmd = cmd;
        _argFont = font;
        _argFontPt = fontPt;
        _settings.Load();
        // dark popup menus (uxtheme, not documented: 135 = SetPreferredAppMode, 2 = always dark)
        if (HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))  // System32 only
            if (auto fn = reinterpret_cast<int(WINAPI*)(int)>(GetProcAddress(ux, MAKEINTRESOURCEA(135))))
                fn(2);
        WNDCLASSEXW wc{ sizeof(wc) };
        wc.lpfnWndProc = [](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            if (m == WM_NCCREATE)
                SetWindowLongPtrW(h, GWLP_USERDATA,
                                  reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
            auto app = reinterpret_cast<App*>(GetWindowLongPtrW(h, GWLP_USERDATA));
            return app ? app->Proc(h, m, w, l) : DefWindowProcW(h, m, w, l);
        };
        wc.hInstance = inst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.style = CS_DBLCLKS;
        wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
        wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0));
        wc.lpszClassName = L"FastTerm";
        RegisterClassExW(&wc);

        const Profile* first = profile.empty() ? nullptr : _settings.Find(profile);
        if (!first)
            first = _settings.Default();
        const Look look = LookFor(cmd.empty() && first ? first : nullptr);
        App* app = new App;
        if (!app->CreateWin(look.font, look.fontSize))
            return 1;
        wchar_t statsPath[MAX_PATH];
        if (GetEnvironmentVariableW(L"FASTTERM_STATS", statsPath, MAX_PATH))
            app->_statsFile = _wfopen(statsPath, L"a");
        app->SizeFor(cols ? cols : _settings.cols, rows ? rows : _settings.rows);
        ShowWindow(app->_hwnd, SW_SHOW);

        if (onlySettings)
            app->OpenSettings();
        const bool started = onlySettings ? true
                             : cmd.empty() && first ? app->NewTab(*first) : app->NewTab(Profile{ L"", L"", cmd });
        if (!profile.empty() && !_settings.Find(profile))
            app->ShowNotice(L"No hay ningún perfil llamado " + profile, { L"Se abre el perfil por defecto." });
        if (!started)
        {
            const std::wstring what = cmd.empty() && first ? first->command : cmd;
            if (!cmd.empty() && GetEnvironmentVariableW(L"FASTTERM_TEST", nullptr, 0))
                return 1;  // tests want the answer, not a notice
            if (!cmd.empty())  // there is nothing else to show: the window goes after the notice
            {
                s_exitCode = 1;
                app->ShowNotice(L"No se pudo arrancar", { L"El programa no existe o no se pudo abrir:", what },
                                [app] { DestroyWindow(app->_hwnd); });
            }
            else
            {
                app->OpenSettings();  // so that the profile can be fixed
                app->ShowNotice(L"No se pudo arrancar", { L"El programa del perfil no existe o no se pudo abrir:", what,
                                                          L"Puedes corregirlo en Ajustes." });
            }
        }

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (_settingsDirty)
            _settings.Save();
        while (_closing > 0)  // the windows are already gone; programs get their time to finish
            Sleep(10);
        return s_exitCode;
    }

    // window size for a grid: bar + grid, frame on the sides and bottom only
    void SizeFor(int cols, int rows)
    {
        const int frameX = GetSystemMetricsForDpi(SM_CXFRAME, _dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, _dpi);
        const int frameY = GetSystemMetricsForDpi(SM_CYFRAME, _dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, _dpi);
        int cellW, cellH;
        Renderer::Measure(_font, _startFontPx, cellW, cellH);
        SetWindowPos(_hwnd, nullptr, 0, 0, cols * cellW + 2 * PAD + 2 * frameX,
                     rows * cellH + 2 * PAD + Scaled(_dpi / 96.0f, 40) + frameY, SWP_NOMOVE | SWP_NOZORDER);
    }

    // the window is going away
    void Destroyed()
    {
        KillTimer(_hwnd, TIMER_SETTINGS);
        _running = false;
        SetEvent(_wake);
        WaitForSingleObject(_renderThread, 3000);
        std::vector<std::unique_ptr<Session>> all;
        {
            std::lock_guard lock(_sessLock);
            all.swap(_sessions);
        }
        for (auto& s : all)
            CloseInBackground(std::move(s));
        s_apps.erase(std::remove(s_apps.begin(), s_apps.end(), this), s_apps.end());
        SetWindowLongPtrW(_hwnd, GWLP_USERDATA, 0);
        _hwnd = nullptr;
        if (s_apps.empty())
            PostQuitMessage(0);
    }

    // ---- several windows
    // another window of the same size; not shown yet
    App* NewWindow()
    {
        App* n = new App;
        const Look l = LookFor(nullptr);
        if (!n->CreateWin(l.font, l.fontSize))
            return nullptr;
        WINDOWPLACEMENT wp{ sizeof(wp) };
        GetWindowPlacement(_hwnd, &wp);  // the normal size even when maximized
        const RECT& r = wp.rcNormalPosition;
        SetWindowPos(n->_hwnd, nullptr, r.left + 40, r.top + 40, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
        return n;
    }

    void MoveSession(Session* s, App* to, int index)
    {
        std::unique_ptr<Session> moved;
        ClearSelection();
        to->ClearSelection();
        {
            std::lock_guard lock(_sessLock);
            for (size_t i = 0; i < _sessions.size(); ++i)
                if (_sessions[i].get() == s)
                {
                    moved = std::move(_sessions[i]);
                    _sessions.erase(_sessions.begin() + i);
                    if (_active > static_cast<int>(i) || _active >= static_cast<int>(_sessions.size()))
                        _active = std::max(0, _active - 1);
                    break;
                }
        }
        if (!moved)
            return;
        for (Session* p : PanesOf(moved.get()))  // its panes go with it
        {
            p->MoveTo(to);
            if (to->_dpi != _dpi)
            {
                p->basePx = std::max(1, MulDiv(p->basePx, to->_dpi, _dpi));
                p->SetFont(p->font, std::max(1, MulDiv(p->fontPx, to->_dpi, _dpi)));
            }
        }
        if (moved->page)
            to->BindPage(*moved);
        {
            std::lock_guard lock(to->_sessLock);
            index = std::clamp(index, 0, static_cast<int>(to->_sessions.size()));
            to->_sessions.insert(to->_sessions.begin() + index, std::move(moved));
            to->_active = index;
        }
        to->TabsChanged();
        if (SessionCount())
            TabsChanged();
    }

    // active tab -> its own window
    void TabToNewWindow()
    {
        Session* s = Active();
        if (!s || SessionCount() < 2)
            return;
        if (App* n = NewWindow())
        {
            MoveSession(s, n, 0);
            ShowWindow(n->_hwnd, SW_SHOWNORMAL);
        }
    }

    void BindPage(Session& s)
    {
        s.page->SetWindow(_hwnd);
        s.page->changed = [this] { SettingsEdited(); };
        s.page->openProfile = [this](const std::wstring& id) {
            if (const Profile* p = _settings.Find(id))
                Open(*p);
        };
        s.page->showMenu = [this, pg = s.page.get()](const std::vector<std::wstring>& options, int current, RECT at,
                                                      std::function<void(int)> pick) {
            std::vector<MenuItem> items;
            for (int i = 0; i < static_cast<int>(options.size()); ++i)
                items.push_back({ options[i], L"", nullptr, i == current ? L"\xE73E" : L"", true, false, [this, pg, pick, i] {
                                      for (auto& x : _sessions)  // the page may have gone meanwhile
                                          if (x->page.get() == pg)
                                          {
                                              pick(i);
                                              BuildPage(*x);
                                              return;
                                          }
                                  } });
            OpenMenu(std::move(items), { at.left, at.bottom + Scaled(_dpi / 96.0f, 2) }, false, at.right - at.left, current);
        };
        std::lock_guard c(_chromeLock);
        s.page->adapter = _adapter;
    }

    // ---- dragging tabs. The dragged tab is always the active one.
    struct Drag
    {
        bool armed = false, active = false;
        int startX = 0, startY = 0, grabX = 0, grabY = 0;
    } _drag;

    void ArmDrag(int x, int y)
    {
        RECT r{};
        {
            std::lock_guard c(_chromeLock);
            if (_chrome.active < static_cast<int>(_chrome.tabs.size()))
                r = _chrome.tabs[_chrome.active].rc;
        }
        _drag = { true, false, x, y, std::clamp<int>(x - r.left, 8, std::max<int>(8, r.right - r.left - 8)), y };
        SetCapture(_hwnd);
    }

    void EndDrag(bool slide = true)
    {
        _ghost.Hide();
        if (!_drag.armed)
            return;
        _drag = {};
        if (GetCapture() == _hwnd)
            ReleaseCapture();
        {
            std::lock_guard c(_chromeLock);
            const TabPlaces was = PlacesOf(_chrome);
            _chrome.dragTab = -1;
            _chrome.dragFree = false;
            LayoutChrome(_chrome, _chrome.width, _chrome.scale);
            if (slide)
                SlideFrom(_chrome, was);
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    void DragMove(int x, int y)
    {
        const float scale = _dpi / 96.0f;
        const int slack = Scaled(scale, 6);
        if (!_drag.active)
        {
            if (abs(x - _drag.startX) < slack && abs(y - _drag.startY) < slack)
                return;
            _drag.active = true;
        }
        const int n = SessionCount();
        RECT rc;
        GetClientRect(_hwnd, &rc);
        const int out = Scaled(scale, 28);
        if (n == 1)
        {
            // the only tab: loose at once, it follows the pointer anywhere over its window, which stays whole;
            // once the tab is wholly out of it, the window goes and the tab goes on as a torn-off one
            int left, top, tabW, tabH;
            {
                std::lock_guard c(_chromeLock);
                if (_chrome.tabs.empty())
                    return;
                _chrome.dragFree = false;
                LayoutChrome(_chrome, _chrome.width, _chrome.scale);  // its own place, to measure from
                _chrome.dragTab = 0;
                const RECT home = _chrome.tabs[0].rc;
                tabW = home.right - home.left;
                tabH = home.bottom - home.top;
                left = x - _drag.grabX;
                top = home.top + (y - _drag.startY);
                _chrome.dragFree = true;
                _chrome.dragX = left;
                _chrome.dragY = top;
                LayoutChrome(_chrome, _chrome.width, _chrome.scale);
            }
            _chromeDirty = true;
            SetEvent(_wake);
            if (left + tabW <= 0 || left >= rc.right || top + tabH <= 0 || top >= rc.bottom)
                return TearOff();
            // the loose tab, as a pill under the pointer (past the window's edges too)
            POINT at{ left, top };
            ClientToScreen(_hwnd, &at);
            if (Session* s = Active(); s && !_ghost.Shown())
                _ghost.Show(_hwnd, s->TabTitle(), s->icon, _settings.SchemeByName(s->look.scheme).bg & 0xFFFFFF, tabW, tabH, scale);
            _ghost.Move(at);
            return;
        }
        // out of the bar: torn off
        if (y < -out || y > BarH() + out || x < -out || x > rc.right + out)
            return TearOff();
        int idx;
        {
            std::lock_guard c(_chromeLock);
            _chrome.dragX = x - _drag.grabX;
            // past the edge with more tabs hidden: scroll
            if (_chrome.maxScroll && x < _chrome.view.left)
                ScrollTabBar(_chrome, -Scaled(scale, 16));
            else if (_chrome.maxScroll && x > _chrome.view.right)
                ScrollTabBar(_chrome, Scaled(scale, 16));
            const int pos = std::max(0, _chrome.dragX - static_cast<int>(_chrome.view.left) + _chrome.scroll);
            idx = std::clamp((pos + _chrome.tabStep / 2) / std::max(1, _chrome.tabStep), 0, n - 1);
        }
        {
            std::lock_guard lock(_sessLock);
            if (idx != _active)
            {
                auto s = std::move(_sessions[_active]);
                _sessions.erase(_sessions.begin() + _active);
                _sessions.insert(_sessions.begin() + idx, std::move(s));
                _active = idx;
                _shownActive = idx;  // the bar must not jump to show it
            }
        }
        TabsChanged();
    }

    // out of the bar: a window of its own (or this one, when it is the only tab) under the pointer
    void TearOff()
    {
        const int grabX = _drag.grabX, grabY = _drag.grabY;
        Session* s = Active();
        EndDrag(false);
        App* w = this;
        if (SessionCount() > 1)
        {
            w = NewWindow();
            if (!w)
                return;
            {
                std::lock_guard lock(_sessLock);
                _holeNext = _active;
            }
            MoveSession(s, w, 0);
            w->_dragGrabX = grabX;
            w->_dragGrabY = grabY - Scaled(_dpi / 96.0f, 8);
            w->FloatTab(false);
        }
        else
        {
            // the only tab: the window folds into it and it goes on as any torn-off tab (dragging the
            // empty part of the bar still moves the window, with all of Windows' snapping)
            // the tab already left the window: the window gives way to it at once
            if (IsZoomed(_hwnd))
                ShowWindow(_hwnd, SW_RESTORE);
            _dragGrabX = grabX;
            _dragGrabY = grabY - Scaled(_dpi / 96.0f, 8);
            FloatTab(false);
        }
    }

    // ---- the dashed place in the bar
    // the tab of another window is over this bar. On the edges of a tab (a quarter each side) or past the
    // last one, the place where it would go opens there (-1). Over the middle of a tab: that tab (no place
    // open; dropping puts it right after that tab, staying still selects it, see FloatTab).
    // Over the scroll arrows (outside the view) the bar scrolls, also while the pointer stays still.
    int HoverTab(int pointerX, int grabX)
    {
        std::lock_guard c(_chromeLock);
        auto& s = _chrome;
        const int n = static_cast<int>(s.tabs.size());
        const int x = pointerX - std::min(grabX, std::max(8, s.tabStep - 10));
        s.comingX = x;
        if (s.maxScroll && pointerX < s.view.left)
            ScrollTabBar(s, -Scaled(s.scale, 16));
        else if (s.maxScroll && pointerX > s.view.right)
            ScrollTabBar(s, Scaled(s.scale, 16));
        // where the pointer is among the tabs as if the place were not open (it pushes the tabs after it)
        const int step = std::max(1, s.tabStep);
        int pos = pointerX - static_cast<int>(s.view.left) + s.scroll;
        int idx = -1, over = -1;
        if (s.slot >= 0 && s.slotOpen > 0)
        {
            const int at = s.slot * step, gap = static_cast<int>(s.slotOpen * step);
            if (pos >= at && pos < at + gap)
                idx = s.slot;  // inside the place itself: it stays
            else if (pos >= at + gap)
                pos -= gap;
        }
        if (idx < 0)
        {
            const int t = pos < 0 ? -1 : pos / step, frac = pos - t * step;
            if (pos < 0)
                idx = 0;
            else if (t >= n)
                idx = n;
            else if (frac < step / 4)
                idx = t;
            else if (frac >= step - step / 4)
                idx = t + 1;
            else
                over = t;
        }
        if (over >= 0)
        {
            s.slotTarget = 0;  // the place closes; the tab under the pointer looks hovered
            s.hover = Hit::Tab;
            s.hoverTab = over;
            LayoutChrome(s, s.width, s.scale);
            _chromeDirty = true;
            SetEvent(_wake);
            return over;
        }
        if (s.hover == Hit::Tab)
            s.hover = Hit::None, s.hoverTab = -1;
        s.slotTarget = 1;
        if (s.slot >= 0 && s.slot != idx)
        {
            const TabPlaces was = PlacesOf(s);
            s.slot = idx;
            LayoutChrome(s, s.width, s.scale);
            SlideFrom(s, was);
        }
        else
        {
            if (s.slot < 0)
            {
                s.slot = idx;
                s.slotOpen = s.slotShift = 0;
            }
            LayoutChrome(s, s.width, s.scale);
        }
        _chromeDirty = true;
        SetEvent(_wake);
        return -1;
    }

    void HoverEnd()
    {
        {
            std::lock_guard c(_chromeLock);
            _chrome.slotTarget = 0;
            if (_chrome.hover == Hit::Tab)
                _chrome.hover = Hit::None, _chrome.hoverTab = -1;
        }
        _chromeDirty = true;
        if (_hwnd)
            SetEvent(_wake);
    }

    // see-through while it is over the bar of another window, so that the place can be seen
    void Fade(bool on)
    {
        if (on == _faded)
            return;
        _faded = on;
        const LONG_PTR ex = GetWindowLongPtrW(_hwnd, GWL_EXSTYLE);
        if (on)
        {
            SetWindowLongPtrW(_hwnd, GWL_EXSTYLE, ex | WS_EX_LAYERED);
            SetLayeredWindowAttributes(_hwnd, 0, 140, LWA_ALPHA);
        }
        else
        {
            SetLayeredWindowAttributes(_hwnd, 0, 255, LWA_ALPHA);
            SetWindowLongPtrW(_hwnd, GWL_EXSTYLE, ex & ~static_cast<LONG_PTR>(WS_EX_LAYERED));
        }
    }

    // while the window moves: which bar (if any) it would go to; the tab under the pointer's middle, or -1
    int HoverDock(App* to)
    {
        if (_dock && _dock != to)
            _dock->HoverEnd();
        _dock = to;
        Fade(to != nullptr);
        if (!to)
            return -1;
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(to->_hwnd, &pt);
        return to->HoverTab(pt.x, _dragGrabX);
    }

    // the move loop counts from the last mouse message, not from where the pointer is now
    static POINT MessagePoint()
    {
        const DWORD p = GetMessagePos();
        return { GET_X_LPARAM(p), GET_Y_LPARAM(p) };
    }

    static bool ButtonDown() { return (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0; }

    // the tab of this window goes to the place open in the bar of `to`; this window ends
    // after >= 0: dropped on the middle of that tab, it goes right after it
    void DockIn(App* to, int after = -1)
    {
        int index;
        {
            std::lock_guard c(to->_chromeLock);
            index = after >= 0 ? after + 1 : to->_chrome.slot;
            if (after >= 0)
                to->_chrome.slot = -1;  // no place was open: the new tab just appears
        }
        to->_fillSlot = true;
        MoveSession(Active(), to, std::max(0, index));
        DestroyWindow(_hwnd);
        SetForegroundWindow(to->_hwnd);
    }

    // while Windows moves the window; over a bar its loop ends and FloatTab goes on
    void MovingHover()
    {
        HoverDock(DockTarget());
        if (_dock && !_endMove)
        {
            _endMove = true;
            PostMessageW(_hwnd, WM_LBUTTONUP, 0, 0);
        }
    }

    // A window with one tab, dragged by it: Windows' own move loop (so snapping to the edges works) until
    // the button is released or it reaches the tab bar of another window, where it folds into its tab.
    void MoveWithPointer(int grabX)
    {
        _dragGrabX = grabX;
        while (_hwnd && ButtonDown())
        {
            const POINT pt = MessagePoint();
            _dock = nullptr;
            _endMove = false;
            _movingByTab = true;
            GetCursorPos(&_rest);
            _restAt = GetTickCount64();
            _raised = false;
            SetTimer(_hwnd, TIMER_RAISE, 100, nullptr);
            SendMessageW(_hwnd, WM_SYSCOMMAND, SC_MOVE | HTCAPTION, MAKELPARAM(pt.x, pt.y));
            _movingByTab = false;
            if (_hwnd)
                KillTimer(_hwnd, TIMER_RAISE);
            App* to = _dock;
            const bool alive = _hwnd && to && to->_hwnd && SessionCount() == 1;
            if (alive && !ButtonDown())
            {
                _dock = nullptr;
                return DockIn(to);
            }
            if (alive && _endMove)
            {
                if (IsZoomed(_hwnd))  // the loop ended against the top of the screen
                    ShowWindow(_hwnd, SW_RESTORE);
                // where the tab is held
                POINT cl = pt;
                GetCursorPos(&cl);
                ScreenToClient(_hwnd, &cl);
                _dragGrabX = cl.x - Scaled(_dpi / 96.0f, 8);
                _dragGrabY = cl.y - Scaled(_dpi / 96.0f, 8);
                if (FloatTab(true))
                    continue;  // out of the bar: a whole window again
                return;
            }
            // Esc: the window stays as it is
            _dock = nullptr;
            if (to)
                to->HoverEnd();
            if (_hwnd)
                Fade(false);
            return;
        }
    }

    // ---- a tab just torn off: only the tab follows the pointer, and the window unfolds from it
    void FullClient(RECT& rc)
    {
        if (_folding)
            rc = _fullClient;
        else
            GetClientRect(_hwnd, &rc);
    }

    // size and place for the current `_unfold`, with the tab always at the same point under the pointer
    void FoldPlace(POINT pt)
    {
        const float scale = _dpi / 96.0f;
        RECT wr, cr;
        POINT origin{ 0, 0 };
        GetWindowRect(_hwnd, &wr);
        GetClientRect(_hwnd, &cr);
        ClientToScreen(_hwnd, &origin);
        const int frameW = (wr.right - wr.left) - cr.right, frameH = (wr.bottom - wr.top) - cr.bottom;
        const int tabH = Scaled(scale, 32);
        const auto mix = [&](int from, int to) { return from + static_cast<int>(std::lround((to - from) * _unfold)); };
        int tabW;
        {
            std::lock_guard c(_chromeLock);
            _chrome.floating = 1.0f - _unfold;
            LayoutChrome(_chrome, _fullClient.right, scale);
            tabW = _chrome.tabStep - Scaled(scale, 2);
        }
        const int pad = mix(0, Scaled(scale, 8)), grab = std::clamp(_dragGrabX, 8, std::max(8, tabW - 8)),
                  grabY = std::clamp(_dragGrabY, 2, tabH - 2);
        SetWindowPos(_hwnd, nullptr, pt.x - grab - pad - (origin.x - wr.left), pt.y - grabY - pad - (origin.y - wr.top),
                     mix(tabW, _fullClient.right) + frameW, mix(tabH, _fullClient.bottom) + frameH,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOCOPYBITS);
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // released against an edge of the screen, like Windows does
    void SnapAt(POINT pt)
    {
        MONITORINFO mi{ sizeof(mi) };
        GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT &m = mi.rcMonitor, &w = mi.rcWork;
        if (pt.y <= m.top + 1)
            ShowWindow(_hwnd, SW_MAXIMIZE);
        else if (pt.x <= m.left + 1 || pt.x >= m.right - 2)
        {
            RECT wr, cr;
            GetWindowRect(_hwnd, &wr);
            GetClientRect(_hwnd, &cr);
            const int frameW = (wr.right - wr.left) - cr.right, frameH = (wr.bottom - wr.top) - cr.bottom;
            const int half = (w.right - w.left) / 2;
            SetWindowPos(_hwnd, nullptr, (pt.x <= m.left + 1 ? w.left : w.right - half) - frameW / 2, w.top, half + frameW,
                         w.bottom - w.top + frameH, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    // `whole`: it is a window of one tab, folded only while it is over a bar; true when it left the bar
    // and is a whole window again, with the button still down. `fold`: a whole window that folds into its
    // tab now (its only tab was pulled out of the bar).
    bool FloatTab(bool whole, bool fold = false)
    {
        constexpr ULONGLONG REST_MS = 500;
        BOOL on = TRUE, animate = TRUE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
        DwmSetWindowAttribute(_hwnd, 3 /* DWMWA_TRANSITIONS_FORCEDISABLED */, &on, sizeof(on));
        GetClientRect(_hwnd, &_fullClient);
        _unfold = whole || fold ? 1.0f : 0.0f;  // fold: from the whole window down to its tab, animated
        _folding = true;
        POINT pt, rest, last;
        GetCursorPos(&pt);
        rest = last = pt;
        FoldPlace(pt);
        if (!whole)
        {
            ShowWindow(_hwnd, SW_SHOWNORMAL);
            SetForegroundWindow(_hwnd);
        }
        SetCapture(_hwnd);
        if (whole)
            HoverDock(DockTarget());

        LARGE_INTEGER freq, at{};
        QueryPerformanceFrequency(&freq);
        bool moving = false;
        // one frame towards `target`; true while there is more to do
        auto step = [&](float target) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            const float dt = moving ? std::min(0.05f, static_cast<float>(now.QuadPart - at.QuadPart) / freq.QuadPart) : 0.008f;
            at = now;
            if (_unfold == target)
                return moving = false;
            _unfold += (target - _unfold) * (animate ? 1.0f - std::exp(-dt / 0.06f) : 1.0f);
            if (std::fabs(target - _unfold) < 0.003f)
                _unfold = target;
            return moving = true;
        };

        ULONGLONG restAt = GetTickCount64();
        bool drop = false, cancel = false, unfold = false, raised = false, left = false;
        // joining as a pane: the window under the pointer, whether its place is shown, and this window
        // drawn in that place (see-through, blurred) on its way there
        constexpr ULONGLONG RING_MS = 250, JOIN_MS = 1000;
        App* joinApp = nullptr;
        bool armed = false, ghostOn = false;
        JoinPick pick;
        float ghost[4] = {}, ghostTo[4] = {};
        LARGE_INTEGER ghostAt{};
        Session* me = Active();
        const bool joinable = !whole && me && !me->group && !me->page;
        auto ghostOff = [&] {
            if (!ghostOn)
                return;
            ghostOn = false;
            {
                std::lock_guard c(_chromeLock);
                _chrome.ghost = false;
            }
            _unfold = 0;
            Fade(false);
        };
        auto joinOff = [&] {
            if (joinApp)
                joinApp->JoinEnd();
            joinApp = nullptr;
            armed = false;
            ghostOff();
        };
        // over the middle of a tab of another bar: still for TAB_MS selects that tab (so that its terminal can
        // take this one as a pane), with the same filling ring; dropped there it goes right after that tab
        constexpr ULONGLONG TAB_MS = 500;
        int onTab = -1, ringTab = -1;
        App* ringApp = nullptr;
        ULONGLONG ringAt = 0;
        bool ringDone = false;
        auto ringOff = [&] {
            if (ringApp && ringApp != joinApp)
                ringApp->JoinEnd();
            ringApp = nullptr;
            ringTab = -1;
        };
        while (_hwnd && SessionCount() == 1)
        {
            MSG msg;
            while (!cancel && PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
            {
                if (msg.message == WM_QUIT)
                {
                    PostQuitMessage(static_cast<int>(msg.wParam));
                    cancel = true;
                }
                else if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE)
                    cancel = true;
                else if (msg.message < WM_MOUSEFIRST || msg.message > WM_MOUSELAST)
                {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            }
            if (!_hwnd || SessionCount() != 1)
                break;
            drop = !ButtonDown();
            if (cancel || drop || GetCapture() != _hwnd)
                break;
            GetCursorPos(&pt);
            const ULONGLONG now = GetTickCount64();
            if (abs(pt.x - rest.x) > STILL || abs(pt.y - rest.y) > STILL)
            {
                rest = pt;
                restAt = now;
                unfold = raised = false;
            }
            else if (!raised && now - restAt >= RAISE_MS)
            {
                raised = true;  // once per stop
                RaiseUnder();
            }
            const bool moved = pt.x != last.x || pt.y != last.y;
            // every turn, not only on moves: over the scroll arrows the bar keeps scrolling while the pointer rests
            // (in its place as a pane it stays see-through; leaving the area turns that off first)
            onTab = ghostOn ? -1 : HoverDock(DockTarget());
            if (onTab >= 0 && _dock && _dock->ActiveIndex() != onTab)
            {
                if (onTab != ringTab || _dock != ringApp)
                {
                    ringOff();
                    ringApp = _dock;
                    ringTab = onTab;
                    ringAt = now;
                    ringDone = false;
                }
                if (!ringDone)
                {
                    POINT c2 = pt;
                    ScreenToClient(_dock->_hwnd, &c2);
                    const float f = static_cast<float>(now - std::max(ringAt, restAt)) / TAB_MS;
                    if (f >= 1.0f)
                    {
                        ringDone = true;
                        _dock->JoinEnd();
                        _dock->SelectTab(onTab);
                    }
                    else
                        _dock->JoinShow(c2, std::max(0.0f, f), false);
                }
            }
            else if (ringApp && !(onTab >= 0 && ringDone && _dock == ringApp))
                ringOff();
            // over the terminal of another window: the wait ring from 250 ms still, the place at 1 s
            App* over = nullptr;
            POINT cpt = pt;
            if (joinable && !_dock)
                if ((over = UnderPointer()) != nullptr)
                {
                    ScreenToClient(over->_hwnd, &cpt);
                    if (!over->JoinArea(cpt))
                        over = nullptr;
                }
            if (joinApp && joinApp != over)
                joinOff();  // left that window: the overlay goes, the tab folds again
            if (over)
            {
                const ULONGLONG still = now - restAt;
                if (armed)
                {
                    if (moved)
                        pick = over->JoinShow(cpt, 1.0f, true);
                }
                else if (still >= JOIN_MS)
                {
                    armed = true;
                    pick = over->JoinShow(cpt, 1.0f, true);
                }
                else if (still >= RING_MS)
                {
                    joinApp = over;
                    over->JoinShow(cpt, static_cast<float>(still) / JOIN_MS, false);
                }
                else if (joinApp)
                    joinOff();
                if (armed)
                    joinApp = over;
            }
            if (armed && pick.ok)
            {
                // this window into the place it would take: client rect = the new pane, in screen pixels
                POINT tl{ pick.rc.left, pick.rc.top }, br{ pick.rc.right, pick.rc.bottom };
                ClientToScreen(joinApp->_hwnd, &tl);
                ClientToScreen(joinApp->_hwnd, &br);
                const float to[4] = { float(tl.x), float(tl.y), float(br.x), float(br.y) };
                if (!ghostOn)
                {
                    ghostOn = true;
                    RECT cr;
                    GetClientRect(_hwnd, &cr);
                    POINT o{ 0, 0 };
                    ClientToScreen(_hwnd, &o);
                    ghost[0] = float(o.x), ghost[1] = float(o.y), ghost[2] = float(o.x + cr.right), ghost[3] = float(o.y + cr.bottom);
                    _unfold = 1;
                    std::lock_guard c(_chromeLock);
                    _chrome.ghost = true;
                    _chrome.floating = 0;
                    LayoutChrome(_chrome, _fullClient.right, _dpi / 96.0f);
                    QueryPerformanceCounter(&ghostAt);
                }
                std::copy(to, to + 4, ghostTo);
                Fade(true);  // see-through (HoverDock above turns it off when not over a bar)
            }
            else if (ghostOn)
            {
                ghostOff();
                FoldPlace(pt);
            }
            if (ghostOn)
            {
                // slides to its place, then stays there while the pointer moves inside it
                LARGE_INTEGER t;
                QueryPerformanceCounter(&t);
                const float dt = std::min(0.05f, static_cast<float>(t.QuadPart - ghostAt.QuadPart) / freq.QuadPart);
                ghostAt = t;
                const float kk = animate ? 1.0f - std::exp(-dt / 0.06f) : 1.0f;
                bool there = true;
                for (int i = 0; i < 4; ++i)
                {
                    ghost[i] += (ghostTo[i] - ghost[i]) * kk;
                    if (std::fabs(ghostTo[i] - ghost[i]) < 0.5f)
                        ghost[i] = ghostTo[i];
                    else
                        there = false;
                }
                RECT wr, cr;
                POINT o{ 0, 0 };
                GetWindowRect(_hwnd, &wr);
                GetClientRect(_hwnd, &cr);
                ClientToScreen(_hwnd, &o);
                const int frameW = (wr.right - wr.left) - cr.right, frameH = (wr.bottom - wr.top) - cr.bottom;
                SetWindowPos(_hwnd, nullptr, std::lround(ghost[0]) - (o.x - wr.left), std::lround(ghost[1]) - (o.y - wr.top),
                             std::lround(ghost[2] - ghost[0]) + frameW, std::lround(ghost[3] - ghost[1]) + frameH,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING | SWP_NOCOPYBITS);
                _chromeDirty = true;
                SetEvent(_wake);
                last = pt;
                if (!there)
                    DwmFlush();
                else
                    MsgWaitForMultipleObjectsEx(0, nullptr, 50, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                continue;
            }
            if (_dock)
                unfold = false;
            else if (whole)
                unfold = true;
            else if (over)
                unfold = false;  // over a window the place may come: no unfolding there
            // not over a window that is about to come to the front, or just did: it would hide it
            else if (!unfold && !raised && now - restAt >= REST_MS && !RaiseTarget())
                unfold = raised = true;
            if (whole && !_dock && _unfold == 1.0f)
            {
                left = true;
                break;
            }
            const bool more = step(unfold ? 1.0f : 0.0f);
            if (moved || more)
                FoldPlace(pt);
            last = pt;
            if (more)
                DwmFlush();  // the next frame
            else
                MsgWaitForMultipleObjectsEx(0, nullptr, 50,
                                            QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        }
        ringOff();
        App* to = _dock;
        _dock = nullptr;
        if (_hwnd && GetCapture() == _hwnd)
            ReleaseCapture();
        if (_hwnd && SessionCount() == 1 && drop && !cancel && armed && pick.ok && joinApp && joinApp->_hwnd)
        {
            JoinInto(joinApp, pick);  // released over the place: a pane there
            return false;
        }
        joinOff();
        if (_hwnd && SessionCount() == 1 && drop && !cancel && to && to->_hwnd)
        {
            DockIn(to, onTab);  // on the middle of a tab: right after it
            return false;
        }
        if (to)
            to->HoverEnd();
        if (!_hwnd)
            return false;
        Fade(false);
        for (int i = 0; i < 120 && step(1.0f); ++i)
        {
            FoldPlace(pt);
            DwmFlush();
        }
        _unfold = 1;
        FoldPlace(pt);
        _folding = false;
        on = FALSE;
        DwmSetWindowAttribute(_hwnd, 3, &on, sizeof(on));
        TabsChanged();
        if (drop && !cancel && !to)
            SnapAt(pt);
        return left;
    }

    // window of ours, other than this, that is what is seen under the pointer
    App* UnderPointer()
    {
        POINT pt;
        GetCursorPos(&pt);
        for (HWND h = GetWindow(_hwnd, GW_HWNDNEXT); h; h = GetWindow(h, GW_HWNDNEXT))  // below this one, top to bottom
        {
            RECT r;
            if (!IsWindowVisible(h) || IsIconic(h) || !GetWindowRect(h, &r) || !PtInRect(&r, pt))
                continue;
            DWORD cloaked = 0;
            DwmGetWindowAttribute(h, 14 /* DWMWA_CLOAKED */, &cloaked, sizeof(cloaked));
            if (cloaked)
                continue;
            for (App* a : s_apps)
                if (a->_hwnd == h)
                    return a;
            return nullptr;  // another program's window is in front there
        }
        return nullptr;
    }

    // ...and its tab bar
    App* DockTarget()
    {
        App* a = UnderPointer();
        if (!a)
            return nullptr;
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(a->_hwnd, &pt);
        std::lock_guard c(a->_chromeLock);
        return pt.y >= 0 && pt.y < a->_chrome.barH && pt.x >= 0 && pt.x < a->_chrome.minB.left ? a : nullptr;
    }

    // window of ours under the pointer with something over it
    App* RaiseTarget()
    {
        App* a = UnderPointer();
        if (!a)
            return nullptr;
        // anything of some size over it? (walks from this window down to it)
        bool covered = false;
        RECT mine, r, both;
        GetWindowRect(a->_hwnd, &mine);
        for (HWND h = GetWindow(_hwnd, GW_HWNDNEXT); h && h != a->_hwnd; h = GetWindow(h, GW_HWNDNEXT))
        {
            DWORD cloaked = 0;
            DwmGetWindowAttribute(h, 14, &cloaked, sizeof(cloaked));
            if (IsWindowVisible(h) && !IsIconic(h) && !cloaked && GetWindowRect(h, &r) && IntersectRect(&both, &r, &mine))
                covered = true;
        }
        return covered ? a : nullptr;
    }

    // brings it to the front, right behind this one
    bool RaiseUnder()
    {
        App* a = RaiseTarget();
        return a && SetWindowPos(a->_hwnd, _hwnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }

    // ---- the question about closing a window with several programs, drawn over the window
    // tabs with a program running (settings tabs and ended programs do not count)
    struct RunningTab
    {
        uint64_t id;
        std::wstring title;
        Icon icon;
        bool active;
    };
    std::vector<RunningTab> Running()
    {
        std::vector<RunningTab> list;
        std::lock_guard lock(_sessLock);
        for (size_t i = 0; i < _sessions.size(); ++i)
        {
            Session* tab = _sessions[i].get();
            Session* shown = tab->group ? tab->group->focus : tab;
            for (Session* s : PanesOf(tab))  // every pane of a tab is a program of its own
                if (!s->page && !s->ended)
                    list.push_back({ s->id, s->TabTitle(), s->icon, static_cast<int>(i) == _active && s == shown });
        }
        return list;
    }

    // true: the window can be closed now
    bool ConfirmClose()
    {
        if (_asking)
            return false;
        if (Running().size() < 2 || GetEnvironmentVariableW(L"FASTTERM_TEST", nullptr, 0))
            return true;
        EndMenu();
        _notices.clear();  // the window goes: what they said no longer matters
        EndDrag();
        if (IsIconic(_hwnd))
            ShowWindow(_hwnd, SW_RESTORE);
        SetForegroundWindow(_hwnd);
        _asking = true;
        _askFocus = 1;
        _askHover = _askPress = -1;
        _askScroll = 0;
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayScroll = _chrome.overlayScrollTo = 0;
        }
        _askThumb = -1;
        SetHover(Hit::None, -1);
        BuildAsk();
        return false;
    }

    void EndAsk()
    {
        _asking = false;
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayTarget = 0;
        }
        SetEvent(_wake);
    }

    // ---- questions inside one pane (Session::ask): a program asks for another size or font, a paste of
    // several lines. Drawn over that pane only; that pane gets no keys or clicks until it is answered.
    void ShowPaneAsk(Session* s, std::wstring title, std::vector<std::wstring> lines, std::vector<std::wstring> buttons,
                     int focus, int cancel, std::function<void(int, bool)> done)
    {
        auto a = std::make_unique<Session::PaneAsk>();
        a->title = std::move(title);
        a->lines = std::move(lines);
        a->buttons = std::move(buttons);
        a->focus = focus;
        a->cancel = cancel;
        a->done = std::move(done);
        s->ask = std::move(a);  // a newer question replaces the one there (that one counts as not answered)
        BuildPaneAsks();
    }

    void EndPaneAsk(Session* s, int choice)
    {
        if (!s->ask)
            return;
        auto done = std::move(s->ask->done);
        const bool check = s->ask->check;
        s->ask.reset();
        BuildPaneAsks();
        if (done)
            done(choice, check);
    }

    void BuildPaneAsks()
    {
        std::vector<Session*> shown;
        {
            std::lock_guard lock(_sessLock);
            if (!_sessions.empty())
                shown = PanesOf(_sessions[_active].get());
        }
        constexpr uint32_t CARD = 0x2B2B2B, EDGE = 0x454545, DIM = 0xC5C5C5, ACCENT = 0xFF9D2E;
        const float k = _dpi / 96.0f;
        auto S = [&](int v) { return Scaled(k, v); };
        std::vector<UiDraw> d;
        auto add = [&](UiDraw::Kind kind, RECT r, uint32_t color, float radius = 0, float alpha = 1.0f) -> UiDraw& {
            UiDraw u;
            u.kind = kind;
            u.rc = r;
            u.color = color;
            u.radius = radius;
            u.alpha = alpha;
            d.push_back(std::move(u));
            return d.back();
        };
        auto text = [&](RECT r, const std::wstring& s, int size, uint32_t color, bool bold = false, int align = 0) {
            UiDraw& u = add(UiDraw::Text, r, color);
            u.text = s;
            u.size = size * k;
            u.bold = bold;
            u.align = align;
        };
        for (Session* s : shown)  // panes kept smaller than they are: the unused part, darker
        {
            if (!s->fixedCols && !s->fixedRows)
                continue;
            int cols = 0, rows = 0;
            s->term.GetSize(cols, rows);
            const RECT p = s->paneRc;
            const int right = p.left + PAD + cols * s->cellW.load(), bottom = p.top + PAD + rows * s->cellH.load();
            if (right < p.right)
                add(UiDraw::Fill, { right, p.top, p.right, p.bottom }, 0x000000, 0, 0.45f);
            if (bottom < p.bottom)
                add(UiDraw::Fill, { p.left, bottom, std::min<LONG>(right, p.right), p.bottom }, 0x000000, 0, 0.45f);
            const int line = std::max(1, S(1));  // where the grid ends
            if (right < p.right)
                add(UiDraw::Fill, { right, p.top, right + line, std::min<LONG>(bottom, p.bottom) }, 0x3A3A3A);
            if (bottom < p.bottom)
                add(UiDraw::Fill, { p.left, bottom, std::min<LONG>(right + line, p.right), bottom + line }, 0x3A3A3A);
        }
        for (Session* s : shown)
        {
            if (!s->ask)
                continue;
            Session::PaneAsk& a = *s->ask;
            const RECT p = s->paneRc;
            const int pw = p.right - p.left, ph = p.bottom - p.top;
            add(UiDraw::Clip, p, 0);
            add(UiDraw::Fill, p, 0x000000, 0, 0.55f);
            const int lineH = S(20), btnH = S(32);
            const int w = std::max(S(160), std::min<int>(a.preview ? S(640) : S(480), pw - S(16)));
            const int h = S(20) + S(28) + static_cast<int>(a.lines.size()) * lineH + (a.preview ? a.previewH + S(12) : 0) +
                          (a.hasCheck ? S(30) : 0) + S(16) + btnH + S(20);
            const int x = p.left + (pw - w) / 2, y = p.top + std::max<int>(S(8), (ph - h) / 2);
            const float rad = 8 * k;
            add(UiDraw::Fill, { x, y, x + w, y + h }, CARD, rad);
            add(UiDraw::Stroke, { x, y, x + w, y + h }, EDGE, rad);
            const int l = x + S(20), r = x + w - S(20);
            int cy = y + S(18);
            text({ l, cy, r, cy + S(26) }, a.title, 16, 0xFFFFFF, true);
            cy += S(30);
            for (const auto& line : a.lines)
            {
                text({ l, cy, r, cy + lineH }, line, 13, DIM);
                cy += lineH;
            }
            if (a.preview)
            {
                cy += S(6);
                a.preview(d, { l, cy, r, cy + a.previewH }, a.hot >= 0 ? a.hot : a.focus);
                cy += a.previewH + S(6);
            }
            if (a.hasCheck)
            {
                cy += S(6);
                const RECT box{ l, cy + S(2), l + S(16), cy + S(18) };
                add(UiDraw::Fill, box, a.check ? ACCENT : 0x383838, 3 * k);
                add(UiDraw::Stroke, box, a.check ? ACCENT : 0x5A5A5A, 3 * k);
                if (a.check)
                {
                    UiDraw& g = add(UiDraw::Glyph, box, 0x1B1B1B);
                    g.text = L"\xE73E";  // check mark
                    g.size = 11 * k;
                    g.align = 1;
                }
                text({ box.right + S(8), cy, r, cy + S(20) }, a.checkLabel, 13, DIM);
                a.checkRc = { l, cy, r, cy + S(20) };
                cy += S(24);
            }
            // buttons from the right, in reading order
            a.btn.assign(a.buttons.size(), RECT{});
            int bx = r;
            const int by = y + h - S(20) - btnH;
            for (int i = static_cast<int>(a.buttons.size()) - 1; i >= 0; --i)
            {
                const int bw = std::max(S(88), S(24) + static_cast<int>(a.buttons[i].size()) * S(7));
                a.btn[i] = { bx - bw, by, bx, by + btnH };
                bx -= bw + S(8);
            }
            for (size_t i = 0; i < a.buttons.size(); ++i)
            {
                const bool main = static_cast<int>(i) == a.focus, hot = static_cast<int>(i) == a.hot;
                if (main)
                    add(UiDraw::Fill, a.btn[i], hot ? 0xFFB04F : ACCENT, 4 * k, hot && a.press ? 0.8f : 1.0f);
                else
                {
                    add(UiDraw::Fill, a.btn[i], hot ? 0x454545 : 0x383838, 4 * k, hot && a.press ? 0.8f : 1.0f);
                    add(UiDraw::Stroke, a.btn[i], 0x4A4A4A, 4 * k);
                }
                text(a.btn[i], a.buttons[i], 13, main ? 0x1B1B1B : 0xFFFFFF, false, 1);
            }
            add(UiDraw::Unclip, p, 0);
        }
        {
            std::lock_guard c(_chromeLock);
            _chrome.paneAsks.swap(d);
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // the pane under this point has a question (client pixels)
    Session* AskAt(POINT pt)
    {
        std::vector<Session*> shown;
        {
            std::lock_guard lock(_sessLock);
            if (!_sessions.empty())
                shown = PanesOf(_sessions[_active].get());
        }
        for (Session* s : shown)
            if (s->ask && InRect(s->paneRc, pt.x, pt.y))
                return s;
        return nullptr;
    }

    bool PaneAskInput(UINT m, WPARAM w, LPARAM l, LRESULT& result)
    {
        result = 0;
        switch (m)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
        {
            Session* s = Focused();
            if (!s || !s->ask || Down(VK_CONTROL) || Down(VK_MENU))
                return false;  // shortcuts (tabs, panes, paste...) still work
            Session::PaneAsk& a = *s->ask;
            const int n = std::max(1, static_cast<int>(a.buttons.size()));
            if (w == VK_LEFT || (w == VK_TAB && Down(VK_SHIFT)))
                a.focus = (a.focus + n - 1) % n;
            else if (w == VK_RIGHT || w == VK_TAB)
                a.focus = (a.focus + 1) % n;
            else if (w == VK_RETURN || w == VK_SPACE)
            {
                _swallowChar = w == VK_RETURN ? L'\r' : L' ';
                EndPaneAsk(s, a.focus);
                return true;
            }
            else if (w == VK_ESCAPE)
            {
                _swallowChar = L'\x1b';
                EndPaneAsk(s, a.cancel);
                return true;
            }
            else if (w == 'R' && a.hasCheck)
                a.check = !a.check;
            else
                return true;  // the pane waits for the answer
            BuildPaneAsks();
            return true;
        }
        case WM_KEYUP:
        case WM_SYSKEYUP:
        case WM_CHAR:
        {
            Session* s = Focused();
            return s && s->ask && !Down(VK_CONTROL) && !Down(VK_MENU);
        }
        case WM_MOUSELEAVE:
        {
            bool changed = false;
            for (Session* s : AllSessions())
                if (s->ask && (s->ask->hot >= 0 || s->ask->press))
                    s->ask->hot = -1, s->ask->press = false, changed = true;
            if (changed)
                BuildPaneAsks();
            return false;
        }
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            ScreenToClient(_hwnd, &pt);
            return AskAt(pt) != nullptr;
        }
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        {
            const POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            bool changed = false;
            Session* at = AskAt(pt);
            for (Session* s : AllSessions())  // the pointer left a question: its button is no longer hot
                if (s->ask && s != at && (s->ask->hot >= 0 || s->ask->press))
                    s->ask->hot = -1, s->ask->press = false, changed = true;
            if (!at)
            {
                if (changed)
                    BuildPaneAsks();
                return false;
            }
            Session::PaneAsk& a = *at->ask;
            int hot = -1;
            for (size_t i = 0; i < a.btn.size(); ++i)
                if (InRect(a.btn[i], pt.x, pt.y))
                    hot = static_cast<int>(i);
            if (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK)
            {
                a.press = hot >= 0;
                changed = true;
            }
            else if (m == WM_LBUTTONUP && a.hasCheck && InRect(a.checkRc, pt.x, pt.y))
            {
                a.check = !a.check;
                changed = true;
            }
            else if (m == WM_LBUTTONUP)
            {
                const bool chose = a.press && hot >= 0;
                a.press = false;
                if (chose)
                {
                    EndPaneAsk(at, hot);
                    return true;
                }
                changed = true;
            }
            if (hot != a.hot)
                a.hot = hot, changed = true;
            if (m == WM_MOUSEMOVE)
            {
                TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, _hwnd, 0 };
                TrackMouseEvent(&t);
            }
            if (changed)
                BuildPaneAsks();
            return true;
        }
        default:
            return false;
        }
    }

    // ---- a program asked for other rows/columns (CSI 8 t, DECSLPP, DECSCPP) or another font (OSC 50).
    // The window never changes: only the font of that pane, so that the grid fits in it. What does not fit is
    // fitted to what the pane can hold, and the question says so.
    struct Fit
    {
        std::wstring font;
        int px = 0, cols = 0, rows = 0;
        int fixCols = 0, fixRows = 0;  // the grid kept at what was asked (0 = follows the pane)
        int cw = 1, ch = 1;            // cell in pixels with this font
        bool clipped = false;  // less than asked (the pane, or the smallest / biggest font, does not allow it)
        bool noFont = false;   // the font asked for is not installed: the current one stays
    };

    // searchFont: the font that best holds what was asked in this pane; otherwise the font stays when it fits
    Fit FitRequest(Session* s, const ConfigRequest& q, bool searchFont)
    {
        Fit f;
        f.font = s->font;
        if (!q.font.empty())
        {
            const auto fonts = MonospaceFonts();
            const auto it = std::find_if(fonts.begin(), fonts.end(), [&](const std::wstring& n) { return _wcsicmp(n.c_str(), q.font.c_str()) == 0; });
            if (it != fonts.end())
                f.font = *it;
            else
                f.noFont = true;
        }
        const RECT r = s->paneRc;
        const int W = std::max<int>(1, r.right - r.left - 2 * PAD), H = std::max<int>(1, r.bottom - r.top - 2 * PAD);
        auto grid = [&](int px, int& c, int& rr) {
            int cw = 1, ch = 1;
            Renderer::Measure(f.font, px, cw, ch);
            c = std::max(1, W / std::max(1, cw));
            rr = std::max(1, H / std::max(1, ch));
        };
        auto fits = [&](int px) {
            int c, rr;
            grid(px, c, rr);
            return (!q.cols || c >= q.cols) && (!q.rows || rr >= q.rows);
        };
        constexpr int MIN_PX = 1, MAX_PX = 96;  // as Ctrl+/Ctrl-
        f.px = s->fontPx;
        if (q.pt > 0)
        {
            const int want = static_cast<int>(std::lround(q.pt * _dpi / 72.0));
            f.px = std::clamp(want, MIN_PX, MAX_PX);
            f.clipped |= f.px != want;
        }
        else if ((q.cols || q.rows) && (searchFont || !fits(f.px)))
        {
            // more than fits with this font: the biggest font that still holds it (fewer columns as it grows).
            // Fewer than fits: the font stays and the grid is cut to what was asked (below).
            int lo = MIN_PX, hi = MAX_PX;
            if (!fits(lo))
                f.px = lo;
            else
            {
                while (lo < hi)
                {
                    const int mid = (lo + hi + 1) / 2;
                    if (fits(mid))
                        lo = mid;
                    else
                        hi = mid - 1;
                }
                f.px = lo;
            }
        }
        grid(f.px, f.cols, f.rows);
        Renderer::Measure(f.font, f.px, f.cw, f.ch);
        f.clipped |= (q.cols && f.cols < q.cols) || (q.rows && f.rows < q.rows);
        // what was asked, as far as it fits; the rest of the pane is left unused
        if (q.cols)
            f.fixCols = f.cols = std::min(f.cols, q.cols);
        else
            f.fixCols = s->fixedCols ? std::min(f.cols, s->fixedCols) : 0;  // not asked: as it was
        if (q.rows)
            f.fixRows = f.rows = std::min(f.rows, q.rows);
        else
            f.fixRows = s->fixedRows ? std::min(f.rows, s->fixedRows) : 0;
        if (f.fixCols)
            f.cols = f.fixCols;
        if (f.fixRows)
            f.rows = f.fixRows;
        return f;
    }

    static std::wstring Pt(int px, int dpi)
    {
        wchar_t b[32];
        swprintf(b, 32, L"%.1f", std::round(px * 72.0 * 10 / dpi) / 10);  // as Session::PixelInfo (OSC 50 ?)
        std::wstring s = b;
        if (s.size() > 2 && s.compare(s.size() - 2, 2, L".0") == 0)
            s.resize(s.size() - 2);
        return s;
    }

    void ApplyFit(Session* s, const Fit& f)
    {
        {
            std::lock_guard lock(_sessLock);
            s->SetFont(f.font, f.px);
            s->fixedCols = f.fixCols;
            s->fixedRows = f.fixRows;
        }
        RECT rc;
        FullClient(rc);
        FitGrid(rc.right, rc.bottom);
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // the ways a request can be met, for the question: the window grows or shrinks (a tab without panes),
    // the font changes so it fits the pane, or the font stays and part of the pane is used
    enum ResizeWay { WAY_WINDOW, WAY_FONT, WAY_PART };
    struct Way
    {
        ResizeWay kind = WAY_FONT;
        Fit fit;
        RECT win{};          // WAY_WINDOW: the new window (screen pixels)
        RECT oldWin{}, work{};
    };

    static void UiAdd(std::vector<UiDraw>& d, UiDraw::Kind kind, RECT r, uint32_t color, float radius = 0, float alpha = 1.0f)
    {
        UiDraw u;
        u.kind = kind;
        u.rc = r;
        u.color = color;
        u.radius = radius;
        u.alpha = alpha;
        d.push_back(std::move(u));
    }

    static void UiText(std::vector<UiDraw>& d, RECT r, const std::wstring& s, float size, uint32_t color, int align = 0)
    {
        UiDraw u;
        u.kind = UiDraw::Text;
        u.rc = r;
        u.color = color;
        u.text = s;
        u.size = size;
        u.align = align;
        d.push_back(std::move(u));
    }

    // the window that holds cols x rows of this pane (a tab without panes) with font f, inside the monitor
    Way WindowWay(Session* s, const ConfigRequest& q, const Fit& font)
    {
        Way w;
        w.kind = WAY_WINDOW;
        w.fit = font;
        w.fit.fixCols = w.fit.fixRows = 0;
        int curCols = 0, curRows = 0;
        s->term.GetSize(curCols, curRows);
        const int wantCols = q.cols ? q.cols : curCols, wantRows = q.rows ? q.rows : curRows;
        if (IsZoomed(_hwnd))
        {
            WINDOWPLACEMENT wp{ sizeof(wp) };
            GetWindowPlacement(_hwnd, &wp);
            w.oldWin = wp.rcNormalPosition;
        }
        else
            GetWindowRect(_hwnd, &w.oldWin);
        RECT now;
        GetWindowRect(_hwnd, &now);
        const RECT p = s->paneRc;
        const int extraW = (now.right - now.left) - (p.right - p.left), extraH = (now.bottom - now.top) - (p.bottom - p.top);
        MONITORINFO mi{ sizeof(mi) };
        GetMonitorInfoW(MonitorFromWindow(_hwnd, MONITOR_DEFAULTTONEAREST), &mi);
        w.work = mi.rcWork;
        const int maxW = w.work.right - w.work.left, maxH = w.work.bottom - w.work.top;
        const int cw = std::max(1, w.fit.cw), ch = std::max(1, w.fit.ch);
        int width = extraW + 2 * PAD + wantCols * cw, height = extraH + 2 * PAD + wantRows * ch;
        width = std::min(width, maxW);
        height = std::min(height, maxH);
        w.fit.cols = std::max(1, (width - extraW - 2 * PAD) / cw);
        w.fit.rows = std::max(1, (height - extraH - 2 * PAD) / ch);
        w.fit.clipped = w.fit.cols < wantCols || w.fit.rows < wantRows || font.clipped;
        int x = w.oldWin.left, y = w.oldWin.top;
        x = std::clamp<int>(x, w.work.left, w.work.right - width);
        y = std::clamp<int>(y, w.work.top, w.work.bottom - height);
        w.win = { x, y, x + width, y + height };
        return w;
    }

    void ApplyWay(Session* s, const Way& w)
    {
        if (w.kind != WAY_WINDOW)
            return ApplyFit(s, w.fit);
        {
            std::lock_guard lock(_sessLock);
            s->SetFont(w.fit.font, w.fit.px);
            s->fixedCols = s->fixedRows = 0;
        }
        if (IsZoomed(_hwnd))
            ShowWindow(_hwnd, SW_RESTORE);
        SetWindowPos(_hwnd, nullptr, w.win.left, w.win.top, w.win.right - w.win.left, w.win.bottom - w.win.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        RECT rc;
        FullClient(rc);
        FitGrid(rc.right, rc.bottom);  // the font may have changed with the same window
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // a small picture of what a way does: the screen with the old and the new window, or the pane with the
    // part the grid uses (and its rows, so the size of the font shows)
    void DrawWay(std::vector<UiDraw>& d, RECT a, const Way& w, const RECT& pane, int oldPx)
    {
        const float k = _dpi / 96.0f;
        constexpr uint32_t ACCENT = 0xFF9D2E, DIM = 0xC5C5C5;
        const RECT pic{ a.left, a.top, a.right, a.bottom - Scaled(k, 24) };
        auto fit = [&](RECT universe) {
            const float uw = float(std::max<LONG>(1, universe.right - universe.left)), uh = float(std::max<LONG>(1, universe.bottom - universe.top));
            const float sc = std::min((pic.right - pic.left) / uw, (pic.bottom - pic.top) / uh);
            const float ox = pic.left + ((pic.right - pic.left) - uw * sc) / 2, oy = pic.top + ((pic.bottom - pic.top) - uh * sc) / 2;
            return [=](RECT r) {
                return RECT{ LONG(ox + (r.left - universe.left) * sc), LONG(oy + (r.top - universe.top) * sc),
                             LONG(ox + (r.right - universe.left) * sc), LONG(oy + (r.bottom - universe.top) * sc) };
            };
        };
        std::wstring label;
        if (w.kind == WAY_WINDOW)
        {
            RECT u = w.work;
            UnionRect(&u, &u, &w.oldWin);
            UnionRect(&u, &u, &w.win);
            const auto map = fit(u);
            UiAdd(d, UiDraw::Fill, map(w.work), 0x1C1C1C, 3 * k);
            UiAdd(d, UiDraw::Stroke, map(w.work), 0x3A3A3A, 3 * k);
            UiAdd(d, UiDraw::Stroke, map(w.oldWin), 0x6E6E6E, 2 * k);
            UiAdd(d, UiDraw::Fill, map(w.win), ACCENT, 2 * k, 0.22f);
            UiAdd(d, UiDraw::Stroke, map(w.win), ACCENT, 2 * k);
            label = L"Ventana de " + std::to_wstring(w.oldWin.right - w.oldWin.left) + L"x" + std::to_wstring(w.oldWin.bottom - w.oldWin.top) +
                    L" a " + std::to_wstring(w.win.right - w.win.left) + L"x" + std::to_wstring(w.win.bottom - w.win.top) + L" px, " +
                    std::to_wstring(w.fit.cols) + L" x " + std::to_wstring(w.fit.rows) +
                    (w.fit.px == oldPx ? L", misma letra" : L", letra de " + Pt(w.fit.px, _dpi) + L" pt") +
                    (w.fit.clipped ? L" (no cabe en la pantalla: ajustado)" : L"");
        }
        else
        {
            const auto map = fit(pane);
            UiAdd(d, UiDraw::Fill, map(pane), 0x101010, 2 * k);
            UiAdd(d, UiDraw::Stroke, map(pane), 0x3A3A3A, 2 * k);
            const RECT used{ pane.left + PAD, pane.top + PAD, std::min<LONG>(pane.right, pane.left + PAD + w.fit.cols * w.fit.cw),
                             std::min<LONG>(pane.bottom, pane.top + PAD + w.fit.rows * w.fit.ch) };
            const RECT u = map(used);
            UiAdd(d, UiDraw::Fill, u, ACCENT, 0, 0.18f);
            const float step = float(u.bottom - u.top) / std::max(1, w.fit.rows);
            if (step >= 3)  // the rows: closer together = smaller font
                for (int r = 1; r < w.fit.rows && r < 300; ++r)
                {
                    const LONG y = u.top + LONG(r * step);
                    UiAdd(d, UiDraw::Fill, { u.left, y, u.right, y + 1 }, ACCENT, 0, 0.25f);
                }
            UiAdd(d, UiDraw::Stroke, u, ACCENT, 0);
            label = std::to_wstring(w.fit.cols) + L" x " + std::to_wstring(w.fit.rows) +
                    (w.fit.px == oldPx ? L", misma letra (" + Pt(w.fit.px, _dpi) + L" pt)" : L", letra de " + Pt(oldPx, _dpi) + L" a " + Pt(w.fit.px, _dpi) + L" pt") +
                    (w.kind == WAY_PART ? L"; el resto del panel queda sin usar (Ctrl+0 lo devuelve)" : L" en el mismo panel") +
                    (w.fit.clipped ? L" (ajustado a lo que cabe)" : L"");
        }
        UiText(d, { a.left, a.bottom - Scaled(k, 22), a.right, a.bottom }, label, 12.5f * k, DIM, 1);
    }

    void ProgramRequest(uint64_t id)
    {
        Session* s = SessionById(id);
        if (!s)
            return;
        ConfigRequest q;
        if (!s->term.TakeRequest(q) || s->page || _settings.programResize == 0)
            return;
        bool alone;
        {
            std::lock_guard lock(_sessLock);
            Session* tab = TabOfLocked(s);
            alone = tab && !tab->group;
        }
        const bool size = q.cols || q.rows;
        std::vector<Way> ways;
        const Fit inPane = FitRequest(s, q, false);  // the font as it is (or the one asked): what fits now
        if (alone && (size || q.pt > 0))
        {
            Fit same = inPane;  // the window changes, the font does not (unless a font size was asked)
            if (!(q.pt > 0))
                same.px = s->fontPx;
            same.clipped = false;
            Renderer::Measure(same.font, same.px, same.cw, same.ch);
            ways.push_back(WindowWay(s, q, same));
        }
        {
            Way f;
            f.kind = WAY_FONT;
            f.fit = FitRequest(s, q, true);
            ways.push_back(f);
        }
        if (size && !inPane.clipped && (inPane.fixCols || inPane.fixRows) && inPane.px == s->fontPx)
        {
            Way p;
            p.kind = WAY_PART;
            p.fit = inPane;
            ways.push_back(p);
        }
        // ways that change nothing are left out
        std::erase_if(ways, [&](const Way& w) {
            if (w.kind == WAY_WINDOW)
            {
                RECT now;
                GetWindowRect(_hwnd, &now);
                return EqualRect(&now, &w.win) && w.fit.px == s->fontPx && w.fit.font == s->font;
            }
            return w.fit.px == s->fontPx && w.fit.font == s->font && w.fit.fixCols == s->fixedCols && w.fit.fixRows == s->fixedRows;
        });
        if (ways.empty())
            return;
        for (const Way& w : ways)
            if (s->autoMode == w.kind)  // "Recordar en este panel"
                return ApplyWay(s, w);
        std::wstring want;
        auto part = [&](const std::wstring& p) { want += (want.empty() ? L"" : L", ") + p; };
        if (q.cols && q.rows)
            part(std::to_wstring(q.cols) + L" x " + std::to_wstring(q.rows));
        else if (q.cols)
            part(std::to_wstring(q.cols) + L" columnas");
        else if (q.rows)
            part(std::to_wstring(q.rows) + L" filas");
        if (q.pt > 0)
        {
            wchar_t b[32];
            swprintf(b, 32, L"letra de %g pt", q.pt);
            part(b);
        }
        if (!q.font.empty())
            part(L"fuente " + q.font.substr(0, 40));
        std::vector<std::wstring> lines{ L"Pide " + want + L". ¿Cómo lo hago?" };
        if (inPane.noFont)
            lines.push_back(L"Esa fuente no está instalada: se queda " + inPane.font + L".");
        std::vector<std::wstring> buttons;
        int focus = 0;
        for (size_t i = 0; i < ways.size(); ++i)
        {
            buttons.push_back(ways[i].kind == WAY_WINDOW ? L"Cambiar la ventana" : ways[i].kind == WAY_FONT ? L"Cambiar la letra" : L"Usar parte del panel");
            if (ways[i].kind == (alone ? WAY_WINDOW : WAY_FONT))
                focus = static_cast<int>(i);
        }
        buttons.push_back(L"Rechazar");
        const int reject = static_cast<int>(buttons.size()) - 1;
        const RECT pane = s->paneRc;
        const int oldPx = s->fontPx;
        ShowPaneAsk(s, L"Este programa quiere cambiar el tamaño", std::move(lines), std::move(buttons), focus, reject,
                    [this, s, ways, reject](int c, bool remember) {
                        if (c < 0 || c >= reject)
                            return;
                        if (remember)
                            s->autoMode = ways[c].kind;
                        ApplyWay(s, ways[c]);
                    });
        Session::PaneAsk& a = *s->ask;
        a.previewH = Scaled(_dpi / 96.0f, 150);
        a.preview = [this, ways, pane, oldPx](std::vector<UiDraw>& d, RECT area, int i) {
            if (i >= 0 && i < static_cast<int>(ways.size()))
                DrawWay(d, area, ways[i], pane, oldPx);
            else
                UiText(d, area, L"No cambia nada.", 13 * _dpi / 96.0f, 0xC5C5C5, 1);
        };
        a.hasCheck = true;
        a.checkLabel = L"Recordar en este panel (R)";
        BuildPaneAsks();
    }

    // ---- notices: something went wrong, drawn over the window like the question, with one button
    struct Notice
    {
        std::wstring title;
        std::vector<std::wstring> lines;
        std::function<void()> done;  // after "Aceptar"
    };

    void ShowNotice(std::wstring title, std::vector<std::wstring> lines, std::function<void()> done = nullptr)
    {
        _notices.push_back({ std::move(title), std::move(lines), std::move(done) });
        if (_notices.size() > 1)
            return;  // after the one on screen
        EndMenu();
        EndDrag();
        SetHover(Hit::None, -1);
        _noticeHot = _noticePress = false;
        BuildNotice();
    }

    void EndNotice()
    {
        if (_notices.empty())
            return;
        auto done = std::move(_notices.front().done);
        _notices.erase(_notices.begin());
        if (!_notices.empty())
            BuildNotice();
        else
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayTarget = 0;
        }
        _chromeDirty = true;
        SetEvent(_wake);
        if (done)
            done();
    }

    void BuildNotice()
    {
        if (_notices.empty() || _asking)
            return;
        const Notice& n = _notices.front();
        constexpr uint32_t CARD = 0x2B2B2B, FOOT = 0x202020, EDGE = 0x454545, DIM = 0xC5C5C5;
        RECT rc;
        FullClient(rc);
        const float k = _dpi / 96.0f;
        auto S = [&](int v) { return Scaled(k, v); };
        std::vector<UiDraw> d;
        auto add = [&](UiDraw::Kind kind, RECT r, uint32_t color, float radius = 0, float alpha = 1.0f) -> UiDraw& {
            UiDraw u;
            u.kind = kind;
            u.rc = r;
            u.color = color;
            u.radius = radius;
            u.alpha = alpha;
            d.push_back(std::move(u));
            return d.back();
        };
        auto text = [&](RECT r, const std::wstring& s, int size, uint32_t color, bool bold = false, int align = 0) {
            UiDraw& u = add(UiDraw::Text, r, color);
            u.text = s;
            u.size = size * k;
            u.bold = bold;
            u.align = align;
        };
        const int lineH = S(22), foot = S(80);
        const int h = S(24 + 28 + 10) + static_cast<int>(n.lines.size()) * lineH + S(14) + foot;
        const int w = std::min<int>(S(440), rc.right - S(32));
        const int x = (rc.right - w) / 2, y = std::max<int>(S(8), (rc.bottom - h) / 2);
        const float rad = 8 * k;
        add(UiDraw::Fill, { 0, -S(20), rc.right, rc.bottom + S(20) }, 0x000000, 0, 0.5f);
        for (int i = 5; i > 0; --i)  // shadow
            add(UiDraw::Fill, { x - S(2 * i), y - S(i), x + w + S(2 * i), y + h + S(3 * i) }, 0x000000, rad + 2 * i * k, 0.07f);
        add(UiDraw::Fill, { x, y, x + w, y + h }, FOOT, rad);
        add(UiDraw::Fill, { x, y, x + w, y + h - foot }, CARD, rad);
        add(UiDraw::Fill, { x, y + h - foot - S(16), x + w, y + h - foot }, CARD);
        add(UiDraw::Fill, { x, y + h - foot, x + w, y + h - foot + std::max(1, S(1)) }, 0x1C1C1C);
        add(UiDraw::Stroke, { x, y, x + w, y + h }, EDGE, rad);
        const int l = x + S(24), r = x + w - S(24);
        int cy = y + S(24);
        text({ l, cy, r, cy + S(28) }, n.title, 20, 0xFFFFFF, true);
        cy += S(38);
        for (const auto& line : n.lines)
        {
            text({ l, cy, r, cy + lineH }, line, 14, DIM);
            cy += lineH;
        }
        const int by = y + h - foot + S(24), bh = S(32), bw = (r - l - S(8)) / 2;
        _noticeBtn = { r - bw, by, r, by + bh };
        add(UiDraw::Fill, _noticeBtn, _noticeHot ? 0xFFB04F : 0xFF9D2E, 4 * k, _noticeHot && _noticePress ? 0.8f : 1.0f);
        text(_noticeBtn, L"Aceptar", 14, 0x1B1B1B, false, 1);
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlay.swap(d);
            _chrome.overlayScroll = _chrome.overlayScrollTo = 0;
            _chrome.overlayTarget = 1;
            _chrome.overlaySlide = 12;
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // like the question: everything goes to it while it is open
    bool NoticeInput(UINT m, WPARAM w, LPARAM l, LRESULT& result)
    {
        result = 0;
        switch (m)
        {
        case WM_KEYDOWN:
            if ((w == VK_ESCAPE || w == VK_RETURN || w == VK_SPACE) && !(l & (1 << 30)))
            {
                _swallowChar = w == VK_ESCAPE ? L'\x1b' : w == VK_RETURN ? L'\r' : L' ';
                EndNotice();
            }
            return true;
        case WM_KEYUP:
        case WM_CHAR:
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
            return true;
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
        {
            const bool over = m != WM_MOUSELEAVE && InRect(_noticeBtn, GET_X_LPARAM(l), GET_Y_LPARAM(l));
            if (m == WM_MOUSEMOVE)
            {
                TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, _hwnd, 0 };
                TrackMouseEvent(&t);
            }
            const bool wasPressed = _noticePress;
            if (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK)
                _noticePress = over;
            else if (m == WM_LBUTTONUP)
            {
                _noticePress = false;
                if (over && wasPressed)
                    return EndNotice(), true;
            }
            if (over != _noticeHot || _noticePress != wasPressed)
            {
                _noticeHot = over;
                BuildNotice();
            }
            return true;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) != HTCLIENT)
                return false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            result = TRUE;
            return true;
        case WM_NCHITTEST:
        {
            result = DefWindowProcW(_hwnd, m, w, l);
            if (result == HTCLIENT)
            {
                POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
                ScreenToClient(_hwnd, &pt);
                if (pt.y < BarH())  // the window can still be moved
                    result = HTCAPTION;
            }
            return true;
        }
        }
        return false;
    }

    // 0 = close, 1 = cancel, 2 + i = do not close and go to that tab of the list
    void AnswerAsk(int what)
    {
        const uint64_t id = what >= 2 && what - 2 < static_cast<int>(_askRows.size()) ? _askRows[what - 2].id : 0;
        EndAsk();
        if (what == 0)
        {
            DestroyWindow(_hwnd);
            return;
        }
        int tab = -1;
        Session* pane = nullptr;
        if (what >= 2)
        {
            std::lock_guard lock(_sessLock);
            for (size_t i = 0; i < _sessions.size(); ++i)
                for (Session* s : PanesOf(_sessions[i].get()))
                    if (s->id == id)
                        tab = static_cast<int>(i), pane = s;
        }
        if (tab >= 0)
        {
            SelectTab(tab);
            FocusPane(pane);
        }
    }

    // 0, 1: buttons; 2 + i: row; ASK_X + i: close button of the row
    static constexpr int ASK_X = 100000;
    void AskCloseRow(int i)
    {
        if (i < 0 || i >= static_cast<int>(_askRows.size()))
            return;
        Session* s = SessionById(_askRows[i].id);
        if (!s)
            return;
        ClosePane(s);  // TabsChanged brings the list up to date; the last tab takes the window with it
        if (_hwnd && _asking)
            AskScrollTo(_askScroll);  // another row may be under the pointer now
    }

    int AskHit(int x, int y)
    {
        for (int i = 0; i < 2; ++i)
            if (InRect(_askBtn[i], x, y))
                return i;
        const int row = y + AskScrolled();
        if (InRect(_askList, x, y))
            for (size_t i = 0; i < _askRows.size(); ++i)
                if (InRect(_askRows[i].rc, x, row))
                    return static_cast<int>(i) + (InRect(_askRows[i].close, x, row) ? ASK_X : 2);
        return -1;
    }

    // where the list is right now, on its way to _askScroll
    int AskScrolled()
    {
        std::lock_guard c(_chromeLock);
        return static_cast<int>(std::lround(_chrome.overlayScroll));
    }

    // the handle of the scroll bar, right now
    RECT AskHandle()
    {
        RECT r = _askHandle;
        if (_askMax > 0)
            OffsetRect(&r, 0, MulDiv(AskScrolled(), (_askBar.bottom - _askBar.top) - (r.bottom - r.top), _askMax));
        return r;
    }

    void AskScrollTo(int px, bool now = false)
    {
        _askScroll = px;  // BuildAsk keeps it inside
        BuildAsk();
        if (now)
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayScroll = _chrome.overlayScrollTo;
        }
        AskRehover();
    }

    // what is under the pointer changed without moving it
    void AskRehover()
    {
        if (!_asking)
            return;
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(_hwnd, &pt);
        if (const int over = AskHit(pt.x, pt.y); _asking && over != _askHover)
        {
            _askHover = over;
            BuildAsk();
        }
    }

    void BuildAsk()
    {
        if (!_asking)
            return;
        const auto list = Running();
        const int n = static_cast<int>(list.size());
        if (n == 0)  // all ended meanwhile
            return EndAsk();
        constexpr uint32_t CARD = 0x2B2B2B, FOOT = 0x202020, EDGE = 0x454545, DIM = 0xC5C5C5, RED = 0xC42B1C, RED_HOT = 0xD13C2E;
        RECT rc;
        FullClient(rc);
        const float k = _dpi / 96.0f;
        auto S = [&](int v) { return Scaled(k, v); };
        std::vector<UiDraw> d;
        auto add = [&](UiDraw::Kind kind, RECT r, uint32_t color, float radius = 0, float alpha = 1.0f) -> UiDraw& {
            UiDraw u;
            u.kind = kind;
            u.rc = r;
            u.color = color;
            u.radius = radius;
            u.alpha = alpha;
            d.push_back(std::move(u));
            return d.back();
        };
        auto text = [&](RECT r, const std::wstring& s, int size, uint32_t color, bool bold = false, int align = 0) {
            UiDraw& u = add(UiDraw::Text, r, color);
            u.text = s;
            u.size = size * k;
            u.bold = bold;
            u.align = align;
        };
        _askFocus = std::min(_askFocus, n + 1);
        const int rowH = S(34), fixed = S(24 + 28 + 6 + 22 + 12 + 16 + 80);
        // all of them, or as many as fit (and a half, so that it is seen that there are more)
        const int room = std::max(rowH, static_cast<int>(rc.bottom) - S(32) - fixed);
        const int listH = std::min({ n * rowH, rowH * 13 / 2, room });
        const int w = std::min<int>(S(440), rc.right - S(32)), h = fixed + listH;
        const int x = (rc.right - w) / 2, y = std::max<int>(S(8), (rc.bottom - h) / 2);
        const float rad = 8 * k;
        // a bit more than the window: it moves while it appears
        add(UiDraw::Fill, { 0, -S(20), rc.right, rc.bottom + S(20) }, 0x000000, 0, 0.5f);
        for (int i = 5; i > 0; --i)  // shadow
            add(UiDraw::Fill, { x - S(2 * i), y - S(i), x + w + S(2 * i), y + h + S(3 * i) }, 0x000000, rad + 2 * i * k, 0.07f);
        add(UiDraw::Fill, { x, y, x + w, y + h }, FOOT, rad);
        add(UiDraw::Fill, { x, y, x + w, y + h - S(80) }, CARD, rad);
        add(UiDraw::Fill, { x, y + h - S(96), x + w, y + h - S(80) }, CARD);
        add(UiDraw::Fill, { x, y + h - S(80), x + w, y + h - S(80) + std::max(1, S(1)) }, 0x1C1C1C);
        add(UiDraw::Stroke, { x, y, x + w, y + h }, EDGE, rad);
        const int l = x + S(24), r = x + w - S(24);
        int cy = y + S(24);
        text({ l, cy, r, cy + S(28) }, n == 1 ? std::wstring(L"¿Cerrar la ventana?") : L"¿Cerrar las " + std::to_wstring(n) + L" pestañas?", 20, 0xFFFFFF, true);
        cy += S(34);
        text({ l, cy, r, cy + S(22) }, n == 1 ? L"Queda un programa en marcha:" : L"Se cerrarán los programas que están en marcha:", 14, DIM);
        cy += S(34);
        const int maxScroll = n * rowH - listH, barW = maxScroll > 0 ? S(14) : 0;
        _askScroll = std::clamp(_askScroll, 0, std::max(0, maxScroll));
        _askRowH = rowH;
        _askList = { l, cy, r - barW, cy + listH };
        _askBar = _askHandle = {};
        _askMax = std::max(0, maxScroll);
        _askRows.clear();
        add(UiDraw::Clip, { l, cy, r, cy + listH }, 0);
        for (int i = 0; i < n; ++i)
        {
            const int top = cy + i * rowH;
            const size_t first = d.size();
            const RECT row{ l, top, r - barW, top + rowH - S(2) };
            const int xs = S(24), xt = (row.top + row.bottom - xs) / 2;
            const RECT cross{ row.right - S(5) - xs, xt, row.right - S(5), xt + xs };
            _askRows.push_back({ list[i].id, row, cross });
            const bool hotX = _askHover == i + ASK_X, hot = _askHover == i + 2 || hotX, down = hot && _askPress == i + 2;
            add(UiDraw::Fill, row, 0xFFFFFF, 4 * k, down ? 0.06f : hot ? 0.11f : 0.04f);
            if (list[i].active)  // the one being seen
                add(UiDraw::Fill, { row.left, row.top + S(9), row.left + S(3), row.bottom - S(9) }, 0xFF9D2E, 1.5f * k);
            if (_askFocus == i + 2)
                add(UiDraw::Stroke, row, 0xFFFFFF, 4 * k);
            int tx = l + S(12);
            if (list[i].icon)
            {
                const int sz = S(16), iy = (row.top + row.bottom - sz) / 2;
                add(UiDraw::Image, { tx, iy, tx + sz, iy + sz }, 0xFFFFFF).image = list[i].icon;
                tx += sz + S(10);
            }
            text({ tx, row.top, cross.left - S(6), row.bottom }, list[i].title, 13, 0xFFFFFF);
            if (hotX)
                add(UiDraw::Fill, cross, RED, 4 * k, _askPress == i + ASK_X ? 0.75f : 1.0f);
            UiDraw& g = add(UiDraw::Glyph, cross, hotX ? 0xFFFFFF : DIM);
            g.text = L"\xE8BB";
            g.size = 9 * k;
            g.align = 1;
            for (size_t j = first; j < d.size(); ++j)
                d[j].scroll = 1.0f;
        }
        add(UiDraw::Unclip, {}, 0);
        if (maxScroll > 0)
        {
            _askBar = { r - barW, cy, r, cy + listH };
            const int len = std::max(S(24), listH * listH / (n * rowH));
            _askHandle = { r - S(6), cy, r, cy + len };
            add(UiDraw::Fill, _askHandle, 0xFFFFFF, 3 * k, _askThumb >= 0 ? 0.55f : 0.35f).scroll = -static_cast<float>(listH - len) / maxScroll;
        }
        const int by = y + h - S(80) + S(24), bh = S(32), gap = S(8), bw = (r - l - gap) / 2;
        _askBtn[0] = { l, by, l + bw, by + bh };
        _askBtn[1] = { r - bw, by, r, by + bh };
        for (int i = 0; i < 2; ++i)
        {
            const bool hot = _askHover == i, down = hot && _askPress == i;
            const RECT& b = _askBtn[i];
            add(UiDraw::Fill, b, i == 0 ? (hot ? RED_HOT : RED) : hot ? 0x3D3D3D : 0x373737, 4 * k, down ? 0.8f : 1.0f);
            if (i == 1)
                add(UiDraw::Stroke, b, 0x484848, 4 * k);
            if (_askFocus == i)
                add(UiDraw::Stroke, { b.left - S(3), b.top - S(3), b.right + S(3), b.bottom + S(3) }, 0xFFFFFF, 6 * k);
            text(b, i == 1 ? L"Cancelar" : n == 1 ? L"Cerrar" : L"Cerrar todo", 14, 0xFFFFFF, false, 1);
        }
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlay.swap(d);
            _chrome.overlayScrollTo = static_cast<float>(_askScroll);
            _chrome.overlaySlide = 12;
            _chrome.overlayTarget = 1;
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // everything the person does goes to the question while it is open; true = handled
    bool AskInput(UINT m, WPARAM w, LPARAM l, LRESULT& result)
    {
        result = 0;
        switch (m)
        {
        case WM_KEYDOWN:
            if (w == VK_ESCAPE || w == VK_RETURN || w == VK_SPACE)
            {
                _swallowChar = w == VK_ESCAPE ? L'\x1b' : w == VK_RETURN ? L'\r' : L' ';  // its character still comes
                if (!(l & (1 << 30)))  // not a key held down from before
                    AnswerAsk(w == VK_ESCAPE ? 1 : _askFocus);
            }
            else if (w == VK_TAB || w == VK_LEFT || w == VK_RIGHT)
            {
                _askFocus = w == VK_LEFT ? 0 : w == VK_RIGHT ? 1 : _askFocus >= 2 ? 1 : 1 - _askFocus;
                BuildAsk();
            }
            else if (w == VK_DELETE && _askFocus >= 2 && !(l & (1 << 30)))
                AskCloseRow(_askFocus - 2);
            else if (w == VK_UP || w == VK_DOWN || w == VK_HOME || w == VK_END)
            {
                // through the list; from the buttons it enters by the nearest end
                const int n = static_cast<int>(_askRows.size()), at = _askFocus - 2;
                const int to = w == VK_HOME ? 0 : w == VK_END ? n - 1 : at < 0 ? (w == VK_UP ? n - 1 : 0) : at + (w == VK_UP ? -1 : 1);
                _askFocus = to >= n ? 1 : std::max(0, to) + 2;
                if (_askFocus >= 2)
                {
                    const int top = (_askFocus - 2) * _askRowH, view = _askList.bottom - _askList.top;
                    if (top < _askScroll)
                        _askScroll = top;
                    else if (top + _askRowH > _askScroll + view)
                        _askScroll = top + _askRowH - view;
                }
                BuildAsk();
            }
            return true;
        case WM_MOUSEWHEEL:
            AskScrollTo(_askScroll - MulDiv(GET_WHEEL_DELTA_WPARAM(w), _askRowH * 3 / 2, WHEEL_DELTA));
            return true;
        case WM_KEYUP:
        case WM_CHAR:
        case WM_MOUSEHWHEEL:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
            return true;
        case WM_CAPTURECHANGED:
            if (_askThumb >= 0)
            {
                _askThumb = -1;
                BuildAsk();
            }
            return false;
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
        {
            const int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
            if (_askThumb >= 0 && m == WM_MOUSEMOVE)
            {
                const int travel = (_askBar.bottom - _askBar.top) - (_askHandle.bottom - _askHandle.top);
                AskScrollTo(travel > 0 ? MulDiv(my - _askThumb - _askBar.top, _askMax, travel) : 0, true);
                return true;
            }
            if (_askThumb >= 0 && m == WM_LBUTTONUP)
            {
                ReleaseCapture();  // WM_CAPTURECHANGED ends it
                return true;
            }
            if ((m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK) && InRect(_askBar, mx, my))
            {
                const RECT handle = AskHandle();
                if (my >= handle.top && my < handle.bottom)
                {
                    _askThumb = my - handle.top;
                    SetCapture(_hwnd);
                    BuildAsk();
                }
                else  // a page up or down
                    AskScrollTo(_askScroll + (my < handle.top ? -1 : 1) * (_askList.bottom - _askList.top));
                return true;
            }
            const int over = m == WM_MOUSELEAVE ? -1 : AskHit(mx, my);
            if (m == WM_MOUSEMOVE)
            {
                TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, _hwnd, 0 };
                TrackMouseEvent(&t);
                if (over == _askHover)
                    return true;
            }
            const int pressed = _askPress;
            _askHover = over;
            if (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK)
            {
                _askPress = over;
                if (over == 0 || over == 1)
                    _askFocus = over;
            }
            else if (m == WM_LBUTTONUP)
            {
                _askPress = -1;
                if (over >= 0 && over == pressed)
                {
                    if (over >= ASK_X)
                        AskCloseRow(over - ASK_X);
                    else
                        AnswerAsk(over);
                    return true;
                }
            }
            BuildAsk();
            return true;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) != HTCLIENT)
                return false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            result = TRUE;
            return true;
        case WM_NCHITTEST:
        {
            result = DefWindowProcW(_hwnd, m, w, l);
            if (result == HTCLIENT)
            {
                POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
                ScreenToClient(_hwnd, &pt);
                if (pt.y < BarH())  // the window can still be moved
                    result = HTCAPTION;
            }
            return true;
        }
        }
        return false;
    }

    void TabContextMenu(int tab)
    {
        SelectTab(tab);
        const bool several = SessionCount() > 1;
        Session* t = Active();
        Session* f = Focused();
        const bool grouped = t && t->group;
        std::vector<MenuItem> items;
        items.push_back({ L"Mover a una ventana nueva", L"", nullptr, L"\xE8A7", several, false, [this] { TabToNewWindow(); } });
        items.push_back({ .separator = true });
        // panes: next to the one with the focus, with its profile
        items.push_back({ L"Dividir a la derecha", L"", nullptr, L"\xE89F", CanInsert(t, f, true), false, [this] { SplitFocused(true); } });
        items.push_back({ L"Dividir abajo", L"", nullptr, L"\xE8C0", CanInsert(t, f, false), false, [this] { SplitFocused(false); } });
        if (grouped)
        {
            items.push_back({ L"Cerrar el panel", L"Ctrl+Mayús+W", nullptr, L"", true, false, [this] {
                                  if (Session* p = Focused())
                                      ClosePane(p);
                              } });
            items.push_back({ L"Separar los paneles en pestañas", L"", nullptr, L"", true, false, [this] { SeparatePanes(); } });
        }
        items.push_back({ .separator = true });
        items.push_back({ grouped ? L"Cerrar la pestaña" : L"Cerrar", grouped ? L"" : L"Ctrl+Mayús+W", nullptr, L"\xE8BB", true, false, [this] {
                              if (Session* s = Active())
                                  CloseTab(s);
                          } });
        items.push_back({ L"Cerrar las demás", L"", nullptr, L"", several, false, [this] {
                              Session* s = Active();
                              if (!s)
                                  return;
                              std::vector<Session*> others;
                              for (auto& x : _sessions)
                                  if (x.get() != s)
                                      others.push_back(x.get());
                              for (auto* x : others)
                                  CloseTab(x);
                          } });
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(_hwnd, &pt);
        OpenMenu(std::move(items), pt, false);
    }

    // ---- menus drawn over the window, with the look of the rest (the profiles, a tab's own)
    struct MenuItem
    {
        std::wstring label, keys;
        Icon icon;
        std::wstring glyph;  // when there is no icon
        bool enabled = true;
        bool separator = false;
        std::function<void()> run;
    };

    // at: client point of its top left corner; byButton: hangs from the profile button
    void OpenMenu(std::vector<MenuItem> items, POINT at, bool byButton, int width = 0, int hot = -1)
    {
        if (_asking || !_notices.empty() || items.empty())
            return;
        EndPanes();
        EndDrag();
        SetHover(Hit::None, -1);
        _menuItems = std::move(items);
        _menuAt = at;
        _menuOpen = true;
        _menuW = width;
        _menuHot = hot;
        _menuPress = -1;
        _menuScroll = 0;
        _menuEatUp = false;
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayScroll = _chrome.overlayScrollTo = 0;
            _chrome.menuOpen = byButton;
        }
        BuildMenu();  // places the rows
        if (hot >= 0)
        {
            MenuShow(hot);
            BuildMenu();
            std::lock_guard c(_chromeLock);
            _chrome.overlayScroll = _chrome.overlayScrollTo;  // opens already there
        }
    }

    void EndMenu()
    {
        EndPanes();  // one dropdown at a time
        if (!_menuOpen)
            return;
        _menuOpen = false;
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayTarget = 0;
            _chrome.menuOpen = false;
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    void ChooseMenu(int i)
    {
        if (i < 0 || i >= static_cast<int>(_menuItems.size()) || !_menuItems[i].enabled || _menuItems[i].separator)
            return;
        auto run = std::move(_menuItems[i].run);
        EndMenu();
        if (run)
            run();
    }

    int MenuHit(int x, int y)
    {
        if (!InRect(_menuList, x, y))
            return -1;
        const int row = y + MenuScrolled();
        for (size_t i = 0; i < _menuRows.size(); ++i)
            if (InRect(_menuRows[i], x, row))
                return _menuItems[i].enabled && !_menuItems[i].separator ? static_cast<int>(i) : -1;
        return -1;
    }

    int MenuScrolled()
    {
        std::lock_guard c(_chromeLock);
        return static_cast<int>(std::lround(_chrome.overlayScroll));
    }

    // the next item that can be chosen, from `from` towards `dir`
    int MenuStep(int from, int dir)
    {
        const int n = static_cast<int>(_menuItems.size());
        for (int k = 1; k <= n; ++k)
        {
            const int i = ((from < 0 ? (dir > 0 ? -1 : n) : from) + dir * k + 2 * n) % n;
            if (_menuItems[i].enabled && !_menuItems[i].separator)
                return i;
        }
        return -1;
    }

    void BuildMenu()
    {
        if (!_menuOpen)
            return;
        constexpr uint32_t CARD = 0x2C2C2C, EDGE = 0x454545, DIM = 0xA6A6A6, OFF = 0x707070, LINE = 0x3D3D3D;
        RECT rc;
        FullClient(rc);
        const float k = _dpi / 96.0f;
        auto S = [&](int v) { return Scaled(k, v); };
        std::vector<UiDraw> d;
        auto add = [&](UiDraw::Kind kind, RECT r, uint32_t color, float radius = 0, float alpha = 1.0f) -> UiDraw& {
            UiDraw u;
            u.kind = kind;
            u.rc = r;
            u.color = color;
            u.radius = radius;
            u.alpha = alpha;
            d.push_back(std::move(u));
            return d.back();
        };
        const int pad = S(4), rowH = S(32), sepH = S(9);
        int full = 0;
        for (const auto& it : _menuItems)
            full += it.separator ? sepH : rowH;
        const int w = std::min<int>(_menuW > 0 ? std::max(_menuW, S(160)) : S(300), rc.right - S(16));
        const int room = std::max<int>(rowH, rc.bottom - S(8) - BarH() - 2 * pad);  // it may open upwards
        const int listH = std::min(full, room);
        const int h = listH + 2 * pad;
        int x = std::clamp<int>(_menuAt.x, S(8), std::max<int>(S(8), rc.right - S(8) - w));
        int y = _menuAt.y;
        if (y + h > rc.bottom - S(8))  // a tab's menu low down opens upwards
            y = std::max<int>(BarH(), static_cast<int>(rc.bottom) - S(8) - h);
        _menuMax = std::max(0, full - listH);
        _menuScroll = std::clamp(_menuScroll, 0, _menuMax);
        const float rad = 8 * k;
        for (int i = 4; i > 0; --i)  // shadow
            add(UiDraw::Fill, { x - S(i), y, x + w + S(i), y + h + S(2 * i) }, 0x000000, rad + i * k, 0.06f);
        add(UiDraw::Fill, { x, y, x + w, y + h }, CARD, rad);
        add(UiDraw::Stroke, { x, y, x + w, y + h }, EDGE, rad);
        _menuCard = { x, y, x + w, y + h };
        _menuList = { x + pad, y + pad, x + w - pad, y + pad + listH };
        _menuRows.clear();
        add(UiDraw::Clip, _menuList, 0);
        int cy = y + pad;
        for (size_t i = 0; i < _menuItems.size(); ++i)
        {
            const auto& it = _menuItems[i];
            const size_t first = d.size();
            const RECT row{ x + pad, cy, x + w - pad, cy + (it.separator ? sepH : rowH) };
            _menuRows.push_back(row);
            cy = row.bottom;
            if (it.separator)
            {
                const int my = (row.top + row.bottom) / 2;
                add(UiDraw::Fill, { row.left - pad, my, row.right + pad, my + std::max(1, S(1)) }, LINE);
            }
            else
            {
                const bool hot = _menuHot == static_cast<int>(i) && it.enabled;
                if (hot)
                    add(UiDraw::Fill, row, 0xFFFFFF, 4 * k, _menuPress == static_cast<int>(i) ? 0.04f : 0.07f);
                const uint32_t color = it.enabled ? 0xFFFFFF : OFF;
                int tx = row.left + S(12);
                const int sz = S(16), iy = (row.top + row.bottom - sz) / 2;
                if (it.icon)
                    add(UiDraw::Image, { tx, iy, tx + sz, iy + sz }, 0xFFFFFF, 0, it.enabled ? 1.0f : 0.4f).image = it.icon;
                else if (!it.glyph.empty())
                {
                    UiDraw& g = add(UiDraw::Glyph, { tx, iy, tx + sz, iy + sz }, color);
                    g.text = it.glyph;
                    g.size = 14 * k;
                    g.align = 1;
                }
                tx += sz + S(12);
                const int keysW = it.keys.empty() ? 0 : S(96);
                UiDraw& t = add(UiDraw::Text, { tx, row.top, row.right - S(12) - keysW, row.bottom }, color);
                t.text = it.label;
                t.size = 14 * k;
                if (keysW)
                {
                    UiDraw& kk = add(UiDraw::Text, { row.right - S(12) - keysW, row.top, row.right - S(12), row.bottom }, it.enabled ? DIM : OFF);
                    kk.text = it.keys;
                    kk.size = 12 * k;
                    kk.align = 2;
                }
            }
            for (size_t j = first; j < d.size(); ++j)
                d[j].scroll = 1.0f;
        }
        add(UiDraw::Unclip, {}, 0);
        if (_menuMax > 0)  // only a sign that there is more: the wheel and the arrows move it
        {
            const int len = std::max(S(20), listH * listH / full);
            add(UiDraw::Fill, { x + w - S(5), _menuList.top, x + w - S(2), _menuList.top + len }, 0xFFFFFF, 1.5f * k, 0.35f).scroll =
                -static_cast<float>(listH - len) / _menuMax;
        }
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlay.swap(d);
            _chrome.overlayScrollTo = static_cast<float>(_menuScroll);
            _chrome.overlayTarget = 1;
            _chrome.overlaySlide = -6;
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    void MenuShow(int i)  // scrolls until that item is seen
    {
        if (i < 0 || i >= static_cast<int>(_menuRows.size()))
            return;
        // rows are kept where they are with no scroll
        const int top = _menuRows[i].top - _menuList.top, bottom = _menuRows[i].bottom - _menuList.top;
        const int view = _menuList.bottom - _menuList.top;
        if (top < _menuScroll)
            _menuScroll = top;
        else if (bottom > _menuScroll + view)
            _menuScroll = bottom - view;
    }

    // while it is open everything goes to it; a click elsewhere only closes it
    bool MenuInput(UINT m, WPARAM w, LPARAM l, LRESULT& result)
    {
        result = 0;
        switch (m)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (w == VK_ESCAPE || w == VK_MENU || m == WM_SYSKEYDOWN)
            {
                if (w == VK_ESCAPE)
                    _swallowChar = L'\x1b';
                EndMenu();
            }
            else if (w == VK_RETURN || w == VK_SPACE)
            {
                _swallowChar = w == VK_RETURN ? L'\r' : L' ';
                if (!(l & (1 << 30)))
                    ChooseMenu(_menuHot);
            }
            else if (w == VK_UP || w == VK_DOWN || w == VK_HOME || w == VK_END || w == VK_TAB)
            {
                const bool back = w == VK_UP || (w == VK_TAB && GetKeyState(VK_SHIFT) < 0);
                _menuHot = w == VK_HOME ? MenuStep(-1, 1) : w == VK_END ? MenuStep(-1, -1) : MenuStep(_menuHot, back ? -1 : 1);
                MenuShow(_menuHot);
                BuildMenu();
            }
            return true;
        case WM_KEYUP:
        case WM_SYSKEYUP:
        case WM_CHAR:
        case WM_SYSCHAR:
        case WM_MOUSEHWHEEL:
            return true;
        case WM_MOUSEWHEEL:
            if (_menuMax > 0)
            {
                _menuScroll = std::clamp(_menuScroll - MulDiv(GET_WHEEL_DELTA_WPARAM(w), Scaled(_dpi / 96.0f, 48), WHEEL_DELTA), 0, _menuMax);
                BuildMenu();
            }
            return true;
        case WM_SIZE:
        case WM_DPICHANGED:
        case WM_ACTIVATE:
        case WM_NCLBUTTONDOWN:
        case WM_NCRBUTTONDOWN:
        case WM_NCMBUTTONDOWN:
            if (m != WM_ACTIVATE || LOWORD(w) == WA_INACTIVE)
                EndMenu();
            return false;  // and it goes on as usual
        case WM_MOUSEMOVE:
        case WM_MOUSELEAVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: case WM_MBUTTONUP:
        {
            const int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
            const bool inside = m != WM_MOUSELEAVE && InRect(_menuCard, mx, my);
            const bool down = m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == WM_RBUTTONDOWN || m == WM_RBUTTONDBLCLK ||
                              m == WM_MBUTTONDOWN || m == WM_MBUTTONDBLCLK;
            if (down && !inside)
            {
                EndMenu();
                _menuEatUp = true;  // the release of this click belongs to nobody
                return true;
            }
            if (m == WM_MOUSELEAVE || (m == WM_MOUSEMOVE && !inside))
                return true;  // what is lit stays when the pointer goes out, as in Windows
            const int over = MenuHit(mx, my);
            if (m == WM_MOUSEMOVE && over == _menuHot)
                return true;
            const int pressed = _menuPress;
            _menuHot = over;
            if (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == WM_RBUTTONDOWN)
                _menuPress = over;
            else if (m == WM_LBUTTONUP || m == WM_RBUTTONUP)
            {
                _menuPress = -1;
                if (over >= 0 && (over == pressed || pressed < 0))  // also press elsewhere and let go here, as in Windows
                {
                    ChooseMenu(over);
                    return true;
                }
            }
            BuildMenu();
            return true;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) != HTCLIENT)
                return false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            result = TRUE;
            return true;
        }
        return false;
    }

    // ---- sessions / tabs
    // how a tab looks: the profile's settings, with what the command line asked for on top
    static Look LookFor(const Profile* p)
    {
        Look l = p ? _settings.Resolve(*p) : _settings.defaults;
        if (!_argFont.empty())
            l.font = _argFont;
        if (_argFontPt)
            l.fontSize = _argFontPt;
        return l;
    }

    void ApplyLook(Session& s, const Look& l, bool font)
    {
        s.term.SetScheme(_settings.SchemeByName(l.scheme));
        s.term.SetCursorShape(l.cursor);
        s.term.SetHistoryMax(l.history);
        std::lock_guard lock(_sessLock);
        if (font)
        {
            s.basePx = MulDiv(l.fontSize, _dpi, 72);
            s.SetFont(l.font, std::max(1, s.basePx));
        }
        s.look = l;  // the render thread reads it under the same lock
    }

    // transparency and backdrop of the window: what the active tab asks for
    void ApplyGlass()
    {
        bool alpha = false;
        int material = MATERIAL_OPAQUE;
        {
            std::lock_guard lock(_sessLock);
            for (const auto& s : _sessions)
                alpha |= !s->page && s->look.glass.material != MATERIAL_OPAQUE;
            if (!_sessions.empty() && !_sessions[_active]->page)
                material = _sessions[_active]->look.glass.material;
        }
        _wantAlpha = alpha;
        if (material == _material)
            return;
        _material = material;
        // Windows paints its material where the frame reaches: the whole client area
        const bool sheet = material == MATERIAL_ACRYLIC || material == MATERIAL_MICA;
        const MARGINS m = sheet ? MARGINS{ -1, -1, -1, -1 } : MARGINS{ 0, 0, 0, 0 };
        DwmExtendFrameIntoClientArea(_hwnd, &m);
        const int type = material == MATERIAL_ACRYLIC ? 3 /* transient: acrylic */ : material == MATERIAL_MICA ? 2 /* main window: mica */ : 1 /* none */;
        DwmSetWindowAttribute(_hwnd, 38 /* DWMWA_SYSTEMBACKDROP_TYPE */, &type, sizeof(type));
        if (GetForegroundWindow() != _hwnd)
            DefWindowProcW(_hwnd, WM_NCACTIVATE, sheet, 0);
    }

    // what + and Ctrl+Shift+T open: the program of the command line, or the default profile
    void OpenDefault()
    {
        if (!_defaultCmd.empty())
            Open(Profile{ L"", L"", _defaultCmd });
        else if (const Profile* p = _settings.Default())
            Open(*p);
    }

    void Open(const Profile p)  // by value: the list may be reloaded meanwhile
    {
        if (!NewTab(p))
            ShowNotice(p.name.empty() ? L"No se pudo arrancar" : L"No se pudo arrancar " + p.name,
                       { L"El programa no existe o no se pudo abrir:", p.command });
    }

    std::unique_ptr<Session> MakeSession(const std::wstring& cmd, const Look& look)
    {
        const int px = std::max(1, MulDiv(look.fontSize, _dpi, 72));
        int cellW, cellH, cols, rows;
        Renderer::Measure(look.font, px, cellW, cellH);
        RECT rc;
        FullClient(rc);
        GridFor(rc.right, rc.bottom, cellW, cellH, cols, rows);
        auto s = std::make_unique<Session>(this, cols, rows, cmd);
        ApplyLook(*s, look, true);
        return s;
    }

    bool NewTab(const Profile& p)
    {
        auto s = MakeSession(p.command, LookFor(p.id.empty() ? nullptr : &p));
        s->profileId = p.id;
        s->name = p.name;
        s->icon = ProfileIcon(p, 32);
        Session* raw = s.get();
        int before;
        {
            std::lock_guard lock(_sessLock);
            before = _active;
            _sessions.push_back(std::move(s));
            _active = static_cast<int>(_sessions.size()) - 1;
        }
        const Launch l = LaunchOf(p);
        if (!raw->server.Start(l.command, l.dir.empty() ? nullptr : l.dir.c_str(), l.env))
        {
            std::unique_ptr<Session> dead;
            {
                std::lock_guard lock(_sessLock);
                dead = std::move(_sessions.back());
                _sessions.pop_back();
                _active = before;
            }
            CloseInBackground(std::move(dead));
            return false;
        }
        ClearSelection();
        TabsChanged();
        return true;
    }

    // ---- settings tab
    void OpenSettings()
    {
        for (App* a : s_apps)
            for (int i = 0; i < a->SessionCount(); ++i)
                if (a->_sessions[i]->page)
                {
                    if (a != this)
                        SetForegroundWindow(a->_hwnd);
                    return a->SelectTab(i);
                }
        auto s = MakeSession(L"", _settings.defaults);
        s->page = std::make_unique<SettingsPage>(_settings, _hwnd);
        BindPage(*s);
        {
            std::lock_guard lock(_sessLock);
            _sessions.push_back(std::move(s));
            _active = static_cast<int>(_sessions.size()) - 1;
        }
        ClearSelection();
        TabsChanged();
    }

    void SettingsEdited()
    {
        _settingsDirty = true;  // written by the timer, not on every key
        for (App* a : s_apps)
            a->ApplySettings();
    }

    // open tabs follow the settings; a size changed with Ctrl + stays unless the setting itself changed
    void ApplySettings()
    {
        for (Session* s : AllSessions())
        {
            if (s->page)
                continue;
            const Profile* p = s->profileId.empty() ? nullptr : _settings.Find(s->profileId);
            if (p)
            {
                s->name = p->name;
                s->icon = ProfileIcon(*p, 32);
            }
            const Look l = LookFor(p);
            ApplyLook(*s, l, l.font != s->look.font || l.fontSize != s->look.fontSize);
        }
        TabsChanged();
    }

    void BuildPage(Session& s)
    {
        RECT rc;
        FullClient(rc);
        auto list = s.page->Build(rc.right, BarH(), rc.bottom, _dpi / 96.0f);
        {
            std::lock_guard c(_chromeLock);
            _page.swap(list);
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    void ProfileMenu()
    {
        std::vector<MenuItem> items;
        int n = 0;
        for (const auto& p : _settings.profiles)
        {
            if (p.hidden || p.missing)
                continue;
            ++n;
            items.push_back({ p.name, n <= 9 ? L"Ctrl+Mayús+" + std::to_wstring(n) : L"", ProfileIcon(p, Scaled(_dpi / 96.0f, 16)),
                              L"\xE756", true, false, [this, id = p.id] {
                                  if (const Profile* q = _settings.Find(id))
                                      Open(*q);
                              } });
        }
        if (!items.empty())
            items.push_back({ .separator = true });
        items.push_back({ L"Ajustes", L"Ctrl+,", nullptr, L"\xE713", true, false, [this] { OpenSettings(); } });
        POINT pt;
        {
            std::lock_guard c(_chromeLock);
            pt = { _chrome.plus.left, _chrome.plus.bottom + Scaled(_dpi / 96.0f, 4) };
        }
        OpenMenu(std::move(items), pt, true);
    }

    void OpenNumber(int n)  // 1 = first in the menu
    {
        for (const auto& p : _settings.profiles)
            if (!p.hidden && !p.missing && --n == 0)
                return Open(p);
    }

    // the tab is already out of the bar; its programs end on their own time
    void CloseInBackground(std::unique_ptr<Session> s)
    {
        if (s->group)  // a tab with panes: each of its terminals closes the same way
        {
            auto others = std::move(s->group->others);
            s->group.reset();
            for (auto& o : others)
                CloseInBackground(std::move(o));
        }
        ++_closing;
        std::thread([this, s = std::move(s)]() mutable {
            if (!s->server.Close(CLOSE_GRACE_MS))
                (void)s.release();  // its thread is still running: never free it
            s.reset();
            --_closing;
        }).detach();
    }

    // every program of a tab ended; one that failed right away leaves its message on screen
    void ProgramsGone(uint64_t id)
    {
        for (Session* s : AllSessions())
        {
            if (s->id != id || s->ended)
                continue;
            DWORD code = 0;
            if (s->server.ClientProcess())
            {
                WaitForSingleObject(s->server.ClientProcess(), 300);
                GetExitCodeProcess(s->server.ClientProcess(), &code);
            }
            if (code == 0 || code == STILL_ACTIVE || code == STATUS_CONTROL_C_EXIT || GetTickCount64() - s->started > 3000)
                return ClosePane(s);
            s->ended = true;
            char hex[16] = "";
            if (code > 9999)
                snprintf(hex, sizeof(hex), " (0x%08lX)", code);
            const std::string msg = "\r\n\x1b[0m[" + ToNarrow(ProgramName(s->command)) + " terminó con código " +
                                    std::to_string(static_cast<int>(code)) + hex + ". Enter cierra la pestaña.]\r\n";
            s->term.Write(msg.data(), msg.size());
            Wake();
            return;
        }
    }

    void CloseTabById(uint64_t id)
    {
        if (Session* s = SessionById(id))
            ClosePane(s);
    }

    void CloseTab(Session* s)
    {
        EndDrag();
        std::unique_ptr<Session> dead;
        {
            std::lock_guard lock(_sessLock);
            for (size_t i = 0; i < _sessions.size(); ++i)
                if (_sessions[i].get() == s)
                {
                    dead = std::move(_sessions[i]);
                    _sessions.erase(_sessions.begin() + i);
                    if (_active >= static_cast<int>(i) && _active > 0)
                        --_active;
                    break;
                }
        }
        if (!dead)
            return;
        CloseInBackground(std::move(dead));
        if (SessionCount() == 0)
        {
            DestroyWindow(_hwnd);
            return;
        }
        ClearSelection();
        TabsChanged();
    }

    void SelectTab(int i)
    {
        {
            std::lock_guard lock(_sessLock);
            if (i < 0 || i >= static_cast<int>(_sessions.size()) || i == _active)
                return;
            _active = i;
        }
        ClearSelection();
        TabsChanged();
        BuildPaneAsks();
    }

    Session* Active()
    {
        std::lock_guard lock(_sessLock);
        return _sessions.empty() ? nullptr : _sessions[_active].get();
    }
    int ActiveIndex()
    {
        std::lock_guard lock(_sessLock);
        return _active;
    }
    int SessionCount()
    {
        std::lock_guard lock(_sessLock);
        return static_cast<int>(_sessions.size());
    }

    // ---- panes (PANES.md). A tab's terminals; a tab without panes is its own only one.
    static std::vector<Session*> PanesOf(Session* tab)
    {
        std::vector<Session*> v;
        if (!tab)
            return v;
        if (!tab->group)
            v.push_back(tab);
        else
            for (auto& col : tab->group->cols)
                v.insert(v.end(), col.begin(), col.end());
        return v;
    }

    // the terminal that gets the keys: the focused pane of the active tab
    Session* Focused()
    {
        std::lock_guard lock(_sessLock);
        if (_sessions.empty())
            return nullptr;
        Session* t = _sessions[_active].get();
        return t->group && t->group->focus ? t->group->focus : t;
    }

    // the tab a terminal belongs to (and its index); sessions lock held or UI thread
    Session* TabOfLocked(const Session* s, int* index = nullptr)
    {
        for (size_t i = 0; i < _sessions.size(); ++i)
        {
            Session* t = _sessions[i].get();
            bool in = t == s;
            if (!in && t->group)
                for (auto& o : t->group->others)
                    in |= o.get() == s;
            if (in)
            {
                if (index)
                    *index = static_cast<int>(i);
                return t;
            }
        }
        return nullptr;
    }

    // every terminal of every tab of this window (UI thread)
    std::vector<Session*> AllSessions()
    {
        std::lock_guard lock(_sessLock);
        std::vector<Session*> v;
        for (auto& t : _sessions)
        {
            v.push_back(t.get());
            if (t->group)
                for (auto& o : t->group->others)
                    v.push_back(o.get());
        }
        return v;
    }

    Session* SessionById(uint64_t id)
    {
        for (Session* s : AllSessions())
            if (s->id == id)
                return s;
        return nullptr;
    }

    // where each pane of a group goes inside `area`, `sep` pixels between them; seps: those lines
    static void LayoutGroup(const PaneLayout& g, const RECT& area, int sep, std::vector<std::pair<Session*, RECT>>& out,
                            std::vector<RECT>* seps)
    {
        const int nc = static_cast<int>(g.cols.size());
        const int W = std::max(0, static_cast<int>(area.right - area.left) - sep * (nc - 1));
        float cum = 0;
        for (int i = 0; i < nc; ++i)
        {
            const int x0 = area.left + static_cast<int>(std::lround(cum * W)) + i * sep;
            cum += g.colW[i];
            const int x1 = i == nc - 1 ? area.right : area.left + static_cast<int>(std::lround(cum * W)) + i * sep;
            if (seps && i < nc - 1)
                seps->push_back({ x1, area.top, x1 + sep, area.bottom });
            const auto& col = g.cols[i];
            const int nr = static_cast<int>(col.size());
            const int H = std::max(0, static_cast<int>(area.bottom - area.top) - sep * (nr - 1));
            float rcum = 0;
            for (int k = 0; k < nr; ++k)
            {
                const int y0 = area.top + static_cast<int>(std::lround(rcum * H)) + k * sep;
                rcum += g.rowH[i][k];
                const int y1 = k == nr - 1 ? area.bottom : area.top + static_cast<int>(std::lround(rcum * H)) + k * sep;
                if (seps && k < nr - 1)
                    seps->push_back({ x0, y1, x1, y1 + sep });
                out.push_back({ col[k], RECT{ x0, y0, x1, y1 } });
            }
        }
    }

    int PaneSep() { return std::max(1, Scaled(_dpi / 96.0f, 1)); }

    // sets paneRc of every terminal of the tab (sessions lock held)
    void LayoutPanes(Session* tab, const RECT& area, std::vector<RECT>* seps)
    {
        if (!tab->group)
        {
            tab->paneRc = area;
            return;
        }
        std::vector<std::pair<Session*, RECT>> places;
        LayoutGroup(*tab->group, area, PaneSep(), places, seps);
        for (auto& [s, r] : places)
            s->paneRc = r;
    }

    // what the chrome draws for the panes of the active tab
    void UpdatePaneChrome()
    {
        std::vector<RECT> seps;
        RECT focus{};
        const int barH = BarH();
        RECT rc;
        FullClient(rc);
        {
            std::lock_guard lock(_sessLock);
            if (!_sessions.empty())
                if (Session* t = _sessions[_active].get(); t->group)
                {
                    LayoutPanes(t, RECT{ 0, barH, rc.right, rc.bottom }, &seps);
                    if (t->group->focus)
                        focus = t->group->focus->paneRc;
                }
        }
        {
            std::lock_guard c(_chromeLock);
            _chrome.paneSeps = std::move(seps);
            _chrome.paneFocus = focus;
        }
        _chromeDirty = true;
        SetEvent(_wake);
        BuildPaneAsks();  // they follow their panes
    }

    static bool FindPane(const PaneLayout& g, const Session* s, int& ci, int& ki)
    {
        for (ci = 0; ci < static_cast<int>(g.cols.size()); ++ci)
            for (ki = 0; ki < static_cast<int>(g.cols[ci].size()); ++ki)
                if (g.cols[ci][ki] == s)
                    return true;
        ci = ki = -1;
        return false;
    }

    // can a pane go next to `nextTo`? newColumn: a column of its own (left / right); else in nextTo's column
    bool CanInsert(Session* tab, Session* nextTo, bool newColumn)
    {
        std::lock_guard lock(_sessLock);
        if (!tab || tab->page || (nextTo && nextTo->page))
            return false;
        if (!tab->group)
            return true;
        int ci, ki;
        if (!FindPane(*tab->group, nextTo, ci, ki))
            return false;
        return newColumn ? static_cast<int>(tab->group->cols.size()) < PaneLayout::MAX_COLS
                         : static_cast<int>(tab->group->cols[ci].size()) < PaneLayout::MAX_ROWS;
    }

    // `raw` goes into the layout next to `nextTo` (see InsertPane); no checks
    static void InsertInto(PaneLayout& g, Session* nextTo, bool newColumn, bool after, Session* raw)
    {
        int ci, ki;
        if (!FindPane(g, nextTo, ci, ki))
            return;
        // the columns (or the panes of that column) share the room in equal parts again
        if (newColumn)
        {
            const int at = ci + (after ? 1 : 0);
            g.cols.insert(g.cols.begin() + at, std::vector<Session*>{ raw });
            g.rowH.insert(g.rowH.begin() + at, std::vector<float>{ 1.0f });
            g.colW.assign(g.cols.size(), 1.0f / g.cols.size());
        }
        else
        {
            const int at = ki + (after ? 1 : 0);
            g.cols[ci].insert(g.cols[ci].begin() + at, raw);
            g.rowH[ci].assign(g.cols[ci].size(), 1.0f / g.cols[ci].size());
        }
    }

    // `s` out of the layout; the ones left share the room in equal parts, as when one comes
    static void RemoveFrom(PaneLayout& g, Session* s)
    {
        int ci, ki;
        if (!FindPane(g, s, ci, ki))
            return;
        auto& col = g.cols[ci];
        if (col.size() > 1)
        {
            col.erase(col.begin() + ki);
            g.rowH[ci].assign(col.size(), 1.0f / col.size());
        }
        else
        {
            g.cols.erase(g.cols.begin() + ci);
            g.rowH.erase(g.rowH.begin() + ci);
            g.colW.assign(g.cols.size(), g.cols.empty() ? 1.0f : 1.0f / g.cols.size());
        }
    }

    // the layout of a tab (one pane = itself filling everything)
    static PaneLayout LayoutOf(Session* tab)
    {
        if (tab->group)
            return *tab->group;
        PaneLayout l;
        l.cols = { { tab } };
        l.colW = { 1.0f };
        l.rowH = { { 1.0f } };
        return l;
    }

    // `s` goes next to `nextTo` (a pane of `tab`): newColumn = a new column before / after nextTo's column,
    // taking half of its width; else above / below nextTo in its column, taking half of its height
    bool InsertPane(Session* tab, Session* nextTo, bool newColumn, bool after, std::unique_ptr<Session>& s)
    {
        if (!CanInsert(tab, nextTo, newColumn) || !s || s->page)
            return false;
        {
            std::lock_guard lock(_sessLock);
            if (!tab->group)
            {
                auto g = std::make_unique<PaneGroup>();
                g->cols = { { tab } };
                g->colW = { 1.0f };
                g->rowH = { { 1.0f } };
                g->focus = tab;
                tab->group = std::move(g);
            }
            PaneGroup& g = *tab->group;
            Session* raw = s.get();
            InsertInto(g, nextTo, newColumn, after, raw);
            raw->MoveTo(this);  // its letters are its own (each pane zooms on its own)
            g.others.push_back(std::move(s));
            g.focus = raw;
        }
        ClearSelection();
        TabsChanged();
        return true;
    }

    // takes a pane out of its tab (its share of room goes to the neighbour); the tab keeps the rest.
    // When the tab's own session leaves, the first remaining pane becomes the tab.
    std::unique_ptr<Session> TakePane(Session* pane)
    {
        std::unique_ptr<Session> out;
        {
            std::lock_guard lock(_sessLock);
            int index = -1;
            Session* tab = TabOfLocked(pane, &index);
            if (!tab || !tab->group)
                return nullptr;
            PaneGroup& g = *tab->group;
            int ci, ki;
            if (!FindPane(g, pane, ci, ki))
                return nullptr;
            RemoveFrom(g, pane);
            if (g.focus == pane)
            {
                const auto& c = g.cols[std::min<int>(ci, static_cast<int>(g.cols.size()) - 1)];
                g.focus = c[std::min<int>(ki, static_cast<int>(c.size()) - 1)];
            }
            auto takeOther = [&](Session* s) {
                std::unique_ptr<Session> p;
                for (size_t i = 0; i < g.others.size(); ++i)
                    if (g.others[i].get() == s)
                    {
                        p = std::move(g.others[i]);
                        g.others.erase(g.others.begin() + i);
                        break;
                    }
                return p;
            };
            if (pane == tab)
            {
                auto heir = takeOther(g.cols[0][0]);
                heir->group = std::move(tab->group);
                out = std::move(_sessions[index]);
                _sessions[index] = std::move(heir);
                tab = _sessions[index].get();
            }
            else
                out = takeOther(pane);
            if (tab->group && tab->group->cols.size() == 1 && tab->group->cols[0].size() == 1)
                tab->group.reset();  // one left: a plain tab again
        }
        bool mine = false;
        if (out)
        {
            std::lock_guard lock(_selLock);
            mine = _sel.active && _sel.owner == out->id;
        }
        if (mine)
            ClearSelection();
        return out;
    }

    void FocusPane(Session* pane)
    {
        bool changed = false;
        {
            std::lock_guard lock(_sessLock);
            if (_sessions.empty())
                return;
            Session* t = _sessions[_active].get();
            int ci, ki;
            if (t->group && t->group->focus != pane && FindPane(*t->group, pane, ci, ki))
            {
                t->group->focus = pane;
                changed = true;
            }
        }
        if (!changed)
            return;
        Sel sel;
        {
            std::lock_guard lock(_selLock);
            sel = _sel;
        }
        if (sel.active && sel.owner != pane->id)
            ClearSelection();
        TabsChanged();  // the tab shows the title of the pane with the focus
    }

    // pane of the active tab under a client point (null: none, e.g. the bar)
    Session* PaneAt(int x, int y)
    {
        std::lock_guard lock(_sessLock);
        if (_sessions.empty())
            return nullptr;
        for (Session* s : PanesOf(_sessions[_active].get()))
            if (InRect(s->paneRc, x, y))
                return s;
        return nullptr;
    }

    // Alt + arrows: the focus to the pane on that side (the one most in line with the current one)
    bool FocusDir(int dx, int dy)
    {
        Session* best = nullptr;
        {
            std::lock_guard lock(_sessLock);
            if (_sessions.empty() || !_sessions[_active]->group)
                return false;
            Session* t = _sessions[_active].get();
            const RECT c = t->group->focus->paneRc;
            const int cx = (c.left + c.right) / 2, cy = (c.top + c.bottom) / 2;
            long long bestScore = std::numeric_limits<long long>::max();
            for (Session* s : PanesOf(t))
            {
                const RECT& r = s->paneRc;
                long long gap, off;
                if (dx > 0 && r.left >= c.right)
                    gap = r.left - c.right, off = std::abs((r.top + r.bottom) / 2 - cy);
                else if (dx < 0 && r.right <= c.left)
                    gap = c.left - r.right, off = std::abs((r.top + r.bottom) / 2 - cy);
                else if (dy > 0 && r.top >= c.bottom)
                    gap = r.top - c.bottom, off = std::abs((r.left + r.right) / 2 - cx);
                else if (dy < 0 && r.bottom <= c.top)
                    gap = c.top - r.bottom, off = std::abs((r.left + r.right) / 2 - cx);
                else
                    continue;
                const long long score = gap * 100000 + off;
                if (score < bestScore)
                    bestScore = score, best = s;
            }
        }
        if (best)
            FocusPane(best);
        return true;  // with panes, Alt + arrows are ours even at the edge
    }

    // a new terminal next to the focused pane, with its profile (or the default one)
    void SplitFocused(bool right)
    {
        Session* tab = Active();
        Session* nextTo = Focused();
        if (!tab || !nextTo || !CanInsert(tab, nextTo, right))
            return;
        Profile p;
        if (const Profile* q = nextTo->profileId.empty() ? nullptr : _settings.Find(nextTo->profileId))
            p = *q;
        else if (!_defaultCmd.empty())
            p = Profile{ L"", L"", _defaultCmd };
        else if (const Profile* d = _settings.Default())
            p = *d;
        else
            return;
        auto s = StartSession(p);
        if (!s)
            return ShowNotice(p.name.empty() ? L"No se pudo arrancar" : L"No se pudo arrancar " + p.name,
                              { L"El programa no existe o no se pudo abrir:", p.command });
        if (!InsertPane(tab, nextTo, right, true, s) && s)
            CloseInBackground(std::move(s));
    }

    // a terminal with its program, not in any tab yet; null if it could not start
    std::unique_ptr<Session> StartSession(const Profile& p)
    {
        auto s = MakeSession(p.command, LookFor(p.id.empty() ? nullptr : &p));
        s->profileId = p.id;
        s->name = p.name;
        s->icon = ProfileIcon(p, 32);
        const Launch l = LaunchOf(p);
        if (!s->server.Start(l.command, l.dir.empty() ? nullptr : l.dir.c_str(), l.env))
        {
            CloseInBackground(std::move(s));
            return nullptr;
        }
        return s;
    }

    // closes one terminal: a pane leaves its tab, a tab without panes closes
    void ClosePane(Session* s)
    {
        bool grouped;
        {
            std::lock_guard lock(_sessLock);
            Session* t = TabOfLocked(s);
            if (!t)
                return;
            grouped = t->group != nullptr;
        }
        if (!grouped)
            return CloseTab(s);
        if (auto dead = TakePane(s))
            CloseInBackground(std::move(dead));
        TabsChanged();
    }

    // every pane of the active tab to a tab of its own, right after it
    void SeparatePanes()
    {
        Session* tab = Active();
        if (!tab || !tab->group)
            return;
        int at;
        {
            std::lock_guard lock(_sessLock);
            at = _active;
        }
        for (Session* s : PanesOf(tab))
        {
            if (s == tab)
                continue;
            auto out = TakePane(s);
            if (!out)
                continue;
            std::lock_guard lock(_sessLock);
            _sessions.insert(_sessions.begin() + (++at), std::move(out));
        }
        TabsChanged();
    }

    // ---- the separators between panes: dragged to change the room of each side
    struct SepHit
    {
        bool vertical = false;  // between columns i and i + 1; else between panes k and k + 1 of column i
        int i = -1, k = -1;
    };

    SepHit SepAt(int x, int y)
    {
        SepHit h;
        std::lock_guard lock(_sessLock);
        if (_sessions.empty() || !_sessions[_active]->group)
            return h;
        const PaneGroup& g = *_sessions[_active]->group;
        const int slack = Scaled(_dpi / 96.0f, 4);
        for (int i = 0; i < static_cast<int>(g.cols.size()); ++i)
        {
            const RECT& a = g.cols[i][0]->paneRc;
            if (i + 1 < static_cast<int>(g.cols.size()) && x >= a.right - slack && x < g.cols[i + 1][0]->paneRc.left + slack &&
                y >= a.top)
                return { true, i, -1 };
            for (int k = 0; k + 1 < static_cast<int>(g.cols[i].size()); ++k)
            {
                const RECT& p = g.cols[i][k]->paneRc;
                if (x >= p.left && x < p.right && y >= p.bottom - slack && y < g.cols[i][k + 1]->paneRc.top + slack)
                    return { false, i, k };
            }
        }
        return h;
    }

    // the separator under drag to the pointer; `half`: both sides the same (double click)
    void MoveSep(const SepHit& h, int x, int y, bool half = false)
    {
        {
            std::lock_guard lock(_sessLock);
            if (_sessions.empty() || !_sessions[_active]->group)
                return;
            PaneGroup& g = *_sessions[_active]->group;
            if (h.i < 0 || h.i >= static_cast<int>(g.cols.size()))
                return;
            float* a;
            float* b;
            int from, to;  // pixels the two sides span together
            if (h.vertical)
            {
                if (h.i + 1 >= static_cast<int>(g.cols.size()))
                    return;
                a = &g.colW[h.i], b = &g.colW[h.i + 1];
                from = g.cols[h.i][0]->paneRc.left, to = g.cols[h.i + 1][0]->paneRc.right;
            }
            else
            {
                auto& col = g.cols[h.i];
                if (h.k < 0 || h.k + 1 >= static_cast<int>(col.size()))
                    return;
                a = &g.rowH[h.i][h.k], b = &g.rowH[h.i][h.k + 1];
                from = col[h.k]->paneRc.top, to = col[h.k + 1]->paneRc.bottom;
                x = y;
            }
            const float both = *a + *b;
            const float span = static_cast<float>(std::max(1, to - from - PaneSep()));
            const float least = std::min(both / 2, both * Scaled(_dpi / 96.0f, 80) / span);  // no side smaller than ~80 px
            *a = half ? both / 2 : std::clamp(both * (x - from) / span, least, both - least);
            *b = both - *a;
        }
        RECT rc;
        FullClient(rc);
        FitGrid(rc.right, rc.bottom);
    }

    // ---- joining (PANES.md): a tab dragged over the terminal area of this window, held still, becomes one
    // of its panes. The target window shows the wait ring, then the cross and how the panes would be.
    struct JoinPick
    {
        bool ok = false;
        Session* nextTo = nullptr;
        bool newColumn = false, after = false;
        RECT rc{};  // where the new pane would be (client pixels of the target window)
    };
    static inline Session* const NEW_PANE = reinterpret_cast<Session*>(static_cast<uintptr_t>(1));  // never used as a session

    // The placement engine (PANES.md). The cross of pane P (at r): a point in the middle of each half axis,
    // or on the separation when another pane follows on that side; the nearest to pt wins, distances in
    // proportion to the pane. False when nothing fits there (3 columns and 3 in its column).
    static bool CrossPick(const PaneLayout& L, Session* P, const RECT& r, POINT pt, bool& col, bool& after)
    {
        int ci, ki;
        if (!FindPane(L, P, ci, ki))
            return false;
        const float w = static_cast<float>(std::max<LONG>(1, r.right - r.left)), h = static_cast<float>(std::max<LONG>(1, r.bottom - r.top));
        const float cx = r.left + w / 2, cy = r.top + h / 2;
        struct Spot
        {
            bool col, after;
            float x, y;
        };
        std::vector<Spot> spots;
        if (static_cast<int>(L.cols.size()) < PaneLayout::MAX_COLS)
        {
            spots.push_back({ true, false, ci == 0 ? r.left + w / 4 : static_cast<float>(r.left), cy });
            spots.push_back({ true, true, ci == static_cast<int>(L.cols.size()) - 1 ? r.left + w * 3 / 4 : static_cast<float>(r.right), cy });
        }
        if (static_cast<int>(L.cols[ci].size()) < PaneLayout::MAX_ROWS)
        {
            spots.push_back({ false, false, cx, ki == 0 ? r.top + h / 4 : static_cast<float>(r.top) });
            spots.push_back({ false, true, cx, ki == static_cast<int>(L.cols[ci].size()) - 1 ? r.top + h * 3 / 4 : static_cast<float>(r.bottom) });
        }
        float bd = 1e9f;
        for (const Spot& s : spots)
            if (const float d = std::hypot((pt.x - s.x) / w, (pt.y - s.y) / h); d < bd)
                bd = d, col = s.col, after = s.after;
        return !spots.empty();
    }

    // can a pane come here? (the terminal area, not the bar; not a settings tab; nothing asking)
    bool JoinArea(POINT pt)
    {
        RECT rc;
        GetClientRect(_hwnd, &rc);
        if (pt.x < 0 || pt.x >= rc.right || pt.y < BarH() || pt.y >= rc.bottom || _asking || !_notices.empty())
            return false;
        Session* tab = Active();
        return tab && !tab->page;
    }

    // the cross of the pane under the point: a point in the middle of each half axis, or on the separation
    // when another pane follows on that side; the nearest one wins (distances in proportion to the pane).
    // draw: what the overlay shows (the panes as they would be, the cross, the points)
    JoinPick JoinAt(POINT pt, std::vector<UiDraw>* draw)
    {
        JoinPick best;
        Session* tab = Active();
        Session* P = PaneAt(pt.x, pt.y);
        if (!tab || tab->page || !P)
            return best;
        PaneLayout L;
        {
            std::lock_guard lock(_sessLock);
            L = LayoutOf(tab);
        }
        int ci, ki;
        if (!FindPane(L, P, ci, ki))
            return best;
        RECT rc;
        GetClientRect(_hwnd, &rc);
        const RECT area{ 0, BarH(), rc.right, rc.bottom };
        bool col, after;
        std::vector<std::pair<Session*, RECT>> places;
        if (CrossPick(L, P, P->paneRc, pt, col, after))
        {
            PaneLayout n = L;
            InsertInto(n, P, col, after, NEW_PANE);
            LayoutGroup(n, area, PaneSep(), places, nullptr);
            for (auto& [s, pr] : places)
                if (s == NEW_PANE)
                    best.rc = pr;
            best.ok = true;
            best.nextTo = P;
            best.newColumn = col;
            best.after = after;
        }
        if (!draw)
            return best;
        const float k = _dpi / 96.0f;
        auto S = [&](int v) { return Scaled(k, v); };
        auto add = [&](UiDraw::Kind kind, RECT rr, uint32_t color, float radius = 0, float alpha = 1.0f) -> UiDraw& {
            UiDraw u;
            u.kind = kind;
            u.rc = rr;
            u.color = color;
            u.radius = radius;
            u.alpha = alpha;
            draw->push_back(std::move(u));
            return draw->back();
        };
        add(UiDraw::Fill, area, 0x000000, 0, 0.45f);
        for (auto& [s, pr] : places)  // the panes as they would be
            if (s != NEW_PANE)
                add(UiDraw::Stroke, { pr.left + S(4), pr.top + S(4), pr.right - S(4), pr.bottom - S(4) }, 0xFFFFFF, 4 * k, 0.45f);
        // the cross and its points only decide the place: they are not drawn
        return best;
    }

    // what this window shows while a tab waits over it: ring = 0..1 of the wait; armed = the place
    JoinPick JoinShow(POINT pt, float ring, bool armed)
    {
        std::vector<UiDraw> d;
        JoinPick pick;
        if (armed)
            pick = JoinAt(pt, &d);
        else
        {
            const float k = _dpi / 96.0f;
            const int sz = Scaled(k, 26), x = pt.x + Scaled(k, 14), y = pt.y + Scaled(k, 14);
            for (int i = 0; i < 2; ++i)
            {
                UiDraw u;
                u.kind = UiDraw::Arc;
                u.rc = { x, y, x + sz, y + sz };
                u.color = i ? 0x4CA0FF : 0xFFFFFF;  // fills in blue
                u.alpha = i ? 1.0f : 0.2f;
                u.radius = 3 * k;
                u.size = i ? ring : 1.0f;
                d.push_back(std::move(u));
            }
        }
        if (!_joining)
        {
            EndMenu();
            _joining = true;
        }
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlay.swap(d);
            _chrome.overlayTarget = 1;
            _chrome.overlaySlide = 0;
        }
        _chromeDirty = true;
        SetEvent(_wake);
        return pick;
    }

    void JoinEnd()
    {
        if (!_joining)
            return;
        _joining = false;
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayTarget = 0;
        }
        _chromeDirty = true;
        if (_hwnd)
            SetEvent(_wake);
    }

    // the only tab of this (floating) window becomes a pane of `to`; this window ends
    void JoinInto(App* to, const JoinPick& pick)
    {
        to->JoinEnd();
        std::unique_ptr<Session> s;
        {
            std::lock_guard lock(_sessLock);
            if (_sessions.size() == 1 && !_sessions[0]->group && !_sessions[0]->page)
            {
                s = std::move(_sessions[0]);
                _sessions.clear();
                _active = 0;
            }
        }
        if (!s)
            return;
        if (to->_dpi != _dpi)
        {
            s->basePx = std::max(1, MulDiv(s->basePx, to->_dpi, _dpi));
            s->SetFont(s->font, std::max(1, MulDiv(s->fontPx, to->_dpi, _dpi)));
        }
        s->MoveTo(to);
        Session* tab = to->Active();
        bool there = false;  // the pane it goes next to may have closed meanwhile
        for (Session* p : PanesOf(tab))
            there |= p == pick.nextTo;
        if (!there || !to->InsertPane(tab, pick.nextTo, pick.newColumn, pick.after, s))
        {
            // no room after all: a tab of its own there
            {
                std::lock_guard lock(to->_sessLock);
                to->_sessions.push_back(std::move(s));
                to->_active = static_cast<int>(to->_sessions.size()) - 1;
            }
            to->TabsChanged();
        }
        DestroyWindow(_hwnd);
        SetForegroundWindow(to->_hwnd);
    }

    // what a terminal shows right now, as a minimap: per cell 2 x 4 pixels, its background, and a band of
    // the text color where there is a letter (the shape of the text is seen, not the letters)
    static std::shared_ptr<const Picture> Thumbnail(Session* s)
    {
        Snapshot snap;
        uint64_t gen = 0;
        if (!s->term.TakeSnapshot(gen, snap) || snap.cols <= 0 || snap.rows <= 0)
            return nullptr;
        auto p = std::make_shared<Picture>();
        p->w = snap.cols * 2;
        p->h = snap.rows * 4;
        p->px.resize(static_cast<size_t>(p->w) * p->h);
        for (int y = 0; y < snap.rows; ++y)
            for (int x = 0; x < snap.cols; ++x)
            {
                const Cell& c = snap.cells[static_cast<size_t>(y) * snap.cols + x];
                const uint32_t bg = (c.bg & BG_DEFAULT ? snap.bg : c.bg) & 0xFFFFFF, fg = c.fg & 0xFFFFFF;
                const uint32_t cp = c.ch & CF_CHAR_MASK;
                const bool ink = (cp > ' ' && cp != 0x7F) || (c.ch & CF_WIDE_TAIL);
                // 3/4 of the text color over the background: lines read as lines, not as solid bars
                const uint32_t mix = (((fg >> 16 & 255) * 3 + (bg >> 16 & 255)) / 4) << 16 | (((fg >> 8 & 255) * 3 + (bg >> 8 & 255)) / 4) << 8 |
                                     (((fg & 255) * 3 + (bg & 255)) / 4);
                for (int dy = 0; dy < 4; ++dy)
                    for (int dx = 0; dx < 2; ++dx)
                        p->px[static_cast<size_t>(y * 4 + dy) * p->w + x * 2 + dx] = 0xFF000000u | (ink && dy >= 1 && dy <= 2 ? mix : bg);
            }
        return p;
    }

    // what each pane of the active tab shows now (the dropdown's minimaps)
    void TakeThumbnails()
    {
        _panesThumbs.clear();
        for (Session* s : PanesOf(Active()))
            _panesThumbs[s->id] = Thumbnail(s);
    }

    // ---- the dropdown of a tab with panes: a small map of them, laid out like the real ones
    void OpenPanes()
    {
        Session* tab = Active();
        if (!tab || !tab->group || _asking || !_notices.empty())
            return;
        EndMenu();
        EndDrag();
        SetHover(Hit::None, -1);
        _panesOpen = true;
        _panesHot = -1;
        _panesX = false;
        TakeThumbnails();
        SetTimer(_hwnd, TIMER_PANES, 250, nullptr);
        {
            std::lock_guard c(_chromeLock);
            _chrome.panesOpen = true;
            _chrome.overlayScroll = _chrome.overlayScrollTo = 0;
        }
        BuildPanes();
    }

    void EndPanes()
    {
        if (!_panesOpen)
            return;
        _panesOpen = false;
        if (_pdragging)
        {
            _pdragging = false;
            ReleaseCapture();
        }
        KillTimer(_hwnd, TIMER_PANES);
        _panesThumbs.clear();  // the renderer lets their bitmaps go once nobody holds them
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlayTarget = 0;
            _chrome.panesOpen = false;
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    void BuildPanes()
    {
        if (!_panesOpen)
            return;
        Session* tab = Active();
        if (!tab || !tab->group)
            return EndPanes();
        const float k = _dpi / 96.0f;
        auto S = [&](int v) { return Scaled(k, v); };
        RECT rc;
        FullClient(rc);
        RECT tabRc{};
        int barH;
        {
            std::lock_guard c(_chromeLock);
            barH = _chrome.barH;
            if (_chrome.active >= 0 && _chrome.active < static_cast<int>(_chrome.tabs.size()))
                tabRc = _chrome.tabs[_chrome.active].rc;
        }
        const int pad = S(10), headH = S(26);
        const int mapW = std::min<int>(S(460), rc.right - S(16) - 2 * pad);
        const int areaW = std::max<int>(1, rc.right), areaH = std::max<int>(1, rc.bottom - barH);
        const int mapH = std::clamp(mapW * areaH / areaW, S(140), std::max<int>(S(140), std::min<int>(S(360), rc.bottom - barH - S(40) - 2 * pad - headH)));
        const int w = mapW + 2 * pad, h = mapH + 2 * pad + headH;
        const int x = std::clamp<int>(tabRc.left, S(8), std::max<int>(S(8), rc.right - S(8) - w));
        const int y = barH + S(4);
        std::vector<std::pair<Session*, RECT>> tiles;
        Session* focus;
        _panesMap = { x + pad, y + pad + headH, x + pad + mapW, y + pad + headH + mapH };
        // while a tile is dragged over a place: the map as it would be (the group itself waits until it is dropped)
        const bool dragging = _pdragging && _pdrag.moved;
        Session* dragged = dragging ? SessionById(_pdrag.id) : nullptr;
        {
            std::lock_guard lock(_sessLock);
            PaneLayout L = *tab->group;
            if (dragged && _pdrag.hasPick)
            {
                RemoveFrom(L, dragged);
                InsertInto(L, _pdrag.nextTo, _pdrag.newColumn, _pdrag.after, dragged);
            }
            LayoutGroup(L, _panesMap, S(6), tiles, nullptr);
            focus = tab->group->focus;
        }
        std::vector<UiDraw> d;
        auto add = [&](UiDraw::Kind kind, RECT r, uint32_t color, float radius = 0, float alpha = 1.0f) -> UiDraw& {
            UiDraw u;
            u.kind = kind;
            u.rc = r;
            u.color = color;
            u.radius = radius;
            u.alpha = alpha;
            d.push_back(std::move(u));
            return d.back();
        };
        const float rad = 8 * k;
        for (int i = 4; i > 0; --i)  // shadow
            add(UiDraw::Fill, { x - S(i), y, x + w + S(i), y + h + S(2 * i) }, 0x000000, rad + i * k, 0.06f);
        add(UiDraw::Fill, { x, y, x + w, y + h }, 0x2C2C2C, rad);
        add(UiDraw::Stroke, { x, y, x + w, y + h }, 0x454545, rad);
        UiDraw& head = add(UiDraw::Text, { x + pad + S(2), y + pad, x + w - pad, y + pad + headH - S(6) }, dragging && _pdrag.out ? 0x4CA0FF : 0xA6A6A6);
        head.text = !dragging ? L"Paneles de la pestaña" : _pdrag.out ? L"Suelta para sacarlo del grupo" : L"Suelta para moverlo ahí";
        head.size = 12 * k;
        _panesCard = { x, y, x + w, y + h };
        _panesTiles.clear();
        for (size_t i = 0; i < tiles.size(); ++i)
        {
            Session* s = tiles[i].first;
            const RECT r = tiles[i].second;
            const int xs = S(20), xr = r.right - S(5), xt = r.top + S(5);
            const RECT cross{ xr - xs, xt, xr, xt + S(18) };
            _panesTiles.push_back({ s->id, r, cross });
            if (s == dragged)
            {
                if (_pdrag.hasPick)
                {
                    // where it would go: an empty place
                    add(UiDraw::Fill, r, 0x4CA0FF, 6 * k, 0.12f);
                    add(UiDraw::Stroke, r, 0x4CA0FF, 6 * k);
                    continue;
                }
                add(UiDraw::Fill, r, 0x1F1F1F, 6 * k, 0.5f);  // lifted from its place
                add(UiDraw::Stroke, r, 0x3A3A3A, 6 * k, 0.5f);
                continue;
            }
            const bool hot = _panesHot == static_cast<int>(i), hotX = hot && _panesX;
            add(UiDraw::Fill, r, hot && !hotX ? 0x262626 : 0x1F1F1F, 6 * k);
            add(UiDraw::Stroke, r, s == focus ? 0x4CA0FF : 0x3A3A3A, 6 * k);
            int tx = r.left + S(9);
            const int iy = r.top + S(6), sz = S(14);
            if (s->icon)
            {
                add(UiDraw::Image, { tx, iy, tx + sz, iy + sz }, 0xFFFFFF).image = s->icon;
                tx += sz + S(7);
            }
            UiDraw& t = add(UiDraw::Text, { tx, r.top + S(3), cross.left - S(4), r.top + S(23) }, 0xFFFFFF);
            t.text = s->TabTitle();
            t.size = 12 * k;
            // what it shows, under its title, in the shape of the pane
            if (auto it = _panesThumbs.find(s->id); it != _panesThumbs.end() && it->second)
            {
                const RECT box{ r.left + S(6), r.top + S(27), r.right - S(6), r.bottom - S(6) };
                const float bw = float(box.right - box.left), bh = float(box.bottom - box.top);
                if (bw > 4 && bh > 4)
                {
                    // cover: it fills its box whatever its shape (a tall one in a wide place too); the rest is cut,
                    // kept from the top left corner (where the text starts)
                    const auto& pic = *it->second;
                    const float sc = std::max(bw / pic.w, bh / pic.h);
                    UiDraw& ph = add(UiDraw::Photo, box, 0xFFFFFF, 0, hot && !hotX ? 1.0f : 0.85f);
                    ph.picture = it->second;
                    ph.at = { 0, 0, pic.w * sc, pic.h * sc };
                }
            }
            if (hotX)
                add(UiDraw::Fill, cross, 0xC42B1C, 4 * k);
            UiDraw& g = add(UiDraw::Glyph, cross, hotX ? 0xFFFFFF : 0xA6A6A6);
            g.text = L"\xE8BB";
            g.size = 8 * k;
            g.align = 1;
        }
        if (dragged)
        {
            // the tile in the hand, next to the pointer (blue edge: it would leave the group)
            const int gx = _pdrag.at.x + S(12), gy = _pdrag.at.y - S(14);
            const RECT chip{ gx, gy, gx + S(180), gy + S(28) };
            add(UiDraw::Fill, { chip.left, chip.top + S(2), chip.right, chip.bottom + S(4) }, 0x000000, 6 * k, 0.25f);
            add(UiDraw::Fill, chip, 0x2B2B2B, 6 * k);
            add(UiDraw::Stroke, chip, _pdrag.out ? 0x4CA0FF : 0x4A4A4A, 6 * k);
            int tx = chip.left + S(9);
            if (dragged->icon)
            {
                const int sz = S(14), iy = (chip.top + chip.bottom - sz) / 2;
                add(UiDraw::Image, { tx, iy, tx + sz, iy + sz }, 0xFFFFFF).image = dragged->icon;
                tx += sz + S(7);
            }
            UiDraw& t = add(UiDraw::Text, { tx, chip.top, chip.right - S(8), chip.bottom }, 0xFFFFFF);
            t.text = dragged->TabTitle();
            t.size = 12 * k;
        }
        {
            std::lock_guard c(_chromeLock);
            _chrome.overlay.swap(d);
            _chrome.overlayTarget = 1;
            _chrome.overlaySlide = -6;
        }
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // a tile of the dropdown held with the button: a click gives its pane the focus; moved inside the map it
    // goes to another place of the group (the same cross, in small); released out of the dropdown it leaves
    // the group (PaneOut)
    bool PaneDragInput(UINT m, WPARAM w, LPARAM l, LRESULT& result)
    {
        result = 0;
        const int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
        switch (m)
        {
        case WM_KEYDOWN:
            if (w == VK_ESCAPE)  // only the drag ends
            {
                _swallowChar = L'\x1b';
                _pdragging = false;
                ReleaseCapture();
                BuildPanes();
            }
            return true;
        case WM_CAPTURECHANGED:
            if (_pdragging)
            {
                _pdragging = false;
                BuildPanes();
            }
            return false;
        case WM_MOUSEMOVE:
        {
            const int slack = Scaled(_dpi / 96.0f, 4);
            if (!_pdrag.moved && abs(mx - _pdrag.start.x) < slack && abs(my - _pdrag.start.y) < slack)
                return true;
            _pdrag.moved = true;
            _pdrag.at = { mx, my };
            _pdrag.out = !InRect(_panesCard, mx, my);
            _pdrag.hasPick = false;
            Session* dragged = SessionById(_pdrag.id);
            if (dragged && _pdrag.out)
            {
                // out of the dropdown: from here on it is a torn-off tab like any other (follows the pointer,
                // opens the place in tab bars, unfolds, can join a window again)
                TearOutPane(dragged);
                return true;
            }
            Session* tab = Active();
            if (dragged && tab && tab->group && InRect(_panesMap, mx, my))
            {
                PaneLayout rest;
                {
                    std::lock_guard lock(_sessLock);
                    rest = *tab->group;
                }
                RemoveFrom(rest, dragged);
                if (!rest.cols.empty())
                {
                    // the tile under the pointer (or the nearest one, between tiles), and its cross
                    std::vector<std::pair<Session*, RECT>> places;
                    LayoutGroup(rest, _panesMap, Scaled(_dpi / 96.0f, 6), places, nullptr);
                    Session* P = nullptr;
                    RECT pr{};
                    long long bestD = std::numeric_limits<long long>::max();
                    for (auto& [s, r] : places)
                    {
                        const long long dx = mx < r.left ? r.left - mx : mx >= r.right ? mx - r.right + 1 : 0;
                        const long long dy = my < r.top ? r.top - my : my >= r.bottom ? my - r.bottom + 1 : 0;
                        if (dx * dx + dy * dy < bestD)
                            bestD = dx * dx + dy * dy, P = s, pr = r;
                    }
                    bool col, after;
                    if (P && CrossPick(rest, P, pr, { mx, my }, col, after))
                    {
                        _pdrag.hasPick = true;
                        _pdrag.nextTo = P;
                        _pdrag.newColumn = col;
                        _pdrag.after = after;
                    }
                }
            }
            BuildPanes();
            return true;
        }
        case WM_LBUTTONUP:
        {
            const PaneDrag d = _pdrag;
            _pdragging = false;
            ReleaseCapture();
            Session* s = SessionById(d.id);
            if (!s)
                return BuildPanes(), true;
            if (!d.moved)  // a click
            {
                EndPanes();
                FocusPane(s);
            }
            else if (d.hasPick)
            {
                MovePaneTo(s, d.nextTo, d.newColumn, d.after);
                TakeThumbnails();
                BuildPanes();
            }
            else if (d.out)
            {
                POINT sp{ mx, my };
                ClientToScreen(_hwnd, &sp);
                EndPanes();
                PaneOut(s, sp);
            }
            else
                BuildPanes();
            return true;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) != HTCLIENT)
                return false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            result = TRUE;
            return true;
        case WM_SIZE:
        case WM_ACTIVATE:
            return false;
        }
        return m >= WM_MOUSEFIRST && m <= WM_MOUSELAST || m == WM_KEYUP || m == WM_CHAR;
    }

    // a pane leaves its group as a tab of a window of its own, held by the pointer (as TearOff does)
    void TearOutPane(Session* pane)
    {
        _pdragging = false;
        ReleaseCapture();
        EndPanes();
        auto s = TakePane(pane);
        if (!s)
            return;
        TabsChanged();
        App* w = NewWindow();
        if (!w)
            return AdoptTab(std::move(s), -1);
        ToDpi(s.get(), _dpi, w->_dpi);
        w->AdoptTab(std::move(s), 0);
        const float k = w->_dpi / 96.0f;
        w->_dragGrabX = Scaled(k, 40);  // held near the start of its tab
        w->_dragGrabY = Scaled(k, 8);
        w->FloatTab(false);
    }

    // a pane to another place of its group
    void MovePaneTo(Session* pane, Session* nextTo, bool newColumn, bool after)
    {
        {
            std::lock_guard lock(_sessLock);
            if (_sessions.empty() || !_sessions[_active]->group)
                return;
            PaneGroup& g = *_sessions[_active]->group;
            int ci, ki;
            if (pane == nextTo || !FindPane(g, pane, ci, ki) || !FindPane(g, nextTo, ci, ki))
                return;
            RemoveFrom(g, pane);
            InsertInto(g, nextTo, newColumn, after, pane);
            g.focus = pane;
        }
        TabsChanged();
    }

    static void ToDpi(Session* s, UINT from, UINT to)
    {
        if (from == to)
            return;
        s->basePx = std::max(1, MulDiv(s->basePx, to, from));
        s->SetFont(s->font, std::max(1, MulDiv(s->fontPx, to, from)));
    }

    // a terminal becomes a tab of this window at `index` (-1: at the end)
    void AdoptTab(std::unique_ptr<Session> s, int index)
    {
        s->MoveTo(this);
        {
            std::lock_guard lock(_sessLock);
            if (index < 0 || index > static_cast<int>(_sessions.size()))
                index = static_cast<int>(_sessions.size());
            _sessions.insert(_sessions.begin() + index, std::move(s));
            _active = index;
        }
        ClearSelection();
        TabsChanged();
    }

    // where a tab dropped at x of the bar goes
    int TabIndexAt(int x)
    {
        std::lock_guard c(_chromeLock);
        const int n = static_cast<int>(_chrome.tabs.size());
        const int pos = x - static_cast<int>(_chrome.view.left) + _chrome.scroll;
        return std::clamp((pos + _chrome.tabStep / 2) / std::max(1, _chrome.tabStep), 0, n);
    }

    // a pane dragged out of the dropdown, released at a screen point: over a tab bar = a tab there; over the
    // terminal of another window = a pane there (its cross decides where); over this window = a tab next to
    // this one; anywhere else = a window of its own
    void PaneOut(Session* pane, POINT screen)
    {
        HWND h = GetAncestor(WindowFromPoint(screen), GA_ROOT);
        App* to = nullptr;
        for (App* a : s_apps)
            if (a->_hwnd == h)
                to = a;
        POINT c = screen;
        if (to)
            ScreenToClient(to->_hwnd, &c);
        const bool overBar = to && c.y >= 0 && c.y < to->BarH();
        if (to && to != this && !overBar && to->JoinArea(c))
        {
            const JoinPick p = to->JoinAt(c, nullptr);
            if (p.ok)
            {
                auto s = TakePane(pane);
                if (!s)
                    return;
                TabsChanged();
                ToDpi(s.get(), _dpi, to->_dpi);
                s->MoveTo(to);
                if (!to->InsertPane(to->Active(), p.nextTo, p.newColumn, p.after, s) && s)
                    to->AdoptTab(std::move(s), -1);
                SetForegroundWindow(to->_hwnd);
                return;
            }
        }
        auto s = TakePane(pane);
        if (!s)
            return;
        TabsChanged();
        if (to)
        {
            int index = -1;
            if (overBar)
                index = to->TabIndexAt(c.x);
            else if (to == this)
            {
                std::lock_guard lock(_sessLock);
                index = _active + 1;
            }
            ToDpi(s.get(), _dpi, to->_dpi);
            to->AdoptTab(std::move(s), index);
            SetForegroundWindow(to->_hwnd);
            return;
        }
        App* n = NewWindow();
        if (!n)
        {
            AdoptTab(std::move(s), -1);
            return;
        }
        ToDpi(s.get(), _dpi, n->_dpi);
        n->AdoptTab(std::move(s), 0);
        const float k = n->_dpi / 96.0f;
        SetWindowPos(n->_hwnd, nullptr, screen.x - Scaled(k, 60), screen.y - Scaled(k, 16), 0, 0, SWP_NOSIZE | SWP_NOZORDER);
        ShowWindow(n->_hwnd, SW_SHOWNORMAL);
    }

    // while the dropdown is open: a tile = focus, its ✕ = close that pane, outside = close the dropdown
    bool PanesInput(UINT m, WPARAM w, LPARAM l, LRESULT& result)
    {
        result = 0;
        if (_pdragging)
            return PaneDragInput(m, w, l, result);
        switch (m)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (w == VK_ESCAPE)
                _swallowChar = L'\x1b';
            EndPanes();
            return w == VK_ESCAPE;  // other keys close it and go on to the terminal
        case WM_SIZE:
        case WM_DPICHANGED:
        case WM_ACTIVATE:
        case WM_NCLBUTTONDOWN:
        case WM_NCRBUTTONDOWN:
            if (m != WM_ACTIVATE || LOWORD(w) == WA_INACTIVE)
                EndPanes();
            return false;
        case WM_MOUSEWHEEL:
        case WM_MOUSEHWHEEL:
            return true;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: case WM_LBUTTONUP:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        {
            const int mx = GET_X_LPARAM(l), my = GET_Y_LPARAM(l);
            const bool inside = InRect(_panesCard, mx, my);
            if (!inside && (m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN))
            {
                EndPanes();
                _menuEatUp = true;  // the release of this click belongs to nobody
                return true;
            }
            int hot = -1;
            bool onX = false;
            for (size_t i = 0; i < _panesTiles.size(); ++i)
                if (InRect(_panesTiles[i].rc, mx, my))
                {
                    hot = static_cast<int>(i);
                    onX = InRect(_panesTiles[i].cross, mx, my);
                }
            if ((m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK) && hot >= 0 && !onX)
            {
                // a tile: a click gives it the focus; dragged, it moves (PaneDragInput)
                _pdrag = {};
                _pdrag.id = _panesTiles[hot].id;
                _pdrag.start = { mx, my };
                _pdragging = true;
                SetCapture(_hwnd);
                return true;
            }
            if (m == WM_LBUTTONUP && hot >= 0 && onX)
            {
                if (Session* s = SessionById(_panesTiles[hot].id))
                {
                    ClosePane(s);
                    if (_panesOpen)
                    {
                        TakeThumbnails();  // the others grew: what they show now
                        BuildPanes();      // closes itself when one pane is left
                    }
                }
                return true;
            }
            if (hot != _panesHot || onX != _panesX)
            {
                _panesHot = hot;
                _panesX = onX;
                BuildPanes();
            }
            return true;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) != HTCLIENT)
                return false;
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            result = TRUE;
            return true;
        }
        return false;
    }

    // titles changed, tabs added / removed / switched
    void TabsChanged()
    {
        std::wstring title;
        {
            std::lock_guard lock(_sessLock);
            std::lock_guard c(_chromeLock);
            const TabPlaces was = PlacesOf(_chrome);
            std::vector<ChromeTab> old(_sessions.size());
            old.swap(_chrome.tabs);
            for (size_t i = 0; i < _sessions.size(); ++i)
            {
                _chrome.tabs[i].id = _sessions[i]->id;
                for (const auto& o : old)
                    if (o.id == _sessions[i]->id)
                        _chrome.tabs[i].shift = o.shift;
                // a tab with panes shows the one with the focus
                Session* shown = _sessions[i]->group ? _sessions[i]->group->focus : _sessions[i].get();
                _chrome.tabs[i].title = shown->TabTitle();
                _chrome.tabs[i].icon = shown->icon;
                _chrome.tabs[i].group = _sessions[i]->group != nullptr;
            }
            _chrome.active = _active;
            _chrome.dragTab = _drag.active ? _active : -1;
            RECT rc;
            FullClient(rc);
            const bool slide = _drag.active || _chrome.slot >= 0 || _holeNext >= 0;
            const bool hole = _holeNext >= 0;
            if (hole)  // the tab leaves: its place closes little by little
            {
                _chrome.slot = _holeNext;
                _chrome.slotOpen = 1;
                _chrome.slotTarget = _chrome.slotShift = 0;
                _holeNext = -1;
            }
            TabPlaces from = was;
            if (_fillSlot)  // a tab takes the place, sliding from where the pointer left it
            {
                _fillSlot = false;
                from.tabs.push_back({ _sessions[_active]->id, _chrome.comingX - (_chrome.view.left - _chrome.scroll) });
                _chrome.slot = -1;
                _chrome.slotOpen = _chrome.slotTarget = _chrome.slotShift = 0;
            }
            LayoutChrome(_chrome, rc.right, _dpi / 96.0f);
            if (slide)
                SlideFrom(_chrome, from);
            if (!hole && (_active != _shownActive || _sessions.size() != _shownCount))
                ShowActiveTab(_chrome);  // not on every title change: it would undo the user's scrolling
            _shownActive = _active;
            _shownCount = _sessions.size();
            _chrome.maximized = IsZoomed(_hwnd);
            if (!_sessions.empty())
                title = _chrome.tabs[_active].title;
        }
        SetWindowTextW(_hwnd, title.empty() ? L"FastTerm" : title.c_str());
        RECT rc;
        FullClient(rc);
        FitGrid(rc.right, rc.bottom);
        BuildAsk();
        BuildNotice();
        BuildPanes();  // the map follows the panes (it closes when the tab has none)
        ApplyGlass();
        if (Session* s = Active(); s && s->page)
            BuildPage(*s);
        _chromeDirty = true;
        SetEvent(_wake);
    }

private:
    int BarH()
    {
        std::lock_guard c(_chromeLock);
        return _chrome.barH;
    }
    int GridTop() { return BarH() + PAD; }

    // ---- render thread
    void RenderLoop()
    {
        _renderOk = _renderer.Init(_hwnd, _font, _startFontPx);
        if (!_renderOk)
            _renderer.Release();
        SetAdapter();
        SetEvent(_ready);
        if (!_renderOk)
            return;
        uint64_t generation = 0;
        uint64_t shown = 0;
        bool alphaAsked = false;
        bool sliding = false;  // tabs on their way
        LONGLONG stepAt = 0;
        BOOL animate = TRUE;   // Windows' own setting
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
        std::wstring font;
        int fontPx = 0;
        Snapshot snap;
        // a tab with panes: the last snapshot of each one (only changed ones are taken again)
        struct PaneSnap
        {
            uint64_t gen = 0;
            Snapshot snap;
            RECT rc{};
            std::wstring font;
            int fontPx = 16;
            int cursor = -2;  // as last drawn
        };
        int shownCursor = -2;                      // the cursor as last drawn (one terminal)
        const UINT blinkMs = GetCaretBlinkTime();  // INFINITE: Windows does not blink
        std::unordered_map<uint64_t, PaneSnap> paneSnaps;
        std::vector<PaneView> paneViews;
        ChromeState chrome;
        std::vector<UiDraw> page;
        BackImage image;
        Glass glass;
        while (_running)
        {
            WaitForSingleObject(_wake, sliding ? 1 : 50);  // Present sets the pace
            {
                LARGE_INTEGER now, f;
                QueryPerformanceCounter(&now);
                QueryPerformanceFrequency(&f);
                const float dt = sliding ? std::min(0.05f, static_cast<float>(now.QuadPart - stepAt) / f.QuadPart) : 0.008f;
                stepAt = now.QuadPart;
                std::lock_guard cl(_chromeLock);
                const float listAt = _chrome.overlayScroll;
                sliding = StepChrome(_chrome, dt, animate);
                if (_chrome.overlayScroll != listAt)
                    PostMessageW(_hwnd, WM_APP_MOVED, 0, 0);
                if (sliding)
                    _chromeDirty = true;
            }
            if (_simulateLost.exchange(false))
                _renderer.MarkLost();
            if (_wantAlpha != alphaAsked)
            {
                alphaAsked = _wantAlpha;
                _renderer.SetTransparent(alphaAsked);
                _renderer.MarkLost();  // another kind of swap chain: start over
                --_recoveries;
            }
            if (_renderer.Lost())
            {
                // driver updated or GPU reset: everything on it is gone, make it again
                if (!_renderer.Init(_hwnd, fontPx ? font : _font, fontPx ? fontPx : _startFontPx))
                {
                    _renderer.Release();
                    Sleep(250);
                    continue;
                }
                SetAdapter();
                if (_folding)
                {
                    _pendingW = _fullClient.right;
                    _pendingH = _fullClient.bottom;
                }
                ++_recoveries;
                generation = 0;
            }
            const int w = _pendingW.exchange(0), h = _pendingH.exchange(0);
            if (w && h)
            {
                _renderer.Resize(w, h);
                generation = 0;  // force a full redraw
            }
            if (_selDirty.exchange(false) | _chromeDirty.exchange(false))
                generation = 0;
            LARGE_INTEGER a, b, c;
            QueryPerformanceCounter(&a);
            bool got = false, isPage = false, multi = false;
            // the cursor: hollow without the focus; blinking at Windows' pace, still while typing or text arrives
            const ULONGLONG nowTick = GetTickCount64();
            bool winFocused;
            {
                std::lock_guard cl(_chromeLock);
                winFocused = _chrome.focused;
            }
            auto cursorMode = [&](const Snapshot& sn, bool hasFocus) {
                if (!hasFocus)
                    return 4;
                const bool blink = sn.cursorBlink < 0 ? _settings.cursorBlink : sn.cursorBlink == 1;
                if (!blink || blinkMs == 0 || blinkMs == INFINITE)
                    return -1;
                const ULONGLONG since = nowTick - std::max<ULONGLONG>(sn.lastWrite, _lastInput.load());
                return (since / blinkMs) % 2 ? 0 : -1;
            };
            {
                std::lock_guard lock(_sessLock);
                Session* s = _sessions.empty() ? nullptr : _sessions[_active].get();
                if (s && s->id != shown)
                {
                    shown = s->id;
                    generation = 0;
                }
                if (s && !s->group && !s->page && cursorMode(snap, winFocused) != shownCursor)
                    generation = 0;  // the cursor's blink turned
                if (s)
                {
                    font = s->font;
                    fontPx = s->fontPx;
                    image = s->look.image;
                    glass = s->look.glass;
                }
                isPage = s && s->page;
                multi = s && s->group;
                if (multi)
                {
                    // every pane: any of them changed = the whole frame again (they share the swap chain)
                    bool all = generation == 0;
                    for (Session* p : PanesOf(s))
                        if (auto it = paneSnaps.find(p->id); it != paneSnaps.end() &&
                                                             cursorMode(it->second.snap, winFocused && p == s->group->focus) != it->second.cursor)
                            all = true;  // a cursor's blink turned (or the focus moved)
                    std::unordered_map<uint64_t, PaneSnap> keep;
                    paneViews.clear();
                    for (Session* p : PanesOf(s))
                    {
                        PaneSnap& e = keep[p->id];
                        if (auto it = paneSnaps.find(p->id); it != paneSnaps.end())
                            e = std::move(it->second);
                        if (all)
                            e.gen = 0;
                        got |= p->term.TakeSnapshot(e.gen, e.snap);
                        e.rc = p->paneRc;
                        e.font = p->font;
                        e.fontPx = p->fontPx;
                        e.cursor = cursorMode(e.snap, winFocused && p == s->group->focus);
                    }
                    paneSnaps.swap(keep);
                    generation = ~0ull;  // back to one terminal: draw it at once
                }
                else if (s)
                    got = s->term.TakeSnapshot(generation, snap);
            }
            if (got && multi)
            {
                {
                    std::lock_guard cl(_chromeLock);
                    chrome = _chrome;
                }
                chrome.bg = 0;
                chrome.navRight = 0;
                QueryPerformanceCounter(&b);
                _renderer.SetBackground(image, glass);
                for (auto& [id, e] : paneSnaps)
                {
                    PaneView v{ &e.snap, 0, 0, e.rc, e.font, e.fontPx, e.cursor };  // each pane with its own letters
                    SelectionInView(e.snap, v.selStart, v.selEnd, id);
                    paneViews.push_back(v);
                    if (chrome.bg == 0)
                        chrome.bg = e.snap.bg;
                }
                _renderer.Draw(paneViews, chrome.barH, &chrome);
                QueryPerformanceCounter(&c);
                _stFrames++;
                _stSnapTicks += b.QuadPart - a.QuadPart;
                _stDrawTicks += c.QuadPart - b.QuadPart;
                _stRows += _renderer.lastRows;
                _stCells += _renderer.lastCells;
                _stGlyphMs += _renderer.lastGlyphMs;
                _stUploadMs += _renderer.lastUploadMs;
                _stPresentMs += _renderer.lastPresentMs;
                StatsTick();
                continue;
            }
            if (got)
            {
                {
                    std::lock_guard cl(_chromeLock);
                    chrome = _chrome;
                    if (isPage)
                        page = _page;
                }
                chrome.bg = isPage ? SettingsPage::PAGE_BG : snap.bg;
                chrome.navRight = isPage ? SettingsPage::NavWidth(chrome.width, chrome.scale) : 0;                if (isPage)
                {
                    _renderer.DrawPage(page, chrome);
                    continue;
                }
                if (fontPx != _renderer.FontPx() || font != _renderer.FontName())
                    _renderer.SetFont(font, fontPx);
                QueryPerformanceCounter(&b);
                _renderer.SetBackground(image, glass);
                uint32_t s0 = 0, s1 = 0;
                SelectionInView(snap, s0, s1);
                shownCursor = cursorMode(snap, winFocused);
                _renderer.Draw(snap, s0, s1, chrome.barH, &chrome, shownCursor);
                QueryPerformanceCounter(&c);
                _stFrames++;
                _stSnapTicks += b.QuadPart - a.QuadPart;
                _stDrawTicks += c.QuadPart - b.QuadPart;
                _stRows += _renderer.lastRows;
                _stCells += _renderer.lastCells;
                _stGlyphMs += _renderer.lastGlyphMs;
                _stUploadMs += _renderer.lastUploadMs;
                _stPresentMs += _renderer.lastPresentMs;
            }
            StatsTick();
        }
        _renderer.Release();
    }

    void SetAdapter()
    {
        std::lock_guard c(_chromeLock);
        _adapter = _renderer.Adapter();
    }

    // Optional performance log: FASTTERM_STATS=path, one line per second.
    void StatsTick()
    {
        if (!_statsFile)
            return;
        LARGE_INTEGER now, f;
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&f);
        if (!_statsT0)
            _statsT0 = now.QuadPart;
        const double el = double(now.QuadPart - _statsT0) / f.QuadPart;
        if (el < 1.0)
            return;
        const auto writes = _stWrites.exchange(0);
        const auto bytes = _stBytes.exchange(0);
        const double parseMs = _stParseTicks.exchange(0) * 1000.0 / f.QuadPart;
        int cols = 0, rows = 0;
        ConsoleServer::QueueStats q{};
        if (Session* s = Active())
        {
            s->term.GetSize(cols, rows);
            q = s->server.TakeQueueStats();
        }
        const double tick = 1000.0 / f.QuadPart;  // ms per QPC tick
        fprintf(_statsFile,
                "{\"t\": %.3f, \"grid\": [%d, %d], \"writes\": %llu, \"mb\": %.2f, \"avg_write_kb\": %.1f, \"parse_ms\": %.1f, "
                "\"parse_mb_s\": %.1f, \"frames\": %d, \"snap_ms\": %.2f, \"draw_ms\": %.2f, \"secs\": %.2f, "
                "\"queue_wait_ms\": %.2f, \"queue_wait_max_ms\": %.2f, \"queue_peak_mb\": %.2f, \"blocked_ms\": %.1f, "
                "\"rows_redone\": %.0f, \"cells_redone\": %.0f, \"glyph_ms\": %.2f, \"upload_ms\": %.2f, \"present_ms\": %.2f}\n",
                now.QuadPart * tick / 1000.0, cols, rows, static_cast<unsigned long long>(writes), bytes / 1e6,
                writes ? bytes / 1024.0 / writes : 0.0, parseMs, parseMs > 0 ? bytes / 1e3 / parseMs : 0.0, _stFrames,
                _stFrames ? _stSnapTicks * 1000.0 / f.QuadPart / _stFrames : 0.0,
                _stFrames ? _stDrawTicks * 1000.0 / f.QuadPart / _stFrames : 0.0, el,
                q.chunks ? q.waitTicks * tick / q.chunks : 0.0, q.waitMax * tick, q.peakBytes / 1e6, q.blockedTicks * tick,
                _stFrames ? double(_stRows) / _stFrames : 0.0, _stFrames ? double(_stCells) / _stFrames : 0.0,
                _stFrames ? _stGlyphMs / _stFrames : 0.0,
                _stFrames ? _stUploadMs / _stFrames : 0.0, _stFrames ? _stPresentMs / _stFrames : 0.0);
        fflush(_statsFile);
        _stFrames = 0;
        _stSnapTicks = _stDrawTicks = 0;
        _stRows = _stCells = 0;
        _stGlyphMs = _stUploadMs = _stPresentMs = 0;
        _statsT0 = now.QuadPart;
    }

    // ---- keyboard (to the active session)
    // TranslateMessage already ran for the key being handled: is its character waiting in the queue?
    // (posted messages only, so nothing else is dispatched from here)
    bool CharComing(WPARAM vk = 0, LPARAM lp = 0)
    {
        MSG msg;
        if (PeekMessageW(&msg, _hwnd, WM_CHAR, WM_DEADCHAR, PM_NOREMOVE | PM_QS_POSTMESSAGE) ||
            PeekMessageW(&msg, _hwnd, WM_SYSCHAR, WM_SYSDEADCHAR, PM_NOREMOVE | PM_QS_POSTMESSAGE))
            return true;
        if (!vk)
            return false;
        // the queue does not always show it yet (Ctrl+Backspace): ask the layout whether this key, with
        // these modifiers, makes a character. Flag 4: without touching the keyboard state (dead keys).
        BYTE keys[256];
        if (!GetKeyboardState(keys))
            return false;
        wchar_t out[8];
        return ToUnicodeEx(static_cast<UINT>(vk), (lp >> 16) & 0xFF, keys, out, 8, 4, GetKeyboardLayout(0)) != 0;
    }

    bool SpecialKey(Session& s, WPARAM vk, LPARAM lp, bool down)
    {
        const DWORD mods = ControlKeyState();
        // Ctrl + number, Ctrl + / ...: the layout makes no character for them
        const bool ctrlOnly = down && Down(VK_CONTROL) && !Down(VK_MENU);
        const bool vt = s.server.InputMode() & ENABLE_VIRTUAL_TERMINAL_INPUT;
        if (!vt || !down)
        {
            // classic console apps (and every key release): a KEY_EVENT record
            if (MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_CHAR) && down && (!ctrlOnly || CharComing(vk, lp)))
                return false;  // WM_CHAR will carry it
            KEY_EVENT_RECORD k{};
            k.bKeyDown = down;
            k.wRepeatCount = 1;
            k.wVirtualKeyCode = static_cast<WORD>(vk);
            k.wVirtualScanCode = static_cast<WORD>((lp >> 16) & 0xFF);
            k.dwControlKeyState = mods | ((lp & (1 << 24)) ? ENHANCED_KEY : 0);
            if (down)
                s.term.ResetView();
            s.server.PushKey(k);
            return true;
        }
        const int m = 1 + ((mods & SHIFT_PRESSED) ? 1 : 0) + ((mods & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) ? 2 : 0) +
                      ((mods & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) ? 4 : 0);
        const bool app = s.term.Modes().appCursorKeys;
        auto csi = [&](wchar_t final) {
            if (m > 1)
                return L"\x1b[1;" + std::to_wstring(m) + final;
            return std::wstring(app ? L"\x1bO" : L"\x1b[") + final;
        };
        auto tilde = [&](int n) {
            return L"\x1b[" + std::to_wstring(n) + (m > 1 ? L";" + std::to_wstring(m) : L"") + L"~";
        };
        auto ss3 = [&](wchar_t final) {
            return m > 1 ? L"\x1b[1;" + std::to_wstring(m) + final : std::wstring(L"\x1bO") + final;
        };
        std::wstring seq;
        switch (vk)
        {
        case VK_UP: seq = csi(L'A'); break;
        case VK_DOWN: seq = csi(L'B'); break;
        case VK_RIGHT: seq = csi(L'C'); break;
        case VK_LEFT: seq = csi(L'D'); break;
        case VK_HOME: seq = csi(L'H'); break;
        case VK_END: seq = csi(L'F'); break;
        case VK_INSERT: seq = tilde(2); break;
        case VK_DELETE: seq = tilde(3); break;
        case VK_PRIOR: seq = tilde(5); break;
        case VK_NEXT: seq = tilde(6); break;
        case VK_F1: seq = ss3(L'P'); break;
        case VK_F2: seq = ss3(L'Q'); break;
        case VK_F3: seq = ss3(L'R'); break;
        case VK_F4: seq = ss3(L'S'); break;
        case VK_F5: seq = tilde(15); break;
        case VK_F6: seq = tilde(17); break;
        case VK_F7: seq = tilde(18); break;
        case VK_F8: seq = tilde(19); break;
        case VK_F9: seq = tilde(20); break;
        case VK_F10: seq = tilde(21); break;
        case VK_F11: seq = tilde(23); break;
        case VK_F12: seq = tilde(24); break;
        case VK_TAB:
            if (mods & SHIFT_PRESSED)
                seq = L"\x1b[Z";
            break;
        default:
            if (ctrlOnly && !CharComing(vk, lp))  // the usual control codes (xterm)
            {
                if (vk >= '2' && vk <= '8')
                    seq.assign(1, L"\0\x1b\x1c\x1d\x1e\x1f\x7f"[vk - '2']);
                else if (MapVirtualKeyW(static_cast<UINT>(vk), MAPVK_VK_TO_CHAR) == L'/')
                    seq.assign(1, L'\x1f');
            }
            break;
        }
        if (seq.empty())
            return false;
        s.term.ResetView();
        s.server.PushText(seq);
        return true;
    }

    void Char(Session& s, wchar_t ch, LPARAM lp, bool alt)
    {
        s.term.ResetView();
        if (s.server.InputMode() & ENABLE_VIRTUAL_TERMINAL_INPUT)
        {
            if (ch == L'\b' && !Down(VK_CONTROL))
                ch = 0x7F;  // Backspace is DEL in VT
            else if (ch == 0x7F)
                ch = L'\b';  // and Ctrl+Backspace is ^H
            else if (ch == L' ' && Down(VK_CONTROL) && !Down(VK_MENU))
                ch = 0;  // Ctrl+Space is NUL
            std::wstring seq;
            if (alt)
                seq.push_back(0x1B);
            seq.push_back(ch);
            s.server.PushText(seq);
            return;
        }
        KEY_EVENT_RECORD k{};
        k.bKeyDown = TRUE;
        k.wRepeatCount = 1;
        k.wVirtualScanCode = static_cast<WORD>((lp >> 16) & 0xFF);
        k.wVirtualKeyCode = static_cast<WORD>(MapVirtualKeyW(k.wVirtualScanCode, MAPVK_VSC_TO_VK_EX));
        k.uChar.UnicodeChar = ch;
        k.dwControlKeyState = ControlKeyState();
        s.server.PushKey(k);
    }

    void Paste(Session& s)
    {
        if (!OpenClipboard(_hwnd))
            return;
        std::wstring text;
        if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
        {
            if (auto p = static_cast<const wchar_t*>(GlobalLock(h)))
            {
                text = p;
                GlobalUnlock(h);
            }
        }
        CloseClipboard();
        // pasted text is typed into the program: no control characters but tab and line ends. ESC above all:
        // a hidden "ESC[201~" closed the bracketed paste early and what followed ran as typed commands.
        std::wstring clean;
        for (size_t i = 0; i < text.size(); ++i)
        {
            const wchar_t c = text[i];
            if (c == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n')
                continue;
            if (c == L'\n' || c == L'\r')
                clean.push_back(L'\r');
            else if (c == L'\t' || !(c < 0x20 || (c >= 0x7F && c <= 0x9F)))
                clean.push_back(c);
        }
        if (clean.empty())
            return;
        // several lines (each one may run as a command) or a lot of text: asked first, in that pane
        const bool bracketed = s.term.Modes().bracketedPaste;
        const int breaks = static_cast<int>(std::count(clean.begin(), clean.end(), L'\r'));
        const int mode = _settings.pasteWarning;
        const bool many = breaks > 0 && (mode == 2 || (mode == 1 && !bracketed));
        const bool big = _settings.largePasteWarning && clean.size() > 5 * 1024;
        if (many || big)
        {
            const int lines = breaks + (clean.back() != L'\r');
            std::wstring first = clean.substr(0, clean.find(L'\r'));
            if (first.size() > 60)
                first = first.substr(0, 57) + L"...";
            std::vector<std::wstring> info{ std::to_wstring(lines) + (lines == 1 ? L" línea, " : L" líneas, ") +
                                            std::to_wstring(clean.size()) + L" caracteres. Empieza por:",
                                            L"“" + first + L"”" };
            if (many)
                info.push_back(bracketed ? L"Cada línea puede ejecutarse como una orden."
                                         : L"Este programa no sabe que es un pegado: cada línea se ejecuta al llegar.");
            Session* sp = &s;
            ShowPaneAsk(sp, many ? L"¿Pegar varias líneas?" : L"¿Pegar tanto texto?", std::move(info), { L"Pegar", L"Cancelar" },
                        0, 1, [this, sp, clean](int c, bool) {
                            if (c == 0)
                                PushPaste(*sp, clean);
                        });
            return;
        }
        PushPaste(s, clean);
    }

    void PushPaste(Session& s, std::wstring clean)
    {
        if (s.term.Modes().bracketedPaste)
            clean = L"\x1b[200~" + clean + L"\x1b[201~";
        s.term.ResetView();
        s.server.PushText(clean);
    }

    // ---- grid size: every tab follows the window, with its own font
    void GridFor(int width, int height, int cellW, int cellH, int& cols, int& rows)
    {
        cols = std::max(1, (width - 2 * PAD) / std::max(1, cellW));
        rows = std::max(1, (height - GridTop() - PAD) / std::max(1, cellH));
    }

    void FitGrid(int width, int height)
    {
        if (!width || !height)
            return;
        bool reflowed = false;  // the lines of the selected terminal moved: a selection no longer points at its text
        uint64_t selOwner;
        {
            std::lock_guard lock(_selLock);
            selOwner = _sel.active ? _sel.owner : 0;
        }
        const RECT area{ 0, BarH(), width, height };
        {
            std::lock_guard lock(_sessLock);
            for (auto& tab : _sessions)
            {
                LayoutPanes(tab.get(), area, nullptr);
                for (Session* s : PanesOf(tab.get()))
                {
                    // the grid of each terminal fills its rectangle, PAD on every side
                    const RECT& r = s->paneRc;
                    int cols = std::max(1, static_cast<int>(r.right - r.left - 2 * PAD) / std::max(1, s->cellW.load()));
                    int rows = std::max(1, static_cast<int>(r.bottom - r.top - 2 * PAD) / std::max(1, s->cellH.load()));
                    if (s->fixedCols)
                        cols = std::min(cols, s->fixedCols);
                    if (s->fixedRows)
                        rows = std::min(rows, s->fixedRows);
                    int oc = 0, orows = 0;
                    s->term.GetSize(oc, orows);
                    if (cols != oc || rows != orows)
                    {
                        s->term.Resize(cols, rows);
                        s->server.PushResize(cols, rows);
                        reflowed |= cols != oc && s->id == selOwner;
                    }
                }
            }
        }
        if (reflowed)
            ClearSelection();
        UpdatePaneChrome();
        _pendingW = width;
        _pendingH = height;
        SetEvent(_wake);
    }

    // step: +1 bigger, -1 smaller, 0 back to the starting size. Only the active tab (with panes: the
    // one with the focus).
    void Zoom(int step)
    {
        Session* s = Focused();
        if (!s)
            return;
        if (!s || s->page)
            return;
        int px = step == 0 ? s->basePx : s->fontPx + step * std::max(1, s->fontPx / 8);
        px = std::clamp(px, 1, 96);
        const bool fixed = s->fixedCols || s->fixedRows;
        if (step == 0)
            s->fixedCols = s->fixedRows = 0;  // back to the pane's own size too
        if (px == s->fontPx && !(step == 0 && fixed))
            return;
        {
            std::lock_guard lock(_sessLock);
            s->SetFont(s->font, px);
        }
        RECT rc;
        FullClient(rc);
        FitGrid(rc.right, rc.bottom);
        _chromeDirty = true;
        SetEvent(_wake);
    }

    void ScrollTabs(int px)
    {
        std::lock_guard c(_chromeLock);
        ScrollTabBar(_chrome, px);
        LayoutChrome(_chrome, _chrome.width, _chrome.scale);
        _chromeDirty = true;
        SetEvent(_wake);
    }

    // ---- selection. Lines are counted since the session began, including those the history already
    // forgot: it stays on the same text while the view scrolls and while output goes on.
    struct Sel
    {
        bool active = false;
        int x0 = 0, l0 = 0, x1 = 0, l1 = 0;
        uint64_t owner = 0;  // the terminal (pane) it is in
    };

    // pane: whose snapshot it is (0 = the tab has no panes)
    void SelectionInView(const Snapshot& s, uint32_t& start, uint32_t& end, uint64_t pane = 0)
    {
        Sel sel;
        {
            std::lock_guard lock(_selLock);
            sel = _sel;
        }
        start = end = 0;
        if (!sel.active || (pane && sel.owner != pane))
            return;
        int x0 = sel.x0, l0 = sel.l0, x1 = sel.x1, l1 = sel.l1;
        if (l1 < l0 || (l1 == l0 && x1 < x0))
            std::swap(x0, x1), std::swap(l0, l1);
        const long long top = static_cast<long long>(s.trimmed) + s.scrollback - s.viewOffset;  // line at view row 0
        const long long a = (l0 - top) * s.cols + x0, b = (l1 - top) * s.cols + x1 + 1;
        const long long n = static_cast<long long>(s.cols) * s.rows;
        start = static_cast<uint32_t>(std::clamp<long long>(a, 0, n));
        end = static_cast<uint32_t>(std::clamp<long long>(b, 0, n));
    }

    bool HasSelection()
    {
        std::lock_guard lock(_selLock);
        return _sel.active;
    }

    void SetSelection(const Sel& s)
    {
        {
            std::lock_guard lock(_selLock);
            _sel = s;
        }
        _selDirty = true;
        SetEvent(_wake);
    }

    void ClearSelection()
    {
        if (HasSelection())
            SetSelection(Sel{});
    }

    void SetClipboardText(const std::wstring& text)
    {
        bool open = false;
        for (int i = 0; i < 10 && !(open = OpenClipboard(_hwnd)); ++i)
            Sleep(10);  // another program has it open for a moment
        if (!open)
            return;
        EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes))
        {
            memcpy(GlobalLock(h), text.c_str(), bytes);
            GlobalUnlock(h);
            if (!SetClipboardData(CF_UNICODETEXT, h))
                GlobalFree(h);
        }
        CloseClipboard();
    }

    bool CopySelection(Session& session, bool keep = false)
    {
        Sel s;
        {
            std::lock_guard lock(_selLock);
            s = _sel;
        }
        if (!s.active || (s.owner && s.owner != session.id))
            return false;  // nothing selected in this pane
        int x0 = s.x0, l0 = s.l0, x1 = s.x1, l1 = s.l1;
        if (l1 < l0 || (l1 == l0 && x1 < x0))
            std::swap(x0, x1), std::swap(l0, l1);
        const int gone = session.term.Trimmed();
        l0 -= gone, l1 -= gone;
        if (l1 < 0)
            return false;  // all of it is forgotten
        if (l0 < 0)
            l0 = 0, x0 = 0;
        const auto text = session.term.GetText(x0, l0, x1, l1);
        SetClipboardText(text);
        if (!keep)
            ClearSelection();
        return true;
    }

    // ---- the selection with the keyboard, as in Windows Terminal: with something selected, Shift + arrows
    // move its free end (Ctrl: by words; Home / End: the row; Ctrl + Home / End: everything; pages)
    static bool SelectionKey(WPARAM vk)
    {
        return vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN || vk == VK_HOME || vk == VK_END ||
               vk == VK_PRIOR || vk == VK_NEXT;
    }

    bool KeySelect(Session& s, WPARAM vk)
    {
        if (!SelectionKey(vk) || !Down(VK_SHIFT) || Down(VK_MENU) || s.page || !HasSelection())
            return false;
        Sel sel;
        {
            std::lock_guard lock(_selLock);
            sel = _sel;
        }
        if (sel.owner && sel.owner != s.id)
            return false;  // selected in another pane
        int hist = 0, view = 0, cols = 0, rows = 0, gone = 0;
        s.term.ViewInfo(hist, view, cols, rows, gone);
        const int first = gone, last = gone + hist + rows - 1;  // absolute lines that exist
        const bool ctrl = Down(VK_CONTROL);
        int x = std::clamp(sel.x1, 0, cols - 1), line = std::clamp(sel.l1, first, last);
        // a cell holds part of a word (the same rule as the double click)
        auto wordAt = [&](int cx, int cl, int& a, int& b) {
            s.term.WordAt(cx, cl - gone, a, b);
            return !(a == cx && b == cx && s.term.GetText(cx, cl - gone, cx, cl - gone).empty());
        };
        auto left = [&] {
            if (x > 0)
                return --x, true;
            if (line > first)
                return x = cols - 1, --line, true;
            return false;
        };
        auto right = [&] {
            if (x < cols - 1)
                return ++x, true;
            if (line < last)
                return x = 0, ++line, true;
            return false;
        };
        int a = 0, b = 0;
        switch (vk)
        {
        case VK_LEFT:
            if (!ctrl)
                left();
            else
            {
                // to the start of this word, or of the one before
                if (!(wordAt(x, line, a, b) && a < x))
                {
                    while (left() && !wordAt(x, line, a, b))
                    {
                    }
                }
                if (wordAt(x, line, a, b))
                    x = a;
            }
            break;
        case VK_RIGHT:
            if (!ctrl)
                right();
            else
            {
                // to the end of this word, or of the next one
                if (!(wordAt(x, line, a, b) && b > x))
                {
                    while (right() && !wordAt(x, line, a, b))
                    {
                    }
                }
                if (wordAt(x, line, a, b))
                    x = b;
            }
            break;
        case VK_UP: line = std::max(first, line - 1); break;
        case VK_DOWN: line = std::min(last, line + 1); break;
        case VK_PRIOR: line = std::max(first, line - rows); break;
        case VK_NEXT: line = std::min(last, line + rows); break;
        case VK_HOME:
            x = 0;
            if (ctrl)
                line = first;
            break;
        case VK_END:
            x = cols - 1;
            if (ctrl)
                line = last;
            break;
        }
        sel.x1 = x;
        sel.l1 = line;
        SetSelection(sel);
        // the end that moves stays in sight
        const int top = gone + hist - view;
        if (line < top)
            s.term.ScrollView(top - line);
        else if (line > top + rows - 1)
            s.term.ScrollView(-(line - (top + rows - 1)));
        SetEvent(_wake);
        return true;
    }

    // cell under the mouse as (x, absolute line)
    void CellAt(Session& s, LPARAM l, int& x, int& line)
    {
        int hist = 0, view = 0, cols = 0, rows = 0, gone = 0;
        s.term.ViewInfo(hist, view, cols, rows, gone);
        // the grid starts PAD inside the terminal's rectangle (its pane, or all under the bar)
        x = std::clamp(static_cast<int>(GET_X_LPARAM(l) - s.paneRc.left - PAD) / std::max(1, s.cellW.load()), 0, cols - 1);
        const int y = std::clamp(static_cast<int>(GET_Y_LPARAM(l) - s.paneRc.top - PAD) / std::max(1, s.cellH.load()), 0, rows - 1);
        line = gone + hist - view + y;
    }

    // the end of the selection goes to the cell under the pointer (the nearest one, if it is outside)
    void ExtendSelection(Session& s, LPARAM l)
    {
        int x = 0, line = 0;
        CellAt(s, l, x, line);
        Sel sel;
        {
            std::lock_guard lock(_selLock);
            sel = _selAnchor;
        }
        if (!_selMoved && x == sel.x0 && line == sel.l0)
            return;
        _selMoved = true;
        sel.x1 = x;
        sel.l1 = line;
        SetSelection(sel);
    }

    LPARAM PointerInClient()
    {
        POINT pt;
        GetCursorPos(&pt);
        ScreenToClient(_hwnd, &pt);
        return MAKELPARAM(pt.x, pt.y);
    }

    void EndSelecting()
    {
        _selecting = false;
        KillTimer(_hwnd, TIMER_SELECT);
    }

    // selecting with the pointer above or below the text: the view goes on that way, faster the further it is
    void SelectScroll()
    {
        Sel sel;
        {
            std::lock_guard lock(_selLock);
            sel = _selAnchor;
        }
        Session* s = sel.owner ? SessionById(sel.owner) : Active();  // the pane the selection is in
        if (!_selecting || !s || s->page || !(GetKeyState(VK_LBUTTON) & 0x8000 || ButtonDown()))
            return EndSelecting();
        const LPARAM l = PointerInClient();
        int cols = 0, rows = 0;
        s->term.GetSize(cols, rows);
        const int cell = std::max(1, s->cellH.load()), y = GET_Y_LPARAM(l), top = s->paneRc.top + PAD;
        const int bottom = std::min<int>(top + rows * cell, s->paneRc.bottom - 2);
        const int over = y < top ? y - top : y >= bottom ? y - bottom + 1 : 0;
        if (!over)
            return;
        const int lines = std::min(12, 1 + abs(over) / (2 * cell));
        s->term.ScrollView(over < 0 ? lines : -lines);
        ExtendSelection(*s, l);
        SetEvent(_wake);
    }

    // Selection with the left button (Shift forces it when the program reads the mouse).
    bool SelectionMouse(Session& s, UINT msg, WPARAM w, LPARAM l)
    {
        int x = 0, line = 0;
        switch (msg)
        {
        case WM_LBUTTONDOWN:
            CellAt(s, l, x, line);
            _selecting = true;
            _selMoved = false;
            SetCapture(_hwnd);
            SetTimer(_hwnd, TIMER_SELECT, 40, nullptr);
            SetSelection(Sel{ false, x, line, x, line, s.id });
            {
                std::lock_guard lock(_selLock);
                _selAnchor = { true, x, line, x, line, s.id };
            }
            return true;
        case WM_LBUTTONDBLCLK:
        {
            CellAt(s, l, x, line);
            int a = x, b = x;
            s.term.WordAt(x, line - s.term.Trimmed(), a, b);
            SetSelection(Sel{ true, a, line, b, line, s.id });
            EndSelecting();
            return true;
        }
        case WM_MOUSEMOVE:
            if (!_selecting || !(w & MK_LBUTTON))
                return false;
            ExtendSelection(s, l);
            return true;
        case WM_LBUTTONUP:
            if (!_selecting)
                return false;
            EndSelecting();
            ReleaseCapture();
            if (!_selMoved)
                ClearSelection();  // a click without dragging
            else if (_settings.copyOnSelect)
                CopySelection(s, true);
            return true;
        default:
            return false;
        }
    }

    // ---- tab bar in the client area (tabs, close buttons, new tab)
    void SetHover(Hit hit, int tab)
    {
        std::lock_guard c(_chromeLock);
        if (_chrome.hover == hit && _chrome.hoverTab == tab)
            return;
        _chrome.hover = hit;
        _chrome.hoverTab = tab;
        _chromeDirty = true;
        SetEvent(_wake);
    }

    Hit ChromeHit(int x, int y, int& tab)
    {
        std::lock_guard c(_chromeLock);
        return HitTestChrome(_chrome, x, y, tab);
    }

    // returns true when the message was for the bar
    bool BarMouse(UINT msg, WPARAM w, LPARAM l)
    {
        if (_selecting)
            return false;
        if (_drag.armed)
        {
            if (msg == WM_MOUSEMOVE && (w & MK_LBUTTON))
                DragMove(GET_X_LPARAM(l), GET_Y_LPARAM(l));
            else
                EndDrag();
            return true;
        }
        int tab = -1;
        const Hit hit = ChromeHit(GET_X_LPARAM(l), GET_Y_LPARAM(l), tab);
        if (msg == WM_MOUSEMOVE)
        {
            if (hit == Hit::None)
            {
                SetHover(Hit::None, -1);
                return false;
            }
            SetHover(hit, tab);
            TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, _hwnd, 0 };
            TrackMouseEvent(&t);
            return true;
        }
        if (hit == Hit::None)
            return false;
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)
        {
            _pressHit = hit;
            _pressTab = tab;
            if (hit == Hit::Tab)
            {
                SelectTab(tab);
                ArmDrag(GET_X_LPARAM(l), GET_Y_LPARAM(l));
            }
            else if (hit == Hit::ScrollLeft || hit == Hit::ScrollRight)
                ScrollTabs((hit == Hit::ScrollLeft ? -1 : 1) * TabStep());
            return true;
        }
        if (msg == WM_LBUTTONUP)
        {
            const bool same = hit == _pressHit && tab == _pressTab;
            _pressHit = Hit::None;
            if (!same)
                return true;
            if (hit == Hit::TabClose)
                CloseTabAt(tab);
            else if (hit == Hit::TabPanes)
            {
                SelectTab(tab);
                OpenPanes();
            }
            else if (hit == Hit::NewTab)
                OpenDefault();
            else if (hit == Hit::TabMenu)
                ProfileMenu();
            return true;
        }
        if (msg == WM_RBUTTONUP && (hit == Hit::Tab || hit == Hit::TabClose || hit == Hit::TabPanes))
        {
            TabContextMenu(tab);
            return true;
        }
        if (msg == WM_MBUTTONUP && hit == Hit::Tab)
        {
            CloseTabAt(tab);
            return true;
        }
        return true;  // other clicks on the bar do nothing
    }

    int TabStep()
    {
        std::lock_guard c(_chromeLock);
        return _chrome.tabStep;
    }

    void CloseTabAt(int i)
    {
        Session* s = nullptr;
        {
            std::lock_guard lock(_sessLock);
            if (i >= 0 && i < static_cast<int>(_sessions.size()))
                s = _sessions[i].get();
        }
        if (s)
            CloseTab(s);
    }

    // which terminal gets the mouse: the separators between panes first; a press goes to the pane under
    // the pointer (and gives it the focus), which keeps the mouse until every button is up
    void PaneMouse(Session* focused, UINT m, WPARAM w, LPARAM l)
    {
        const bool wheel = m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL;
        POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (wheel)
            ScreenToClient(_hwnd, &pt);
        if (_sepDragging)
        {
            if (m == WM_MOUSEMOVE)
                MoveSep(_sepDrag, pt.x, pt.y);
            else if (m == WM_LBUTTONUP)
            {
                _sepDragging = false;
                ReleaseCapture();
            }
            return;
        }
        const bool down = m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK || m == WM_RBUTTONDOWN || m == WM_RBUTTONDBLCLK ||
                          m == WM_MBUTTONDOWN || m == WM_MBUTTONDBLCLK;
        if ((m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK) && !_selecting && !_drag.armed)
            if (const SepHit h = SepAt(pt.x, pt.y); h.i >= 0)
            {
                if (m == WM_LBUTTONDBLCLK)
                    MoveSep(h, 0, 0, true);  // double click: both sides the same
                else
                {
                    _sepDrag = h;
                    _sepDragging = true;
                    SetCapture(_hwnd);
                }
                return;
            }
        Session* target = focused;
        Session* under = PaneAt(pt.x, pt.y);
        const bool held = _selecting || (w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON));
        if (_focusClick)
        {
            // the click that gave a pane the focus: nothing of it reaches the program, up to its release
            if (!held)
                _focusClick = false;
            if (m != WM_MOUSEWHEEL && m != WM_MOUSEHWHEEL)
                return;
        }
        if (down && under && under != focused)
        {
            FocusPane(under);
            _focusClick = true;
            _mousePane = 0;
            return;
        }
        if (down && under)
        {
            _mousePane = under->id;
            target = under;
        }
        else if (_mousePane && held)
        {
            if (Session* p = SessionById(_mousePane))
                target = p;
        }
        else if (under)
            target = under;
        if (!held && !down)
            _mousePane = 0;
        Mouse(*target, m, w, l);
    }

    void Mouse(Session& s, UINT msg, WPARAM w, LPARAM l)
    {
        const bool wheelMsg = msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL;
        if (!wheelMsg && BarMouse(msg, w, l))
            return;
        if (wheelMsg)
        {
            POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
            ScreenToClient(_hwnd, &pt);
            if (pt.y < BarH())  // wheel over the bar: scroll the tabs
            {
                const int d = GET_WHEEL_DELTA_WPARAM(w) * TabStep() / WHEEL_DELTA;
                ScrollTabs(msg == WM_MOUSEWHEEL ? -d : d);
                return;
            }
        }
        if (s.page)
        {
            if (msg == WM_MOUSEMOVE && !(w & MK_LBUTTON))
                s.page->EndDrag();
            const bool redraw = wheelMsg ? msg == WM_MOUSEWHEEL && s.page->Wheel(GET_WHEEL_DELTA_WPARAM(w))
                                         : s.page->Mouse(msg, GET_X_LPARAM(l), GET_Y_LPARAM(l));
            if (redraw)
                if (Session* now = Active(); now && now->page)  // a click may open another tab
                    BuildPage(*now);
            if (msg == WM_MOUSEMOVE)
            {
                TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE, _hwnd, 0 };
                TrackMouseEvent(&t);
            }
            return;
        }
        const DWORD md = s.server.InputMode();
        const bool appMouse = ((md & ENABLE_MOUSE_INPUT) && !(md & ENABLE_QUICK_EDIT_MODE)) ||
                              (s.term.Modes().mouseTracking && (md & ENABLE_VIRTUAL_TERMINAL_INPUT));
        const bool leftMsg =
            msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK || msg == WM_MOUSEMOVE;
        if (leftMsg && (!appMouse || (w & MK_SHIFT) || _selecting) && SelectionMouse(s, msg, w, l))
            return;
        if (msg == WM_RBUTTONDOWN && !appMouse && CopySelection(s))
            return;  // right click: copy when something is selected (else paste, below)
        if (msg == WM_MOUSEWHEEL && (w & MK_CONTROL) && !((md & ENABLE_MOUSE_INPUT) && !(md & ENABLE_QUICK_EDIT_MODE)))
        {
            Zoom(GET_WHEEL_DELTA_WPARAM(w) > 0 ? 1 : -1);
            return;
        }
        POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        if (wheelMsg)
            ScreenToClient(_hwnd, &pt);
        int cols = 0, rows = 0;
        s.term.GetSize(cols, rows);
        const int cx = std::clamp(static_cast<int>(pt.x - s.paneRc.left - PAD) / std::max(1, s.cellW.load()), 0, cols - 1);
        const int cy = std::clamp(static_cast<int>(pt.y - s.paneRc.top - PAD) / std::max(1, s.cellH.load()), 0, rows - 1);
        const short wheel = GET_WHEEL_DELTA_WPARAM(w);

        if ((md & ENABLE_MOUSE_INPUT) && !(md & ENABLE_QUICK_EDIT_MODE))
        {
            MOUSE_EVENT_RECORD m{};
            m.dwMousePosition = { static_cast<SHORT>(cx), static_cast<SHORT>(cy) };
            const DWORD buttons = ((w & MK_LBUTTON) ? FROM_LEFT_1ST_BUTTON_PRESSED : 0) |
                                  ((w & MK_RBUTTON) ? RIGHTMOST_BUTTON_PRESSED : 0) |
                                  ((w & MK_MBUTTON) ? FROM_LEFT_2ND_BUTTON_PRESSED : 0);
            m.dwControlKeyState = ControlKeyState();
            if (wheelMsg)
            {
                m.dwEventFlags = msg == WM_MOUSEWHEEL ? MOUSE_WHEELED : MOUSE_HWHEELED;
                m.dwButtonState = static_cast<DWORD>(static_cast<WORD>(wheel)) << 16;
            }
            else
            {
                m.dwButtonState = buttons;
                if (msg == WM_MOUSEMOVE)
                {
                    if (cx == _lastMouseX && cy == _lastMouseY)
                        return;  // records are per cell, like conhost
                    m.dwEventFlags = MOUSE_MOVED;
                }
                else if (msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDBLCLK)
                    m.dwEventFlags = DOUBLE_CLICK;
            }
            _lastMouseX = cx, _lastMouseY = cy;
            s.server.PushMouse(m);
            return;
        }

        const auto modes = s.term.Modes();
        if (modes.mouseTracking && (md & ENABLE_VIRTUAL_TERMINAL_INPUT))
        {
            int b = -1;
            bool release = false;
            switch (msg)
            {
            case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: b = 0; break;
            case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: b = 1; break;
            case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: b = 2; break;
            case WM_LBUTTONUP: b = 0, release = true; break;
            case WM_MBUTTONUP: b = 1, release = true; break;
            case WM_RBUTTONUP: b = 2, release = true; break;
            case WM_MOUSEWHEEL: b = wheel > 0 ? 64 : 65; break;
            case WM_MOUSEHWHEEL: b = wheel > 0 ? 67 : 66; break;
            case WM_MOUSEMOVE:
            {
                if (cx == _lastMouseX && cy == _lastMouseY)
                    return;
                const bool any = w & (MK_LBUTTON | MK_MBUTTON | MK_RBUTTON);
                if (modes.mouseTracking == 1003 || (modes.mouseTracking == 1002 && any))
                    b = 32 + ((w & MK_LBUTTON) ? 0 : (w & MK_MBUTTON) ? 1 : (w & MK_RBUTTON) ? 2 : 3);
                break;
            }
            default: break;
            }
            _lastMouseX = cx, _lastMouseY = cy;
            if (b < 0)
                return;
            if (w & MK_SHIFT)
                b += 4;
            if (Down(VK_MENU))
                b += 8;
            if (w & MK_CONTROL)
                b += 16;
            if (modes.mouseSgr)
                s.server.PushText(L"\x1b[<" + std::to_wstring(b) + L";" + std::to_wstring(cx + 1) + L";" +
                                  std::to_wstring(cy + 1) + (release ? L"m" : L"M"));
            else
            {
                std::wstring seq = L"\x1b[M";
                seq.push_back(static_cast<wchar_t>(32 + (release ? 3 : b)));
                seq.push_back(static_cast<wchar_t>(std::min(32 + cx + 1, 255)));
                seq.push_back(static_cast<wchar_t>(std::min(32 + cy + 1, 255)));
                s.server.PushText(seq);
            }
            return;
        }

        if (msg == WM_MOUSEWHEEL)
        {
            s.term.ScrollView(wheel / WHEEL_DELTA * 3);
            if (_selecting)
                ExtendSelection(s, PointerInClient());
            SetEvent(_wake);
        }
        else if (msg == WM_RBUTTONDOWN)
            Paste(s);
    }

    // ---- frame: the bar replaces the classic title bar
    LRESULT HitTestFrame(HWND h, LPARAM l)
    {
        POINT pt{ GET_X_LPARAM(l), GET_Y_LPARAM(l) };
        ScreenToClient(h, &pt);
        RECT rc;
        GetClientRect(h, &rc);
        const int frameY = GetSystemMetricsForDpi(SM_CYFRAME, _dpi) + GetSystemMetricsForDpi(SM_CXPADDEDBORDER, _dpi);
        int tab = -1;
        const Hit hit = ChromeHit(pt.x, pt.y, tab);
        if (!IsZoomed(h) && pt.y >= 0 && pt.y < frameY && hit != Hit::Close && hit != Hit::Max && hit != Hit::Min)
            return HTTOP;  // the top border we took over still resizes
        switch (hit)
        {
        case Hit::Min: return HTMINBUTTON;
        case Hit::Max: return HTMAXBUTTON;  // Windows 11 shows Snap Layouts on hover
        case Hit::Close: return HTCLOSE;
        case Hit::Caption: return HTCAPTION;
        default: return HTCLIENT;
        }
    }

    static Hit FromNcHit(WPARAM ht)
    {
        switch (ht)
        {
        case HTMINBUTTON: return Hit::Min;
        case HTMAXBUTTON: return Hit::Max;
        case HTCLOSE: return Hit::Close;
        default: return Hit::None;
        }
    }

    void SetPressed(Hit hit)
    {
        std::lock_guard c(_chromeLock);
        if (_chrome.pressed != hit)
        {
            _chrome.pressed = hit;
            _chromeDirty = true;
            SetEvent(_wake);
        }
    }

    LRESULT Proc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        if (m == WM_KEYDOWN || m == WM_SYSKEYDOWN || m == WM_CHAR)
            _lastInput = GetTickCount64();  // the cursor holds still while typing
        if (LRESULT r; _asking && _hwnd && AskInput(m, w, l, r))
            return r;
        if (LRESULT r; !_asking && !_notices.empty() && _hwnd && NoticeInput(m, w, l, r))
            return r;
        if (LRESULT r; _menuOpen && _hwnd && MenuInput(m, w, l, r))
            return r;
        if (LRESULT r; _panesOpen && _hwnd && PanesInput(m, w, l, r))
            return r;
        if (LRESULT r; _hwnd && PaneAskInput(m, w, l, r))
            return r;
        if (_menuEatUp && (m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_MBUTTONUP || m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN))
        {
            _menuEatUp = false;  // the click that closed the menu ends here
            if (m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_MBUTTONUP)
                return 0;
        }
        switch (m)
        {
        case WM_NCCALCSIZE:
            if (w)
            {
                // keep the side / bottom frame, drop the classic caption
                auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(l);
                const int top = p->rgrc[0].top;
                const LRESULT r = DefWindowProcW(h, m, w, l);
                p->rgrc[0].top = top;
                if (IsZoomed(h))  // a maximized window hangs over the screen edge by the frame size
                    p->rgrc[0].top += GetSystemMetricsForDpi(SM_CYFRAME, _dpi) +
                                      GetSystemMetricsForDpi(SM_CXPADDEDBORDER, _dpi);
                return r;
            }
            break;
        case WM_NCHITTEST:
        {
            const LRESULT def = DefWindowProcW(h, m, w, l);
            if (def != HTCLIENT)
                return def;  // side and bottom borders
            return HitTestFrame(h, l);
        }
        case WM_NCMOUSEMOVE:
        {
            const Hit hit = FromNcHit(w);
            SetHover(hit == Hit::None ? Hit::Caption : hit, -1);
            TRACKMOUSEEVENT t{ sizeof(t), TME_LEAVE | TME_NONCLIENT, h, 0 };
            TrackMouseEvent(&t);
            break;
        }
        case WM_NCMOUSELEAVE:
        case WM_MOUSELEAVE:
            SetHover(Hit::None, -1);
            SetPressed(Hit::None);
            if (Session* a = Active(); a && a->page && a->page->Mouse(WM_MOUSELEAVE, -1, -1))
                BuildPage(*a);
            return 0;
        case WM_NCLBUTTONDOWN:
        case WM_NCLBUTTONDBLCLK:
            if (FromNcHit(w) != Hit::None)
            {
                SetPressed(FromNcHit(w));
                return 0;  // our buttons: no classic button drawing
            }
            break;
        case WM_NCLBUTTONUP:
        {
            const Hit hit = FromNcHit(w);
            Hit pressed;
            {
                std::lock_guard c(_chromeLock);
                pressed = _chrome.pressed;
            }
            SetPressed(Hit::None);
            if (hit != Hit::None && hit == pressed)
            {
                if (hit == Hit::Min)
                    ShowWindow(h, SW_MINIMIZE);
                else if (hit == Hit::Max)
                    ShowWindow(h, IsZoomed(h) ? SW_RESTORE : SW_MAXIMIZE);
                else
                    PostMessageW(h, WM_CLOSE, 0, 0);
                return 0;
            }
            break;
        }
        case WM_MOVING:
            if (_movingByTab)
                MovingHover();
            break;
        case WM_NCACTIVATE:
            // Windows flattens its material without the focus: keep it as if active
            if (!w && (_material == MATERIAL_ACRYLIC || _material == MATERIAL_MICA))
                return DefWindowProcW(h, m, TRUE, l);
            break;
        case WM_CAPTURECHANGED:
            if (_drag.armed && reinterpret_cast<HWND>(l) != h)
                EndDrag();
            if (_selecting && reinterpret_cast<HWND>(l) != h)
                EndSelecting();  // what is selected stays
            break;
        case WM_APP_LOST:
            if (GetEnvironmentVariableW(L"FASTTERM_TEST", nullptr, 0))
            {
                if (w == 0)
                    _simulateLost = true;
                return _recoveries;
            }
            break;
        case WM_CLOSE:
            if (!ConfirmClose())
                return 0;
            break;
        case WM_DESTROY:
            Destroyed();
            return 0;
        case WM_ACTIVATE:
        {
            std::lock_guard c(_chromeLock);
            _chrome.focused = LOWORD(w) != WA_INACTIVE;
            _chromeDirty = true;
            SetEvent(_wake);
            break;
        }
        case WM_SIZE:
        {
            if (_folding)
                return 0;  // only what is seen changes, not the terminal
            {
                std::lock_guard c(_chromeLock);
                LayoutChrome(_chrome, LOWORD(l), _dpi / 96.0f);
                _chrome.maximized = w == SIZE_MAXIMIZED;
                _chromeDirty = true;
            }
            FitGrid(LOWORD(l), HIWORD(l));
            BuildAsk();
            BuildNotice();
            if (Session* a = Active(); a && a->page && HIWORD(l))
                BuildPage(*a);
            return 0;
        }
        case WM_DPICHANGED:
        {
            const UINT oldDpi = _dpi;
            _dpi = HIWORD(w);
            _startFontPx = MulDiv(_startFontPx, _dpi, oldDpi);
            {
                std::lock_guard lock(_sessLock);
                for (auto& s : _sessions)
                {
                    s->basePx = std::max(1, MulDiv(s->basePx, _dpi, oldDpi));
                    s->SetFont(s->font, std::max(1, MulDiv(s->fontPx, _dpi, oldDpi)));
                }
            }
            const RECT* r = reinterpret_cast<RECT*>(l);
            if (_folding)
                _fullClient = { 0, 0, MulDiv(_fullClient.right, _dpi, oldDpi), MulDiv(_fullClient.bottom, _dpi, oldDpi) };
            else
                SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            TabsChanged();
            return 0;
        }
        case WM_TIMER:
            if (w == TIMER_PANES)
            {
                // the dropdown's minimaps follow what the panes show (a pane closed, a program writing)
                if (!_panesOpen)
                    KillTimer(h, TIMER_PANES);
                else
                {
                    TakeThumbnails();
                    BuildPanes();
                }
                return 0;
            }
            if (w == TIMER_SELECT)
            {
                SelectScroll();
                return 0;
            }
            if (w == TIMER_RAISE)
            {
                POINT p;
                GetCursorPos(&p);
                if (abs(p.x - _rest.x) > STILL || abs(p.y - _rest.y) > STILL)
                {
                    _rest = p;
                    _restAt = GetTickCount64();
                    _raised = false;
                }
                else if (_movingByTab && !_raised && GetTickCount64() - _restAt >= RAISE_MS)
                {
                    _raised = true;
                    if (RaiseUnder())
                        MovingHover();
                }
                return 0;
            }
            if (w == TIMER_SETTINGS)
            {
                if (_settingsDirty)
                {
                    _settingsDirty = false;
                    _settings.Save();
                }
                else if (_settings.ReloadIfChanged())  // edited by hand
                    for (App* a : s_apps)
                        a->ApplySettings();
                return 0;
            }
            break;
        case WM_APP_MOVED:
            AskRehover();
            return 0;
        case WM_APP_TITLE:
            TabsChanged();
            return 0;
        case WM_APP_CLIP:
        {
            std::wstring text;
            for (App* a : s_apps)
                for (Session* other : a->AllSessions())
                    if (other->term.TakeClipboard(text) && _settings.programClipboard)
                        SetClipboardText(text);
            return 0;
        }
        case WM_APP_GONE:
            for (App* a : std::vector<App*>(s_apps))  // it may have moved to another window meanwhile
                a->ProgramsGone(static_cast<uint64_t>(l));
            return 0;
        case WM_APP_REQUEST:
            for (App* a : std::vector<App*>(s_apps))
                a->ProgramRequest(static_cast<uint64_t>(l));
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT)
            {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(h, &pt);
                Session* a = Active();
                const SepHit sep = _sepDragging ? _sepDrag : SepAt(pt.x, pt.y);
                if (sep.i >= 0)  // between panes: they can be made bigger or smaller
                    SetCursor(LoadCursorW(nullptr, sep.vertical ? IDC_SIZEWE : IDC_SIZENS));
                else
                    SetCursor(LoadCursorW(nullptr, pt.y >= BarH() && !(a && a->page) ? IDC_IBEAM : IDC_ARROW));
                return TRUE;
            }
            break;
        default:
            break;
        }

        // the keys go to the pane with the focus; the mouse to the pane under it (PaneMouse)
        Session* s = Focused();
        if (!s)
            return DefWindowProcW(h, m, w, l);
        switch (m)
        {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (Down(VK_MENU) && !Down(VK_CONTROL) && !Down(VK_SHIFT) && (w == VK_LEFT || w == VK_RIGHT || w == VK_UP || w == VK_DOWN))
            {
                // Alt + arrows: to the pane on that side (only in a tab with panes)
                if (FocusDir(w == VK_LEFT ? -1 : w == VK_RIGHT ? 1 : 0, w == VK_UP ? -1 : w == VK_DOWN ? 1 : 0))
                {
                    _selKeyDown = w;
                    return 0;
                }
            }
            if (Down(VK_CONTROL) && !Down(VK_MENU))
            {
                // font zoom: Ctrl + / Ctrl - / Ctrl 0 (main row or numeric keypad)
                if (w == VK_OEM_PLUS || w == VK_ADD)
                    return Zoom(1), 0;
                if (w == VK_OEM_MINUS || w == VK_SUBTRACT)
                    return Zoom(-1), 0;
                if (w == '0' || w == VK_NUMPAD0)
                    return Zoom(0), 0;
                // tabs: Ctrl+Shift+T new, Ctrl+Shift+W close, Ctrl+(Shift+)Tab switch
                if (Down(VK_SHIFT) && w == 'T')
                {
                    OpenDefault();
                    _swallowChar = 0x14;
                    return 0;
                }
                if (Down(VK_SHIFT) && w >= '1' && w <= '9')
                    return OpenNumber(static_cast<int>(w - '0')), 0;
                if (Down(VK_SHIFT) && w == 'N')
                {
                    _swallowChar = 0x0E;
                    if (App* n = NewWindow())
                    {
                        n->OpenDefault();
                        ShowWindow(n->_hwnd, SW_SHOWNORMAL);
                        if (!n->SessionCount())
                            DestroyWindow(n->_hwnd);
                    }
                    return 0;
                }
                if (w == VK_OEM_COMMA)
                    return OpenSettings(), 0;
                if (Down(VK_SHIFT) && w == 'W')
                {
                    ClosePane(s);  // with panes, only the one with the focus
                    _swallowChar = 0x17;
                    return 0;
                }
                if (w == VK_TAB)
                {
                    const int n = SessionCount();
                    int cur;
                    {
                        std::lock_guard lock(_sessLock);
                        cur = _active;
                    }
                    SelectTab((cur + (Down(VK_SHIFT) ? n - 1 : 1)) % n);
                    return 0;
                }
            }
            if (s->ended && w == VK_RETURN)
                return ClosePane(s), 0;
            if (s->page)
            {
                if (s->page->Key(w, Down(VK_CONTROL) && !Down(VK_MENU), Down(VK_SHIFT)))
                    BuildPage(*s);
                break;
            }
            if (w == 'C' && Down(VK_CONTROL) && !Down(VK_MENU) && HasSelection())
            {
                CopySelection(*s);  // Ctrl+C / Ctrl+Shift+C with a selection: copy, no signal
                _swallowChar = 0x03;
                return 0;
            }
            if (w == VK_ESCAPE && HasSelection())
            {
                ClearSelection();
                _swallowChar = 0x1B;
                return 0;
            }
            if (KeySelect(*s, w))
            {
                _selKeyDown = w;  // its release is not for the program either
                return 0;
            }
            if (w != VK_SHIFT && w != VK_CONTROL && w != VK_MENU)
                ClearSelection();
            if ((w == 'C' || w == VK_CANCEL) && Down(VK_CONTROL) && !Down(VK_SHIFT) && !Down(VK_MENU) &&
                (s->server.InputMode() & ENABLE_PROCESSED_INPUT))
            {
                // a signal, not a character (Ctrl+Break arrives as VK_CANCEL)
                s->server.SendCtrl(w == VK_CANCEL ? CTRL_BREAK_EVENT : CTRL_C_EVENT);
                _swallowChar = 0x03;
                s->term.ResetView();
                return 0;
            }
            // Ctrl+V pastes text for programs that cannot see our clipboard (VT: ssh, docker, tmux) and in
            // the line editor. Without text, or for classic programs (PSReadLine), they get the key.
            if (w == 'V' && Down(VK_CONTROL) && !Down(VK_MENU) &&
                (Down(VK_SHIFT) || (IsClipboardFormatAvailable(CF_UNICODETEXT) &&
                                    (s->server.InputMode() & (ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_LINE_INPUT)))))
            {
                Paste(*s);
                _swallowChar = 0x16;
                return 0;
            }
            if (SpecialKey(*s, w, l, true))
                return 0;
            break;  // TranslateMessage makes the WM_CHAR
        case WM_KEYUP:
        case WM_SYSKEYUP:
            if (_selKeyDown && w == _selKeyDown)
            {
                _selKeyDown = 0;
                break;
            }
            if (!s->page)
                SpecialKey(*s, w, l, false);
            break;
        case WM_CHAR:
            if (_swallowChar && static_cast<wchar_t>(w) == _swallowChar)
            {
                _swallowChar = 0;
                return 0;
            }
            _swallowChar = 0;
            if (s->page)
            {
                if (s->page->Char(static_cast<wchar_t>(w)))
                    BuildPage(*s);
                return 0;
            }
            Char(*s, static_cast<wchar_t>(w), l, false);
            return 0;
        case WM_SYSCHAR:
            if (s->page)
                break;
            Char(*s, static_cast<wchar_t>(w), l, true);
            return 0;
        case WM_MOUSEMOVE:
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
            PaneMouse(s, m, w, l);
            return 0;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            if (s->term.Modes().focusEvents && (s->server.InputMode() & ENABLE_VIRTUAL_TERMINAL_INPUT))
                s->server.PushText(m == WM_SETFOCUS ? L"\x1b[I" : L"\x1b[O");
            return 0;
        default:
            break;
        }
        return DefWindowProcW(h, m, w, l);
    }

    std::mutex _sessLock;  // sessions vector + _active (the render thread reads them)
    std::vector<std::unique_ptr<Session>> _sessions;
    int _active = 0;
    static inline std::vector<App*> s_apps;  // open windows
    static inline HINSTANCE s_inst = nullptr;
    static inline std::wstring _defaultCmd;
    Hit _pressHit = Hit::None;  // where the left button went down
    int _pressTab = -1;
    bool _movingByTab = false;
    App* _dock = nullptr;      // whose bar it is over
    int _dragGrabX = 0, _dragGrabY = 0;  // pointer inside the tab
    bool _endMove = false;
    bool _faded = false;
    bool _asking = false;  // the question about closing is open
    int _askFocus = 1, _askHover = -1, _askPress = -1;
    RECT _askBtn[2]{};
    struct AskRow
    {
        uint64_t id;
        RECT rc, close;
    };
    std::vector<AskRow> _askRows;
    RECT _askList{}, _askBar{}, _askHandle{};
    int _askScroll = 0, _askMax = 0, _askRowH = 34, _askThumb = -1;  // thumb: where it is held, -1 = not
    static inline int s_exitCode = 0;
    WPARAM _selKeyDown = 0;  // a key that moved the selection: its release is swallowed too
    // panes: the dropdown of the chevron, the separator being dragged, where a click started
    bool _panesOpen = false, _panesX = false;
    int _panesHot = -1;
    RECT _panesCard{};
    struct PaneTile
    {
        uint64_t id;
        RECT rc, cross;
    };
    std::vector<PaneTile> _panesTiles;
    RECT _panesMap{};
    struct PaneDrag
    {
        uint64_t id = 0;
        POINT start{}, at{};
        bool moved = false, out = false;  // out: over no part of the dropdown (it would leave the group)
        bool hasPick = false;             // over the map: where it would go
        Session* nextTo = nullptr;
        bool newColumn = false, after = false;
    } _pdrag;
    bool _pdragging = false;
    std::unordered_map<uint64_t, std::shared_ptr<const Picture>> _panesThumbs;  // pane id -> what it showed when opened
    SepHit _sepDrag;
    bool _sepDragging = false;
    uint64_t _mousePane = 0;  // the pane a button went down in: it keeps the mouse until released
    bool _focusClick = false;  // a click is giving a pane the focus: swallowed until its release
    bool _joining = false;     // a dragged tab waits over this window: its overlay shows the ring or the place
    TabGhost _ghost;           // the only tab, pulled loose over its window
    std::atomic<ULONGLONG> _lastInput{ 0 };  // last key (the render thread keeps the cursor still after it)
    std::vector<Notice> _notices;  // the first one is on screen
    RECT _noticeBtn{};
    bool _noticeHot = false, _noticePress = false;
    bool _menuOpen = false, _menuEatUp = false;
    int _menuW = 0;  // 0: the usual width
    std::vector<MenuItem> _menuItems;
    std::vector<RECT> _menuRows;  // as if not scrolled
    POINT _menuAt{};
    RECT _menuCard{}, _menuList{};
    int _menuHot = -1, _menuPress = -1, _menuScroll = 0, _menuMax = 0;
    POINT _rest{};  // where the pointer stopped, while Windows moves the window
    ULONGLONG _restAt = 0;
    bool _raised = false;
    static constexpr UINT_PTR TIMER_RAISE = 77, TIMER_SELECT = 78, TIMER_PANES = 79;
    static constexpr ULONGLONG RAISE_MS = 1000;
    static constexpr int STILL = 4;  // pixels: a trembling hand is not moving
    std::atomic<bool> _folding{ false };  // the window is smaller than its contents (FloatTab)
    RECT _fullClient{};
    float _unfold = 0;                    // 0 = only the tab, 1 = the whole window
    std::wstring _adapter;
    std::atomic<bool> _wantAlpha{ false };
    int _material = MATERIAL_OPAQUE;
    std::atomic<bool> _simulateLost{ false };
    std::atomic<int> _recoveries{ 0 };

    std::mutex _chromeLock;
    ChromeState _chrome;
    std::vector<UiDraw> _page;  // settings page as last built
    std::atomic<bool> _chromeDirty{ true };

    Renderer _renderer;
    HWND _hwnd = nullptr;
    UINT _dpi = 96;
    HANDLE _wake = nullptr, _ready = nullptr, _renderThread = nullptr;
    std::atomic<bool> _running{ true };
    std::atomic<int> _pendingW{ 0 }, _pendingH{ 0 };
    bool _renderOk = false;
    int _startFontPx = 16;  // new tabs and Ctrl+0
    static inline std::atomic<int> _closing{ 0 };  // sessions ending in the background
    int _shownActive = -1;
    int _holeNext = -1;      // next TabsChanged: the place of this tab closes with an animation
    bool _fillSlot = false;  // next TabsChanged: the active tab takes the open place
    size_t _shownCount = 0;
    std::wstring _font;
    static inline Settings _settings;
    static inline bool _settingsDirty = false;
    static inline std::wstring _argFont;  // --font / --size
    static inline int _argFontPt = 0;
    int _lastMouseX = -1, _lastMouseY = -1;
    wchar_t _swallowChar = 0;  // WM_CHAR that TranslateMessage still makes for a key we handled
    std::mutex _selLock;
    Sel _sel, _selAnchor;
    std::atomic<bool> _selDirty{ false };
    bool _selecting = false, _selMoved = false;
    FILE* _statsFile = nullptr;
    long long _statsT0 = 0, _stSnapTicks = 0, _stDrawTicks = 0;
    int _stFrames = 0;
    long long _stRows = 0, _stCells = 0;  // grid rows redone (glyphs + upload), and ms of each part of drawing, per second
    double _stGlyphMs = 0, _stUploadMs = 0, _stPresentMs = 0;
    std::atomic<unsigned long long> _stWrites{ 0 }, _stBytes{ 0 };
    std::atomic<long long> _stParseTicks{ 0 };
};

// ---- Session (needs App)
void Session::Output(const char* data, size_t len)
{
    term.lfReturns.store(!(server.OutputMode() & DISABLE_NEWLINE_AUTO_RETURN), std::memory_order_relaxed);
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    term.Write(data, len);
    QueryPerformanceCounter(&b);
    _app.load()->CountOutput(len, b.QuadPart - a.QuadPart);
    if (term.clipboardChanged.exchange(false))
        PostMessageW(_app.load()->Hwnd(), WM_APP_CLIP, 0, 0);
    if (term.titleChanged.exchange(false))
        PostMessageW(_app.load()->Hwnd(), WM_APP_TITLE, 0, 0);
    if (term.requestChanged.exchange(false))
        PostMessageW(_app.load()->Hwnd(), WM_APP_REQUEST, 0, static_cast<LPARAM>(id));
    const auto replies = term.TakeReplies();
    if (!replies.empty())
        server.PushText(Widen(replies));
    _app.load()->Wake();
}

void Session::SetTitle(const std::wstring& t)
{
    term.SetTitle(t);
    PostMessageW(_app.load()->Hwnd(), WM_APP_TITLE, 0, 0);
}

void Session::SetCursor(int x, int y)
{
    term.SetCursor(x, y);
    _app.load()->Wake();
}

HWND Session::Window() { return _app.load()->Hwnd(); }

void Session::PixelInfo()
{
    const App* a = _app.load();
    const int dpi = a && a->Dpi() > 0 ? a->Dpi() : 96;
    term.SetPixelInfo(cellW, cellH, font, std::round(fontPx * 72.0 * 10 / dpi) / 10);
}

void Session::ClientsGone() { PostMessageW(_app.load()->Hwnd(), WM_APP_GONE, 0, static_cast<LPARAM>(id)); }

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::wstring font, profile;  // empty / 0: as the settings say
    int fontPt = 0, cols = 0, rows = 0;
    bool onlySettings = false;
    int i = 1;
    for (; i < argc; ++i)
    {
        const std::wstring a = argv[i];
        if (a == L"--font" && i + 1 < argc)
            font = argv[++i];
        else if ((a == L"-p" || a == L"--profile") && i + 1 < argc)
            profile = argv[++i];
        else if (a == L"--settings")
            onlySettings = true;
        else if (a == L"--size" && i + 1 < argc)
            fontPt = std::max(1, _wtoi(argv[++i]));
        else if (a == L"--cols" && i + 1 < argc)
            cols = std::max(10, _wtoi(argv[++i]));
        else if (a == L"--rows" && i + 1 < argc)
            rows = std::max(3, _wtoi(argv[++i]));
        else
            break;
    }
    std::wstring cmd;
    for (; i < argc; ++i)
    {
        std::wstring a = argv[i];
        if (!cmd.empty())
            cmd += L' ';
        cmd += a.find_first_of(L" \t\"") != std::wstring::npos ? L"\"" + a + L"\"" : a;
    }
    LocalFree(argv);
    // what programs check to use 24-bit color and Unicode; nothing inherited from another terminal
    SetEnvironmentVariableW(L"TERM", L"xterm-256color");
    SetEnvironmentVariableW(L"COLORTERM", L"truecolor");
    SetEnvironmentVariableW(L"TERM_PROGRAM", L"FastTerm");
    SetEnvironmentVariableW(L"WT_SESSION", nullptr);
    SetEnvironmentVariableW(L"WT_PROFILE_ID", nullptr);
    return App::Main(inst, cols, rows, cmd, profile, font, fontPt, onlySettings);
}
