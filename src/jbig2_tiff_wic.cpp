#include "jbig2_tiff_wic.h"
#include "jbig2_tiff_orientation.h"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <fstream>
#include <limits>

namespace jbig2 {
namespace {

using Microsoft::WRL::ComPtr;

std::optional<uint32_t> TiffOrientation(IWICBitmapFrameDecode& frame) {
    ComPtr<IWICMetadataQueryReader> reader;
    HRESULT hr = frame.GetMetadataQueryReader(&reader);
    if (hr == WINCODEC_ERR_UNSUPPORTEDOPERATION) return 1;
    if (FAILED(hr)) return std::nullopt;
    PROPVARIANT value{};
    hr = reader->GetMetadataByName(L"/ifd/{ushort=274}", &value);
    std::optional<uint32_t> orientation;
    if (hr == WINCODEC_ERR_PROPERTYNOTFOUND) orientation = 1;
    else if (SUCCEEDED(hr) && value.vt == VT_UI2) orientation = value.uiVal;
    else if (SUCCEEDED(hr) && value.vt == VT_UI4) orientation = value.ulVal;
    PropVariantClear(&value);
    return orientation;
}

class ComApartment {
    HRESULT result_ = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
public:
    ~ComApartment() { if (SUCCEEDED(result_)) CoUninitialize(); }
    bool Ready() const { return SUCCEEDED(result_); }
};

const char* CopyTiffFrame(IWICImagingFactory& factory, IWICBitmapFrameDecode& frame,
                          Bitmap1bpp& page, std::optional<double> dpi) {
    WICPixelFormatGUID format{};
    if (FAILED(frame.GetPixelFormat(&format))) return "Cannot read TIFF pixel format";
    bool invert = false;
    if (format == GUID_WICPixelFormat1bppIndexed) {
        ComPtr<IWICPalette> palette;
        WICColor colors[2]{};
        UINT count = 0;
        if (FAILED(factory.CreatePalette(&palette)) || FAILED(frame.CopyPalette(palette.Get())) ||
            FAILED(palette->GetColors(2, colors, &count)) || count != 2)
            return "Cannot read TIFF palette";
        invert = colors[0] == 0xffffffff && colors[1] == 0xff000000;
        if (!invert && !(colors[0] == 0xff000000 && colors[1] == 0xffffffff))
            return "Expected an opaque black-and-white TIFF palette";
    } else if (format != GUID_WICPixelFormatBlackWhite) {
        return "Expected a 1-bit black-and-white TIFF page";
    }

    if (FAILED(frame.GetSize(&page.width, &page.height)) || !page.width || !page.height ||
        page.width > 65536 || page.height > 65536 ||
        uint64_t(page.width) * page.height > 256ull * 1024 * 1024)
        return "TIFF dimensions exceed the JBIG2 limits";
    page.stride = (page.width + 7) / 8;
    if (dpi) {
        page.dpi_x = page.dpi_y = *dpi;
    } else {
        double x = 0, y = 0;
        constexpr double max_dpi = std::numeric_limits<uint32_t>::max() * 0.0254;
        if (SUCCEEDED(frame.GetResolution(&x, &y))) {
            if (x > 0 && x <= max_dpi) page.dpi_x = x;
            if (y > 0 && y <= max_dpi) page.dpi_y = y;
        }
    }
    page.pixels.resize(static_cast<size_t>(page.stride) * page.height);
    if (FAILED(frame.CopyPixels(nullptr, page.stride, static_cast<UINT>(page.pixels.size()),
                                page.pixels.data())))
        return "Cannot read TIFF pixels";
    if (invert)
        for (auto& byte : page.pixels) byte ^= 0xff;
    const auto orientation = TiffOrientation(frame);
    return orientation && OrientTiffPage(page, *orientation) ? nullptr : "Unsupported TIFF orientation";
}

bool WriteGroup4Frame(IWICBitmapEncoder& encoder, Bitmap1bpp& page) {
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> options;
    if (FAILED(encoder.CreateNewFrame(&frame, &options)) || !options) return false;
    wchar_t compression_name[] = L"TiffCompressionMethod";
    PROPBAG2 property{};
    property.pstrName = compression_name;
    VARIANT value{};
    value.vt = VT_UI1;
    value.bVal = WICTiffCompressionCCITT4;
    WICPixelFormatGUID format = GUID_WICPixelFormatBlackWhite;
    return SUCCEEDED(options->Write(1, &property, &value)) &&
           SUCCEEDED(frame->Initialize(options.Get())) &&
           SUCCEEDED(frame->SetSize(page.width, page.height)) &&
           SUCCEEDED(frame->SetResolution(page.dpi_x, page.dpi_y)) &&
           SUCCEEDED(frame->SetPixelFormat(&format)) && format == GUID_WICPixelFormatBlackWhite &&
           SUCCEEDED(frame->WritePixels(page.height, page.stride,
                                        static_cast<UINT>(page.pixels.size()), page.pixels.data())) &&
           SUCCEEDED(frame->Commit());
}

} // namespace

const char* ReadTiffWic(const std::filesystem::path& path, std::vector<Bitmap1bpp>& pages,
                        std::optional<double> dpi) {
    ComApartment apartment;
    ComPtr<IWICImagingFactory> factory;
    if (!apartment.Ready() || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))))
        return "Cannot initialize Windows Imaging Component";
    ComPtr<IWICBitmapDecoder> decoder;
    GUID format{};
    UINT count = 0;
    if (FAILED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
            WICDecodeMetadataCacheOnDemand, &decoder)) ||
        FAILED(decoder->GetContainerFormat(&format)) || format != GUID_ContainerFormatTiff ||
        FAILED(decoder->GetFrameCount(&count)) || !count)
        return "Cannot open a TIFF document";
    if (pages.size() > 10000 || count > 10000 - pages.size())
        return "Too many pages for a JBIG2 document";
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(i, &frame))) return "Cannot read TIFF page";
        Bitmap1bpp page;
        if (const char* error = CopyTiffFrame(*factory.Get(), *frame.Get(), page, dpi)) return error;
        pages.push_back(std::move(page));
    }
    return nullptr;
}

const char* WriteTiffWic(const std::filesystem::path& path, const Document& document,
                         uint32_t first_page, uint32_t page_count) {
    ComApartment apartment;
    ComPtr<IWICImagingFactory> factory;
    if (!apartment.Ready() || FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.GetAddressOf()))))
        return "Cannot initialize Windows Imaging Component";
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
        FAILED(factory->CreateEncoder(GUID_ContainerFormatTiff, nullptr, &encoder)) ||
        FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)))
        return "Cannot initialize TIFF output";
    for (uint32_t i = 0; i < page_count; ++i) {
        auto page = document.DecodePage(first_page + i);
        if (!page) return "Cannot decode JBIG2 page";
        if (!WriteGroup4Frame(*encoder.Get(), *page)) return "Cannot encode TIFF Group 4 page";
    }
    STATSTG stat{};
    HGLOBAL memory = nullptr;
    if (FAILED(encoder->Commit()) || FAILED(stream->Stat(&stat, STATFLAG_NONAME)) ||
        FAILED(GetHGlobalFromStream(stream.Get(), &memory)))
        return "Cannot finish TIFF output";
    const auto* data = static_cast<const char*>(GlobalLock(memory));
    if (!data) return "Cannot access TIFF output";
    std::ofstream output(path, std::ios::binary);
    output.write(data, static_cast<std::streamsize>(stat.cbSize.QuadPart));
    output.close();
    GlobalUnlock(memory);
    return output ? nullptr : "Cannot write TIFF output";
}

} // namespace jbig2
