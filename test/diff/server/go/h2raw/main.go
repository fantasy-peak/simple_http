// Raw HTTP/2 assertions that Go's net/http cannot express.
//
// These are C++-only checks against the plaintext h2c listener (:7821):
//
//	h2.websocket_extended_connect
//	    RFC 8441 CONNECT + :protocol: websocket, then a masked WebSocket text
//	    frame over DATA and the echoed frame back.
//
//	h2.rapid_reset
//	    Open as many slow-handler streams as the server's advertised
//	    SETTINGS_MAX_CONCURRENT_STREAMS, RST_STREAM all of them (the reset frees
//	    each stream-table slot while the started handler keeps running), then
//	    open more into the gap. The excess must queue and, once the queue bound
//	    is exceeded, be answered with GOAWAY(ENHANCE_YOUR_CALM) instead of
//	    spawning handlers without bound.
//
// Go's net/http server has no extended-CONNECT WebSocket API and its Rapid
// Reset policy is different, so these are single-side assertions rather than
// differential cases. The runner reports them as server-h2raw checks.
package main

import (
	"bufio"
	"bytes"
	"encoding/base64"
	"encoding/binary"
	"flag"
	"fmt"
	"io"
	"net"
	"os"
	"strings"
	"time"

	"golang.org/x/net/http2/hpack"
)

const (
	frameData         = 0x0
	frameHeaders      = 0x1
	frameRSTStream    = 0x3
	frameSettings     = 0x4
	framePing         = 0x6
	frameGoAway       = 0x7
	frameWindowUpdate = 0x8
	frameContinuation = 0x9

	flagEndStream  = 0x1
	flagAck        = 0x1
	flagEndHeaders = 0x4

	settingMaxConcurrentStreams  = 0x3
	settingEnableConnectProtocol = 0x8
	errorProtocol                = 0x1
	errorFlowControl             = 0x3
	errorEnhanceYourCalm         = 0x0b
	errorCancel                  = 0x8
)

const clientPreface = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"

type h2Conn struct {
	conn           net.Conn
	r              *bufio.Reader
	peerMaxStreams uint32
}

// maxConcurrentFromSettings reads SETTINGS_MAX_CONCURRENT_STREAMS out of a
// SETTINGS payload, falling back to the library default when the peer omitted
// it (RFC 9113: an absent setting means "no limit", but both reference servers
// always send one).
func maxConcurrentFromSettings(payload []byte) uint32 {
	limit := uint32(0)
	for i := 0; i+6 <= len(payload); i += 6 {
		id := binary.BigEndian.Uint16(payload[i : i+2])
		value := binary.BigEndian.Uint32(payload[i+2 : i+6])
		if id == settingMaxConcurrentStreams {
			limit = value
		}
	}
	if limit == 0 {
		limit = 200
	}
	return limit
}

func dial(addr string, timeout time.Duration) (*h2Conn, error) {
	conn, err := net.DialTimeout("tcp", addr, timeout)
	if err != nil {
		return nil, err
	}
	_ = conn.SetDeadline(time.Now().Add(10 * time.Second))
	c := &h2Conn{conn: conn, r: bufio.NewReader(conn)}
	if _, err := conn.Write([]byte(clientPreface)); err != nil {
		_ = conn.Close()
		return nil, err
	}
	// Advertise SETTINGS_ENABLE_CONNECT_PROTOCOL so extended CONNECT is legal.
	settings := []byte{0, byte(settingEnableConnectProtocol), 0, 0, 0, 1}
	if err := c.writeFrame(frameSettings, 0, 0, settings); err != nil {
		_ = conn.Close()
		return nil, err
	}
	// Wait for the peer's SETTINGS, then acknowledge it.
	for {
		typ, flags, _, payload, err := c.readFrame()
		if err != nil {
			_ = conn.Close()
			return nil, err
		}
		if typ == frameSettings && flags&flagAck == 0 {
			_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			c.peerMaxStreams = maxConcurrentFromSettings(payload)
			return c, nil
		}
		if typ == frameGoAway {
			_ = conn.Close()
			return nil, fmt.Errorf("peer sent GOAWAY during settings")
		}
	}
}

func (c *h2Conn) writeFrame(typ, flags byte, stream uint32, payload []byte) error {
	header := make([]byte, 9)
	header[0] = byte(len(payload) >> 16)
	header[1] = byte(len(payload) >> 8)
	header[2] = byte(len(payload))
	header[3] = typ
	header[4] = flags
	binary.BigEndian.PutUint32(header[5:], stream&0x7fffffff)
	_, err := c.conn.Write(append(header, payload...))
	return err
}

func (c *h2Conn) readFrame() (byte, byte, uint32, []byte, error) {
	header := make([]byte, 9)
	if _, err := io.ReadFull(c.r, header); err != nil {
		return 0, 0, 0, nil, err
	}
	length := int(header[0])<<16 | int(header[1])<<8 | int(header[2])
	typ := header[3]
	flags := header[4]
	stream := binary.BigEndian.Uint32(header[5:]) & 0x7fffffff
	payload := make([]byte, length)
	if _, err := io.ReadFull(c.r, payload); err != nil {
		return 0, 0, 0, nil, err
	}
	return typ, flags, stream, payload, nil
}

func (c *h2Conn) ackPing(payload []byte) {
	_ = c.writeFrame(framePing, flagAck, 0, payload)
}

func encodeFields(fields []hpack.HeaderField) []byte {
	var buffer bytes.Buffer
	encoder := hpack.NewEncoder(&buffer)
	for _, field := range fields {
		_ = encoder.WriteField(field)
	}
	return buffer.Bytes()
}

func decodeFields(block []byte) ([]hpack.HeaderField, error) {
	var fields []hpack.HeaderField
	decoder := hpack.NewDecoder(4096, func(field hpack.HeaderField) {
		fields = append(fields, field)
	})
	if _, err := decoder.Write(block); err != nil {
		return nil, err
	}
	if err := decoder.Close(); err != nil {
		return nil, err
	}
	return fields, nil
}

func (c *h2Conn) readHeaders(stream uint32) ([]hpack.HeaderField, error) {
	var block []byte
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return nil, err
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameHeaders, frameContinuation:
			if id == stream {
				block = append(block, payload...)
				if flags&flagEndHeaders != 0 {
					return decodeFields(block)
				}
			}
		case frameRSTStream:
			if id == stream {
				return nil, fmt.Errorf("stream reset")
			}
		case frameGoAway:
			return nil, fmt.Errorf("GOAWAY before response")
		}
	}
}

func statusOf(fields []hpack.HeaderField) string {
	for _, field := range fields {
		if field.Name == ":status" {
			return field.Value
		}
	}
	return ""
}

func maskedFrame(opcode byte, data []byte, fin bool) []byte {
	mask := []byte{0x11, 0x22, 0x33, 0x44}
	first := opcode
	if fin {
		first |= 0x80
	}
	if len(data) > 125 {
		panic("test frame too large for a short length")
	}
	frame := []byte{first, 0x80 | byte(len(data))}
	frame = append(frame, mask...)
	for i, b := range data {
		frame = append(frame, b^mask[i%4])
	}
	return frame
}

func maskedTextFrame(text []byte) []byte { return maskedFrame(0x1, text, true) }

type serverFrame struct {
	opcode byte
	data   []byte
}

// parseServerFrame decodes one unmasked server frame. ok is false until the
// accumulated payload holds a complete frame.
func parseServerFrame(payload []byte) (serverFrame, bool) {
	if len(payload) < 2 {
		return serverFrame{}, false
	}
	opcode := payload[0] & 0x0f
	length := int(payload[1] & 0x7f)
	offset := 2
	switch length {
	case 126:
		if len(payload) < 4 {
			return serverFrame{}, false
		}
		length = int(payload[2])<<8 | int(payload[3])
		offset = 4
	case 127:
		if len(payload) < 10 {
			return serverFrame{}, false
		}
		length = int(binary.BigEndian.Uint64(payload[2:10]))
		offset = 10
	}
	if len(payload) < offset+length {
		return serverFrame{}, false
	}
	return serverFrame{opcode: opcode, data: payload[offset : offset+length]}, true
}

// extendedConnect sends one RFC 8441 CONNECT and returns the response status.
// scheme/target are false for the malformed-input checks.
func extendedConnect(addr, path, protocol string, scheme, target bool) (string, *h2Conn, error) {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return "", nil, err
	}
	key := base64.StdEncoding.EncodeToString([]byte("0123456789abcdef"))
	fields := []hpack.HeaderField{
		{Name: ":method", Value: "CONNECT"},
		{Name: ":protocol", Value: protocol},
		{Name: ":authority", Value: addr},
	}
	if scheme {
		fields = append(fields, hpack.HeaderField{Name: ":scheme", Value: "http"})
	}
	if target {
		fields = append(fields, hpack.HeaderField{Name: ":path", Value: path})
	}
	fields = append(fields,
		hpack.HeaderField{Name: "sec-websocket-version", Value: "13"},
		hpack.HeaderField{Name: "sec-websocket-key", Value: key})
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, encodeFields(fields)); err != nil {
		_ = c.conn.Close()
		return "", nil, err
	}
	response, err := c.readHeaders(1)
	if err != nil {
		_ = c.conn.Close()
		return "", nil, err
	}
	return statusOf(response), c, nil
}

// openWSConn performs an extended CONNECT for `path` on a fresh h2 connection
// and returns it once the server answered 200.
func openWSConn(addr, path string) (*h2Conn, error) {
	status, c, err := extendedConnect(addr, path, "websocket", true, true)
	if err != nil {
		return nil, err
	}
	if status != "200" {
		_ = c.conn.Close()
		return nil, fmt.Errorf("extended CONNECT status %q", status)
	}
	return c, nil
}

func checkWSBinary(addr string) error {
	c, err := openWSConn(addr, "/ws/echo")
	if err != nil {
		return err
	}
	defer c.conn.Close()
	payload := []byte{0x00, 0x01, 0xff, 0xfe}
	if err := c.writeFrame(frameData, 0, 1, maskedFrame(0x2, payload, true)); err != nil {
		return err
	}
	frame, err := readServerFrame(c, 1)
	if err != nil {
		return err
	}
	if frame.opcode != 0x2 || !bytes.Equal(frame.data, payload) {
		return fmt.Errorf("opcode 0x%x data %x", frame.opcode, frame.data)
	}
	return nil
}

func checkWSFragmented(addr string) error {
	c, err := openWSConn(addr, "/ws/echo")
	if err != nil {
		return err
	}
	defer c.conn.Close()
	if err := c.writeFrame(frameData, 0, 1, maskedFrame(0x1, []byte("hel"), false)); err != nil {
		return err
	}
	if err := c.writeFrame(frameData, 0, 1, maskedFrame(0x0, []byte("lo"), true)); err != nil {
		return err
	}
	frame, err := readServerFrame(c, 1)
	if err != nil {
		return err
	}
	if frame.opcode != 0x1 || string(frame.data) != "hello" {
		return fmt.Errorf("opcode 0x%x data %q", frame.opcode, frame.data)
	}
	return nil
}

func checkWSPingPong(addr string) error {
	c, err := openWSConn(addr, "/ws/echo")
	if err != nil {
		return err
	}
	defer c.conn.Close()
	if err := c.writeFrame(frameData, 0, 1, maskedFrame(0x9, []byte("abc"), true)); err != nil {
		return err
	}
	frame, err := readServerFrame(c, 1)
	if err != nil {
		return err
	}
	if frame.opcode != 0xA || string(frame.data) != "abc" {
		return fmt.Errorf("opcode 0x%x data %q", frame.opcode, frame.data)
	}
	return nil
}

func checkWSClose(addr string) error {
	c, err := openWSConn(addr, "/ws/echo")
	if err != nil {
		return err
	}
	defer c.conn.Close()
	closePayload := []byte{0x03, 0xE8, 'b', 'y', 'e'} // 1000 + reason
	if err := c.writeFrame(frameData, 0, 1, maskedFrame(0x8, closePayload, true)); err != nil {
		return err
	}
	frame, err := readServerFrame(c, 1)
	if err != nil {
		return err
	}
	if frame.opcode != 0x8 || len(frame.data) < 2 || binary.BigEndian.Uint16(frame.data) != 1000 {
		return fmt.Errorf("close opcode 0x%x data %x", frame.opcode, frame.data)
	}
	return nil
}

func checkWSInvalidUTF8(addr string) error {
	c, err := openWSConn(addr, "/ws/echo")
	if err != nil {
		return err
	}
	defer c.conn.Close()
	if err := c.writeFrame(frameData, 0, 1, maskedFrame(0x1, []byte{0xff, 0xfe}, true)); err != nil {
		return err
	}
	frame, err := readServerFrame(c, 1)
	if err != nil {
		return err
	}
	if frame.opcode != 0x8 || len(frame.data) < 2 || binary.BigEndian.Uint16(frame.data) != 1007 {
		return fmt.Errorf("close opcode 0x%x data %x, want 1007", frame.opcode, frame.data)
	}
	return nil
}

func checkWSUnmasked(addr string) error {
	c, err := openWSConn(addr, "/ws/echo")
	if err != nil {
		return err
	}
	defer c.conn.Close()
	// Client-to-server frames must be masked; this is the RFC 6455 §5.1 error.
	if err := c.writeFrame(frameData, 0, 1, []byte{0x81, 0x05, 'h', 'e', 'l', 'l', 'o'}); err != nil {
		return err
	}
	frame, err := readServerFrame(c, 1)
	if err != nil {
		return err
	}
	if frame.opcode != 0x8 || len(frame.data) < 2 || binary.BigEndian.Uint16(frame.data) != 1002 {
		return fmt.Errorf("close opcode 0x%x data %x, want 1002", frame.opcode, frame.data)
	}
	return nil
}

func checkWSRouteMiss(addr string) error {
	status, c, err := extendedConnect(addr, "/ws/not-a-route", "websocket", true, true)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	if status != "404" {
		return fmt.Errorf("status %q, want 404", status)
	}
	return nil
}

func checkWSUnknownProtocol(addr string) error {
	// A non-websocket :protocol falls through to normal dispatch. The path only
	// has a WebSocket route, so no HTTP route serves it: 404. (It used to answer
	// 405 because the static stage resolved the extensionless path through the
	// SPA fallback to index.html and then rejected the CONNECT method — the
	// fallback-before-method bug, not a route. SPA fallback now applies to
	// GET/HEAD only.)
	status, c, err := extendedConnect(addr, "/ws/echo", "ftp", true, true)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	if status != "404" {
		return fmt.Errorf("status %q, want 404", status)
	}
	return nil
}

func checkWSMissingScheme(addr string) error {
	// RFC 8441 §3: extended CONNECT without :scheme is a malformed request.
	_, c, err := extendedConnect(addr, "/ws/echo", "websocket", false, true)
	if err != nil {
		// The engine reported it as a stream reset (readHeaders returns that
		// error), which is the expected shape.
		return nil
	}
	defer c.conn.Close()
	return fmt.Errorf("missing :scheme was accepted")
}

// checkH2cUpgrade performs the HTTP/1.1 Upgrade dance and verifies that the
// original request is replayed as h2 stream 1 after the 101.
func checkH2cUpgrade(addr string) error {
	conn, err := net.DialTimeout("tcp", addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(10 * time.Second))
	reader := bufio.NewReader(conn)
	request := "GET /plain HTTP/1.1\r\nHost: " + addr + "\r\n" +
		"Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\nHTTP2-Settings: \r\n\r\n"
	if _, err := conn.Write([]byte(request)); err != nil {
		return err
	}
	statusLine, err := reader.ReadString('\n')
	if err != nil {
		return err
	}
	if !strings.Contains(statusLine, " 101 ") {
		return fmt.Errorf("status line %q, want 101", statusLine)
	}
	for {
		line, err := reader.ReadString('\n')
		if err != nil {
			return err
		}
		if line == "\r\n" || line == "\n" {
			break
		}
	}

	c := &h2Conn{conn: conn, r: reader}
	if _, err := conn.Write([]byte(clientPreface)); err != nil {
		return err
	}
	if err := c.writeFrame(frameSettings, 0, 0, nil); err != nil {
		return err
	}
	var data []byte
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameHeaders:
			if id == 1 {
				fields, err := decodeFields(payload)
				if err != nil {
					return err
				}
				if status := statusOf(fields); status != "200" {
					return fmt.Errorf("replayed stream 1 status %q", status)
				}
			}
		case frameData:
			if id == 1 {
				data = append(data, payload...)
				if string(data) == "hello" {
					return nil
				}
			}
		case frameRSTStream:
			if id == 1 {
				return fmt.Errorf("stream 1 reset during replay")
			}
		case frameGoAway:
			return fmt.Errorf("GOAWAY during upgrade")
		}
	}
}

// readServerFrame reads DATA payloads until one complete WebSocket frame is
// assembled, acknowledging SETTINGS and PING along the way.
func readServerFrame(c *h2Conn, stream uint32) (serverFrame, error) {
	var data []byte
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return serverFrame{}, err
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameData:
			if id == stream {
				data = append(data, payload...)
				if frame, ok := parseServerFrame(data); ok {
					return frame, nil
				}
			}
		case frameRSTStream:
			if id == stream {
				return serverFrame{}, fmt.Errorf("stream reset (code 0x%x)", binary.BigEndian.Uint32(payload))
			}
		case frameGoAway:
			return serverFrame{}, fmt.Errorf("GOAWAY before a complete frame")
		}
	}
}

func parseServerTextFrame(payload []byte) (string, bool) {
	if len(payload) < 2 || payload[0]&0x0f != 0x1 {
		return "", false
	}
	length := int(payload[1] & 0x7f)
	offset := 2
	if length == 126 {
		if len(payload) < 4 {
			return "", false
		}
		length = int(payload[2])<<8 | int(payload[3])
		offset = 4
	} else if length == 127 {
		if len(payload) < 10 {
			return "", false
		}
		length = int(binary.BigEndian.Uint64(payload[2:10]))
		offset = 10
	}
	if len(payload) < offset+length {
		return "", false
	}
	return string(payload[offset : offset+length]), true
}

func checkExtendedConnect(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()

	key := base64.StdEncoding.EncodeToString([]byte("0123456789abcdef"))
	fields := []hpack.HeaderField{
		{Name: ":method", Value: "CONNECT"},
		{Name: ":protocol", Value: "websocket"},
		{Name: ":scheme", Value: "http"},
		{Name: ":path", Value: "/ws/echo"},
		{Name: ":authority", Value: addr},
		{Name: "sec-websocket-version", Value: "13"},
		{Name: "sec-websocket-key", Value: key},
	}
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, encodeFields(fields)); err != nil {
		return err
	}
	response, err := c.readHeaders(1)
	if err != nil {
		return err
	}
	if status := statusOf(response); status != "200" {
		return fmt.Errorf("extended CONNECT status %q", status)
	}
	if err := c.writeFrame(frameData, 0, 1, maskedTextFrame([]byte("hello"))); err != nil {
		return err
	}

	var data []byte
	for len(data) < 32 {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameData:
			if id == 1 {
				data = append(data, payload...)
				if text, ok := parseServerTextFrame(data); ok {
					if text != "hello" {
						return fmt.Errorf("echo %q", text)
					}
					return nil
				}
			}
		case frameRSTStream:
			if id == 1 {
				return fmt.Errorf("stream reset")
			}
		case frameGoAway:
			return fmt.Errorf("GOAWAY before echo")
		}
	}
	return fmt.Errorf("no complete echo frame")
}

// RFC 9113 §8.2.1 requires a minimal field-value check: a value MUST NOT
// start or end with SP/HTAB. HPACK can carry such a value verbatim, and
// forwarding it to HTTP/1.1 lets parsers disagree about the value.
func checkFieldLeadingWS(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	c.conn.SetDeadline(time.Now().Add(5 * time.Second))
	fields := []hpack.HeaderField{
		{Name: ":method", Value: "GET"},
		{Name: ":scheme", Value: "http"},
		{Name: ":authority", Value: addr},
		{Name: ":path", Value: "/"},
		{Name: "x-test", Value: " leading"},
	}
	if err := c.writeFrame(frameHeaders, flagEndHeaders|flagEndStream, 1, encodeFields(fields)); err != nil {
		return err
	}
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameRSTStream:
			if id == 1 {
				return nil
			}
		case frameHeaders:
			return fmt.Errorf("response HEADERS instead of RST_STREAM")
		case frameGoAway:
			return fmt.Errorf("GOAWAY instead of stream reset")
		}
	}
}

// checkMalformedHead sends one request HEADERS block and expects the server to
// treat it as malformed: RST_STREAM(PROTOCOL_ERROR) on that stream, never a
// response. Covers the RFC 9113 §8.2.1/§8.3.1 rules that Go's net/http server
// is too lenient about to compare directly (`:method` with SP, `:path` with SP,
// uppercase or separator field names), so it stays a single-side assertion.
func checkMalformedHead(addr string, fields []hpack.HeaderField) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	c.conn.SetDeadline(time.Now().Add(5 * time.Second))
	if err := c.writeFrame(frameHeaders, flagEndHeaders|flagEndStream, 1, encodeFields(fields)); err != nil {
		return err
	}
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameRSTStream:
			if id != 1 {
				return fmt.Errorf("RST_STREAM for stream %d", id)
			}
			if len(payload) != 4 {
				return fmt.Errorf("short RST_STREAM")
			}
			if got := binary.BigEndian.Uint32(payload); got != errorProtocol {
				return fmt.Errorf("RST code 0x%x, want 0x%x", got, errorProtocol)
			}
			return nil
		case frameHeaders:
			return fmt.Errorf("response HEADERS instead of RST_STREAM")
		case frameGoAway:
			return fmt.Errorf("GOAWAY instead of stream reset")
		}
	}
}

// checkMalformedTrailer sends a body followed by a trailing HEADERS block and
// expects the trailer field to be rejected with RST_STREAM(PROTOCOL_ERROR).
func checkMalformedTrailer(addr string, trailer hpack.HeaderField) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	c.conn.SetDeadline(time.Now().Add(5 * time.Second))
	head := []hpack.HeaderField{
		{Name: ":method", Value: "POST"},
		{Name: ":scheme", Value: "http"},
		{Name: ":authority", Value: addr},
		{Name: ":path", Value: "/echo"},
		{Name: "content-length", Value: "1"},
	}
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, encodeFields(head)); err != nil {
		return err
	}
	if err := c.writeFrame(frameData, 0, 1, []byte("x")); err != nil {
		return err
	}
	if err := c.writeFrame(frameHeaders, flagEndHeaders|flagEndStream, 1,
		encodeFields([]hpack.HeaderField{trailer})); err != nil {
		return err
	}
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameRSTStream:
			if id != 1 {
				return fmt.Errorf("RST_STREAM for stream %d", id)
			}
			if len(payload) != 4 {
				return fmt.Errorf("short RST_STREAM")
			}
			if got := binary.BigEndian.Uint32(payload); got != errorProtocol {
				return fmt.Errorf("RST code 0x%x, want 0x%x", got, errorProtocol)
			}
			return nil
		case frameHeaders:
			return fmt.Errorf("response HEADERS instead of RST_STREAM")
		case frameGoAway:
			return fmt.Errorf("GOAWAY instead of stream reset")
		}
	}
}

// checkOptionsAsterisk asserts the RFC 9113 §8.3.1 asterisk-form is accepted
// (dispatched, so some response HEADERS arrives) rather than reset.
func checkOptionsAsterisk(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	c.conn.SetDeadline(time.Now().Add(5 * time.Second))
	fields := []hpack.HeaderField{
		{Name: ":method", Value: "OPTIONS"},
		{Name: ":scheme", Value: "http"},
		{Name: ":authority", Value: addr},
		{Name: ":path", Value: "*"},
	}
	if err := c.writeFrame(frameHeaders, flagEndHeaders|flagEndStream, 1, encodeFields(fields)); err != nil {
		return err
	}
	// Asterisk-form addresses the server; both servers answer 200 (not a 404).
	return expectStatusNoProtocolRST(c, 1, "200")
}

func checkRapidReset(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	_ = c.conn.SetDeadline(time.Now().Add(10 * time.Second))

	var buffer bytes.Buffer
	encoder := hpack.NewEncoder(&buffer)
	writeHeaders := func(id uint32) error {
		buffer.Reset()
		for _, field := range []hpack.HeaderField{
			{Name: ":method", Value: "GET"},
			{Name: ":scheme", Value: "http"},
			{Name: ":authority", Value: addr},
			{Name: ":path", Value: "/delay?ms=2000"},
		} {
			if err := encoder.WriteField(field); err != nil {
				return err
			}
		}
		// HEADERS with END_STREAM starts the handler right away.
		return c.writeFrame(frameHeaders, flagEndHeaders|flagEndStream, id, buffer.Bytes())
	}

	// Fill the executing-handler cap with slow streams...
	open := c.peerMaxStreams
	next := uint32(1)
	for i := uint32(0); i < open; i, next = i+1, next+2 {
		if err := writeHeaders(next); err != nil {
			return err
		}
	}
	// ...then reset them all. The handlers keep running (the reset only frees
	// the stream-table slot), so the wire concurrency limit no longer blocks
	// fresh ids while the handler cap stays saturated.
	for id := uint32(1); id < next; id += 2 {
		if err := c.writeFrame(frameRSTStream, 0, id, []byte{0, 0, 0, errorCancel}); err != nil {
			return err
		}
	}
	// New streams must queue; with the fixture's small queue bound one of these
	// overflows it and the server must GOAWAY. Four is more than enough.
	for i := 0; i < 4; i, next = i+1, next+2 {
		if err := writeHeaders(next); err != nil {
			return err
		}
	}

	deadline := time.Now().Add(5 * time.Second)
	for time.Now().Before(deadline) {
		// Bound the read by the loop's own deadline: without this the socket's
		// longer deadline would turn a missing GOAWAY into a 10-second
		// "connection ended" error instead of the assertion below.
		_ = c.conn.SetReadDeadline(deadline)
		typ, flags, _, payload, err := c.readFrame()
		if err != nil {
			if ne, ok := err.(net.Error); ok && ne.Timeout() {
				break // our own deadline: no GOAWAY was sent
			}
			return fmt.Errorf("connection ended without GOAWAY: %v", err)
		}
		switch typ {
		case frameSettings:
			if flags&flagAck == 0 {
				_ = c.writeFrame(frameSettings, flagAck, 0, nil)
			}
		case framePing:
			c.ackPing(payload)
		case frameGoAway:
			if len(payload) < 8 {
				return fmt.Errorf("short GOAWAY")
			}
			code := binary.BigEndian.Uint32(payload[4:8])
			if code != errorEnhanceYourCalm {
				return fmt.Errorf("GOAWAY code 0x%x, want 0x%x", code, errorEnhanceYourCalm)
			}
			return nil
		}
	}
	return fmt.Errorf("no GOAWAY(ENHANCE_YOUR_CALM)")
}

// encodeRequest builds one request header block for the raw frames below.
func encodeRequest(addr, method, path string, extra ...hpack.HeaderField) ([]byte, error) {
	var buffer bytes.Buffer
	encoder := hpack.NewEncoder(&buffer)
	fields := []hpack.HeaderField{
		{Name: ":method", Value: method},
		{Name: ":scheme", Value: "http"},
		{Name: ":authority", Value: addr},
		{Name: ":path", Value: path},
	}
	fields = append(fields, extra...)
	for _, field := range fields {
		if err := encoder.WriteField(field); err != nil {
			return nil, err
		}
	}
	return buffer.Bytes(), nil
}

// checkContinuationFlood sends HEADERS without END_HEADERS followed by a long
// run of CONTINUATION frames. The server must bound the accumulated block and
// reject it (GOAWAY) or close, not read forever.
func checkContinuationFlood(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	_ = c.conn.SetDeadline(time.Now().Add(10 * time.Second))
	if err := c.writeFrame(frameHeaders, 0, 1, []byte{0x82}); err != nil {
		return err
	}
	block := append([]byte{0x82}, bytes.Repeat([]byte{0x82}, 16000)...)
	for i := 0; i < 64; i++ {
		if err := c.writeFrame(frameContinuation, 0, 1, block); err != nil {
			if timeout, ok := err.(net.Error); ok && timeout.Timeout() {
				return err
			}
			return nil // the peer stopped reading: rejected
		}
	}
	for {
		typ, _, _, _, err := c.readFrame()
		if err != nil {
			if timeout, ok := err.(net.Error); ok && timeout.Timeout() {
				return err
			}
			return nil // closed instead of GOAWAY
		}
		if typ == frameGoAway {
			return nil
		}
	}
}

// checkContentLengthExcess declares content-length: 5 and sends 100 bytes.
func checkContentLengthExcess(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	_ = c.conn.SetDeadline(time.Now().Add(5 * time.Second))
	block, err := encodeRequest(addr, "POST", "/echo", hpack.HeaderField{Name: "content-length", Value: "5"})
	if err != nil {
		return err
	}
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, block); err != nil {
		return err
	}
	if err := c.writeFrame(frameData, flagEndStream, 1, bytes.Repeat([]byte("x"), 100)); err != nil {
		return err
	}
	for {
		typ, _, stream, payload, err := c.readFrame()
		if err != nil {
			if timeout, ok := err.(net.Error); ok && timeout.Timeout() {
				return err
			}
			return nil // closed instead of a stream reset
		}
		if typ == frameRSTStream && stream == 1 && len(payload) >= 4 &&
			binary.BigEndian.Uint32(payload[:4]) == errorProtocol {
			return nil
		}
		if typ == frameGoAway {
			return nil
		}
	}
}

// checkPaddingCredit sends a DATA frame whose payload is all padding and
// expects both windows to be credited back with that amount.
func checkPaddingCredit(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	_ = c.conn.SetDeadline(time.Now().Add(5 * time.Second))
	block, err := encodeRequest(addr, "POST", "/echo")
	if err != nil {
		return err
	}
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, block); err != nil {
		return err
	}
	padded := make([]byte, 101)
	padded[0] = 100 // pad length; the rest is padding
	if err := c.writeFrame(frameData, 0x8|flagEndStream, 1, padded); err != nil {
		return err
	}
	const want = 101
	connCredit, streamCredit := false, false
	for {
		typ, _, stream, payload, err := c.readFrame()
		if err != nil {
			if timeout, ok := err.(net.Error); ok && timeout.Timeout() {
				return err
			}
			return fmt.Errorf("connection closed before both credits")
		}
		switch typ {
		case frameWindowUpdate:
			if len(payload) == 4 && binary.BigEndian.Uint32(payload) == want {
				if stream == 0 {
					connCredit = true
				} else if stream == 1 {
					streamCredit = true
				}
			}
			if connCredit && streamCredit {
				return nil
			}
		case frameGoAway:
			code := uint32(0)
			if len(payload) >= 8 {
				code = binary.BigEndian.Uint32(payload[4:8])
			}
			return fmt.Errorf("GOAWAY 0x%x before credit", code)
		case frameRSTStream:
			return fmt.Errorf("stream reset before credit")
		}
	}
}

// --- cross-target cases: run the same raw exchange against the C++ server and
// the Go reference server and require identical outcomes. -------------------

func crossHeaders(method, path, authority string, extra ...hpack.HeaderField) []byte {
	fields := []hpack.HeaderField{
		{Name: ":method", Value: method},
		{Name: ":scheme", Value: "http"},
		{Name: ":authority", Value: authority},
		{Name: ":path", Value: path},
	}
	return encodeFields(append(fields, extra...))
}

func acknowledge(c *h2Conn, typ, flags byte, payload []byte) {
	switch typ {
	case frameSettings:
		if flags&flagAck == 0 {
			_ = c.writeFrame(frameSettings, flagAck, 0, nil)
		}
	case framePing:
		c.ackPing(payload)
	}
}

func expectStatusAndRST(c *h2Conn, stream uint32, status string, rstCode uint32) error {
	var block []byte
	sawStatus, sawRST := false, false
	for !(sawStatus && sawRST) {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		acknowledge(c, typ, flags, payload)
		switch typ {
		case frameHeaders, frameContinuation:
			if id != stream {
				continue
			}
			block = append(block, payload...)
			if flags&flagEndHeaders != 0 {
				fields, err := decodeFields(block)
				if err != nil {
					return err
				}
				if statusOf(fields) == status {
					sawStatus = true
				}
			}
		case frameRSTStream:
			if id == stream && len(payload) == 4 {
				if code := binary.BigEndian.Uint32(payload); code != rstCode {
					return fmt.Errorf("RST code 0x%x, want 0x%x", code, rstCode)
				}
				sawRST = true
			}
		case frameGoAway:
			return fmt.Errorf("GOAWAY before the exchange completed")
		}
	}
	return nil
}

func expectStatusNoProtocolRST(c *h2Conn, stream uint32, status string) error {
	var block []byte
	sawStatus := false
	for !sawStatus {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		acknowledge(c, typ, flags, payload)
		switch typ {
		case frameHeaders, frameContinuation:
			if id != stream {
				continue
			}
			block = append(block, payload...)
			if flags&flagEndHeaders != 0 {
				fields, err := decodeFields(block)
				if err != nil {
					return err
				}
				if statusOf(fields) == status {
					sawStatus = true
				}
			}
		case frameRSTStream:
			if id == stream && len(payload) == 4 && binary.BigEndian.Uint32(payload) == errorProtocol {
				return fmt.Errorf("short body was reset at the stream level")
			}
		case frameGoAway:
			return fmt.Errorf("GOAWAY before the response")
		}
	}
	// No RST(PROTOCOL_ERROR) may follow the response.
	_ = c.conn.SetReadDeadline(time.Now().Add(300 * time.Millisecond))
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return nil // deadline reached
		}
		if typ == frameRSTStream && id == stream && len(payload) == 4 &&
			binary.BigEndian.Uint32(payload) == errorProtocol {
			return fmt.Errorf("short body was reset at the stream level")
		}
		acknowledge(c, typ, flags, payload)
	}
}

func expectRST(c *h2Conn, stream uint32, code uint32) error {
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		acknowledge(c, typ, flags, payload)
		if typ == frameRSTStream && id == stream && len(payload) == 4 {
			if got := binary.BigEndian.Uint32(payload); got != code {
				return fmt.Errorf("RST code 0x%x, want 0x%x", got, code)
			}
			return nil
		}
		if typ == frameGoAway {
			return fmt.Errorf("GOAWAY instead of a stream error")
		}
	}
}

func expectGoAway(c *h2Conn, code uint32) error {
	for {
		typ, flags, _, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		if typ == frameGoAway {
			if len(payload) < 8 {
				return fmt.Errorf("short GOAWAY")
			}
			if got := binary.BigEndian.Uint32(payload[4:8]); got != code {
				return fmt.Errorf("GOAWAY code 0x%x, want 0x%x", got, code)
			}
			return nil
		}
		acknowledge(c, typ, flags, payload)
	}
}

func checkCompleteResponseReset(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	// The handler answers without reading the declared body.
	block := crossHeaders("POST", "/body/no-read", addr, hpack.HeaderField{Name: "content-length", Value: "10"})
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, block); err != nil {
		return err
	}
	return expectStatusAndRST(c, 1, "200", 0)
}

func checkTrailersNotEnded(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	block := crossHeaders("POST", "/echo", addr, hpack.HeaderField{Name: "content-length", Value: "3"})
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, block); err != nil {
		return err
	}
	if err := c.writeFrame(frameData, 0, 1, []byte("abc")); err != nil {
		return err
	}
	trailers := encodeFields([]hpack.HeaderField{{Name: "x-check", Value: "yes"}})
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, trailers); err != nil {
		return err
	}
	for {
		typ, flags, id, payload, err := c.readFrame()
		if err != nil {
			return err
		}
		acknowledge(c, typ, flags, payload)
		if typ == frameRSTStream && id == 1 && len(payload) == 4 {
			if code := binary.BigEndian.Uint32(payload); code != errorProtocol {
				return fmt.Errorf("RST code 0x%x, want 0x%x", code, errorProtocol)
			}
			return nil
		}
		if typ == frameGoAway {
			return fmt.Errorf("GOAWAY instead of a stream error")
		}
	}
}

func checkWindowUpdateZeroIdle(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	if err := c.writeFrame(frameWindowUpdate, 0, 5, []byte{0, 0, 0, 0}); err != nil {
		return err
	}
	// Go's frame parser treats increment 0 as a stream error even for an idle
	// stream; align on that rather than the §5.1 connection error.
	return expectRST(c, 5, errorProtocol)
}

func checkSettingsWindowOverflow(addr string) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	block := crossHeaders("POST", "/echo", addr, hpack.HeaderField{Name: "content-length", Value: "10"})
	if err := c.writeFrame(frameHeaders, flagEndHeaders, 1, block); err != nil {
		return err
	}
	increment := make([]byte, 4)
	// Exactly fill the stream window to 2^31-1 so the following SETTINGS
	// delta, not this WINDOW_UPDATE, is what overflows it.
	binary.BigEndian.PutUint32(increment, 0x7fff0000)
	if err := c.writeFrame(frameWindowUpdate, 0, 1, increment); err != nil {
		return err
	}
	// SETTINGS_INITIAL_WINDOW_SIZE (0x04) = 65536: one above the initial window.
	settings := []byte{0, 0x04, 0, 1, 0, 0}
	if err := c.writeFrame(frameSettings, 0, 0, settings); err != nil {
		return err
	}
	return expectGoAway(c, errorFlowControl)
}

func checkShortContentLength(addr string, wantProtocolRST bool) error {
	c, err := dial(addr, 3*time.Second)
	if err != nil {
		return err
	}
	defer c.conn.Close()
	block := crossHeaders("POST", "/body/no-read", addr, hpack.HeaderField{Name: "content-length", Value: "100"})
	// Send HEADERS and END_STREAM DATA in one write so the server reads both
	// before dispatching the handler (avoiding an early-response race).
	frameBytes := func(typ, flags byte, stream uint32, payload []byte) []byte {
		frame := make([]byte, 9+len(payload))
		frame[0] = byte(len(payload) >> 16)
		frame[1] = byte(len(payload) >> 8)
		frame[2] = byte(len(payload))
		frame[3] = typ
		frame[4] = flags
		binary.BigEndian.PutUint32(frame[5:], stream&0x7fffffff)
		copy(frame[9:], payload)
		return frame
	}
	wire := append(frameBytes(frameHeaders, flagEndHeaders, 1, block), frameBytes(frameData, flagEndStream, 1, []byte("abc"))...)
	if _, err := c.conn.Write(wire); err != nil {
		return err
	}
	if wantProtocolRST {
		// RFC 9113 §8.1.1 requires a stream-level PROTOCOL_ERROR even when the
		// handler never read the short request body (C++ behavior).
		return expectStatusAndRST(c, 1, "200", errorProtocol)
	}
	// Go's http2 server only surfaces the short-body error to Body.Read, so a
	// handler that ignores the body produces a normal response without RST.
	return expectStatusNoProtocolRST(c, 1, "200")
}

func main() {
	h2c := flag.String("h2c", "http://127.0.0.1:7821", "plaintext h2c base")
	sniff := flag.String("sniff", "http://127.0.0.1:7820", "plaintext h1+h2c sniffing base for the upgrade check")
	goBase := flag.String("go", "", "Go reference h2c base for cross-target cases")
	flag.Parse()
	addr := strings.TrimPrefix(strings.TrimPrefix(*h2c, "http://"), "https://")
	sniffAddr := strings.TrimPrefix(strings.TrimPrefix(*sniff, "http://"), "https://")

	failed := 0
	check := func(name string, err error) {
		if err == nil {
			fmt.Println("PASS " + name)
			return
		}
		failed++
		fmt.Printf("FAIL %s [%s]\n", name, err)
	}
	check("h2.websocket_extended_connect", checkExtendedConnect(addr))
	check("h2.ws_binary", checkWSBinary(addr))
	check("h2.ws_fragmented", checkWSFragmented(addr))
	check("h2.ws_ping_pong", checkWSPingPong(addr))
	check("h2.ws_close", checkWSClose(addr))
	check("h2.ws_invalid_utf8", checkWSInvalidUTF8(addr))
	check("h2.ws_unmasked", checkWSUnmasked(addr))
	check("h2.ws_route_miss", checkWSRouteMiss(addr))
	check("h2.ws_unknown_protocol", checkWSUnknownProtocol(addr))
	check("h2.ws_missing_scheme", checkWSMissingScheme(addr))
	check("h2.field_leading_ws", checkFieldLeadingWS(addr))
	base := func(method, path string, extra ...hpack.HeaderField) []hpack.HeaderField {
		fields := []hpack.HeaderField{
			{Name: ":method", Value: method},
			{Name: ":scheme", Value: "http"},
			{Name: ":authority", Value: addr},
			{Name: ":path", Value: path},
		}
		return append(fields, extra...)
	}
	// RFC 9113 §8.2.1/§8.3.1: a request with a non-token :method, a :path that
	// is not origin-form/asterisk-form (or carries SP/backslash/DEL), an
	// uppercase field name or a non-token field name is malformed and must be
	// reset at the stream level.
	check("h2.method_not_token", checkMalformedHead(addr, base("GE T", "/")))
	check("h2.path_space", checkMalformedHead(addr, base("GET", "/a b")))
	check("h2.path_backslash", checkMalformedHead(addr, base("GET", "/a\\b")))
	check("h2.header_uppercase",
		checkMalformedHead(addr, base("GET", "/", hpack.HeaderField{Name: "X-Foo", Value: "v"})))
	check("h2.header_separator",
		checkMalformedHead(addr, base("GET", "/", hpack.HeaderField{Name: "x(y", Value: "v"})))
	check("h2.trailer_uppercase",
		checkMalformedTrailer(addr, hpack.HeaderField{Name: "X-Tail", Value: "v"}))
	check("h2.trailer_separator",
		checkMalformedTrailer(addr, hpack.HeaderField{Name: "x(y", Value: "v"}))
	check("h2.options_asterisk", checkOptionsAsterisk(addr))
	check("h2.rapid_reset", checkRapidReset(addr))
	check("h2.continuation_flood", checkContinuationFlood(addr))
	check("h2.content_length_excess", checkContentLengthExcess(addr))
	check("h2.padding_credit", checkPaddingCredit(addr))
	check("h2.upgrade", checkH2cUpgrade(sniffAddr))
	if *goBase != "" {
		goAddr := strings.TrimPrefix(strings.TrimPrefix(*goBase, "http://"), "https://")
		both := func(name string, fn func(string) error) {
			if err := fn(addr); err != nil {
				check(name+" [cpp]", err)
				return
			}
			if err := fn(goAddr); err != nil {
				check(name+" [go]", err)
				return
			}
			check(name, nil)
		}
		both("h2.complete_response_no_error", checkCompleteResponseReset)
		both("h2.trailers_not_ended", checkTrailersNotEnded)
		both("h2.wu_zero_idle", checkWindowUpdateZeroIdle)
		both("h2.settings_window_overflow", checkSettingsWindowOverflow)
		if err := checkShortContentLength(addr, true); err != nil {
			check("h2.short_content_length [cpp]", err)
		} else if err := checkShortContentLength(goAddr, false); err != nil {
			check("h2.short_content_length [go]", err)
		} else {
			check("h2.short_content_length", nil)
		}
	}
	if failed != 0 {
		os.Exit(1)
	}
}
