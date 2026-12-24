#!/usr/bin/env python3
"""HTTP/3 reference client for the corosio server test.

Runs a GET, a 64 KiB POST echo, a HEAD, a bodyless 204 and four concurrent GETs
over a real QUIC connection using aioquic (the reference implementation), then
prints PASS or FAIL. Exits non-zero on failure.
"""

import asyncio
import ssl
import sys

from aioquic.asyncio.client import connect
from aioquic.asyncio.protocol import QuicConnectionProtocol
from aioquic.h3.connection import H3Connection
from aioquic.h3.events import DataReceived, HeadersReceived, ResetReceived
from aioquic.quic.configuration import QuicConfiguration


class H3Client(QuicConnectionProtocol):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self._http = H3Connection(self._quic)
        self._buffers = {}
        self._waiters = {}

    def start_request(self, method: bytes, authority: str, path: str, body: bytes = b""):
        stream_id = self._quic.get_next_available_stream_id()
        headers = [
            (b":method", method),
            (b":scheme", b"https"),
            (b":authority", authority.encode()),
            (b":path", path.encode()),
        ]
        if body:
            headers.append((b"content-length", str(len(body)).encode()))
        self._http.send_headers(stream_id, headers, end_stream=not body)
        if body:
            self._http.send_data(stream_id, body, end_stream=True)
        self.transmit()
        return stream_id

    async def request(self, method: bytes, authority: str, path: str, body: bytes = b""):
        stream_id = self._quic.get_next_available_stream_id()
        headers = [
            (b":method", method),
            (b":scheme", b"https"),
            (b":authority", authority.encode()),
            (b":path", path.encode()),
        ]
        if body:
            headers.append((b"content-length", str(len(body)).encode()))
        self._http.send_headers(stream_id, headers, end_stream=not body)
        if body:
            self._http.send_data(stream_id, body, end_stream=True)

        waiter = asyncio.get_running_loop().create_future()
        self._waiters[stream_id] = waiter
        self.transmit()
        return await asyncio.wait_for(waiter, timeout=10)

    async def request_with_trailers(self, method: bytes, authority: str, path: str, trailers):
        stream_id = self._quic.get_next_available_stream_id()
        headers = [
            (b":method", method),
            (b":scheme", b"https"),
            (b":authority", authority.encode()),
            (b":path", path.encode()),
        ]
        self._http.send_headers(stream_id, headers, end_stream=False)
        self._http.send_data(stream_id, b"x", end_stream=False)
        self._http.send_headers(stream_id, trailers, end_stream=True)

        waiter = asyncio.get_running_loop().create_future()
        self._waiters[stream_id] = waiter
        self.transmit()
        return await asyncio.wait_for(waiter, timeout=10)

    def _buffer(self, stream_id):
        return self._buffers.setdefault(stream_id, {"headers": [], "data": b""})

    def _finish(self, stream_id):
        waiter = self._waiters.pop(stream_id, None)
        if waiter is not None and not waiter.done():
            buf = self._buffer(stream_id)
            waiter.set_result((buf["headers"], buf["data"]))

    def quic_event_received(self, event):
        for http_event in self._http.handle_event(event):
            stream_id = http_event.stream_id
            if isinstance(http_event, HeadersReceived):
                self._buffer(stream_id)["headers"].extend(http_event.headers)
                if http_event.stream_ended:
                    self._finish(stream_id)
            elif isinstance(http_event, DataReceived):
                self._buffer(stream_id)["data"] += http_event.data
                if http_event.stream_ended:
                    self._finish(stream_id)
            elif isinstance(http_event, ResetReceived):
                waiter = self._waiters.pop(stream_id, None)
                if waiter is not None and not waiter.done():
                    waiter.set_result(("reset", http_event.error_code))


def status_of(headers) -> int:
    for name, value in headers:
        if name == b":status":
            return int(value)
    return 0


async def run(port: int) -> bool:
    configuration = QuicConfiguration(is_client=True, alpn_protocols=["h3"])
    configuration.verify_mode = ssl.CERT_NONE
    async with connect(
        "127.0.0.1", port, configuration=configuration, create_protocol=H3Client
    ) as client:
        headers, body = await client.request(b"GET", "127.0.0.1", "/hello")
        if status_of(headers) != 200 or body != b"hello h3":
            print(f"FAIL: GET status={status_of(headers)} body={body!r}")
            return False

        # Large enough to span several DATA deliveries, so the request-body
        # queue and the response write path are exercised under flow control.
        payload = bytes(((i * 31 + 7) % 251) for i in range(64 * 1024))
        headers, body = await client.request(b"POST", "127.0.0.1", "/echo", payload)
        if status_of(headers) != 200 or body != payload:
            print(f"FAIL: POST status={status_of(headers)} body={body!r}")
            return False

        # A trailer section is its own decoded field list and shares the
        # max_header_bytes budget. QPACK can encode 1000 repetitions of the
        # same pair in a small block, so the decoded-list accounting is what
        # has to reject it; the whole stream is reset rather than the handler
        # seeing a truncated request.
        trailers = [(b"x-a", b"a" * 100) for _ in range(1000)]
        result = await client.request_with_trailers(b"POST", "127.0.0.1", "/echo", trailers)
        if not (isinstance(result, tuple) and result and result[0] == "reset"):
            print(f"FAIL: oversized trailers were not reset: {result!r}")
            return False

        # HEAD: HEADERS carries END_STREAM and there is no DATA.
        headers, body = await client.request(b"HEAD", "127.0.0.1", "/hello")
        if status_of(headers) != 200 or body != b"":
            print(f"FAIL: HEAD status={status_of(headers)} body={body!r}")
            return False

        # Bodyless status: HEADERS carries END_STREAM, no DATA.
        headers, body = await client.request(b"GET", "127.0.0.1", "/empty")
        if status_of(headers) != 204 or body != b"":
            print(f"FAIL: 204 status={status_of(headers)} body={body!r}")
            return False

        # Concurrent streams on one connection: the engine dispatches each
        # request independently rather than serialising the connection.
        replies = await asyncio.gather(
            *(client.request(b"GET", "127.0.0.1", "/hello") for _ in range(4))
        )
        for headers, body in replies:
            if status_of(headers) != 200 or body != b"hello h3":
                print(f"FAIL: concurrent GET status={status_of(headers)} body={body!r}")
                return False

        # A stream reset mid-response must not take the connection down: the
        # server has queued a 1 MiB body, the client cancels the stream, then
        # four fresh streams must still be served on the same connection.
        for _ in range(20):
            cancelled = client.start_request(b"GET", "127.0.0.1", "/half")
            await asyncio.sleep(0.01)
            client._quic.reset_stream(cancelled, 0x10C)  # H3_REQUEST_CANCELLED
            client.transmit()
            replies = await asyncio.gather(
                *(client.request(b"GET", "127.0.0.1", "/hello") for _ in range(4))
            )
            for headers, body in replies:
                if status_of(headers) != 200 or body != b"hello h3":
                    print(f"FAIL: stream reset broke the connection status={status_of(headers)} body={body!r}")
                    return False

        # The peer stopping the response stream cancels the server handler with
        # CancelReason::PeerReset while the connection stays usable.
        reset_stream = client.start_request(b"GET", "127.0.0.1", "/peer-reset")
        await asyncio.sleep(0.1)
        client._quic.stop_stream(reset_stream, 0x10C)
        client.transmit()
        await asyncio.sleep(0.1)
        headers, body = await client.request(b"GET", "127.0.0.1", "/hello")
        if status_of(headers) != 200 or body != b"hello h3":
            print(f"FAIL: post peer-reset GET status={status_of(headers)} body={body!r}")
            return False
    return True


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: h3_client_aioquic.py <port>", file=sys.stderr)
        return 2
    ok = asyncio.run(run(int(sys.argv[1])))
    if ok:
        print("PASS")
        return 0
    print("FAIL")
    return 1


if __name__ == "__main__":
    sys.exit(main())
