from __future__ import annotations

import asyncio
import base64
import hashlib
import hmac
import json
import smtplib
import ssl
import time
from dataclasses import dataclass
from email.message import EmailMessage
from typing import Any
from urllib.parse import quote, urlencode, urlparse, urlunparse

import httpx


TIMEOUT = httpx.Timeout(10.0, connect=5.0)


@dataclass
class DeliveryResult:
    channel: str
    ok: bool
    status_code: int | None = None
    detail: str = ""


def _https_url(value: str, field: str = "URL") -> str:
    parsed = urlparse(value)
    if parsed.scheme != "https" or not parsed.hostname or parsed.username or parsed.password:
        raise ValueError(f"{field} must be an HTTPS URL without embedded credentials")
    return value


def _result(channel: str, response: httpx.Response, valid: bool = True) -> DeliveryResult:
    if not 200 <= response.status_code < 300:
        return DeliveryResult(channel, False, response.status_code, "provider rejected request")
    if not valid:
        return DeliveryResult(channel, False, response.status_code, "provider response was not accepted")
    return DeliveryResult(channel, True, response.status_code, "accepted")


def _response_json(response: httpx.Response) -> Any:
    if not response.content:
        return {}
    try:
        return response.json()
    except (json.JSONDecodeError, UnicodeDecodeError, ValueError):
        return None


async def _post_json(client: httpx.AsyncClient, channel: str, url: str,
                     data: dict[str, Any], headers: dict[str, str] | None = None,
                     valid: bool = True) -> DeliveryResult:
    response = await client.post(_https_url(url), json=data, headers=headers or {})
    return _result(channel, response, valid)


def _send_smtp(config: dict[str, str], title: str, body: str) -> DeliveryResult:
    host = config.get("smtp_host", "").strip()
    user = config.get("smtp_user", "").strip()
    password = config.get("smtp_password", "")
    target = config.get("smtp_to", "").strip()
    port = int(config.get("smtp_port", "465") or "465")
    sender = config.get("smtp_from", "").strip() or user
    if not all((host, user, password, target, sender)) or not 1 <= port <= 65535:
        raise ValueError("SMTP settings are incomplete")
    message = EmailMessage()
    message["Subject"] = title
    message["From"] = sender
    message["To"] = target
    message.set_content(body)
    context = ssl.create_default_context()
    if port == 465:
        with smtplib.SMTP_SSL(host, port, timeout=10, context=context) as server:
            server.login(user, password)
            server.send_message(message)
    else:
        with smtplib.SMTP(host, port, timeout=10) as server:
            server.ehlo()
            server.starttls(context=context)
            server.ehlo()
            server.login(user, password)
            server.send_message(message)
    return DeliveryResult("smtp", True, 250, "accepted")


def configured_channels(config: dict[str, Any]) -> list[str]:
    mapping = {
        "feishu": ("feishu_webhook_url",),
        "dingtalk": ("dingtalk_webhook_url",),
        "wecom": ("wecom_webhook_url",),
        "smtp": ("smtp_host", "smtp_user", "smtp_password", "smtp_to"),
        "custom": ("custom_webhook_url",),
        "telegram": ("telegram_bot_token", "telegram_chat_id"),
        "bark": ("bark_url", "bark_device_key"),
        "pushplus": ("pushplus_token",),
        "serverchan": ("serverchan_url",),
        "gotify": ("gotify_url", "gotify_token"),
    }
    return [name for name, keys in mapping.items() if all(str(config.get(key, "")).strip() for key in keys)]


async def send_channel(channel: str, config: dict[str, str], title: str,
                       body: str, client: httpx.AsyncClient | None = None) -> DeliveryResult:
    owns_client = client is None
    http = client or httpx.AsyncClient(timeout=TIMEOUT, follow_redirects=False)
    try:
        if channel == "smtp":
            result = await asyncio.to_thread(_send_smtp, config, title, body)
        elif channel == "feishu":
            url = _https_url(config["feishu_webhook_url"], "Feishu webhook")
            payload: dict[str, Any] = {"msg_type": "text", "content": {"text": f"{title}\n{body}"}}
            secret = config.get("feishu_sign_secret", "")
            if secret:
                timestamp = str(int(time.time()))
                sign_input = f"{timestamp}\n{secret}".encode()
                payload["timestamp"] = timestamp
                payload["sign"] = base64.b64encode(hmac.new(sign_input, b"", hashlib.sha256).digest()).decode()
            response = await http.post(url, json=payload)
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and (data.get("code") == 0 or data.get("StatusCode") == 0))
        elif channel == "dingtalk":
            url = _https_url(config["dingtalk_webhook_url"], "DingTalk webhook")
            secret = config.get("dingtalk_sign_secret", "")
            if secret:
                timestamp = str(int(time.time() * 1000))
                raw = f"{timestamp}\n{secret}".encode()
                sign = base64.b64encode(hmac.new(secret.encode(), raw, hashlib.sha256).digest()).decode()
                parsed = urlparse(url)
                query = f"{parsed.query}&" if parsed.query else ""
                url = urlunparse(parsed._replace(query=f"{query}{urlencode({'timestamp': timestamp, 'sign': sign})}"))
            response = await http.post(url, json={"msgtype": "text", "text": {"content": f"{title}\n{body}"}})
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and data.get("errcode") == 0)
        elif channel == "wecom":
            response = await http.post(_https_url(config["wecom_webhook_url"], "WeCom webhook"),
                json={"msgtype": "text", "text": {"content": f"{title}\n{body}"}})
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and data.get("errcode") == 0)
        elif channel == "custom":
            headers = {}
            token = config.get("custom_webhook_token", "")
            if token:
                headers["Authorization"] = f"Bearer {token}"
            response = await http.post(_https_url(config["custom_webhook_url"], "Custom webhook"),
                json={"title": title, "body": body, "timestamp": int(time.time())}, headers=headers)
            result = _result(channel, response)
        elif channel == "telegram":
            token = config["telegram_bot_token"]
            url = f"https://api.telegram.org/bot{token}/sendMessage"
            response = await http.post(url, json={"chat_id": config["telegram_chat_id"], "text": f"{title}\n{body}"})
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and data.get("ok") is True)
        elif channel == "bark":
            base = _https_url(config.get("bark_url", "https://api.day.app").rstrip("/") or "https://api.day.app", "Bark URL")
            url = f"{base}/{quote(config['bark_device_key'], safe='')}/{quote(title, safe='')}/{quote(body, safe='')}"
            response = await http.get(url)
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and data.get("code") == 200)
        elif channel == "pushplus":
            response = await http.post("https://www.pushplus.plus/send", json={
                "token": config["pushplus_token"], "title": title, "content": body, "template": "html"})
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and str(data.get("code")) == "200")
        elif channel == "serverchan":
            target = config["serverchan_url"].strip()
            if "://" not in target:
                target = f"https://sctapi.ftqq.com/{quote(target, safe='')}.send"
            target = _https_url(target, "Server Chan URL")
            response = await http.post(target, data={"title": title, "desp": body})
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and data.get("code") == 0)
        elif channel == "gotify":
            base = _https_url(config["gotify_url"].rstrip("/"), "Gotify URL")
            response = await http.post(f"{base}/message", params={"token": config["gotify_token"]},
                json={"title": title, "message": body, "priority": 5})
            data = _response_json(response)
            result = _result(channel, response, isinstance(data, dict) and isinstance(data.get("id"), int))
        else:
            result = DeliveryResult(channel, False, None, "unsupported channel")
        return result
    except (httpx.HTTPError, ValueError, KeyError, TypeError, smtplib.SMTPException, OSError) as exc:
        detail = "invalid settings" if isinstance(exc, (ValueError, KeyError, TypeError)) else "provider request failed"
        return DeliveryResult(channel, False, None, detail)
    finally:
        if owns_client:
            await http.aclose()


async def dispatch(config: dict[str, str], title: str, body: str,
                   client: httpx.AsyncClient | None = None) -> list[DeliveryResult]:
    channels = configured_channels(config)
    if not channels:
        return []
    if client is not None:
        return await asyncio.gather(*(send_channel(name, config, title, body, client) for name in channels))
    async with httpx.AsyncClient(timeout=TIMEOUT, follow_redirects=False) as owned_client:
        return await asyncio.gather(*(send_channel(name, config, title, body, owned_client) for name in channels))
