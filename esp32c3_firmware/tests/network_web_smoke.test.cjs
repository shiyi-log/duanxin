const assert = require('node:assert/strict');
const fs = require('node:fs');
const http = require('node:http');
const path = require('node:path');
const { test } = require('node:test');

// Install Playwright and its Chromium, or provide the path to an existing installation.
// Only this loopback mock is contacted. The board and actual firmware are not used.
const { chromium } = require(process.env.ESP32_PLAYWRIGHT_MODULE || 'playwright');
const webRoot = path.join(__dirname, '..', 'web');
const setupSsid = 'Smoke Test Wi-Fi';
const adminPassword = '88888888';
const apPassword = 'example-ap-for-test';
const testLog = 'Mock network maintenance ready';
const secretKeys = ['wifi_password', 'wifi2_password', 'ap_password', 'web_admin_password',
  'smtp_password', 'pushplus_token', 'gotify_token', 'telegram_bot_token', 'server_token'];
const firstSetupOps = new Set(['config.get', 'config.set', 'config.clear', 'config.save', 'wifi.scan']);
const assets = new Map([
  ['/', ['index.html', 'text/html']],
  ['/app.js', ['app.js', 'application/javascript']],
  ['/style.css', ['style.css', 'text/css']],
]);

async function startDevice(t, recovery = false) {
  let generation = recovery ? 1 : 0;
  let configuration = { mode: 'wifi', heartbeat_sec: 3600, keepalive_sec: 86400, smtp_port: '465' };
  if (recovery) Object.assign(configuration, { wifi_ssid: setupSsid, ap_password: apPassword, web_admin_password: adminPassword });
  let staged = { ...configuration };
  let safeMode = true;
  let apActive = true;
  const requests = [];
  const server = http.createServer(async (req, res) => {
    function send(code, body) {
      res.writeHead(code, { 'Content-Type': 'application/json' });
      res.end(JSON.stringify(body));
    }
    try {
      if (req.method === 'GET' && assets.has(req.url)) {
        const [file, type] = assets.get(req.url);
        res.writeHead(200, { 'Content-Type': `${type}; charset=utf-8` });
        res.end(fs.readFileSync(path.join(webRoot, file)));
        return;
      }
      if (req.method !== 'POST' || req.url !== '/api/maintenance') {
        send(404, {});
        return;
      }
      let raw = '';
      for await (const chunk of req) raw += chunk;
      const { op, id, key, value } = JSON.parse(raw);
      const supplied = req.headers['x-admin-password'];
      const authenticated = Boolean(configuration.web_admin_password) && supplied === configuration.web_admin_password;
      const allowed = op === 'status' || authenticated || (generation === 0 && safeMode && apActive && firstSetupOps.has(op));
      requests.push({ op, authenticated, allowed });
      if (!allowed) return send(401, { error: 'administrator password required' });
      const reply = data => send(200, { v: 1, id, ok: true, data });
      switch (op) {
        case 'status': return reply({ version: 'mock-network-smoke', mode: configuration.mode,
          config_valid: generation > 0, safe_mode: safeMode, ap_active: apActive,
          ap_ssid: apActive ? (generation > 0 ? 'ESP32-AP-000000' : 'SMS-Forwarder-AP') : '',
          wifi_connected: !apActive, web_available: true, modem_available: false,
          reason: safeMode && generation > 0 ? 'Mock recovery reason' : '' });
        case 'config.get': {
          const data = { ...staged, generation };
          for (const key of secretKeys) {
            data[key + '_configured'] = Boolean(staged[key]);
            data[key] = null;
          }
          return reply(data);
        }
        case 'wifi.scan': return reply([{ ssid: setupSsid, channel: 6, rssi: -50, authmode: 3 }]);
        case 'config.set': staged[key] = value; return reply({ staged: true });
        case 'config.clear': staged[key] = ''; return reply({ staged: true });
        case 'config.save': {
          if (staged.ap_password?.length < 8 || staged.web_admin_password?.length < 8 ||
              !staged.ap_password || !staged.web_admin_password) {
            return send(200, { v: 1, id, ok: false, error: 'configuration validation or NVS save failed' });
          }
          configuration = { ...staged };
          safeMode = false;
          return reply({ generation: ++generation, reboot_required: true });
        }
        case 'reboot': apActive = false; return reply({ rebooting: true });
        case 'logs': return reply([testLog]);
        default: return send(200, { v: 1, id, ok: false, error: 'unsupported mock operation' });
      }
    } catch {
      send(400, {});
    }
  });
  await new Promise((resolve, reject) => server.once('error', reject).listen(0, '127.0.0.1', resolve));
  t.after(() => new Promise(resolve => server.close(resolve)));
  return { url: `http://127.0.0.1:${server.address().port}`, requests,
    saved: () => ({ generation, ssid: configuration.wifi_ssid, apActive }) };
}

async function openBrowser(t, device) {
  const executablePath = process.env.ESP32_CHROMIUM_EXECUTABLE;
  const browser = await chromium.launch(executablePath ? { executablePath } : {});
  t.after(() => browser.close());
  const page = await browser.newPage();
  page.setDefaultTimeout(6000);
  const jsErrors = [];
  page.on('pageerror', error => jsErrors.push(error.message));
  await page.goto(device.url);
  return { page, jsErrors };
}

async function login(page, password) {
  await page.locator('#admin-password').fill(password);
  const result = page.waitForResponse(res => res.url().endsWith('/api/maintenance') &&
    res.request().postDataJSON()?.op === 'config.get');
  await page.locator('#login-form button[type=submit]').click();
  return (await result).status();
}

async function post(device, op) {
  return fetch(`${device.url}/api/maintenance`, { method: 'POST',
    headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ op }) });
}

test('browser provisions through the setup AP, reboots with the new credential, then logs in via Wi-Fi', { timeout: 25000 }, async t => {
  const device = await startDevice(t);
  const { page, jsErrors } = await openBrowser(t, device);
  assert.equal((await post(device, 'logs')).status, 401);
  assert.equal((await post(device, 'reboot')).status, 401);

  await page.locator('#wizard-next').click();
  await page.locator('#scan-wifi-button').click();
  await page.locator('#wifi-scan-results').selectOption(setupSsid);
  assert.equal(await page.locator('#setup-wifi-ssid').inputValue(), setupSsid);
  await page.locator('#wizard-next').click();
  await page.locator('#setup-admin-phone').fill('2025550101');
  await page.locator('#setup-ap-password').fill(apPassword);
  await page.locator('#setup-admin-password').fill(adminPassword);
  await page.locator('#setup-confirm').check();
  await page.locator('#setup-save').click();

  await page.waitForFunction(() => /正在重启/.test(document.querySelector('#notice').textContent));
  assert.deepEqual(device.saved(), { generation: 1, ssid: setupSsid, apActive: false });
  assert.ok(device.requests.some(request => request.op === 'reboot' && request.authenticated && request.allowed));

  await page.reload();
  assert.equal(await login(page, 'example-incorrect'), 401);
  assert.equal(await login(page, adminPassword), 200);
  await page.locator('#save-button:enabled').waitFor();
  assert.equal(await page.locator('#config-form [name=wifi_ssid]').inputValue(), setupSsid);
  assert.equal(await page.locator('#config-form [name=web_admin_password]').inputValue(), '');
  assert.deepEqual(jsErrors, []);
});

test('configured recovery AP requires the existing administrator password to repair network settings', { timeout: 20000 }, async t => {
  const device = await startDevice(t, true);
  const { page, jsErrors } = await openBrowser(t, device);
  assert.equal((await post(device, 'config.get')).status, 401);
  assert.equal((await post(device, 'wifi.scan')).status, 401);
  assert.equal(await login(page, 'example-incorrect'), 401);
  assert.equal(await login(page, adminPassword), 200);
  await page.locator('#save-button:enabled').waitFor();
  assert.equal(await page.locator('#config-form [name=wifi_ssid]').inputValue(), setupSsid);
  await page.waitForFunction((expected) => document.querySelector('#log-output').textContent.includes(expected), testLog);
  await page.locator('#config-form [name=wifi_ssid]').fill('Repaired Wi-Fi');
  await page.locator('#save-button').click();
  await page.waitForFunction(() => /第 2 代/.test(document.querySelector('#notice').textContent));
  assert.deepEqual(device.saved(), { generation: 2, ssid: 'Repaired Wi-Fi', apActive: true });
  await page.locator('#reboot-button').click();
  await page.waitForFunction(() => /正在重启/.test(document.querySelector('#notice').textContent));
  assert.equal(device.saved().apActive, false);
  assert.deepEqual(jsErrors, []);
});
