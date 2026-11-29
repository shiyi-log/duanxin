const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const test = require("node:test");
const vm = require("node:vm");

// These tests execute the real UI scripts with in-memory HTTP/USB substitutes.
// No listening socket, browser permission, USB device, or notification service is used.
const variants = [
  {name: "network page", script: "web/app.js", hostname: "device.test"},
  {name: "USB panel over HTTP", script: "tools/usb_panel/static/app.js", hostname: "device.test"},
  {name: "USB panel over WebSerial", script: "tools/usb_panel/static/app.js", hostname: "localhost", usb: true},
];

const emptyConfig = {
  mode: "wifi", generation: 3, wifi_ssid: "In-memory test network", monitor_enrolled: false,
  wifi_password_configured: true, ap_password_configured: true, web_admin_password_configured: true,
  feishu_webhook_url_configured: false, dingtalk_webhook_url_configured: false,
  wecom_webhook_url_configured: false, custom_webhook_url_configured: false,
  smtp_host: "", smtp_port: "465", smtp_user: "", smtp_password: null,
  smtp_password_configured: false, smtp_to: "", telegram_bot_token_configured: false,
  telegram_chat_id: "", bark_device_key_configured: false, pushplus_token_configured: false,
  serverchan_url_configured: false, gotify_url: "", gotify_token_configured: false,
};

async function settle() {
  // Allow script promises and ReadableStream readers to finish without waiting for real polling delays.
  for (let index = 0; index < 3; index += 1) await new Promise(resolve => setImmediate(resolve));
}

function makeHarness(variant, onNotificationRequest, onMonitorEnrollment) {
  const elements = new Map();
  const listeners = new Map();
  const requests = [];
  const pollingTimers = new Map();
  const realTimers = new Set();
  let nextElement = 0;
  let nextTimer = 0;
  let offline = false;
  let serialController;
  let serialReadable;
  let serialOpened = false;
  const confirmMessages = [];
  const currentConfig = {...emptyConfig, monitor_url: "", device_id: "", device_key_configured: false, cellular_apn: ""};
  const migrationFields = new Set([
    "feishu_webhook_url", "feishu_sign_secret", "dingtalk_webhook_url", "dingtalk_sign_secret",
    "wecom_webhook_url", "smtp_host", "smtp_port", "smtp_user", "smtp_password", "smtp_to", "smtp_from",
    "custom_webhook_url", "custom_webhook_token", "telegram_bot_token", "telegram_chat_id", "bark_url",
    "bark_device_key", "pushplus_token", "serverchan_url", "gotify_url", "gotify_token",
  ]);
  const encoder = new TextEncoder();
  const decoder = new TextDecoder();

  function element(selector) {
    if (!elements.has(selector)) {
      const classes = new Set();
      const node = {
        className: "", textContent: "", value: "", placeholder: "", hidden: false,
        disabled: false, checked: false, children: [], dataset: {}, files: [],
        scrollHeight: 0, scrollTop: 0,
        classList: {
          add(name) { classes.add(name); },
          remove(name) { classes.delete(name); },
          contains(name) { return classes.has(name); },
          toggle(name, force) {
            if (force === undefined ? !classes.has(name) : force) classes.add(name);
            else classes.delete(name);
          },
        },
        addEventListener(type, callback) { listeners.set(`${selector}:${type}`, callback); },
        querySelector(childSelector) { return element(`${selector}:${childSelector}`); },
        querySelectorAll() { return []; },
        replaceChildren(...children) { this.children = [...children]; },
        append(...children) { this.children.push(...children); },
      };
      elements.set(selector, node);
    }
    return elements.get(selector);
  }

  const form = element("#config-form");
  const fields = [...Object.keys(emptyConfig).filter(key => !key.endsWith("_configured")), "monitor_url", "cellular_apn"]
    .map(name => ({name, value: "", placeholder: "", addEventListener(type, callback) { listeners.set(`[name="${name}"]:${type}`, callback); }}));
  form.elements = {namedItem: name => fields.find(field => field.name === name) || null};
  form.querySelector = selector => selector === "fieldset" ? element("#config-fieldset") : null;
  form.querySelectorAll = selector => selector === "[name]" ? fields : [];
  element("#notification-migration-fields").contains = input => migrationFields.has(input.name);

  function schedule(callback, delay, ...args) {
    if (delay === 1000) {
      const timer = {poll: ++nextTimer};
      pollingTimers.set(timer, () => callback(...args));
      return timer;
    }
    // USB connection readiness is immediate in this substitute. Keep serial request/cleanup
    // timeouts real and cancellable so they cannot overtake their mocked response.
    const timer = setTimeout(() => {
      realTimers.delete(timer);
      callback(...args);
    }, delay === 180 ? 0 : delay);
    realTimers.add(timer);
    return timer;
  }

  function cancel(timer) {
    if (pollingTimers.delete(timer)) return;
    clearTimeout(timer);
    realTimers.delete(timer);
  }

  async function responseFor(payload) {
    let data;
    if (payload.op === "status") {
      data = {config_valid: true, safe_mode: false, wifi_connected: true, mode: "wifi", ap_active: false};
    } else if (payload.op === "config.get") {
      data = {...currentConfig};
    } else if (payload.op === "logs") {
      data = ["in-memory maintenance ready"];
    } else if (payload.op === "config.set") {
      currentConfig[payload.key] = payload.value;
      data = "ok";
    } else if (payload.op === "config.save") {
      data = {generation: 4};
    } else if (payload.op === "monitor.enroll") {
      if (!onMonitorEnrollment) throw new Error("unexpected monitor enrollment");
      currentConfig.monitor_url = payload.monitor_url;
      if (!currentConfig.device_id) currentConfig.device_id = "pending-device-123456";
      currentConfig.device_key_configured = true;
      currentConfig.monitor_enrolled = false;
      data = await onMonitorEnrollment(payload, currentConfig);
      if (data?.ok === false) return data;
      currentConfig.device_id = data.device_id || currentConfig.device_id;
      currentConfig.monitor_enrolled = true;
      for (const key of migrationFields) {
        currentConfig[key] = key === "smtp_port" ? "465" : "";
        if (`${key}_configured` in currentConfig) currentConfig[`${key}_configured`] = false;
      }
      data = {device_id: currentConfig.device_id, legacy_credentials_cleared: true, monitor_enrolled: true, ...data};
    } else {
      throw new Error(`unexpected operation: ${payload.op}`);
    }
    return data?.ok === false ? data : {ok: true, data};
  }

  const port = {
    getInfo() { return {usbVendorId: 0x303a, usbProductId: 0x1001}; },
    get readable() { return serialReadable; },
    writable: {getWriter() {
      return {
        async write(bytes) {
          const payload = JSON.parse(decoder.decode(bytes).trim());
          requests.push({transport: "usb", payload});
          const response = await responseFor(payload);
          serialController.enqueue(encoder.encode(`@${JSON.stringify({...response, id: payload.id})}\r\n`));
        },
        releaseLock() {},
      };
    }},
    async open() {
      assert.equal(serialOpened, false, "the substitute USB port cannot be opened twice");
      serialOpened = true;
      serialReadable = new ReadableStream({start(controller) { serialController = controller; }});
    },
    async close() { serialOpened = false; },
  };

  const context = {
    document: {
      querySelector: element,
      querySelectorAll: () => [],
      createElement: tag => element(`created:${tag}:${++nextElement}`),
    },
    location: {hostname: variant.hostname},
    navigator: {serial: {
      async getPorts() { return [port]; },
      async requestPort() { return port; },
      addEventListener() {},
    }},
    async fetch(url, options) {
      assert.equal(url, "/api/maintenance", "HTTP substitute accepts only the maintenance API");
      const payload = JSON.parse(options.body);
      requests.push({transport: "http", payload, headers: options.headers});
      if (offline) throw new Error("simulated Wi-Fi connection lost");
      const response = await responseFor(payload);
      return {ok: true, status: 200, async json() { return response; }, async text() { return ""; }};
    },
    TextEncoder, TextDecoder, ReadableStream, URL, console,
    setTimeout: schedule, clearTimeout: cancel,
    confirm: message => { confirmMessages.push(message); return true; },
  };
  const source = fs.readFileSync(path.join(__dirname, "..", variant.script), "utf8");
  vm.runInNewContext(source, context, {filename: variant.script});

  return {
    element, requests, confirmMessages,
    field(name) { return form.elements.namedItem(name); },
    setEnrolled() {
      currentConfig.device_id = "device-1234567890abcdef";
      currentConfig.device_key_configured = true;
      currentConfig.monitor_url = "https://monitor.example.com";
      currentConfig.monitor_enrolled = true;
    },
    setPending() {
      currentConfig.device_id = "pending-device-123456";
      currentConfig.device_key_configured = true;
      currentConfig.monitor_url = "https://monitor.example.com";
      currentConfig.monitor_enrolled = false;
    },
    setLegacyNotificationConfig() {
      currentConfig.smtp_host = "smtp.legacy.example";
      currentConfig.smtp_user = "legacy@example.com";
      currentConfig.smtp_to = "alerts@example.com";
      currentConfig.smtp_password = "legacy-secret";
      currentConfig.smtp_password_configured = true;
    },
    configValue(key) { return currentConfig[key]; },
    clickElement(key, event) { return listeners.get(key)(event); },
    async connect() {
      await settle();
      if (variant.usb) await listeners.get("#pair-usb-button:click")();
      else {
        element("#admin-password").value = "88888888";
        await listeners.get("#login-form:submit")({preventDefault() {}});
      }
      await settle();
      assert.equal(element("#config-fieldset").disabled, false, "fixture must reach management mode");
    },
    async disconnect() {
      if (variant.usb) await listeners.get("#disconnect-button:click")();
      else offline = true;
      await settle();
    },
    async reconnect() {
      offline = false;
      if (variant.usb) await listeners.get("#pair-usb-button:click")();
      await settle();
    },
    notificationRequests() { return requests.filter(entry => entry.payload.op.startsWith("notify.")); },
    async cleanup() {
      if (variant.usb && serialOpened) await listeners.get("#disconnect-button:click")();
      for (const timer of realTimers) clearTimeout(timer);
      realTimers.clear();
      pollingTimers.clear();
    },
  };
}

for (const variant of variants) {
  test(`${variant.name}: legacy channels remain visible before migration and no device test action exists`, async t => {
    const htmlPath = path.join(__dirname, "..", variant.script.replace("app.js", "index.html"));
    const html = fs.readFileSync(htmlPath, "utf8");
    const script = fs.readFileSync(path.join(__dirname, "..", variant.script), "utf8");
    const harness = makeHarness(variant, () => { throw new Error("firmware must not send notifications"); });
    t.after(() => harness.cleanup());
    await harness.connect();
    assert.doesNotMatch(html, /notification-test-button|notification-test-results/);
    assert.doesNotMatch(script, /notify\.test/);
    assert.equal(harness.element("#notification-migration-fields").classList.contains("hidden"), false);
    assert.equal(harness.element("#notification-centralized").classList.contains("hidden"), true);
    assert.equal(harness.notificationRequests().length, 0);
  });

  test(`${variant.name}: the default SMTP port alone is shown as unconfigured`, async t => {
    const harness = makeHarness(variant, () => { throw new Error("notification should not be sent"); });
    t.after(() => harness.cleanup());
    await harness.connect();
    const smtp = harness.element('[data-notification-status="smtp"]');
    assert.equal(smtp.textContent, "未配置");
    assert.equal(smtp.dataset.state, "incomplete");
    assert.equal(harness.element("#notification-configured-count").textContent, "0/10 个旧渠道配置已保存");
    assert.equal(harness.notificationRequests().length, 0);
  });

  test(`${variant.name}: verified monitor enrollment clears legacy credentials and keeps USB maintenance`, async t => {
    const harness = makeHarness(variant, () => { throw new Error("notification should not be sent"); }, async (payload, config) => {
      assert.deepEqual(Object.keys(payload).filter(key => !["id", "v"].includes(key)).sort(), ["code", "monitor_url", "op"]);
      assert.equal(payload.code, "enrollment-code-123");
      assert.equal(payload.monitor_url, "https://monitor.example.com");
      assert.equal(config.monitor_url, "https://monitor.example.com");
      assert.equal(config.smtp_host, "smtp.legacy.example");
      assert.equal(config.smtp_password, "legacy-secret");
      return {device_id: "device-1234567890abcdef"};
    });
    t.after(() => harness.cleanup());
    harness.setLegacyNotificationConfig();
    await harness.connect();
    harness.field("monitor_url").value = "https://monitor.example.com/";
    harness.element("#monitor-enrollment-code").value = "enrollment-code-123";
    await harness.clickElement("#monitor-enroll-button:click");

    const operations = harness.requests.filter(item => item.payload.op === "monitor.enroll");
    assert.equal(operations.length, 1);
    assert.equal(operations[0].payload.monitor_url, "https://monitor.example.com");
    assert.equal(harness.element("#monitor-enrollment-code").value, "");
    assert.equal(harness.element("#monitor-device-id").value, "device-1234567890abcdef");
    assert.equal(harness.element("#monitor-enrollment-state").textContent, "已接入");
    assert.equal(harness.element("#monitor-enroll-button").disabled, true);
    assert.equal(harness.element("#monitor-enroll-button").classList.contains("hidden"), true);
    assert.equal(harness.element("#monitor-enrollment-code-field").classList.contains("hidden"), true);
    assert.equal(
      harness.element("#notification-migration-fields").classList.contains("hidden"),
      true,
    );
    assert.equal(harness.element("#notification-centralized").classList.contains("hidden"), false);
    assert.equal(harness.configValue("smtp_host"), "");
    assert.equal(harness.configValue("smtp_password"), "");
    assert.equal(harness.configValue("monitor_enrolled"), true);
    assert.equal(harness.field("monitor_url").readOnly, true);
    assert.equal(harness.confirmMessages.length, 1);
    assert.match(harness.confirmMessages[0], /服务端登记、设备密钥心跳验证/);
    assert.match(harness.confirmMessages[0], /USB 配置入口/);
    assert.equal(harness.field("smtp_host").value, "");
    assert.equal(harness.field("smtp_password").value, "");
    assert.match(harness.element("#notice").textContent, /旧渠道凭据已清除/);
    assert.match(harness.element("#notice").textContent, /USB 配置入口仍可使用/);
  });

  test(`${variant.name}: an enrolled device cannot repeat migration and normal saves exclude legacy channels`, async t => {
    const harness = makeHarness(variant, () => { throw new Error("notification should not be sent"); }, async () => {
      throw new Error("an enrolled device must not consume another enrollment code");
    });
    t.after(() => harness.cleanup());
    harness.setEnrolled();
    await harness.connect();
    assert.equal(harness.element("#monitor-enroll-button").disabled, true);
    assert.equal(
      harness.element("#notification-migration-fields").classList.contains("hidden"),
      true,
    );
    assert.equal(harness.element("#notification-centralized").classList.contains("hidden"), false);
    assert.equal(harness.field("monitor_url").readOnly, true);
    await harness.clickElement("#monitor-enroll-button:click");
    assert.equal(harness.requests.filter(item => item.payload.op === "monitor.enroll").length, 0);

    harness.field("smtp_host").value = "smtp.updated.example";
    await harness.clickElement("#save-button:click");
    assert.equal(
      harness.requests.some(item => item.payload.op === "config.set" && item.payload.key === "smtp_host"),
      false,
    );
    assert.ok(harness.requests.some(item => item.payload.op === "config.set" && item.payload.key === "monitor_url"));
  });

  test(`${variant.name}: rejected enrollment preserves the code and legacy notification controls`, async t => {
    const harness = makeHarness(variant, () => { throw new Error("notification should not be sent"); }, async (_payload, config) => {
      config.device_id = "pending-device-123456";
      config.device_key_configured = true;
      config.monitor_enrolled = false;
      return {ok: false, error: "enrollment code is invalid"};
    });
    t.after(() => harness.cleanup());
    await harness.connect();
    harness.field("monitor_url").value = "https://monitor.example.com";
    harness.setLegacyNotificationConfig();
    harness.element("#monitor-enrollment-code").value = "bad-code-123456";
    await harness.clickElement("#monitor-enroll-button:click");
    assert.equal(harness.element("#monitor-enrollment-code").value, "bad-code-123456");
    assert.equal(harness.element("#monitor-enrollment-state").textContent, "待重试");
    assert.equal(harness.element("#monitor-device-id").value, "pending-device-123456");
    assert.equal(harness.field("monitor_url").readOnly, false);
    assert.equal(harness.element("#notification-migration-fields").classList.contains("hidden"), false);
    assert.equal(harness.element("#notification-centralized").classList.contains("hidden"), true);
    assert.equal(harness.element("#notice").classList.contains("error"), true);
    assert.equal(harness.configValue("smtp_password"), "legacy-secret");
    assert.equal(harness.field("smtp_host").value, "smtp.legacy.example");
    assert.equal(harness.requests.filter(item => item.payload.op === "monitor.enroll").length, 1);
  });

  test(`${variant.name}: a pending identity can correct and save the monitor URL`, async t => {
    const harness = makeHarness(variant, () => { throw new Error("notification should not be sent"); });
    t.after(() => harness.cleanup());
    harness.setPending();
    await harness.connect();
    assert.equal(harness.element("#monitor-enrollment-state").textContent, "待完成");
    assert.equal(harness.field("monitor_url").readOnly, false);
    harness.field("monitor_url").value = "https://monitor-recovered.example.com";
    await harness.clickElement("#save-button:click");
    assert.ok(harness.requests.some(item =>
      item.payload.op === "config.set" && item.payload.key === "monitor_url" &&
      item.payload.value === "https://monitor-recovered.example.com"));
  });

  test(`${variant.name}: cellular mode reveals and saves the APN field`, async t => {
    const harness = makeHarness(variant, () => { throw new Error("notification should not be sent"); });
    t.after(() => harness.cleanup());
    await harness.connect();
    harness.field("mode").value = "cellular";
    await harness.clickElement('[name="mode"]:change', {target: harness.field("mode")});
    assert.equal(harness.element("#cellular-apn-field").classList.contains("hidden"), false);
    harness.field("cellular_apn").value = "internet.example";
    await harness.clickElement("#save-button:click");
    assert.ok(harness.requests.some(item => item.payload.op === "config.set" && item.payload.key === "cellular_apn" && item.payload.value === "internet.example"));
  });
}
