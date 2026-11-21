(() => {
  const $ = (selector) => document.querySelector(selector);
  const form = $("#config-form");
  const fieldset = form.querySelector("fieldset");
  const notice = $("#notice");
  const logOutput = $("#log-output");
  const configuredSecrets = new Set();
  let adminPassword = "";
  let wizardStep = 0;
  let setupReady = false;
  let setupSaving = false;

  function setNotice(message, error = false) {
    notice.textContent = message;
    notice.classList.toggle("error", error);
  }

  function setConnected(authenticated, message) {
    const badge = $("#connection-state");
    badge.textContent = message || (authenticated ? "管理端已连接" : "未登录");
    badge.className = `state ${authenticated || setupReady ? "state-online" : "state-idle"}`;
    $("#sidebar-connection").textContent = badge.textContent;
    $("#device-ready").textContent = setupReady ? "可配置" : "等待连接";
    $("#device-ready").className = `state ${setupReady ? "state-online" : "state-idle"}`;
    fieldset.disabled = !authenticated;
    $("#save-button").disabled = !authenticated;
    $("#export-button").disabled = !authenticated;
    $("#reboot-button").disabled = !authenticated;
    $("#reset-button").disabled = !authenticated;
    $("#ota-section").classList.toggle("hidden", !authenticated);
  }

  async function request(payload) {
    const response = await fetch("/api/maintenance", {
      method: "POST",
      headers: {"Content-Type": "application/json", "X-Admin-Password": adminPassword},
      body: JSON.stringify(payload),
    });
    if (response.status === 401) throw new Error("需要正确的网页管理员密码。");
    if (!response.ok) throw new Error(await response.text() || `HTTP ${response.status}`);
    const result = await response.json();
    if (!result.ok) throw new Error(result.error || "命令失败");
    return result.data;
  }

  function setFormValue(key, value) {
    const input = form.elements.namedItem(key);
    if (input && value !== null && value !== undefined) input.value = String(value);
  }

  function setWizardValue(selector, value) {
    const input = $(selector);
    if (value !== null && value !== undefined) input.value = String(value);
  }

  function setMode(mode) {
    const cellularDisabled = mode !== "cellular";
    $("#cellular-disabled").checked = cellularDisabled;
    $("#wifi-setup-fields").classList.toggle("hidden", !cellularDisabled);
    $("#cellular-notice").classList.toggle("hidden", cellularDisabled);
  }

  function renderWizardStep() {
    document.querySelectorAll("[data-step-panel]").forEach(panel => {
      const active = Number(panel.dataset.stepPanel) === wizardStep;
      panel.classList.toggle("active", active);
      panel.hidden = !active;
    });
    document.querySelectorAll("[data-step-indicator]").forEach(item => {
      const step = Number(item.dataset.stepIndicator);
      item.classList.toggle("active", step === wizardStep);
      item.classList.toggle("complete", step < wizardStep);
    });
    $("#wizard-back").disabled = wizardStep === 0;
    $("#wizard-next").classList.toggle("hidden", wizardStep === 2);
    $("#setup-save").classList.toggle("hidden", wizardStep !== 2);
    $("#wizard-step-label").textContent = `第 ${wizardStep + 1} 步，共 3 步`;
    $("#wizard-next").disabled = wizardStep === 0 && !setupReady;
    $("#setup-save").disabled = setupSaving || !setupReady || !$("#setup-confirm").checked;
  }

  function showInitialization(reason) {
    $("#initialize-view").classList.remove("hidden");
    $("#management-view").classList.add("hidden");
    $("#management-nav").classList.add("hidden");
    $("#page-heading").textContent = "设备初始化";
    $("#setup-reason").textContent = reason || "首次配置或故障恢复";
    $("#selected-device-name").textContent = setupReady ? "ESP32 设备已连接" : "等待设备配网热点";
    wizardStep = 0;
    renderWizardStep();
  }

  function showManagement(title = "设备管理") {
    $("#initialize-view").classList.add("hidden");
    $("#management-view").classList.remove("hidden");
    $("#management-nav").classList.remove("hidden");
    $("#page-heading").textContent = title;
  }

  function updateStatusView(data) {
    $("#status-version").textContent = data.version || "--";
    $("#status-mode").textContent = data.mode === "cellular" ? "4G" : data.mode === "wifi" ? "Wi-Fi" : "--";
    $("#status-wifi").textContent = data.wifi_connected ? "已连接" : "未连接";
    $("#status-cellular").textContent = data.modem_available ? "蜂窝模块可用" : "蜂窝模块未启用";
    $("#status-ap").textContent = data.ap_active === true ? (data.ap_ssid || "广播中") : data.ap_active === false ? "已关闭" : "按网络状态切换";
    return data;
  }

  async function loadStatus() {
    return updateStatusView(await request({op: "status"}));
  }

  async function loadConfig() {
    const data = await request({op: "config.get"});
    configuredSecrets.clear();
    for (const [key, value] of Object.entries(data)) {
      if (key.endsWith("_configured")) {
        const secretKey = key.slice(0, -11);
        if (value) configuredSecrets.add(secretKey);
        const input = form.elements.namedItem(secretKey);
        if (input && value) input.placeholder = "已保存；留空保持不变";
      } else {
        setFormValue(key, value);
      }
    }
    setWizardValue("#setup-wifi-ssid", data.wifi_ssid || "");
    setWizardValue("#setup-wifi2-ssid", data.wifi2_ssid || "");
    setWizardValue("#setup-admin-phone", data.admin_phone || "");
    setMode(data.mode || "wifi");
    $("#setup-wifi-password").placeholder = data.wifi_password_configured ? "已保存密码留空表示不更改" : "Wi-Fi 密码（开放网络可留空）";
    $("#setup-wifi2-password").placeholder = data.wifi2_password_configured ? "已保存密码留空表示不更改" : "备用 Wi-Fi 密码";
    $("#setup-ap-password").placeholder = data.ap_password_configured ? "已设置密码留空表示不更改" : "首次设置至少 8 位";
    $("#setup-admin-password").placeholder = data.web_admin_password_configured ? "已设置密码留空表示不更改" : "首次设置至少 8 位";
    setNotice(`已读取配置 · 第 ${data.generation || 0} 代`);
    return data;
  }

  async function loadLogs() {
    const data = await request({op: "logs"});
    logOutput.textContent = Array.isArray(data) ? data.join("\n") : "";
    logOutput.scrollTop = logOutput.scrollHeight;
  }

  async function refreshAll() {
    const status = await loadStatus();
    if (adminPassword && status.config_valid) {
      try {
        await loadConfig();
      } catch (error) {
        adminPassword = "";
        showLogin(status);
        throw error;
      }
      setConnected(true, status.safe_mode ? "已登录 · 故障恢复" : "管理端已连接");
      $("#transport-section").classList.add("hidden");
      $("#login-form").classList.add("hidden");
      showManagement(status.safe_mode ? "恢复管理" : "设备管理");
      if (status.safe_mode) setNotice("已登录恢复管理。修正网络设置后，请保存并重启设备。");
      return status;
    }
    adminPassword = "";
    if (!status.config_valid && status.safe_mode && status.ap_active) {
      await loadConfig();
      setupReady = true;
      setConnected(false, "已连接配网热点");
      $("#transport-section").classList.add("hidden");
      showInitialization("首次配网");
      setNotice("设备已连接，可以开始配置网络与管理凭据。");
    } else if (!status.config_valid) {
      setupReady = false;
      setConnected(false, "等待配网热点");
      $("#transport-section").classList.add("hidden");
      showInitialization("等待设备配网热点");
      setNotice("设备尚未开始广播配网热点。连接热点后刷新本页。");
    } else {
      showLogin(status);
    }
    return status;
  }

  function showLogin(status) {
    setupReady = false;
    setConnected(false, status.safe_mode ? "故障恢复 · 未登录" : "未登录");
    $("#initialize-view").classList.add("hidden");
    $("#management-view").classList.add("hidden");
    $("#management-nav").classList.add("hidden");
    $("#page-heading").textContent = status.safe_mode ? "设备恢复" : "设备管理";
    $("#transport-section").classList.remove("hidden");
    $("#login-form").classList.remove("hidden");
    setNotice(status.safe_mode ? "输入现有网页管理员密码后，可修复网络配置。" : "输入网页管理员密码以管理设备。");
  }

  async function scanWifi(list = $("#wifi-scan-results")) {
    const data = await request({op: "wifi.scan"});
    list.replaceChildren();
    if (!Array.isArray(data) || data.length === 0) {
      const empty = document.createElement("option");
      empty.textContent = "未发现 Wi-Fi 网络";
      empty.disabled = true;
      list.append(empty);
      list.hidden = false;
      setNotice("附近没有扫描到可用 Wi-Fi，请检查路由器或手动输入网络名称。", true);
      return;
    }
    data.forEach(network => {
      const option = document.createElement("option");
      option.value = network.ssid || "";
      const signal = network.rssi <= -75 ? "弱" : network.rssi <= -60 ? "中" : "强";
      const secured = network.authmode === 0 ? "开放" : "需密码";
      option.textContent = `${network.ssid || "（隐藏网络）"} · 信号${signal} · ${secured} · CH ${network.channel}`;
      list.append(option);
    });
    list.selectedIndex = -1;
    list.hidden = false;
    setNotice(`扫描到 ${data.length} 个 Wi-Fi 网络，选择网络后填写密码。`);
  }

  function setFormValueIfPresent(key, value) {
    const input = form.elements.namedItem(key);
    if (input) input.value = value;
  }

  function validateSetup() {
    const cellularDisabled = $("#cellular-disabled").checked;
    if (!$("#setup-confirm").checked) throw new Error("请确认设备及配置内容后继续。");
    if (cellularDisabled && !$("#setup-wifi-ssid").value.trim()) throw new Error("Wi-Fi 模式需要填写上游 Wi-Fi 名称。");
    const apPassword = $("#setup-ap-password").value;
    if (!configuredSecrets.has("ap_password") && apPassword.length < 8) throw new Error("首次初始化需要设置至少 8 位的配网 AP 密码。");
    if (apPassword && (apPassword.length < 8 || apPassword.length > 63)) throw new Error("配网 AP 密码长度应为 8 至 63 位。");
    const webPassword = $("#setup-admin-password").value;
    if (!configuredSecrets.has("web_admin_password") && webPassword.length < 8) throw new Error("首次初始化需要设置至少 8 位的网页管理员密码。");
    if (webPassword && webPassword.length < 8) throw new Error("网页管理员密码至少需要 8 位。");
  }

  async function saveSetup() {
    validateSetup();
    const mode = $("#cellular-disabled").checked ? "wifi" : "cellular";
    setFormValueIfPresent("mode", mode);
    setFormValueIfPresent("wifi_ssid", $("#setup-wifi-ssid").value.trim());
    setFormValueIfPresent("wifi2_ssid", $("#setup-wifi2-ssid").value.trim());
    setFormValueIfPresent("admin_phone", $("#setup-admin-phone").value.trim());
    setFormValueIfPresent("wifi_password", $("#setup-wifi-password").value);
    setFormValueIfPresent("wifi2_password", $("#setup-wifi2-password").value);
    setFormValueIfPresent("ap_password", $("#setup-ap-password").value);
    setFormValueIfPresent("web_admin_password", $("#setup-admin-password").value);
    await saveConfig(false);
    setupReady = false;
    $("#setup-wifi-password").value = "";
    $("#setup-wifi2-password").value = "";
    $("#setup-ap-password").value = "";
    $("#setup-admin-password").value = "";
    $("#setup-confirm").checked = false;
    setConnected(true);
    showManagement();
    try {
      await request({op: "reboot"});
      setNotice(mode === "wifi"
        ? "配置已保存，设备正在重启。请切回上游 Wi-Fi；如果连接失败，请重新连接设备热点。"
        : "配置已保存，设备正在重启。请重新连接设备热点。");
    } catch (error) {
      setNotice(`配置已保存，未能确认重启：${error.message}。可在维护区手动重试。`, true);
    }
  }

  function formValue(key) {
    const input = form.elements.namedItem(key);
    return input ? input.value : "";
  }

  async function saveConfig(refreshStatus = true) {
    const fields = Array.from(form.querySelectorAll("[name]"));
    for (const input of fields) {
      const key = input.name;
      const value = input.value;
      const clear = form.querySelector(`[data-clear="${key}"]`);
      const secret = Boolean(clear);
      if (secret && !value && !(clear && clear.checked)) continue;
      await request(clear && clear.checked && !value
        ? {op: "config.clear", key}
        : {op: "config.set", key, value});
    }
    const saved = await request({op: "config.save"});
    if (formValue("web_admin_password")) adminPassword = formValue("web_admin_password");
    for (const input of fields) {
      if (input.type === "password") input.value = "";
    }
    form.querySelectorAll("[data-clear]").forEach(node => { node.checked = false; });
    if (refreshStatus) await loadStatus();
    setNotice(`配置已保存 · 第 ${saved.generation} 代。重启后应用网络变更。`);
  }

  async function sendNotificationTest() {
    const title = $("#notification-test-title").value.trim();
    const body = $("#notification-test-body").value.trim();
    if (new TextEncoder().encode(title).length >= 128) throw new Error("测试通知标题不能超过 127 字节。");
    if (new TextEncoder().encode(body).length >= 1024) throw new Error("测试通知正文不能超过 1023 字节。");
    const payload = {op: "notify.test"};
    if (title) payload.title = title;
    if (body) payload.body = body;
    const result = await request(payload);
    const providers = Array.isArray(result?.providers) ? result.providers : [];
    const successfulProviders = providers.filter(provider => provider && provider.ok && provider.provider).map(provider => provider.provider);
    const failedProviders = providers.filter(provider => !provider || !provider.ok).map(provider => {
      const name = provider?.provider || "未知渠道";
      return provider?.status_code ? `${name}（HTTP ${provider.status_code}）` : name;
    });
    const configured = Number.isFinite(result?.configured) ? result.configured : providers.length;
    const succeeded = Number.isFinite(result?.succeeded) ? result.succeeded : successfulProviders.length;
    if (result?.sent === false || succeeded < configured) {
      const details = [
        successfulProviders.length ? `成功：${successfulProviders.join("、")}` : "",
        failedProviders.length ? `失败：${failedProviders.join("、")}` : "",
      ].filter(Boolean).join("；");
      setNotice(`测试通知部分成功 · ${succeeded}/${configured} 个渠道${details ? ` · ${details}` : ""}`, true);
      return;
    }
    setNotice(`测试通知已发送${successfulProviders.length ? ` · ${successfulProviders.join("、")}` : ""}`);
  }

  async function exportConfig() {
    const data = await request({op: "config.export"});
    const blob = new Blob([JSON.stringify(data, null, 2)], {type: "application/json"});
    const link = document.createElement("a");
    link.href = URL.createObjectURL(blob);
    link.download = "wifi-forwarder-config.json";
    link.click();
    URL.revokeObjectURL(link.href);
    setNotice("配置已导出。导出文件包含密钥，请妥善保管。");
  }

  async function importConfig(file) {
    const config = JSON.parse(await file.text());
    const result = await request({op: "config.import", config});
    if (config.web_admin_password) adminPassword = config.web_admin_password;
    await refreshAll();
    setNotice(`配置已导入并保存 · 第 ${result.generation} 代。重启后应用网络变更。`);
  }

  async function uploadFirmware(file) {
    const response = await fetch("/api/ota", {
      method: "POST",
      headers: {"Content-Type": "application/octet-stream", "X-Admin-Password": adminPassword},
      body: file,
    });
    if (response.status === 401) throw new Error("需要正确的网页管理员密码。");
    if (!response.ok) throw new Error(await response.text() || `HTTP ${response.status}`);
    setNotice("固件已验证，设备正在重启。");
  }

  $("#refresh-button").addEventListener("click", () => refreshAll().catch(error => setNotice(error.message, true)));
  $("#scan-wifi-button").addEventListener("click", () => scanWifi().catch(error => setNotice(`Wi-Fi 扫描失败：${error.message}`, true)));
  $("#scan-wifi-manage").addEventListener("click", () => scanWifi($("#wifi-scan-results-manage")).catch(error => setNotice(`Wi-Fi 扫描失败：${error.message}`, true)));
  $("#wifi-scan-results-manage").addEventListener("change", event => setFormValue("wifi_ssid", event.target.value));
  $("#wifi-scan-results").addEventListener("change", event => { $("#setup-wifi-ssid").value = event.target.value; });
  $("#cellular-disabled").addEventListener("change", () => setMode($("#cellular-disabled").checked ? "wifi" : "cellular"));
  $("#wizard-back").addEventListener("click", () => { wizardStep = Math.max(0, wizardStep - 1); renderWizardStep(); });
  $("#wizard-next").addEventListener("click", () => {
    if (!setupReady) return setNotice("请先连接设备配网热点。", true);
    if (wizardStep === 1 && $("#cellular-disabled").checked && !$("#setup-wifi-ssid").value.trim()) return setNotice("Wi-Fi 模式需要填写上游 Wi-Fi 名称。", true);
    wizardStep = Math.min(2, wizardStep + 1);
    renderWizardStep();
  });
  $("#setup-confirm").addEventListener("change", renderWizardStep);
  $("#setup-save").addEventListener("click", async () => {
    if (!setupReady || setupSaving) return;
    setupSaving = true;
    renderWizardStep();
    try { await saveSetup(); }
    catch (error) { setNotice(error.message, true); }
    finally { setupSaving = false; renderWizardStep(); }
  });
  $("#save-button").addEventListener("click", () => saveConfig().catch(error => setNotice(error.message, true)));
  $("#notification-test-button").addEventListener("click", async () => {
    const button = $("#notification-test-button");
    button.disabled = true;
    try { await sendNotificationTest(); }
    catch (error) { setNotice(`测试通知失败：${error.message}`, true); }
    finally { button.disabled = false; }
  });
  $("#export-button").addEventListener("click", () => exportConfig().catch(error => setNotice(error.message, true)));
  $("#logs-button").addEventListener("click", () => loadLogs().catch(error => setNotice(error.message, true)));
  $("#reboot-button").addEventListener("click", async () => {
    try { await request({op: "reboot"}); setNotice("设备正在重启。Wi-Fi 恢复后可重新连接管理页。"); }
    catch (error) { setNotice(error.message, true); }
  });
  $("#reset-button").addEventListener("click", async () => {
    if (!confirm("恢复默认配置？此操作会清除当前设置。")) return;
    try {
      const result = await request({op: "config.reset", confirm: true});
      if (result.rebooting) setNotice("配置已恢复默认值，设备正在重启。请重新连接配网热点。");
      else setNotice("默认配置已写入。重启设备后请重新连接配网热点。");
    } catch (error) { setNotice(error.message, true); }
  });
  $("#login-form").addEventListener("submit", async event => {
    event.preventDefault();
    adminPassword = $("#admin-password").value;
    try {
      await refreshAll();
      $("#admin-password").value = "";
      await loadLogs();
    } catch (error) { setNotice(error.message, true); }
  });
  $("#import-file").addEventListener("change", event => {
    const file = event.target.files[0];
    if (file) importConfig(file).catch(error => setNotice(error.message, true));
    event.target.value = "";
  });
  $("#ota-form").addEventListener("submit", event => {
    event.preventDefault();
    const file = $("#firmware-file").files[0];
    if (file && confirm(`上传 ${file.name} 并重启？`)) uploadFirmware(file).catch(error => setNotice(error.message, true));
  });

  refreshAll().catch(error => {
    setConnected(false, "未连接");
    showInitialization("设备尚未就绪");
    setNotice(`无法读取设备状态：${error.message}。请确认已连接设备热点或上游 Wi-Fi。`, true);
  });
})();
