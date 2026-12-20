#include "wic_guids.h"
#include "jbig2_c_api.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <array>
#include <cstdio>
#include <cwchar>
#include <cstdlib>

using Microsoft::WRL::ComPtr;

static HRESULT WriteProfile(IPropertyBag2* options, ULONG profile, VARTYPE type = VT_UI4) {
    wchar_t name[] = L"Jbig2Profile";
    PROPBAG2 property{};
    property.pstrName = name;
    VARIANT value{};
    value.vt = type;
    value.ulVal = profile;
    return options->Write(1, &property, &value);
}

static HRESULT WriteTestPixels(IWICBitmapFrameEncode* frame) {
    HRESULT hr = frame->SetSize(8, 1);
    if (FAILED(hr)) return hr;
    BYTE line = 0x7F;
    return frame->WritePixels(1, 1, 1, &line);
}

static HRESULT CheckProfileOptions(IWICBitmapEncoder* encoder) {
    ComPtr<IStream> stream;
    HRESULT hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) return hr;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;
    ComPtr<IPropertyBag2> options;
    ComPtr<IWICBitmapFrameEncode> fast;
    hr = encoder->CreateNewFrame(&fast, &options);
    if (FAILED(hr) || !options) return E_FAIL;
    ULONG count = 0;
    if (FAILED(options->CountProperties(&count)) || count != 1) return E_FAIL;
    PROPBAG2 property{};
    ULONG fetched = 0;
    hr = options->GetPropertyInfo(0, 1, &property, &fetched);
    const bool advertised = fetched == 1 && property.pstrName &&
        std::wcscmp(property.pstrName, L"Jbig2Profile") == 0 && property.vt == VT_UI4;
    CoTaskMemFree(property.pstrName);
    if (FAILED(hr) || !advertised) return E_FAIL;
    property.pstrName = nullptr;
    VARIANT value{};
    HRESULT property_result = E_FAIL;
    hr = options->Read(1, &property, nullptr, &value, &property_result);
    if (FAILED(hr) || FAILED(property_result) || value.vt != VT_UI4 || value.ulVal != UINT32_MAX)
        return E_FAIL;
    if (WriteProfile(options.Get(), 17) != WINCODEC_ERR_VALUEOUTOFRANGE ||
        WriteProfile(options.Get(), 0, VT_I4) != WINCODEC_ERR_PROPERTYUNEXPECTEDTYPE)
        return E_FAIL;
    hr = WriteProfile(options.Get(), JBIG2_PROFILE_FAST);
    if (FAILED(hr)) return hr;
    hr = fast->Initialize(options.Get());
    if (FAILED(hr)) return hr;
    hr = WriteTestPixels(fast.Get());
    if (FAILED(hr)) return hr;

    // Prepare a competing frame before the first frame commits.
    ComPtr<IWICBitmapFrameEncode> balanced;
    options.Reset();
    hr = encoder->CreateNewFrame(&balanced, &options);
    if (FAILED(hr)) return hr;
    hr = WriteProfile(options.Get(), JBIG2_PROFILE_BALANCED);
    if (FAILED(hr)) return hr;
    hr = balanced->Initialize(options.Get());
    if (FAILED(hr)) return hr;
    hr = WriteTestPixels(balanced.Get());
    if (FAILED(hr)) return hr;
    hr = fast->Commit();
    if (FAILED(hr)) return hr;
    if (balanced->Commit() != WINCODEC_ERR_WRONGSTATE) return E_FAIL;

    // Reinitialization clears the document profile and invalidates outstanding frames.
    stream.Reset();
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) return hr;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;
    if (balanced->Commit() != WINCODEC_ERR_WRONGSTATE) return E_FAIL;
    balanced.Reset();
    hr = encoder->CreateNewFrame(&balanced, nullptr);
    if (FAILED(hr)) return hr;
    hr = balanced->Initialize(options.Get());
    if (FAILED(hr)) return hr;
    hr = WriteTestPixels(balanced.Get());
    if (FAILED(hr)) return hr;
    hr = balanced->Commit();
    return FAILED(hr) ? hr : encoder->Commit();
}

static HRESULT CheckFrameCommit(HMODULE codec) {
    using GetClassObject = HRESULT (STDAPICALLTYPE*)(REFCLSID, REFIID, void**);
    auto get_class_object = reinterpret_cast<GetClassObject>(GetProcAddress(codec, "DllGetClassObject"));
    if (!get_class_object) return E_FAIL;
    ComPtr<IClassFactory> factory;
    HRESULT hr = get_class_object(CLSID_Jbig2Encoder, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&encoder));
    if (FAILED(hr)) return hr;
    ComPtr<IStream> stream;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) return hr;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapFrameEncode> frame;
    hr = encoder->CreateNewFrame(&frame, nullptr);
    if (FAILED(hr)) return hr;
    hr = frame->Initialize(nullptr);
    if (FAILED(hr)) return hr;
    hr = frame->SetSize(8, 2);
    if (FAILED(hr)) return hr;
    WICPixelFormatGUID pixel_format = GUID_WICPixelFormatBlackWhite;
    hr = frame->SetPixelFormat(&pixel_format);
    if (FAILED(hr)) return hr;
    if (frame->Commit() != WINCODEC_ERR_WRONGSTATE) return E_FAIL;
    BYTE line = 0x7F;
    hr = frame->WritePixels(1, 1, 1, &line);
    if (FAILED(hr)) return hr;
    if (frame->Commit() != WINCODEC_ERR_WRONGSTATE) return E_FAIL;
    hr = frame->WritePixels(1, 1, 1, &line);
    if (FAILED(hr)) return hr;
    hr = frame->Commit();
    if (FAILED(hr)) return hr;
    hr = encoder->Commit();
    if (FAILED(hr)) return hr;

    factory.Reset();
    hr = get_class_object(CLSID_Jbig2Decoder, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateInstance(nullptr, IID_PPV_ARGS(&decoder));
    if (FAILED(hr)) return hr;
    hr = stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;
    hr = decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand);
    if (FAILED(hr)) return hr;
    UINT frames = 0;
    hr = decoder->GetFrameCount(&frames);
    if (FAILED(hr) || frames != 1) return E_FAIL;
    ComPtr<IWICBitmapFrameDecode> decoded;
    hr = decoder->GetFrame(0, &decoded);
    if (FAILED(hr)) return hr;
    BYTE pixels[2]{};
    hr = decoded->CopyPixels(nullptr, 1, 2, pixels);
    if (FAILED(hr)) return hr;
    if (pixels[0] != line || pixels[1] != line) return E_FAIL;
    return CheckProfileOptions(encoder.Get());
}

static HRESULT CheckSourceFormats() {
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatJbig2, nullptr, &encoder);
    if (FAILED(hr)) return hr;
    ComPtr<IStream> stream;
    hr = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
    if (FAILED(hr)) return hr;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;

    constexpr UINT width = 13, height = 3, stride = 2;
    constexpr std::array<BYTE, stride * height> expected{0x81, 0x37, 0x5a, 0xaf, 0x00, 0xbf};
    constexpr WICColor black = 0xff000000, white = 0xffffffff;
    auto apply_palette = [&](IWICBitmap& bitmap, std::array<WICColor, 2> colors) -> HRESULT {
        ComPtr<IWICPalette> palette;
        HRESULT result = factory->CreatePalette(&palette);
        if (FAILED(result)) return result;
        result = palette->InitializeCustom(colors.data(), 2);
        return FAILED(result) ? result : bitmap.SetPalette(palette.Get());
    };

    for (UINT index = 0; index < 3; ++index) {
        ComPtr<IWICBitmapFrameEncode> frame;
        hr = encoder->CreateNewFrame(&frame, nullptr);
        if (FAILED(hr)) return hr;
        hr = frame->Initialize(nullptr);
        if (FAILED(hr)) return hr;
        auto requested = GUID_WICPixelFormat24bppRGB;
        hr = frame->SetPixelFormat(&requested);
        if (FAILED(hr) || requested != GUID_WICPixelFormatBlackWhite) return E_FAIL;

        if (index == 0) {
            for (const auto& format : {GUID_WICPixelFormat24bppRGB, GUID_WICPixelFormat8bppGray}) {
                ComPtr<IWICBitmap> unsupported;
                hr = factory->CreateBitmap(8, 2, format, WICBitmapCacheOnLoad, &unsupported);
                if (FAILED(hr)) return hr;
                if (frame->WriteSource(unsupported.Get(), nullptr) != WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT)
                    return E_FAIL;
            }
            ComPtr<IWICBitmap> indexed;
            hr = factory->CreateBitmap(8, 2, GUID_WICPixelFormat1bppIndexed, WICBitmapCacheOnLoad, &indexed);
            if (FAILED(hr)) return hr;
            for (const auto& colors : {std::array<WICColor, 2>{black, 0xff00ff00},
                                       std::array<WICColor, 2>{0x80000000, white},
                                       std::array<WICColor, 2>{black, black}}) {
                hr = apply_palette(*indexed.Get(), colors);
                if (FAILED(hr)) return hr;
                if (frame->WriteSource(indexed.Get(), nullptr) != WINCODEC_ERR_UNSUPPORTEDPIXELFORMAT)
                    return E_FAIL;
            }
        }

        auto data = expected;
        const bool reversed = index == 2;
        if (reversed)
            for (auto& byte : data) byte ^= 0xff;
        ComPtr<IWICBitmap> input;
        hr = factory->CreateBitmapFromMemory(width, height,
                index ? GUID_WICPixelFormat1bppIndexed : GUID_WICPixelFormatBlackWhite,
                stride, static_cast<UINT>(data.size()), data.data(), &input);
        if (FAILED(hr)) return hr;
        if (index) {
            hr = apply_palette(*input.Get(), reversed ? std::array<WICColor, 2>{white, black}
                                                       : std::array<WICColor, 2>{black, white});
            if (FAILED(hr)) return hr;
        }
        hr = frame->WriteSource(input.Get(), nullptr);
        if (FAILED(hr)) return hr;
        hr = frame->Commit();
        if (FAILED(hr)) return hr;
    }

    hr = encoder->Commit();
    if (FAILED(hr)) return hr;
    hr = stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) return hr;
    UINT count = 0;
    if (FAILED(decoder->GetFrameCount(&count)) || count != 3) return E_FAIL;
    for (UINT index = 0; index < count; ++index) {
        ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(index, &frame);
        if (FAILED(hr)) return hr;
        UINT w = 0, h = 0;
        if (FAILED(frame->GetSize(&w, &h)) || w != width || h != height) return E_FAIL;
        std::array<BYTE, stride * height> pixels{};
        hr = frame->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data());
        if (FAILED(hr)) return hr;
        for (UINT y = 0; y < height; ++y) {
            const UINT pos = y * stride;
            if (pixels[pos] != expected[pos] || ((pixels[pos + 1] ^ expected[pos + 1]) & 0xf8u))
                return E_FAIL;
        }
    }
    return S_OK;
}

static HRESULT CheckRegisteredRoundtrip(const wchar_t* input, const wchar_t* output, ULONG profile) {
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapDecoder> decoder;
    hr = factory->CreateDecoderFromFilename(input, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapFrameDecode> source;
    hr = decoder->GetFrame(0, &source);
    if (FAILED(hr)) return hr;

    ComPtr<IWICStream> stream;
    hr = factory->CreateStream(&stream);
    if (FAILED(hr)) return hr;
    hr = stream->InitializeFromFilename(output, GENERIC_WRITE);
    if (FAILED(hr)) return hr;
    ComPtr<IWICBitmapEncoder> encoder;
    hr = factory->CreateEncoder(GUID_ContainerFormatJbig2, nullptr, &encoder);
    if (FAILED(hr)) return hr;
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) return hr;
    for (int page = 0; page < 2; ++page) {
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> options;
        hr = encoder->CreateNewFrame(&frame, &options);
        if (FAILED(hr)) return hr;
        if (page == 0 && profile != UINT32_MAX) {
            if (!options) return E_FAIL;
            hr = WriteProfile(options.Get(), profile);
            if (FAILED(hr)) return hr;
        }
        hr = frame->Initialize(options.Get());
        if (FAILED(hr)) return hr;
        hr = frame->WriteSource(source.Get(), nullptr);
        if (FAILED(hr)) return hr;
        hr = frame->Commit();
        if (FAILED(hr)) return hr;
    }
    hr = encoder->Commit();
    if (FAILED(hr)) return hr;
    encoder.Reset();
    stream.Reset();

    decoder.Reset();
    hr = factory->CreateDecoderFromFilename(output, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder);
    if (FAILED(hr)) return hr;
    UINT count = 0;
    hr = decoder->GetFrameCount(&count);
    if (FAILED(hr)) return hr;
    std::wprintf(L"WIC multipage roundtrip: %u pages\n", count);
    return count == 2 ? S_OK : E_FAIL;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 2 && std::wcscmp(argv[1], L"--source-formats") == 0) {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
        const HRESULT hr = CheckSourceFormats();
        CoUninitialize();
        if (FAILED(hr)) std::wprintf(L"WIC source format test failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return FAILED(hr) ? 1 : 0;
    }
    if (argc == 3 && std::wcscmp(argv[1], L"--frame-commit") == 0) {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
        HMODULE codec = LoadLibraryW(argv[2]);
        HRESULT hr = codec ? CheckFrameCommit(codec) : HRESULT_FROM_WIN32(GetLastError());
        if (codec) FreeLibrary(codec);
        CoUninitialize();
        if (FAILED(hr)) std::wprintf(L"WIC frame commit failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return FAILED(hr) ? 1 : 0;
    }
    if (argc < 3 || argc > 4) {
        std::wprintf(L"Usage: wic_roundtrip_test.exe <in.jb2> <out_multipage.jb2> [profile-flags]\n");
        return 1;
    }
    ULONG profile = UINT32_MAX;
    if (argc == 4) {
        wchar_t* end = nullptr;
        profile = std::wcstoul(argv[3], &end, 10);
        if (end == argv[3] || *end != L'\0') return 1;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
    const HRESULT hr = CheckRegisteredRoundtrip(argv[1], argv[2], profile);
    CoUninitialize();
    if (FAILED(hr)) std::wprintf(L"WIC roundtrip failed: 0x%08lX\n", static_cast<unsigned long>(hr));
    return FAILED(hr) ? 1 : 0;
}
