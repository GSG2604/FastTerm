// Background of a tab: an image behind the text, and how the window shows what is behind it.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

enum ImageFit { FIT_COVER = 1, FIT_CONTAIN, FIT_STRETCH };

struct BackImage
{
    std::wstring file;  // empty: none. %VARIABLES% allowed
    int fit = FIT_COVER;
    int zoom = 100;     // % of the size the fit gives
    int x = 50, y = 50; // % of the room there is: 0 = left / top, 100 = right / bottom
    int opacity = 30;   // %
    bool operator==(const BackImage&) const = default;
};

enum Material { MATERIAL_OPAQUE = 1, MATERIAL_CLEAR, MATERIAL_ACRYLIC, MATERIAL_MICA };

struct Glass
{
    int material = MATERIAL_OPAQUE;
    int opacity = 75;  // % of the terminal background
    bool operator==(const Glass&) const = default;
};

struct Picture
{
    int w = 0, h = 0;
    std::vector<uint32_t> px;  // premultiplied BGRA
};

// Decoded once per file (and again if it changes); null when it cannot be read. Any thread.
std::shared_ptr<const Picture> LoadPicture(const std::wstring& file);

struct PlaceRect
{
    float x = 0, y = 0, w = 0, h = 0;
};
// Where an image of iw x ih goes in a box: everything is proportional to the box.
PlaceRect PlaceImage(const BackImage& b, float iw, float ih, float boxW, float boxH);
