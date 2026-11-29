import json
import os
import tempfile
import unittest
from pathlib import Path

from cryptography.fernet import Fernet
from fastapi.testclient import TestClient

os.environ.setdefault("ADMIN_TOKEN", "unit-test-admin-token-keep-local")
os.environ.setdefault("DATA_ENCRYPTION_KEY", "MDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDAwMDA=")

from service.main import Settings, create_app
from service.providers import DeliveryResult


class RecordingDispatcher:
    def __init__(self):
        self.calls = []

    async def __call__(self, config, title, body):
        self.calls.append((config, title, body))
        return [DeliveryResult("custom", True, 200, "accepted")] if config.get("custom_webhook_url") else []


class MonitoringServiceTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.dispatcher = RecordingDispatcher()
        self.app = create_app(Settings(str(Path(self.temp.name) / "db.sqlite3"), "test-admin-token",
                                       Fernet.generate_key(), 3600), self.dispatcher)
        self.client_context = TestClient(self.app)
        self.client = self.client_context.__enter__()
        self.admin = {"Authorization": "Bearer test-admin-token"}

    def tearDown(self):
        self.client_context.__exit__(None, None, None)
        self.temp.cleanup()

    def enroll(self, notifications=None, heartbeat_sec=60):
        code = self.client.post("/api/admin/enrollments", headers=self.admin,
                                json={"expires_in_sec": 600}).json()["code"]
        response = self.client.post("/api/enroll", json={"code": code, "hardware_id": "board-01",
            "name": "Lab device", "heartbeat_sec": heartbeat_sec,
            "notifications": notifications or {"custom_webhook_url": "https://notify.example/hook", "custom_webhook_token": "secret"}})
        self.assertEqual(response.status_code, 200, response.text)
        credentials = response.json()
        headers = {"X-Device-ID": credentials["device_id"], "X-Device-Key": credentials["device_key"]}
        return credentials, headers

    def test_enrollment_code_is_one_time_and_device_secret_is_not_returned_again(self):
        code = self.client.post("/api/admin/enrollments", headers=self.admin, json={}).json()["code"]
        payload = {"code": code, "hardware_id": "board-02", "notifications": {}}
        first = self.client.post("/api/enroll", json=payload)
        second = self.client.post("/api/enroll", json=payload)
        self.assertEqual(first.status_code, 200)
        self.assertEqual(second.status_code, 401)
        listed = self.client.get("/api/admin/devices", headers=self.admin).json()
        self.assertNotIn("device_key", listed[0])
        self.assertNotIn("notifications", listed[0])
        self.assertEqual(listed[0]["state"], "unknown")
        self.assertIsNone(listed[0]["last_seen"])
        device = first.json()
        heartbeat = self.client.post("/api/device/heartbeat", headers={
            "X-Device-ID": device["device_id"], "X-Device-Key": device["device_key"]})
        self.assertEqual(heartbeat.status_code, 200)
        refreshed = self.client.get("/api/admin/devices", headers=self.admin).json()[0]
        self.assertEqual(refreshed["state"], "online")
        self.assertIsNotNone(refreshed["last_seen"])

    def test_enrollment_retry_is_idempotent_only_for_the_same_persisted_identity(self):
        code = self.client.post("/api/admin/enrollments", headers=self.admin, json={}).json()["code"]
        payload = {"code": code, "hardware_id": "board-retry", "device_id": "0123456789abcdef0123456789abcdef",
                   "device_key": "a" * 64, "notifications": {"pushplus_token": "migration-secret"}}
        first = self.client.post("/api/enroll", json=payload)
        retry = self.client.post("/api/enroll", json=payload)
        self.assertEqual(first.status_code, 200, first.text)
        self.assertEqual(retry.status_code, 200, retry.text)
        self.assertEqual(retry.json(), first.json())
        invalid_retry = self.client.post("/api/enroll", json={**payload, "hardware_id": "different-board"})
        self.assertEqual(invalid_retry.status_code, 401)

    def test_device_key_is_stored_hashed_and_notification_secrets_encrypted(self):
        credentials, _ = self.enroll()
        with self.app.state.db.connect() as connection:
            row = connection.execute("SELECT key_hash,notifications_enc FROM devices WHERE id=?",
                                     (credentials["device_id"],)).fetchone()
        self.assertNotEqual(row["key_hash"], credentials["device_key"])
        self.assertNotIn("secret", row["notifications_enc"])
        self.assertEqual(self.client.get("/api/admin/devices", headers=self.admin).json()[0]["channels"][4]["configured"], True)

    def test_legacy_bark_key_migration_adds_default_service_url(self):
        credentials, _ = self.enroll(notifications={"bark_device_key": "legacy-bark-key"})
        response = self.client.get(f"/api/admin/devices/{credentials['device_id']}", headers=self.admin)
        self.assertEqual(response.status_code, 200)
        device = response.json()
        self.assertEqual(device["notifications"]["bark_url"], "https://api.day.app")
        bark = next(channel for channel in device["channels"] if channel["id"] == "bark")
        self.assertTrue(bark["configured"])

    def test_keepalive_url_rejects_credentials_and_fragments(self):
        code = self.client.post("/api/admin/enrollments", headers=self.admin, json={}).json()["code"]
        for url in ("https://user:pass@example.com/health", "https://example.com/health#fragment"):
            response = self.client.post("/api/enroll", json={"code": code, "hardware_id": "board-url",
                "keepalive_url": url})
            self.assertEqual(response.status_code, 422, response.text)

    def test_keepalive_url_must_fit_firmware_buffer_and_have_valid_port(self):
        code = self.client.post("/api/admin/enrollments", headers=self.admin, json={}).json()["code"]
        for url in ("https://example.com/" + "x" * 180, "https://example.com/" + "中" * 60,
                    "https://example.com:70000/", "https://example.com:/a b", "https://[bad/", "https://example.com/\r\nHeader: injected"):
            with self.subTest(url=url):
                response = self.client.post("/api/enroll", json={"code": code, "hardware_id": "board-url", "keepalive_url": url})
                self.assertEqual(response.status_code, 422, response.text)

    def test_invalid_unicode_admin_credentials_are_denied_not_server_errors(self):
        response = self.client.post("/api/admin/login", json={"password": "错误密钥"})
        self.assertEqual(response.status_code, 401)

    def test_default_smtp_port_and_url_only_channels_have_consistent_status(self):
        credentials, _ = self.enroll(notifications={"smtp_host": "smtp.example", "smtp_user": "sender@example.com",
            "smtp_password": "test-only", "smtp_to": "receiver@example.com", "feishu_webhook_url": "https://example.test/hook"})
        view = self.client.get(f"/api/admin/devices/{credentials['device_id']}", headers=self.admin).json()
        status = {channel["id"]: channel for channel in view["channels"]}
        self.assertTrue(status["smtp"]["configured"])
        self.assertTrue(status["feishu"]["configured"])
        self.assertTrue(status["feishu"]["has_secret"])
        self.assertNotIn("test-only", json.dumps(view))

    def test_admin_device_updates_preserve_secrets_until_explicitly_cleared(self):
        credentials, _ = self.enroll(notifications={"smtp_host": "smtp.example.com", "smtp_user": "sender@example.com",
            "smtp_password": "preserve-me", "smtp_to": "receiver@example.com"})
        path = f"/api/admin/devices/{credentials['device_id']}"
        body = {"name": "Renamed device", "heartbeat_sec": 60, "keepalive_url": "", "keepalive_sec": 86400,
                "notifications": {"smtp_host": "smtp2.example.com"}}
        updated = self.client.put(path, headers=self.admin, json=body)
        self.assertEqual(updated.status_code, 200, updated.text)
        detail = self.client.get(path, headers=self.admin).json()
        self.assertEqual(detail["notifications"]["smtp_host"], "smtp2.example.com")
        self.assertIn("smtp_password", detail["notification_secrets_configured"])

        cleared = self.client.put(path, headers=self.admin, json={**body, "clear_secrets": ["smtp_password"]})
        self.assertEqual(cleared.status_code, 200, cleared.text)
        detail = self.client.get(path, headers=self.admin).json()
        self.assertNotIn("smtp_password", detail["notification_secrets_configured"])

    def test_event_is_authenticated_idempotent_and_dispatched_once(self):
        credentials, headers = self.enroll()
        payload = {"event_id": "boot-1-call-1", "kind": "call.incoming", "title": "来电", "body": "号码 +8613800000000"}
        denied = self.client.post("/api/device/events", json=payload)
        first = self.client.post("/api/device/events", headers=headers, json=payload)
        duplicate = self.client.post("/api/device/events", headers=headers, json=payload)
        self.assertEqual(denied.status_code, 401)
        self.assertEqual(first.status_code, 200)
        self.assertFalse(first.json()["duplicate"])
        self.assertTrue(duplicate.json()["duplicate"])
        self.assertEqual(len(self.dispatcher.calls), 1)
        with self.app.state.db.connect() as connection:
            stored = connection.execute("SELECT body FROM events WHERE source_event_id=?", (payload["event_id"],)).fetchone()
        self.assertNotIn("+8613800000000", stored["body"])
        self.assertTrue(stored["body"].startswith("fernet:v1:"))
        events = self.client.get(f"/api/admin/devices/{credentials['device_id']}/events", headers=self.admin).json()
        self.assertEqual(events[0]["body"], payload["body"])
        summary = self.client.get("/api/admin/summary", headers=self.admin).json()
        self.assertEqual(summary["recent_events"][0]["body"], payload["body"])

    def test_offline_transition_only_dispatches_once_and_heartbeat_recovers(self):
        credentials, headers = self.enroll(heartbeat_sec=60)
        with self.app.state.db.connect() as connection:
            connection.execute("UPDATE devices SET last_seen=?,state='online' WHERE id=?",
                ("2024-01-01T00:00:00+00:00", credentials["device_id"]))
        self.client.portal.call(self.app.state.scan_offline_devices)
        with self.app.state.db.connect() as connection:
            row = connection.execute("SELECT state FROM devices WHERE id=?", (credentials["device_id"],)).fetchone()
        self.assertEqual(row["state"], "offline")
        self.assertEqual(self.dispatcher.calls[-1][1], "设备离线")
        self.client.portal.call(self.app.state.scan_offline_devices)
        self.assertEqual(len(self.dispatcher.calls), 1)
        response = self.client.post("/api/device/heartbeat", headers=headers)
        self.assertEqual(response.status_code, 200)
        self.assertEqual(response.json()["heartbeat_sec"], 60)
        self.assertEqual([call[1] for call in self.dispatcher.calls], ["设备离线", "设备恢复在线"])

    def test_provider_inventory_does_not_expose_secrets(self):
        self.enroll()
        row = self.client.get("/api/admin/devices", headers=self.admin).json()[0]
        serialized = json.dumps(row, ensure_ascii=False)
        self.assertNotIn("custom_webhook_token", serialized)
        self.assertTrue(row["channels"][4]["has_secret"])


if __name__ == "__main__":
    unittest.main()
