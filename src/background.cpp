#include "background.h"

#include <windows.h>
#include <wincodec.h>

#include <algorithm>
#include <map>
#include <mutex>

#include "settings.h"

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace
{
    constexpr UINT MAX_SIDE = 2560;  // larger photos are reduced: no screen needs more here

    template<typename T>
    struct Ptr
    {
        T* p = nullptr;
        ~Ptr()
        {
            if (p)
                p->Release();
        }
        T** operator&() { return &p; }
        T* operator->() const { return p; }
        operator T*() const { return p; }
    };

    std::shared_ptr<const Picture> Decode(const std::wstring& path)
    {
        const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::shared_ptr<const Picture> result;
        {
            Ptr<IWICImagingFactory> f;
            Ptr<IWICBitmapDecoder> dec;
            Ptr<IWICBitmapFrameDecode> frame;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
                SUCCEEDED(f->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
                SUCCEEDED(dec->GetFrame(0, &frame)))
            {
                UINT w = 0, h = 0;
                frame->GetSize(&w, &h);
                // photos from phones say how they are turned
                WICBitmapTransformOptions turn = WICBitmapTransformRotate0;
                Ptr<IWICMetadataQueryReader> meta;
                if (SUCCEEDED(frame->GetMetadataQueryReader(&meta)))
                {
                    PROPVARIANT v;
                    PropVariantInit(&v);
                    if (SUCCEEDED(meta->GetMetadataByName(L"/app1/ifd/{ushort=274}", &v)) && v.vt == VT_UI2)
                        switch (v.uiVal)
                        {
                        case 3: turn = WICBitmapTransformRotate180; break;
                        case 6: turn = WICBitmapTransformRotate90; break;
                        case 8: turn = WICBitmapTransformRotate270; break;
                        }
                    PropVariantClear(&v);
                }
                const double k = std::min(1.0, double(MAX_SIDE) / std::max(1u, std::max(w, h)));
                const UINT sw = std::max(1u, UINT(w * k)), sh = std::max(1u, UINT(h * k));
                Ptr<IWICBitmapScaler> scaled;
                Ptr<IWICFormatConverter> conv;
                Ptr<IWICBitmap> mem;
                Ptr<IWICBitmapFlipRotator> rot;
                if (SUCCEEDED(f->CreateBitmapScaler(&scaled)) &&
                    SUCCEEDED(scaled->Initialize(frame, sw, sh, WICBitmapInterpolationModeFant)) &&
                    SUCCEEDED(f->CreateFormatConverter(&conv)) &&
                    SUCCEEDED(conv->Initialize(scaled, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                               WICBitmapPaletteTypeCustom)) &&
                    SUCCEEDED(f->CreateBitmapFromSource(conv, WICBitmapCacheOnLoad, &mem)) &&
                    SUCCEEDED(f->CreateBitmapFlipRotator(&rot)) && SUCCEEDED(rot->Initialize(mem, turn)))
                {
                    auto pic = std::make_shared<Picture>();
                    UINT rw = 0, rh = 0;
                    rot->GetSize(&rw, &rh);
                    pic->w = static_cast<int>(rw);
                    pic->h = static_cast<int>(rh);
                    pic->px.resize(static_cast<size_t>(rw) * rh);
                    if (SUCCEEDED(rot->CopyPixels(nullptr, rw * 4, static_cast<UINT>(pic->px.size() * 4),
                                                  reinterpret_cast<BYTE*>(pic->px.data()))))
                        result = pic;
                }
            }
        }
        if (SUCCEEDED(co))
            CoUninitialize();
        return result;
    }
}

std::shared_ptr<const Picture> LoadPicture(const std::wstring& file)
{
    if (file.empty())
        return nullptr;
    struct Entry
    {
        uint64_t time = 0;
        std::shared_ptr<const Picture> pic;
    };
    static std::mutex lock;
    static std::map<std::wstring, Entry> cache;
    const std::wstring path = ExpandVars(file);
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        return nullptr;
    const uint64_t time = (uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
    std::lock_guard g(lock);
    const auto it = cache.find(path);
    if (it != cache.end() && it->second.time == time)
        return it->second.pic;
    // forget what nobody shows any more
    for (auto e = cache.begin(); e != cache.end();)
        e = e->second.pic.use_count() <= 1 ? cache.erase(e) : std::next(e);
    auto pic = Decode(path);
    cache[path] = { time, pic };
    return pic;
}

PlaceRect PlaceImage(const BackImage& b, float iw, float ih, float boxW, float boxH)
{
    PlaceRect r;
    if (iw <= 0 || ih <= 0)
        return r;
    const float z = std::clamp(b.zoom, 5, 1000) / 100.0f;
    if (b.fit == FIT_STRETCH)
        r.w = boxW * z, r.h = boxH * z;
    else
    {
        const float k = (b.fit == FIT_CONTAIN ? std::min(boxW / iw, boxH / ih) : std::max(boxW / iw, boxH / ih)) * z;
        r.w = iw * k;
        r.h = ih * k;
    }
    r.x = (boxW - r.w) * b.x / 100.0f;
    r.y = (boxH - r.h) * b.y / 100.0f;
    return r;
}
