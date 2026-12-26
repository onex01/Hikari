#!/usr/bin/env python3
"""Private LAN transcoder for Hikari. Run with Python 3, FFmpeg and OpenSSL."""

import argparse
import hmac
import ipaddress
import os
from pathlib import Path
import re
import secrets
import shutil
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlsplit


LAN = tuple(ipaddress.ip_network(block) for block in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))
LIBRIA_CDN = re.compile(r"cache(?:-cloud[0-9]+)?\.libria\.fun\Z")
JOB_PATH = re.compile(r"/jobs/([0-9a-f]{32})/(index\.m3u8|segment[0-9]{5}\.ts)\Z")
MAX_BYTES = 256 * 1024 * 1024
JOB_TIMEOUT = 570
VERSION = (Path(__file__).with_name("VERSION") if getattr(sys, "frozen", False) else
           Path(__file__).resolve().parent.parent / "VERSION")


def valid_source(source):
    if not source or len(source) >= 512 or any(not 33 <= ord(c) <= 126 or c in "\"'<>\\#" for c in source):
        return False
    try:
        url = urlsplit(source)
        return (url.scheme == "https" and LIBRIA_CDN.fullmatch(url.netloc) is not None
                and url.path.endswith((".mp4", ".m3u8")))
    except ValueError:
        return False


class Hub:
    def __init__(self, directory, key, encode):
        self.directory = directory
        self.key = key
        self.encode = encode
        self.lock = threading.Lock()
        self.jobs = {}
        self.active = None
        self.stopping = threading.Event()
        self.worker = None

    def submit(self, source):
        if not valid_source(source):
            return 400, None
        with self.lock:
            # Keep a completed job for seeks and repeated viewing. Evict it before
            # accepting a different title so temporary disk usage stays bounded.
            for identity, job in self.jobs.items():
                if job[0] == source and job[1] in ("pending", "ready"):
                    return 200, identity
            if self.active:
                return 429, None
            for identity in self.jobs:
                shutil.rmtree(self.directory / identity, ignore_errors=True)
            self.jobs.clear()
            identity = secrets.token_hex(16)
            (self.directory / identity).mkdir()
            self.jobs[identity] = [source, "pending"]
            self.active = identity
            self.worker = threading.Thread(target=self.transcode, args=(identity, source))
            self.worker.start()
            return 200, identity

    def transcode(self, identity, source):
        directory = self.directory / identity
        args = ["-nostdin", "-hide_banner", "-loglevel", "quiet",
                "-protocol_whitelist", "https,tls,tcp", "-tls_verify", "1", "-rw_timeout", "10000000",
                "-f", "hls" if urlsplit(source).path.endswith(".m3u8") else "mov",
                "-i", source, "-map", "0:v:0", "-map", "0:a:0?", "-map_metadata", "-1", "-sn", "-dn",
                "-vf", "scale=480:272:force_original_aspect_ratio=decrease:force_divisible_by=2,setsar=1,fps=24000/1001",
                "-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p", "-profile:v", "baseline",
                "-level:v", "3.0", "-refs", "3", "-bf", "0", "-g", "48", "-sc_threshold", "0",
                "-b:v", "450k", "-maxrate", "600k", "-bufsize", "1200k",
                "-c:a", "aac", "-profile:a", "aac_low", "-ac", "2", "-ar", "44100", "-b:a", "96k",
                "-f", "hls", "-hls_time", "2", "-hls_playlist_type", "vod", "-hls_segment_type", "mpegts",
                "-hls_segment_filename", str(directory / "segment%05d.ts"), str(directory / "index.m3u8")]
        ready = False
        try:
            deadline = time.monotonic() + JOB_TIMEOUT

            def should_stop():
                return (self.stopping.wait(0.25) or time.monotonic() >= deadline
                        or sum(path.stat().st_size for path in directory.iterdir()) >= MAX_BYTES)

            encoded = self.encode(args, should_stop)
            playlist = directory / "index.m3u8"
            ready = (encoded and playlist.is_file() and playlist.stat().st_size <= 128 * 1024
                     and sum(path.stat().st_size for path in directory.iterdir()) <= MAX_BYTES)
        except OSError:
            pass
        finally:
            if not ready:
                shutil.rmtree(directory, ignore_errors=True)
            with self.lock:
                self.jobs[identity][1] = "ready" if ready else "failed"
                self.active = None
            print("Home hub: episode ready" if ready else "Home hub: FFmpeg failed or job exceeded its limit", flush=True)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_args):
        pass  # Paths are playback capabilities; request bodies can contain signed URLs.

    def reply(self, status, data=b"", kind="text/plain"):
        self.send_response(status)
        if self.close_connection:
            self.send_header("Connection", "close")
        self.send_header("Content-Type", kind)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        if data:
            self.wfile.write(data)

    def do_POST(self):
        self.close_connection = True  # A rejected request may still have an unread body.
        hub = self.server.hub
        if self.path != "/jobs":
            return self.reply(404)
        auth = self.headers.get("Authorization", "").encode("latin-1")
        if not hmac.compare_digest(auth, b"Bearer " + hub.key):
            return self.reply(401)
        length = self.headers.get("Content-Length", "")
        if not re.fullmatch(r"[0-9]{1,3}", length) or not 1 <= int(length) < 512:
            return self.reply(400)
        contents = self.rfile.read(int(length))
        if len(contents) != int(length) or not contents.isascii():
            return self.reply(400)
        status, identity = hub.submit(contents.decode("ascii"))
        self.reply(status, f"/jobs/{identity}/index.m3u8".encode() if identity else b"")

    def do_GET(self):
        match = JOB_PATH.fullmatch(self.path)
        if not match:
            return self.reply(404)
        identity, name = match.groups()
        hub = self.server.hub
        with hub.lock:
            job = hub.jobs.get(identity)
            state = job[1] if job else "missing"
            file = None
            if state == "ready":
                try:
                    file = (hub.directory / identity / name).open("rb")
                except FileNotFoundError:
                    pass
        if not file:
            return self.reply({"pending": 503, "failed": 502}.get(state, 404))
        with file:
            size = os.fstat(file.fileno()).st_size
            start = 0
            byte_range = self.headers.get("Range")
            if byte_range is not None:
                match = re.fullmatch(r"bytes=([0-9]{1,10})-", byte_range)
                if not match or int(match[1]) >= size:
                    return self.reply(416)
                start = int(match[1])
                file.seek(start)
            self.send_response(206 if byte_range is not None else 200)
            if byte_range is not None:
                self.send_header("Content-Range", f"bytes {start}-{size - 1}/{size}")
            self.send_header("Content-Type", "application/vnd.apple.mpegurl" if name.endswith(".m3u8") else "video/mp2t")
            self.send_header("Content-Length", str(size - start))
            self.end_headers()
            shutil.copyfileobj(file, self.wfile)


class Server(ThreadingHTTPServer):
    def get_request(self):
        connection, address = super().get_request()
        connection.settimeout(10)
        return connection, address


def prepare_pairing(state, host, issue_certificate):
    if not any(ipaddress.IPv4Address(host) in network for network in LAN):
        raise ValueError("Use a private LAN IPv4 address (RFC 1918).")
    state.mkdir(parents=True, exist_ok=True)
    config = state / "home-hub.txt"
    certificate = state / "home-hub.pem"
    private_key = state / "server-key.pem"
    if not config.exists():
        issue_certificate(host, certificate, private_key)
        config.write_text(f"{host} {secrets.token_hex(32)}\n", encoding="ascii")
    saved_host, key = config.read_text(encoding="ascii").split()
    if saved_host != host:
        raise ValueError("Use the original LAN address or a new state directory for pairing.")
    if not re.fullmatch(r"[0-9a-f]{64}", key):
        raise ValueError("Invalid pairing key in home-hub.txt.")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(certificate, private_key)
    return key.encode("ascii"), context


def serve(state, host, pairing, encode, stop):
    key, context = pairing
    with tempfile.TemporaryDirectory(prefix="jobs-", dir=state) as directory, Server((host, 8443), Handler) as server:
        server.hub = Hub(Path(directory), key, encode)
        server.socket = context.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
        print(f"Home hub listening on https://{host}:8443", flush=True)
        server.timeout = 0.5
        try:
            while not stop():
                server.handle_request()
        except KeyboardInterrupt:
            pass
        finally:
            server.hub.stopping.set()
            if server.hub.worker:
                server.hub.worker.join()


def openssl_certificate(host, certificate, private_key):
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "365",
                    "-subj", f"/CN={host}", "-addext", f"subjectAltName=DNS:{host},IP:{host}",
                    "-keyout", private_key, "-out", certificate], check=True, stderr=subprocess.DEVNULL)


def process_encoder(ffmpeg, ca_file=None):
    def encode(args, should_stop):
        command = [ffmpeg, *args]
        if ca_file:
            command[1:1] = ["-ca_file", ca_file]
        # PyInstaller changes the library search path; external FFmpeg needs the system one.
        env = os.environ.copy()
        if ca_file:
            env["SSL_CERT_FILE"] = ca_file
        if getattr(sys, "frozen", False) and sys.platform.startswith("linux"):
            original = env.pop("LD_LIBRARY_PATH_ORIG", None)
            if original is None:
                env.pop("LD_LIBRARY_PATH", None)
            else:
                env["LD_LIBRARY_PATH"] = original
        with subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                              stderr=subprocess.DEVNULL, env=env,
                              creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
            try:
                while process.poll() is None:
                    if should_stop():
                        return False
                return process.returncode == 0
            finally:
                if process.poll() is None:
                    process.kill()
    return encode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, type=ipaddress.IPv4Address, help="private LAN IPv4 of this PC/phone")
    parser.add_argument("--state", default=Path.home() / ".hikari-hub", type=Path)
    args = parser.parse_args()
    if not shutil.which("ffmpeg") or not shutil.which("openssl"):
        parser.error("FFmpeg and OpenSSL are required")
    os.umask(0o077)
    host = str(args.host)
    try:
        pairing = prepare_pairing(args.state, host, openssl_certificate)
        print(f"Copy home-hub.txt and home-hub.pem from {args.state} to Hikari/config/ on PSP.", flush=True)
        serve(args.state, host, pairing, process_encoder("ffmpeg"), lambda: False)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Home hub: {error}\n")


if __name__ == "__main__":
    main()
