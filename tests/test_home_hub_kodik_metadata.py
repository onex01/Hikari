import contextlib
import io
import json
import time
import unittest
from unittest.mock import patch
from urllib.error import HTTPError
from urllib.parse import parse_qs, urlsplit

from tools import home_hub


class Response(io.BytesIO):
    status = 200
    length = None


class KodikUrlMetadataTests(unittest.TestCase):
    def setUp(self):
        self.log = io.StringIO()
        self.enterContext(contextlib.redirect_stdout(self.log))
        self.calls = []
        self.source = "https://kodikplayer.com/seria/123/abcdef123456/720p?private=fixture-secret"
        self.media = "https://cloud2.solodcdn.com/fixture.m3u8?private=fixture-secret"

    def resolver(self, handler):
        opener = self.enterContext(patch.object(home_hub, "build_opener"))

        def request(req, timeout):
            self.calls.append(req)
            return handler(req)

        opener.return_value.open.side_effect = request
        return home_hub.KodikResolver(lambda: False, time.monotonic() + 10)

    def test_failed_html_uses_url_metadata_and_json_headers(self):
        def handle(req):
            url = urlsplit(req.full_url)
            if url.path == "/ftor" and url.netloc == "kodikplayer.com":
                self.assertEqual(parse_qs(url.query), {"type": ["seria"], "id": ["123"], "hash": ["abcdef123456"]})
                self.assertEqual(req.get_header("Accept"), "application/json")
                self.assertEqual(req.get_header("Referer"), self.source)
                self.assertEqual(req.get_header("User-agent"), "Hikari Home Hub")
                body = json.dumps({"links": {"360": [{"src": self.media}]}}).encode()
                return Response(body)
            raise HTTPError(req.full_url, 500, "fixture-secret", {}, None)

        candidates = self.resolver(handle).candidates(self.source)
        self.assertEqual(next(candidates), self.media)
        candidates.close()
        self.assertEqual([urlsplit(req.full_url).path for req in self.calls],
                         ["/seria/123/abcdef123456/720p", "/ftor"])
        self.assertIn("player page kodikplayer.com: HTTP 500", self.log.getvalue())
        self.assertIn("video links kodikplayer.com: HTTP 200", self.log.getvalue())
        self.assertNotIn("fixture-secret", self.log.getvalue())
        self.assertNotIn("abcdef123456", self.log.getvalue())

    def test_nonstandard_path_does_not_invent_endpoint_metadata(self):
        def fail(req):
            raise HTTPError(req.full_url, 500, "fixture-secret", {}, None)

        resolver = self.resolver(fail)
        source = "https://kodikplayer.com/seria/not-an-id/abcdef123456/720p"
        self.assertEqual(list(resolver.candidates(source)), [])
        self.assertTrue(self.calls)
        self.assertFalse(any(urlsplit(req.full_url).path == "/ftor" for req in self.calls))

    def test_untrusted_source_does_not_make_requests(self):
        for source in (self.source.replace("kodikplayer.com", "example.com"),
                       self.source.replace("https:", "http:"),
                       self.source.replace("kodikplayer.com", "kodikplayer.com@127.0.0.1"),
                       self.source + "\r\nX-Test: injection"):
            with self.subTest(source=source):
                resolver = self.resolver(lambda req: self.fail("Unexpected HTTP request"))
                self.assertEqual(list(resolver.candidates(source)), [])
        self.assertFalse(self.calls)

    def test_sky_cdn_is_exact_https_media_host(self):
        accepted = "https://sky.solodcdn.com/fixture.m3u8?private=fixture-secret"
        self.assertTrue(home_hub.valid_source(accepted))
        self.assertEqual(list(home_hub.kodik_media_links({"360": [{"src": accepted}]})), [accepted])
        for source in (accepted.replace("sky.solodcdn.com", "sky.solodcdn.com.evil.example"),
                       accepted.replace("https:", "http:"),
                       accepted.replace("sky.solodcdn.com", "sky.solodcdn.com:443"),
                       accepted.replace("sky.solodcdn.com", "other.solodcdn.com"),
                       accepted.replace("fixture.m3u8", "fixture.html"),
                       accepted.replace("sky.solodcdn.com", "sky.solodcdn.com@127.0.0.1")):
            with self.subTest(source=source):
                self.assertFalse(home_hub.valid_source(source))
                self.assertEqual(list(home_hub.kodik_media_links({"360": [{"src": source}]})), [])

    def test_html_metadata_remains_preferred_and_custom_endpoint_preserved(self):
        def handle(req):
            url = urlsplit(req.full_url)
            if url.path.startswith("/seria/"):
                return Response(b"v.hash='htmlhash'; v.id='456'; v.type='seria';"
                                b'<script src="/assets/js/app.player_single.fixture.js"></script>')
            if url.path.endswith(".js"):
                return Response(b'url:atob("L2xpbmtz")')
            self.assertEqual(url.path, "/links")
            self.assertEqual(parse_qs(url.query), {"type": ["seria"], "id": ["456"], "hash": ["htmlhash"]})
            return Response(json.dumps({"links": {"360": [{"src": self.media}]}}).encode())

        candidates = self.resolver(handle).candidates(self.source)
        self.assertEqual(next(candidates), self.media)
        candidates.close()


if __name__ == "__main__":
    unittest.main()
