from __future__ import annotations

import asyncio
import hashlib
import json
import os
import secrets
import uuid
from contextlib import asynccontextmanager, suppress
from dataclasses import dataclass
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any

from cryptography.fernet import Fernet, InvalidToken
from fastapi import Depends, FastAPI, Header, HTTPException, Request
from fastapi.middleware.cors import CORSMiddleware
from pydantic import BaseModel, Field
from urllib.parse import urlparse

from .db import Database
from .providers import DeliveryResult, configured_channels, dispatch


CHANNEL_FIELDS = {
    "feishu": {"feishu_webhook_url", "feishu_sign_secret"},
    "dingtalk": {"dingtalk_webhook_url", "dingtalk_sign_secret"},
    "wecom": {"wecom_webhook_url"},
    "smtp": {"smtp_host", "smtp_port", "smtp_user", "smtp_password", "smtp_to", "smtp_from"},
    "custom": {"custom_webhook_url", "custom_webhook_token"},
    "telegram": {"telegram_bot_token", "telegram_chat_id"},
    "bark": {"bark_url", "bark_device_key"},
    "pushplus": {"pushplus_token"},
    "serverchan": {"serverchan_url"},
    "gotify": {"gotify_url", "gotify_token"},
}
SECRET_CHANNEL_FIELDS = {
    "feishu_webhook_url", "feishu_sign_secret", "dingtalk_webhook_url",
    "dingtalk_sign_secret", "wecom_webhook_url", "smtp_password",
    "custom_webhook_url", "custom_webhook_token", "telegram_bot_token",
    "telegram_chat_id", "bark_device_key", "pushplus_token", "serverchan_url",
    "gotify_token",
}


@dataclass
class Settings:
    database_path: str
    admin_token: str
    fernet_key: bytes
    offline_check_sec: int = 15


def settings_from_env() -> Settings:
    key = os.environ.get("DATA_ENCRYPTION_KEY", "").encode()
    if not key:
        raise RuntimeError("DATA_ENCRYPTION_KEY is required; generate one with Fernet.generate_key()")
    admin_token = os.environ.get("ADMIN_TOKEN", "")
    if not admin_token:
        raise RuntimeError("ADMIN_TOKEN is required")
    return Settings(
        database_path=os.environ.get("DATABASE_PATH", "./data/monitoring.sqlite3"),
        admin_token=admin_token,
        fernet_key=key,
        offline_check_sec=max(5, int(os.environ.get("OFFLINE_CHECK_SEC", "15"))),
    )


def now_utc() -> datetime:
    return datetime.now(timezone.utc)


def iso_now() -> str:
    return now_utc().isoformat()


def parse_time(value: str) -> datetime:
    return datetime.fromisoformat(value)


def key_hash(value: str) -> str:
    return hashlib.sha256(value.encode()).hexdigest()


def clean_notifications(value: Any) -> dict[str, str]:
    if not isinstance(value, dict):
        raise HTTPException(422, "notifications must be an object")
    allowed = set().union(*CHANNEL_FIELDS.values())
    unknown = set(value) - allowed
    if unknown:
        raise HTTPException(422, f"unsupported notification fields: {', '.join(sorted(unknown))}")
    result: dict[str, str] = {}
    for key, item in value.items():
        if key not in allowed:
            continue
        if not isinstance(item, str):
            raise HTTPException(422, f"{key} must be a string")
        if len(item) > 2048:
            raise HTTPException(422, f"{key} is too long")
        result[key] = item.strip()
    if result.get("bark_device_key") and not result.get("bark_url"):
        result["bark_url"] = "https://api.day.app"
    return result


def validate_keepalive_url(value: str) -> str:
    if not value:
        return ""
    if len(value.encode()) > 191 or any(character.isspace() for character in value):
        raise HTTPException(422, "keepalive_url must fit the device's 191-byte URL limit without whitespace")
    try:
        parsed = urlparse(value)
        if parsed.port is not None and not 1 <= parsed.port <= 65535:
            raise ValueError("invalid port")
    except ValueError as exc:
        raise HTTPException(422, "keepalive_url contains an invalid host or port") from exc
    if parsed.scheme != "https" or not parsed.hostname or parsed.username or parsed.password:
        raise HTTPException(422, "keepalive_url must be HTTPS without embedded credentials")
    if parsed.fragment:
        raise HTTPException(422, "keepalive_url must not contain a fragment")
    return value


class LoginBody(BaseModel):
    password: str = Field(min_length=1, max_length=256)


class EnrollmentBody(BaseModel):
    code: str = Field(min_length=8, max_length=128)
    device_id: str | None = Field(default=None, pattern=r"^[a-f0-9]{32}$")
    device_key: str | None = Field(default=None, min_length=32, max_length=95)
    hardware_id: str = Field(min_length=1, max_length=96)
    name: str = Field(default="WiFi 转发宝", min_length=1, max_length=96)
    metadata: dict[str, Any] = Field(default_factory=dict)
    notifications: dict[str, Any] = Field(default_factory=dict)
    heartbeat_sec: int = Field(default=3600, ge=60, le=604800)
    keepalive_url: str = Field(default="", max_length=191)
    keepalive_sec: int = Field(default=86400, ge=300, le=2592000)


class EnrollmentCodeBody(BaseModel):
    expires_in_sec: int = Field(default=600, ge=60, le=86400)


class DeviceConfigBody(BaseModel):
    name: str = Field(min_length=1, max_length=96)
    heartbeat_sec: int = Field(ge=60, le=604800)
    keepalive_url: str = Field(default="", max_length=191)
    keepalive_sec: int = Field(ge=300, le=2592000)
    notifications: dict[str, Any] = Field(default_factory=dict)
    clear_secrets: list[str] = Field(default_factory=list)


class EventBody(BaseModel):
    event_id: str = Field(min_length=1, max_length=128)
    kind: str = Field(min_length=1, max_length=48)
    title: str = Field(min_length=1, max_length=127)
    body: str = Field(min_length=1, max_length=4095)
    payload: dict[str, Any] = Field(default_factory=dict)
    occurred_at: str | None = Field(default=None, max_length=64)


def create_app(settings: Settings | None = None, dispatcher=dispatch) -> FastAPI:
    settings = settings or settings_from_env()
    db = Database(settings.database_path)
    fernet = Fernet(settings.fernet_key)

    async def deliver(device_id: str, event_id: int, title: str, body: str) -> list[DeliveryResult]:
        with db.connect() as connection:
            row = connection.execute("SELECT notifications_enc FROM devices WHERE id=?", (device_id,)).fetchone()
        if not row:
            return []
        try:
            channels = json.loads(fernet.decrypt(row["notifications_enc"].encode()).decode())
        except (InvalidToken, ValueError, json.JSONDecodeError):
            return []
        results = await dispatcher(channels, title, body)
        created = iso_now()
        with db.connect() as connection:
            connection.execute("BEGIN IMMEDIATE")
            connection.executemany(
                "INSERT INTO deliveries(event_id,channel,ok,status_code,detail,created_at) VALUES(?,?,?,?,?,?)",
                [(event_id, item.channel, int(item.ok), item.status_code, item.detail[:160], created) for item in results],
            )
            connection.commit()
        return results

    async def scan_offline_devices() -> None:
        now = now_utc()
        stale: list[tuple[str, int]] = []
        with db.connect() as connection:
            connection.execute("BEGIN IMMEDIATE")
            rows = connection.execute("SELECT id,last_seen,heartbeat_sec,state FROM devices WHERE last_seen IS NOT NULL AND state='online'").fetchall()
            for row in rows:
                if now - parse_time(row["last_seen"]) <= timedelta(seconds=int(row["heartbeat_sec"]) * 3):
                    continue
                changed = connection.execute(
                    "UPDATE devices SET state='offline',last_transition=? WHERE id=? AND state='online' AND last_seen=?",
                    (now.isoformat(), row["id"], row["last_seen"]),
                ).rowcount
                if not changed:
                    continue
                cursor = connection.execute(
                    "INSERT OR IGNORE INTO events(device_id,source_event_id,kind,title,body,created_at) VALUES(?,?,?,?,?,?)",
                    (row["id"], f"offline:{row['last_seen']}", "device.offline", "设备离线",
                     encrypt_event_value("连续 3 个心跳周期未收到设备心跳。"), now.isoformat()),
                )
                if cursor.rowcount:
                    stale.append((row["id"], cursor.lastrowid))
            connection.commit()
        for device_id, event_id in stale:
            await deliver(device_id, event_id, "设备离线", "连续 3 个心跳周期未收到设备心跳。")

    async def offline_monitor() -> None:
        while True:
            await asyncio.sleep(settings.offline_check_sec)
            await scan_offline_devices()

    @asynccontextmanager
    async def lifespan(app: FastAPI):
        db.initialize()
        task = asyncio.create_task(offline_monitor(), name="offline-monitor")
        yield
        task.cancel()
        with suppress(asyncio.CancelledError):
            await task

    app = FastAPI(title="WiFi Forwarder Monitoring", version="1.0.0", lifespan=lifespan)
    app.state.db = db
    app.state.fernet = fernet
    app.state.settings = settings
    app.state.dispatcher = dispatcher
    app.state.deliver = deliver
    app.state.scan_offline_devices = scan_offline_devices
    app.add_middleware(CORSMiddleware, allow_origins=[], allow_methods=["GET", "POST", "PUT"],
                       allow_headers=["Authorization", "Content-Type", "X-Device-ID", "X-Device-Key"])

    async def admin_auth(authorization: str | None = Header(default=None)) -> None:
        supplied = authorization[7:] if authorization and authorization.startswith("Bearer ") else ""
        if not secrets.compare_digest(supplied.encode(), settings.admin_token.encode()):
            raise HTTPException(401, "administrator authentication required")

    def device_auth(request: Request, device_id: str | None = Header(default=None, alias="X-Device-ID"),
                    device_key: str | None = Header(default=None, alias="X-Device-Key")) -> str:
        if not device_id or not device_key:
            raise HTTPException(401, "device credentials required")
        with db.connect() as connection:
            row = connection.execute("SELECT key_hash FROM devices WHERE id=?", (device_id,)).fetchone()
        if not row or not secrets.compare_digest(row["key_hash"], key_hash(device_key)):
            raise HTTPException(401, "invalid device credentials")
        return device_id

    def decrypt_channels(encrypted: str) -> dict[str, str]:
        try:
            value = json.loads(fernet.decrypt(encrypted.encode()).decode())
        except (InvalidToken, ValueError, json.JSONDecodeError) as exc:
            raise HTTPException(500, "stored notification configuration cannot be decrypted") from exc
        return value

    def encrypt_event_value(value: str) -> str:
        return "fernet:v1:" + fernet.encrypt(value.encode()).decode()

    def event_view(row) -> dict[str, Any]:
        result = dict(row)
        for field in ("body", "payload_json"):
            value = result.get(field)
            if isinstance(value, str) and value.startswith("fernet:v1:"):
                try:
                    result[field] = fernet.decrypt(value.removeprefix("fernet:v1:").encode()).decode()
                except InvalidToken as exc:
                    raise HTTPException(500, "stored event cannot be decrypted") from exc
        return result

    def device_view(row, include_config: bool = False) -> dict[str, Any]:
        result = {key: row[key] for key in ("id", "hardware_id", "name", "heartbeat_sec", "keepalive_url", "keepalive_sec", "last_seen", "state", "last_transition", "created_at")}
        channels = decrypt_channels(row["notifications_enc"])
        configured = set(configured_channels(channels))
        result["channels"] = [
            {"id": name, "configured": name in configured,
             "has_secret": any(channels.get(field, "") for field in fields & SECRET_CHANNEL_FIELDS)}
            for name, fields in CHANNEL_FIELDS.items()
        ]
        if include_config:
            result["notifications"] = {key: value for key, value in channels.items()
                                        if key not in SECRET_CHANNEL_FIELDS}
            result["notification_secrets_configured"] = [
                key for key in SECRET_CHANNEL_FIELDS if channels.get(key)
            ]
        return result

    @app.get("/healthz")
    async def healthz():
        with db.connect() as connection:
            connection.execute("SELECT 1").fetchone()
        return {"ok": True, "service": "wifi-forwarder-monitor"}

    @app.post("/api/admin/login")
    async def admin_login(body: LoginBody):
        if not secrets.compare_digest(body.password.encode(), settings.admin_token.encode()):
            raise HTTPException(401, "invalid administrator password")
        return {"token": settings.admin_token, "token_type": "bearer"}

    @app.get("/api/admin/me", dependencies=[Depends(admin_auth)])
    async def admin_me():
        return {"userId": "admin", "username": "admin", "realName": "设备管理员", "roles": ["admin"],
                "homePath": "/monitor", "avatar": "/logo.svg"}

    @app.get("/api/admin/summary", dependencies=[Depends(admin_auth)])
    async def admin_summary():
        with db.connect() as connection:
            counts = connection.execute("SELECT state,COUNT(*) AS count FROM devices GROUP BY state").fetchall()
            failures = connection.execute("SELECT COUNT(*) AS count FROM deliveries WHERE ok=0 AND created_at>=?",
                                          ((now_utc() - timedelta(days=1)).isoformat(),)).fetchone()["count"]
            recent = connection.execute("SELECT e.*,d.name AS device_name FROM events e JOIN devices d ON d.id=e.device_id ORDER BY e.id DESC LIMIT 8").fetchall()
        states = {row["state"]: row["count"] for row in counts}
        return {"devices": sum(states.values()), "online": states.get("online", 0), "offline": states.get("offline", 0),
                "unknown": states.get("unknown", 0), "delivery_failures_24h": failures,
                "recent_events": [event_view(row) for row in recent]}

    @app.get("/api/admin/devices", dependencies=[Depends(admin_auth)])
    async def admin_devices():
        with db.connect() as connection:
            rows = connection.execute("SELECT * FROM devices ORDER BY name,id").fetchall()
        return [device_view(row) for row in rows]

    @app.post("/api/admin/enrollments", dependencies=[Depends(admin_auth)])
    async def create_enrollment(body: EnrollmentCodeBody):
        code = secrets.token_urlsafe(24)
        expires = (now_utc() + timedelta(seconds=body.expires_in_sec)).isoformat()
        with db.connect() as connection:
            connection.execute("INSERT INTO enrollment_codes(code_hash,expires_at) VALUES(?,?)", (key_hash(code), expires))
        return {"code": code, "expires_at": expires}

    @app.get("/api/admin/devices/{device_id}", dependencies=[Depends(admin_auth)])
    async def admin_device(device_id: str):
        with db.connect() as connection:
            row = connection.execute("SELECT * FROM devices WHERE id=?", (device_id,)).fetchone()
        if not row:
            raise HTTPException(404, "device not found")
        return device_view(row, include_config=True)

    @app.put("/api/admin/devices/{device_id}", dependencies=[Depends(admin_auth)])
    async def update_device(device_id: str, body: DeviceConfigBody):
        updates = clean_notifications(body.notifications)
        if set(body.clear_secrets) - SECRET_CHANNEL_FIELDS:
            raise HTTPException(422, "clear_secrets contains an unsupported field")
        keepalive_url = validate_keepalive_url(body.keepalive_url)
        with db.connect() as connection:
            current = connection.execute("SELECT notifications_enc FROM devices WHERE id=?", (device_id,)).fetchone()
            if not current:
                raise HTTPException(404, "device not found")
            channels = decrypt_channels(current["notifications_enc"])
            channels.update({key: value for key, value in updates.items()
                             if key not in SECRET_CHANNEL_FIELDS or value})
            for key in body.clear_secrets:
                channels.pop(key, None)
            encrypted = fernet.encrypt(json.dumps(channels, ensure_ascii=False).encode()).decode()
            changed = connection.execute("UPDATE devices SET name=?,heartbeat_sec=?,keepalive_url=?,keepalive_sec=?,notifications_enc=? WHERE id=?",
                (body.name, body.heartbeat_sec, keepalive_url, body.keepalive_sec, encrypted, device_id)).rowcount
            row = connection.execute("SELECT * FROM devices WHERE id=?", (device_id,)).fetchone() if changed else None
        if not row:
            raise HTTPException(404, "device not found")
        return device_view(row)

    @app.get("/api/admin/devices/{device_id}/events", dependencies=[Depends(admin_auth)])
    async def device_events(device_id: str, limit: int = 50):
        if not 1 <= limit <= 200:
            raise HTTPException(422, "limit must be between 1 and 200")
        with db.connect() as connection:
            if not connection.execute("SELECT 1 FROM devices WHERE id=?", (device_id,)).fetchone():
                raise HTTPException(404, "device not found")
            rows = connection.execute("SELECT * FROM events WHERE device_id=? ORDER BY id DESC LIMIT ?", (device_id, limit)).fetchall()
            deliveries = connection.execute("SELECT * FROM deliveries WHERE event_id IN (SELECT id FROM events WHERE device_id=?) ORDER BY id DESC LIMIT ?", (device_id, limit * 10)).fetchall()
        by_event: dict[int, list[dict[str, Any]]] = {}
        for delivery in deliveries:
            by_event.setdefault(delivery["event_id"], []).append(dict(delivery))
        result = []
        for row in rows:
            item = event_view(row)
            item["deliveries"] = by_event.get(row["id"], [])
            result.append(item)
        return result

    @app.post("/api/admin/devices/{device_id}/test", dependencies=[Depends(admin_auth)])
    async def test_device_channels(device_id: str):
        with db.connect() as connection:
            row = connection.execute("SELECT * FROM devices WHERE id=?", (device_id,)).fetchone()
            if not row:
                raise HTTPException(404, "device not found")
            cursor = connection.execute("INSERT INTO events(device_id,source_event_id,kind,title,body,created_at) VALUES(?,?,?,?,?,?)",
                (device_id, f"test:{uuid.uuid4()}", "notification.test", "通知渠道测试",
                 encrypt_event_value("来自监控服务的测试通知。"), iso_now()))
            event_id = cursor.lastrowid
        results = await deliver(device_id, event_id, "通知渠道测试", "来自监控服务的测试通知。")
        return {"configured": len(results), "succeeded": sum(result.ok for result in results),
                "providers": [result.__dict__ for result in results]}

    @app.post("/api/enroll")
    async def enroll(body: EnrollmentBody):
        channels = clean_notifications(body.notifications)
        keepalive_url = validate_keepalive_url(body.keepalive_url)
        if bool(body.device_id) != bool(body.device_key):
            raise HTTPException(422, "supply both device_id and device_key, or neither")
        device_id = body.device_id or uuid.uuid4().hex
        device_key = body.device_key or secrets.token_urlsafe(32)
        now = iso_now()
        encrypted = fernet.encrypt(json.dumps(channels, ensure_ascii=False).encode()).decode()
        with db.connect() as connection:
            connection.execute("BEGIN IMMEDIATE")
            code = connection.execute("SELECT * FROM enrollment_codes WHERE code_hash=?", (key_hash(body.code),)).fetchone()
            if code and code["used_at"] and body.device_id and body.device_key:
                previous = connection.execute("SELECT hardware_id,key_hash FROM devices WHERE id=?", (device_id,)).fetchone()
                binding = connection.execute("SELECT 1 FROM enrollment_bindings WHERE code_hash=? AND device_id=?", (key_hash(body.code), device_id)).fetchone()
                if previous and binding and previous["hardware_id"] == body.hardware_id and secrets.compare_digest(previous["key_hash"], key_hash(device_key)):
                    connection.rollback()
                    return {"device_id": device_id, "device_key": device_key, "heartbeat_sec": body.heartbeat_sec,
                            "keepalive_url": keepalive_url, "keepalive_sec": body.keepalive_sec}
            if not code or code["used_at"] or parse_time(code["expires_at"]) <= now_utc():
                connection.rollback()
                raise HTTPException(401, "enrollment code is invalid, expired, or already used")
            connection.execute("UPDATE enrollment_codes SET used_at=? WHERE code_hash=? AND used_at IS NULL", (now, key_hash(body.code)))
            connection.execute("INSERT INTO devices(id,hardware_id,name,key_hash,notifications_enc,heartbeat_sec,keepalive_url,keepalive_sec,last_seen,state,last_transition,created_at,metadata_json) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?)",
                (device_id, body.hardware_id, body.name, key_hash(device_key), encrypted, body.heartbeat_sec,
                 keepalive_url, body.keepalive_sec, None, "unknown", None, now,
                 json.dumps(body.metadata, ensure_ascii=False)))
            connection.execute("INSERT INTO enrollment_bindings(code_hash,device_id) VALUES(?,?)", (key_hash(body.code), device_id))
            connection.commit()
        return {"device_id": device_id, "device_key": device_key, "heartbeat_sec": body.heartbeat_sec,
                "keepalive_url": keepalive_url, "keepalive_sec": body.keepalive_sec}

    @app.post("/api/device/heartbeat")
    async def device_heartbeat(device_id: str = Depends(device_auth)):
        now = iso_now()
        recovered = False
        with db.connect() as connection:
            connection.execute("BEGIN IMMEDIATE")
            row = connection.execute("SELECT * FROM devices WHERE id=?", (device_id,)).fetchone()
            recovered = row["state"] == "offline"
            connection.execute("UPDATE devices SET last_seen=?,state='online',last_transition=? WHERE id=?",
                               (now, now if recovered or row["state"] != "online" else row["last_transition"], device_id))
            response = {"heartbeat_sec": row["heartbeat_sec"], "keepalive_url": row["keepalive_url"],
                        "keepalive_sec": row["keepalive_sec"], "server_time": now}
            recovery_event = None
            if recovered:
                cursor = connection.execute("INSERT OR IGNORE INTO events(device_id,source_event_id,kind,title,body,created_at) VALUES(?,?,?,?,?,?)",
                    (device_id, f"online:{now}", "device.online", "设备恢复在线",
                     encrypt_event_value("设备已重新连接监控服务。"), now))
                if cursor.rowcount:
                    recovery_event = cursor.lastrowid
            connection.commit()
        if recovery_event:
            await deliver(device_id, recovery_event, "设备恢复在线", "设备已重新连接监控服务。")
        return response

    @app.post("/api/device/events")
    async def device_event(body: EventBody, device_id: str = Depends(device_auth)):
        created = body.occurred_at or iso_now()
        payload_json = json.dumps(body.payload, ensure_ascii=False)
        with db.connect() as connection:
            cursor = connection.execute("INSERT OR IGNORE INTO events(device_id,source_event_id,kind,title,body,payload_json,created_at) VALUES(?,?,?,?,?,?,?)",
                (device_id, body.event_id, body.kind, body.title,
                 encrypt_event_value(body.body), encrypt_event_value(payload_json), created))
            event_id = cursor.lastrowid
            duplicate = cursor.rowcount == 0
        results = [] if duplicate else await deliver(device_id, event_id, body.title, body.body)
        return {"accepted": True, "duplicate": duplicate,
                "configured": len(results), "succeeded": sum(item.ok for item in results),
                "providers": [item.__dict__ for item in results]}

    return app


app = create_app(settings_from_env())
