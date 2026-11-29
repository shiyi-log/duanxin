import { useAccessStore } from '@vben/stores';

export interface ChannelStatus { id: string; configured: boolean; has_secret: boolean }
export interface Device { id: string; hardware_id: string; name: string; state: string; heartbeat_sec: number; keepalive_url: string; keepalive_sec: number; last_seen: null | string; channels: ChannelStatus[]; notifications?: Record<string, string>; notification_secrets_configured?: string[] }
export interface Event { id: number; device_id: string; device_name?: string; title: string; kind: string; body: string; created_at: string; deliveries?: {channel: string; ok: boolean; status_code: number; detail: string}[] }
export interface Summary { devices: number; online: number; offline: number; unknown: number; delivery_failures_24h: number; recent_events: Event[] }
export async function monitorApi<T>(path: string, init: RequestInit = {}): Promise<T> {
  const token = useAccessStore().accessToken;
  const response = await fetch(`/api${path}`, { ...init, headers: { 'Content-Type': 'application/json', ...(token ? { Authorization: `Bearer ${token}` } : {}), ...init.headers } });
  if (!response.ok) {
    const body = await response.json().catch(() => ({}));
    const detail = typeof body.detail === 'string' ? body.detail : `请求失败（HTTP ${response.status}）`;
    if (response.status === 401) useAccessStore().setAccessToken(null);
    throw new Error(detail);
  }
  return response.json();
}
