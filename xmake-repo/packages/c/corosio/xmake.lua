-- Boost.Corosio: coroutine-only reactor (epoll/kqueue/IOCP/io_uring).
--
-- Replaces Asio as the I/O execution layer. The upstream standalone CMake
-- expects the consumer to supply the Boost::capy target and has a stale
-- target name in its install path when capy comes from an installed package;
-- both are patched here rather than forked.
package("corosio")
    set_homepage("https://github.com/cppalliance/corosio")
    set_description("Coroutine-only I/O library (Boost.Corosio)")
    set_license("BSL-1.0")

    add_urls("https://github.com/cppalliance/corosio.git")
    add_versions("2026.12.07", "2b7f17c3a68ecfd8cdc1a9e7a3edd5c349b8a083")

    add_deps("cmake", "capy")

    add_links("boost_corosio")

    on_load(function (package)
        -- TLS is optional upstream; we always want the OpenSSL backend because
        -- the HTTP server speaks TLS and ALPN. xmake's openssl4 package is the
        -- same one the rest of this project links.
        if is_plat("linux", "macosx", "bsd", "mingw", "windows") then
            package:add("deps", "openssl4")
            package:add("links", "boost_corosio_openssl")
        end
        if is_plat("linux", "bsd") then
            package:add("syslinks", "pthread", "dl")
        end
    end)

    on_install(function (package)
        -- Upstream defers resolving Boost::capy to the consumer; standalone
        -- builds must find the installed capy package explicitly.
        io.replace("CMakeLists.txt",
            "include(CorosioBuild)",
            "include(CorosioBuild)\nfind_package(boost_capy CONFIG REQUIRED)",
            {plain = true})

        -- Upstream's install path checks for the old in-tree target name.
        -- Installed capy exports Boost::capy, so rename the probe.
        io.replace("cmake/CorosioBuild.cmake",
            "get_target_property(_capy_imported boost_capy IMPORTED)",
            "get_target_property(_capy_imported Boost::capy IMPORTED)",
            {plain = true})

        -- capy moved read/write headers under boost/capy/io/ (2f44ad6,
        -- 2026-12-06) but corosio's develop tip still includes the old path.
        io.replace("src/corosio/src/tls/detail/engine_driver.hpp",
            "#include <boost/capy/write.hpp>",
            "#include <boost/capy/io/write.hpp>",
            {plain = true})

        local configs = {
            "-DBOOST_COROSIO_BUILD_TESTS=OFF",
            "-DBOOST_COROSIO_BUILD_EXAMPLES=OFF",
            "-DBOOST_COROSIO_BUILD_BENCH=OFF",
            "-DBUILD_SHARED_LIBS=OFF",
            "-DCMAKE_BUILD_TYPE=" .. (package:is_debug() and "Debug" or "Release"),
        }

        local capy = package:dep("capy")
        if capy then
            table.insert(configs, "-DCMAKE_PREFIX_PATH=" .. capy:installdir())
        end

        local openssl = package:dep("openssl4")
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
