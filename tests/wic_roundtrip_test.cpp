#include "wic_guids.h"
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <cstdio>
#include <cwchar>

using Microsoft::WRL::ComPtr;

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
    return pixels[0] == line && pixels[1] == line ? S_OK : E_FAIL;
}

int wmain(int argc, wchar_t** argv) {
    if (argc == 3 && std::wcscmp(argv[1], L"--frame-commit") == 0) {
        if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
        HMODULE codec = LoadLibraryW(argv[2]);
        HRESULT hr = codec ? CheckFrameCommit(codec) : HRESULT_FROM_WIN32(GetLastError());
        if (codec) FreeLibrary(codec);
        CoUninitialize();
        if (FAILED(hr)) std::wprintf(L"WIC frame commit failed: 0x%08lX\n", static_cast<unsigned long>(hr));
        return FAILED(hr) ? 1 : 0;
    }
    if (argc < 3) { std::wprintf(L"Usage: wic_roundtrip_test.exe <in.jb2> <out_multipage.jb2>\n"); return 1; }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
    int rc = 0;
    {
        ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            rc = 2;
        } else {
            ComPtr<IWICBitmapDecoder> dec;
            HRESULT hr = factory->CreateDecoderFromFilename(argv[1], nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
            if (FAILED(hr)) { std::wprintf(L"Input-Decode hr=0x%08X\n", hr); rc = 3; }
            else {
                ComPtr<IWICBitmapFrameDecode> f0;
                dec->GetFrame(0, &f0);

                // Ãœber WIC-Encoder eine 2-Seiten-JBIG2 schreiben
                ComPtr<IWICStream> outStream;
                ComPtr<IWICBitmapEncoder> enc;
                factory->CreateStream(&outStream);
                outStream->InitializeFromFilename(argv[2], GENERIC_WRITE);
                hr = factory->CreateEncoder(GUID_ContainerFormatJbig2, nullptr, &enc);
                if (FAILED(hr)) { std::wprintf(L"CreateEncoder(JBIG2) hr=0x%08X\n", hr); rc = 4; }
                else {
                    enc->Initialize(outStream.Get(), WICBitmapEncoderNoCache);
                    for (int p = 0; p < 2; ++p) {
                        ComPtr<IWICBitmapFrameEncode> fe;
                        enc->CreateNewFrame(&fe, nullptr);
                        fe->Initialize(nullptr);
                        fe->WriteSource(f0.Get(), nullptr);
                        fe->Commit();
                    }
                    hr = enc->Commit();
                    if (FAILED(hr)) { std::wprintf(L"Encoder Commit hr=0x%08X\n", hr); rc = 5; }
                }
            }
            // ZurÃ¼cklesen per WIC-Decoder & Seitenzahl prÃ¼fen
            if (rc == 0) {
                ComPtr<IWICBitmapDecoder> dec2;
                HRESULT hr = factory->CreateDecoderFromFilename(argv[2], nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec2);
                UINT count = 0;
                if (SUCCEEDED(hr)) dec2->GetFrameCount(&count);
                std::wprintf(L"WIC Multi-Page Roundtrip: hr=0x%08X | Seiten=%u\n", hr, count);
                if (FAILED(hr) || count != 2) rc = 6;
            }
        }
    }
    CoUninitialize();
    return rc;
}
