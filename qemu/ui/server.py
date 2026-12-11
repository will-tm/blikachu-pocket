#!/usr/bin/env python3
"""Run the BLikachu Pocket in QEMU behind a browser page.

Usage: server.py --flash WORKING_FLASH.bin [--port 8077] [-- extra QEMU arguments]

The page shows the LCD inside the device photo, takes the buttons by mouse
or keyboard (they drive the button GPIOs), lists the board lines and
streams UART0 to a terminal. When the device powers itself off, QEMU exits
and the page offers to power it back on.
"""

import argparse
import base64
import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
QEMU = ROOT / "qemu-src/build/qemu-system-riscv32"
BUTTONS = ("up", "down", "left", "right", "a", "b", "start", "select")
FRAME_PERIOD = 0.04
BOOTROM = ROOT / "bootrom.bin"
STATIC = {
    "/": ("index.html", "text/html"),
    "/overlay.png": ("overlay.png", "image/png"),
    "/vendor/xterm.js": ("vendor/xterm.js", "text/javascript"),
    "/vendor/xterm.css": ("vendor/xterm.css", "text/css"),
    "/vendor/addon-fit.js": ("vendor/addon-fit.js", "text/javascript"),
}


class Qmp:
    """Minimal QMP client: one command at a time over a Unix socket."""

    def __init__(self, path):
        self.lock = threading.Lock()
        self.sock = socket.socket(socket.AF_UNIX)
        self.sock.connect(str(path))
        self.file = self.sock.makefile("rwb")
        self._read()  # greeting
        self.cmd("qmp_capabilities")

    def _read(self):
        while True:
            line = self.file.readline()
            if not line:
                raise RuntimeError("QMP closed")
            msg = json.loads(line)
            if "event" not in msg:
                return msg

    def cmd(self, name, **args):
        with self.lock:
            self.file.write(json.dumps({"execute": name, "arguments": args}).encode() + b"\n")
            self.file.flush()
            reply = self._read()
        if "error" in reply:
            raise RuntimeError(reply["error"].get("desc", reply["error"]))
        return reply.get("return")


class Hub:
    """Fans events out to every /stream client; keeps the console backlog."""

    def __init__(self):
        self.cond = threading.Condition()
        self.events = []      # (seq, name, data)
        self.seq = 0
        self.backlog = bytearray()
        self.state = {"linked": False, "pins": 0, "backlight": 0}
        self.frame = None

    def publish(self, name, data):
        with self.cond:
            self.seq += 1
            self.events.append((self.seq, name, data))
            del self.events[:-256]
            if name == "console":
                self.backlog += data.encode()
                del self.backlog[:-65536]
            self.cond.notify_all()


def pump_console(sock, hub):
    while data := sock.recv(4096):
        sys.stdout.buffer.write(data)
        sys.stdout.flush()
        hub.publish("console", data.decode(errors="replace"))


def pump_audio(sock, hub):
    """Buzzer duty-cycle samples (20 kHz, u8) to the browser in 50 ms batches."""
    buf = bytearray()
    sock.settimeout(0.05)
    while True:
        try:
            data = sock.recv(65536)
            if not data:
                return
            buf += data
        except socket.timeout:
            pass
        if buf:
            hub.publish("audio", base64.b64encode(bytes(buf)).decode())
            buf.clear()


class Device:
    """The QEMU process behind the page; it can power off and back on."""

    def __init__(self, flash, extra, hub):
        self.flash = Path(flash).resolve()
        self.extra = extra
        self.hub = hub
        self.lock = threading.Lock()
        self.proc = None
        self.qmp = None
        self.uart = None
        self.run_dir = None

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def start(self):
        """Power on: start QEMU on the working flash and attach to it."""
        with self.lock:
            if self.running():
                return
            run_dir = Path(tempfile.mkdtemp(prefix="blikachu-"))
            qmp_sock, uart_sock = run_dir / "qmp.sock", run_dir / "uart0.sock"
            audio_sock = run_dir / "audio.sock"
            proc = subprocess.Popen([
                str(QEMU), "-M", f"blikachu,bootrom={BOOTROM}", "-display", "none", "-monitor", "none",
                "-drive", f"if=mtd,format=raw,file={self.flash}",
                "-qmp", f"unix:{qmp_sock},server=on,wait=off",
                "-chardev", f"socket,id=uart0,path={uart_sock},server=on,wait=off",
                "-serial", "chardev:uart0",
                "-chardev", f"socket,id=audio,path={audio_sock},server=on,wait=off",
                *self.extra,
            ], stdin=subprocess.DEVNULL)
            try:
                for path in (qmp_sock, uart_sock, audio_sock):
                    wait_for(path, proc)
                qmp = Qmp(qmp_sock)
                uart = socket.socket(socket.AF_UNIX)
                uart.connect(str(uart_sock))
                audio = socket.socket(socket.AF_UNIX)
                audio.connect(str(audio_sock))
            except (RuntimeError, OSError):
                proc.kill()
                proc.wait()
                shutil.rmtree(run_dir, ignore_errors=True)
                raise
            self.proc, self.qmp, self.uart, self.run_dir = proc, qmp, uart, run_dir
            for target, targs in ((pump_console, (uart, self.hub)),
                                  (pump_audio, (audio, self.hub)),
                                  (self._watch, (proc, run_dir))):
                threading.Thread(target=target, args=targs, daemon=True).start()

    def _watch(self, proc, run_dir):
        proc.wait()
        with self.lock:
            if self.proc is proc:
                self.qmp = self.uart = None
            shutil.rmtree(run_dir, ignore_errors=True)
        self.hub.publish("console", "\r\n[powered off]\r\n")

    def cmd(self, name, **args):
        qmp = self.qmp
        if qmp is None:
            raise RuntimeError("powered off")
        return qmp.cmd(name, **args)

    def send_console(self, data):
        uart = self.uart
        if uart is None:
            raise RuntimeError("powered off")
        uart.sendall(data)

    def stop(self):
        with self.lock:
            if self.running():
                self.proc.terminate()
                self.proc.wait()


def poll_screen(device, hub):
    """Screendump continuously; publish a frame only when it changed."""
    changed, window = 0, time.monotonic()
    while True:
        time.sleep(FRAME_PERIOD)
        try:
            path = device.run_dir / "screen.png"
            device.cmd("screendump", filename=str(path), format="png")
            png = path.read_bytes()
        except (RuntimeError, OSError, TypeError):
            continue
        if png != hub.frame:
            hub.frame = png
            hub.publish("frame", base64.b64encode(png).decode())
            changed += 1
        now = time.monotonic()
        if now - window >= 1:
            hub.publish("fps", f"{changed / (now - window):.0f}")
            changed, window = 0, now


def poll_state(device, hub):
    def get(path, prop):
        return device.cmd("qom-get", path=path, property=prop)

    while True:
        try:
            state = {"linked": True, "pins": get("/machine", "gpio-levels"),
                     "backlight": get("/machine/pwm0", "duty0"),
                     "battery_mv": get("/machine", "battery-mv"),
                     "usb_power": get("/machine", "usb-power")}
        except (RuntimeError, OSError):
            state = dict(hub.state, linked=False)
            hub.frame = None
        if state != hub.state:
            hub.state = state
            hub.publish("message", json.dumps(state))
        time.sleep(0.2)


def make_handler(device, hub, web_url):
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def _send(self, code, body=b"", ctype="text/plain"):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def do_GET(self):
            if self.path in STATIC:
                name, ctype = STATIC[self.path]
                self._send(200, (HERE / name).read_bytes(), ctype)
            elif self.path == "/config":
                self._send(200, json.dumps({"web": web_url}).encode(), "application/json")
            elif self.path == "/stream":
                self._stream()
            else:
                self._send(404)

        def _event(self, name, data):
            lines = "".join(f"data: {line}\n" for line in data.split("\n"))
            head = f"event: {name}\n" if name != "message" else ""
            self.wfile.write(f"{head}{lines}\n".encode())

        def _stream(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            try:
                with hub.cond:
                    seq = hub.seq
                    backlog = bytes(hub.backlog).decode(errors="replace")
                    frame, state = hub.frame, hub.state
                self._event("message", json.dumps(state))
                self._event("console-backlog", json.dumps(backlog))
                if frame:
                    self._event("frame", base64.b64encode(frame).decode())
                self.wfile.flush()
                while True:
                    with hub.cond:
                        hub.cond.wait_for(lambda: hub.seq != seq, timeout=15)
                        pending = [e for e in hub.events if e[0] > seq]
                        seq = hub.seq
                    if not pending:
                        self.wfile.write(b": keepalive\n\n")
                    for _, name, data in pending:
                        self._event(name, json.dumps(data) if name == "console" else data)
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError):
                pass

        def _rom(self, body):
            # A ROM for the device's web server, which stores it like an
            # upload from its own page.
            if not web_url:
                return self._send(503, b"the device's web server is not forwarded")
            name = urllib.parse.parse_qs(urllib.parse.urlsplit(self.path).query).get("name", [""])[0]
            if not name:
                return self._send(400, b"name missing")
            url = (f"{web_url}/api/upload?name={urllib.parse.quote(name)}"
                   f"&size={len(body)}")
            try:
                with urllib.request.urlopen(urllib.request.Request(url, data=body, method="POST"),
                                            timeout=600) as r:
                    reply = r.read()
                    code = r.status
            except urllib.error.HTTPError as e:
                reply, code = e.read() or str(e).encode(), e.code
            except OSError as e:
                reply, code = str(e).encode(), 502
            return self._send(code, reply)

        def do_POST(self):
            body = self.rfile.read(int(self.headers.get("Content-Length", 0) or 0))
            if self.path.startswith("/rom?"):
                return self._rom(body)
            try:
                if self.path == "/button":
                    msg = json.loads(body or b"{}")
                    if msg.get("name") not in BUTTONS:
                        return self._send(400, b"unknown button")
                    device.cmd("qom-set", path="/machine", property="btn-" + msg["name"],
                               value=bool(msg.get("pressed")))
                elif self.path == "/power":
                    msg = json.loads(body or b"{}")
                    if "usb_power" in msg:
                        device.cmd("qom-set", path="/machine", property="usb-power",
                                   value=bool(msg["usb_power"]))
                    if "battery_mv" in msg:
                        mv = int(msg["battery_mv"])
                        if not 0 <= mv <= 4500:
                            return self._send(400, b"battery_mv must be 0..4500")
                        device.cmd("qom-set", path="/machine", property="battery-mv",
                                   value=mv)
                elif self.path == "/power-on":
                    threading.Thread(target=device.start, daemon=True).start()
                elif self.path == "/console/input":
                    device.send_console(body)
                elif self.path == "/qmp":
                    msg = json.loads(body or b"{}")
                    try:
                        result = {"return": device.cmd(msg["execute"],
                                                       **msg.get("arguments", {}))}
                    except RuntimeError as e:
                        result = {"error": {"desc": str(e)}}
                    return self._send(200, json.dumps(result).encode(), "application/json")
                else:
                    return self._send(404)
            except (ValueError, KeyError, RuntimeError, OSError) as e:
                return self._send(400, str(e).encode())
            self._send(200, b"ok")

    return Handler


def wait_for(path, proc, timeout=10):
    deadline = time.monotonic() + timeout
    while not path.exists():
        if proc.poll() is not None or time.monotonic() > deadline:
            raise RuntimeError(f"QEMU did not create {path}")
        time.sleep(0.05)


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--flash", required=True, help="64 MiB working flash image (written)")
    ap.add_argument("--port", type=int, default=int(os.environ.get("UI_PORT", 8077)))
    ap.add_argument("--bind", default="127.0.0.1")
    args, extra = ap.parse_known_args()
    if extra[:1] == ["--"]:
        extra = extra[1:]

    hub = Hub()
    device = Device(args.flash, extra, hub)

    def stop(*_):
        device.stop()
        os._exit(0)

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGHUP, stop)
    try:
        device.start()
    except RuntimeError as e:
        sys.exit(str(e))
    for target in (poll_screen, poll_state):
        threading.Thread(target=target, args=(device, hub), daemon=True).start()
    fwd = next((a for a in extra if "hostfwd=tcp:" in a), "")
    port = fwd.split("hostfwd=tcp:")[1].split("-")[0].split(":")[-1] if fwd else ""
    web_url = f"http://127.0.0.1:{port}" if port else ""
    server = ThreadingHTTPServer((args.bind, args.port), make_handler(device, hub, web_url))
    server.daemon_threads = True
    print(f"BLikachu Pocket UI: http://{args.bind}:{args.port}", file=sys.stderr, flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        stop()


if __name__ == "__main__":
    main()
