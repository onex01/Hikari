import contextlib
import io
import json
from pathlib import Path
from tempfile import TemporaryDirectory
import threading
import time
import unittest
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.parse import urlsplit

from tools import home_hub


SOURCE = "https://kodik.info/seria/fixture?private=fixture-secret"
PAGE = b"v.hash='fixture'; v.id='1'; v.type='seria';"
SCRIPT_TAG = b'<script src="/assets/js/app.player_single.fixture.js"></script>'
FIRST = "https://get.kodik-storage.com/first.mp4?private=fixture-secret"
SECOND = "https://cloud.solodcdn.com/second.m3u8?private=fixture-secret"


class Response(io.BytesIO):
    status = 200
    length = None


class KodikTests(unittest.TestCase):
    def setUp(self):
        self.log = io.StringIO()
        self.enterContext(contextlib.redirect_stdout(self.log))
        self.calls = []

    def mock_http(self, responses):
        def open_request(request, timeout):
            url = urlsplit(request.full_url)
            key = (url.netloc, url.path)
            self.calls.append(key)
            result = responses[key]
            if isinstance(result, int):
                raise HTTPError(request.full_url, result, "fixture-secret", {}, None)
            if isinstance(result, Exception):
                raise result
            return Response(result)

        opener = self.enterContext(patch.object(home_hub, "build_opener"))
        opener.return_value.open.side_effect = open_request
        return opener.return_value

    def test_retries_page_script_api_and_cdn_before_publication(self):
        links = json.dumps({"links": {"360": [{"src": FIRST}], "480": [{"src": SECOND}]}}).encode()
        self.mock_http({
            ("kodik.info", "/seria/fixture"): 500,
            ("kodikplayer.com", "/seria/fixture"): PAGE + SCRIPT_TAG,
            ("kodikplayer.com", "/assets/js/app.player_single.fixture.js"): TimeoutError("fixture-secret"),
            ("kodikplayer.com", "/ftor"): b"<html>fixture-secret</html>",
            ("kodik.biz", "/seria/fixture"): PAGE,
            ("kodik.biz", "/ftor"): b'{"links":{}}',
            ("kodik.cc", "/seria/fixture"): PAGE,
            ("kodik.cc", "/ftor"): links,
        })
        job = home_hub.Job(SOURCE, state="pending")
        encoded = []

        def encode(args, should_stop):
            source = args[args.index("-i") + 1]
            encoded.append(source)
            playlist = Path(args[-1])
            segment = playlist.with_name("segment00000.ts")
            self.assertFalse(segment.exists(), "output from the previous attempt must be gone")
            segment.touch()
            self.assertFalse(should_stop())
            self.assertFalse(job.published)
            if source == FIRST:
                return False
            playlist.touch()
            playlist.with_name("segment00001.ts").touch()
            self.assertFalse(should_stop())
            self.assertTrue(job.published)
            return True

        with TemporaryDirectory() as directory:
            path = Path(directory)
            hub = home_hub.Hub(path, b"", encode)
            self.assertTrue(hub.transcode_kodik(path, job))
        self.assertEqual(encoded, [FIRST, SECOND])
        self.assertIn("player page kodik.info: HTTP 500", self.log.getvalue())
        self.assertIn("video links kodikplayer.com: invalid JSON", self.log.getvalue())
        self.assertIn("CDN cloud.solodcdn.com: stream published", self.log.getvalue())
        self.assertNotIn("fixture-secret", self.log.getvalue())

    def test_does_not_replace_published_output(self):
        job = home_hub.Job(SOURCE, state="pending")
        encoded = []

        def encode(args, should_stop):
            encoded.append(args[args.index("-i") + 1])
            path = Path(args[-1]).parent
            for name in ("index.m3u8", "segment00000.ts", "segment00001.ts"):
                (path / name).touch()
            self.assertFalse(should_stop())
            return False

        with TemporaryDirectory() as directory, patch.object(home_hub.KodikResolver, "candidates",
                                                             return_value=iter((FIRST, SECOND))):
            path = Path(directory)
            hub = home_hub.Hub(path, b"", encode)
            self.assertFalse(hub.transcode_kodik(path, job))
            self.assertTrue((path / "segment00001.ts").exists())
        self.assertEqual(encoded, [FIRST])

    def test_slow_cdn_is_replaced_by_next_candidate(self):
        job = home_hub.Job(SOURCE, state="pending")
        encoded = []

        def encode(args, should_stop):
            source = args[args.index("-i") + 1]
            encoded.append(source)
            if source == FIRST:
                self.assertTrue(should_stop())
                return False
            playlist = Path(args[-1])
            playlist.touch()
            playlist.with_name("segment00000.ts").touch()
            return True

        with (TemporaryDirectory() as directory,
              patch.object(home_hub.KodikResolver, "candidates", return_value=iter((FIRST, SECOND))),
              patch.object(home_hub, "KODIK_START_TIMEOUT", 0.1)):
            path = Path(directory)
            hub = home_hub.Hub(path, b"", encode)
            self.assertTrue(hub.transcode_kodik(path, job))
        self.assertEqual(encoded, [FIRST, SECOND])
        self.assertIn("stream startup timed out", self.log.getvalue())

    def test_deadline_and_cancellation_release_waiter_during_blocked_io(self):
        for cancel in (False, True):
            with self.subTest(cancel=cancel):
                blocked, release, cancelled = threading.Event(), threading.Event(), threading.Event()

                def open_request(*args, **kwargs):
                    blocked.set()
                    release.wait()
                    return Response(PAGE)

                with patch.object(home_hub, "build_opener") as opener:
                    opener.return_value.open.side_effect = open_request
                    deadline = time.monotonic() + (30 if cancel else 0.25)
                    resolver = home_hub.KodikResolver(cancelled.is_set, deadline)
                    results = []

                    def resolve():
                        try:
                            list(resolver.candidates(SOURCE))
                        except home_hub.KodikStopped as error:
                            results.append(str(error))

                    worker = threading.Thread(target=resolve)
                    worker.start()
                    try:
                        self.assertTrue(blocked.wait(2))
                        if cancel:
                            cancelled.set()
                        worker.join(2)
                        self.assertFalse(worker.is_alive())
                        self.assertEqual(results, ["cancelled" if cancel else "startup time limit exceeded"])
                        opener.return_value.open.assert_called_once()
                    finally:
                        release.set()
                        worker.join()


if __name__ == "__main__":
    unittest.main()
