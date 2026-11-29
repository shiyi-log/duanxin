import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { flushPromises, mount } from '@vue/test-utils';
import { defineComponent, h } from 'vue';
import { monitorApi } from '#/api/monitor';
import MonitorPage from './index.vue';

vi.mock('#/api/monitor', () => ({ monitorApi: vi.fn() }));
vi.mock('@vben/icons', () => ({ IconifyIcon: { template: '<span aria-hidden="true" />' } }));
const modalConfirm = vi.hoisted(() => vi.fn());
vi.mock('ant-design-vue', async (importOriginal) => {
  const actual = await importOriginal<typeof import('ant-design-vue')>();
  return { ...actual, Modal: { ...actual.Modal, confirm: modalConfirm } };
});

const device = {
  id: 'device-1',
  hardware_id: 'esp32c3-test',
  name: '测试设备',
  state: 'online',
  heartbeat_sec: 3600,
  keepalive_url: '',
  keepalive_sec: 86400,
  last_seen: '2026-11-22T00:00:00+00:00',
  channels: [],
  notifications: {},
  notification_secrets_configured: ['feishu_webhook_url'],
};

const summary = { online: 1, offline: 0, unknown: 0, delivery_failures_24h: 0, recent_events: [] };

function stub(name: string, component: ReturnType<typeof defineComponent>) {
  Object.defineProperty(component, 'name', { value: name });
  return component;
}

const PageStub = stub('Page', defineComponent({
  setup(_, { slots }) { return () => h('main', slots.default?.()); },
}));

const ButtonStub = stub('Button', defineComponent({
  props: { disabled: Boolean, loading: Boolean },
  emits: ['click'],
  setup(props, { slots, emit, attrs }) {
    return () => h('button', { ...attrs, disabled: props.disabled || props.loading, onClick: (event: Event) => emit('click', event) }, slots.default?.());
  },
}));

const DrawerStub = stub('Drawer', defineComponent({
  props: { open: Boolean },
  emits: ['update:open'],
  setup(props, { slots, emit }) {
    return () => props.open ? h('aside', [
      h('button', { type: 'button', 'data-testid': 'close-drawer', onClick: () => emit('update:open', false) }, '关闭'),
      slots.default?.(),
    ]) : null;
  },
}));

const TableStub = stub('Table', defineComponent({
  props: { dataSource: { type: Array, default: () => [] } },
  setup(props, { slots }) {
    return () => h('div', { class: 'device-table' }, props.dataSource.length ? props.dataSource.map((record) =>
      slots.bodyCell?.({ column: { key: 'actions' }, record })) : slots.emptyText?.(),
    );
  },
}));

const CollapseStub = stub('Collapse', defineComponent({
  setup(_, { slots }) { return () => h('div', slots.default?.()); },
}));

const CollapsePanelStub = stub('CollapsePanel', defineComponent({
  props: { header: String },
  setup(props, { slots }) {
    return () => h('section', { class: 'collapse-panel' }, [
      h('header', [props.header, ...(slots.extra?.() ?? [])]),
      slots.default?.(),
    ]);
  },
}));

const InputStub = stub('Input', defineComponent({
  props: { value: { type: [String, Number], default: '' }, type: { type: String, default: 'text' } },
  emits: ['update:value'],
  setup(props, { emit }) {
    return () => h('input', {
      type: props.type,
      value: props.value,
      onInput: (event: Event) => emit('update:value', (event.target as HTMLInputElement).value),
    });
  },
}));

const FormStub = stub('Form', defineComponent({
  setup(_, { slots }) { return () => h('form', slots.default?.()); },
}));

const FormItemStub = stub('FormItem', defineComponent({
  props: { label: String, htmlFor: String },
  setup(props, { slots }) { return () => h('div', [h('label', { for: props.htmlFor }, props.label), slots.default?.()]); },
}));

const SlotStub = stub('SlotStub', defineComponent({
  setup(_, { slots }) { return () => h('div', slots.default?.()); },
}));

const EmptyStub = stub('Empty', defineComponent({
  setup(_, { slots, attrs }) { return () => h('div', attrs, slots.default?.()); },
}));

const TagStub = stub('Tag', defineComponent({
  setup(_, { slots, attrs }) { return () => h('span', attrs, slots.default?.()); },
}));

const stubs = {
  Page: PageStub,
  Button: ButtonStub,
  AButton: ButtonStub,
  Drawer: DrawerStub,
  ADrawer: DrawerStub,
  Table: TableStub,
  ATable: TableStub,
  Collapse: CollapseStub,
  ACollapse: CollapseStub,
  CollapsePanel: CollapsePanelStub,
  ACollapsePanel: CollapsePanelStub,
  Input: InputStub,
  AInput: InputStub,
  InputNumber: InputStub,
  AInputNumber: InputStub,
  InputPassword: InputStub,
  AInputPassword: InputStub,
  Form: FormStub,
  AForm: FormStub,
  FormItem: FormItemStub,
  AFormItem: FormItemStub,
  Alert: SlotStub,
  AAlert: SlotStub,
  Select: SlotStub,
  ASelect: SlotStub,
  Empty: EmptyStub,
  AEmpty: EmptyStub,
  Tag: TagStub,
  ATag: TagStub,
  Modal: true,
  AModal: true,
};

const api = vi.mocked(monitorApi);
const confirmModal = modalConfirm;
let wrapper: ReturnType<typeof mount> | undefined;

async function openDevice() {
  wrapper = mount(MonitorPage, { global: { stubs } });
  await flushPromises();
  await wrapper.get('.device-table button').trigger('click');
  await flushPromises();
  return wrapper;
}

beforeEach(() => {
  confirmModal.mockReset().mockImplementation(() => undefined as never);
  api.mockReset();
  api.mockImplementation(async (path: string) => {
    if (path === '/admin/summary') return summary as never;
    if (path === '/admin/devices') return structuredClone([device]) as never;
    if (path === '/admin/devices/device-1') return structuredClone(device) as never;
    if (path === '/admin/devices/device-1/events') return [] as never;
    if (path === '/admin/devices/device-1/test') throw new Error('test endpoint should not be called');
    throw new Error(`Unexpected API call: ${path}`);
  });
});

afterEach(() => {
  wrapper?.unmount();
  wrapper = undefined;
});

describe('monitor notification workflow', () => {
  it('offers filter reset instead of device enrollment when the search has no matches', async () => {
    const page = await openDevice();
    await page.get('input[aria-label="查找设备"]').setValue('no-such-device');
    expect(page.find('.device-table').text()).toContain('清除筛选条件');
    expect(page.find('.device-table').text()).not.toContain('生成接入邀请码');
    await page.get('.device-table button').trigger('click');
    expect(page.find('.device-table').text()).toContain('配置与记录');
  });

  it('keeps the USB entry visible and associates editable fields with their labels', async () => {
    const page = await openDevice();
    expect(page.get('a.usb-access-link').attributes('href')).toBe('/usb');
    const labels = page.findAll('aside form label[for]');
    expect(labels.length).toBeGreaterThan(20);
    for (const label of labels) {
      expect(page.find(`input[id="${label.attributes('for')}"]`).exists()).toBe(true);
    }
  });

  it('shows configured and incomplete state for each notification channel', async () => {
    const page = await openDevice();
    const panels = page.findAll('.collapse-panel');

    expect(panels).toHaveLength(10);
    expect(panels.map((panel) => panel.text())).toEqual([
      expect.stringContaining('飞书'),
      expect.stringContaining('0/1 项必填'),
      expect.stringContaining('0/1 项必填'),
      expect.stringContaining('0/4 项必填'),
      expect.stringContaining('0/1 项必填'),
      expect.stringContaining('0/2 项必填'),
      expect.stringContaining('0/1 项必填'),
      expect.stringContaining('0/1 项必填'),
      expect.stringContaining('0/1 项必填'),
      expect.stringContaining('0/2 项必填'),
    ]);
    expect(panels[0]?.text()).toContain('可用');
    expect(page.text()).toContain('1 / 10 个渠道可用');
  });

  it('disables testing and explains that edits must be saved first', async () => {
    const page = await openDevice();
    const testButton = page.findAll('button').find((button) => button.text() === '测试已保存渠道');

    expect(testButton?.attributes('disabled')).toBeUndefined();
    await page.get('aside .settings-grid input').setValue('设备名称已修改');
    await flushPromises();

    expect(testButton?.attributes('disabled')).toBeDefined();
    expect(page.text()).toContain('请先保存更改，再测试已保存的配置。');
    expect(api.mock.calls.some(([path]) => path === '/admin/devices/device-1/test')).toBe(false);
  });

  it('asks before discarding dirty edits and closes only after confirmation', async () => {
    const page = await openDevice();
    await page.get('aside .settings-grid input').setValue('设备名称已修改');
    expect(page.text()).toContain('请先保存更改，再测试已保存的配置。');
    await page.get('[data-testid="close-drawer"]').trigger('click');

    expect(confirmModal).toHaveBeenCalledWith(expect.objectContaining({
      title: '放弃未保存的更改？',
      cancelText: '继续编辑',
      okText: '放弃更改',
    }));
    expect(page.find('aside').exists()).toBe(true);

    const options = confirmModal.mock.calls[0]?.[0] as { onOk?: () => void } | undefined;
    expect(options?.onOk).toBeTypeOf('function');
    options?.onOk?.();
    await flushPromises();

    expect(page.find('aside').exists()).toBe(false);
  });

  it('saves edits and reloads the persisted configuration before enabling tests', async () => {
    const page = await openDevice();
    const name = '已保存的设备名称';
    await page.get('#device-name').setValue(name);
    const saved = { ...device, name };
    api.mockResolvedValueOnce({} as never)
      .mockResolvedValueOnce(structuredClone(saved) as never)
      .mockResolvedValueOnce([] as never)
      .mockResolvedValueOnce(summary as never)
      .mockResolvedValueOnce([saved] as never);
    const saveButton = page.findAll('button').find((button) => button.text() === '保存设置');
    await saveButton?.trigger('click');
    await flushPromises();

    expect(api).toHaveBeenCalledWith('/admin/devices/device-1', expect.objectContaining({
      method: 'PUT', body: expect.stringContaining(`"name":"${name}"`),
    }));
    expect((page.get('#device-name').element as HTMLInputElement).value).toBe(name);
    expect(saveButton?.attributes('disabled')).toBeDefined();
    expect(page.findAll('button').find((button) => button.text() === '测试已保存渠道')?.attributes('disabled')).toBeUndefined();
  });
});
