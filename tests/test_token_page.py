"""Run the shipped token page in a Node VM with a recorded, offline transport."""

import os
from pathlib import Path
import shutil
import subprocess
import unittest


ROOT = Path(__file__).resolve().parent.parent


class TokenPageTests(unittest.TestCase):
    def test_identity_and_cancel(self):
        node = os.environ.get("NODE") or shutil.which("node")
        if not node:
            self.skipTest("Node.js is required for the token page VM test. Set NODE to its path.")
        result = subprocess.run([node, str(ROOT / "tests/test_token_page.js"),
                                 str(ROOT / "docs/token/token.js")],
                                capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_login_markup(self):
        source = (ROOT / "docs/token/index.html").read_text()
        self.assertIn('id="email" type="text" autocomplete="username"', source)
        self.assertIn('id="account" hidden', source)
        self.assertIn('download="token.txt"', source)


if __name__ == "__main__":
    unittest.main()
