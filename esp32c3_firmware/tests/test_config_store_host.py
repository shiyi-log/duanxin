"""Exercise the real two-bank store with commit-level NVS fault injection.

This models logical NVS records, not physical flash erasure or power electronics.
"""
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


class ConfigStoreHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        compiler = shutil.which('cc')
        if not compiler:
            raise unittest.SkipTest('host C compiler unavailable')
        temporary = tempfile.TemporaryDirectory(prefix='config-store-host-')
        cls.addClassCleanup(temporary.cleanup)
        directory = Path(temporary.name)
        (directory / 'esp_err.h').write_text('''#pragma once
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_NO_MEM 2
#define ESP_ERR_NOT_FOUND 3
#define ESP_ERR_INVALID_CRC 4
''')
        (directory / 'cJSON.h').write_text('typedef struct cJSON cJSON;\n')
        (directory / 'esp_log.h').write_text('''#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
''')
        (directory / 'nvs_flash.h').write_text('')
        (directory / 'nvs.h').write_text('''#pragma once
#include <stddef.h>
typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
int nvs_open(const char *, int, nvs_handle_t *);
int nvs_get_blob(nvs_handle_t, const char *, void *, size_t *);
int nvs_set_blob(nvs_handle_t, const char *, const void *, size_t);
int nvs_commit(nvs_handle_t);
void nvs_close(nvs_handle_t);
''')
        config_source = (ROOT / 'main/fw_config.c').read_text()
        config_functions = '\n'.join(extract_function(config_source, signature) for signature in (
            'void fw_config_defaults(', 'bool fw_config_has_legacy_notifications(',
            'void fw_config_clear_legacy_notifications(',
        ))
        unit = directory / 'store.c'
        unit.write_text(r'''
#include <stdio.h>
#include <string.h>
#include "fw_config.h"
#define CONFIG_FW_AP_PASSWORD "host-test-ap"
#define CONFIG_FW_WEB_ADMIN_PASSWORD "host-test-admin"
''' + config_functions + r'''
static bool reject_validation;
bool fw_config_validate(const fw_config_t *config, char *reason, size_t capacity) {
    (void)config; (void)reason; (void)capacity; return !reject_validation;
}
#include "config_store.c"
static fw_config_t disk[2], pending[2], current;
static bool exists[2], staged[2];
static int attempt, fail_attempt, fail_stage, commits;
int nvs_open(const char *name, int mode, nvs_handle_t *handle) {
    int slot = !strcmp(name, "fw_cfg_a") ? 0 : !strcmp(name, "fw_cfg_b") ? 1 : -1;
    if (slot < 0) return 9;
    if (mode == NVS_READWRITE && ++attempt == fail_attempt && fail_stage == 1) return 9;
    if (mode == NVS_READONLY && !exists[slot]) return ESP_ERR_NOT_FOUND;
    *handle = slot; return ESP_OK;
}
int nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *size) {
    (void)key;
    if (!exists[handle]) return ESP_ERR_NOT_FOUND;
    if (out) {
        if (*size < sizeof(fw_config_t)) return 9;
        memcpy(out, &disk[handle], sizeof(fw_config_t));
    }
    *size = sizeof(fw_config_t); return ESP_OK;
}
int nvs_set_blob(nvs_handle_t handle, const char *key, const void *in, size_t size) {
    (void)key;
    if (attempt == fail_attempt && fail_stage == 2) return 9;
    if (size != sizeof(fw_config_t)) return 9;
    memcpy(&pending[handle], in, size); staged[handle] = true; return ESP_OK;
}
int nvs_commit(nvs_handle_t handle) {
    if (attempt == fail_attempt && fail_stage == 3) return 9;
    if (!staged[handle]) return 9;
    disk[handle] = pending[handle]; exists[handle] = true; ++commits; return ESP_OK;
}
void nvs_close(nvs_handle_t handle) { staged[handle] = false; }
void reset_test(void) {
    memset(disk, 0, sizeof(disk)); memset(pending, 0, sizeof(pending));
    memset(exists, 0, sizeof(exists)); memset(staged, 0, sizeof(staged));
    attempt = fail_attempt = fail_stage = commits = 0; reject_validation = false;
    s_active_slot = -1;
    fw_config_defaults(&current);
    strcpy(current.feishu_webhook_url, "https://example.invalid/synthetic");
    strcpy(current.smtp_password, "synthetic-legacy");
    /* Start with an old valid configuration in both banks. */
    config_store_save(&current); config_store_save(&current);
    attempt = commits = 0;
}
void set_fault(int at, int stage) { fail_attempt = at; fail_stage = stage; }
int migrate_test(void) {
    current.monitor_enrolled = true;
    strcpy(current.monitor_url, "https://example.invalid");
    strcpy(current.device_id, "synthetic-device");
    strcpy(current.device_key, "synthetic-key");
    fw_config_clear_legacy_notifications(&current);
    return config_store_save(&current);
}
int save_test(void) { return config_store_save(&current); }
int factory_reset_test(void) { return config_store_reset(&current); }
int reload_test(void) { s_active_slot = -1; return config_store_load(&current); }
int current_legacy_test(void) { return fw_config_has_legacy_notifications(&current); }
int current_enrolled_test(void) { return current.monitor_enrolled; }
int current_generation_test(void) { return (int)current.generation; }
int bank_legacy_test(int slot) { fw_config_t value; return read_slot(slot, &value) && fw_config_has_legacy_notifications(&value); }
int commits_test(void) { return commits; }
void corrupt_latest_test(void) { disk[s_active_slot].crc32 ^= 1; }
void reject_test(void) { reject_validation = true; }
''')
        library = directory / ('store.dylib' if sys.platform == 'darwin' else 'store.so')
        subprocess.run([compiler, '-std=c11', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC',
                        '-I', str(directory), '-I', str(ROOT / 'main'), str(unit), '-o', str(library)],
                       check=True, capture_output=True, text=True)
        cls.lib = ctypes.CDLL(str(library))

    def setUp(self):
        self.lib.reset_test()

    def assert_banks_clean(self):
        self.assertEqual([self.lib.bank_legacy_test(slot) for slot in (0, 1)], [0, 0])

    def test_success_cleans_both_banks_and_fallback(self):
        self.assertEqual(self.lib.migrate_test(), 0)
        self.assertEqual(self.lib.commits_test(), 2)
        self.assert_banks_clean()
        self.assertEqual(self.lib.current_generation_test(), 4)
        self.lib.corrupt_latest_test()
        self.assertEqual(self.lib.reload_test(), 0)
        self.assertEqual(self.lib.current_enrolled_test(), 1)
        self.assertEqual(self.lib.current_legacy_test(), 0)

    def test_first_write_failure_preserves_previous_committed_configuration(self):
        for stage in (1, 2, 3):
            with self.subTest(stage=stage):
                self.lib.reset_test()
                self.lib.set_fault(1, stage)
                self.assertNotEqual(self.lib.migrate_test(), 0)
                self.assertEqual(self.lib.commits_test(), 0)
                self.assertEqual(self.lib.reload_test(), 0)
                self.assertEqual(self.lib.current_legacy_test(), 1)
                self.assertEqual(self.lib.current_enrolled_test(), 0)

    def test_second_write_failure_is_not_acknowledged_but_clean_bank_is_recoverable(self):
        for stage in (1, 2, 3):
            with self.subTest(stage=stage):
                self.lib.reset_test()
                self.lib.set_fault(2, stage)
                self.assertNotEqual(self.lib.migrate_test(), 0)
                self.assertEqual(self.lib.commits_test(), 1)
                self.assertEqual(sum(self.lib.bank_legacy_test(slot) for slot in (0, 1)), 1)
                self.assertEqual(self.lib.reload_test(), 0)
                self.assertEqual(self.lib.current_legacy_test(), 0)
                self.assertEqual(self.lib.current_enrolled_test(), 1)
                self.lib.set_fault(0, 0)
                self.assertEqual(self.lib.save_test(), 0)
                self.assert_banks_clean()

    def test_factory_reset_cleans_both_banks_and_fallback(self):
        self.assertEqual(self.lib.factory_reset_test(), 0)
        self.assertEqual(self.lib.commits_test(), 2)
        self.assert_banks_clean()
        self.lib.corrupt_latest_test()
        self.assertEqual(self.lib.reload_test(), 0)
        self.assertEqual(self.lib.current_enrolled_test(), 0)
        self.assertEqual(self.lib.current_legacy_test(), 0)

    def test_failed_reset_can_have_committed_first_bank_and_requires_readback(self):
        self.lib.set_fault(2, 3)
        self.assertNotEqual(self.lib.factory_reset_test(), 0)
        self.assertEqual(self.lib.commits_test(), 1)
        self.assertEqual(self.lib.reload_test(), 0)
        self.assertEqual(self.lib.current_legacy_test(), 0)
        self.assertEqual(self.lib.current_enrolled_test(), 0)

    def test_invalid_configuration_is_never_written(self):
        self.lib.reject_test()
        self.assertNotEqual(self.lib.save_test(), 0)
        self.assertEqual(self.lib.commits_test(), 0)
        self.assertEqual(self.lib.reload_test(), 0)
        self.assertEqual(self.lib.current_legacy_test(), 1)


if __name__ == '__main__':
    unittest.main()
