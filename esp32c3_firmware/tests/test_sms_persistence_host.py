"""Run the firmware's actual SMS NVS boundary with fault-injected host stubs."""
import ctypes
from pathlib import Path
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


class SmsPersistenceHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which('cc')
        if not compiler:
            raise unittest.SkipTest('host C compiler unavailable')
        temporary = tempfile.TemporaryDirectory(prefix='sms-persistence-host-')
        cls.addClassCleanup(temporary.cleanup)
        source = (ROOT / 'main/modem_service.c').read_text()
        functions = '\n'.join(extract_function(source, signature) for signature in (
            'static bool load_sms_limiter(', 'static bool reserve_sms(',
        ))
        unit = Path(temporary.name) / 'sms.c'
        library = Path(temporary.name) / ('sms.dylib' if sys.platform == 'darwin' else 'sms.so')
        unit.write_text(r'''
#include "modem_protocol.h"
#include <string.h>
#include <time.h>
typedef int nvs_handle_t;
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_NVS_NOT_FOUND 1
#define ESP_ERR_INVALID_SIZE 2
#define NVS_READWRITE 1
static modem_sms_limiter_t s_limiter;
static bool s_sms_limiter_ready;
static uint64_t disk[10];
static size_t disk_length;
static int open_error, get_error, set_error, commit_error;
static int writes, commits;
static time_t fake_now;
static int64_t fake_uptime;
static int nvs_open(const char *name, int mode, nvs_handle_t *handle) {
    (void)name; (void)mode; *handle = 1; return open_error;
}
static int nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *length) {
    (void)handle; (void)key;
    if (get_error) return get_error;
    if (*length >= disk_length && disk_length <= sizeof(disk)) memcpy(out, disk, disk_length);
    *length = disk_length; return 0;
}
static int nvs_set_blob(nvs_handle_t handle, const char *key, const void *in, size_t length) {
    (void)handle; (void)key; (void)in; (void)length; ++writes; return set_error;
}
static int nvs_commit(nvs_handle_t handle) { (void)handle; ++commits; return commit_error; }
static void nvs_close(nvs_handle_t handle) { (void)handle; }
static time_t fake_time(time_t *out) { if (out) *out = fake_now; return fake_now; }
static int64_t esp_timer_get_time(void) { return fake_uptime * 1000000; }
#define time fake_time
''' + functions + r'''
void reset_test(void) {
    memset(&s_limiter, 0, sizeof(s_limiter)); memset(disk, 0, sizeof(disk));
    s_sms_limiter_ready = false; disk_length = sizeof(disk);
    open_error = get_error = set_error = commit_error = writes = commits = 0;
    fake_now = 1700000000; fake_uptime = 0;
}
void errors(int open, int get, int set, int commit) {
    open_error = open; get_error = get; set_error = set; commit_error = commit;
}
void set_disk(int index, uint64_t timestamp) { disk[index] = timestamp; }
void set_length(size_t length) { disk_length = length; }
void set_clock(uint64_t now, int64_t uptime) { fake_now = now; fake_uptime = uptime; }
int load_test(void) { s_sms_limiter_ready = load_sms_limiter(); return s_sms_limiter_ready; }
int reserve_test(void) { return reserve_sms(); }
size_t count_test(void) { return s_limiter.count; }
int writes_test(void) { return writes; }
int commits_test(void) { return commits; }
''')
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC',
                        '-I', str(ROOT / 'main'), str(unit), str(ROOT / 'main/modem_protocol.c'),
                        '-o', str(library)], check=True, capture_output=True, text=True)
        cls.lib = ctypes.CDLL(str(library))
        cls.lib.set_disk.argtypes = [ctypes.c_int, ctypes.c_uint64]
        cls.lib.set_length.argtypes = [ctypes.c_size_t]
        cls.lib.set_clock.argtypes = [ctypes.c_uint64, ctypes.c_int64]
        cls.lib.count_test.restype = ctypes.c_size_t

    def setUp(self):
        self.lib.reset_test()

    def test_missing_blob_is_initialized_and_committed_before_use(self):
        self.lib.errors(0, 1, 0, 0)
        self.assertEqual(self.lib.load_test(), 1)
        self.assertEqual(self.lib.writes_test(), 1)
        self.assertEqual(self.lib.commits_test(), 1)
        self.assertEqual(self.lib.reserve_test(), 1)

    def test_startup_io_failure_or_malformed_blob_disables_replies(self):
        for faults in ((9, 0, 0, 0), (0, 9, 0, 0), (0, 1, 9, 0), (0, 1, 0, 9)):
            with self.subTest(faults=faults):
                self.lib.reset_test()
                self.lib.errors(*faults)
                self.assertEqual(self.lib.load_test(), 0)
                self.assertEqual(self.lib.reserve_test(), 0)
        self.lib.reset_test()
        self.lib.set_length(79)
        self.assertEqual(self.lib.load_test(), 0)
        self.assertEqual(self.lib.reserve_test(), 0)

    def test_invalid_timestamp_or_sparse_history_is_not_treated_as_fresh_quota(self):
        for index, timestamp in ((0, 1), (4, 1700000000)):
            with self.subTest(index=index, timestamp=timestamp):
                self.lib.reset_test()
                self.lib.set_disk(index, timestamp)
                self.assertEqual(self.lib.load_test(), 0)
                self.assertEqual(self.lib.reserve_test(), 0)

    def test_failed_reservation_write_or_commit_never_consumes_memory_or_sends(self):
        for faults in ((9, 0, 0, 0), (0, 0, 9, 0), (0, 0, 0, 9)):
            with self.subTest(faults=faults):
                self.lib.reset_test()
                self.assertEqual(self.lib.load_test(), 1)
                self.lib.errors(*faults)
                self.assertEqual(self.lib.reserve_test(), 0)
                self.assertEqual(self.lib.count_test(), 0)
        self.lib.errors(0, 0, 0, 0)
        self.assertEqual(self.lib.reserve_test(), 1)
        self.assertEqual(self.lib.count_test(), 1)

    def test_untrusted_time_and_clock_rollback_fail_closed(self):
        self.lib.set_disk(0, 1700000001)
        self.assertEqual(self.lib.load_test(), 1)
        self.assertEqual(self.lib.reserve_test(), 0)
        self.lib.set_clock(1600000000, 0)
        self.assertEqual(self.lib.reserve_test(), 0)
        self.assertEqual(self.lib.writes_test(), 0)

    def test_restart_restores_the_rolling_hour_quota(self):
        for index in range(10):
            self.lib.set_disk(index, 1700000000 + index)
        self.assertEqual(self.lib.load_test(), 1)
        self.lib.set_clock(1700000020, 0)
        self.assertEqual(self.lib.reserve_test(), 0)
        self.lib.set_clock(1700003600, 3580)
        self.assertEqual(self.lib.reserve_test(), 1)
        self.assertEqual(self.lib.count_test(), 10)


if __name__ == '__main__':
    unittest.main()
