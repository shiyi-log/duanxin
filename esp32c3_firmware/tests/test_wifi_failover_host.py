import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


class WifiFailoverHostTests(unittest.TestCase):
    def test_primary_backup_threshold_and_recovery(self):
        compiler = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
        if not compiler:
            self.skipTest("a C compiler is required for Wi-Fi failover host tests")
        root = Path(__file__).resolve().parents[1]
        with tempfile.TemporaryDirectory() as temporary:
            binary = Path(temporary) / "wifi_failover_test"
            subprocess.run([
                compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                "-I", str(root / "main"),
                str(root / "tests" / "wifi_failover_test_host.c"),
                str(root / "main" / "wifi_failover.c"), "-o", str(binary),
            ], check=True)
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
        self.assertIn("Wi-Fi failover host tests passed", result.stdout)


if __name__ == "__main__":
    unittest.main()
