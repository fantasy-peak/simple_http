// k6 WebSocket echo load script (open-source tool, same on both servers).
// Each iteration opens ONE connection to /echo, pipelines frames with a bounded
// in-flight window, counts echoes, closes when WANT reached (or on the safety
// timeout). msgs/s = ws_messages counter total / wall time (k6 reports both).
//
// The window is required: `socket.send` is a blocking net.Conn.Write. Sending
// all WANT frames from the open callback, without reading, fills the client's
// send buffer while the echo server fills the receive buffer and stops reading;
// both ends then block on write. A synchronous echo server (gorilla included)
// deadlocks until the safety timeout. Keeping at most WINDOW unacknowledged
// frames lets the event loop drain messages and keeps the pipe moving.
import ws from 'k6/ws';
import { Counter } from 'k6/metrics';

const msgsMetric = new Counter('ws_messages');

export const options = {
  vus: __ENV.VUS ? Number(__ENV.VUS) : 100,
  iterations: __ENV.ITERS ? Number(__ENV.ITERS) : 20,
};

const WANT = __ENV.WANT ? Number(__ENV.WANT) : 1000;
const SIZE = __ENV.SIZE ? Number(__ENV.SIZE) : 512;
const WINDOW = __ENV.WINDOW ? Number(__ENV.WINDOW) : 256;
const URI = __ENV.WS_URL || 'ws://127.0.0.1:7788/echo';

export default function () {
  ws.connect(URI, null, function (socket) {
    let sent = 0;
    let received = 0;
    socket.setTimeout(function () {
      // safety: if we never reached WANT, close anyway; the counter below
      // tells the truth about how many echoes arrived.
      socket.close();
    }, 20000);
    const payload = 'x'.repeat(SIZE);
    function pump() {
      while (sent < WANT && sent - received < WINDOW) {
        socket.send(payload);
        sent++;
      }
    }
    socket.on('open', pump);
    socket.on('message', function () {
      received++;
      msgsMetric.add(1);
      if (received === WANT) {
        socket.close();
        return;
      }
      pump();
    });
    socket.on('error', function (e) {
      socket.close();
    });
  });
}
