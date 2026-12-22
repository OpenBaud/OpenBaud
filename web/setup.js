/* Local setup is parsed only when the dialog opens. No external dependencies. */
export function init(context) {
  const {$, all, el, api, store, elms, setPanel, syncSettings, modelHealth, refreshTelemetry, tr, uiText, uiAttr, captureStaticLabels, uiLocale, filePicker} = context;
// Trusted build-time markup: create the recovery DOM only after settings opens.
$("#codex-permissions").innerHTML = `<section id="section-permissions" class="setup-install">
  <h4>权限</h4>
  <p id="permissions-summary" class="settings-note"></p>
  <form id="permissions-form" class="setup-form">
    <label>权限模式<select id="permissions-mode" aria-describedby="permissions-description">
      <option value="" disabled>沿用现有 Codex 配置</option>
      <option value="read-only">只读</option><option value="workspace">请求批准</option>
      <option value="full">完全访问</option><option value="custom">自定义</option>
    </select></label>
    <p id="permissions-description" class="settings-note"></p>
    <p class="settings-note">保存后等当前任务结束并重连，从新会话及历史会话的下一轮生效。设备或组织策略仍可能限制权限。</p>
    <div id="permissions-custom" class="setup-fields" hidden>
      <label>文件写入范围<select id="permissions-sandbox"><option value="read-only">只读</option><option value="workspace-write">任务目录和临时目录</option></select></label>
      <label>操作审批<select id="permissions-approval"><option value="on-request">需要扩大权限时询问我</option><option value="never">不询问，超出权限直接失败</option></select></label>
      <label class="setup-check"><input id="permissions-network" type="checkbox">允许命令访问网络</label>
      <p class="settings-note">不询问不会扩大文件或网络权限。</p>
    </div>
    <label id="permissions-confirm-row" class="setup-check" hidden><input id="permissions-confirm" type="checkbox">我允许 Codex 修改设备文件、执行命令及访问网络，无需逐次批准。</label>
    <details class="setup-advanced"><summary>权限作用范围</summary>
      <p class="settings-note">适用于 Codex 本地命令和文件工具。外部工具权限独立；模型服务连接、网关网页和运行中的插件不受影响。</p>
    </details>
    <div class="setup-actions"><button id="btn-save-permissions" class="settings-action" type="submit" disabled>保存权限</button><button id="btn-reload-permissions" class="text-btn" type="button" hidden>重新读取权限</button></div>
    <p id="permissions-result" class="settings-note" role="status"></p>
  </form>
</section>`;
$("#recovery-apn").innerHTML = "    <p class=\"settings-note\">设备直接拨号；SIM 未就绪或套餐受限时，请先处理运营商问题。</p>\n    <form id=\"apn-form\" class=\"setup-form\">\n      <label>APN<input id=\"apn-name\" maxlength=\"63\" autocomplete=\"off\" placeholder=\"运营商提供，留空恢复自动\"></label>\n      <details class=\"setup-advanced\"><summary>认证与账号（按运营商要求填写）</summary>\n      <label>认证方式<select id=\"apn-auth\"><option value=\"0\">无需认证</option><option value=\"1\">PAP</option><option value=\"2\">CHAP</option><option value=\"3\">PAP 或 CHAP</option></select></label>\n      <label>账号<input id=\"apn-user\" maxlength=\"63\" autocomplete=\"off\"></label>\n      <label>密码<input id=\"apn-password\" type=\"password\" maxlength=\"63\" autocomplete=\"new-password\"></label>\n      <label class=\"setup-check\"><input id=\"apn-clear\" type=\"checkbox\">清除已保存的拨号密码</label>\n      </details>\n      <p class=\"settings-note\">应用后重新拨号。120 秒内确认保留；未确认时，超时或重启设备会恢复原 APN。</p>\n      <button id=\"btn-save-apn\" class=\"settings-action\" type=\"submit\">应用 APN</button>\n    </form>\n    <p id=\"apn-result\" class=\"settings-note\" role=\"status\"></p>\n    <div id=\"apn-pending\" class=\"setup-actions\" hidden><button id=\"btn-confirm-apn\" class=\"settings-action\">保留 APN</button><button id=\"btn-cancel-apn\" class=\"settings-action\">恢复原 APN</button></div>\n";
$("#recovery-proxy").innerHTML = "    <p class=\"settings-note\">供 Codex 和软件更新下载使用，浏览器到设备的连接不变。</p>\n    <form id=\"proxy-form\" class=\"setup-form\">\n      <label>连接方式<select id=\"proxy-mode\"><option value=\"inherit\">沿用服务环境</option><option value=\"direct\">直接连接</option><option value=\"manual\">使用代理</option></select></label>\n      <div id=\"proxy-fields\" class=\"setup-fields\" hidden>\n        <label>代理地址<input id=\"proxy-server\" type=\"url\" placeholder=\"http://192.168.0.2:7890\" maxlength=\"511\" autocomplete=\"off\"></label>\n        <p class=\"settings-note\">支持 HTTP、HTTPS、SOCKS5H；账号和密码请单独填写。</p>\n        <label>代理账号<input id=\"proxy-user\" maxlength=\"127\" autocomplete=\"off\"></label>\n        <label>代理密码<input id=\"proxy-password\" type=\"password\" maxlength=\"255\" autocomplete=\"new-password\"></label>\n        <label class=\"setup-check\"><input id=\"proxy-clear\" type=\"checkbox\">清除已保存的代理密码</label>\n      </div>\n      <label>不使用代理的地址<input id=\"proxy-bypass\" maxlength=\"511\" placeholder=\"localhost,127.0.0.1,::1\" autocomplete=\"off\"></label>\n      <button id=\"btn-save-proxy\" class=\"settings-action\" type=\"submit\">保存代理并重连</button>\n      <p id=\"proxy-result\" class=\"settings-note\" role=\"status\"></p>\n    </form>\n";
$("#recovery-rescue").innerHTML = `<p class="settings-note">供设备连接和本地管理使用。</p>
  <div class="hotspot-current">
    <p id="rescue-state" class="hotspot-state" role="status"></p>
    <dl class="hotspot-info"><dt>热点名称</dt><dd id="rescue-name"></dd>
      <dt id="rescue-address-label">管理地址</dt><dd id="rescue-address"><a id="rescue-link" target="_blank" rel="noopener noreferrer"></a><button id="btn-copy-rescue" class="text-btn" type="button">复制地址</button><span id="rescue-no-address"></span></dd></dl>
    <p id="rescue-connect-note" class="settings-note"></p>
  </div>
  <form id="rescue-form" class="setup-form">
    <label id="rescue-profile-row">使用的热点<select id="rescue-profile"><option value="">读取热点…</option></select></label>
    <p id="rescue-profile-note" class="settings-note"></p>
    <div class="setup-actions"><button id="btn-start-rescue" class="settings-action" type="button">开启热点</button></div>
    <label class="setup-check setting-inline"><span>断网自动开启</span><input id="rescue-enabled" type="checkbox" role="switch" aria-describedby="rescue-auto-note"></label>
    <p id="rescue-auto-note" class="settings-note">外网持续不可达达到设定时间后，开启已保存的加密热点。恢复联网后保持开启。关闭此选项不会关闭已开启的热点。</p>
    <label id="rescue-delay-row">等待时间（秒）<input id="rescue-delay" type="number" min="30" max="600" value="90" required aria-describedby="rescue-delay-note"></label>
    <p id="rescue-delay-note" class="settings-note">30–600 秒。</p>
    <div class="setup-actions"><button id="btn-save-rescue" class="settings-action" type="submit" disabled>保存设置</button><button id="btn-reload-rescue" class="text-btn" type="button" hidden>放弃修改并重新读取</button></div>
    <p id="rescue-result" class="settings-note" role="status"></p>
  </form>
  <details class="setup-advanced"><summary>连接详情</summary><p id="rescue-detail" class="settings-note"></p><p id="rescue-detail-message" class="settings-note"></p><p class="settings-note">使用已配置的加密热点和密码；不会占用其他连接正在使用的接口。需要新建热点或修改密码时，请联系设备管理员。</p></details>`;
$("#recovery-installer").innerHTML = `<section id="section-install" class="setup-install">
  <h4>安装与升级</h4>
  <p id="install-current" class="settings-note">正在检查本地安装…</p>
  <p class="settings-note">当前任务结束后更新，保留模型配置和会话；启动验证失败时自动恢复原版。</p>
  <div class="segmented install-methods" role="group" aria-label="Codex 安装方式"><button type="button" data-install-mode="online" aria-pressed="true">在线安装</button><button type="button" data-install-mode="offline" aria-pressed="false">离线安装</button></div>
  <div id="install-online">
    <form id="install-form" class="setup-form">
      <label>目标版本<input id="install-version" maxlength="39" placeholder="留空检查最新正式版，或填写 x.y.z" autocomplete="off"></label>
      <div class="setup-actions"><button id="btn-check-install" class="settings-action" type="submit">检查版本</button><button id="btn-install" class="settings-action" type="button" disabled>安装此版本</button></div>
    </form>
  </div>
  <div id="install-offline" hidden>
    <form id="offline-form" class="setup-form">
      <p id="offline-package" class="settings-note"></p>
      <label>安装包版本<input id="offline-version" maxlength="48" pattern="\\s*(?:[rR][uU][sS][tT]-)?[vV]?[0-9]+\\.[0-9]+\\.[0-9]+\\s*" placeholder="与安装包一致的 x.y.z 版本号" required autocomplete="off"></label>
      <label>安装包<input id="install-file" type="file" accept=".tar.gz,.tgz" required></label>
      <label>SHA-256<input id="install-sha" maxlength="80" pattern="\\s*(?:[sS][hH][aA]256:)?\\s*[a-fA-F0-9]{64}\\s*" required autocomplete="off" placeholder="可信发布渠道提供的 64 个十六进制字符"></label>
      <p class="settings-note">断网时可从当前电脑上传。设备会校验文件、架构和启动状态。</p>
      <button id="btn-upload-install" class="settings-action" type="submit">上传并安装</button>
    </form>
  </div>
  <p id="install-result" class="settings-note" role="status"></p>
  <details id="install-details" class="setup-advanced" hidden><summary>技术详情</summary><p id="install-detail-message" class="settings-note"></p></details>
  <progress id="install-progress" max="100" value="0" hidden aria-label="Codex 安装进度"></progress>
  <div class="setup-actions"><button id="btn-cancel-install" class="settings-action" hidden>取消安装任务</button><button id="btn-rollback-install" class="settings-action" disabled>恢复上一个版本</button></div>
</section>
`;
$("#recovery-time").innerHTML = `<section id="section-time" class="setup-time"><h4>设备时间</h4>
  <p id="time-state" class="settings-note">正在读取…</p><p id="time-offset" class="settings-note"></p>
  <p id="time-ntp-state" class="settings-note"></p>
  <label class="setup-check setting-inline"><span>自动校时</span><input id="ntp-auto" type="checkbox" role="switch"></label>
  <details class="setup-advanced"><summary>校时选项</summary>
    <form id="ntp-form" class="setup-form"><label>NTP 服务器<input id="ntp-servers" maxlength="1023" autocomplete="off" placeholder="以逗号分隔域名或 IP 地址" required></label>
    <button id="btn-save-ntp" class="settings-action" type="submit">保存服务器并重新校时</button></form>
    <p class="settings-note">断网时可使用已校准的电脑或手机时间。</p><button id="btn-sync-time" class="settings-action">使用浏览器时间</button>
  </details><p id="time-result" class="settings-note" role="status"></p></section>`;
/* Local bootstrap forms load only when settings opens. Telemetry updates never
 * overwrite an in-progress edit. No framework, schema parser or idle polling. */
for (const id of ["codex-permissions", "recovery-apn", "recovery-proxy", "recovery-rescue", "recovery-installer", "recovery-time"]) captureStaticLabels($("#" + id));
const installFile = $("#install-file"), installFileLabel = installFile.parentElement;
const offlinePicker = filePicker(installFile, "安装包"); installFileLabel.replaceWith(offlinePicker.node);
const setupPost = (path, body = {}, signal) => api("/api/settings/" + path, {
  method: "POST", headers: { "Content-Type": "application/json", "X-GW-Setup": "1" },
  body: JSON.stringify(body), signal,
});
const setupText = (id, value) => {
  const node = $("#" + id); value = tr(value); if (node.textContent !== value) node.textContent = value;
};
const dirty = new Set(), saving = new Set();
let lanbridgeModule, renderLanbridge;
const lanbridgeSection = $("#section-lanbridge");
lanbridgeSection.addEventListener("toggle", async () => {
  if (!lanbridgeSection.open) return;
  try {
    if (!lanbridgeModule) lanbridgeModule = import("/lanbridge.js?v=20261128-lanbridgefix2")
      .then(module => module.init({...context, setupPost, reload:() => loadSetup(true)}));
    renderLanbridge = await lanbridgeModule;
    renderLanbridge(); await loadSetup(true);
  } catch (_) { lanbridgeModule = null; setupText("lanbridge-summary", tr("配置页面加载失败，请收起后重试。")); }
});
const formErrors = new Set();
let uploadController = null, recoveryPollUntil = 0, profileSignature = "", apnWasPending = false;
let permissionRevision = null, permissionConflict = false;
let rescueRevision = null, rescueConflict = false, rescueResult = "", rescueGeneration = 0, rescueChecking = false, rescueStarting = false, rescueUncertain = false;
let modelRevision = null, modelConflict = false, modelGeneration = 0, modelReloading = false, modelResult = "";
let modelTestRequest = null;
function currentModelTest(request) {
  return request && request === modelTestRequest && request.authEpoch === store.authEpoch &&
    request.generation === modelGeneration && request.revision === store.setup?.model?.revision &&
    request.proxyRevision === store.setup?.recovery?.proxy?.revision;
}
store.applyModelSnapshot = model => {
  const current = store.setup?.model;
  if (!store.setup || !Number.isSafeInteger(model?.revision) || model.revision < 0 ||
      store.modelSaving || modelReloading || model.revision < current?.revision) return;
  if (JSON.stringify(model) === JSON.stringify(current)) return;
  if (!store.modelDirty && model.revision !== current?.revision) modelResult = "";
  store.setup.model = model; renderSetup();
};
const value = (id) => $("#" + id).value;
const checked = (id) => $("#" + id).checked;
const setValue = (id, val) => { $("#" + id).value = val ?? ""; };
function permissionPreset(p) {
  if (!p?.configured) return "";
  if (p.sandbox === "danger-full-access") return "full";
  if (p.sandbox === "read-only" && p.approvalPolicy === "never") return "read-only";
  if (p.sandbox === "workspace-write" && p.approvalPolicy === "on-request" && !p.networkAccess) return "workspace";
  return "custom";
}
function permissionFields() {
  const mode = value("permissions-mode"), full = mode === "full";
  $("#permissions-custom").hidden = mode !== "custom";
  $("#permissions-confirm-row").hidden = !full;
  $("#permissions-confirm").required = full;
  const workspace = value("permissions-sandbox") === "workspace-write";
  $("#permissions-network").disabled = !workspace || saving.has("permissions");
  if (!workspace) $("#permissions-network").checked = false;
  setupText("permissions-description", mode === "read-only" ? tr("可读取文件；禁止写文件和命令联网，超出权限的操作直接失败。")
    : mode === "workspace" ? tr("可修改任务目录和临时目录；写入其他目录或命令联网时，Codex 会请求批准。")
      : full ? tr("允许访问设备文件和网络，命令不受 Codex 沙箱限制。可能修改系统配置、安装软件或控制设备。")
        : mode === "custom" ? tr("分别设置文件写入范围、命令联网和操作审批。") : tr("保存前沿用设备已有 Codex 权限，网页尚未接管。"));
  $("#btn-save-permissions").disabled = !store.setup?.permissions || !mode || saving.has("permissions") || permissionConflict || (full && !checked("permissions-confirm"));
  $("#btn-reload-permissions").hidden = !permissionConflict;
}
function renderPermissions() {
  const p = store.setup?.permissions;
  if (!dirty.has("permissions")) {
    permissionRevision = p?.revision ?? null;
    setValue("permissions-mode", permissionPreset(p));
    setValue("permissions-sandbox", p?.sandbox === "workspace-write" ? "workspace-write" : "read-only");
    setValue("permissions-approval", p?.approvalPolicy || "on-request");
    $("#permissions-network").checked = !!p?.networkAccess;
  }
  setupText("permissions-summary", !p ? tr("权限配置尚未读取") : p.invalid ? tr("权限配置损坏，已阻止新任务。请选择权限并重新保存。")
    : dirty.has("permissions") ? tr("权限更改尚未保存") : p.configured ? tr("已保存设备权限设置") : tr("当前沿用 Codex 配置"));
  for (const id of ["permissions-mode", "permissions-sandbox", "permissions-approval", "permissions-confirm"])
    $("#" + id).disabled = saving.has("permissions");
  permissionFields();
}
function proxyFields() {
  const manual = value("proxy-mode") === "manual";
  $("#proxy-bypass").parentElement.hidden = !manual;
  $("#proxy-fields").hidden = !manual; $("#proxy-server").required = manual;
}
function renderOverview() {
  const status = store.deviceStatus || {}, wan = status.net?.wan || {}, modem = status.modem || {};
  const model = store.setup?.model || status.model, health = store.setup?.codex || status.codex || {};
  const verification = modelHealth();
  const stale = store.transportError || !status.sampledAt || Date.now() / 1000 - status.sampledAt > 20;
  const wanChecked = wan.checked ?? wan.managed;
  const installed = store.setup?.installer?.installed;
  setupText("ready-service", installed === false ? tr("尚未安装 Codex，需要先安装程序")
    : $("#tb-conn").textContent + (health.serviceMessage ? " · " + tr(health.serviceMessage) : ""));
  const openCodex = $("#open-codex");
  setupText("open-codex", installed === false ? tr("安装 Codex") : tr("查看服务"));
  const target = installed === false ? "section-install" : "section-codex-service";
  if (openCodex.dataset.openTarget !== target) openCodex.dataset.openTarget = target;
  const mobileIssue = !!status.sampledAt && !!(modem.available || modem.hwManaged) &&
    (!modem.available || !["ready", "ok"].includes(String(modem.sim).toLowerCase()) ||
      modem.registration !== "REGISTERED" || !!modem.error);
  const apnPending = store.setup?.recovery?.apn?.pending;
  $("#overview-mobile").hidden = !mobileIssue && !apnPending;
  setupText("ready-mobile", apnPending ? tr("APN 已更改，等待确认；未确认将自动恢复")
    : stale ? tr("移动网络状态可能已过期，请重新检查")
      : elms.chip4g.textContent + tr(" · 请检查 SIM、注册状态和 APN"));
  const networkPending = ["confirm", "applying"].includes(store.setup?.network?.phase);
  setupText("open-network", networkPending ? tr("确认接口修改") : tr("配置网络"));
  $("#open-network").dataset.openTarget=networkPending ? "network-pending" : "section-network";
  const state = (id, value) => { const node = $("#" + id); if (node.dataset.state !== value) node.dataset.state = value; };
  state("overview-network", stale || !wanChecked ? "unknown" : wan.internetOnline ? "ok" : "warning");
  state("overview-mobile", stale ? "unknown" : "warning");
  state("overview-codex", !store.setup ? "unknown" : installed === false || store.connState === "dead" ? "error"
    : store.connState === "ready" || store.connState === "turn_running" ? "ok" : "unknown");
  state("overview-model", !model ? "unknown" : !model.configured || model.invalid || verification.call === "failed" ? "error"
    : verification.call === "ok" ? "ok" : "unknown");
  setupText("setup-summary", store.transportError ? tr("实时连接已断开，以下设备状态可能过期。")
    : !store.setup ? tr("正在检查使用条件…")
      : networkPending || apnPending || store.setup?.lanbridge?.pending ? tr("有连接设置等待确认，请及时保留设置或撤销本次修改。")
        : !stale && wanChecked && !wan.internetOnline ? tr("外网连接尚未恢复，请先检查网络。")
          : installed === false ? tr("先安装 Codex，再开始对话。")
            : !model?.configured || model.invalid ? tr("先配置模型，再开始对话。")
              : verification.pending ? tr("新配置尚未应用，等待 Codex 重连后验证")
                : !verification.connected ? tr("Codex 程序尚未就绪，请查看服务状态。")
                  : verification.call === "failed" ? tr("模型调用失败，请检查模型配置、代理和设备时间。")
                    : stale ? tr("设备状态尚未更新，请重新检查网络和服务状态。")
                      : !wan.internetOnline ? tr("外网状态尚未确认，请检查网络。")
                        : mobileIssue ? tr("外网可用；移动网络故障，请查看原因。")
                          : verification.call === "ok" ? tr("网络、Codex 和模型调用正常。")
                            : verification.tested ? tr("基础流式连接测试通过，实际对话尚待验证")
                              : tr("网络和 Codex 已就绪，模型调用待验证。"));
}
store.renderSetupOverview = () => { renderOverview(); renderNetwork(); };
function openSetting(name, id) {
  setPanel(name);
  const panel = $("#panel-" + name), target = id && $("#" + id);
  if (!target || !panel?.contains(target)) return;
  for (let node = target; node && node !== panel; node = node.parentElement)
    if (node.tagName === "DETAILS") node.open = true;
  const focus = target.tagName === "DETAILS" ? target.querySelector("summary") : target;
  if (!focus.matches("summary,button,input,select,textarea,a[href]")) focus.tabIndex = -1;
  const scroller = $(".settings-panels");
  scroller.scrollTop += target.getBoundingClientRect().top - scroller.getBoundingClientRect().top
    - panel.querySelector("h3").getBoundingClientRect().height - 8;
  focus.focus({preventScroll:true});
}
function installMode(mode) {
  $("#install-online").hidden = mode !== "online";
  $("#install-offline").hidden = mode !== "offline";
  all("[data-install-mode]").forEach(button => button.setAttribute("aria-pressed", String(button.dataset.installMode === mode)));
}
const installerHeadlines = new Map([
  ["校验通过，正在分段解包", "校验通过，正在解包…"],
  ["新 Codex 已替换，正在验证本地握手", "新 Codex 已替换，正在验证启动状态…"],
  ["新 Codex 未通过握手，已恢复安装前版本；请检查版本兼容性和模型配置", "新 Codex 启动验证失败，已恢复安装前版本；请检查版本兼容性和模型配置。"],
  ["已恢复上一个 Codex 版本，并通过本地握手", "已恢复上一个 Codex 版本，启动验证通过。"],
  ["Codex 安装完成，本地握手通过；模型调用仍需新建会话验证", "Codex 安装完成，启动验证通过；模型调用仍需新建会话验证。"],
  ["安装包 tar 头不完整", "安装包不完整，请重新获取官方安装包。"],
  ["安装包 tar 校验失败", "安装包校验失败，请重新获取官方安装包。"]
]);
function installResult(message, suffix = "") {
  const headline = installerHeadlines.get(message) || message;
  const detail = message === "新版本已运行，但升级结果保存失败；重启网关会恢复原版"
    ? "提交标记写入失败。" : headline !== message ? message : "";
  uiText($("#install-result"), () => tr(headline) + suffix);
  uiText($("#install-detail-message"), () => tr(detail));
  const details = $("#install-details"); details.hidden = !detail;
  if (!detail) details.open = false;
}
const resultText = (id, message) => id === "install-result" ? installResult(message) : setupText(id, message);
function rescueChanged() {
  const r = store.setup?.recovery?.rescue || {};
  return checked("rescue-enabled") !== !!r.enabled || value("rescue-profile") !== (r.profile || "") || Number(value("rescue-delay")) !== (r.delay || 90);
}
function renderHotspot() {
  const r = store.setup?.recovery?.rescue, h = store.setup?.platform?.hotspot;
  const profiles = Array.isArray(h?.profiles) ? h.profiles.slice(0, 32) : [];
  const signature = uiLocale() + JSON.stringify(profiles.map(p => [p.uuid, p.ssid, p.name]));
  const selected = value("rescue-profile");
  if (signature !== profileSignature) {
    profileSignature = signature;
    const placeholder = el("option", "", tr(profiles.length ? "请选择热点" : "暂无可用的加密热点")); placeholder.value = "";
    $("#rescue-profile").replaceChildren(placeholder, ...profiles.map(p => {
      const option = el("option", "", p.ssid || p.name); option.value = p.uuid; return option;
    }));
    setValue("rescue-profile", profiles.some(p => p.uuid === selected) ? selected : "");
  }
  if (!dirty.has("rescue")) {
    $("#rescue-enabled").checked = !!r?.enabled; setValue("rescue-delay", r?.delay || 90);
    setValue("rescue-profile", profiles.some(p => p.uuid === r?.profile) ? r.profile : profiles.length === 1 ? profiles[0].uuid : "");
    rescueRevision = r?.revision ?? null;
  } else if (r && rescueRevision !== r.revision) rescueConflict = true;
  const profile = profiles.find(p => p.uuid === value("rescue-profile"));
  const saved = profiles.find(p => p.uuid === r?.profile);
  const current = h?.active ? saved : profile;
  if (rescueStarting && h?.active && !rescueChecking) { rescueStarting = false; rescueResult = "热点已开启。"; }
  if (rescueStarting && Date.now() >= recoveryPollUntil && !saving.has("hotspot/start")) {
    rescueStarting = false; rescueChecking = false; rescueUncertain = true; rescueResult = "尚未确认开启，请重新检查热点状态。";
  }
  const busy = saving.has("rescue") || saving.has("hotspot/start") || rescueStarting;
  const changed = rescueChanged(), delay = Number(value("rescue-delay"));
  const valid = (!checked("rescue-enabled") || !!profile) && (!checked("rescue-enabled") || Number.isInteger(delay) && delay >= 30 && delay <= 600);
  $("#rescue-profile").disabled = busy || !h?.available;
  $("#rescue-enabled").disabled = busy || !r || !h?.available;
  $("#rescue-delay").disabled = busy || !r || !checked("rescue-enabled");
  $("#rescue-delay-row").hidden = $("#rescue-delay-note").hidden = !checked("rescue-enabled");
  $("#rescue-profile-row").hidden = profiles.length === 1 && !!saved && profile?.uuid === saved.uuid;
  $("#btn-save-rescue").disabled = busy || !r || !h?.available || rescueRevision === null || rescueConflict || !changed || !valid;
  $("#btn-start-rescue").hidden = !!h?.active && !rescueChecking;
  $("#btn-start-rescue").disabled = busy || !!h?.active || !h?.available || !profile || !saved || changed || rescueConflict || rescueChecking;
  $("#btn-reload-rescue").hidden = !rescueConflict;
  $("#btn-reload-rescue").disabled = busy;
  const state = rescueStarting ? "正在开启热点…" : rescueChecking ? "正在检查热点状态…" : rescueUncertain ? "热点状态未确认" : !h?.available ? "热点状态未读取" : h.active ? "热点已开启" : !saved ? "热点状态未确认" : "热点未开启";
  setupText("rescue-state", state);
  setupText("rescue-summary", tr(state) + " · " + tr(r?.enabled ? "断网自动开启已启用" : "断网自动开启未启用"));
  $("#rescue-name").textContent = current?.ssid || current?.name || tr("未选择热点");
  let address = "";
  if (current?.address && /^(?:[0-9]{1,3}\.){3}[0-9]{1,3}$/.test(current.address) && current.address.split(".").every(part => Number(part) <= 255))
    address = "http://" + current.address + ":" + (location.port || "80") + "/";
  const link = $("#rescue-link"); link.hidden = !address; link.textContent = address;
  if (address) link.href = address; else link.removeAttribute("href");
  $("#btn-copy-rescue").hidden = !address;
  setupText("rescue-address-label", h?.active && !rescueChecking ? "管理地址" : "开启后的管理地址");
  setupText("rescue-no-address", address ? "" : "地址尚未获取");
  setupText("rescue-connect-note", h?.active && !rescueChecking ? "使用已有密码连接此 Wi-Fi，即可访问设备和管理页面。" : "热点开启后，连接此 Wi-Fi 并使用已有密码接入。" );
  const note = !h?.available ? "热点列表未读取，请检查设备网络服务。" : !profiles.length ? "暂无可用的加密热点，请联系设备管理员配置。"
    : rescueConflict ? "热点设置已在其他位置更改，请放弃修改并重新读取。"
    : r?.profile && !saved ? "原热点已不存在，请重新选择并保存。"
    : !profile ? "请选择热点并保存后再开启。" : changed ? "更改尚未保存，请先保存设置，再开启热点。" : "";
  setupText("rescue-profile-note", note); $("#rescue-profile-note").hidden = !note;
  setupText("rescue-detail", current?.interface ? tr("网络接口：") + current.interface : "");
  setupText("rescue-detail-message", h?.message || "");
  setupText("rescue-result", rescueResult);
}
function renderRecovery() {
  const {recovery = {}, platform = {}, installer = {}, codex = {}} = store.setup || {};
  const a = recovery.apn || {}, p = recovery.proxy || {}, t = platform.time || {};
  if (!dirty.has("apn")) { setValue("apn-name", a.apn); setValue("apn-user", a.username); setValue("apn-auth", a.auth ?? 0); }
  uiAttr($("#apn-password"), "placeholder", () => (a.passwordSet ? tr("已保存，留空保留") : tr("无需密码可留空")));
  $("#btn-save-apn").disabled = !!a.pending || saving.has("apn") || !recovery.apn;
  $("#apn-pending").hidden = !a.pending || !!a.confirming;
  if (a.pending) { $("#section-apn").open = true; $("#apn-options").open = true; }
  if (a.confirming) setupText("apn-result", tr("正在核对 APN 确认结果，请检查设备存储。"));
  else if (a.pending) setupText("apn-result", (a.managerAvailable === false ? tr("配置已写入；拨号管理未运行，请检查网关服务") : tr("已提交重新拨号")) + " · " + (a.remainingSec || 0) + tr(" 秒内确认，否则恢复原 APN"));
  else if (apnWasPending) setupText("apn-result", tr("APN 操作已结束，当前接入点：") + (a.apn || tr("自动")));
  apnWasPending = !!a.pending;
  if (!dirty.has("proxy")) {
    setValue("proxy-mode", p.mode || "inherit"); setValue("proxy-server", p.server); setValue("proxy-user", p.username); setValue("proxy-bypass", p.noProxy); proxyFields();
  }
  uiAttr($("#proxy-password"), "placeholder", () => (p.passwordSet ? tr("已保存，留空保留") : tr("无需密码可留空")));
  $("#btn-save-proxy").disabled = saving.has("proxy") || !recovery.proxy;
  setupText("proxy-summary", !recovery.proxy ? tr("配置状态未读取") : {inherit:tr("沿用服务环境"),direct:tr("直接连接"),manual:tr("使用代理")}[p.mode] || tr("配置状态未知"));
  renderHotspot();
  if (!dirty.has("ntp")) setValue("ntp-servers", recovery.ntp?.servers);
  const now = Number(t.epochMs), delta = Number.isFinite(now) ? Math.round((now - Date.now()) / 1000) : null;
  const clockText = t.available ? (t.synchronized ? tr("系统显示已同步") : tr("尚未确认与时间服务器同步")) : tr("设备校时服务不可用");
  setupText("ready-time", clockText + (delta !== null && Math.abs(delta) > 120 ? tr(" · 与浏览器时间相差较大") : ""));
  $("#overview-time").dataset.state = !t.available ? "unknown" : delta !== null && Math.abs(delta) > 120 ? "warning" : t.synchronized ? "ok" : "unknown";
  let timeText = tr("时间状态未读取");
  if (Number.isFinite(now)) {
    try { timeText = new Date(now).toLocaleString(uiLocale(), {timeZone:t.timezone || undefined}); }
    catch (_) { timeText = new Date(now).toISOString(); }
    timeText += " · " + (t.timezone || tr("时区未知")) + " · " + clockText;
  }
  setupText("time-state", timeText);
  const offset = delta === null ? "" : delta === 0 ? tr("设备与浏览器时间基本一致")
    : tr(delta > 0 ? "设备时间比浏览器快约 " : "设备时间比浏览器慢约 ") + Math.abs(delta) + tr(" 秒");
  $("#time-offset").hidden = delta === null;
  setupText("time-offset", offset);
  setupText("time-ntp-state", t.ntpRunning ? tr("NTP 服务运行中") : tr("NTP 服务未运行"));
  $("#btn-sync-time").disabled = !t.available || !!t.busy || saving.has("time/sync");
  $("#ntp-auto").checked = !!t.ntpRunning;
  $("#ntp-auto").disabled = !t.ntpAvailable || !!t.busy || saving.has("time/auto");
  $("#btn-save-ntp").disabled = !t.ntpAvailable || !!t.busy || saving.has("ntp");
  const timeMessage = t.message === "自动校时服务已运行，正在等待上游同步"
    ? "自动校时已运行，等待时间服务器同步" : t.message || "";
  if (!formErrors.has("time-result") && !saving.has("ntp") && !saving.has("time/sync") && !saving.has("time/auto"))
    setupText("time-result", t.synchronized && !t.busy && ["自动校时已运行，等待时间服务器同步", "自动校时服务已运行"].includes(timeMessage)
      ? tr("自动校时已完成，系统显示已同步") : timeMessage);
  const busy = !!installer.busy || !!uploadController || saving.has("codex/cancel");
  const resuming = installer.phase === "uploading";
  const installDisabled = installer.recoveryRequired || !installer.arch;
  installFile.disabled = installDisabled || !!uploadController || saving.has("codex/cancel") || (busy && !resuming);
  offlinePicker.update();
  for (const [input, field] of [["offline-version", "version"], ["install-sha", "sha256"]]) {
    $("#" + input).readOnly = resuming;
    if (resuming) setValue(input, installer[field]);
  }
  setupText("install-current", (installer.installed ? tr("Codex 已安装") : tr("Codex 尚未安装")) + (codex.version ? " · " + codex.version : "") + " · " + (installer.arch || tr("架构待检查")));
  setupText("offline-package", tr("选择官方 codex-") + (installer.arch || tr("网关架构")) + tr("-unknown-linux-musl.tar.gz，最大 128 MB。"));
  if (installer.message && !formErrors.has("install-result") && ![...saving].some(key => key.startsWith("codex/"))) installResult(installer.message, (installer.version ? " · v" + installer.version : "")
    + (installer.total > 0 ? " · " + (installer.received / 1048576).toFixed(1) + " / " + (installer.total / 1048576).toFixed(1) + " MB" : ""));
  $("#btn-check-install").disabled = busy || installDisabled;
  $("#btn-upload-install").disabled = installFile.disabled;
  setupText("btn-upload-install", resuming ? "继续上传" : "上传并安装");
  $("#btn-install").disabled = busy || installDisabled || installer.phase !== "available";
  setupText("btn-install", installer.phase === "available" && installer.version ? tr("安装 v") + installer.version : tr("安装此版本"));
  $("#btn-rollback-install").disabled = busy || installDisabled || !installer.canRollback;
  $("#btn-cancel-install").hidden = !installer.canCancel;
  $("#btn-cancel-install").disabled = saving.has("codex/cancel");
  $("#install-progress").hidden = !busy;
  if (installer.total) $("#install-progress").value = Math.min(100, 100 * installer.received / installer.total);
  else $("#install-progress").removeAttribute("value");
}
function networkFields() {
  const wifi = $("#network-interface").selectedOptions[0]?.dataset.kind === "wifi";
  $("#network-wifi").hidden = !wifi;
  const chosen=!!value("network-list");
  $("#network-ssid").parentElement.hidden=chosen;
  $("#network-open").parentElement.hidden=chosen;
  $("#network-password").parentElement.hidden=checked("network-open");
  $("#network-ssid").required = wifi;
  $("#network-password").required = wifi && !$("#network-open").checked;
  $("#network-password").disabled = $("#network-open").checked;
  const manual = $("#network-method").value === "manual";
  $("#network-static").hidden = !manual;
  const local = value("network-purpose") === "local";
  $("#network-gateway-field").hidden = local;
  $("#network-dns-field").hidden = local;
  $("#network-address").required = manual;
  $("#network-prefix").required = manual;
  networkApplyState();
}
function renderSetup() {
  const data = store.setup; if (!data) return;
  const model = data.model || {}, net = data.network || {};
  if (!store.modelDirty && !store.modelSaving) {
    modelRevision = model.revision ?? null;
    $("#model-url").value = model.baseUrl || "";
    $("#model-name").value = model.model || "";
    $("#model-keyless").checked = !!model.keyless;
  }
  const modelBusy = store.modelSaving || modelReloading;
  const modelChanged = modelConflict || (store.modelDirty && modelRevision !== null && modelRevision !== model.revision);
  for (const id of ["model-url", "model-name", "model-keyless"]) $("#" + id).disabled = modelBusy || !data.model;
  uiAttr($("#model-key"), "placeholder", () => (model.keySet ? tr("已保存，留空保留原密钥") : tr("填写 API 密钥")));
  $("#model-key").disabled = modelBusy || !data.model || $("#model-keyless").checked;
  $("#btn-save-model").disabled = modelBusy || !data.model || modelRevision === null || modelChanged;
  $("#btn-reload-model").hidden = $("#model-conflict-note").hidden = !modelChanged;
  $("#btn-reload-model").disabled = modelBusy;
  setupText("model-conflict-note", tr("模型配置已更新，草稿已保留。重新读取会替换草稿，请核对后再保存。"));
  setupText("model-result", modelResult);
  const probe = data.modelTest || {}, proxyRevision = data.recovery?.proxy?.revision;
  const probeStale = probe.stale || ((probe.busy || probe.checkedAt) &&
    (probe.revision !== model.revision || (Number.isSafeInteger(proxyRevision) && probe.proxyRevision !== proxyRevision)));
  const testing = currentModelTest(modelTestRequest) || (probe.busy && !probeStale);
  $("#btn-test-model").disabled = modelBusy || modelChanged || testing || store.modelDirty || !model.configured || model.invalid;
  setupText("btn-test-model", testing ? tr("测试中…") : tr("测试连接"));
  setupText("model-test-result", store.modelTestError ? tr(store.modelTestError) : store.modelDirty ? tr("请先保存模型更改，再测试连接。")
    : testing ? tr("正在测试模型连接…") : probeStale ? tr("配置已变化，请重新测试连接。")
      : probe.checkedAt ? tr(probe.message) + " · " + new Date(probe.checkedAt * 1000).toLocaleString(uiLocale()) + " · " + probe.elapsedMs + " ms" : "");
  setupText("model-summary", model.invalid ? tr("设备配置文件无效。保存模型后若仍无法启动，请检查 Codex 配置文件。")
    : model.configured ? (model.source === "codex" ? tr("正在使用设备已有模型配置。") : tr("正在使用本地设置保存的模型。"))
      : tr("首次使用请先配置模型，无需 Codex 在线。"));
  renderNetwork();
  syncSettings();
  renderRecovery();
  renderPermissions();
  renderLanbridgeStatus();
}
function renderLanbridgeStatus() {
  const lb = store.setup?.lanbridge || {};
  const runtime=lb.runtime || {};
  setupText("lanbridge-summary", lb.pending ? tr("有更改等待确认或恢复") : lb.serviceKnown === false ? tr("状态未知") : !lb.available ? tr("本地管理组件不可用")
    : !lb.configured ? tr("尚未配置") : !lb.active ? tr("已停用")
      : !runtime.wireguard || !runtime.vxlan ? tr("隧道接口不完整")
      : !runtime.lastHandshake ? tr("隧道已启动，等待远端回应")
        : (lb.sampledAt || Date.now()/1000)-runtime.lastHandshake>180 ? tr("近期未收到远端回应")
          : tr("隧道已连接")+" · "+(lb.config?.port || tr("未接入现场网口")));
  if (renderLanbridge) renderLanbridge();
}
let networkEditing = "", networkBaseline = "", networkCurrent = "", networkStarted = 0, networkWasPending = false, networkError = "", networkAttempt = null, networkConnectionUncertain = false;
let networkRequest = "", networkRevision = 0, networkErrorState = "";
let scanUntil = 0, deviceRowsSignature = "", wifiListSignature = "";
const networkStateKey = net => JSON.stringify([net?.actionId, net?.phase]);
const networkAwaitingApply = () => !!networkAttempt && store.networkAttemptUntil>Date.now();
function acceptNetworkApply(net) {
  networkRequest="";networkRevision++;networkAttempt=null;store.networkAttemptUntil=0;
  networkError="";networkErrorState="";networkConnectionUncertain=false;
  if(net.phase!=="error") cancelNetworkEdit();
}
function networkFailure(error) {
  networkConnectionUncertain=!error.status;
  networkError=error.status ? tr(error.message) : networkLostConnection();
  networkErrorState=networkStateKey(store.setup?.network);
}
function acceptSetup(data, revision, modelReadGeneration, rescueReadGeneration) {
  // A read started before a hotspot write must not restore its previous target or status.
  if (rescueReadGeneration !== rescueGeneration || saving.has("rescue") || saving.has("hotspot/start") ||
      data.recovery?.rescue?.revision < store.setup?.recovery?.rescue?.revision) {
    data = {...data, recovery:{...data.recovery, rescue:store.setup?.recovery?.rescue}, platform:{...data.platform, hotspot:store.setup?.platform?.hotspot}};
  } else { rescueChecking = false; rescueUncertain = false; }
  // Settings reads and telemetry share the same model revision; older snapshots cannot replace it.
  if (modelReadGeneration !== modelGeneration || store.modelSaving || modelReloading ||
      !Number.isSafeInteger(data.model?.revision) || data.model.revision < 0 || data.model.revision < store.setup?.model?.revision)
    data = {...data, model:store.setup?.model, modelTest:store.setup?.modelTest};
  else if (!store.modelDirty && data.model?.revision !== store.setup?.model?.revision) modelResult = "";
  const net=data.network || {};
  const matchingApply=!!networkAttempt && net.requestId===networkAttempt.requestId;
  // An authoritative snapshot of this apply can arrive before its POST response.
  if(revision!==networkRevision || (networkRequest && !(matchingApply && (networkRequest==="apply" || networkRequest==="disconnect")))){
    data={...data,network:store.setup?.network};
  }else if(matchingApply){
    acceptNetworkApply(net);
  }else if(!networkAwaitingApply()){
    if(networkConnectionUncertain || (networkErrorState && networkStateKey(net)!==networkErrorState)){
      networkError="";networkErrorState="";
    }
    networkConnectionUncertain=false;
    networkAttempt=null;store.networkAttemptUntil=0;
  }
  store.setup=data;renderSetup();
}
function scheduleNetworkPoll() {
  clearTimeout(store.setupTimer);
  store.setupTimer=elms.settingsDialog.open && !elms.tokenGate.open ? setTimeout(loadSetup,1200) : null;
}
function networkValues() {
  return {interface:value("network-interface"),purpose:value("network-purpose"),method:value("network-method"),address:value("network-address").trim(),
    prefix:Number(value("network-prefix")),gateway:value("network-gateway").trim(),dns:value("network-dns").split(/[,，\s]+/).filter(Boolean),
    ssid:value("network-ssid"),password:value("network-password"),open:checked("network-open")};
}
function normalizedNetwork() {
  const v=networkValues();
  if(v.method!=="manual") { v.address="";v.gateway="";v.prefix=24; }
  if(v.purpose==="local") {v.gateway="";v.dns=[];}
  if(!$("#network-interface").selectedOptions[0]?.dataset.kind?.includes("wifi")) {v.ssid="";v.password="";v.open=false;}
  return JSON.stringify(v);
}
function networkApplyState() {
  const net=store.setup?.network || {}, d=net.devices?.find(d=>d.name===networkEditing);
  const busy=!!networkRequest || ["confirm","applying"].includes(net.phase) || store.networkAttemptUntil>Date.now();
  const conflict=d && JSON.stringify(d.current)!==networkCurrent;
  const offline=d?.current?.offline;
  const changed=networkBaseline!==normalizedNetwork() || (offline ? !d.current.profile : d?.state===30 && d.kind!=="wifi");
  setupText("btn-apply-network", tr(offline ? "保存离线配置" : "应用更改"));
  $("#network-apply-note").hidden=!!offline;
  $("#btn-apply-network").disabled = !networkEditing || !net.available || net.refreshing || !d?.current?.known || !d.current.supported || !changed || conflict || busy || !!store.setup?.lanbridge?.pending;
  for(const node of $("#network-form").elements) if(node.id!=="btn-apply-network") node.disabled=busy;
  const manual=value("network-method")==="manual", local=value("network-purpose")==="local";
  for (const node of $("#network-static").querySelectorAll("input")) node.disabled=busy || !manual;
  $("#network-gateway").disabled=busy || !manual || local;
  $("#network-dns").disabled=busy || local;
  const wifi=$("#network-interface").selectedOptions[0]?.dataset.kind==="wifi";
  for (const node of $("#network-wifi").querySelectorAll("input,select,button")) node.disabled=busy || !wifi;
  $("#network-password").disabled=busy || !wifi || checked("network-open");
  $("#btn-network-scan").disabled=busy || !wifi || scanUntil>Date.now();
  setupText("network-purpose-hint", value("network-purpose")==="local"
    ? tr("仅连接现场设备，不提供默认上网路由或 DNS。IP 地址须与现场设备网络匹配。")
    : value("network-purpose")==="keep" ? tr("保留此接口现有的上网限制。")
      : tr("允许作为上网出口；实际出口取决于连通状态和优先级，其他连接不会停用。"));
  setupText("network-change-hint", conflict ? tr("当前配置已变化，请取消修改后重新读取。")
    : offline ? tr("网线未接入。保存后，此接口将在接入网线时使用该配置自动连接。") : networkEditing ? networkAccessNote(networkEditing) : "");
}
function networkAccessNote(interfaceName) {
  const accessInterface=store.deviceStatus?.net?.ifs?.find(entry=>entry.ip===location.hostname)?.name;
  if(accessInterface===interfaceName) return tr("正在修改网页使用的接口。若断连，请用可达的接口地址重新打开设置。")+
    " "+tr("本次修改接口：")+interfaceName;
  return tr("本次修改接口：")+interfaceName+" · "+(accessInterface
    ? tr("当前网页通过以下接口访问，无需主动切换网页地址：")+accessInterface
    : tr("只在网页连接中断时尝试其他访问地址。"));
}
function networkLostConnection() {
  if ((networkAttempt || store.setup?.network)?.disconnect) return tr("未能确认 Wi-Fi 已断开，请刷新查看连接状态。");
  if ((networkAttempt || store.setup?.network)?.offline) return tr("未能确认离线配置已保存，请重新读取。");
  return tr("网页连接中断，接口最新状态未知。请重试当前地址，或用可达的接口地址打开设置；未确认的修改会由设备自动撤销。");
}
function editNetwork(name) {
  const devices=store.setup?.network?.devices || [], d=devices.find(d=>d.name===name);
  if(!d?.current?.known || !d.current.supported || networkRequest || store.networkAttemptUntil>Date.now() || ["confirm","applying"].includes(store.setup.network.phase)) return;
  const c=d.current; networkEditing=name;networkCurrent=JSON.stringify(c);networkError="";networkErrorState="";
  $("#network-interface").replaceChildren(...devices.map(d=>{const o=el("option","",d.name);o.value=d.name;o.dataset.kind=d.kind;return o;}));
  setValue("network-interface",name);setValue("network-method",c.method);
  setValue("network-purpose",c.purpose || "internet");
  $("#network-purpose option[value=keep]").hidden=c.purpose!=="keep";
  setValue("network-address",c.address);setValue("network-prefix",c.prefix || 24);setValue("network-gateway",c.gateway);
  setValue("network-dns",(c.dns || []).join(", "));setValue("network-ssid",c.ssid);setValue("network-password","");
  $("#network-open").checked=d.state===100 && !!c.open;
  setValue("network-list","");
  const section=$(d.kind==="wifi" ? "#section-wifi" : "#section-network");section.open=true;
  section.append($("#network-form"));$("#network-form").hidden=false;
  $("#network-ip-options").open=d.kind!=="wifi";
  networkFields();networkBaseline=normalizedNetwork();deviceRowsSignature="";renderNetwork();
  $(d.kind==="wifi" ? "#network-list" : "#network-method").focus();
}
function cancelNetworkEdit() {
  networkEditing="";$("#network-form").hidden=true;setValue("network-password","");
  deviceRowsSignature="";renderNetwork();
}
function renderNetwork() {
  const net=store.setup?.network || {}, devices=net.devices || [], status=store.deviceStatus || {}, ifs=status.net?.ifs || [];
  const awaitingApply=networkAwaitingApply();
  const pending=!!networkRequest || ["confirm","applying"].includes(net.phase) || awaitingApply;
  const bridgePending=!!store.setup?.lanbridge?.pending;
  const signature=JSON.stringify([devices,ifs.map(i=>[i.name,i.ip,i.state]),networkEditing,pending,net.available,net.refreshing,bridgePending,uiLocale()]);
  if(signature!==deviceRowsSignature) {
    deviceRowsSignature=signature;
    for(const kind of ["wired","wifi"]) {
      const group=devices.filter(d=>d.kind===kind), root=$("#network-"+kind+"-devices");
      const connected=group.find(d=>d.state===100);
      setupText("network-"+kind+"-summary", !net.available ? tr("网络管理不可用") : !group.length ? tr("暂无可配置接口")
        : connected ? (connected.current?.ssid || connected.name)+tr(" · 已连接") : tr("未连接"));
      root.replaceChildren(...group.map(d=>{
        const row=el("div","network-device"), line=el("div","setting-inline"), c=d.current || {};
        line.append(el("strong","",d.name));
        const edit=el("button","text-btn",networkEditing===d.name ? tr("正在修改") : c.offline ? tr("配置") : d.state===100 ? tr("修改") : tr("连接"));edit.type="button";
        edit.disabled=pending || net.refreshing || !!networkEditing || !net.available || !c.known || !c.supported;edit.onclick=()=>editNetwork(d.name);line.append(edit);row.append(line);
        if(d.kind==="wifi" && d.state===100 && d.canDisconnect){
          const disconnect=el("button","text-btn",tr("断开 Wi-Fi"));disconnect.type="button";
          disconnect.disabled=pending || net.refreshing || !!networkEditing || !net.available || bridgePending;
          disconnect.onclick=()=>{
            const target=c.ssid ? d.name+" · "+c.ssid : d.name;
            if(!disconnect.disabled && window.confirm(tr("断开 Wi-Fi 连接？")+"\n"+target+"\n"+tr("连接配置将保留。如果当前网页通过此 Wi-Fi 访问，确认后网页会断线。")))
              submitNetwork("disconnect",{interface:d.name},c);
          };
          line.append(disconnect);
        }
        if(!c.known || !c.supported) row.append(el("p","settings-note",!c.known ? tr("当前配置尚未读取，暂不能修改。") : tr(c.unsupportedReason || "此连接使用特殊配置，请通过设备管理工具修改。")));
        else if(d.state===100 || c.offline) {
          if(c.offline) row.append(el("p","settings-note",c.profile ? tr("网线未接入。已保存配置：")+c.profile : tr("网线未接入，可预先设置 IP。")));
          const dl=el("dl"), ip=c.offline ? (c.method==="manual" ? c.address+"/"+c.prefix : "") : ifs.find(i=>i.name===d.name)?.ip || c.address;
          const pairs=[[tr(c.offline ? "预设 IP 地址" : "IP 地址"),ip || tr("暂无地址")],[tr("地址分配"),c.method==="manual" ? tr("手动设置") : tr("自动获取（DHCP）")],
            [tr("连接用途"),c.purpose==="local" ? tr("仅连接现场设备") : c.purpose==="keep" ? tr("沿用当前上网设置") : tr("允许用于上网")]];
          if(c.purpose!=="local") pairs.push([tr("DNS 服务器"),(c.dns || []).join(", ") || tr("自动")]);
          for(const [key,v] of pairs) dl.append(el("dt","",key),el("dd","",v));row.append(dl);
        }
        return row;
      }));
    }
  }
  const selected=devices.find(d=>d.name===networkEditing), aps=selected?.networks || [];
  const apSignature=JSON.stringify([networkEditing,aps,uiLocale()]);
  if(apSignature!==wifiListSignature) {
    wifiListSignature=apSignature;const list=$("#network-list"), previous=list.value;
    const unique=[...new Map([...aps].sort((a,b)=>a.strength-b.strength).map(a=>[a.ssid,a])).values()].sort((a,b)=>b.strength-a.strength);
    const manual=el("option","",tr("手动输入网络名称"));manual.value="";
    list.replaceChildren(manual,...unique.map(ap=>{const o=el("option","",ap.ssid+" · "+ap.strength+"%"+(ap.open ? tr(" · 开放网络") : "")+(!ap.supported ? tr(" · 暂不支持此认证方式") : ""));o.value=ap.ssid;o.disabled=!ap.supported;o.dataset.open=String(!!ap.open);return o;}));
    if(unique.some(a=>a.ssid===previous)) list.value=previous;
    setupText("network-scan-result",unique.length ? tr("选择网络并输入密码；隐藏网络可手动填写。") : tr("暂未发现网络，可刷新列表或手动填写。"));
  }
  if(scanUntil && scanUntil<=Date.now()) {scanUntil=0;setupText("network-scan-result",aps.length ? tr("选择网络并输入密码；隐藏网络可手动填写。") : tr("暂未发现网络，可刷新列表或手动填写。"));}
  $("#network-pending").hidden=!net.message && !networkError && !pending && net.available!==false;
  const serverPending=!awaitingApply && ["confirm","applying"].includes(net.phase);
  const operation=serverPending ? net : networkAttempt || net;
  const interfaceName=operation.interface || "", purpose=operation.purpose || "internet";
  const interfaceLabel=devices.find(device=>device.name===interfaceName)?.kind==="wifi" || interfaceName.startsWith("wl") ? "Wi-Fi · "+interfaceName : interfaceName;
  setupText("network-confirm-title", interfaceName ? interfaceLabel+" · "+tr(pending ? "本次接口修改" : "接口设置结果") : "");
  const operationMessage=pending && !serverPending ? (operation.disconnect ? "正在断开 Wi-Fi…" : "正在提交接口设置…") : net.message || "";
  const briefMessage = serverPending && operationMessage === "正在应用此接口设置；90 秒内未确认将撤销本次修改"
    ? "正在应用此接口设置…" : serverPending && operationMessage === "此接口已激活，等待确认保留；请按连接用途检查通信"
      ? "此接口已激活，等待确认保留。" : operationMessage;
  setupText("network-result", !net.available ? tr("网络管理不可用，请稍后重新检查。") : networkError || tr(briefMessage));
  const livePending=pending && !operation.offline && !operation.disconnect;
  const showCountdown = net.available && serverPending && livePending && !networkError;
  $("#network-countdown").hidden = !showCountdown;
  setupText("network-countdown", !showCountdown ? "" : net.remainingSec > 0
    ? tr("剩余 ") + net.remainingSec + tr(" 秒，未确认将撤销本次修改")
    : tr("未确认的修改会自动撤销（确认时限 90 秒）。"));
  $("#btn-confirm-network").hidden=$("#btn-cancel-network").hidden=!livePending;
  setupText("btn-confirm-network", interfaceName ? tr("保留 ")+interfaceLabel+tr(" 设置") : tr("保留接口设置"));
  $("#btn-confirm-network").disabled=!!networkRequest || awaitingApply || !net.canConfirm || networkConnectionUncertain;
  $("#btn-cancel-network").disabled=!!networkRequest || awaitingApply || net.phase!=="confirm" || networkConnectionUncertain;
  $("#network-access-note").hidden=$("#network-validation-note").hidden=!livePending;
  setupText("network-access-note", pending && interfaceName ? networkAccessNote(interfaceName) : "");
  setupText("network-validation-note", !pending ? "" : purpose==="local"
    ? tr("请检查此接口与现场设备的通信后再保留。网页可访问不代表现场设备已连通。")
    : purpose==="keep" ? tr("请确认此接口连接符合预期后再保留。网页可访问不代表此接口已连通。")
      : tr("请按用途检查此连接后再保留。接口激活不代表互联网可用，其他接口联网也不能验证此连接。"));
  const links=$("#network-address-hint");links.replaceChildren();
  if(livePending) {
    const ip=operation.address || (net.canConfirm && (!networkStarted || status.sampledAt*1000>networkStarted) ? ifs.find(entry=>entry.name===interfaceName)?.ip : "");
    const accessInterface=ifs.find(entry=>entry.ip===location.hostname)?.name;
    const currentLabel=tr("当前网页访问地址")+(accessInterface ? " · "+accessInterface : "");
    const addresses=[[currentLabel,location.origin+"/"]];
    if(ip && /^\d{1,3}(\.\d{1,3}){3}$/.test(ip)) {
      const address=new URL(location.origin+"/");address.hostname=ip;
      if(address.href!==location.origin+"/") addresses.push([interfaceLabel+" · "+tr("接口地址"),address.href]);
    }
    const hotspot=store.setup?.platform?.hotspot;
    const rescue=hotspot?.profiles?.find(p=>p.uuid===store.setup?.recovery?.rescue?.profile);
    if(hotspot?.active && rescue?.address && /^\d{1,3}(\.\d{1,3}){3}$/.test(rescue.address)) addresses.push([tr("Wi-Fi 热点地址"),"http://"+rescue.address+":"+(location.port || "80")+"/"]);
    for(const [label,url] of addresses) {const a=el("a","",label+" · "+url);a.href=url;a.target="_blank";a.rel="noopener";links.append(a);}
    if(!ip) links.append(el("p","settings-note",tr("此接口地址尚未获取。网页仍可访问时，可在本页确认；断连时尝试其他接口或 Wi-Fi 热点。")));
    else links.append(el("p","settings-note",tr("可尝试访问接口地址；能否打开取决于客户端与该接口的网络连通性。")));
  }
  if(net.canConfirm && !networkWasPending) {$("#btn-confirm-network").focus({preventScroll:true});$("#network-pending").scrollIntoView?.({block:"start"});}
  networkWasPending=!!net.canConfirm;
  networkApplyState();
}
$("#network-form").addEventListener("input",networkApplyState);
$("#network-form").addEventListener("change",()=>{networkFields();networkApplyState();});
$("#btn-cancel-network-edit").onclick=cancelNetworkEdit;
$("#network-list").onchange=()=>{
  const option=$("#network-list").selectedOptions[0];
  if(option?.value) {setValue("network-ssid",option.value);setValue("network-password","");$("#network-open").checked=option.dataset.open==="true";}
  networkFields();networkApplyState();
};
$("#btn-network-scan").onclick=async()=>{
  if($("#btn-network-scan").disabled)return;
  scanUntil=Date.now()+5000;networkApplyState();setupText("network-scan-result",tr("正在刷新可用网络…"));
  try {await setupPost("network/refresh",{interface:networkEditing});recoveryPollUntil=Date.now()+10000;}
  catch(error){setupText("network-scan-result",tr(error.message));scanUntil=0;}
  clearTimeout(store.setupTimer);store.setupTimer=setTimeout(loadSetup,2200);
};
async function loadSetup(lanbridgeOnly = false) {
  if (store.setupLoading || elms.tokenGate.open) return;
  store.setupLoading = true;
  const revision=networkRevision;
  const modelReadGeneration=modelGeneration, rescueReadGeneration=rescueGeneration;
  clearTimeout(store.setupTimer); store.setupTimer = null;
  try {
    if (lanbridgeOnly === true && store.setup) {
      const wasPending = store.setup.lanbridge?.pending;
      store.setup.lanbridge = await api("/api/settings/lanbridge");
      if (wasPending && !store.setup.lanbridge.pending) {
        // A completed topology change can alter NetworkManager's device list.
        acceptSetup(await api("/api/settings"),revision,modelReadGeneration,rescueReadGeneration);
      } else { renderLanbridgeStatus(); networkApplyState(); }
    } else {
      acceptSetup(await api("/api/settings"),revision,modelReadGeneration,rescueReadGeneration);
    }
    setupText("setup-feedback", "");
  } catch (_) {
    if (!elms.tokenGate.open) {
      setupText("setup-feedback", tr("本地配置读取失败，请检查到设备的连接后重新检查。"));
      renderHotspot();
      if (revision===networkRevision && !networkRequest &&
          (store.networkAttemptUntil > Date.now() || ["confirm","applying"].includes(store.setup?.network?.phase))) {
        networkConnectionUncertain=true;networkError=networkLostConnection();networkErrorState=networkStateKey(store.setup?.network);renderNetwork();
        $("#network-pending").hidden = false;
      }
    }
  } finally {
    store.setupLoading = false;
    if (!document?.documentElement) return; // The browsing context may have closed during the request.
    const otherOperation = !!networkRequest || store.networkAttemptUntil > Date.now() || recoveryPollUntil > Date.now() ||
      store.setup?.recovery?.apn?.pending || store.setup?.installer?.busy || store.setup?.platform?.time?.busy || store.setup?.modelTest?.busy ||
      ["confirm", "applying"].includes(store.setup?.network?.phase);
    const activeOperation = otherOperation || store.setup?.lanbridge?.busy || store.setup?.lanbridge?.pending;
    const networkVisible=!$("#panel-network").hidden && !document.hidden && elms.settingsDialog.dataset.view!=="menu";
    if (elms.settingsDialog.open && !elms.tokenGate.open &&
        (activeOperation || networkVisible))
      store.setupTimer = setTimeout(() => loadSetup(!otherOperation && lanbridgeSection.open && !networkEditing), activeOperation ? 1200 : lanbridgeSection.open ? 5000 : 10000);
  }
}
// Re-entering an expanded panel must restart its polling after another tab
// stopped it. A returning browser tab also refreshes without discarding drafts.
function resumeLanbridge() {
  if (elms.settingsDialog.open && !$("#panel-network").hidden && !document.hidden && elms.settingsDialog.dataset.view!=="menu") loadSetup(lanbridgeSection.open && !networkEditing);
}
elms.settingsDialog.addEventListener("settingspanelchange", resumeLanbridge);
document.addEventListener("visibilitychange", resumeLanbridge);
all("[data-open-panel]").forEach((button) => button.onclick = () => openSetting(button.dataset.openPanel, button.dataset.openTarget));
all("[data-install-mode]").forEach((button) => button.onclick = () => installMode(button.dataset.installMode));
elms.settingsDialog.addEventListener("close", () => {
  clearTimeout(store.setupTimer); store.setupTimer = null;
  $("#model-key").value = ""; $("#network-password").value = "";
  $("#apn-password").value = ""; $("#proxy-password").value = "";
  $("#permissions-confirm").checked = false; permissionFields();
});
$("#model-form").addEventListener("input", () => {
  if (store.modelSaving || modelReloading) return;
  if (!store.modelDirty) modelRevision = store.setup?.model?.revision ?? null;
  store.modelDirty = true; modelResult = "";
  store.modelTestError = ""; renderSetup();
});
$("#btn-test-model").onclick = async () => {
  if ($("#btn-test-model").disabled) return;
  const revision = store.setup.model.revision, proxyRevision = store.setup.recovery?.proxy?.revision;
  const request = modelTestRequest = {revision, proxyRevision, generation:modelGeneration, authEpoch:store.authEpoch};
  store.modelTestError = ""; renderSetup();
  try {
    const result = await setupPost("model/test", {revision, proxyRevision});
    if (currentModelTest(request)) store.setup.modelTest = result;
  } catch (error) {
    if (currentModelTest(request)) store.modelTestError = error.message;
  } finally {
    if (modelTestRequest === request) {
      modelTestRequest = null;
      if (request.authEpoch === store.authEpoch) { renderSetup(); await loadSetup(); }
    }
  }
};
$("#model-form").onsubmit = async (event) => {
  event.preventDefault();
  if (store.modelSaving || modelReloading || !store.setup?.model || modelRevision === null) return;
  if (modelConflict || (store.modelDirty && modelRevision !== store.setup.model.revision)) { renderSetup(); return; }
  const body = {revision:modelRevision, model:$("#model-name").value.trim(),
    baseUrl:$("#model-url").value.trim(), apiKey:$("#model-key").value.trim(), keyless:$("#model-keyless").checked};
  store.modelSaving = true; modelGeneration++; modelResult = "正在保存…"; renderSetup();
  try {
    const model = await setupPost("model", body);
    store.setup.model = model; store.modelDirty = false; $("#model-key").value = "";
    modelRevision = model.revision; modelConflict = false;
    modelResult = model.restartQueued ? "已保存并请求重连。当前回合结束后，后续会话使用新配置。" : "已保存，但未能请求 Codex 重连。请检查网关服务。";
    store.modelTestError = ""; renderSetup();
    await refreshTelemetry();
  } catch (error) { modelConflict = error.status === 409; modelResult = error.message; }
  finally { store.modelSaving = false; modelGeneration++; renderSetup(); }
};
$("#btn-reload-model").onclick = async () => {
  if (store.modelSaving || modelReloading || $("#btn-reload-model").hidden) return;
  modelReloading = true; modelGeneration++; modelResult = ""; renderSetup();
  try {
    const data = await api("/api/settings");
    if (!Number.isSafeInteger(data.model?.revision) || data.model.revision < 0) throw new Error("网关响应格式异常");
    store.setup.model = data.model; store.setup.modelTest = data.modelTest;
    modelRevision = data.model.revision; modelConflict = false; store.modelDirty = false;
    $("#model-key").value = ""; store.modelTestError = "";
  } catch (error) { modelResult = error.message; }
  finally { modelReloading = false; modelGeneration++; renderSetup(); }
};
$("#permissions-form").addEventListener("input", () => {
  if (!dirty.has("permissions")) permissionRevision = store.setup?.permissions?.revision ?? null;
  dirty.add("permissions"); if (!permissionConflict) setupText("permissions-result", ""); renderPermissions();
});
$("#permissions-mode").addEventListener("change", () => { $("#permissions-confirm").checked = false; permissionFields(); });
$("#permissions-form").onsubmit = async (event) => {
  event.preventDefault(); if ($("#btn-save-permissions").disabled || permissionRevision === null) return;
  const mode = value("permissions-mode"), full = mode === "full";
  const body = {revision:permissionRevision,
    sandbox:full ? "danger-full-access" : mode === "workspace" ? "workspace-write" : mode === "read-only" ? "read-only" : value("permissions-sandbox"),
    approvalPolicy:full || mode === "read-only" ? "never" : mode === "workspace" ? "on-request" : value("permissions-approval"),
    networkAccess:full || (mode === "custom" && value("permissions-sandbox") === "workspace-write" && checked("permissions-network")),
    confirmFullAccess:full && checked("permissions-confirm")};
  saving.add("permissions"); setupText("permissions-result", tr("正在保存…")); renderPermissions();
  try {
    const result = await setupPost("permissions", body);
    store.setup.permissions = result; dirty.delete("permissions"); $("#permissions-confirm").checked = false;
    setupText("permissions-result", result.restartQueued ? tr("权限已保存。当前任务结束并重连后，下一轮对话开始应用。") : tr("权限已保存；Codex 启动后，下一轮对话开始应用。"));
    await refreshTelemetry();
  } catch (error) {
    permissionConflict = error.status === 409;
    setupText("permissions-result", tr(error.message));
  } finally { saving.delete("permissions"); renderPermissions(); }
};
$("#btn-reload-permissions").onclick = async () => {
  if (saving.has("permissions")) return;
  dirty.delete("permissions"); permissionConflict = false; $("#permissions-confirm").checked = false;
  setupText("permissions-result", ""); await loadSetup();
};
$("#btn-restart-codex").onclick = async (event) => {
  const button = event.currentTarget; button.disabled = true;
  try { const result = await setupPost("restart-codex"); setupText("codex-restart-result", result.message); await loadSetup(); }
  catch (error) { setupText("codex-restart-result", tr(error.message)); }
  finally { button.disabled = false; }
};
for (const id of ["network-interface", "network-method", "network-open", "network-purpose"]) $("#" + id).onchange = networkFields;
$("#network-form").onsubmit = async (event) => {
  event.preventDefault();
  networkApplyState();
  if (networkRequest || $("#btn-apply-network").disabled) return;
  const body=JSON.parse(normalizedNetwork());
  const current=store.setup.network.devices.find(d=>d.name===body.interface)?.current;
  await submitNetwork("apply",body,current);
};
async function submitNetwork(action,body,current) {
  if(networkRequest || networkAwaitingApply())return;
  const requestId=Array.from(crypto.getRandomValues(new Uint8Array(16)),byte=>byte.toString(16).padStart(2,"0")).join("");
  const baseRevision=current?.revision;
  const attempt={interface:body.interface,purpose:body.purpose,method:body.method,address:body.address,requestId,
    offline:!!current?.offline,disconnect:action==="disconnect"};
  networkRequest=action;networkRevision++;
  networkStarted=Date.now();networkError="";networkErrorState="";networkConnectionUncertain=false;
  networkAttempt=attempt;store.networkAttemptUntil=Date.now()+110000;
  renderNetwork();scheduleNetworkPoll();
  try{
    const network=await setupPost("network/"+action,{...body,baseRevision,requestId});
    if(networkAttempt!==attempt)return;
    store.setup.network=network;acceptNetworkApply(network);
  }catch(error){
    if(networkAttempt!==attempt)return;
    networkRequest="";networkRevision++;
    if(error.status){store.networkAttemptUntil=0;networkAttempt=null;}
    networkFailure(error);
  }
  renderSetup();scheduleNetworkPoll();
}
for (const action of ["confirm", "cancel"]) $("#btn-" + action + "-network").onclick = async (event) => {
  const button = event.currentTarget;
  if (networkRequest || button.disabled) return;
  const actionId=store.setup.network.actionId;
  networkRequest=action;networkRevision++;networkError="";networkErrorState="";
  renderNetwork();
  try { const network=await setupPost("network/" + action,{actionId});store.setup.network=network; }
  catch (error) { networkFailure(error); }
  finally { networkRequest="";networkRevision++;renderSetup();scheduleNetworkPoll(); }
};

for (const name of ["apn", "proxy", "ntp"]) $("#" + name + "-form").addEventListener("input", () => dirty.add(name));
$("#proxy-mode").onchange = proxyFields;
function editHotspot() {
  if (saving.has("rescue") || saving.has("hotspot/start") || rescueStarting) return;
  if (!dirty.has("rescue")) rescueRevision = store.setup?.recovery?.rescue?.revision ?? null;
  dirty.add("rescue"); rescueResult = ""; renderHotspot();
}
$("#rescue-form").addEventListener("input", editHotspot);
$("#rescue-profile").onchange = editHotspot;
$("#rescue-enabled").onchange = editHotspot;
$("#btn-copy-rescue").onclick = async () => {
  const address = $("#rescue-link").getAttribute("href"); if (!address) return;
  try {
    if (navigator.clipboard?.writeText) await navigator.clipboard.writeText(address);
    else {
      const field = el("textarea", "sr-only"); field.value = address; field.readOnly = true;
      $("#recovery-rescue").append(field); field.select();
      let copied;
      try { copied = document.execCommand("copy"); }
      finally { field.remove(); $("#btn-copy-rescue").focus({preventScroll:true}); }
      if (!copied) throw new Error("copy unavailable");
    }
    rescueResult = "管理地址已复制。";
  }
  catch (_) { rescueResult = "复制失败，请选中管理地址手动复制。"; }
  renderHotspot();
};
async function hotspotAction(path, body) {
  if (saving.has("rescue") || saving.has("hotspot/start") || rescueStarting) return;
  saving.add(path); rescueGeneration++; rescueUncertain = false; rescueResult = path === "rescue" ? "正在保存…" : "正在开启热点…";
  if (path === "hotspot/start") { rescueStarting = true; rescueChecking = true; }
  renderHotspot();
  try {
    const data = await setupPost(path, body);
    if (path === "rescue") {
      const previous = store.setup.recovery.rescue.profile;
      store.setup.recovery = {...store.setup.recovery, rescue:data.rescue};
      dirty.delete("rescue"); rescueRevision = data.rescue.revision; rescueConflict = false;
      rescueChecking = previous !== data.rescue.profile;
      rescueResult = "热点设置已保存。";
    } else {
      store.setup.platform = {...store.setup.platform, hotspot:data.hotspot};
      rescueResult = "已提交开启请求，正在检查热点状态。";
    }
    recoveryPollUntil = Date.now() + 12000;
  } catch (error) {
    rescueStarting = false; rescueChecking = false; rescueUncertain = path === "hotspot/start" && !error.status;
    rescueConflict = path === "rescue" && error.status === 409;
    rescueResult = rescueConflict ? "热点设置已在其他位置更改，请放弃修改并重新读取。" : error.message;
  } finally {
    saving.delete(path); rescueGeneration++; renderHotspot();
    clearTimeout(store.setupTimer); store.setupTimer = setTimeout(loadSetup, 500);
  }
}
$("#btn-reload-rescue").onclick = async () => {
  if (saving.has("rescue") || saving.has("hotspot/start") || rescueStarting) return;
  saving.add("rescue"); rescueGeneration++; rescueResult = "正在读取…"; renderHotspot();
  try {
    const data = await api("/api/settings");
    if (!data.recovery?.rescue || !data.platform?.hotspot) throw new Error(tr("网关响应格式异常"));
    store.setup.recovery = {...store.setup.recovery, rescue:data.recovery.rescue};
    store.setup.platform = {...store.setup.platform, hotspot:data.platform.hotspot};
    dirty.delete("rescue"); rescueConflict = false; rescueChecking = false; rescueUncertain = false; rescueResult = "已重新读取热点设置。";
  } catch (error) { rescueResult = error.message; }
  finally { saving.delete("rescue"); rescueGeneration++; renderHotspot(); }
};
async function recoveryAction(path, body, resultId, group, key) {
  key ||= path;
  if (saving.has(key)) return false;
  saving.add(key); formErrors.delete(resultId); resultText(resultId, "正在处理…"); renderRecovery();
  try {
    const data = await setupPost(path, body);
    if (group) store.setup[group] = data;
    dirty.delete(key); recoveryPollUntil = Date.now() + 12000;
    resultText(resultId, path === "proxy" ? "代理已保存。当前任务结束后重连 Codex，请新建会话验证。" : "操作已提交，正在检查结果…");
    return true;
  } catch (error) { formErrors.add(resultId); resultText(resultId, error.message); return false; }
  finally { saving.delete(key); renderRecovery(); clearTimeout(store.setupTimer); store.setupTimer = setTimeout(loadSetup, 500); }
}
$("#apn-form").onsubmit = async (event) => {
  event.preventDefault(); if ($("#btn-save-apn").disabled) return;
  if (await recoveryAction("apn/apply", {revision:store.setup.recovery.apn.revision,apn:value("apn-name").trim(),username:value("apn-user"),password:value("apn-password"),auth:Number(value("apn-auth")),clearPassword:checked("apn-clear")}, "apn-result", "recovery", "apn")) {
    setValue("apn-password", ""); $("#apn-clear").checked = false;
  }
};
for (const action of ["confirm", "cancel"]) $("#btn-" + action + "-apn").onclick = () => recoveryAction("apn/" + action, {actionId:store.setup?.recovery?.apn?.actionId}, "apn-result", "recovery", "apn");
$("#proxy-form").onsubmit = async (event) => {
  event.preventDefault(); if ($("#btn-save-proxy").disabled) return;
  if (await recoveryAction("proxy", {revision:store.setup.recovery.proxy.revision,mode:value("proxy-mode"),server:value("proxy-server").trim(),username:value("proxy-user"),password:value("proxy-password"),clearPassword:checked("proxy-clear"),noProxy:value("proxy-bypass").trim()}, "proxy-result", "recovery")) {
    setValue("proxy-password", ""); $("#proxy-clear").checked = false;
  }
};
$("#rescue-form").onsubmit = event => {
  event.preventDefault(); if ($("#btn-save-rescue").disabled || !$("#rescue-form").reportValidity()) return;
  return hotspotAction("rescue", {revision:rescueRevision, enabled:checked("rescue-enabled"), profile:value("rescue-profile"), delay:checked("rescue-enabled") ? Number(value("rescue-delay")) : store.setup.recovery.rescue.delay || 90});
};
$("#btn-start-rescue").onclick = () => {
  if ($("#btn-start-rescue").disabled || $("#btn-start-rescue").hidden) return;
  return hotspotAction("hotspot/start", {revision:rescueRevision, profile:value("rescue-profile")});
};
$("#btn-sync-time").onclick = () => recoveryAction("time/sync", {epochMs:Date.now()}, "time-result", "platform");
$("#ntp-auto").onchange = () => recoveryAction("time/auto", {enabled:checked("ntp-auto")}, "time-result", "platform");
$("#ntp-form").onsubmit = (event) => { event.preventDefault(); return recoveryAction("ntp", {servers:value("ntp-servers").trim()}, "time-result", "recovery"); };
/* GitHub release pages show "rust-v0.1.2" tags and "sha256:<hex>" digests; accept them as pasted. */
const releaseVersion = text => text.trim().replace(/^(?:rust-)?v/i, "");
const releaseDigest = text => text.trim().replace(/^sha256:\s*/i, "").toLowerCase();
const cardPanel = el("details","setup-section");
cardPanel.id = "conversation-card-settings";
cardPanel.innerHTML = `<summary><span class="setup-section-label"><strong>会话卡片</strong><small>清理不再使用的卡片，保留原会话和设备</small></span></summary>
  <div class="setup-actions">
    <span id="card-usage"></span>
    <button type="button" class="text-btn" id="card-refresh">刷新列表</button>
  </div>
  <div id="card-inventory"></div>
  <p class="settings-note" id="card-cleanup-status" role="status"></p>
  <button type="button" class="settings-action danger" id="card-remove" disabled>删除所选卡片</button>`;
$("#third-party-keys").before(cardPanel);
captureStaticLabels(cardPanel);
const cardList = $("#card-inventory"), removeCards = $("#card-remove"), refreshCards = $("#card-refresh");
let cardRevision = 0, cardVisible = false, cardBusy = false;
const selectedCards = () => all("input:checked",cardList).map(input => input.card);
const cardEditing = item => store.views.get(item.threadId)?.cardRecords?.get(item.id)?.hasDraft();
function syncCardSelection() {
  const n = selectedCards().length;
  removeCards.disabled = cardBusy || !n;
  uiText(removeCards, () => tr("删除所选卡片") + (n ? " ("+n+")" : ""));
}
function renderCardList(page) {
  cardList.replaceChildren();
  uiText($("#card-usage"), () => tr("已用卡片") + " " + page.cards.length + " / " + page.limit);
  if (!page.cards.length) cardList.append(el("p","settings-note",() => tr("暂无会话卡片。")));
  for (const item of page.cards) {
    const row = el("label","setting-row setup-check"), check = el("input"), info = el("span");
    const thread = store.threads.find(t => t.id === item.threadId)?.title || item.threadId;
    const editing = cardEditing(item);
    check.type = "checkbox"; check.card = item;
    check.disabled = !!(item.busy || editing);
    info.append(el("strong","",() => item.title || tr("未命名卡片")),
      el("small","",() => thread + " · " + new Date(item.createdAt*1000).toLocaleString(uiLocale()) +
        (editing ? " · " + tr("有未提交的修改") : item.busy ? " · " + tr("等待确认或执行结果") : "")));
    row.append(check,info); cardList.append(row);
  }
}
async function manageCards(selected) {
  if (!cardVisible || cardBusy) return;
  const revision = ++cardRevision, auth = store.authEpoch, message = $("#card-cleanup-status");
  cardBusy = true; refreshCards.disabled = true; syncCardSelection();
  uiText(message,selected ? "正在删除所选卡片…" : "正在读取卡片列表…");
  try {
    const body = selected ? {action:"card.remove",confirm:true,cards:selected.map(({id,threadId,revision,stateVersion,receipts}) =>
      ({id,threadId,revision,stateVersion,receipts}))} : {action:"card.manage"};
    const page = await api("/api/plugins",{method:"POST",headers:{"Content-Type":"application/json","X-GW-Setup":"1"},body:JSON.stringify(body)});
    if (auth !== store.authEpoch) return;
    if (selected) {
      const ids = new Set(selected.map(c => c.id));
      for (const threadId of new Set(selected.map(c => c.threadId))) {
        const view = store.views.get(threadId);
        if (!view) continue;
        view.cardsEpoch++;
        view.cards = view.cards.filter(c => !ids.has(c.id));
        store.placeCards?.(view);
      }
    }
    if (revision === cardRevision) {
      renderCardList(page);
      uiText(message,page.syncPending ? "卡片已删除，磁盘同步尚未确认，重启后请核对。" : selected ? "已删除所选卡片。" : "");
    }
  } catch (e) {
    if (revision === cardRevision) uiText(message,e.message);
  } finally {
    cardBusy = false; refreshCards.disabled = false; syncCardSelection();
    if (revision !== cardRevision && cardVisible) void manageCards();
  }
}
cardList.onchange = syncCardSelection;
refreshCards.onclick = () => void manageCards();
removeCards.onclick = () => {
  const items = selectedCards();
  if (items.some(cardEditing)) {void manageCards();return;}
  if (!items.length || !window.confirm(tr("确定永久删除所选卡片？") + " (" + items.length + ")\n" +
    tr("卡片中的趋势、填写内容和操作记录将一并删除。会话、设备和设备历史数据会保留。"))) return;
  void manageCards(items);
};
function syncCardView() {
  const visible = cardPanel.open && !$("#panel-device").hidden && elms.settingsDialog.open && !elms.tokenGate.open;
  if (visible === cardVisible) return;
  cardVisible = visible; ++cardRevision;
  cardList.replaceChildren(); uiText($("#card-usage"),""); uiText($("#card-cleanup-status"),""); syncCardSelection();
  if (visible) void manageCards();
}
const keyPanel = $("#third-party-keys"), keyList = $("#api-key-list"), keyValue = $("#api-key-value");
let keyRevision = 0, keyBusy = false, keysVisible = false;
function keyViewOpen() {
  return keyPanel.open && !$("#panel-device").hidden && elms.settingsDialog.open && !elms.tokenGate.open;
}
function hideIssuedKey() {
  keyValue.value = "";
  $("#api-key-issued").hidden = true;
}
function keyMessage(value) { uiText($("#api-key-status"), value); }
function renderKeys(items) {
  keyList.replaceChildren();
  if (!items.length) keyList.append(el("p", "settings-note", () => tr("还没有第三方密钥。")));
  for (const item of items) {
    const row = el("div","setting-row"), info = el("div"), actions = el("div","setup-actions");
    info.append(el("strong","",item.name), el("p","",new Date(item.createdAt).toLocaleString(uiLocale())));
    const revoke = el("button","settings-action danger",() => tr("撤销密钥"));
    const cancel = el("button","text-btn",() => tr("取消"));
    revoke.type = cancel.type = "button";
    cancel.hidden = true;
    revoke.onclick = () => {
      if (keyBusy) return;
      if (cancel.hidden) {
        cancel.hidden = false; uiText(revoke,"确认撤销"); return;
      }
      void changeKey("revoke",{id:item.id});
    };
    cancel.onclick = () => { cancel.hidden = true; uiText(revoke,"撤销密钥"); };
    actions.append(revoke,cancel); row.append(info,actions); keyList.append(row);
  }
}
async function readKeys() {
  if (!keyViewOpen() || keyBusy) return;
  const revision = ++keyRevision;
  try {
    const page = await api("/api/settings/api-keys");
    if (revision === keyRevision && keyViewOpen()) renderKeys(page.items);
  } catch (e) {
    if (revision === keyRevision && keyViewOpen()) keyMessage(e.message);
  }
}
async function changeKey(action, body) {
  if (keyBusy || !keyViewOpen()) return;
  const revision = ++keyRevision;
  keyBusy = true; $("#api-key-create").disabled = true;
  hideIssuedKey(); keyMessage("");
  try {
    const result = await setupPost("api-keys/" + action, body);
    if (revision === keyRevision && keyViewOpen()) {
      if (action === "create") {
        $("#api-key-name").value = ""; keyValue.value = result.token;
        $("#api-key-issued").hidden = false;
        keyValue.focus(); keyValue.select();
      }
      keyMessage(action === "create" ? "请立即保存新密钥，关闭后无法再次查看。" : "密钥已撤销。");
    }
  } catch (e) {
    if (revision === keyRevision && keyViewOpen()) keyMessage(e.message);
  } finally {
    keyBusy = false; $("#api-key-create").disabled = false;
    await readKeys();
  }
}
function syncKeyView() {
  const visible = keyViewOpen();
  if (visible === keysVisible) return;
  keysVisible = visible; ++keyRevision;
  hideIssuedKey(); keyList.replaceChildren(); keyMessage(""); $("#api-key-name").value = "";
  if (visible) void readKeys();
}
const keyObserver = new MutationObserver(() => {syncKeyView(); syncCardView();});
for (const node of [keyPanel,cardPanel,elms.settingsDialog,elms.tokenGate,$("#panel-device")])
  keyObserver.observe(node,{attributes:true,attributeFilter:["open","hidden"]});
$("#api-key-form").onsubmit = event => {
  event.preventDefault();
  const name = $("#api-key-name").value.trim();
  if (!name || new TextEncoder().encode(name).length > 96) { keyMessage("系统名称须为 1 至 96 字节。"); return; }
  void changeKey("create",{name});
};
$("#api-key-refresh").onclick = () => { keyMessage(""); void readKeys(); };
$("#api-key-hide").onclick = () => { hideIssuedKey(); keyMessage(""); };
$("#api-key-copy").onclick = async () => {
  const revision = keyRevision;
  try {
    if (navigator.clipboard?.writeText) await navigator.clipboard.writeText(keyValue.value);
    else {
      keyValue.focus(); keyValue.select();
      if (!document.execCommand("copy")) throw new Error();
    }
    if (revision === keyRevision && keyViewOpen()) keyMessage("密钥已复制。");
  } catch {
    if (revision === keyRevision && keyViewOpen()) { keyValue.focus(); keyValue.select(); keyMessage("请手动复制选中的密钥。"); }
  }
};
syncKeyView();

const updateSection = $("#gateway-update");
const updateLabels = {
  idle:"可检查 GitHub 上的最新正式版。", checking:"正在检查网关版本…",
  current:"当前已是最新正式版。", available:"有新版本可用。",
  downloading:"正在下载并校验程序包…", verifying:"正在重启网关并验证采集任务…",
  restoring:"正在恢复上一个版本…", rolledBack:"已恢复上一个版本。",
  installed:"网关升级成功。", failed:"升级操作未完成。", recoveryRequired:"旧程序已还原，请检查网关服务状态。"
};
let updateState = null, updateTimer = null, updateBusy = false, updateRevision = 0;
function showUpdate(s) {
  updateState = s;
  const tag = s.release?.tag;
  const validTag = typeof tag === "string" && /^v\d+\.\d+\.\d+$/.test(tag);
  const active = ["checking","downloading","verifying","restoring"].includes(s.phase);
  $("#gateway-update-version").textContent = [s.installedVersion && "v" + s.installedVersion, validTag && s.phase !== "current" && tag !== "v" + s.installedVersion && tag].filter(Boolean).join(" → ");
  $("#gateway-update-state").textContent = s.configured === false
    ? tr("请先按发布说明启用网关升级服务。")
    : tr(updateLabels[s.phase] || updateLabels.idle) + (s.detail ? " " + s.detail : "");
  const notes = $("#gateway-update-notes");
  notes.hidden = !validTag;
  if (validTag) notes.href = "https://github.com/OpenBaud/OpenBaud/releases/tag/" + tag;
  $("#gateway-update-check").disabled = active || updateBusy || s.configured === false;
  $("#gateway-update-install").hidden = !(validTag && s.phase === "available" && s.configured !== false);
  $("#gateway-update-install").disabled = updateBusy;
}
function updateVisible() {
  return updateSection.open && elms.settingsDialog.open && !$("#panel-device").hidden && !elms.tokenGate.open;
}
async function refreshUpdate() {
  clearTimeout(updateTimer);
  if (!updateVisible() || updateBusy) return;
  const revision = ++updateRevision;
  try {
    const s = await api("/api/settings/gateway-update");
    if (revision === updateRevision && updateVisible()) showUpdate(s);
  } catch (e) {
    if (revision === updateRevision && updateVisible()) $("#gateway-update-state").textContent = tr("等待网关连接…");
  } finally {
    if (revision === updateRevision && updateVisible()) updateTimer = setTimeout(refreshUpdate, 2500);
  }
}
async function updateAction(action) {
  if (updateBusy) return;
  const body = {};
  if (action === "install") {
    if (updateState?.phase !== "available" || !window.confirm(tr("确认升级到此版本？网关将短暂重启并恢复采集。"))) return;
    body.tag = updateState.release.tag;
    body.digest = updateState.release.digest;
  }
  updateBusy = true;
  ++updateRevision;
  clearTimeout(updateTimer);
  $("#gateway-update-check").disabled = $("#gateway-update-install").disabled = true;
  try {
    const s = await setupPost("gateway-update/" + action, body);
    updateBusy = false;
    showUpdate({...s, installedVersion:updateState?.installedVersion});
  } catch (e) {
    $("#gateway-update-state").textContent = tr(e.message);
    $("#gateway-update-check").disabled = false;
  } finally {
    updateBusy = false;
    updateTimer = setTimeout(refreshUpdate, 1500);
  }
}
updateSection.addEventListener("toggle", refreshUpdate);
const updateVisibility = new MutationObserver(refreshUpdate);
updateVisibility.observe($("#panel-device"), {attributes:true, attributeFilter:["hidden"]});
updateVisibility.observe(elms.settingsDialog, {attributes:true, attributeFilter:["open"]});
$("#gateway-update-check").onclick = () => updateAction("check");
$("#gateway-update-install").onclick = () => updateAction("install");

$("#install-form").onsubmit = (event) => { event.preventDefault(); return recoveryAction("codex/check", {version:releaseVersion(value("install-version"))}, "install-result", "installer"); };
$("#btn-install").onclick = () => recoveryAction("codex/install", {actionId:store.setup?.installer?.actionId}, "install-result", "installer");
$("#btn-rollback-install").onclick = () => recoveryAction("codex/rollback", {}, "install-result", "installer");
$("#btn-cancel-install").onclick = () => {
  const installer = store.setup?.installer;
  if (!installer?.canCancel || saving.has("codex/cancel")) return;
  uploadController?.abort();
  return recoveryAction("codex/cancel", {actionId:installer.actionId}, "install-result", "installer");
};
$("#offline-form").onsubmit = async (event) => {
  event.preventDefault();
  const file = installFile.files[0], installer = store.setup?.installer;
  if (!file || $("#btn-upload-install").disabled) return;
  const archive = {version:releaseVersion(value("offline-version")),sha256:releaseDigest(value("install-sha")),size:file.size};
  if (file.size > 128 * 1048576 || !/^\d+\.\d+\.\d+$/.test(archive.version) || !/^[0-9a-f]{64}$/.test(archive.sha256)) {
    installResult("请填写版本号和 SHA-256，并选择不超过 128 MB 的安装包。");
    return;
  }
  const controller = uploadController = new AbortController(), {signal} = controller;
  const authEpoch = store.authEpoch;
  const active = () => !signal.aborted && authEpoch === store.authEpoch;
  const transient = (error) => !error.status || error.status === 408 || error.status === 503 || error.status === 504;
  const post = (path, body) => setupPost(path, body, signal);
  const attach = (id) => post("codex/upload", id ? {...archive, actionId:id} : archive);
  const retryPost = async (request) => {
    for (let attempt = 0; ; attempt++) {
      try { return await request(); }
      catch (error) {
        if (!active() || !transient(error) || attempt === 2) throw error;
        await new Promise(resolve => setTimeout(resolve, (attempt + 1) * 500));
        if (!active()) throw error;
      }
    }
  };
  const update = (progress) => {
    store.setup.installer = progress;
    renderRecovery();
  };
  formErrors.delete("install-result");
  renderRecovery();
  try {
    let progress = await attach(installer?.phase === "uploading" ? installer.actionId : 0);
    if (!active()) return;
    const id = progress.actionId;
    let retries = 0;
    update(progress);
    while (progress.received < file.size && active()) {
      const offset = progress.received;
      const bytes = await file.slice(offset, offset + 65536).arrayBuffer();
      if (!active()) return;
      try {
        progress = await api("/api/settings/codex/" + id + "/" + offset, {
          method:"POST",headers:{"Content-Type":"application/octet-stream","X-GW-Setup":"1"},body:bytes,signal
        });
      } catch (error) {
        if (!active() || (!transient(error) && error.status !== 409) || retries++ === 2) throw error;
        // The gateway may have committed the block before its response was lost.
        progress = await retryPost(() => attach(id));
      }
      if (!active()) return;
      if (progress.received > offset) retries = 0;
      update(progress);
    }
    if (!active()) return;
    const result = await retryPost(() => post("codex/finish", {actionId:id}));
    if (!active()) return;
    update(result);
    setValue("install-file", "");
  } catch (error) {
    if (active()) {
      formErrors.add("install-result");
      installResult(transient(error) ? "上传连接中断，连接恢复后可继续上传。" : error.message);
    }
  } finally {
    if (uploadController === controller) uploadController = null;
    renderRecovery();
    await loadSetup();
  }
};

store.renderSetupLocale = () => { if (elms.settingsDialog.open) renderSetup(); };
return loadSetup;
}
