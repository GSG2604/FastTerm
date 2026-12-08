// What the settings page draws: a flat list made by the UI thread and painted by the renderer.
#pragma once
#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "settings.h"

struct UiDraw
{
    // Arc: a ring in rc, `radius` = line width, `size` = how much of it is drawn (0..1, from the top, clockwise)
    enum Kind { Fill, Stroke, Text, Glyph, Image, Field, Clip, Unclip, Photo, Arc } kind = Fill;
    RECT rc{};
    uint32_t color = 0xFFFFFF;
    float alpha = 1.0f;
    float radius = 0;
    float scroll = 0;      // how much of the list's scroll moves it up
    float size = 14;       // text, in pixels
    int align = 0;         // 0 left, 1 center, 2 right
    bool bold = false;
    std::wstring text;
    std::wstring font;     // empty: the interface font
    int caret = -1;        // Field: caret position; -1 = not focused
    int selFrom = -1;      // Field: start of the selection (to the caret)
    Icon image;
    std::shared_ptr<const Picture> picture;  // Photo: drawn at `at` (inside rc)
    PlaceRect at;
};
