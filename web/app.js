/* GW-AGENT: event driven UI. A running turn owns its view, independent of navigation. */
"use strict";
const $ = (s) => document.querySelector(s);
const all = (s, root = document) => [...root.querySelectorAll(s)];
function el(tag, cls, text) {
  const node = document.createElement(tag);
  if (cls) node.className = cls;
  if (typeof text === "function") uiText(node, text);
  else if (text !== undefined) node.textContent = text;
  return node;
}
function icon(name) {
  const node = document.createElementNS("http://www.w3.org/2000/svg", "svg");
  node.setAttribute("viewBox", name === "plugins" ? "0 0 20 20" : "0 0 24 24");
  node.setAttribute("aria-hidden", "true");
  const use = document.createElementNS(node.namespaceURI, "use");
  use.setAttribute("href", "#icon-" + name);
  node.append(use);
  return node;
}
function storage(area, key, value) {
  try {
    if (value === undefined) return window[area].getItem(key);
    if (value === null) window[area].removeItem(key);
    else window[area].setItem(key, value);
  } catch (_) {
    /* Storage may be denied. Keep this session usable in memory. */
  }
  return null;
}
/* UI localization never reads or rewrites conversation content. English is an
 * optional embedded module; Chinese needs no dictionary request or parser. */
const language = { choice: "auto", locale: "zh-CN", words: null, pending: null, revision: 0 };
const uiBindings = new WeakMap(), staticLabels = [];
function tr(source) {
  if (typeof source !== "string" || !language.words) return source;
  return language.locale === "en" && Object.hasOwn(language.words, source) ? language.words[source] : source;
}
const uiLocale = () => language.locale;
function uiValue(value) { return typeof value === "function" ? value() : tr(value); }
function bindUI(node, property, render) {
  let bindings = uiBindings.get(node);
  if (!bindings) { bindings = new Map(); uiBindings.set(node, bindings); node.dataset.ui = ""; }
  bindings.set(property, render);
  const value = uiValue(render);
  if (property === "textContent") { if (node.textContent !== value) node.textContent = value; }
  else if (node.getAttribute(property) !== value) node.setAttribute(property, value);
}
const uiText = (node, render) => bindUI(node, "textContent", render);
const uiAttr = (node, property, render) => bindUI(node, property, render);
let filePickerSequence = 0;
function filePicker(control, title) {
  // Keep the File object and validation in the native input; render only its UI.
  const node = el("div", "file-field"), picker = el("div", "file-picker");
  const choose = el("button", "file-picker-button", () => tr("选择文件")), name = el("span", "file-picker-name");
  choose.type = "button"; name.id = "file-picker-name-"+(++filePickerSequence);
  choose.setAttribute("aria-describedby", name.id); name.setAttribute("role", "status");
  uiAttr(choose, "aria-label", () => tr("选择文件")+" · "+tr(title));
  control.hidden = true; control.tabIndex = -1; uiAttr(control, "aria-label", title);
  let invalid = false;
  const renderName = () => invalid ? tr("请先选择文件") : control.files?.[0]?.name || tr("未选择文件");
  function update() {
    choose.disabled = control.disabled;
    picker.classList.toggle("file-picker-invalid", invalid);
    choose.setAttribute("aria-invalid", String(invalid)); uiText(name, renderName);
  }
  choose.onclick = () => {if (!control.disabled) control.click();};
  control.addEventListener("change", () => {invalid = false; update();});
  control.addEventListener("invalid", event => {
    event.preventDefault(); invalid = true; update(); choose.focus();
  });
  control.form?.addEventListener("reset", () => {invalid = false; queueMicrotask(update);});
  const caption = el("span", "file-field-label", () => tr(title));
  picker.append(control, choose, name); node.append(caption, picker); update();
  return {node, update};
}
function captureStaticLabels(root) {
  // Call only on freshly created, trusted application markup, before data render.
  const walker = document.createTreeWalker(root, NodeFilter.SHOW_ELEMENT | NodeFilter.SHOW_TEXT, {
    acceptNode(node) {
      if (node.nodeType === 1 && (node.matches("script,style,svg,pre,code") || node.getAttribute("translate") === "no"))
        return NodeFilter.FILTER_REJECT;
      if (node.nodeType === 3 && node.parentElement?.tagName === "TEXTAREA") return NodeFilter.FILTER_REJECT;
      return NodeFilter.FILTER_ACCEPT;
    },
  });
  for (let node = walker.nextNode(); node; node = walker.nextNode()) {
    if (node.nodeType === 3 && /[\u3400-\u9fff]/u.test(node.nodeValue)) {
      const source = node.nodeValue, label = source.trim();
      staticLabels.push({node, property:"nodeValue", source, label});
    } else if (node.nodeType === 1) for (const property of ["title", "aria-label", "placeholder"]) {
      const source = node.getAttribute(property);
      if (source && /[\u3400-\u9fff]/u.test(source)) staticLabels.push({node, property, source, label:source});
    }
  }
  renderStaticLabels();
}
function renderStaticLabels() {
  for (const {node, property, source, label} of staticLabels) {
    if (!node.isConnected) continue;
    const value = source.replace(label, () => tr(label));
    if (property === "nodeValue") { if (node.nodeValue !== value) node.nodeValue = value; }
    else if (node.getAttribute(property) !== value) node.setAttribute(property, value);
  }
}
function renderBoundLabels(root) {
  for (const node of root.querySelectorAll("[data-ui]"))
    for (const [property, render] of uiBindings.get(node) || []) bindUI(node, property, render);
}
function preferredLanguage(choice) {
  if (choice === "zh-CN" || choice === "en") return choice;
  const preferred = (navigator.languages || [navigator.language]).find(code => /^(zh|en)(-|$)/i.test(code));
  return /^zh/i.test(preferred || "") ? "zh-CN" : "en";
}
async function setLanguage(choice, persist = false) {
  choice = ["auto", "zh-CN", "en"].includes(choice) ? choice : "auto";
  const locale = preferredLanguage(choice), revision = ++language.revision, select = $("#language-choice");
  const focused = document.activeElement === select;
  select.disabled = true;
  try {
    if (locale === "en" && !language.words) {
      if (!language.pending) language.pending = import("/language.en.js?v=0.3.10-20261222")
        .then(module => {
          language.words = module.default;
        }).catch(error => { language.pending = null; throw error; });
      await language.pending;
    }
    if (revision !== language.revision) return;
    language.choice = choice; language.locale = locale;
    document.documentElement.lang = locale;
    select.value = choice;
    if (persist) storage("localStorage", "gw-language", choice === "auto" ? null : choice);
    renderStaticLabels(); renderBoundLabels(document);
    for (const view of store.views.values()) if (!view.node.isConnected) {
      renderBoundLabels(view.node); renderBoundLabels(view.filesNode); renderBoundLabels(view.pluginNode); renderBoundLabels(view.cardsNode);
    }
    store.networkSignature = "";
    if (store.deviceStatus) applyTelemetry(store.deviceStatus);
    syncSettings(); syncInput(); renderThreads(); renderAttachments(); updateBanner();
    store.renderSetupLocale?.();
    store.renderPluginsLocale?.();
    store.renderLibraryLocale?.();
    store.renderAppsLocale?.();
    store.renderHistoryLocale?.();
    store.renderCardsLocale?.();
    uiText($("#language-result"), persist && choice !== "auto" && storage("localStorage", "gw-language") !== choice
      ? () => tr("浏览器无法保存偏好，仅在当前页面生效。") : "");
  } catch (_) {
    if (revision !== language.revision) return;
    select.value = language.choice;
    uiText($("#language-result"), () => tr("语言加载失败，请检查设备连接后重试。"));
  } finally {
    if (revision === language.revision) {
      select.disabled = false;
      if (focused && (document.activeElement === document.body || document.activeElement === select)) select.focus({preventScroll:true});
    }
  }
}
captureStaticLabels(document.body);
let accessTokenPending = false;
const store = {
  token:
    storage("localStorage", "gw_token") ||
    storage("sessionStorage", "gw_token") ||
    "",
  authRequired: false,
  themeChoice: storage("localStorage", "gw-theme") || "system",
  sendChoice: storage("localStorage", "gw-send-key") === "ctrl-enter" ? "ctrl-enter" : "enter",
  deviceStatus: null,
  interfaceSignature: "",
  setup: null,
  setupLoading: false,
  setupTimer: null,
  modelDirty: false,
  modelSaving: false,
  networkAttemptUntil: 0,
  networkSignature: "",
  authEpoch: 0,
  connState: "init",
  transport: false,
  transportError: false,
  initDelayed: false,
  initTimer: null,
  notices: new Map(),
  threads: [],
  curThreadId: null,
  views: new Map(),
  deletedPluginTasks: new Set(),
  draft: new Map(),
  files: new Map(),
  resources: new Map(),
  uploadLimits: null,
  turn: null,
  sending: false,
  stopping: false,
  es: null,
  reconnectTimer: null,
  backoff: 2000,
  connRevision: 0,
  approvals: new Map(),
  follow: true,
  scrollFrame: null,
  lastScrollTop: 0,
  listRevision: 0,
  nextThreadCursor: null,
  deleting: null,
};
const elms = Object.fromEntries(
  [
    "app",
    "main",
    "sidebar",
    "sidebar-scrim",
    "conv",
    "thread-content",
    "empty",
    "thread-title",
    "input",
    "composer",
    "composer-wrap",
    "composer-note",
    "input-hint",
    "btn-view-approval",
    "btn-send",
    "btn-stop",
    "btn-scroll",
    "banner",
    "banner-text",
    "tb-conn",
    "chip-4g",
    "chip-ip",
    "thread-list",
    "token-gate",
    "token-input",
    "token-err",
    "btn-token",
    "token-keep",
    "settings-dialog",
    "search-dialog",
    "search-modal-input",
    "search-results",
  ].map((id) => [
    id.replace(/-([a-z0-9])/g, (_, c) => c.toUpperCase()),
    $("#" + id),
  ]),
);

/* Authentication and transport. Responses from an old login cannot re-enter the UI. */
let eventTicketRequest = null;
function disconnect() {
  clearTimeout(store.reconnectTimer);
  store.reconnectTimer = null;
  eventTicketRequest?.abort();
  eventTicketRequest = null;
  if (store.es) {
    store.es.close();
    store.reconciling = true;
    invalidateCachedHistory();
  }
  store.es = null;
  store.transport = false;
}
function showGate() {
  store.resetLibrary?.();
  store.resetApps?.();
  store.resetHistory?.();
  store.resetCards?.();
  closeAttachMenu();
  disconnect();
  store.authRequired = true;
  for (const entry of [...store.files.values()].flat()) if (entry.state === "uploading") {
    entry.ctl?.abort(); entry.state = "error"; entry.error = tr("请登录后重试");
  }
  store.stopDictation?.();
  for (const dialog of [elms.settingsDialog, elms.searchDialog, $("#image-dialog"), $("#thread-dialog"), $("#speech-dialog")].filter(Boolean))
    if (dialog.open) dialog.close();
  closeSidebarMobile();
  if (!elms.tokenGate.open) {
    elms.tokenErr.hidden = true;
    uiText($("#token-description"), () => (store.turn
      ? tr("登录已失效，回复和审批暂时无法更新，任务可能仍在运行。请重新输入口令以查看结果。")
      : tr("网关已开启登录保护。请输入访问口令以继续。")));
    elms.tokenGate.showModal();
  }
  syncInput();
  updateBanner();
  renderAttachments();
}
async function api(path, opts = {}) {
  const epoch = store.authEpoch,
    ctl = new AbortController();
  const timer = setTimeout(() => ctl.abort(), opts.timeoutMs || (opts.responseType === "blob" ? 60000 : 20000));
  const cancel = () => ctl.abort();
  opts.signal?.addEventListener("abort", cancel, { once: true });
  if (opts.signal?.aborted) ctl.abort();
  try {
    const headers = { ...opts.headers };
    if (store.token) headers["X-GW-Token"] = store.token;
    const res = await fetch(path, { ...opts, headers, signal: ctl.signal });
    const body = res.ok && opts.responseType === "blob"
      ? await res.blob()
      : await res.json().catch(() => null);
    if (epoch !== store.authEpoch) throw new Error("登录状态已变更");
    if (res.status === 401) {
      showGate();
      throw new Error("请重新输入访问口令");
    }
    if (!res.ok) {
      const error = new Error(body?.error || "HTTP " + res.status);
      error.status = res.status; error.code = body?.code; error.detail = body;
      throw error;
    }
    if (!body) throw new Error("网关响应格式异常");
    return body;
  } catch (error) {
    if (error.name === "AbortError")
      throw new Error("请求超时，请检查网关连接");
    throw error;
  } finally {
    clearTimeout(timer);
    opts.signal?.removeEventListener("abort", cancel);
  }
}
const post = (path, body = {}) =>
  api(path, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });
function setConnState(state) {
  const previous = store.connState;
  store.connState = ["ready", "turn_running", "init", "dead"].includes(state)
    ? state
    : "dead";
  elms.tbConn.dataset.state = store.connState;
  uiText(elms.tbConn, () => ({
    ready: tr("就绪"),
    turn_running: tr("运行中"),
    init: tr("连接中"),
    dead: tr("未连接"),
  }[store.connState]));
  if (store.connState === "init") {
    if (previous !== "init") store.initDelayed = true;
    if (!store.initTimer)
      store.initTimer = setTimeout(() => {
        store.initTimer = null;
        store.initDelayed = true;
        updateBanner();
      }, 5000);
  } else {
    clearTimeout(store.initTimer);
    store.initTimer = null;
    store.initDelayed = false;
  }
  updateBanner();
  syncInput();
  syncSettings();
}
function updateBanner() {
  const pending = [...store.approvals.values()].find(
    (entry) => entry.threadId !== store.curThreadId,
  );
  let title = "",
    message = "",
    action = "retry";
  if (!store.transport && store.transportError) {
    title = tr("与网关的实时连接已断开");
    message = store.turn
      ? tr("回复和审批暂时无法更新，任务可能仍在运行，也暂时无法停止。正在自动重连，请勿重复发送；持续失败时请检查到网关的网络。")
      : tr("暂时无法发送消息。输入内容会保留，正在自动重连；持续失败时请检查到网关的网络。");
  } else if (
    store.connState === "dead" ||
    (store.connState === "init" && store.initDelayed)
  ) {
    title = tr("Codex 服务暂不可用");
    message =
      tr("暂时无法开始新任务，输入内容会保留。可在本地设置中检查网络、配置模型或重新连接 Codex。");
    action = "details";
  } else if (pending) {
    title = tr("另一个会话有操作等待审批");
    message =
      tr("该操作正在等待你的决定。请查看对应会话，允许或拒绝后任务才能继续。");
    action = "approval";
  } else if (store.deviceStatus?.model && !store.deviceStatus.model.configured) {
    title = tr("先配置模型");
    message = tr("打开本地设置，填写模型地址和 API 密钥 后即可开始使用。");
    action = "details";
  } else if (!store.notices.has(store.curThreadId)) {
    const other = [...store.notices].find(
      ([id]) => id && id !== store.curThreadId,
    );
    if (other) {
      title = tr("另一个会话的任务需要查看");
      message = other[1].title + tr("，请查看对应会话了解影响和处理方式。");
      action = "notice";
      $("#btn-reconnect").dataset.threadId = other[0];
    }
  }
  elms.banner.hidden = !title || elms.tokenGate.open;
  $("#banner-title").textContent = title;
  elms.bannerText.textContent = message;
  const button = $("#btn-reconnect");
  button.dataset.action = action;
  uiText(button, () => ({
    retry: tr("重试连接"),
    details: tr("打开设置"),
    approval: tr("查看会话"),
    notice: tr("查看会话"),
  }[action]));
  const notice = store.notices.get(store.curThreadId);
  $("#task-notice").hidden = !notice || elms.tokenGate.open;
  $("#task-notice-title").textContent = notice?.title || "";
  $("#task-notice-text").textContent = notice?.message || "";
}
function taskNotice(threadId, title, message, temporary = false) {
  store.notices.set(threadId, { get title() { return uiValue(title); }, get message() { return uiValue(message); }, temporary });
  if (store.notices.size > 20)
    store.notices.delete(store.notices.keys().next().value);
  updateBanner();
}
async function refreshTelemetry() {
  const revision = store.connRevision;
  try {
    const data = await api("/api/status");
    store.authRequired = !!data.auth;
    if (revision === store.connRevision) {
      if (
        data.conn?.state === "turn_running" &&
        data.conn.threadId &&
        !store.turn
      )
        startTurn(data.conn.threadId, data.conn.turnId);
      setConnState(data.conn?.state || "dead");
    }
    applyTelemetry(data);
    return true;
  } catch (_) {
    if (!elms.tokenGate.open) store.transportError = true;
    updateBanner();
    return false;
  }
}
function applyTelemetry(data) {
  if (!data || typeof data !== "object") return;
  store.deviceStatus = { ...(store.deviceStatus || {}), ...data };
  if (store.setup) {
    if (data.codex) store.setup.codex = data.codex;
    if (data.model) {
      if (store.applyModelSnapshot) store.applyModelSnapshot(data.model);
      else if (Number.isSafeInteger(data.model.revision)) store.setup.model = data.model;
    }
  }
  if (data.uploads && Number.isInteger(data.uploads.maxFileBytes)) {
    store.uploadLimits = {
      maxFileBytes: Math.min(10 * 1024 * 1024, data.uploads.maxFileBytes),
      maxTotalBytes: Math.min(20 * 1024 * 1024, data.uploads.maxTotalBytes || 0),
      maxFiles: Math.min(5, data.uploads.maxFiles || 0),
      chunkBytes: Math.min(48 * 1024, data.uploads.chunkBytes || 0),
      imageInput: data.uploads.imageInput !== false,
    };
    renderAttachments();
    pumpUploads();
  }
  const modem = data.modem || {},
    sim = String(modem.sim || "").toLowerCase();
  const simOK = ["ready", "ok"].includes(sim);
  uiText(elms.chip4g, () => (!modem.available
    ? tr("4G 不可用")
    : !simOK
      ? "4G · SIM " + (modem.sim || tr("未知"))
      : "4G " + (modem.operator || tr("未知运营商"))));
  const net = data.net || {},
    ifs = Array.isArray(net.ifs)
      ? net.ifs
      : Array.isArray(net.ifaces)
        ? net.ifaces
        : [];
  const address = (item) =>
    (item && (item.ip || (Array.isArray(item.addrs) && item.addrs[0]))) || "";
  const lan =
    ifs.find((i) => i?.name === "br0" && address(i)) ||
    ifs.find((i) => i?.name === "eth0" && address(i)) ||
    ifs.find((i) => i?.name !== "lo" && address(i));
  uiText(elms.chipIp, () => (lan
    ? lan.name + " " + address(lan)
    : tr("暂无 LAN 地址")));
  syncSettings();
  updateBanner();
}

/* Attachment drafts belong to conversations. Chunk requests are bounded and cancellable. */
let activeUploads = 0;
const media = new Map();
const fileSize = (bytes) => bytes >= 1024 * 1024
  ? (bytes / (1024 * 1024)).toFixed(1).replace(/\.0$/, "") + " MB"
  : Math.max(1, Math.ceil(bytes / 1024)) + " KB";
const currentFiles = () => store.files.get(store.curThreadId) || [];
/* Device history references (docs/91 §10.2): typed, never file attachments. */
const currentResources = () => store.resources.get(store.curThreadId) || [];
const resourceCards = new WeakMap();
function historySpan(ref) {
  if (!Number.isFinite(ref?.fromMs) || !Number.isFinite(ref?.toMs) || ref.toMs <= ref.fromMs) return "";
  const format = new Intl.DateTimeFormat(uiLocale() === "en" ? "en" : "zh-CN", {month:"short", day:"numeric", hour:"2-digit", minute:"2-digit", hourCycle:"h23"});
  return format.format(ref.fromMs) + " – " + format.format(ref.toMs);
}
const resourceText = ref => ref.kind === "app" ? [ref.dir || "", Number.isFinite(ref.savedVersion) ? tr("已存版本 ") + ref.savedVersion : ""].filter(Boolean).join(" · ")
  : ref.kind === "plugin" ? [tr("插件定义"),ref.version,ref.id].filter(Boolean).join(" · ")
  : ref.kind === "device" ? [ref.plugin !== ref.name ? ref.plugin : "", Number.isInteger(ref.pointCount) ? ref.pointCount + tr(" 个点位") : ""].filter(Boolean).join(" · ")
  : (Array.isArray(ref.seriesIds) ? ref.seriesIds.length : 0) + tr(" 个点位") + (historySpan(ref) ? " · " + historySpan(ref) : "");
const resourceIcon = ref => ref.kind === "app" ? "apps" : ["plugin","device"].includes(ref.kind) ? "plugins" : "history";
const resourceName = ref => ref.name || tr(ref.kind === "app" ? "应用" : ["plugin","device"].includes(ref.kind) ? "插件" : "历史数据");
/* Gateway apps join the same references (docs/95 §7): at most 2 per message, 4 references in all. */
function openAppReference(ref, trigger = null, linkHash = "") {
  const threadId = store.curThreadId;
  const epoch = store.authEpoch;
  const current = () => epoch === store.authEpoch && threadId === store.curThreadId && (!linkHash || location.hash === linkHash);
  void (async () => {
    const apps = await loadApps();
    if (!current()) return;
    await apps.show(ref.id, {from:trigger && threadId ? {threadId, trigger} : null, linkHash});
  })().catch(error => {
    if (current())
      navigationFailure("应用页加载失败", error);
  });
}
function openHistoryReference(ref) {
  void historyTask(pages => pages.navigate({kind:"detail", id:ref.datasetId, series:(ref.seriesIds || []).slice(0, 8), from:ref.fromMs, to:ref.toMs, view:"split"}, true));
}
/* Plugin devices join the same references (composer "+" -> 插件); together at most 4 per message. */
function openDeviceReference(ref) {
  void (async () => {store.closeLibrary?.(); store.closeHistory?.(); await (await loadPlugins())(); if(ref.kind==="plugin")await store.showPluginPackage?.(ref.id);else await store.showPluginInstance?.(ref.instanceId);})()
    .catch(error => navigationFailure("插件加载失败", error));
}
function addHistoryReference(ref, leave = false, draft = "") {
  const list = currentResources();
  const same = r => ["app","plugin"].includes(ref.kind) ? r.kind === ref.kind && r.id === ref.id
    : ref.kind === "device" ? r.kind === "device" && r.instanceId === ref.instanceId
    : r.kind === "history" && r.datasetId === ref.datasetId && r.fromMs === ref.fromMs && r.toMs === ref.toMs && String(r.seriesIds) === String(ref.seriesIds);
  if (list.length >= 4 && !list.some(same)) return tr("每条消息最多附 4 份历史数据或插件。");
  if (ref.kind === "app" && !list.some(same) && list.filter(r => r.kind === "app").length >= 2) return tr("每条消息最多附 2 个应用。");
  if (!list.some(same)) store.resources.set(store.curThreadId, [...list, ref]);
  if (draft) {
    elms.input.value = [elms.input.value, draft].filter(Boolean).join("\n");
    elms.input.dispatchEvent(new Event("input", {bubbles:true}));
  }
  if (leave) {store.closeHistory?.(); store.closePlugins?.(); store.closeApps?.();}
  renderAttachments();
  if (!elms.input.disabled) elms.input.focus();
  if (leave) toast(() => tr("已添加到对话，可继续输入问题后发送。"));
  return "";
}
function resourceCard(ref) {
  let card = resourceCards.get(ref);
  if (!card) {
    card = el("div", "attachment-draft file-card history-ref");
    const detail = el("div", "attachment-detail file-card-info"), name = el("span", "attachment-name file-card-name", resourceName(ref));
    name.title = ref.name || ""; detail.append(name, el("span", "attachment-state file-card-state", () => resourceText(ref)));
    const remove = el("button", "icon-btn attachment-remove file-card-remove"); remove.append(icon("close"));
    uiAttr(remove, "aria-label", () => tr("移除 ") + resourceName(ref));
    remove.onclick = () => {
      const rest = currentResources().filter(r => r !== ref);
      if (rest.length) store.resources.set(store.curThreadId, rest); else store.resources.delete(store.curThreadId);
      renderAttachments();
    };
    card.append(icon(resourceIcon(ref)), detail, remove); resourceCards.set(ref, card);
  }
  card.lastChild.disabled = store.sending;
  return card;
}
const validFileId = (id) => typeof id === "string" && /^[0-9a-f]{32}$/.test(id);
const appCreationFileOwner = Symbol("app creation draft");
const uploadRequestId = () => Array.from(crypto.getRandomValues(new Uint8Array(16)), byte => byte.toString(16).padStart(2,"0")).join("");
function removeRemoteFile(id) {
  if (validFileId(id)) post("/api/uploads/" + id + "/delete").catch(() => {});
}
function releaseDraftFile(entry, remove = false) {
  entry.removed = true;
  entry.ctl?.abort();
  if (entry.preview) URL.revokeObjectURL(entry.preview);
  entry.preview = null;
  if (remove && !entry.fromLibrary) removeRemoteFile(entry.id);
}
function queueDraftFiles(selected, owner) {
  const limits = store.uploadLimits, files = store.files.get(owner) || [];
  const errors = [];
  for (const file of selected) {
    const size = file.size;
    const allFiles = [...store.files.values()].flat();
    let error = "";
    if (!size) error = tr("空文件无法添加");
    else if (size > limits.maxFileBytes) error = tr("每个附件不能超过 ") + fileSize(limits.maxFileBytes);
    else if (new TextEncoder().encode(file.name).length >= 256 || /[\x00-\x1f\x7f/\\]/.test(file.name)) error = tr("文件名过长或包含不支持的字符");
    else if (file.type.startsWith("image/") && !["image/png", "image/jpeg", "image/gif", "image/webp"].includes(file.type)) error = tr("图片请使用 PNG、JPEG、GIF 或 WebP");
    else if (files.length >= limits.maxFiles) error = tr("每条消息最多添加 ") + limits.maxFiles + tr(" 个附件");
    else if (files.reduce((sum, f) => sum + f.size, 0) + size > limits.maxTotalBytes) error = tr("本条消息的附件合计不能超过 ") + fileSize(limits.maxTotalBytes);
    else if (allFiles.reduce((sum, f) => sum + f.size, 0) + size > 50 * 1024 * 1024 || allFiles.length >= 20) error = tr("未发送的附件过多，请先发送或移除其他会话的附件");
    if (error) { errors.push(file.name + "：" + error); continue; }
    const image = /^image\/(png|jpeg|gif|webp)$/.test(file.type);
    files.push({ file, name: file.name, size, mime: file.type, image,
      preview: image ? URL.createObjectURL(file) : null, state: "queued", progress: 0 });
    store.files.set(owner, files);
  }
  return errors;
}
function addFiles(selected) {
  if ($("#btn-attach").disabled || !store.uploadLimits) return;
  const errors = queueDraftFiles(selected, store.curThreadId);
  if (errors.length) taskNotice(store.curThreadId, () => (tr("部分附件未能添加")), () => (errors.join("；")));
  renderAttachments();
  pumpUploads();
}
function renderAttachments() {
  const root = $("#attachments"), files = currentFiles(), resources = currentResources();
  let layoutChanged = root.hidden !== !(files.length + resources.length);
  const cards = [];
  for (const entry of files) {
    if (!entry.card) {
      const card = el("div", "attachment-draft file-card"), detail = el("div", "attachment-detail file-card-info");
      const name = el("span", "attachment-name file-card-name", entry.name);
      name.title = entry.name;
      entry.statusNode = el("span", "attachment-state file-card-state");
      detail.append(name, entry.statusNode); card.append(icon("file"), detail);
      entry.card = card;
      entry.retryNode = el("button", "text-btn attachment-retry", () => (tr("重试")));
      uiAttr(entry.retryNode, "aria-label", () => (tr("重新上传 ") + entry.name));
      entry.retryNode.onclick = () => { entry.state = "queued"; entry.error = ""; renderAttachments(); pumpUploads(); };
      entry.removeNode = el("button", "icon-btn attachment-remove file-card-remove");
      entry.removeNode.append(icon("close")); uiAttr(entry.removeNode, "aria-label", () => (tr("移除 ") + entry.name));
      entry.removeNode.onclick = () => {
        const remaining = currentFiles().filter((f) => f !== entry);
        if (remaining.length) store.files.set(store.curThreadId, remaining);
        else store.files.delete(store.curThreadId);
        releaseDraftFile(entry, true); renderAttachments();
      };
      card.append(entry.retryNode, entry.removeNode);
    }
    if (entry.preview && !entry.card.querySelector(".attachment-thumb")) {
      const img = el("img", "attachment-thumb");
      img.src = entry.preview; img.alt = ""; img.decoding = "async";
      entry.card.firstChild.replaceWith(img); layoutChanged = true;
    }
    entry.retryNode.hidden = entry.state !== "error";
    entry.retryNode.disabled = entry.removeNode.disabled = store.sending;
    cards.push(entry.card); updateUploadProgress(entry);
  }
  for (const ref of resources) cards.push(resourceCard(ref));
  if (root.children.length !== cards.length || cards.some((node, i) => root.children[i] !== node)) {
    root.replaceChildren(...cards); layoutChanged = true;
  }
  root.hidden = !(files.length + resources.length);
  const note = $("#attachment-note");
  const hideNote = store.uploadLimits?.imageInput !== false || !files.some((f) => f.image);
  layoutChanged ||= note.hidden !== hideNote;
  note.hidden = hideNote;
  uiText(note, () => tr("网关已关闭图片输入，图片将作为普通附件发送。"));
  if (layoutChanged) autosize();
  else syncInput();
}
function updateUploadProgress(entry) {
  if (!entry.statusNode) return;
  uiText(entry.statusNode, () => (entry.state === "ready" ? fileSize(entry.size)
    : entry.state === "error" ? tr("上传失败：") + entry.error
    : entry.state === "queued" ? tr("等待上传…") : tr("上传中 ") + entry.progress + "%"));
  entry.card.classList.toggle("upload-error", entry.state === "error");
}
function pumpUploads() {
  if (!store.uploadLimits?.chunkBytes || elms.tokenGate.open) return;
  for (const entry of [...store.files.values()].flat()) {
    if (activeUploads >= 2) break;
    if (entry.state !== "queued" || entry.removed) continue;
    entry.state = "uploading"; activeUploads++;
    uploadFile(entry).finally(() => { activeUploads--; pumpUploads(); });
  }
  syncInput();
}
async function uploadFile(entry) {
  const epoch = store.authEpoch, ctl = new AbortController();
  entry.ctl = ctl; entry.progress = 0; updateUploadProgress(entry);
  const send = (path, body) => api(path, { method: "POST", signal: ctl.signal,
    headers: { "Content-Type": "application/json" }, body: JSON.stringify(body || {}) });
  try {
    if (entry.id) { removeRemoteFile(entry.id); entry.id = null; entry.requestId = null; }
    entry.requestId ||= uploadRequestId();
    const result = await send("/api/uploads", {name:entry.name, size:entry.size, mime:entry.mime, requestId:entry.requestId});
    if (!validFileId(result.id)) throw new Error("上传响应无效");
    entry.id = result.id;
    if (entry.removed) { removeRemoteFile(entry.id); return; }
    const path = "/api/uploads/" + entry.id;
    for (let offset = 0; offset < entry.size;) {
      const chunk = entry.file.slice(offset, offset + store.uploadLimits.chunkBytes);
      const result = await api(path + "/" + offset, { method: "POST", signal: ctl.signal,
        headers: { "Content-Type": "application/octet-stream" }, body: chunk });
      offset += chunk.size;
      if (result.offset !== offset) throw new Error("上传进度不一致，请重试");
      entry.progress = Math.floor(100 * offset / entry.size); updateUploadProgress(entry);
    }
    let uploaded;
    try { uploaded = await send(path + "/complete"); }
    catch (error) {
      if (ctl.signal.aborted) throw error;
      // A completion acknowledgement can be lost after the file was safely stored.
      uploaded = await api(path, { signal: ctl.signal }).catch(() => { throw error; });
    }
    if (uploaded.id !== entry.id || uploaded.size !== entry.size) throw new Error("附件校验失败，请重试");
    Object.assign(entry, { image: uploaded.image === true, mime: uploaded.mime, state: "ready" });
    if (entry.image && !entry.preview && !entry.removed) entry.preview = URL.createObjectURL(entry.file);
  } catch (error) {
    if (epoch !== store.authEpoch || entry.removed) return;
    entry.state = "error"; entry.error = tr(error.message);
  } finally {
    entry.ctl = null;
    if (!entry.removed && epoch === store.authEpoch) renderAttachments();
  }
}
function cleanupMedia(root) {
  for (const [node, item] of media) if (root.contains(node)) {
    item.ctl.abort(); if (item.url) URL.revokeObjectURL(item.url);
    mediaObserver?.unobserve(node); media.delete(node);
  }
}
async function loadMedia(node) {
  const item = media.get(node);
  if (!item || item.loading || item.url) return;
  item.loading = true;
  try {
    const blob = await api("/api/uploads/" + item.file.id + "/content", { responseType: "blob", signal: item.ctl.signal });
    if (!media.has(node)) return;
    item.url = URL.createObjectURL(blob);
    item.bytes = blob.size;
    node.querySelector("img").src = item.url;
    node.classList.add("image-loaded");
    let cachedBytes = [...media.values()].reduce((sum, m) => sum + (m.url ? m.bytes : 0), 0);
    for (const [older, cached] of media) {
      if (cachedBytes <= 40 * 1024 * 1024) break;
      if (!cached.url || older === node || ($("#image-dialog").open && $("#image-preview").src === cached.url)) continue;
      URL.revokeObjectURL(cached.url); cached.url = null; cachedBytes -= cached.bytes;
      older.querySelector("img").removeAttribute("src"); older.classList.remove("image-loaded");
    }
  } catch (_) { node.classList.add("image-unavailable"); }
  finally { item.loading = false; }
}
const mediaObserver = typeof IntersectionObserver === "function" ? new IntersectionObserver((entries) => {
  for (const { target, isIntersecting } of entries) if (isIntersecting) {
    mediaObserver.unobserve(target); loadMedia(target);
  }
}, { root: elms.conv, rootMargin: "120px" }) : null;
function messageFiles(body, files, append = false) {
  if (!Array.isArray(files)) return;
  const list = (append && body.querySelector(".message-files")) || el("div", "message-files");
  for (const file of files.slice(0, 5)) {
    if (!validFileId(file?.id)) continue;
    const button = el("button", "message-file" + (file.image && !file.unavailable ? " image-file" : ""));
    button.append(icon(file.image ? "image" : "file"));
    const info = el("span", "attachment-detail");
    info.append(el("span", "attachment-name", file.name), el("span", "attachment-state", () => (file.unavailable ? tr("原件已删除或不可用") : file.image ? tr("查看图片 · ") + fileSize(file.size) : tr("下载 · ") + fileSize(file.size))));
    button.append(info); button.title = file.name;
    uiAttr(button, "aria-label", () => ((file.unavailable ? tr("资料不可用 ") : file.image ? tr("查看图片 ") : tr("下载附件 ")) + file.name));
    button.disabled = file.unavailable === true;
    if (file.image && !file.unavailable) {
      const img = el("img"); img.alt = file.name; button.prepend(img);
      img.addEventListener("load", () => { if (elms.conv.contains(button)) scrollBottom(); });
      media.set(button, { file, ctl: new AbortController() });
      if (mediaObserver) mediaObserver.observe(button); else loadMedia(button);
    }
    button.onclick = async () => {
      if (file.unavailable) return;
      button.disabled = true;
      try {
        if (file.image) {
          await loadMedia(button);
          const url = media.get(button)?.url;
          if (!url) throw new Error("图片暂不可用，请重新加载会话后重试");
          $("#image-name").textContent = file.name;
          $("#image-preview").src = url; $("#image-preview").alt = file.name;
          $("#image-dialog").showModal();
        } else {
          const blob = await api("/api/uploads/" + file.id + "/content", { responseType: "blob" });
          const url = URL.createObjectURL(blob), link = el("a");
          link.href = url; link.download = file.name; document.body.append(link); link.click(); link.remove();
          setTimeout(() => URL.revokeObjectURL(url), 1000);
        }
      } catch (error) { toast(() => (tr("附件打开失败：") + tr(error.message))); }
      finally { button.disabled = false; }
    };
    list.append(button);
  }
  if (list.childNodes.length && !list.parentNode) body.prepend(list);
}
/* Results are independent of Codex history availability and streaming Markdown.
 * Fetch once per view/reconnect; SSE adds only the new card, with a 64-file cap. */
function addGeneratedFile(view, file) {
  if (!validFileId(file?.id) || typeof file.name !== "string" || !file.name ||
      file.name.length > 255 || !Number.isSafeInteger(file.size) || file.size < 1 ||
      file.size > 10 * 1024 * 1024 || view.generated.has(file.id) || view.generated.size >= 64) return;
  view.generated.set(file.id, file);
  if (!view.filesBody) {
    const title = el("h3", "generated-title", () => tr("生成的文件"));
    view.filesBody = el("div"); view.filesNode.append(title, view.filesBody);
  }
  // Generated images are deliverables too: the card always downloads the file.
  messageFiles(view.filesBody, [{...file, image: false}], true);
  view.filesNode.hidden = false;
  if (store.curThreadId === view.id) scrollBottom();
}
async function loadGeneratedFiles(view, force = false) {
  if (view.filesController) { if (force) view.filesRefresh = true; return; }
  if (view.filesLoaded && !force) return;
  const ctl = new AbortController(), epoch = store.authEpoch;
  view.filesController = ctl;
  try {
    const data = await api("/api/threads/" + encodeURIComponent(view.id) + "/files", {signal: ctl.signal});
    if (ctl.signal.aborted || epoch !== store.authEpoch || store.views.get(view.id) !== view) return;
    if (data.threadId && data.threadId !== view.id) throw new Error("文件列表加载失败");
    for (const file of (Array.isArray(data.files) ? data.files : []).slice(0, 64)) addGeneratedFile(view, file);
    view.filesNode.querySelector(".files-error")?.remove();
    view.filesNode.hidden = !view.generated.size;
    view.filesLoaded = true;
  } catch (error) {
    if (ctl.signal.aborted || epoch !== store.authEpoch || store.views.get(view.id) !== view) return;
    view.filesNode.querySelector(".files-error")?.remove();
    const status = el("p", "history-status files-error", () => tr("文件列表加载失败") + " ");
    const retry = el("button", "text-btn", () => tr("重试"));
    retry.onclick = () => loadGeneratedFiles(view, true); status.append(retry);
    view.filesNode.append(status); view.filesNode.hidden = false;
  } finally {
    view.filesController = null;
    if (view.filesRefresh && !ctl.signal.aborted && epoch === store.authEpoch && store.views.get(view.id) === view) {
      view.filesRefresh = false; loadGeneratedFiles(view, true);
    }
  }
}
const messageSources = new WeakMap();
function messageActions(body, text, files) {
  if (!text || body.querySelector(":scope > .message-actions")) return;
  const row = el("div", "message-actions"), copy = el("button", "icon-btn copy-message");
  copy.append(icon("copy")); uiAttr(copy, "aria-label", () => (tr("复制消息"))); uiAttr(copy, "title", () => (tr("复制消息")));
  messageSources.set(body, {text, files}); row.append(copy);
  const user = body.classList.contains("msg-user"),
    reuse = el("button", "icon-btn reuse-message"), label = () => user ? tr("编辑后重新提问") : tr("重新提问");
  reuse.append(icon(user ? "new" : "retry")); uiAttr(reuse, "title", label); uiAttr(reuse, "aria-label", label);
  row.append(reuse); body.append(row);
}

/* Views are separate DOM trees. Keep at most eight, plus the active turn. */
function getView(id) {
  let view = store.views.get(id);
  if (!view) {
    view = {
      id,
      node: el("div", "thread-view"),
      filesNode: el("section", "thread-view generated-files"),
      pluginNode: el("section", "thread-view plugin-task-view"),
      cardsNode: el("section", "thread-view conversation-cards"),
      cards: [],
      cardsEpoch: 0,
      generated: new Map(),
      recordedModel: "",
      loaded: false,
      loading: false,
      revision: 0,
      scroll: 0,
      dirty: false,
    };
    view.filesNode.hidden = true;
    view.pluginNode.hidden = true;
    view.cardsNode.hidden = true;
    store.views.set(id, view);
  } else {
    store.views.delete(id); store.views.set(id, view);
  }
  if (store.turn?.threadId === id && !store.turn.view) {
    store.turn.view = view;
    view.dirty = true;
  }
  for (const [key] of store.views) {
    if (store.views.size <= 8) break;
    if (key !== id && key !== store.curThreadId && key !== store.turn?.threadId) {
      store.views.get(key).revision++;
      store.views.get(key).controller?.abort();
      store.views.get(key).filesController?.abort();
      cleanupMedia(store.views.get(key).node);
      store.views.delete(key);
    }
  }
  return view;
}
let threadRefreshTimer, threadRequest, threadRefreshAt = 0, threadRefreshAgain = false, threadPageCount = 0;
function queueThreadRefresh() {
  clearTimeout(threadRefreshTimer);
  threadRefreshTimer = setTimeout(() => refreshThreads(false, true), 250);
}
async function refreshThreads(more = false, force = false) {
  if (threadRequest) {
    if (force) threadRefreshAgain = true;
    return threadRequest;
  }
  if (more && !store.nextThreadCursor) return;
  if (!more && !force && Date.now() - threadRefreshAt < 1000) return;
  const revision = ++store.listRevision;
  threadRequest = (async () => { try {
    const rows = new Map(more ? store.threads.map(t => [t.id, t]) : []);
    let cursor = more ? store.nextThreadCursor : null;
    let pages = 0;
    const depth = more ? 1 : Math.max(1, threadPageCount);
    const seen = new Set();
    do {
      seen.add(cursor);
      const data = await api("/api/threads" + (cursor ? "?cursor=" + encodeURIComponent(cursor) : ""));
      if (revision !== store.listRevision) return;
      for (const t of Array.isArray(data.threads) ? data.threads : [])
        if (t && typeof t.id === "string") rows.set(t.id, t);
      cursor = data.nextCursor && !seen.has(data.nextCursor) ? data.nextCursor : null;
      pages++;
    } while (cursor && pages < depth);
    store.threads = [...rows.values()];
    store.nextThreadCursor = cursor;
    threadPageCount = more ? threadPageCount + pages : pages;
    threadRefreshAt = Date.now();
    renderThreads();
    if (elms.searchDialog.open) renderSearch();
    syncSettings();
  } catch (error) {
    if (revision !== store.listRevision) return;
    if (!store.threads.length)
      elms.threadList.replaceChildren(
        el("p", "t-empty", () => (tr("会话列表暂不可用，连接恢复后重试"))),
      );
    if (more) toast(() => (tr("加载更多会话失败：") + tr(error.message)));
  } finally { threadRequest = null;
    if (threadRefreshAgain) { threadRefreshAgain = false; queueThreadRefresh(); }
    const button = $("#btn-more-threads"); if (button) button.disabled = false;
  } })();
  return threadRequest;
}
function renderThreads() {
  const focused = elms.threadList.contains(document.activeElement) ? document.activeElement : null;
  const existing = new Map([...elms.threadList.children].map((node) => [node.dataset.threadId, node]));
  const buttons = [];
  for (const thread of store.threads) {
    let button = existing.get(thread.id);
    if (!button) {
      button = el("div", "t-row");
      button.dataset.threadId = thread.id;
      const open = el("button", "t-item"), more = el("button", "icon-btn thread-more");
      open.onclick = () => selectThread(thread.id);
      more.append(icon("more")); uiAttr(more, "title", () => (tr("会话操作"))); uiAttr(more, "aria-label", () => (tr("会话操作")));
      more.onclick = () => openThreadOptions(thread.id);
      button.append(open, more);
    }
    const open = button.querySelector(".t-item");
    const title = thread.title || tr("新会话");
    if (open.textContent !== title) open.textContent = title;
    if (open.title !== title) open.title = title;
    if (thread.id === store.curThreadId) open.setAttribute("aria-current", "page");
    else open.removeAttribute("aria-current");
    buttons.push(button);
  }
  if (store.nextThreadCursor) {
    const more = $("#btn-more-threads") || el("button", "text-btn", () => (tr("加载更多会话")));
    more.id = "btn-more-threads";
    more.onclick = () => { more.disabled = true; refreshThreads(true); };
    buttons.push(more);
  }
  if (!buttons.length) {
    const empty = elms.threadList.querySelector(".t-empty") || el("p", "t-empty");
    if (empty.textContent !== tr("暂无会话")) uiText(empty, () => (tr("暂无会话")));
    buttons.push(empty);
  }
  const changed = elms.threadList.children.length !== buttons.length
    || buttons.some((node, i) => elms.threadList.children[i] !== node);
  if (changed) elms.threadList.replaceChildren(...buttons);
  if (changed && focused?.isConnected) focused.focus({ preventScroll: true });
}
let threadDialogId = null;
function openThreadOptions(id) {
  threadDialogId = id;
  uiText($("#thread-dialog-name"), () => (store.threads.find(t => t.id === id)?.title || tr("当前会话")));
  uiText($("#thread-delete-result"), () => (store.turn || store.connState !== "ready" ? tr("请等待任务结束、服务就绪后删除。") : ""));
  $("#btn-thread-delete").disabled = !!store.deleting || !!store.turn || store.connState !== "ready";
  showDialog($("#thread-dialog"));
}
function forgetThread(id) {
  store.forgetAppCreation?.(id);
  store.forgetPluginThread?.(id);
  store.listRevision++;
  store.threads = store.threads.filter(t => t.id !== id);
  const view = store.views.get(id);
  if (view) { view.revision++; view.controller?.abort(); view.filesController?.abort(); cleanupMedia(view.node); }
  store.views.delete(id); store.notices.delete(id);
  if (store.curThreadId === id) selectThread(null);
  store.draft.delete(id);
  for (const file of store.files.get(id) || []) releaseDraftFile(file);
  store.files.delete(id);
  renderThreads(); if (elms.searchDialog.open) queueSearch();
}
$("#btn-thread-options").onclick = () => openThreadOptions(store.curThreadId);
$("#btn-thread-cancel").onclick = () => $("#thread-dialog").close();
$("#btn-thread-delete").onclick = async () => {
  const id = threadDialogId, epoch = store.authEpoch;
  if (!id || store.deleting || store.sending || store.turn || store.connState !== "ready") return;
  store.deleting = id; $("#btn-thread-delete").disabled = true; syncInput();
  uiText($("#thread-delete-result"), () => (tr("正在删除…")));
  try {
    await api("/api/threads/" + encodeURIComponent(id) + "/delete", {
      method:"POST", headers:{"Content-Type":"application/json", "X-GW-Setup":"1"}, body:JSON.stringify({confirm:true}),
    });
    forgetThread(id); $("#thread-dialog").close(); elms.input.focus(); toast(() => (tr("会话已删除"))); queueThreadRefresh();
  } catch (error) {
    if (epoch === store.authEpoch) uiText($("#thread-delete-result"), () => (tr("删除未确认：") + tr(error.message) + tr("。请刷新会话列表核对结果。")));
  } finally {
    if (epoch === store.authEpoch) { store.deleting = null; $("#btn-thread-delete").disabled = false; syncInput(); }
  }
};
function selectThread(id, {keepAppViewer = false} = {}) {
  store.closePlugins?.();
  store.closeLibrary?.();
  if (!keepAppViewer) store.closeApps?.();
  store.closeHistory?.();
  if (id === store.curThreadId) {
    closeSidebarMobile();
    return;
  }
  store.stopDictation?.();
  store.draft.set(store.curThreadId, elms.input.value);
  const old = store.views.get(store.curThreadId);
  if (old) old.scroll = elms.conv.scrollTop;
  store.curThreadId = id;
  elms.input.value = store.draft.get(id) || "";
  renderAttachments();
  autosize();
  uiText(elms.threadTitle, () => (id
    ? store.threads.find((t) => t.id === id)?.title || tr("会话")
    : tr("新会话")));
  elms.empty.hidden = !!id;
  elms.main.classList.toggle("empty-mode", !id);
  elms.threadContent.replaceChildren();
  if (id) {
    const view = getView(id);
    elms.threadContent.append(view.node, view.cardsNode, view.pluginNode, view.filesNode);
    refreshTableScroll(view.node);
    elms.conv.scrollTop = view.scroll;
    store.follow = nearBottom();
    if (!view.loaded || view.dirty) loadHistory(view);
    loadGeneratedFiles(view);
    if(view.pluginTask)void syncPluginTask(view).catch(()=>{});
    store.activateCards?.(view);
    if(view.cardsStale)void refreshCards(view);
    if(view.cards.length)void mountCards(view,view.cards);
  } else {
    store.follow = true;
    store.activateCards?.(null);
  }
  store.lastScrollTop = elms.conv.scrollTop;
  renderThreads();
  updateBanner();
  closeSidebarMobile();
  updateScrollBtn();
  syncInput();
  syncSettings();
}
function startNewConversation() {
  selectThread(null);
  if (!elms.input.disabled) elms.input.focus();
}
/* Codex pages hold 30 items and one turn often has a hundred tool and reasoning steps. A page in the
 * middle of a turn only grows the collapsed process group above, so one load would show nothing new.
 * Each load (opening a conversation or one click on "load earlier") therefore keeps fetching older
 * pages until the oldest item on the page is a user question, at most HISTORY_CHAIN pages in total. */
const HISTORY_CHAIN = 10;
let historyGeneration = 0;
function invalidateCachedHistory() {
  historyGeneration++;
  for (const view of store.views.values()) view.dirty = true;
}
function refreshDirtyHistory(view) {
  if (!view?.dirty) return;
  if (view.loading) view.refreshAfterLoad = true;
  else loadHistory(view);
}
async function loadHistory(view, older = false, chained = 0, keepFollow = false) {
  if (view.loading) return;
  if (older && !view.nextCursor) return;
  const turn = store.turn;
  if (!older && (store.outgoingThreadId === view.id || turn?.threadId === view.id && (turn.local || turn.body))) {
    view.dirty = true;
    return;
  }
  let more = false;
  const revision = ++view.revision, generation = historyGeneration, cardsEpoch = view.cardsEpoch;
  const cursor = older ? view.nextCursor : null;
  view.loading = true;
  view.refreshing = !older;
  if (!older) view.historyEmpty = false;
  syncInput();
  view.controller = new AbortController();
  const status = el("div", "history-status", () => (tr("正在加载会话…")));
  const fragment = document.createDocumentFragment();
  view.node.querySelector(".history-more")?.remove();
  view.node.prepend(status);
  view.node.setAttribute("aria-busy", "true");
  try {
    const data = await api(
      "/api/threads/" + encodeURIComponent(view.id) + "/items" + (cursor ? "?cursor=" + encodeURIComponent(cursor) : ""),
      {signal: view.controller.signal},
    );
    if (revision !== view.revision) return;
    if(data.pluginTask)view.pluginTask=data.pluginTask;
    if(!older&&cardsEpoch===view.cardsEpoch){
      if(data.cardsUnavailable)void refreshCards(view);
      else {view.cardsStale=false;void mountCards(view,data.cards||[]);}
    }
    if(!older)void refreshAppCards(view);
    let sliceStart = performance.now(), count = 0;
    const items = Array.isArray(data.items) ? data.items : [];
    if (data.order === "desc") items.reverse();
    for (const item of items) {
      // Keep input, scrolling and SSE runnable while a long history is built.
      if (count && (count % 24 === 0 || performance.now() - sliceStart >= 6)) {
        await new Promise((resolve) => setTimeout(resolve, 0));
        if (revision !== view.revision) return;
        sliceStart = performance.now();
      }
      historyRow(item, fragment);
      count++;
    }
    finishHistory(fragment);
    const anchor = older ? view.node.querySelector(".msg-user .bubble, .msg-assist > .bubble") || view.node.querySelector(".msg-row") : null;
    const anchorTop = anchor?.getBoundingClientRect().top;
    status.remove();
    if (older) {
      mergeHistoryPage(fragment, view.node);
      view.node.prepend(fragment);
    }
    else { cleanupMedia(view.node); view.node.replaceChildren(fragment); }
    refreshTableScroll(view.node);
    view.nextCursor = data.nextCursor && data.nextCursor !== cursor ? data.nextCursor : null;
    if (view.nextCursor) {
      /* The label is its own span so the cards module can add how many cards wait in the older pages. */
      const more = el("button", "text-btn history-more");
      more.append(el("span", "history-more-label", () => (tr("加载更早的消息"))));
      more.onclick = () => loadHistory(view, true); view.node.prepend(more);
    }
    store.placeCards?.(view);   // after the cursor is known: cards of turns in older pages wait with them
    store.placeAppCards?.(view);
    view.loaded = true;
    more = !!view.nextCursor && chained + 1 < HISTORY_CHAIN && items.length > 0 && itemType(items[0].type) !== "user_message";
    if(view.pluginTask)void syncPluginTask(view).catch(()=>{});
    if (!older) {
      view.dirty = generation !== historyGeneration;
      view.historyEmpty = Array.isArray(data.items) && !items.length && !view.nextCursor;
    }
    if (!view.node.childNodes.length)
      view.node.append(el("p", "history-status", () => (tr("还没有消息，开始提问吧。"))));
    if (store.turn?.threadId === view.id && !older) {
      view.dirty = true;
      view.node.append(
        el("p", "history-status", () => (tr("此会话正在运行，完成后将同步完整内容。"))),
      );
    }
    for (const entry of store.approvals.values())
      if (entry.threadId === view.id) view.node.append(entry.card);
    if (store.curThreadId === view.id) {
      if (!older) restorePluginGoal(view, view.pluginTask);
      if (anchor) {
        if (!keepFollow) store.follow = false;
        elms.conv.scrollTop += anchor.getBoundingClientRect().top - anchorTop;
        store.lastScrollTop = elms.conv.scrollTop;
      } else scrollBottom(true);
    }
  } catch (error) {
    if (revision !== view.revision) return;
    uiText(status, () => (tr("历史加载失败：") + tr(error.message) + " "));
    const retry = el("button", "text-btn", () => (tr("重试")));
    retry.onclick = () => {
      status.remove();
      loadHistory(view, older);
    };
    status.append(retry);
  } finally {
    // A view can be evicted or logged out between render batches.
    cleanupMedia(fragment);
    if (revision === view.revision) {
      view.loading = false;
      view.refreshing = false;
      view.controller = null;
      view.node.removeAttribute("aria-busy");
      syncInput();
      if (view.refreshAfterLoad) {
        view.refreshAfterLoad = false;
        more = false;
        loadHistory(view);
      }
    }
  }
  if (more && revision === view.revision) return loadHistory(view, true, chained + 1, keepFollow || !older);
}
function textBlocks(item) {
  const content = item.content || item.output;
  if (Array.isArray(content) && content.length)
    return content
      .map((x) => (typeof x === "string" ? x : x?.text || ""))
      .join("\n");
  return typeof content === "string"
    ? content
    : typeof item.text === "string"
      ? item.text
      : "";
}
function cmdOutput(item) {
  return [item.output, item.errors, item.aggregatedOutput]
    .map((value) =>
      typeof value === "string"
        ? value
        : Array.isArray(value)
          ? value
              .map((x) => (typeof x === "string" ? x : x?.text || ""))
              .join("")
          : "",
    )
    .filter(Boolean)
    .join("\n");
}
const itemType = (type) =>
  String(type || "").replace(/[A-Z]/g, (c) => "_" + c.toLowerCase());
function pluginContextText(text, context) {
  if (!context || typeof context !== "object") return text;
  const protocols = {"local-io":tr("本机数字量 I/O"), "modbus-rtu":"Modbus RTU", "dlt645-2007":"DL/T 645-2007", "modbus-tcp":"Modbus TCP", "mqtt-client":"MQTT Client",
    "mqtt-broker":"MQTT Broker", "modbus-tcp-server":"Modbus TCP Server", "modbus-rtu-slave":"Modbus RTU Slave",
    "melsec-mc":"MELSEC MC", "siemens-s7":"Siemens S7", "opcua-client":"OPC UA Client", "opcua-server":"OPC UA Server"};
  const protocol = context.protocol === "auto" ? tr("自动识别") : context.protocol === "custom" ? tr("自定义协议（开发）") : protocols[context.protocol];
  const facts = [], answers = context.answers || {};
  if (protocol) facts.push(tr("协议") + "：" + protocol);
  if (["siemens-s7", "melsec-mc"].includes(context.protocol) && typeof answers.plcModel === "string" && answers.plcModel)
    facts.push(tr("PLC 型号") + "：" + answers.plcModel);
  if (typeof answers.port === "string" && answers.port) facts.push(tr("串口") + "：" + answers.port);
  else if (answers.connection === "serial") facts.push(tr("连接方式") + "：" + tr("串口"));
  if (context.protocol === "dlt645-2007" && typeof answers.meterAddress === "string" && answers.meterAddress)
    facts.push(tr("电表地址") + "：" + answers.meterAddress);
  if (typeof answers.parameters === "string" && answers.parameters) facts.push(tr("通信参数") + "：" + answers.parameters);
  if (typeof answers.address === "string" && answers.address) facts.push(tr(context.protocol === "opcua-server" ? "端点地址" : ["modbus-tcp-server", "mqtt-broker"].includes(context.protocol) ? "监听地址" : "设备或服务器地址") + "：" + answers.address);
  else if (answers.connection === "network") facts.push(tr("连接方式") + "：" + tr("网络"));
  return facts.length ? text + "\n\n" + (context.source === "task" ? tr("任务信息") + "\n" : "") + facts.join("\n") : text;
}
function messageResources(body, resources) {
  if (!Array.isArray(resources) || !resources.length) return;
  const list = el("div", "message-files message-resources");
  for (const ref of resources.slice(0, 4)) {
    const device = ref?.kind === "device", plugin = ref?.kind === "plugin", app = ref?.kind === "app";
    if (!ref || typeof (app || plugin ? ref.id : device ? ref.instanceId : ref.datasetId) !== "string") continue;
    const button = el("button", "message-file history-file"), info = el("span", "attachment-detail");
    button.type = "button"; button.append(icon(resourceIcon(ref)));
    if (app) button.dataset.appRef = ref.id;
    info.append(el("span", "attachment-name", resourceName(ref)), el("span", "attachment-state", () => resourceText(ref)));
    button.append(info); button.title = ref.name || "";
    uiAttr(button, "aria-label", () => tr(app ? "打开应用 " : device || plugin ? "在插件中打开 " : "在历史数据中打开 ") + (ref.name || ""));
    button.onclick = () => app ? openAppReference(ref, button) : device || plugin ? openDeviceReference(ref) : openHistoryReference(ref);
    list.append(button);
  }
  body.append(list);
}
function messageRow(parent, type, text, files, pluginContext, resources) {
  const row = el("div", "msg-row"),
    body = el("div", "msg msg-" + type);
  row.append(body);
  parent.append(row);
  if (type === "user") {
    const merged = new Map();
    for (const file of [...(Array.isArray(pluginContext?.attachments) ? pluginContext.attachments : []), ...(Array.isArray(files) ? files : [])])
      if (validFileId(file?.id)) merged.set(file.id, file);
    const shownFiles = [...merged.values()].slice(0, 5);
    body.classList.toggle("msg-plugin-context", !!pluginContext);
    messageFiles(body, shownFiles);
    messageResources(body, resources);
    if (text) {
      const bubble = el("div", "bubble");
      if (pluginContext) uiText(bubble, () => {
        const shown = pluginContextText(text, pluginContext), source = messageSources.get(body);
        if (source) source.text = shown;
        return shown;
      });
      else bubble.textContent = text;
      body.append(bubble);
    }
    messageActions(body, pluginContextText(text, pluginContext), shownFiles.filter(file => !file.unavailable));
  }
  return body;
}
function historyRow(item, parent) {
  if (!item || typeof item !== "object") return;
  const type = itemType(item.type);
  if (type === "user_message") {
    const input = Array.isArray(item.input)
      ? item.input
      : Array.isArray(item.content)
        ? item.content
        : [];
    messageRow(
      parent,
      "user",
      input
        .map((x) => (typeof x === "string" ? x : x?.text || ""))
        .join("\n") || textBlocks(item),
      item.attachments,
      item.pluginContext,
      item.resources,
    );
  } else if (type === "agent_message") {
    const body = historyBody(parent, item), text = textBlocks(item);
    const node = el("div", "bubble"); node.append(mdBlock(text));
    presentItem(body, {node, type, text, phase:item.phase});
  }
  else if (type === "reasoning")
    presentItem(historyBody(parent, item), {node:reasonBox(textBlocks(item), true), type});
  else if (type.startsWith("command_execution")) {
    const card = cmdCard(
      item.command || item.arguments || "",
      item.status || (type.endsWith("error") ? "failed" : "completed"),
    );
    const output = card.querySelector(".c-out");
    output.textContent = cmdOutput(item);
    if (item.outputTruncated) appendOutputNotice(output);
    presentItem(historyBody(parent, item), {node:card, type:"command_execution"});
  } else if (Array.isArray(item.items)) {
    for (const child of item.items) historyRow(child, parent);
    finishHistory(parent);
  } else {
    if (Array.isArray(item.input))
      messageRow(
        parent,
        "user",
        item.input
          .map((x) => (typeof x === "string" ? x : x?.text || ""))
          .join("\n"),
      );
    if (textBlocks(item))
      messageRow(parent, "assist").append(mdBlock(textBlocks(item)));
  }
}

function historyBody(parent, item = {}) {
  const previous = parent.lastElementChild?.firstElementChild;
  if (previous?.classList.contains("msg-assist") && previous.presentation &&
      (!item.turnId || !previous.presentation.turnId || item.turnId === previous.presentation.turnId)) {
    if (item.turnId) previous.presentation.turnId = item.turnId;
    return previous;
  }
  const body = messageRow(parent, "assist");
  body.presentation = {items:[], turnId:item.turnId};
  return body;
}
function presentItem(body, item) {
  const presentation = body.presentation || (body.presentation = {items:[]});
  presentation.items.push(item);
  arrangePresentation(body);
}
function arrangePresentation(body) {
  if (!body.presentation) return;
  const items = body.presentation.items;
  // Explicit phases win. Older protocols lack phases: only classify a message
  // as progress when both a later process item AND a later answer exist.
  let laterMessage = false, processBeforeLaterMessage = false;
  for (let i = items.length - 1; i >= 0; i--) {
    const item = items[i];
    if (item.type === "agent_message") {
      item.progress = item.phase === "commentary" ||
        (!item.phase && laterMessage && processBeforeLaterMessage);
      laterMessage = true;
    } else if (laterMessage) processBeforeLaterMessage = true;
  }
  let group = body.querySelector(":scope > .activity-group");
  const process = items.filter(item => item.type !== "agent_message" || item.progress);
  if (process.length && !group) {
    appendActivity(body, process[0].node, body.firstChild);
    group = body.querySelector(":scope > .activity-group");
  }
  if (group) {
    const list = group.lastElementChild;
    let previous = null;
    for (const item of process) {
      item.node.classList.toggle("activity-message", item.type === "agent_message");
      const before = previous ? previous.nextSibling : list.firstChild;
      if (item.node !== before) list.insertBefore(item.node, before);
      previous = item.node;
    }
    uiText(group.firstElementChild.lastElementChild, () => process.length + tr(" 项"));
    if (body.firstChild !== group) body.prepend(group);
  }
  let previous = group;
  for (const item of items.filter(item => item.type === "agent_message" && !item.progress)) {
    item.node.classList.remove("activity-message");
    const before = previous ? previous.nextSibling : body.firstChild;
    if (item.node !== before) body.insertBefore(item.node, before);
    previous = item.node;
  }
  if (group && !process.length) group.remove();
}
function presentationActions(body) {
  body.querySelector(":scope > .message-actions")?.remove();
  if (!body.presentation) return;
  const messages = body.presentation.items.filter(item => item.type === "agent_message" && !item.progress);
  if (messages.length) messageActions(body, messages.map(item => item.text).join("\n\n"));
}
function finishHistory(parent) {
  for (const row of parent.children) {
    const body = row.firstElementChild;
    if (body?.presentation) presentationActions(body);
  }
}
function mergeHistoryPage(fragment, parent) {
  const older = fragment.lastElementChild?.firstElementChild;
  const newer = parent.querySelector(":scope > .msg-row")?.firstElementChild;
  if (!older?.presentation || !newer?.presentation) return;
  const a = older.presentation, b = newer.presentation;
  if (a.turnId && b.turnId && a.turnId !== b.turnId) return;
  b.items = [...a.items, ...b.items]; b.turnId ||= a.turnId;
  const wasOpen = older.querySelector(".activity-group")?.open;
  arrangePresentation(newer); presentationActions(newer);
  if (wasOpen && newer.querySelector(".activity-group")) newer.querySelector(".activity-group").open = true;
  older.parentElement.remove();
}

/* Rendering uses text nodes for all protocol data. Markdown HTML is escaped once. */
function appendActivity(parent, node, before = null) {
  // Only adjacent process items share a native disclosure. No history scan or reparse.
  let group = before ? before.previousElementSibling : parent.lastElementChild;
  if (!group?.classList.contains("activity-group")) {
    group = el("details", "activity-group");
    const summary = el("summary");
    summary.append(icon("chevron"), el("span", "", () => (tr("处理过程"))), el("span", "activity-count"));
    group.append(summary, el("div", "activity-list"));
    parent.insertBefore(group, before);
  }
  const list = group.lastElementChild;
  list.append(node);
  uiText(group.firstElementChild.lastElementChild, () => (list.childElementCount + tr(" 项")));
}
function reasonBox(text, done) {
  const details = el("details", "reason"),
    summary = el("summary");
  summary.append(
    icon("chevron"),
    el("span", "", () => (tr("思考过程"))),
    el("span", "r-state", () => (done ? tr("已完成") : tr("进行中"))),
  );
  details.append(summary, el("div", "r-body", text));
  return details;
}
function mapCmdState(state) {
  if (["completed", "success", "exit_success"].includes(state))
    return [tr("已完成"), "s-ok"];
  if (["failed", "error", "exit_fail"].includes(state))
    return [tr("失败"), "s-fail"];
  return state === "interrupted" ? [tr("已停止"), ""] : [tr("运行中"), "s-running"];
}
function cmdCard(command, state) {
  const card = el("details", "cmd-card"),
    head = el("summary", "c-head"),
    [label, cls] = mapCmdState(state);
  head.append(
    icon("chevron"),
    el("span", "c-cmd", () => (command || tr("正在执行命令…"))),
    el("span", "c-state " + cls, () => mapCmdState(state)[0]),
  );
  card.append(head, el("div", "c-out"));
  card.open = cls === "s-running";
  return card;
}
function verdictChip(decision) {
  const map = {
    accept: ["已通过", "v-acc"],
    acceptForSession: ["会话内通过", "v-acc"],
    decline: ["已拒绝", "v-dec"],
    timeout: ["超时自动拒绝", "v-dec"],
    expired: ["已失效", "v-dec"],
    cancel: ["已取消", "v-dec"],
  };
  const [label, cls] = map[decision] || [String(decision || "已处理"), ""];
  return el("span", "a-verdict " + cls, () => tr(label));
}
function approvalCard(data) {
  const key = data.approvalKey;
  if (typeof key !== "string" || !/^[0-9a-f]{32}$/.test(key) || store.approvals.has(key)) return null;
  const card = el("div", "appr-card"),
    head = el("div", "a-head"),
    timer = el("span", "a-timer");
  card.tabIndex = -1;
  card.setAttribute("role", "group");
  uiAttr(card, "aria-label", () => tr("操作审批"));
  head.append(
    icon("shield"),
    el("span", "a-kind", () => tr(({permissions:"额外权限",fileChange:"文件修改",commandExecution:"命令执行"})[data.kind] || data.kind || "操作审批")),
    timer,
  );
  card.append(head);
  if (data.command) card.append(el("div", "a-cmd", "$ " + data.command));
  if (data.reason) card.append(el("div", "a-reason", data.reason));
  if (data.details) {
    const details = el("details", "a-details");
    details.append(el("summary", "", () => tr("查看完整操作与权限范围")), el("pre", "a-cmd", data.details));
    details.open = data.kind === "permissions" || data.kind === "fileChange";
    card.append(details);
  }
  const buttons = el("div", "a-btns");
  for (const [label, decision, cls] of [
    ["允许一次", "accept", "acc"],
    ["拒绝", "decline", ""],
    ["会话内允许", "acceptForSession", ""],
  ]) {
    if (decision === "acceptForSession" && data.allowSession === false) continue;
    const button = el("button", "a-btn " + cls, () => tr(decision === "accept" && data.kind === "permissions" ? "本轮允许" : label));
    button.onclick = () => answerApproval(key, decision);
    buttons.append(button);
  }
  card.append(buttons);
  const entry = {
    card,
    deadline: Date.now() + Math.max(0, Number(data.ttlSec ?? 60)) * 1000,
    interval: null,
    submitting: false,
    threadId: data.threadId,
    id: data.id,
  };
  store.approvals.set(key, entry);
  updateBanner();
  syncInput();
  const tick = () => {
    const remaining = Math.max(
      0,
      Math.ceil((entry.deadline - Date.now()) / 1000),
    );
    uiText(timer, () => (remaining + tr(" 秒")));
    if (!remaining) finishApproval(key, "timeout");
  };
  entry.interval = setInterval(tick, 1000);
  tick();
  return card;
}
async function answerApproval(key, decision) {
  const entry = store.approvals.get(key);
  if (!entry || entry.submitting) return;
  entry.submitting = true;
  all("button", entry.card).forEach((b) => (b.disabled = true));
  try {
    await post("/api/approvals/" + encodeURIComponent(entry.id), { decision, approvalKey: key });
    if (store.approvals.get(key) === entry) {
      entry.card.querySelector(".message-error")?.remove();
      entry.card.append(
        el("p", "a-reason approval-feedback", () => (tr("已提交，等待服务端确认…"))),
      );
    }
  } catch (error) {
    if (store.approvals.get(key) === entry) {
      if (error.status === 409) {
        finishApproval(key, "expired");
        return;
      }
      entry.submitting = false;
      all("button", entry.card).forEach((b) => (b.disabled = false));
      const message =
        entry.card.querySelector(".message-error") || el("p", "message-error");
      uiText(message, () => (tr("审批提交失败：") + tr(error.message) + tr("，可重试。")));
      entry.card.append(message);
    }
  }
}
function finishApproval(key, decision) {
  const entry = store.approvals.get(String(key));
  if (!entry) return;
  clearInterval(entry.interval);
  store.approvals.delete(String(key));
  entry.card.classList.add("done");
  uiText(entry.card.querySelector(".a-timer"), "");
  entry.card.querySelector(".message-error")?.remove();
  entry.card.querySelector(".approval-feedback")?.remove();
  entry.card.querySelector(".a-head").append(verdictChip(decision));
  updateBanner();
  syncInput();
}
function currentApproval() {
  for (const entry of store.approvals.values())
    if (entry.threadId === store.curThreadId) return entry;
}
elms.btnViewApproval.onclick = () => {
  const entry = currentApproval();
  if (!entry || !elms.threadContent.contains(entry.card)) return;
  store.follow = false;
  entry.card.focus({preventScroll:true});
  entry.card.scrollIntoView({block:"center"});
};
function startTurn(
  threadId,
  turnId,
  local = store.outgoingThreadId === threadId,
) {
  if (store.turn?.threadId === threadId && (!turnId || !store.turn.id || store.turn.id === turnId)) {
    if (turnId) store.turn.id = turnId;
    if (store.connState !== "turn_running") {
      store.connRevision++;
      setConnState("turn_running");
    }
    return store.turn;
  }
  if (store.turn) finishTurn({}, true);
  const view = store.views.get(threadId);
  const render = view?.loaded && !view.loading;
  const body = render ? messageRow(view.node, "assist") : null;
  const status = body ? el("div", "inline-status", () => (tr("正在处理…"))) : null;
  if (body) body.append(status);
  store.turn = {
    threadId,
    id: turnId,
    view,
    body,
    status,
    items: new Map(),
    local,
  };
  store.syncPluginCards?.();
  if (local) store.outgoingThreadId = null;
  if (view && !local) view.dirty = true;
  if (view && !render) view.dirty = true;
  store.connRevision++;
  setConnState("turn_running");
  announce(() => (tr("正在生成回复")));
  return store.turn;
}
function acknowledgeTurn(threadId, turnId, revision) {
  if (store.turn?.threadId === threadId && !store.turn.id) {
    store.turn.id = turnId;
  } else if (!store.turn && (store.connState === "turn_running" || store.connRevision === revision)) {
    startTurn(threadId, turnId, true);
  }
  if (store.outgoingThreadId === threadId) store.outgoingThreadId = null;
}
function ensureItem(turn, id, type, command, phase) {
  if (!turn?.body) return null;
  /* userMessage is already rendered optimistically (or through history).
   * Other protocol item kinds must not enter a command card's finish path. */
  if (!["reasoning", "agent_message", "command_execution"].includes(type))
    return null;
  const key = id || type;
  if (turn.items.has(key)) {
    const item = turn.items.get(key);
    if (phase && item.phase !== phase) { item.phase = phase; arrangePresentation(turn.body); }
    return item;
  }
  let node, target;
  if (type === "reasoning") {
    node = reasonBox("", false);
    target = node.querySelector(".r-body");
  } else if (type === "command_execution") {
    node = cmdCard(command, "running");
    target = node.querySelector(".c-out");
  } else {
    node = el("div", "bubble");
    target = el("div", "md");
    node.append(target);
  }
  const item = { node, target, type, phase, text:"", done: false };
  turn.items.set(key, item);
  presentItem(turn.body, item);
  // Status and approvals remain visible outside the process disclosure.
  turn.body.append(turn.status);
  return item;
}
function appendOutputNotice(target) {
  if (target.querySelector(".cmd-output-notice")) return;
  target.append(el("span", "cmd-output-notice", () => "\n" + tr("工具输出过大，部分内容已省略。") + "\n"));
}
function finishItem(item, data = {}) {
  if (!item || item.done) return;
  if (item.type === "agent_message") {
    item.text = textBlocks(data) || item.text;
    renderStream(item);
  } else if (item.type === "reasoning") {
    const text = textBlocks(data) || textBlocks({ content: data.summary });
    if (text) item.target.textContent = text;
    uiText(item.node.querySelector(".r-state"), () => (tr("已完成")));
    item.node.open = false;
  } else if (item.type === "command_execution") {
    const [label, cls] = mapCmdState(data.status || "completed"),
      state = item.node.querySelector(".c-state");
    uiText(state, () => mapCmdState(data.status || "completed")[0]);
    state.className = "c-state " + cls;
    const output = cmdOutput(data);
    if (output) item.target.textContent = output;
    if (data.outputTruncated) appendOutputNotice(item.target);
    item.node.open = false;
  }
  item.done = true;
}
function finishTurn(data = {}, synchronize = false) {
  const turn = store.turn;
  if (!turn || (data.threadId && turn.threadId !== data.threadId) ||
      (data.turnId && turn.id && data.turnId !== turn.id)) return;
  const failed = data.status === "failed" || !!data.message;
  const message = data.message || "运行发生错误";
  if (store.notices.get(turn.threadId)?.temporary)
    store.notices.delete(turn.threadId);
  if (failed)
    taskNotice(turn.threadId, () => (tr("任务未完成")), () => (tr(message) +
        tr("。本次回复可能不完整，请检查已有结果；需要继续时请重新提问。")));
  for (const item of turn.items.values())
    finishItem(item, {
      status:
        data.status === "interrupted"
          ? "interrupted"
          : failed
            ? "failed"
            : "completed",
    });
  if (turn.status) {
    turn.status.className = "turn-ended";
    turn.status.hidden = !failed && data.status !== "interrupted";
    uiText(turn.status, () => (failed
      ? tr("运行结束：") + tr(message)
      : data.status === "interrupted"
        ? tr("回合已停止")
        : tr("回合结束")));
  }
  if (turn.body) { arrangePresentation(turn.body); presentationActions(turn.body); }
  if (turn.body?.presentation && (data.turnId || turn.id))
    turn.body.presentation.turnId = data.turnId || turn.id;
  for (const [key, entry] of store.approvals)
    if (entry.threadId === turn.threadId) finishApproval(key, "cancel");
  store.turn = null;
  store.syncPluginCards?.();
  store.stopping = false;
  if (synchronize && turn.view) turn.view.dirty = true;
  refreshDirtyHistory(turn.view);
  if (!synchronize && store.curThreadId !== turn.threadId) refreshDirtyHistory(store.views.get(store.curThreadId));
  if (turn.view) {
    store.placeCards?.(turn.view);
    store.placeAppCards?.(turn.view);
  }
  store.connRevision++;
  setConnState("ready");
  void refreshPluginTaskView();
  queueThreadRefresh();
  scrollBottom();
  if (!synchronize) announce(() => (failed
      ? tr("任务未完成")
      : data.status === "interrupted"
        ? tr("已停止生成")
        : tr("回复已完成")));
}

/* One request can be in flight, but navigation and each conversation's draft are independent. */
function syncInput() {
  store.syncAppCreation?.();
  const busy = !!store.turn || store.connState === "turn_running",
    view = store.views.get(store.curThreadId);
  const loading = view && (!view.loaded || view.refreshing);
  const files = currentFiles(), uploading = files.some((f) => f.state !== "ready");
  const awaitingApproval = store.transport && !store.reconciling && !elms.tokenGate.open && currentApproval();
  elms.btnViewApproval.hidden = !awaitingApproval;
  $("#btn-attach").disabled = store.sending || busy || elms.tokenGate.open || !store.uploadLimits?.chunkBytes;
  elms.input.disabled = store.sending || busy || elms.tokenGate.open;
  $("#btn-dictate").disabled = elms.input.disabled;
  if (elms.input.disabled) store.stopDictation?.();
  elms.btnSend.hidden = !!store.turn;
  elms.btnStop.hidden = !store.turn;
  elms.btnStop.disabled =
    store.stopping || store.reconciling || !store.transport || elms.tokenGate.open;
  elms.btnSend.disabled =
    store.sending ||
    !!store.deleting ||
    !!store.dictating ||
    busy ||
    loading ||
    store.reconciling ||
    !store.transport ||
    store.connState !== "ready" ||
    uploading || (!elms.input.value.trim() && !files.length && !currentResources().length);
  elms.composerNote.classList.toggle("active-status", !!(awaitingApproval || store.sending || store.dictating || busy ||
    !store.transport || store.connState === "init" || store.connState === "dead" || uploading));
  uiText(elms.inputHint, () => (awaitingApproval
    ? tr("等待审批")
    : store.sending
    ? tr("正在发送…")
    : store.dictating ? tr("正在口述 · 点击麦克风停止，检查文字后发送")
    : busy
      ? store.turn?.threadId && store.turn.threadId !== store.curThreadId
        ? tr("另一个会话正在运行，可停止后继续提问")
        : tr("正在生成回复，可随时停止")
      : !store.transport ||
          store.connState === "init" ||
          store.connState === "dead"
        ? store.transportError || store.initDelayed
          ? tr("连接恢复后即可发送")
          : tr("正在连接…")
        : uploading
          ? files.some((f) => f.state === "error") ? tr("请重试失败的附件，或移除后发送") : tr("附件上传完成后即可发送")
        : compact.matches
          ? tr("Enter 换行 · 点击箭头发送")
          : store.sendChoice === "ctrl-enter"
            ? tr("Ctrl+Enter 发送 · Enter 换行")
            : tr("Enter 发送 · Shift+Enter 换行")));
}
function autosize() {
  // Measure using a full text row first, so wrapping never oscillates as the action row moves.
  elms.composer.classList.remove("expanded");
  elms.input.style.height = "auto";
  const base = compact.matches ? 38 : 36;
  const expanded = currentFiles().length > 0 || elms.input.scrollHeight > base + 2;
  elms.composer.classList.toggle("expanded", expanded);
  elms.input.style.height =
    Math.max(
      base,
      Math.min(
        elms.input.scrollHeight,
        Math.max(
          base,
          Math.min(
            208,
            (window.visualViewport?.height || window.innerHeight) * 0.3,
          ),
        ),
      ),
    ) + "px";
  syncInput();
}
/* Device history summaries and the history tool show the user's local times. */
function turnZone() {
  let name = "";
  try { name = Intl.DateTimeFormat().resolvedOptions().timeZone || ""; } catch {}
  return { name: /^[A-Za-z0-9_+/-]{1,47}$/.test(name) ? name : "", offsetMinutes: -new Date().getTimezoneOffset() };
}
async function doSend(options) {
  const text = elms.input.value.trim();
  const files = currentFiles().slice(), resources = currentResources().slice();
  const currentView = store.views.get(store.curThreadId);
  if (
    (!text && !files.length && !resources.length) || files.some((f) => f.state !== "ready") ||
    store.sending ||
    store.deleting || store.dictating ||
    store.turn ||
    store.connState !== "ready" ||
    !store.transport || store.reconciling ||
    elms.tokenGate.open ||
    (currentView && (!currentView.loaded || currentView.refreshing))
  )
    return;
  if (new TextEncoder().encode(text).length > 16000 || text.includes("\0")) {
    taskNotice(store.curThreadId, () => (tr("消息未能发送")), () => (tr("消息不能包含空字符，且不能超过 16000 字节。输入内容已保留，请缩短或修改后发送。")));
    return;
  }
  const origin = store.curThreadId,
    epoch = store.authEpoch;
  let threadId = origin,
    view,
    optimistic;
  store.sending = true;
  store.notices.delete(origin);
  updateBanner();
  syncInput();
  try {
    if (!threadId) {
      const data = await post("/api/threads");
      threadId = data.thread?.id;
      if (!threadId) throw new Error("无法创建会话");
      store.threads.unshift({ ...data.thread, title: text.slice(0, 70) || files[0]?.name || (resources[0] ? tr(["plugin","device"].includes(resources[0].kind) ? "插件 · " : "历史数据 · ") + resources[0].name : tr("新会话")) });
      view = getView(threadId);
      view.loaded = true;
      if (store.curThreadId === origin) selectThread(threadId);
    }
    view = getView(threadId);
    all(".history-status", view.node).forEach((n) => n.remove());
    const pluginContext = options?.pluginContext || (view.pluginSubmission?.goal === text ? view.pluginSubmission.context : undefined);
    optimistic = messageRow(view.node, "user", text, files, pluginContext, resources);
    store.outgoingThreadId = threadId;
    store.draft.delete(origin);
    store.draft.delete(threadId);
    store.files.delete(origin);
    store.files.delete(threadId);
    store.resources.delete(origin);
    store.resources.delete(threadId);
    renderAttachments();
    if (store.curThreadId === threadId) {
      elms.input.value = "";
      autosize();
      scrollBottom(true);
    }
    const revision = store.connRevision;
    const result = await post(
      "/api/threads/" + encodeURIComponent(threadId) + "/turns",
      { text, timeZone: turnZone(), ...(files.length ? { attachments: files.map((f) => f.id) } : {}),
        ...(resources.length ? { resources: resources.map((r) => ["plugin","app"].includes(r.kind) ? { kind: r.kind, id: r.id } : r.kind === "device" ? { kind: "device", instanceId: r.instanceId }
          : { kind: "history", datasetId: r.datasetId, seriesIds: r.seriesIds, fromMs: r.fromMs, toMs: r.toMs }) } : {}) },
    );
    delete view.pluginSubmission;
    for (const file of files) releaseDraftFile(file);
    acknowledgeTurn(threadId, result.turn?.id, revision);
  } catch (error) {
    if (epoch !== store.authEpoch) return;
    store.outgoingThreadId = null;
    const rejected = error.detail?.turnRejected === true;
    if (!rejected && store.turn?.threadId === threadId) {
      delete view.pluginSubmission;
      for (const file of files) releaseDraftFile(file);
      taskNotice(threadId, () => (tr("发送响应未确认")), () => (tr("任务已开始，正在同步结果，请勿重复发送。连接恢复后会继续显示回复。")), true);
      return;
    }
    if (rejected && view) {
      // A broadcast turn in this thread may have been started by another tab.
      if (store.turn?.threadId === threadId) store.turn.local = false;
      view.dirty = true;
    }
    if (optimistic) { cleanupMedia(optimistic); optimistic.parentElement?.remove(); }
    store.draft.set(threadId || origin, text);
    store.files.delete(origin);
    if (files.length) store.files.set(threadId || origin, files);
    store.resources.delete(origin);
    if (resources.length) store.resources.set(threadId || origin, resources);
    if (store.curThreadId === threadId || store.curThreadId === origin) {
      if (!elms.input.value) elms.input.value = text;
      autosize();
    }
    renderAttachments();
    taskNotice(threadId || origin, () => tr("消息未能发送"), () => tr(error.message) +
      tr(rejected ? "。消息和附件已保留，可稍后重试。" : "。消息和附件已保留在当前会话，请确认没有已开始的任务后重试。"));
    renderThreads();
  } finally {
    if (epoch !== store.authEpoch) for (const file of files) releaseDraftFile(file);
    else if (store.turn?.threadId !== threadId) refreshDirtyHistory(view);
    store.sending = false;
    syncInput();
  }
}
async function doStop() {
  const turn = store.turn,
    epoch = store.authEpoch;
  if (!turn || store.stopping || store.reconciling || !store.transport) return;
  store.stopping = true;
  syncInput();
  try {
    await post(
      "/api/threads/" + encodeURIComponent(turn.threadId) + "/interrupt",
      turn.id ? {turnId: turn.id} : {},
    );
  } catch (error) {
    if (epoch === store.authEpoch && store.turn === turn)
      taskNotice(turn.threadId, () => (tr("停止请求未确认")), () => (tr(error.message) +
          tr("。任务可能仍在运行，请等待结果或恢复连接后再次点击停止。")), true);
  } finally {
    if (store.turn === turn) store.stopping = false;
    syncInput();
  }
}

/* SSE is a broadcast: only the active turn receives item events; other views remain untouched. */
function scheduleSseReconnect() {
  disconnect();
  store.transportError = true;
  updateBanner();
  syncInput();
  syncSettings();
  const timer = setTimeout(async () => {
    await refreshTelemetry();
    if (store.reconnectTimer === timer) void connectSse();
  }, store.backoff);
  store.reconnectTimer = timer;
  store.backoff = Math.min(30000, store.backoff * 1.7);
}

async function connectSse() {
  disconnect();
  if (elms.tokenGate.open) return;
  let url = "/api/events";
  if (store.token) {
    const request = new AbortController();
    eventTicketRequest = request;
    try {
      const {ticket} = await api("/api/events/ticket", {
        method: "POST",
        headers: { "X-GW-Setup": "1" },
        signal: request.signal,
      });
      if (eventTicketRequest !== request) return;
      if (typeof ticket !== "string" || !/^[0-9a-f]{32}$/.test(ticket)) throw new Error("Invalid event ticket");
      eventTicketRequest = null;
      url += "?ticket=" + encodeURIComponent(ticket);
    } catch (_) {
      if (eventTicketRequest === request) scheduleSseReconnect();
      return;
    }
  }
  const es = new EventSource(url);
  store.es = es;
  let firstSnapshot = true;
  es.onopen = () => {
    if (store.es !== es) return;
    store.transport = true;
    store.transportError = false;
    store.backoff = 2000;
    updateBanner();
    syncInput();
    syncSettings();
  };
  es.onerror = () => {
    if (store.es !== es) return;
    scheduleSseReconnect();
  };
  const on = (name, handler) =>
    es.addEventListener(name, (event) => {
      if (store.es !== es) return;
      let data;
      try {
        data = JSON.parse(event.data);
      } catch (_) {
        return;
      }
      if (!data || typeof data !== "object") return;
      handler(data);
    });
  on("hello", () => {
    refreshTelemetry();
    refreshThreads();
    for (const view of store.views.values()) view.filesLoaded = false;
    const view = store.views.get(store.curThreadId);
    if (view) loadGeneratedFiles(view, true);
    if (view) void refreshCards(view);
  });
  on("file_ready", (data) => {
    const view = store.views.get(data.threadId);
    if (view) addGeneratedFile(view, data);
  });
  on("telemetry", applyTelemetry);
  on("plugins_changed", () => {store.refreshPlugins?.();void refreshPluginTaskView();});
  on("plugin_data", data => store.pluginData?.(data));   /* reading changes, {ids:[...]} or {many:true}; handled by plugins.js */
  on("cards_changed", () => {
    // An earlier history or card list response may still be in flight.
    // Inactive conversations fetch their new list only when revisited.
    for(const view of store.views.values()){view.cardsEpoch++;view.cardsStale=true;}
    void refreshCards();
  });
  on("app_cards", data => {const view = store.views.get(data?.threadId); if (view?.loaded) void refreshAppCards(view);});
  on("plugin_task_deleted",data=>{if(data.id)forgetPluginTask(data.id);});
  on("library_changed", () => store.refreshLibrary?.());
  on("conn_state", (data) => {
    const recovered = firstSnapshot && store.reconciling;
    firstSnapshot = false;
    store.reconciling = false;
    if (recovered) invalidateCachedHistory();
    store.connRevision++;
    if (data.state === "ready" && store.turn) {
      if (recovered) finishTurn({}, true);
      else {
        /* conn_state precedes turn_completed on a live stream. */
        const turn = store.turn;
        setTimeout(() => {
          if (store.turn === turn && store.connState === "ready")
            finishTurn({}, true);
        }, 500);
      }
    }
    if (data.state === "dead") {
      for (const key of store.approvals.keys()) finishApproval(key, "expired");
      if (store.turn) finishTurn({ message: tr("Codex 服务连接中断") });
    }
    if (data.state === "turn_running" && data.threadId) {
      if (recovered && !data.turnId && store.turn?.id) finishTurn({}, true);
      startTurn(data.threadId, data.turnId);
    }
    setConnState(data.state);
    if (recovered && data.state === "turn_running" && store.curThreadId !== data.threadId)
      refreshDirtyHistory(store.views.get(store.curThreadId));
    if (data.state === "ready") {
      refreshThreads(false, recovered);
      const view = store.views.get(store.curThreadId);
      if (!store.turn) refreshDirtyHistory(view);
    }
  });
  on("thread_status", queueThreadRefresh);
  on("thread_deleted", data => { if (data.threadId) forgetThread(data.threadId); queueThreadRefresh(); });
  on("turn_started", (data) => {
    if (data.threadId) startTurn(data.threadId, data.turnId);
  });
  const forTurn = (data) => {
    if (!data.threadId || store.turn?.threadId !== data.threadId) return null;
    if (data.turnId && store.turn.id && data.turnId !== store.turn.id)
      return null;
    if (data.turnId && !store.turn.id) store.turn.id = data.turnId;
    return store.turn;
  };
  on("cmd_output_omitted", (data) => {
    const turn = forTurn(data);
    if (!turn) return;
    const item = ensureItem(turn, data.itemId, "command_execution");
    if (item) appendOutputNotice(item.target);
  });
  on("turn_status_uncertain", (data) => {
    if (forTurn(data)) taskNotice(data.threadId, () => tr("正在核对任务状态"),
      () => tr("一条状态消息过大，执行结果尚未确认。请勿重复发送控制指令。"), true);
  });
  on("item_started", (data) => {
    const turn = forTurn(data);
    if (turn) ensureItem(turn, data.itemId, itemType(data.type), data.command, data.phase);
  });
  for (const [event, type] of [
    ["text_delta", "agent_message"],
    ["reasoning_delta", "reasoning"],
    ["cmd_delta", "command_execution"],
  ]) {
    on(event, (data) => {
      const turn = forTurn(data);
      if (!turn || typeof data.delta !== "string") return;
      const item = ensureItem(turn, data.itemId, type);
      if (item && !item.done) {
        if (type === "agent_message") {
          item.text += data.delta;
          scheduleStream(turn, item);
        } else if (item.target.lastChild?.nodeType === 3)
          item.target.lastChild.appendData(data.delta);
        else item.target.append(document.createTextNode(data.delta));
      }
      if (store.curThreadId === data.threadId) scrollBottom();
    });
  }
  on("item_completed", (data) => {
    const turn = forTurn(data);
    if (!turn || !data.item) return;
    const item = ensureItem(
      turn,
      data.item.id || data.itemId,
      itemType(data.item.type),
      data.item.command,
      data.item.phase,
    );
    finishItem(item, data.item);
    if (store.curThreadId === data.threadId) scrollBottom();
  });
  on("approval_request", (data) => {
    const turn = forTurn(data);
    if (!data.threadId) return;
    const card = approvalCard(data);
    if (card) {
      if (turn?.body) turn.body.insertBefore(card, turn.status);
      else getView(data.threadId).node.append(card);
      announce(() => (tr("有操作需要审批")));
    }
    if (store.curThreadId === data.threadId) scrollBottom();
  });
  on("approval_closed", (data) =>
    finishApproval(
      data.approvalKey,
      data.by === "timeout" ? "timeout" : data.decision || tr("已处理"),
    ),
  );
  on("turn_completed", (data) => finishTurn(data));
  on("turn_error", (data) => {
    if (store.turn?.threadId === data.threadId) finishTurn(data);
    if (!store.sending && data.threadId)
      taskNotice(data.threadId, () => (tr("任务未完成")), () => ((data.message || tr("运行发生错误")) +
          tr("。回复可能不完整，请检查已有结果；需要继续时请重新提问。")));
    renderThreads();
  });
}

/* Markdown: fenced/inline code, paragraphs, headings, lists, quotes and tables.
 * Raw HTML is always text; only http(s) destinations become links. */
function esc(value) {
  return String(value).replace(
    /[&<>"']/g,
    (c) =>
      ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" })[
        c
      ],
  );
}
function markdownEngine() {
  const parser = markdownit({html: false, breaks: false, linkify: false, typographer: false, maxNesting: 20});
  // Remote images never load implicitly; keep the existing http(s)-only policy.
  parser.disable("image");
  parser.validateLink = (url) => /^https?:\/\//i.test(url);
  parser.renderer.rules.link_open = (tokens, i, options, env, renderer) => {
    tokens[i].attrSet("target", "_blank");
    tokens[i].attrSet("rel", "noopener noreferrer");
    return renderer.renderToken(tokens, i, options);
  };
  parser.renderer.rules.fence = parser.renderer.rules.code_block = (tokens, i) =>
    '<div class="code-block"><div class="code-head"><span>' + esc(tokens[i].info.trim()) +
    '</span><button class="copy-code" aria-label="复制代码">复制代码</button></div><pre><code>' +
    esc(tokens[i].content.replace(/\n$/, "")) + '</code></pre></div>';
  parser.renderer.rules.table_open = () => '<div class="table-frame"><div class="table-wrap" tabindex="0" role="region" aria-label="表格"><table>\n';
  parser.renderer.rules.table_close = () => '</table></div><p class="table-hint"></p></div>\n';
  parser.renderer.rules.th_open = (tokens, i, options, env, renderer) => {
    tokens[i].attrSet("scope", "col");
    return renderer.renderToken(tokens, i, options);
  };
  return parser;
}
function md(src) {
  const text = String(src || "").replace(/\r\n?/g, "\n");
  const plain = () => '<div class="md-plain">' + esc(text) + '</div>';
  if (text.length > 128 * 1024 || text.split("\n").length > 2000) return plain();
  const parser = md.engine || (md.engine = markdownEngine());
  const env = {}, tokens = parser.parse(text, env), pending = [...tokens];
  let count = 0, cells = 0;
  while (pending.length) {
    const token = pending.pop();
    if (++count > 8192) return plain();
    if ((token.type === "td_open" || token.type === "th_open") && ++cells > 2048) return plain();
    if (token.children) {
      if (count + pending.length + token.children.length > 8192) return plain();
      pending.push(...token.children);
    }
  }
  const output = parser.renderer.render(tokens, parser.options, env);
  let tags = 0;
  for (let i = 0; i < output.length; i++)
    if (output[i] === "<" && ++tags > 8192) return plain();
  return output;
}
/* Keep unchanged blocks, selections, focused controls and horizontal scroll
 * containers alive while only the growing text is patched. Never replace the
 * whole response at item completion. Both trees contain escaped Markdown only. */
function patchMarkdown(parent, next) {
  let current = parent.firstChild;
  for (const fresh of [...next.childNodes]) {
    if (!current) { parent.append(fresh); continue; }
    const following = current.nextSibling;
    if (!current.isEqualNode(fresh)) {
      if (current.nodeType !== fresh.nodeType || current.nodeName !== fresh.nodeName)
        current.replaceWith(fresh);
      else if (current.nodeType === 3) current.nodeValue = fresh.nodeValue;
      else {
        for (const attr of [...current.attributes])
          if (!fresh.hasAttribute(attr.name)) current.removeAttribute(attr.name);
        for (const attr of [...fresh.attributes])
          if (current.getAttribute(attr.name) !== attr.value) current.setAttribute(attr.name, attr.value);
        patchMarkdown(current, fresh);
      }
    }
    current = following;
  }
  while (current) { const following = current.nextSibling; current.remove(); current = following; }
}
function renderStream(item) {
  clearTimeout(item.renderTimer); item.renderTimer = null;
  if (item.renderedText === item.text) return;
  patchMarkdown(item.target, mdBlock(item.text));
  refreshTableScroll(item.target);
  item.renderedText = item.text;
}
function scheduleStream(turn, item) {
  if (item.renderTimer) return;
  item.renderTimer = setTimeout(() => {
    item.renderTimer = null;
    if (store.turn !== turn || item.done) return;
    renderStream(item);
    if (store.curThreadId === turn.threadId) scrollBottom();
  }, item.text.length > 65536 ? 240 : item.text.length > 16384 ? 120 : 60);
}

function mdBlock(text) {
  const node = el("div", "md");
  node.innerHTML = md(text);
  for (const table of node.querySelectorAll(".table-wrap")) uiAttr(table, "aria-label", () => tr("表格"));
  for (const hint of node.querySelectorAll(".table-hint")) uiText(hint, () => tr("横向滑动查看更多列"));
  for (const button of node.querySelectorAll(".copy-code")) {
    uiText(button, () => tr("复制代码"));
    uiAttr(button, "aria-label", () => tr("复制代码")); uiAttr(button, "title", () => tr("复制代码"));
  }
  return node;
}

function updateTableScroll(wrap) {
  const frame = wrap.parentElement;
  const width = desktop.matches ? 0 : wrap.clientWidth;
  const remaining = width ? wrap.scrollWidth - width : 0;
  if (remaining <= 1) {
    delete frame.dataset.tableScroll;
    return;
  }
  const position = wrap.scrollLeft <= 1 ? "start" : wrap.scrollLeft >= remaining - 1 ? "end" : "middle";
  if (frame.dataset.tableScroll !== position) frame.dataset.tableScroll = position;
}
function refreshTableScroll(root = elms.threadContent) {
  if (!root.isConnected) return;
  for (const wrap of root.querySelectorAll(".table-wrap")) updateTableScroll(wrap);
}
elms.threadContent.addEventListener("scroll", (event) => {
  if (event.target.classList?.contains("table-wrap")) updateTableScroll(event.target);
}, {capture:true, passive:true});

/* Scrolling follows the user's position before each chunk; at most one frame is queued. */
function nearBottom() {
  return (
    elms.conv.scrollHeight - elms.conv.scrollTop - elms.conv.clientHeight < 90
  );
}
function updateScrollBtn() {
  elms.btnScroll.hidden = !store.curThreadId || nearBottom();
}
function scrollBottom(force = false) {
  if (force) store.follow = true;
  if (store.scrollFrame) return;
  store.scrollFrame = requestAnimationFrame(() => {
    store.scrollFrame = null;
    if (store.follow) {
      elms.conv.scrollTop = elms.conv.scrollHeight;
      store.lastScrollTop = elms.conv.scrollTop;
    }
    updateScrollBtn();
  });
}
elms.conv.addEventListener(
  "scroll",
  () => {
    const top = elms.conv.scrollTop;
    // Growing content can move the bottom before the queued frame runs. Only
    // upward scrolling leaves follow mode; delayed layout must not cancel it.
    store.follow = nearBottom() || (store.follow && top >= store.lastScrollTop);
    store.lastScrollTop = top;
    updateScrollBtn();
  },
  { passive: true },
);
elms.btnScroll.onclick = () => scrollBottom(true);
/* One observer for the two layout boxes, never for individual messages. The
 * footer's border box includes notices, attachments, wrapped hints and safe area.
 * Its height only changes bottom padding; reading older messages keeps its anchor. */
if (typeof ResizeObserver === "function") {
  let footerHeight = 0, conversationWidth = 0;
  const conversationResize = new ResizeObserver((entries) => {
    for (const entry of entries) {
      const box = entry.borderBoxSize?.[0];
      if (entry.target === elms.composerWrap) {
        const height = Math.ceil(box?.blockSize ?? entry.target.offsetHeight);
        if (height && height !== footerHeight) {
          footerHeight = height;
          elms.main.style.setProperty("--composer-height", height + "px");
        }
      } else {
        const width = Math.ceil(box?.inlineSize ?? entry.target.offsetWidth);
        if (width && width !== conversationWidth) {
          conversationWidth = width;
          autosize();
          refreshTableScroll();
        }
      }
    }
    if (store.curThreadId && !elms.main.classList.contains("plugins-open")) scrollBottom();
  });
  conversationResize.observe(elms.composerWrap, { box: "border-box" });
  conversationResize.observe(elms.conv, { box: "border-box" });
}
let toastTimer;
function navigationFailure(title, error) {
  if (elms.tokenGate.open) return;
  if (elms.main.matches(".plugins-open,.library-open,.history-open,.apps-open")) {
    toast(() => tr(title) + "：" + tr(error.message));
  } else {
    taskNotice(store.curThreadId, () => tr(title), () => tr(error.message));
  }
}
function toast(text) {
  const node = $("#toast");
  uiText(node, text);
  node.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => (node.hidden = true), 6000);
}
function announce(text) {
  uiText($("#announcer"), text);
}

/* Native dialogs provide focus trapping, Escape and restoration to the opener. */
const desktop = matchMedia("(min-width: 768px)");
const compact = matchMedia("(max-width: 640px)");
compact.addEventListener("change", () => {
  autosize();
  syncSettings();
});
window.addEventListener("resize", () => {
  autosize();
  if (typeof ResizeObserver !== "function") refreshTableScroll();
}, { passive: true });
function syncViewport() {
  // Mobile browsers may resize only the visual viewport when the keyboard opens.
  const viewport = window.visualViewport;
  if (!viewport || viewport.scale !== 1) return;
  document.documentElement.style.setProperty(
    "--viewport-height",
    viewport.height + "px",
  );
  document.documentElement.classList.toggle(
    "short-viewport",
    viewport.height < 500,
  );
  autosize();
}
window.visualViewport?.addEventListener("resize", syncViewport, {
  passive: true,
});
syncViewport();
function closeSidebarMobile() {
  elms.sidebar.classList.remove("open");
  elms.sidebarScrim.hidden = true;
  elms.main.inert = false;
  $("#btn-menu").setAttribute("aria-expanded", "false");
}
function openSidebarMobile() {
  elms.sidebar.classList.add("open");
  elms.sidebarScrim.hidden = false;
  elms.main.inert = true;
  $("#btn-menu").setAttribute("aria-expanded", "true");
  requestAnimationFrame(() => {
    if (elms.sidebar.classList.contains("open"))
      $("#btn-sidebar-close").focus();
  });
}
$("#btn-menu").onclick = openSidebarMobile;
$("#btn-sidebar-close").onclick = () => {
  if (desktop.matches) {
    elms.app.classList.add("sb-collapsed");
    storage("localStorage", "gw-sidebar", "collapsed");
    $("#btn-sidebar-open").focus();
  } else {
    closeSidebarMobile();
    $("#btn-menu").focus();
  }
};
$("#btn-sidebar-open").onclick = () => {
  elms.app.classList.remove("sb-collapsed");
  storage("localStorage", "gw-sidebar", "expanded");
  $("#btn-sidebar-close").focus();
};
elms.sidebarScrim.onclick = closeSidebarMobile;
desktop.addEventListener("change", () => {
  closeSidebarMobile();
  syncSettings();
});
/* The collapsed rail is the desktop default (index.html restores an explicit "expanded" before first
 * paint). The old gw-sb-collapsed key is dropped so earlier choices do not hide the new default. */
storage("localStorage", "gw-sb-collapsed", null);
document.addEventListener("keydown", (event) => {
  if (!elms.sidebar.classList.contains("open")) return;
  if (event.key === "Escape") {
    closeSidebarMobile();
    $("#btn-menu").focus();
  }
  if (event.key === "Tab") {
    const focusable = all("button, a", elms.sidebar).filter(
      (n) => n.getClientRects().length,
    );
    const first = focusable[0],
      last = focusable[focusable.length - 1];
    if (event.shiftKey && document.activeElement === first) {
      event.preventDefault();
      last.focus();
    } else if (!event.shiftKey && document.activeElement === last) {
      event.preventDefault();
      first.focus();
    }
  }
});
function showDialog(dialog) {
  closeSidebarMobile();
  // Let native dialog restoration return to a visible control on small screens.
  if (!desktop.matches && elms.sidebar.contains(document.activeElement))
    $("#btn-menu").focus();
  if (!dialog.open) dialog.showModal();
}
for (const dialog of [elms.settingsDialog, elms.searchDialog, $("#thread-dialog")])
  dialog.addEventListener("click", (event) => {
    const rect = dialog.getBoundingClientRect();
    if (
      event.target === dialog &&
      (event.clientX < rect.left ||
        event.clientX > rect.right ||
        event.clientY < rect.top ||
        event.clientY > rect.bottom)
    )
      dialog.close();
  });
for (const dialog of [elms.settingsDialog, elms.searchDialog])
  dialog.addEventListener("close", () => {
    if (
      !desktop.matches &&
      !elms.tokenGate.open &&
      (document.activeElement === document.body ||
        elms.sidebar.contains(document.activeElement))
    )
      $("#btn-menu").focus();
  });
elms.tokenGate.addEventListener("cancel", (event) => event.preventDefault());
function setPanel(name, focus = false) {
  elms.settingsDialog.dataset.view = "detail";
  all(".settings-tab").forEach((tab) => {
    const selected = tab.dataset.panel === name;
    tab.setAttribute("aria-selected", String(selected));
    tab.tabIndex = selected ? 0 : -1;
    if (selected && focus) tab.focus();
  });
  all('[role="tabpanel"]', elms.settingsDialog).forEach(
    (panel) => (panel.hidden = panel.id !== "panel-" + name),
  );
  $(".settings-panels").scrollTop = 0;
  if (compact.matches && elms.settingsDialog.open) {
    const heading=$("#panel-"+name+" h3");
    heading.tabIndex=-1;heading.focus({preventScroll:true});
  }
  elms.settingsDialog.dispatchEvent(new Event("settingspanelchange"));
  if (name === "hardware") void checkHardware();
}
// Only a confirmed row can transmit a request or start a DO pulse.
let hardwareRequest;
const outputWarnings = new Map(); // DO name -> unresolved result, for this page only
function setHardwareBusy(busy) {
  $("#btn-hardware-check").disabled = busy;
  for (const button of all("#hardware-results button"))
    button.disabled = busy || button.dataset.testable !== "true";
}
function finishHardwareRequest(request) {
  if (hardwareRequest !== request) return;
  hardwareRequest = null;
  setHardwareBusy(false);
}
function serialResult(result) {
  if (result.status === "ok" && Number.isInteger(result.value))
    return tr("收发通过 · 寄存器值 ") + result.value;
  if (result.status === "exception")
    return tr("收到从站异常响应，异常码 ") + result.exception;
  const reasons = {busy:"串口使用中，未发送点检请求", owner_unknown:"无法确认串口占用，未发送，请刷新状态", timeout:"未收到从站应答",
    cooldown:"请稍后重试，本次未发送", echo:"仅收到本机回显", crc:"应答 CRC 校验失败", invalid:"从站应答不匹配",
    io_error:"串口收发失败", unavailable:"串口不可用，未发送", restore_failed:"无法确认串口已恢复，请检查接口"};
  return tr(reasons[result.status] || "未确认点检结果，请检查接口。");
}
function digitalLevel(level) {
  return tr(level === true ? "高电平（1）" : level === false ? "低电平（0）" : "无法读取");
}
function outputResult(result) {
  if (result.status === "ok") return digitalLevel(result.level) + tr(" · 回读通过，已恢复");
  if (result.status === "test_failed") return digitalLevel(result.level) + tr(" · 点检失败，已恢复");
  const reasons = {busy:"输出使用中，未切换", changed:"电平已变化，请刷新后重试",
    unavailable:"输出不可用，未切换", restore_failed:"无法确认已恢复，请立即检查输出并刷新状态"};
  return tr(reasons[result.status] || "点检结果未知，请立即检查输出");
}
async function testHardwarePort(name, item, text, button, level) {
  if (hardwareRequest || button.disabled) return;
  const output = typeof level === "boolean";
  const message = output
    ? name + " · " + digitalLevel(level) + " → " + digitalLevel(!level) + "\n" +
      tr("将实际切换输出，2 秒后自动恢复原电平。请确认已隔离外接负载，且没有其他程序控制此输出。")
    : name + " · " + tr("确认只接入了临时测试从站？") + "\n" +
      tr("按 9600、8N1 向站号 1 发送一次 03 请求，读取地址 0 的一个保持寄存器。点检后请断开测试从站。");
  if (!window.confirm(message)) return;
  const request = hardwareRequest = new AbortController();
  setHardwareBusy(true);
  item.dataset.state = "checking";
  // The gateway can finish the pulse even if the browser loses the reply.
  if (output) outputWarnings.set(name, "unknown");
  uiText(text, output ? "正在点检，2 秒后自动恢复…" : "正在点检…");
  try {
    let result;
    try {
      const path = output ? "/api/settings/hardware/do" : "/api/settings/hardware/serial";
      const body = output ? {port:name,expected:level} : {port:name};
      result = await api(path, {method:"POST", signal:request.signal, timeoutMs:5000,
        headers:{"Content-Type":"application/json", "X-GW-Setup":"1"}, body:JSON.stringify(body)});
    } catch (error) {
      result = error.status === 409 ? error.detail : null;
    }
    if (request.signal.aborted) return;
    if (!result || (result.port !== name && result.status !== "checking")) result = {};
    if (output && ["ok","test_failed"].includes(result.status) && result.level !== level) result = {};
    const busy = result.status === "checking" || result.status === "busy" || result.status === "cooldown";
    if (!output && Number.isInteger(result.retryAfterMs) && result.retryAfterMs > 0) {
      button.dataset.testable = "false";
      setTimeout(() => {
        button.dataset.testable = "true";
        button.disabled = !!hardwareRequest;
      }, result.retryAfterMs);
    }
    const restored = result.status === "ok" || result.status === "test_failed";
    if (!busy && (result.status === "owner_unknown" || (output && !restored))) button.dataset.testable = "false";
    if (output) {
      if (restored || busy || result.status === "changed" || result.status === "unavailable")
        outputWarnings.delete(name);
      else if (result.status === "restore_failed") outputWarnings.set(name, result.status);
      if (outputWarnings.has(name)) text.setAttribute("role", "alert");
    }
    const time = Number.isFinite(result.sampledAtMs) ? new Date(result.sampledAtMs) : null;
    const passed = result.status === "ok" && (output || Number.isInteger(result.value));
    item.dataset.state = busy ? "busy" : passed ? "ok" : "error";
    uiText(text, () => (result.status === "checking" ? tr("已有接口正在点检") :
      output ? outputResult(result) : serialResult(result)) +
      (time ? " · " + time.toLocaleTimeString(uiLocale(), {hour12:false}) : ""));
  } finally {
    finishHardwareRequest(request);
  }
}
function serialRow({name, state}) {
  const item = el("div", "setting-row"), text = el("p");
  const states = {detected:"已识别", busy:"使用中", missing:"未检测到", denied:"无读写权限",
    invalid:"节点异常", unreadable:"无法读取", owner_unknown:"无法确认串口占用"};
  item.dataset.state = state === "busy" || state === "detected" ? state : "error";
  uiText(text, states[state] || "状态未知");
  item.append(el("strong", "", name), text);
  addHardwareButton(name, item, text, state === "detected");
  return item;
}
function addHardwareButton(name, item, text, enabled, level) {
  text.setAttribute("role", "status");
  const button = el("button", "settings-action", () => tr("点检"));
  button.type = "button";
  button.dataset.testable = String(enabled);
  uiAttr(button, "aria-label", () => tr("点检") + " " + name);
  button.onclick = () => testHardwarePort(name, item, text, button, level);
  item.append(button);
}
async function checkHardware() {
  const status = $("#hardware-status"), results = $("#hardware-results");
  if (hardwareRequest && !hardwareRequest.signal.aborted) return;
  const request = hardwareRequest = new AbortController();
  setHardwareBusy(true);
  // Only missing channels need a notice above the rows. A failed read has no rows.
  const warningText = (points = []) => Array.from(outputWarnings, ([name, reason]) =>
    points.some(point => point.direction === "output" && point.name === name)
      ? "" : " " + name + " · " + outputResult({status:reason})).join("");
  status.classList.remove("message-error");
  uiText(status, () => tr("正在读取…") + (results.hidden ? warningText() : ""));
  try {
    const snapshot = await api("/api/settings/hardware", {signal:request.signal, timeoutMs:5000});
    if (request.signal.aborted) return;
    const {serial, digital, sampledAtMs} = snapshot;
    if (!Array.isArray(serial) || !Array.isArray(digital) || !Number.isFinite(sampledAtMs))
      throw new Error("网关响应格式异常");
    $("#hardware-serial").replaceChildren(...serial.map(serialRow));
    uiText($("#hardware-serial-note"), serial.length
      ? "点检时接入临时 Modbus RTU 从站，完成后断开。9600 · 8N1 · 站号 1 · 功能码 03 · 地址 0"
      : snapshot.serialMappingStatus === "invalid" ? "串口映射无效。" : "未读取到串口映射。");
    $("#hardware-digital").hidden = !digital.length;
    $("#hardware-digital-note").hidden = !!digital.length;
    for (const [id, direction] of [["di","input"], ["do","output"]]) {
      const channels = digital.filter(point => point.direction === direction);
      $("#hardware-" + id).replaceChildren(...channels.map(({name, level, checking, restoreFailed, original}) => {
        const row = el("div", "setting-row");
        row.dataset.state = checking ? "checking" : level === true ? "high" : level === false ? "low" : "error";
        const text = el("p", "", () => checking ? tr("正在点检，请稍后刷新") : digitalLevel(level));
        row.append(el("strong", "", name), text);
        if (direction === "output") {
          if (restoreFailed) outputWarnings.set(name, "restore_failed");
          else if (!checking && typeof level === "boolean") outputWarnings.delete(name);
          const warning = outputWarnings.get(name);
          addHardwareButton(name, row, text, !checking && !warning && typeof level === "boolean", level);
          if (warning && !checking) {
            row.dataset.state = "error";
            text.setAttribute("role", "alert");
            uiText(text, () => restoreFailed
              ? digitalLevel(level) + tr(" · 恢复未确认，原电平为") + digitalLevel(original)
              : outputResult({status:warning}));
          }
        }
        return row;
      }));
    }
    results.hidden = false;
    uiText(status, () => tr("最近读取 ") + new Date(sampledAtMs).toLocaleTimeString(uiLocale(), {hour12:false}) +
      warningText(digital));
  } catch (_) {
    if (request.signal.aborted) return;
    results.hidden = true;
    status.classList.add("message-error");
    uiText(status, () => tr("接口状态读取失败，请重试。") + warningText());
  } finally {
    finishHardwareRequest(request);
  }
}
$("#btn-hardware-check").onclick = checkHardware;
elms.settingsDialog.addEventListener("close", () => {
  hardwareRequest?.abort();
  $("#hardware-results").hidden = true;
});
function syncModelEntry() {
  const threadId = store.curThreadId;
  const current = store.threads.find(thread => thread.id === threadId);
  const view = store.views.get(threadId);
  if (view && current?.model) view.recordedModel = current.model;
  const model = store.setup?.model || store.deviceStatus?.model;
  const name = current?.model || view?.recordedModel || "", node = $("#thread-model"), fallback = $("#model-fallback");
  if (node.textContent !== name) node.textContent = name;
  node.hidden = !name; fallback.hidden = !!name;
  const text = store.curThreadId ? tr("模型未记录") : model?.model || tr("配置模型");
  if (fallback.textContent !== text) fallback.textContent = text;
  uiAttr($("#btn-model"), "title", () => ((name ? tr("会话记录的模型：") + name : store.curThreadId ? tr("此历史未提供模型信息") : tr("新会话默认模型：") + text) + tr("；打开模型服务设置")));
  $("#btn-thread-options").hidden = !store.curThreadId;
}
$("#btn-model").onclick = () => {
  setPanel("ai"); showDialog(elms.settingsDialog); syncSettings(); loadSetup();
};
let speechModule;
$("#btn-dictate").onclick = async () => {
  try {
    if (!speechModule) speechModule = import("/speech.js?v=20261126-appflow1")
      .then(module => module.init({el, store, elms, showDialog, autosize, toast, tr, uiText, uiAttr}));
    const open = await speechModule;
    if (!elms.input.disabled) open();
  } catch (_) { speechModule = null; toast(() => (tr("语音功能加载失败，请重试"))); }
};
function modelHealth() {
  const status = store.deviceStatus || {}, model = store.setup?.model || status.model;
  const health = store.setup?.codex || status.codex || {};
  const proxy = store.setup?.recovery?.proxy, probe = store.setup?.modelTest;
  const pending = !!(health.restartPending ||
    (model?.source === "gateway" && model.revision !== health.appliedRevision) ||
    (Number.isSafeInteger(proxy?.revision) && Number.isSafeInteger(health.appliedProxyRevision) &&
      proxy.revision !== health.appliedProxyRevision));
  const connected = ["ready", "turn_running"].includes(store.connState);
  const call = !pending && connected ? health.modelCall : "unknown";
  const tested = probe?.status === "ok" && !probe.stale && probe.revision === model?.revision &&
    (!Number.isSafeInteger(proxy?.revision) || probe.proxyRevision === proxy.revision);
  return {pending, connected, call, tested};
}

function syncSettings() {
  syncModelEntry();
  const set = (id, value) => {
    const node = $("#" + id);
    value = tr(value);
    if (node.textContent !== value) node.textContent = value;
  };
  set("settings-conn", store.transport
    ? tr("已连接到设备，本地设置可用")
    : store.transportError
      ? tr("已断开，正在自动重连")
      : tr("正在连接"));
  set("tb-conn",
    !store.transport && store.transportError
      ? tr("当前状态未知（实时连接已断开）")
      : {
          ready: tr("就绪"),
          turn_running: tr("正在执行任务"),
          init: tr("正在连接 Codex"),
          dead: tr("未连接，正在等待服务恢复"),
        }[store.connState]);
  if (!elms.settingsDialog.open) return;
  $("#btn-clear-token").disabled = !store.authRequired;
  $("#btn-save-access-token").disabled = accessTokenPending || !store.authRequired || !store.token;
  set("settings-auth-mode", !store.authRequired ? tr("未启用访问口令")
    : !store.token ? tr("未登录")
      : storage("localStorage", "gw_token") === store.token
        ? tr("此浏览器已记住口令")
        : tr("本次浏览会话已登录"));
  const choice = store.themeChoice;
  all("[data-theme-choice]").forEach((button) =>
    button.setAttribute(
      "aria-pressed",
      String(button.dataset.themeChoice === choice),
    ),
  );
  all("[data-send-choice]").forEach((button) =>
    button.setAttribute("aria-pressed", String(button.dataset.sendChoice === store.sendChoice)),
  );
  const status = store.deviceStatus || {}, net = status.net || {},
    modem = status.modem || {}, wan = net.wan || {}, led = status.led || {};
  const model = store.setup?.model || status.model,
    health = store.setup?.codex || status.codex || {},
    stale = store.transportError || (status.sampledAt && Date.now() / 1000 - status.sampledAt > 20);
  const wanChecked = wan.checked ?? wan.managed;
  set("ready-network", stale ? tr("状态可能已过期，请检查本地连接或重新检查")
    : !status.sampledAt ? tr("正在检测网络…")
      : wan.internetOnline ? tr("外网探测通过") : !wan.hasDefaultRoute && wanChecked
        ? tr("没有外网出口，请配置网络") : tr("外网尚未验证，请检查网络与 DNS"));
  set("ready-model", !model ? tr("配置状态尚未读取") : model.invalid ? tr("配置文件无效，需要修复")
    : !model.configured ? tr("尚未配置模型") : model.model + tr(" · 已配置"));
  set("ready-codex", health.restartPending ? tr("设置已保存，等待当前任务结束后重连")
    : health.serviceMessage || (store.connState === "ready" ? tr("本地服务已启动") : ""));
  const verification = modelHealth();
  set("ready-call", verification.pending ? tr("新配置尚未应用，等待 Codex 重连后验证")
    : verification.connected && ["ok", "failed"].includes(verification.call) && health.modelMessage ? tr(health.modelMessage)
    : verification.tested ? tr("基础流式连接测试通过，实际对话尚待验证")
    : tr("尚未验证模型调用；服务启动不代表模型可用"));
  set("model-call-result", $("#ready-call").textContent);
  const iface = wan.activeInterface;
  const connectionName = /^wl/.test(iface) ? tr("Wi-Fi")
    : /^(usb|wwan|rmnet|ppp)/.test(iface) ? tr("移动网络")
    : /^(eth|en)/.test(iface) ? tr("有线网络")
    : /^wg/.test(iface) ? tr("加密隧道") : "";
  set("settings-wan", iface
    ? tr("当前上网：") + [connectionName, iface].filter(Boolean).join(" · ")
    : tr("当前上网方式未确认"));
  const staleNetwork = store.transportError || !status.sampledAt || Date.now() / 1000 - status.sampledAt > 20;
  set("settings-internet", staleNetwork ? tr("连接状态待刷新") : wanChecked
    ? wan.internetOnline ? tr("互联网可用") : tr("暂时无法访问互联网") : tr("互联网状态未检测"));
  const management = $("#network-management-address");
  management.textContent = location.host; management.href = location.origin + "/";
  const registration = {REGISTERED:tr("已注册"),UNREGISTERED:tr("未注册"),SEARCHING:tr("搜索中")}[modem.registration]
    || modem.registration || tr("注册状态未知");
  const modemError = {"PDP activation rejected":tr("PDP 激活被拒绝")}[modem.error] || modem.error;
  set("settings-modem-detail", !modem.available ? tr("模组不可用")
    : ["SIM " + (modem.sim || tr("未知")), registration,
        Number.isFinite(modem.csq) ? modem.csq + " dBm" : null,
        modemError ? tr("故障：") + modemError : null].filter(Boolean).join(" · "));
  const ifs = Array.isArray(net.ifs) ? net.ifs.filter((entry) => entry?.name && entry.name !== "lo") : [];
  const interfaceUse = {br0:tr("现场网桥"),wg0:tr("加密隧道"),"vxlan-lb":tr("现场数据通道"),p2p0:tr("Wi-Fi 热点"),usb1:tr("移动网络"),wlan0:tr("Wi-Fi")};
  const rows = ifs.slice(0, 16).map((entry) => [String(entry.name) + (interfaceUse[entry.name] ? " · " + interfaceUse[entry.name] : ""),
    (entry.state === "up" ? tr("已连接") : entry.state === "down" ? tr("未连接") : tr("状态未知"))
      + " · " + (entry.ip || (["br0","vxlan-lb"].includes(entry.name) ? tr("透明转发可不分配地址") : tr("无 IPv4 地址")))]);
  const signature = JSON.stringify(rows);
  if (signature !== store.interfaceSignature) {
    store.interfaceSignature = signature;
    $("#settings-interfaces").replaceChildren(...(rows.length ? rows : [[tr("暂无接口数据"), ""]])
      .map(([name, state]) => {
        const row = el("li");
        row.append(el("span", "", name), el("span", "", state));
        return row;
      }));
  }
  set("settings-host", net.host || tr("设备名暂不可用"));
  const uptime = Number.isFinite(net.uptime) ? Math.max(0, Math.floor(net.uptime)) : null;
  const duration = uptime === null ? tr("运行时间未知")
    : (uptime >= 86400 ? Math.floor(uptime / 86400) + tr(" 天 ") : "")
      + Math.floor(uptime % 86400 / 3600) + tr(" 小时 ")
      + Math.floor(uptime % 3600 / 60) + tr(" 分钟");
  set("settings-runtime", duration + (Number.isFinite(net.load1) ? tr(" · 1 分钟负载 ") + net.load1.toFixed(2) : ""));
  const mem = net.mem || {}, disk = net.storage || {};
  set("settings-capacity", (mem.availKb > 0 && mem.totalKb > 0
    ? tr("内存可用 ") + Math.round(mem.availKb / 1024) + " / " + Math.round(mem.totalKb / 1024) + " MB"
    : tr("内存未知")) + (Number.isFinite(disk.availBytes) && Number.isFinite(disk.totalBytes)
      ? tr(" · 存储可用 ") + (disk.availBytes / 1073741824).toFixed(1) + " / "
        + (disk.totalBytes / 1073741824).toFixed(1) + " GB" : ""));
  set("settings-led", led.hwManaged ? tr("自动管理中") : led.mode === "gpio_error" ? tr("GPIO 不可用") : tr("虚拟状态"));
  const sampled = Number(status.sampledAt);
  set("settings-sampled", sampled > 0
    ? ((store.transportError || Date.now() / 1000 - sampled > 20) ? tr("状态可能已过期 · ") : tr("最近采样 "))
      + new Date(sampled * 1000).toLocaleTimeString(uiLocale(), { hour12: false })
    : tr("等待首次采样"));
  set("settings-version", (status.version ? "v" + status.version + " · " : "")
    + "build " + (status.build || "0.3.10-20261222"));
  $(".settings-tabs").setAttribute(
    "aria-orientation",
    "vertical",
  );
  if (elms.settingsDialog.open) store.renderSetupOverview?.();
}
$("#btn-settings").onclick = () => {
  setPanel("general");
  if (compact.matches) elms.settingsDialog.dataset.view = "menu";
  showDialog(elms.settingsDialog);
  syncSettings();
  loadSetup();
};
$("#btn-settings-back").onclick = () => {
  elms.settingsDialog.dataset.view = "menu";
  $('.settings-tab[aria-selected="true"]').focus();
};
$("#btn-settings-close").onclick = () => elms.settingsDialog.close();
all(".settings-tab").forEach(
  (tab) => (tab.onclick = () => setPanel(tab.dataset.panel)),
);
$(".settings-tabs").addEventListener("keydown", (event) => {
  const tabs = all(".settings-tab"),
    index = tabs.indexOf(document.activeElement);
  if (index < 0) return;
  const direction = { ArrowRight: 1, ArrowDown: 1, ArrowLeft: -1, ArrowUp: -1 }[
    event.key
  ];
  if (direction || event.key === "Home" || event.key === "End") {
    event.preventDefault();
    const next =
      event.key === "Home"
        ? 0
        : event.key === "End"
          ? tabs.length - 1
          : (index + direction + tabs.length) % tabs.length;
    setPanel(tabs[next].dataset.panel, true);
  }
});
function applyTheme() {
  const choice = store.themeChoice;
  document.documentElement.dataset.theme =
    choice === "light" || choice === "dark"
      ? choice
      : matchMedia("(prefers-color-scheme: dark)").matches
        ? "dark"
        : "light";
}
all("[data-theme-choice]").forEach(
  (button) =>
    (button.onclick = () => {
      store.themeChoice = button.dataset.themeChoice;
      storage(
        "localStorage",
        "gw-theme",
        button.dataset.themeChoice === "system"
          ? null
          : button.dataset.themeChoice,
      );
      applyTheme();
      syncSettings();
    }),
);
all("[data-send-choice]").forEach((button) =>
  (button.onclick = () => {
    store.sendChoice = button.dataset.sendChoice;
    storage("localStorage", "gw-send-key", store.sendChoice);
    syncSettings();
    syncInput();
  }),
);
matchMedia("(prefers-color-scheme: dark)").addEventListener(
  "change",
  applyTheme,
);
applyTheme();
$("#btn-refresh-status").onclick = async (event) => {
  const button = event.currentTarget;
  button.disabled = true;
  $("#settings-error").hidden = true;
  const ok = await refreshTelemetry();
  await loadSetup();
  button.disabled = false;
  if (!ok && !elms.tokenGate.open) {
    uiText($("#settings-error"), () => (tr("刷新失败，以下可能是旧数据。请检查到网关的网络后重试。")));
    $("#settings-error").hidden = false;
  }
};
/* Settings forms do not participate in the initial chat parse. */
let setupModule;
let pluginsModule;
let libraryModule;
let cardsModule;
async function continueCardConversation(view,{id,requestId,message}) {
  if(!message||store.curThreadId!==view.id||store.views.get(view.id)!==view||!view.loaded||view.refreshing||store.sending||store.deleting||store.turn||store.connState!=="ready"||!store.transport||store.reconciling||elms.tokenGate.open)return false;
  const epoch=store.authEpoch,revision=store.connRevision;let optimistic;
  store.sending=true;store.notices.delete(view.id);updateBanner();syncInput();
  try{
    optimistic=messageRow(view.node,"user",message);store.outgoingThreadId=view.id;scrollBottom(true);
    const result=await post("/api/threads/"+encodeURIComponent(view.id)+"/turns",{text:message,cardEvent:{id,requestId},timeZone:turnZone()});
    if(epoch!==store.authEpoch)return false;
    acknowledgeTurn(view.id,result.turn?.id,revision);
    return true;
  }catch(error){
    if(epoch!==store.authEpoch)return false;
    store.outgoingThreadId=null;
    const rejected=error.detail?.turnRejected===true;
    if(!rejected&&store.turn?.threadId===view.id){taskNotice(view.id,()=>tr("发送响应未确认"),()=>tr("卡片内容已保存，正在同步会话结果，请勿重复发送。"),true);return true;}
    if(optimistic){cleanupMedia(optimistic);optimistic.parentElement?.remove();}
    taskNotice(view.id,()=>tr("卡片内容已保存"),()=>rejected
      ? tr("未能继续对话。")+" "+tr(error.message)
      : tr("继续对话的结果未确认，请查看卡片记录和会话进展。"));return false;
  }finally{
    if(epoch===store.authEpoch){
      store.sending=false;
      if(store.turn?.threadId!==view.id)refreshDirtyHistory(view);
      syncInput();
    }
  }
}
async function loadCards() {
  if(!cardsModule)cardsModule=import("/cards.js?v=0.3.10-20261222").then(module=>{
    const cards=module.init({el,api,store,elms,tr,uiText,uiAttr,uiLocale,continueConversation:continueCardConversation,openHistory:route=>void historyTask(pages=>pages.navigate(route,true)),mountService:async(id,host,view)=>{
      const epoch=store.authEpoch;
      const task=await api("/api/plugins",{method:"POST",headers:{"Content-Type":"application/json","X-GW-Setup":"1"},body:JSON.stringify({action:"task.get",id})});
      if(epoch!==store.authEpoch||store.views.get(view.id)!==view||!host.isConnected)return;
      if(task.threadId!==view.id)throw new Error("本会话中没有该服务任务");
      await loadPlugins();
      if(epoch===store.authEpoch&&store.views.get(view.id)===view&&host.isConnected)await store.mountPluginTask?.(task,host);
    }});
    store.resetCards=cards.reset;store.activateCards=cards.activate;
    store.renderCardsLocale=cards.locale;
    store.resumeCards=()=>cards.activate(store.views.get(store.curThreadId));
    return cards;
  }).catch(error=>{cardsModule=null;throw error;});
  return cardsModule;
}
async function mountCards(view,cards) {
  view.cards=Array.isArray(cards)?cards:[];
  if(!view.cards.length&&!cardsModule)return;
  const epoch=store.authEpoch;
  try{const module=await loadCards();if(epoch===store.authEpoch&&store.views.get(view.id)===view)await module.mount(view,view.cards);}
  catch(error){if(epoch===store.authEpoch&&store.views.get(view.id)===view){view.cardsNode.hidden=false;view.cardsNode.replaceChildren(el("p","history-status",()=>tr("卡片加载失败：")+tr(error.message)));}}
}
async function refreshCards(view=store.views.get(store.curThreadId)) {
  if(!view)return;
  const epoch=store.authEpoch;
  try{const module=await loadCards();if(epoch===store.authEpoch&&store.views.get(view.id)===view)await module.refresh(view);}
  catch(error){if(epoch===store.authEpoch&&store.views.get(view.id)===view){view.cardsNode.hidden=false;view.cardsNode.replaceChildren(el("p","history-status",()=>tr("卡片加载失败：")+tr(error.message)));}}
}
async function loadPlugins() {
  if (!pluginsModule) pluginsModule = import("/plugins.js?v=0.3.10-20261222")
    .then(module => module.init({$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, filePicker, pickLibrary, uploadRequestId,
      openConversation:openPluginConversation, onTaskDeleted:forgetPluginTask, closeSidebarMobile, openHistory:openInstanceHistory,
      addReference:(ref, draft) => addHistoryReference(ref, true, draft), canReference:() => currentResources().length < 4, openAppCreation}));
  return pluginsModule;
}
async function syncPluginTask(view) {
  const epoch=store.authEpoch,task=view.pluginTask;
  if((view.cards||[]).some(card=>card.spec?.blocks?.some(block=>block.type==="service"&&block.taskId===task?.id))){view.pluginNode.hidden=true;return;}
  if(task?.deleted||store.deletedPluginTasks.has(task?.id)){view.pluginNode.hidden=false;view.pluginNode.replaceChildren(el("p","history-status",()=>tr("创建任务已删除，已安装插件、设备和采集仍保留。")));return;}
  if(!task?.id){view.pluginNode.hidden=true;return;}
  await loadPlugins();
  if(epoch!==store.authEpoch||store.views.get(view.id)!==view||store.curThreadId!==view.id||view.pluginTask!==task)return;
  try {await store.mountPluginTask?.(task,view.pluginNode);if(store.curThreadId===view.id)scrollBottom();}
  catch(error){if(epoch===store.authEpoch&&store.views.get(view.id)===view){view.pluginNode.hidden=false;view.pluginNode.replaceChildren(el("p","history-status",()=>tr("配置卡加载失败：")+tr(error.message)));}}
}
async function refreshPluginTaskView() {
  const view=store.views.get(store.curThreadId),epoch=store.authEpoch;
  if(!view?.pluginTask?.id||view.pluginTask.deleted)return;
  if(view.pluginTaskRequest){view.pluginTaskQueued=true;return;}
  view.pluginTaskRequest=true;
  try {
    const task=await api("/api/plugins",{method:"POST",headers:{"Content-Type":"application/json","X-GW-Setup":"1"},body:JSON.stringify({action:"task.get",id:view.pluginTask.id})});
    if(epoch!==store.authEpoch||store.views.get(view.id)!==view)return;
    view.pluginTask=task;await syncPluginTask(view);
  }catch(error){if(error.status===404&&epoch===store.authEpoch&&store.views.get(view.id)===view)forgetPluginTask(view.pluginTask.id);}
  finally{
    view.pluginTaskRequest=false;
    if(view.pluginTaskQueued){
      view.pluginTaskQueued=false;
      if(epoch===store.authEpoch&&store.views.get(store.curThreadId)===view)void refreshPluginTaskView();
    }
  }
}
async function loadLibrary() {
  if (!libraryModule) libraryModule = import("/library.js?v=0.3.10-20261222")
    .then(module => module.init({$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, closeSidebarMobile,
      validFileId, uploadRequestId, openThread:selectThread, openAppCreation,
      openTask:async id => {await (await loadPlugins())(); await store.showPluginTask?.(id);}}));
  return libraryModule;
}
async function pickLibrary(options) {return (await loadLibrary()).pick(options);}
/* Device history has hash routes (docs/91 §10.1): #/history and #/history/<id>?…
 * Entering pushes a browser entry; leaving through other pages drops the hash. */
let historyModule;
async function loadHistoryPages() {
  if (!historyModule) historyModule = import("/history.js?v=0.3.10-20261222")
    .then(module => module.init({$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, closeSidebarMobile, version:"0.3.10-20261222",
      addReference:(ref, draft) => addHistoryReference(ref, true, draft), canReference:() => currentResources().length < 4, openAppCreation}));
  return historyModule;
}
async function historyTask(task) {
  try {return await task(await loadHistoryPages());}
  catch (error) {historyModule = null; navigationFailure("历史数据加载失败", error);}
}
async function routeHash() {
  /* #/apps/<id>: one gateway app in the viewer (docs/96 §2) */
  const app = location.hash.match(/^#\/apps\/([0-9a-f]{32})$/);
  if (app) {openAppReference({id:app[1]}, null, location.hash); return;}
  store.leaveAppViewer?.();
  if (location.hash.startsWith("#/history")) {
    await historyTask(async pages => {const route = pages.parse(location.hash); if (route) await pages.show(route); else pages.navigate({kind:"list"}, false);});
    return;
  }
  const back = store.closeHistory?.();
  if (back === "plugins") {
    try {await (await loadPlugins())();}
    catch (error) {navigationFailure("插件加载失败",error);}
  }
  else if (back === "library") $("#btn-library").click();
}
async function openInstanceHistory(instanceId) {await historyTask(pages => pages.openInstance(instanceId));}
/* Device rows label their history entry before the history page is ever opened. */
function refreshHistoryState() {
  api("/api/history/status").then(status => {store.historyEnabled = status.state === "ready";}).catch(() => {});
}
window.addEventListener("hashchange", () => {if (!elms.tokenGate.open) void routeHash();});
/* Gateway apps (docs/95): its own page; the sidebar entry counts programs found unregistered. */
let appsModule, appsCountTimer;
async function resolveAppThread(app) {
  const active = store.views.get(store.curThreadId);
  if (active && (currentResources().some(ref => ref.kind === "app" && ref.id === app.id) ||
      [...active.node.querySelectorAll("[data-app-ref]")].some(node => node.dataset.appRef === app.id) ||
      [...(active.appCardMap?.keys() || [])].some(key => key.startsWith(app.id + ":")))) return active.id;
  const id = app.thread;
  if (typeof id !== "string" || !/^[A-Za-z0-9_-]{1,79}$/.test(id)) return null;
  if (id === store.curThreadId || store.threads.some(thread => thread.id === id)) return id;
  const view = getView(id);
  if (!view.loaded) {
    view.appSourceRead ||= loadHistory(view).finally(() => delete view.appSourceRead);
    await view.appSourceRead;
  }
  return view.loaded ? id : null;
}
async function loadApps() {
  if (!appsModule) appsModule = import("/apps.js?v=20261126-appflow1")
    .then(module => module.init({$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, closeSidebarMobile, openThread:selectThread, resolveAppThread, version:"0.3.10-20261222",
      create: {start:startAppCreation, canStart:canStartAppCreation, files:appCreationFiles, addLibrary:addAppCreationLibraryFiles,
        addFiles:files => {
          if (!store.uploadLimits?.chunkBytes) return [tr("附件上传暂不可用")];
          const errors = queueDraftFiles(files, appCreationFileOwner); pumpUploads(); return errors;
        }, removeFile:file => {
          store.files.set(appCreationFileOwner, appCreationFiles().filter(item => item !== file));
          releaseDraftFile(file, true);
        }, retryFile:file => {file.state = "queued"; pumpUploads();},
        chooseLibrary:async () => {
          const files = appCreationFiles();
          return pickLibrary({maxFiles:5-files.length, maxBytes:20*1024*1024-files.reduce((sum,file) => sum+file.size,0), target:"app"});
        }, chooseHistory:async () => (await loadHistoryPages()).pickReference({target:"app"}),
        chooseDevice:async ids => {await loadPlugins(); return store.pickPluginDevice?.(ids, {target:"app"});}},
      /* "在对话中修改": a new conversation with the app attached */
      editInConversation:ref => {selectThread(null); const error = addHistoryReference(ref, true); if (error) taskNotice(store.curThreadId, () => tr("未添加应用"), () => error);}}));
  return appsModule;
}
function appCreationFiles() {return store.files.get(appCreationFileOwner) || [];}
function addAppCreationLibraryFiles(selected) {
  const files = appCreationFiles(), known = new Set(files.map(file => file.id));
  const errors = [];
  for (const file of selected) {
    if (known.has(file.id)) continue;
    if (!validFileId(file.id) || file.available === false) {errors.push(tr("资料原件缺失或已损坏")); continue;}
    if (files.length >= 5 || files.reduce((sum,item) => sum+item.size,0)+file.size > 20*1024*1024) {
      errors.push(tr("附件已达数量或大小上限")); break;
    }
    files.push({...file, fromLibrary:true, state:"ready"}); known.add(file.id);
  }
  if (files.length) store.files.set(appCreationFileOwner, files);
  return errors;
}
function canStartAppCreation() {
  return !store.sending && !store.deleting && !store.dictating && !store.turn && store.transport &&
    !store.reconciling && !elms.tokenGate.open && store.connState === "ready" &&
    appCreationFiles().every(file => file.state === "ready");
}
async function startAppCreation(goal, references, onCreated) {
  const message = goal + "\n\n" + tr("请为当前网关创建应用。");
  if (new TextEncoder().encode(message).length > 16000 || message.includes("\0"))
    throw new Error("应用需求过长或包含空字符");
  if (!canStartAppCreation()) throw new Error("等待连接或附件就绪后再开始创建。");
  const epoch = store.authEpoch, files = appCreationFiles().slice();
  let thread;
  store.sending = true; syncInput();
  try {thread = (await post("/api/threads")).thread;}
  finally {if (epoch === store.authEpoch) {store.sending = false; syncInput();}}
  if (epoch !== store.authEpoch) return;
  const id = thread?.id;
  if (typeof id !== "string" || !/^[A-Za-z0-9_-]{1,79}$/.test(id)) throw new Error("无法创建会话");
  store.threads.unshift({...thread, title:goal.slice(0,70)});
  getView(id).loaded = true;
  store.files.delete(appCreationFileOwner);
  if (files.length) store.files.set(id, files);
  if (references.length) store.resources.set(id, references);
  store.draft.set(id, message);
  onCreated(id);
  selectThread(id);
  await doSend();
}
async function openAppCreation(source) {
  const epoch = store.authEpoch;
  try {const apps = await loadApps(); if (epoch === store.authEpoch) await apps.openCreate(source);}
  catch (error) {if (epoch === store.authEpoch) navigationFailure("应用页加载失败", error);}
}
/* Cards of gateway apps that Codex deployed or changed in this conversation (docs/96 §1). The module loads
 * only for conversations that have some; 403/404 (apps off, limited roles) leave the conversation as it is. */
let appCardsModule;
function loadAppCards() {
  if (!appCardsModule) appCardsModule = import("/app_cards.js?v=0.3.10-20261222")
    .then(module => {const cards = module.init({el, icon, api, store, tr, uiAttr, version:"20261126-appflow1", refresh:readAppCards, openApp:(id, trigger) => openAppReference({id}, trigger)}); store.placeAppCards = view => cards.place(view); return cards;})
    .catch(error => {appCardsModule = null; throw error;});
  return appCardsModule;
}
async function readAppCards(view) {
  if (!view?.id || !/^[A-Za-z0-9_-]{1,79}$/.test(view.id)) return;
  const epoch = store.authEpoch, revision = (view.appCardsRevision || 0) + 1;
  view.appCardsRevision = revision;
  const data = await api("/api/apps/turn-cards/" + view.id, {timeoutMs:30000});
  if (epoch !== store.authEpoch || store.views.get(view.id) !== view || view.appCardsRevision !== revision) return false;
  const cards = Array.isArray(data.cards) ? data.cards : [];
  if (cards.length || view.appCardMap) return (await loadAppCards()).render(view, cards, revision);
}
const refreshAppCards = view => readAppCards(view).catch(() => {});
store.setAppsCount = count => {
  const host = $("#btn-apps"); let badge = host.querySelector(".apps-count");
  if (!count) {badge?.remove(); host.removeAttribute("data-unregistered"); return;}
  if (!badge) {badge = el("span", "apps-count"); host.append(badge);}
  badge.textContent = String(count); host.dataset.unregistered = String(count);
  uiAttr(badge, "aria-label", () => tr("未登记的程序：") + count);
};
function refreshAppsCount() {
  clearTimeout(appsCountTimer);
  const epoch = store.authEpoch;
  api("/api/apps", {timeoutMs:60000}).then(data => {
    if (epoch === store.authEpoch) store.setAppsCount((data.discovered || []).filter(c => !c.ignored).length);
  }).catch(() => {}).finally(() => {if (epoch === store.authEpoch) appsCountTimer = setTimeout(refreshAppsCount, 10 * 60 * 1000);});
}
$("#btn-apps").onclick = async () => {
  const control = $("#btn-apps"); control.disabled = true;
  try {await (await loadApps()).open();}
  catch (error) {if (!$("#apps-page")) appsModule = null; navigationFailure("应用页加载失败", error);}
  finally {control.disabled = false;}
};
$("#btn-history").onclick = async () => {
  const control = $("#btn-history"); control.disabled = true;
  try {await historyTask(pages => pages.navigate({kind:"list"}, !location.hash.startsWith("#/history")));}
  finally {control.disabled = false;}
};
$("#btn-library").onclick = async () => {
  const control = $("#btn-library"); control.disabled = true;
  store.closeHistory?.();
  try {await (await loadLibrary()).open();}
  catch (error) {if (!$("#library-page")) libraryModule = null; navigationFailure("资料库加载失败", error);}
  finally {control.disabled = false;}
};
function canRestorePluginGoal(task) {
  return !!task?.goal && !task.replacementThread && !task.nativeDraft && !task.setup && !task.questions?.length &&
    (task.phase === "working" || task.phase === "draft");
}
function restorePluginGoal(view, task) {
  if (!canRestorePluginGoal(task) || !view.historyEmpty || view.dirty || view.recoveredPluginGoal ||
      store.turn || store.sending || elms.input.value.trim() || currentFiles().length || currentResources().length)
    return;
  view.recoveredPluginGoal = true;
  elms.input.value = task.goal;
  if (task.messageContext) view.pluginSubmission = {goal:task.goal.trim(), context:task.messageContext};
  autosize();
  taskNotice(view.id, () => tr("已恢复插件需求"), () => tr("发送已恢复的需求以继续分析。"));
}
async function openPluginConversation(task, message, bindThread) {
  let id = task.threadId;
  const binding = !id || task._pluginGoalPending;
  let viewOnly = !binding && !message, sharedTask, createdThread, boundSetup;
  let pluginContext = task.messageContext;
  if (!id) {
    const created = await post("/api/threads", {pluginTaskId:task.id,reuseBound:true});
    id = created.thread?.id;
    if (!id) throw new Error("无法创建会话");
    sharedTask = created.pluginTask;
    boundSetup = created.boundPluginTask;
    if (!sharedTask) {
      createdThread = created.thread;
      getView(id).loaded = true;
      task.threadId = id;
      task._pluginGoalPending = true;
    }
  }
  if (binding && !sharedTask) {
    try {
      const bound = boundSetup || await bindThread(id);
      if(bound?.id===task.id)Object.assign(task,bound);
      pluginContext = bound?.messageContext || pluginContext;
    } catch (error) {
      if (error.code !== "task_thread_conflict" || !error.detail?.task?.threadId) throw error;
      sharedTask = error.detail.task;
    }
    if (!sharedTask && !store.threads.some(thread => thread.id === id))
      store.threads.unshift({...createdThread, id, title:task.goal.slice(0,70)});
  }
  if (sharedTask) {
    delete task.threadDeletedAt;
    delete task.deletedThreadId;
    Object.assign(task, sharedTask);
    id = sharedTask.threadId;
    pluginContext = task.messageContext;
    viewOnly = true;
  }
  task._pluginGoalPending = false;
  const initialGoal = binding && !viewOnly;
  const view = getView(id);
  const recoverGoal = viewOnly && canRestorePluginGoal(task);
  if (view.loading) throw new Error("会话正在加载，请稍后继续");
  if (!view.loaded || view.dirty || recoverGoal) await loadHistory(view);
  if (!view.loaded) throw new Error("无法加载插件对话，请重试");
  if (!binding && !viewOnly) {
    const updated = await bindThread();
    pluginContext = updated?.messageContext || pluginContext;
  }
  const latestTask = view.pluginTask?.id === task.id ? view.pluginTask : task;
  pluginContext ||= latestTask.messageContext;
  if (initialGoal && pluginContext) view.pluginSubmission = {goal:task.goal.trim(), context:pluginContext};
  view.pluginTask=latestTask;
  selectThread(id);
  if (viewOnly) {
    restorePluginGoal(view, latestTask);
    return;
  }
  if (elms.input.value.trim()) {
    taskNotice(id, () => tr("草稿已保留"), () => tr("请先发送或清空输入框中的草稿，再继续配置插件。"));
    return;
  }
  elms.input.value = message || (initialGoal ? task.goal : tr("请继续配置这个插件。"));
  autosize(); syncInput(); await doSend(initialGoal ? {pluginContext} : undefined);
}
function forgetPluginTask(id) {
  store.deletedPluginTasks.add(id);
  store.forgetPluginTask?.(id);
  for(const view of store.views.values())if(view.pluginTask?.id===id){view.pluginTask={id,deleted:true};view.pluginNode.hidden=false;view.pluginNode.replaceChildren(el("p","history-status",()=>tr("创建任务已删除，已安装插件、设备和采集仍保留。")));}
}
$("#btn-plugins").onclick = async () => {
  store.closeLibrary?.();
  store.closeHistory?.();
  const button = $("#btn-plugins"); button.disabled = true;
  try {
    await (await loadPlugins())({installed:true});
  } catch (error) {
    if (!$("#plugins-page")) pluginsModule = null;
    navigationFailure("插件加载失败", error);
  } finally { button.disabled = false; }
};
async function loadSetup() {
  try {
    if (!setupModule) setupModule = import("/setup.js?v=0.3.10-20261222")
      .then(module => module.init({$, all, el, api, store, elms, setPanel, syncSettings, modelHealth, refreshTelemetry, tr, uiText, uiAttr, captureStaticLabels, uiLocale, filePicker}));
    const load = await setupModule;
    await load();
  } catch (_) {
    setupModule = null;
    uiText($("#setup-feedback"), () => (tr("设置加载失败，请检查到设备的连接后刷新页面。")));
  }
}
function diagnosticSnapshot() {
  const status = store.deviceStatus || {}, net = status.net || {}, modem = status.modem || {};
  const interfaces = Array.isArray(net.ifs) ? net.ifs.slice(0, 32).map((entry) => ({
    name: entry?.name || "", state: entry?.state || "", ip: entry?.ip || "",
    rxB: entry?.rxB ?? null, txB: entry?.txB ?? null,
  })) : [];
  return {
    generatedAt: new Date().toISOString(),
    app: status.app || "gw-agent", version: status.version || null,
    build: status.build || null, sampledAt: status.sampledAt || null,
    connection: { browser: store.transport ? "connected" : "disconnected", codex: store.connState },
    net: { host: net.host || null, uptime: net.uptime ?? null,
      load1: net.load1 ?? null, tempC: net.tempC ?? null,
      mem: net.mem || null, storage: net.storage || null,
      wan: net.wan || null, interfaces },
    modem: { available: !!modem.available, hwManaged: !!modem.hwManaged,
      sim: modem.sim || null, registration: modem.registration || null,
      operator: modem.operator || null, csq: modem.csq ?? null,
      phase: modem.phase || null, error: modem.error || null,
      badPolls: modem.badPolls ?? null, powerCycles: modem.powerCycles ?? null },
    led: status.led || null,
  };
}
$("#btn-export-diagnostic").onclick = () => {
  const blob = new Blob([JSON.stringify(diagnosticSnapshot(), null, 2)], { type: "application/json" });
  const url = URL.createObjectURL(blob), link = el("a");
  link.href = url;
  link.download = "gw-agent-diagnostic-" + new Date().toISOString().slice(0, 10) + ".json";
  document.body.append(link);
  link.click();
  link.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
};
function logout() {
  store.stopDictation?.();
  clearTimeout(searchTimer); searchController?.abort(); searchRevision++;
  clearTimeout(threadRefreshTimer); threadRefreshAt = 0; threadRefreshAgain = false;
  threadPageCount = 0;
  for (const entry of [...store.files.values()].flat()) releaseDraftFile(entry, true);
  store.files.clear();
  store.resources.clear();
  for (const view of store.views.values()) cleanupMedia(view.node);
  $("#image-dialog").close();
  store.authEpoch++;
  store.resetPlugins?.();
  store.resetLibrary?.();
  store.resetApps?.();
  store.resetHistory?.();
  store.resetCards?.();
  store.listRevision++;
  disconnect();
  storage("localStorage", "gw_token", null);
  storage("sessionStorage", "gw_token", null);
  store.token = "";
  for (const [key] of store.approvals) finishApproval(key, "cancel");
  for (const view of store.views.values()) { view.revision++; view.controller?.abort(); view.filesController?.abort(); }
  store.turn = null;
  store.outgoingThreadId = null;
  store.sending = false;
  store.deleting = null;
  store.nextThreadCursor = null;
  store.views.clear();
  store.deletedPluginTasks.clear();
  store.draft.clear();
  store.notices.clear();
  store.transportError = false;
  clearTimeout(store.initTimer);
  store.initTimer = null;
  store.initDelayed = false;
  store.connState = "init";
  store.deviceStatus = null;
  store.interfaceSignature = "";
  store.threads = [];
  store.curThreadId = null;
  elms.threadContent.replaceChildren();
  elms.input.value = "";
  renderAttachments();
  uiText(elms.threadTitle, () => (tr("新会话")));
  elms.threadList.replaceChildren();
  elms.empty.hidden = false;
  elms.main.classList.add("empty-mode");
  elms.tokenInput.value = "";
  showGate();
}
$("#btn-clear-token").onclick = logout;
const accessTokenForm = $("#access-token-form");
const accessTokenResult = (message) => uiText($("#access-token-result"), () => tr(message));
function clearAccessTokenForm() {
  accessTokenForm.reset();
  accessTokenResult("");
}
elms.settingsDialog.addEventListener("close", clearAccessTokenForm);
$("#access-token-settings").addEventListener("toggle", (event) => {
  if (!event.currentTarget.open) clearAccessTokenForm();
});
accessTokenForm.onsubmit = async (event) => {
  event.preventDefault();
  if (accessTokenPending || !store.authRequired || !store.token) return;
  const currentToken = $("#access-token-current").value;
  const newToken = $("#access-token-new").value;
  if (!/^[!-~]{8,95}$/.test(newToken)) {
    accessTokenResult("新口令须为 8–95 个半角可见字符，不能包含空格");
    return;
  }
  if (newToken !== $("#access-token-confirm").value) {
    accessTokenResult("两次输入的新口令不一致");
    return;
  }
  const epoch = store.authEpoch;
  accessTokenPending = true;
  syncSettings();
  accessTokenResult("正在保存访问口令…");
  let nextLogin = "";
  try {
    await api("/api/settings/access-token", {
      method: "POST",
      headers: { "Content-Type": "application/json", "X-GW-Setup": "1" },
      body: JSON.stringify({currentToken, newToken}),
    });
    nextLogin = "访问口令已更新，请使用新口令重新登录。";
  } catch (error) {
    if (error.detail?.changed)
      nextLogin = "新口令已生效，写盘结果未确认。请用新口令重新登录，并检查设备存储。";
    else if (epoch === store.authEpoch && !elms.tokenGate.open)
      accessTokenResult(error.status ? error.message : "保存结果未确认。请尝试用新口令重新登录。");
  } finally {
    accessTokenPending = false;
    if (epoch === store.authEpoch && nextLogin) {
      clearAccessTokenForm();
      store.authEpoch++;
      store.token = "";
      storage("localStorage", "gw_token", null);
      storage("sessionStorage", "gw_token", null);
      elms.tokenInput.value = "";
      showGate();
      uiText($("#token-description"), () => tr(nextLogin));
    }
    syncSettings();
  }
};
window.addEventListener("storage", (event) => {
  if (event.key === "gw-theme") {
    store.themeChoice = event.newValue || "system";
    applyTheme();
    syncSettings();
  }
  if (event.key === "gw-send-key") {
    store.sendChoice = event.newValue === "ctrl-enter" ? "ctrl-enter" : "enter";
    syncSettings();
    syncInput();
  }
  if (
    event.key === "gw_token" &&
    event.oldValue &&
    !event.newValue &&
    store.token === event.oldValue
  )
    logout();
});
let searchTimer, searchController, searchRevision = 0, searchCursor = null, searchMatches = null;
let searchPending = false, searchError = null;
function renderSearch() {
  const query = elms.searchModalInput.value.trim().toLowerCase(),
    fragment = document.createDocumentFragment();
  const threads = searchMatches || store.threads.filter(
    (t) =>
      (!query || (t.title || t.id).toLowerCase().includes(query)),
  );
  for (const thread of threads) {
    const button = el("button", "search-result");
    button.append(icon("chat"), el("span", "", () => (thread.title || tr("新会话"))));
    button.onclick = () => {
      elms.searchDialog.close();
      if (!store.threads.some(t => t.id === thread.id)) store.threads.push(thread);
      selectThread(thread.id);
    };
    fragment.append(button);
  }
  if (!threads.length && !searchPending && !searchError)
    fragment.append(
      el("p", "search-empty", () => (query ? tr("没有匹配的会话") : tr("暂无会话"))),
    );
  if (searchPending) fragment.append(el("p", "search-empty", () => (tr("正在搜索全部会话…"))));
  if (searchError) {
    const message = el("p", "search-empty");
    const retry = el("button", "text-btn", () => tr("重试"));
    retry.onclick = () => searchThreads(searchRevision, query, !!searchCursor);
    const reason = searchError;
    message.append(el("span", "", () => tr("搜索失败：") + tr(reason) + " "), retry);
    fragment.append(message);
  } else if (searchCursor && !searchPending) {
    const more = el("button", "text-btn", () => (tr("加载更多结果")));
    more.onclick = () => { more.disabled = true; searchThreads(searchRevision, query, true); };
    fragment.append(more);
  }
  elms.searchResults.replaceChildren(fragment);
}
async function searchThreads(revision, query, more = false) {
  const cursor = more ? searchCursor : null;
  searchPending = true; searchError = null; renderSearch();
  searchController = new AbortController();
  try {
    const data = await api("/api/threads?search=" + encodeURIComponent(query)
      + (cursor ? "&cursor=" + encodeURIComponent(cursor) : ""), {signal:searchController.signal});
    if (revision !== searchRevision || !elms.searchDialog.open) return;
    const page = (Array.isArray(data.threads) ? data.threads : []).filter(t => t && typeof t.id === "string");
    searchMatches = more ? [...new Map([...searchMatches, ...page].map(t => [t.id, t])).values()] : page;
    searchCursor = data.nextCursor && data.nextCursor !== cursor ? data.nextCursor : null;
    searchPending = false; renderSearch();
  } catch (error) {
    if (revision !== searchRevision || !elms.searchDialog.open) return;
    searchPending = false; searchError = error.message; renderSearch();
  }
}
function queueSearch() {
  clearTimeout(searchTimer); searchController?.abort(); searchRevision++;
  const query = elms.searchModalInput.value.trim().toLowerCase();
  searchMatches = null; searchCursor = null; searchError = null; searchPending = !!query;
  renderSearch();
  if (query) { const revision = searchRevision; searchTimer = setTimeout(() => searchThreads(revision, query), 200); }
}
$("#btn-search-toggle").onclick = () => {
  elms.searchModalInput.value = "";
  queueSearch();
  showDialog(elms.searchDialog);
  elms.searchModalInput.focus();
};
$("#btn-search-close").onclick = () => elms.searchDialog.close();
elms.searchModalInput.oninput = queueSearch;
elms.searchDialog.addEventListener("close", () => { clearTimeout(searchTimer); searchController?.abort(); searchRevision++; });
elms.searchDialog.addEventListener("keydown", (event) => {
  const buttons = all(".search-result", elms.searchResults),
    index = buttons.indexOf(document.activeElement);
  if (event.key === "ArrowDown" && buttons.length) {
    event.preventDefault();
    buttons[Math.min(index + 1, buttons.length - 1)].focus();
  }
  if (event.key === "ArrowUp") {
    event.preventDefault();
    (buttons[index - 1] || elms.searchModalInput).focus();
  }
  if (
    event.key === "Enter" &&
    document.activeElement === elms.searchModalInput &&
    buttons[0]
  ) {
    event.preventDefault();
    buttons[0].click();
  }
});
elms.input.addEventListener("input", autosize);
elms.input.addEventListener("keydown", (event) => {
  if (
    event.key === "Enter" &&
    !event.shiftKey &&
    !compact.matches &&
    !event.altKey && !event.metaKey &&
    (store.sendChoice === "ctrl-enter" ? event.ctrlKey : !event.ctrlKey) &&
    !event.isComposing &&
    event.keyCode !== 229
  ) {
    event.preventDefault();
    doSend();
  }
});
elms.btnSend.onclick = doSend;
function closeAttachMenu(focus = false) {
  $("#attach-menu").hidden = true; $("#btn-attach").setAttribute("aria-expanded", "false");
  if (focus) $("#btn-attach").focus();
}
$("#btn-attach").onclick = () => {
  const menu = $("#attach-menu"); menu.hidden = !menu.hidden;
  $("#attach-library").disabled = currentFiles().length >= 5;
  $("#attach-history").disabled = $("#attach-plugin").disabled = $("#attach-app").disabled = currentResources().length >= 4;
  $("#btn-attach").setAttribute("aria-expanded", String(!menu.hidden));
  if (!menu.hidden) $("#attach-upload").focus();
};
$("#attach-upload").onclick = () => {closeAttachMenu(); if (!$("#btn-attach").disabled) $("#file-input").click();};
$("#attach-library").onclick = async () => {
  closeAttachMenu(); if ($("#btn-attach").disabled) return;
  const thread = store.curThreadId, auth = store.authEpoch, before = currentFiles();
  try {
    const chosen = await pickLibrary({maxFiles:5-before.length, maxBytes:20*1024*1024-before.reduce((sum,file) => sum+file.size,0)});
    if (thread !== store.curThreadId || auth !== store.authEpoch || !chosen.length) return;
    const files = currentFiles(), known = new Set(files.map(file => file.id));
    for (const file of chosen) if (!known.has(file.id) && validFileId(file.id)) {
      files.push({...file, fromLibrary:true, state:"ready", progress:100}); known.add(file.id);
    }
    store.files.set(thread,files); renderAttachments();
  } catch (error) {if (auth === store.authEpoch) taskNotice(thread, () => tr("资料选择失败"), () => tr(error.message));}
  finally {if (auth === store.authEpoch && !elms.tokenGate.open) $("#btn-attach").focus();}
};
$("#attach-history").onclick = async () => {
  closeAttachMenu(); if ($("#btn-attach").disabled) return;
  const thread = store.curThreadId, auth = store.authEpoch;
  await historyTask(async pages => {
    const ref = await pages.pickReference();
    if (!ref || thread !== store.curThreadId || auth !== store.authEpoch) return;
    const error = addHistoryReference(ref);
    if (error) taskNotice(thread, () => tr("历史数据未添加"), () => error);
  });
  if (auth === store.authEpoch && !elms.tokenGate.open) $("#btn-attach").focus();
};
$("#attach-plugin").onclick = async () => {
  closeAttachMenu(); if ($("#btn-attach").disabled) return;
  const thread = store.curThreadId, auth = store.authEpoch;
  try {
    await loadPlugins();
    const ref = await store.pickPluginDevice?.(currentResources().map(r => r.kind === "plugin" ? "plugin:"+r.id : r.instanceId).filter(Boolean), {target:"chat"});
    if (ref && thread === store.curThreadId && auth === store.authEpoch) {
      const error = addHistoryReference(ref);
      if (error) taskNotice(thread, () => tr("插件未添加"), () => error);
    }
  } catch (error) {if (auth === store.authEpoch) taskNotice(thread, () => tr("插件加载失败"), () => tr(error.message));}
  if (auth === store.authEpoch && !elms.tokenGate.open) $("#btn-attach").focus();
};
$("#attach-app").onclick = async () => {
  closeAttachMenu(); if ($("#btn-attach").disabled) return;
  const thread = store.curThreadId, auth = store.authEpoch;
  try {
    const ref = await (await loadApps()).pick(currentResources().filter(r => r.kind === "app").map(r => r.id));
    if (ref && thread === store.curThreadId && auth === store.authEpoch) {
      const error = addHistoryReference(ref);
      if (error) taskNotice(thread, () => tr("未添加应用"), () => error);
    }
  } catch (error) {if (auth === store.authEpoch) taskNotice(thread, () => tr("应用页加载失败"), () => tr(error.message));}
  if (auth === store.authEpoch && !elms.tokenGate.open) $("#btn-attach").focus();
};
$("#attach-menu").onkeydown = event => {
  const items = [$("#attach-upload"),$("#attach-library"),$("#attach-history"),$("#attach-plugin"),$("#attach-app")].filter(item => !item.disabled), at = items.indexOf(document.activeElement);
  if (event.key === "Escape") {event.preventDefault(); closeAttachMenu(true);}
  else if (["ArrowDown","ArrowUp","Home","End"].includes(event.key)) {
    event.preventDefault(); items[event.key === "Home" ? 0 : event.key === "End" ? items.length - 1 : event.key === "ArrowUp" ? (at + items.length - 1) % items.length : (at + 1) % items.length].focus();
  }
};
document.addEventListener("pointerdown", event => {if (!$("#attach-menu").contains(event.target) && !$("#btn-attach").contains(event.target)) closeAttachMenu();});
$("#file-input").onchange = (event) => { addFiles([...event.target.files]); event.target.value = ""; };
elms.composer.addEventListener("paste", (event) => {
  const files = [...(event.clipboardData?.files || [])];
  if (files.length && !$("#btn-attach").disabled) { event.preventDefault(); addFiles(files); }
});
elms.composer.addEventListener("dragover", (event) => {
  if ([...(event.dataTransfer?.types || [])].includes("Files")) {
    event.preventDefault(); if (!$("#btn-attach").disabled) elms.composer.classList.add("drag-over");
  }
});
elms.composer.addEventListener("dragleave", (event) => {
  if (!elms.composer.contains(event.relatedTarget)) elms.composer.classList.remove("drag-over");
});
elms.composer.addEventListener("drop", (event) => {
  event.preventDefault(); elms.composer.classList.remove("drag-over"); addFiles([...(event.dataTransfer?.files || [])]);
});
$("#btn-image-close").onclick = () => $("#image-dialog").close();
$("#image-dialog").addEventListener("close", () => $("#image-preview").removeAttribute("src"));
elms.btnStop.onclick = doStop;
$("#btn-new").onclick = $("#btn-mobile-new").onclick = startNewConversation;
$("#btn-reconnect").onclick = async () => {
  const action = $("#btn-reconnect").dataset.action;
  if (action === "details") {
    $("#btn-settings").click();
    return;
  }
  if (action === "notice") {
    selectThread($("#btn-reconnect").dataset.threadId);
    return;
  }
  const pending = [...store.approvals.values()].find(
    (entry) => entry.threadId !== store.curThreadId,
  );
  if (action === "approval" && pending) {
    selectThread(pending.threadId);
    return;
  }
  await refreshTelemetry();
  connectSse();
};
$("#btn-dismiss-notice").onclick = () => {
  store.notices.delete(store.curThreadId);
  updateBanner();
  (elms.input.disabled ? $(desktop.matches ? "#btn-settings" : "#btn-menu") : elms.input).focus();
};
elms.conv.addEventListener("click", async (event) => {
  const button = event.target.closest(".copy-code, .copy-message, .reuse-message");
  if (!button) return;
  if (button.classList.contains("reuse-message")) {
    if (elms.input.disabled) { toast(() => (tr("请等待当前任务结束"))); return; }
    if (elms.input.value.trim() || currentFiles().length) { toast(() => (tr("输入框已有草稿，请先发送或清空后再编辑历史消息"))); return; }
    let row = button.closest(".msg-row"), source;
    while (row) {
      const user = row.querySelector(".msg-user");
      if (user) { source = messageSources.get(user); break; }
      row = row.previousElementSibling;
    }
    if (!source) { toast(() => (tr("请先加载包含问题的更早消息"))); return; }
    elms.input.value = source.text;
    if (source.files?.length) store.files.set(store.curThreadId, source.files.filter(file => /^[a-f0-9]{32}$/.test(file.id))
      .map(file => ({...file, fromLibrary:true, state:"ready"})));
    renderAttachments(); autosize(); elms.input.focus();
    toast(() => (tr("已放入输入框；修改并发送后会追加新提问，原消息保留"))); return;
  }
  const text = button.classList.contains("copy-message") ? messageSources.get(button.closest(".msg"))?.text || ""
    : button.closest(".code-block").querySelector("code").textContent;
  try {
    if (navigator.clipboard?.writeText)
      await navigator.clipboard.writeText(text);
    else {
      const field = el("textarea", "sr-only");
      field.value = text;
      document.body.append(field);
      field.select();
      let copied;
      try {
        copied = document.execCommand("copy");
      } finally {
        field.remove();
        button.focus();
      }
      if (!copied) throw new Error("copy unavailable");
    }
    toast(() => (button.classList.contains("copy-message") ? tr("消息已复制") : tr("代码已复制")));
  } catch (_) {
    toast(() => (tr("无法自动复制，请选中内容后复制")));
  }
});
$("#token-form").addEventListener("submit", async (event) => {
  event.preventDefault();
  if (elms.btnToken.disabled) return;
  const token = elms.tokenInput.value.trim();
  const fail = (message) => {
    elms.tokenErr.textContent = message;
    elms.tokenErr.hidden = false;
    elms.tokenInput.focus();
  };
  if (!token) {
    fail(tr("请输入访问口令。"));
    return;
  }
  elms.btnToken.disabled = true;
  elms.tokenErr.hidden = true;
  const ctl = new AbortController(),
    timer = setTimeout(() => ctl.abort(), 8000);
  try {
    const response = await fetch("/api/status", {
      headers: { "X-GW-Token": token },
      signal: ctl.signal,
    });
    const data = await response.json().catch(() => null);
    if (!response.ok) {
      fail(
        response.status === 401
          ? tr("口令错误，请重试。")
          : tr("网关暂不可用，请稍后重试。"),
      );
      return;
    }
    if (!data?.conn) {
      fail(tr("网关响应异常，请重试。"));
      return;
    }
    store.authEpoch++;
    store.token = data.auth ? token : "";
    store.authRequired = !!data.auth;
    storage("localStorage", "gw_token", null);
    storage("sessionStorage", "gw_token", null);
    if (data.auth)
      storage(
        elms.tokenKeep.checked ? "localStorage" : "sessionStorage",
        "gw_token",
        token,
      );
    elms.tokenInput.value = "";
    elms.tokenGate.close();
    setConnState(data.conn.state);
    applyTelemetry(data);
    connectSse();
    refreshThreads();
    elms.input.focus();
    void routeHash();
    refreshHistoryState();
    refreshAppsCount();
  } catch (_) {
    fail(tr("无法连接网关，请检查网络后重试。"));
  } finally {
    clearTimeout(timer);
    elms.btnToken.disabled = false;
  }
});
window.addEventListener("online", () => {
  if (!elms.tokenGate.open) connectSse();
});
window.addEventListener("pagehide", () => {
  store.stopDictation?.();
  disconnect();
  for (const entry of store.approvals.values()) clearInterval(entry.interval);
});
window.addEventListener("pageshow", (event) => {
  if (event.persisted) location.reload();
});
async function boot() {
  await setLanguage(storage("localStorage", "gw-language") || "auto");
  await refreshTelemetry();
  if (!elms.tokenGate.open) {
    connectSse();
    refreshThreads();
    if (desktop.matches) elms.input.focus();
    void routeHash();
    refreshHistoryState();
    refreshAppsCount();
  }
  autosize();
}
$("#language-choice").onchange = event => { void setLanguage(event.target.value, true); };
window.addEventListener("languagechange", () => { if (language.choice === "auto") void setLanguage("auto"); });
window.addEventListener("storage", event => { if (event.key === "gw-language") void setLanguage(event.newValue || "auto"); });
boot();
