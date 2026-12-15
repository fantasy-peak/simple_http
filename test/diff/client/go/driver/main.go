// Go client driver for the client differential.
//
// It reads the same JSON case files as the C++ driver and prints one JSON
// observation per case. The two outputs are compared line by line; any
// difference is a client-behavior difference because both talked to the same
// reference server (refserver).
package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"mime/multipart"
	"net"
	"net/http"
	"net/http/cookiejar"
	"net/textproto"
	"net/url"
	"os"
	"strings"
	"sync"
	"time"
	"unicode/utf8"

	"github.com/gorilla/websocket"
	"github.com/quic-go/quic-go/http3"
	"golang.org/x/net/http2"
	xproxy "golang.org/x/net/proxy"
)

// Replaced at build time with -ldflags "-X main.defaultGroup=body".
var defaultGroup = "basic"

type headerKV struct {
	Name  string `json:"name"`
	Value string `json:"value"`
}

type bodyPart struct {
	Name        string `json:"name"`
	Filename    string `json:"filename"`
	ContentType string `json:"content_type"`
	Data        string `json:"data"`
}

type bodySpec struct {
	Kind  string     `json:"kind"`
	Value string     `json:"value"`
	Size  int64      `json:"size"`
	Parts []bodyPart `json:"parts"`
}

type retrySpec struct {
	MaxRetries    int   `json:"max_retries"`
	RetryStatuses []int `json:"retry_statuses"`
}

type clientSpec struct {
	Version          string     `json:"version"`
	MaxRedirects     int        `json:"max_redirects"`
	AutoDecompress   *bool      `json:"auto_decompress"`
	AcceptEncodings  []string   `json:"accept_encodings"`
	RequestTimeoutMS int        `json:"request_timeout_ms"`
	TLSHandshakeMS   int        `json:"tls_handshake_timeout_ms"`
	MaxBodyBytes     int64      `json:"max_body_bytes"`
	CookieJar        bool       `json:"cookie_jar"`
	Retry            *retrySpec `json:"retry"`
	TLSVerify        *bool      `json:"tls_verify"`
	CAFile           string     `json:"ca_file"`
	CertChainFile    string     `json:"cert_chain_file"`
	PrivateKeyFile   string     `json:"private_key_file"`
}

type requestSpec struct {
	Method  string     `json:"method"`
	Path    string     `json:"path"`
	Headers []headerKV `json:"headers"`
	Query   []headerKV `json:"query"`
	Body    *bodySpec  `json:"body"`
}

type expectSpec struct {
	Status         int      `json:"status"`
	StatusIn       []int    `json:"status_in"`
	BodyMode       string   `json:"body_mode"`
	CompareHeaders []string `json:"compare_headers"`
	IgnoreHeaders  []string `json:"ignore_headers"`
	CompareVersion bool     `json:"compare_version"`
	CompareFraming bool     `json:"compare_framing"`
}

type testCase struct {
	ID          string      `json:"id"`
	Mode        string      `json:"mode"`
	Client      clientSpec  `json:"client"`
	Request     requestSpec `json:"request"`
	ProbeMethod string      `json:"probe_method"`
	ProbePath   string      `json:"probe_path"`
	Expect      expectSpec  `json:"expect"`
}

type observation struct {
	Case         string              `json:"case"`
	Target       string              `json:"target,omitempty"`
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
		fmt.Fprintf(os.Stderr, "marshal observation: %v\n", err)
		return
	}
	fmt.Println(string(data))
}

func boolValue(value *bool, fallback bool) bool {
	if value == nil {
		return fallback
	}
	return *value
}

func tlsConfigFor(spec clientSpec, minVersion uint16) (*tls.Config, error) {
	verify := boolValue(spec.TLSVerify, false)
	config := &tls.Config{InsecureSkipVerify: !verify, MinVersion: minVersion}
	if spec.CAFile != "" {
		pem, err := os.ReadFile(spec.CAFile)
		if err != nil {
			return nil, err
		}
		pool := x509.NewCertPool()
		if !pool.AppendCertsFromPEM(pem) {
			return nil, fmt.Errorf("parse CA %s", spec.CAFile)
		}
		config.RootCAs = pool
	}
	if spec.CertChainFile != "" || spec.PrivateKeyFile != "" {
		pair, err := tls.LoadX509KeyPair(spec.CertChainFile, spec.PrivateKeyFile)
		if err != nil {
			return nil, err
		}
		config.Certificates = []tls.Certificate{pair}
	}
	return config, nil
}

func baseFor(version string, spec clientSpec) (string, http.RoundTripper, func(), error) {
	noop := func() {}
	switch version {
	case "h2", "tls", "mtls":
		tlsConfig, err := tlsConfigFor(spec, tls.VersionTLS12)
		if err != nil {
			return "", nil, noop, err
		}
		transport := &http.Transport{
			TLSClientConfig:   tlsConfig,
			ForceAttemptHTTP2: version == "h2",
		}
		if spec.TLSHandshakeMS > 0 {
			transport.TLSHandshakeTimeout = time.Duration(spec.TLSHandshakeMS) * time.Millisecond
		}
		port := "7811"
		if version == "mtls" {
			port = "7814"
		}
		return "https://127.0.0.1:" + port, transport, transport.CloseIdleConnections, nil
	case "silent-tls":
		transport := &http.Transport{
			TLSClientConfig: &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12},
		}
		if spec.TLSHandshakeMS > 0 {
			transport.TLSHandshakeTimeout = time.Duration(spec.TLSHandshakeMS) * time.Millisecond
		}
		return "https://127.0.0.1:7818", transport, transport.CloseIdleConnections, nil
	case "h2c":
		transport := &http2.Transport{
			AllowHTTP: true,
			DialTLSContext: func(ctx context.Context, network, addr string,
				cfg *tls.Config) (net.Conn, error) {
				var dialer net.Dialer
				return dialer.DialContext(ctx, network, addr)
			},
		}
		return "http://127.0.0.1:7812", transport, noop, nil
	case "h2c-raw":
		transport := &http2.Transport{
			AllowHTTP: true,
			DialTLSContext: func(ctx context.Context, network, addr string,
				cfg *tls.Config) (net.Conn, error) {
				var dialer net.Dialer
				return dialer.DialContext(ctx, network, addr)
			},
		}
		return "http://127.0.0.1:7819", transport, noop, nil
	case "h3":
		tlsConfig, err := tlsConfigFor(spec, tls.VersionTLS13)
		if err != nil {
			return "", nil, noop, err
		}
		transport := &http3.Transport{TLSClientConfig: tlsConfig}
		return "https://127.0.0.1:7813", transport, func() { _ = transport.Close() }, nil
	default:
		transport := http.DefaultTransport.(*http.Transport).Clone()
		transport.TLSClientConfig = &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12}
		transport.ForceAttemptHTTP2 = false
		return "http://127.0.0.1:7810", transport, transport.CloseIdleConnections, nil
	}
}

func newClient(spec clientSpec) (*http.Client, string, func(), error) {
	base, transport, cleanup, err := baseFor(spec.Version, spec)
	if err != nil {
		return nil, "", cleanup, err
	}
	// x/net/http2.Transport has its own DisableCompression switch; leaving it
	// unset would make the h2c probe decompress when the C++ client does not.
	switch typed := transport.(type) {
	case *http.Transport:
		typed.DisableCompression = !boolValue(spec.AutoDecompress, true)
	case *http2.Transport:
		typed.DisableCompression = !boolValue(spec.AutoDecompress, true)
	}
	timeout := time.Duration(spec.RequestTimeoutMS) * time.Millisecond
	if timeout <= 0 {
		timeout = 5 * time.Second
	}
	client := &http.Client{Transport: transport, Timeout: timeout}
	if spec.MaxRedirects <= 0 {
		client.CheckRedirect = func(*http.Request, []*http.Request) error {
			return http.ErrUseLastResponse
		}
	} else {
		limit := spec.MaxRedirects
		client.CheckRedirect = func(_ *http.Request, via []*http.Request) error {
			if len(via) > limit {
				return errors.New("too many redirects")
			}
			return nil
		}
	}
	if spec.CookieJar {
		jar, _ := cookiejar.New(nil)
		client.Jar = jar
	}
	return client, base, cleanup, nil
}

func addQuery(path string, pairs []headerKV) string {
	if len(pairs) == 0 {
		return path
	}
	var builder strings.Builder
	builder.WriteString(path)
	if strings.Contains(path, "?") {
		builder.WriteString("&")
	} else {
		builder.WriteString("?")
	}
	for index, pair := range pairs {
		if index > 0 {
			builder.WriteString("&")
		}
		builder.WriteString(url.QueryEscape(pair.Name))
		builder.WriteString("=")
		builder.WriteString(url.QueryEscape(pair.Value))
	}
	return builder.String()
}

func buildMultipart(spec *bodySpec) ([]byte, string, error) {
	var buffer bytes.Buffer
	writer := multipart.NewWriter(&buffer)
	if err := writer.SetBoundary("DIFFBOUNDARY"); err != nil {
		return nil, "", err
	}
	for _, part := range spec.Parts {
		if part.Filename == "" {
			_ = writer.WriteField(part.Name, part.Data)
			continue
		}
		header := make(textproto.MIMEHeader)
		header.Set("Content-Disposition",
			fmt.Sprintf(`form-data; name=%q; filename=%q`, part.Name, part.Filename))
		if part.ContentType != "" {
			header.Set("Content-Type", part.ContentType)
		}
		item, err := writer.CreatePart(header)
		if err != nil {
			return nil, "", err
		}
		_, _ = item.Write([]byte(part.Data))
	}
	if err := writer.Close(); err != nil {
		return nil, "", err
	}
	return buffer.Bytes(), writer.FormDataContentType(), nil
}

func buildRequest(c testCase, base string) (*http.Request, error) {
	target := c.Request.Path
	if target == "" {
		target = "/"
	}
	target = addQuery(target, c.Request.Query)
	method := c.Request.Method
	if method == "" {
		method = http.MethodGet
	}
	var body io.Reader
	contentType := ""
	if c.Request.Body != nil {
		switch c.Request.Body.Kind {
		case "", "none":
		case "text", "json":
			body = strings.NewReader(c.Request.Body.Value)
			if c.Request.Body.Kind == "json" {
				contentType = "application/json"
			}
		case "multipart":
			data, formType, err := buildMultipart(c.Request.Body)
			if err != nil {
				return nil, err
			}
			body = bytes.NewReader(data)
			contentType = formType
		case "repeat":
			unit := c.Request.Body.Value
			if unit == "" {
				unit = "x"
			}
			size := int(c.Request.Body.Size)
			if size <= 0 {
				body = strings.NewReader("")
				break
			}
			body = strings.NewReader(strings.Repeat(unit, (size+len(unit)-1)/len(unit))[:size])
		default:
			return nil, fmt.Errorf("unknown body kind %q", c.Request.Body.Kind)
		}
	}
	request, err := http.NewRequest(method, base+target, body)
	if err != nil {
		return nil, err
	}
	for _, header := range c.Request.Headers {
		// Go carries a custom Host in Request.Host, not the header map; this
		// also gives the redirect path the same Host semantics as net/http.
		if strings.EqualFold(header.Name, "Host") {
			request.Host = header.Value
			continue
		}
		request.Header.Add(header.Name, header.Value)
	}
	if contentType != "" && request.Header.Get("Content-Type") == "" {
		request.Header.Set("Content-Type", contentType)
	}
	if request.Header.Get("User-Agent") == "" {
		request.Header.Set("User-Agent", "diff-probe")
	}
	return request, nil
}

func classifyError(err error, bodyTooLarge bool) string {
	if bodyTooLarge {
		return "body_too_large"
	}
	if err == nil {
		return ""
	}
	if errors.Is(err, context.DeadlineExceeded) || os.IsTimeout(err) {
		return "timeout"
	}
	var netError net.Error
	if errors.As(err, &netError) && netError.Timeout() {
		return "timeout"
	}
	// Shared vocabulary for the differential; derive it from Go's typed errors
	// first and fall back to text only for net/http errors with no type.
	var goAway http2.GoAwayError
	if errors.As(err, &goAway) {
		return "goaway"
	}
	var streamErr http2.StreamError
	if errors.As(err, &streamErr) {
		if streamErr.Code == http2.ErrCodeRefusedStream {
			return "stream_refused"
		}
		return "stream_reset"
	}
	var opErr *net.OpError
	if errors.As(err, &opErr) && opErr.Op == "dial" {
		if strings.Contains(strings.ToLower(err.Error()), "proxyconnect") {
			return "proxy_error"
		}
		return "connect"
	}

	text := strings.ToLower(err.Error())
	switch {
	case errors.Is(err, io.ErrUnexpectedEOF):
		return "connection_reset"
	case strings.Contains(text, "more than declared content-length"):
		return "protocol_error"
	case strings.Contains(text, "proxyconnect") || strings.Contains(text, "proxy authentication"):
		return "proxy_error"
	case strings.Contains(text, "connection refused") || strings.Contains(text, "connect:"):
		return "connect"
	case strings.Contains(text, "unsupported protocol scheme"):
		return "unsupported_scheme"
	case strings.Contains(text, "invalid uri") || strings.Contains(text, "invalid url") ||
		strings.Contains(text, "missing protocol scheme"):
		return "bad_url"
	case strings.Contains(text, "too many redirects") ||
		(strings.Contains(text, "stopped after") && strings.Contains(text, "redirect")):
		return "too_many_redirects"
	case strings.Contains(text, "server response headers exceeded"):
		return "header_too_large"
	case strings.Contains(text, "unsupported transfer encoding"):
		return "protocol_error"
	case strings.Contains(text, "gzip") || strings.Contains(text, "flate") || strings.Contains(text, "brotli"):
		return "body_decode_failed"
	case strings.Contains(text, "goaway"):
		return "goaway"
	case strings.Contains(text, "refused_stream"):
		return "stream_refused"
	case strings.Contains(text, "rst_stream") || strings.Contains(text, "stream error"):
		return "stream_reset"
	}
	return "other"
}

func framingOf(resp *http.Response) string {
	for _, encoding := range resp.TransferEncoding {
		if strings.EqualFold(encoding, "chunked") {
			return "chunked"
		}
	}
	// Go synthesizes ContentLength = 0 for bodyless statuses (204/304/HEAD)
	// even when the wire carried no Content-Length, so key off the observed
	// header first and treat a positive length as the fallback.
	if resp.Header.Get("Content-Length") != "" || resp.ContentLength > 0 {
		return "content-length"
	}
	return "none"
}

func observeResponse(resp *http.Response, err error, maxBody int64) observation {
	obs := observation{Target: "go"}
	if err != nil {
		reason := classifyError(err, false)
		obs.Error = &reason
		return obs
	}
	defer resp.Body.Close()
	status := resp.StatusCode
	obs.Status = &status
	// C++ reports the protocol version as HTTP/2 / HTTP/3; Go spells the same
	// version HTTP/2.0 / HTTP/3.0. Normalize so compare_version is meaningful.
	obs.Version = strings.TrimSuffix(resp.Proto, ".0")
	obs.Framing = framingOf(resp)
	obs.Headers = map[string][]string{}
	for name, values := range resp.Header {
		obs.Headers[strings.ToLower(name)] = values
	}
	reader := io.Reader(resp.Body)
	if maxBody > 0 {
		reader = io.LimitReader(resp.Body, maxBody+1)
	}
	data, readErr := io.ReadAll(reader)
	if maxBody > 0 && int64(len(data)) > maxBody {
		reason := "body_too_large"
		obs.Error = &reason
		return obs
	}
	if readErr != nil {
		reason := classifyError(readErr, false)
		obs.Error = &reason
		return obs
	}
	if utf8.Valid(data) {
		obs.Body = string(data)
		obs.BodyEncoding = "utf8"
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

func runDeclarative(path string) error {
	data, err := os.ReadFile(path)
	if err != nil {
		return err
	}
	var cases []testCase
	if err := json.Unmarshal(data, &cases); err != nil {
		return err
	}
	for _, c := range cases {
		if c.Mode == "cpp-only" {
			continue
		}
		obs := runOne(c)
		obs.Case = c.ID
		emit(obs)
	}
	return nil
}

// runBasicExtra mirrors the C++ probe's h2 concurrency check: eight goroutines
// share one x/net/http2 connection to the h2c reference server.
func runBasicExtra() {
	const count = 8
	transport := &http2.Transport{
		AllowHTTP: true,
		DialTLSContext: func(ctx context.Context, network, addr string, cfg *tls.Config) (net.Conn, error) {
			var dialer net.Dialer
			return dialer.DialContext(ctx, network, addr)
		},
	}
	client := &http.Client{Transport: transport, Timeout: 5 * time.Second}
	var wg sync.WaitGroup
	var mu sync.Mutex
	ok := 0
	for i := 0; i < count; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			resp, err := client.Get("http://127.0.0.1:7812/version")
			if err != nil {
				return
			}
			defer resp.Body.Close()
			body, err := io.ReadAll(resp.Body)
			if err == nil && resp.StatusCode == 200 && string(body) == "HTTP/2.0" {
				mu.Lock()
				ok++
				mu.Unlock()
			}
		}()
	}
	wg.Wait()
	status := 200
	obs := observation{
		Case:         "basic.h2_concurrent",
		Target:       "go",
		Status:       &status,
		Version:      "HTTP/2",
		Headers:      map[string][]string{},
		Body:         "HTTP/2.0",
		BodyEncoding: "utf8",
		Notes:        map[string]string{"responses": fmt.Sprintf("%d/%d", ok, count)},
	}
	if ok != count {
		reason := fmt.Sprintf("only %d/%d concurrent h2 requests succeeded", ok, count)
		obs.Error = &reason
	}
	emit(obs)
}

func runOne(c testCase) observation {
	client, base, cleanup, err := newClient(c.Client)
	defer cleanup()
	if err != nil {
		reason := "other"
		return observation{Error: &reason}
	}
	request, err := buildRequest(c, base)
	if err != nil {
		reason := "other"
		return observation{Error: &reason}
	}
	resp, err := client.Do(request)
	obs := observeResponse(resp, err, c.Client.MaxBodyBytes)
	if c.ProbePath != "" {
		if obs.Notes == nil {
			obs.Notes = map[string]string{}
		}
		probeMethod := c.ProbeMethod
		if probeMethod == "" {
			probeMethod = http.MethodGet
		}
		if probeRequest, probeErr := http.NewRequest(probeMethod, base+c.ProbePath, nil); probeErr == nil {
			probeRequest.Header.Set("User-Agent", "diff-probe")
			probeResp, probeDoErr := client.Do(probeRequest)
			probeObs := observeResponse(probeResp, probeDoErr, 0)
			probeError := ""
			if probeObs.Error != nil {
				probeError = *probeObs.Error
			}
			probeStatus := 0
			if probeObs.Status != nil {
				probeStatus = *probeObs.Status
			}
			obs.Notes["probe.error"] = probeError
			obs.Notes["probe.status"] = fmt.Sprintf("%d", probeStatus)
			obs.Notes["probe.body"] = probeObs.Body
		}
	}
	return obs
}

// --- streaming body group ---------------------------------------------------

func runBodyGroup() error {
	base, _, cleanup, _ := baseFor("h1", clientSpec{})
	defer cleanup()

	// 1. Streaming multipart: field + in-memory file part.
	{
		pipeReader, pipeWriter := io.Pipe()
		writer := multipart.NewWriter(pipeWriter)
		_ = writer.SetBoundary("DIFFBOUNDARY")
		go func() {
			_ = writer.WriteField("title", "hello")
			header := make(textproto.MIMEHeader)
			header.Set("Content-Disposition", `form-data; name="upload"; filename="notes.txt"`)
			header.Set("Content-Type", "text/plain")
			part, err := writer.CreatePart(header)
			if err == nil {
				_, _ = part.Write([]byte("file data"))
			}
			_ = writer.Close()
			_ = pipeWriter.Close()
		}()
		request, _ := http.NewRequest(http.MethodPost, base+"/multipart", pipeReader)
		request.Header.Set("Content-Type", writer.FormDataContentType())
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.streaming_multipart"
		emit(obs)
	}

	// 2. Raw file-body upload (200000 deterministic bytes).
	{
		payload := make([]byte, 200000)
		for index := range payload {
			payload[index] = byte('a' + index%26)
		}
		// A pipe has no known length, so net/http streams it chunked just like a
		// real file upload; no ContentLength override is needed.
		reader, writer := io.Pipe()
		go func() {
			_, _ = writer.Write(payload)
			_ = writer.Close()
		}()
		request, _ := http.NewRequest(http.MethodPut, base+"/echo", reader)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.file_upload"
		emit(obs)
	}

	// 2b. Large h2 upload: exceeds the default 65535-byte flow-control window.
	{
		payload := make([]byte, 200000)
		for index := range payload {
			payload[index] = byte('a' + index%26)
		}
		request, _ := http.NewRequest(http.MethodPost, "http://127.0.0.1:7812/echo", bytes.NewReader(payload))
		request.Header.Set("User-Agent", "diff-probe")
		transport := &http2.Transport{
			AllowHTTP: true,
			DialTLSContext: func(ctx context.Context, network, addr string, _ *tls.Config) (net.Conn, error) {
				var dialer net.Dialer
				return dialer.DialContext(ctx, network, addr)
			},
		}
		transport.DisableCompression = true
		client := &http.Client{Transport: transport, Timeout: 10 * time.Second}
		resp, err := client.Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.h2_large_upload"
		emit(obs)
	}

	// 2c. Large h2c upload through http2.Transport (unknown-length pipe, so the
	// body is streamed as DATA rather than buffered up front).
	{
		payload := make([]byte, 200000)
		for index := range payload {
			payload[index] = byte('a' + index%26)
		}
		reader, writer := io.Pipe()
		go func() {
			_, _ = writer.Write(payload)
			_ = writer.Close()
		}()
		request, _ := http.NewRequest(http.MethodPost, "http://127.0.0.1:7812/echo", reader)
		request.Header.Set("User-Agent", "diff-probe")
		transport := &http2.Transport{
			AllowHTTP: true,
			DialTLSContext: func(ctx context.Context, network, addr string, _ *tls.Config) (net.Conn, error) {
				var dialer net.Dialer
				return dialer.DialContext(ctx, network, addr)
			},
		}
		transport.DisableCompression = true
		client := &http.Client{Transport: transport, Timeout: 10 * time.Second}
		resp, err := client.Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.streaming_h2_upload"
		emit(obs)
	}

	// 3. Expect: 100-continue accepted.
	{
		request, _ := http.NewRequest(http.MethodPost, base+"/expect-ok", strings.NewReader("hello!"))
		request.Header.Set("Expect", "100-continue")
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.expect_ok"
		emit(obs)
	}

	// 4. Expect rejected with a final response.
	{
		request, _ := http.NewRequest(http.MethodPost, base+"/expect-reject", strings.NewReader("body"))
		request.Header.Set("Expect", "100-continue")
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.expect_reject"
		emit(obs)
	}

	// 5. Request trailers.
	{
		request, _ := http.NewRequest(http.MethodPost, base+"/request-trailer",
			strings.NewReader("body"))
		request.ContentLength = -1
		request.Trailer = http.Header{"X-Check": []string{"yes"}}
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.request_trailers"
		emit(obs)
	}

	// 6. Response trailers.
	{
		request, _ := http.NewRequest(http.MethodGet, base+"/trailers", nil)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "body.response_trailers"
		emit(obs)
	}

	// 7. SSE.
	{
		request, _ := http.NewRequest(http.MethodGet, base+"/sse", nil)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observation{Case: "body.sse", Target: "go"}
		if err != nil {
			reason := classifyError(err, false)
			obs.Error = &reason
			emit(obs)
			return nil
		}
		var events []string
		scanner := bufio.NewScanner(resp.Body)
		for scanner.Scan() {
			line := scanner.Text()
			if strings.HasPrefix(line, "data: ") {
				events = append(events, strings.TrimPrefix(line, "data: "))
			}
		}
		_ = resp.Body.Close()
		obs.Body = strings.Join(events, "|")
		obs.BodyEncoding = "utf8"
		status := resp.StatusCode
		obs.Status = &status
		emit(obs)
	}

	// 8. SSE reconnect: Last-Event-ID resumes after the previous id.
	{
		request, _ := http.NewRequest(http.MethodGet, base+"/sse-resume", nil)
		request.Header.Set("Last-Event-ID", "2")
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observation{Case: "body.sse_resume", Target: "go"}
		if err != nil {
			reason := classifyError(err, false)
			obs.Error = &reason
			emit(obs)
			return nil
		}
		var events []string
		scanner := bufio.NewScanner(resp.Body)
		for scanner.Scan() {
			line := scanner.Text()
			if strings.HasPrefix(line, "data: ") {
				events = append(events, strings.TrimPrefix(line, "data: "))
			}
		}
		_ = resp.Body.Close()
		obs.Body = strings.Join(events, "|")
		obs.BodyEncoding = "utf8"
		status := resp.StatusCode
		obs.Status = &status
		emit(obs)
	}

	// 9. max_body_bytes.
	{
		request, _ := http.NewRequest(http.MethodGet, base+"/large?n=100000", nil)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := (&http.Client{Timeout: 10 * time.Second}).Do(request)
		obs := observeResponse(resp, err, 1024)
		obs.Case = "body.max_body_bytes"
		emit(obs)
	}
	return nil
}

// --- policy group -----------------------------------------------------------

func runProxyCase(caseID string, transport http.RoundTripper, target string) observation {
	client := &http.Client{Transport: transport, Timeout: 10 * time.Second}
	request, _ := http.NewRequest(http.MethodGet, target, nil)
	request.Header.Set("User-Agent", "diff-probe")
	resp, err := client.Do(request)
	obs := observeResponse(resp, err, 0)
	obs.Case = caseID
	return obs
}

func runPolicyGroup() error {
	base, _, cleanup, _ := baseFor("h1", clientSpec{})
	defer cleanup()

	// CookieJar across requests.
	{
		jar, _ := cookiejar.New(nil)
		client := &http.Client{Jar: jar, Timeout: 10 * time.Second}
		request, _ := http.NewRequest(http.MethodGet, base+"/cookies/set", nil)
		request.Header.Set("User-Agent", "diff-probe")
		_, _ = client.Do(request)
		request, _ = http.NewRequest(http.MethodGet, base+"/cookies", nil)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := client.Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "policy.cookies"
		emit(obs)
	}

	// Domain trailing dots must not widen cookie scope.
	{
		jar, _ := cookiejar.New(nil)
		response := &http.Response{Header: http.Header{"Set-Cookie": []string{"x=1; Domain=com..; Path=/"}}}
		setURL, _ := url.Parse("http://evil.com./")
		jar.SetCookies(setURL, response.Cookies())
		getURL, _ := url.Parse("http://victim.com./")
		var pairs []string
		for _, cookie := range jar.Cookies(getURL) {
			pairs = append(pairs, cookie.Name+"="+cookie.Value)
		}
		emit(observation{Case: "policy.cookie_domain_trailing_dots", Target: "go",
			Body: strings.Join(pairs, "; "), BodyEncoding: "utf8"})
	}

	// Request timeout.
	{
		client := &http.Client{Timeout: 200 * time.Millisecond}
		request, _ := http.NewRequest(http.MethodGet, base+"/slow?ms=2000", nil)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := client.Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "policy.timeout"
		emit(obs)
	}

	// Outbound proxies against the TLS reference listener.
	{
		proxyURL, _ := url.Parse("http://127.0.0.1:7816")
		transport := &http.Transport{
			Proxy:           http.ProxyURL(proxyURL),
			TLSClientConfig: &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12},
		}
		emit(runProxyCase("policy.proxy_connect", transport, "https://127.0.0.1:7811/echo"))
	}
	{
		// Plaintext HTTP through an HTTP proxy uses absolute-form, and the
		// proxy URL's userinfo becomes Proxy-Authorization.
		proxyURL, _ := url.Parse("http://127.0.0.1:7816")
		transport := &http.Transport{Proxy: http.ProxyURL(proxyURL)}
		emit(runProxyCase("policy.proxy_absolute", transport, "http://127.0.0.1:7810/echo"))
	}
	{
		proxyURL, _ := url.Parse("http://user:pass@127.0.0.1:7816")
		transport := &http.Transport{Proxy: http.ProxyURL(proxyURL)}
		emit(runProxyCase("policy.proxy_absolute_auth", transport, "http://127.0.0.1:7810/echo"))
	}
	{
		// Streaming requests use absolute-form too.
		proxyURL, _ := url.Parse("http://127.0.0.1:7816")
		transport := &http.Transport{Proxy: http.ProxyURL(proxyURL)}
		emit(runProxyCase("policy.proxy_absolute_stream", transport, "http://127.0.0.1:7810/echo"))
	}
	{
		// SSE through the proxy also uses absolute-form.
		proxyURL, _ := url.Parse("http://127.0.0.1:7816")
		transport := &http.Transport{Proxy: http.ProxyURL(proxyURL)}
		client := &http.Client{Transport: transport, Timeout: 10 * time.Second}
		request, _ := http.NewRequest(http.MethodGet, "http://127.0.0.1:7810/sse", nil)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := client.Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "policy.proxy_absolute_sse"
		if obs.Error == nil {
			var data strings.Builder
			for _, line := range strings.Split(obs.Body, "\n") {
				if strings.HasPrefix(line, "data: ") {
					data.WriteString(strings.TrimPrefix(line, "data: "))
				}
			}
			obs.Body = data.String()
		}
		emit(obs)
	}
	{
		// The pooled proxy connection must render each request's own path.
		proxyURL, _ := url.Parse("http://127.0.0.1:7816")
		transport := &http.Transport{Proxy: http.ProxyURL(proxyURL)}
		client := &http.Client{Transport: transport, Timeout: 10 * time.Second}
		first, _ := http.NewRequest(http.MethodGet, "http://127.0.0.1:7810/echo", nil)
		first.Header.Set("User-Agent", "diff-probe")
		resp, err := client.Do(first)
		obs := observeResponse(resp, err, 0)
		obs.Case = "policy.proxy_absolute_reuse"
		second, _ := http.NewRequest(http.MethodGet, "http://127.0.0.1:7810/echo?two=1", nil)
		second.Header.Set("User-Agent", "diff-probe")
		resp2, err2 := client.Do(second)
		secondObs := observeResponse(resp2, err2, 0)
		if obs.Notes == nil {
			obs.Notes = map[string]string{}
		}
		obs.Notes["second.body"] = secondObs.Body
		emit(obs)
	}
	{
		dialer, err := xproxy.SOCKS5("tcp", "127.0.0.1:7817", nil, &net.Dialer{})
		if err != nil {
			reason := "other"
			emit(observation{Case: "policy.proxy_socks5", Target: "go", Error: &reason})
		} else {
			transport := &http.Transport{
				DialContext: func(ctx context.Context, network, addr string) (net.Conn, error) {
					return dialer.Dial(network, addr)
				},
				TLSClientConfig: &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12},
			}
			emit(runProxyCase("policy.proxy_socks5", transport, "https://127.0.0.1:7811/echo"))
		}
	}
	{
		proxyURL, _ := url.Parse("http://127.0.0.1:7816")
		bypass := func(request *http.Request) (*url.URL, error) {
			if request.URL.Hostname() == "127.0.0.1" {
				return nil, nil
			}
			return proxyURL, nil
		}
		transport := &http.Transport{
			Proxy:           bypass,
			TLSClientConfig: &tls.Config{InsecureSkipVerify: true, MinVersion: tls.VersionTLS12},
		}
		emit(runProxyCase("policy.no_proxy", transport, "https://127.0.0.1:7811/echo"))
	}

	// Default status handling: no retry, the 429 is returned to the caller.
	{
		reset, _ := http.NewRequest(http.MethodGet, base+"/retry/reset", nil)
		_, _ = (&http.Client{Timeout: 5 * time.Second}).Do(reset)
		client := &http.Client{Timeout: 5 * time.Second}
		request, _ := http.NewRequest(http.MethodGet, base+"/retry/2", nil)
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := client.Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "policy.retry_default_off"
		emit(obs)
	}

	// Non-idempotent requests are not replayed by default.
	{
		reset, _ := http.NewRequest(http.MethodGet, base+"/retry/reset", nil)
		_, _ = (&http.Client{Timeout: 5 * time.Second}).Do(reset)
		client := &http.Client{Timeout: 5 * time.Second}
		request, _ := http.NewRequest(http.MethodPost, base+"/retry/2", strings.NewReader("x"))
		request.Header.Set("User-Agent", "diff-probe")
		resp, err := client.Do(request)
		obs := observeResponse(resp, err, 0)
		obs.Case = "policy.retry_post_no_replay"
		emit(obs)
	}
	return nil
}

// --- WebSocket group --------------------------------------------------------

func wsObservation(caseName, text string, data []byte, err error) {
	obs := observation{Case: caseName, Target: "go"}
	if err != nil {
		reason := "other"
		obs.Error = &reason
		emit(obs)
		return
	}
	if text != "" {
		obs.Body = text
		obs.BodyEncoding = "utf8"
	} else if utf8.Valid(data) {
		obs.Body = string(data)
		obs.BodyEncoding = "utf8"
	} else {
		obs.Body = base64.StdEncoding.EncodeToString(data)
		obs.BodyEncoding = "base64"
	}
	emit(obs)
}

func runWSGroup() error {
	conn, _, err := websocket.DefaultDialer.Dial("ws://127.0.0.1:7810/ws", nil)
	if err != nil {
		wsObservation("ws.text", "", nil, err)
		wsObservation("ws.binary", "", nil, err)
		wsObservation("ws.large", "", nil, err)
		return nil
	}
	defer conn.Close()

	// text
	if err := conn.WriteMessage(websocket.TextMessage, []byte("hello")); err != nil {
		wsObservation("ws.text", "", nil, err)
	} else {
		_, data, readErr := conn.ReadMessage()
		wsObservation("ws.text", string(data), nil, readErr)
	}
	// binary
	binary := []byte{0x00, 0x01, 0xff, 0xfe}
	if err := conn.WriteMessage(websocket.BinaryMessage, binary); err != nil {
		wsObservation("ws.binary", "", nil, err)
	} else {
		_, data, readErr := conn.ReadMessage()
		wsObservation("ws.binary", "", data, readErr)
	}
	// large
	large := bytes.Repeat([]byte("x"), 64*1024)
	if err := conn.WriteMessage(websocket.TextMessage, large); err != nil {
		wsObservation("ws.large", "", nil, err)
	} else {
		_, data, readErr := conn.ReadMessage()
		wsObservation("ws.large", string(data), nil, readErr)
	}

	// A 101 without Upgrade/Connection must fail the handshake.
	{
		if _, _, err := websocket.DefaultDialer.Dial("ws://127.0.0.1:7820/ws/bad-101", nil); err != nil {
			reason := "connect_error"
			if errors.Is(err, websocket.ErrBadHandshake) {
				reason = "bad_upgrade"
			}
			emit(observation{Case: "ws.bad_upgrade", Target: "go", Error: &reason})
		} else {
			wsObservation("ws.bad_upgrade", "connected", nil, nil)
		}
	}

	// compressed: the raw fixture reports whether RSV1 was set.
	{
		dialer := *websocket.DefaultDialer
		dialer.EnableCompression = true
		compressedConn, _, err := dialer.Dial("ws://127.0.0.1:7820/ws", nil)
		if err != nil {
			wsObservation("ws.compressed", "", nil, err)
		} else {
			defer compressedConn.Close()
			if err := compressedConn.WriteMessage(websocket.TextMessage, bytes.Repeat([]byte("x"), 1024)); err != nil {
				wsObservation("ws.compressed", "", nil, err)
			} else {
				_, data, readErr := compressedConn.ReadMessage()
				wsObservation("ws.compressed", string(data), nil, readErr)
			}
		}
	}

	// Server-driven fragmentation and ping/pong.
	for _, tc := range []struct{ name, path string }{
		{"ws.fragmented", "/ws/fragmented"},
		{"ws.ping_pong", "/ws/ping"},
	} {
		conn, _, err := websocket.DefaultDialer.Dial("ws://127.0.0.1:7810"+tc.path, nil)
		if err != nil {
			wsObservation(tc.name, "", nil, err)
			continue
		}
		_, data, readErr := conn.ReadMessage()
		_ = conn.Close()
		wsObservation(tc.name, string(data), nil, readErr)
	}
	return nil
}

func main() {
	group := flag.String("group", defaultGroup, "case group: basic|body|policy|ws|h3")
	casesFile := flag.String("cases", "", "JSON case file (basic/policy/h3)")
	flag.Parse()

	var err error
	switch *group {
	case "basic", "h3":
		if *casesFile == "" {
			err = fmt.Errorf("--cases is required for group %s", *group)
			break
		}
		err = runDeclarative(*casesFile)
		if err == nil && *group == "basic" {
			runBasicExtra()
		}
	case "policy":
		if *casesFile != "" {
			if err = runDeclarative(*casesFile); err != nil {
				break
			}
		}
		err = runPolicyGroup()
	case "body":
		err = runBodyGroup()
	case "ws":
		err = runWSGroup()
	default:
		err = fmt.Errorf("unknown group %q", *group)
	}
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}
