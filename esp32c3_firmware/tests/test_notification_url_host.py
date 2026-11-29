import ctypes
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def extract_function(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[start:index + 1]
    raise AssertionError(f"unclosed function: {signature}")


class NotificationUrlHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("host C compiler unavailable")
        cls.temp_dir = tempfile.TemporaryDirectory(prefix="notification-url-host-")
        cls.addClassCleanup(cls.temp_dir.cleanup)
        source = (ROOT / "main" / "notification_service.c").read_text(encoding="utf-8")
        helpers = "\n\n".join(extract_function(source, signature) for signature in (
            "static bool text_present(",
            "static bool valid_port(",
            "static bool valid_dns_or_ipv4_host(",
            "static bool valid_authority(",
            "static bool valid_https_url(",
            "static bool gotify_message_url(",
            "static bool bark_push_url(",
        ))
        unit = Path(cls.temp_dir.name) / "notification_url.c"
        library = Path(cls.temp_dir.name) / ("notification_url.dylib" if sys.platform == "darwin" else "notification_url.so")
        unit.write_text(
            "#include <stdbool.h>\n#include <stddef.h>\n#include <string.h>\n" + helpers +
            "\nint check_url(const char *url) { return valid_https_url(url); }\n"
            "int gotify_url(const char *url, char *out, size_t cap) { return gotify_message_url(url, out, cap); }\n"
            "int bark_url(const char *url, char *out, size_t cap) { return bark_push_url(url, out, cap); }\n",
            encoding="utf-8",
        )
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", str(unit), "-o", str(library)], check=True, capture_output=True, text=True)
        cls.library = ctypes.CDLL(str(library))
        cls.library.check_url.argtypes = [ctypes.c_char_p]
        cls.library.check_url.restype = ctypes.c_int
        cls.library.gotify_url.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
        cls.library.gotify_url.restype = ctypes.c_int
        cls.library.bark_url.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
        cls.library.bark_url.restype = ctypes.c_int

    def test_explicit_port_is_bounded_before_path_or_query(self):
        for url in (
            b"https://example.test:8443/message",
            b"https://example.test:443/send?token=example",
            b"https://[::1]:8443/message",
        ):
            with self.subTest(url=url):
                self.assertEqual(self.library.check_url(url), 1)

    def test_invalid_authorities_and_insecure_urls_are_rejected(self):
        for url in (
            b"http://example.test/message", b"https://example.test:/message",
            b"https://example.test:0/message", b"https://example.test:65536/message",
            b"https://example.test:44x/message", b"https://user:secret@example.test/message",
            b"https://example.test/message#fragment", b"https://example.test/\r\nHeader:value",
        ):
            with self.subTest(url=url):
                self.assertEqual(self.library.check_url(url), 0)

    def test_gotify_preserves_custom_port_and_adds_message_path_once(self):
        for input_url, expected in (
            (b"https://notify.example.test:8443/", b"https://notify.example.test:8443/message"),
            (b"https://notify.example.test:8443/message", b"https://notify.example.test:8443/message"),
            (b"https://notify.example.test:8443/message/", b"https://notify.example.test:8443/message"),
            (b"https://notify.example.test:8443/message///", b"https://notify.example.test:8443/message"),
        ):
            with self.subTest(url=input_url):
                output = ctypes.create_string_buffer(256)
                self.assertEqual(self.library.gotify_url(input_url, output, len(output)), 1)
                self.assertEqual(output.value, expected)

    def test_bark_preserves_custom_port_and_adds_push_path_once(self):
        for input_url in (
            b"https://bark.example.test:8443",
            b"https://bark.example.test:8443/",
            b"https://bark.example.test:8443/push",
            b"https://bark.example.test:8443/push/",
            b"https://bark.example.test:8443/push///",
        ):
            with self.subTest(url=input_url):
                output = ctypes.create_string_buffer(256)
                self.assertEqual(self.library.bark_url(input_url, output, len(output)), 1)
                self.assertEqual(output.value, b"https://bark.example.test:8443/push")


if __name__ == "__main__":
    unittest.main()
