# Architecture & Encoding Pipeline

`jbig2-tools` provides a C++20 JBIG2 codec (ITU-T T.88), a cross-platform CLI, and a native Windows Imaging Component (WIC) codec. The `balanced`, `fast`, and `halftone` profiles preserve the input bits. `lossy-safe` can substitute similar glyphs under structural constraints.

---

## 1. High-Level Pipeline (`EncodeLosslessDocument`)

When symbol coding is enabled, generic encoding and symbol analysis execute **concurrently** to hide CCL and clustering latency behind the MQ generic coder:

    pages[0..N-1]
      |---> [Generic MQ Worker(s)] -----------> gen_payloads[0..N-1] ----+
      |      (1 thread on 1 page, <= hw/2 threads on N pages)            |
      |                                                                  +--> [Cost & 1% Threshold] --> JBIG2 Bitstream
      +---> [BuildDocumentSymbolPlan] -> active pages -> [Residual MQ] --+
             1. Parallel Run-Length 4-CCL (with dither early-abort)
             2. Deterministic 64-bit Hamming clustering (+/-1 px shift)
             3. Per-page early-exit & global Segment 0 pruning
             4. Parallel Text Region (GRRD T1) & residual bitmaps

### Threading and memory

- The caller participates in the work. For large documents the generic and symbol branches split the reported hardware concurrency while they overlap. A single reported CPU runs serially. With adaptive tuning off, documents with at most 32 pages, 1,024 pixels per page and 32,768 pixels in total also run serially.
- Residual and standalone halftone work can use the document's full budget after the preceding stages join. Concurrent calls each have their own budget, scratch buffers and pages.
- Worker exceptions are collected and rethrown after all started threads have joined. Each worker writes only its assigned result slots. The symbol planner gathers results in page order.
- Run buffers are local to extraction workers. Residual bitmaps are released after their generic payload is encoded. On decode, the original file buffer is retained only when PDFium can consume a direct slice of it. `info` reads metadata without building decode streams.

---

## 2. Run-Length 4-CCL & Dither Early-Abort (`src/jbig2_symbol_encoder.cpp`)

Instead of allocating a full-frame `uint32_t` label array (~35 MB per 300 DPI page), `ExtractGlyphsForPage` scans each row into half-open black runs `[x0, x1)` using C++20 `<bit>` (`std::countl_zero`, `std::countl_one`) and merges 4-connected runs via a two-pointer sweep with path-compressed Union-Find.

- **~20x Lower RAM Footprint:** Eliminates page-fault contention across parallel worker threads.
- **Dither / Noise Early-Abort:** Each row counts 1-px black runs (`row_1px`). On pages with `w >= 256`, a row is flagged as dither/noise when `row_1px > 8%` of page width and `>= 45%` of all runs in that row. If flagged rows exceed **50% of total page height**, extraction aborts immediately - avoiding wasted CCL/clustering work on dithered photos, checkerboards, and random noise while preserving mixed text+photo pages.
- **Glyph Filter:** Keeps components with `count >= 22`, `6 <= w <= 64`, `8 <= h <= 72`, and `w * h >= 72`, stored as bit-packed `std::array<uint64_t, 72>` rows.

---

## 3. Deterministic Clustering & Lossless GRRD T1 Refinement

1. **Deterministic Ordering:** Per-page glyph lists are concatenated in strict page order (`0..N-1`) before clustering so the output bitstream is 100% deterministic across runs.
2. **64-Bit Hamming Distance:** Candidates are bucketed by `(w, h)` and matched against `(w+/-1, h+/-1)` prototypes using `std::popcount` with base centering plus `{(+/-1, 0), (0, +/-1)}` refinement shifts.
3. **Per-Page Early-Exit:** A page remains active for symbol coding only if it has at least `32` matched glyphs (`kMinPageInstances`), at least `35%` of its extracted candidates matched (`kMinPageMatchPct`), and at most `88%` requiring refinement (`kMaxPageRefinedPct`).
4. **Global Dictionary Pruning (Segment 0):** Only symbol groups that still meet the reuse criterion across *active* pages are written into Segment 0 (Template-0 Generic Region, no TPGDON).
5. **100% Lossless Text Regions:** Non-exact matches are encoded via **GRRD Template 1** (ITU-T T.88 Figure 13, 10-bit context, 0 AT bytes). Extracted glyph pixels are cleared from the page bitmap to form the residual image, which is OR-combined at decode time.

---

## 4. Per-Page Cost Selection (`src/jbig2_mq_encoder.cpp`)

For every active page `i`, the encoder compares `gen_size = gen_payloads[i].size()` against `sym_page_cost = text_payloads[i].size() + 12 + res_payloads[i].size()`.
Symbol coding is only selected for page `i` if `sym_page_cost + gen_size / 100 < gen_size` (**>= 1% net saving**). Segment 0 is emitted only if the sum of per-page savings exceeds `dict_payload.size() + 12`. Otherwise, the encoder falls back cleanly to the already-computed generic payload.

---

## 5. Encoding Profiles & C API

The CLI, C API and WIC expose the same profiles. The first successfully committed WIC frame chooses the profile for the whole document. At document commit the encoder can build a shared dictionary across all submitted pages. See [Windows WIC](WIC.md) for the frame property and conflict behavior.

| Profile | `flags` | Behavior |
|---|---:|---|
| `balanced` *(default)* | `0` | Lossless symbol coding + automatic per-page Generic fallback (global cross-page dict for multi-page/PDF) |
| `fast` | `16` (`JBIG2_FLAG_FAST`) | Pure lossless Generic coding (fastest path) |
| `lossy-safe` | `6` | Lossy symbol coding (`SBREFINE=0`) with glyph-level substitution checks |
| `halftone` | `8` | Lossless 4x4 halftone coding (Segments 16 & 23) with Generic fallback |

Optional bit `1` (`--at`) enables Adaptive Template tuning as explicit opt-in (off by default to avoid regression on error-diffused photos). For the calling convention, buffer ownership and versioned single-page entry point, see [C API](C_API.md).

## 6. Repository Layout

- `include/`: Public headers (`jbig2_core.h`, `jbig2_c_api.h`, `wic_guids.h`).
- `src/`: Core decoder/encoder (`jbig2_core.cpp`, `jbig2_file_parser.*`, `jbig2_mq_encoder.cpp`, `jbig2_symbol_encoder.cpp`, `jbig2_halftone_encoder.cpp`), C API (`jbig2_c_api.cpp`), CLI (`jbig2_cli.cpp`), Windows WIC codec (`dll_main.cpp`, `wic_decoder.cpp`, `wic_encoder.cpp`, `wic_registry.cpp`, `jbig2_wic.def`), and Windows `VS_VERSION_INFO` template (`version.rc.in`).
- `linux/` & `scripts/`: Debian packaging (`build-deb.sh`), Linux MIME/thumbnailer install, and Windows WIC install/uninstall PowerShell scripts.
- `tests/`: C++ unit/WIC tests (`core_test.cpp`, `encoder_test.cpp`, `wic_*_test.cpp`) and Python self-tests/benchmarks (`ci_selftest.py`, `bench_*.py`, `inspect_segments.py`).

- `src/jbig2_png_reader.cpp`: The CLI's packed 1-bit PNG reader uses zlib for DEFLATE. Plain PNG and Adam7 use the same pass decoder. Each pass applies its own row filters. Contiguous rows are copied as packed bytes.
