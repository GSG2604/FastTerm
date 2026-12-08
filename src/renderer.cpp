#include "renderer.h"

#include <d3dcompiler.h>

#include <algorithm>
#include <cstring>
#include <mutex>
#include <tuple>
#include <utility>

#include "unicode.h"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dcomp.lib")
#pragma comment(lib, "dxguid.lib")  // CLSID_D2D1GaussianBlur

namespace
{
    // glyph word: bit 31 = drawn by the shader (bits 28-30 kind, 0-15 parameters),
    // otherwise bits 0-19 = atlas slot. Bits 24-25: underline, strikethrough.
    constexpr uint32_t G_PROC = 1u << 31;
    constexpr uint32_t G_RECT = 1u << 28, G_QUAD = 2u << 28, G_SEXT = 3u << 28, G_SHADE = 4u << 28;
    constexpr uint32_t G_UNDERLINE = 1u << 24, G_STRIKE = 1u << 25;
    // slot in the second atlas; with G_COLOR its own colors are used, otherwise only its coverage
    constexpr uint32_t G_ATLAS2 = 1u << 26, G_COLOR = 1u << 27;

    constexpr uint32_t Rect(int x0, int x1, int y0, int y1)
    {
        return G_PROC | G_RECT | x0 | (x1 << 4) | (y0 << 8) | (y1 << 12);
    }

    // U+2580..U+259F
    constexpr uint32_t BLOCKS[32] = {
        Rect(0, 8, 0, 4), Rect(0, 8, 7, 8), Rect(0, 8, 6, 8), Rect(0, 8, 5, 8),  // ▀ ▁ ▂ ▃
        Rect(0, 8, 4, 8), Rect(0, 8, 3, 8), Rect(0, 8, 2, 8), Rect(0, 8, 1, 8),  // ▄ ▅ ▆ ▇
        Rect(0, 8, 0, 8), Rect(0, 7, 0, 8), Rect(0, 6, 0, 8), Rect(0, 5, 0, 8),  // █ ▉ ▊ ▋
        Rect(0, 4, 0, 8), Rect(0, 3, 0, 8), Rect(0, 2, 0, 8), Rect(0, 1, 0, 8),  // ▌ ▍ ▎ ▏
        Rect(4, 8, 0, 8), G_PROC | G_SHADE | 64, G_PROC | G_SHADE | 128, G_PROC | G_SHADE | 192,  // ▐ ░ ▒ ▓
        Rect(0, 8, 0, 1), Rect(7, 8, 0, 8),                                       // ▔ ▕
        G_PROC | G_QUAD | 4, G_PROC | G_QUAD | 8, G_PROC | G_QUAD | 1,           // ▖ ▗ ▘
        G_PROC | G_QUAD | 13, G_PROC | G_QUAD | 9, G_PROC | G_QUAD | 7,          // ▙ ▚ ▛
        G_PROC | G_QUAD | 11, G_PROC | G_QUAD | 2, G_PROC | G_QUAD | 6,          // ▜ ▝ ▞
        G_PROC | G_QUAD | 14,                                                     // ▟
    };

    const char* SHADER = R"(
cbuffer Frame : register(b0)
{
    uint cols, rows, cellW, cellH;
    uint atlasCols, cursorX, cursorY, cursorOn;
    uint defaultBg, padX, padY, cursorW;
    uint selStart, selEnd, selColor, atlas2Cols;
    uint cursorColor; float imgOpacity, backAlpha; uint hasImage;
    float4 imgRect;
    float imgTop, pad0, pad1, pad2;  // where the image starts (under the bar), the same for every pane
};
StructuredBuffer<uint3> cells : register(t0);
Texture2D<float> atlas : register(t1);
Texture2D<float4> atlas2 : register(t2);
Texture2D<float4> backImage : register(t3);
SamplerState smooth : register(s0);

float4 vs(uint id : SV_VertexID) : SV_Position
{
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 rgb(uint c) { return float3((c >> 16) & 255, (c >> 8) & 255, c & 255) / 255.0; }

float proc(uint g, uint2 p)
{
    uint kind = (g >> 28) & 7;
    if (kind == 1)
    {
        uint x0 = (cellW * (g & 15) + 4) / 8, x1 = (cellW * ((g >> 4) & 15) + 4) / 8;
        uint y0 = (cellH * ((g >> 8) & 15) + 4) / 8, y1 = (cellH * ((g >> 12) & 15) + 4) / 8;
        return (p.x >= x0 && p.x < x1 && p.y >= y0 && p.y < y1) ? 1.0 : 0.0;
    }
    uint col = (p.x * 2 >= cellW) ? 1 : 0;
    if (kind == 2)
    {
        uint row = (p.y * 2 >= cellH) ? 1 : 0;
        return ((g >> (row * 2 + col)) & 1) ? 1.0 : 0.0;
    }
    if (kind == 3)
    {
        uint row = min(p.y * 3 / cellH, 2);
        return ((g >> (row * 2 + col)) & 1) ? 1.0 : 0.0;
    }
    if (kind == 4)
        return (g & 255) / 255.0;
    return 0.0;
}

// the terminal background with the image on it (image coordinates start under the tab bar)
float3 back(float2 px)
{
    float3 c = rgb(defaultBg);
    if (hasImage != 0)
    {
        float2 uv = (px - float2(0, imgTop) - imgRect.xy) / imgRect.zw;
        float4 t = backImage.Sample(smooth, uv) * imgOpacity;  // premultiplied
        if (all(uv >= 0) && all(uv <= 1))
            c = t.rgb + c * (1 - t.a);
    }
    return c;
}

float4 ps(float4 pos : SV_Position) : SV_Target
{
    int2 p = int2(pos.xy) - int2(padX, padY);
    float3 behind = back(pos.xy);
    if (p.y < -2)
        return float4(0, 0, 0, 0);  // tab bar, drawn later
    if (p.x < 0 || p.y < 0)
        return float4(behind * backAlpha, backAlpha);
    uint cx = uint(p.x) / cellW, cy = uint(p.y) / cellH;
    if (cx >= cols || cy >= rows)
        return float4(behind * backAlpha, backAlpha);
    uint3 c = cells[cy * cols + cx];
    uint2 inCell = uint2(p) - uint2(cx * cellW, cy * cellH);
    float3 fg = rgb(c.y), bg = rgb(c.z);
    float alpha = 1;
    if (c.z & 0x1000000)
    {
        bg = behind;
        alpha = backAlpha;
    }
    bool atCursor = cursorOn != 0 && cx >= cursorX && cx < cursorX + cursorW && cy == cursorY;
    if (atCursor && cursorOn == 1)
    {
        fg = rgb(c.z); bg = rgb(cursorColor); alpha = 1;
    }
    uint idx = cy * cols + cx;
    if (idx >= selStart && idx < selEnd)
    {
        bg = rgb(selColor);
        fg = float3(1, 1, 1);
        alpha = 1;
    }
    uint g = c.x;
    float a = 0;
    float3 ink = fg, base = bg * alpha;  // premultiplied from here on
    if (g & 0x80000000)
        a = proc(g, inCell);
    else
    {
        uint slot = g & 0xFFFFF;
        if (slot != 0)
        {
            if (g & (1u << 26))
            {
                uint2 at2 = uint2((slot % atlas2Cols) * cellW, (slot / atlas2Cols) * cellH) + inCell;
                float4 t = atlas2.Load(int3(at2, 0));
                if (g & (1u << 27))
                {
                    base = t.rgb + base * (1 - t.a);
                    alpha = t.a + alpha * (1 - t.a);
                }
                else
                    a = t.a;
            }
            else
            {
                uint2 at = uint2((slot % atlasCols) * cellW, (slot / atlasCols) * cellH) + inCell;
                a = atlas.Load(int3(at, 0));
            }
        }
    }
    uint th = max(1, cellH / 16);
    if ((g & (1u << 24)) && inCell.y >= cellH - 2 * th && inCell.y < cellH - th)
        a = 1;
    if ((g & (1u << 25)) && inCell.y >= cellH / 2 && inCell.y < cellH / 2 + th)
        a = 1;
    float3 color = lerp(base, ink, a);
    alpha = lerp(alpha, 1, a);
    if (atCursor && cursorOn == 2 && inCell.y >= cellH - max(2, cellH / 8))
    {
        color = rgb(cursorColor);
        alpha = 1;
    }
    if (atCursor && cursorOn == 3 && cx == cursorX && inCell.x < max(1, cellW / 6))
    {
        color = rgb(cursorColor);
        alpha = 1;
    }
    if (atCursor && cursorOn == 4)
    {
        // hollow: only the outline of its cells (window or pane without the focus)
        uint lw = max(1, cellH / 16);
        uint px = (cx - cursorX) * cellW + inCell.x, wAll = cursorW * cellW;
        if (px < lw || px >= wAll - lw || inCell.y < lw || inCell.y >= cellH - lw)
        {
            color = rgb(cursorColor);
            alpha = 1;
        }
    }
    return float4(color, alpha);
}
)";

    template<typename T>
    void SafeRelease(T*& p)
    {
        if (p)
        {
            p->Release();
            p = nullptr;
        }
    }

    struct FrameConstants
    {
        uint32_t cols, rows, cellW, cellH;
        uint32_t atlasCols, cursorX, cursorY, cursorOn;
        uint32_t defaultBg, padX, padY, cursorW;
        uint32_t selStart, selEnd, selColor, atlas2Cols;
        uint32_t cursorColor;
        float imgOpacity, backAlpha;
        uint32_t hasImage;
        float img[4];
        float imgTop, pad0, pad1, pad2;
    };
}

bool Renderer::CreateDevice()
{
    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL fl;
    wchar_t force[4];
    const bool warp = GetEnvironmentVariableW(L"FASTTERM_WARP", force, 4) && force[0] == L'1';
    for (const auto type : { D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP })
    {
        if (type == D3D_DRIVER_TYPE_HARDWARE && warp)
            continue;
        if (SUCCEEDED(D3D11CreateDevice(nullptr, type, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 1,
                                        D3D11_SDK_VERSION, &_dev, &fl, &_ctx)))
        {
            _adapter = type == D3D_DRIVER_TYPE_WARP ? L"Por software (WARP), sin tarjeta gráfica" : L"";
            return true;
        }
    }
    return false;
}

bool Renderer::Init(HWND hwnd, const std::wstring& font, int fontPx)
{
    Release();
    _hwnd = hwnd;
    if (!CreateDevice())
        return false;

    IDXGIDevice* dxgiDev = nullptr;
    IDXGIAdapter* adapter = nullptr;
    IDXGIFactory2* factory = nullptr;
    _dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev));
    dxgiDev->GetAdapter(&adapter);
    DXGI_ADAPTER_DESC desc{};
    if (_adapter.empty() && SUCCEEDED(adapter->GetDesc(&desc)))
        _adapter = desc.Description;
    adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
    RECT rc;
    GetClientRect(hwnd, &rc);
    _width = std::max<int>(1, rc.right - rc.left);
    _height = std::max<int>(1, rc.bottom - rc.top);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = _width;
    sd.Height = _height;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    HRESULT hr = E_FAIL;
    _transparent = false;
    bool composed = true;
    {
        // Always a composition swap chain, opaque or not: one bound to the window itself would stay
        // visible behind when transparency is turned on later.
        sd.AlphaMode = _wantTransparent ? DXGI_ALPHA_MODE_PREMULTIPLIED : DXGI_ALPHA_MODE_IGNORE;
        sd.Scaling = DXGI_SCALING_STRETCH;
        hr = factory->CreateSwapChainForComposition(_dev, &sd, nullptr, &_swap);
        if (SUCCEEDED(hr))
            hr = DCompositionCreateDevice(dxgiDev, IID_PPV_ARGS(&_dcomp));
        if (SUCCEEDED(hr))
            hr = _dcomp->CreateTargetForHwnd(hwnd, TRUE, &_dcompTarget);
        if (SUCCEEDED(hr))
            hr = _dcomp->CreateVisual(&_dcompVisual);
        if (SUCCEEDED(hr))
            hr = _dcompVisual->SetContent(_swap);
        if (SUCCEEDED(hr))
            hr = _dcompTarget->SetRoot(_dcompVisual);
        if (SUCCEEDED(hr))
            hr = _dcomp->Commit();
        composed = SUCCEEDED(hr);
        _transparent = composed && _wantTransparent;
        if (!composed)
        {
            SafeRelease(_dcompVisual);
            SafeRelease(_dcompTarget);
            SafeRelease(_dcomp);
            SafeRelease(_swap);
        }
    }
    if (!composed)
    {
        sd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
        hr = factory->CreateSwapChainForHwnd(_dev, hwnd, &sd, nullptr, nullptr, &_swap);
    }
    _wantTransparent = _transparent;  // if it could not be, do not ask again every frame
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    SafeRelease(factory);
    SafeRelease(adapter);
    SafeRelease(dxgiDev);
    if (FAILED(hr))
        return false;
    ID3D11Texture2D* back = nullptr;
    _swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
    _dev->CreateRenderTargetView(back, nullptr, &_rtv);
    SafeRelease(back);

    // compiled once, shared by every window
    static std::mutex compileLock;
    static ID3DBlob* vsCode = nullptr;
    static ID3DBlob* psCode = nullptr;
    {
        std::lock_guard lock(compileLock);
        for (auto [code, entry, target] : { std::tuple{ &vsCode, "vs", "vs_5_0" }, std::tuple{ &psCode, "ps", "ps_5_0" } })
        {
            ID3DBlob* err = nullptr;
            if (!*code && FAILED(D3DCompile(SHADER, strlen(SHADER), "fastterm", nullptr, nullptr, entry, target,
                                            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, code, &err)))
            {
                if (err)
                    OutputDebugStringA(static_cast<const char*>(err->GetBufferPointer()));
                return false;
            }
        }
    }
    if (FAILED(_dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &_vs)) ||
        FAILED(_dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &_ps)))
        return false;

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = sizeof(FrameConstants);
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    _dev->CreateBuffer(&cbd, nullptr, &_cb);

    D3D11_SAMPLER_DESC smp{};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    smp.MaxLOD = D3D11_FLOAT32_MAX;
    _dev->CreateSamplerState(&smp, &_sampler);

    if (!_dc)
        _dc = CreateCompatibleDC(nullptr);
    InitChrome();
    SetFont(font, fontPx);
    return _atlas != nullptr;
}

void Renderer::Measure(const std::wstring& font, int fontPx, int& cellW, int& cellH)
{
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT f = CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                          CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH | FF_MODERN, font.c_str());
    const HGDIOBJ old = SelectObject(dc, f);
    TEXTMETRICW tm{};
    GetTextMetricsW(dc, &tm);
    SIZE sz{};
    GetTextExtentPoint32W(dc, L"M", 1, &sz);
    cellW = std::max<int>(1, sz.cx);
    cellH = std::max<int>(2, tm.tmHeight);
    SelectObject(dc, old);
    DeleteObject(f);
    DeleteDC(dc);
}

void Renderer::SwapFont(FontSet& s)
{
    ++_glyphEpoch;
    std::swap(_fontName, s.name);
    std::swap(_fontPx, s.px);
    for (int i = 0; i < 4; ++i)
    {
        std::swap(_fonts[i], s.fonts[i]);
        std::swap(_fallback[i], s.fallback[i]);
    }
    std::swap(_dib, s.dib);
    std::swap(_dibBits, s.dibBits);
    std::swap(_cellW, s.cellW);
    std::swap(_cellH, s.cellH);
    std::swap(_baseline, s.baseline);
    std::swap(_atlasW, s.atlasW);
    std::swap(_atlasH, s.atlasH);
    std::swap(_atlasCols, s.atlasCols);
    std::swap(_atlasRows, s.atlasRows);
    std::swap(_atlas2Side, s.atlas2Side);
    std::swap(_atlas2Cols, s.atlas2Cols);
    std::swap(_atlas2Rows, s.atlas2Rows);
    std::swap(_nextSlot, s.nextSlot);
    std::swap(_nextSlot2, s.nextSlot2);
    std::swap(_atlasFull, s.atlasFull);
    std::swap(_bmp, s.bmp);
    std::swap(_other, s.other);
    std::swap(_atlas, s.atlas);
    std::swap(_atlasSrv, s.atlasSrv);
    std::swap(_atlas2, s.atlas2);
    std::swap(_atlas2Srv, s.atlas2Srv);
    std::swap(_scratch, s.scratch);
    std::swap(_scratchBmp, s.scratchBmp);
    std::swap(_emoji, s.emoji);
    std::swap(_symbol, s.symbol);
}

void Renderer::ReleaseFont(FontSet& s)
{
    for (auto& f : s.fonts)
        if (f)
            DeleteObject(f), f = nullptr;
    if (s.dib)
        DeleteObject(s.dib), s.dib = nullptr;
    for (auto& f : s.fallback)
        SafeRelease(f);
    SafeRelease(s.emoji);
    SafeRelease(s.symbol);
    SafeRelease(s.scratchBmp);
    SafeRelease(s.scratch);
    SafeRelease(s.atlas2Srv);
    SafeRelease(s.atlas2);
    SafeRelease(s.atlasSrv);
    SafeRelease(s.atlas);
}

void Renderer::SetFont(const std::wstring& font, int fontPx)
{
    if (_atlas && font == _fontName && fontPx == _fontPx)
        return;
    // the letters in use wait in the cache (another pane may want them back in this same frame)
    if (_atlas)
    {
        FontSet parked;
        SwapFont(parked);
        parked.used = ++_fontUse;
        _fontCache.push_back(std::move(parked));
    }
    for (size_t i = 0; i < _fontCache.size(); ++i)
        if (_fontCache[i].name == font && _fontCache[i].px == fontPx)
        {
            SwapFont(_fontCache[i]);
            _fontCache.erase(_fontCache.begin() + i);
            SelectObject(_dc, _dib);
            return;
        }
    while (_fontCache.size() > 6)  // at most 9 panes; the least used set goes
    {
        auto old = std::min_element(_fontCache.begin(), _fontCache.end(), [](const FontSet& a, const FontSet& b) { return a.used < b.used; });
        ReleaseFont(*old);
        _fontCache.erase(old);
    }
    _fontName = font;
    _fontPx = fontPx;
    for (auto& f : _fonts)
        if (f)
            DeleteObject(f), f = nullptr;
    for (int i = 0; i < 4; ++i)
        _fonts[i] = CreateFontW(-fontPx, 0, 0, 0, (i & 1) ? FW_BOLD : FW_NORMAL, (i & 2) ? TRUE : FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                FIXED_PITCH | FF_MODERN, font.c_str());
    SelectObject(_dc, _fonts[0]);
    TEXTMETRICW tm{};
    GetTextMetricsW(_dc, &tm);
    SIZE sz{};
    GetTextExtentPoint32W(_dc, L"M", 1, &sz);
    _cellW = std::max<int>(1, sz.cx);
    _cellH = std::max<int>(2, tm.tmHeight);
    _baseline = tm.tmAscent;

    if (_dib)
        DeleteObject(_dib);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = _cellW * 2;
    bi.bmiHeader.biHeight = -_cellH;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    _dib = CreateDIBSection(_dc, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&_dibBits), nullptr, 0);
    SelectObject(_dc, _dib);
    SetBkMode(_dc, TRANSPARENT);
    SetTextColor(_dc, RGB(255, 255, 255));

    for (auto& f : _fallback)
        SafeRelease(f);
    SafeRelease(_emoji);
    SafeRelease(_symbol);
    if (_dwrite)
    {
        auto make = [&](const wchar_t* name, int i, IDWriteTextFormat** out) {
            if (SUCCEEDED(_dwrite->CreateTextFormat(name, nullptr,
                                                    (i & 1) ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                                    (i & 2) ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                                                    DWRITE_FONT_STRETCH_NORMAL, float(fontPx), L"es-es", out)))
                (*out)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        };
        for (int i = 0; i < 4; ++i)
            make(font.c_str(), i, &_fallback[i]);
        make(L"Segoe UI Emoji", 0, &_emoji);
        make(L"Segoe UI Symbol", 0, &_symbol);
    }
    CreateAtlas();
}

bool Renderer::HasGlyph(uint32_t cp)
{
    if (cp >= 0x10000)
        return false;
    const wchar_t ch = static_cast<wchar_t>(cp);
    WORD gi = 0xFFFF;
    SelectObject(_dc, _fonts[0]);
    return GetGlyphIndicesW(_dc, &ch, 1, &gi, GGI_MARK_NONEXISTING_GLYPHS) == 1 && gi != 0xFFFF;
}

void Renderer::ClearGlyphs()
{
    ++_glyphEpoch;
    _nextSlot = 1;
    _nextSlot2 = 1;
    _atlasFull = false;
    _bmp.assign(0x10000 * 4, 0);
    _other.clear();
}

bool Renderer::CreateAtlas()
{
    // sized for the letters (several sets may live at once): room for thousands of glyphs anyway;
    // when it fills, Draw starts over with only what is on screen
    _atlasW = std::min(4096, _cellW * 256);
    _atlasH = std::min(4096, _cellH * 128);
    _atlas2Side = std::min(ATLAS2, std::max(512, std::max(_cellW, _cellH) * 64));
    _atlasCols = _atlasW / _cellW;
    _atlasRows = _atlasH / _cellH;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = _atlasW;
    td.Height = _atlasH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (!_atlas)  // kept when the font changes: tabs with different sizes switch often
    {
        if (FAILED(_dev->CreateTexture2D(&td, nullptr, &_atlas)))
            return false;
        _dev->CreateShaderResourceView(_atlas, nullptr, &_atlasSrv);
    }
    // second atlas
    if (_scratchBmp)
        _scratchBmp->Release(), _scratchBmp = nullptr;
    SafeRelease(_scratch);
    if (!_atlas2 && _d2d)
    {
        td.Width = td.Height = _atlas2Side;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        if (SUCCEEDED(_dev->CreateTexture2D(&td, nullptr, &_atlas2)))
            _dev->CreateShaderResourceView(_atlas2, nullptr, &_atlas2Srv);
    }
    _atlas2Cols = std::max(1, _atlas2Side / _cellW);
    _atlas2Rows = std::max(1, _atlas2Side / _cellH);
    if (_atlas2)
    {
        td.Width = _cellW * 2;
        td.Height = _cellH;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        IDXGISurface* surface = nullptr;
        if (SUCCEEDED(_dev->CreateTexture2D(&td, nullptr, &_scratch)) &&
            SUCCEEDED(_scratch->QueryInterface(__uuidof(IDXGISurface), reinterpret_cast<void**>(&surface))))
        {
            const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
                D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
            _d2d->CreateBitmapFromDxgiSurface(surface, &props, &_scratchBmp);
        }
        SafeRelease(surface);
    }
    ClearGlyphs();
    return true;
}

uint32_t Renderer::Rasterize(uint32_t cp, bool bold, bool italic, bool wide)
{
    const uint32_t need = wide ? 2 : 1;
    if (_nextSlot + need > static_cast<uint32_t>(_atlasCols * _atlasRows))
    {
        _atlasFull = true;  // Draw starts over with an empty atlas
        return 0;
    }
    // keep both halves of a wide glyph on the same atlas row
    if (wide && (_nextSlot % _atlasCols) == static_cast<uint32_t>(_atlasCols - 1))
        ++_nextSlot;
    const uint32_t slot = _nextSlot;
    _nextSlot += need;

    SelectObject(_dc, _fonts[(bold ? 1 : 0) | (italic ? 2 : 0)]);
    const int w = _cellW * 2;
    memset(_dibBits, 0, sizeof(uint32_t) * w * _cellH);
    wchar_t text[2];
    int len = 1;
    if (cp >= 0x10000)
    {
        text[0] = static_cast<wchar_t>(0xD800 + ((cp - 0x10000) >> 10));
        text[1] = static_cast<wchar_t>(0xDC00 + ((cp - 0x10000) & 0x3FF));
        len = 2;
    }
    else
        text[0] = static_cast<wchar_t>(cp);
    TextOutW(_dc, 0, 0, text, len);
    GdiFlush();

    std::vector<uint8_t> pix(static_cast<size_t>(_cellW) * _cellH);
    for (uint32_t half = 0; half < need; ++half)
    {
        for (int y = 0; y < _cellH; ++y)
            for (int x = 0; x < _cellW; ++x)
                pix[y * _cellW + x] = static_cast<uint8_t>((_dibBits[y * w + half * _cellW + x] >> 8) & 255);
        const uint32_t s = slot + half;
        D3D11_BOX box{};
        box.left = (s % _atlasCols) * _cellW;
        box.top = (s / _atlasCols) * _cellH;
        box.right = box.left + _cellW;
        box.bottom = box.top + _cellH;
        box.back = 1;
        _ctx->UpdateSubresource(_atlas, 0, &box, pix.data(), _cellW, 0);
    }
    return slot;
}

// Glyph through DirectWrite, with its font fallback and color fonts, shrunk to fit its cells.
uint32_t Renderer::RasterizeDWrite(uint32_t cell, bool bold, bool italic, bool wide, bool color)
{
    IDWriteTextFormat* format = color                             ? _emoji
                                : IsEmoji(ClusterText(cell)[0]) ? _symbol
                                                                : _fallback[(bold ? 1 : 0) | (italic ? 2 : 0)];
    if (!_scratchBmp || !format)
        return 0;
    const uint32_t need = wide ? 2 : 1;
    if (wide && (_nextSlot2 % _atlas2Cols) == static_cast<uint32_t>(_atlas2Cols - 1))
        ++_nextSlot2;  // both halves on the same row
    if (_nextSlot2 + need > static_cast<uint32_t>(_atlas2Cols * _atlas2Rows))
    {
        _atlasFull = true;
        return 0;
    }

    std::wstring text;
    AppendUtf16(text, cell);
    constexpr float BOX = 4096.0f;
    IDWriteTextLayout* layout = nullptr;
    if (FAILED(_dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), format, BOX, BOX, &layout)))
        return 0;
    DWRITE_TEXT_METRICS tm{};
    DWRITE_OVERHANG_METRICS oh{};
    DWRITE_LINE_METRICS lm{};
    UINT32 lines = 0;
    layout->GetMetrics(&tm);
    layout->GetOverhangMetrics(&oh);
    layout->GetLineMetrics(&lm, 1, &lines);
    const float boxW = float(_cellW * need), boxH = float(_cellH);
    const float inkL = -oh.left, inkT = -oh.top, inkR = BOX + oh.right, inkB = BOX + oh.bottom;
    const float inkW = std::max(0.01f, inkR - inkL), inkH = std::max(0.01f, inkB - inkT);
    float scale = 1.0f, dx, dy = float(_baseline) - lm.baseline;
    if (color)
    {
        // as large as the cells allow, centered
        scale = std::min({ 1.0f, boxW / inkW, boxH / inkH });
        dx = (boxW - inkW * scale) / 2 - inkL * scale;
        dy = (boxH - inkH * scale) / 2 - inkT * scale;
    }
    else if (inkW > boxW + 0.5f || inkH > boxH + 0.5f)
    {
        scale = std::min({ 1.0f, boxW / inkW, boxH / inkH });
        const float mid = dy + (inkT + inkB) / 2;  // keep the height of its center
        dx = (boxW - inkW * scale) / 2 - inkL * scale;
        dy = std::clamp(mid - inkH * scale / 2, 0.0f, std::max(0.0f, boxH - inkH * scale)) - inkT * scale;
    }
    else
        dx = std::clamp((boxW - tm.widthIncludingTrailingWhitespace) / 2, -inkL, std::max(-inkL, boxW - inkR));

    ID2D1SolidColorBrush* brush = nullptr;
    _d2d->SetTarget(_scratchBmp);
    _d2d->SetDpi(96.0f, 96.0f);
    _d2d->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    _d2d->BeginDraw();
    _d2d->Clear(D2D1::ColorF(0, 0, 0, 0));
    _d2d->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &brush);
    _d2d->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(dx, dy));
    _d2d->DrawTextLayout(D2D1::Point2F(0, 0), layout, brush,
                         color ? D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT : D2D1_DRAW_TEXT_OPTIONS_NONE);
    _d2d->SetTransform(D2D1::Matrix3x2F::Identity());
    const HRESULT hr = _d2d->EndDraw();
    _d2d->SetTarget(nullptr);
    SafeRelease(brush);
    SafeRelease(layout);
    if (FAILED(hr))
        return 0;

    const uint32_t slot = _nextSlot2;
    _nextSlot2 += need;
    const D3D11_BOX box{ 0, 0, 0, static_cast<UINT>(_cellW * need), static_cast<UINT>(_cellH), 1 };
    _ctx->CopySubresourceRegion(_atlas2, 0, (slot % _atlas2Cols) * _cellW, (slot / _atlas2Cols) * _cellH, 0, _scratch,
                                0, &box);
    return slot | G_ATLAS2 | (color ? G_COLOR : 0);
}

uint32_t Renderer::Glyph(uint32_t ch)
{
    const uint32_t cp = ch & CF_CHAR_MASK;
    const uint32_t deco = ((ch & CF_UNDERLINE) ? G_UNDERLINE : 0) | ((ch & CF_STRIKE) ? G_STRIKE : 0);
    if (cp == ' ' || cp == 0)
        return deco;
    const uint32_t style = ((ch & CF_BOLD) ? 1 : 0) | ((ch & CF_ITALIC) ? 2 : 0);
    const bool wide = ch & CF_WIDE;
    if (cp < 0x10000 && !wide)
    {
        uint32_t& cached = _bmp[cp | (style << 16)];
        if (!cached)
        {
            uint32_t g;
            if (cp >= 0x2580 && cp <= 0x259F)
                g = BLOCKS[cp - 0x2580];
            else if (HasGlyph(cp))
                g = Rasterize(cp, style & 1, style & 2, false);
            else
                g = RasterizeDWrite(cp, style & 1, style & 2, false, false);
            cached = g + 1;
        }
        return (cached - 1) | deco;
    }
    const uint64_t key = (static_cast<uint64_t>(cp) << 8) | (style << 1) | (wide ? 1 : 0);
    auto it = _other.find(key);
    if (it == _other.end())
    {
        uint32_t g;
        if (cp >= 0x1FB00 && cp <= 0x1FB3B && !wide)
        {
            uint32_t mask = cp - 0x1FB00 + 1;  // sextants skip the two half blocks (21 and 42)
            if (mask >= 21)
                ++mask;
            if (mask >= 42)
                ++mask;
            g = G_PROC | G_SEXT | mask;
        }
        else
            g = RasterizeDWrite(cp, style & 1, style & 2, wide, IsColorEmoji(cp));
        it = _other.emplace(key, g).first;
    }
    return it->second | deco;
}

void Renderer::Resize(int width, int height)
{
    width = std::max(1, width);
    height = std::max(1, height);
    if (width == _width && height == _height)
        return;
    _width = width;
    _height = height;
    _ctx->OMSetRenderTargets(0, nullptr, nullptr);
    SafeRelease(_rtv);
    _swap->ResizeBuffers(0, width, height, DXGI_FORMAT_UNKNOWN, 0);
    ID3D11Texture2D* back = nullptr;
    _swap->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back));
    _dev->CreateRenderTargetView(back, nullptr, &_rtv);
    SafeRelease(back);
}

void Renderer::SetBackground(const BackImage& image, const Glass& glass)
{
    _image = image;
    _glass = glass;
    auto pic = image.opacity > 0 ? LoadPicture(image.file) : nullptr;
    if (pic == _picture)
        return;
    SafeRelease(_imageSrv);
    SafeRelease(_imageTex);
    _picture = pic;
    if (!pic)
        return;
    // with mipmaps: a big photo in a small window must not shimmer
    D3D11_TEXTURE2D_DESC td{};
    td.Width = pic->w;
    td.Height = pic->h;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    if (FAILED(_dev->CreateTexture2D(&td, nullptr, &_imageTex)) ||
        FAILED(_dev->CreateShaderResourceView(_imageTex, nullptr, &_imageSrv)))
        return;
    _ctx->UpdateSubresource(_imageTex, 0, nullptr, pic->px.data(), pic->w * 4, 0);
    _ctx->GenerateMips(_imageSrv);
}

static double Ms(const LARGE_INTEGER& a, const LARGE_INTEGER& b)
{
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return double(b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
}

// glyph words of row y, columns x0..x1-1 (may rasterize new glyphs into the atlas)
void Renderer::GlyphRow(const Snapshot& s, int y, int x0, int x1)
{
    const size_t i0 = static_cast<size_t>(y) * s.cols;
    const Cell* src = s.cells.data();
    uint32_t* dst = _upload.data();
    for (size_t i = i0 + x0; i < i0 + x1; ++i)
    {
        const Cell& c = src[i];
        uint32_t g;
        if (c.ch & CF_WIDE_TAIL)
        {
            // right half of a wide glyph: the slot after the left half's
            const bool hasLeft = i > i0 && (src[i - 1].ch & CF_WIDE);
            g = hasLeft && (dst[(i - 1) * 3] & 0xFFFFF) ? dst[(i - 1) * 3] + 1 : 0;
        }
        else
            g = Glyph(c.ch);
        dst[i * 3] = g;
        dst[i * 3 + 1] = c.fg;
        dst[i * 3 + 2] = c.bg;
    }
}

static bool SameCell(const Cell& a, const Cell& b) { return a.ch == b.ch && a.fg == b.fg && a.bg == b.bg; }

void Renderer::DrawGrid(const Snapshot& s, uint32_t selStart, uint32_t selEnd, const RECT& rc, int gridTop, bool full, int cursor)
{
    const size_t n = static_cast<size_t>(s.cols) * s.rows;
    if (n == 0)
        return;
    LARGE_INTEGER t0, t1, t2;
    QueryPerformanceCounter(&t0);
    bool fresh = false;
    if (n > _cellCap)
    {
        SafeRelease(_cellSrv);
        SafeRelease(_cellBuf);
        _cellCap = n + n / 4;
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = static_cast<UINT>(_cellCap * 12);
        bd.Usage = D3D11_USAGE_DEFAULT;  // updated in pieces (the rows that changed)
        bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
        bd.StructureByteStride = 12;
        _dev->CreateBuffer(&bd, nullptr, &_cellBuf);
        _dev->CreateShaderResourceView(_cellBuf, nullptr, &_cellSrv);
        fresh = true;
    }
    _upload.resize(n * 3);

    // only the rows newer than what the buffer holds, when it holds this same terminal (one pane, same size,
    // same glyphs), and in them only the columns that differ from what was drawn; otherwise everything
    const bool partial = full && !fresh && s.terminalId && s.terminalId == _shownId && s.stamp && _shownStamp &&
                         s.cols == _shownCols && s.rows == _shownRows && _shownEpoch == _glyphEpoch &&
                         s.rowStamp.size() == static_cast<size_t>(s.rows) && _shownCells.size() == n;
    struct Span { int y, x0, x1; };
    std::vector<Span> spans;
    spans.reserve(s.rows);
    const Cell* src = s.cells.data();
    if (partial)
    {
        for (int y = 0; y < s.rows; ++y)
        {
            if (s.rowStamp[y] <= _shownStamp)
                continue;
            const Cell* now = src + static_cast<size_t>(y) * s.cols;
            const Cell* was = _shownCells.data() + static_cast<size_t>(y) * s.cols;
            int x0 = 0, x1 = s.cols;
            while (x0 < x1 && SameCell(now[x0], was[x0]))
                ++x0;
            if (x0 == x1)
                continue;  // marked, but written with what it already had
            while (x1 > x0 && SameCell(now[x1 - 1], was[x1 - 1]))
                --x1;
            while (x1 < s.cols && (now[x1].ch & CF_WIDE_TAIL))  // a right half follows its left half
                ++x1;
            spans.push_back({ y, x0, x1 });
        }
    }
    else
    {
        _shownCells.resize(n);
        for (int y = 0; y < s.rows; ++y)
            spans.push_back({ y, 0, s.cols });
    }
    const uint64_t epoch = _glyphEpoch;
    for (const Span& sp : spans)
        GlyphRow(s, sp.y, sp.x0, sp.x1);
    if (_atlasFull || _glyphEpoch != epoch)
    {
        // the atlas filled up (and was started again): every cell with the new glyphs
        ClearGlyphs();
        spans.clear();
        for (int y = 0; y < s.rows; ++y)
            spans.push_back({ y, 0, s.cols }), GlyphRow(s, y, 0, s.cols);
    }
    long long cells = 0;
    for (const Span& sp : spans)
    {
        const size_t at = static_cast<size_t>(sp.y) * s.cols + sp.x0;
        memcpy(_shownCells.data() + at, src + at, sizeof(Cell) * (sp.x1 - sp.x0));
        cells += sp.x1 - sp.x0;
    }
    QueryPerformanceCounter(&t1);

    // up to the card: whole rows in a run go as one piece; a partial row as its own piece
    for (size_t k = 0; k < spans.size();)
    {
        size_t e = k + 1;
        if (spans[k].x0 == 0 && spans[k].x1 == s.cols)
            while (e < spans.size() && spans[e].y == spans[e - 1].y + 1 && spans[e].x0 == 0 && spans[e].x1 == s.cols)
                ++e;
        const UINT from = static_cast<UINT>((static_cast<size_t>(spans[k].y) * s.cols + spans[k].x0) * 12);
        const UINT to = static_cast<UINT>((static_cast<size_t>(spans[e - 1].y) * s.cols + spans[e - 1].x1) * 12);
        const D3D11_BOX box{ from, 0, 0, to, 1, 1 };
        _ctx->UpdateSubresource(_cellBuf, 0, &box, reinterpret_cast<const char*>(_upload.data()) + from, 0, 0);
        k = e;
    }
    QueryPerformanceCounter(&t2);
    lastRows = static_cast<int>(spans.size());
    lastCells = cells;
    lastGlyphMs = Ms(t0, t1);
    lastUploadMs = Ms(t1, t2);
    // panes share the buffer: after one, nothing is known about what it holds
    _shownId = full ? s.terminalId : 0;
    _shownStamp = full ? s.stamp : 0;
    _shownCols = s.cols, _shownRows = s.rows;
    _shownEpoch = _glyphEpoch;

    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(_ctx->Map(_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)))
    {
        const size_t at = static_cast<size_t>(s.cursorY) * s.cols + s.cursorX;
        const uint32_t cursorW = at < n && (src[at].ch & CF_WIDE) ? 2 : 1;
        FrameConstants fc{ static_cast<uint32_t>(s.cols), static_cast<uint32_t>(s.rows),
                           static_cast<uint32_t>(_cellW), static_cast<uint32_t>(_cellH),
                           static_cast<uint32_t>(_atlasCols), static_cast<uint32_t>(s.cursorX),
                           static_cast<uint32_t>(s.cursorY), !s.cursorVisible || cursor == 0 ? 0u : static_cast<uint32_t>(cursor > 0 ? cursor : s.cursorShape),
                           s.bg, static_cast<uint32_t>(rc.left + 2), static_cast<uint32_t>(rc.top + 2), cursorW, selStart, selEnd, s.selection,
                           static_cast<uint32_t>(_atlas2Cols), s.cursorColor, _image.opacity / 100.0f,
                           _transparent && _glass.material != MATERIAL_OPAQUE ? _glass.opacity / 100.0f : 1.0f,
                           _picture && _imageSrv ? 1u : 0u, {} };
        if (_picture)
        {
            const PlaceRect r = PlaceImage(_image, float(_picture->w), float(_picture->h), float(_width), float(_height - gridTop));
            fc.img[0] = r.x, fc.img[1] = r.y, fc.img[2] = std::max(1.0f, r.w), fc.img[3] = std::max(1.0f, r.h);
        }
        fc.imgTop = static_cast<float>(gridTop);
        memcpy(m.pData, &fc, sizeof(fc));
        _ctx->Unmap(_cb, 0);
    }

    // a pane draws only in its rectangle; the shader still works in window pixels
    D3D11_VIEWPORT vp = full ? D3D11_VIEWPORT{ 0, 0, static_cast<float>(_width), static_cast<float>(_height), 0, 1 }
                             : D3D11_VIEWPORT{ static_cast<float>(rc.left), static_cast<float>(rc.top),
                                               static_cast<float>(std::max<LONG>(1, rc.right - rc.left)),
                                               static_cast<float>(std::max<LONG>(1, rc.bottom - rc.top)), 0, 1 };
    _ctx->RSSetViewports(1, &vp);
    _ctx->OMSetRenderTargets(1, &_rtv, nullptr);
    _ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    _ctx->IASetInputLayout(nullptr);
    _ctx->VSSetShader(_vs, nullptr, 0);
    _ctx->PSSetShader(_ps, nullptr, 0);
    _ctx->PSSetConstantBuffers(0, 1, &_cb);
    ID3D11ShaderResourceView* srvs[4] = { _cellSrv, _atlasSrv, _atlas2Srv, _imageSrv };
    _ctx->PSSetShaderResources(0, 4, srvs);
    _ctx->PSSetSamplers(0, 1, &_sampler);
    _ctx->Draw(3, 0);
}

void Renderer::Draw(const Snapshot& s, uint32_t selStart, uint32_t selEnd, int gridTop, const ChromeState* chrome, int cursor)
{
    DrawGrid(s, selStart, selEnd, RECT{ 0, gridTop, _width, _height }, gridTop, true, cursor);
    if (chrome && _d2d)
        DrawChrome(*chrome, nullptr);
    Present();
}

void Renderer::Draw(const std::vector<PaneView>& panes, int gridTop, const ChromeState* chrome)
{
    if (panes.size() == 1)
        return Draw(*panes[0].snap, panes[0].selStart, panes[0].selEnd, gridTop, chrome, panes[0].cursor);
    // the bar and the separators are not covered by any pane: transparent until the chrome draws them
    const float clear[4] = { 0, 0, 0, 0 };
    _ctx->ClearRenderTargetView(_rtv, clear);
    for (const auto& p : panes)
        if (p.snap && p.rc.right > p.rc.left && p.rc.bottom > p.rc.top)
        {
            SetFont(p.font, p.fontPx);  // each pane its own letters (kept in the cache between panes)
            DrawGrid(*p.snap, p.selStart, p.selEnd, p.rc, gridTop, false, p.cursor);
        }
    if (chrome && _d2d)
        DrawChrome(*chrome, nullptr);
    Present();
}

void Renderer::Present()
{
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    const HRESULT hr = _swap->Present(1, 0);
    QueryPerformanceCounter(&b);
    lastPresentMs = Ms(a, b);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
        hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR)
        _lost = true;
}

bool Renderer::Lost()
{
    return _lost || !_dev || FAILED(_dev->GetDeviceRemovedReason());
}

void Renderer::Release()
{
    _lost = false;
    for (auto& s : _fontCache)  // letters of other panes: their textures belong to this device
        ReleaseFont(s);
    _fontCache.clear();
    for (auto& [key, e] : _pictureBitmaps)
        SafeRelease(e.second);
    _pictureBitmaps.clear();
    SafeRelease(_imageSrv);
    SafeRelease(_imageTex);
    SafeRelease(_sampler);
    _picture.reset();
    SafeRelease(_dcompVisual);
    SafeRelease(_dcompTarget);
    SafeRelease(_dcomp);
    for (auto& [key, e] : _iconBitmaps)
        SafeRelease(e.second);
    _iconBitmaps.clear();
    for (auto& [key, f] : _uiFormats)
        SafeRelease(f);
    _uiFormats.clear();
    for (auto& f : _fallback)
        SafeRelease(f);
    SafeRelease(_emoji);
    SafeRelease(_symbol);
    SafeRelease(_tabText);
    SafeRelease(_icons);
    SafeRelease(_iconsSmall);
    _chromeScale = 0;
    SafeRelease(_scratchBmp);
    SafeRelease(_dash);
    SafeRelease(_d2d);
    SafeRelease(_d2dDevice);
    SafeRelease(_d2dFactory);
    SafeRelease(_dwrite);
    SafeRelease(_atlasSrv);
    SafeRelease(_atlas);
    SafeRelease(_scratch);
    SafeRelease(_atlas2Srv);
    SafeRelease(_atlas2);
    SafeRelease(_cellSrv);
    SafeRelease(_cellBuf);
    _cellCap = 0;
    SafeRelease(_cb);
    SafeRelease(_ps);
    SafeRelease(_vs);
    SafeRelease(_rtv);
    SafeRelease(_swap);
    if (_ctx)
    {
        // a new swap chain for the same window needs the old one really gone
        _ctx->ClearState();
        _ctx->Flush();
    }
    SafeRelease(_ctx);
    SafeRelease(_dev);
}

// ---------------------------------------------------------------- tab bar
namespace
{
    D2D1_COLOR_F Rgb(uint32_t c, float a = 1.0f)
    {
        return D2D1::ColorF(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f, (c & 255) / 255.0f, a);
    }
    D2D1_RECT_F RectF(const RECT& r) { return D2D1::RectF(float(r.left), float(r.top), float(r.right), float(r.bottom)); }

    // Windows 11 dark palette (as Windows Terminal)
    constexpr uint32_t BAR_BG = 0x202020, BAR_BG_INACTIVE = 0x2B2B2B, TAB_HOVER = 0x2D2D2D, TEXT = 0xFFFFFF,
                       TEXT_DIM = 0xC5C5C5, CLOSE_RED = 0xC42B1C;
}

bool Renderer::InitChrome()
{
    D2D1_FACTORY_OPTIONS opts{};
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opts,
                                 reinterpret_cast<void**>(&_d2dFactory))))
        return false;
    IDXGIDevice* dxgiDev = nullptr;
    _dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxgiDev));
    const bool ok = SUCCEEDED(_d2dFactory->CreateDevice(dxgiDev, &_d2dDevice)) &&
                    SUCCEEDED(_d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &_d2d));
    SafeRelease(dxgiDev);
    if (!ok)
        return false;
    return SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                         reinterpret_cast<IUnknown**>(&_dwrite)));
}

IDWriteTextFormat* Renderer::UiFormat(const std::wstring& font, float size, bool bold, int align)
{
    const std::wstring key = font + L"|" + std::to_wstring(static_cast<int>(size * 10)) + (bold ? L"b" : L"n") + std::to_wstring(align);
    auto& f = _uiFormats[key];
    if (!f && SUCCEEDED(_dwrite->CreateTextFormat(font.c_str(), nullptr, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"es-es", &f)))
    {
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING);
        IDWriteInlineObject* dots = nullptr;
        _dwrite->CreateEllipsisTrimmingSign(f, &dots);
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        f->SetTrimming(&trim, dots);
        SafeRelease(dots);
    }
    return f;
}

ID2D1Bitmap* Renderer::IconBitmap(const Icon& icon)
{
    if (!icon)
        return nullptr;
    auto& e = _iconBitmaps[icon.get()];
    if (!e.second)
    {
        e.first = icon;
        const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        _d2d->CreateBitmap(D2D1::SizeU(icon->size, icon->size), icon->px.data(), icon->size * 4, &props, &e.second);
    }
    return e.second;
}

void Renderer::DrawUi(const std::vector<UiDraw>& page, ID2D1SolidColorBrush* brush, bool forget, float scroll)
{
    // forget photos the page no longer shows
    for (auto it = _pictureBitmaps.begin(); forget && it != _pictureBitmaps.end();)
        if (std::none_of(page.begin(), page.end(), [&](auto& d) { return d.picture.get() == it->first; }))
        {
            SafeRelease(it->second.second);
            it = _pictureBitmaps.erase(it);
        }
        else
            ++it;
    int clips = 0;
    for (const auto& d : page)
    {
        D2D1_RECT_F r = RectF(d.rc);
        if (d.scroll != 0)
        {
            const float up = std::round(scroll * d.scroll);
            r.top -= up;
            r.bottom -= up;
        }
        brush->SetColor(Rgb(d.color, d.alpha));
        switch (d.kind)
        {
        case UiDraw::Clip:
            _d2d->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
            ++clips;
            break;
        case UiDraw::Unclip:
            if (clips)
                _d2d->PopAxisAlignedClip(), --clips;
            break;
        case UiDraw::Fill:
            if (d.radius > 0)
                _d2d->FillRoundedRectangle(D2D1::RoundedRect(r, d.radius, d.radius), brush);
            else
                _d2d->FillRectangle(r, brush);
            break;
        case UiDraw::Stroke:
            _d2d->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + .5f, r.top + .5f, r.right - .5f, r.bottom - .5f), d.radius, d.radius), brush, 1.0f);
            break;
        case UiDraw::Arc:
        {
            const float lw = std::max(1.0f, d.radius), cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
            const float rad = std::max(1.0f, std::min(r.right - r.left, r.bottom - r.top) / 2 - lw / 2);
            const float part = std::clamp(d.size, 0.0f, 1.0f);
            if (part >= 0.999f)
            {
                _d2d->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), rad, rad), brush, lw);
                break;
            }
            ID2D1PathGeometry* path = nullptr;
            ID2D1GeometrySink* sink = nullptr;
            if (part > 0 && SUCCEEDED(_d2dFactory->CreatePathGeometry(&path)) && SUCCEEDED(path->Open(&sink)))
            {
                const float a = part * 6.2831853f;
                sink->BeginFigure(D2D1::Point2F(cx, cy - rad), D2D1_FIGURE_BEGIN_HOLLOW);
                sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + rad * std::sin(a), cy - rad * std::cos(a)), D2D1::SizeF(rad, rad), 0,
                                              D2D1_SWEEP_DIRECTION_CLOCKWISE, part > 0.5f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL));
                sink->EndFigure(D2D1_FIGURE_END_OPEN);
                sink->Close();
                _d2d->DrawGeometry(path, brush, lw);
            }
            SafeRelease(sink);
            SafeRelease(path);
            break;
        }
        case UiDraw::Text:
        case UiDraw::Glyph:
        {
            const std::wstring font = !d.font.empty() ? d.font : d.kind == UiDraw::Glyph ? L"Segoe Fluent Icons" : d.size > 18 ? L"Segoe UI Variable Display" : L"Segoe UI Variable Text";
            if (auto f = UiFormat(font, d.size, d.bold, d.align); f && r.right > r.left)
                _d2d->DrawTextW(d.text.c_str(), static_cast<UINT32>(d.text.size()), f, r, brush, D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            break;
        }
        case UiDraw::Image:
            if (auto b = IconBitmap(d.image))
                _d2d->DrawBitmap(b, r, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            break;
        case UiDraw::Photo:
            if (d.picture)
            {
                auto& e = _pictureBitmaps[d.picture.get()];
                if (!e.second)
                {
                    e.first = d.picture;
                    const auto props = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
                    _d2d->CreateBitmap(D2D1::SizeU(d.picture->w, d.picture->h), d.picture->px.data(), d.picture->w * 4, &props, &e.second);
                }
                if (e.second)
                {
                    _d2d->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
                    _d2d->DrawBitmap(e.second, D2D1::RectF(r.left + d.at.x, r.top + d.at.y, r.left + d.at.x + d.at.w, r.top + d.at.y + d.at.h), d.alpha, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC);
                    _d2d->PopAxisAlignedClip();
                }
            }
            break;
        case UiDraw::Field:
        {
            auto f = UiFormat(L"Segoe UI Variable Text", d.size, false, 0);
            IDWriteTextLayout* layout = nullptr;
            if (!f || FAILED(_dwrite->CreateTextLayout(d.text.c_str(), static_cast<UINT32>(d.text.size()), f,
                                                       d.caret >= 0 ? 100000.0f : r.right - r.left, r.bottom - r.top, &layout)))
                break;
            float shift = 0, cx = 0;
            auto at = [&](int pos) {
                float x = 0, y = 0;
                DWRITE_HIT_TEST_METRICS hm{};
                layout->HitTestTextPosition(static_cast<UINT32>(pos), FALSE, &x, &y, &hm);
                return x;
            };
            if (d.caret >= 0)
            {
                cx = at(d.caret);
                shift = std::max(0.0f, cx - (r.right - r.left) + 2);  // keep the caret in sight
            }
            _d2d->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_ALIASED);
            const float mid = (r.top + r.bottom) / 2, half = d.size * 0.72f;
            if (d.caret >= 0 && d.selFrom >= 0 && d.selFrom != d.caret)
            {
                const float a = at(std::min(d.caret, d.selFrom)), b = at(std::max(d.caret, d.selFrom));
                brush->SetColor(Rgb(0x2B5A9E));
                _d2d->FillRectangle(D2D1::RectF(r.left + a - shift, mid - half, r.left + b - shift, mid + half), brush);
                brush->SetColor(Rgb(d.color, d.alpha));
            }
            _d2d->DrawTextLayout(D2D1::Point2F(r.left - shift, r.top), layout, brush, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            if (d.caret >= 0)
                _d2d->FillRectangle(D2D1::RectF(r.left + cx - shift, mid - half, r.left + cx - shift + 1.5f, mid + half), brush);
            _d2d->PopAxisAlignedClip();
            layout->Release();
            break;
        }
        }
    }
    while (clips--> 0)
        _d2d->PopAxisAlignedClip();
}

void Renderer::DrawPage(const std::vector<UiDraw>& page, const ChromeState& chrome)
{
    if (!_d2d)
        return;
    D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(_width), static_cast<float>(_height), 0, 1 };
    _ctx->RSSetViewports(1, &vp);
    _ctx->OMSetRenderTargets(1, &_rtv, nullptr);
    DrawChrome(chrome, &page);
    Present();
}

void Renderer::DrawChrome(const ChromeState& c, const std::vector<UiDraw>* page)
{
    if (_chromeScale != c.scale)
    {
        SafeRelease(_tabText);
        SafeRelease(_icons);
        SafeRelease(_iconsSmall);
        _chromeScale = c.scale;
        _dwrite->CreateTextFormat(L"Segoe UI Variable Text", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                  DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, 12.0f * c.scale, L"es-es",
                                  &_tabText);
        if (_tabText)
        {
            _tabText->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            _tabText->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            IDWriteInlineObject* ellipsis = nullptr;
            _dwrite->CreateEllipsisTrimmingSign(_tabText, &ellipsis);
            DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
            _tabText->SetTrimming(&trim, ellipsis);
            SafeRelease(ellipsis);
        }
        for (auto [fmt, size] : { std::pair{ &_icons, 10.0f }, std::pair{ &_iconsSmall, 8.0f } })
        {
            _dwrite->CreateTextFormat(L"Segoe Fluent Icons", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size * c.scale, L"es-es",
                                      fmt);
            if (*fmt)
            {
                (*fmt)->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
                (*fmt)->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            }
        }
    }

    IDXGISurface* surface = nullptr;
    if (FAILED(_swap->GetBuffer(0, __uuidof(IDXGISurface), reinterpret_cast<void**>(&surface))))
        return;
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, _transparent ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE));
    ID2D1Bitmap1* target = nullptr;
    _d2d->CreateBitmapFromDxgiSurface(surface, &props, &target);
    SafeRelease(surface);
    if (!target)
        return;
    _d2d->SetTarget(target);
    _d2d->SetDpi(96.0f, 96.0f);  // work in physical pixels
    _d2d->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // no color fringes on icons
    _d2d->BeginDraw();

    ID2D1SolidColorBrush* brush = nullptr;
    _d2d->CreateSolidColorBrush(Rgb(BAR_BG), &brush);
    auto fill = [&](const D2D1_RECT_F& r, uint32_t color, float a = 1.0f) {
        brush->SetColor(Rgb(color, a));
        _d2d->FillRectangle(r, brush);
    };
    auto text = [&](const std::wstring& t, IDWriteTextFormat* f, const D2D1_RECT_F& r, uint32_t color, float a = 1.0f) {
        if (!f)
            return;
        brush->SetColor(Rgb(color, a));
        _d2d->DrawTextW(t.c_str(), static_cast<UINT32>(t.size()), f, r, brush,
                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
    };

    if (page)
        DrawUi(*page, brush);
    // with glass the bar lets some of it through
    const bool glass = _transparent && !page && _glass.material != MATERIAL_OPAQUE;
    const float backAlpha = glass ? _glass.opacity / 100.0f : 1.0f;
    if (glass)
        _d2d->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    fill(D2D1::RectF(0, 0, float(c.width), float(c.barH)), c.focused ? BAR_BG : BAR_BG_INACTIVE, glass ? std::min(1.0f, backAlpha * 0.5f + 0.35f) : 1.0f);
    _d2d->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);

    // panes of the active tab: a fine line between them, the one with the focus outlined in blue
    if (!page && !c.paneSeps.empty())
    {
        for (const RECT& r : c.paneSeps)
            fill(RectF(r), 0x3A3A3A, 1.0f);
        if (c.paneFocus.right > c.paneFocus.left)
        {
            const float w = std::max(1.0f, std::round(c.scale));
            const D2D1_RECT_F f = RectF(c.paneFocus);
            brush->SetColor(Rgb(0x4CA0FF));
            _d2d->DrawRectangle(D2D1::RectF(f.left + w / 2, f.top + w / 2, f.right - w / 2, f.bottom - w / 2), brush, w);
        }
    }

    // tabs: the active one takes the terminal background and joins it
    const float radius = 8.0f * c.scale;
    if (c.maxScroll)
        _d2d->PushAxisAlignedClip(RectF(c.view), D2D1_ANTIALIAS_MODE_ALIASED);
    const int nTabs = static_cast<int>(c.tabs.size());
    if (c.slotRc.right > c.slotRc.left)
    {
        // where the tab goes: dashed and rounded
        if (!_dash)
        {
            const float dashes[] = { 3.0f, 2.5f };
            _d2dFactory->CreateStrokeStyle(D2D1::StrokeStyleProperties1(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                                                        D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM),
                                           dashes, 2, &_dash);
        }
        const float line = std::max(1.0f, 1.25f * c.scale), in = 1.5f * c.scale;
        D2D1_RECT_F r = RectF(c.slotRc);
        r = D2D1::RectF(r.left + in, r.top + in, r.right - in, r.bottom - 2 * in);
        if (r.right - r.left > line)
        {
            const float rad = std::min(6.0f * c.scale, (r.right - r.left) / 2);
            brush->SetColor(Rgb(0xFFFFFF, 0.04f * c.slotAlpha));
            _d2d->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), brush);
            brush->SetColor(Rgb(0xFFFFFF, 0.45f * c.slotAlpha));
            _d2d->DrawRoundedRectangle(D2D1::RoundedRect(r, rad, rad), brush, line, _dash);
        }
    }
    const int top = c.dragTab >= 0 ? c.dragTab : c.active;
    // 1 px separators between tabs drawn flat on the bar, like Windows Terminal: none next to the
    // active, hovered or dragged one, which already stand out
    {
        const int hot = c.hover == Hit::Tab || c.hover == Hit::TabClose || c.hover == Hit::TabPanes ? c.hoverTab : -1;
        const auto flat = [&](int i) { return i != c.active && i != hot && i != c.dragTab; };
        const float w = std::max(1.0f, std::round(c.scale)), h = std::round(16.0f * c.scale);
        brush->SetColor(Rgb(0xFFFFFF, c.focused ? 0.14f : 0.09f));
        for (int i = 0; i + 1 < nTabs; ++i)
        {
            if (!flat(i) || !flat(i + 1))
                continue;
            const float x = std::round((c.tabs[i].rc.right + c.tabs[i + 1].rc.left) / 2.0f - w / 2);
            const float y = std::round((c.tabs[i].rc.top + c.tabs[i].rc.bottom - h) / 2.0f);
            if (x > c.view.left && x < c.view.right)
                _d2d->FillRectangle(D2D1::RectF(x, y, x + w, y + h), brush);
        }
    }
    for (int k = 0; k <= nTabs; ++k)
    {
        // the dragged or active tab goes over the others
        const int i = k < nTabs ? k : top;
        if (i < 0 || i >= nTabs || (k < nTabs && i == top))
            continue;
        const auto& t = c.tabs[i];
        if (c.dragFree && i == c.dragTab)
            continue;  // the only tab, pulled loose: its own little window draws it (it may go past the edges)
        if (t.rc.right <= c.view.left || t.rc.left >= c.view.right)
            continue;
        const bool active = i == c.active;
        const bool hover = c.hoverTab == i && (c.hover == Hit::Tab || c.hover == Hit::TabClose || c.hover == Hit::TabPanes);
        if (active || hover)
        {
            // rounded top corners only: a rounded rect plus a square strip at the bottom
            const D2D1_RECT_F r = RectF(t.rc);
            if (active && glass)
            {
                // the same background as the terminal under it, not on top of the bar's
                brush->SetColor(Rgb(c.bg, backAlpha));
                _d2d->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
                _d2d->PushAxisAlignedClip(D2D1::RectF(r.left, r.top, r.right, r.bottom), D2D1_ANTIALIAS_MODE_ALIASED);
                _d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom + radius), radius, radius), brush);
                _d2d->PopAxisAlignedClip();
                _d2d->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
            }
            else
            {
                const auto shape = [&](uint32_t color) {
                    brush->SetColor(Rgb(color));
                    _d2d->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush);
                    _d2d->FillRectangle(D2D1::RectF(r.left, r.bottom - radius, r.right, r.bottom), brush);
                };
                if (active && float(c.navRight) > r.left)
                {
                    // over a page's navigation (or half over it) it cannot join what is under it: a pill
                    // with all four corners round and a gap below, apart from the window's colors
                    const float gap = std::round(4.0f * c.scale);
                    brush->SetColor(Rgb(c.bg));
                    _d2d->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left, r.top, r.right, r.bottom - gap), radius, radius), brush);
                }
                else
                    shape(active ? c.bg : TAB_HOVER);
            }
        }
        const bool showClose = (active || hover) && c.floating == 0;
        D2D1_RECT_F tr = RectF(t.rc);
        tr.left += 12.0f * c.scale;
        if (auto bmp = IconBitmap(t.icon))
        {
            const float sz = 16.0f * c.scale, iy = (tr.top + tr.bottom - sz) / 2;
            _d2d->DrawBitmap(bmp, D2D1::RectF(tr.left, iy, tr.left + sz, iy + sz), active || hover ? 1.0f : 0.8f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            tr.left += sz + 8.0f * c.scale;
        }
        tr.right = showClose ? float(t.close.left) - 4.0f * c.scale : tr.right - 12.0f * c.scale;
        if (t.group && c.floating == 0)
            tr.right = std::min(tr.right, float(t.chev.left) - 4.0f * c.scale);
        text(t.title, _tabText, tr, active ? ((((c.bg >> 16) & 255) * 3 + ((c.bg >> 8) & 255) * 6 + (c.bg & 255)) > 1400 ? 0x1B1B1B : TEXT) : TEXT_DIM, c.focused || active ? 1.0f : 0.7f);
        if (t.group && c.floating == 0)
        {
            // the chevron of a tab with panes: always there, lit while its dropdown is open
            if ((c.hover == Hit::TabPanes && c.hoverTab == i) || (active && c.panesOpen))
            {
                brush->SetColor(Rgb(0xFFFFFF, 0.08f));
                _d2d->FillRoundedRectangle(D2D1::RoundedRect(RectF(t.chev), 4.0f * c.scale, 4.0f * c.scale), brush);
            }
            text(L"\xE70D", _iconsSmall, RectF(t.chev), active || hover ? TEXT : TEXT_DIM);
        }
        if (showClose)
        {
            if (hover && c.hover == Hit::TabClose)
            {
                brush->SetColor(Rgb(0xFFFFFF, 0.08f));
                _d2d->FillRoundedRectangle(D2D1::RoundedRect(RectF(t.close), 4.0f * c.scale, 4.0f * c.scale), brush);
            }
            text(L"\xE8BB", _iconsSmall, RectF(t.close), TEXT_DIM);
        }
    }

    if (c.maxScroll)
    {
        _d2d->PopAxisAlignedClip();
        struct Arrow
        {
            const RECT* rc;
            Hit hit;
            const wchar_t* glyph;
            bool on;
        } arrows[] = { { &c.left, Hit::ScrollLeft, L"\xE76B", c.canLeft() },
                       { &c.right, Hit::ScrollRight, L"\xE76C", c.canRight() } };
        for (const auto& a : arrows)
        {
            if (a.on && c.hover == a.hit)
            {
                brush->SetColor(Rgb(0xFFFFFF, 0.08f));
                _d2d->FillRectangle(RectF(*a.rc), brush);
            }
            text(a.glyph, _iconsSmall, RectF(*a.rc), TEXT_DIM, a.on ? 1.0f : 0.35f);
        }
    }

    // new tab
    if (c.hover == Hit::NewTab)
    {
        brush->SetColor(Rgb(0xFFFFFF, 0.08f));
        _d2d->FillRoundedRectangle(D2D1::RoundedRect(RectF(c.plus), 4.0f * c.scale, 4.0f * c.scale), brush);
    }
    text(L"\xE710", _icons, RectF(c.plus), TEXT_DIM);
    if (c.hover == Hit::TabMenu || c.menuOpen)
    {
        brush->SetColor(Rgb(0xFFFFFF, 0.08f));
        _d2d->FillRoundedRectangle(D2D1::RoundedRect(RectF(c.menu), 4.0f * c.scale, 4.0f * c.scale), brush);
    }
    text(L"\xE70D", _iconsSmall, RectF(c.menu), TEXT_DIM);

    // caption buttons
    struct Btn
    {
        const RECT* rc;
        Hit hit;
        const wchar_t* glyph;
    } btns[] = { { &c.minB, Hit::Min, L"\xE921" },
                 { &c.maxB, Hit::Max, c.maximized ? L"\xE923" : L"\xE922" },
                 { &c.closeB, Hit::Close, L"\xE8BB" } };
    for (const auto& b : btns)
    {
        const bool hover = c.hover == b.hit;
        const bool pressed = c.pressed == b.hit;
        if (hover || pressed)
        {
            if (b.hit == Hit::Close)
                fill(RectF(*b.rc), CLOSE_RED, pressed ? 0.8f : 1.0f);
            else
                fill(RectF(*b.rc), 0xFFFFFF, pressed ? 0.05f : 0.08f);
        }
        text(b.glyph, _icons, RectF(*b.rc), TEXT, c.focused || hover ? 1.0f : 0.6f);
    }

    if (!c.paneAsks.empty())
        DrawUi(c.paneAsks, brush, false, 0);

    if (c.ghost && !page)
    {
        // a tab shown in the place it would take as a pane: its own content blurred (it must not mix with
        // the text under it; the window itself is see-through), and a plain grey edge
        _d2d->Flush();
        ID2D1Bitmap1* copy = nullptr;
        ID2D1Effect* blur = nullptr;
        const D2D1_BITMAP_PROPERTIES1 cp = D2D1::BitmapProperties1(
            D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, _transparent ? D2D1_ALPHA_MODE_PREMULTIPLIED : D2D1_ALPHA_MODE_IGNORE));
        if (SUCCEEDED(_d2d->CreateBitmap(D2D1::SizeU(_width, _height), nullptr, 0, cp, &copy)) &&
            SUCCEEDED(copy->CopyFromBitmap(nullptr, target, nullptr)) && SUCCEEDED(_d2d->CreateEffect(CLSID_D2D1GaussianBlur, &blur)))
        {
            blur->SetInput(0, copy);
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, 3.0f * c.scale);
            blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
            _d2d->DrawImage(blur);
        }
        SafeRelease(blur);
        SafeRelease(copy);
        fill(D2D1::RectF(0, 0, float(_width), float(_height)), 0x0C0C0C, 0.3f);
        const float w = std::max(1.0f, std::round(c.scale));
        brush->SetColor(Rgb(0x6E6E6E));
        _d2d->DrawRectangle(D2D1::RectF(w / 2, w / 2, _width - w / 2, _height - w / 2), brush, w);
    }

    if (!c.overlay.empty())
    {
        // comes up a little while it appears
        _d2d->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), nullptr, D2D1_ANTIALIAS_MODE_ALIASED, D2D1::IdentityMatrix(), c.overlayOpen), nullptr);
        _d2d->SetTransform(D2D1::Matrix3x2F::Translation(0, std::round((1.0f - c.overlayOpen) * c.overlaySlide * c.scale)));
        DrawUi(c.overlay, brush, false, c.overlayScroll);
        _d2d->SetTransform(D2D1::Matrix3x2F::Identity());
        _d2d->PopLayer();
    }
    // pictures only this cache still holds (the minimaps of a dropdown already closed): their bitmaps go
    for (auto it = _pictureBitmaps.begin(); it != _pictureBitmaps.end();)
        if (it->second.first.use_count() == 1)
        {
            SafeRelease(it->second.second);
            it = _pictureBitmaps.erase(it);
        }
        else
            ++it;

    SafeRelease(brush);
    _d2d->EndDraw();
    _d2d->SetTarget(nullptr);
    SafeRelease(target);
}
