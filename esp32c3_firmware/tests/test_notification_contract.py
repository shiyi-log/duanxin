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


class NotificationContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.service = (ROOT / "main" / "notification_service.c").read_text(encoding="utf-8")
        cls.maintenance = (ROOT / "main" / "maintenance.c").read_text(encoding="utf-8")
        cls.web_server = (ROOT / "main" / "web_server.c").read_text(encoding="utf-8")
        cls.config = (ROOT / "main" / "fw_config.c").read_text(encoding="utf-8")

    def test_invalid_or_oversized_text_is_rejected_before_provider_calls(self):
        body = c_function_body(self.service, "esp_err_t notification_service_send(")
        first_provider_call = body.index("send_pushplus(")

        self.assertIn("if (!config || !title || !body || !result)", body[:first_provider_call])
        self.assertIn("if (!title[0] || !body[0])", body[:first_provider_call])
        self.assertIn("strlen(title) >= NOTIFICATION_TITLE_MAX", body[:first_provider_call])
        self.assertIn("strlen(body) >= NOTIFICATION_BODY_MAX", body[:first_provider_call])

    def test_provider_requests_match_their_wire_contracts(self):
        pushplus = c_function_body(self.service, "static provider_result_t send_pushplus(")
        gotify = c_function_body(self.service, "static provider_result_t send_gotify(")
        telegram = c_function_body(self.service, "static provider_result_t send_telegram(")
        post = c_function_body(self.service, "static esp_err_t post_json(")
        gotify_url = c_function_body(self.service, "static bool gotify_message_url(")

        self.assertIn('"https://www.pushplus.plus/send"', pushplus)
        for field in ('"token"', '"title"', '"content"', '"template"'):
            self.assertIn(field, pushplus)
        self.assertIn('"https://www.pushplus.plus/send", json, NULL', pushplus)

        self.assertIn("gotify_message_url(config->gotify_url, url, sizeof(url))", gotify)
        self.assertIn('"message"', gotify)
        self.assertIn('"priority"', gotify)
        self.assertIn('post_json(url, json, "X-Gotify-Key", config->gotify_token', gotify)
        self.assertIn('strncmp(base_url, "https://", 8) != 0', gotify_url)
        self.assertIn('strncmp(url, "https://", 8) != 0', post)
        self.assertIn(".disable_auto_redirect = true", post)

        self.assertIn('"https://api.telegram.org/bot%s/sendMessage"', telegram)
        self.assertIn('"chat_id"', telegram)
        self.assertIn('"text"', telegram)

    def test_provider_response_json_is_validated_after_http_status(self):
        pushplus_validator = c_function_body(self.service, "static bool response_code_is_200(")
        telegram_validator = c_function_body(self.service, "static bool response_ok_true(")
        gotify_validator = c_function_body(self.service, "static bool response_gotify_message(")
        classifier = c_function_body(self.service, "static void classify_provider_result(")
        pushplus = c_function_body(self.service, "static provider_result_t send_pushplus(")
        gotify = c_function_body(self.service, "static provider_result_t send_gotify(")
        telegram = c_function_body(self.service, "static provider_result_t send_telegram(")

        self.assertIn('"code"', pushplus_validator)
        self.assertIn("code->valueint == 200", pushplus_validator)
        self.assertIn('strcmp(code->valuestring, "200") == 0', pushplus_validator)
        self.assertIn('"ok"', telegram_validator)
        self.assertIn("cJSON_IsTrue", telegram_validator)
        self.assertIn('"id"', gotify_validator)
        self.assertIn("cJSON_IsObject(root) && cJSON_IsNumber(id)", gotify_validator)

        self.assertIn("result->status_code < 200 || result->status_code >= 300", classifier)
        self.assertIn("result->response_valid = validate_response(capture)", classifier)
        self.assertIn('"provider response invalid"', classifier)
        self.assertIn("classify_provider_result(&result, &capture, response_code_is_200)", pushplus)
        self.assertIn("classify_provider_result(&result, &capture, response_gotify_message)", gotify)
        self.assertIn("classify_provider_result(&result, &capture, response_ok_true)", telegram)

    def test_provider_results_report_status_without_serializing_secrets(self):
        add_result = c_function_body(self.service, "static bool add_provider_result(")
        send = c_function_body(self.service, "esp_err_t notification_service_send(")

        self.assertIn('"provider"', add_result)
        self.assertIn('"ok"', add_result)
        self.assertIn('"status_code"', add_result)
        self.assertIn('"error"', add_result)
        for secret in ("pushplus_token", "gotify_token", "telegram_bot_token", "chat_id"):
            self.assertNotIn(secret, add_result)

        self.assertIn('"configured"', send)
        self.assertIn('"succeeded"', send)
        self.assertIn('"sent"', send)
        self.assertIn('"providers"', send)
        self.assertIn("provider.response_valid", send)
        self.assertIn("if (configured == 0) return ESP_ERR_NOT_FOUND", send)
        self.assertIn("return ESP_OK", send)
        self.assertNotIn("return succeeded > 0 ? ESP_OK : ESP_FAIL", send)

    def test_notify_test_is_network_admin_only_and_has_stable_response_paths(self):
        notify = c_function_body(self.maintenance, "static cJSON *notify_test_response(")
        web_gate = c_function_body(
            self.maintenance,
            "cJSON *maintenance_handle_web_json(",
        )
        web_handler = c_function_body(self.web_server, "static esp_err_t maintenance_handler(")
        password_reader = c_function_body(self.web_server, "static bool read_admin_password(")

        self.assertIn('"title"', notify)
        self.assertIn('"body"', notify)
        self.assertIn("notification_service_send(config, title, body, &data)", notify)
        self.assertIn('"no notification provider configured"', notify)
        self.assertNotIn('"all notification providers failed"', notify)
        self.assertNotIn("err == ESP_FAIL", notify)
        self.assertIn("return make_response(request, true, data, NULL)", notify)

        setup_allowlist = web_gate.split("bool setup =", 1)[1].split(";", 1)[0]
        self.assertNotIn('"notify.test"', setup_allowlist)
        notify_gate = c_function_body(web_gate, "if (is_notify_test_request(request))")
        self.assertIn("admin_password_matches(password)", notify_gate)
        self.assertIn("*permitted = allowed", notify_gate)
        self.assertIn("return allowed ? notify_test_response(request, &snapshot) : NULL", notify_gate)
        self.assertIn('"X-Admin-Password"', password_reader)
        self.assertIn("maintenance_handle_web_json(input, password,", web_handler)
        self.assertIn("if (!permitted)", web_handler)
        self.assertIn("HTTPD_401_UNAUTHORIZED", web_handler)

    def test_notification_releases_maintenance_mutex_and_uses_config_snapshot(self):
        network_entry = c_function_body(
            self.maintenance,
            "cJSON *maintenance_handle_web_json(",
        )
        network_notify = c_function_body(network_entry, "if (is_notify_test_request(request))")
        usb_entry = c_function_body(self.maintenance, "cJSON *maintenance_handle_json(")
        usb_notify = c_function_body(usb_entry, "if (is_notify_test_request(request))")

        self.assertIn("fw_config_t snapshot", network_notify)
        self.assertLess(network_entry.index("xSemaphoreTake"), network_entry.index("snapshot = *s_config"))
        self.assertLess(network_entry.index("snapshot = *s_config"), network_entry.index("xSemaphoreGive"))
        self.assertLess(network_entry.index("xSemaphoreGive"), network_entry.index("notify_test_response"))
        self.assertIn("fw_config_t snapshot", usb_notify)
        self.assertLess(usb_notify.index("xSemaphoreTake"), usb_notify.index("snapshot = *s_config"))
        self.assertLess(usb_notify.index("snapshot = *s_config"), usb_notify.index("xSemaphoreGive"))
        self.assertLess(usb_notify.index("xSemaphoreGive"), usb_notify.index("notify_test_response"))

        self.assertIn("admin_password_matches(password)", network_notify)
        self.assertIn("notify_test_response(request, &snapshot)", usb_notify)

    def test_usb_jsonl_entry_remains_available_without_web_password_gate(self):
        usb_entry = c_function_body(self.maintenance, "cJSON *maintenance_handle_json(")
        task = c_function_body(self.maintenance, "static void maintenance_task(")
        start = c_function_body(self.maintenance, "esp_err_t maintenance_usb_start(")
        cli_start = self.maintenance.index("static void cli_command(")
        task_start = self.maintenance.index("static void maintenance_task(")
        cli = self.maintenance[cli_start:task_start]

        self.assertIn("maintenance_handle_json(request)", cli)
        self.assertIn("cli_command(line)", task)
        self.assertIn("xTaskCreate(maintenance_task", start)
        self.assertIn("notify_test_response(request, &snapshot)", usb_entry)
        self.assertNotIn("admin_password_matches", usb_entry)
        self.assertNotIn("maintenance_handle_web_json", cli)

    def test_network_config_read_masks_provider_credentials(self):
        fields = c_function_body(self.config, "static size_t string_fields(")
        to_json = c_function_body(self.config, "cJSON *fw_config_to_json(")
        handle_json = c_function_body(self.maintenance, "static cJSON *handle_json(")

        for key in ("pushplus_token", "gotify_token", "telegram_bot_token"):
            field = fields[fields.index(f'"{key}"'):]
            field = field[:field.index("},") + 1]
            self.assertIn(", true", field)

        self.assertIn("fields[i].secret && !include_secrets", to_json)
        self.assertIn("cJSON_AddNullToObject(root, fields[i].key)", to_json)
        self.assertIn('"config.get") == 0) return make_response(request, true, fw_config_to_json(s_config, false)', handle_json)
        self.assertIn('"config.export") == 0) return make_response(request, true, fw_config_to_json(s_config, true)', handle_json)


if __name__ == "__main__":
    unittest.main()
