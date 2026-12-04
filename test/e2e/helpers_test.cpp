// SSE response helpers, file send, upload-to-file and multipart parsing
// (whole-body + incremental + client streaming builder).

#include <simple_http.h>

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace http = simple_http;
namespace corosio = boost::corosio;

namespace {

int failures = 0;

void check(bool condition, const char *name) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", name);
        ++failures;
    } else {
        std::printf("PASS: %s\n", name);
    }
}

struct PartSpec {
    std::string name;
    std::string filename;
    std::string content_type;
    std::string data;
};

std::string build_multipart(std::string_view boundary, const std::vector<PartSpec> &parts) {
    std::string out;
    for (const auto &p : parts) {
        out += "--";
        out += boundary;
        out += "\r\nContent-Disposition: form-data; name=\"";
        out += p.name;
        out.push_back('"');
        if (!p.filename.empty()) {
            out += "; filename=\"";
            out += p.filename;
            out.push_back('"');
        }
        out += "\r\n";
        if (!p.content_type.empty()) {
            out += "Content-Type: ";
            out += p.content_type;
            out += "\r\n";
        }
        out += "\r\n";
        out += p.data;
        out += "\r\n";
    }
    out += "--";
    out += boundary;
    out += "--\r\n";
    return out;
}

// --- synchronous parser checks ----------------------------------------------

void test_multipart_sync() {
    const auto boundary = http::multipart_boundary("multipart/form-data; boundary=abc123");
    check(boundary.has_value() && *boundary == "abc123", "boundary unquoted");
    const auto quoted = http::multipart_boundary("multipart/form-data; boundary=\"a b\"");
    check(quoted.has_value() && *quoted == "a b", "boundary quoted");
    check(!http::multipart_boundary("multipart/form-data").has_value(), "boundary missing rejected");
    check(!http::multipart_boundary("multipart/form-data; boundary=\"a\rb\"").has_value(),
          "boundary injection rejected");

    const std::string body =
        build_multipart("B", {{"title", {}, {}, "hello"}, {"upload", "notes.txt", "text/plain", "file-body"}});
    const auto parts = http::parse_multipart(body, "B");
    check(parts.has_value() && parts->size() == 2, "parse fields and file");
    if (parts.has_value() && parts->size() == 2) {
        check((*parts)[0].name == "title" && (*parts)[0].filename.empty() && (*parts)[0].data == "hello", "field part");
        check((*parts)[1].name == "upload" && (*parts)[1].filename == "notes.txt" &&
                  (*parts)[1].content_type == "text/plain" && (*parts)[1].data == "file-body",
              "file part");
    }

    check(!http::parse_multipart(body, "other").has_value(), "wrong boundary rejected");
    check(!http::parse_multipart(body.substr(0, body.size() - 5), "B").has_value(), "truncated body rejected");

    const std::string injected = build_multipart("B", {{"a\rb", {}, {}, "x"}});
    check(!http::parse_multipart(injected, "B").has_value(), "part parameter injection rejected");

    const std::string big = build_multipart("B", {{"f", {}, {}, std::string(64, 'x')}});
    check(!http::parse_multipart(big, "B", 16, 10).has_value(), "part size limit");

    // Encoder round-trips through the parser.
    http::MultipartForm form;
    form.field("a", "1").file("f", "x.txt", "payload");
    const auto ct = http::multipart_boundary(form.content_type());
    const auto form_parts = http::parse_multipart(form.body(), form.boundary());
    check(ct.has_value() && *ct == form.boundary(), "form content type");
    check(form_parts.has_value() && form_parts->size() == 2 && (*form_parts)[0].data == "1" &&
              (*form_parts)[1].filename == "x.txt" && (*form_parts)[1].data == "payload",
          "encoder round-trip");
}

// --- incremental parser ------------------------------------------------------

http::capy::task<> test_incremental(bool &ok) {
    std::string source =
        build_multipart("B", {{"title", {}, {}, "hello"}, {"upload", "n.txt", "text/plain", "0123456789"}});
    std::size_t pos = 0;
    http::Body body([&]() -> http::capy::task<http::Result<http::ReadResult>> {
        if (pos >= source.size()) {
            co_return http::Result<http::ReadResult>{http::Error{}, http::ReadResult::end()};
        }
        const std::size_t take = std::min<std::size_t>(3, source.size() - pos);
        std::string chunk = source.substr(pos, take);
        pos += take;
        co_return http::Result<http::ReadResult>{http::Error{}, http::ReadResult::chunk(std::move(chunk))};
    });

    struct Collected {
        std::string name;
        std::string filename;
        std::string data;
    };
    std::vector<Collected> collected;
    http::MultipartStreamCallbacks cb;
    cb.on_part_begin = [&](const http::MultipartPart &part) {
        collected.push_back({part.name, part.filename, {}});
        return true;
    };
    cb.on_part_data = [&](std::string_view data) {
        collected.back().data.append(data);
        return true;
    };
    cb.on_part_end = [] {};

    auto ec = co_await http::read_multipart_stream(body, "B", std::move(cb));
    ok = !ec && collected.size() == 2 && collected[0].name == "title" && collected[0].data == "hello" &&
         collected[1].filename == "n.txt" && collected[1].data == "0123456789";

    // A truncated body must fail, not report a short part.
    std::string truncated = source.substr(0, source.size() - 4);
    std::size_t tpos = 0;
    http::Body bad([&]() -> http::capy::task<http::Result<http::ReadResult>> {
        if (tpos >= truncated.size()) {
            co_return http::Result<http::ReadResult>{http::Error{}, http::ReadResult::end()};
        }
        std::string chunk = truncated.substr(tpos, 7);
        tpos += chunk.size();
        co_return http::Result<http::ReadResult>{http::Error{}, http::ReadResult::chunk(std::move(chunk))};
    });
    http::MultipartStreamCallbacks empty_cb;
    auto bad_ec = co_await http::read_multipart_stream(bad, "B", std::move(empty_cb));
    ok = ok && bad_ec == std::errc::invalid_argument;
}

// --- end-to-end client/server ----------------------------------------------

int header_int(const http::ClientResponse &response, std::string_view name) {
    const auto value = response.header(name);
    if (!value.has_value()) {
        return -1;
    }
    return std::atoi(std::string(*value).c_str());
}

http::capy::task<> run_client(corosio::io_context &ioc, std::uint16_t port, const std::string &uploaded_path,
                              const std::string &limited_path, bool &ok) {
    http::Client client(ioc);
    const std::string base = "http://127.0.0.1:" + std::to_string(port);
    ok = true;

    // SSE: headers, comments, multi-line data and CR/LF/NUL sanitisation.
    {
        auto [ec, response] = co_await client.get(base + "/sse").send();
        const std::string expected = ": hello\n\n"
                                     "event: tick\nid: 42\ndata: line1\ndata: line2\n\n"
                                     "event: bad event\nid: id 7\ndata: evil\ndata: Injected\n\n";
        const auto ct = response.header("content-type");
        const auto cc = response.header("cache-control");
        const bool good = !ec && response.status == 200 && response.body == expected && ct.has_value() &&
                          ct->find("text/event-stream") != std::string_view::npos && cc.has_value() &&
                          *cc == "no-cache";
        if (!good) {
            std::fprintf(stderr, "sse mismatch: %s status=%d body=[%s]\n", ec.message().c_str(), response.status,
                         response.body.c_str());
        }
        check(good, "sse events/comments/sanitisation");
    }

    // File send: body, content type and length.
    {
        auto [ec, response] = co_await client.get(base + "/file").send();
        check(!ec && response.status == 200 && response.body == "0123456789" &&
                  header_int(response, "content-length") == 10,
              "file send");
        const auto ct = response.header("content-type");
        check(ct.has_value() && ct->find("text/plain") != std::string_view::npos, "file content type");
    }

    // HEAD reports the length a GET would produce, with no body.
    {
        auto [ec, response] = co_await client.head(base + "/file").send();
        check(!ec && response.status == 200 && response.body.empty() && header_int(response, "content-length") == 10,
              "file HEAD content-length");
    }

    // Missing file: the helper fails before touching the head, so the handler
    // can still answer 404.
    {
        auto [ec, response] = co_await client.get(base + "/missing").send();
        check(!ec && response.status == 404 && response.body == "missing", "file missing");
    }

    // Byte range -> 206 + Content-Range.
    {
        auto [ec, response] = co_await client.get(base + "/range").send();
        const auto cr = response.header("content-range");
        check(!ec && response.status == 206 && response.body == "234" && cr.has_value() && *cr == "bytes 2-4/10" &&
                  header_int(response, "content-length") == 3,
              "file range");
    }

    // Upload success.
    {
        auto [ec, response] = co_await client.post(base + "/upload").body("hello world").send();
        check(!ec && response.status == 200 && response.body == "written:11", "upload success");
    }

    // Over-limit upload: 413 and no target file (partial temp removed).
    {
        auto [ec, response] = co_await client.post(base + "/upload-limit").body("hello").send();
        check(!ec && response.status == 413, "upload over limit");
        check(!std::filesystem::exists(limited_path), "over-limit target not created");
    }

    // Whole-body multipart parse.
    const std::string body =
        build_multipart("B", {{"title", {}, {}, "hello"}, {"upload", "notes.txt", "text/plain", "file-body"}});
    {
        auto [ec, response] =
            co_await client.post(base + "/multipart").content_type("multipart/form-data; boundary=B").body(body).send();
        check(!ec && response.status == 200 &&
                  response.body == "title|||hello\nupload|notes.txt|text/plain|file-body\n",
              "multipart parse endpoint");
    }
    {
        auto [ec, response] = co_await client.post(base + "/stream-multipart")
                                  .content_type("multipart/form-data; boundary=B")
                                  .body(body)
                                  .send();
        check(!ec && response.status == 200 &&
                  response.body == "title|||hello\nupload|notes.txt|text/plain|file-body\n",
              "incremental multipart endpoint");
    }

    // Client streaming builder: chunked request, file part from an in-memory
    // string (file bodies are covered by the same write path).
    {
        auto [open_ec, writer] = co_await http::MultipartStreamWriter::open(client, base + "/multipart");
        bool good = !open_ec && writer != nullptr;
        if (good) {
            good = !(co_await writer->field("title", "hello"));
        }
        if (good) {
            good = !(co_await writer->file_data("upload", "notes.txt", "file-body"));
        }
        if (good) {
            good = !(co_await writer->finish());
        }
        if (good) {
            auto [ec, response] = co_await writer->stream()->read_all();
            // file_data derives the part type from the file name.
            good = !ec && response == "title|||hello\nupload|notes.txt|text/plain; charset=utf-8|file-body\n";
        }
        check(good, "client streaming multipart builder");
    }

    check(std::filesystem::exists(uploaded_path), "upload target exists");
    ioc.stop();
}

} // namespace

int main() {
    test_multipart_sync();

    const auto root =
        std::filesystem::temp_directory_path() / ("simple_http_coro_helpers_" + std::to_string(::getpid()));
    std::error_code fs_ec;
    std::filesystem::remove_all(root, fs_ec);
    std::filesystem::create_directories(root, fs_ec);
    const std::string file_path = (root / "content.txt").string();
    const std::string uploaded_path = (root / "uploaded.bin").string();
    const std::string limited_path = (root / "limited.bin").string();
    std::ofstream(file_path, std::ios::binary) << "0123456789";

    http::Server server;
    server.router()
        .get("/sse",
             [](http::Request &, http::Response &response) -> http::Task {
                 if (auto ec = co_await http::async_sse_begin(response)) {
                     co_return;
                 }
                 co_await http::async_sse_comment(response, "hello");
                 co_await http::async_sse_event(response, "line1\nline2", "tick", "42");
                 co_await http::async_sse_event(response, "evil\rInjected", "bad\nevent", "id\r7");
                 co_await http::async_sse_finish(response);
             })
        .get("/file",
             [file_path](http::Request &, http::Response &response) -> http::Task {
                 if (auto ec = co_await http::async_send_file(response, file_path)) {
                     response.status(500);
                     co_await response.send("error");
                 }
             })
        .get("/missing",
             [](http::Request &, http::Response &response) -> http::Task {
                 if (auto ec = co_await http::async_send_file(response, "/nonexistent/simple_http_file")) {
                     response.status(404);
                     co_await response.send("missing");
                 }
             })
        .get("/range",
             [file_path](http::Request &, http::Response &response) -> http::Task {
                 auto ec = co_await http::async_send_file(response, file_path, {}, http::ByteRange{2, 4});
                 if (ec) {
                     response.status(500);
                     co_await response.send("error");
                 }
             })
        .post("/upload",
              [uploaded_path](http::Request &request, http::Response &response) -> http::Task {
                  auto [ec, written] = co_await http::async_read_body_to_file(request, uploaded_path);
                  if (ec) {
                      response.status(400);
                      co_await response.send("error");
                      co_return;
                  }
                  co_await response.send("written:" + std::to_string(written));
              })
        .post("/upload-limit",
              [limited_path](http::Request &request, http::Response &response) -> http::Task {
                  auto [ec, written] = co_await http::async_read_body_to_file(request, limited_path, 4);
                  if (ec) {
                      response.status(ec == std::errc::file_too_large ? 413 : 400);
                      co_await response.send("error");
                      co_return;
                  }
                  co_await response.send("written:" + std::to_string(written));
              })
        .post("/multipart",
              [](http::Request &request, http::Response &response) -> http::Task {
                  auto [ec, body] = co_await request.body().read_all(1 << 20);
                  const auto content_type = request.header("content-type");
                  const auto boundary =
                      content_type.has_value() ? http::multipart_boundary(*content_type) : std::nullopt;
                  if (ec || !boundary.has_value()) {
                      response.status(400);
                      co_await response.send("bad");
                      co_return;
                  }
                  auto parts = http::parse_multipart(body, *boundary);
                  if (!parts.has_value()) {
                      response.status(400);
                      co_await response.send("bad");
                      co_return;
                  }
                  std::string out;
                  for (const auto &part : *parts) {
                      out += part.name + "|" + part.filename + "|" + part.content_type + "|" + part.data + "\n";
                  }
                  co_await response.send(out);
              })
        .post("/stream-multipart", [](http::Request &request, http::Response &response) -> http::Task {
            const auto content_type = request.header("content-type");
            const auto boundary = content_type.has_value() ? http::multipart_boundary(*content_type) : std::nullopt;
            if (!boundary.has_value()) {
                response.status(400);
                co_await response.send("bad");
                co_return;
            }
            std::vector<std::string> data;
            std::vector<std::string> names;
            std::vector<std::string> filenames;
            std::vector<std::string> types;
            http::MultipartStreamCallbacks collect;
            collect.on_part_begin = [&](const http::MultipartPart &part) {
                names.push_back(part.name);
                filenames.push_back(part.filename);
                types.push_back(part.content_type);
                data.emplace_back();
                return true;
            };
            collect.on_part_data = [&](std::string_view chunk) {
                data.back().append(chunk);
                return true;
            };
            collect.on_part_end = [] {};
            if (auto ec = co_await http::read_multipart_stream(request.body(), *boundary, std::move(collect))) {
                response.status(400);
                co_await response.send("bad");
                co_return;
            }
            std::string out;
            for (std::size_t i = 0; i < names.size(); ++i) {
                out += names[i] + "|" + filenames[i] + "|" + types[i] + "|" + data[i] + "\n";
            }
            co_await response.send(out);
        });

    if (auto ec = server.start()) {
        std::fprintf(stderr, "server: %s\n", ec.message().c_str());
        std::filesystem::remove_all(root, fs_ec);
        return 1;
    }

    bool client_ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(
            run_client(ioc, server.port(), uploaded_path, limited_path, client_ok));
        ioc.run();
    }
    server.stop();
    if (!client_ok) {
        failures = failures == 0 ? 1 : failures;
    }
    {
        std::ifstream uploaded(uploaded_path, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(uploaded)), std::istreambuf_iterator<char>());
        check(content == "hello world", "upload content on disk");
    }

    bool incremental_ok = false;
    {
        corosio::io_context ioc(1);
        http::capy::run_async(ioc.get_executor())(test_incremental(incremental_ok));
        ioc.run();
    }
    check(incremental_ok, "incremental multipart parser");

    std::filesystem::remove_all(root, fs_ec);
    if (failures != 0) {
        std::fprintf(stderr, "%d helper test(s) FAILED\n", failures);
        return 1;
    }
    std::printf("helper tests PASSED\n");
    return 0;
}
