-- C++23 is the interface requirement: the coroutine API uses concepts,
-- designated initializers and (for glaze) C++23 reflection.
set_languages("c++23")

add_rules("plugin.compile_commands.autoupdate", { outputdir = "build", lsp = "clangd" })

-- REPRODUCIBILITY --
set_policy("package.requires_lock", true)
set_policy("package.librarydeps.strict_compatibility", true)

-- PACKAGES --
-- Boost.Capy / Boost.Corosio are pinned in-tree (fixed upstream commits).
-- Sources are downloaded by xmake into ~/.xmake, not /tmp, so the dependency
-- survives reboots.
add_repositories("simple_http_local xmake-repo")
add_requires("openssl3", {system = false})
add_requires("corosio")
add_requires("ngtcp2", { configs = { openssl = "openssl3" } })
add_requires("nghttp3")
add_requires("catch2")
add_requires("glaze")
add_requires("zlib", "brotli")
add_requires("re2")

option("otel")
    set_default(false)
    set_showmenu(true)
    set_description("Build the optional OpenTelemetry adapter static library")
option_end()
if has_config("otel") then
    add_requires("opentelemetry-cpp", { configs = { openssl3 = true } })
end

add_cxflags("-O2 -Wextra -Wno-missing-field-initializers -Wno-ignored-qualifiers")

target("simple_http")
    set_kind("static")
    add_includedirs("include", { public = true })
    add_packages("re2", "corosio", "capy", "openssl3", "glaze", "zlib", "brotli", "ngtcp2", "nghttp3", { public = true })
target_end()


-- TEST TARGETS --
-- Three roles:
--   test_*      assertion programs (Catch2 unit suite, e2e slices)
--   fixture_*   servers an external suite drives from the outside
--   diff_*      differential drivers / servers (C++, plus Go built by run.py)
--
-- test/run.py is the only orchestration entry point; xmake only builds these
-- binaries.
local test_cxxflags = {
    "-Wno-maybe-uninitialized",
    "-Wno-mismatched-new-delete",
    "-Wno-type-limits",
}

local function add_test_binary(name, files, opts)
    opts = opts or {}
    target(name)
        set_kind("binary")
        set_default(false)
        set_group(opts.group or "test/other")
        add_deps("simple_http")
        add_files(files)
        if opts.packages then
            for _, package in ipairs(opts.packages) do
                add_packages(package)
            end
        end
        if opts.defines then
            for _, define in ipairs(opts.defines) do
                add_defines(define)
            end
        end
        if opts.http3 then
            add_defines("SIMPLE_HTTP_ENABLE_HTTP3")
        end
        if opts.cxxflags then
            for _, flag in ipairs(opts.cxxflags) do
                add_cxflags(flag)
            end
        end
        if opts.ldflags then
            for _, flag in ipairs(opts.ldflags) do
                add_ldflags(flag, { force = true })
            end
        end
        on_load(function (target)
            if target:toolchain("gcc") then
                target:add("cxxflags", test_cxxflags)
            end
        end)
        -- TLS certificates are referenced relative to the repository root.
        set_rundir(".")
    target_end()
end

-- Unit ----------------------------------------------------------------------
-- The Catch2 entry point lives in test/support so a glob over test/unit can
-- never pick up a second main().
target("test_unit")
    set_kind("binary")
    set_default(false)
    set_group("test/unit")
    add_deps("simple_http")
    add_defines("SIMPLE_HTTP_ENABLE_HTTP3")
    add_files("test/unit/test_*.cpp", "test/support/catch_main.cpp")
    add_packages("catch2", "glaze", "zlib", "brotli", "ngtcp2", "nghttp3")
    set_rundir(".")
target_end()

if has_config("otel") then
    target("test_otel")
        set_kind("binary")
        set_default(false)
        set_group("test/otel")
        add_deps("simple_http")
        add_files("test/otel/test_otel.cpp", "test/support/catch_main.cpp")
        add_packages("catch2", "opentelemetry-cpp")
        add_links("opentelemetry_exporter_in_memory_metric")
        set_rundir(".")
    target_end()
end

-- Corosio dependency / runtime smoke test --------------------------------
add_test_binary("test_smoke", "test/e2e/smoke.cpp", { group = "test/e2e" })

-- End-to-end slices -------------------------------------------------------
local e2e = {
    { "h1", "h1_test.cpp" },
    { "tls", "tls_test.cpp" },
    { "middleware", "middleware_test.cpp" },
    { "session", "session_test.cpp" },
    { "ws", "ws_test.cpp" },
    { "h2", "h2_test.cpp" },
    { "static", "static_test.cpp" },
    { "client", "client_test.cpp" },
    { "client_pool", "client_pool_test.cpp" },
    { "extract", "extract_test.cpp", packages = { "glaze" } },
    { "jwt", "jwt_test.cpp", packages = { "glaze" } },
    { "auth", "auth_test.cpp", packages = { "glaze" } },
    { "quic_udp", "quic_udp_test.cpp" },
    { "access_log", "access_log_test.cpp" },
    { "h3_tls", "h3_tls_test.cpp", http3 = true },
    { "h3_quic", "h3_quic_test.cpp", http3 = true },
    { "h3_server", "h3_server_test.cpp", http3 = true },
    { "h3_client", "h3_client_test.cpp", http3 = true },
    { "ws_client", "ws_client_test.cpp" },
    { "sse_client", "sse_client_test.cpp" },
    { "client_stream", "client_stream_test.cpp" },
    { "proxy", "proxy_test.cpp" },
    { "proxy_stream", "proxy_stream_test.cpp" },
    { "proxy_matrix", "proxy_matrix_test.cpp" },
    { "ws_proxy", "ws_proxy_test.cpp", packages = { "glaze" } },
    { "listeners", "listener_test.cpp" },
    { "helpers", "helpers_test.cpp" },
    { "ws_deflate", "ws_deflate_test.cpp" },
    { "jwks_fetch", "jwks_fetch_test.cpp", packages = { "glaze" } },
    { "unix_socket", "unix_socket_test.cpp" },
    { "hijack", "hijack_test.cpp" },
}
for _, entry in ipairs(e2e) do
    local packages = { "zlib", "brotli" }
    for _, package in ipairs(entry.packages or {}) do
        table.insert(packages, package)
    end
    table.insert(packages, "ngtcp2")
    table.insert(packages, "nghttp3")
    add_test_binary("test_e2e_" .. entry[1], "test/e2e/" .. entry[2], {
        group = "test/e2e",
        http3 = entry.http3,
        packages = packages,
    })
end

-- Differential ------------------------------------------------------------
-- One binary per feature group; the case data is read from
-- test/diff/client/cases/*.json.
for _, group in ipairs({ "basic", "body", "policy", "ws", "h3" }) do
    add_test_binary("diff_client_" .. group, "test/diff/client/cpp/driver.cpp", {
        group = "test/diff/client",
        http3 = group == "h3",
        packages = { "zlib", "brotli", "glaze" },
        defines = { "DIFF_GROUP_" .. group:upper() },
    })
end

-- Server differential: one C++ server implements the whole shared route table;
-- the Go reference server and probes are built by test/diff/server/run.py.
add_test_binary("diff_server_cpp", "test/diff/server/cpp/server.cpp", {
    group = "test/diff/server",
    http3 = true,
    packages = { "zlib", "brotli", "glaze" },
})

-- OpenAPI petshop fixture (test/diff/openapi/run.py).
add_test_binary("diff_openapi_server", "test/diff/openapi/demo_server.cpp", {
    group = "test/diff/openapi",
    packages = { "glaze" },
})

-- HTTP/3 0-RTT differential: C++ and quic-go against each other, in both
-- directions. Binary names are read by test/diff/0rtt/run.py.
add_test_binary("diff_0rtt_cpp_server", "test/diff/0rtt/cpp/server.cpp", {
    group = "test/diff/0rtt",
    http3 = true,
    packages = { "zlib", "brotli" },
})
add_test_binary("diff_0rtt_cpp_client", "test/diff/0rtt/cpp/client.cpp", {
    group = "test/diff/0rtt",
    http3 = true,
    packages = { "zlib", "brotli" },
})

-- Sanitizer concurrency ----------------------------------------------------
-- Multi-client / multi-thread / cross-executor teardown harness. It runs
-- without sanitizers too, but is primarily driven by test/run.sh sanitize.
add_test_binary("test_sanitizer_concurrency", "test/sanitizer/concurrency.cpp", {
    group = "test/sanitizer",
    packages = { "zlib", "brotli" },
})

option("fuzz_libfuzzer")
    set_default(false)
    set_showmenu(true)
    set_description("Link fuzz_* targets with libFuzzer (clang) instead of the standalone GCC driver")
option_end()

-- Fuzz targets --------------------------------------------------------------
local fuzz_libfuzzer = has_config("fuzz_libfuzzer")
local fuzz_flags = fuzz_libfuzzer and {
    "-fsanitize=fuzzer,address,undefined",
    "-fno-sanitize-recover=undefined",
    "-fno-omit-frame-pointer",
    "-g",
    "-O1",
} or {
    "-fsanitize=address,undefined",
    "-fno-sanitize-recover=undefined",
    "-fno-omit-frame-pointer",
    "-g",
    "-O1",
}
for _, name in ipairs({ "h1", "h2", "ws", "ws_deflate", "multipart", "router" }) do
    local files = { "test/fuzz/fuzz_" .. name .. ".cpp" }
    local defines = {}
    if not fuzz_libfuzzer then
        table.insert(files, "test/fuzz/standalone_main.cpp")
        table.insert(defines, "FUZZ_STANDALONE")
    end
    add_test_binary("fuzz_" .. name, files, {
        group = "test/fuzz",
        packages = { "zlib", "brotli" },
        defines = defines,
        cxxflags = fuzz_flags,
        ldflags = fuzz_flags,
    })
end

-- Conformance fixture ------------------------------------------------------
-- :7788 sniffing h1+h2c+ws, :7790 h2c, :7791 h1, :7792 TCP+UDP h3.
add_test_binary("fixture_conformance_server", "test/fixtures/conformance_server.cpp", {
    group = "test/fixtures",
    http3 = true,
    packages = { "zlib", "brotli" },
})

-- Manual real-world client smoke test (hits public sites; not in CI).
add_test_binary("test_manual_realworld_client", "test/manual/realworld_client_test.cpp", {
    group = "test/manual",
    http3 = true,
    packages = { "zlib", "brotli", "ngtcp2", "nghttp3" },
})

-- Fresh independent review probes (2026-12-24). Standalone target, not part of test_unit.
add_test_binary("test_fresh_review", "test/fresh_review/test_fresh_review.cpp", {
    group = "test/unit",
    http3 = true,
    packages = { "glaze", "zlib", "brotli", "ngtcp2", "nghttp3" },
})
