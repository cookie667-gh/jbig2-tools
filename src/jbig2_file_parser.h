#pragma once
#include "jbig2_core.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace jbig2::detail {

struct Slice { size_t offset = 0; size_t length = 0; };

struct ParsedFile {
    bool is_sequential = true;
    bool zero_copy_single_page = false;
    Slice single_page_slice{};
    uint32_t page_count = 0;
    std::vector<uint8_t> global_stream;
    std::vector<std::vector<uint8_t>> page_streams;
    std::vector<PageInfo> pages;
};

std::optional<ParsedFile> ParseStandaloneFile(std::span<const uint8_t> data, bool build_decode_streams);

} // namespace jbig2::detail
