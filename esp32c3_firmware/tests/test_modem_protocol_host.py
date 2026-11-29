import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


class ModemProtocolHostTests(unittest.TestCase):
    def test_protocol_and_rate_limiter(self):
        compiler = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        if not compiler:
            self.skipTest("a C compiler is required for modem protocol host tests")
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / "modem_protocol_test"
            subprocess.run([
                compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-I", str(root / "main"),
                str(root / "tests" / "modem_protocol_test_host.c"),
                str(root / "main" / "modem_protocol.c"),
                "-o", str(binary),
            ], check=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
        self.assertIn("modem protocol host tests passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
