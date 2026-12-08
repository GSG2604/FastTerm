// Direct3D 11 renderer: the whole grid in one draw call.
// Cells go to the GPU as (glyph, fg, bg); a pixel shader picks the cell for each
// pixel and samples a glyph atlas. Block elements and sextants are drawn by the
// shader itself (pixel-exact, no font needed).
#pragma once
#include <windows.h>
#include <d2d1_1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "background.h"
#include "chrome.h"
#include "terminal.h"
#include "ui.h"

// one terminal of a tab with panes: its cells, its letters and where they go (client pixels)
struct PaneView
{
    const Snapshot* snap = nullptr;
    uint32_t selStart = 0, selEnd = 0;
    RECT rc{};
    std::wstring font;
    int fontPx = 16;
    int cursor = -1;  // as Draw's
};

// everything that depends on the letters: GDI fonts, glyph atlases and their caches. Several are kept
// (panes with different letters in the same frame); SetFont swaps one in.
struct FontSet
{
    std::wstring name;
    int px = 0;
    HFONT fonts[4] = {};
    HBITMAP dib = nullptr;
    uint32_t* dibBits = nullptr;
    int cellW = 8, cellH = 16, baseline = 12;
    int atlasW = 0, atlasH = 0, atlasCols = 1, atlasRows = 1, atlas2Side = 0, atlas2Cols = 1, atlas2Rows = 1;
    uint32_t nextSlot = 1, nextSlot2 = 1;
    bool atlasFull = false;
    std::vector<uint32_t> bmp;
    std::unordered_map<uint64_t, uint32_t> other;
    ID3D11Texture2D* atlas = nullptr;
    ID3D11ShaderResourceView* atlasSrv = nullptr;
    ID3D11Texture2D* atlas2 = nullptr;
    ID3D11ShaderResourceView* atlas2Srv = nullptr;
    ID3D11Texture2D* scratch = nullptr;
    ID2D1Bitmap1* scratchBmp = nullptr;
    IDWriteTextFormat* fallback[4] = {};
    IDWriteTextFormat* emoji = nullptr;
    IDWriteTextFormat* symbol = nullptr;
    unsigned long long used = 0;
};

class Renderer
{
public:
    // Can be called again after the device is lost. Falls back to WARP (drawing with the CPU).
    bool Init(HWND hwnd, const std::wstring& font, int fontPx);
    void Release();
    bool Lost();        // driver updated, GPU reset...: Init again
    void MarkLost() { _lost = true; }  // tests
    const std::wstring& Adapter() const { return _adapter; }
    void Resize(int width, int height);
    // gridTop: pixels above the grid (the tab bar); chrome: bar to draw on top, or null
    // cursor: -1 as the terminal says, 0 hidden (blinking), 4 hollow (no focus)
    void Draw(const Snapshot& s, uint32_t selStart, uint32_t selEnd, int gridTop, const ChromeState* chrome, int cursor = -1);
    // several terminals, each in its rectangle (all with the current font), then the chrome and Present
    void Draw(const std::vector<PaneView>& panes, int gridTop, const ChromeState* chrome);
    // settings page instead of a terminal
    void DrawPage(const std::vector<UiDraw>& page, const ChromeState& chrome);
    // what Draw puts behind the text
    void SetBackground(const BackImage& image, const Glass& glass);
    // swap chain with transparency; takes effect in the next Init
    void SetTransparent(bool on) { _wantTransparent = on; }
    bool Transparent() const { return _transparent; }
    int CellWidth() const { return _cellW; }
    int CellHeight() const { return _cellH; }
    void SetFont(const std::wstring& font, int fontPx);
    static void Measure(const std::wstring& font, int fontPx, int& cellW, int& cellH);
    int FontPx() const { return _fontPx; }
    const std::wstring& FontName() const { return _fontName; }

private:
    uint32_t Glyph(uint32_t ch);        // cell char + flags -> glyph word for the shader
    uint32_t Rasterize(uint32_t cp, bool bold, bool italic, bool wide);
    uint32_t RasterizeDWrite(uint32_t cell, bool bold, bool italic, bool wide, bool color);
    bool HasGlyph(uint32_t cp);
    bool CreateAtlas();
    void ClearGlyphs();
    void SwapFont(FontSet& s);      // the current letters <-> s
    void ReleaseFont(FontSet& s);
    std::vector<FontSet> _fontCache;  // letters not in use now, kept for the next frame
    unsigned long long _fontUse = 0;
    int _atlas2Side = 0;
    bool InitChrome();
    void DrawChrome(const ChromeState& c, const std::vector<UiDraw>* page);
    void Present();
    // one grid: its origin is rc's top left; full = the viewport is the whole window (it also clears the bar)
    void DrawGrid(const Snapshot& s, uint32_t selStart, uint32_t selEnd, const RECT& rc, int gridTop, bool full, int cursor);
    bool CreateDevice();
    void DrawUi(const std::vector<UiDraw>& page, ID2D1SolidColorBrush* brush, bool forget = true, float scroll = 0);
    IDWriteTextFormat* UiFormat(const std::wstring& font, float size, bool bold, int align);
    ID2D1Bitmap* IconBitmap(const Icon& icon);

    bool _lost = false;
    bool _wantTransparent = false, _transparent = false;
    IDCompositionDevice* _dcomp = nullptr;
    IDCompositionTarget* _dcompTarget = nullptr;
    IDCompositionVisual* _dcompVisual = nullptr;
    BackImage _image;
    Glass _glass;
    std::shared_ptr<const Picture> _picture;  // on the GPU now
    ID3D11Texture2D* _imageTex = nullptr;
    ID3D11ShaderResourceView* _imageSrv = nullptr;
    ID3D11SamplerState* _sampler = nullptr;
    std::wstring _adapter;
    HWND _hwnd = nullptr;
    ID3D11Device* _dev = nullptr;
    ID3D11DeviceContext* _ctx = nullptr;
    IDXGISwapChain1* _swap = nullptr;
    ID3D11RenderTargetView* _rtv = nullptr;
    ID3D11VertexShader* _vs = nullptr;
    ID3D11PixelShader* _ps = nullptr;
    ID3D11Buffer* _cb = nullptr;
    ID3D11Buffer* _cellBuf = nullptr;
    ID3D11ShaderResourceView* _cellSrv = nullptr;
    size_t _cellCap = 0;
    ID3D11Texture2D* _atlas = nullptr;
    ID3D11ShaderResourceView* _atlasSrv = nullptr;
    // second atlas, BGRA: color emoji and everything the main font lacks (DirectWrite fallback)
    static constexpr int ATLAS2 = 2048;
    ID3D11Texture2D* _atlas2 = nullptr;
    ID3D11ShaderResourceView* _atlas2Srv = nullptr;
    ID3D11Texture2D* _scratch = nullptr;  // one glyph (two cells) drawn here, then copied
    ID2D1Bitmap1* _scratchBmp = nullptr;
    int _atlas2Cols = 1, _atlas2Rows = 1;
    uint32_t _nextSlot2 = 1;
    bool _atlasFull = false;
    IDWriteTextFormat* _fallback[4] = {};  // regular, bold, italic, bold italic
    IDWriteTextFormat* _emoji = nullptr;
    IDWriteTextFormat* _symbol = nullptr;  // emoji characters shown as text
    int _width = 0, _height = 0;

    // font + atlas
    std::wstring _fontName;
    int _fontPx = 16;
    HFONT _fonts[4] = {};  // regular, bold, italic, bold italic
    HDC _dc = nullptr;
    HBITMAP _dib = nullptr;
    uint32_t* _dibBits = nullptr;
    int _cellW = 8, _cellH = 16, _baseline = 12;
    int _atlasW = 4096, _atlasH = 4096, _atlasCols = 1, _atlasRows = 1;
    uint32_t _nextSlot = 1;  // slot 0 = empty
    std::vector<uint32_t> _bmp;  // glyph word cache for plane 0, index = cp | style << 16
    std::unordered_map<uint64_t, uint32_t> _other;
    std::vector<uint32_t> _upload;
    // what _upload and the card's cell buffer hold: the snapshot of that terminal at that stamp, with these
    // glyphs (any change = everything again); a newer snapshot of it redoes only the rows newer than it
    uint64_t _shownId = 0, _shownStamp = 0, _glyphEpoch = 1, _shownEpoch = 0;
    int _shownCols = 0, _shownRows = 0;
    void GlyphRow(const Snapshot& s, int y, int x0, int x1);
    std::vector<Cell> _shownCells;  // the cells _upload was made from: a marked row is redone only where it differs
public:
    // the grid's work in the last DrawGrid, for FASTTERM_STATS: rows redone, ms of glyphs and of upload
    int lastRows = 0;
    long long lastCells = 0;  // cells redone
    double lastGlyphMs = 0, lastUploadMs = 0, lastPresentMs = 0;
private:

    // tab bar (Direct2D + DirectWrite on the same back buffer)
    ID2D1Factory1* _d2dFactory = nullptr;
    ID2D1Device* _d2dDevice = nullptr;
    ID2D1DeviceContext* _d2d = nullptr;
    ID2D1StrokeStyle1* _dash = nullptr;
    IDWriteFactory* _dwrite = nullptr;
    IDWriteTextFormat* _tabText = nullptr;
    IDWriteTextFormat* _icons = nullptr;
    IDWriteTextFormat* _iconsSmall = nullptr;
    float _chromeScale = 0;
    std::unordered_map<std::wstring, IDWriteTextFormat*> _uiFormats;
    std::unordered_map<const Picture*, std::pair<std::shared_ptr<const Picture>, ID2D1Bitmap1*>> _pictureBitmaps;
    std::unordered_map<const IconImage*, std::pair<Icon, ID2D1Bitmap1*>> _iconBitmaps;  // the Icon keeps the key alive
};
