# C API

Include `jbig2_c_api.h` and use the calling convention declared in the header. The shared library is `libjbig2.so` on Linux and `jbig2_wic.dll` on Windows.

| Function | Output | Free with |
|---|---|---|
| `jbig2_encode_1bpp_ex` | One standalone JBIG2 file in memory | `jbig2_free_buffer` |
| `jbig2_encode_multipage_1bpp` | A standalone JBIG2 file containing one or more pages | `jbig2_free_buffer` |
| `jbig2_encode_pdf_1bpp` | Optional shared dictionary and one JBIG2 stream per PDF image | `jbig2_free_pdf_output` |

Input pixels are packed left to right, most significant bit first, with 1 for white and 0 for black. Width and height are in pixels. Stride is in bytes and must be at least `(width + 7) / 8`, including any row padding. Each buffer must cover `stride * height` bytes. The library borrows the input through the call and copies encoded output into buffers it allocates. Keep the input memory valid through the call.

The default flags value is `JBIG2_PROFILE_BALANCED` (0). The header also defines `JBIG2_PROFILE_FAST`, `JBIG2_PROFILE_LOSSY_SAFE`, and `JBIG2_PROFILE_HALFTONE`. Combine a profile with `JBIG2_FLAG_AT_TUNING` to enable adaptive template tuning. Only `LOSSY_SAFE` can change image pixels.

Initialize output pointers and sizes to zero before calling. On success, use the matching free function from the same library. Release any preceding result before reusing its output variable. PDF page streams are stored in input order. Embed them with `/Filter /JBIG2Decode` and, when there is a dictionary, `/DecodeParms << /JBIG2Globals ... >>`. With `/DeviceGray`, the default decode array gives the intended pixel polarity.

| Return | Meaning |
|---|---|
| `0` | Success |
| `-1` | Missing argument or invalid bitmap layout |
| `-2` | The encoder did not produce the requested output |
| `-3` | Output buffer allocation failed |
| `-4` | Encoding failed with an exception |

## Single-page ABI migration

Use `jbig2_encode_1bpp_ex` for new bindings. The unversioned `jbig2_encode_1bpp` symbol remains available with the v3.1.x flags signature, including for existing smart-dither builds. Before v3.1.0, that same symbol had no `flags` argument. Code built for the pre-v3.1.0 signature must use its matching old library until it is rebuilt or its dynamic binding is migrated. For legacy `ctypes` code, resolve the new name and add a `ctypes.c_int` flags argument before the two output arguments. The multipage and PDF signatures are the same across this transition.
