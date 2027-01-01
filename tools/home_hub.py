#!/usr/bin/env python3
"""Private LAN transcoder for Hikari. Run with Python 3, FFmpeg and OpenSSL."""

import argparse
import base64
import binascii
import hmac
import ipaddress
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field
from http.client import HTTPException
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlencode, urlsplit
from urllib.error import HTTPError, URLError
from urllib.request import HTTPRedirectHandler, HTTPSHandler, Request, build_opener


LAN = tuple(ipaddress.ip_network(block) for block in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))
LIBRIA_CDN = re.compile(r"cache(?:-cloud[0-9]+)?\.libria\.fun\Z")
KODIK_CDN = re.compile(r"(?:(?:get|cloud)[0-9]*\.(?:kodik-storage|solodcdn)\.com|sky\.solodcdn\.com)\Z")
KODIK_HOSTS = {"kodikplayer.com", "kodik.info", "kodik.biz", "kodik.cc"}
JOB_PATH = re.compile(r"/jobs/([0-9a-f]{32})/(index\.m3u8|segment[0-9]{5}\.ts)\Z")
JOB_CANCEL = re.compile(r"/jobs/([0-9a-f]{32})/cancel\Z")
VIEWER_ID = re.compile(r"[0-9a-f]{32}\Z")
MAX_BYTES = 256 * 1024 * 1024
JOB_TIMEOUT = 570
KODIK_RESOLVE_TIMEOUT = 45
KODIK_REQUEST_TIMEOUT = 5
KODIK_START_TIMEOUT = 15
KODIK_REQUEST_SLOTS = threading.BoundedSemaphore(8)
VERSION = (Path(__file__).with_name("VERSION") if getattr(sys, "frozen", False) else
           Path(__file__).resolve().parent.parent / "VERSION")


def valid_source(source):
    if not source or len(source) >= 512 or any(not 33 <= ord(c) <= 126 or c in "\"'<>\\#" for c in source):
        return False
    try:
        url = urlsplit(source)
        return url.scheme == "https" and (
            ((LIBRIA_CDN.fullmatch(url.netloc) or KODIK_CDN.fullmatch(url.netloc))
             and url.path.endswith((".mp4", ".m3u8"))) or
            (url.netloc in KODIK_HOSTS and url.path.startswith(("/seria/", "/video/"))))
    except ValueError:
        return False


def output_size(directory):
    total = 0
    with os.scandir(directory) as entries:
        for entry in entries:
            try:
                total += entry.stat().st_size
            except FileNotFoundError:
                # FFmpeg can rename a temporary segment or playlist during the scan.
                continue
    return total


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


class KodikStopped(Exception):
    pass


class KodikResolver:
    def __init__(self, stopped, deadline):
        self.stopped = stopped
        self.deadline = deadline
        self.attempt = secrets.token_hex(4)
        if getattr(sys, "frozen", False) or hasattr(sys, "getandroidapilevel"):
            import certifi

            context = ssl.create_default_context(cafile=certifi.where())
        else:
            context = ssl.create_default_context()
        self.context = context

    def log(self, stage, host, outcome):
        print(f"Home hub: Kodik [{self.attempt}] {stage} {host}: {outcome}", flush=True)

    def check(self):
        if self.stopped():
            raise KodikStopped("cancelled")
        if time.monotonic() >= self.deadline:
            raise KodikStopped("startup time limit exceeded")

    def text(self, host, path, limit, stage, headers=None):
        self.check()
        if not KODIK_REQUEST_SLOTS.acquire(blocking=False):
            self.log(stage, host, "request limit reached")
            return None
        done = threading.Event()
        abandoned = threading.Event()
        data, outcome = None, "network error"
        deadline = min(self.deadline, time.monotonic() + KODIK_REQUEST_TIMEOUT)

        def fetch():
            nonlocal data, outcome
            try:
                opener = build_opener(NoRedirect(), HTTPSHandler(context=self.context))
                request = Request(f"https://{host}{path}", headers={"User-Agent": "Hikari Home Hub", **(headers or {})})
                with opener.open(request, timeout=KODIK_REQUEST_TIMEOUT) as response:
                    chunks = bytearray()
                    while len(chunks) <= limit and not abandoned.is_set():
                        chunk = response.read1(min(64 * 1024, limit + 1 - len(chunks)))
                        if not chunk:
                            if response.length:
                                raise HTTPException("truncated response")
                            break
                        chunks.extend(chunk)
                    if len(chunks) <= limit:
                        data, outcome = chunks, f"HTTP {response.status}"
                    else:
                        outcome = "response exceeded size limit"
            except HTTPError as error:
                error.close()
                outcome = f"HTTP {error.code}"
            except URLError as error:
                if isinstance(error.reason, socket.gaierror):
                    outcome = "DNS resolution failed"
                elif isinstance(error.reason, ssl.SSLError):
                    outcome = "TLS error"
                elif isinstance(error.reason, TimeoutError):
                    outcome = "timeout"
                elif isinstance(error.reason, ConnectionError):
                    outcome = "connection failed"
            except socket.gaierror:
                outcome = "DNS resolution failed"
            except (HTTPException, OSError, ValueError) as error:
                outcome = type(error).__name__
            finally:
                KODIK_REQUEST_SLOTS.release()
                done.set()

        # DNS and response headers can block outside the socket timeout. Bound
        # the caller's wait and also the number of requests still unwinding.
        try:
            threading.Thread(target=fetch, daemon=True).start()
        except RuntimeError:
            KODIK_REQUEST_SLOTS.release()
            self.log(stage, host, "could not start request")
            return None
        try:
            while True:
                self.check()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    self.log(stage, host, "timeout")
                    return None
                if done.wait(min(remaining, 0.1)):
                    self.check()
                    self.log(stage, host, outcome)
                    return data.decode("utf-8", errors="replace") if data is not None else None
        except KodikStopped as error:
            self.log(stage, host, str(error))
            raise
        finally:
            abandoned.set()

    def candidates(self, source):
        if not valid_source(source):
            return
        url = urlsplit(source)
        if url.netloc not in KODIK_HOSTS:
            return
        path = url.path + ("?" + url.query if url.query else "")
        # Anixart's embed URL already carries the standard endpoint fields.
        # A provider's HTML failure need not make its JSON endpoint unavailable.
        metadata = re.fullmatch(r"/(seria|video)/([0-9]{1,128})/([0-9a-fA-F]{1,128})/(?:[0-9]{3,4}p)?", url.path)
        url_fields = dict(zip(("type", "id", "hash"), metadata.groups())) if metadata else {}
        official = "kodikplayer.com"
        hosts = dict.fromkeys((url.netloc, official, "kodik.info", "kodik.biz", "kodik.cc"))
        seen = set()
        for host in hosts:
            page = self.text(host, path, 256 * 1024, "player page")
            fields = url_fields
            endpoint = "/ftor"
            if page is not None:
                matches = re.findall(r"\b\w+\.(hash|id|type)\s*=\s*(['\"])([A-Za-z0-9_-]{1,128})\2\s*;", page)
                html_fields = {name: value for name, _, value in matches}
                if html_fields.keys() == {"hash", "id", "type"}:
                    fields = html_fields
                endpoint = self.endpoint(host, page)
                if endpoint is None:
                    continue
            if not fields:
                if page is not None:
                    self.log("player page", host, "embed metadata not found")
                continue
            query = "?" + urlencode(fields)
            # Embed mirrors do not always serve the video-links endpoint themselves.
            for api_host in dict.fromkeys((host, official)):
                body = self.text(api_host, endpoint + query, 128 * 1024, "video links",
                                 headers={"Accept": "application/json", "Referer": source})
                if body is None:
                    continue
                try:
                    payload = json.loads(body)
                except (ValueError, RecursionError):
                    self.log("video links", api_host, "invalid JSON")
                    continue
                links = payload.get("links") if isinstance(payload, dict) else None
                candidates = list(kodik_media_links(links)) if isinstance(links, dict) else []
                if not candidates:
                    self.log("video links", api_host, "no supported CDN link")
                for candidate in candidates:
                    if candidate not in seen:
                        seen.add(candidate)
                        yield candidate

    def endpoint(self, host, page):
        script = re.search(r'''src\s*=\s*(['"])(/assets/js/app\.player_single\.[A-Za-z0-9_.-]+\.js)\1''', page)
        endpoint = "/ftor"
        if script:
            script_text = self.text(host, script[2], 512 * 1024, "player script")
            if script_text is None:
                return endpoint  # Older embeds can still use the standard endpoint.
            encoded = re.search(r'''url\s*:\s*atob\(['"]([A-Za-z0-9+/=]{1,128})['"]\)''', script_text)
            if encoded:
                try:
                    endpoint = base64.b64decode(encoded[1], validate=True).decode("ascii")
                except (binascii.Error, UnicodeError):
                    self.log("player script", host, "invalid endpoint metadata")
                    return None
        if not re.fullmatch(r"/[A-Za-z0-9_-]{1,48}", endpoint):
            self.log("player script", host, "invalid endpoint")
            return None
        return endpoint


def kodik_media_links(links):
    alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"
    shift = str.maketrans(alphabet, "STUVWXYZABCDEFGHIJKLMNOPQRstuvwxyzabcdefghijklmnopqr")
    for quality in ("360", "480", "240", "720", "1080"):
        items = links.get(quality)
        if not isinstance(items, list):
            continue
        for item in items:
            candidate = item.get("src") if isinstance(item, dict) else None
            if not isinstance(candidate, str) or len(candidate) > 1024:
                continue
            if not candidate.startswith(("//", "https://")):
                try:
                    encoded = candidate.translate(shift)
                    candidate = base64.b64decode(encoded + "=" * (-len(encoded) % 4), validate=True).decode("ascii")
                except (binascii.Error, UnicodeError):
                    continue
            if candidate.startswith("//"):
                candidate = "https:" + candidate
            if valid_source(candidate) and KODIK_CDN.fullmatch(urlsplit(candidate).netloc):
                yield candidate


@dataclass
class Job:
    source: str
    state: str = "queued"
    viewers: set = field(default_factory=set)
    cancelled: threading.Event = field(default_factory=threading.Event)
    accessed: float = field(default_factory=time.monotonic)
    published: bool = False
    submitted: float = field(default_factory=time.monotonic)
    playlist_opened: bool = False


class Hub:
    def __init__(self, directory, key, encode, mode="closed", pairing=None, workers=2):
        self.directory = directory
        self.key = key
        self.encode = encode
        self.mode = mode
        self.pairing = pairing
        self.lock = threading.Lock()
        self.slots = threading.Condition(self.lock)
        self.retiring = set()
        self.jobs = {}
        self.workers = {}
        self.worker_limit = workers
        self.stopping = threading.Event()

    def start_queued(self):
        if self.stopping.is_set():
            return
        for identity, job in self.jobs.items():
            if len(self.workers) >= self.worker_limit:
                break
            if job.state == "queued":
                job.state = "pending"
                worker = threading.Thread(target=self.transcode, args=(identity, job))
                self.workers[identity] = worker
                try:
                    worker.start()
                except RuntimeError:
                    # Never leave a non-started thread for shutdown to join.
                    del self.workers[identity]
                    job.state = "failed"
                    print("Home hub: could not start encoder thread", flush=True)

    def allowed(self, address, authorization):
        if self.mode == "home":
            return any(ipaddress.ip_address(address) in network for network in LAN)
        if self.mode == "open":
            return True
        return hmac.compare_digest(authorization, b"Bearer " + self.key)

    def redeem(self, code):
        with self.lock:
            if self.mode != "closed" or not self.pairing:
                return 404, b""
            expected, expires, tries = self.pairing
            if time.monotonic() >= expires or not tries:
                return 410, b""
            if not hmac.compare_digest(code, expected):
                self.pairing = expected, expires, tries - 1
                return 403, b""
            self.pairing = None
            return 200, self.key

    def _detach_locked(self, identity):
        # Caller holds the lock. Stop publishing before releasing it, but keep
        # the directory charged against the limit until removal finishes.
        del self.jobs[identity]
        self.retiring.add(identity)

    def _discard(self, identity):
        try:
            shutil.rmtree(self.directory / identity, ignore_errors=True)
        finally:
            with self.slots:
                self.retiring.remove(identity)
                self.slots.notify_all()

    def shutdown(self):
        with self.slots:
            self.stopping.set()
            self.slots.notify_all()
            active = list(self.workers.values())
        for worker in active:
            worker.join()
        # HTTP threads and cancelled encoders may still own a detached path.
        with self.slots:
            self.slots.wait_for(lambda: not self.retiring)

    def submit(self, source, viewer=None):
        if not valid_source(source):
            return 400, None
        while True:
            with self.slots:
                if self.stopping.is_set():
                    return 503, None
                for identity, job in self.jobs.items():
                    if job.source == source and not job.cancelled.is_set() and job.state != "failed":
                        if len(job.viewers) >= 128 and viewer not in job.viewers:
                            return 429, None
                        job.viewers.add(viewer)
                        job.accessed = time.monotonic()
                        return 200, identity
                if sum(job.state == "queued" for job in self.jobs.values()) >= 2 * self.worker_limit:
                    return 429, None
                if len(self.jobs) + len(self.retiring) < 6 * self.worker_limit:
                    identity = secrets.token_hex(16)
                    (self.directory / identity).mkdir()
                    self.jobs[identity] = Job(source, viewers={viewer})
                    self.start_queued()
                    return 200, identity
                if self.retiring:
                    # Another request may be freeing a slot for this very source.
                    self.slots.wait()
                    continue
                now = time.monotonic()
                candidates = [(key, job) for key, job in self.jobs.items()
                              if job.state == "failed" or (job.state == "ready" and
                                  (not job.viewers or now - job.accessed > 180))]
                if not candidates:
                    return 429, None
                oldest = min(candidates, key=lambda item: item[1].accessed)[0]
                self._detach_locked(oldest)
            self._discard(oldest)
            # Recheck shutdown, sharing and queue capacity after releasing the lock.

    def cancel(self, identity, viewer):
        with self.lock:
            if self.stopping.is_set():
                return 503
            job = self.jobs.get(identity)
            if not job or viewer not in job.viewers:
                return 404
            job.viewers.remove(viewer)
            if job.viewers or job.state not in ("queued", "pending"):
                return 200
            job.cancelled.set()
            if job.state == "pending":
                return 200  # The encoder still owns its files.
            self._detach_locked(identity)
        self._discard(identity)
        return 200

    def transcode(self, identity, job):
        directory = self.directory / identity
        ready = False
        try:
            if not job.cancelled.is_set() and not self.stopping.is_set():
                host = urlsplit(job.source).netloc
                print(f"Home hub: {host} starting after {time.monotonic() - job.submitted:.3f}s in queue", flush=True)
                if host in KODIK_HOSTS:
                    ready = self.transcode_kodik(directory, job)
                else:
                    with self.lock:
                        job.published = True
                    ready = self.transcode_media(directory, job.source, job.cancelled)
        except OSError as error:
            print(f"Home hub: could not run the encoder or access its output ({type(error).__name__})", flush=True)
        finally:
            with self.lock:
                job.state = "ready" if ready else "failed"
                job.accessed = time.monotonic()
                del self.workers[identity]
                cancelled = job.cancelled.is_set()
                if cancelled:
                    self._detach_locked(identity)
                self.start_queued()
            if cancelled:
                self._discard(identity)
            elif ready:
                print("Home hub: episode ready", flush=True)
            elif not self.stopping.is_set():
                print(f"Home hub: {urlsplit(job.source).netloc} failed after {job.accessed - job.submitted:.3f}s", flush=True)

    def transcode_kodik(self, directory, job):
        started = time.monotonic()
        resolver = KodikResolver(lambda: job.cancelled.is_set() or self.stopping.is_set(),
                                 started + KODIK_RESOLVE_TIMEOUT)
        origin = urlsplit(job.source).netloc
        try:
            for media in resolver.candidates(job.source):
                resolver.check()
                host = urlsplit(media).netloc
                resolver.log("CDN", host, "opening stream")
                start_deadline = min(resolver.deadline, time.monotonic() + KODIK_START_TIMEOUT)

                def allow_start():
                    if job.published:
                        return True
                    if time.monotonic() >= start_deadline:
                        resolver.log("CDN", host, "stream startup timed out")
                        return False
                    if all((directory / name).is_file()
                           for name in ("index.m3u8", "segment00000.ts", "segment00001.ts")):
                        with self.lock:
                            if job.cancelled.is_set() or self.stopping.is_set():
                                return False
                            job.published = True
                        resolver.log("CDN", host, "stream published")
                    return True

                encoded = self.transcode_media(directory, media, job.cancelled, started + JOB_TIMEOUT, allow_start)
                if not job.published:
                    resolver.check()
                    encoded = encoded and time.monotonic() < start_deadline
                if encoded and (directory / "segment00000.ts").is_file():
                    resolver.log("CDN", host, "stream ready")
                    return True
                if job.published:
                    resolver.log("CDN", host, "stream ended after publication")
                    return False
                resolver.log("CDN", host, "could not start stream")
                # Pending output was never served. Do not mix files from two inputs.
                shutil.rmtree(directory)
                directory.mkdir()
        except KodikStopped as error:
            resolver.log("startup", origin, str(error))
            return False
        resolver.log("startup", origin, "no playable stream")
        return False

    def transcode_media(self, directory, source, cancelled, deadline=None, allow_start=None):
        args = ["-nostdin", "-nostats", "-hide_banner", "-loglevel", "info",
                "-protocol_whitelist", "https,tls,tcp", "-tls_verify", "1", "-rw_timeout", "10000000",
                "-f", "hls" if urlsplit(source).path.endswith(".m3u8") else "mov",
                "-i", source, "-map", "0:v:0", "-map", "0:a:0?", "-map_metadata", "-1", "-sn", "-dn",
                "-vf", "scale=trunc(min(480\\,272*dar)/2)*2:trunc(min(272\\,480/dar)/2)*2,setsar=1,fps=24000/1001",
                "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p", "-profile:v", "baseline",
                "-level:v", "3.0", "-refs", "3", "-bf", "0", "-g", "24", "-sc_threshold", "0", "-threads", "2",
                "-b:v", "450k", "-maxrate", "600k", "-bufsize", "1200k",
                "-c:a", "aac", "-profile:a", "aac_low", "-ac", "2", "-ar", "44100", "-b:a", "96k",
                # PSP consumes PES packets in wire order. Flush each AAC frame
                # instead of buffering several video frames' worth of audio.
                "-muxdelay", "0", "-f", "hls", "-hls_time", "1", "-hls_playlist_type", "event", "-hls_flags", "temp_file",
                "-hls_segment_type", "mpegts",
                "-hls_segment_filename", str(directory / "segment%05d.ts"), str(directory / "index.m3u8")]
        if deadline is None:
            deadline = time.monotonic() + JOB_TIMEOUT

        def should_stop():
            nonlocal next_size_check
            if cancelled.wait(0.25) or self.stopping.is_set():
                return True
            now = time.monotonic()
            if now >= deadline:
                print("Home hub: conversion exceeded the time limit", flush=True)
                return True
            # FFmpeg is polled every 250 ms, but rescanning every segment on
            # each poll gets increasingly expensive for event playlists. Keep
            # cancellation and deadline checks immediate while sampling the
            # directory at a bounded rate. The exact size is checked again
            # after a successful encoder exit below.
            if now >= next_size_check:
                next_size_check = now + 1.0
                if output_size(directory) >= MAX_BYTES:
                    print("Home hub: conversion exceeded the disk limit", flush=True)
                    return True
            return allow_start is not None and not allow_start()

        next_size_check = 0.0
        encoded = self.encode(args, should_stop)
        playlist = directory / "index.m3u8"
        if not encoded:
            return False
        if (not playlist.is_file() or playlist.stat().st_size > 128 * 1024
                or output_size(directory) > MAX_BYTES):
            print("Home hub: encoder output is missing or exceeded its size limit", flush=True)
            return False
        return True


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
        auth = self.headers.get("Authorization", "").encode("latin-1")
        if self.path == "/check":
            if self.headers.get("Content-Length", "0") != "0":
                return self.reply(400)
            if not hub.allowed(self.client_address[0], auth):
                return self.reply(401)
            return self.reply(200, b"hikari-hub")
        if self.path == "/pair":
            if self.headers.get("Content-Length", "") != "8":
                return self.reply(400)
            code = self.rfile.read(8)
            if len(code) != 8 or not code.isdigit():
                return self.reply(400)
            return self.reply(*hub.redeem(code))
        viewer = self.headers.get("X-Hikari-Viewer")
        cancel = JOB_CANCEL.fullmatch(self.path)
        if viewer is not None and not VIEWER_ID.fullmatch(viewer):
            return self.reply(400)
        if cancel:
            if not hub.allowed(self.client_address[0], auth):
                return self.reply(401)
            if viewer is None or self.headers.get("Content-Length", "0") != "0":
                return self.reply(400)
            return self.reply(hub.cancel(cancel[1], viewer))
        if self.path != "/jobs":
            return self.reply(404)
        if not hub.allowed(self.client_address[0], auth):
            return self.reply(401)
        length = self.headers.get("Content-Length", "")
        if not re.fullmatch(r"[0-9]{1,3}", length) or not 1 <= int(length) < 512:
            return self.reply(400)
        contents = self.rfile.read(int(length))
        if len(contents) != int(length) or not contents.isascii():
            return self.reply(400)
        status, identity = hub.submit(contents.decode("ascii"), viewer)
        self.reply(status, f"/jobs/{identity}/index.m3u8".encode() if identity else b"")

    def do_GET(self):
        if self.server.hub.mode == "home" and not self.server.hub.allowed(self.client_address[0], b""):
            return self.reply(403)
        match = JOB_PATH.fullmatch(self.path)
        if not match:
            return self.reply(404)
        identity, name = match.groups()
        hub = self.server.hub
        startup = None
        with hub.lock:
            job = hub.jobs.get(identity)
            state = job.state if job else "missing"
            if job:
                job.accessed = time.monotonic()
            file = None
            directory = hub.directory / identity
            if state == "ready" or (state == "pending" and job.published
                                    and self.headers.get("X-Hikari-Progressive") == "1"
                                    and (directory / "segment00000.ts").is_file()):
                try:
                    file = (directory / name).open("rb")
                    if name == "index.m3u8" and not job.playlist_opened:
                        job.playlist_opened = True
                        startup = job.accessed - job.submitted
                except FileNotFoundError:
                    pass
        if not file:
            return self.reply({"queued": 503, "pending": 503, "failed": 502}.get(state, 404))
        with file:
            if startup is not None:
                print(f"Home hub: {urlsplit(job.source).netloc} first playlist opened after {startup:.3f}s", flush=True)
            size = os.fstat(file.fileno()).st_size
            start = 0
            byte_range = self.headers.get("Range")
            if name == "index.m3u8" and byte_range is None and self.headers.get("X-Hikari-Progressive") == "1":
                # This is a bounded numeric sidecar written from FFmpeg's input
                # metadata. Never pass upstream log text or URLs to the client.
                try:
                    value = (directory / "duration-ms").read_text(encoding="ascii")
                    if re.fullmatch(r"[0-9]{1,8}", value) and 0 < int(value) <= 86400000:
                        body = file.read(128 * 1024 + 1)
                        tag = f"#EXT-X-HIKARI-DURATION:{value}\n".encode("ascii")
                        if len(body) + len(tag) <= 128 * 1024 and body.startswith(b"#EXTM3U\n"):
                            return self.reply(200, body[:8] + tag + body[8:], "application/vnd.apple.mpegurl")
                        file.seek(0)
                except (OSError, UnicodeError):
                    pass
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
    request_queue_size = 64

    def get_request(self):
        connection, address = super().get_request()
        connection.settimeout(10)
        return connection, address

    def handle_error(self, request, address):
        error = sys.exc_info()[1]
        if isinstance(error, ssl.SSLError):
            print(f"Home hub: TLS from {address[0]} rejected ({error.reason}). Check pairing and PSP clock.", flush=True)
        elif not isinstance(error, (ConnectionError, TimeoutError)):
            print(f"Home hub: request failed ({type(error).__name__}).", flush=True)


def prepare_pairing(state, host, issue_certificate, mode="home", tls_certificate=None, tls_key=None):
    if mode == "home" and not any(ipaddress.IPv4Address(host) in network for network in LAN):
        raise ValueError("Use a private LAN IPv4 address (RFC 1918).")
    if bool(tls_certificate) != bool(tls_key):
        raise ValueError("Provide both --certificate and --private-key.")
    if mode != "home" and not tls_certificate and host != "127.0.0.1":
        raise ValueError("Provide a trusted HTTPS certificate or bind to 127.0.0.1 behind an HTTPS reverse proxy.")
    state.mkdir(parents=True, exist_ok=True)
    config = state / "home-hub.txt"
    certificate = state / "home-hub.pem"
    private_key = state / "server-key.pem"
    if not config.exists():
        config.write_text(f"{host} {secrets.token_hex(32)}\n", encoding="ascii")
    saved_host, key = config.read_text(encoding="ascii").split()
    if saved_host != host:
        raise ValueError("Use the original LAN address or a new state directory for pairing.")
    if not re.fullmatch(r"[0-9a-f]{64}", key):
        raise ValueError("Invalid pairing key in home-hub.txt.")
    if mode == "home" and not tls_certificate and not (certificate.exists() and private_key.exists()):
        issue_certificate(host, certificate, private_key)
    if mode != "home" and not tls_certificate:
        return key.encode("ascii"), None
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(tls_certificate or certificate, tls_key or private_key)
    return key.encode("ascii"), context


def serve(state, host, pairing, encode, stop, mode="home", pin=None, workers=2):
    key, context = pairing
    port = 8443 if mode == "home" else 443 if context else 8080
    with tempfile.TemporaryDirectory(prefix="jobs-", dir=state) as directory, Server((host, port), Handler) as server:
        pairing_code = (pin, time.monotonic() + 300, 5) if pin else None
        server.hub = Hub(Path(directory), key, encode, mode, pairing_code, workers)
        if context:
            server.socket = context.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
        print(f"Hikari hub ({mode}) listening on {host}:{port}", flush=True)
        if pin:
            print(f"PSP pairing code: {pin.decode()} (valid for 5 minutes, one use)", flush=True)
        server.timeout = 0.5
        try:
            while not stop():
                server.handle_request()
        except KeyboardInterrupt:
            pass
        finally:
            server.hub.shutdown()


def openssl_certificate(host, certificate, private_key):
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "365",
                    "-subj", f"/CN={host}", "-addext", f"subjectAltName=DNS:{host},IP:{host}",
                    "-keyout", private_key, "-out", certificate], check=True, stderr=subprocess.DEVNULL)


def record_duration(directory, line):
    if isinstance(line, str):
        line = line.encode("utf-8")
    match = re.match(rb"\s*Duration: ([0-9]{2}):([0-9]{2}):([0-9]{2})\.([0-9]{2}),", line)
    if match:
        hour, minute, second, fraction = map(int, match.groups())
        total = ((hour * 60 + minute) * 60 + second) * 1000 + fraction * 10
        if minute < 60 and second < 60 and 0 < total <= 86400000:
            try:
                (directory / "duration-ms").write_text(str(total), encoding="ascii")
            except OSError:
                pass


def read_encoder_errors(stderr, reasons, directory=None):
    # Only report fixed categories: FFmpeg errors can include signed URLs.
    patterns = {
        "upstream HTTP error": rb"\b(?:http error|server returned)\s+([1-5][0-9]{2})\b",
        "upstream TLS error": rb"certificate|tls handshake|ssl error|error in the pull function|tls connection was non-properly terminated|\[(?:tls|https)\b[^\r\n]*(?:end of file|eof)",
        "upstream timeout": rb"timed? out|timeout error",
        "upstream DNS error": rb"resolve hostname|name or service not known|failure in name resolution",
        "upstream connection error": rb"connection reset|connection refused|network is unreachable",
        "stream read error": rb"error (?:reading|when loading)|invalid data|input/output error|(?:premature|unexpected) end of file|(?:error|failed)[^\r\n]{0,256}end of file|^\s*end of file\s*$",
        "encoder setup error": rb"unknown encoder|error initializing|unrecognized option|matches no streams|error setting (?:option|value)|unable to parse option value",
        "input open error": rb"error opening input",
        "invalid argument": rb"\binvalid argument\b",
        "protocol restriction": rb"protocol [^\r\n]{0,256}(?:not on whitelist|not in whitelist)|protocol not found",
        "segment extension rejected": rb"not in allowed_segment_extensions|detected format [^\r\n]{0,256}mismatches allowed extensions",
        "encoder interrupted": rb"\bimmediate exit (?:was )?requested\b",
    }
    for line in iter(lambda: stderr.readline(4096), b""):
        if directory is not None:
            record_duration(directory, line)
        line = line.lower()
        for reason, pattern in patterns.items():
            match = re.search(pattern, line)
            if match and reason not in reasons:
                reasons[reason] = f"{reason} ({match[1].decode('ascii')})" if match.lastindex else reason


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
                               stderr=subprocess.PIPE, env=env,
                               creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0)) as process:
            reasons = {}
            reader = threading.Thread(target=read_encoder_errors, args=(process.stderr, reasons, Path(args[-1]).parent))
            reader.start()
            try:
                while process.poll() is None:
                    if should_stop():
                        return False
                reader.join()
                if process.returncode:
                    detail = ", ".join(reasons.values()) or "unclassified error"
                    print(f"Home hub: FFmpeg failed (exit {process.returncode}): {detail}", flush=True)
                return process.returncode == 0
            finally:
                if process.poll() is None:
                    process.kill()
                reader.join()
    return encode


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", required=True, type=ipaddress.IPv4Address, help="IPv4 address to bind")
    parser.add_argument("--state", default=Path.home() / ".hikari-hub", type=Path)
    args = hub_options(parser).parse_args()
    if not shutil.which("ffmpeg") or not shutil.which("openssl"):
        parser.error("FFmpeg and OpenSSL are required")
    os.umask(0o077)
    host = str(args.host)
    try:
        pairing = prepare_pairing(args.state, host, openssl_certificate, args.mode, args.certificate, args.private_key)
        serve(args.state, host, pairing, process_encoder("ffmpeg"), lambda: False, args.mode, pairing_code(args), args.workers)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"Home hub: {error}\n")


def hub_options(parser):
    parser.add_argument("--mode", choices=("home", "open", "closed"), default="home")
    parser.add_argument("--certificate", type=Path, help="public HTTPS certificate with chain (PEM)")
    parser.add_argument("--private-key", type=Path, help="private key for the public HTTPS certificate (PEM)")
    parser.add_argument("--pair-code", action="store_true", help="issue a one-time code at startup in closed mode")
    parser.add_argument("--workers", type=int, choices=range(1, 9), default=2, help="parallel video conversions (default: 2)")
    return parser


def pairing_code(args):
    if args.pair_code and args.mode != "closed":
        raise ValueError("--pair-code requires --mode closed.")
    return f"{secrets.randbelow(100000000):08d}".encode("ascii") if args.pair_code else None


if __name__ == "__main__":
    main()
