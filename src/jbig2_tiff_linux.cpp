#include "jbig2_tiff_linux.h"
#include "jbig2_tiff_orientation.h"

#include <tiffio.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>

namespace jbig2 {
namespace {

// Keep libtiff out of the executable's required shared libraries.
#define TIFF_SYMBOLS(X)          \
    X(TIFFOpenExt)               \
    X(TIFFFdOpenExt)             \
    X(TIFFOpenOptionsAlloc)      \
    X(TIFFOpenOptionsFree)       \
    X(TIFFOpenOptionsSetMaxSingleMemAlloc) \
    X(TIFFClose)                 \
    X(TIFFGetField)              \
    X(TIFFGetFieldDefaulted)     \
    X(TIFFSetField)              \
    X(TIFFReadScanline)          \
    X(TIFFScanlineSize64)        \
    X(TIFFIsTiled)               \
    X(TIFFReadTile)              \
    X(TIFFTileSize64)            \
    X(TIFFTileRowSize64)         \
    X(TIFFReadDirectory)         \
    X(TIFFLastDirectory)         \
    X(TIFFIsCODECConfigured)     \
    X(TIFFWriteScanline)         \
    X(TIFFWriteDirectory)        \
    X(TIFFFlush)

struct TiffApi {
    void* library = dlopen("libtiff.so.6", RTLD_NOW | RTLD_LOCAL);
#define DECLARE(name) decltype(&::name) name = nullptr;
    TIFF_SYMBOLS(DECLARE)
#undef DECLARE

    TiffApi() {
        if (!library) return;
#define LOAD(name) name = reinterpret_cast<decltype(name)>(dlsym(library, #name));
        TIFF_SYMBOLS(LOAD)
#undef LOAD
#define PRESENT(name) && name
        if (!(true TIFF_SYMBOLS(PRESENT))) {
            dlclose(library);
            library = nullptr;
        }
#undef PRESENT
    }
    ~TiffApi() { if (library) dlclose(library); }
};
#undef TIFF_SYMBOLS

const TiffApi& Api() {
    static const TiffApi api;
    return api;
}

constexpr uint32_t kMaxDimension = 65536;
constexpr uint64_t kMaxPixels = 256ull * 1024 * 1024;
constexpr tmsize_t kMaxTiffAllocation = 128 * 1024 * 1024;
constexpr size_t kMaxPages = 10000;
constexpr double kMaxDpi = std::numeric_limits<uint32_t>::max() * 0.0254;

auto OpenOptions(const TiffApi& api) {
    std::unique_ptr<TIFFOpenOptions, decltype(api.TIFFOpenOptionsFree)> options(
        api.TIFFOpenOptionsAlloc(), api.TIFFOpenOptionsFree);
    if (options) api.TIFFOpenOptionsSetMaxSingleMemAlloc(options.get(), kMaxTiffAllocation);
    return options;
}

bool FirstInstallHint() {
    const char* state = std::getenv("XDG_STATE_HOME");
    const char* home = std::getenv("HOME");
    std::filesystem::path directory;
    if (state && std::filesystem::path(state).is_absolute())
        directory = state;
    else if (home && std::filesystem::path(home).is_absolute())
        directory = std::filesystem::path(home) / ".local" / "state";
    else
        return true;
    directory /= "jbig2-tools";
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    const int fd = open((directory / "libtiff6-hint-shown").c_str(),
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return errno != EEXIST;
    close(fd);
    return true;
}

std::optional<bool> InvertTiffPixels(const TiffApi& api, TIFF* image) {
    uint16_t photo = 0;
    if (!api.TIFFGetField(image, TIFFTAG_PHOTOMETRIC, &photo)) return std::nullopt;
    if (photo == PHOTOMETRIC_MINISBLACK) return false;
    if (photo == PHOTOMETRIC_MINISWHITE) return true;
    if (photo != PHOTOMETRIC_PALETTE) return std::nullopt;
    uint16_t* red = nullptr;
    uint16_t* green = nullptr;
    uint16_t* blue = nullptr;
    if (!api.TIFFGetField(image, TIFFTAG_COLORMAP, &red, &green, &blue)) return std::nullopt;
    const auto black_white = [](const uint16_t* channel) { return !channel[0] && channel[1] == 65535; };
    const auto white_black = [](const uint16_t* channel) { return channel[0] == 65535 && !channel[1]; };
    if (black_white(red) && black_white(green) && black_white(blue)) return false;
    if (white_black(red) && white_black(green) && white_black(blue)) return true;
    return std::nullopt;
}

bool ReadTiles(const TiffApi& api, TIFF* image, Bitmap1bpp& page) {
    uint32_t width = 0, height = 0;
    api.TIFFGetField(image, TIFFTAG_TILEWIDTH, &width);
    api.TIFFGetField(image, TIFFTAG_TILELENGTH, &height);
    const uint64_t row_size = api.TIFFTileRowSize64(image);
    const uint64_t tile_size = api.TIFFTileSize64(image);
    if (!width || width % 8 || !height || row_size != width / 8 ||
        tile_size != row_size * height || tile_size > kMaxTiffAllocation)
        return false;
    std::vector<uint8_t> tile(static_cast<size_t>(tile_size));
    for (uint32_t y = 0; y < page.height; y += height) {
        for (uint32_t x = 0; x < page.width; x += width) {
            if (api.TIFFReadTile(image, tile.data(), x, y, 0, 0) != static_cast<tmsize_t>(tile_size))
                return false;
            const uint32_t rows = std::min(height, page.height - y);
            const uint32_t bytes = std::min(width / 8, page.stride - x / 8);
            for (uint32_t row = 0; row < rows; ++row)
                std::memcpy(page.pixels.data() + size_t(y + row) * page.stride + x / 8,
                            tile.data() + row * row_size, bytes);
        }
    }
    return true;
}

const char* ReadPage(const TiffApi& api, TIFF* image, Bitmap1bpp& page, std::optional<double> dpi) {
    uint16_t bits = 0, samples = 0;
    api.TIFFGetFieldDefaulted(image, TIFFTAG_BITSPERSAMPLE, &bits);
    api.TIFFGetFieldDefaulted(image, TIFFTAG_SAMPLESPERPIXEL, &samples);
    if (bits != 1 || samples != 1) return "Expected a 1-bit black-and-white TIFF page";
    const auto invert = InvertTiffPixels(api, image);
    if (!invert) return "Expected an opaque black-and-white TIFF palette or photometric format";

    api.TIFFGetField(image, TIFFTAG_IMAGEWIDTH, &page.width);
    api.TIFFGetField(image, TIFFTAG_IMAGELENGTH, &page.height);
    if (!page.width || !page.height || page.width > kMaxDimension || page.height > kMaxDimension ||
        uint64_t(page.width) * page.height > kMaxPixels)
        return "TIFF dimensions exceed the JBIG2 limits";
    page.stride = (page.width + 7) / 8;
    if (dpi) {
        page.dpi_x = page.dpi_y = *dpi;
    } else {
        uint16_t unit = 0;
        api.TIFFGetFieldDefaulted(image, TIFFTAG_RESOLUTIONUNIT, &unit);
        if (unit == RESUNIT_INCH || unit == RESUNIT_CENTIMETER) {
            const double scale = unit == RESUNIT_CENTIMETER ? 2.54 : 1.0;
            float x = 0, y = 0;
            api.TIFFGetField(image, TIFFTAG_XRESOLUTION, &x);
            api.TIFFGetField(image, TIFFTAG_YRESOLUTION, &y);
            if (x > 0 && x * scale <= kMaxDpi) page.dpi_x = x * scale;
            if (y > 0 && y * scale <= kMaxDpi) page.dpi_y = y * scale;
        }
    }

    page.pixels.resize(size_t(page.stride) * page.height);
    if (api.TIFFIsTiled(image)) {
        if (!ReadTiles(api, image, page)) return "Cannot read TIFF tiles";
    } else {
        if (api.TIFFScanlineSize64(image) != page.stride) return "Invalid TIFF scanline size";
        for (uint32_t y = 0; y < page.height; ++y)
            if (api.TIFFReadScanline(image, page.pixels.data() + size_t(y) * page.stride, y, 0) < 0)
                return "Cannot read TIFF pixels";
    }
    if (*invert)
        for (auto& byte : page.pixels) byte ^= 0xff;
    uint16_t orientation = 1;
    api.TIFFGetFieldDefaulted(image, TIFFTAG_ORIENTATION, &orientation);
    return OrientTiffPage(page, orientation) ? nullptr : "Unsupported TIFF orientation";
}

bool WritePage(const TiffApi& api, TIFF* image, Bitmap1bpp& page) {
    if (!(api.TIFFSetField(image, TIFFTAG_IMAGEWIDTH, page.width) &&
          api.TIFFSetField(image, TIFFTAG_IMAGELENGTH, page.height) &&
          api.TIFFSetField(image, TIFFTAG_BITSPERSAMPLE, 1) &&
          api.TIFFSetField(image, TIFFTAG_SAMPLESPERPIXEL, 1) &&
          api.TIFFSetField(image, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG) &&
          api.TIFFSetField(image, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_MINISBLACK) &&
          api.TIFFSetField(image, TIFFTAG_COMPRESSION, COMPRESSION_CCITTFAX4) &&
          api.TIFFSetField(image, TIFFTAG_ROWSPERSTRIP, page.height) &&
          api.TIFFSetField(image, TIFFTAG_RESOLUTIONUNIT, RESUNIT_INCH) &&
          api.TIFFSetField(image, TIFFTAG_XRESOLUTION, page.dpi_x) &&
          api.TIFFSetField(image, TIFFTAG_YRESOLUTION, page.dpi_y)))
        return false;
    for (uint32_t y = 0; y < page.height; ++y)
        if (api.TIFFWriteScanline(image, page.pixels.data() + size_t(y) * page.stride, y, 0) < 0)
            return false;
    return api.TIFFWriteDirectory(image) != 0;
}

struct StagedOutput {
    std::string directory;
    std::string path;
    int fd = -1;
    explicit StagedOutput(const std::filesystem::path& target)
        : directory((target.parent_path() / ".jbig2-tiff-XXXXXX").string()) {
        struct stat existing{};
        const bool replace = lstat(target.c_str(), &existing) == 0;
        if (replace ? !S_ISREG(existing.st_mode) : errno != ENOENT) {
            directory.clear();
            return;
        }
        if (!mkdtemp(directory.data())) {
            directory.clear();
            return;
        }
        path = directory + "/output";
        fd = open(path.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
        if (fd >= 0 && replace && fchmod(fd, existing.st_mode & 0777) != 0) {
            close(fd);
            fd = -1;
        }
    }
    ~StagedOutput() {
        if (fd >= 0) close(fd);
        if (!path.empty()) unlink(path.c_str());
        if (!directory.empty()) rmdir(directory.c_str());
    }
};

} // namespace

bool LinuxTiffAvailable() { return Api().library != nullptr; }

void PrintLinuxTiffInstallHint() {
    if (FirstInstallHint())
        std::cerr << "Install libtiff.so.6 with your package manager (Debian/Ubuntu: sudo apt install libtiff6).\n";
}

const char* ReadTiffLinux(const std::filesystem::path& path, std::vector<Bitmap1bpp>& pages,
                         std::optional<double> dpi) {
    const auto& api = Api();
    if (!api.library) return "TIFF input is unavailable (libtiff.so.6 could not be loaded)";
    auto options = OpenOptions(api);
    if (!options) return "Cannot initialize TIFF input";
    std::unique_ptr<TIFF, decltype(api.TIFFClose)> image(
        api.TIFFOpenExt(path.c_str(), "rB", options.get()), api.TIFFClose);
    if (!image) return "Cannot open a TIFF document";
    for (;;) {
        if (pages.size() >= kMaxPages) return "Too many pages for a JBIG2 document";
        Bitmap1bpp page;
        if (const char* error = ReadPage(api, image.get(), page, dpi)) return error;
        pages.push_back(std::move(page));
        if (api.TIFFLastDirectory(image.get())) return nullptr;
        if (!api.TIFFReadDirectory(image.get())) return "Cannot read the next TIFF page";
    }
}

const char* WriteTiffLinux(const std::filesystem::path& path, const Document& document,
                          uint32_t first_page, uint32_t page_count) {
    const auto& api = Api();
    if (!api.library) return "TIFF output is unavailable (libtiff.so.6 could not be loaded)";
    if (!api.TIFFIsCODECConfigured(COMPRESSION_CCITTFAX4)) return "libtiff lacks CCITT Group 4 support";
    auto options = OpenOptions(api);
    if (!options) return "Cannot initialize TIFF output";
    StagedOutput output(path);
    if (output.fd < 0) return "Cannot create TIFF output";
    std::unique_ptr<TIFF, decltype(api.TIFFClose)> image(
        api.TIFFFdOpenExt(output.fd, output.path.c_str(), "w", options.get()), api.TIFFClose);
    if (!image) return "Cannot initialize TIFF output";
    output.fd = -1; // libtiff now owns the descriptor.
    for (uint32_t i = 0; i < page_count; ++i) {
        auto page = document.DecodePage(first_page + i);
        if (!page) return "Cannot decode JBIG2 page";
        if (!WritePage(api, image.get(), *page)) return "Cannot encode TIFF Group 4 page";
    }
    if (!api.TIFFFlush(image.get())) return "Cannot finish TIFF output";
    image.reset();
    if (std::rename(output.path.c_str(), path.c_str()) != 0) return "Cannot replace TIFF output";
    output.path.clear();
    return nullptr;
}

} // namespace jbig2
