# jbig2-tools

> [!NOTE]
> [![Latest Release](https://img.shields.io/github/v/release/cookie667-gh/jbig2-tools?label=Latest%20Release)](https://github.com/cookie667-gh/jbig2-tools/releases/latest) — Zero-copy PDF `/JBIG2Globals` stream export, lossless 4x4 Halftone Region coding (`flags=8`), optional `LossySafe` symbol coding (4-stage Xerox guard) & 0-bit lossless GRRD T1 symbol coding.


A cross-platform **JBIG2 (ITU-T T.88)** toolkit for **Windows x64** (`jbig2_wic.dll` WIC codec) and **Linux x64** (`libjbig2.so`, `jbig2-cli`, Freedesktop thumbnailer).

## Features
- **Secure Decoder:** Built on vendored PDFium (`core/fxcodec/jbig2`) including FaxG4 (MMR) support and DoS/OOM protection.
- **Windows Explorer Thumbnails:** Native thumbnail generation for `.jb2` / `.jbig2` and compatibility with classic Windows Photo Viewer.
- **Fast Lossless MQ Encoder:** Custom ITU-T T.88 Generic Region encoder (Template 0 + TPGDON, 8-pixel byte-chunking) with multi-page support (`IWICBitmapEncoder`).
- **Optional LossySafe Symbol Mode (`flags=6`):** Opt-in `SBREFINE=0` symbol coding with a 4-stage Xerox-substitution guard (small-glyph exact match, hole topology check, 2x2 XOR block & 3x3 cluster filter) — up to **-51% vs. Generic** on 300-DPI scans with **0** structural 2x2 error blocks.
- **Lossless Halftone Region Mode (`flags=8`):** ITU-T T.88 Segments 16 & 23 (4x4 pattern dictionary + Popcount-sorted Gray-code bitplanes) with L1-bitset extraction and automatic Generic fallback (> 64 patterns) — up to **-82.0% vs. Generic** on periodic 4x4 cell halftones with **0-bit diff**.
- **C API & PDF Stream Export:** Exported `jbig2_encode_1bpp_ex`, `jbig2_encode_multipage_1bpp`, and `jbig2_encode_pdf_1bpp` (ISO 32000-1 §7.4.7 `/JBIG2Globals` + per-page streams without file header/EOF) for in-memory encoding from Python (`ctypes`) or C/C++. Input bitmaps are borrowed for the duration of the call.
- **Standalone CLI (`jbig2-cli`):** Convert 1-bit PNG or P4 PBM to `.jb2` or PDF, inspect JBIG2 files, or export full-size pages and thumbnails.
- **Linux Shared Library & Thumbnails:** Native `libjbig2.so` (`ctypes`/C API) plus Freedesktop `.thumbnailer` & MIME integration for Nautilus, Thunar, Nemo, and Caja.
- **Single-File Windows DLL:** Statically linked CRT (`/MT`) — no VC++ Redistributable required.

## Encoding Profiles & C API

The CLI, C API and Windows WIC encoder offer the same profiles. A WIC application selects a profile using the [`Jbig2Profile` encoder option](docs/WIC.md). The default is **`balanced`**.

| Profile (`--profile`) | C API Macro | `flags` | Description |
|---|---|---:|---|
| **`balanced`** *(default)* | `JBIG2_PROFILE_BALANCED` | `0` | Lossless Symbol + automatic Generic fallback (Global Dict for multi-page/PDF) |
| **`fast`** | `JBIG2_PROFILE_FAST` | `16` | Lossless Generic only (`JBIG2_FLAG_FAST`) — maximum throughput |
| **`lossy-safe`** | `JBIG2_PROFILE_LOSSY_SAFE` | `6` | Xerox-safe lossy Symbol coding (`SBREFINE=0`, 4-stage guard) |
| **`halftone`** | `JBIG2_PROFILE_HALFTONE` | `8` | Lossless 4x4 Halftone + automatic Generic fallback (>64 patterns) |

Optional bit flag `JBIG2_FLAG_AT_TUNING` (`1`) can be ORed with any profile. See the [C API guide](docs/C_API.md) for entry points, buffer ownership and migration.

## CLI Quick Start

```text
jbig2-cli input.png
jbig2-cli input.png output.pdf
jbig2-cli page1.png page2.png -o document.jb2
```

A single input without an output path creates `input.jb2` beside the source. Use `-o` to choose another path if that name is taken. On Windows, run `jbig2-cli.exe`. The CLI accepts black-and-white 1-bit PNG, including Adam7-interlaced images, and binary P4 PBM. The existing pipe form is `jbig2-cli encode - -o output.jb2`. The resolution defaults to 300 DPI and can be set with `--dpi`.

For existing JBIG2 files, `info` shows page information (`info FILE --verify` also decodes every page), `decode` exports a full-resolution page as PNG or PBM, and `thumb` creates a preview of the first page.
The CLI writes losslessly compressed PNGs at zlib level 1. Linux CLI binaries use the system zlib (`zlib1g` on Debian-based distributions).

On Windows and Linux, `jbig2-cli scan.tiff` imports all pages from a black-and-white 1-bit TIFF. A TIFF can also be mixed with PNG or PBM inputs, or encoded to PDF. TIFF resolution is retained unless overridden with `--dpi`. `jbig2-cli decode scan.jb2 scan.tiff` exports all pages as a 1-bit CCITT Group 4 TIFF. Add `--page N` to export just one page. Windows uses the system WIC TIFF codec. Linux loads `libtiff.so.6` only when using TIFF. On Debian or Ubuntu, install the optional `libtiff6` package for TIFF support.
TIFF orientation tags are applied as pixel rotations or reflections. The CLI keeps the image at full resolution for JBIG2, PNG, PBM, TIFF, and the raster embedded in PDF. DPI determines the physical page size. Use `thumb` to request a scaled preview.

`jbig2-cli scan.jb2 scan.pdf` exports every page of a JBIG2 document. It decodes the pages and re-encodes them as PDF JBIG2 streams, with lossless encoding by default. Use `jbig2-cli scan.jb2 page-2.pdf --page 2` to export just page 2. CLI page numbers start at 1 and match the numbers shown by `info`.

## Benchmarks

Measured with **`jbig2-tools` v3.1.1** (Windows x64 MSVC, single-page 1bpp via `jbig2_encode_1bpp`, 0-bit diff verified on all lossless profiles):

| Dataset | Orig PNG | `fast` (`flags=16`) | `balanced` (Default) | vs. PNG | `lossy-safe` (`flags=6`) | vs. PNG | Time (`f`/`b`/`l`) |
|---|---:|---:|---:|---:|---:|---:|---:|
| **Corpus100** (100 files, 5 categories) | 3,104.7 KB | 1,806.5 KB | **1,616.0 KB** | **-47.9%** | **1,611.9 KB** | **-48.1%** | 396 / 485 / 474 ms |
| **Leptonica** (`corpus_ext`, 6 scans) | 494.1 KB | 244.8 KB | **243.9 KB** | **-50.6%** | **169.0 KB** | **-65.8%** | 54 / 57 / 93 ms |
| **Combined (106 files)** | **3,598.8 KB** | **2,051.3 KB** | **1,859.9 KB** | **-48.3%** | **1,780.9 KB** | **-50.5%** | **450 / 542 / 567 ms** |

- **`balanced` (default):** Lossless symbol coding with automatic per-page Generic fallback — halves clean text/mixed docs (`02_text_mixed`: 343.8 -> 164.1 KB, **-52.3%**) in the reference corpus. Encoded sizes were identical to `fast` on those scans, graphics, and photos.
- **`lossy-safe` (`flags=6`):** Xerox-safe symbol coding (`SBREFINE=0`, 0 structural 2x2 error blocks) — reaches **-65.8% vs. PNG** across the 6 Leptonica scans (up to **-77.4%** on `eurotext.png`).
- **Multi-page & PDF Export:** `jbig2_encode_pdf_1bpp` can share a cross-page global symbol dictionary (`/JBIG2Globals`) and encodes a 7-page 300-DPI scan set in ~100-120 ms. See [docs/BENCHMARKS.md](docs/BENCHMARKS.md) for the full breakdown (incl. `jbig2enc` comparison & `halftone`).

## Installation (Windows x64)
Run PowerShell **as Administrator** from the extracted Windows release ZIP:
```powershell
.\install.ps1
```

## Installation (Linux x64)
**Debian / Ubuntu / Mint (`.deb`):**
```bash
sudo apt install ./jbig2-tools_*_amd64.deb
```

**Generic Linux tarball** (from the extracted directory):
```bash
sudo ./install-linux.sh          # system-wide (/usr/local)
# or user-local (~/.local):
./install-linux.sh --user
```

**From source** (from the repository root, after building):
```bash
sudo bash linux/install-linux.sh build
# or user-local (~/.local):
bash linux/install-linux.sh build --user
```

## Build from Source
**Windows (MSVC):**

Set `VCPKG_INSTALLATION_ROOT` to your vcpkg installation directory.

```powershell
vcpkg install zlib:x64-windows-static
cmake -B build -A x64 "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_INSTALLATION_ROOT/scripts/buildsystems/vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static
cmake --build build --config Release
```

**Linux (GCC / Ninja)** requires the zlib and libtiff development headers (`zlib1g-dev` and `libtiff-dev` on Debian-based distributions).
```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
JBIG2_BUILD_DIR=build python3 tests/ci_selftest.py
```

## Documentation

- [C API](docs/C_API.md) — bitmap layout, ownership, return codes, ABI migration
- [Windows WIC](docs/WIC.md) — selecting a document profile through `IPropertyBag2`
- [Architecture & Encoding Pipeline](docs/ARCHITECTURE.md) — MQ coder, Run-Length 4-CCL, GRRD T1 refinement, std::jthread overlap
- [Benchmarks](docs/BENCHMARKS.md) — Progression (v2.1 to v3.1.1), Corpus100 & Leptonica benchmarks (-48.3% lossless / -50.5% lossy-safe vs. PNG)
- [Changelog](CHANGELOG.md) — Release history

## License
- Codec & MQ Encoder: **BSD-3-Clause License**
- Vendored PDFium JBIG2/Fax decoder: **BSD-3-Clause** (see `third_party/pdfium/LICENSE`)
