#pragma once

// Router::static_files definition.
//
// Kept out of router.h so net/server.h does not pull in static_files.h and
// <filesystem>. <simple_http.h> and simple_http/server.h include this header.

#include "router.h"
#include "static_files.h"

namespace simple_http {

inline Router &Router::static_files(std::shared_ptr<StaticFiles> site) {
    if (!site || !site->enabled()) {
        SIMPLE_HTTP_INFO_LOG("static files: ignoring a disabled site");
        return *this;
    }
    if (!m_scopes.empty()) {
        SIMPLE_HTTP_ERROR_LOG("static files: cannot register inside group('{}'); register the site outside "
                              "the group and protect its prefix with middleware",
                              m_scopes.back().prefix);
        return *this;
    }
    m_static.push_back([site = std::move(site)](const RequestPtr &req, const ResponsePtr &res,
                                                asio::any_completion_handler<void(bool)> done) {
        site->try_serve(req, res, std::move(done));
    });
    return *this;
}

} // namespace simple_http
