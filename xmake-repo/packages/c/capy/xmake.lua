-- Boost.Capy: coroutine-only I/O foundation used by corosio.
--
-- simple_http vendors no copy of capy. The recipe pins the exact upstream
-- commit so every build uses the same async primitives (task, executor,
-- stop-token propagation). Sources are cached by xmake under ~/.xmake and are
-- therefore persistent across reboots.
--
-- 2026.12.15 (4129887) is the latest capy develop snapshot, paired with
-- corosio 2026.12.16 (8f27735).
package("capy")
    set_homepage("https://github.com/cppalliance/capy")
    set_description("Coroutine I/O foundation (Boost.Capy)")
    set_license("BSL-1.0")

    add_urls("https://github.com/cppalliance/capy.git")
    add_versions("2026.12.15", "41298876bbe8f520ede7f9f7170ff239a92d8b72")

    add_deps("cmake")

    add_links("boost_capy")
    if is_plat("linux", "bsd") then
        add_syslinks("pthread")
    end

    on_install(function (package)
        local configs = {
            "-DBOOST_CAPY_BUILD_TESTS=OFF",
            "-DBOOST_CAPY_BUILD_EXAMPLES=OFF",
            "-DBOOST_CAPY_BUILD_BENCH=OFF",
            "-DBUILD_SHARED_LIBS=OFF",
            "-DCMAKE_BUILD_TYPE=" .. (package:is_debug() and "Debug" or "Release"),
        }
        import("package.tools.cmake").install(package, configs)
    end)

    on_test(function (package)
        assert(package:check_cxxsnippets({test = [[
            #include <boost/capy/task.hpp>
            void test() { (void)sizeof(boost::capy::task<>); }
        ]]}, {configs = {languages = "c++20"}}))
    end)
