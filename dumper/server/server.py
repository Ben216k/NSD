#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# server.py -- HTTP server that receives NSD dump data over POST
#
# Usage: python server.py [port]

import os
import sys
import threading
import socket
from http.server import ThreadingHTTPServer, BaseHTTPRequestHandler
from urllib.parse import urlparse, parse_qs
from tqdm import tqdm

UPLOAD_DIR = os.path.abspath("./dumps")
os.makedirs(UPLOAD_DIR, exist_ok=True)

_state_lock = threading.Lock()
_open_fds: dict[str, int] = {}
_file_locks: dict[str, threading.Lock] = {}
_progress_bars: dict[str, tqdm] = {}


class QuietThreadingHTTPServer(ThreadingHTTPServer):
    daemon_threads = True


def write_at_offset(filepath: str, fd: int, data: bytes | memoryview, offset: int) -> int:
    """Thread-safe positioned write that works on both Windows and POSIX."""
    if hasattr(os, "pwrite"):
        return os.pwrite(fd, data, offset)

    # Windows fallback: lock per-file so lseek + write is atomic
    lock = _file_locks[filepath]
    with lock:
        os.lseek(fd, offset, os.SEEK_SET)
        return os.write(fd, data)


def get_fd_and_pbar(filepath: str, name: str, total: int | None = None) -> tuple[int, tqdm]:
    with _state_lock:
        fd = _open_fds.get(filepath)
        if fd is None:
            # os.O_BINARY is critical on Windows to prevent CRLF translation
            flags = os.O_CREAT | os.O_RDWR | getattr(os, "O_BINARY", 0)
            fd = os.open(filepath, flags, 0o644)
            _open_fds[filepath] = fd
            _file_locks[filepath] = threading.Lock()
            tqdm.write(f"[+] Streaming to: {filepath}")

        pbar = _progress_bars.get(name)
        if pbar is None:
            pbar = tqdm(
                total=total,
                desc=name,
                unit="B",
                unit_scale=True,
                unit_divisor=1024,
                dynamic_ncols=True,
                mininterval=0.25,
            )
            _progress_bars[name] = pbar
        elif total is not None and pbar.total != total:
            pbar.total = total
            pbar.refresh()

        return fd, pbar


def close_file_state(filepath: str, name: str) -> bool:
    with _state_lock:
        fd = _open_fds.pop(filepath, None)
        _file_locks.pop(filepath, None)
        pbar = _progress_bars.pop(name, None)

    was_open = False
    if fd is not None:
        os.fsync(fd)
        os.close(fd)
        was_open = True
    if pbar is not None:
        pbar.close()
        was_open = True
    return was_open


class DumpHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def setup(self):
        super().setup()
        self.request.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.request.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024)

    def _send_text(self, status: int, text: str):
        body = text.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _drain_body(self):
        raw_len = self.headers.get("Content-Length")
        if raw_len is None:
            return
        try:
            content_length = int(raw_len)
        except ValueError:
            return
        if content_length > 0:
            try:
                self.rfile.read(content_length)
            except OSError:
                self.close_connection = True

    def _finalize_dump(self, name: str, expected_size: int | None):
        filepath = os.path.join(UPLOAD_DIR, name)
        was_open = close_file_state(filepath, name)

        if not was_open and not os.path.isfile(filepath):
            self.send_error(404, f"No dump found for {name}")
            return

        actual_size = os.path.getsize(filepath)
        if expected_size is not None and actual_size != expected_size:
            tqdm.write(f"[!] Size mismatch for {name}: expected {expected_size:,}, got {actual_size:,}")
            self.send_error(409, f"Size mismatch: expected {expected_size}, got {actual_size}")
            return

        tqdm.write(f"[✓] Finished: {filepath} ({actual_size:,} bytes)")
        self._send_text(200, "FINISHED\n")

    def do_POST(self):
        parsed = urlparse(self.path)
        params = parse_qs(parsed.query)

        # Explicit finish endpoint: POST /finish?name=<filename>[&size=<bytes>]
        if parsed.path == "/finish":
            self._drain_body()
            try:
                name = os.path.basename(params["name"][0])
                expected_size = int(params["size"][0]) if "size" in params else None
            except (KeyError, ValueError, IndexError):
                self.send_error(400, "Missing or invalid name/size")
                return
            self._finalize_dump(name, expected_size)
            return

        # Data chunk endpoint: POST /?offset=N&size=M&name=<filename>
        if parsed.path != "/":
            self._drain_body()
            self.send_error(404, "Not found")
            return

        try:
            offset = int(params["offset"][0])
            size = int(params["size"][0])
            name = os.path.basename(params["name"][0])
            total = int(params["total"][0]) if "total" in params else None
        except (KeyError, ValueError, IndexError):
            self._drain_body()
            self.send_error(400, "Missing or invalid offset, size, or name")
            return

        raw_len = self.headers.get("Content-Length")
        if raw_len is None:
            self.send_error(411, "Content-Length required")
            return
        try:
            content_length = int(raw_len)
        except ValueError:
            self.send_error(400, "Invalid Content-Length")
            return
        if content_length != size:
            self._drain_body()
            self.send_error(400, f"Content-Length ({content_length}) != size ({size})")
            return

        if size == 0:
            self._drain_body()
            self._finalize_dump(name, offset if offset > 0 else None)
            return

        filepath = os.path.join(UPLOAD_DIR, name)
        fd, pbar = get_fd_and_pbar(filepath, name, total)

        buf = bytearray(1024 * 1024)
        view = memoryview(buf)
        remaining = size
        curr_offset = offset

        try:
            while remaining > 0:
                target = view[: min(len(buf), remaining)]
                nread = self.rfile.readinto(target)
                if not nread:
                    raise ConnectionError("Unexpected EOF from client")

                chunk = target[:nread]
                written = 0
                while written < nread:
                    w = write_at_offset(filepath, fd, chunk[written:], curr_offset + written)
                    if w <= 0:
                        raise IOError("Short/failed write")
                    written += w

                curr_offset += written
                remaining -= written
                with _state_lock:
                    pbar.update(written)
        except (ConnectionAbortedError, ConnectionResetError, BrokenPipeError) as e:
            tqdm.write(f"[!] Client disconnected while writing {name} at offset {curr_offset}: {e}")
            self.close_connection = True
            return
        except Exception as e:
            tqdm.write(f"[!] Error writing {name} at offset {curr_offset}: {e}")
            try:
                self.send_error(500, str(e))
            except OSError:
                self.close_connection = True
            return

        try:
            self._send_text(200, "OK\n")
        except OSError:
            self.close_connection = True

    def do_HEAD(self):
        parsed = urlparse(self.path)
        if parsed.path == "/progress":
            params = parse_qs(parsed.query)
            name = os.path.basename(params.get("name", [""])[0])
            filepath = os.path.join(UPLOAD_DIR, name)
            if os.path.isfile(filepath):
                file_size = os.path.getsize(filepath)
                self.send_response(200)
                self.send_header("Content-Length", str(file_size))
                self.end_headers()
            else:
                self.send_error(404, "Not found")
            return
        self.send_error(404, "Not found")

    def do_GET(self):
        parsed = urlparse(self.path)

        if parsed.path == "/ping":
            self._send_text(200, "PONG\n")
            return

        if not parsed.path.startswith("/files/"):
            self.send_error(404, "Not found")
            return

        name = os.path.basename(parsed.path[len("/files/") :])
        filepath = os.path.join(UPLOAD_DIR, name)
        close_file_state(filepath, name)

        if not os.path.isfile(filepath):
            self.send_error(404, "File not found")
            return

        file_size = os.path.getsize(filepath)
        self.send_response(200)
        self.send_header("Content-Type", "application/octet-stream")
        self.send_header("Content-Length", str(file_size))
        self.end_headers()

        with open(filepath, "rb") as f:
            os.sendfile(self.wfile.fileno(), f.fileno(), 0, file_size)

    def log_message(self, format, *args):
        pass


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8080
    server = QuietThreadingHTTPServer(("0.0.0.0", port), DumpHandler)
    print(f"Listening on 0.0.0.0:{port} -> saving to {UPLOAD_DIR}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...")
        with _state_lock:
            entries = list(zip(_open_fds.values(), _progress_bars.values()))
            _open_fds.clear()
            _file_locks.clear()
            _progress_bars.clear()
        for fd, pbar in entries:
            pbar.close()
            os.fsync(fd)
            os.close(fd)