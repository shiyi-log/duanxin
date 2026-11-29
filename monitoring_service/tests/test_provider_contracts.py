import asyncio
import base64
import hashlib
import hmac
import json
import unittest
from unittest.mock import patch
from urllib.parse import parse_qs, urlparse

import httpx

from service import providers


def provider_response(request: httpx.Request, fail_custom: bool = False) -> httpx.Response:
    if request.url.host == "notify.example" and fail_custom:
        return httpx.Response(503, json={"error": "offline"}, request=request)
    if request.url.host in {"oapi.dingtalk.com", "qyapi.weixin.qq.com"}:
        body = {"errcode": 0}
    elif request.url.host == "api.telegram.org":
        body = {"ok": True}
    elif request.url.host == "api.day.app":
        body = {"code": 200}
    elif request.url.host == "www.pushplus.plus":
        body = {"code": "200"}
    elif request.url.host == "sctapi.ftqq.com":
        body = {"code": 0}
    elif request.url.host == "gotify.example":
        body = {"id": 1}
    elif request.url.host == "open.feishu.cn":
        body = {"code": 0}
    else:
        body = {"ok": True}
    return httpx.Response(200, json=body, request=request)


class ProviderContractTests(unittest.IsolatedAsyncioTestCase):
    async def test_all_channels_fan_out_with_expected_request_shapes(self):
        requests: list[httpx.Request] = []

        async def handler(request: httpx.Request) -> httpx.Response:
            requests.append(request)
            return provider_response(request)

        config = {
            "feishu_webhook_url": "https://open.feishu.cn/open-apis/bot/v2/hook/test",
            "dingtalk_webhook_url": "https://oapi.dingtalk.com/robot/send?access_token=test",
            "wecom_webhook_url": "https://qyapi.weixin.qq.com/cgi-bin/webhook/send?key=test",
            "smtp_host": "smtp.example", "smtp_user": "from@example.com",
            "smtp_password": "mail-secret", "smtp_to": "to@example.com",
            "custom_webhook_url": "https://notify.example/hook", "custom_webhook_token": "test-token",
            "telegram_bot_token": "test-bot-token", "telegram_chat_id": "42",
            "bark_url": "https://api.day.app", "bark_device_key": "device-key",
            "pushplus_token": "push-token",
            "serverchan_url": "SCT.test-key",
            "gotify_url": "https://gotify.example", "gotify_token": "gotify-token",
        }
        transport = httpx.MockTransport(handler)
        async with httpx.AsyncClient(transport=transport, follow_redirects=False) as client:
            with patch.object(providers, "_send_smtp", return_value=providers.DeliveryResult("smtp", True, 250, "accepted")):
                results = await providers.dispatch(config, "标题", "消息正文", client=client)

        self.assertEqual({result.channel for result in results}, set(providers.configured_channels(config)))
        self.assertEqual(len(results), 10)
        self.assertTrue(all(result.ok for result in results))
        self.assertEqual(len(requests), 9)
        by_host = {request.url.host: request for request in requests}
        self.assertEqual(json.loads(by_host["open.feishu.cn"].content)["content"]["text"], "标题\n消息正文")
        self.assertEqual(json.loads(by_host["oapi.dingtalk.com"].content)["msgtype"], "text")
        self.assertEqual(json.loads(by_host["qyapi.weixin.qq.com"].content)["msgtype"], "text")
        self.assertEqual(by_host["notify.example"].headers["authorization"], "Bearer test-token")
        self.assertEqual(json.loads(by_host["api.telegram.org"].content)["chat_id"], "42")
        self.assertEqual(by_host["api.day.app"].url.raw_path, b"/device-key/%E6%A0%87%E9%A2%98/%E6%B6%88%E6%81%AF%E6%AD%A3%E6%96%87")
        self.assertEqual(json.loads(by_host["www.pushplus.plus"].content)["token"], "push-token")
        self.assertEqual(by_host["sctapi.ftqq.com"].url.path, "/SCT.test-key.send")
        self.assertEqual(json.loads(by_host["gotify.example"].content)["message"], "消息正文")

    async def test_dingtalk_signature_is_url_encoded_once(self):
        captured: list[httpx.Request] = []

        async def handler(request: httpx.Request) -> httpx.Response:
            captured.append(request)
            return httpx.Response(200, json={"errcode": 0}, request=request)

        timestamp_ms = 1_700_000_000_123
        secret = "test-signing-secret"
        with patch.object(providers.time, "time", return_value=timestamp_ms / 1000):
            async with httpx.AsyncClient(transport=httpx.MockTransport(handler)) as client:
                result = await providers.send_channel("dingtalk", {
                    "dingtalk_webhook_url": "https://oapi.dingtalk.com/robot/send?access_token=token",
                    "dingtalk_sign_secret": secret,
                }, "title", "body", client)

        self.assertTrue(result.ok)
        request = captured[0]
        query = parse_qs(urlparse(str(request.url)).query)
        raw = f"{timestamp_ms}\n{secret}".encode()
        expected = base64.b64encode(hmac.new(secret.encode(), raw, hashlib.sha256).digest()).decode()
        self.assertEqual(query["timestamp"], [str(timestamp_ms)])
        self.assertEqual(query["sign"], [expected])
        self.assertIn("access_token=token", request.url.query.decode())

    async def test_one_channel_failure_is_isolated_from_other_channels(self):
        requests: list[httpx.Request] = []

        async def handler(request: httpx.Request) -> httpx.Response:
            requests.append(request)
            return provider_response(request, fail_custom=True)

        config = {
            "bark_url": "https://api.day.app",
            "bark_device_key": "legacy-key",
            "custom_webhook_url": "https://notify.example/hook",
        }
        async with httpx.AsyncClient(transport=httpx.MockTransport(handler)) as client:
            results = await providers.dispatch(config, "title", "body", client=client)

        by_channel = {result.channel: result for result in results}
        self.assertFalse(by_channel["custom"].ok)
        self.assertEqual(by_channel["custom"].status_code, 503)
        self.assertTrue(by_channel["bark"].ok)
        self.assertEqual(len(requests), 2)
        bark = next(request for request in requests if request.url.host == "api.day.app")
        self.assertEqual(bark.url.path, "/legacy-key/title/body")

    async def test_bark_sender_uses_default_when_url_is_missing(self):
        captured: list[httpx.Request] = []

        async def handler(request: httpx.Request) -> httpx.Response:
            captured.append(request)
            return provider_response(request)

        async with httpx.AsyncClient(transport=httpx.MockTransport(handler)) as client:
            result = await providers.send_channel("bark", {"bark_device_key": "legacy-key"}, "title", "body", client)

        self.assertTrue(result.ok)
        self.assertEqual(captured[0].url.host, "api.day.app")
        self.assertEqual(captured[0].url.path, "/legacy-key/title/body")

    async def test_missing_success_codes_are_never_reported_as_accepted(self):
        config = {"feishu_webhook_url": "https://example.test/hook", "dingtalk_webhook_url": "https://example.test/hook",
                  "wecom_webhook_url": "https://example.test/hook", "bark_device_key": "fake", "serverchan_url": "SCT.fake"}
        for content in (b"", b"{}", b'{"unrelated": true}'):
            async def handler(request):
                return httpx.Response(200, content=content, request=request)
            async with httpx.AsyncClient(transport=httpx.MockTransport(handler)) as client:
                for channel in ("feishu", "dingtalk", "wecom", "bark", "serverchan"):
                    with self.subTest(channel=channel, content=content):
                        result = await providers.send_channel(channel, config, "title", "body", client)
                        self.assertFalse(result.ok)

    async def test_invalid_json_response_is_reported_as_provider_rejection(self):
        async def handler(request: httpx.Request) -> httpx.Response:
            return httpx.Response(200, text="not-json", request=request)

        async with httpx.AsyncClient(transport=httpx.MockTransport(handler)) as client:
            result = await providers.send_channel("telegram", {
                "telegram_bot_token": "test-token", "telegram_chat_id": "42",
            }, "title", "body", client)

        self.assertFalse(result.ok)
        self.assertEqual(result.status_code, 200)
        self.assertEqual(result.detail, "provider response was not accepted")


if __name__ == "__main__":
    unittest.main()
