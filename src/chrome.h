// Window chrome in the style of Windows 11: tabs in the title bar and our own
// minimize / maximize / close buttons. Pure geometry here (shared by the window
// for hit testing and by the renderer for drawing).
#pragma once
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "settings.h"
#include "ui.h"

enum class Hit
{
    None,      // terminal area
    Caption,   // empty part of the bar: drag, double click maximizes
    Tab,
    TabClose,
    TabPanes,  // the chevron of a tab with panes: its dropdown
    NewTab,
    TabMenu,
    ScrollLeft,
    ScrollRight,
    Min,
    Max,
    Close,
};

struct ChromeTab
{
    uint64_t id = 0;   // of its session
    float shift = 0;   // still to slide to its place
    std::wstring title;
    Icon icon;
    RECT rc{};
    RECT close{};
    bool group = false;  // several panes: a chevron opens their map
    RECT chev{};
};

struct ChromeState
{
    float scale = 1.0f;  // dpi / 96
    int width = 0;
    int barH = 40;
    std::vector<ChromeTab> tabs;
    int active = 0;
    uint32_t bg = 0x0C0C0C;  // of the active tab
    RECT plus{}, menu{}, minB{}, maxB{}, closeB{};
    // when the tabs do not fit they keep a minimum width and scroll inside `view`
    RECT view{}, left{}, right{};
    int scroll = 0, maxScroll = 0, tabStep = 1;
    int scrollTo = 0;     // where it is going
    float scrollAt = 0;   // `scroll` with its fraction
    int dragTab = -1, dragX = 0;  // tab following the pointer
    bool dragFree = false;        // the only tab of its window: it follows the pointer anywhere over it
    int dragY = 0;
    // dashed place for a tab: of the one being dragged, the one that left or the one that may come
    int slot = -1;           // before this tab; -1 = none (dragTab has its own)
    float slotOpen = 0, slotTarget = 0;  // 0..1 of a tab's width
    float slotShift = 0;
    RECT slotRc{};           // empty = none
    float slotAlpha = 1.0f;
    float floating = 0;      // 1 = the window is only its tab, 0 = a normal window
    int comingX = 0;         // left edge of the tab of another window that is over this bar
    bool canLeft() const { return scrollTo > 0; }
    bool canRight() const { return scrollTo < maxScroll; }
    std::vector<UiDraw> paneAsks;  // questions inside one pane each (only that pane waits for them)
    std::vector<UiDraw> overlay;  // a question, over everything else
    float overlayOpen = 0, overlayTarget = 0;
    float overlayScroll = 0, overlayScrollTo = 0;  // of its list
    float overlaySlide = 12;  // pixels (unscaled) it travels while it appears: + from below, - from above
    bool menuOpen = false;    // the profile menu hangs from its button
    // the active tab is a page with a navigation column on the left, up to here: over it the tab
    // cannot join the page and is drawn apart
    int navRight = 0;
    // panes of the active tab: lines between them and the one with the focus (empty = no panes)
    std::vector<RECT> paneSeps;
    RECT paneFocus{};
    bool panesOpen = false;  // the dropdown of the active tab's chevron is open
    bool ghost = false;      // this window is a tab shown in the place it would take as a pane of another one
    Hit hover = Hit::None;
    int hoverTab = -1;
    Hit pressed = Hit::None;
    bool maximized = false;
    bool focused = true;
};

inline int Scaled(float scale, int v) { return static_cast<int>(v * scale + 0.5f); }

// Places everything for a window `width` pixels wide. Titles must already be in s.tabs.
inline void LayoutChrome(ChromeState& s, int width, float scale)
{
    s.scale = scale;
    s.width = width;
    s.barH = Scaled(scale, 40);
    const int btnW = Scaled(scale, 46);
    s.closeB = { width - btnW, 0, width, Scaled(scale, 32) };
    s.maxB = { width - 2 * btnW, 0, width - btnW, s.closeB.bottom };
    s.minB = { width - 3 * btnW, 0, width - 2 * btnW, s.closeB.bottom };

    const int tabH = Scaled(scale, 32);
    const int top = s.barH - tabH;
    const int x0 = Scaled(scale, 8);
    const int plusW = Scaled(scale, 66);  // + and the profile menu
    const int dragGap = Scaled(scale, 40);  // always some free bar to grab the window
    const int limit = s.minB.left - dragGap - plusW;
    const int n = static_cast<int>(s.tabs.size());
    const int gap = Scaled(scale, 2);
    const int minW = Scaled(scale, 140);
    if (s.slot > n)
        s.slot = n;
    const float count = n + (s.slot >= 0 ? s.slotOpen : 0.0f);  // the space opens and closes little by little
    int tabW = count > 0 ? static_cast<int>((limit - x0) / count) - gap : 0;
    int viewL = x0, viewR = limit;
    s.left = s.right = {};
    s.maxScroll = 0;
    if (tabW < minW && n)
    {
        tabW = minW;
        const int arrow = Scaled(scale, 28);
        s.left = { x0, top, x0 + arrow, s.barH };
        viewL = s.left.right;
        viewR = std::max(viewL + 1, limit - arrow);
        s.right = { viewR, top, viewR + arrow, s.barH };
        s.maxScroll = std::max(0, static_cast<int>(count * (tabW + gap)) - gap - (viewR - viewL));
    }
    tabW = std::min(tabW, Scaled(scale, 240));
    s.tabStep = tabW + gap;
    s.scroll = std::clamp(s.scroll, 0, s.maxScroll);
    s.scrollTo = std::clamp(s.scrollTo, 0, s.maxScroll);
    s.view = { viewL, top, viewR, s.barH };
    int x = viewL - s.scroll;
    s.slotRc = {};
    s.slotAlpha = 1.0f;
    const auto placeSlot = [&] {
        const int w = static_cast<int>(s.slotOpen * (tabW + gap) + 0.5f);
        const int sx = x + static_cast<int>(std::lround(s.slotShift));
        if (w > gap)
            s.slotRc = { sx, top, sx + w - gap, s.barH };
        s.slotAlpha = s.slotOpen;
        x += w;
    };
    for (int i = 0; i < n; ++i)
    {
        auto& t = s.tabs[i];
        if (i == s.slot)
            placeSlot();
        const int tx = x + static_cast<int>(std::lround(t.shift));
        t.rc = { tx, top, tx + tabW, s.barH };
        const int c = Scaled(scale, 24);
        const int cy = top + (tabH - c) / 2;
        t.close = { t.rc.right - Scaled(scale, 8) - c, cy, t.rc.right - Scaled(scale, 8), cy + c };
        t.chev = t.group ? RECT{ t.close.left - Scaled(scale, 2) - c, cy, t.close.left - Scaled(scale, 2), cy + c } : RECT{};
        x += tabW + gap;
    }
    if (s.slot >= n)
        placeSlot();
    if (s.floating > 0 && n == 1)
    {
        // the tab alone fills the client area of a small window; on the way, between that and its place
        const auto mix = [&](int from, int to) { return from + static_cast<int>(std::lround((to - from) * s.floating)); };
        RECT& r = s.tabs[0].rc;
        r = { mix(r.left, 0), mix(r.top, 0), mix(r.right, tabW), mix(r.bottom, tabH) };
    }
    if (s.dragTab >= 0 && s.dragTab < n)
    {
        auto& t = s.tabs[s.dragTab];
        const int sx = t.rc.left + static_cast<int>(std::lround(s.slotShift));
        s.slotRc = { sx, top, sx + tabW, s.barH };
        s.slotAlpha = 1.0f;
        const int dx = (s.dragFree ? s.dragX : std::clamp(s.dragX, viewL, std::max(viewL, viewR - tabW))) - static_cast<int>(t.rc.left);
        const int dy = s.dragFree ? s.dragY - static_cast<int>(t.rc.top) : 0;
        OffsetRect(&t.rc, dx, dy);
        OffsetRect(&t.close, dx, dy);
        OffsetRect(&t.chev, dx, dy);
    }
    if (s.maxScroll)
        x = s.right.right;
    const int p = Scaled(scale, 30);
    s.plus = { x + Scaled(scale, 4), top + (tabH - p) / 2, x + Scaled(scale, 4) + p, top + (tabH - p) / 2 + p };
    s.menu = { s.plus.right + Scaled(scale, 2), s.plus.top, s.plus.right + Scaled(scale, 2) + Scaled(scale, 26), s.plus.bottom };
}

// ---- animation: positions are remembered, things change, and what moved slides from where it was
struct TabPlaces
{
    std::vector<std::pair<uint64_t, int>> tabs;  // id -> x inside the (scrolled) row
    bool slot = false;
    int slotX = 0;
};

inline TabPlaces PlacesOf(const ChromeState& s)
{
    TabPlaces p;
    const int origin = s.view.left - s.scroll;
    for (const auto& t : s.tabs)
        p.tabs.push_back({ t.id, t.rc.left - origin });
    p.slot = s.slotRc.right > s.slotRc.left;
    p.slotX = s.slotRc.left - origin;
    return p;
}

// call after LayoutChrome
inline void SlideFrom(ChromeState& s, const TabPlaces& p)
{
    const int origin = s.view.left - s.scroll;
    for (int i = 0; i < static_cast<int>(s.tabs.size()); ++i)
    {
        auto& t = s.tabs[i];
        if (i == s.dragTab)
        {
            t.shift = 0;
            continue;
        }
        for (const auto& [id, x] : p.tabs)
            if (id == t.id)
                t.shift += static_cast<float>(x - (t.rc.left - origin));
    }
    if (p.slot && s.slotRc.right > s.slotRc.left)
        s.slotShift += static_cast<float>(p.slotX - (s.slotRc.left - origin));
    else
        s.slotShift = 0;
    LayoutChrome(s, s.width, s.scale);
}

// one frame of `dt` seconds; false when everything is in its place
inline bool StepChrome(ChromeState& s, float dt, bool animate)
{
    const float k = animate ? 1.0f - std::exp(-dt / 0.07f) : 1.0f;
    bool moved = false;
    const auto settle = [&](float& v, float target, float unit) {
        if (v == target)
            return;
        v += (target - v) * k;
        if (std::fabs(target - v) * unit < 0.5f)
            v = target;
        moved = true;
    };
    for (auto& t : s.tabs)
        settle(t.shift, 0, 1);
    settle(s.slotShift, 0, 1);
    if (s.scroll != s.scrollTo)
    {
        if (std::fabs(s.scrollAt - s.scroll) > 1.0f)
            s.scrollAt = static_cast<float>(s.scroll);
        settle(s.scrollAt, static_cast<float>(s.scrollTo), 1);
        s.scroll = static_cast<int>(std::lround(s.scrollAt));
    }
    else
        s.scrollAt = static_cast<float>(s.scroll);
    settle(s.overlayOpen, s.overlayTarget, 100);
    settle(s.overlayScroll, s.overlayScrollTo, 1);
    if (s.overlayOpen == 0 && s.overlayTarget == 0)
        s.overlay.clear();
    if (s.slot >= 0)
    {
        settle(s.slotOpen, s.slotTarget, static_cast<float>(std::max(1, s.tabStep)));
        if (s.slotOpen == 0 && s.slotTarget == 0)
        {
            s.slot = -1;
            s.slotShift = 0;
            moved = true;
        }
    }
    if (moved)
        LayoutChrome(s, s.width, s.scale);
    return moved;
}

inline void ScrollTabBar(ChromeState& s, int px) { s.scrollTo = std::clamp(s.scrollTo + px, 0, s.maxScroll); }

// Scrolls just enough to see the whole active tab (call after LayoutChrome).
inline void ShowActiveTab(ChromeState& s)
{
    if (s.active < 0 || s.active >= static_cast<int>(s.tabs.size()))
        return;
    // where it will be when everything has stopped
    const auto& t = s.tabs[s.active];
    const int moving = s.scrollTo - s.scroll + static_cast<int>(std::lround(t.shift));
    const int left = t.rc.left - moving, right = t.rc.right - moving;
    if (left < s.view.left)
        ScrollTabBar(s, left - s.view.left);
    else if (right > s.view.right)
        ScrollTabBar(s, std::min<int>(right - s.view.right, left - s.view.left));
}

inline bool InRect(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

inline Hit HitTestChrome(const ChromeState& s, int x, int y, int& tab)
{
    tab = -1;
    if (y >= s.barH)
        return Hit::None;
    if (InRect(s.closeB, x, y))
        return Hit::Close;
    if (InRect(s.maxB, x, y))
        return Hit::Max;
    if (InRect(s.minB, x, y))
        return Hit::Min;
    if (s.maxScroll && InRect(s.left, x, y))
        return Hit::ScrollLeft;
    if (s.maxScroll && InRect(s.right, x, y))
        return Hit::ScrollRight;
    for (int i = 0; i < static_cast<int>(s.tabs.size()); ++i)
    {
        if (InRect(s.view, x, y) && InRect(s.tabs[i].rc, x, y))
        {
            tab = i;
            if (s.tabs[i].group && InRect(s.tabs[i].chev, x, y))
                return Hit::TabPanes;
            return InRect(s.tabs[i].close, x, y) ? Hit::TabClose : Hit::Tab;
        }
    }
    if (InRect(s.plus, x, y))
        return Hit::NewTab;
    if (InRect(s.menu, x, y))
        return Hit::TabMenu;
    return Hit::Caption;
}
