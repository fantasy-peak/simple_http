-- Boost.Corosio: coroutine-only reactor (epoll/kqueue/IOCP/io_uring).
--
-- The pinned develop commit already includes the capy io/ headers and reports
-- Boost::capy correctly; the only remaining patch is the standalone CMake
-- find_package for capy.
package("corosio")
    set_homepage("https://github.com/cppalliance/corosio")
    set_description("Coroutine-only I/O library (Boost.Corosio)")
    set_license("BSL-1.0")

    add_urls("https://github.com/cppalliance/corosio.git")
    add_versions("2026.12.22", "cb2445182ce848bc436d6a47a49758a47899af1d")

    add_deps("cmake", "capy")

    add_links("boost_corosio")

    add_configs("openssl", {
        description = "OpenSSL package to link against.",
        default = "openssl3",
        type = "string",
        values = {"openssl3", "openssl4"}
    })

    on_load(function (package)
        -- TLS is optional upstream; we always want the OpenSSL backend because
        -- the HTTP server speaks TLS and ALPN. Defaults to openssl3; use
        -- {configs = {openssl = "openssl4"}} to build against OpenSSL 4.
        if is_plat("linux", "macosx", "bsd", "mingw", "windows") then
            package:add("deps", package:config("openssl"))
            package:add("links", "boost_corosio_openssl")
        end
        if is_plat("linux", "bsd") then
            package:add("syslinks", "pthread", "dl")
        end
        if is_plat("linux") then
            -- liburing 2.5+ enables corosio's io_uring backend. It is optional
            -- upstream; without it BOOST_COROSIO_HAS_URING stays 0. The
            -- installed CMake target exports this define, but xmake consumers
            -- do not read CMake INTERFACE_COMPILE_DEFINITIONS.
            package:add("deps", "liburing")
            package:add("links", "uring")
            package:add("defines", "BOOST_COROSIO_HAVE_LIBURING=1")
        end
    end)

    on_install(function (package)
        -- Upstream defers resolving Boost::capy to the consumer; the standalone
        -- build must import the installed capy package before its targets are
        -- linked. The installed capy exports Boost::capy.
        io.replace("CMakeLists.txt",
            "include(CorosioBuild)",
            "include(CorosioBuild)\nfind_package(boost_capy CONFIG REQUIRED)",
            {plain = true})

        local configs = {
            "-DBOOST_COROSIO_BUILD_TESTS=OFF",
            "-DBOOST_COROSIO_BUILD_EXAMPLES=OFF",
            "-DBOOST_COROSIO_BUILD_BENCH=OFF",
            "-DBUILD_SHARED_LIBS=OFF",
            "-DCMAKE_BUILD_TYPE=" .. (package:is_debug() and "Debug" or "Release"),
        }

        local prefix_paths = {}
        local capy = package:dep("capy")
        if capy then
            table.insert(prefix_paths, capy:installdir())
        end
        local liburing = package:dep("liburing")
        if liburing and not liburing:is_system() then
            table.insert(prefix_paths, liburing:installdir())
            local pkgconfig = liburing:installdir() .. "/lib/pkgconfig"
            local existing = os.getenv("PKG_CONFIG_PATH")
            if existing and #existing > 0 then
                pkgconfig = pkgconfig .. ":" .. existing
            end
            os.setenv("PKG_CONFIG_PATH", pkgconfig)
        end
        if #prefix_paths > 0 then
            table.insert(configs, "-DCMAKE_PREFIX_PATH=" .. table.concat(prefix_paths, ";"))
        end

        local openssl = package:dep(package:config("openssl"))
        if openssl and not openssl:is_system() then
            table.insert(configs, "-DOPENSSL_ROOT_DIR=" .. openssl:installdir())
        end

        import("package.tools.cmake").install(package, configs)
    end)

    on_test(function (package)
        assert(package:check_cxxsnippets({test = [[
            #include <boost/corosio/io_context.hpp>
            void test() { boost::corosio::io_context ioc; (void)ioc; }
        ]]}, {configs = {languages = "c++20"}}))
    end)
