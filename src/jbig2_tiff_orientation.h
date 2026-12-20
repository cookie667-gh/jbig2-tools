#pragma once

#include "jbig2_core.h"
#include <utility>

namespace jbig2 {

// TIFF orientations map integer coordinates, so even transposed pages need no resampling.
inline bool OrientTiffPage(Bitmap1bpp& page, uint32_t orientation) {
    if (orientation < 1 || orientation > 8) return false;
    if (orientation == 1) return true;
    const uint32_t width = page.width, height = page.height;
    const bool transpose = orientation >= 5;
    const bool flip_x = orientation == 2 || orientation == 3 || orientation == 6 || orientation == 7;
    const bool flip_y = orientation == 3 || orientation == 4 || orientation == 7 || orientation == 8;
    Bitmap1bpp result;
    result.width = transpose ? height : width;
    result.height = transpose ? width : height;
    result.dpi_x = transpose ? page.dpi_y : page.dpi_x;
    result.dpi_y = transpose ? page.dpi_x : page.dpi_y;
    result.stride = (result.width + 7) / 8;
    result.pixels.assign(size_t(result.stride) * result.height, 0xff);
    for (uint32_t y = 0; y < height; ++y) {
        const auto* row = page.pixels.data() + size_t(y) * page.stride;
        for (uint32_t x = 0; x < width; ++x) {
            if (row[x / 8] & (0x80u >> (x % 8))) continue;
            const uint32_t tx = transpose ? y : x;
            const uint32_t ty = transpose ? x : y;
            const uint32_t dx = flip_x ? result.width - 1 - tx : tx;
            const uint32_t dy = flip_y ? result.height - 1 - ty : ty;
            result.pixels[size_t(dy) * result.stride + dx / 8] &=
                static_cast<uint8_t>(~(0x80u >> (dx % 8)));
        }
    }
    page = std::move(result);
    return true;
}

} // namespace jbig2
