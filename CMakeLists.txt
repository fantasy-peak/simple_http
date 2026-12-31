cmake_minimum_required(VERSION 3.20)  # cxx_std_23 needs 3.20

# Single source of truth for the version: it is read out of the header the
# library reports at runtime, so the package version and the runtime version
# cannot drift apart.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/include/simple_http/core/version.h" _version_defs
     REGEX "^#define SIMPLE_HTTP_VERSION_(MAJOR|MINOR|PATCH) ")
foreach(_def ${_version_defs})
    if(_def MATCHES "SIMPLE_HTTP_VERSION_MAJOR ([0-9]+)")
        set(_major ${CMAKE_MATCH_1})
    elseif(_def MATCHES "SIMPLE_HTTP_VERSION_MINOR ([0-9]+)")
        set(_minor ${CMAKE_MATCH_1})
    elseif(_def MATCHES "SIMPLE_HTTP_VERSION_PATCH ([0-9]+)")
        set(_patch ${CMAKE_MATCH_1})
    endif()
endforeach()
set(SIMPLE_HTTP_VERSION "${_major}.${_minor}.${_patch}")

project(simple_http VERSION ${SIMPLE_HTTP_VERSION} LANGUAGES CXX)

# Boost.Corosio supplies the reactor; Boost.Capy supplies the coroutine
# primitives. They are header + static-library packages with their own CMake
# configs (installed as boost_capy / boost_corosio).
find_package(boost_capy CONFIG REQUIRED)
find_package(boost_corosio CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED)

# glaze backs the JSON helpers and the OpenAPI layer.
find_package(glaze CONFIG REQUIRED)

# RE2 backs declarative validation patterns and router regexes (linear time).
find_package(re2 CONFIG REQUIRED)

# Compression codecs are compiled in unconditionally.
find_package(ZLIB REQUIRED)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
find_package(Brotli REQUIRED)

option(SIMPLE_HTTP_ENABLE_HTTP3 "Compile HTTP/3 and the QUIC listener (ngtcp2 + nghttp3)" OFF)
if(SIMPLE_HTTP_ENABLE_HTTP3)
    find_package(ngtcp2 CONFIG REQUIRED)
    find_package(nghttp3 CONFIG REQUIRED)
endif()


add_library(simple_http INTERFACE)

target_include_directories(simple_http INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

# The library requires C++23 (concepts, designated initializers, glaze).
target_compile_features(simple_http INTERFACE cxx_std_23)

target_link_libraries(simple_http INTERFACE
    Boost::corosio_openssl
    OpenSSL::SSL
    OpenSSL::Crypto
    Threads::Threads
    ZLIB::ZLIB
    brotli::brotlienc
    brotli::brotlidec
    glaze::glaze
    re2::re2
)

if(SIMPLE_HTTP_ENABLE_HTTP3)
    target_compile_definitions(simple_http INTERFACE SIMPLE_HTTP_ENABLE_HTTP3)
    target_link_libraries(simple_http INTERFACE
        ngtcp2::ngtcp2_static
        ngtcp2::ngtcp2_crypto_ossl_static
        nghttp3::nghttp3_static
    )
endif()


install(DIRECTORY include/ DESTINATION include)

install(TARGETS simple_http
    EXPORT simple_httpTargets
)

install(EXPORT simple_httpTargets
    FILE simple_httpTargets.cmake
    NAMESPACE simple_http::
    DESTINATION lib/cmake/simple_http
)

include(CMakePackageConfigHelpers)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/simple_httpConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY AnyNewerVersion
)

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/simple_httpConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/simple_httpConfig.cmake"
    INSTALL_DESTINATION lib/cmake/simple_http
)

install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/simple_httpConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/simple_httpConfigVersion.cmake"
    DESTINATION lib/cmake/simple_http
)
