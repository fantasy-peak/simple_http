// core/accept_encoding.h: which content codings a client will take, and at what
// quality.
//
// The properties worth pinning here are the two that a substring search gets
// wrong: an explicit q=0 is a *refusal* rather than an absence, and identity
// has a default that only "*;q=0" overrides.

#include <catch2/catch_test_macros.hpp>
#include <clocale>
#include <string>
#include <string_view>

#include <simple_http/encoding/accept_encoding.h>
#include <simple_http/proto.h>

using namespace simple_http;

TEST_CASE("accept_encoding: an absent header accepts everything by default", "[accept_encoding]") {
    const AcceptEncoding ae = parse_accept_encoding("");

    // "Not mentioned" is -1, not 0: the caller resolves the default, and for
    // identity that default is "acceptable" (RFC 9110 §12.5.3).
    CHECK(ae.br == -1.0);
    CHECK(ae.gzip == -1.0);
    CHECK(ae.wildcard == -1.0);
    CHECK(ae.identity == -1.0);

    CHECK(identity_q(ae) == 1.0);
    CHECK(coding_q(ae.br, ae) == -1.0); // nothing to say about brotli
}

TEST_CASE("accept_encoding: a listed coding is accepted at q=1 by default", "[accept_encoding]") {
    const AcceptEncoding ae = parse_accept_encoding("gzip, deflate, br");
    CHECK(coding_q(ae.gzip, ae) == 1.0);
    CHECK(coding_q(ae.br, ae) == 1.0);
    CHECK(identity_q(ae) == 1.0);
}

TEST_CASE("accept_encoding: q=0 is a refusal, not an absence", "[accept_encoding]") {
    // The bug this guards: a substring search for "br" finds it and hands the
    // client a brotli body it just said it cannot decode.
    const AcceptEncoding ae = parse_accept_encoding("gzip, br;q=0");
    CHECK(coding_q(ae.br, ae) == 0.0);
    CHECK(coding_q(ae.gzip, ae) == 1.0);

    // Explicit values win over the wildcard.
    const AcceptEncoding mixed = parse_accept_encoding("br;q=0.2, gzip;q=0.8, *;q=0.1");
    CHECK(coding_q(mixed.br, mixed) == 0.2);
    CHECK(coding_q(mixed.gzip, mixed) == 0.8);
}

TEST_CASE("accept_encoding: identity has a default that only a wildcard can refuse", "[accept_encoding]") {
    // Unmentioned: acceptable.
    CHECK(identity_q(parse_accept_encoding("gzip")) == 1.0);

    // "*;q=0" refuses everything not named, identity included.
    CHECK(identity_q(parse_accept_encoding("*;q=0")) == 0.0);

    // An explicit value wins over the wildcard, in both directions.
    CHECK(identity_q(parse_accept_encoding("identity;q=0")) == 0.0);
    CHECK(identity_q(parse_accept_encoding("identity;q=0, *;q=1")) == 0.0);
    CHECK(identity_q(parse_accept_encoding("identity;q=0.5, *;q=0")) == 0.5);

    // A lone "*" is not a refusal of identity.
    CHECK(identity_q(parse_accept_encoding("*")) == 1.0);
    CHECK(coding_q(parse_accept_encoding("*").br, parse_accept_encoding("*")) == 1.0);
}

TEST_CASE("accept_encoding: coding names are matched case-insensitively", "[accept_encoding]") {
    // RFC 9110 §8.4.1: content-coding names are case-insensitive.
    const AcceptEncoding upper = parse_accept_encoding("GZIP, BR");
    CHECK(coding_q(upper.gzip, upper) == 1.0);
    CHECK(coding_q(upper.br, upper) == 1.0);

    // x-gzip is the historical spelling of gzip.
    const AcceptEncoding legacy = parse_accept_encoding("x-gzip");
    CHECK(coding_q(legacy.gzip, legacy) == 1.0);
}

TEST_CASE("accept_encoding: a malformed qvalue", "[accept_encoding]") {
    // Several shapes, three different outcomes. Recorded rather than endorsed:
    // the port kept the behaviour it had, and pinning it means any future change
    // has to be deliberate.
    //
    // Non-numeric from the first character: the scan stops immediately and `q`
    // keeps its default of 1.0.
    CHECK(parse_accept_encoding("br;q=abc").br == 1.0);

    // The locale-independent parser reads the numeric prefix and stops at the
    // second dot, so trailing garbage yields the numeric prefix.
    CHECK(parse_accept_encoding("br;q=1.2.3").br == 1.2);

    // A bare "q" with no '=' is ignored entirely, leaving the default.
    CHECK(parse_accept_encoding("br;q").br == 1.0);

    // A bare dot has no digits and produces 0.
    CHECK(parse_accept_encoding("br;q=.").br == 0.0);
}

TEST_CASE("accept_encoding: qvalue parsing is locale-independent", "[accept_encoding]") {
    CHECK(parse_qvalue("0.8") == 0.8);
    CHECK(parse_qvalue(" 0.5 ") == 0.5);

    // strtod/std::stod read the decimal point through LC_NUMERIC. In a
    // comma-decimal locale they stop at '.', turning q=0.8 into q=0 and
    // silently disabling compression. Only run this half where such a locale
    // is installed; restore the process locale afterwards.
    const char *saved = std::setlocale(LC_NUMERIC, nullptr);
    const std::string restore = saved != nullptr ? saved : "C";
    const bool switched =
        std::setlocale(LC_NUMERIC, "de_DE.UTF-8") != nullptr || std::setlocale(LC_NUMERIC, "de_DE.utf8") != nullptr;
    if (switched) {
        CHECK(parse_qvalue("0.8") == 0.8);
        const auto ae = parse_accept_encoding("gzip;q=0.8, br;q=0.5");
        CHECK(ae.gzip == 0.8);
        CHECK(ae.br == 0.5);
        std::setlocale(LC_NUMERIC, restore.c_str());
    }
}

TEST_CASE("accept_encoding: q is a parameter name, matched case-insensitively", "[accept_encoding]") {
    // 'Q' is the same parameter (HTTP field values are case-insensitive).
    const auto upper = parse_accept_encoding("br;Q=0");
    CHECK(coding_q(upper.br, upper) == 0.0);

    // 'quality' is a different parameter; the old "find any q" mistook it for q.
    const auto named = parse_accept_encoding("gzip;quality=0");
    CHECK(coding_q(named.gzip, named) == 1.0);

    // A q inside another parameter's value is not the q parameter either.
    const auto embedded = parse_accept_encoding("gzip;mode=q=0");
    CHECK(coding_q(embedded.gzip, embedded) == 1.0);
}
