#pragma once

#include <cstdint>
#include <span>

namespace jbig2 {
struct Bitmap1bpp;

// Returns nullptr on success or a diagnostic on failure.
const char* ReadPng1bpp(std::span<const uint8_t> data, Bitmap1bpp& bitmap, double dpi);
}
