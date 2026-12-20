cmake_minimum_required(VERSION 3.22)
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)
project(jbig2_tools VERSION 0.3.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Statische CRT -> DLL lÃƒÆ’Ã‚Â¤uft auf jedem Windows ohne VC++ Redistributable
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

file(GLOB PDFIUM_JBIG2_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/third_party/pdfium/core/fxcodec/jbig2/*.cpp"
)
set(PDFIUM_FAX_SOURCES
    "${CMAKE_SOURCE_DIR}/third_party/pdfium/core/fxcodec/fax/faxmodule.cpp"
    "${CMAKE_SOURCE_DIR}/third_party/pdfium/core/fxcodec/scanlinedecoder.cpp"
)

add_library(jbig2_core STATIC
    src/jbig2_core.cpp
    src/jbig2_file_parser.cpp
    src/jbig2_mq_encoder.cpp
    src/jbig2_symbol_encoder.cpp
    src/jbig2_halftone_encoder.cpp
    ${PDFIUM_JBIG2_SOURCES}
    ${PDFIUM_FAX_SOURCES}
)
target_include_directories(jbig2_core
    PUBLIC  "${CMAKE_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_SOURCE_DIR}/third_party/pdfium_shim"
            "${CMAKE_SOURCE_DIR}/third_party/pdfium"
)
set_target_properties(jbig2_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(MSVC)
    set_source_files_properties(${PDFIUM_JBIG2_SOURCES} ${PDFIUM_FAX_SOURCES} PROPERTIES COMPILE_OPTIONS "/W0")
else()
    set_source_files_properties(${PDFIUM_JBIG2_SOURCES} ${PDFIUM_FAX_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")
endif()

if(WIN32)
    enable_language(RC)
    set(JBIG2_RC_FILETYPE VFT_DLL)
    set(JBIG2_RC_DESC "jbig2-tools WIC Codec & C API")
    set(JBIG2_RC_INTERNAL_NAME "jbig2_wic")
    set(JBIG2_RC_ORIGINAL_FILENAME "jbig2_wic.dll")
    configure_file("${CMAKE_SOURCE_DIR}/src/version.rc.in" "${CMAKE_CURRENT_BINARY_DIR}/jbig2_wic_version.rc" @ONLY)
    set(JBIG2_RC_FILETYPE VFT_APP)
    set(JBIG2_RC_DESC "jbig2-tools Command-Line Utility")
    set(JBIG2_RC_INTERNAL_NAME "jbig2-cli")
    set(JBIG2_RC_ORIGINAL_FILENAME "jbig2-cli.exe")
    configure_file("${CMAKE_SOURCE_DIR}/src/version.rc.in" "${CMAKE_CURRENT_BINARY_DIR}/jbig2_cli_version.rc" @ONLY)
    add_library(jbig2_wic SHARED
        src/dll_main.cpp
        src/jbig2_c_api.cpp
        src/wic_decoder.cpp
        src/wic_encoder.cpp
        src/wic_registry.cpp
        src/jbig2_wic.def
        "${CMAKE_CURRENT_BINARY_DIR}/jbig2_wic_version.rc"
    )
    target_link_libraries(jbig2_wic PRIVATE
        jbig2_core windowscodecs.lib ole32.lib oleaut32.lib shell32.lib advapi32.lib
    )
    target_compile_definitions(jbig2_wic PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)

    add_executable(wic_smoke_test tests/wic_smoke_test.cpp)
    target_link_libraries(wic_smoke_test PRIVATE windowscodecs.lib ole32.lib)
    target_compile_definitions(wic_smoke_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)



    add_executable(wic_roundtrip_test tests/wic_roundtrip_test.cpp)
    target_include_directories(wic_roundtrip_test PRIVATE "${CMAKE_SOURCE_DIR}/include")
    target_link_libraries(wic_roundtrip_test PRIVATE windowscodecs.lib ole32.lib)
    target_compile_definitions(wic_roundtrip_test PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    add_library(jbig2 SHARED src/jbig2_c_api.cpp)
    target_link_libraries(jbig2 PRIVATE jbig2_core)
    set_target_properties(jbig2 PROPERTIES CXX_VISIBILITY_PRESET hidden)
endif()

add_executable(core_test tests/core_test.cpp)
target_link_libraries(core_test PRIVATE jbig2_core)

add_executable(encoder_test tests/encoder_test.cpp)
target_include_directories(encoder_test PRIVATE src)
target_link_libraries(encoder_test PRIVATE jbig2_core)

find_package(ZLIB 1.2.9 REQUIRED)
add_executable(jbig2-cli src/jbig2_cli.cpp src/jbig2_png_reader.cpp)
target_link_libraries(jbig2-cli PRIVATE jbig2_core ZLIB::ZLIB)
if(WIN32)
    target_sources(jbig2-cli PRIVATE src/jbig2_tiff_wic.cpp "${CMAKE_CURRENT_BINARY_DIR}/jbig2_cli_version.rc")
    target_link_libraries(jbig2-cli PRIVATE windowscodecs.lib ole32.lib)
    target_compile_definitions(jbig2-cli PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_path(JBIG2_TIFF_INCLUDE_DIR NAMES tiffio.h REQUIRED)
    target_sources(jbig2-cli PRIVATE src/jbig2_tiff_linux.cpp)
    target_include_directories(jbig2-cli PRIVATE "${JBIG2_TIFF_INCLUDE_DIR}")
    target_link_libraries(jbig2-cli PRIVATE ${CMAKE_DL_LIBS})
endif()
