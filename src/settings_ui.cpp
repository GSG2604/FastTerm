#include "settings_ui.h"

#include <commdlg.h>
#include <shellapi.h>

#include <algorithm>
#include <cmath>

#include "unicode.h"

#pragma comment(lib, "comdlg32.lib")

namespace
{
    constexpr uint32_t BG = SettingsPage::PAGE_BG, NAV_BG = SettingsPage::NAV_BG, CARD = 0x2A2A2A, LINE = 0x383838, TEXT = 0xFFFFFF, DIM = 0xA6A6A6,
                       ACCENT = 0xFF9D2E, FIELD = 0x1F1F1F;

    RECT R(int l, int t, int r, int b) { return RECT{ l, t, r, b }; }
    bool In(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }
}

bool SettingsPage::Hot(const RECT& r) const { return In(r, _mx, _my); }
bool SettingsPage::Clicked(const RECT& r)
{
    if (!_click || !Hot(r))
        return false;
    _click = false;
    return true;
}

void SettingsPage::Fill(RECT r, uint32_t color, float radius, float alpha)
{
    UiDraw d;
    d.kind = UiDraw::Fill;
    d.rc = r;
    d.color = color;
    d.radius = radius;
    d.alpha = alpha;
    _out.push_back(std::move(d));
}
void SettingsPage::Stroke(RECT r, uint32_t color, float radius, float alpha)
{
    UiDraw d;
    d.kind = UiDraw::Stroke;
    d.rc = r;
    d.color = color;
    d.radius = radius;
    d.alpha = alpha;
    _out.push_back(std::move(d));
}
void SettingsPage::Text(RECT r, const std::wstring& t, float size, uint32_t color, int align, bool bold)
{
    UiDraw d;
    d.kind = UiDraw::Text;
    d.rc = r;
    d.text = t;
    d.size = size * _scale;
    d.color = color;
    d.align = align;
    d.bold = bold;
    _out.push_back(std::move(d));
}
void SettingsPage::Glyph(RECT r, const wchar_t* g, float size, uint32_t color)
{
    UiDraw d;
    d.kind = UiDraw::Glyph;
    d.rc = r;
    d.text = g;
    d.size = size * _scale;
    d.color = color;
    d.align = 1;
    _out.push_back(std::move(d));
}
void SettingsPage::Image(RECT r, const Icon& icon)
{
    UiDraw d;
    d.kind = UiDraw::Image;
    d.rc = r;
    d.image = icon;
    _out.push_back(std::move(d));
}

// ---------------------------------------------------------------- page
std::vector<UiDraw> SettingsPage::Build(int width, int top, int height, float scale)
{
    _out.clear();
    _scale = scale;
    _w = width;
    _top = top;
    _h = height;
    _fieldOrder.clear();
    _defer = nullptr;
    _prev = {};
    _sliders.clear();
    if (_fonts.empty())
        _fonts = MonospaceFonts();

    const int navW = NavWidth(width, scale);
    // the content with its top left corner rounded, where it meets the navigation and the tab bar
    const int round = S(8);
    Fill(R(0, top, width, height), NAV_BG);
    Fill(R(navW, top, width, height), BG, float(round));
    Fill(R(navW + round, top, width, height), BG);
    Fill(R(navW, top + round, width, height), BG);

    // content first (the click belongs to what is on top, and nothing overlaps)
    const int margin = S(28);
    _x = navW + margin;
    _cw = std::max(S(200), std::min(S(820), width - navW - 2 * margin));
    _y = top + S(20) - _scroll;
    const int start = _y;
    UiDraw clip;
    clip.kind = UiDraw::Clip;
    clip.rc = R(navW, top, width, height);
    _out.push_back(clip);
    const bool clickInContent = _click && In(clip.rc, _mx, _my);
    const bool keep = _click;
    if (!clickInContent)
        _click = false;
    if (!_set.error.empty())
    {
        const RECT r = R(_x, _y, _x + _cw, _y + S(64));
        Fill(r, 0x4A1E1E, 6 * scale);
        Text(R(r.left + S(16), r.top, r.right - S(16), r.top + S(36)), L"settings.json tiene un error: " + _set.error, 14, TEXT, 0, true);
        Text(R(r.left + S(16), r.top + S(30), r.right - S(16), r.bottom - S(4)),
             L"Sigue en uso lo último que se leyó bien. Hasta corregirlo no se guarda nada desde aquí.", 12, 0xE0C0C0);
        _y += S(76);
    }
    if (_section == L"general")
        General();
    else if (_section == L"defaults")
        Defaults();
    else
    {
        size_t i = 0;
        while (i < _set.profiles.size() && L"p:" + _set.profiles[i].id != _section)
            ++i;
        if (i < _set.profiles.size())
            ProfileSection(i);
        else
        {
            _section = L"general";
            General();
        }
    }
    _contentH = _y - start + S(40);
    if (clickInContent && _click)  // nothing took it: leave the text field
        _focus.clear();
    UiDraw un;
    un.kind = UiDraw::Unclip;
    _out.push_back(un);

    // scroll bar
    const int view = height - top;
    if (_contentH > view)
    {
        const int barH = std::max(S(30), view * view / _contentH);
        const int barY = top + (view - barH) * _scroll / std::max(1, _contentH - view);
        Fill(R(width - S(8), barY, width - S(4), barY + barH), 0x808080, 2 * scale, 0.6f);
    }

    // navigation
    _click = keep && !clickInContent;
    Fill(R(0, top, navW, height), NAV_BG);
    const int footer = S(48);
    UiDraw nclip;
    nclip.kind = UiDraw::Clip;
    nclip.rc = R(0, top, navW, height - footer);
    _out.push_back(nclip);
    const bool navClick = _click;
    if (!In(nclip.rc, _mx, _my))
        _click = false;
    int y = top + S(12) - _navScroll;
    const int navStart = y;
    auto go = [&](const std::wstring& key) {
        _section = key;
        _scroll = 0;
        _focus.clear();
        _confirmDelete = false;
        _defer = [] {};
    };
    if (NavItem(L"general", L"General", L"\xE713", nullptr, y))
        go(L"general");
    if (NavItem(L"defaults", L"Valores por defecto", L"\xE790", nullptr, y))
        go(L"defaults");
    y += S(10);
    Text(R(S(20), y, navW, y + S(26)), L"Perfiles", 12, DIM, 0, true);
    y += S(28);
    for (const auto& p : _set.profiles)
        if (!p.missing && NavItem(L"p:" + p.id, p.name, L"\xE756", ProfileIcon(p, 32), y, p.hidden))
            go(L"p:" + p.id);
    if (NavItem(L"+", L"Nuevo perfil", L"\xE710", nullptr, y))
        _defer = [this] {
            Profile p;
            p.id = _set.NewId();
            p.name = L"Perfil nuevo";
            p.command = L"%SystemRoot%\\System32\\cmd.exe";
            p.dir = L"%USERPROFILE%";
            _set.profiles.push_back(p);
            ShowProfile(p.id);
            Edited();
        };
    _navH = y - navStart + S(8);
    _out.push_back(un);
    if (navClick && _my >= height - footer)
        _click = true;
    const RECT open = R(S(12), height - footer + S(6), navW - S(12), height - S(8));
    if (Button(open, L"Abrir settings.json"))
        _defer = [this] { ShellExecuteW(_hwnd, L"open", L"notepad.exe", (L"\"" + _set.Path() + L"\"").c_str(), nullptr, SW_SHOW); };
    _click = false;
    return std::move(_out);
}

bool SettingsPage::NavItem(const std::wstring& key, const std::wstring& label, const wchar_t* glyph, const Icon& icon, int& y, bool dim)
{
    const int navW = std::min(S(250), _w / 3);
    const RECT r = R(S(8), y, navW - S(8), y + S(36));
    y += S(38);
    const bool on = _section == key;
    if (on || Hot(r))
        Fill(r, 0xFFFFFF, 5 * _scale, on ? 0.09f : 0.05f);
    if (on)
        Fill(R(r.left, r.top + S(10), r.left + S(3), r.bottom - S(10)), ACCENT, 1.5f * _scale);
    const RECT ir = R(r.left + S(12), r.top + S(10), r.left + S(28), r.top + S(26));
    if (icon)
        Image(ir, icon);
    else
        Glyph(ir, glyph, 15, TEXT);
    Text(R(r.left + S(40), r.top, r.right - S(8), r.bottom), label, 14, dim ? DIM : TEXT);
    return Clicked(r);
}

void SettingsPage::Heading(const std::wstring& t)
{
    Text(R(_x, _y, _x + _cw, _y + S(40)), t, 24, TEXT, 0, true);
    _y += S(52);
}

RECT SettingsPage::Row(const std::wstring& title, const std::wstring& help, int controlW, bool* reset)
{
    const RECT r = R(_x, _y, _x + _cw, _y + S(64));
    _y += S(70);
    Fill(r, CARD, 6 * _scale);
    Stroke(r, LINE, 6 * _scale);
    const RECT c = R(r.right - S(16) - controlW, r.top + S(15), r.right - S(16), r.bottom - S(15));
    int textR = c.left - S(16);
    if (reset)
    {
        const RECT u = R(c.left - S(38), c.top + S(2), c.left - S(8), c.bottom - S(2));
        textR = u.left - S(8);
        if (*reset)
        {
            if (Hot(u))
                Fill(u, 0xFFFFFF, 4 * _scale, 0.08f);
            Glyph(u, L"\xE7A7", 13, ACCENT);  // undo: back to the default
            *reset = Clicked(u);
        }
    }
    Text(R(r.left + S(16), r.top + S(8), textR, r.top + S(36)), title, 14, TEXT);
    Text(R(r.left + S(16), r.top + S(32), textR, r.bottom - S(6)), help, 12, DIM);
    return c;
}

bool SettingsPage::Toggle(const std::wstring& title, const std::wstring& help, bool value)
{
    const RECT c = Row(title, help, S(44));
    const RECT t = R(c.right - S(42), c.top + S(6), c.right, c.top + S(28));
    Fill(t, value ? ACCENT : FIELD, 11 * _scale);
    if (!value)
        Stroke(t, 0x909090, 11 * _scale);
    const int k = S(14), y = (t.top + t.bottom - k) / 2, x = value ? t.right - k - S(4) : t.left + S(4);
    Fill(R(x, y, x + k, y + k), value ? 0x1B1B1B : 0xC0C0C0, k / 2.0f);
    return Clicked(R(c.left, c.top, c.right, c.bottom));
}

int SettingsPage::Stepper(const std::wstring& title, const std::wstring& help, int value, int lo, int hi, int step, bool* reset)
{
    const RECT c = Row(title, help, S(150), reset);
    const int b = S(36);
    const RECT minus = R(c.left, c.top, c.left + b, c.bottom), plus = R(c.right - b, c.top, c.right, c.bottom);
    Fill(c, FIELD, 4 * _scale);
    Stroke(c, 0x4A4A4A, 4 * _scale);
    for (const auto& r : { minus, plus })
        if (Hot(r))
            Fill(r, 0xFFFFFF, 4 * _scale, 0.08f);
    Glyph(minus, L"\xE738", 11, value > lo ? TEXT : 0x606060);
    Glyph(plus, L"\xE710", 11, value < hi ? TEXT : 0x606060);
    Text(R(minus.right, c.top, plus.left, c.bottom), std::to_wstring(value), 14, TEXT, 1);
    if (Clicked(minus))
        return std::max(lo, value - step);
    if (Clicked(plus))
        return std::min(hi, value + step);
    return value;
}

int SettingsPage::SliderBox::At(int x) const
{
    const double t = std::clamp(double(x - x0) / std::max(1, x1 - x0), 0.0, 1.0);
    const double v = log ? lo * std::pow(double(hi) / lo, t) : lo + (hi - lo) * t;
    if (snap >= 0)
    {
        // a few pixels around the special value
        const double ts = log ? std::log(double(snap) / lo) / std::log(double(hi) / lo) : double(snap - lo) / (hi - lo);
        if (std::fabs(t - ts) * (x1 - x0) < 6)
            return snap;
    }
    return std::clamp(static_cast<int>(std::lround(v / step)) * step, lo, hi);
}

const SettingsPage::SliderBox* SettingsPage::FindSlider(const std::wstring& id) const
{
    for (const auto& b : _sliders)
        if (b.id == id)
            return &b;
    return nullptr;
}

bool SettingsPage::SlideTo(const std::wstring& id, int x)
{
    const SliderBox* b = FindSlider(id);
    if (!b)
        return false;
    const int v = b->At(x);
    if (v != b->value)
    {
        const auto set = b->set;  // building again replaces the list
        set(v);
    }
    return true;
}

void SettingsPage::Slider(const std::wstring& id, const std::wstring& title, const std::wstring& help, int value, int lo, int hi,
                          int step, const std::wstring& unit, std::function<void(int)> set, bool log, int snap)
{
    const RECT c = Row(title, help, S(300));
    const int label = S(56);
    SliderBox b;
    b.id = id;
    b.x0 = c.left + S(10);
    b.x1 = c.right - label - S(14);
    b.value = value;
    b.lo = lo;
    b.hi = hi;
    b.step = step;
    b.log = log;
    b.snap = snap;
    b.set = std::move(set);
    b.hit = R(c.left, c.top, c.right - label, c.bottom);
    const double t = std::clamp(log ? std::log(double(std::max(lo, value)) / lo) / std::log(double(hi) / lo) : double(value - lo) / (hi - lo), 0.0, 1.0);
    const int x = b.x0 + static_cast<int>((b.x1 - b.x0) * t), my = (c.top + c.bottom) / 2, th = std::max(2, S(4));
    const bool on = _sliderDrag == id, hot = on || Hot(b.hit), focus = _sliderFocus == id;
    Fill(R(b.x0, my - th / 2, b.x1, my - th / 2 + th), 0x8A8A8A, th / 2.0f);
    Fill(R(b.x0, my - th / 2, x, my - th / 2 + th), ACCENT, th / 2.0f);
    if (snap >= 0)
    {
        const double ts = log ? std::log(double(snap) / lo) / std::log(double(hi) / lo) : double(snap - lo) / (hi - lo);
        const int sx = b.x0 + static_cast<int>((b.x1 - b.x0) * ts);
        Fill(R(sx, my + S(7), sx + std::max(1, S(1)), my + S(12)), DIM);
    }
    const int k = S(10), in = on ? S(5) : hot ? S(7) : S(6);
    Fill(R(x - k, my - k, x + k, my + k), 0x454545, float(k));
    if (focus)
        Stroke(R(x - k, my - k, x + k, my + k), TEXT, float(k));
    Fill(R(x - in, my - in, x + in, my + in), ACCENT, float(in));
    Text(R(c.right - label, c.top, c.right, c.bottom), std::to_wstring(value) + unit, 14, TEXT, 2);
    _sliders.push_back(std::move(b));
}

void SettingsPage::Choice(const std::wstring& title, const std::wstring& help, const std::vector<std::wstring>& options,
                          int current, std::function<void(int)> pick, bool* reset)
{
    const RECT c = Row(title, help, S(240), reset);
    Fill(c, Hot(c) ? 0x323232 : FIELD, 4 * _scale);
    Stroke(c, 0x4A4A4A, 4 * _scale);
    const bool valid = current >= 0 && current < static_cast<int>(options.size());
    Text(R(c.left + S(12), c.top, c.right - S(34), c.bottom), valid ? options[current] : L"", 14, TEXT);
    Glyph(R(c.right - S(32), c.top, c.right - S(4), c.bottom), L"\xE70D", 10, DIM);
    if (Clicked(c))
        _defer = [=, this] {
            if (showMenu)
                return showMenu(options, current, c, [pick, this](int i) {
                    pick(i);
                    Edited();
                });
            HMENU m = CreatePopupMenu();
            for (size_t i = 0; i < options.size(); ++i)
            {
                std::wstring label;  // & would be read as a shortcut
                for (const auto ch : options[i])
                    label += ch == L'&' ? std::wstring(L"&&") : std::wstring(1, ch);
                AppendMenuW(m, MF_STRING | (static_cast<int>(i) == current ? MF_CHECKED : 0), i + 1, label.c_str());
            }
            POINT pt{ c.left, c.bottom + 2 };
            ClientToScreen(_hwnd, &pt);
            const int id = TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, _hwnd, nullptr);
            DestroyMenu(m);
            if (id)
            {
                pick(id - 1);
                Edited();
            }
        };
}

void SettingsPage::Field(const std::wstring& id, const std::wstring& title, const std::wstring& help, const std::wstring& value,
                         std::function<void(const std::wstring&)> set)
{
    const RECT c = Row(title, help, std::min(S(430), _cw * 55 / 100));
    _fieldOrder.push_back(id);
    if (Clicked(c) || _wantFocus == id)
    {
        _wantFocus.clear();
        if (_focus != id)
        {
            _focus = id;
            _edit = value;
            _anchor = 0;
            _caret = _edit.size();  // everything selected
        }
        else
            _anchor = _caret = _edit.size();
    }
    const bool on = _focus == id;
    if (on)
        _setter = set;
    Fill(c, FIELD, 4 * _scale);
    Stroke(c, on ? ACCENT : 0x4A4A4A, 4 * _scale);
    UiDraw d;
    d.kind = UiDraw::Field;
    d.rc = R(c.left + S(10), c.top, c.right - S(10), c.bottom);
    d.text = on ? _edit : value;
    d.size = 14 * _scale;
    d.color = TEXT;
    if (on)
    {
        d.caret = static_cast<int>(_caret);
        d.selFrom = static_cast<int>(_anchor);
    }
    _out.push_back(std::move(d));
}

bool SettingsPage::Button(RECT r, const std::wstring& label, bool accent)
{
    if (accent)
        Fill(r, ACCENT, 4 * _scale, Hot(r) ? 0.88f : 1.0f);
    else
    {
        Fill(r, Hot(r) ? 0x3A3A3A : 0x323232, 4 * _scale);
        Stroke(r, 0x464646, 4 * _scale);
    }
    Text(r, label, 14, accent ? 0x1B1B1B : TEXT, 1);
    return Clicked(r);
}

void SettingsPage::SchemePreview(const Scheme& s, const std::wstring& font)
{
    const RECT r = R(_x, _y, _x + _cw, _y + S(104));
    _y += S(112);
    Fill(r, s.bg, 6 * _scale);
    Stroke(r, LINE, 6 * _scale);
    UiDraw t;
    t.kind = UiDraw::Text;
    t.rc = R(r.left + S(18), r.top + S(8), r.right - S(18), r.top + S(42));
    t.text = L"C:\\Users> dir  # AaBb 0123 ñ → ✓";
    t.font = font;
    t.size = 16 * _scale;
    t.color = s.fg;
    _out.push_back(t);
    const int n = 8, gap = S(4), cell = (r.right - r.left - S(36) - gap * (n - 1)) / n;
    for (int row = 0; row < 2; ++row)
        for (int i = 0; i < n; ++i)
        {
            const int x = r.left + S(18) + i * (cell + gap), y = r.top + S(46) + row * S(24);
            Fill(R(x, y, x + cell, y + S(20)), s.c[row * 8 + i], 3 * _scale);
        }
}

// ---------------------------------------------------------------- sections
void SettingsPage::Edited()
{
    if (changed)
        changed();
}

void SettingsPage::General()
{
    Heading(L"General");
    std::vector<std::wstring> names;
    std::vector<std::wstring> ids;
    int cur = -1;
    for (const auto& p : _set.profiles)
        if (!p.missing)
        {
            if (p.id == _set.defaultProfile)
                cur = static_cast<int>(ids.size());
            names.push_back(p.name);
            ids.push_back(p.id);
        }
    Choice(L"Perfil por defecto", L"El que abre FastTerm al arrancar y el botón +", names, cur,
           [this, ids](int i) { _set.defaultProfile = ids[i]; });
    int v = Stepper(L"Columnas al abrir", L"Ancho de la ventana nueva", _set.cols, 20, 400, 10);
    if (v != _set.cols)
        _defer = [this, v] { _set.cols = v; Edited(); };
    v = Stepper(L"Filas al abrir", L"Alto de la ventana nueva", _set.rows, 5, 200, 5);
    if (v != _set.rows)
        _defer = [this, v] { _set.rows = v; Edited(); };
    if (Toggle(L"Copiar al seleccionar", L"Lo que selecciones con el ratón va directo al portapapeles", _set.copyOnSelect))
        _defer = [this] { _set.copyOnSelect = !_set.copyOnSelect; Edited(); };
    if (Toggle(L"Cursor que parpadea", L"Al ritmo de Windows; quieto mientras escribes o llega texto. Los programas pueden pedir otro", _set.cursorBlink))
        _defer = [this] { _set.cursorBlink = !_set.cursorBlink; Edited(); };
    Choice(L"Pegar varias líneas", L"Pregunta antes, porque cada línea puede ejecutarse como una orden",
           { L"No preguntar", L"Preguntar si el programa no lo espera", L"Preguntar siempre" }, _set.pasteWarning,
           [this](int i) { _set.pasteWarning = i; });
    if (Toggle(L"Preguntar al pegar mucho texto", L"Más de 5 KB de una vez", _set.largePasteWarning))
        _defer = [this] { _set.largePasteWarning = !_set.largePasteWarning; Edited(); };
    if (Toggle(L"Los programas pueden copiar", L"Al portapapeles (OSC 52), sin avisar. Leerlo no pueden nunca", _set.programClipboard))
        _defer = [this] { _set.programClipboard = !_set.programClipboard; Edited(); };
    Choice(L"Programas que piden otro tamaño", L"Filas, columnas o letra. La ventana no cambia: solo la letra del panel",
           { L"No hacer caso", L"Preguntar en su panel" }, _set.programResize, [this](int i) { _set.programResize = i; });
    _y += S(8);
    Text(R(_x, _y, _x + _cw, _y + S(22)), L"Ctrl+Mayús+1…9 abre un perfil  ·  Ctrl+Mayús+T pestaña nueva  ·  Ctrl+, ajustes", 12, DIM);
    _y += S(24);
    Text(R(_x, _y, _x + _cw, _y + S(22)), L"Archivo: " + _set.Path(), 12, DIM);
    _y += S(24);
    Text(R(_x, _y, _x + _cw, _y + S(22)), L"Dibuja: " + adapter, 12, DIM);
    _y += S(24);
}

void SettingsPage::Defaults()
{
    Heading(L"Valores por defecto");
    Text(R(_x, _y - S(12), _x + _cw, _y + S(12)), L"Los usan todos los perfiles que no los cambien.", 13, DIM);
    _y += S(22);
    Looks(nullptr);
}

void SettingsPage::Looks(Profile* p)
{
    const std::wstring id = p ? p->id : L"";
    const Look look = p ? _set.Resolve(*p) : _set.defaults;
    // every change goes through the id: the profile list may move meanwhile
    auto with = [this, id](auto fn) {
        if (id.empty())
            fn(static_cast<Profile*>(nullptr));
        else
            for (auto& q : _set.profiles)
                if (q.id == id)
                    fn(&q);
    };

    std::vector<std::wstring> schemes;
    int cur = -1;
    for (const auto& s : _set.schemes)
    {
        if (s.name == look.scheme)
            cur = static_cast<int>(schemes.size());
        schemes.push_back(s.name);
    }
    SchemePreview(_set.SchemeByName(look.scheme), look.font);
    bool reset = p && p->scheme.has_value();
    bool* rp = p ? &reset : nullptr;
    const auto dropped = [&](bool had, auto clear) {
        if (p && had && reset)
            _defer = [this, with, clear] { with([&](Profile* q) { if (q) clear(*q); }); Edited(); };
    };
    bool had = reset;
    Choice(L"Esquema de color", L"Los 16 colores, el texto y el fondo", schemes, cur,
           [with, schemes, this](int i) { with([&](Profile* q) { if (q) q->scheme = schemes[i]; else _set.defaults.scheme = schemes[i]; }); }, rp);
    dropped(had, [](Profile& q) { q.scheme.reset(); });

    int fi = -1;
    auto fonts = _fonts;
    for (size_t i = 0; i < fonts.size(); ++i)
        if (fonts[i] == look.font)
            fi = static_cast<int>(i);
    if (fi < 0)
    {
        fi = static_cast<int>(fonts.size());
        fonts.push_back(look.font);
    }
    had = reset = p && p->font.has_value();
    Choice(L"Fuente", L"Solo las de ancho fijo", fonts, fi,
           [with, fonts, this](int i) { with([&](Profile* q) { if (q) q->font = fonts[i]; else _set.defaults.font = fonts[i]; }); }, rp);
    dropped(had, [](Profile& q) { q.font.reset(); });

    had = reset = p && p->fontSize.has_value();
    int v = Stepper(L"Tamaño de letra", L"En puntos. Ctrl + y Ctrl - lo cambian solo en la pestaña abierta", look.fontSize, 1, 72, 1, rp);
    if (v != look.fontSize)
        _defer = [this, with, v] { with([&](Profile* q) { if (q) q->fontSize = v; else _set.defaults.fontSize = v; }); Edited(); };
    dropped(had, [](Profile& q) { q.fontSize.reset(); });

    had = reset = p && p->cursor.has_value();
    Choice(L"Cursor", L"Un programa puede cambiarlo mientras corre", { L"Bloque", L"Subrayado", L"Barra" }, look.cursor - 1,
           [with, this](int i) { with([&](Profile* q) { if (q) q->cursor = i + 1; else _set.defaults.cursor = i + 1; }); }, rp);
    dropped(had, [](Profile& q) { q.cursor.reset(); });

    had = reset = p && p->history.has_value();
    v = Stepper(L"Líneas de historial", L"Las que se pueden recuperar con la rueda", look.history, 0, 1000000, 5000, rp);
    if (v != look.history)
        _defer = [this, with, v] { with([&](Profile* q) { if (q) q->history = v; else _set.defaults.history = v; }); Edited(); };
    dropped(had, [](Profile& q) { q.history.reset(); });

    Background(id, look, p && (p->image || p->glass));
}

void SettingsPage::ChangeImage(const std::wstring& id, std::function<void(BackImage&)> fn)
{
    if (id.empty())
        fn(_set.defaults.image);
    else
        for (auto& q : _set.profiles)
            if (q.id == id)
            {
                BackImage b = _set.Resolve(q).image;
                fn(b);
                q.image = b;
            }
    Edited();
}

void SettingsPage::ChangeGlass(const std::wstring& id, std::function<void(Glass&)> fn)
{
    if (id.empty())
        fn(_set.defaults.glass);
    else
        for (auto& q : _set.profiles)
            if (q.id == id)
            {
                Glass g = _set.Resolve(q).glass;
                fn(g);
                q.glass = g;
            }
    Edited();
}

std::wstring SettingsPage::PickImage()
{
    wchar_t path[2048] = L"";
    OPENFILENAMEW o{ sizeof(o) };
    o.hwndOwner = _hwnd;
    o.lpstrFilter = L"Imágenes\0*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.gif;*.tif;*.tiff;*.heic;*.avif\0Todos los archivos\0*.*\0";
    o.lpstrFile = path;
    o.nMaxFile = 2048;
    o.lpstrTitle = L"Imagen de fondo";
    o.Flags = OFN_FILEMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&o) ? path : L"";
}

void SettingsPage::Background(const std::wstring& id, const Look& look, bool own)
{
    const BackImage& b = look.image;
    _y += S(12);
    Text(R(_x, _y, _x + _cw, _y + S(28)), L"Fondo", 16, TEXT, 0, true);
    if (own)
    {
        const RECT u = R(_x + _cw - S(220), _y, _x + _cw, _y + S(28));
        if (Hot(u))
            Fill(u, 0xFFFFFF, 4 * _scale, 0.08f);
        Text(u, L"Volver al fondo por defecto", 12, ACCENT, 1);
        if (Clicked(u))
            _defer = [this, id] {
                for (auto& q : _set.profiles)
                    if (q.id == id)
                        q.image.reset(), q.glass.reset();
                Edited();
            };
    }
    _y += S(36);

    // ---- image
    const auto pic = LoadPicture(b.file);
    {
        const std::wstring name = b.file.empty() ? L"Ninguna" : b.file.substr(b.file.find_last_of(L"\\/") + 1);
        const bool broken = !b.file.empty() && !pic;
        const int bw = S(110);
        const RECT c = Row(L"Imagen de fondo", broken ? L"No se puede leer: " + b.file : name, b.file.empty() ? bw : bw * 2 + S(8));
        if (Button(R(c.right - bw, c.top, c.right, c.bottom), b.file.empty() ? L"Elegir…" : L"Cambiar…"))
            _defer = [this, id] {
                const auto f = PickImage();
                if (!f.empty())
                    ChangeImage(id, [&](BackImage& x) { x.file = f; });
            };
        if (!b.file.empty() && Button(R(c.left, c.top, c.left + bw, c.bottom), L"Quitar"))
            _defer = [this, id] { ChangeImage(id, [](BackImage& x) { x.file.clear(); }); };
    }
    if (pic)
    {
        // preview with the shape of this window's terminal area
        const int side = S(150), pad = S(16);
        const float aspect = float(std::max(1, _w)) / std::max(1, _h - _top);
        int pw = _cw - side - 3 * pad, ph = static_cast<int>(pw / aspect);
        const int maxH = S(330);
        if (ph > maxH)
            ph = maxH, pw = static_cast<int>(ph * aspect);
        const RECT card = R(_x, _y, _x + _cw, _y + ph + 2 * pad + S(24));
        _y = card.bottom + S(6);
        Fill(card, CARD, 6 * _scale);
        Stroke(card, LINE, 6 * _scale);
        const RECT pr = R(card.left + pad, card.top + pad, card.left + pad + pw, card.top + pad + ph);
        const Scheme& sc = _set.SchemeByName(look.scheme);
        Fill(pr, sc.bg);
        const PlaceRect at = PlaceImage(b, float(pic->w), float(pic->h), float(pw), float(ph));
        UiDraw d;
        d.kind = UiDraw::Photo;
        d.rc = pr;
        d.picture = pic;
        d.at = at;
        d.alpha = b.opacity / 100.0f;
        _out.push_back(d);
        // outline of the whole image while it is being placed
        const bool over = Hot(pr) || _dragging;
        if (over)
        {
            UiDraw cl;
            cl.kind = UiDraw::Clip;
            cl.rc = pr;
            _out.push_back(cl);
            Stroke(R(pr.left + int(at.x), pr.top + int(at.y), pr.left + int(at.x + at.w), pr.top + int(at.y + at.h)), ACCENT, 0, 0.9f);
            if (_dragging)
            {
                // guides where it snapped
                if (b.x == 50)
                    Fill(R(pr.left + pw / 2, pr.top, pr.left + pw / 2 + 1, pr.bottom), ACCENT, 0, 0.7f);
                if (b.y == 50)
                    Fill(R(pr.left, pr.top + ph / 2, pr.right, pr.top + ph / 2 + 1), ACCENT, 0, 0.7f);
            }
            UiDraw un;
            un.kind = UiDraw::Unclip;
            _out.push_back(un);
        }
        UiDraw t;
        t.kind = UiDraw::Text;
        t.font = look.font;
        t.size = 13 * _scale;
        t.color = sc.fg;
        const wchar_t* lines[] = { L"PS C:\\Users> git status", L"On branch main", L"nothing to commit, working tree clean" };
        for (int i = 0; i < 3; ++i)
        {
            t.rc = R(pr.left + S(10), pr.top + S(8) + i * S(20), pr.right - S(6), pr.top + S(28) + i * S(20));
            t.text = lines[i];
            _out.push_back(t);
        }
        Stroke(pr, 0x4A4A4A, 0);
        Text(R(card.left + pad, pr.bottom + S(4), card.right - pad, card.bottom - S(6)),
             L"Arrastra la imagen para colocarla  ·  rueda: tamaño  ·  doble clic: centrar", 12, DIM);
        _prev = pr;
        _prevId = id;
        _prevImage = b;
        _freeX = pw - at.w;
        _freeY = ph - at.h;

        // nine anchors
        const int g = S(40), gap = S(4);
        const int gx = card.right - pad - 3 * g - 2 * gap, gy = pr.top;
        static const wchar_t* arrows[9] = { L"↖", L"↑", L"↗", L"←", L"•", L"→", L"↙", L"↓", L"↘" };
        for (int i = 0; i < 9; ++i)
        {
            const RECT c = R(gx + (i % 3) * (g + gap), gy + (i / 3) * (g + gap), gx + (i % 3) * (g + gap) + g, gy + (i / 3) * (g + gap) + g);
            const int ax = (i % 3) * 50, ay = (i / 3) * 50;
            const bool on = b.x == ax && b.y == ay;
            Fill(c, on ? ACCENT : FIELD, 4 * _scale, Hot(c) && !on ? 0.6f : 1.0f);
            Stroke(c, 0x4A4A4A, 4 * _scale);
            Text(c, arrows[i], 16, on ? 0x1B1B1B : TEXT, 1);
            if (Clicked(c))
                _defer = [this, id, ax, ay] { ChangeImage(id, [&](BackImage& x) { x.x = ax, x.y = ay; }); };
        }
        Text(R(gx, gy + 3 * g + 2 * gap + S(8), gx + 3 * g + 2 * gap, gy + 3 * g + 2 * gap + S(30)),
             std::to_wstring(b.x) + L" %, " + std::to_wstring(b.y) + L" %", 12, DIM, 1);

        Choice(L"Ajuste", L"Siempre en proporción a la ventana", { L"Llenar la ventana", L"Entera dentro de la ventana", L"Estirar" }, b.fit - 1,
               [this, id](int i) { ChangeImage(id, [&](BackImage& x) { x.fit = i + 1; x.zoom = 100; }); });
        Slider(id + L"/zoom", L"Tamaño de la imagen", L"Sobre el ajuste; pequeña y en una esquina hace de marca de agua", b.zoom, 5, 500, 1, L" %",
               [this, id](int v) { ChangeImage(id, [&](BackImage& x) { x.zoom = v; }); }, true, 100);
        Slider(id + L"/intensity", L"Intensidad", L"Baja para que el texto se lea bien", b.opacity, 1, 100, 1, L" %",
               [this, id](int v) { ChangeImage(id, [&](BackImage& x) { x.opacity = v; }); });
    }

    // ---- glass
    const Glass& g = look.glass;
    DWORD on = 1, size = sizeof(on);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"EnableTransparency",
                 RRF_RT_REG_DWORD, nullptr, &on, &size);
    const bool needsEffects = g.material == MATERIAL_ACRYLIC || g.material == MATERIAL_MICA;
    Choice(L"Ventana", needsEffects && !on ? L"Windows tiene apagados los efectos de transparencia: se verá liso" : L"Lo que se ve detrás del fondo de la terminal",
           { L"Opaca", L"Transparente", L"Acrílico (desenfoque)", L"Mica (tono de tu fondo)" }, g.material - 1,
           [this, id](int i) { ChangeGlass(id, [&](Glass& x) { x.material = i + 1; }); });
    if (g.material != MATERIAL_OPAQUE)
    {
        Slider(id + L"/opacity", L"Opacidad del fondo", L"El texto y los colores de los programas no se transparentan", g.opacity, 0, 100, 1, L" %",
               [this, id](int v) { ChangeGlass(id, [&](Glass& x) { x.opacity = v; }); });
    }
}

void SettingsPage::ProfileSection(size_t index)
{
    Profile& p = _set.profiles[index];
    const std::wstring id = p.id;
    auto edit = [this, id](auto fn) {
        for (auto& q : _set.profiles)
            if (q.id == id)
                fn(q);
        Edited();
    };
    if (const Icon ic = ProfileIcon(p, 32))
        Image(R(_x, _y + S(6), _x + S(28), _y + S(34)), ic);
    _x += S(40);
    Heading(p.name);
    _x -= S(40);

    RECT b = R(_x, _y, _x + S(110), _y + S(34));
    if (Button(b, L"Abrir", true))
        _defer = [this, id] { if (openProfile) openProfile(id); };
    b = R(b.right + S(8), b.top, b.right + S(118), b.bottom);
    if (Button(b, L"Duplicar"))
        _defer = [this, id] {
            if (const Profile* q = _set.Find(id))
            {
                Profile n = *q;
                n.id = _set.NewId();
                n.name += L" (copia)";
                n.source.clear();
                _set.profiles.push_back(n);
                ShowProfile(n.id);
                Edited();
            }
        };
    if (id != _set.defaultProfile)
    {
        b = R(b.right + S(8), b.top, b.right + S(188), b.bottom);
        if (Button(b, L"Usar por defecto"))
            _defer = [this, id] { _set.defaultProfile = id; Edited(); };
        if (p.source.empty())
        {
            b = R(b.right + S(8), b.top, b.right + S(188), b.bottom);
            if (Button(b, _confirmDelete ? L"Sí, eliminar" : L"Eliminar"))
                _defer = [this, id] {
                    if (!_confirmDelete)
                    {
                        _confirmDelete = true;
                        return;
                    }
                    _confirmDelete = false;
                    auto& v = _set.profiles;
                    v.erase(std::remove_if(v.begin(), v.end(), [&](auto& q) { return q.id == id; }), v.end());
                    _section = L"general";
                    Edited();
                };
        }
    }
    _y += S(48);

    Field(id + L"/name", L"Nombre", L"En el menú y en la pestaña", p.name,
          [edit](const std::wstring& t) { if (!t.empty()) edit([&](Profile& q) { q.name = t; }); });
    Field(id + L"/command", L"Programa", L"Con sus argumentos; admite %VARIABLES%", p.command,
          [edit](const std::wstring& t) { edit([&](Profile& q) { q.command = t; }); });
    Field(id + L"/dir", L"Carpeta inicial", L"En WSL también ~ o una ruta de Linux", p.dir,
          [edit](const std::wstring& t) { edit([&](Profile& q) { q.dir = t; }); });
    Field(id + L"/icon", L"Icono", L"Archivo .ico o .exe; vacío: el del programa", p.icon,
          [edit](const std::wstring& t) { edit([&](Profile& q) { q.icon = t; }); });
    if (Toggle(L"Mostrar en el menú", L"Si no, solo se abre por su nombre: fastterm -p nombre", !p.hidden))
        _defer = [edit] { edit([](Profile& q) { q.hidden = !q.hidden; }); };
    std::wstring env;
    for (const auto& [k, v] : p.env)
        env += (env.empty() ? L"" : L"  ") + k + L"=" + v;
    if (!env.empty())
    {
        Text(R(_x, _y, _x + _cw, _y + S(22)), L"Variables (se editan en settings.json, \"env\"): " + env, 12, DIM);
        _y += S(26);
    }
    _y += S(12);
    Text(R(_x, _y, _x + _cw, _y + S(28)), L"Aspecto", 16, TEXT, 0, true);
    _y += S(36);
    Looks(&p);
}

// ---------------------------------------------------------------- input
bool SettingsPage::Mouse(UINT msg, int x, int y)
{
    _mx = x;
    _my = y;
    if (msg == WM_LBUTTONDBLCLK && In(_prev, x, y))
    {
        ChangeImage(_prevId, [](BackImage& b) { b.x = b.y = 50; });
        return true;
    }
    if (msg == WM_LBUTTONDOWN && In(_prev, x, y) && y < _h)
    {
        _dragging = true;
        _dragX0 = x;
        _dragY0 = y;
        _drag0 = _prevImage;
        _focus.clear();
        SetCapture(_hwnd);
        return true;
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)
    {
        _sliderFocus.clear();
        for (const auto& b : _sliders)
            if (In(b.hit, x, y) && y >= _top)
            {
                _sliderDrag = _sliderFocus = b.id;
                _focus.clear();
                SetCapture(_hwnd);
                return SlideTo(_sliderDrag, x);
            }
    }
    if (msg == WM_LBUTTONUP && !_sliderDrag.empty())
    {
        _sliderDrag.clear();
        ReleaseCapture();
        return true;
    }
    if (msg == WM_MOUSEMOVE && !_sliderDrag.empty())
    {
        SlideTo(_sliderDrag, x);
        return true;
    }
    if (msg == WM_LBUTTONUP && _dragging)
    {
        _dragging = false;
        ReleaseCapture();
        return true;
    }
    if (msg == WM_MOUSEMOVE && _dragging)
    {
        // the image follows the pointer exactly, and sticks to the edges and the center
        auto move = [](int from, float delta, float room) {
            if (std::fabs(room) < 1.0f)
                return from;
            const float px = room * from / 100.0f + delta;
            int v = static_cast<int>(std::lround(px / room * 100.0f));
            for (const int stop : { 0, 50, 100 })
                if (std::fabs(px - room * stop / 100.0f) < 6.0f)
                    v = stop;
            return std::clamp(v, 0, 100);
        };
        const int nx = move(_drag0.x, float(x - _dragX0), _freeX), ny = move(_drag0.y, float(y - _dragY0), _freeY);
        if (nx != _prevImage.x || ny != _prevImage.y)
            ChangeImage(_prevId, [&](BackImage& b) { b.x = nx, b.y = ny; });
        return true;
    }
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)
    {
        _click = true;
        (void)Build(_w, _top, _h, _scale);
        if (auto f = std::move(_defer))
        {
            _defer = nullptr;
            f();
        }
        const int view = _h - _top;
        (void)Build(_w, _top, _h, _scale);
        _scroll = std::clamp(_scroll, 0, std::max(0, _contentH - view));
        return true;
    }
    return msg == WM_MOUSEMOVE || msg == WM_MOUSELEAVE;
}

bool SettingsPage::Wheel(int delta)
{
    const int navW = std::min(S(250), _w / 3);
    const int view = _h - _top;
    const int d = -delta * S(70) / WHEEL_DELTA;
    // a scroll that is under way goes on, even if the preview passes under the pointer
    const bool scrolling = GetTickCount64() - _lastScroll < 600;
    if (In(_prev, _mx, _my) && !scrolling)
    {
        // in steps that feel the same at any size
        const int z = _prevImage.zoom;
        int n = static_cast<int>(std::lround(z * std::pow(1.1, double(delta) / WHEEL_DELTA)));
        if (n == z)
            n += delta > 0 ? 1 : -1;
        if ((z < 100 && n > 100) || (z > 100 && n < 100))
            n = 100;
        n = std::clamp(n, 5, 1000);
        ChangeImage(_prevId, [&](BackImage& b) { b.zoom = n; });
        return true;
    }
    _lastScroll = GetTickCount64();
    if (_mx >= 0 && _mx < navW)
        _navScroll = std::clamp(_navScroll + d, 0, std::max(0, _navH - (view - S(60))));
    else
        _scroll = std::clamp(_scroll + d, 0, std::max(0, _contentH - view));
    return true;
}

size_t SettingsPage::SelStart() const { return std::min(_caret, _anchor); }
size_t SettingsPage::SelEnd() const { return std::max(_caret, _anchor); }
void SettingsPage::EraseSelection()
{
    _edit.erase(SelStart(), SelEnd() - SelStart());
    _caret = _anchor = SelStart();
}

bool SettingsPage::Char(wchar_t c)
{
    if (_focus.empty() || c < L' ' || c == 0x7F)
        return false;
    EraseSelection();
    _edit.insert(_caret, 1, c);
    _anchor = ++_caret;
    if (!IS_HIGH_SURROGATE(c) && _setter)
        _setter(_edit);
    return true;
}

bool SettingsPage::Key(WPARAM vk, bool ctrl, bool shift)
{
    if (_focus.empty())
    {
        if (const SliderBox* b = FindSlider(_sliderFocus); b && (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_HOME || vk == VK_END))
        {
            const int by = b->step * (shift ? 10 : 1);
            const int v = vk == VK_HOME ? b->lo : vk == VK_END ? b->hi : std::clamp(b->value + (vk == VK_LEFT ? -by : by), b->lo, b->hi);
            const auto set = b->set;
            set(v);
            return true;
        }
        const int view = _h - _top;
        if (vk == VK_NEXT || vk == VK_PRIOR)
            _scroll = std::clamp(_scroll + (vk == VK_NEXT ? view : -view), 0, std::max(0, _contentH - view));
        return vk == VK_NEXT || vk == VK_PRIOR;
    }
    int cells;
    auto move = [&](size_t to) {
        _caret = to;
        if (!shift)
            _anchor = to;
    };
    bool edited = false;
    switch (vk)
    {
    case VK_LEFT: move(!shift && _caret != _anchor ? SelStart() : PrevCluster(_edit, _caret)); break;
    case VK_RIGHT:
        move(!shift && _caret != _anchor ? SelEnd() : _caret < _edit.size() ? NextCluster(_edit, _caret, cells) : _caret);
        break;
    case VK_HOME: move(0); break;
    case VK_END: move(_edit.size()); break;
    case VK_BACK:
        if (_caret == _anchor && _caret > 0)
            _anchor = PrevCluster(_edit, _caret);
        EraseSelection();
        edited = true;
        break;
    case VK_DELETE:
        if (_caret == _anchor && _caret < _edit.size())
            _anchor = NextCluster(_edit, _caret, cells);
        EraseSelection();
        edited = true;
        break;
    case VK_RETURN:
    case VK_ESCAPE: _focus.clear(); break;
    case VK_TAB:
    {
        auto it = std::find(_fieldOrder.begin(), _fieldOrder.end(), _focus);
        if (it != _fieldOrder.end())
        {
            const size_t n = _fieldOrder.size(), i = it - _fieldOrder.begin();
            _wantFocus = _fieldOrder[(i + (shift ? n - 1 : 1)) % n];
        }
        break;
    }
    case 'A':
        if (!ctrl)
            return false;
        _anchor = 0;
        _caret = _edit.size();
        break;
    case 'C':
    case 'X':
        if (!ctrl)
            return false;
        if (_caret != _anchor && OpenClipboard(_hwnd))
        {
            const auto t = _edit.substr(SelStart(), SelEnd() - SelStart());
            EmptyClipboard();
            if (HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * 2))
            {
                memcpy(GlobalLock(h), t.c_str(), (t.size() + 1) * 2);
                GlobalUnlock(h);
                if (!SetClipboardData(CF_UNICODETEXT, h))
                    GlobalFree(h);
            }
            CloseClipboard();
            if (vk == 'X')
            {
                EraseSelection();
                edited = true;
            }
        }
        break;
    case 'V':
        if (!ctrl)
            return false;
        if (OpenClipboard(_hwnd))
        {
            std::wstring t;
            if (HANDLE h = GetClipboardData(CF_UNICODETEXT))
                if (auto p = static_cast<const wchar_t*>(GlobalLock(h)))
                {
                    t = p;
                    GlobalUnlock(h);
                }
            CloseClipboard();
            t = t.substr(0, t.find_first_of(L"\r\n"));
            EraseSelection();
            _edit.insert(_caret, t);
            _anchor = _caret = _caret + t.size();
            edited = true;
        }
        break;
    default: return false;
    }
    if (edited && _setter)
        _setter(_edit);
    return true;
}
