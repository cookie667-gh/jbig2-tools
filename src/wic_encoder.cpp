#include "jbig2_core.h"
#include "jbig2_encode_profiles.h"
#include "wic_guids.h"
#include <wincodec.h>
#include <oleauto.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <new>
#include <vector>

using Microsoft::WRL::ClassicCom;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;

extern std::atomic<long> g_comObjects;

namespace {

constexpr wchar_t kProfileName[] = L"Jbig2Profile";
constexpr ULONG kInheritProfile = UINT32_MAX;

bool IsProfileProperty(const PROPBAG2& property) {
    return property.pstrName ? std::wcscmp(property.pstrName, kProfileName) == 0 : property.dwHint == 1;
}

HRESULT GetProfile(const VARIANT& value, ULONG& profile) {
    if (value.vt != VT_UI4) return WINCODEC_ERR_PROPERTYUNEXPECTEDTYPE;
    switch (value.ulVal) {
        case kInheritProfile:
        case JBIG2_PROFILE_BALANCED:
        case JBIG2_PROFILE_FAST:
        case JBIG2_PROFILE_LOSSY_SAFE:
        case JBIG2_PROFILE_HALFTONE:
            profile = value.ulVal;
            return S_OK;
        default:
            return WINCODEC_ERR_VALUEOUTOFRANGE;
    }
}

class Jbig2EncoderOptions final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IPropertyBag2> {
    std::atomic<ULONG> profile_{kInheritProfile};

public:
    Jbig2EncoderOptions() { g_comObjects.fetch_add(1, std::memory_order_relaxed); }
    ~Jbig2EncoderOptions() override { g_comObjects.fetch_sub(1, std::memory_order_acq_rel); }

    IFACEMETHODIMP Read(ULONG count, PROPBAG2* properties, IErrorLog*, VARIANT* values, HRESULT* errors) override {
        if (count && (!properties || !values || !errors)) return E_INVALIDARG;
        const ULONG profile = profile_.load(std::memory_order_relaxed);
        HRESULT result = S_OK;
        for (ULONG i = 0; i < count; ++i) {
            VariantInit(&values[i]);
            if (IsProfileProperty(properties[i])) {
                values[i].vt = VT_UI4;
                values[i].ulVal = profile;
                errors[i] = S_OK;
            } else {
                errors[i] = WINCODEC_ERR_PROPERTYNOTFOUND;
                result = E_FAIL;
            }
        }
        return result;
    }

    IFACEMETHODIMP Write(ULONG count, PROPBAG2* properties, VARIANT* values) override {
        if (count == 0) return S_OK;
        if (!properties || !values) return E_INVALIDARG;
        ULONG profile = kInheritProfile;
        for (ULONG i = 0; i < count; ++i) {
            if (!IsProfileProperty(properties[i])) return WINCODEC_ERR_PROPERTYNOTFOUND;
            const HRESULT hr = GetProfile(values[i], profile);
            if (FAILED(hr)) return hr;
        }
        profile_.store(profile, std::memory_order_relaxed);
        return S_OK;
    }

    IFACEMETHODIMP CountProperties(ULONG* count) override {
        if (!count) return E_INVALIDARG;
        *count = 1;
        return S_OK;
    }

    IFACEMETHODIMP GetPropertyInfo(ULONG first, ULONG count, PROPBAG2* properties, ULONG* fetched) override {
        if (!fetched || (count && !properties)) return E_INVALIDARG;
        *fetched = 0;
        if (first != 0 || count == 0) return S_OK;
        auto* name = static_cast<LPOLESTR>(CoTaskMemAlloc(sizeof(kProfileName)));
        if (!name) return E_OUTOFMEMORY;
        std::memcpy(name, kProfileName, sizeof(kProfileName));
        properties[0] = {};
        properties[0].dwType = PROPBAG2_TYPE_DATA;
        properties[0].vt = VT_UI4;
        properties[0].dwHint = 1;
        properties[0].pstrName = name;
        *fetched = 1;
        return S_OK;
    }

    IFACEMETHODIMP LoadObject(LPCOLESTR, DWORD, IUnknown*, IErrorLog*) override { return E_NOTIMPL; }
};

struct SharedEncoderState {
    std::mutex mtx;
    std::vector<jbig2::Bitmap1bpp> pages;
    ULONG profile = JBIG2_PROFILE_DEFAULT;
    uint64_t generation = 0;
    bool committed = false;
};

class Jbig2FrameEncode final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IWICBitmapFrameEncode> {
    std::shared_ptr<SharedEncoderState> state_;
    uint64_t generation_;
    jbig2::Bitmap1bpp bmp_;
    ULONG profile_ = kInheritProfile;
    UINT cur_line_ = 0;
    bool initialized_ = false;
    bool size_set_ = false;
    bool resolution_set_ = false;
    bool committed_ = false;

public:
    Jbig2FrameEncode(std::shared_ptr<SharedEncoderState> st, uint64_t generation)
        : state_(std::move(st)), generation_(generation) {
        g_comObjects.fetch_add(1, std::memory_order_relaxed);
    }
    ~Jbig2FrameEncode() override {
        g_comObjects.fetch_sub(1, std::memory_order_acq_rel);
    }

    IFACEMETHODIMP Initialize(IPropertyBag2* options) override {
        if (initialized_) return WINCODEC_ERR_WRONGSTATE;
        if (options) {
            PROPBAG2 property{};
            property.pstrName = const_cast<LPOLESTR>(kProfileName);
            property.vt = VT_UI4;
            VARIANT value{};
            HRESULT error = S_OK;
            const HRESULT read = options->Read(1, &property, nullptr, &value, &error);
            HRESULT hr = FAILED(error) ? error : read;
            if (SUCCEEDED(hr)) hr = GetProfile(value, profile_);
            VariantClear(&value);
            if (FAILED(hr) && hr != WINCODEC_ERR_PROPERTYNOTFOUND && hr != DISP_E_MEMBERNOTFOUND)
                return hr;
        }
        initialized_ = true;
        return S_OK;
    }
    IFACEMETHODIMP SetSize(UINT uiWidth, UINT uiHeight) override {
        if (!initialized_) return WINCODEC_ERR_NOTINITIALIZED;
        if (uiWidth == 0 || uiHeight == 0 || uiWidth > 65536 || uiHeight > 65536) return E_INVALIDARG;
        bmp_.width  = uiWidth;
        bmp_.height = uiHeight;
        bmp_.stride = (uiWidth + 7) / 8;
        bmp_.pixels.assign(static_cast<size_t>(bmp_.stride) * bmp_.height, 0xFF);
        cur_line_ = 0;
        size_set_ = true;
        return S_OK;
    }
    IFACEMETHODIMP SetResolution(double dpiX, double dpiY) override {
        if (!initialized_) return WINCODEC_ERR_NOTINITIALIZED;
        bmp_.dpi_x = dpiX > 0.0 ? dpiX : 96.0;
        bmp_.dpi_y = dpiY > 0.0 ? dpiY : 96.0;
        resolution_set_ = true;
        return S_OK;
    }
    IFACEMETHODIMP SetPixelFormat(WICPixelFormatGUID* pPixelFormat) override {
        if (!pPixelFormat) return E_INVALIDARG;
        *pPixelFormat = GUID_WICPixelFormatBlackWhite;
        return S_OK;
    }
    IFACEMETHODIMP SetColorContexts(UINT, IWICColorContext**) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    IFACEMETHODIMP SetPalette(IWICPalette*) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    IFACEMETHODIMP SetThumbnail(IWICBitmapSource*) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }

    IFACEMETHODIMP WritePixels(UINT lineCount, UINT cbStride, UINT cbBufferSize, BYTE* pbPixels) override {
        if (!initialized_ || !size_set_) return WINCODEC_ERR_NOTINITIALIZED;
        if (committed_) return WINCODEC_ERR_WRONGSTATE;
        if (!pbPixels) return E_INVALIDARG;
        if (lineCount == 0) return S_OK;
        if (lineCount > bmp_.height - cur_line_) return E_INVALIDARG;

        const uint64_t min_buf = static_cast<uint64_t>(cbStride) * (lineCount - 1) + bmp_.stride;
        if (cbStride < bmp_.stride || cbBufferSize < min_buf) return WINCODEC_ERR_INSUFFICIENTBUFFER;

        for (UINT y = 0; y < lineCount; ++y) {
            std::memcpy(bmp_.pixels.data() + static_cast<size_t>(cur_line_ + y) * bmp_.stride,
                        pbPixels + static_cast<size_t>(y) * cbStride, bmp_.stride);
        }
        cur_line_ += lineCount;
        return S_OK;
    }

    IFACEMETHODIMP WriteSource(IWICBitmapSource* pIBitmapSource, WICRect* prc) override {
        if (!initialized_) return WINCODEC_ERR_NOTINITIALIZED;
        if (committed_) return WINCODEC_ERR_WRONGSTATE;
        if (!pIBitmapSource) return E_INVALIDARG;

        WICPixelFormatGUID format{};
        HRESULT hr = pIBitmapSource->GetPixelFormat(&format);
        if (FAILED(hr)) return hr;
        bool invert = false;
        if (format == GUID_WICPixelFormat1bppIndexed) {
            ComPtr<IWICImagingFactory> factory;
            hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
            if (FAILED(hr)) return hr;
            ComPtr<IWICPalette> palette;
            hr = factory->CreatePalette(&palette);
            if (FAILED(hr)) return hr;
            hr = pIBitmapSource->CopyPalette(palette.Get());
            if (FAILED(hr)) return hr;
            UINT count = 0;
            hr = palette->GetColorCount(&count);
            if (FAILED(hr)) return hr;
            if (count != 2) return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
            WICColor colors[2]{};
            hr = palette->GetColors(2, colors, &count);
            if (FAILED(hr)) return hr;
            constexpr WICColor black = 0xff000000, white = 0xffffffff;
            invert = colors[0] == white && colors[1] == black;
            if (count != 2 || (!invert && !(colors[0] == black && colors[1] == white)))
                return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
        } else if (format != GUID_WICPixelFormatBlackWhite) {
            return WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT;
        }

        UINT sw = 0, sh = 0;
        hr = pIBitmapSource->GetSize(&sw, &sh);
        if (FAILED(hr)) return hr;

        WICRect rc = prc ? *prc : WICRect{ 0, 0, static_cast<INT>(sw), static_cast<INT>(sh) };
        if (rc.X < 0 || rc.Y < 0 || rc.Width <= 0 || rc.Height <= 0 ||
            static_cast<int64_t>(rc.X) + rc.Width > static_cast<int64_t>(sw) ||
            static_cast<int64_t>(rc.Y) + rc.Height > static_cast<int64_t>(sh))
            return E_INVALIDARG;

        if (!size_set_) {
            hr = SetSize(static_cast<UINT>(rc.Width), static_cast<UINT>(rc.Height));
            if (FAILED(hr)) return hr;
        } else if (static_cast<UINT>(rc.Width) != bmp_.width || static_cast<UINT>(rc.Height) != bmp_.height) {
            return E_INVALIDARG;
        }
        cur_line_ = 0;
        hr = pIBitmapSource->CopyPixels(&rc, bmp_.stride, static_cast<UINT>(bmp_.pixels.size()), bmp_.pixels.data());
        if (FAILED(hr)) return hr;
        if (invert)
            for (auto& byte : bmp_.pixels) byte ^= 0xff;

        double dx = 96.0, dy = 96.0;
        if (!resolution_set_ && SUCCEEDED(pIBitmapSource->GetResolution(&dx, &dy))) {
            bmp_.dpi_x = dx; bmp_.dpi_y = dy;
        }
        cur_line_ = bmp_.height;
        return S_OK;
    }

    IFACEMETHODIMP Commit() override {
        if (!initialized_ || !size_set_ || committed_ || cur_line_ != bmp_.height)
            return WINCODEC_ERR_WRONGSTATE;
        std::scoped_lock lock(state_->mtx);
        if (state_->committed || generation_ != state_->generation) return WINCODEC_ERR_WRONGSTATE;
        const bool first = state_->pages.empty();
        if (!first && profile_ != kInheritProfile && profile_ != state_->profile)
            return WINCODEC_ERR_WRONGSTATE;
        try {
            state_->pages.push_back(std::move(bmp_));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
        if (first && profile_ != kInheritProfile) state_->profile = profile_;
        committed_ = true;
        return S_OK;
    }

    IFACEMETHODIMP GetMetadataQueryWriter(IWICMetadataQueryWriter** pp) override {
        if (pp) *pp = nullptr;
        return WINCODEC_ERR_UNSUPPORTEDOPERATION;
    }
};

class Jbig2BitmapEncoder final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IWICBitmapEncoder> {
    std::shared_ptr<SharedEncoderState> state_ = std::make_shared<SharedEncoderState>();
    ComPtr<IStream> stream_;

public:
    Jbig2BitmapEncoder() { g_comObjects.fetch_add(1, std::memory_order_relaxed); }
    ~Jbig2BitmapEncoder() override { g_comObjects.fetch_sub(1, std::memory_order_acq_rel); }

    IFACEMETHODIMP Initialize(IStream* pIStream, WICBitmapEncoderCacheOption) override {
        if (!pIStream) return E_INVALIDARG;
        std::scoped_lock lock(state_->mtx);
        stream_ = pIStream;
        state_->pages.clear();
        state_->profile = JBIG2_PROFILE_DEFAULT;
        ++state_->generation;
        state_->committed = false;
        return S_OK;
    }
    IFACEMETHODIMP GetContainerFormat(GUID* pguid) override {
        if (!pguid) return E_INVALIDARG;
        *pguid = GUID_ContainerFormatJbig2;
        return S_OK;
    }
    IFACEMETHODIMP GetEncoderInfo(IWICBitmapEncoderInfo** ppIEncoderInfo) override {
        if (!ppIEncoderInfo) return E_INVALIDARG;
        *ppIEncoderInfo = nullptr;
        ComPtr<IWICImagingFactory> factory;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (FAILED(hr)) return hr;
        ComPtr<IWICComponentInfo> comp;
        hr = factory->CreateComponentInfo(CLSID_Jbig2Encoder, &comp);
        return SUCCEEDED(hr) ? comp.CopyTo(ppIEncoderInfo) : hr;
    }
    IFACEMETHODIMP SetColorContexts(UINT, IWICColorContext**) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    IFACEMETHODIMP SetPalette(IWICPalette*) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    IFACEMETHODIMP SetThumbnail(IWICBitmapSource*) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }
    IFACEMETHODIMP SetPreview(IWICBitmapSource*) override { return WINCODEC_ERR_UNSUPPORTEDOPERATION; }

    IFACEMETHODIMP CreateNewFrame(IWICBitmapFrameEncode** ppIFrameEncode, IPropertyBag2** ppIEncoderOptions) override {
        if (!ppIFrameEncode) return E_INVALIDARG;
        *ppIFrameEncode = nullptr;
        if (ppIEncoderOptions) *ppIEncoderOptions = nullptr;
        std::scoped_lock lock(state_->mtx);
        if (!stream_) return WINCODEC_ERR_NOTINITIALIZED;
        auto frame = Make<Jbig2FrameEncode>(state_, state_->generation);
        if (!frame) return E_OUTOFMEMORY;
        if (ppIEncoderOptions) {
            auto options = Make<Jbig2EncoderOptions>();
            if (!options) return E_OUTOFMEMORY;
            *ppIEncoderOptions = options.Detach();
        }
        *ppIFrameEncode = frame.Detach();
        return S_OK;
    }

    IFACEMETHODIMP Commit() override {
        std::scoped_lock lock(state_->mtx);
        if (!stream_ || state_->committed || state_->pages.empty()) return WINCODEC_ERR_WRONGSTATE;

        std::vector<uint8_t> encoded;
        try {
            encoded = jbig2::EncodeLosslessDocument(state_->pages,
                jbig2::detail::OptionsFromFlags(static_cast<int>(state_->profile)));
        } catch (const std::bad_alloc&) {
            return E_OUTOFMEMORY;
        } catch (...) {
            return E_FAIL;
        }
        if (encoded.empty()) return E_FAIL;

        size_t offset = 0;
        while (offset < encoded.size()) {
            const ULONG chunk = static_cast<ULONG>(std::min<size_t>(encoded.size() - offset, 0x1000000u));
            ULONG written = 0;
            HRESULT hr = stream_->Write(encoded.data() + offset, chunk, &written);
            if (FAILED(hr) || written == 0) return FAILED(hr) ? hr : WINCODEC_ERR_STREAMWRITE;
            offset += written;
        }
        state_->committed = true;
        return S_OK;
    }

    IFACEMETHODIMP GetMetadataQueryWriter(IWICMetadataQueryWriter** pp) override {
        if (pp) *pp = nullptr;
        return WINCODEC_ERR_UNSUPPORTEDOPERATION;
    }
};

} // namespace

HRESULT CreateJbig2BitmapEncoder(REFIID riid, void** ppv) {
    if (!ppv) return E_INVALIDARG;
    *ppv = nullptr;
    auto enc = Make<Jbig2BitmapEncoder>();
    return enc ? enc.CopyTo(riid, ppv) : E_OUTOFMEMORY;
}
