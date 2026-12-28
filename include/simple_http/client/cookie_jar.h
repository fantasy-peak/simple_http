#pragma once

// An in-memory cookie jar for the convenience layer — the Go http.CookieJar /
// reqwest cookie_store equivalent. Cookies are collected from Set-Cookie
// response headers and returned as a Cookie request header, filtered by the
// usual rules: Domain (host suffix, defaults to the host itself), host-only
// (a cookie without Domain is never sent to a subdomain), Path (prefix,
// defaults to the request's directory), Secure (https only) and Expires /
// Max-Age. A Set-Cookie with the same (name, domain, path) replaces the old
// one; an expired cookie (Max-Age in the past / Max-Age=0 / a past Expires)
// deletes it. HttpOnly and SameSite are accepted and stored, but ignored for
// sending (there is no script context here to protect).
//
// The jar is thread-safe; a Client shares one across its redirect hops by
// default. It is advisory storage, not a spec-complete user agent: a single
// jar, no partitioning, and no public-suffix list (a Domain attribute is only
// checked against the request host, not against the PSL).

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "simple_http/core/http_date.h" // parse_http_date
#include "simple_http/core/http_field.h"
#include "simple_http/core/ip.h"        // is_loopback
#include "simple_http/core/types.h"     // iequals_ci (Domain matching)
#include "simple_http/core/url_parse.h" // parse_url
#include "simple_http/proto/headers.h"

namespace simple_http {
namespace detail {

struct CookieUrl {
    std::string scheme;
    std::string host;
    std::string path;
    bool secure = false;
};

inline CookieUrl cookie_url(std::string_view raw) {
    CookieUrl out;
    const auto parsed = parse_url(raw);
    if (!parsed.has_value()) {
        return out;
    }
    out.scheme = parsed->scheme;
    out.host = parsed->host;
    // Go's canonicalHost strips the trailing dot of an FQDN before matching.
    while (out.host.size() > 1 && out.host.back() == '.') {
        out.host.pop_back();
    }
    out.path = parsed->path_query;
    const std::size_t query = out.path.find('?');
    if (query != std::string::npos) {
        out.path.resize(query);
    }
    out.secure = parsed->tls;
    return out;
}

} // namespace detail

class CookieJar {
  public:
    // Optional public-suffix policy. Without one the jar rejects
    // single-label Domain attributes (the `Domain=com` / `Domain=io` shape) and
    // IP literals, but cannot distinguish `co.uk` from a registrable domain;
    // pass a real PSL-backed predicate for that.
    using PublicSuffixFn = std::function<bool(std::string_view)>;

    // Bound the jar: a hostile origin must not grow it without limit.
    static constexpr std::size_t kMaxCookies = 1024;
    static constexpr std::size_t kMaxCookieBytes = 4096;

    CookieJar() = default;
    explicit CookieJar(PublicSuffixFn is_public_suffix) : m_public_suffix(std::move(is_public_suffix)) {}

    // Records every Set-Cookie in `headers`, scoped by `url`. Expired cookies
    // (Max-Age in the past / a past Expires) are dropped from the jar.
    void store(std::string_view url, const Headers &headers) {
        const detail::CookieUrl parsed = detail::cookie_url(url);
        if (parsed.host.empty()) {
            return; // no host to scope a cookie to
        }
        // Parse and validate user-supplied public-suffix predicates outside the
        // lock: the callback is allowed to re-enter the jar or throw.
        std::vector<Cookie> candidates;
        const bool secure_channel = parsed.secure || loopback_domain(parsed.host);
        for (const auto &[name, value] : headers) {
            if (name != field::set_cookie) {
                continue;
            }
            auto cookie = parse_set_cookie(value, parsed);
            if (!cookie) {
                continue;
            }
            // RFC 6265bis §5.3: a Secure cookie delivered over a non-secure
            // scheme must be discarded. Otherwise a plaintext hop can plant a
            // cookie that is later sent over HTTPS (session fixation). The
            // loopback exception mirrors matches().
            if (cookie->secure && !parsed.secure && !loopback_domain(parsed.host)) {
                continue;
            }
            // RFC 6265 §5.3 step 6: a Domain attribute that does not cover the
            // request host makes the whole cookie invalid (it is not silently
            // broadened to the host). A public suffix (or a single label such
            // as "com") is rejected too: otherwise evil.com could set
            // Domain=com and have the cookie sent to every .com origin sharing
            // this jar.
            if (!cookie->host_only &&
                (!domain_matches(cookie->domain, parsed.host) || !domain_is_acceptable(cookie->domain))) {
                continue;
            }
            candidates.push_back(std::move(*cookie));
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        for (const Cookie &incoming : candidates) {
            // Same (name, domain, path) replaces the previous cookie. An
            // expired cookie is the deletion form: remove the old one and do
            // not store the tombstone.
            const auto same_key = [&](const Cookie &existing) {
                return existing.name == incoming.name && iequals_ci(existing.domain, incoming.domain) &&
                       existing.path == incoming.path;
            };
            // RFC 6265bis §5.7: a cookie received over a non-secure channel
            // must not overwrite or delete an existing Secure cookie.
            if (!secure_channel && std::any_of(m_cookies.begin(), m_cookies.end(), [&](const Cookie &existing) {
                    return existing.secure && same_key(existing);
                })) {
                continue;
            }
            const bool deleting = expired(incoming);
            std::uint64_t creation = ++m_next_creation;
            bool replacing = false;
            for (const auto &existing : m_cookies) {
                if (same_key(existing)) {
                    creation = existing.creation;
                    replacing = true;
                    break;
                }
            }
            const std::size_t cookie_bytes =
                incoming.name.size() + incoming.value.size() + incoming.domain.size() + incoming.path.size();
            // Validate a new cookie before touching an existing entry: an
            // oversized or over-cap new cookie must not delete the old one.
            const bool store_ok =
                !deleting && cookie_bytes <= kMaxCookieBytes && (replacing || m_cookies.size() < kMaxCookies);
            if (!deleting && !store_ok) {
                continue;
            }
            m_cookies.erase(std::remove_if(m_cookies.begin(), m_cookies.end(), same_key), m_cookies.end());
            if (store_ok) {
                Cookie stored = incoming;
                stored.creation = creation;
                m_cookies.push_back(std::move(stored));
            }
        }
        drop_expired_locked();
    }

    // The Cookie header value for `url` ("a=b; c=d"), or empty when nothing
    // matches. RFC 6265 §5.4.2 orders longer paths first, then older cookies.
    std::string cookie_header(std::string_view url) const {
        std::lock_guard<std::mutex> lock(m_mutex);
        const detail::CookieUrl parsed = detail::cookie_url(url);
        std::vector<const Cookie *> matches_list;
        for (const auto &cookie : m_cookies) {
            // A jar may outlive the cookie's Max-Age/Expires; RFC 6265 §5.4
            // requires filtering at send time, not only when storing.
            if (expired(cookie) || !matches(cookie, parsed)) {
                continue;
            }
            matches_list.push_back(&cookie);
        }
        std::stable_sort(matches_list.begin(), matches_list.end(), [](const Cookie *left, const Cookie *right) {
            if (left->path.size() != right->path.size()) {
                return left->path.size() > right->path.size();
            }
            return left->creation < right->creation;
        });
        std::string out;
        for (const Cookie *cookie : matches_list) {
            if (!out.empty()) {
                out += "; ";
            }
            out += cookie->name;
            out += '=';
            out += cookie->value;
        }
        return out;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_cookies.clear();
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_cookies.size();
    }

  private:
    struct Cookie {
        std::string name;
        std::string value;
        std::string domain;   // canonicalized host, or the Domain attribute
        std::string path;     // request-directory prefix by default
        bool host_only{true}; // no Domain attribute: exact host only
        bool secure{false};
        // Unix seconds; std::nullopt = session cookie (never ages out here).
        std::optional<std::int64_t> expires{};
        // RFC 6265 §5.4.2 creation order; preserved when a same-key cookie is
        // replaced.
        std::uint64_t creation{0};
    };

    static bool expired(const Cookie &cookie) { return cookie.expires.has_value() && now_unix() >= *cookie.expires; }

    void drop_expired_locked() {
        m_cookies.erase(std::remove_if(m_cookies.begin(), m_cookies.end(), expired), m_cookies.end());
    }

    // localhost / *.localhost and loopback IP literals are potentially
    // trustworthy origins (Go's cookiejar secureMatch).
    static bool loopback_domain(std::string_view domain) {
        // Parse real IP literals rather than prefix-matching: "127.evil.com"
        // is a DNS name, not loopback, and must not grant a Secure cookie an
        // http exception.
        std::string_view address = domain;
        if (address.size() >= 2 && address.front() == '[' && address.back() == ']') {
            address = address.substr(1, address.size() - 2);
        }
        if (detail::is_loopback(address)) {
            return true;
        }
        const auto dot = domain.rfind('.');
        const auto last = dot == std::string_view::npos ? domain : domain.substr(dot + 1);
        return iequals_ci(last, "localhost");
    }

    // Whether a request to `url` may carry this cookie. Domain: exact host when
    // host-only, or a '.'-bounded suffix otherwise (a Domain of "example.com"
    // matches "example.com" and "app.example.com" but not "notexample.com").
    // Path: the request path must begin with the cookie's. Secure: https, or a
    // loopback origin (localhost / 127.0.0.0/8 / ::1).
    static bool matches(const Cookie &cookie, const detail::CookieUrl &url) {
        // Secure cookies travel over https, and over http to a trustworthy
        // loopback origin (RFC 6265bis §5.4 / browser behavior). Go's
        // net/http/cookiejar has the same localhost and 127.0.0.0/8 exception;
        // without it the same client code sends a different Cookie header to a
        // local test server than Go does.
        if (url.scheme != "https" && cookie.secure && !loopback_domain(cookie.domain)) {
            return false;
        }
        if (cookie.host_only) {
            if (!iequals_ci(cookie.domain, url.host)) {
                return false;
            }
        } else if (!domain_matches(cookie.domain, url.host)) {
            return false;
        }
        if (!path_matches(cookie.path, url.path.empty() ? "/" : url.path)) {
            return false;
        }
        return true;
    }

    static bool looks_like_ip(std::string_view domain) {
        if (domain.find(':') != std::string_view::npos)
            return true; // IPv6 literal
        bool digits_and_dots = domain.find('.') != std::string_view::npos;
        for (char c : domain) {
            if ((c < '0' || c > '9') && c != '.') {
                digits_and_dots = false;
                break;
            }
        }
        return digits_and_dots;
    }

    // Whether a Domain attribute may scope a cookie at all. A single-label
    // domain is a public suffix (com, io, local...), and an IP literal has no
    // subdomains; both are host-only in practice. The optional predicate adds
    // the full public-suffix check (co.uk, github.io, ...).
    bool domain_is_acceptable(std::string_view domain) const {
        if (domain.empty() || domain.front() == '.' || domain.back() == '.' ||
            domain.find("..") != std::string_view::npos)
            return false;
        if (domain.find('.') == std::string_view::npos)
            return false;
        if (looks_like_ip(domain))
            return false;
        if (!m_public_suffix) {
            return true;
        }
        try {
            return !m_public_suffix(domain);
        } catch (...) {
            return false;
        }
    }

    // Go's ParseSetCookie drops a Domain attribute whose name does not parse
    // as a DNS domain (leaving the cookie host-only). A leading dot has already
    // been stripped by the caller; a single trailing dot is accepted here and
    // then rejected by domain_is_acceptable as Go's cookiejar rejects it.
    static bool valid_domain_attribute(std::string_view domain) {
        if (domain.empty() || domain.size() > 255 || domain.front() == '.')
            return false;
        bool saw_alpha = false;
        std::size_t label_length = 0;
        char previous = 0;
        for (const char ch : domain) {
            const unsigned char c = static_cast<unsigned char>(ch);
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
                saw_alpha = true;
                ++label_length;
            } else if ((c >= '0' && c <= '9') || c == '-') {
                if (c == '-' && label_length == 0)
                    return false;
                ++label_length;
            } else if (c == '.') {
                if (label_length == 0 || previous == '-')
                    return false;
                label_length = 0;
            } else {
                return false;
            }
            if (label_length > 63)
                return false;
            previous = ch;
        }
        return label_length <= 63 && previous != '-' && saw_alpha;
    }

    static bool domain_matches(std::string_view cookie_domain, std::string_view host) {
        if (cookie_domain.empty()) {
            return false;
        }
        if (iequals_ci(host, cookie_domain)) {
            return true;
        }
        // Domain matching is case-insensitive (RFC 6265 §5.1.3). The exact
        // branch already uses iequals_ci; the suffix must too, or a host with
        // any uppercase letter silently rejects every sub-domain cookie.
        if (host.size() > cookie_domain.size() &&
            iequals_ci(host.substr(host.size() - cookie_domain.size()), cookie_domain) &&
            host[host.size() - cookie_domain.size() - 1] == '.') {
            return true;
        }
        return false;
    }

    static bool path_matches(std::string_view cookie_path, std::string_view request_path) {
        if (request_path.starts_with(cookie_path)) {
            // A cookie Path of "/" matches everything; otherwise the match must
            // end on a segment boundary ("/api" does not match "/apix").
            // RFC 6265 §5.1.4: a cookie-path ending in "/" matches everything
            // below it, not only an exact path or a "/"-delimited child.
            return cookie_path.size() == 1 /* "/" */ || cookie_path.back() == '/' ||
                   request_path.size() == cookie_path.size() || request_path[cookie_path.size()] == '/';
        }
        return false;
    }

    // RFC 6265 §5.1.1 cookie-date parsing: flexible delimiters and the legacy
    // two-digit-year forms, unlike the strict IMF-fixdate HTTP header parser.
    static std::optional<std::int64_t> parse_cookie_date(std::string_view input) {
        const auto is_delim = [](unsigned char c) noexcept {
            return c == 0x09 || (c >= 0x20 && c <= 0x2F) || (c >= 0x3B && c <= 0x40) || (c >= 0x5B && c <= 0x60) ||
                   (c >= 0x7B && c <= 0x7E);
        };
        const auto parse_digits = [](std::string_view text) -> std::optional<int> {
            if (text.empty() || text.size() > 4) {
                return std::nullopt;
            }
            int value = 0;
            for (const char c : text) {
                if (c < '0' || c > '9') {
                    return std::nullopt;
                }
                value = value * 10 + (c - '0');
            }
            return value;
        };
        bool have_time = false;
        bool have_day = false;
        bool have_month = false;
        bool have_year = false;
        int hour = 0;
        int minute = 0;
        int second = 0;
        int day = 0;
        int month = 0;
        int year = 0;
        std::size_t pos = 0;
        while (pos < input.size()) {
            while (pos < input.size() && is_delim(static_cast<unsigned char>(input[pos]))) {
                ++pos;
            }
            if (pos >= input.size()) {
                break;
            }
            const std::size_t start = pos;
            while (pos < input.size() && !is_delim(static_cast<unsigned char>(input[pos]))) {
                ++pos;
            }
            const std::string_view token = input.substr(start, pos - start);
            if (!have_time && token.find(':') != std::string_view::npos) {
                const std::size_t c1 = token.find(':');
                const std::size_t c2 = token.find(':', c1 + 1);
                if (c2 == std::string_view::npos || token.find(':', c2 + 1) != std::string_view::npos) {
                    continue;
                }
                const auto h = parse_digits(token.substr(0, c1));
                const auto m = parse_digits(token.substr(c1 + 1, c2 - c1 - 1));
                const auto s = parse_digits(token.substr(c2 + 1));
                if (h && m && s && *h >= 0 && *h <= 23 && *m >= 0 && *m <= 59 && *s >= 0 && *s <= 59) {
                    hour = *h;
                    minute = *m;
                    second = *s;
                    have_time = true;
                }
                continue;
            }
            if (const auto digits = parse_digits(token)) {
                if (!have_day && token.size() <= 2) {
                    if (*digits >= 1 && *digits <= 31) {
                        day = *digits;
                        have_day = true;
                    }
                    continue;
                }
                if (!have_year) {
                    if (token.size() <= 2) {
                        year = *digits <= 69 ? 2000 + *digits : 1900 + *digits;
                    } else if (*digits >= 1601) {
                        year = *digits;
                    }
                    if (*digits >= 1601 || token.size() <= 2) {
                        have_year = true;
                    }
                    continue;
                }
                continue;
            }
            if (!have_month && token.size() >= 3) {
                for (int i = 0; i < 12; ++i) {
                    if (iequals_ci(token.substr(0, 3), detail::kMonths[i])) {
                        month = i + 1;
                        have_month = true;
                        break;
                    }
                }
            }
        }
        if (!have_time || !have_day || !have_month || !have_year || year < 1601 || year > 9999) {
            return std::nullopt;
        }
        // Validate the calendar day via the civil-date round trip.
        const std::int64_t y = static_cast<std::int64_t>(year) - (month <= 2 ? 1 : 0);
        const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
        const unsigned yoe = static_cast<unsigned>(y - era * 400);
        const unsigned doy =
            (153u * static_cast<unsigned>(month + (month > 2 ? -3 : 9)) + 2u) / 5u + static_cast<unsigned>(day - 1);
        const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
        const std::int64_t days = era * 146097 + static_cast<std::int64_t>(doe) - 719468;
        const auto back = detail::civil_from_days(days);
        if (back.year != year || static_cast<int>(back.month) != month || static_cast<int>(back.day) != day) {
            return std::nullopt;
        }
        return days * 86400 + hour * 3600 + minute * 60 + second;
    }

    // Parses one "name=value; Domain=...; ..." header against the request URL
    // that produced it (defaults: host-only, path = the request's directory).

    static std::optional<Cookie> parse_set_cookie(std::string_view header, const detail::CookieUrl &url) {
        const std::size_t semi = header.find(';');
        const std::size_t eq = header.find('=');
        // The '=' must belong to the first ';'-separated segment. Searching the
        // whole header let "novalue; Path=/" pair the name with an attribute
        // and the size_t subtraction below underflow.
        if (eq == std::string_view::npos || (semi != std::string_view::npos && eq > semi)) {
            return std::nullopt;
        }
        Cookie out;
        out.name = std::string{trim_ows(header.substr(0, eq))};
        if (out.name.empty() || !is_http_token(out.name)) {
            return std::nullopt;
        }
        const std::string_view first_value =
            header.substr(eq + 1, semi == std::string_view::npos ? std::string_view::npos : semi - eq - 1);
        const std::string_view trimmed_value = trim_ows(first_value);
        if (!valid_cookie_value(trimmed_value, /*allow_quoted=*/true)) {
            return std::nullopt;
        }
        out.value = std::string{trimmed_value};
        out.domain = url.host; // host-only default
        out.path = request_directory(url.path);

        // Attributes follow the first ';'-separated segment.
        bool max_age_seen = false;
        std::size_t pos = semi == std::string_view::npos ? header.size() : semi + 1;
        for (;;) {
            const std::size_t next = header.find(';', pos);
            const std::string_view attr =
                trim_ows(header.substr(pos, next == std::string_view::npos ? std::string_view::npos : next - pos));
            const std::size_t attr_eq = attr.find('=');
            const std::string_view key = trim_ows(attr.substr(0, attr_eq));
            std::string_view val =
                attr_eq == std::string_view::npos ? std::string_view{} : trim_ows(attr.substr(attr_eq + 1));
            if (iequals_ci(key, "domain")) {
                if (!val.empty() && val.front() == '.') {
                    val.remove_prefix(1);
                }
                if (!val.empty() && valid_domain_attribute(val)) {
                    out.domain = ascii_lower_copy(val);
                    out.host_only = false;
                }
            } else if (iequals_ci(key, "path")) {
                // RFC 6265 §5.3 step 7: a Path that is missing or does not
                // start with '/' falls back to the default-path; it is not
                // prefixed into a different path.
                out.path = !val.empty() && val.front() == '/' ? std::string{val} : request_directory(url.path);
            } else if (iequals_ci(key, "secure")) {
                out.secure = true;
            } else if (iequals_ci(key, "max-age")) {
                // Max-Age wins over Expires regardless of attribute order.
                if (parse_max_age(val, out.expires)) {
                    max_age_seen = true;
                }
            } else if (iequals_ci(key, "expires")) {
                if (!max_age_seen) {
                    if (const auto unix = parse_cookie_date(val)) {
                        out.expires = *unix;
                    }
                }
            }
            if (next == std::string_view::npos) {
                break;
            }
            pos = next + 1;
        }
        // RFC 6265bis §4.1.3 prefix constraints. A non-conforming prefixed
        // cookie is discarded, not stored without its promise: otherwise a
        // subdomain could set "__Host-x" with Domain=example.com and replace the
        // parent's host-locked cookie.
        if (out.name.rfind("__Host-", 0) == 0) {
            if (!out.secure || !out.host_only || out.path != "/") {
                return std::nullopt;
            }
        } else if (out.name.rfind("__Secure-", 0) == 0) {
            if (!out.secure) {
                return std::nullopt;
            }
        }
        return out;
    }

    // The directory of a request path, for the Path default ("/a/b/c" -> "/a/b";
    // "/a" -> "/"; "" -> "/").
    static std::string request_directory(std::string_view path) {
        if (path.empty()) {
            return "/";
        }
        const std::size_t slash = path.rfind('/');
        if (slash <= 1) {
            return "/";
        }
        return std::string{path.substr(0, slash)};
    }

    static bool parse_unsigned(std::string_view s, std::int64_t &value) {
        if (s.empty()) {
            return false;
        }
        std::int64_t v = 0;
        for (char c : s) {
            if (c < '0' || c > '9') {
                return false;
            }
            const auto digit = static_cast<std::int64_t>(c - '0');
            if (v > (std::numeric_limits<std::int64_t>::max() - digit) / 10) {
                return false; // overflow: ignore the malformed attribute
            }
            v = v * 10 + digit;
        }
        value = v;
        return true;
    }

    // Max-Age accepts a leading '-' (a negative lifetime means "expire now").
    // Zero and negative both map to an already-expired timestamp.
    static bool parse_max_age(std::string_view s, std::optional<std::int64_t> &out) {
        const bool negative = !s.empty() && s.front() == '-';
        if (negative) {
            s.remove_prefix(1);
        }
        std::int64_t value = 0;
        if (!parse_unsigned(s, value)) {
            return false;
        }
        if (negative || value == 0) {
            out = 0;
            return true;
        }
        const std::int64_t now = now_unix();
        if (value > std::numeric_limits<std::int64_t>::max() - now) {
            return false;
        }
        out = now + value;
        return true;
    }

    mutable std::mutex m_mutex;
    PublicSuffixFn m_public_suffix;
    std::vector<Cookie> m_cookies;
    std::uint64_t m_next_creation{0};
};

} // namespace simple_http