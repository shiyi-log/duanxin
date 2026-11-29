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
        cls.monitor_client = (ROOT / "main" / "monitor_client.c").read_text(encoding="utf-8")
        cls.web_server = (ROOT / "main" / "web_server.c").read_text(encoding="utf-8")
        cls.config = (ROOT / "main" / "fw_config.c").read_text(encoding="utf-8")
        cls.config_store = (ROOT / "main" / "config_store.c").read_text(encoding="utf-8")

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

    def test_feishu_and_dingtalk_signatures_use_distinct_wire_contracts(self):
        feishu_and_dingtalk = c_function_body(
            self.service,
            "static provider_result_t send_chat_webhook(",
        )
        dingtalk_signer = c_function_body(
            self.service,
            "static bool append_signature_query(",
        )

        feishu_branch = feishu_and_dingtalk.split(
            'strcmp(format, "feishu") == 0', 1
        )[1].split("} else if", 1)[0]
        self.assertIn('snprintf(string_to_sign, sizeof(string_to_sign), "%s\\n%s", timestamp,', feishu_branch)
        self.assertIn(
            'make_base64_hmac(string_to_sign, (const unsigned char *)"", 0,',
            feishu_branch,
        )
        self.assertIn('cJSON_AddStringToObject(request, "timestamp", timestamp)', feishu_branch)
        self.assertIn('cJSON_AddStringToObject(request, "sign", signed_url)', feishu_branch)
        self.assertIn("request_url = signed_url", feishu_and_dingtalk)
        self.assertIn("if (milliseconds) timestamp *= 1000ULL", dingtalk_signer)
        self.assertIn('(const unsigned char *)secret, secret_length', dingtalk_signer)
        self.assertIn('(const unsigned char *)sign_input', dingtalk_signer)
        self.assertIn('"%s%stimestamp=%s&sign="', dingtalk_signer)
        self.assertIn('config->dingtalk_sign_secret, true', self.service)

    def test_smtp_provider_is_dispatched_without_exposing_credentials(self):
        smtp_provider = c_function_body(self.service, "static provider_result_t send_smtp(")
        send = c_function_body(self.service, "esp_err_t notification_service_send(")
        cmake = (ROOT / "main" / "CMakeLists.txt").read_text(encoding="utf-8")
        smtp_source = (ROOT / "main" / "notification_smtp.c").read_text(encoding="utf-8")
        smtp_send = c_function_body(smtp_source, "esp_err_t notification_smtp_send(")

        self.assertIn("notification_smtp_send(config, title, body, &smtp_code)", smtp_provider)
        self.assertIn('.name = "smtp"', smtp_provider)
        self.assertIn('"SMTP delivery failed"', smtp_provider)
        self.assertIn("text_present(config->smtp_host)", send)
        self.assertIn('strcmp(config->smtp_port, "465") != 0', send)
        self.assertIn("provider_result_t provider = send_smtp(config, title, body)", send)
        self.assertIn('"notification_smtp.c"', cmake)
        self.assertIn('memcmp(config->smtp_port, "465", 3) != 0', smtp_send)
        self.assertLess(
            smtp_send.index('memcmp(config->smtp_port, "465", 3) != 0'),
            smtp_send.index("connection.tls = esp_tls_init()"),
        )

    def test_schema_one_nvs_blob_is_migrated_without_dropping_legacy_fields(self):
        migration = c_function_body(self.config_store, "static void migrate_v1_config(")
        read_slot = c_function_body(self.config_store, "static bool read_slot(")

        self.assertIn("fw_config_v1_t", self.config_store)
        self.assertIn("if (size == sizeof(fw_config_v1_t))", read_slot)
        self.assertIn("old->schema == 1", read_slot)
        self.assertIn("old->crc32 == config_v1_crc(old)", read_slot)
        self.assertIn("migrate_v1_config(old, config)", read_slot)
        self.assertIn("config->generation = old->generation", migration)
        for field in (
            "pushplus_token",
            "gotify_token",
            "telegram_bot_token",
            "server_url",
            "server_token",
        ):
            self.assertIn(f"old->{field}", migration)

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
        for secret in (
            "smtp_password",
            "pushplus_token",
            "gotify_token",
            "telegram_bot_token",
            "chat_id",
            "feishu_sign_secret",
            "dingtalk_sign_secret",
            "bark_device_key",
            "serverchan_url",
            "custom_webhook_token",
        ):
            self.assertNotIn(secret, add_result)

        self.assertIn('"configured"', send)
        self.assertIn('"succeeded"', send)
        self.assertIn('"sent"', send)
        self.assertIn('"providers"', send)
        self.assertIn("provider.response_valid", send)
        self.assertIn("if (configured == 0) return ESP_ERR_NOT_FOUND", send)
        self.assertIn("return ESP_OK", send)
        self.assertNotIn("return succeeded > 0 ? ESP_OK : ESP_FAIL", send)

    def test_serverchan_accepts_sendkey_and_keeps_secret_out_of_results(self):
        helper = c_function_body(self.service, "static bool serverchan_send_url(")
        sender = c_function_body(self.service, "static provider_result_t send_serverchan(")
        self.assertIn('"https://sctapi.ftqq.com/%s.send"', helper)
        self.assertIn('strncmp(configured_value, "https://", 8) == 0', helper)
        self.assertIn("safe_serverchan_send_key(configured_value)", helper)
        self.assertIn('"Server 酱 requires a SendKey or HTTPS send URL"', sender)
        self.assertIn('send_json_provider("serverchan", url, request', sender)

    def test_token_and_authorization_temporary_buffers_are_cleared(self):
        pushplus = c_function_body(self.service, "static provider_result_t send_pushplus(")
        custom = c_function_body(self.service, "static provider_result_t send_custom_webhook(")
        telegram = c_function_body(self.service, "static provider_result_t send_telegram(")

        self.assertIn('secret_json_text(request, "token")', pushplus)
        self.assertIn("memset(json, 0, strlen(json))", pushplus)
        self.assertIn("memset(authorization, 0, sizeof(authorization))", custom)
        self.assertIn("memset(url, 0, sizeof(url))", telegram)

    def test_notify_test_is_disabled_and_network_access_still_requires_admin(self):
        notify = c_function_body(self.maintenance, "static cJSON *notify_test_response(")
        web_gate = c_function_body(
            self.maintenance,
            "cJSON *maintenance_handle_web_json(",
        )
        web_handler = c_function_body(self.web_server, "static esp_err_t maintenance_handler(")
        password_reader = c_function_body(self.web_server, "static bool read_admin_password(")

        self.assertIn("monitoring console", notify)
        self.assertNotIn("notification_service_start", notify)

        setup_allowlist = web_gate.split("bool setup =", 1)[1].split(";", 1)[0]
        self.assertNotIn('"notify.test"', setup_allowlist)
        notify_gate = c_function_body(web_gate, "if (is_notify_test_request(request))")
        self.assertIn("admin_password_matches(password)", notify_gate)
        self.assertIn("*permitted = allowed", notify_gate)
        self.assertIn("return allowed ? notify_test_response(request) : NULL", notify_gate)
        self.assertIn('"X-Admin-Password"', password_reader)
        self.assertIn("maintenance_handle_web_json(input, password,", web_handler)
        self.assertIn("if (!permitted)", web_handler)
        self.assertIn("HTTPD_401_UNAUTHORIZED", web_handler)

    def test_disabled_notify_test_never_dispatches_from_firmware(self):
        network_entry = c_function_body(
            self.maintenance,
            "cJSON *maintenance_handle_web_json(",
        )
        network_notify = c_function_body(network_entry, "if (is_notify_test_request(request))")
        usb_entry = c_function_body(self.maintenance, "cJSON *maintenance_handle_json(")
        usb_notify = c_function_body(usb_entry, "if (is_notify_test_request(request))")

        self.assertLess(network_entry.index("xSemaphoreTake"), network_entry.index("if (is_notify_test_request(request))"))
        self.assertLess(network_notify.index("xSemaphoreGive"), network_notify.index("notify_test_response"))
        self.assertNotIn("notification_service_start", network_notify)
        self.assertNotIn("notification_service_start", usb_notify)
        self.assertIn("admin_password_matches(password)", network_notify)
        self.assertIn("notify_test_response(request)", usb_notify)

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
        self.assertIn("notify_test_response(request)", usb_entry)
        self.assertNotIn("admin_password_matches", usb_entry)
        self.assertNotIn("maintenance_handle_web_json", cli)

    def test_both_device_ui_scripts_leave_channel_testing_to_monitoring_console(self):
        web_script = (ROOT / "web" / "app.js").read_text(encoding="utf-8")
        usb_script = (ROOT / "tools" / "usb_panel" / "static" / "app.js").read_text(encoding="utf-8")

        self.assertNotIn("notify.test", web_script)
        self.assertNotIn("notify.test", usb_script)
        self.assertNotIn("notification-test-button", (ROOT / "web" / "index.html").read_text(encoding="utf-8"))
        self.assertNotIn("notification-test-button", (ROOT / "tools" / "usb_panel" / "static" / "index.html").read_text(encoding="utf-8"))

    def test_monitor_enrollment_clears_legacy_only_after_verified_heartbeat_and_commit(self):
        enroll = c_function_body(self.monitor_client, "esp_err_t monitor_client_enroll(")
        response = c_function_body(self.maintenance, "static cJSON *monitor_enroll_response(")
        maintenance = c_function_body(self.maintenance, "static cJSON *monitor_enroll_response(")

        self.assertIn("fw_config_to_json(config, true)", enroll)
        self.assertIn("*paired = *config", enroll)
        heartbeat = enroll.index('http_request(paired, "/api/device/heartbeat"')
        self.assertNotIn("fw_config_clear_legacy_notifications", enroll)
        mark_enrolled = enroll.index("if (err == ESP_OK) paired->monitor_enrolled = true", heartbeat)
        self.assertLess(heartbeat, mark_enrolled)
        self.assertIn('"legacy_credentials_cleared"', response)
        self.assertIn('"monitor_enrolled"', response)
        self.assertLess(response.index("monitor_client_enroll("), response.rindex("maintenance_config_commit(original, paired)"))
        save_pending = maintenance.index("err = maintenance_config_commit(original, paired)")
        call_enroll = maintenance.index("monitor_client_enroll(original, code->valuestring, recover_pending, paired)")
        self.assertLess(save_pending, call_enroll)
        self.assertIn("bool recover_pending = paired->device_id[0] && paired->device_key[0] && !paired->monitor_enrolled", maintenance)
        clear = maintenance.index("fw_config_clear_legacy_notifications(paired)")
        final_commit = maintenance.rindex("maintenance_config_commit(original, paired)")
        confirmed = maintenance.index('"legacy_credentials_cleared"')
        self.assertLess(call_enroll, clear)
        self.assertLess(clear, final_commit)
        self.assertLess(final_commit, confirmed)
        self.assertIn("if (err == ESP_OK) fw_config_clear_legacy_notifications(paired)", maintenance)
        self.assertIn("Before verification, legacy credentials are retained", maintenance)

    def test_legacy_notification_presence_covers_all_channel_fields(self):
        has_legacy = c_function_body(self.config, "bool fw_config_has_legacy_notifications(")
        fields = (
            "smtp_host", "smtp_user", "smtp_password", "smtp_to",
            "pushplus_token", "gotify_url", "gotify_token", "telegram_bot_token",
            "telegram_chat_id", "server_url", "server_token", "feishu_webhook_url",
            "feishu_sign_secret", "dingtalk_webhook_url", "dingtalk_sign_secret",
            "wecom_webhook_url", "bark_url", "bark_device_key", "serverchan_url",
            "custom_webhook_url", "custom_webhook_token",
        )
        for field in fields:
            self.assertIn(f"config->{field}[0]", has_legacy)

    def test_smtp_default_port_does_not_make_empty_channel_look_partial(self):
        for script_path in (
            ROOT / "web" / "app.js",
            ROOT / "tools" / "usb_panel" / "static" / "app.js",
        ):
            script = script_path.read_text(encoding="utf-8")
            self.assertIn(
                '{id: "smtp", name: "QQ 邮箱（SMTP）", required: ["smtp_host", "smtp_user", "smtp_password", "smtp_to"]}',
                script,
            )

    def test_network_config_read_masks_provider_credentials(self):
        fields = c_function_body(self.config, "static size_t string_fields(")
        to_json = c_function_body(self.config, "cJSON *fw_config_to_json(")
        handle_json = c_function_body(self.maintenance, "static cJSON *handle_json(")

        for key in (
            "smtp_password",
            "pushplus_token",
            "gotify_token",
            "telegram_bot_token",
            "feishu_webhook_url",
            "feishu_sign_secret",
            "dingtalk_webhook_url",
            "dingtalk_sign_secret",
            "wecom_webhook_url",
            "bark_device_key",
            "serverchan_url",
            "custom_webhook_url",
            "custom_webhook_token",
        ):
            self.assertIn(
                f'{{"{key}", config->{key}, sizeof(config->{key}), true}}',
                fields,
            )

        self.assertIn("fields[i].secret && !include_secrets", to_json)
        self.assertIn("cJSON_AddNullToObject(root, fields[i].key)", to_json)
        self.assertIn('"config.get") == 0) return make_response(request, true, fw_config_to_json(s_config, false)', handle_json)
        self.assertIn('"config.export") == 0) return make_response(request, true, fw_config_to_json(s_config, true)', handle_json)


if __name__ == "__main__":
    unittest.main()
