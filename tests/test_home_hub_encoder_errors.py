"""Classify FFmpeg diagnostics without retaining private upstream text."""

import io
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

from tools import home_hub


class EncoderErrorTests(unittest.TestCase):
    def classify(self, message):
        reasons = {}
        home_hub.read_encoder_errors(io.BytesIO(message), reasons)
        return reasons

    def test_known_failures_have_fixed_categories(self):
        fixtures = [
            (b"Immediate exit requested", "encoder interrupted"),
            (b"Immediate exit was requested", "encoder interrupted"),
            (b"Error opening input: Immediate exit requested", "input open error"),
            (b"Error opening input file https://private.invalid/secret?token=private", "input open error"),
            (b"Error opening input files: Invalid argument", "invalid argument"),
            (b"Protocol 'file' not on whitelist 'https,tls,tcp'!", "protocol restriction"),
            (b"Protocol 'crypto' not in whitelist 'https,tls,tcp'", "protocol restriction"),
            (b"Protocol not found", "protocol restriction"),
            (b"URL https://private.invalid/secret is not in allowed_segment_extensions", "segment extension rejected"),
            (b"detected format mpegts extension none mismatches allowed extensions in url https://private.invalid/secret", "segment extension rejected"),
            (b"[tls @ 0x1234] IO error: End of file", "upstream TLS error"),
            (b"[tls @ 0x1234] unexpected EOF", "upstream TLS error"),
            (b"Error in the pull function.", "upstream TLS error"),
            (b"The TLS connection was non-properly terminated.", "upstream TLS error"),
            (b"Unexpected end of file", "stream read error"),
            (b"Premature end of file", "stream read error"),
            (b"Error opening input: End of file", "stream read error"),
            (b"End of file", "stream read error"),
            (b"Error setting option private to value secret.", "encoder setup error"),
            (b"Error setting value secret for option private", "encoder setup error"),
            (b"Unable to parse option value private", "encoder setup error"),
        ]
        for message, category in fixtures:
            with self.subTest(category=category, message=message):
                reasons = self.classify(message + b"\n")
                self.assertEqual(reasons[category], category)
                self.assertNotIn("private", repr(reasons))
                self.assertNotIn("secret", repr(reasons))
                self.assertNotIn("0x1234", repr(reasons))

    def test_http_status_is_only_retained_input(self):
        for status in (400, 403, 404, 429, 500, 503):
            for prefix in (b"HTTP error ", b"Server returned "):
                reasons = self.classify(prefix + str(status).encode() + b" private https://private.invalid/?secret=private\n")
                self.assertEqual(reasons, {"upstream HTTP error": f"upstream HTTP error ({status})"})
        for invalid in (b"099", b"999", b"4030", b"private"):
            self.assertEqual(self.classify(b"HTTP error " + invalid + b"\n"), {})

    def test_combined_failure_preserves_categories_without_source(self):
        secret = b"https://private.invalid/signed-path?token=fixture-secret"
        data = (b"[tls @ 0x1234] IO error: End of file " + secret + b"\n"
                b"Error opening input: Immediate exit requested\n"
                b"Error opening input file " + secret + b"\n"
                b"Error opening input files: Immediate exit requested\n")
        reasons = self.classify(data)
        self.assertEqual(set(reasons.values()), {"upstream TLS error", "stream read error",
                                                "input open error", "encoder interrupted"})
        self.assertEqual(len(reasons), 4)
        self.assertNotIn("fixture-secret", repr(reasons))
        self.assertNotIn("signed-path", repr(reasons))
        self.assertNotIn("private.invalid", repr(reasons))

    def test_benign_or_unknown_output_is_not_retained(self):
        self.assertEqual(self.classify(
            b"Stream #0:0: Video: h264\n"
            b"stream 0 : no PTS found at end of file, duration not set\n"
            b"arbitrary fixture-secret https://private.invalid/secret\n"), {})
        reasons = self.classify(b"private" * 1500 + b"\nImmediate exit requested\n")
        self.assertEqual(reasons, {"encoder interrupted": "encoder interrupted"})

    def test_duration_metadata_still_uses_bounded_numeric_value(self):
        with TemporaryDirectory() as directory:
            reasons = {}
            home_hub.read_encoder_errors(io.BytesIO(
                b"  Duration: 00:24:13.37, start: 0, private-secret\n"
                b"Error opening input: Immediate exit requested private-secret\n"), reasons, Path(directory))
            self.assertEqual((Path(directory) / "duration-ms").read_text(), "1453370")
            self.assertEqual(set(reasons.values()), {"input open error", "encoder interrupted"})


if __name__ == "__main__":
    unittest.main()
