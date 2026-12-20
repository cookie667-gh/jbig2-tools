#include "jbig2_core.h"
#include "jbig2_png_reader.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <span>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include <zlib.h>
#ifdef _WIN32
#  include "jbig2_tiff_wic.h"
#  include <fcntl.h>
#  include <io.h>
#elif defined(__linux__)
#  include "jbig2_tiff_linux.h"
#endif

namespace {

bool ReadFile(const std::string& path, std::vector<uint8_t>& out) {
    if (path == "-") {
#ifdef _WIN32
        _setmode(_fileno(stdin), _O_BINARY);
#endif
        out.clear();
        char buf[65536];
        while (std::cin.read(buf, sizeof(buf)) || std::cin.gcount() > 0) {
            out.insert(out.end(), reinterpret_cast<uint8_t*>(buf),
                       reinterpret_cast<uint8_t*>(buf) + std::cin.gcount());
        }
        return !out.empty();
    }
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return false;
    const auto sz = f.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<size_t>(sz));
    f.seekg(0);
    return sz == 0 || static_cast<bool>(f.read(reinterpret_cast<char*>(out.data()), sz));
}

bool WriteFile(const std::string& path, const uint8_t* data, size_t size) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    return size == 0 || static_cast<bool>(f.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size)));
}

bool EndsWithCI(const std::string& s, const std::string& suf) {
    if (s.size() < suf.size()) return false;
    const size_t off = s.size() - suf.size();
    for (size_t i = 0; i < suf.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suf[i]))) return false;
    }
    return true;
}

bool IsTiffPath(const std::string& path) {
    return EndsWithCI(path, ".tif") || EndsWithCI(path, ".tiff");
}

// --- PNG writer ---
uint32_t Crc32(const uint8_t* data, size_t len) {
    return static_cast<uint32_t>(crc32_z(0, data, len));
}

void PushBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
}

void PushChunk(std::vector<uint8_t>& png, const char type[4], const uint8_t* data, size_t len) {
    PushBE32(png, static_cast<uint32_t>(len));
    const size_t start = png.size();
    png.insert(png.end(), type, type + 4);
    if (len > 0) png.insert(png.end(), data, data + len);
    PushBE32(png, Crc32(png.data() + start, 4 + len));
}

bool WritePngRaw(const std::string& path, uint32_t w, uint32_t h, uint8_t bit_depth,
                 const uint8_t* rows, uint32_t row_bytes, uint32_t stride) {
    const size_t raw_size = static_cast<size_t>(h) * (1u + row_bytes);
    if (raw_size > 0x7fffffffu) return false;
    std::vector<uint8_t> raw;
    raw.reserve(raw_size);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* row = rows + static_cast<size_t>(y) * stride;
        if (bit_depth == 8 && y > 0) {
            raw.push_back(0x02); // Up
            const uint8_t* previous = row - stride;
            for (uint32_t x = 0; x < row_bytes; ++x)
                raw.push_back(static_cast<uint8_t>(row[x] - previous[x]));
        } else {
            raw.push_back(0x00); // None
            raw.insert(raw.end(), row, row + row_bytes);
        }
    }

    const auto source_size = static_cast<uLong>(raw_size);
    uLongf compressed_size = compressBound(source_size);
    std::vector<uint8_t> z(compressed_size);
    if (compress2(z.data(), &compressed_size, raw.data(), source_size, Z_BEST_SPEED) != Z_OK ||
        compressed_size > 0x7fffffffu)
        return false;
    z.resize(compressed_size);

    std::vector<uint8_t> png = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    PushBE32(ihdr, w);
    PushBE32(ihdr, h);
    ihdr.push_back(bit_depth);
    ihdr.push_back(0); // Grayscale
    ihdr.push_back(0);
    ihdr.push_back(0);
    ihdr.push_back(0);
    PushChunk(png, "IHDR", ihdr.data(), ihdr.size());
    PushChunk(png, "IDAT", z.data(), z.size());
    PushChunk(png, "IEND", nullptr, 0);
    return WriteFile(path, png.data(), png.size());
}

// --- P4 PBM Reader / Writer (PBM: 1=black,0=white <-> Bitmap1bpp: 1=white,0=black) ---
bool ReadPbmP4(std::span<const uint8_t> buf, jbig2::Bitmap1bpp& out, double dpi) {
    if (buf.size() < 4) return false;
    size_t i = 0;
    auto next_tok = [&](std::string& tok) -> bool {
        tok.clear();
        while (i < buf.size()) {
            if (buf[i] == '#') {
                while (i < buf.size() && buf[i] != '\n') ++i;
            } else if (std::isspace(buf[i])) {
                ++i;
            } else {
                break;
            }
        }
        while (i < buf.size() && !std::isspace(buf[i]) && buf[i] != '#') {
            tok.push_back(static_cast<char>(buf[i++]));
        }
        return !tok.empty();
    };
    std::string magic, sw, sh;
    if (!next_tok(magic) || magic != "P4" || !next_tok(sw) || !next_tok(sh)) return false;
    if (i < buf.size() && std::isspace(buf[i])) ++i;
    uint32_t w = 0, h = 0;
    try {
        w = static_cast<uint32_t>(std::stoul(sw));
        h = static_cast<uint32_t>(std::stoul(sh));
    } catch (...) { return false; }
    if (w == 0 || h == 0 || w > 65536u || h > 65536u) return false;
    const uint32_t stride = (w + 7u) / 8u;
    const size_t need = static_cast<size_t>(stride) * h;
    if (buf.size() - i < need) return false;

    out.width = w;
    out.height = h;
    out.stride = stride;
    out.dpi_x = dpi;
    out.dpi_y = dpi;
    out.pixels.resize(need);
    for (size_t k = 0; k < need; ++k) out.pixels[k] = static_cast<uint8_t>(~buf[i + k]);
    return true;
}

const char* ReadEncodeInput(const std::string& path, jbig2::Bitmap1bpp& bmp, double dpi) {
    std::vector<uint8_t> data;
    if (!ReadFile(path, data)) return "Cannot read input";
    constexpr std::array<uint8_t, 8> png_signature = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    if (data.size() >= png_signature.size() &&
        std::equal(png_signature.begin(), png_signature.end(), data.begin()))
        return jbig2::ReadPng1bpp(data, bmp, dpi);
    return ReadPbmP4(data, bmp, dpi) ? nullptr : "Expected a 1-bit PNG or P4 PBM";
}

bool WritePbmP4(const std::string& path, const jbig2::Bitmap1bpp& bmp) {
    std::string hdr = "P4\n" + std::to_string(bmp.width) + " " + std::to_string(bmp.height) + "\n";
    const uint32_t row_bytes = (bmp.width + 7u) / 8u;
    const uint8_t tail_mask = (bmp.width & 7u) ? static_cast<uint8_t>(0xFFu << (8u - (bmp.width & 7u))) : 0xFFu;
    std::vector<uint8_t> out(hdr.begin(), hdr.end());
    out.reserve(out.size() + static_cast<size_t>(row_bytes) * bmp.height);
    for (uint32_t y = 0; y < bmp.height; ++y) {
        const uint8_t* r = bmp.pixels.data() + static_cast<size_t>(y) * bmp.stride;
        for (uint32_t x = 0; x < row_bytes; ++x) {
            uint8_t b = static_cast<uint8_t>(~r[x]);
            if (x + 1 == row_bytes) b &= tail_mask;
            out.push_back(b);
        }
    }
    return WriteFile(path, out.data(), out.size());
}

// --- Minimal ISO 32000-1 PDF Writer (/Filter /JBIG2Decode + /JBIG2Globals) ---
bool WritePdfDocument(const std::string& path, const std::vector<jbig2::Bitmap1bpp>& pages,
                      const jbig2::PdfEncodedDocument& enc) {
    if (pages.size() != enc.pages.size() || pages.empty()) return false;
    std::vector<std::string> objs;
    const bool has_globals = !enc.globals.empty();
    const uint32_t globals_id = has_globals ? 3u : 0u;
    const uint32_t first_page_obj = has_globals ? 4u : 3u;
    const uint32_t n = static_cast<uint32_t>(pages.size());

    objs.resize(first_page_obj - 1u + n * 3u);
    objs[0] = "<< /Type /Catalog /Pages 2 0 R >>";

    std::ostringstream kids;
    kids << "<< /Type /Pages /Count " << n << " /Kids [";
    for (uint32_t i = 0; i < n; ++i) kids << " " << (first_page_obj + i * 3u) << " 0 R";
    kids << " ] >>";
    objs[1] = kids.str();

    if (has_globals) {
        std::string s = "<< /Length " + std::to_string(enc.globals.size()) + " >>\nstream\n";
        s.append(reinterpret_cast<const char*>(enc.globals.data()), enc.globals.size());
        s += "\nendstream";
        objs[globals_id - 1u] = std::move(s);
    }

    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t page_id = first_page_obj + i * 3u;
        const uint32_t content_id = page_id + 1u;
        const uint32_t img_id = page_id + 2u;
        const auto& pg = pages[i];
        const double w_pt = pg.width * 72.0 / (pg.dpi_x > 0.0 ? pg.dpi_x : 300.0);
        const double h_pt = pg.height * 72.0 / (pg.dpi_y > 0.0 ? pg.dpi_y : 300.0);
        const auto pdf_number = [](double value) {
            std::ostringstream number;
            number << std::fixed << std::setprecision(9) << value;
            return number.str();
        };
        const auto width = pdf_number(w_pt), height = pdf_number(h_pt);

        std::ostringstream po;
        po << "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " << width << " " << height << "] "
           << "/Resources << /XObject << /Im0 " << img_id << " 0 R >> >> "
           << "/Contents " << content_id << " 0 R >>";
        objs[page_id - 1u] = po.str();

        std::ostringstream cs;
        cs << "q " << width << " 0 0 " << height << " 0 0 cm /Im0 Do Q";
        const std::string cstr = cs.str();
        objs[content_id - 1u] = "<< /Length " + std::to_string(cstr.size()) + " >>\nstream\n" + cstr + "\nendstream";

        std::ostringstream im;
        im << "<< /Type /XObject /Subtype /Image /Width " << pg.width << " /Height " << pg.height
           << " /ColorSpace /DeviceGray /BitsPerComponent 1 /Filter /JBIG2Decode ";
        if (has_globals) im << "/DecodeParms << /JBIG2Globals " << globals_id << " 0 R >> ";
        im << "/Length " << enc.pages[i].size() << " >>\nstream\n";
        std::string ims = im.str();
        ims.append(reinterpret_cast<const char*>(enc.pages[i].data()), enc.pages[i].size());
        ims += "\nendstream";
        objs[img_id - 1u] = std::move(ims);
    }

    std::string pdf = "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n";
    std::vector<size_t> offs(objs.size() + 1u, 0);
    for (size_t i = 0; i < objs.size(); ++i) {
        offs[i + 1u] = pdf.size();
        pdf += std::to_string(i + 1u) + " 0 obj\n" + objs[i] + "\nendobj\n";
    }
    const size_t xref_pos = pdf.size();
    std::ostringstream xr;
    xr << "xref\n0 " << (objs.size() + 1u) << "\n0000000000 65535 f \n";
    for (size_t i = 1; i <= objs.size(); ++i) {
        xr << std::setw(10) << std::setfill('0') << offs[i] << " 00000 n \n";
    }
    xr << "trailer\n<< /Size " << (objs.size() + 1u) << " /Root 1 0 R >>\nstartxref\n" << xref_pos << "\n%%EOF\n";
    pdf += xr.str();
    return WriteFile(path, reinterpret_cast<const uint8_t*>(pdf.data()), pdf.size());
}

std::vector<jbig2::Bitmap1bppView> PageViews(const std::vector<jbig2::Bitmap1bpp>& pages) {
    std::vector<jbig2::Bitmap1bppView> views;
    views.reserve(pages.size());
    for (const auto& page : pages) {
        views.push_back({page.pixels.data(), page.pixels.size(),
                         page.width, page.height, page.stride, page.dpi_x, page.dpi_y});
    }
    return views;
}

bool AppendDecodedPages(const jbig2::Document& doc, uint32_t first, uint32_t count,
                        std::vector<jbig2::Bitmap1bpp>& pages) {
    constexpr size_t max_pages = 10000;
    if (pages.size() > max_pages || count > max_pages - pages.size()) return false;
    for (uint32_t i = 0; i < count; ++i) {
        auto page = doc.DecodePage(first + i);
        if (!page) return false;
        pages.push_back(std::move(*page));
    }
    return true;
}

// --- Antialiased Area-Averaging Thumbnail (1bpp -> 8-bit Grayscale PNG) ---
bool WriteThumbnailPng(const std::string& path, const jbig2::Bitmap1bpp& bmp, uint32_t max_size) {
    if (bmp.width == 0 || bmp.height == 0 || max_size == 0) return false;
    const double scale = std::min(1.0, static_cast<double>(max_size) / std::max(bmp.width, bmp.height));
    const uint32_t dw = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(bmp.width * scale)));
    const uint32_t dh = std::max<uint32_t>(1u, static_cast<uint32_t>(std::lround(bmp.height * scale)));
    std::vector<uint8_t> gray(static_cast<size_t>(dw) * dh, 255);

    for (uint32_t dy = 0; dy < dh; ++dy) {
        const uint32_t sy0 = static_cast<uint32_t>((static_cast<uint64_t>(dy) * bmp.height) / dh);
        const uint32_t sy1 = std::max(sy0 + 1u, static_cast<uint32_t>((static_cast<uint64_t>(dy + 1u) * bmp.height) / dh));
        for (uint32_t dx = 0; dx < dw; ++dx) {
            const uint32_t sx0 = static_cast<uint32_t>((static_cast<uint64_t>(dx) * bmp.width) / dw);
            const uint32_t sx1 = std::max(sx0 + 1u, static_cast<uint32_t>((static_cast<uint64_t>(dx + 1u) * bmp.width) / dw));
            uint32_t white = 0, total = 0;
            for (uint32_t sy = sy0; sy < sy1 && sy < bmp.height; ++sy) {
                const uint8_t* row = bmp.pixels.data() + static_cast<size_t>(sy) * bmp.stride;
                for (uint32_t sx = sx0; sx < sx1 && sx < bmp.width; ++sx) {
                    white += (row[sx >> 3] >> (7u - (sx & 7u))) & 1u;
                    ++total;
                }
            }
            gray[static_cast<size_t>(dy) * dw + dx] =
                total ? static_cast<uint8_t>((white * 255u + total / 2u) / total) : 255u;
        }
    }
    return WritePngRaw(path, dw, dh, 8, gray.data(), dw, dw);
}

constexpr const char* kVersion = "0.3.2.1";

void PrintUsage() {
    std::cerr
        << "jbig2-cli (jbig2-tools v" << kVersion << ")\n"
        << "Convert 1-bit images:\n"
        << "  jbig2-cli input.png                  Creates input.jb2 beside the input\n"
        << "  jbig2-cli input.png output.pdf\n"
        << "  jbig2-cli page1.png page2.png -o document.jb2\n"
        << "  jbig2-cli encode - -o document.jb2   Read P4 PBM from stdin\n"
        << "Options:\n"
        << "  -o, --output PATH  Set the .jb2, .jbig2 or .pdf output path\n"
        << "  --profile NAME     balanced (default), fast, lossy-safe, halftone\n"
        << "  --fast, --lossy-safe  Select a profile directly\n"
        << "  --dpi N            Set resolution (default: 300)\n"
        << "  --at               Tune the adaptive template for ordered dither\n"
        << "  -h, --help         Show this help\n"
        << "  --version          Show the version\n"
        << "Existing JBIG2 files:\n"
        << "  jbig2-cli input.jb2 output.pdf [--page N] Export PDF (all pages by default)\n"
        << "  jbig2-cli info <in.jb2|-> [--verify]                   Show page information\n"
        << "  jbig2-cli decode <in.jb2|-> <out.png|out.pbm> [--page N] Export a full-size page\n"
        << "  jbig2-cli decode <in.jb2|-> out.pdf [--page N]         Export PDF (all pages by default)\n"
        << "  --page N uses the page number from info (1 is the first page).\n"
        << "  jbig2-cli thumb <in.jb2|-> <out.png> <max_size>         Make a first-page thumbnail\n"
        << "    Add --format png to use a thumbnail path with any extension.\n";
#if defined(_WIN32) || defined(__linux__)
    std::cerr << "TIFF support (Windows WIC or Linux libtiff.so.6):\n"
        << "  jbig2-cli scan.tiff                  Encode all 1-bit TIFF pages\n"
        << "  jbig2-cli decode scan.jb2 out.tiff [--page N] Export Group 4 TIFF (all pages by default)\n";
#endif
}

bool SetProfile(const std::string& profile, jbig2::LosslessEncodeOptions& opts) {
    const bool balanced = profile == "balanced" || profile == "default";
    const bool fast = profile == "fast" || profile == "generic";
    const bool lossy = profile == "lossy-safe" || profile == "archive";
    const bool halftone = profile == "halftone";
    if (!balanced && !fast && !lossy && !halftone) return false;
    opts.symbol_coding = balanced || lossy;
    opts.lossy_symbol = lossy;
    opts.halftone_coding = halftone;
    return true;
}

bool IsJbig2Path(const std::string& path) {
    return EndsWithCI(path, ".jb2") || EndsWithCI(path, ".jbig2");
}

bool IsOutputPath(const std::string& path) {
    return IsJbig2Path(path) || EndsWithCI(path, ".pdf");
}

bool ParsePageNumber(std::string_view value, uint32_t& page) {
    const auto end = value.data() + value.size();
    const auto result = std::from_chars(value.data(), end, page);
    if (result.ec == std::errc{} && result.ptr == end && page > 0) return true;
    std::cerr << "Invalid page number: " << value << " (first page is 1)\n";
    return false;
}

bool CheckPageNumber(uint32_t page, uint32_t count) {
    if (page <= count) return true;
    std::cerr << "Page " << page << " is out of range (document has " << count << " pages)\n";
    return false;
}

const char* ReadTiff(const std::string& path, std::vector<jbig2::Bitmap1bpp>& pages,
                    std::optional<double> dpi) {
#ifdef _WIN32
    return jbig2::ReadTiffWic(path, pages, dpi);
#elif defined(__linux__)
    const char* error = jbig2::ReadTiffLinux(path, pages, dpi);
    if (!jbig2::LinuxTiffAvailable()) jbig2::PrintLinuxTiffInstallHint();
    return error;
#else
    return "TIFF input is unsupported on this platform";
#endif
}

const char* WriteTiff(const std::string& path, const jbig2::Document& doc,
                     uint32_t first, uint32_t count) {
#ifdef _WIN32
    return jbig2::WriteTiffWic(path, doc, first, count);
#elif defined(__linux__)
    return jbig2::WriteTiffLinux(path, doc, first, count);
#else
    return "TIFF output is unsupported on this platform";
#endif
}

int Encode(int argc, char** argv, bool explicit_command) {
    jbig2::LosslessEncodeOptions opts;
    std::optional<double> dpi_override;
    std::optional<uint32_t> selected_page;
    std::string out_path;
    std::vector<std::string> inputs;
    for (int i = explicit_command ? 2 : 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--") {
            inputs.insert(inputs.end(), argv + i + 1, argv + argc);
            break;
        }
        if (arg == "--profile" || arg == "--dpi" || arg == "--page" || arg == "-o" || arg == "--output") {
            if (i + 1 == argc) { std::cerr << "Missing value for " << arg << "\n"; return 1; }
            const std::string value = argv[++i];
            if (arg == "--profile") {
                if (!SetProfile(value, opts)) { std::cerr << "Unknown profile: " << value << "\n"; return 1; }
            } else if (arg == "--dpi") {
                size_t used = 0;
                double dpi = 0;
                try { dpi = std::stod(value, &used); } catch (const std::exception&) { dpi = 0; }
                constexpr double max_dpi = std::numeric_limits<uint32_t>::max() * 0.0254;
                if (used != value.size() || !std::isfinite(dpi) || dpi <= 0 || dpi > max_dpi) {
                    std::cerr << "Invalid DPI: " << value << "\n";
                    return 1;
                }
                dpi_override = dpi;
            } else if (arg == "--page") {
                uint32_t page = 0;
                if (!ParsePageNumber(value, page)) return 1;
                selected_page = page;
            } else {
                if (value.empty()) { std::cerr << "Missing output path\n"; return 1; }
                out_path = value;
            }
        } else if (arg == "--at") {
            opts.adaptive_templates = true;
        } else if (arg == "--symbol") {
            SetProfile("balanced", opts);
        } else if (arg == "--fast" || arg == "--generic" || arg == "--lossy-safe" || arg == "--halftone") {
            SetProfile(arg.substr(2), opts);
        } else if (arg.starts_with('-') && arg != "-") {
            std::cerr << "Unknown option: " << arg << "\n";
            return 1;
        } else {
            inputs.push_back(arg);
        }
    }

    if (out_path.empty() && inputs.size() == 2 && IsOutputPath(inputs.back())) {
        out_path = std::move(inputs.back());
        inputs.pop_back();
    }
    if (inputs.empty()) { PrintUsage(); return 1; }
    if (!out_path.empty() && !IsOutputPath(out_path)) {
        std::cerr << "Expected a .jb2, .jbig2 or .pdf output path\n";
        return 1;
    }
    if (selected_page && !(inputs.size() == 1 && IsJbig2Path(inputs.front()) &&
                          EndsWithCI(out_path, ".pdf"))) {
        std::cerr << "--page requires a single JBIG2 input and a PDF output\n";
        return 1;
    }
    if (out_path.empty()) {
        if (inputs.size() != 1 || inputs.front() == "-") {
            std::cerr << "Specify an output with -o when using multiple inputs or stdin\n";
            return 1;
        }
        if (IsOutputPath(inputs.front())) {
            std::cerr << "Expected a 1-bit PNG or P4 PBM input: " << inputs.front() << "\n";
            return 1;
        }
        out_path = std::filesystem::path(inputs.front()).replace_extension(".jb2").string();
        std::error_code error;
        const auto status = std::filesystem::symlink_status(out_path, error);
        if (status.type() != std::filesystem::file_type::not_found) {
            std::cerr << "Cannot use automatic output path: " << out_path << " (use -o to choose a path)\n";
            return 4;
        }
    }

    std::vector<jbig2::Bitmap1bpp> pages;
    pages.reserve(inputs.size());
    const bool pdf = EndsWithCI(out_path, ".pdf");
    for (const auto& input : inputs) {
        if (pdf && IsJbig2Path(input)) {
            std::vector<uint8_t> data;
            if (!ReadFile(input, data)) { std::cerr << "Cannot read: " << input << "\n"; return 2; }
            auto doc = jbig2::Document::Open(std::move(data));
            if (!doc) { std::cerr << "Invalid JBIG2 file: " << input << "\n"; return 3; }
            if (selected_page && !CheckPageNumber(*selected_page, doc->PageCount())) return 3;
            const uint32_t start = selected_page.value_or(1) - 1;
            const uint32_t count = selected_page ? 1 : doc->PageCount();
            const auto first = pages.size();
            if (!AppendDecodedPages(*doc, start, count, pages)) {
                std::cerr << "Cannot decode JBIG2 pages: " << input << "\n";
                return 3;
            }
            if (dpi_override) {
                for (size_t i = first; i < pages.size(); ++i)
                    pages[i].dpi_x = pages[i].dpi_y = *dpi_override;
            }
            continue;
        }
        if (IsTiffPath(input)) {
            if (const char* error = ReadTiff(input, pages, dpi_override)) {
                std::cerr << error << ": " << input << "\n";
                return 2;
            }
            continue;
        }
        jbig2::Bitmap1bpp page;
        if (const char* error = ReadEncodeInput(input, page, dpi_override.value_or(300.0))) {
            std::cerr << error << ": " << input << "\n";
            return 2;
        }
        pages.push_back(std::move(page));
    }

    const auto views = PageViews(pages);
    bool written = false;
    if (pdf) {
        written = WritePdfDocument(out_path, pages, jbig2::EncodePdfDocumentView(views, opts));
    } else {
        auto jb2 = jbig2::EncodeLosslessDocumentView(views, opts);
        written = !jb2.empty() && WriteFile(out_path, jb2.data(), jb2.size());
    }
    if (!written) { std::cerr << "Cannot write: " << out_path << "\n"; return 4; }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { PrintUsage(); return 1; }
    const std::string cmd = argv[1];
    if (cmd == "--version" || cmd == "-V") { std::cout << "jbig2-tools " << kVersion << "\n"; return 0; }
    if (cmd == "--help" || cmd == "-h") { PrintUsage(); return 0; }

    if (cmd == "info" && argc >= 3) {
        std::vector<uint8_t> data;
        if (!ReadFile(argv[2], data)) { std::cerr << "Cannot read: " << argv[2] << "\n"; return 2; }
        const bool verify = argc == 4 && std::string(argv[3]) == "--verify";
        if (argc != 3 && !verify) { PrintUsage(); return 1; }
        std::vector<jbig2::PageInfo> pages;
        const auto info = jbig2::InspectFileWithPages(data, pages);
        if (!info) { std::cerr << "Invalid JBIG2 file\n"; return 3; }
        std::cout << "Pages: " << info->page_count << " | Sequential: " << (info->is_sequential ? "yes" : "no") << "\n";
        for (size_t i = 0; i < pages.size(); ++i)
            std::cout << "  Page " << i + 1 << ": " << pages[i].width << "x" << pages[i].height << "\n";
        if (!verify) return 0;
        auto doc = jbig2::Document::Open(std::move(data));
        if (!doc) { std::cerr << "Invalid JBIG2 file\n"; return 3; }
        for (uint32_t i = 0; i < doc->PageCount(); ++i) {
            if (!doc->DecodePage(i)) { std::cerr << "Cannot decode page " << i + 1 << "\n"; return 3; }
        }
        return 0;
    }

    if (cmd == "decode" && argc >= 4) {
        const std::string out = argv[3];
        const bool png = EndsWithCI(out, ".png");
        const bool tiff = IsTiffPath(out);
        const bool pdf = EndsWithCI(out, ".pdf");
        if (!png && !tiff && !pdf && !EndsWithCI(out, ".pbm")) {
            std::cerr << "Expected a .png or .pbm output path, or .tif/.tiff/.pdf\n";
            return 1;
        }
#ifdef __linux__
        if (tiff && !jbig2::LinuxTiffAvailable()) {
            std::cerr << "TIFF output is unavailable (libtiff.so.6 could not be loaded)\n";
            jbig2::PrintLinuxTiffInstallHint();
            return 4;
        }
#endif
        uint32_t page = 1;
        if (argc != 4) {
            if (argc != 6 || std::string_view(argv[4]) != "--page") { PrintUsage(); return 1; }
            if (!ParsePageNumber(argv[5], page)) return 1;
        }
        std::vector<uint8_t> data;
        if (!ReadFile(argv[2], data)) { std::cerr << "Cannot read: " << argv[2] << "\n"; return 2; }
        auto doc = jbig2::Document::Open(std::move(data));
        if (!doc) { std::cerr << "Invalid JBIG2 file\n"; return 3; }
        if (!CheckPageNumber(page, doc->PageCount())) return 3;
        const uint32_t page_idx = page - 1;
        const uint32_t count = argc == 4 ? doc->PageCount() : 1;
        if (tiff) {
            if (const char* error = WriteTiff(out, *doc, page_idx, count)) {
                std::cerr << error << ": " << out << "\n";
                return 4;
            }
            return 0;
        }
        if (pdf) {
            std::vector<jbig2::Bitmap1bpp> pages;
            if (!AppendDecodedPages(*doc, page_idx, count, pages)) {
                std::cerr << "Cannot decode JBIG2 pages\n";
                return 3;
            }
            if (!WritePdfDocument(out, pages, jbig2::EncodePdfDocumentView(PageViews(pages)))) {
                std::cerr << "Cannot write: " << out << "\n";
                return 4;
            }
            return 0;
        }
        auto bmp = doc->DecodePage(page_idx);
        if (!bmp) { std::cerr << "Decode failed\n"; return 3; }
        const bool ok = png
            ? WritePngRaw(out, bmp->width, bmp->height, 1, bmp->pixels.data(), (bmp->width + 7u) / 8u, bmp->stride)
            : WritePbmP4(out, *bmp);
        if (!ok) { std::cerr << "Cannot write: " << out << "\n"; return 4; }
        return 0;
    }

    if (cmd == "thumb" && argc >= 5) {
        const std::string out = argv[3];
        const bool explicit_png = argc == 7 && std::string(argv[5]) == "--format" && std::string(argv[6]) == "png";
        if (argc != 5 && !explicit_png) { PrintUsage(); return 1; }
        if (!explicit_png && !EndsWithCI(out, ".png")) {
            std::cerr << "Expected a .png output path (or specify --format png)\n";
            return 1;
        }
        const uint32_t sz = static_cast<uint32_t>(std::stoul(argv[4]));
        std::vector<uint8_t> data;
        if (!ReadFile(argv[2], data)) { std::cerr << "Cannot read: " << argv[2] << "\n"; return 2; }
        auto doc = jbig2::Document::Open(std::move(data));
        auto bmp = doc ? doc->DecodePage(0) : std::nullopt;
        if (!bmp) { std::cerr << "Decode failed\n"; return 3; }
        if (!WriteThumbnailPng(out, *bmp, sz)) { std::cerr << "Cannot write thumbnail\n"; return 4; }
        return 0;
    }

    return Encode(argc, argv, cmd == "encode");
}
