import ctypes
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

if __package__:
    from .test_notification_url_host import extract_function
else:
    from test_notification_url_host import extract_function


ROOT = Path(__file__).resolve().parents[1]


class NotificationResponseHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("host C compiler unavailable")
        cls.temp_dir = tempfile.TemporaryDirectory(prefix="notification-response-host-")
        cls.addClassCleanup(cls.temp_dir.cleanup)
        cls.source = (ROOT / "main" / "notification_service.c").read_text(encoding="utf-8")
        names = (
            "NOTIFICATION_TITLE_MAX", "NOTIFICATION_BODY_MAX", "NOTIFICATION_RESPONSE_MAX",
            "NOTIFICATION_ECHO_RESPONSE_OVERHEAD", "NOTIFICATION_ECHO_RESPONSE_MAX",
        )
        defines = "\n".join(re.search(
            rf"^#define {name}\b(?:[^\n\\]|\\\n)*", cls.source, re.MULTILINE
        ).group(0) for name in names)
        capture_type = re.search(
            r"typedef struct \{\n    char \*body;.*?\} response_capture_t;",
            cls.source, re.DOTALL,
        ).group(0)
        helpers = "\n\n".join(extract_function(cls.source, signature) for signature in (
            "static size_t echoed_response_capacity(",
            "static bool prepare_response_capture(",
            "static void release_response_capture(",
            "static esp_err_t capture_http_data(",
        ))
        unit = Path(cls.temp_dir.name) / "notification_response.c"
        library = Path(cls.temp_dir.name) / (
            "notification_response.dylib" if sys.platform == "darwin" else "notification_response.so"
        )
        unit.write_text(
            "#include <stdbool.h>\n#include <stddef.h>\n#include <stdlib.h>\n#include <string.h>\n" +
            defines + "\n" + capture_type + r"""
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_STATE 0x103
#define HTTP_EVENT_ON_DATA 1
typedef struct { int event_id; void *user_data; void *data; int data_len; } esp_http_client_event_t;
static int fail_allocation;
static int live_buffers;
static void *capture_calloc(size_t count, size_t size) {
    if (fail_allocation) return NULL;
    void *result = calloc(count, size);
    if (result) ++live_buffers;
    return result;
}
static void capture_free(void *pointer) {
    if (pointer) --live_buffers;
    free(pointer);
}
#define calloc capture_calloc
#define free capture_free
""" + helpers + r"""
#undef calloc
#undef free
void *open_capture(const char *title, const char *body, int echo, int fail) {
    response_capture_t *capture = calloc(1, sizeof(*capture));
    if (!capture) return NULL;
    if (echo) capture->capacity = echoed_response_capacity(title, body);
    fail_allocation = fail;
    bool ready = prepare_response_capture(capture);
    fail_allocation = 0;
    if (!ready) { release_response_capture(capture); free(capture); return NULL; }
    return capture;
}
int append_capture(void *pointer, const char *data, int size) {
    esp_http_client_event_t event = {
        .event_id = HTTP_EVENT_ON_DATA, .user_data = pointer, .data = (void *)data, .data_len = size,
    };
    return capture_http_data(&event);
}
size_t capture_capacity(void *pointer) { return ((response_capture_t *)pointer)->capacity; }
size_t capture_length(void *pointer) { return ((response_capture_t *)pointer)->length; }
int capture_truncated(void *pointer) { return ((response_capture_t *)pointer)->truncated; }
void *capture_body(void *pointer) { return ((response_capture_t *)pointer)->body; }
int close_capture(void *pointer) {
    response_capture_t *capture = pointer;
    release_response_capture(capture);
    int cleared = !capture->body && !capture->capacity && !capture->length && !capture->truncated;
    free(capture);
    return cleared;
}
int allocated_buffers(void) { return live_buffers; }
size_t max_response_capacity(void) { return NOTIFICATION_ECHO_RESPONSE_MAX; }
""",
            encoding="utf-8",
        )
        subprocess.run([
            compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC",
            str(unit), "-o", str(library),
        ], check=True, capture_output=True, text=True)
        cls.library = ctypes.CDLL(str(library))
        cls.library.open_capture.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
        cls.library.open_capture.restype = ctypes.c_void_p
        cls.library.append_capture.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int]
        cls.library.append_capture.restype = ctypes.c_int
        for name in ("capture_capacity", "capture_length"):
            getattr(cls.library, name).argtypes = [ctypes.c_void_p]
            getattr(cls.library, name).restype = ctypes.c_size_t
        cls.library.capture_body.argtypes = [ctypes.c_void_p]
        cls.library.capture_body.restype = ctypes.c_void_p
        for name in ("capture_truncated", "close_capture"):
            getattr(cls.library, name).argtypes = [ctypes.c_void_p]
            getattr(cls.library, name).restype = ctypes.c_int
        cls.library.allocated_buffers.restype = ctypes.c_int
        cls.library.max_response_capacity.restype = ctypes.c_size_t

    def open_capture(self, title, body, echo=True):
        capture = self.library.open_capture(title.encode(), body.encode(), echo, False)
        self.assertTrue(capture)
        self.addCleanup(self.close_capture, capture)
        return capture

    def close_capture(self, capture):
        self.assertEqual(self.library.close_capture(capture), 1)
        self.assertEqual(self.library.allocated_buffers(), 0)

    def append(self, capture, payload, chunk_size):
        for start in range(0, len(payload), chunk_size):
            chunk = payload[start:start + chunk_size]
            self.assertEqual(self.library.append_capture(capture, chunk, len(chunk)), 0)

    def captured_bytes(self, capture):
        return ctypes.string_at(self.library.capture_body(capture), self.library.capture_length(capture))

    def test_maximum_escaped_echo_responses_remain_complete(self):
        title, body = "\x01" * 127, "\x02" * 1023
        responses = (
            {"ok": True, "result": {"message_id": 1, "chat": {"id": -123}, "text": title + "\n" + body}},
            {"id": 1, "appid": 2, "message": body, "title": title, "priority": 5},
        )
        for response in responses:
            for chunk_size in (1, 313, 4096):
                with self.subTest(provider="telegram" if "ok" in response else "gotify", chunk=chunk_size):
                    capture = self.library.open_capture(title.encode(), body.encode(), True, False)
                    self.assertTrue(capture)
                    try:
                        payload = json.dumps(response, ensure_ascii=True).encode()
                        self.assertGreater(len(payload), 6 * 1023)
                        self.append(capture, payload, chunk_size)
                        self.assertEqual(self.library.capture_truncated(capture), 0)
                        self.assertEqual(self.captured_bytes(capture), payload)
                        self.assertEqual(json.loads(self.captured_bytes(capture)), response)
                        self.assertLessEqual(self.library.capture_capacity(capture), 11008)
                    finally:
                        self.close_capture(capture)

    def test_heap_budget_scales_with_text_and_stays_bounded(self):
        capture = self.open_capture("title", "body")
        self.assertEqual(self.library.capture_capacity(capture), 4096 + 6 * 10)
        self.assertEqual(self.library.max_response_capacity(), 11008)
        self.assertLess(self.library.capture_capacity(capture), self.library.max_response_capacity())

    def test_default_response_limit_and_overflow_remain_bounded(self):
        capture = self.open_capture("title", "body", echo=False)
        self.assertEqual(self.library.capture_capacity(capture), 512)
        self.append(capture, b"x" * 2000, 177)
        self.assertEqual(self.library.capture_truncated(capture), 1)
        self.assertEqual(self.captured_bytes(capture), b"x" * 511)
        self.assertEqual(ctypes.string_at(self.library.capture_body(capture), 512)[-1], 0)

    def test_heap_allocation_failure_leaves_no_response_buffer(self):
        self.assertFalse(self.library.open_capture(b"title", b"body", True, True))
        self.assertEqual(self.library.allocated_buffers(), 0)

    def test_echoing_senders_request_and_release_the_dynamic_buffer(self):
        for signature in ("static provider_result_t send_gotify(", "static provider_result_t send_telegram("):
            with self.subTest(signature=signature):
                sender = extract_function(self.source, signature)
                self.assertIn(".capacity = echoed_response_capacity(title, body)", sender)
                self.assertIn("release_response_capture(&capture)", sender)


if __name__ == "__main__":
    unittest.main()
