// Settings page (a tab): General, defaults and one section per profile.
// Immediate mode: Build() lays everything out and reacts to the pending click.
#pragma once
#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#include "settings.h"
#include "ui.h"

class SettingsPage
{
public:
    SettingsPage(Settings& settings, HWND hwnd) :
        _set(settings), _hwnd(hwnd)
    {
    }

    void SetWindow(HWND h) { _hwnd = h; }  // the tab moved to another window
    std::wstring adapter;                                 // what draws
    std::function<void()> changed;                        // a value changed: apply and save
    std::function<void(const std::wstring&)> openProfile;  // "Abrir"
    // the window shows its own menu under `at` (client pixels); pick runs with the chosen index
    std::function<void(const std::vector<std::wstring>& options, int current, RECT at, std::function<void(int)> pick)> showMenu;

    std::vector<UiDraw> Build(int width, int top, int height, float scale);
    // the tab takes the color of what is under it: the navigation on the left, the content after
    static constexpr uint32_t PAGE_BG = 0x1B1B1B, NAV_BG = 0x202020;
    static int NavWidth(int width, float scale) { return std::min(static_cast<int>(250 * scale + 0.5f), width / 3); }
    // each returns true when the page must be drawn again
    bool Mouse(UINT msg, int x, int y);
    bool Wheel(int delta);
    void EndDrag() { _dragging = false; _sliderDrag.clear(); }
    bool Key(WPARAM vk, bool ctrl, bool shift);
    bool Char(wchar_t c);
    void ShowProfile(const std::wstring& id) { _section = L"p:" + id; _scroll = 0; }

private:
    int S(int v) const { return static_cast<int>(v * _scale + 0.5f); }
    bool Hot(const RECT& r) const;
    bool Clicked(const RECT& r);
    void Fill(RECT r, uint32_t color, float radius = 0, float alpha = 1);
    void Stroke(RECT r, uint32_t color, float radius, float alpha = 1);
    void Text(RECT r, const std::wstring& t, float size, uint32_t color, int align = 0, bool bold = false);
    void Glyph(RECT r, const wchar_t* g, float size, uint32_t color);
    void Image(RECT r, const Icon& icon);

    bool NavItem(const std::wstring& key, const std::wstring& label, const wchar_t* glyph, const Icon& icon, int& y, bool dim = false);
    void Heading(const std::wstring& t);
    // a card with a title and a place for a control; returns that place (empty when out of sight)
    RECT Row(const std::wstring& title, const std::wstring& help, int controlW, bool* reset = nullptr);
    bool Toggle(const std::wstring& title, const std::wstring& help, bool value);
    int Stepper(const std::wstring& title, const std::wstring& help, int value, int lo, int hi, int step, bool* reset = nullptr);
    // changes while it is dragged; `log`: the same distance is the same proportion; sticks to `snap`
    void Slider(const std::wstring& id, const std::wstring& title, const std::wstring& help, int value, int lo, int hi, int step,
                const std::wstring& unit, std::function<void(int)> set, bool log = false, int snap = -1);
    void Choice(const std::wstring& title, const std::wstring& help, const std::vector<std::wstring>& options, int current,
                std::function<void(int)> pick, bool* reset = nullptr);
    void Field(const std::wstring& id, const std::wstring& title, const std::wstring& help, const std::wstring& value,
               std::function<void(const std::wstring&)> set);
    bool Button(RECT r, const std::wstring& label, bool accent = false);
    void SchemePreview(const Scheme& s, const std::wstring& font);

    void General();
    void Defaults();
    void ProfileSection(size_t index);
    void Looks(Profile* p);  // null: the defaults
    void Background(const std::wstring& id, const Look& look, bool own);
    void ChangeImage(const std::wstring& id, std::function<void(BackImage&)> fn);
    void ChangeGlass(const std::wstring& id, std::function<void(Glass&)> fn);
    std::wstring PickImage();
    void Edited();
    size_t SelStart() const;
    size_t SelEnd() const;
    void EraseSelection();

    Settings& _set;
    HWND _hwnd;
    std::vector<UiDraw> _out;
    std::wstring _section = L"general";
    float _scale = 1;
    int _w = 0, _top = 0, _h = 0;
    int _x = 0, _cw = 0, _y = 0;  // content column and running position
    int _scroll = 0, _contentH = 0, _navScroll = 0, _navH = 0;
    int _mx = -1, _my = -1;
    bool _click = false;
    std::function<void()> _defer;  // runs after Build (menus, changes that move memory)
    bool _confirmDelete = false;

    // preview of the background image: drag moves it, the wheel zooms
    RECT _prev{};
    std::wstring _prevId;
    BackImage _prevImage;
    float _freeX = 0, _freeY = 0;  // room to move, in preview pixels (negative: the image is larger)
    struct SliderBox
    {
        std::wstring id;
        RECT hit{};
        int x0 = 0, x1 = 0, value = 0, lo = 0, hi = 0, step = 1, snap = -1;
        bool log = false;
        std::function<void(int)> set;
        int At(int x) const;
    };
    std::vector<SliderBox> _sliders;  // as last built
    std::wstring _sliderDrag, _sliderFocus;
    const SliderBox* FindSlider(const std::wstring& id) const;
    bool SlideTo(const std::wstring& id, int x);

    bool _dragging = false;
    unsigned long long _lastScroll = 0;
    int _dragX0 = 0, _dragY0 = 0;
    BackImage _drag0;

    // the focused text field
    std::wstring _focus, _edit;
    size_t _caret = 0, _anchor = 0;
    std::function<void(const std::wstring&)> _setter;
    std::vector<std::wstring> _fieldOrder;
    std::wstring _wantFocus;
    std::vector<std::wstring> _fonts;
};
