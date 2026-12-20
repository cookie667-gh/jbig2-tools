#include "jbig2_png_reader.h"
#include "jbig2_core.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>
#include <zlib.h>

namespace jbig2 {
namespace {

constexpr uint8_t kInvalidColor = 2;
using Colors = std::array<uint8_t, 2>;

struct Pass {
    uint32_t x, y, dx, dy;
};

constexpr Pass kPlain[] = {{0, 0, 1, 1}};
constexpr Pass kAdam7[] = {
    {0, 0, 8, 8}, {4, 0, 8, 8}, {0, 4, 4, 8}, {2, 0, 4, 4},
    {0, 2, 2, 4}, {1, 0, 2, 2}, {0, 1, 1, 2},
};

uint32_t PassExtent(uint32_t size, uint32_t start, uint32_t step) {
    return size > start ? 1 + (size - start - 1) / step : 0;
}

uint32_t ReadBE32(const uint8_t* data) {
    return (uint32_t(data[0]) << 24) | (uint32_t(data[1]) << 16) |
           (uint32_t(data[2]) << 8) | uint32_t(data[3]);
}

uint8_t Paeth(uint8_t left, uint8_t above, uint8_t diagonal) {
    const int estimate = int(left) + above - diagonal;
    const int a = std::abs(estimate - left);
    const int b = std::abs(estimate - above);
    const int c = std::abs(estimate - diagonal);
    if (a <= b && a <= c) return left;
    return b <= c ? above : diagonal;
}

bool Unfilter(uint8_t filter, std::span<uint8_t> row, std::span<const uint8_t> above) {
    switch (filter) {
        case 0:
            return true;
        case 1:
            for (size_t x = 1; x < row.size(); ++x) row[x] += row[x - 1];
            return true;
        case 2:
            for (size_t x = 0; x < row.size(); ++x) row[x] += above[x];
            return true;
        case 3:
            for (size_t x = 0; x < row.size(); ++x) {
                const int left = x ? row[x - 1] : 0;
                row[x] += (left + above[x]) / 2;
            }
            return true;
        case 4:
            for (size_t x = 0; x < row.size(); ++x)
                row[x] += Paeth(x ? row[x - 1] : 0, above[x], x ? above[x - 1] : 0);
            return true;
        default:
            return false;
    }
}

bool CopyPackedRow(std::span<const uint8_t> row, uint8_t* dst, uint32_t width, Colors colors) {
    const auto tail = static_cast<uint8_t>(0xffu << ((8 - width % 8) % 8));
    if (colors == Colors{0, 1}) {
        std::memcpy(dst, row.data(), row.size());
    } else {
        for (size_t x = 0; x < row.size(); ++x) {
            const uint8_t visible = x + 1 == row.size() ? tail : 0xffu;
            const uint8_t ones = row[x] & visible;
            const uint8_t zeros = static_cast<uint8_t>(~row[x]) & visible;
            if ((colors[0] == kInvalidColor && zeros) || (colors[1] == kInvalidColor && ones))
                return false;
            dst[x] = (colors[0] == 1 ? zeros : 0) | (colors[1] == 1 ? ones : 0);
        }
    }
    dst[row.size() - 1] |= static_cast<uint8_t>(~tail);
    return true;
}

bool ScatterRow(std::span<const uint8_t> row, uint8_t* dst, uint32_t width, Pass pass, Colors colors) {
    for (uint32_t x = 0, pixel = pass.x; x < width; ++x, pixel += pass.dx) {
        const unsigned sample = (row[x / 8] >> (7 - x % 8)) & 1u;
        if (colors[sample] == kInvalidColor) return false;
        // Pixels begin white, so a pass only needs to clear the black bits it owns.
        if (colors[sample] == 0) dst[pixel / 8] &= static_cast<uint8_t>(~(0x80u >> (pixel % 8)));
    }
    return true;
}

const char* DecodeScanlines(std::span<uint8_t> rows, std::span<const Pass> passes,
                            Colors colors, Bitmap1bpp& bitmap) {
    const std::vector<uint8_t> zero(bitmap.stride);
    for (Pass pass : passes) {
        const uint32_t width = PassExtent(bitmap.width, pass.x, pass.dx);
        const uint32_t height = PassExtent(bitmap.height, pass.y, pass.dy);
        if (!width || !height) continue;
        const size_t row_bytes = (width + 7) / 8;
        auto above = std::span<const uint8_t>(zero).first(row_bytes);
        for (uint32_t y = 0; y < height; ++y) {
            auto row = rows.subspan(1, row_bytes);
            if (!Unfilter(rows[0], row, above)) return "Invalid PNG filter";
            above = row; // Use the unmodified pass bytes as the next filter reference.
            rows = rows.subspan(row_bytes + 1);
            auto* dst = bitmap.pixels.data() + static_cast<size_t>(pass.y + y * pass.dy) * bitmap.stride;
            const bool valid = pass.dx == 1 ? CopyPackedRow(row, dst, width, colors)
                                           : ScatterRow(row, dst, width, pass, colors);
            if (!valid) return "1-bit PNG must contain black and white pixels";
        }
    }
    return nullptr;
}

} // namespace

const char* ReadPng1bpp(std::span<const uint8_t> data, Bitmap1bpp& bitmap, double dpi) {
    // ReadEncodeInput checks the signature before dispatching here.
    if (data.size() < 33 || ReadBE32(data.data() + 8) != 13 ||
        std::memcmp(data.data() + 12, "IHDR", 4) != 0 || data[24] != 1)
        return "Expected a 1-bit PNG";
    const bool indexed = data[25] == 3;
    if ((!indexed && data[25] != 0) || data[26] || data[27] || data[28] > 1)
        return "Unsupported PNG format";
    const std::span<const Pass> passes = data[28] ? std::span<const Pass>(kAdam7) : std::span<const Pass>(kPlain);
    const uint32_t width = ReadBE32(data.data() + 16);
    const uint32_t height = ReadBE32(data.data() + 20);
    if (!width || !height || width > 65536 || height > 65536 ||
        uint64_t(width) * height > 256ull * 1024 * 1024)
        return "PNG dimensions exceed the JBIG2 limits";

    std::span<const uint8_t> palette;
    std::span<const uint8_t> transparency;
    std::vector<uint8_t> compressed;
    bool ended = false;
    bool idat_seen = false;
    bool idat_finished = false;
    for (size_t pos = 8; data.size() - pos >= 12;) {
        const size_t length = ReadBE32(data.data() + pos);
        if (length > data.size() - pos - 12) return "Incomplete PNG chunk";
        const std::string_view type(reinterpret_cast<const char*>(data.data() + pos + 4), 4);
        const auto payload = data.subspan(pos + 8, length);
        if (crc32_z(0, data.data() + pos + 4, length + 4) != ReadBE32(data.data() + pos + 8 + length))
            return "PNG chunk checksum mismatch";

        if (type == "IDAT") {
            if (idat_finished || (indexed && palette.empty())) return "Invalid PNG chunk order";
            idat_seen = true;
            compressed.insert(compressed.end(), payload.begin(), payload.end());
        } else {
            if (idat_seen) idat_finished = true;
            if (type == "PLTE") {
                if (!indexed || idat_seen || !palette.empty() || (length != 3 && length != 6))
                    return "Invalid PNG palette";
                palette = payload;
            } else if (type == "tRNS") {
                if (idat_seen || transparency.data() || (indexed && palette.empty()))
                    return "Invalid PNG transparency";
                transparency = payload;
            } else if (type == "IEND") {
                ended = length == 0;
                break;
            } else if (!(type == "IHDR" && pos == 8) && (type[0] & 0x20) == 0) {
                return "Unsupported PNG chunk";
            }
        }
        pos += length + 12;
    }
    if (!ended || compressed.empty() || compressed.size() > std::numeric_limits<uLong>::max())
        return "Incomplete PNG image";

    Colors colors{0, 1};
    if (indexed) {
        if (transparency.size() > palette.size() / 3) return "Invalid PNG transparency";
        for (size_t i = 0; i < colors.size(); ++i) {
            colors[i] = kInvalidColor; // An unsupported or absent entry is an error if used.
            if (i * 3 >= palette.size()) continue;
            const uint8_t alpha = i < transparency.size() ? transparency[i] : 255;
            const auto rgb = palette.subspan(i * 3, 3);
            if (alpha == 0 || std::all_of(rgb.begin(), rgb.end(), [](auto c) { return c == 255; }))
                colors[i] = 1;
            else if (alpha == 255 && std::all_of(rgb.begin(), rgb.end(), [](auto c) { return c == 0; }))
                colors[i] = 0;
        }
    } else if (transparency.data()) {
        if (transparency.size() != 2 || transparency[0] || transparency[1] > 1)
            return "Invalid PNG transparency";
        colors[transparency[1]] = 1;
    }

    size_t scanline_size = 0;
    for (Pass pass : passes) {
        const uint32_t pass_width = PassExtent(width, pass.x, pass.dx);
        if (pass_width)
            scanline_size += static_cast<size_t>((pass_width + 7) / 8 + 1) * PassExtent(height, pass.y, pass.dy);
    }
    std::vector<uint8_t> scanlines(scanline_size);
    uLongf size = static_cast<uLongf>(scanlines.size());
    auto source_size = static_cast<uLong>(compressed.size());
    if (uncompress2(scanlines.data(), &size, compressed.data(), &source_size) != Z_OK ||
        size != scanlines.size() || source_size != compressed.size())
        return "Invalid PNG compressed data";

    Bitmap1bpp decoded;
    decoded.width = width;
    decoded.height = height;
    decoded.stride = (width + 7) / 8;
    decoded.dpi_x = decoded.dpi_y = dpi;
    decoded.pixels.assign(static_cast<size_t>(decoded.stride) * height, 0xff);
    if (const char* error = DecodeScanlines(scanlines, passes, colors, decoded)) return error;
    bitmap = std::move(decoded);
    return nullptr;
}
} // namespace jbig2
