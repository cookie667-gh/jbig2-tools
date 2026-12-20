#pragma once

#include "jbig2_core.h"
#include <filesystem>

namespace jbig2 {

bool LinuxTiffAvailable();
void PrintLinuxTiffInstallHint();
const char* ReadTiffLinux(const std::filesystem::path& path, std::vector<Bitmap1bpp>& pages,
                         std::optional<double> dpi);
const char* WriteTiffLinux(const std::filesystem::path& path, const Document& document,
                          uint32_t first_page, uint32_t page_count);

} // namespace jbig2
