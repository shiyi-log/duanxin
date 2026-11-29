<script setup lang="ts">
import type { Device, Event, Summary } from '#/api/monitor';
import { computed, onMounted, onUnmounted, ref } from 'vue';
import { Page } from '@vben/common-ui';
import { IconifyIcon } from '@vben/icons';
import { Alert, Button, Collapse, CollapsePanel, Drawer, Empty, Form, FormItem, Input, InputNumber, InputPassword, Modal, Select, Table, Tag, message } from 'ant-design-vue';
import { monitorApi } from '#/api/monitor';

const devices = ref<Device[]>([]);
const summary = ref<Summary>();
type EditableDevice = Device & { notifications: Record<string, string> };
const selected = ref<EditableDevice | null>(null);
const selectedEditor = computed<EditableDevice>(() => selected.value ?? {
 id: '', hardware_id: '', name: '', state: 'unknown', heartbeat_sec: 3600,
 keepalive_url: '', keepalive_sec: 86400, last_seen: null, channels: [],
 notifications: {}, notification_secrets_configured: [],
});
const events = ref<Event[]>([]);
const search = ref('');
const filter = ref('all');
const error = ref('');
const loading = ref(false);
const saving = ref(false);
const drawerOpen = ref(false);
const enrollmentOpen = ref(false);
const enrollment = ref<{code: string; expires_at: string}>();
const clearSecrets = ref<string[]>([]);
const testing = ref(false);
const results = ref<{channel: string; ok: boolean; detail: string; status_code: number}[]>([]);
const testSummary = ref('');
const editorBaseline = ref('');
let refreshTimer: ReturnType<typeof setInterval>;
const filtered = computed(() => devices.value.filter(device => (filter.value === 'all' || device.state === filter.value) && `${device.name} ${device.hardware_id}`.toLowerCase().includes(search.value.toLowerCase())));
const channels = [
 { id: 'feishu', name: '飞书', required: ['feishu_webhook_url'], fields: [{ key: 'feishu_webhook_url', label: '群机器人 Webhook', secret: true }, { key: 'feishu_sign_secret', label: '签名密钥（可选）', secret: true, required: false }] },
 { id: 'dingtalk', name: '钉钉', required: ['dingtalk_webhook_url'], fields: [{ key: 'dingtalk_webhook_url', label: '群机器人 Webhook', secret: true }, { key: 'dingtalk_sign_secret', label: '签名密钥（可选）', secret: true, required: false }] },
 { id: 'wecom', name: '企业微信', required: ['wecom_webhook_url'], fields: [{ key: 'wecom_webhook_url', label: '群机器人 Webhook', secret: true }] },
 { id: 'smtp', name: 'QQ 邮箱 / SMTP', required: ['smtp_host', 'smtp_user', 'smtp_password', 'smtp_to'], fields: [{ key: 'smtp_host', label: 'SMTP 主机' }, { key: 'smtp_port', label: '端口（465 SSL / 587 STARTTLS）', required: false }, { key: 'smtp_user', label: '登录邮箱' }, { key: 'smtp_password', label: '邮箱授权码', secret: true }, { key: 'smtp_to', label: '收件邮箱' }, { key: 'smtp_from', label: '发件邮箱（默认登录邮箱）', required: false }] },
 { id: 'custom', name: '自定义 HTTPS Webhook', required: ['custom_webhook_url'], fields: [{ key: 'custom_webhook_url', label: 'HTTPS 地址', secret: true }, { key: 'custom_webhook_token', label: 'Bearer Token（可选）', secret: true, required: false }] },
 { id: 'telegram', name: 'Telegram', required: ['telegram_bot_token', 'telegram_chat_id'], fields: [{ key: 'telegram_bot_token', label: 'Bot Token', secret: true }, { key: 'telegram_chat_id', label: 'Chat ID', secret: true }] },
 { id: 'bark', name: 'Bark', required: ['bark_device_key'], fields: [{ key: 'bark_url', label: '服务地址（默认 api.day.app）', required: false }, { key: 'bark_device_key', label: '设备 Key', secret: true }] },
 { id: 'pushplus', name: 'PushPlus', required: ['pushplus_token'], fields: [{ key: 'pushplus_token', label: 'Token', secret: true }] },
 { id: 'serverchan', name: 'Server 酱', required: ['serverchan_url'], fields: [{ key: 'serverchan_url', label: 'SendKey 或 HTTPS 发送地址', secret: true }] },
 { id: 'gotify', name: 'Gotify', required: ['gotify_url', 'gotify_token'], fields: [{ key: 'gotify_url', label: '服务地址' }, { key: 'gotify_token', label: '应用 Token', secret: true }] },
];
const columns = [ { title: '设备', key: 'name', dataIndex: 'name' }, { title: '连接状态', key: 'state', dataIndex: 'state' }, { title: '最近心跳', key: 'last_seen', dataIndex: 'last_seen' }, { title: '通知渠道', key: 'channels' }, { title: '操作', key: 'actions', width: 120 } ];
function asDevice(value: Record<string, unknown>): Device { return value as unknown as Device; }
function date(value: null | string | undefined) { return value ? new Date(value).toLocaleString('zh-CN', { hour12: false }) : '尚未收到'; }
function stateLabel(state: string) { return ({online: '在线', offline: '离线', unknown: '等待心跳'} as Record<string, string>)[state] || state; }
function resetFilters() { search.value = ''; filter.value = 'all'; }
function editorState() {
 if (!selected.value) return '';
 const notifications = Object.fromEntries(Object.entries(selectedEditor.value.notifications).sort(([left], [right]) => left.localeCompare(right)));
 return JSON.stringify({ name: selectedEditor.value.name, heartbeat_sec: selectedEditor.value.heartbeat_sec,
  keepalive_url: selectedEditor.value.keepalive_url, keepalive_sec: selectedEditor.value.keepalive_sec,
  notifications, clear_secrets: [...clearSecrets.value].sort() });
}
const isDirty = computed(() => Boolean(selected.value) && editorState() !== editorBaseline.value);
function channelProgress(channel: (typeof channels)[number]) {
 const configuredSecrets = new Set(selectedEditor.value.notification_secrets_configured || []);
 const filled = channel.required.filter(key => Boolean(selectedEditor.value.notifications[key]?.trim()) ||
  (configuredSecrets.has(key) && !clearSecrets.value.includes(key))).length;
 return { filled, total: channel.required.length, complete: filled === channel.required.length };
}
function closeDrawer() {
 drawerOpen.value = false; selected.value = null; clearSecrets.value = []; results.value = []; testSummary.value = '';
}
function handleDrawerVisibility(open: boolean) {
 if (open) { drawerOpen.value = true; return; }
 if (!isDirty.value) { closeDrawer(); return; }
 Modal.confirm({ title: '放弃未保存的更改？', content: '关闭后，本次编辑的设备与渠道设置将丢失。',
  okText: '放弃更改', cancelText: '继续编辑', okType: 'danger', onOk: closeDrawer });
}
async function refresh() {
 try { [summary.value, devices.value] = await Promise.all([monitorApi<Summary>('/admin/summary'), monitorApi<Device[]>('/admin/devices')]); error.value = ''; }
 catch (caught) { error.value = (caught as Error).message; }
}
async function openDevice(device: Device) {
 loading.value = true; results.value = []; testSummary.value = ''; clearSecrets.value = [];
 try {
  selected.value = await monitorApi<EditableDevice>(`/admin/devices/${device.id}`);
  const saved = selected.value.notifications || {}; selected.value.notifications = {...saved};
  for (const channel of channels) for (const field of channel.fields) if (!(field.key in saved)) saved[field.key] = '';
  editorBaseline.value = editorState();
  events.value = await monitorApi<Event[]>(`/admin/devices/${device.id}/events`); drawerOpen.value = true;
 } catch (caught) { message.error((caught as Error).message); }
 finally { loading.value = false; }
}
async function save() {
 if (!selected.value) return; saving.value = true;
 try { await monitorApi(`/admin/devices/${selected.value.id}`, {method: 'PUT', body: JSON.stringify({...selected.value, clear_secrets: clearSecrets.value})}); message.success('设备与通知设置已保存'); await openDevice(selected.value); await refresh(); }
 catch (caught) { message.error((caught as Error).message); }
 finally { saving.value = false; }
}
async function createEnrollment() {
 try { enrollment.value = await monitorApi('/admin/enrollments', {method: 'POST', body: JSON.stringify({expires_in_sec: 600})}); enrollmentOpen.value = true; }
 catch (caught) { message.error((caught as Error).message); }
}
async function copyCode() {
 if (!enrollment.value) return;
 try { await navigator.clipboard.writeText(enrollment.value.code); message.success('邀请码已复制'); } catch { message.warning('无法访问剪贴板，请手动复制邀请码'); }
}
async function test() {
 if (!selected.value) return; testing.value = true;
 try { const response = await monitorApi<{configured: number; succeeded: number; providers: typeof results.value}>(`/admin/devices/${selected.value.id}/test`, {method: 'POST'}); results.value = response.providers; testSummary.value = response.configured ? `${response.succeeded}/${response.configured} 个渠道已受理` : '未配置任何渠道，请先保存设置'; events.value = await monitorApi<Event[]>(`/admin/devices/${selected.value.id}/events`); }
 catch (caught) { message.error((caught as Error).message); }
 finally { testing.value = false; }
}
onMounted(async () => { loading.value = true; await refresh(); loading.value = false; refreshTimer = setInterval(refresh, 15000); });
onUnmounted(() => clearInterval(refreshTimer));
</script>

<template>
 <Page title="设备与通知" description="在这里确认设备连接、配置通知渠道，并追踪每一条发送结果。">
  <div class="monitor-console">
   <Alert v-if="error" type="error" show-icon :message="error" class="mb-4" />
   <div class="fleet-heading"><div><h2>设备连接情况</h2><p>连续 3 个心跳周期未响应，将触发一次离线告警；恢复后再发送恢复通知。</p></div><div class="fleet-actions"><a href="/usb" class="usb-access-link"><IconifyIcon icon="lucide:usb" class="button-icon" />USB 配置入口</a><Button type="primary" @click="createEnrollment"><IconifyIcon icon="lucide:plus" class="button-icon" />接入设备</Button></div></div>
   <div class="fleet-strip" aria-live="polite"><span><i class="status-dot online"></i>在线 <b>{{ summary?.online ?? '—' }}</b></span><span><i class="status-dot offline"></i>离线 <b>{{ summary?.offline ?? '—' }}</b></span><span>等待心跳 <b>{{ summary?.unknown ?? '—' }}</b></span><span class="delivery-count">近 24 小时发送失败 <b>{{ summary?.delivery_failures_24h ?? '—' }}</b></span></div>
   <section class="device-workbench"><div class="table-toolbar"><Input v-model:value="search" placeholder="查找设备名称或硬件 ID" aria-label="查找设备" allow-clear class="search-input" /><Select aria-label="按连接状态筛选" v-model:value="filter" :options="[{value:'all',label:'全部状态'},{value:'online',label:'在线'},{value:'offline',label:'离线'},{value:'unknown',label:'等待心跳'}]" class="state-filter" /><Button :loading="loading" @click="refresh"><IconifyIcon icon="lucide:refresh-cw" class="button-icon" />刷新</Button></div>
    <Table :columns="columns" :data-source="filtered" :loading="loading" row-key="id" :pagination="{pageSize: 12, hideOnSinglePage: true}" :scroll="{ x: 780 }">
     <template #emptyText><Empty v-if="devices.length" description="没有符合筛选条件的设备"><Button @click="resetFilters">清除筛选条件</Button><p class="empty-help">尝试其他名称、硬件 ID 或连接状态。</p></Empty><Empty v-else description="还没有接入设备"><Button type="primary" @click="createEnrollment">生成接入邀请码</Button><p class="empty-help">先生成邀请码，再在设备网页或 USB 面板中填写监控服务地址和邀请码。</p></Empty></template>
     <template #bodyCell="{column,record}"><template v-if="column.key==='name'"><strong>{{ record.name }}</strong><small class="hardware-id">{{ record.hardware_id }}</small></template><template v-else-if="column.key==='state'"><Tag :color="record.state==='online'?'green':record.state==='offline'?'red':record.state==='unknown'?'gold':'default'">{{ stateLabel(record.state) }}</Tag></template><template v-else-if="column.key==='last_seen'">{{ date(record.last_seen) }}</template><template v-else-if="column.key==='channels'"><span v-if="!record.channels.some((c: any)=>c.configured)" class="muted">尚未配置</span><Tag v-for="channel in record.channels.filter((c: any)=>c.configured)" :key="channel.id">{{ channels.find(c=>c.id===channel.id)?.name || channel.id }}</Tag></template><template v-else-if="column.key==='actions'"><Button type="link" @click="openDevice(asDevice(record))"><IconifyIcon icon="lucide:settings-2" class="button-icon" />配置与记录</Button></template></template>
    </Table>
   </section>
   <section class="activity-section"><h3>最近设备事件</h3><p v-if="!summary?.recent_events.length" class="muted">设备接入并上报后，这里会显示来电、短信、保活、离线与恢复事件。</p><article v-for="event in summary?.recent_events" :key="event.id" class="activity-row"><span class="event-kind">{{ event.kind }}</span><div><strong>{{ event.title }}</strong><span class="muted">{{ event.device_name }}</span></div><time>{{ date(event.created_at) }}</time></article></section>
  </div>
  <Modal v-model:open="enrollmentOpen" title="接入设备" :footer="null"><p>邀请码有效期 10 分钟，只能接入一台设备。请在可信设备上使用，勿公开分享。</p><label for="enrollment-code">一次性邀请码</label><Input id="enrollment-code" :value="enrollment?.code" readonly class="my-3" /><p class="muted">失效时间：{{ date(enrollment?.expires_at) }}</p><Button type="primary" @click="copyCode"><IconifyIcon icon="lucide:copy" class="button-icon" />复制邀请码</Button><ol class="enrollment-steps"><li>打开设备网页，或使用侧栏中的 USB 配置入口。</li><li>填写当前监控服务的 HTTPS 地址和邀请码，选择“接入监控台并迁移通知”。</li><li>服务端登记、设备密钥心跳验证和设备配置保存全部成功后，设备才确认旧渠道凭据已清除；USB 配置入口仍可用于维护。</li></ol></Modal>
  <Drawer :open="drawerOpen" @update:open="handleDrawerVisibility" :title="selectedEditor.name" width="min(820px, 100vw)" :destroy-on-close="true">
   <template v-if="selected">
    <div class="device-drawer-status"><span :class="['state-mark', selected.state]">{{ stateLabel(selected.state) }}</span><span>最近心跳 {{ date(selected.last_seen) }}</span><span class="configured-total">{{ channels.filter(channel => channelProgress(channel).complete).length }} / {{ channels.length }} 个渠道可用</span></div>
    <Alert type="info" show-icon message="密钥只写不读；留空保留已有密钥。完成必填项并保存的渠道会接收此设备的全部事件。" class="mb-5" />
    <Form layout="vertical"><div class="settings-grid"><FormItem label="设备名称" html-for="device-name"><Input id="device-name" v-model:value="selectedEditor.name" :maxlength="96" /></FormItem><FormItem label="心跳周期（秒）" html-for="device-heartbeat"><InputNumber id="device-heartbeat" v-model:value="selectedEditor.heartbeat_sec" :min="60" :max="604800" class="w-full" /></FormItem><FormItem label="保活 HTTPS 地址（留空关闭）" html-for="device-keepalive-url"><Input id="device-keepalive-url" v-model:value="selectedEditor.keepalive_url" placeholder="https://example.com/health" /></FormItem><FormItem label="保活间隔（秒）" html-for="device-keepalive-interval"><InputNumber id="device-keepalive-interval" v-model:value="selectedEditor.keepalive_sec" :min="300" :max="2592000" class="w-full" /></FormItem></div>
     <h3 class="settings-title">通知渠道 <small>按需填写；已配置渠道同时接收事件</small></h3><Collapse accordion><CollapsePanel v-for="channel in channels" :key="channel.id" :header="channel.name"><template #extra><span :class="['channel-state', channelProgress(channel).complete ? 'ready' : 'incomplete']">{{ channelProgress(channel).complete ? '可用' : `${channelProgress(channel).filled}/${channelProgress(channel).total} 项必填` }}</span></template><div class="settings-grid"><FormItem v-for="field in channel.fields" :key="field.key" :label="field.label" :html-for="`notification-${field.key}`"><InputPassword v-if="field.secret" :id="`notification-${field.key}`" v-model:value="selectedEditor.notifications[field.key]" :placeholder="selectedEditor.notification_secrets_configured?.includes(field.key) ? '已保存；留空保留' : '尚未设置'" autocomplete="new-password" /><Input v-else :id="`notification-${field.key}`" v-model:value="selectedEditor.notifications[field.key]" /><label v-if="field.secret && selectedEditor.notification_secrets_configured?.includes(field.key)" class="clear-secret"><input v-model="clearSecrets" type="checkbox" :value="field.key" /> 清除此密钥</label></FormItem></div></CollapsePanel></Collapse>
    <div class="settings-actions"><Button type="primary" :disabled="!isDirty" :loading="saving" @click="save"><IconifyIcon icon="lucide:save" class="button-icon" />保存设置</Button><div class="test-action"><Button :disabled="isDirty" :loading="testing" @click="test"><IconifyIcon icon="lucide:send" class="button-icon" />测试已保存渠道</Button><small v-if="isDirty">请先保存更改，再测试已保存的配置。</small></div></div>
    </Form><Alert v-if="testSummary" :type="results.length && results.every(r=>r.ok) ? 'success' : 'warning'" :message="testSummary" class="mb-3" /><div v-for="result in results" :key="result.channel" class="provider-result"><Tag :color="result.ok?'green':'red'">{{ result.channel }}</Tag><span>{{ result.ok?'渠道已受理':result.detail }} <small v-if="result.status_code">{{ result.status_code }}</small></span></div>
    <h3 class="settings-title">事件与发送记录</h3><Empty v-if="!events.length" description="暂无事件" /><article v-for="event in events" :key="event.id" class="event-record"><header><strong>{{ event.title }}</strong><time>{{ date(event.created_at) }}</time></header><p class="event-body">{{ event.body }}</p><div><Tag v-for="delivery in event.deliveries" :key="delivery.channel" :color="delivery.ok?'green':'red'">{{ delivery.channel }} · {{ delivery.ok?'已受理':delivery.detail }}</Tag><span v-if="!event.deliveries?.length" class="muted">暂无发送结果</span></div></article>
   </template>
  </Drawer>
 </Page>
</template>
<style scoped>
.monitor-console{--ink:#202c30;--muted:#637379;--line:#d8e1df;--online:#14765c;--offline:#b84c3e;--waiting:#9b6b18;--signal:#3c6d88;padding:8px 4px 32px;color:var(--ink);font-family:Inter,"PingFang SC","Microsoft YaHei",sans-serif}
.fleet-heading{display:flex;align-items:center;justify-content:space-between;gap:24px;margin:4px 0 25px}
.fleet-actions{display:flex;align-items:center;gap:18px;flex-wrap:wrap}
.usb-access-link{color:#296b5f;font-size:14px;white-space:nowrap}
.usb-access-link:focus-visible{outline:2px solid #146f61;outline-offset:3px}
.fleet-heading h2{font-size:21px;font-weight:650;margin:0 0 7px}
.fleet-heading p{margin:0;max-width:65ch;color:var(--muted);font-size:14px;line-height:1.6}
.fleet-strip{display:flex;gap:30px;padding:18px 0 21px;border-top:1px solid #d8e1dd;align-items:center;flex-wrap:wrap}
.fleet-strip span{display:flex;align-items:center;gap:9px;font-size:14px;color:var(--muted)}
.fleet-strip b{font-size:21px;color:#203438;font-weight:650}
.delivery-count{margin-left:auto}
.status-dot{width:9px;height:9px;border-radius:50%;display:inline-block;flex:0 0 auto}
.status-dot.online{background:var(--online)}
.status-dot.offline{background:var(--offline)}
.status-dot.unknown{background:var(--waiting)}
.device-workbench{background:#fff;border:1px solid var(--line);border-radius:5px;overflow:hidden}
.table-toolbar{display:flex;gap:12px;align-items:center;padding:16px;border-bottom:1px solid #e1e7e4}
.search-input{max-width:340px}
.state-filter{min-width:135px}
.hardware-id{display:block;margin-top:5px;font-size:12px;color:#586c6d}
.empty-help{font-size:13px;color:#586c6d;max-width:50ch;margin:18px auto}
.activity-section{padding-top:30px}
.activity-section h3{font-weight:650;font-size:17px;margin-bottom:12px}
.activity-row{display:grid;grid-template-columns:145px minmax(0,1fr) 180px;align-items:center;gap:20px;padding:15px 3px;border-bottom:1px solid #dfe6e2}
.activity-row div{display:flex;gap:14px;flex-wrap:wrap}
.event-kind{color:var(--signal);font-size:12px}
.activity-row time,.event-record time{color:#586c6d;font-size:12px}
.muted{color:var(--muted)}
.settings-grid{display:grid;grid-template-columns:minmax(0,1fr) minmax(0,1fr);gap:0 18px}
.settings-title{display:flex;align-items:baseline;justify-content:space-between;gap:12px;font-weight:650;font-size:17px;margin:24px 0 18px}
.settings-title small{font-size:12px;font-weight:400;color:#586c6d}
.settings-actions{display:flex;align-items:flex-start;gap:12px;margin:22px 0}
.test-action{display:flex;flex-direction:column;align-items:flex-start;gap:6px}
.test-action small{max-width:34ch;color:#586c6d;font-size:12px;line-height:1.5}
.device-drawer-status{display:flex;align-items:center;gap:14px;flex-wrap:wrap;margin:0 0 18px;color:#52686a;font-size:13px}
.configured-total{margin-left:auto;color:#203438;font-weight:600}
.state-mark{display:inline-flex;align-items:center;min-height:24px;padding:0 8px;border-radius:4px;font-weight:600}
.state-mark.online{background:#e1f2eb;color:#11634e}
.state-mark.offline{background:#fae9e4;color:#9d392c}
.state-mark.unknown{background:#f6efd9;color:#76580e}
.channel-state{font-size:12px}
.channel-state.ready{color:#11634e}
.channel-state.incomplete{color:#76580e}
.clear-secret{display:flex;gap:7px;font-size:12px;margin-top:8px;color:#76580e}
.provider-result{display:flex;gap:12px;align-items:center;padding:9px 0}
.event-record{border-bottom:1px solid #dfe6e2;padding:18px 0}
.event-record header{display:flex;justify-content:space-between;gap:18px}
.event-body{white-space:pre-wrap;overflow-wrap:anywhere;font-size:13px;color:#40595a;line-height:1.7;margin:13px 0}
.enrollment-steps{padding:18px 0 0 20px;line-height:1.8;font-size:13px}
.enrollment-steps li{margin:7px 0}
.monitor-console :deep(button:focus-visible),.monitor-console :deep(input:focus-visible),.monitor-console :deep(.ant-collapse-header:focus-visible){outline:2px solid #146f61;outline-offset:2px}
.button-icon{width:15px;height:15px;margin-right:6px;vertical-align:-3px}
@media(max-width:640px){.fleet-heading{align-items:flex-start;flex-direction:column}.delivery-count{margin-left:0}.fleet-strip{gap:16px}.settings-grid{grid-template-columns:minmax(0,1fr)}.settings-title{align-items:flex-start;flex-direction:column;gap:4px}.activity-row{grid-template-columns:minmax(0,1fr);gap:7px}.activity-row div{gap:8px}.table-toolbar{flex-wrap:wrap}.search-input{max-width:none;width:100%}.state-filter{flex:1;min-width:170px}.configured-total{margin-left:0}}
</style>
