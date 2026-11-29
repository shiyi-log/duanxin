from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1]


def c_function_body(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:index]
    raise AssertionError(f"unclosed function body: {signature}")


def c_block_after(source, marker):
    start = source.index(marker)
    opening = source.index("{", start)
    depth = 0
    for index in range(opening, len(source)):
        if source[index] == "{":
            depth += 1
        elif source[index] == "}":
            depth -= 1
            if depth == 0:
                return source[opening + 1:index]
    raise AssertionError(f"unclosed block after: {marker}")


class BootHealthContractTests(unittest.TestCase):
    def test_first_boot_does_not_mark_default_template_as_initialized(self):
        source = (ROOT / "main" / "app_main.c").read_text(encoding="utf-8")
        body = c_function_body(source, "void app_main(void)")

        self.assertNotIn("config_store_save", body)
        self.assertIn("start_wifi_and_web(", body)

    def test_physical_usb_starts_before_network_and_is_not_stopped_by_it(self):
        source = (ROOT / "main" / "app_main.c").read_text(encoding="utf-8")
        body = c_function_body(source, "void app_main(void)")
        self.assertLess(body.index("maintenance_usb_start("), body.index("start_wifi_and_web("))
        self.assertNotIn("maintenance_usb_stop(", source)

    def test_setup_ap_lifecycle_and_recovery_bypass_station_attempt(self):
        source = (ROOT / "main" / "app_main.c").read_text(encoding="utf-8")
        event = c_function_body(source, "static void wifi_event_handler(")
        fallback = c_function_body(source, "static void fallback_ap_task(")
        startup = c_function_body(source, "static esp_err_t start_wifi_and_web(")
        station_branch = c_block_after(startup, "if (s_station_configured)")
        recovery_branch = startup.split("} else {", 1)[1]

        self.assertIn('#define AP_START_DELAY_MS 10000', source)
        self.assertIn('#define INITIAL_AP_SSID "SMS-Forwarder-AP"', source)
        self.assertIn('"ESP32-AP-%02X%02X%02X"', event)
        self.assertIn("esp_wifi_set_mode(WIFI_MODE_STA)", event)
        self.assertIn("ap_active = false", event)
        self.assertIn("set_setup_ap(INITIAL_AP_SSID)", fallback)
        boot = c_function_body(source, "void app_main(void)")
        self.assertIn("bool configured_boot = g_app_runtime.config_valid && !g_app_runtime.safe_mode;", boot)
        self.assertIn("s_station_configured = configured_boot &&", boot)
        self.assertIn("schedule_fallback_ap()", station_branch)
        self.assertIn("set_setup_ap(INITIAL_AP_SSID)", recovery_branch)
        self.assertNotIn("schedule_fallback_ap()", recovery_branch)

    def test_unconfigured_web_recovery_is_limited_to_device_ap_clients(self):
        source = (ROOT / "main" / "web_server.c").read_text(encoding="utf-8")
        handler = c_function_body(source, "static esp_err_t maintenance_handler(")
        maintenance = (ROOT / "main" / "maintenance.c").read_text(encoding="utf-8")
        gated = c_function_body(maintenance, "cJSON *maintenance_handle_web_json(")
        allowed = gated.split("bool setup =", 1)[1].split(";", 1)[0]
        peer_check = c_function_body(source, "static bool recovery_client_on_device_ap(")

        self.assertIn("maintenance_handle_web_json(input, password,", handler)
        self.assertIn("g_app_runtime.safe_mode", allowed)
        self.assertIn("!g_app_runtime.config_valid", allowed)
        self.assertIn("g_app_runtime.ap_active", allowed)
        self.assertIn("on_setup_ap", allowed)
        self.assertIn("admin_password_matches(password)", gated)
        self.assertIn("recovery_client_on_device_ap(request)", handler)
        self.assertIn("struct sockaddr_storage peer", peer_check)
        self.assertIn("peer.ss_family == AF_INET", peer_check)
        self.assertIn("peer.ss_family == AF_INET6", peer_check)
        self.assertIn("IN6_IS_ADDR_V4MAPPED", peer_check)
        self.assertIn("sin6_addr.s6_addr[12]", peer_check)
        self.assertIn("0xFFFFFF00u) == 0xC0A80400u", peer_check)
        self.assertIn("getsockname(fd", peer_check)
        self.assertIn("ntohl(local_addr) != 0xC0A80401u", peer_check)
        self.assertIn('"config.save"', allowed)
        self.assertNotIn('"reboot"', allowed)
        self.assertNotIn('"config.reset"', allowed)
        physical = c_function_body(maintenance, "cJSON *maintenance_handle_json(")
        self.assertIn("handle_json(request)", physical)
        self.assertNotIn("admin_password_matches", physical)

    def test_log_snapshot_uses_heap_not_request_stack(self):
        source = (ROOT / "main" / "maintenance.c").read_text(encoding="utf-8")
        body = c_function_body(source, "static cJSON *logs_json(void)")

        self.assertIn("malloc(sizeof(s_log_ring))", body)
        self.assertNotIn("char snapshot[LOG_RING_COUNT][LOG_LINE_SIZE]", body)
        self.assertIn("free(snapshot)", body)

    def test_config_load_uses_heap_scratch_instead_of_large_stack_copies(self):
        source = (ROOT / "main" / "config_store.c").read_text(encoding="utf-8")
        body = c_function_body(source, "esp_err_t config_store_load(fw_config_t *config)")

        self.assertIn("fw_config_t *candidate = malloc(sizeof(*candidate));", body)
        self.assertNotIn("fw_config_t a", body)
        self.assertNotIn("fw_config_t b", body)
        self.assertIn("return ESP_ERR_NO_MEM", body)
        self.assertIn("free(candidate)", body)

    def test_ota_confirmation_waits_for_required_services(self):
        source = (ROOT / "main" / "app_main.c").read_text(encoding="utf-8")
        body = c_function_body(source, "void app_main(void)")
        gate = c_block_after(body, "if (services_ready)")

        self.assertIn("maintenance_init(&g_fw_config)", body)
        self.assertNotIn("maintenance_ready", body)
        readiness = body.split("bool services_ready =", 1)[1].split(";", 1)[0]
        self.assertIn("g_app_runtime.config_valid", readiness)
        self.assertIn("!g_app_runtime.safe_mode", readiness)
        self.assertIn("g_app_runtime.web_available", readiness)
        self.assertIn("g_app_runtime.wifi_connected || g_app_runtime.ap_active", readiness)
        self.assertIn("!modem_required || g_app_runtime.modem_available", readiness)
        modem_gate = body.split("bool modem_required =", 1)[1].split(";", 1)[0]
        self.assertIn("configured_boot", modem_gate)
        self.assertIn('strcmp(g_fw_config.mode, "wifi") != 0', modem_gate)
        self.assertIn("esp_ota_mark_app_valid_cancel_rollback()", gate)

    def test_boot_guard_clears_only_after_successful_health_confirmation(self):
        app_source = (ROOT / "main" / "app_main.c").read_text(encoding="utf-8")
        body = c_function_body(app_source, "void app_main(void)")
        healthy_block = c_block_after(body, "if (services_ready && ota_confirmation_ready)")
        self.assertIn("boot_guard_mark_healthy()", healthy_block)
        self.assertEqual(body.count("boot_guard_mark_healthy()"), 1)

    def test_unhealthy_restart_keeps_failure_count_across_reset_reasons(self):
        source = (ROOT / "main" / "boot_guard.c").read_text(encoding="utf-8")
        body = c_function_body(source, "bool boot_guard_begin(void)")

        self.assertNotIn("esp_reset_reason", body)
        self.assertIn("if (s_boot_state.magic != BOOT_GUARD_MAGIC)", body)
        self.assertIn("if (s_boot_state.pending_start && s_boot_state.failed_starts < UINT32_MAX)", body)
        self.assertIn("++s_boot_state.failed_starts", body)
        self.assertIn("return s_boot_state.failed_starts >= BOOT_FAILURE_LIMIT", body)


if __name__ == "__main__":
    unittest.main()
