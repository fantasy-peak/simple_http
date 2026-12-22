# Minimal CMake finder for the Brotli encoder/decoder used by simple_http.
# Installs such as xmake's package tree ship headers and libraries without a
# CMake config file, so provide the standard imported targets here.

find_path(Brotli_INCLUDE_DIR NAMES brotli/decode.h)
find_library(Brotli_DEC_LIBRARY NAMES brotlidec)
find_library(Brotli_ENC_LIBRARY NAMES brotlienc)
find_library(Brotli_COMMON_LIBRARY NAMES brotlicommon)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(Brotli DEFAULT_MSG
    Brotli_INCLUDE_DIR Brotli_DEC_LIBRARY Brotli_ENC_LIBRARY Brotli_COMMON_LIBRARY)

if(Brotli_FOUND AND NOT TARGET brotli::brotlienc)
    add_library(brotli::brotlienc UNKNOWN IMPORTED)
    set_target_properties(brotli::brotlienc PROPERTIES
        IMPORTED_LOCATION "${Brotli_ENC_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${Brotli_INCLUDE_DIR}"
        INTERFACE_LINK_LIBRARIES "${Brotli_COMMON_LIBRARY}")
    add_library(brotli::brotlidec UNKNOWN IMPORTED)
    set_target_properties(brotli::brotlidec PROPERTIES
        IMPORTED_LOCATION "${Brotli_DEC_LIBRARY}"
        INTERFACE_INCLUDE_DIRECTORIES "${Brotli_INCLUDE_DIR}"
        INTERFACE_LINK_LIBRARIES "${Brotli_COMMON_LIBRARY}")
endif()

mark_as_advanced(Brotli_INCLUDE_DIR Brotli_DEC_LIBRARY Brotli_ENC_LIBRARY Brotli_COMMON_LIBRARY)
