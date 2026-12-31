// Go reference server for the server differential.
//
// It implements the same observable route table as
// test/diff/server/cpp/server.cpp using the Go standard library plus the usual
// ecosystem middleware: gorilla/websocket, quic-go, rs/cors, unrolled/secure,
// gorilla/sessions, gorilla/csrf, golang-jwt/jwt and x/time/rate. The Go probes
// send identical requests to both servers; the runner compares the responses.
//
//	7830  plaintext h1
//	7831  h2c
//	7832  TLS h2 + http/1.1
//	7833  TCP + UDP HTTP/3
package main

import (
	"bytes"
	"compress/gzip"
	"crypto/rand"
	"crypto/sha256"
	"crypto/sha512"
	"crypto/subtle"
	"crypto/tls"
	"crypto/x509"
	"encoding/base64"
	"encoding/json"
	"flag"
	"fmt"
	"hash/crc32"
	"io"
	"math"
	"net"
	"net/http"
	"net/http/httputil"
	"net/url"
	"os"
	"os/signal"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/golang-jwt/jwt/v5"
	"github.com/gorilla/csrf"
	"github.com/gorilla/sessions"
	"github.com/gorilla/websocket"
	"github.com/quic-go/quic-go/http3"
	"github.com/rs/cors"
	"github.com/unrolled/secure"
	"golang.org/x/net/http2"
	"golang.org/x/net/http2/h2c"
	"golang.org/x/time/rate"
)

// ---------------------------------------------------------------------------
// shared types and helpers
// ---------------------------------------------------------------------------

type createUser struct {
	Name string `json:"name"`
	Age  int    `json:"age"`
}

type echoResponse struct {
	Method   string              `json:"method"`
	Path     string              `json:"path"`
	RawQuery string              `json:"raw_query"`
	Proto    string              `json:"proto"`
	Host     string              `json:"host"`
	Headers  map[string][]string `json:"headers"`
	Trailers map[string][]string `json:"trailers"`
	BodyB64  string              `json:"body_b64"`
}

type multipartPart struct {
	Name        string `json:"name"`
	Filename    string `json:"filename"`
	ContentType string `json:"content_type"`
	Size        int    `json:"size"`
	BodyB64     string `json:"body_b64"`
}

type errorBody struct {
	Code    string `json:"code"`
	Message string `json:"message"`
	Details any    `json:"details,omitempty"`
}

func writeJSON(w http.ResponseWriter, status int, value any) {
	data, err := json.Marshal(value)
	if err != nil {
		data = []byte("{}")
	}
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_, _ = w.Write(data)
}

func writeText(w http.ResponseWriter, status int, body string) {
	if status != http.StatusNoContent && status != http.StatusNotModified {
		w.Header().Set("Content-Type", "text/plain")
	}
	w.WriteHeader(status)
	if status != http.StatusNoContent && status != http.StatusNotModified {
		_, _ = io.WriteString(w, body)
	}
}

func writeError(w http.ResponseWriter, status int, code, message string, details any) {
	writeJSON(w, status, errorBody{Code: code, Message: message, Details: details})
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

func readAll(r *http.Request) []byte {
	data, _ := io.ReadAll(r.Body)
	return data
}

// ---------------------------------------------------------------------------
// server state
// ---------------------------------------------------------------------------

type serverState struct {
	limiter *rate.Limiter
}

func newState() *serverState {
	// Same policy as the C++ fixture: one token per 1000 s, burst 1.
	return &serverState{limiter: rate.NewLimiter(rate.Every(1000*time.Second), 1)}
}

func randomToken(size int) string {
	buffer := make([]byte, size)
	if _, err := rand.Read(buffer); err != nil {
		panic(err)
	}
	return base64.RawURLEncoding.EncodeToString(buffer)
}

// ---------------------------------------------------------------------------
// routes
// ---------------------------------------------------------------------------

func echoHandler(w http.ResponseWriter, r *http.Request) {
	body := readAll(r)
	headers := map[string][]string{}
	// Hop-by-hop fields are transport detail; the echo contract is
	// application-visible headers only.
	hidden := map[string]bool{
		"host": true, "connection": true, "keep-alive": true, "proxy-connection": true,
		"transfer-encoding": true, "content-length": true, "upgrade": true, "te": true, "trailer": true,
	}
	for name, values := range r.Header {
		lower := strings.ToLower(name)
		if hidden[lower] {
			continue
		}
		headers[lower] = values
	}
	trailers := map[string][]string{}
	for name, values := range r.Trailer {
		trailers[strings.ToLower(name)] = values
	}
	writeJSON(w, http.StatusOK, echoResponse{
		Method: r.Method, Path: r.URL.Path, RawQuery: r.URL.RawQuery,
		Proto: protoName(r.Proto), Host: r.Host, Headers: headers,
		Trailers: trailers, BodyB64: base64.StdEncoding.EncodeToString(body),
	})
}

func multipartHandler(w http.ResponseWriter, r *http.Request) {
	reader, err := r.MultipartReader()
	if err != nil {
		writeJSON(w, http.StatusBadRequest, map[string]string{"error": "not multipart"})
		return
	}
	parts := []multipartPart{}
	for {
		item, err := reader.NextPart()
		if err == io.EOF {
			break
		}
		if err != nil {
			writeJSON(w, http.StatusBadRequest, map[string]string{"error": "bad multipart"})
			return
		}
		data, _ := io.ReadAll(item)
		parts = append(parts, multipartPart{
			Name: item.FormName(), Filename: item.FileName(),
			ContentType: item.Header.Get("Content-Type"), Size: len(data),
			BodyB64: base64.StdEncoding.EncodeToString(data),
		})
		_ = item.Close()
	}
	writeJSON(w, http.StatusOK, parts)
}

func whoHandler(w http.ResponseWriter, r *http.Request) {
	host := strings.ToLower(strings.TrimRight(r.Host, "."))
	withoutPort := host
	if strings.Count(host, ":") == 1 {
		withoutPort = host[:strings.Index(host, ":")]
	}
	switch {
	case host == "api.example.com:8080":
		writeText(w, http.StatusOK, "port")
	case withoutPort == "api.example.com":
		writeText(w, http.StatusOK, "api")
	case strings.HasSuffix(withoutPort, ".example.com"):
		writeText(w, http.StatusOK, "sub")
	default:
		writeText(w, http.StatusOK, "root")
	}
}

func jwtHandler(w http.ResponseWriter, r *http.Request) {
	const prefix = "Bearer "
	// RFC 6750 §3.1: no credentials (or an unsupported scheme) means no error
	// code in the challenge; only a token that was actually presented and is
	// invalid carries invalid_token.
	reject := func(message, challenge string) {
		w.Header().Set("WWW-Authenticate", challenge)
		writeError(w, http.StatusUnauthorized, "unauthorized", message, nil)
	}
	auth := r.Header.Get("Authorization")
	if auth == "" {
		reject("missing bearer token", "Bearer")
		return
	}
	if len(auth) <= len(prefix) || !strings.EqualFold(auth[:len(prefix)], prefix) {
		reject("invalid authorization scheme", "Bearer")
		return
	}
	token, err := jwt.Parse(auth[len(prefix):], func(*jwt.Token) (any, error) {
		return []byte("secret"), nil
	}, jwt.WithValidMethods([]string{"HS256"}), jwt.WithIssuer("iss"), jwt.WithAudience("aud"))
	if err != nil || !token.Valid {
		reject("invalid bearer token", `Bearer error="invalid_token"`)
		return
	}
	claims, ok := token.Claims.(jwt.MapClaims)
	subject, _ := claims["sub"].(string)
	if !ok || subject == "" {
		reject("invalid bearer token", `Bearer error="invalid_token"`)
		return
	}
	writeText(w, http.StatusOK, subject)
}

// Case-insensitive coding lookup that honours q=0, the way net/http's
// negotiation and the C++ parser do (a substring test would compress at q=0).
func acceptsCoding(header, coding string) bool {
	for _, item := range strings.Split(header, ",") {
		parts := strings.Split(item, ";")
		name := strings.ToLower(strings.TrimSpace(parts[0]))
		if name != coding && !(coding == "gzip" && name == "x-gzip") {
			continue
		}
		q := 1.0
		for _, param := range parts[1:] {
			param = strings.TrimSpace(param)
			if len(param) > 2 && (param[0] == 'q' || param[0] == 'Q') && param[1] == '=' {
				if value, err := strconv.ParseFloat(strings.TrimSpace(param[2:]), 64); err == nil {
					q = value
				}
			}
		}
		if q > 0 {
			return true
		}
	}
	return false
}

func compressionHandler(w http.ResponseWriter, r *http.Request) {
	body := []byte(strings.Repeat("c", 2048))
	w.Header().Set("Content-Type", "text/plain")
	if !acceptsCoding(r.Header.Get("Accept-Encoding"), "gzip") {
		_, _ = w.Write(body)
		return
	}
	var buffer strings.Builder
	writer := gzip.NewWriter(&buffer)
	_, _ = writer.Write(body)
	_ = writer.Close()
	w.Header().Set("Content-Encoding", "gzip")
	w.Header().Set("Vary", "Accept-Encoding")
	_, _ = io.WriteString(w, buffer.String())
}

func basicAuthHandler(w http.ResponseWriter, r *http.Request) {
	user, pass, ok := r.BasicAuth()
	if !ok || user != "user" || pass != "pass" {
		w.Header().Set("WWW-Authenticate", `Basic realm="restricted"`)
		writeText(w, http.StatusUnauthorized, "unauthorized")
		return
	}
	writeText(w, http.StatusOK, "ok")
}

func verifyBasicPassword(configured, supplied string) bool {
	if strings.HasPrefix(configured, "{SHA256}") {
		raw, err := base64.StdEncoding.DecodeString(configured[len("{SHA256}"):])
		if err != nil || len(raw) != 32 {
			return false
		}
		sum := sha256.Sum256([]byte(supplied))
		return subtle.ConstantTimeCompare(raw, sum[:]) == 1
	}
	if strings.HasPrefix(configured, "{SHA512}") {
		raw, err := base64.StdEncoding.DecodeString(configured[len("{SHA512}"):])
		if err != nil || len(raw) != 64 {
			return false
		}
		sum := sha512.Sum512([]byte(supplied))
		return subtle.ConstantTimeCompare(raw, sum[:]) == 1
	}
	return subtle.ConstantTimeCompare([]byte(configured), []byte(supplied)) == 1
}

func basicConfigHandler(users map[string]string, realm string, proxy bool) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		var user, pass string
		var ok bool
		if proxy {
			header := r.Header.Get("Proxy-Authorization")
			if len(header) > 6 && strings.EqualFold(header[:6], "Basic ") {
				if decoded, err := base64.StdEncoding.DecodeString(header[6:]); err == nil {
					if colon := bytes.IndexByte(decoded, ':'); colon >= 0 {
						user, pass, ok = string(decoded[:colon]), string(decoded[colon+1:]), true
					}
				}
			}
		} else {
			user, pass, ok = r.BasicAuth()
		}
		matched := ""
		if ok {
			for name, secret := range users {
				if subtle.ConstantTimeCompare([]byte(name), []byte(user)) == 1 && verifyBasicPassword(secret, pass) {
					matched = name
				}
			}
		}
		if matched == "" {
			w.Header().Set("Cache-Control", "no-store")
			if proxy {
				w.Header().Set("Proxy-Authenticate", `Basic realm="`+realm+`"`)
				writeText(w, http.StatusProxyAuthRequired, "unauthorized")
			} else {
				w.Header().Set("WWW-Authenticate", `Basic realm="`+realm+`"`)
				writeText(w, http.StatusUnauthorized, "unauthorized")
			}
			return
		}
		writeText(w, http.StatusOK, matched)
	}
}

type diffKeyLookup struct {
	source string
	name   string
	prefix string
}

func keyAuthHandler(lookups []diffKeyLookup, keys []string, optional bool, bearer bool,
	success func(w http.ResponseWriter, r *http.Request, key, source, name string)) http.HandlerFunc {
	baseChallenge := `ApiKey realm="Restricted"`
	if bearer {
		baseChallenge = `Bearer realm="Restricted"`
	}
	invalidChallenge := baseChallenge
	if bearer {
		invalidChallenge += `, error="invalid_token"`
	}
	reject := func(w http.ResponseWriter, message, challenge string) {
		w.Header().Set("WWW-Authenticate", challenge)
		writeError(w, http.StatusUnauthorized, "unauthorized", message, nil)
	}
	return func(w http.ResponseWriter, r *http.Request) {
		for _, lookup := range lookups {
			key := ""
			source := lookup.source
			found := false
			malformed := false
			switch lookup.source {
			case "header":
				if values := r.Header.Values(lookup.name); len(values) > 0 && values[0] != "" {
					value := values[0]
					if lookup.prefix != "" {
						if len(value) <= len(lookup.prefix) || !strings.EqualFold(value[:len(lookup.prefix)], lookup.prefix) {
							malformed = true
						} else {
							key = value[len(lookup.prefix):]
							found = true
						}
					} else {
						key = value
						found = true
					}
				}
			case "query":
				query := r.URL.Query()
				if values, ok := query[lookup.name]; ok && len(values) > 0 {
					key = values[0]
					found = true
				}
			case "cookie":
				if cookie, err := r.Cookie(lookup.name); err == nil {
					key = cookie.Value
					found = true
				}
			}
			if malformed {
				reject(w, "invalid api key", invalidChallenge)
				return
			}
			if !found {
				continue
			}
			if key == "" {
				reject(w, "invalid api key", invalidChallenge)
				return
			}
			valid := false
			for _, candidate := range keys {
				if subtle.ConstantTimeCompare([]byte(candidate), []byte(key)) == 1 {
					valid = true
				}
			}
			if !valid {
				reject(w, "invalid api key", invalidChallenge)
				return
			}
			success(w, r, key, source, lookup.name)
			return
		}
		if optional {
			success(w, r, "", "", "")
			return
		}
		reject(w, "missing api key", baseChallenge)
	}
}

type diffJwtLookup struct {
	source string
	name   string
}

func jwtLookupHandler(lookups []diffJwtLookup, methods []string, keyFunc jwt.Keyfunc,
	success func(w http.ResponseWriter, r *http.Request, token *jwt.Token)) http.HandlerFunc {
	reject := func(w http.ResponseWriter, message, challenge string) {
		w.Header().Set("WWW-Authenticate", challenge)
		writeError(w, http.StatusUnauthorized, "unauthorized", message, nil)
	}
	return func(w http.ResponseWriter, r *http.Request) {
		tokenString := ""
		found := false
		malformed := false
		for _, lookup := range lookups {
			switch lookup.source {
			case "header":
				value := r.Header.Get(lookup.name)
				if value == "" {
					continue
				}
				prefix := "Bearer "
				if len(value) <= len(prefix) || !strings.EqualFold(value[:len(prefix)], prefix) {
					malformed = true
					break
				}
				tokenString = value[len(prefix):]
				found = true
			case "query":
				query := r.URL.Query()
				if values, ok := query[lookup.name]; ok && len(values) > 0 {
					tokenString = values[0]
					found = true
				}
			case "cookie":
				if cookie, err := r.Cookie(lookup.name); err == nil {
					tokenString = cookie.Value
					found = true
				}
			}
			if malformed {
				reject(w, "invalid authorization scheme", "Bearer")
				return
			}
			if found {
				break
			}
		}
		if !found {
			reject(w, "missing bearer token", "Bearer")
			return
		}
		token, err := jwt.Parse(tokenString, keyFunc, jwt.WithValidMethods(methods),
			jwt.WithIssuer("iss"), jwt.WithAudience("aud"))
		if err != nil || !token.Valid {
			reject(w, "invalid bearer token", `Bearer error="invalid_token"`)
			return
		}
		success(w, r, token)
	}
}

func decodeCreateUser(r *http.Request) (createUser, string, error) {
	body, err := io.ReadAll(r.Body)
	if err != nil {
		return createUser{}, "", err
	}
	var in createUser
	if err := json.Unmarshal(body, &in); err != nil {
		return createUser{}, "", err
	}
	var raw map[string]json.RawMessage
	if err := json.Unmarshal(body, &raw); err != nil {
		return createUser{}, "", err
	}
	for _, key := range []string{"name", "age"} {
		if _, ok := raw[key]; !ok {
			return createUser{}, key, nil
		}
	}
	return in, "", nil
}

func writeMissingRequired(w http.ResponseWriter, path string) {
	writeError(w, 422, "validation_failed", "request validation failed", []map[string]any{
		{"path": path, "code": "required", "message": "missing required field"},
	})
}

func makeHandler(state *serverState, staticRoot string) http.Handler {
	mux := http.NewServeMux()

	// Ecosystem middleware, configured to match the C++ fixture's policies.
	sessionStore := sessions.NewCookieStore([]byte("0123456789abcdef0123456789abcdef"))
	sessionStore.Options = &sessions.Options{
		Path: "/", MaxAge: 86400, HttpOnly: true, Secure: false, SameSite: http.SameSiteLaxMode,
	}
	cookieSessionStore := sessions.NewCookieStore([]byte("0123456789abcdef0123456789abcdef"))
	cookieSessionStore.Options = &sessions.Options{
		Path: "/", MaxAge: 86400, HttpOnly: true, Secure: false, SameSite: http.SameSiteLaxMode,
	}
	corsRoute := cors.New(cors.Options{
		AllowedOrigins:   []string{"https://*.example.com"},
		AllowCredentials: true,
		AllowedMethods:   []string{http.MethodGet, http.MethodPost},
		AllowedHeaders:   []string{"x-test"},
	}).Handler(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		writeText(w, http.StatusOK, "cors")
	}))
	secureRoute := secure.New(secure.Options{
		ContentSecurityPolicy: "default-src 'self'",
		FrameDeny:             true,
		ContentTypeNosniff:    true,
		ReferrerPolicy:        "strict-origin-when-cross-origin",
		STSSeconds:            60,
	}).Handler(http.HandlerFunc(func(w http.ResponseWriter, _ *http.Request) {
		writeText(w, http.StatusOK, "secure")
	}))
	csrfMiddleware := csrf.Protect(
		[]byte("fedcba9876543210fedcba9876543210"),
		csrf.Secure(false),
		csrf.HttpOnly(false),
		csrf.MaxAge(0),
		csrf.CookieName("csrf"),
		csrf.RequestHeader("X-Csrf-Token"),
		csrf.Path("/"),
		csrf.SameSite(csrf.SameSiteLaxMode),
		csrf.TrustedOrigins([]string{"trusted.example"}),
	)
	csrfRoute := csrfMiddleware(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/csrf/token":
			writeText(w, http.StatusOK, csrf.Token(r))
		case "/csrf/submit":
			w.WriteHeader(http.StatusNoContent)
		default:
			http.NotFound(w, r)
		}
	}))
	csrfPlain := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		// The reference listeners run plaintext too; tell gorilla/csrf not to
		// require a Referer (the documented plaintext opt-in).
		if r.TLS == nil {
			r = csrf.PlaintextHTTPRequest(r)
		}
		csrfRoute.ServeHTTP(w, r)
	})
	plainHandler := func(w http.ResponseWriter, r *http.Request) { writeText(w, http.StatusOK, "hello") }
	mux.HandleFunc("GET /plain", plainHandler)
	mux.HandleFunc("HEAD /plain", plainHandler)
	mux.HandleFunc("POST /plain", plainHandler)
	mux.HandleFunc("PURGE /plain", plainHandler)
	mux.HandleFunc("GET /echo", echoHandler)
	mux.HandleFunc("POST /echo", echoHandler)
	mux.HandleFunc("POST /body/no-read", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "ok")
	})
	mux.HandleFunc("POST /body/read-twice", func(w http.ResponseWriter, r *http.Request) {
		_, _ = io.ReadAll(r.Body)
		var buf [1]byte
		n, err := r.Body.Read(buf[:])
		if n == 0 && err == io.EOF {
			writeText(w, http.StatusOK, "eof")
			return
		}
		writeText(w, http.StatusOK, "not-eof")
	})
	mux.HandleFunc("POST /multipart", multipartHandler)
	mux.HandleFunc("GET /client-cert", func(w http.ResponseWriter, r *http.Request) {
		cn := "none"
		if r.TLS != nil && len(r.TLS.PeerCertificates) > 0 {
			cn = r.TLS.PeerCertificates[0].Subject.CommonName
		}
		writeText(w, http.StatusOK, cn)
	})
	mux.HandleFunc("GET /status/{code}", func(w http.ResponseWriter, r *http.Request) {
		code, err := strconv.Atoi(r.PathValue("code"))
		if err != nil || code == 0 {
			code = 200
		}
		writeText(w, code, "status")
	})
	mux.HandleFunc("GET /redirect/{code}", func(w http.ResponseWriter, r *http.Request) {
		code, err := strconv.Atoi(r.PathValue("code"))
		if err != nil || code == 0 {
			code = 302
		}
		w.Header().Set("Content-Type", "text/plain")
		w.Header().Set("Location", "/echo")
		w.WriteHeader(code)
	})
	mux.HandleFunc("GET /files/static", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "static")
	})
	mux.HandleFunc("GET /files/{id}", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "id="+r.PathValue("id"))
	})
	mux.HandleFunc("GET /files/{rest...}", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "rest="+r.PathValue("rest"))
	})
	mux.HandleFunc("GET /api/{rest...}", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "api path: "+r.URL.Path)
	})
	methodHandler := func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "method:"+r.Method)
	}
	mux.HandleFunc("GET /method", methodHandler)
	mux.HandleFunc("POST /method", methodHandler)
	mux.HandleFunc("GET /users/{id}", func(w http.ResponseWriter, r *http.Request) {
		value, err := strconv.ParseInt(r.PathValue("id"), 10, 64)
		if err != nil {
			writeError(w, 400, "invalid_path", "invalid or missing path parameters", nil)
			return
		}
		writeText(w, http.StatusOK, "id="+strconv.FormatInt(value, 10))
	})
	mux.HandleFunc("GET /state", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "from-state")
	})
	mux.HandleFunc("GET /list", func(w http.ResponseWriter, r *http.Request) {
		page, err := strconv.Atoi(r.URL.Query().Get("page"))
		if err != nil {
			writeError(w, 400, "invalid_query", "invalid or missing query parameters", nil)
			return
		}
		writeText(w, http.StatusOK, r.URL.Query().Get("q")+":"+strconv.Itoa(page))
	})
	mux.HandleFunc("POST /json", func(w http.ResponseWriter, r *http.Request) {
		in, missing, err := decodeCreateUser(r)
		if err != nil {
			writeError(w, 400, "invalid_json", "malformed JSON request body", nil)
			return
		}
		if missing != "" {
			writeMissingRequired(w, missing)
			return
		}
		writeText(w, http.StatusCreated, in.Name+":"+strconv.Itoa(in.Age))
	})
	mux.HandleFunc("POST /valid", func(w http.ResponseWriter, r *http.Request) {
		in, missing, err := decodeCreateUser(r)
		if err != nil {
			writeError(w, 400, "invalid_json", "malformed JSON request body", nil)
			return
		}
		if missing != "" {
			writeMissingRequired(w, missing)
			return
		}
		details := []map[string]any{}
		if in.Name == "" {
			details = append(details, map[string]any{
				"path": "name", "code": "length",
				"message": "length is outside the allowed bounds",
				"params":  map[string]string{"min": "1"},
			})
		}
		if in.Age < 1 || in.Age > 150 {
			details = append(details, map[string]any{
				"path": "age", "code": "range",
				"message": "must be within the allowed range",
				"params":  map[string]string{"minimum": "1", "maximum": "150"},
			})
		}
		if len(details) != 0 {
			writeError(w, 422, "validation_failed", "request validation failed", details)
			return
		}
		writeText(w, http.StatusCreated, in.Name)
	})
	mux.HandleFunc("POST /form", func(w http.ResponseWriter, r *http.Request) {
		if err := r.ParseForm(); err != nil {
			writeText(w, http.StatusBadRequest, "invalid form")
			return
		}
		age, err := strconv.Atoi(r.PostForm.Get("age"))
		if err != nil {
			writeText(w, http.StatusBadRequest, "invalid form")
			return
		}
		writeText(w, http.StatusCreated, r.PostForm.Get("name")+":"+strconv.Itoa(age))
	})
	mux.HandleFunc("GET /header", func(w http.ResponseWriter, r *http.Request) {
		rawPage := r.Header.Get("X-Page")
		if rawPage == "" {
			writeError(w, 400, "missing_header", "missing required header", "x-page")
			return
		}
		page, err := strconv.Atoi(rawPage)
		if err != nil {
			writeError(w, 400, "invalid_header", "invalid header value", "x-page")
			return
		}
		cookie, err := r.Cookie("sid")
		if err != nil {
			writeError(w, 400, "missing_cookie", "missing required cookie", "sid")
			return
		}
		writeText(w, http.StatusOK, strconv.Itoa(page)+":"+cookie.Value)
	})
	mux.HandleFunc("GET /backend", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, "backend")
	})
	proxyTarget, _ := url.Parse("http://127.0.0.1:7830")
	proxy := httputil.NewSingleHostReverseProxy(proxyTarget)
	mux.HandleFunc("GET /proxy", func(w http.ResponseWriter, r *http.Request) {
		r.URL.Path = "/backend"
		proxy.ServeHTTP(w, r)
	})
	// ReverseProxy relays a backend 3xx unchanged; it never follows it. The C++
	// hop must do the same (302 + Location, no user-agent redirect handling).
	mux.HandleFunc("GET /backend-redirect", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Location", "/login")
		w.WriteHeader(http.StatusFound)
	})
	mux.HandleFunc("GET /proxy-redirect", func(w http.ResponseWriter, r *http.Request) {
		r.URL.Path = "/backend-redirect"
		proxy.ServeHTTP(w, r)
	})
	mux.HandleFunc("POST /decode", func(w http.ResponseWriter, r *http.Request) {
		data := readAll(r)
		encoding := strings.ToLower(r.Header.Get("Content-Encoding"))
		switch encoding {
		case "":
			writeText(w, http.StatusOK, "ce=none;cl=none;"+string(data))
			return
		case "gzip", "x-gzip": // x-gzip is the historical alias of gzip
		default:
			writeText(w, http.StatusUnsupportedMediaType, "unsupported content coding")
			return
		}
		reader, err := gzip.NewReader(bytes.NewReader(data))
		if err != nil {
			writeText(w, http.StatusBadRequest, "decode error")
			return
		}
		decoded, err := io.ReadAll(io.LimitReader(reader, (1<<20)+1))
		_ = reader.Close()
		if err != nil {
			writeText(w, http.StatusBadRequest, "decode error")
			return
		}
		if len(decoded) > 1<<20 {
			writeText(w, http.StatusRequestEntityTooLarge, "decode error")
			return
		}
		writeText(w, http.StatusOK, "ce=none;cl=none;"+string(decoded))
	})
	mux.HandleFunc("GET /delay", func(w http.ResponseWriter, r *http.Request) {
		ms, _ := strconv.Atoi(r.URL.Query().Get("ms"))
		if ms > 0 {
			time.Sleep(time.Duration(ms) * time.Millisecond)
		}
		writeText(w, http.StatusOK, "delayed")
	})
	mux.HandleFunc("POST /drain", func(w http.ResponseWriter, r *http.Request) {
		body := readAll(r)
		writeText(w, http.StatusOK, "received "+strconv.Itoa(len(body))+" bytes")
	})
	mux.HandleFunc("GET /stream", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/plain")
		w.WriteHeader(http.StatusOK)
		for i := 0; i < 3; i++ {
			_, _ = io.WriteString(w, "part"+strconv.Itoa(i)+" ")
			w.(http.Flusher).Flush()
		}
		_, _ = io.WriteString(w, "end\n")
	})
	mux.HandleFunc("GET /trailers", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Trailer", "X-Checksum")
		w.Header().Set("Content-Type", "text/plain")
		w.WriteHeader(http.StatusOK)
		_, _ = io.WriteString(w, "body")
		w.Header().Set("X-Checksum", "abc123")
	})
	mux.HandleFunc("GET /sse", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/event-stream; charset=utf-8")
		w.Header().Set("Cache-Control", "no-cache")
		w.WriteHeader(http.StatusOK)
		for i := 1; i <= 3; i++ {
			_, _ = fmt.Fprintf(w, "event: tick\nid: %d\ndata: value-%d\n\n", i, i)
			w.(http.Flusher).Flush()
		}
	})
	mux.HandleFunc("POST /trailer-echo", func(w http.ResponseWriter, r *http.Request) {
		_ = readAll(r)
		value := r.Trailer.Get("X-Check")
		if value == "" {
			value = "missing"
		}
		writeText(w, http.StatusOK, value)
	})
	mux.HandleFunc("POST /expect-ok", func(w http.ResponseWriter, r *http.Request) {
		body := readAll(r)
		writeText(w, http.StatusOK, "got "+strconv.Itoa(len(body)))
	})
	mux.HandleFunc("POST /expect-reject", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusExpectationFailed, "no")
	})
	mux.HandleFunc("GET /who", whoHandler)
	mux.HandleFunc("GET /gzip", compressionHandler)
	mux.Handle("GET /cors", corsRoute)
	mux.Handle("OPTIONS /cors", corsRoute)
	mux.Handle("GET /secure", secureRoute)
	mux.HandleFunc("GET /basic", basicAuthHandler)
	mux.HandleFunc("GET /request-id", func(w http.ResponseWriter, r *http.Request) {
		id := r.Header.Get("X-Request-Id")
		if id == "" {
			id = randomToken(8)
		}
		w.Header().Set("X-Request-Id", id)
		writeText(w, http.StatusOK, id)
	})
	mux.HandleFunc("GET /strip/{rest...}", func(w http.ResponseWriter, r *http.Request) {
		writeText(w, http.StatusOK, strings.TrimPrefix(r.URL.Path, "/strip"))
	})
	mux.HandleFunc("GET /rate", func(w http.ResponseWriter, r *http.Request) {
		if !state.limiter.Allow() {
			reservation := state.limiter.Reserve()
			retry := "1000"
			if reservation.OK() {
				retry = strconv.Itoa(int(math.Ceil(reservation.Delay().Seconds())))
				reservation.Cancel()
			}
			w.Header().Set("Retry-After", retry)
			writeText(w, http.StatusTooManyRequests, "too many requests")
			return
		}
		writeText(w, http.StatusOK, "ok")
	})
	mux.HandleFunc("POST /session/set", func(w http.ResponseWriter, r *http.Request) {
		session, _ := sessionStore.Get(r, "sid")
		session.Values["uid"] = "42"
		_ = session.Save(r, w)
		w.WriteHeader(http.StatusNoContent)
	})
	mux.HandleFunc("GET /session/get", func(w http.ResponseWriter, r *http.Request) {
		session, _ := sessionStore.Get(r, "sid")
		// Rolling session: refresh the cookie Max-Age on every request.
		_ = session.Save(r, w)
		if uid, ok := session.Values["uid"].(string); ok {
			writeText(w, http.StatusOK, uid)
			return
		}
		writeText(w, http.StatusOK, "none")
	})
	mux.Handle("GET /csrf/token", csrfPlain)
	mux.Handle("POST /csrf/submit", csrfPlain)
	mux.HandleFunc("POST /csrf/exempt", func(w http.ResponseWriter, _ *http.Request) {
		w.WriteHeader(http.StatusNoContent)
	})
	mux.HandleFunc("GET /etag/head", func(w http.ResponseWriter, r *http.Request) {
		const body = "etag-body"
		tag := fmt.Sprintf("\"%d-%d\"", len(body), crc32.ChecksumIEEE([]byte(body)))
		w.Header().Set("ETag", tag)
		w.Header().Set("Content-Type", "text/plain")
		if r.Header.Get("If-None-Match") == tag {
			w.WriteHeader(http.StatusNotModified)
			return
		}
		w.WriteHeader(http.StatusOK)
		if r.Method != http.MethodHead {
			_, _ = io.WriteString(w, body)
		}
	})
	mux.HandleFunc("GET /jwt/me", jwtHandler)
	basicUsers := map[string]string{
		"svc": "s3cret",
	}
	{
		sum256 := sha256.Sum256([]byte("sha256pass"))
		basicUsers["sha256"] = "{SHA256}" + base64.StdEncoding.EncodeToString(sum256[:])
		sum512 := sha512.Sum512([]byte("sha512pass"))
		basicUsers["sha512"] = "{SHA512}" + base64.StdEncoding.EncodeToString(sum512[:])
	}
	mux.HandleFunc("GET /auth/basic", basicConfigHandler(basicUsers, "Admin", false))
	mux.HandleFunc("GET /auth/basic-proxy", basicConfigHandler(map[string]string{"pu": "pp"}, "Proxy", true))
	keyLookups := []diffKeyLookup{
		{source: "header", name: "X-API-Key"},
		{source: "query", name: "api_key"},
		{source: "cookie", name: "api_cookie"},
	}
	keySuccess := func(w http.ResponseWriter, _ *http.Request, key, source, name string) {
		writeText(w, http.StatusOK, key+"|"+source+"|"+name)
	}
	mux.HandleFunc("GET /auth/key", keyAuthHandler(keyLookups, []string{"key-one", "key-two"}, false, false, keySuccess))
	bearerKeyLookups := []diffKeyLookup{{source: "header", name: "Authorization", prefix: "Bearer "}}
	mux.HandleFunc("GET /auth/key-bearer", keyAuthHandler(bearerKeyLookups, []string{"key-one"}, false, true,
		func(w http.ResponseWriter, _ *http.Request, key, _, _ string) {
			writeText(w, http.StatusOK, key)
		}))
	mux.HandleFunc("GET /auth/key-optional", keyAuthHandler(bearerKeyLookups, []string{"key-one"}, true, true,
		func(w http.ResponseWriter, _ *http.Request, key, _, _ string) {
			if key == "" {
				writeText(w, http.StatusOK, "anon")
				return
			}
			writeText(w, http.StatusOK, "key")
		}))
	queryLookups := []diffJwtLookup{{source: "query", name: "token"}, {source: "cookie", name: "jwt"}}
	simpleKey := func(key string) jwt.Keyfunc {
		return func(*jwt.Token) (any, error) { return []byte(key), nil }
	}
	mux.HandleFunc("GET /auth/jwt-query", jwtLookupHandler(queryLookups, []string{"HS256"}, simpleKey("secret"),
		func(w http.ResponseWriter, _ *http.Request, token *jwt.Token) {
			claims, _ := token.Claims.(jwt.MapClaims)
			subject, _ := claims["sub"].(string)
			writeText(w, http.StatusOK, subject)
		}))
	mux.HandleFunc("GET /auth/jwt-hs512", jwtLookupHandler([]diffJwtLookup{{source: "header", name: "Authorization"}},
		[]string{"HS512"}, simpleKey("secret512"),
		func(w http.ResponseWriter, _ *http.Request, token *jwt.Token) {
			claims, _ := token.Claims.(jwt.MapClaims)
			subject, _ := claims["sub"].(string)
			writeText(w, http.StatusOK, subject)
		}))
	keysByKid := map[string]string{"k1": "s1", "k2": "s2"}
	mux.HandleFunc("GET /auth/jwt-keys", jwtLookupHandler([]diffJwtLookup{{source: "header", name: "Authorization"}},
		[]string{"HS256"}, func(token *jwt.Token) (any, error) {
			kid, _ := token.Header["kid"].(string)
			secret, ok := keysByKid[kid]
			if !ok {
				return nil, fmt.Errorf("unknown kid")
			}
			return []byte(secret), nil
		}, func(w http.ResponseWriter, _ *http.Request, token *jwt.Token) {
			claims, _ := token.Claims.(jwt.MapClaims)
			subject, _ := claims["sub"].(string)
			writeText(w, http.StatusOK, subject)
		}))
	mux.HandleFunc("GET /auth/cookie-session/set", func(w http.ResponseWriter, r *http.Request) {
		session, _ := cookieSessionStore.Get(r, "csid")
		session.Values["uid"] = "42"
		_ = session.Save(r, w)
		writeText(w, http.StatusOK, "set")
	})
	mux.HandleFunc("GET /auth/cookie-session/get", func(w http.ResponseWriter, r *http.Request) {
		session, _ := cookieSessionStore.Get(r, "csid")
		if uid, ok := session.Values["uid"].(string); ok {
			writeText(w, http.StatusOK, uid)
			return
		}
		writeText(w, http.StatusOK, "none")
	})
	guarded := websocket.Upgrader{CheckOrigin: func(r *http.Request) bool {
		return r.Header.Get("Origin") == "https://app.example.com"
	}}
	mux.HandleFunc("GET /ws/guarded", func(w http.ResponseWriter, r *http.Request) {
		conn, err := guarded.Upgrade(w, r, nil)
		if err != nil {
			return
		}
		defer conn.Close()
		for {
			kind, data, err := conn.ReadMessage()
			if err != nil {
				return
			}
			if err := conn.WriteMessage(kind, data); err != nil {
				return
			}
		}
	})
	wsEcho := func(w http.ResponseWriter, r *http.Request) {
		upgrader := websocket.Upgrader{CheckOrigin: func(*http.Request) bool { return true }}
		conn, err := upgrader.Upgrade(w, r, nil)
		if err != nil {
			return
		}
		defer conn.Close()
		for {
			kind, data, err := conn.ReadMessage()
			if err != nil {
				return
			}
			// gorilla does not validate text-message UTF-8; echo as-is.
			if err := conn.WriteMessage(kind, data); err != nil {
				return
			}
		}
	}
	mux.HandleFunc("GET /ws/echo", wsEcho)
	// Middleware-style auth runs before the upgrade, like any HTTP handler.
	mux.HandleFunc("GET /ws/middleware-guarded", func(w http.ResponseWriter, r *http.Request) {
		if r.Header.Get("Authorization") != "Bearer letmein" {
			http.Error(w, "unauthorized", http.StatusUnauthorized)
			return
		}
		wsEcho(w, r)
	})
	// Native stdlib static service: the oracle for standard static behavior.
	// Restrict it to GET/HEAD so ServeMux can answer 405 + Allow for other
	// methods on registered paths, as net/http does.
	fileServer := http.FileServer(http.Dir(staticRoot))
	// GET patterns also serve HEAD, so one catch-all suffices. It is a method
	// pattern, not a bare "/", so an unmatched method on a registered path gets
	// ServeMux's native 405 + Allow instead of falling into the file server.
	mux.Handle("GET /{path...}", fileServer)
	limited := http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		// Fixture policy: the C++ listeners cap bodies at 1 MiB. net/http has no
		// default limit, so the reference enforces the same policy explicitly.
		if r.ContentLength > 1<<20 {
			writeText(w, http.StatusRequestEntityTooLarge, "request body too large")
			return
		}
		mux.ServeHTTP(w, r)
	})
	return limited
}

func main() {
	h1Addr := flag.String("h1", "127.0.0.1:7830", "h1 address")
	h2cAddr := flag.String("h2c", "127.0.0.1:7831", "h2c address")
	tlsAddr := flag.String("tls", "127.0.0.1:7832", "TLS address")
	h3Addr := flag.String("h3", "127.0.0.1:7833", "HTTP/3 address")
	mtlsAddr := flag.String("mtls", "127.0.0.1:7834", "mutual-TLS address")
	caFile := flag.String("ca", "./test/tls_certificates/ca_cert.pem", "CA bundle for client certificates")
	certFile := flag.String("cert", "./test/tls_certificates/server_cert.pem", "certificate")
	keyFile := flag.String("key", "./test/tls_certificates/server_key.pem", "private key")
	staticRoot := flag.String("static-root", "./test/diff/server/fixtures/static", "static root")
	enableH3 := flag.Bool("h3-enable", true, "start HTTP/3")
	flag.Parse()

	certificate, err := tls.LoadX509KeyPair(*certFile, *keyFile)
	if err != nil {
		fmt.Fprintf(os.Stderr, "load certificate: %v\n", err)
		os.Exit(1)
	}

	handler := makeHandler(newState(), *staticRoot)

	h1Listener, err := net.Listen("tcp", *h1Addr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "h1 listen: %v\n", err)
		os.Exit(1)
	}
	h1 := &http.Server{Handler: handler, MaxHeaderBytes: 64 << 10}
	go func() { _ = h1.Serve(h1Listener) }()

	h2cListener, err := net.Listen("tcp", *h2cAddr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "h2c listen: %v\n", err)
		os.Exit(1)
	}
	h2cServer := &http.Server{Handler: h2c.NewHandler(handler, &http2.Server{}), MaxHeaderBytes: 64 << 10}
	go func() { _ = h2cServer.Serve(h2cListener) }()

	tlsConfig := &tls.Config{
		Certificates: []tls.Certificate{certificate},
		MinVersion:   tls.VersionTLS12,
		NextProtos:   []string{"h2", "http/1.1"},
	}
	tlsServer := &http.Server{Handler: handler, TLSConfig: tlsConfig, MaxHeaderBytes: 64 << 10}
	if err := http2.ConfigureServer(tlsServer, &http2.Server{}); err != nil {
		fmt.Fprintf(os.Stderr, "tls h2: %v\n", err)
		os.Exit(1)
	}
	tlsListener, err := net.Listen("tcp", *tlsAddr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "tls listen: %v\n", err)
		os.Exit(1)
	}
	go func() { _ = tlsServer.Serve(tls.NewListener(tlsListener, tlsConfig)) }()

	// Mutual TLS: RequireAndVerifyClientCert makes an absent or untrusted
	// client certificate a handshake failure. /client-cert exposes the CN.
	caPEM, err := os.ReadFile(*caFile)
	if err != nil {
		fmt.Fprintf(os.Stderr, "load ca: %v\n", err)
		os.Exit(1)
	}
	clientCAs := x509.NewCertPool()
	if !clientCAs.AppendCertsFromPEM(caPEM) {
		fmt.Fprintln(os.Stderr, "ca bundle is empty")
		os.Exit(1)
	}
	mtlsConfig := &tls.Config{
		Certificates: []tls.Certificate{certificate},
		MinVersion:   tls.VersionTLS12,
		NextProtos:   []string{"http/1.1"},
		ClientAuth:   tls.RequireAndVerifyClientCert,
		ClientCAs:    clientCAs,
	}
	mtlsServer := &http.Server{Handler: handler, MaxHeaderBytes: 64 << 10}
	mtlsListener, err := net.Listen("tcp", *mtlsAddr)
	if err != nil {
		fmt.Fprintf(os.Stderr, "mtls listen: %v\n", err)
		os.Exit(1)
	}
	go func() { _ = mtlsServer.Serve(tls.NewListener(mtlsListener, mtlsConfig)) }()

	var h3Server *http3.Server
	var h3Conn net.PacketConn
	if *enableH3 {
		address, err := net.ResolveUDPAddr("udp", *h3Addr)
		if err != nil {
			fmt.Fprintf(os.Stderr, "h3 resolve: %v\n", err)
			os.Exit(1)
		}
		h3Conn, err = net.ListenUDP("udp", address)
		if err != nil {
			fmt.Fprintf(os.Stderr, "h3 listen: %v\n", err)
			os.Exit(1)
		}
		h3Server = &http3.Server{
			TLSConfig: &tls.Config{
				Certificates: []tls.Certificate{certificate},
				MinVersion:   tls.VersionTLS13,
				NextProtos:   []string{"h3"},
			},
			Handler: handler,
		}
		go func() { _ = h3Server.Serve(h3Conn) }()
	}

	fmt.Printf("READY diff-server-go h1=%s h2c=%s tls=%s h3=%s mtls=%s\n", *h1Addr, *h2cAddr, *tlsAddr, *h3Addr,
		*mtlsAddr)
	os.Stdout.Sync()

	signals := make(chan os.Signal, 1)
	signal.Notify(signals, syscall.SIGINT, syscall.SIGTERM)
	<-signals
	_ = h1.Close()
	_ = h2cServer.Close()
	_ = tlsServer.Close()
	_ = mtlsServer.Close()
	if h3Server != nil {
		_ = h3Server.Close()
	}
	if h3Conn != nil {
		_ = h3Conn.Close()
	}
}
