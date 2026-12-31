// Go client probes for the server differential.
//
// Each group is built into its own binary; every probe sends the same request
// to the C++ reference server and to the Go reference server and prints two
// JSON observations per case (target=cpp and target=go). The runner pairs them
// and diffs the fields.
package main

import (
	"bufio"
	"bytes"
	"compress/gzip"
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/tls"
	"encoding/base64"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/cookiejar"
	"os"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/gorilla/websocket"
	"github.com/quic-go/quic-go/http3"
	"golang.org/x/net/http2"
)

var defaultGroup = "routing"

type caseSpec struct {
	ID         string
	Protocol   string // h1 | h2c | tls | h3
	Method     string
	Path       string
	Headers    map[string]string
	Host       string
	Body       []byte
	Chunked    bool
	Trailers   map[string]string
	Decompress bool
	Compare    string // optional note for the runner
}

type observation struct {
	Case         string              `json:"case"`
	Target       string              `json:"target"`
	Mode         string              `json:"mode,omitempty"`
	Status       *int                `json:"status,omitempty"`
	Version      string              `json:"version"`
	Headers      map[string][]string `json:"headers"`
	Body         string              `json:"body"`
	BodyEncoding string              `json:"body_encoding"`
	Framing      string              `json:"framing,omitempty"`
	Error        *string             `json:"error,omitempty"`
	Notes        map[string]string   `json:"notes,omitempty"`
}

func emit(obs observation) {
	data, err := json.Marshal(obs)
	if err != nil {
		fmt.Fprintf(os.Stderr, "marshal: %v\n", err)
		return
	}
	fmt.Println(string(data))
}

func baseFor(target, protocol, cppH1, cppH2C, cppTLS, cppH3, cppMTLS, goH1, goH2C, goTLS, goH3,
	goMTLS string) string {
	if target == "cpp" {
		switch protocol {
		case "h2c":
			return cppH2C
		case "tls":
			return cppTLS
		case "h3":
			return cppH3
		case "mtls", "mtls-nocert":
			return cppMTLS
		default:
			return cppH1
		}
	}
	switch protocol {
	case "h2c":
		return goH2C
	case "tls":
		return goTLS
	case "h3":
		return goH3
	case "mtls", "mtls-nocert":
		return goMTLS
	default:
		return goH1
	}
}

func clientFor(protocol string, jar http.CookieJar) *http.Client {
	var transport http.RoundTripper
	switch protocol {
	case "h2c":
		transport = &http2.Transport{
			AllowHTTP: true,
			DialTLSContext: func(ctx context.Context, network, addr string,
				cfg *tls.Config) (net.Conn, error) {
				var dialer net.Dialer
				return dialer.DialContext(ctx, network, addr)
			},
		}
	case "tls":
		transport = &http.Transport{
			TLSClientConfig:   &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12},
			ForceAttemptHTTP2: true,
		}
	case "h3":
		transport = &http3.Transport{
			TLSClientConfig: &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS13},
		}
	case "mtls", "mtls-nocert":
		cfg := &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12}
		if protocol == "mtls" {
			// The test cert has no SAN, so verification is off; what is under
			// test is the server's client-certificate requirement.
			cert, err := tls.LoadX509KeyPair("./test/tls_certificates/client_cert.pem",
				"./test/tls_certificates/client_key.pem")
			if err == nil {
				cfg.Certificates = []tls.Certificate{cert}
			}
		}
		transport = &http.Transport{TLSClientConfig: cfg}
	default:
		plain := http.DefaultTransport.(*http.Transport).Clone()
		plain.DisableCompression = true
		transport = plain
	}
	return &http.Client{
		Transport: transport,
		Timeout:   10 * time.Second,
		Jar:       jar,
		CheckRedirect: func(*http.Request, []*http.Request) error {
			return http.ErrUseLastResponse
		},
	}
}

func classify(err error) string {
	if err == nil {
		return ""
	}
	var netErr net.Error
	if errors.As(err, &netErr) && netErr.Timeout() {
		return "timeout"
	}
	if errors.Is(err, context.DeadlineExceeded) || os.IsTimeout(err) {
		return "timeout"
	}
	text := err.Error()
	if strings.Contains(text, "connection refused") || strings.Contains(text, "connect:") {
		return "connect"
	}
	// Both reference servers reject a missing client certificate with the TLS
	// "certificate required" alert, so the handshake-failure slug is shared.
	if strings.Contains(text, "certificate required") || strings.Contains(text, "bad certificate") {
		return "client_cert_required"
	}
	return "other"
}

func framingOf(resp *http.Response) string {
	for _, encoding := range resp.TransferEncoding {
		if strings.EqualFold(encoding, "chunked") {
			return "chunked"
		}
	}
	if resp.ContentLength >= 0 {
		return "content-length"
	}
	return "none"
}

func protoName(proto string) string {
	switch {
	case strings.HasPrefix(proto, "HTTP/2"):
		return "HTTP/2"
	case strings.HasPrefix(proto, "HTTP/3"):
		return "HTTP/3"
	default:
		return proto
	}
}

func gzipBytes(data []byte) []byte {
	var buffer bytes.Buffer
	writer := gzip.NewWriter(&buffer)
	_, _ = writer.Write(data)
	_ = writer.Close()
	return buffer.Bytes()
}

func buildRequest(base string, spec caseSpec) (*http.Request, error) {
	target := spec.Path
	if target == "" {
		target = "/"
	}
	method := spec.Method
	if method == "" {
		method = http.MethodGet
	}
	var body io.Reader
	if spec.Body != nil {
		body = bytes.NewReader(spec.Body)
	}
	request, err := http.NewRequest(method, base+target, body)
	if err != nil {
		return nil, err
	}
	if spec.Chunked {
		request.ContentLength = -1
	}
	if spec.Host != "" {
		request.Host = spec.Host
	}
	for name, value := range spec.Headers {
		request.Header.Set(name, value)
	}
	if len(spec.Trailers) > 0 {
		request.Trailer = http.Header{}
		for name, value := range spec.Trailers {
			request.Trailer.Set(name, value)
		}
	}
	request.Header.Set("User-Agent", "diff-server-probe")
	return request, nil
}

func observe(resp *http.Response, err error, decompress bool) observation {
	obs := observation{Headers: map[string][]string{}, BodyEncoding: "utf8"}
	if err != nil {
		reason := classify(err)
		obs.Error = &reason
		return obs
	}
	defer resp.Body.Close()
	status := resp.StatusCode
	obs.Status = &status
	obs.Version = protoName(resp.Proto)
	obs.Framing = framingOf(resp)
	for name, values := range resp.Header {
		obs.Headers[strings.ToLower(name)] = values
	}
	data, readErr := io.ReadAll(resp.Body)
	if readErr != nil {
		reason := classify(readErr)
		obs.Error = &reason
		return obs
	}
	if decompress && strings.Contains(resp.Header.Get("Content-Encoding"), "gzip") {
		reader, err := gzip.NewReader(bytes.NewReader(data))
		if err == nil {
			if plain, err := io.ReadAll(reader); err == nil {
				data = plain
			}
			_ = reader.Close()
		}
	}
	if utf8.Valid(data) {
		obs.Body = string(data)
	} else {
		obs.Body = base64.StdEncoding.EncodeToString(data)
		obs.BodyEncoding = "base64"
	}
	if len(resp.Trailer) > 0 {
		obs.Notes = map[string]string{}
		for name, values := range resp.Trailer {
			obs.Notes["trailer."+strings.ToLower(name)] = strings.Join(values, ",")
		}
	}
	return obs
}

type harness struct {
	cppH1, cppH2C, cppTLS, cppH3, cppMTLS string
	goH1, goH2C, goTLS, goH3, goMTLS      string
	cppRaw, goRaw                         string
}

func (h harness) rawBase(target string) string {
	if target == "cpp" {
		return h.cppRaw
	}
	return h.goRaw
}

func (h harness) base(target string, spec caseSpec) string {
	return baseFor(target, spec.Protocol, h.cppH1, h.cppH2C, h.cppTLS, h.cppH3, h.cppMTLS,
		h.goH1, h.goH2C, h.goTLS, h.goH3, h.goMTLS)
}

func (h harness) run(spec caseSpec) {
	for _, target := range []string{"cpp", "go"} {
		client := clientFor(spec.Protocol, nil)
		request, err := buildRequest(h.base(target, spec), spec)
		obs := observation{}
		if err != nil {
			reason := "other"
			obs = observation{Error: &reason}
		} else {
			resp, err := client.Do(request)
			obs = observe(resp, err, spec.Decompress)
		}
		obs.Case = spec.ID
		obs.Target = target
		emit(obs)
	}
}

// ---------------------------------------------------------------------------
// groups
// ---------------------------------------------------------------------------

func routingCases() []caseSpec {
	return []caseSpec{
		{ID: "routing.exact", Method: "GET", Path: "/plain"},
		{ID: "routing.template", Method: "GET", Path: "/users/42"},
		{ID: "routing.template_invalid", Method: "GET", Path: "/users/abc"},
		{ID: "routing.catchall", Method: "GET", Path: "/files/a/b/c"},
		{ID: "routing.exact_before_template", Method: "GET", Path: "/files/static"},
		{ID: "routing.template_single", Method: "GET", Path: "/files/7"},
		{ID: "routing.regex", Method: "GET", Path: "/api/x/y"},
		{ID: "routing.method_get", Method: "GET", Path: "/method"},
		{ID: "routing.method_post", Method: "POST", Path: "/method"},
		{ID: "routing.method_not_allowed", Method: "DELETE", Path: "/method"},
		{ID: "routing.options", Method: "OPTIONS", Path: "/method"},
		{ID: "routing.head", Method: "HEAD", Path: "/plain"},
		{ID: "routing.host_root", Method: "GET", Path: "/who", Host: "example.com"},
		{ID: "routing.host_api", Method: "GET", Path: "/who", Host: "api.example.com"},
		{ID: "routing.host_wildcard", Method: "GET", Path: "/who", Host: "app.example.com"},
		{ID: "routing.host_port", Method: "GET", Path: "/who", Host: "api.example.com:8080"},
		{ID: "routing.host_lookalike", Method: "GET", Path: "/who", Host: "evil-example.com"},
		{ID: "routing.fallback", Method: "GET", Path: "/definitely-not-a-route.json"},
		{ID: "routing.query_duplicate", Method: "GET", Path: "/list?q=a&q=b&page=2"},
		// Any-method routes accept extension tokens too (RFC 9110 method = token).
		{ID: "routing.custom_method", Method: "PURGE", Path: "/plain"},
		// The router must see the same method/path/authority over h2 and h3 as
		// it does over HTTP/1.1.
		{ID: "routing.template_h2", Method: "GET", Path: "/users/42", Protocol: "h2c"},
		{ID: "routing.method_not_allowed_h2", Method: "DELETE", Path: "/method", Protocol: "h2c"},
		{ID: "routing.options_h2", Method: "OPTIONS", Path: "/method", Protocol: "h2c"},
		{ID: "routing.host_api_h2", Method: "GET", Path: "/who", Host: "api.example.com", Protocol: "h2c"},
		{ID: "routing.fallback_h3", Method: "GET", Path: "/definitely-not-a-route.json", Protocol: "h3"},
	}
}

func bodyCases() []caseSpec {
	return []caseSpec{
		{ID: "body.json_valid", Method: "POST", Path: "/json",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":"book","age":3}`)},
		{ID: "body.json_invalid", Method: "POST", Path: "/json",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{bad`)},
		{ID: "body.json_type_mismatch", Method: "POST", Path: "/json",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":123,"age":3}`)},
		{ID: "body.json_missing", Method: "POST", Path: "/json",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":"book"}`)},
		{ID: "body.form", Method: "POST", Path: "/form",
			Headers: map[string]string{"Content-Type": "application/x-www-form-urlencoded"},
			Body:    []byte("name=book&age=3")},
		{ID: "body.multipart_form", Method: "POST", Path: "/multipart",
			Headers: map[string]string{"Content-Type": "multipart/form-data; boundary=diff-boundary"},
			Body: []byte("--diff-boundary\r\n" +
				"Content-Disposition: form-data; name=\"name\"\r\n\r\nbook\r\n" +
				"--diff-boundary\r\n" +
				"Content-Disposition: form-data; name=\"upload\"; filename=\"a.txt\"\r\n" +
				"Content-Type: text/plain\r\n\r\nhello\r\n" +
				"--diff-boundary--\r\n")},
		{ID: "body.drain_1m", Method: "POST", Path: "/drain", Body: bytes.Repeat([]byte("x"), 1<<20)},
		// Ask both servers to decide before the body is written. Without Expect,
		// an instrumented server may reset the socket while the 2 MiB body is
		// still in flight, which looks like a client-side error instead of 413.
		{ID: "body.too_large", Method: "POST", Path: "/drain",
			Headers: map[string]string{"Expect": "100-continue"},
			Body:    bytes.Repeat([]byte("x"), 2<<20)},
		{ID: "body.chunked_echo", Method: "POST", Path: "/echo", Body: []byte("chunked body"), Chunked: true},
		// A second Read after EOF must report EOF, not wait for the next request.
		{ID: "body.read_twice", Method: "POST", Path: "/body/read-twice", Body: []byte("hello"), Chunked: true},
		{ID: "body.expect_ok", Method: "POST", Path: "/expect-ok",
			Headers: map[string]string{"Expect": "100-continue"}, Body: []byte("hello!")},
		{ID: "body.expect_reject", Method: "POST", Path: "/expect-reject",
			Headers: map[string]string{"Expect": "100-continue"}, Body: []byte("body")},
		{ID: "body.request_trailers", Method: "POST", Path: "/trailer-echo",
			Body: []byte("body"), Chunked: true,
			Trailers: map[string]string{"X-Check": "yes"}},
		{ID: "body.response_trailers", Method: "GET", Path: "/trailers"},
		// HTTP/2 keeps a different framing path for trailers, 100-continue and
		// flow control, so the same behaviors run again over h2c.
		{ID: "body.request_trailers_h2", Method: "POST", Path: "/trailer-echo",
			Body: []byte("body"), Chunked: true, Protocol: "h2c",
			Trailers: map[string]string{"X-Check": "yes"}},
		// Pins the documented h3 server limitation: the C++ engine drops request
		// trailers instead of exposing them to the handler.
		{ID: "body.request_trailers_h3", Method: "POST", Path: "/trailer-echo",
			Body: []byte("body"), Chunked: true, Protocol: "h3",
			Trailers: map[string]string{"X-Check": "yes"}},
		{ID: "body.response_trailers_h2", Method: "GET", Path: "/trailers", Protocol: "h2c"},
		{ID: "body.expect_ok_h2", Method: "POST", Path: "/expect-ok", Protocol: "h2c",
			Headers: map[string]string{"Expect": "100-continue"}, Body: []byte("hello!")},
		{ID: "body.large_1m_h2", Method: "POST", Path: "/drain", Protocol: "h2c",
			Body: bytes.Repeat([]byte("x"), 1<<20)},
		// HTTP/3: response trailers and a body large enough to cross the initial
		// QUIC flow-control window.
		{ID: "body.response_trailers_h3", Method: "GET", Path: "/trailers", Protocol: "h3"},
		{ID: "body.large_1m_h3", Method: "POST", Path: "/drain", Protocol: "h3",
			Body: bytes.Repeat([]byte("x"), 1<<20)},
		{ID: "body.gzip_request", Method: "POST", Path: "/decode",
			Headers: map[string]string{"Content-Encoding": "gzip"},
			Body:    gzipBytes([]byte("hello decompressed"))},
		{ID: "body.x_gzip_request", Method: "POST", Path: "/decode",
			Headers: map[string]string{"Content-Encoding": "x-gzip"},
			Body:    gzipBytes([]byte("hello x-gzip"))},
		{ID: "body.deflate_request", Method: "POST", Path: "/decode",
			Headers: map[string]string{"Content-Encoding": "deflate"}, Body: []byte("x")},
		{ID: "body.bad_gzip", Method: "POST", Path: "/decode",
			Headers: map[string]string{"Content-Encoding": "gzip"}, Body: []byte("not gzip")},
		{ID: "body.gzip_over_limit", Method: "POST", Path: "/decode",
			Headers: map[string]string{"Content-Encoding": "gzip"},
			Body:    gzipBytes(bytes.Repeat([]byte("x"), 2<<20))},
	}
}

func semanticsCases() []caseSpec {
	return []caseSpec{
		{ID: "semantics.status_201", Method: "GET", Path: "/status/201"},
		{ID: "semantics.status_204", Method: "GET", Path: "/status/204"},
		{ID: "semantics.status_404", Method: "GET", Path: "/status/404"},
		{ID: "semantics.redirect", Method: "GET", Path: "/redirect/302"},
		{ID: "semantics.stream", Method: "GET", Path: "/stream"},
		{ID: "semantics.sse", Method: "GET", Path: "/sse"},
		{ID: "semantics.gzip", Method: "GET", Path: "/gzip",
			Headers: map[string]string{"Accept-Encoding": "gzip"}, Decompress: true},
		{ID: "semantics.h1_echo", Method: "POST", Path: "/echo", Body: []byte("over h1")},
		{ID: "semantics.h2_echo", Method: "POST", Path: "/echo", Body: []byte("over h2"), Protocol: "h2c"},
		{ID: "semantics.tls_echo", Method: "POST", Path: "/echo", Body: []byte("over tls"), Protocol: "tls"},
		{ID: "semantics.h3_echo", Method: "POST", Path: "/echo", Body: []byte("over h3"), Protocol: "h3"},
		{ID: "semantics.proxy", Method: "GET", Path: "/proxy"},
		{ID: "semantics.proxy_redirect", Method: "GET", Path: "/proxy-redirect"},
	}
}

func middlewareCases() []caseSpec {
	return []caseSpec{
		{ID: "middleware.cors_allowed", Method: "GET", Path: "/cors",
			Headers: map[string]string{"Origin": "https://app.example.com"}},
		{ID: "middleware.cors_lookalike", Method: "GET", Path: "/cors",
			Headers: map[string]string{"Origin": "https://evil-example.com"}},
		{ID: "middleware.cors_preflight", Method: "OPTIONS", Path: "/cors",
			Headers: map[string]string{
				"Origin":                         "https://app.example.com",
				"Access-Control-Request-Method":  "POST",
				"Access-Control-Request-Headers": "x-test",
			}},
		// rs/cors aborts the grant (204 + Vary only) when the requested method
		// or a requested header is outside the configured policy.
		{ID: "middleware.cors_preflight_bad_method", Method: "OPTIONS", Path: "/cors",
			Headers: map[string]string{
				"Origin":                        "https://app.example.com",
				"Access-Control-Request-Method": "DELETE",
			}},
		{ID: "middleware.cors_preflight_bad_header", Method: "OPTIONS", Path: "/cors",
			Headers: map[string]string{
				"Origin":                         "https://app.example.com",
				"Access-Control-Request-Method":  "POST",
				"Access-Control-Request-Headers": "authorization",
			}},
		// A bare OPTIONS is an actual request: the route runs and gets grants.
		{ID: "middleware.cors_options_actual", Method: "OPTIONS", Path: "/cors",
			Headers: map[string]string{"Origin": "https://app.example.com"}},
		{ID: "middleware.secure_plain", Method: "GET", Path: "/secure"},
		{ID: "middleware.secure_tls", Method: "GET", Path: "/secure", Protocol: "tls"},
		{ID: "middleware.basic_missing", Method: "GET", Path: "/basic"},
		{ID: "middleware.basic_ok", Method: "GET", Path: "/basic",
			Headers: map[string]string{"Authorization": "Basic dXNlcjpwYXNz"}},
		{ID: "middleware.request_id", Method: "GET", Path: "/request-id",
			Headers: map[string]string{"X-Request-Id": "fixed-id"}},
		{ID: "middleware.strip_prefix", Method: "GET", Path: "/strip/hello"},
		{ID: "middleware.gzip", Method: "GET", Path: "/gzip",
			Headers: map[string]string{"Accept-Encoding": "gzip"}, Decompress: true},
		// x-gzip is the historical alias of gzip. Both the C++ compression
		// middleware (parse_accept_encoding) and the Go reference handler
		// accept it, so the negotiated response must match.
		{ID: "middleware.gzip_x_gzip", Method: "GET", Path: "/gzip",
			Headers: map[string]string{"Accept-Encoding": "x-gzip"}, Decompress: true},
		{ID: "middleware.cors_allowed_h2", Method: "GET", Path: "/cors", Protocol: "h2c",
			Headers: map[string]string{"Origin": "https://app.example.com"}},
		{ID: "middleware.cors_preflight_h2", Method: "OPTIONS", Path: "/cors", Protocol: "h2c",
			Headers: map[string]string{
				"Origin":                         "https://app.example.com",
				"Access-Control-Request-Method":  "POST",
				"Access-Control-Request-Headers": "x-test",
			}},
		{ID: "middleware.basic_ok_h2", Method: "GET", Path: "/basic", Protocol: "h2c",
			Headers: map[string]string{"Authorization": "Basic dXNlcjpwYXNz"}},
		{ID: "middleware.basic_missing_h3", Method: "GET", Path: "/basic", Protocol: "h3"},
	}
}

func frameworkCases() []caseSpec {
	return []caseSpec{
		{ID: "framework.state", Method: "GET", Path: "/state"},
		{ID: "framework.path", Method: "GET", Path: "/users/7"},
		{ID: "framework.query", Method: "GET", Path: "/list?q=x&page=2"},
		{ID: "framework.json", Method: "POST", Path: "/json",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":"book","age":3}`)},
		{ID: "framework.valid_ok", Method: "POST", Path: "/valid",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":"a","age":3}`)},
		{ID: "framework.valid_fail", Method: "POST", Path: "/valid",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":"","age":0}`)},
		{ID: "framework.valid_fail_missing", Method: "POST", Path: "/valid",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":""}`)},
		{ID: "framework.form", Method: "POST", Path: "/form",
			Headers: map[string]string{"Content-Type": "application/x-www-form-urlencoded"},
			Body:    []byte("name=book&age=3")},
		{ID: "framework.header_ok", Method: "GET", Path: "/header",
			Headers: map[string]string{"X-Page": "3", "Cookie": "sid=abc"}},
		{ID: "framework.header_missing", Method: "GET", Path: "/header"},
		{ID: "framework.host_api", Method: "GET", Path: "/who", Host: "api.example.com"},
		// The CSRF middleware's exempt_paths route: no token is required.
		{ID: "framework.csrf_exempt", Method: "POST", Path: "/csrf/exempt"},
		{ID: "framework.path_h2", Method: "GET", Path: "/users/7", Protocol: "h2c"},
		{ID: "framework.json_h2", Method: "POST", Path: "/json", Protocol: "h2c",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":"book","age":3}`)},
		{ID: "framework.valid_fail_h2", Method: "POST", Path: "/valid", Protocol: "h2c",
			Headers: map[string]string{"Content-Type": "application/json"},
			Body:    []byte(`{"name":"","age":0}`)},
		{ID: "framework.header_ok_h3", Method: "GET", Path: "/header", Protocol: "h3",
			Headers: map[string]string{"X-Page": "3", "Cookie": "sid=abc"}},
		// Mutual TLS: the verified client CN on the mTLS listener, and the
		// handshake failure when no certificate is presented.
		{ID: "framework.client_cert", Method: "GET", Path: "/client-cert", Protocol: "mtls"},
		{ID: "framework.client_cert_missing", Method: "GET", Path: "/client-cert", Protocol: "mtls-nocert"},
	}
}

func staticCases() []caseSpec {
	return []caseSpec{
		{ID: "static.index", Method: "GET", Path: "/",
			Headers: map[string]string{"Accept-Encoding": "identity"}},
		{ID: "static.file", Method: "GET", Path: "/data.txt",
			Headers: map[string]string{"Accept-Encoding": "identity"}},
		{ID: "static.head", Method: "HEAD", Path: "/data.txt",
			Headers: map[string]string{"Accept-Encoding": "identity"}},
		{ID: "static.missing_asset", Method: "GET", Path: "/missing.js",
			Headers: map[string]string{"Accept-Encoding": "identity"}},
		{ID: "static.range", Method: "GET", Path: "/data.txt",
			Headers: map[string]string{"Range": "bytes=0-4", "Accept-Encoding": "identity"}},
		{ID: "static.range_invalid", Method: "GET", Path: "/data.txt",
			Headers: map[string]string{"Range": "bytes=999999-", "Accept-Encoding": "identity"}},
		{ID: "static.file_h2", Method: "GET", Path: "/data.txt", Protocol: "h2c",
			Headers: map[string]string{"Accept-Encoding": "identity"}},
		{ID: "static.range_h2", Method: "GET", Path: "/data.txt", Protocol: "h2c",
			Headers: map[string]string{"Range": "bytes=0-4", "Accept-Encoding": "identity"}},
		{ID: "static.missing_asset_h2", Method: "GET", Path: "/missing-asset.js", Protocol: "h2c",
			Headers: map[string]string{"Accept-Encoding": "identity"}},
		{ID: "static.file_h3", Method: "GET", Path: "/data.txt", Protocol: "h3",
			Headers: map[string]string{"Accept-Encoding": "identity"}},
	}
}

func wsObservation(caseName, target, text string, data []byte, err error) {
	obs := observation{Case: caseName, Target: target, Headers: map[string][]string{},
		BodyEncoding: "utf8"}
	if err != nil {
		reason := "other"
		obs.Error = &reason
		emit(obs)
		return
	}
	if text != "" {
		obs.Body = text
	} else if utf8.Valid(data) {
		obs.Body = string(data)
	} else {
		obs.Body = base64.StdEncoding.EncodeToString(data)
		obs.BodyEncoding = "base64"
	}
	emit(obs)
}

// Origin-gated WebSocket route: allowed / denied / missing Origin. The
// handshake status is the observable; 403 bodies are framework-specific.
func runWSOrigin(target, base string) {
	url := strings.Replace(base, "http://", "ws://", 1) + "/ws/guarded"
	record := func(caseName string, resp *http.Response, err error) {
		obs := observation{Case: caseName, Target: target, Headers: map[string][]string{}, BodyEncoding: "utf8"}
		if resp != nil {
			status := resp.StatusCode
			obs.Status = &status
		}
		if err != nil {
			reason := "other"
			obs.Error = &reason
		}
		emit(obs)
	}
	dialer := websocket.Dialer{HandshakeTimeout: 3 * time.Second}
	for _, probe := range []struct {
		caseName string
		origin   string
	}{
		{"ws.origin_allowed", "https://app.example.com"},
		{"ws.origin_denied", "https://evil.example.com"},
		{"ws.origin_missing", ""},
	} {
		var header http.Header
		if probe.origin != "" {
			header = http.Header{"Origin": {probe.origin}}
		}
		conn, resp, err := dialer.Dial(url, header)
		if conn != nil {
			_ = conn.Close()
		}
		record(probe.caseName, resp, err)
	}
}

type rawWSConn struct {
	conn   net.Conn
	reader *bufio.Reader
}

func rawWSDial(root string) (*rawWSConn, error) {
	host := strings.TrimPrefix(root, "ws://")
	conn, err := net.DialTimeout("tcp", host, 3*time.Second)
	if err != nil {
		return nil, err
	}
	key := base64.StdEncoding.EncodeToString([]byte("0123456789abcdef"))
	request := fmt.Sprintf("GET /ws/echo HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\n"+
		"Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n", host, key)
	if _, err := io.WriteString(conn, request); err != nil {
		_ = conn.Close()
		return nil, err
	}
	reader := bufio.NewReader(conn)
	resp, err := http.ReadResponse(reader, nil)
	if err != nil {
		_ = conn.Close()
		return nil, err
	}
	if resp.StatusCode != http.StatusSwitchingProtocols {
		_ = conn.Close()
		return nil, fmt.Errorf("handshake status %d", resp.StatusCode)
	}
	return &rawWSConn{conn: conn, reader: reader}, nil
}

func (c *rawWSConn) sendFrame(fin bool, opcode byte, payload []byte, masked bool) error {
	frame := make([]byte, 0, len(payload)+14)
	first := opcode
	if fin {
		first |= 0x80
	}
	frame = append(frame, first)
	maskBit := byte(0)
	if masked {
		maskBit = 0x80
	}
	switch n := len(payload); {
	case n < 126:
		frame = append(frame, maskBit|byte(n))
	case n <= 0xffff:
		frame = append(frame, maskBit|126, byte(n>>8), byte(n))
	default:
		frame = append(frame, maskBit|127)
		for shift := 56; shift >= 0; shift -= 8 {
			frame = append(frame, byte(uint64(n)>>uint(shift)))
		}
	}
	if masked {
		key := [4]byte{0x11, 0x22, 0x33, 0x44}
		frame = append(frame, key[:]...)
		for i, b := range payload {
			frame = append(frame, b^key[i%4])
		}
	} else {
		frame = append(frame, payload...)
	}
	_, err := c.conn.Write(frame)
	return err
}

func (c *rawWSConn) readFrame() (bool, byte, []byte, error) {
	head := make([]byte, 2)
	if _, err := io.ReadFull(c.reader, head); err != nil {
		return false, 0, nil, err
	}
	fin := head[0]&0x80 != 0
	opcode := head[0] & 0x0f
	masked := head[1]&0x80 != 0
	length := uint64(head[1] & 0x7f)
	switch length {
	case 126:
		ext := make([]byte, 2)
		if _, err := io.ReadFull(c.reader, ext); err != nil {
			return false, 0, nil, err
		}
		length = uint64(ext[0])<<8 | uint64(ext[1])
	case 127:
		ext := make([]byte, 8)
		if _, err := io.ReadFull(c.reader, ext); err != nil {
			return false, 0, nil, err
		}
		length = uint64(ext[0])<<56 | uint64(ext[1])<<48 | uint64(ext[2])<<40 | uint64(ext[3])<<32 |
			uint64(ext[4])<<24 | uint64(ext[5])<<16 | uint64(ext[6])<<8 | uint64(ext[7])
	}
	var key [4]byte
	if masked {
		if _, err := io.ReadFull(c.reader, key[:]); err != nil {
			return false, 0, nil, err
		}
	}
	payload := make([]byte, length)
	if _, err := io.ReadFull(c.reader, payload); err != nil {
		return false, 0, nil, err
	}
	if masked {
		for i := range payload {
			payload[i] ^= key[i%4]
		}
	}
	return fin, opcode, payload, nil
}

func (c *rawWSConn) readCloseCode() (int, error) {
	for {
		_, opcode, payload, err := c.readFrame()
		if err != nil {
			return 0, err
		}
		if opcode == 0x8 {
			if len(payload) < 2 {
				return 0, errors.New("close frame without code")
			}
			return int(payload[0])<<8 | int(payload[1]), nil
		}
	}
}

func rawWSFragmented(root string) (string, error) {
	c, err := rawWSDial(root)
	if err != nil {
		return "", err
	}
	defer c.conn.Close()
	if err := c.sendFrame(false, 0x1, []byte("hel"), true); err != nil {
		return "", err
	}
	if err := c.sendFrame(true, 0x0, []byte("lo"), true); err != nil {
		return "", err
	}
	var out []byte
	for {
		fin, opcode, payload, err := c.readFrame()
		if err != nil {
			return "", err
		}
		if opcode == 0x8 {
			return "", errors.New("close before echo")
		}
		if opcode == 0x1 || opcode == 0x0 {
			out = append(out, payload...)
		}
		if fin && (opcode == 0x1 || opcode == 0x0) {
			return string(out), nil
		}
	}
}

func rawWSCloseCode(root string, fin bool, opcode byte, payload []byte, masked bool) (int, error) {
	c, err := rawWSDial(root)
	if err != nil {
		return 0, err
	}
	defer c.conn.Close()
	// A peer that echoes instead of closing must not hang the probe.
	_ = c.conn.SetReadDeadline(time.Now().Add(2 * time.Second))
	if err := c.sendFrame(fin, opcode, payload, masked); err != nil {
		return 0, err
	}
	return c.readCloseCode()
}

func runWS(target, base string) {
	root := strings.Replace(base, "http://", "ws://", 1)
	dialer := websocket.Dialer{HandshakeTimeout: 3 * time.Second}
	conn, _, err := dialer.Dial(root+"/ws/echo", nil)
	if err != nil {
		wsObservation("ws.text", target, "", nil, err)
		wsObservation("ws.binary", target, "", nil, err)
		wsObservation("ws.large", target, "", nil, err)
	} else {
		defer conn.Close()
		if err := conn.WriteMessage(websocket.TextMessage, []byte("hello")); err != nil {
			wsObservation("ws.text", target, "", nil, err)
		} else {
			_, data, err := conn.ReadMessage()
			wsObservation("ws.text", target, string(data), nil, err)
		}
		binary := []byte{0x00, 0x01, 0xff, 0xfe}
		if err := conn.WriteMessage(websocket.BinaryMessage, binary); err != nil {
			wsObservation("ws.binary", target, "", nil, err)
		} else {
			_, data, err := conn.ReadMessage()
			wsObservation("ws.binary", target, "", data, err)
		}
		large := bytes.Repeat([]byte("x"), 64*1024)
		if err := conn.WriteMessage(websocket.TextMessage, large); err != nil {
			wsObservation("ws.large", target, "", nil, err)
		} else {
			_, data, err := conn.ReadMessage()
			wsObservation("ws.large", target, string(data), nil, err)
		}
	}

	// Ping/pong and close use separate connections so a control frame cannot
	// disturb the echo exchange above.
	{
		pc, _, err := dialer.Dial(root+"/ws/echo", nil)
		if err != nil {
			wsObservation("ws.ping_pong", target, "", nil, err)
		} else {
			pong := make(chan struct{})
			pc.SetPongHandler(func(string) error {
				select {
				case <-pong:
				default:
					close(pong)
				}
				return nil
			})
			if err := pc.WriteControl(websocket.PingMessage, []byte("hi"), time.Now().Add(time.Second)); err != nil {
				wsObservation("ws.ping_pong", target, "", nil, err)
			} else {
				_ = pc.SetReadDeadline(time.Now().Add(2 * time.Second))
				go func() { _, _, _ = pc.ReadMessage() }()
				select {
				case <-pong:
					wsObservation("ws.ping_pong", target, "pong", nil, nil)
				case <-time.After(2 * time.Second):
					wsObservation("ws.ping_pong", target, "", nil, errors.New("pong timeout"))
				}
			}
			_ = pc.Close()
		}
	}
	{
		cc, _, err := dialer.Dial(root+"/ws/echo", nil)
		if err != nil {
			wsObservation("ws.close", target, "", nil, err)
		} else {
			msg := websocket.FormatCloseMessage(websocket.CloseNormalClosure, "bye")
			if err := cc.WriteControl(websocket.CloseMessage, msg, time.Now().Add(time.Second)); err != nil {
				wsObservation("ws.close", target, "", nil, err)
			} else {
				_, _, readErr := cc.ReadMessage()
				var closeErr *websocket.CloseError
				if errors.As(readErr, &closeErr) && closeErr.Code == websocket.CloseNormalClosure {
					wsObservation("ws.close", target, "1000", nil, nil)
				} else {
					wsObservation("ws.close", target, "", nil, fmt.Errorf("close: %v", readErr))
				}
			}
			_ = cc.Close()
		}
	}

	// Raw frames cover the cases gorilla's writer does not expose: explicit
	// fragmentation, an unmasked client frame, and invalid UTF-8 in a text
	// message.
	if body, err := rawWSFragmented(root); err != nil {
		wsObservation("ws.fragmented", target, "", nil, err)
	} else {
		wsObservation("ws.fragmented", target, body, nil, nil)
	}
	if code, err := rawWSCloseCode(root, true, 0x1, []byte("hi"), false); err != nil {
		wsObservation("ws.unmasked", target, "", nil, err)
	} else {
		wsObservation("ws.unmasked", target, fmt.Sprint(code), nil, nil)
	}
	if code, err := rawWSCloseCode(root, true, 0x1, []byte{0xff}, true); err != nil {
		wsObservation("ws.invalid_utf8", target, "", nil, err)
	} else {
		wsObservation("ws.invalid_utf8", target, fmt.Sprint(code), nil, nil)
	}

	// Middleware-style auth runs before the upgrade on both servers.
	for _, probe := range []struct {
		caseName string
		auth     string
	}{
		{"ws.middleware_denied", ""},
		{"ws.middleware_allowed", "Bearer letmein"},
	} {
		var header http.Header
		if probe.auth != "" {
			header = http.Header{"Authorization": {probe.auth}}
		}
		conn, resp, err := dialer.Dial(root+"/ws/middleware-guarded", header)
		obs := observation{Case: probe.caseName, Target: target, Headers: map[string][]string{},
			BodyEncoding: "utf8"}
		if resp != nil {
			status := resp.StatusCode
			obs.Status = &status
		}
		if err != nil {
			reason := "other"
			obs.Error = &reason
		}
		if conn != nil {
			if writeErr := conn.WriteMessage(websocket.TextMessage, []byte("hello")); writeErr != nil {
				reason := "other"
				obs.Error = &reason
			} else if _, data, readErr := conn.ReadMessage(); readErr != nil {
				reason := "other"
				obs.Error = &reason
			} else {
				obs.Body = string(data)
			}
			_ = conn.Close()
		}
		emit(obs)
	}
}

// ---------------------------------------------------------------------------
// raw HTTP/1.x cases
// ---------------------------------------------------------------------------

type rawCase struct {
	ID      string
	Request string // head bytes (and, for the small cases, the body)
	// Body is written after Request. It lets one case send a body larger than a
	// single write without making the case literal unreadable.
	Body []byte
	// Reuse probes whether the connection survives the response: after reading
	// it, the probe writes a plain GET and reports whether a second response
	// arrives. Post-handler body draining decides this.
	Reuse bool
	// CompareConn records whether the first response said `Connection: close`.
	// Both servers drain a chunked body before the one-shot response head, so
	// the over-tolerance case can compare the header too.
	CompareConn bool
	// ExpectContinue reads the interim 100 response before the final one.
	ExpectContinue bool
}

// maxPostHandlerReadBytes in Go net/http: the server drains at most this many
// unread request-body bytes to keep a connection alive.
const drainLimit = 256 << 10

func rawCases() []rawCase {
	big := strings.Repeat("a", 70*1024)
	// Go accepts a head up to MaxHeaderBytes + 4096 bytes (the bufio slop), so
	// 64 KiB + 2 KiB is over the configured limit yet still within what
	// net/http reads. The C++ side has to use the same effective ceiling.
	slop := strings.Repeat("s", 66*1024)
	under := strings.Repeat("b", 200<<10)
	atLimit := strings.Repeat("c", drainLimit)
	overLimit := strings.Repeat("d", drainLimit+1)
	atChunk := fmt.Sprintf("%x\r\n%s\r\n0\r\n\r\n", len(atLimit), atLimit)
	// A single oversized chunk with no terminating chunk: both servers stop
	// reading once they know the body is over the tolerance, so leaving the
	// terminator off keeps the peer from closing with unread bytes buffered.
	overChunk := fmt.Sprintf("%x\r\n%s", len(overLimit), overLimit)
	chunkHead := "POST /plain HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
	return []rawCase{
		{ID: "raw.get_plain", Request: "GET /plain HTTP/1.1\r\nHost: x\r\n\r\n"},
		{ID: "raw.options_asterisk", Request: "OPTIONS * HTTP/1.1\r\nHost: x\r\n\r\n"},
		{ID: "raw.absolute_form", Request: "GET http://x/plain HTTP/1.1\r\nHost: x\r\n\r\n"},
		{ID: "raw.connection_close", Request: "GET /plain HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n",
			CompareConn: true},
		{ID: "raw.expect_continue_ok",
			Request: "POST /expect-ok HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nContent-Length: 6\r\n\r\n",
			Body:    []byte("hello!"), ExpectContinue: true},
		{ID: "raw.expect_continue_reject",
			Request: "POST /expect-reject HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nContent-Length: 4\r\n\r\n",
			Body:    []byte("body"), ExpectContinue: true},
		{ID: "raw.connect_authority", Request: "CONNECT x:443 HTTP/1.1\r\nHost: x\r\n\r\n"},
		{ID: "raw.request_trailers",
			Request: "POST /trailer-echo HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n" +
				"4\r\nbody\r\n0\r\nX-Check: yes\r\n\r\n"},
		{ID: "raw.h1_0", Request: "GET /plain HTTP/1.0\r\n\r\n"},
		{ID: "raw.cl_te", Request: "POST /plain HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"},
		{ID: "raw.duplicate_cl", Request: "POST /plain HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\nContent-Length: 4\r\n\r\nbody"},
		{ID: "raw.bad_line", Request: "GARBAGE\r\n\r\n"},
		{ID: "raw.host_space", Request: "GET /plain HTTP/1.1\r\nHost: a b\r\n\r\n"},
		{ID: "raw.host_at", Request: "GET /plain HTTP/1.1\r\nHost: a@b\r\n\r\n"},
		{ID: "raw.host_empty", Request: "GET /plain HTTP/1.1\r\nHost:\r\n\r\n"},
		{ID: "raw.obs_fold", Request: "GET /plain HTTP/1.1\r\nHost: x\r\nX-Test: a\r\n b\r\n\r\n"},
		{ID: "raw.large_head", Request: "GET /plain HTTP/1.1\r\nHost: x\r\nX-Big: " + big + "\r\n\r\n"},
		{ID: "raw.head_within_bufio_slop",
			Request: "GET /plain HTTP/1.1\r\nHost: x\r\nX-Big: " + slop + "\r\n\r\n"},
		// The handler (/plain) never reads the body. A Content-Length body with
		// at least drainLimit bytes left is not drained; the head says "close".
		{ID: "raw.drain_fixed_under",
			Request: fmt.Sprintf("POST /plain HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n", len(under)),
			Body:    []byte(under), Reuse: true, CompareConn: true},
		{ID: "raw.drain_fixed_at",
			Request: fmt.Sprintf("POST /plain HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n", drainLimit),
			Reuse:   true, CompareConn: true},
		{ID: "raw.drain_fixed_over",
			Request: fmt.Sprintf("POST /plain HTTP/1.1\r\nHost: x\r\nContent-Length: %d\r\n\r\n", drainLimit+1),
			Reuse:   true, CompareConn: true},
		// Chunked bodies have no declared size: exactly the tolerance reuses the
		// connection, one byte more closes it.
		{ID: "raw.drain_chunked_at", Request: chunkHead + atChunk, Reuse: true, CompareConn: true},
		{ID: "raw.drain_chunked_over", Request: chunkHead + overChunk, Reuse: true, CompareConn: true},
	}
}

func rawObservation(target, caseID, base string, c rawCase) observation {
	obs := observation{Case: caseID, Target: target, Headers: map[string][]string{}, BodyEncoding: "utf8"}
	host := strings.TrimPrefix(strings.TrimPrefix(base, "http://"), "https://")
	conn, err := net.DialTimeout("tcp", host, 2*time.Second)
	if err != nil {
		reason := "connect"
		obs.Error = &reason
		return obs
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(3 * time.Second))
	// An oversized head may be rejected before the whole write completes; the
	// response is still on the socket, so ignore write errors and read.
	_, _ = conn.Write([]byte(c.Request))
	if len(c.Body) > 0 {
		_, _ = conn.Write(c.Body)
	}
	reader := bufio.NewReader(conn)
	resp, err := http.ReadResponse(reader, nil)
	for c.ExpectContinue && err == nil && resp.StatusCode >= 100 && resp.StatusCode < 200 {
		// 100 Continue has no body; the final response follows on the same read.
		resp, err = http.ReadResponse(reader, nil)
	}
	if err != nil {
		reason := "other"
		obs.Error = &reason
		return obs
	}
	code := resp.StatusCode
	obs.Status = &code
	obs.Version = resp.Proto
	if obs.Notes == nil {
		obs.Notes = map[string]string{}
	}
	if c.CompareConn {
		note := "keep-alive"
		// ReadResponse removes the Connection field and reports it as resp.Close.
		if resp.Close || strings.EqualFold(resp.Header.Get("Connection"), "close") {
			note = "close"
		}
		obs.Notes["connection"] = note
	}
	_, _ = io.Copy(io.Discard, resp.Body)
	_ = resp.Body.Close()
	if c.Reuse {
		reused := false
		if _, err := conn.Write([]byte("GET /plain HTTP/1.1\r\nHost: x\r\n\r\n")); err == nil {
			_ = conn.SetReadDeadline(time.Now().Add(2 * time.Second))
			if follow, err := http.ReadResponse(reader, nil); err == nil {
				reused = true
				_, _ = io.Copy(io.Discard, follow.Body)
				_ = follow.Body.Close()
			}
		}
		obs.Notes["reused"] = fmt.Sprint(reused)
	}
	return obs
}

func runRawGroup(h harness) {
	for _, raw := range rawCases() {
		for _, target := range []string{"cpp", "go"} {
			emit(rawObservation(target, raw.ID, h.rawBase(target), raw))
		}
	}
}

// ---------------------------------------------------------------------------
// stateful flows
// ---------------------------------------------------------------------------

func runSession(h harness, target string) {
	base := h.base(target, caseSpec{})
	jar, _ := cookiejar.New(nil)
	client := clientFor("h1", jar)
	set, _ := http.NewRequest("POST", base+"/session/set", nil)
	resp, err := client.Do(set)
	if err == nil {
		_ = resp.Body.Close()
	}
	get, _ := http.NewRequest("GET", base+"/session/get", nil)
	resp, err = client.Do(get)
	obs := observe(resp, err, false)
	obs.Case = "framework.session"
	obs.Target = target
	emit(obs)
}

func runCSRF(h harness, target string) {
	base := h.base(target, caseSpec{})
	jar, _ := cookiejar.New(nil)
	client := clientFor("h1", jar)
	get, _ := http.NewRequest("GET", base+"/csrf/token", nil)
	resp, err := client.Do(get)
	token := ""
	if err == nil {
		data, _ := io.ReadAll(resp.Body)
		_ = resp.Body.Close()
		token = string(data)
	}
	post, _ := http.NewRequest("POST", base+"/csrf/submit", nil)
	post.Header.Set("X-Csrf-Token", token)
	resp, err = client.Do(post)
	obs := observe(resp, err, false)
	obs.Case = "framework.csrf_valid"
	obs.Target = target
	emit(obs)

	post, _ = http.NewRequest("POST", base+"/csrf/submit", nil)
	resp, err = client.Do(post)
	obs = observe(resp, err, false)
	obs.Case = "framework.csrf_missing"
	obs.Target = target
	emit(obs)

	// gorilla/csrf's Origin gate (and the C++ middleware's): same-origin and
	// configured trusted origins pass, a foreign Origin is rejected before the
	// token is considered.
	for _, origin := range []struct {
		id     string
		origin string
	}{
		{"framework.csrf_same_origin", base},
		{"framework.csrf_trusted_origin", "http://trusted.example"},
		{"framework.csrf_bad_origin", "http://evil.example"},
	} {
		post, _ = http.NewRequest("POST", base+"/csrf/submit", nil)
		post.Header.Set("X-Csrf-Token", token)
		post.Header.Set("Origin", origin.origin)
		resp, err = client.Do(post)
		obs = observe(resp, err, false)
		obs.Case = origin.id
		obs.Target = target
		emit(obs)
	}
}

func mintHS256(header, payload, secret string) string {
	encodedHeader := base64.RawURLEncoding.EncodeToString([]byte(header))
	encodedPayload := base64.RawURLEncoding.EncodeToString([]byte(payload))
	mac := hmac.New(sha256.New, []byte(secret))
	_, _ = mac.Write([]byte(encodedHeader + "." + encodedPayload))
	return encodedHeader + "." + encodedPayload + "." + base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
}

func jwtClaims(iss, aud string, exp, nbf int64) string {
	return fmt.Sprintf(`{"sub":"alice","iss":%q,"aud":%q,"exp":%d,"nbf":%d}`, iss, aud, exp, nbf)
}

func runJWT(h harness, target string) {
	base := h.base(target, caseSpec{})
	now := time.Now()
	const header = `{"alg":"HS256","typ":"JWT"}`
	validClaims := jwtClaims("iss", "aud", now.Add(time.Hour).Unix(), 0)
	valid := mintHS256(header, validClaims, "secret")

	emitAuth := func(caseName, authorization string) {
		request, _ := http.NewRequest("GET", base+"/jwt/me", nil)
		if authorization != "" {
			request.Header.Set("Authorization", authorization)
		}
		resp, err := clientFor("h1", nil).Do(request)
		obs := observe(resp, err, false)
		obs.Case = caseName
		obs.Target = target
		emit(obs)
	}

	emitAuth("framework.jwt_ok", "Bearer "+valid)
	emitAuth("framework.jwt_missing", "")
	emitAuth("framework.jwt_expired",
		"Bearer "+mintHS256(header, jwtClaims("iss", "aud", now.Add(-time.Hour).Unix(), 0), "secret"))
	emitAuth("framework.jwt_not_yet_valid",
		"Bearer "+mintHS256(header, jwtClaims("iss", "aud", now.Add(time.Hour).Unix(), now.Add(time.Hour).Unix()), "secret"))
	emitAuth("framework.jwt_wrong_issuer",
		"Bearer "+mintHS256(header, jwtClaims("other", "aud", now.Add(time.Hour).Unix(), 0), "secret"))
	emitAuth("framework.jwt_wrong_audience",
		"Bearer "+mintHS256(header, jwtClaims("iss", "other", now.Add(time.Hour).Unix(), 0), "secret"))
	emitAuth("framework.jwt_tampered", "Bearer "+mintHS256(header, validClaims, "wrong-secret"))
	// alg:none with an empty signature must be rejected by the allowlist.
	noneToken := base64.RawURLEncoding.EncodeToString([]byte(`{"alg":"none"}`)) + "." +
		base64.RawURLEncoding.EncodeToString([]byte(validClaims)) + "."
	emitAuth("framework.jwt_alg_none", "Bearer "+noneToken)
	emitAuth("framework.jwt_malformed", "Bearer not-a-jwt")
	emitAuth("framework.jwt_bad_scheme", "Basic abc")
}

func basicCredential(user, pass string) string {
	return base64.StdEncoding.EncodeToString([]byte(user + ":" + pass))
}

func mintHS512(header, payload, secret string) string {
	encodedHeader := base64.RawURLEncoding.EncodeToString([]byte(header))
	encodedPayload := base64.RawURLEncoding.EncodeToString([]byte(payload))
	mac := hmac.New(sha512.New, []byte(secret))
	_, _ = mac.Write([]byte(encodedHeader + "." + encodedPayload))
	return encodedHeader + "." + encodedPayload + "." + base64.RawURLEncoding.EncodeToString(mac.Sum(nil))
}

func runAuth(h harness, target string) {
	base := h.base(target, caseSpec{})
	emitResp := func(caseName string, resp *http.Response, err error) {
		obs := observe(resp, err, false)
		obs.Case = caseName
		obs.Target = target
		emit(obs)
	}
	do := func(caseName, method, path string, headers map[string]string, body string) {
		var reader io.Reader
		if body != "" {
			reader = strings.NewReader(body)
		}
		request, _ := http.NewRequest(method, base+path, reader)
		for name, value := range headers {
			request.Header.Set(name, value)
		}
		resp, err := clientFor("h1", nil).Do(request)
		emitResp(caseName, resp, err)
	}

	// Basic auth: plaintext + SHA-256/SHA-512 digests, realm challenge, proxy mode.
	do("auth.basic_plain_ok", "GET", "/auth/basic",
		map[string]string{"Authorization": "Basic " + basicCredential("svc", "s3cret")}, "")
	do("auth.basic_sha256_ok", "GET", "/auth/basic",
		map[string]string{"Authorization": "Basic " + basicCredential("sha256", "sha256pass")}, "")
	do("auth.basic_sha512_ok", "GET", "/auth/basic",
		map[string]string{"Authorization": "Basic " + basicCredential("sha512", "sha512pass")}, "")
	do("auth.basic_wrong", "GET", "/auth/basic",
		map[string]string{"Authorization": "Basic " + basicCredential("svc", "wrong")}, "")
	do("auth.basic_malformed", "GET", "/auth/basic",
		map[string]string{"Authorization": "Basic !!!not-base64!!!"}, "")
	do("auth.basic_missing", "GET", "/auth/basic", nil, "")
	do("auth.proxy_missing", "GET", "/auth/basic-proxy", nil, "")
	do("auth.proxy_ok", "GET", "/auth/basic-proxy",
		map[string]string{"Proxy-Authorization": "Basic " + basicCredential("pu", "pp")}, "")
	for _, protocol := range []string{"h2c", "h3"} {
		request, _ := http.NewRequest("GET", h.base(target, caseSpec{Protocol: protocol})+"/auth/basic-proxy", nil)
		resp, err := clientFor(protocol, nil).Do(request)
		emitResp("auth.proxy_missing_"+protocol, resp, err)
	}

	// KeyAuth lookups, failures and optional mode.
	do("auth.key_header_ok", "GET", "/auth/key", map[string]string{"X-API-Key": "key-one"}, "")
	do("auth.key_query_ok", "GET", "/auth/key?api_key=key-two", nil, "")
	do("auth.key_cookie_ok", "GET", "/auth/key", map[string]string{"Cookie": "api_cookie=key-one"}, "")
	do("auth.key_missing", "GET", "/auth/key", nil, "")
	do("auth.key_invalid", "GET", "/auth/key", map[string]string{"X-API-Key": "wrong"}, "")
	do("auth.key_bearer_ok", "GET", "/auth/key-bearer", map[string]string{"Authorization": "Bearer key-one"}, "")
	do("auth.key_bearer_invalid", "GET", "/auth/key-bearer",
		map[string]string{"Authorization": "Bearer wrong"}, "")
	do("auth.key_bearer_malformed", "GET", "/auth/key-bearer",
		map[string]string{"Authorization": "Basic key-one"}, "")
	do("auth.key_optional_missing", "GET", "/auth/key-optional", nil, "")
	do("auth.key_optional_invalid", "GET", "/auth/key-optional",
		map[string]string{"Authorization": "Bearer wrong"}, "")

	// JWT lookup sources, HS512 and static multi-key selection.
	now := time.Now()
	const header = `{"alg":"HS256","typ":"JWT"}`
	validClaims := jwtClaims("iss", "aud", now.Add(time.Hour).Unix(), 0)
	valid := mintHS256(header, validClaims, "secret")
	do("auth.jwt_query_ok", "GET", "/auth/jwt-query?token="+valid, nil, "")
	do("auth.jwt_cookie_ok", "GET", "/auth/jwt-query", map[string]string{"Cookie": "jwt=" + valid}, "")
	do("auth.jwt_query_missing", "GET", "/auth/jwt-query", nil, "")
	do("auth.jwt_query_invalid", "GET", "/auth/jwt-query?token="+mintHS256(header, validClaims, "wrong"), nil, "")
	const header512 = `{"alg":"HS512","typ":"JWT"}`
	hs512 := mintHS512(header512, validClaims, "secret512")
	do("auth.jwt_hs512_ok", "GET", "/auth/jwt-hs512", map[string]string{"Authorization": "Bearer " + hs512}, "")
	// RFC 7519 §2 NumericDate may be fractional; golang-jwt accepts it.
	fractionalClaims := fmt.Sprintf(`{"sub":"alice","iss":"iss","aud":"aud","exp":%.1f,"nbf":%.1f,"iat":%.1f}`,
		float64(now.Add(time.Hour).Unix())+0.5, float64(now.Add(-time.Minute).Unix())+0.25,
		float64(now.Add(-time.Minute).Unix())+0.25)
	fractional := mintHS512(header512, fractionalClaims, "secret512")
	do("auth.jwt_fractional_numeric_date", "GET", "/auth/jwt-hs512",
		map[string]string{"Authorization": "Bearer " + fractional}, "")
	// Optional claims explicitly null must be tolerated.
	nullClaims := fmt.Sprintf(
		`{"sub":"alice","iss":"iss","aud":"aud","exp":%d,"scope":null,"roles":null,"jti":null,"name":null}`,
		now.Add(time.Hour).Unix())
	nullToken := mintHS512(header512, nullClaims, "secret512")
	do("auth.jwt_null_optional_claims", "GET", "/auth/jwt-hs512",
		map[string]string{"Authorization": "Bearer " + nullToken}, "")
	const kidHeader = `{"alg":"HS256","typ":"JWT","kid":"k1"}`
	withKid := mintHS256(kidHeader, validClaims, "s1")
	do("auth.jwt_keys_ok", "GET", "/auth/jwt-keys", map[string]string{"Authorization": "Bearer " + withKid}, "")
	const badKidHeader = `{"alg":"HS256","typ":"JWT","kid":"k3"}`
	badKid := mintHS256(badKidHeader, validClaims, "s2")
	do("auth.jwt_keys_unknown", "GET", "/auth/jwt-keys", map[string]string{"Authorization": "Bearer " + badKid}, "")

	// Stateless encrypted cookie session round-trip.
	jar, _ := cookiejar.New(nil)
	cookieClient := clientFor("h1", jar)
	cookieGet := func(caseName, path string, client *http.Client, cookieHeader string) {
		request, _ := http.NewRequest("GET", base+path, nil)
		if cookieHeader != "" {
			request.Header.Set("Cookie", cookieHeader)
		}
		resp, err := client.Do(request)
		emitResp(caseName, resp, err)
	}
	cookieGet("auth.cookie_session_empty", "/auth/cookie-session/get", cookieClient, "")
	cookieGet("auth.cookie_session_set", "/auth/cookie-session/set", cookieClient, "")
	cookieGet("auth.cookie_session_loaded", "/auth/cookie-session/get", cookieClient, "")
	cookieGet("auth.cookie_session_tampered", "/auth/cookie-session/get", clientFor("h1", nil),
		"csid=not-a-valid-cookie")
}

// If-Modified-Since: fetch Last-Modified, then re-request with it. Both servers
// should answer 304 and send no body.
func runIfModifiedSince(h harness, target string) {
	base := h.base(target, caseSpec{})
	client := clientFor("h1", nil)
	first, _ := http.NewRequest("GET", base+"/data.txt", nil)
	first.Header.Set("Accept-Encoding", "identity")
	resp, err := client.Do(first)
	lastModified := ""
	if err == nil {
		lastModified = resp.Header.Get("Last-Modified")
		_, _ = io.Copy(io.Discard, resp.Body)
		_ = resp.Body.Close()
	}
	second, _ := http.NewRequest("GET", base+"/data.txt", nil)
	second.Header.Set("Accept-Encoding", "identity")
	if lastModified != "" {
		second.Header.Set("If-Modified-Since", lastModified)
	}
	resp, err = client.Do(second)
	obs := observe(resp, err, false)
	obs.Case = "static.if_modified_since"
	obs.Target = target
	emit(obs)
}

func runETag(h harness, target string) {
	base := h.base(target, caseSpec{})
	client := clientFor("h1", nil)
	first, _ := http.NewRequest("GET", base+"/data.txt", nil)
	first.Header.Set("Accept-Encoding", "identity")
	resp, err := client.Do(first)
	etag := ""
	if err == nil {
		etag = resp.Header.Get("ETag")
		_, _ = io.Copy(io.Discard, resp.Body)
		_ = resp.Body.Close()
	}
	second, _ := http.NewRequest("GET", base+"/data.txt", nil)
	second.Header.Set("Accept-Encoding", "identity")
	if etag != "" {
		second.Header.Set("If-None-Match", etag)
	}
	resp, err = client.Do(second)
	obs := observe(resp, err, false)
	obs.Case = "static.no_etag"
	obs.Target = target
	if obs.Notes == nil {
		obs.Notes = map[string]string{}
	}
	obs.Notes["etag_present"] = fmt.Sprint(etag != "")
	emit(obs)
}

func runETagHead(h harness, target string) {
	base := h.base(target, caseSpec{})
	client := clientFor("h1", nil)
	first, _ := http.NewRequest("GET", base+"/etag/head", nil)
	resp, err := client.Do(first)
	etag := ""
	getStatus := 0
	if err == nil {
		getStatus = resp.StatusCode
		etag = resp.Header.Get("ETag")
		_, _ = io.Copy(io.Discard, resp.Body)
		_ = resp.Body.Close()
	}
	second, _ := http.NewRequest("HEAD", base+"/etag/head", nil)
	if etag != "" {
		second.Header.Set("If-None-Match", etag)
	}
	resp, err = client.Do(second)
	obs := observe(resp, err, false)
	obs.Case = "middleware.etag_head_conditional"
	obs.Target = target
	if obs.Notes == nil {
		obs.Notes = map[string]string{}
	}
	obs.Notes["get_status"] = fmt.Sprint(getStatus)
	obs.Notes["etag_present"] = fmt.Sprint(etag != "")
	emit(obs)
}

func runRate(h harness, target string) {
	base := h.base(target, caseSpec{})
	client := clientFor("h1", nil)
	statuses := []string{}
	retryAfter := ""
	for i := 0; i < 2; i++ {
		request, _ := http.NewRequest("GET", base+"/rate", nil)
		resp, err := client.Do(request)
		if err != nil {
			statuses = append(statuses, "error")
			continue
		}
		_, _ = io.Copy(io.Discard, resp.Body)
		_ = resp.Body.Close()
		statuses = append(statuses, fmt.Sprint(resp.StatusCode))
		if value := resp.Header.Get("Retry-After"); value != "" {
			retryAfter = value
		}
	}
	obs := observation{Case: "middleware.rate", Target: target,
		Headers: map[string][]string{}, Body: strings.Join(statuses, ","), BodyEncoding: "utf8"}
	if retryAfter != "" {
		obs.Notes = map[string]string{"retry-after": retryAfter}
	}
	emit(obs)
}

func runKeepAlive(h harness, target string) {
	base := h.base(target, caseSpec{})
	client := clientFor("h1", nil)
	var statuses []string
	for i := 0; i < 5; i++ {
		request, _ := http.NewRequest("GET", base+"/plain", nil)
		resp, err := client.Do(request)
		if err != nil {
			statuses = append(statuses, "error")
			continue
		}
		_, _ = io.Copy(io.Discard, resp.Body)
		_ = resp.Body.Close()
		statuses = append(statuses, fmt.Sprint(resp.StatusCode))
	}
	obs := observation{Case: "semantics.keep_alive", Target: target,
		Headers: map[string][]string{}, Body: strings.Join(statuses, ","), BodyEncoding: "utf8"}
	emit(obs)
}

func main() {
	group := flag.String("group", defaultGroup, "group: routing|body|semantics|middleware|framework|static|ws")
	cppH1 := flag.String("cpp-h1", "http://127.0.0.1:7820", "C++ h1 base")
	cppH2C := flag.String("cpp-h2c", "http://127.0.0.1:7821", "C++ h2c base")
	cppTLS := flag.String("cpp-tls", "https://127.0.0.1:7822", "C++ TLS base")
	cppH3 := flag.String("cpp-h3", "https://127.0.0.1:7823", "C++ h3 base")
	goH1 := flag.String("go-h1", "http://127.0.0.1:7830", "Go h1 base")
	goH2C := flag.String("go-h2c", "http://127.0.0.1:7831", "Go h2c base")
	goTLS := flag.String("go-tls", "https://127.0.0.1:7832", "Go TLS base")
	goH3 := flag.String("go-h3", "https://127.0.0.1:7833", "Go h3 base")
	cppMTLS := flag.String("cpp-mtls", "https://127.0.0.1:7825", "C++ mutual-TLS base")
	goMTLS := flag.String("go-mtls", "https://127.0.0.1:7834", "Go mutual-TLS base")
	cppRaw := flag.String("cpp-raw", "http://127.0.0.1:7824", "C++ raw h1 base")
	goRaw := flag.String("go-raw", "http://127.0.0.1:7830", "Go raw h1 base")
	flag.Parse()

	h := harness{cppH1: *cppH1, cppH2C: *cppH2C, cppTLS: *cppTLS, cppH3: *cppH3, cppMTLS: *cppMTLS,
		goH1: *goH1, goH2C: *goH2C, goTLS: *goTLS, goH3: *goH3, goMTLS: *goMTLS,
		cppRaw: *cppRaw, goRaw: *goRaw}

	var cases []caseSpec
	switch *group {
	case "routing":
		cases = routingCases()
	case "body":
		cases = bodyCases()
	case "semantics":
		cases = semanticsCases()
	case "middleware":
		cases = middlewareCases()
	case "framework":
		cases = frameworkCases()
	case "auth":
		for _, target := range []string{"cpp", "go"} {
			runAuth(h, target)
		}
		return
	case "static":
		cases = staticCases()
	case "ws":
		for _, target := range []string{"cpp", "go"} {
			base := h.base(target, caseSpec{})
			runWS(target, base)
			runWSOrigin(target, base)
		}
		return
	case "raw":
		runRawGroup(h)
		return
	default:
		fmt.Fprintf(os.Stderr, "unknown group %q\n", *group)
		os.Exit(2)
	}

	for _, spec := range cases {
		h.run(spec)
	}

	switch *group {
	case "semantics":
		for _, target := range []string{"cpp", "go"} {
			runKeepAlive(h, target)
		}
	case "middleware":
		for _, target := range []string{"cpp", "go"} {
			runRate(h, target)
		}
	case "framework":
		for _, target := range []string{"cpp", "go"} {
			runSession(h, target)
			runCSRF(h, target)
			runJWT(h, target)
		}
	case "static":
		for _, target := range []string{"cpp", "go"} {
			runETag(h, target)
			runETagHead(h, target)
			runIfModifiedSince(h, target)
		}
	}
}
