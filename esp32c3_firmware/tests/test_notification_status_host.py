"""Fault-inject job lookup errors through the production maintenance branch."""

import ctypes
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


def notification_status_branch(source):
    start = source.index('if (strcmp(op, "notify.status") == 0)')
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        depth += (source[index] == "{") - (source[index] == "}")
        if depth == 0:
            return source[start:index + 1]
    raise AssertionError("unclosed notify.status branch")


class NotificationStatusHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which("cc")
        if not compiler:
            raise unittest.SkipTest("host C compiler unavailable")
        cls.temp_dir = tempfile.TemporaryDirectory(prefix="notification-status-host-")
        cls.addClassCleanup(cls.temp_dir.cleanup)
        source = (ROOT / "main" / "maintenance.c").read_text(encoding="utf-8")
        branch = notification_status_branch(source)
        unit = Path(cls.temp_dir.name) / "notification_status.c"
        library = Path(cls.temp_dir.name) / ("notification_status.dylib" if sys.platform == "darwin" else "notification_status.so")
        unit.write_text(r'''
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_NOT_FOUND, ESP_ERR_NO_MEM, ESP_ERR_INVALID_STATE };
typedef struct { char *valuestring; bool is_string; } cJSON;
static int lookup_error;
static unsigned lookup_calls;
static const char *response_error;
static cJSON item;
static cJSON reply;
static const cJSON *cJSON_GetObjectItemCaseSensitive(const cJSON *request, const char *key)
{ (void)request; (void)key; return &item; }
static bool cJSON_IsString(const cJSON *value) { return value && value->is_string; }
static void cJSON_Delete(cJSON *value) { (void)value; }
static esp_err_t notification_service_get_job(const char *job_id, cJSON **data)
{ (void)job_id; ++lookup_calls; *data = lookup_error == ESP_OK ? &reply : NULL; return lookup_error; }
static cJSON *error_response(const cJSON *request, const char *message)
{ (void)request; response_error = message; return &reply; }
static cJSON *make_response(const cJSON *request, bool ok, cJSON *data, const char *error)
{ (void)request; (void)ok; (void)data; response_error = error; return &reply; }
static cJSON *run_production_branch(const cJSON *request) {
    const char *op = "notify.status";
''' + branch + r'''
    return NULL;
}
const char *query(int error, int id_kind) {
    lookup_error = error;
    lookup_calls = 0;
    response_error = NULL;
    item.is_string = id_kind != 0;
    item.valuestring = id_kind == 2 ? "" : id_kind == 3 ? NULL : "n00000001";
    run_production_branch(&reply);
    return response_error;
}
unsigned calls(void) { return lookup_calls; }
''', encoding="utf-8")
        subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror", "-shared", "-fPIC", str(unit), "-o", str(library)], check=True, capture_output=True, text=True)
        cls.library = ctypes.CDLL(str(library))
        cls.library.query.argtypes = [ctypes.c_int, ctypes.c_int]
        cls.library.query.restype = ctypes.c_char_p
        cls.library.calls.restype = ctypes.c_uint

    def test_existing_job_returns_success(self):
        self.assertIsNone(self.library.query(0, 1))
        self.assertEqual(self.library.calls(), 1)

    def test_missing_job_is_the_only_lookup_error_that_discards_the_job(self):
        self.assertEqual(self.library.query(1, 1), b"notification test job not found")
        for error in (2, 3):
            with self.subTest(error=error):
                result = self.library.query(error, 1)
                self.assertNotIn(b"not found", result)
                self.assertIn(b"try again", result)

    def test_missing_empty_and_null_ids_never_query_the_service(self):
        for id_kind in (0, 2, 3):
            with self.subTest(id_kind=id_kind):
                self.assertEqual(self.library.query(0, id_kind), b"notification job_id is required")
                self.assertEqual(self.library.calls(), 0)


if __name__ == "__main__":
    unittest.main()
