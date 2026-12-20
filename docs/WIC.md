# Windows WIC encoder options

A WIC host opens the registered encoder via `IWICImagingFactory::CreateEncoder` using `GUID_ContainerFormatJbig2`. It initializes the encoder with a destination `IStream`. The WIC interfaces and the C API exports are both implemented by `jbig2_wic.dll`.

## Choosing a profile

Ask `IWICBitmapEncoder::CreateNewFrame` for the frame and its `IPropertyBag2`. Write `Jbig2Profile` as a `VT_UI4` before calling `IWICBitmapFrameEncode::Initialize`. The profile numbers match the macros in `jbig2_c_api.h`.

| Value | Profile |
|---:|---|
| 0 | `balanced` |
| 16 | `fast` |
| 6 | `lossy-safe` |
| 8 | `halftone` |
| `UINT32_MAX` | Inherit the document profile |

The first successfully committed frame sets the document profile. Its inherited value resolves to `balanced`. Later frames inherit by default and may explicitly repeat the same setting. An explicitly different setting returns `WINCODEC_ERR_WRONGSTATE` from the frame's `Commit` and the page is left out of the document. Option values are read when the frame is initialized. A host that does not request the property bag can keep calling `Initialize(nullptr)`.

For a frame created by an initialized encoder, the option write looks like this:

```cpp
// frame and options come from CreateNewFrame(&frame, &options).
wchar_t name[] = L"Jbig2Profile";
PROPBAG2 property{};
property.pstrName = name;
property.vt = VT_UI4;
VARIANT value{};
value.vt = VT_UI4;
value.ulVal = JBIG2_PROFILE_FAST;
HRESULT hr = options->Write(1, &property, &value);
if (SUCCEEDED(hr)) hr = frame->Initialize(options);
```

Submit the pixels using `WriteSource` or `WritePixels`, commit each completed frame, then commit the encoder to write the standalone JBIG2 stream. Windows applications decide which codec-specific options to expose in their UI.

`WriteSource` accepts `GUID_WICPixelFormatBlackWhite` and `GUID_WICPixelFormat1bppIndexed` with exactly two opaque palette entries, black and white in either order. The encoder normalizes the polarity of a reversed palette. Prepare RGB, grayscale or other source formats as bilevel images in the application before calling `WriteSource`. `SetPixelFormat` continues to negotiate `GUID_WICPixelFormatBlackWhite` and `WritePixels` takes packed rows in that format.

For direct DLL calls with packed pixels and C-owned output buffers, see the [C API guide](C_API.md).
