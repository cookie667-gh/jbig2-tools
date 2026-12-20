#pragma once

#include "jbig2_core.h"
#include <filesystem>

namespace jbig2 {

const char* ReadTiffWic(const std::filesystem::path& path, std::vector<Bitmap1bpp>& pages,
                        std::optional<double> dpi);
const char* WriteTiffWic(const std::filesystem::path& path, const Document& document,
                         uint32_t first_page, uint32_t page_count);

} // namespace jbig2
