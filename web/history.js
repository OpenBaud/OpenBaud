/* Device history (docs/91 §10): a list and a detail page behind #/history routes,
 * linked charts with envelopes and gap columns, a value table and diagnostics.
 * Reads only the history API; never writes devices, plugin configuration or
 * uploaded files. Route state lives in the hash; the access token never does. */
export function init(ctx) {
  const {$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, closeSidebarMobile, version, addReference, canReference, openAppCreation} = ctx;
  const NS = "http://www.w3.org/2000/svg", MIN = 60000, HOUR = 3600000, DAY = 86400000;
  const PRESETS = [["1h", HOUR, "1 小时"], ["24h", DAY, "24 小时"], ["7d", 7 * DAY, "7 天"], ["30d", 30 * DAY, "30 天"]];
  const MAX_SELECTED = 8, OVERLAY_HINT = 4, OVERLAY_MAX = 7, QUERY_MAX = 7, PAGE_ROWS = 50, ID = /^[A-Za-z0-9_-]{1,64}$/;
  const QUALITY = {good:"有效", bad:"读取失败", stale:"数据陈旧", uncertain:"质量不确定"};
  const KINDS = {gap:"缺测", dropped:"队列丢弃", late:"迟到样本", epoch:"采集重启"};
  const LEVELS = {raw:"原始", s10:"10 秒", m1:"1 分钟", m10:"10 分钟", h1:"1 小时", d1:"1 天"};
  const compact = matchMedia("(max-width: 640px)");
  const text = (tag, cls, value) => el(tag, cls, () => tr(value));
  const send = (path, body, signal) => api(path, {method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify(body), signal});
  const write = (path, body) => api(path, {method:"POST", headers:{"Content-Type":"application/json", "X-GW-Setup":"1"}, body:JSON.stringify(body)});
  function svg(tag, attrs = {}) {
    const node = document.createElementNS(NS, tag);
    for (const [key, value] of Object.entries(attrs)) node.setAttribute(key, String(value));
    return node;
  }
  function button(value, action, cls = "pl-button") {
    const node = el("button", cls); node.type = "button"; node.append(text("span", "", value)); node.onclick = action; return node;
  }
  function iconButton(value, glyph, action) {
    const node = el("button", "lib-button lib-icon-button"); node.type = "button";
    uiAttr(node, "aria-label", value); uiAttr(node, "title", value); node.append(icon(glyph)); node.onclick = action; return node;
  }
  function alertIcon() {
    const node = svg("svg", {viewBox:"0 0 16 16", "aria-hidden":"true", class:"hi-alert"});
    node.append(svg("circle", {cx:8, cy:8, r:6.25}), svg("path", {d:"M8 4.75v4M8 11.1v.15"})); return node;
  }

  /* Formatting. Times are shown in the browser's zone; the API is UTC milliseconds. */
  const lang = () => uiLocale() === "en" ? "en" : "zh-CN";
  const okTime = value => Number.isFinite(value) && value > 0 && value < 8.64e15;
  const FORMATS = {
    full:{month:"short", day:"numeric", hour:"2-digit", minute:"2-digit", hourCycle:"h23"},
    seconds:{month:"short", day:"numeric", hour:"2-digit", minute:"2-digit", second:"2-digit", hourCycle:"h23"},
    millis:{month:"short", day:"numeric", hour:"2-digit", minute:"2-digit", second:"2-digit", fractionalSecondDigits:3, hourCycle:"h23"},
    date:{year:"numeric", month:"short", day:"numeric"}, day:{month:"short", day:"numeric"},
    clock:{hour:"2-digit", minute:"2-digit", hourCycle:"h23"}, clockSeconds:{hour:"2-digit", minute:"2-digit", second:"2-digit", hourCycle:"h23"},
  };
  const when = (ms, style = "full") => okTime(ms) ? new Intl.DateTimeFormat(lang(), FORMATS[style]).format(ms) : tr("尚无数据");
  function amount(value) {
    if (!Number.isFinite(value)) return "—";
    const size = Math.abs(value), digits = size >= 1000 ? 0 : size >= 100 ? 1 : size >= 10 ? 2 : size >= 1 ? 3 : 4;
    return new Intl.NumberFormat(lang(), {maximumFractionDigits:digits, useGrouping:false}).format(value);
  }
  function reading(value, unit, bool) {
    if (value === null || value === undefined || Number.isNaN(value)) return "—";
    if (bool || typeof value === "boolean") return tr(value ? "开启" : "关闭");
    return amount(value) + (unit ? " " + unit : "");
  }
  function duration(ms) {
    const out = []; let rest = Math.max(0, Math.round(ms));
    if (rest < 1000) return rest + " " + tr("毫秒");
    for (const [size, name] of [[DAY, "天"], [HOUR, "小时"], [MIN, "分钟"], [1000, "秒"]])
      if (rest >= size && out.length < 2) {out.push(Math.floor(rest / size) + " " + tr(name)); rest %= size;}
    return out.join(" ");
  }
  function size(bytes) {
    const n = Number(bytes) || 0;
    if (n < 1024 * 1024) return (n / 1024).toFixed(1) + " KB";
    if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(1) + " MB";
    return (n / (1024 * 1024 * 1024)).toFixed(2) + " GB";
  }
  const singleSample = b => b.level === "raw" && b.count === 1;
  const sampleTime = b => b.observedT ?? b.lastT ?? b.start;
  const grain = b => singleSample(b) ? tr("原始采样") :
    b.level === "raw" ? b.count + tr(" 条原始读数汇总") : duration(b.width) + tr("汇总");
  const partialBucket = (s, b) => !!(b.flags & (s.bits.partial || 8));
  const incomplete = s => (s.status && s.status !== "ok") || s.limitedByRetention || s.truncated || s.buckets.some(b => partialBucket(s, b));
  const missingInterval = iv => iv.kind === "gap" || iv.kind === "dropped";
  function bucketTime(b) {
    if (singleSample(b)) return when(sampleTime(b), "millis");
    const style = b.start % 1000 || b.width % 1000 ? "millis" : "seconds";
    return when(b.start, style) + " – " + when(b.start + b.width, style);
  }
  let nextClipId = 0;
  const qualityText = b => b.count === b.good ? tr("质量有效") : tr("有效 ") + b.good + " / " + b.count;

  /* Routes: #/history and #/history/<datasetId>?series=a,b&range=24h&view=split (or from/to). */
  function parse(hash) {
    const match = /^#\/history(?:\/([A-Za-z0-9_-]{1,64}))?\/?(?:\?(.*))?$/.exec(hash || "");
    if (!match) return null;
    if (!match[1]) return {kind:"list"};
    const query = new URLSearchParams(match[2] || ""), from = Number(query.get("from")), to = Number(query.get("to"));
    const series = [...new Set((query.get("series") || "").split(",").filter(id => ID.test(id)))].slice(0, MAX_SELECTED);
    const route = {kind:"detail", id:match[1], series, view:query.get("view") === "overlay" ? "overlay" : "split"};
    if (Number.isSafeInteger(from) && Number.isSafeInteger(to) && from >= 0 && to > from && to - from <= 20 * 366 * DAY) {route.from = from; route.to = to;}
    else route.range = PRESETS.some(p => p[0] === query.get("range")) ? query.get("range") : "1h";  /* docs/91 §1 */
    return route;
  }
  function hashOf(route) {
    if (route.kind !== "detail") return "#/history";
    const query = [];
    if (route.series?.length) query.push("series=" + route.series.join(","));
    if (route.from !== undefined) query.push("from=" + Math.round(route.from), "to=" + Math.round(route.to));
    else query.push("range=" + route.range);
    query.push("view=" + route.view);
    return "#/history/" + route.id + "?" + query.join("&");
  }
  function navigate(route, push, options) {
    const url = location.pathname + hashOf(route);
    if (push) history.pushState(null, "", url); else history.replaceState(null, "", url);
    return show(route, options);
  }

  let styles, current = null, returnTo = null, status = null, sources = null, actionError = null;
  function sheet(name) {
    if (document.querySelector('link[href^="/' + name + '"]')) return Promise.resolve();
    return new Promise((resolve, reject) => {
      const link = el("link"); link.rel = "stylesheet"; link.href = "/" + name + "?v=" + version;
      const done = failed => {clearTimeout(timer); link.onload = link.onerror = null; if (failed) {link.remove(); reject(new Error(tr("历史数据加载失败")));} else resolve();};
      const timer = setTimeout(() => done(true), 15000); link.onload = () => done(false); link.onerror = () => done(true); document.head.append(link);
    });
  }
  function ensureStyles() {
    if (!styles) styles = Promise.all(["library.css", "plugins.css", "cards.css", "history.css"].map(sheet)).catch(error => {styles = null; throw error;});
    return styles;
  }
  const page = el("section", "library-page history-page"); page.id = "history-page"; page.hidden = true; page.tabIndex = -1;
  uiAttr(page, "aria-label", "历史数据"); elms.main.append(page);

  async function show(route, options = {}) {
    const auth = store.authEpoch; await ensureStyles();
    if (auth !== store.authEpoch || !route) return;
    if (page.hidden) {
      returnTo = elms.main.classList.contains("plugins-open") ? "plugins" : elms.main.classList.contains("library-open") ? "library" : null;
      store.closePlugins?.(); store.closeLibrary?.();
      page.hidden = false; elms.main.classList.add("history-open"); $("#btn-history").setAttribute("aria-current", "page");
    }
    closeSidebarMobile();
    current?.dispose(); current = route.kind === "detail" ? detail(route) : list(options);
    page.replaceChildren(current.root); page.scrollTop = 0; page.focus({preventScroll:true});
  }
  function close() {
    if (page.hidden) return null;
    current?.dispose(); current = null; page.replaceChildren(); page.hidden = true;
    elms.main.classList.remove("history-open"); $("#btn-history").removeAttribute("aria-current");
    if (location.hash.startsWith("#/history")) history.replaceState(null, "", location.pathname);
    store.resumeCards?.();
    const back = returnTo; returnTo = null; return back;
  }
  async function loadStatus(signal) {
    status = await api("/api/history/status", {signal}); store.historyEnabled = status.state === "ready"; return status;
  }
  async function loadSources(signal) {
    try {
      const data = await api("/api/plugins", {signal});
      sources = new Map((data.instances || []).map(item => [item.id, {name:item.name, enabled:!!item.enabled, record:item.history !== false}]));
    } catch (error) {if (signal?.aborted) throw error; sources = null;}
  }
  /* Recording state from catalog facts only; colour never carries the meaning. */
  function recordState(d) {
    if (status?.paused) return {text:"存储暂停", attention:true};
    if (status?.latestOnly) return {text:"只保留最后读数", attention:true};
    if (status?.storageFault) return {text:"存储故障", attention:true};
    if (status?.recording === false) return {text:"已停止记录"};
    const source = d.sourceInstanceId && sources ? sources.get(d.sourceInstanceId) : undefined;
    if (sources && d.sourceInstanceId && !source) return {text:"来源已移除"};
    if (source && !source.enabled) return {text:"已停止采集"};
    if (source && !source.record) return {text:"未开启记录"};
    if (!okTime(d.lastObservedMs)) return {text:"等待首次采集"};
    if (d.lastQuality && d.lastQuality !== "good") return {text:"设备离线"};
    if (Date.now() - d.lastObservedMs > 10 * MIN) return {text:"暂无新数据"};
    return {text:"记录中"};
  }
  function pill(state) {
    const node = el("span", "pl-status hi-status" + (state.attention ? " hi-attention" : ""));
    if (state.attention) node.append(alertIcon());
    node.append(text("span", "", state.text)); return node;
  }
  function notices(host, items) {
    host.replaceChildren();
    for (const item of items) {
      const row = el("p", "hi-notice" + (item.attention ? " hi-attention" : ""));
      if (item.attention) row.append(alertIcon());
      row.append(el("span", "", typeof item.text === "function" ? item.text : () => tr(item.text))); host.append(row);
    }
    host.hidden = !items.length;
  }
  function storeNotices() {
    if (status?.state !== "ready") return [];
    const out = [];
    if (status.paused) out.push({attention:true, text:"存储暂停：历史存储已达到配额，新读数暂时只保存最后读数。"});
    if (status.walCorrupt || status.corruptBlocks) out.push({attention:true, text:"存储故障：部分历史数据已损坏并隔离，相关时段可能无法读取。"});
    if (status.storageFault) out.push({attention:true, text:() => tr("存储故障：历史目录当前无法写入，新读数只保存最后读数，恢复后自动继续。") + (status.storageError ? " " + status.storageError : "")});
    const space = status.space || {}, recent = ms => okTime(ms) && Date.now() - ms < DAY;
    if (recent(space.lastEvictionMs)) out.push({text:() => tr("所在分区剩余空间低于 ") + space.minFreePct + tr("%，已删除最早的历史数据。新读数照常记录。")});
    if (actionError) out.push({attention:true, text:actionError});
    if (status.recording === false) out.push({text:"已停止记录：新的设备读数不再写入历史，已有历史仍可查看和导出。可在“历史存储”中继续记录。"});
    if (status.latestOnly) out.push({attention:true, text:"eMMC 寿命告急：已停止完整历史，只保留最后读数。设备采集不受影响。"});
    else if (status.flash?.policy === "longer-commits") out.push({attention:true, text:"eMMC 寿命预警：提交间隔已延长到 30 秒，断电时最多丢失约 30 秒的读数。"});
    if (!status.paused && !status.latestOnly && !status.storageFault && (status.droppedSamples || status.queue?.droppedSamples)) out.push({attention:true, text:() => tr("历史记录不完整：写入繁忙时丢弃了 ") + ((status.droppedSamples || 0) + (status.queue?.droppedSamples || 0)) + tr(" 个读数，相关时段标为缺测。")});
    return out;
  }
  function disabledPanel(host, onEnabled) {
    const box = el("div", "pl-empty hi-empty"), broken = status?.state === "unavailable", manage = status?.manage || {};
    box.append(el("span", "pl-glyph pl-glyph-large"), text("h2", "", broken ? "历史数据存储不可用" : "历史数据未启用"));
    box.firstChild.append(icon("history"));
    box.append(el("p", "pl-muted", () => broken ? tr("历史存储目录无法使用：") + tr(status.error || "未知原因") + tr("。设备采集不受影响。")
      : tr("启用后，网关会持续保存设备读数，可在这里查看曲线、缩放和导出。设备采集不受影响。")));
    if (!broken && manage.canEnable) box.append(button("启用历史数据", () => openQuota("enable", onEnabled), "pl-button pl-primary"));
    else if (!broken && manage.reason) box.append(el("p", "pl-muted hi-empty-reason", () => tr(manage.reason)));
    host.replaceChildren(box);
  }

  /* ---- List ---- */
  function list(options = {}) {
    const root = el("div", "hi-page");
    let items = [], total = 0, loading = false, failure = "", revision = 0, controller, timer, sort = "name", disposed = false;
    let firstUntil = 0, firstTimer;   /* just enabled: look again until the first device shows up */
    const header = el("header", "lib-header"), heading = el("div"), actions = el("div", "lib-header-actions");
    heading.append(text("h1", "", "历史数据"));
    const tools = el("div", "lib-search-tools"), box = el("div", "lib-search"), search = el("input");
    search.type = "search"; search.maxLength = 120; search.autocomplete = "off";
    uiAttr(search, "placeholder", "搜索设备或点位"); uiAttr(search, "aria-label", "搜索设备或点位"); box.append(icon("search"), search);
    const refresh = iconButton("刷新", "retry", () => load()), storageButton = iconButton("历史存储", "settings", openStorage);
    storageButton.classList.add("hi-storage-button"); storageButton.setAttribute("aria-haspopup", "dialog");
    tools.append(refresh, box); actions.append(tools, storageButton); header.append(heading, actions);
    const alerts = el("div", "hi-notices"); alerts.hidden = true;
    const bar = el("div", "lib-search-bar"), tabs = el("div", "lib-tabs"), sorts = new Map();
    tabs.setAttribute("role", "tablist"); uiAttr(tabs, "aria-label", "排序方式");
    for (const [key, title] of [["name", "按名称"], ["recent", "按最后采集"]]) {
      const tab = button(title, () => {if (sort !== key) {sort = key; load();}}, "lib-tab");
      tab.setAttribute("role", "tab"); tab.setAttribute("aria-controls", "history-list"); sorts.set(key, tab); tabs.append(tab);
    }
    tabs.onkeydown = event => {
      const keys = [...sorts.keys()], next = {ArrowLeft:0, ArrowRight:1, Home:0, End:1}[event.key];
      if (next === undefined) return; event.preventDefault(); if (sort !== keys[next]) {sort = keys[next]; load();} sorts.get(keys[next]).focus();
    };
    bar.append(tabs);
    const head = el("div", "hi-table-head"); head.setAttribute("aria-hidden", "true");
    head.append(text("span", "hi-head-name", "设备"), text("span", "hi-col-points", "点位"), text("span", "hi-col-last", "最后采集"),
      text("span", "hi-col-state", "记录状态"), text("span", "hi-col-raw", "原始数据起点"), el("span"));
    const rows = el("div", "lib-list hi-list"); rows.id = "history-list"; rows.setAttribute("role", "list");
    const empty = el("div"); empty.hidden = true;
    const line = el("p", "lib-list-status lib-muted"); line.setAttribute("role", "status");
    const more = button("加载更多", () => load(true), "lib-button"); more.hidden = true;
    root.append(header, alerts, bar, head, rows, empty, line, more);
    function row(d) {
      const node = el("article", "lib-row hi-row"), glyph = el("span", "lib-file-icon"), state = recordState(d);
      node.setAttribute("role", "listitem"); glyph.append(icon("history"));
      const open = () => navigate({kind:"detail", id:d.id, series:[], range:"1h", view:"split"}, true);
      const info = el("div", "lib-file-info"), title = el("button", "lib-file-title", d.name || tr("未命名设备"));
      title.type = "button"; title.title = d.name || ""; title.onclick = open;
      const description = el("div", "lib-file-description");
      uiText(description, () => tr(state.text) + " · " + (okTime(d.lastObservedMs) ? when(d.lastObservedMs) : tr("尚无数据")));
      info.append(title, description);
      const last = el("time", "hi-cell hi-col-last", () => okTime(d.lastObservedMs) ? when(d.lastObservedMs) : tr("尚无数据"));
      if (okTime(d.lastObservedMs)) last.dateTime = new Date(d.lastObservedMs).toISOString();
      const raw = el("span", "hi-cell hi-col-raw", () => okTime(d.rawOldestMs) ? when(d.rawOldestMs, "date") : "—");
      const cell = el("span", "hi-col-state"); cell.append(pill(state));
      const action = el("div", "lib-row-actions"), go = iconButton("查看历史", "chevron", open); go.classList.add("hi-go"); action.append(go);
      node.append(glyph, info, el("span", "hi-cell hi-col-points", String(d.seriesCount ?? 0)), last, cell, raw, action);
      return node;
    }
    function render() {
      for (const [key, tab] of sorts) {tab.setAttribute("aria-selected", String(sort === key)); tab.tabIndex = sort === key ? 0 : -1;}
      const ready = status?.state === "ready", query = search.value.trim();
      const waiting = firstUntil > Date.now() && ready && !items.some(d => okTime(d.lastObservedMs));
      notices(alerts, [...(options.notice ? [{text:options.notice}] : []), ...(waiting ? [{text:"历史数据已启用。设备下一次采集后，读数会出现在这里。"}] : []), ...storeNotices()]);
      const inactive = !!status && !ready && !failure && !loading;
      box.hidden = !ready && !!status; refresh.hidden = inactive; bar.hidden = !ready;
      head.hidden = !ready || !items.length; rows.replaceChildren(...items.map(row));
      empty.hidden = true;
      if (inactive) {disabledPanel(empty, () => {firstUntil = Date.now() + 60000; load();}); empty.hidden = false;}
      else if (ready && !loading && !failure && !items.length && !query) {
        const panel = el("div", "pl-empty hi-empty"), glyph = el("span", "pl-glyph pl-glyph-large"); glyph.append(icon("history"));
        panel.append(glyph, text("h2", "", "暂无历史数据"), text("p", "pl-muted", "在插件页为设备勾选“记录历史”后，它的读数会记录在这里；新添加的设备默认不记录，设备卸载后历史仍可查看。"));
        empty.replaceChildren(panel); empty.hidden = false;
      }
      line.hidden = inactive;
      line.classList.toggle("sr-only", !loading && !failure && !!items.length);
      uiText(line, () => loading ? tr("正在加载历史数据…") : failure ? tr("历史数据加载失败：") + tr(failure)
        : items.length ? tr("已显示 ") + items.length + " / " + total + tr(" 份历史数据") : query ? tr("没有找到匹配的设备或点位。") : "");
      more.hidden = !ready || items.length >= total; more.disabled = loading;
    }
    async function load(append = false) {
      const serial = ++revision, auth = store.authEpoch; controller?.abort(); controller = new AbortController();
      const signal = controller.signal; loading = true; failure = ""; refresh.disabled = true;
      if (!append) {items = []; total = 0;}
      render();
      try {
        if (!append) {await loadStatus(signal); await loadSources(signal);}
        if (status.state === "ready") {
          const query = search.value.trim();
          const data = await api("/api/history/datasets?limit=50&offset=" + items.length + "&sort=" + sort + (query ? "&search=" + encodeURIComponent(query) : ""), {signal});
          if (serial !== revision || auth !== store.authEpoch) return;
          const known = new Set(items.map(d => d.id)); items.push(...(data.items || []).filter(d => !known.has(d.id))); total = data.total || 0;
        }
      } catch (error) {if (serial === revision && !signal.aborted && !disposed) failure = error.message;}
      finally {
        if (serial === revision && !disposed) {
          loading = false; refresh.disabled = false; render();
          clearTimeout(firstTimer);
          if (firstUntil > Date.now() && status?.state === "ready" && !items.some(d => okTime(d.lastObservedMs))) firstTimer = setTimeout(() => load(), 2000);
        }
      }
    }
    search.oninput = () => {clearTimeout(timer); timer = setTimeout(() => load(), 220);};
    load();
    return {root, route:{kind:"list"}, render, dispose() {disposed = true; revision++; controller?.abort(); clearTimeout(timer); clearTimeout(firstTimer);}};
  }

  /* Flash wear of the disk under the history volume (docs/91 §9.3): eMMC life_time steps are
   * tenths of the rated life; pre_eol_info 1/2/3 is normal/warning/urgent. */
  function flashRows(f) {
    if (!f?.available) return [];
    const life = v => { const n = parseInt(v, 16); return n >= 1 && n <= 10 ? (n - 1) * 10 + "–" + n * 10 + "%" : n === 11 ? tr("超过额定寿命") : ""; };
    const eol = {"0x01":"正常", "0x02":"预警", "0x03":"告急"}[f.preEol];
    const rows = [["闪存写入", typeof f.bytesPerDay === "number" ? () => size(f.bytesPerDay) + tr(" / 天") + (f.windowHours < 23.9 ? " · " + tr("近 ") + f.windowHours + tr(" 小时") : "") : tr("统计不足 10 分钟")]];
    if (life(f.lifeTimeA) || eol) rows.push(["eMMC 寿命", () => [life(f.lifeTimeA) && tr("已用 ") + life(f.lifeTimeA) + (life(f.lifeTimeB) ? " · " + tr("B 类 ") + life(f.lifeTimeB) : ""), eol && tr("预警状态 ") + tr(eol)].filter(Boolean).join(" · ")]);
    return rows;
  }
  /* Storage view: days, not a fill gauge (docs/91 §9, §10.1). A high-water history is normal. */
  function openStorage() {
    const dialog = el("dialog", "lib-dialog lib-storage-dialog hi-storage"), title = text("h2", "", "历史存储"), focus = document.activeElement;
    title.id = "history-storage-title"; dialog.setAttribute("aria-labelledby", title.id);
    const finish = () => {dialog.close(); dialog.remove(); if (focus?.isConnected) focus.focus();};
    const header = el("header", "lib-dialog-header"); header.append(title, iconButton("关闭", "close", finish));
    const body = el("div", "lib-storage-body"), lead = el("p", "lib-device-space"), numbers = el("dl", "lib-storage-numbers");
    const note = text("p", "lib-muted", "历史只在空间不足时删除，不按天数：历史数据接近配额，或所在分区剩余空间低于安全线时，先删最早的原始数据，同一时段的 10 秒摘要一起删；更粗的摘要超过各自的容量上限时，才删它们最早的部分。新读数始终照常记录。历史存储长期处于高水位属于正常状态。历史数据与资料库共用网关的根分区。");
    const message = text("p", "lib-muted", "正在读取历史存储…"); message.setAttribute("role", "status");
    body.append(lead, message); dialog.append(header, body); dialog.oncancel = event => {event.preventDefault(); finish();};
    document.body.append(dialog); dialog.showModal();
    loadStatus().then(s => {
      if (!dialog.isConnected) return;
      if (s.state !== "ready") {uiText(message, () => tr(s.state === "disabled" ? "历史数据未启用。" : "历史数据存储不可用：") + (s.error ? tr(s.error) : "")); return;}
      /* Steady state (docs/91 §9): raw with its s10 takes what the summary shares leave below the low watermark. */
      const lv = s.levels || {}, share = s.sharePct || {}, bytes = k => lv[k]?.bytes || 0, rawDays = okTime(s.rawOldestMs) ? (Date.now() - s.rawOldestMs) / DAY : 0;
      const capOf = (pct, used) => Math.max(s.quotaBytes * (pct || 0) / 100, used);
      const since = k => okTime(lv[k]?.oldestMs) ? when(lv[k].oldestMs, "date") + tr("起") : tr("尚无数据");
      const reserved = capOf(share.m1, bytes("m1")) + capOf(share.m10, bytes("m10")) + capOf(share.top, bytes("h1") + bytes("d1") + bytes("quality"));
      const growth = rawDays >= 1 ? (bytes("raw") + bytes("s10")) / rawDays : 0, budget = s.quotaBytes * 0.9 - s.walBytes - reserved;
      uiText(lead, () => tr("历史数据 ") + size(s.usageBytes) + " / " + size(s.quotaBytes));
      const rowsOf = () => [
        ["原始数据可查起点", okTime(s.rawOldestMs) ? when(s.rawOldestMs, "date") + " · " + tr("约 ") + Math.floor(rawDays) + tr(" 天") : tr("尚无数据")],
        ["按当前增长推算", growth > 0 ? tr("约可保留 ") + Math.max(0, Math.floor(budget / growth)) + tr(" 天原始数据") : tr("记录不足 1 天，暂不推算")],
        ["1 分钟摘要", since("m1") + " · " + tr("最多占配额 ") + share.m1 + "%"],
        ["10 分钟摘要", since("m10") + " · " + tr("最多占配额 ") + share.m10 + "%"],
        ["1 小时与 1 天摘要", since("h1") + " · " + tr("与质量记录合计最多占配额 ") + share.top + "%"],
        ["原始数据", size(s.rawBytes)], ["摘要数据", size(s.summaryBytes)], ["写入日志", size(s.walBytes)],
        ...(s.space?.sizeBytes ? [["所在分区剩余", () => size(s.space.freeBytes) + " / " + size(s.space.sizeBytes) + " · " + tr("安全线 ") + s.space.minFreePct + "%"]] : []),
        ...flashRows(s.flash),
      ];
      const fill = () => {numbers.replaceChildren(); for (const [name, value] of rowsOf()) numbers.append(text("dt", "", name), el("dd", "", value));};
      fill(); message.replaceWith(numbers, note);
      const again = () => {current?.render(); openStorage();}, footer = el("footer", "lib-dialog-actions"), m = s.manage || {};
      if (m.canChangeQuota) footer.append(button("调整配额", () => {finish(); openQuota("quota", again);}, "lib-button"));
      if (m.canStop) footer.append(button("停止记录", async () => {
        finish();
        if (!await confirmDialog("停止记录历史数据？", ["停止后，新的设备读数不再写入历史；已有历史保留，仍可查看和导出，可随时继续记录。设备采集不受影响。"], "停止记录")) return;
        await manage({action:"stop"}, () => current?.render());   /* the page notice says it */
      }, "lib-button"));
      if (m.canResume) footer.append(button("继续记录", () => {finish(); manage({action:"resume"}, () => current?.render());}, "lib-button lib-primary"));
      if (footer.childElementCount) dialog.append(footer);
    }).catch(error => {if (dialog.isConnected) uiText(message, () => tr(error.message));});
  }
  /* A page setting (docs/91 §11 manage); the answer is the new status. Errors show on the page. */
  async function manage(body, onDone) {
    try {status = await write("/api/history/manage", body); store.historyEnabled = status.state === "ready"; actionError = null; onDone?.();}
    catch (error) {actionError = () => tr("操作失败：") + tr(error.message); current?.render();}
  }
  function confirmDialog(title, lines, action) {
    return new Promise(resolve => {
      const focus = document.activeElement, dialog = el("dialog", "lib-dialog lib-confirm hi-confirm");
      const heading = el("h2", "", typeof title === "function" ? title : () => tr(title));
      heading.id = "history-confirm-title"; dialog.setAttribute("aria-labelledby", heading.id);
      const finish = value => {dialog.close(); dialog.remove(); if (focus?.isConnected) focus.focus(); resolve(value);};
      const header = el("header", "lib-dialog-header"); header.append(heading, iconButton("关闭", "close", () => finish(false)));
      const content = el("div", "lib-dialog-description");
      for (const line of lines) content.append(el("p", "", typeof line === "function" ? line : () => tr(line)));
      const cancel = button("取消", () => finish(false), "lib-button"), ok = button(action, () => finish(true), "lib-button lib-primary");
      const footer = el("footer", "lib-dialog-actions"); footer.append(cancel, ok);
      dialog.append(header, content, footer); dialog.oncancel = event => {event.preventDefault(); finish(false);};
      document.body.append(dialog); dialog.showModal(); cancel.focus();
    });
  }
  /* Enable history on the page, or change its quota (docs/91 §9, §10.1): presets that fit above the
   * partition's free-space floor, each with the retention it buys at the current acquisition load. */
  function openQuota(mode, onDone) {
    const m = status?.manage || {}, enable = mode === "enable", focus = document.activeElement, MiB = 1024 * 1024;
    const dialog = el("dialog", "lib-dialog lib-storage-dialog hi-quota"), heading = text("h2", "", enable ? "启用历史数据" : "调整历史配额");
    heading.id = "history-quota-title"; dialog.setAttribute("aria-labelledby", heading.id);
    let picked = enable ? m.suggestedQuotaMb : m.quotaMb, busy = false;
    const finish = () => {dialog.close(); dialog.remove(); if (focus?.isConnected) focus.focus();};
    const header = el("header", "lib-dialog-header"); header.append(heading, iconButton("关闭", "close", finish));
    const body = el("div", "lib-storage-body hi-quota-body");
    const lead = el("p", "lib-device-space", () => tr("所在分区剩余 ") + size(m.fsFreeBytes) + " / " + size(m.fsSizeBytes) + " · " + tr("安全线 ") + m.minFreePct + "%");
    const span = d => d >= 3650 ? tr("10 年以上") : d >= 365 ? (Math.round(d / 36.5) / 10) + tr(" 年") : Math.max(1, Math.round(d)) + tr(" 天");
    const choices = el("fieldset", "hi-quota-options"); choices.append(text("legend", "", "历史配额"));
    for (const mb of m.quotaOptionsMb || []) {
      const row = el("label", "hi-quota-option"), radio = el("input"), info = el("span", "hi-quota-text"), e = (m.estimates || []).find(x => x.quotaMb === mb);
      radio.type = "radio"; radio.name = "history-quota"; radio.value = String(mb); radio.checked = mb === picked;
      radio.onchange = () => {picked = mb; sync();};
      const tag = !enable && mb === m.quotaMb ? "当前" : enable && mb === m.suggestedQuotaMb ? "建议" : "";
      const estimate = el("span", "lib-muted");   /* each part stays on one line */
      if (e) [() => tr("原始数据约 ") + span(e.rawDays), () => tr("1 分钟摘要约 ") + span(e.m1Days), () => tr("1 小时摘要约 ") + span(e.h1Days)]
        .forEach((part, i) => estimate.append(...(i ? [document.createTextNode(" · ")] : []), el("span", "hi-nowrap", part)));
      else estimate.append(el("span", "", () => tr("当前没有开启记录历史的设备在采集，启用后按实际增长显示")));
      info.append(el("span", "hi-quota-size", () => size(mb * MiB) + (tag ? " · " + tr(tag) : "")), estimate);
      row.append(radio, info); choices.append(row);
    }
    const load = m.load || {}, basis = el("p", "lib-muted", () => load.points ? tr("按当前采集估算（") + load.sources + tr(" 台设备、") + load.points + tr(" 个点位）")
      + tr("，是各层都用满后的大致保留时长；设备增减后会变化。") : tr("没有开启记录历史的设备在采集，暂不估算保留时长。"));
    const devices = text("p", "lib-muted", "只记录在插件页勾选了“记录历史”的设备；新添加的设备默认不记录。");
    const note = text("p", "lib-muted", "历史只在空间不足时删除最早的数据，不按天数删除。历史数据与资料库共用网关的根分区，分区剩余低于安全线时也会删除最早的历史。");
    const warn = el("p", "hi-notice hi-attention"); warn.hidden = true;
    const message = el("div", "hi-notices"); message.hidden = true;
    const cancel = button("取消", finish, "lib-button"), submit = button(enable ? "启用历史" : "保存配额", save, "lib-button lib-primary");
    const footer = el("footer", "lib-dialog-actions"); footer.append(cancel, submit);
    body.append(lead, choices, basis, devices, warn, note, message); dialog.append(header, body, footer);
    dialog.oncancel = event => {event.preventDefault(); finish();};
    document.body.append(dialog); dialog.showModal();
    function sync() {
      const shrink = !enable && picked * MiB < (status?.usageBytes || 0);
      warn.hidden = !shrink;
      if (shrink) {warn.replaceChildren(alertIcon(), el("span", "", () => tr("低于当前占用 ") + size(status.usageBytes) + tr("，保存后会立即删除最早的历史数据。")));}
      submit.disabled = busy || !picked || (!enable && picked === m.quotaMb);
      for (const input of choices.querySelectorAll("input")) input.disabled = busy;
    }
    async function save() {
      busy = true; sync(); notices(message, []);
      try {
        status = await write("/api/history/manage", {action:enable ? "enable" : "quota", quotaMb:picked});
        store.historyEnabled = status.state === "ready"; finish(); onDone?.();
      } catch (error) {if (dialog.isConnected) notices(message, [{text:() => tr(error.message)}]);}
      finally {busy = false; if (dialog.isConnected) sync();}
    }
    sync(); choices.querySelector("input:checked")?.focus();
  }

  /* ---- Chart data ---- */
  function decode(response, item) {
    const c = Object.fromEntries((response.columns || []).map((key, i) => [key, i])), bool = item.type === "bool";
    const num = v => typeof v === "boolean" ? Number(v) : v;
    const buckets = (item.buckets || []).map(r => ({start:r[c.startMs], width:r[c.widthMs], level:r[c.level], count:r[c.count], good:r[c.good],
      bad:r[c.bad], stale:r[c.stale], uncertain:r[c.uncertain], flags:r[c.flags], firstT:r[c.firstMs], first:num(r[c.first]), minT:r[c.minMs],
      min:num(r[c.min]), maxT:r[c.maxMs], max:num(r[c.max]), lastT:r[c.lastMs], last:num(r[c.last]), mean:r[c.mean], std:r[c.std], observedT:r[c.lastObservedMs]}));
    return {...item, bool, buckets, intervals:item.intervals || [], bits:response.flagBits || {}};
  }
  const valid = b => Number.isFinite(b.first);
  function vertices(b) {
    const points = [[b.firstT, b.first], [b.minT, b.min], [b.maxT, b.max], [b.lastT, b.last]].sort((p, q) => p[0] - q[0]), out = [];
    for (const p of points) if (!out.length || out.at(-1)[0] !== p[0] || out.at(-1)[1] !== p[1]) out.push(p);
    return out;
  }
  /* A known gap takes precedence over a bucket's summary. */
  function locate(s, t, tolerance) {
    const gap = s.intervals.find(iv => missingInterval(iv) &&
      (iv.kind === "dropped" ? iv.startMs <= t && t <= iv.endMs : iv.startMs < t && t < iv.endMs));
    if (gap) return {gap};
    const list = s.buckets; let lo = 0, hi = list.length - 1, found = -1;
    while (lo <= hi) {const mid = (lo + hi) >> 1; if (list[mid].start <= t) {found = mid; lo = mid + 1;} else hi = mid - 1;}
    if (found >= 0 && t < list[found].start + Math.max(list[found].width, 1)) return {bucket:list[found], index:found};
    let best = null, distance = Infinity;
    for (const i of [found, found + 1]) {
      const b = list[i]; if (!b) continue;
      const d = Math.abs(centre(b) - t);
      if (d < distance) {distance = d; best = i;}
    }
    return best !== null && distance <= tolerance ? {bucket:list[best], index:best} : {};
  }
  const centre = b => singleSample(b) ? sampleTime(b) : b.start + b.width / 2;
  function ticks(lo, hi, count) {
    const raw = (hi - lo) / count, magnitude = 10 ** Math.floor(Math.log10(raw)), step = [1, 2, 2.5, 5, 10].map(m => m * magnitude).find(s => s >= raw * 0.999);
    const start = Math.floor(lo / step) * step, end = Math.ceil(hi / step) * step, values = [];
    for (let v = start; v <= end + step * 1e-6; v += step) values.push(Number(v.toFixed(10)));
    return {lo:start, hi:end, values};
  }
  const STEPS = [MIN, 2 * MIN, 5 * MIN, 10 * MIN, 15 * MIN, 30 * MIN, HOUR, 2 * HOUR, 3 * HOUR, 6 * HOUR, 12 * HOUR, DAY, 2 * DAY, 7 * DAY, 14 * DAY, 30 * DAY];
  function timeTicks(from, to, room) {
    const step = STEPS.find(s => (to - from) / s <= room) || STEPS.at(-1), out = [];
    const base = new Date(from), hours = step / HOUR;
    base.setHours(step >= DAY ? 0 : step > HOUR ? Math.floor(base.getHours() / hours) * hours : base.getHours(), 0, 0, 0);
    for (let t = base.getTime(); t <= to; ) {
      if (t >= from) out.push(t);
      if (step >= DAY) {const d = new Date(t); d.setDate(d.getDate() + step / DAY); t = d.getTime();} else t += step;
    }
    return {step, values:out};
  }
  function columnsOf(s) {
    const out = [];
    for (const iv of s.intervals) if (missingInterval(iv) && iv.endMs > iv.startMs) out.push([iv.startMs, iv.endMs]);
    for (const b of s.buckets) if (b.count && !valid(b)) out.push([b.start, b.start + Math.max(b.width, 1)]);
    out.sort((a, b) => a[0] - b[0]);
    const merged = [];
    for (const span of out) if (merged.length && span[0] <= merged.at(-1)[1]) merged.at(-1)[1] = Math.max(merged.at(-1)[1], span[1]); else merged.push([...span]);
    return merged;
  }

  /* ---- Detail ---- */
  function detail(route) {
    const root = el("div", "hi-page hi-detail");
    const state = {route:{...route}, dataset:null, series:[], byId:new Map(), selected:[], slots:new Map(), result:null, lastPreset:route.range || "1h"};
    let controller = new AbortController(), dataController, dataRevision = 0, timer, routeTimer, resizeTimer, width = 0, charts = [], disposed = false;
    let hover = null, hoverSource = -1, dragging = false, tablePage = 0, extraNotes = [];
    const crumbs = el("nav", "pl-crumbs hi-crumbs"), crumbName = el("span", "pl-crumb-current");
    uiAttr(crumbs, "aria-label", "历史数据导航"); crumbName.setAttribute("aria-current", "page");
    crumbs.append(button("历史数据", () => navigate({kind:"list"}, true)), icon("chevron"), crumbName);
    const hero = el("header", "pl-detail-header hi-hero"), top = el("div", "pl-detail-top"), actions = el("div", "pl-actions");
    const glyph = el("span", "pl-glyph pl-glyph-large"); glyph.setAttribute("aria-hidden", "true"); glyph.append(icon("history"));
    const copy = button("复制链接", copyLink); copy.prepend(icon("copy"));
    const exporter = button("导出", () => openExport()); exporter.prepend(icon("down")); exporter.setAttribute("aria-haspopup", "dialog"); exporter.disabled = true;
    const attach = button("添加到对话", addToConversation, "pl-button pl-primary"), remover = button("删除历史", () => removeHistory());
    actions.append(exporter, copy, remover, attach);
    const create = openAppCreation && button("创建应用", () => {
      const history = visibleReference(); if (!history) return;
      const id = state.dataset.sourceInstanceId, device = sources?.get(id);
      const references = device ? [{kind:"device", instanceId:id, name:device.name || history.name}, history] : [history];
      return openAppCreation({name:history.name, references});
    });
    if (create) {create.disabled = true; actions.append(create);}
    top.append(glyph, actions);
    const title = el("h1"), summary = el("p", "pl-muted hi-summary"), pills = el("div", "hi-pills");
    hero.append(top, title, summary, pills);
    const alerts = el("div", "hi-notices"); alerts.hidden = true;
    const latestTitle = text("h2", "pl-section-title", "最后读数"), latest = el("div", "gc-metrics hi-readings");
    const chartTitle = text("h2", "pl-section-title", "历史曲线"), controls = el("div", "hi-controls");
    const presets = el("div", "lib-tabs hi-presets"), presetButtons = new Map();
    presets.setAttribute("role", "group"); uiAttr(presets, "aria-label", "时间范围");
    for (const [key, , name] of PRESETS) {const b = button(name, () => setRange({range:key}), "lib-tab"); presetButtons.set(key, b); presets.append(b);}
    const rangeText = el("span", "hi-range"), recent = button("回到最近", () => setRange({range:state.lastPreset}));
    const modes = el("div", "lib-tabs hi-modes"), modeButtons = new Map();
    modes.setAttribute("role", "group"); uiAttr(modes, "aria-label", "显示方式");
    for (const [key, name] of [["split", "分图"], ["overlay", "叠加"]]) {const b = button(name, () => setView(key), "lib-tab"); modeButtons.set(key, b); modes.append(b);}
    const picker = el("div", "pl-menu-wrap hi-picker"), pickerButton = el("button", "pl-button hi-picker-button"), pickerLabel = el("span"), menu = el("div", "pl-menu hi-menu");
    pickerButton.type = "button"; pickerButton.setAttribute("aria-haspopup", "true"); pickerButton.setAttribute("aria-expanded", "false");
    pickerButton.append(pickerLabel, icon("chevron")); menu.hidden = true; picker.append(pickerButton, menu);
    const range = el("div", "hi-range-row"); range.append(presets, rangeText, recent);
    const view = el("div", "hi-view-row"); view.append(picker, modes);
    controls.append(range, view);
    const host = el("div", "hi-charts"), legendNote = el("p", "hi-legend-note"); legendNote.hidden = true;
    const line = el("p", "lib-list-status lib-muted hi-status-line"); line.setAttribute("role", "status"); line.hidden = true;
    const tableBox = el("details", "pl-data hi-section"), tableBody = el("div", "hi-section-body");
    tableBox.append(text("summary", "", "数值视图"), tableBody);
    const statsBox = el("details", "pl-data hi-section"), statsBody = el("div", "hi-section-body");
    statsBox.append(text("summary", "", "质量与统计"), statsBody);
    const diagBox = el("details", "pl-data hi-section"), diagBody = el("div", "hi-section-body");
    diagBox.append(text("summary", "", "诊断信息"), diagBody);
    root.append(crumbs, hero, alerts, latestTitle, latest, chartTitle, controls, line, host, legendNote, tableBox, statsBox, diagBox);
    tableBox.ontoggle = () => {if (tableBox.open) renderTable();};
    statsBox.ontoggle = () => {if (statsBox.open) renderStats();};
    diagBox.ontoggle = () => {if (diagBox.open) renderDiag();};

    const span = () => PRESETS.find(p => p[0] === state.route.range)?.[1] || DAY;
    const bounds = () => {if (state.route.from !== undefined) return [state.route.from, state.route.to]; const to = Date.now(); return [to - span(), to];};
    function writeRoute(push = false) {
      clearTimeout(routeTimer);
      const url = location.pathname + hashOf(state.route);
      if (push) history.pushState(null, "", url); else routeTimer = setTimeout(() => {if (!disposed) history.replaceState(null, "", url);}, 200);
    }
    function setRange(next) {
      const r = {...state.route}; delete r.from; delete r.to; delete r.range; Object.assign(r, next);
      if (next.range) state.lastPreset = next.range;
      state.route = r; writeRoute(); renderControls(); loadData(true); schedule();
    }
    function setView(mode) {if (state.route.view !== mode) {state.route = {...state.route, view:mode}; writeRoute(); renderControls(); draw();}}
    function assignSlots() {
      for (const id of [...state.slots.keys()]) if (!state.selected.includes(id)) state.slots.delete(id);
      for (const id of state.selected) if (!state.slots.has(id)) {
        const used = new Set(state.slots.values()); let slot = 1;
        while (used.has(slot) && slot <= OVERLAY_MAX) slot++;
        state.slots.set(id, slot <= OVERLAY_MAX ? slot : 0);
      }
    }
    function toggleSeries(id, on) {
      const chosen = new Set(state.selected); if (on) chosen.add(id); else chosen.delete(id);
      if (!chosen.size || chosen.size > MAX_SELECTED) return;
      state.selected = state.series.filter(s => chosen.has(s.id)).map(s => s.id);
      assignSlots(); state.route = {...state.route, series:state.selected}; writeRoute(); renderControls(); renderMenu(); loadData(true);
    }
    function renderControls() {
      if (create) create.disabled = !state.dataset || !state.selected.length;
      const fixed = state.route.from !== undefined;
      for (const [key, b] of presetButtons) b.setAttribute("aria-pressed", String(!fixed && state.route.range === key));
      for (const [key, b] of modeButtons) b.setAttribute("aria-pressed", String(state.route.view === key));
      recent.hidden = !fixed; rangeText.hidden = !fixed;
      uiText(rangeText, () => fixed ? when(state.route.from) + " – " + when(state.route.to) : "");
      uiText(pickerLabel, () => tr("点位 ") + state.selected.length + " / " + state.series.filter(s => !s.retired).length);
    }
    function renderMenu() {
      menu.replaceChildren();
      for (const [heading, group] of [["", state.series.filter(s => !s.retired)], ["已替代的旧版本", state.series.filter(s => s.retired)]]) {
        if (!group.length) continue;
        if (heading) menu.append(text("p", "hi-menu-heading", heading));
        for (const s of group) {
          const row = el("label", "hi-menu-item"), box = el("input"), chosen = state.selected.includes(s.id);
          box.type = "checkbox"; box.checked = chosen;
          box.disabled = chosen ? state.selected.length === 1 : state.selected.length >= MAX_SELECTED;
          box.onchange = () => toggleSeries(s.id, box.checked);
          row.append(box, el("span", "", () => (s.name || s.key) + (s.unit ? " · " + s.unit : "") + (s.retired ? " · " + tr("版本 ") + s.schemaRevision : "")));
          menu.append(row);
        }
      }
      menu.append(text("p", "hi-menu-heading", "最多同时查看 8 个点位"));
    }
    function openMenu(open) {
      menu.hidden = !open; pickerButton.setAttribute("aria-expanded", String(open));
      if (open) {renderMenu(); menu.querySelector("input:not(:disabled)")?.focus();}
    }
    pickerButton.onclick = () => openMenu(menu.hidden);
    const outside = event => {if (!menu.hidden && !picker.contains(event.target)) openMenu(false);};
    const escape = event => {if (!menu.hidden && event.key === "Escape") {event.stopPropagation(); openMenu(false); pickerButton.focus();}};
    document.addEventListener("pointerdown", outside, true); document.addEventListener("keydown", escape, true);

    function sourceState() {
      const current = state.series.filter(s => !s.retired);
      let lastAt = -1, quality = null;
      for (const s of current) if ((s.lastObserved?.timeMs ?? -1) > lastAt) {lastAt = s.lastObserved.timeMs; quality = s.lastObserved.quality;}
      return {...state.dataset, lastObservedMs:lastAt, lastQuality:quality};
    }
    function renderHeader() {
      const d = sourceState(), name = d.name || tr("未命名设备"), count = state.series.filter(s => !s.retired).length;
      title.textContent = name; crumbName.textContent = name;
      uiText(summary, () => count + tr(" 个点位") + (okTime(d.rawOldestMs) ? " · " + tr("原始数据自 ") + when(d.rawOldestMs, "date") : "")
        + (okTime(d.lastObservedMs) ? " · " + tr("最后采集 ") + when(d.lastObservedMs) : ""));
      pills.replaceChildren(pill(recordState(d)));
    }
    function renderLatest() {
      latest.replaceChildren();
      for (const s of state.series.filter(x => !x.retired).slice(0, 24)) {
        const item = el("div", "gc-reading"), seen = s.lastObserved, good = s.lastGood, bool = s.type === "bool";
        const failed = seen && seen.quality !== "good", shown = failed ? good : seen;
        item.append(el("div", "gc-point-name", s.name || s.key), el("div", "gc-value", shown ? reading(shown.value, s.unit, bool) : "—"));
        item.append(el("div", "gc-muted", () => !seen ? tr("尚无数据") : !failed ? when(seen.timeMs, "seconds")
          : tr(QUALITY[seen.quality] || "质量未知") + " · " + when(seen.timeMs, "seconds") + (good ? " · " + tr("显示最后有效值（") + when(good.timeMs) + tr("）") : "")));
        latest.append(item);
      }
    }
    function renderNotices() {
      const items = [...storeNotices()], results = state.result?.series || [];
      if (state.missing) items.push({text:() => tr("有 ") + state.missing + tr(" 个点位已不存在，已从视图中移除。")});
      if (results.some(s => s.limitedByRetention)) items.push({text:"部分数据已过期：所选时段早于仍可查询的数据，只显示可查询的部分。"});
      if (results.some(s => s.truncated)) items.push({text:"数据量超过单次读取上限，部分时段未显示，请缩小时间范围。"});
      if (results.some(s => s.status === "partially_unreadable")) items.push({attention:true, text:"部分历史数据块已损坏，相关时段无法读取。"});
      const failed = results.filter(s => s.status === "error" || s.status === "busy");
      if (failed.length) items.push({attention:true, text:() => tr("部分点位暂时无法读取：") + failed.map(s => s.name || s.key).join("、")});
      items.push(...extraNotes);
      notices(alerts, items);
    }
    async function loadMeta(first) {
      const data = await api("/api/history/datasets/" + encodeURIComponent(state.route.id) + "/series?includeRetired=1", {signal:controller.signal});
      if (disposed) return;
      state.dataset = data.dataset; state.series = data.items || []; state.byId = new Map(state.series.map(s => [s.id, s]));
      if (first) {
        const wanted = state.route.series || [], missing = wanted.filter(id => !state.byId.has(id));
        state.selected = wanted.filter(id => state.byId.has(id));
        if (!state.selected.length) state.selected = state.series.filter(s => !s.retired).slice(0, 4).map(s => s.id);
        state.missing = missing.length; assignSlots();
        if (missing.length || !wanted.length) {state.route = {...state.route, series:state.selected}; history.replaceState(null, "", location.pathname + hashOf(state.route));}
      }
      renderHeader(); renderLatest(); renderControls();
    }
    function clearCharts() {
      for (const c of charts) c.dispose();
      charts = []; host.replaceChildren();
    }
    async function loadData(reset = false) {
      const serial = ++dataRevision; dataController?.abort(); dataController = new AbortController();
      if (reset) {
        state.result = null; exporter.disabled = true; tablePage = 0;
        hover = null; hoverSource = -1; dragging = false; extraNotes = [];
        clearCharts(); legendNote.hidden = true; renderNotices();
        if (tableBox.open) renderTable();
        if (statsBox.open) renderStats();
        if (diagBox.open) renderDiag();
      }
      const signal = dataController.signal, [from, to] = bounds(), ids = state.selected.slice();
      width = Math.max(280, Math.round(host.clientWidth || root.clientWidth || 960));
      if (!state.result) {line.hidden = false; uiText(line, () => tr("正在读取历史…"));}
      try {
        const chunks = [];
        for (let i = 0; i < ids.length; i += QUERY_MAX) chunks.push(ids.slice(i, i + QUERY_MAX));
        const parts = await Promise.all(chunks.map(c => send("/api/history/query", {schemaVersion:1, datasetId:state.route.id, seriesIds:c,
          fromMs:Math.floor(from), toMs:Math.ceil(to), viewportWidth:Math.min(8192, Math.max(64, width - 72)), resolution:"auto"}, signal)));
        if (serial !== dataRevision || disposed) return;
        state.result = {from, to, series:parts.flatMap(p => (p.series || []).map(s => decode(p, s)))};
        exporter.disabled = !ids.length; line.hidden = true; draw();
      } catch (error) {
        if (serial !== dataRevision || disposed || signal.aborted) return;
        uiText(line, () => tr("历史读取失败：") + tr(error.message)); line.hidden = false;
      }
    }
    function schedule() {
      clearTimeout(timer);
      if (disposed || state.route.from !== undefined) return;
      const every = span() <= HOUR ? 10000 : span() <= DAY ? 30000 : 120000;
      timer = setTimeout(async () => {
        if (!disposed && !document.hidden && !page.hidden && !dragging) {
          try {await loadMeta(false);} catch (_) { /* Keep the last readings on a transient failure. */ }
          await loadData();
        }
        schedule();
      }, every);
    }

    /* Charts. Split: one series per chart, --accent. Overlay: same unit per chart, colour slots. */
    function groups(items) {
      if (state.route.view !== "overlay") return items.map(s => [s]);
      const out = new Map();
      for (const s of items) {const key = s.bool ? "bool:" + s.seriesId : "unit:" + (s.unit || ""); if (!out.has(key)) out.set(key, []); out.get(key).push(s);}
      return [...out.values()];
    }
    function draw() {
      if (!state.result || disposed) return;
      clearCharts();
      const items = state.selected.map(id => state.result.series.find(s => s.seriesId === id)).filter(s => s && s.status !== "error" && s.status !== "busy");
      const sets = groups(items), narrow = compact.matches, overlay = state.route.view === "overlay";
      let partial = false, gaps = false; extraNotes = [];
      if (overlay && sets.some(g => g.length > OVERLAY_HINT)) extraNotes.push({text:"叠加超过 4 条曲线时不易分辨，建议改用分图。"});
      if (sets.some(g => g.length > OVERLAY_MAX)) extraNotes.push({text:"同一张图最多叠加 7 条曲线，其余点位请改用分图查看。"});
      sets.forEach((set, index) => {
        const drawn = set.slice(0, OVERLAY_MAX), colored = drawn.length > 1;
        const lines = drawn.map(s => ({s, meta:state.byId.get(s.seriesId) || {}, color:colored ? "var(--series-" + (state.slots.get(s.seriesId) || 1) + ")" : "var(--accent)"}));
        const main = overlay || sets.length === 1, height = main ? (narrow ? 200 : 280) : (narrow ? 96 : 120);
        const c = chart(lines, {index, from:state.result.from, to:state.result.to, height, axis:index === sets.length - 1,
          envelope:drawn.length <= 2, endLabels:!narrow && drawn.length >= OVERLAY_HINT});
        charts.push(c); host.append(c.root); partial ||= c.partial; gaps ||= c.gaps;
      });
      if (!items.length) host.append(text("p", "lib-muted", "所选点位暂时无法读取。"));
      const parts = [];
      if (gaps) parts.push("灰色竖条表示缺测或读取失败");
      if (partial) parts.push("虚线表示该时段数据不完整");
      legendNote.hidden = !parts.length; uiText(legendNote, () => parts.map(tr).join(tr("；")) + (parts.length ? tr("。") : ""));
      renderNotices();
      if (hover !== null) hoverAt(hover, charts[hoverSource] || null);
      if (tableBox.open) renderTable(); if (statsBox.open) renderStats(); if (diagBox.open) renderDiag();
    }
    function hoverAt(t, source) {
      hover = t; hoverSource = source ? charts.indexOf(source) : -1;
      for (const c of charts) c.setHover(t, c === source);
    }
    function tipRows(t) {
      const out = [];
      for (const c of charts) for (const l of c.lines) {
        const r = locate(l.s, t, Math.max(l.meta.expectedMs || 0, 1000));
        let main, sub;
        if (r.bucket && valid(r.bucket)) {
          const b = r.bucket, sample = singleSample(b);
          main = l.s.bool ? reading(b.last, "", true) + (b.min !== b.max ? " · " + tr("期间有切换") : "")
            : sample ? reading(b.last, l.s.unit) : tr("均值 ") + reading(Number.isFinite(b.mean) ? b.mean : b.last, l.s.unit);
          sub = (sample || l.s.bool ? "" : tr("范围 ") + amount(b.min) + " – " + amount(b.max) + " · ") + qualityText(b) + " · " + grain(b);
        } else if (r.bucket) {main = tr(r.bucket.bad ? "读取失败" : "无有效值"); sub = qualityText(r.bucket) + " · " + grain(r.bucket);}
        else if (r.gap) {main = tr(KINDS[r.gap.kind] || "缺测"); sub = when(r.gap.startMs, "seconds") + " – " + when(r.gap.endMs, "seconds");}
        else {main = "—"; sub = tr("此时段没有记录");}
        if (r.bucket && partialBucket(l.s, r.bucket)) sub += " · " + tr("含所选范围外的汇总数据");
        out.push({name:l.s.name || l.s.key, color:c.colored ? l.color : null, main, sub});
      }
      return out;
    }
    function chart(lines, o) {
      const figure = el("figure", "hi-chart"), head = el("figcaption", "hi-chart-head"), first = lines[0].s, colored = lines.length > 1;
      if (!colored) head.append(el("span", "hi-chart-name", first.name || first.key));
      else {
        const legend = el("div", "hi-legend");
        for (const l of lines) {const item = el("span", "hi-legend-item"), mark = el("span", "hi-swatch"); mark.style.setProperty("--swatch", l.color); item.append(mark, el("span", "", l.s.name || l.s.key)); legend.append(item);}
        head.append(legend);
      }
      if (first.unit) head.append(el("span", "hi-chart-unit", first.unit));
      const plot = el("div", "hi-plot"), tip = el("div", "hi-tip"); tip.hidden = true; plot.tabIndex = 0; plot.setAttribute("role", "img");
      const narrow = compact.matches, axisH = o.axis ? (narrow ? 24 : 28) : 0, W = width, H = o.height + axisH, bool = first.bool;
      let lo = Infinity, hi = -Infinity, partial = false;
      for (const l of lines) for (const b of l.s.buckets) if (valid(b)) {lo = Math.min(lo, b.min, b.first); hi = Math.max(hi, b.max, b.first);}
      const blank = !Number.isFinite(lo);
      if (blank) {lo = 0; hi = 1;}
      if (hi - lo < 1e-9) {const pad = Math.max(Math.abs(hi) * 0.05, 0.5); lo -= pad; hi += pad;}
      const yt = blank ? {lo:0, hi:1, values:[]} : bool ? {lo:-0.25, hi:1.25, values:[0, 1]} : ticks(lo, hi, o.height >= 200 ? 4 : 2);
      const labelOf = v => bool ? tr(v ? "开启" : "关闭") : amount(v);
      const left = Math.min(72, Math.max(32, 10 + 6.6 * Math.max(0, ...yt.values.map(v => labelOf(v).length))));
      const right = o.endLabels ? Math.min(124, 22 + 7 * Math.max(...lines.map(l => (l.s.name || l.s.key).length))) : 12;
      const py0 = 8, py1 = o.height - 6, plotW = Math.max(40, W - left - right);
      const X = t => left + (t - o.from) / (o.to - o.from) * plotW, Y = v => py1 - (v - yt.lo) / (yt.hi - yt.lo) * (py1 - py0);
      const canvas = svg("svg", {class:"hi-svg", viewBox:"0 0 " + W + " " + H, width:W, height:H, "aria-hidden":"true"});
      const cols = columnsOf({intervals:lines.flatMap(l => l.s.intervals), buckets:lines.flatMap(l => l.s.buckets)});
      for (const [a, b] of cols) {
        const x0 = Math.max(left, X(a)), x1 = Math.min(left + plotW, X(b));
        if (x1 - x0 >= 0.5) canvas.append(svg("rect", {x:x0, y:0, width:Math.max(1, x1 - x0), height:o.height, class:"hi-gap"}));
      }
      for (const v of yt.values) {
        const y = Y(v); canvas.append(svg("line", {x1:left, x2:left + plotW, y1:y, y2:y, class:"hi-grid"}));
        const label = svg("text", {x:left - 8, y:y + 4, class:"hi-tick", "text-anchor":"end"}); label.textContent = labelOf(v); canvas.append(label);
      }
      if (blank) {
        const note = svg("text", {x:left + plotW / 2, y:o.height / 2 + 4, class:"hi-empty-plot", "text-anchor":"middle"});
        note.textContent = tr(cols.length ? "所选时段没有有效读数" : "所选时段没有记录"); canvas.append(note);
      }
      const clipId = "hi-plot-clip-" + ++nextClipId, clip = svg("clipPath", {id:clipId});
      clip.append(svg("rect", {x:left, y:0, width:plotW, height:o.height}));
      const curves = svg("g", {"clip-path":"url(#" + clipId + ")"});
      canvas.append(clip, curves);
      const ends = [];
      for (const l of lines) {
        const s = l.s, maxGap = l.meta.maxGapMs ? Math.max(l.meta.maxGapMs, 3 * (s.bucketMs || 0)) : Infinity;
        const broken = (a, b) => b - a > maxGap || s.intervals.some(iv => iv.startMs === iv.endMs
          ? a < iv.startMs && iv.startMs <= b
          : iv.startMs < b && iv.endMs > a);
        const runs = [], envelope = []; let run = null, band = null, prev = null;
        for (const b of s.buckets) {
          const dashed = partialBucket(s, b);
          partial ||= dashed;
          if (!valid(b)) {run = band = prev = null; continue;}
          const flagged = b.flags & ((s.bits.gap || 1) | (s.bits.clock || 2));
          const intervalKnown = s.intervals.some(iv => iv.startMs < b.start + b.width && iv.endMs >= b.start);
          const uncertain = flagged && (s.intervalsTruncated || !intervalKnown);
          if (uncertain) run = band = prev = null;
          for (const point of vertices(b)) {
            if (prev && (uncertain || broken(prev[0], point[0]))) run = band = prev = null;
            if (!run || run.dashed !== dashed) {run = {dashed, points:run && prev ? [prev] : []}; runs.push(run);}
            run.points.push(point); prev = point;
          }
          if (uncertain) run = band = prev = null;
          if (o.envelope && !bool && b.level !== "raw" && b.count > 1 && !flagged && !intervalKnown && !dashed) {
            if (!band) {band = []; envelope.push(band);}
            band.push(b);
          } else band = null;
        }
        for (const part of envelope) {
          let d = "";
          if (part.length === 1) {const b = part[0]; d = "M" + X(b.start) + " " + Y(b.max) + "H" + X(b.start + b.width) + "V" + Y(b.min) + "H" + X(b.start) + "Z";}
          else {
            part.forEach((b, i) => {d += (i ? "L" : "M") + X(centre(b)).toFixed(1) + " " + Y(b.max).toFixed(1);});
            for (let i = part.length - 1; i >= 0; i--) d += "L" + X(centre(part[i])).toFixed(1) + " " + Y(part[i].min).toFixed(1);
            d += "Z";
          }
          const shape = svg("path", {d, class:"hi-envelope"}); shape.style.setProperty("--line", colored ? l.color : "var(--text)");
          shape.classList.toggle("hi-envelope-own", colored); curves.append(shape);
        }
        for (const r of runs) {
          let d = "";
          r.points.forEach((p, i) => {
            const x = X(p[0]).toFixed(1), y = Y(p[1]).toFixed(1);
            d += !i ? "M" + x + " " + y : bool ? "H" + x + "V" + y : "L" + x + " " + y;
          });
          if (r.points.length === 1) d += "h0.01";
          const path = svg("path", {d, class:"gc-line hi-line" + (r.dashed ? " hi-dashed" : "")}); path.style.stroke = l.color; curves.append(path);
        }
        const last = runs.at(-1)?.points.at(-1);
        if (last) ends.push({l, y:Y(last[1])});
      }
      if (o.endLabels && ends.length) {
        ends.sort((a, b) => a.y - b.y);
        for (let i = 1; i < ends.length; i++) ends[i].y = Math.max(ends[i].y, ends[i - 1].y + 14);
        for (let i = ends.length - 1; i >= 0; i--) ends[i].y = Math.min(ends[i].y, (i === ends.length - 1 ? py1 + 4 : ends[i + 1].y - 14));
        for (const e of ends) {
          const mark = svg("line", {x1:left + plotW + 4, x2:left + plotW + 12, y1:e.y, y2:e.y, class:"hi-end-mark"}); mark.style.stroke = e.l.color;
          const label = svg("text", {x:left + plotW + 16, y:e.y + 4, class:"hi-end-label"}); label.textContent = e.l.s.name || e.l.s.key;
          canvas.append(mark, label);
        }
      }
      if (o.axis) {
        canvas.append(svg("line", {x1:left, x2:left + plotW, y1:o.height, y2:o.height, class:"hi-baseline"}));
        const tt = timeTicks(o.from, o.to, Math.max(2, Math.floor(plotW / (narrow ? 72 : 96))));
        for (const t of tt.values) {
          const x = X(t); if (x < left + 12 || x > left + plotW - 12) continue;
          const midnight = new Date(t).getHours() === 0 && new Date(t).getMinutes() === 0;
          const label = svg("text", {x, y:o.height + (narrow ? 16 : 18), class:"hi-tick hi-time", "text-anchor":"middle"});
          label.textContent = tt.step >= DAY || midnight ? when(t, "day") : when(t, "clock"); canvas.append(label);
        }
      }
      const cross = svg("line", {y1:0, y2:o.height, class:"hi-cross"}), dots = lines.map(l => {const c = svg("circle", {r:4, class:"hi-dot"}); c.style.fill = l.color; return c;});
      const brush = svg("rect", {y:0, height:o.height, class:"hi-brush"});
      cross.style.display = brush.style.display = "none"; for (const c of dots) c.style.display = "none";
      canvas.append(cross, ...dots, brush); plot.append(canvas, tip);
      const first0 = lines[0], tolerance = Math.max(first0.meta.expectedMs || 0, 1000);
      const snap = t => {const r = locate(first0.s, t, tolerance); return r.bucket && singleSample(r.bucket) ? centre(r.bucket) : t;};
      const toTime = clientX => {const rect = canvas.getBoundingClientRect(), x = (clientX - rect.left) * W / rect.width; return o.from + (x - left) / plotW * (o.to - o.from);};
      const self = {root:figure, lines, colored, partial, gaps:cols.length > 0, setHover, dispose() {}};
      function setHover(t, own) {
        const inside = t !== null && t >= o.from && t <= o.to;
        cross.style.display = inside ? "" : "none";
        if (!inside) {for (const c of dots) c.style.display = "none"; tip.hidden = true; return;}
        const x = X(t); cross.setAttribute("x1", x); cross.setAttribute("x2", x);
        lines.forEach((l, i) => {
          const r = locate(l.s, t, Math.max(l.meta.expectedMs || 0, 1000)), b = r.bucket;
          if (!b || !valid(b)) {dots[i].style.display = "none"; return;}
          const v = singleSample(b) || bool ? b.last : Number.isFinite(b.mean) ? b.mean : b.last;
          dots[i].setAttribute("cx", x); dots[i].setAttribute("cy", Y(v)); dots[i].style.display = "";
        });
        tip.hidden = !own;
        if (!own) return;
        const r0 = locate(first0.s, t, tolerance), b0 = r0.bucket;
        const heading = b0 ? bucketTime(b0) : when(t, "seconds");
        tip.replaceChildren(el("p", "hi-tip-time", heading));
        for (const row of tipRows(t)) {
          const item = el("div", "hi-tip-row"), name = el("span", "hi-tip-name");
          if (row.color) {const mark = el("span", "hi-swatch"); mark.style.setProperty("--swatch", row.color); name.append(mark);}
          name.append(el("span", "", row.name)); item.append(name, el("span", "hi-tip-value", row.main), el("span", "hi-tip-sub", row.sub)); tip.append(item);
        }
        const rect = canvas.getBoundingClientRect(), scale = rect.width / W, px = x * scale, room = plot.clientWidth;
        tip.style.left = Math.max(0, Math.min(room - tip.offsetWidth, px + 14 + tip.offsetWidth > room ? px - tip.offsetWidth - 14 : px + 14)) + "px";
      }
      let drag = null;
      plot.onpointerdown = event => {
        if (event.button !== 0) return;
        drag = {x:event.clientX, t:toTime(event.clientX), moved:false}; plot.setPointerCapture?.(event.pointerId);
      };
      plot.onpointermove = event => {
        if (drag) {
          if (Math.abs(event.clientX - drag.x) > 6) {drag.moved = true; dragging = true;}
          if (drag.moved) {
            const a = Math.max(o.from, Math.min(drag.t, toTime(event.clientX))), b = Math.min(o.to, Math.max(drag.t, toTime(event.clientX)));
            brush.setAttribute("x", X(a)); brush.setAttribute("width", Math.max(0, X(b) - X(a))); brush.style.display = "";
            hoverAt(null, null); return;
          }
        }
        hoverAt(snap(toTime(event.clientX)), self);
      };
      plot.onpointerup = event => {
        const d = drag; drag = null; dragging = false; brush.style.display = "none";
        if (!d) return;
        if (d.moved) {
          const a = Math.max(o.from, Math.min(d.t, toTime(event.clientX))), b = Math.min(o.to, Math.max(d.t, toTime(event.clientX)));
          if (b - a >= MIN) setRange({from:Math.floor(a), to:Math.ceil(b)});
          else {const mid = (a + b) / 2; setRange({from:Math.floor(mid - MIN / 2), to:Math.ceil(mid + MIN / 2)});}
        } else hoverAt(snap(toTime(event.clientX)), self);
      };
      plot.onpointercancel = () => {drag = null; dragging = false; brush.style.display = "none";};
      plot.onpointerleave = () => {if (!drag) hoverAt(null, null);};
      plot.onblur = () => {if (hoverSource === charts.indexOf(self)) hoverAt(null, null);};
      plot.onkeydown = event => {
        const times = first0.s.buckets.filter(valid).map(b => Math.max(o.from, Math.min(o.to, b.firstT)));
        if (!times.length) return;
        let index = -1;
        if (hover !== null) {let best = Infinity; times.forEach((t, i) => {const d = Math.abs(t - hover); if (d < best) {best = d; index = i;}});}
        if (event.key === "ArrowRight") index = index < 0 ? 0 : Math.min(times.length - 1, index + 1);
        else if (event.key === "ArrowLeft") index = index < 0 ? times.length - 1 : Math.max(0, index - 1);
        else if (event.key === "Home") index = 0;
        else if (event.key === "End") index = times.length - 1;
        else if (event.key === "Escape") {hoverAt(null, null); return;}
        else return;
        event.preventDefault(); hoverAt(times[index], self);
      };
      const stats = lines.map(l => {
        if (incomplete(l.s)) return (l.s.name || l.s.key) + tr("，数据覆盖不完整");
        let min = null, max = null;
        for (const b of l.s.buckets) if (valid(b)) {if (!min || b.min < min.v) min = {v:b.min, t:b.minT}; if (!max || b.max > max.v) max = {v:b.max, t:b.maxT};}
        const lastValid = l.s.buckets.filter(valid).at(-1);
        return (l.s.name || l.s.key) + (min ? tr("，最低 ") + reading(min.v, l.s.unit, bool) + tr("（") + when(min.t) + tr("）") + tr("，最高 ") + reading(max.v, l.s.unit, bool)
          + tr("（") + when(max.t) + tr("）") + tr("，最新 ") + reading(lastValid.last, l.s.unit, bool) : tr("，所选时段没有有效数据"));
      });
      uiAttr(plot, "aria-label", () => tr("历史曲线 ") + when(o.from) + " – " + when(o.to) + "：" + stats.join("；") + tr("。用左右方向键逐点查看。"));
      figure.append(head, plot);
      return self;
    }

    /* Value view: newest first, paged by time; the same numbers the tooltip shows. */
    function renderTable() {
      const items = state.selected.map(id => state.result?.series.find(s => s.seriesId === id)).filter(Boolean);
      tableBody.replaceChildren();
      if (!items.length) {tableBody.append(text("p", "lib-muted", "暂无数据。")); return;}
      const spans = new Map();
      items.forEach((s, i) => {
        for (const b of s.buckets) {
          const start = singleSample(b) ? sampleTime(b) : b.start;
          const width = singleSample(b) ? 0 : b.width;
          const key = start + ":" + width;
          if (!spans.has(key)) spans.set(key, {start, width, bucket:b, cells:new Array(items.length).fill(null)});
          spans.get(key).cells[i] = b;
        }
      });
      const rows = [...spans.values()].sort((a, b) => b.start - a.start || a.width - b.width);
      const pages = Math.max(1, Math.ceil(rows.length / PAGE_ROWS));
      tablePage = Math.min(tablePage, pages - 1);
      const wrap = el("div", "gc-table-wrap hi-table-wrap"), table = el("table", "gc-table hi-table"), head = el("tr"), body = el("tbody");
      head.append(text("th", "", "时间")); for (const s of items) head.append(el("th", "", (s.name || s.key) + (s.unit ? tr("（") + s.unit + tr("）") : "")));
      const thead = el("thead"); thead.append(head); table.append(thead, body);
      for (const {bucket, cells} of rows.slice(tablePage * PAGE_ROWS, (tablePage + 1) * PAGE_ROWS)) {
        const row = el("tr");
        row.append(el("td", "hi-table-time", bucketTime(bucket)));
        cells.forEach((b, i) => {
          if (!b) {row.append(el("td")); return;}
          const s = items[i];
          let value;
          if (!valid(b)) value = tr(b.bad ? "读取失败" : "无有效值");
          else if (singleSample(b) || s.bool) value = reading(b.last, "", s.bool) + (s.bool && b.min !== b.max ? " · " + tr("期间有切换") : "");
          else value = amount(Number.isFinite(b.mean) ? b.mean : b.last) + tr("（") + amount(b.min) + " – " + amount(b.max) + tr("）");
          if (!singleSample(b)) value += " · " + grain(b) + (b.count === b.good ? "" : " · " + qualityText(b));
          if (partialBucket(s, b)) value += " · " + tr("含所选范围外的汇总数据");
          row.append(el("td", "", value));
        });
        body.append(row);
      }
      wrap.append(table);
      const pager = el("div", "hi-pager"), prev = iconButton("较新", "chevron", () => {tablePage--; renderTable();}), next = iconButton("较早", "chevron", () => {tablePage++; renderTable();});
      prev.classList.add("hi-prev"); prev.disabled = tablePage === 0; next.disabled = tablePage >= pages - 1;
      pager.append(prev, el("span", "lib-muted", (tablePage + 1) + " / " + pages), next);
      const aggregated = items.some(s => s.buckets.some(b => !singleSample(b)));
      tableBody.append(text("p", "lib-muted", aggregated ? "汇总时段显示均值，括号内为该时段的最低与最高值。" : "按采样时间显示原始读数。"), wrap, pager);
    }
    function renderStats() {
      const items = state.selected.map(id => state.result?.series.find(s => s.seriesId === id)).filter(Boolean);
      statsBody.replaceChildren();
      if (!items.length) {statsBody.append(text("p", "lib-muted", "暂无数据。")); return;}
      const wrap = el("div", "gc-table-wrap hi-table-wrap"), table = el("table", "gc-table hi-table"), head = el("tr"), body = el("tbody");
      for (const name of ["点位", "读数", "有效", "失败", "其他", "最低", "最高", "平均"]) head.append(text("th", "", name));
      const thead = el("thead"); thead.append(head); table.append(thead, body);
      let missingStats = false;
      for (const s of items) {
        const row = el("tr");
        row.append(el("td", "", s.name || s.key));
        if (incomplete(s)) {
          missingStats = true;
          for (let i = 0; i < 7; i++) row.append(el("td", "", "—"));
          body.append(row);
          continue;
        }
        let count = 0, good = 0, bad = 0, other = 0, min = null, max = null, sum = 0, weight = 0;
        for (const b of s.buckets) {
          count += b.count; good += b.good; bad += b.bad; other += b.stale + b.uncertain;
          if (!valid(b)) continue;
          if (!min || b.min < min.v) min = {v:b.min, t:b.minT};
          if (!max || b.max > max.v) max = {v:b.max, t:b.maxT};
          const mean = Number.isFinite(b.mean) ? b.mean : b.last; if (Number.isFinite(mean) && b.good) {sum += mean * b.good; weight += b.good;}
        }
        for (const value of [String(count), String(good), String(bad), String(other),
          min ? reading(min.v, s.unit, s.bool) + tr("（") + when(min.t) + tr("）") : "—", max ? reading(max.v, s.unit, s.bool) + tr("（") + when(max.t) + tr("）") : "—",
          weight && !s.bool ? reading(sum / weight, s.unit) : "—"]) row.append(el("td", "", value));
        body.append(row);
      }
      wrap.append(table); statsBody.append(wrap);
      if (missingStats) statsBody.append(text("p", "lib-muted", "数据覆盖不完整的点位以破折号标记，无法计算所选时段的统计。"));
      const events = el("ul", "hi-events");
      for (const s of items) for (const iv of s.intervals.slice(0, 20))
        events.append(el("li", "", (s.name || s.key) + " · " + tr(KINDS[iv.kind] || iv.kind) + " · " + when(iv.startMs, "seconds") + " – " + when(iv.endMs, "seconds")
          + (iv.endMs > iv.startMs ? tr("（") + duration(iv.endMs - iv.startMs) + tr("）") : "")));
      statsBody.append(text("h3", "hi-subtitle", "质量区间"), events.children.length ? events : text("p", "lib-muted", "所选时段没有缺测、丢弃或采集重启。"));
      statsBody.append(text("p", "lib-muted", "统计只计质量有效的读数；汇总时段的平均为各时段均值按有效读数加权，属近似值。"));
    }
    function renderDiag() {
      diagBody.replaceChildren();
      for (const id of state.selected) {
        const meta = state.byId.get(id) || {}, s = state.result?.series.find(x => x.seriesId === id) || {};
        const info = el("dl", "pl-info hi-diag");
        const flag = value => value === undefined ? "—" : tr(value ? "是" : "否");
        const rows = [["点位", (meta.name || meta.key || id) + (meta.unit ? " · " + meta.unit : "")], ["点位标识", id], ["键", meta.key || "—"], ["版本", String(meta.schemaRevision ?? "—")],
          ["预期采样间隔", meta.expectedMs ? duration(meta.expectedMs) : "—"], ["缺测判定", meta.maxGapMs ? duration(meta.maxGapMs) : "—"],
          ["保存层级", (meta.levels || []).map(k => tr(LEVELS[k] || k)).join(" · ") || "—"], ["本次层级", s.level ? tr(LEVELS[s.level] || s.level) + " · " + tr("每段 ") + duration(s.bucketMs) : "—"],
          ["混合层级", flag(s.mixed)], ["含暂定尾部", flag(s.provisional)], ["受保留期限制", flag(s.limitedByRetention)],
          ["已截断", flag(s.truncated)], ["覆盖起点", okTime(s.coveredFromMs) ? when(s.coveredFromMs, "seconds") : "—"], ["读取记录数", String(s.inputRecords ?? "—")]];
        for (const [name, value] of rows) info.append(text("dt", "", name), el("dd", "", value));
        diagBody.append(info);
      }
    }
    /* Raw CSV export (docs/91 §12): a job on the gateway; the dialog only starts,
     * watches and downloads it. Closing the dialog does not stop the job. */
    function openExport() {
      if (!state.result) return;
      const focus = document.activeElement, dialog = el("dialog", "lib-dialog lib-storage-dialog hi-export"), heading = text("h2", "", "导出原始数据");
      heading.id = "history-export-title"; dialog.setAttribute("aria-labelledby", heading.id);
      let job = null, poll = 0, closed = false, busy = false;
      const finish = () => {closed = true; clearTimeout(poll); dialog.close(); dialog.remove(); if (focus?.isConnected) focus.focus();};
      const header = el("header", "lib-dialog-header"); header.append(heading, iconButton("关闭", "close", finish));
      const body = el("div", "hi-export-body"), message = el("div", "hi-notices"); message.hidden = true;
      const local = ms => new Date(ms - new Date(ms).getTimezoneOffset() * MIN).toISOString().slice(0, 23);
      const field = (name, control) => {const label = el("label", "pl-field"); label.append(text("span", "", name), control); return label;};
      function timeInput(ms) {
        const input = el("input"); input.type = "datetime-local"; input.step = "0.001";
        input.value = local(ms);
        input.oninput = () => notices(message, []);
        const initial = input.value;
        // Preserve the original UTC instant even when the local time occurs twice.
        return {input, read:() => input.value === initial ? ms : new Date(input.value).getTime()};
      }
      const fromBound = timeInput(state.result.from), toBound = timeInput(state.result.to);
      const fromInput = fromBound.input, toInput = toBound.input;
      const range = el("div", "hi-export-range"); range.append(field("开始", fromInput), field("结束", toInput));
      const points = el("fieldset", "hi-export-points"), chosen = new Set(state.selected);
      points.append(text("legend", "", "点位"));
      for (const s of [...state.series.filter(x => !x.retired), ...state.series.filter(x => x.retired && chosen.has(x.id))]) {
        const row = el("label", "hi-menu-item"), box = el("input"); box.type = "checkbox"; box.checked = chosen.has(s.id);
        box.onchange = () => {if (box.checked) chosen.add(s.id); else chosen.delete(s.id); notices(message, []); sync();};
        row.append(box, el("span", "", () => (s.name || s.key) + (s.unit ? " · " + s.unit : "") + (s.retired ? " · " + tr("版本 ") + s.schemaRevision : "")));
        points.append(row);
      }
      const note = text("p", "lib-muted", "CSV 长表，每行一个原始读数：资料与点位标识、名称、单位、观测时间、采集代次与序号、值和质量，读取失败的值留空。只导出原始数据，不用摘要补齐；单个文件最大 128 MB，完成后保留 24 小时。");
      const progress = el("div", "hi-export-progress"); progress.hidden = true;
      const recent = el("div", "hi-export-recent");
      const libButton = (value, action, primary) => {const b = button(value, action, "lib-button" + (primary ? " lib-primary" : "")); return b;};
      const start = libButton("开始导出", () => create(), true), cancel = libButton("关闭", finish);
      const footer = el("footer", "lib-dialog-actions"); footer.append(cancel, start);
      body.append(range, points, note, message, progress, recent);
      dialog.append(header, body, footer); dialog.oncancel = event => {event.preventDefault(); finish();};
      document.body.append(dialog); dialog.showModal();
      function sync() {
        const locked = busy || job?.state === "running";
        start.disabled = locked || !chosen.size; fromInput.disabled = toInput.disabled = locked;
        for (const box of points.querySelectorAll("input")) box.disabled = locked;
      }
      const filename = j => {
        const stamp = ms => local(ms).replace(/[-:]/g, "").replace("T", "-").slice(0, 13);
        return (j.name || "history").replace(/[\\/:*?"<>|\u0000-\u001f]/g, "_").slice(0, 80) + "_" + stamp(j.fromMs) + "_" + stamp(j.toMs) + ".csv";
      };
      async function download(j, control) {
        control.disabled = true;
        try {
          const blob = await api("/api/history/exports/" + encodeURIComponent(j.id) + "/content", {responseType:"blob", timeoutMs:10 * MIN});
          const url = URL.createObjectURL(new Blob([blob], {type:"text/csv;charset=utf-8"})), link = el("a");
          link.href = url; link.download = filename(j); document.body.append(link); link.click(); link.remove();
          setTimeout(() => URL.revokeObjectURL(url), 10000);
        } catch (error) {if (!closed) notices(message, [{text:() => tr("下载失败：") + tr(error.message)}]);}
        finally {control.disabled = false;}
      }
      async function remove(j) {
        try {await write("/api/history/jobs/" + encodeURIComponent(j.id) + "/cancel", {}); if (job?.id === j.id) job = null; await refresh();}
        catch (error) {if (!closed) notices(message, [{text:() => tr(error.message)}]);}
      }
      function describe(j) {
        const size = j.bytes >= 1024 * 1024 ? (j.bytes / 1024 / 1024).toFixed(1) + " MB" : Math.max(1, Math.round(j.bytes / 1024)) + " KB";
        return when(j.fromMs) + " – " + when(j.toMs) + " · " + j.seriesIds.length + tr(" 个点位") + " · " + j.rows + tr(" 行") + " · " + size;
      }
      function renderJob() {
        progress.replaceChildren(); progress.hidden = !job;
        if (!job) {sync(); return;}
        const line = el("p", "hi-export-line"); line.setAttribute("role", "status");
        if (job.state === "running") {
          const bar = el("progress"); bar.max = 1; bar.value = job.progress || 0; uiAttr(bar, "aria-label", "导出进度");
          uiText(line, () => tr("正在导出：已写入 ") + job.rows + tr(" 行") + " · " + Math.floor((job.progress || 0) * 100) + "%");
          progress.append(line, bar, libButton("取消导出", () => remove(job)));
        } else if (job.state === "done") {
          uiText(line, () => tr("导出完成：") + describe(job) + tr("。保留到 ") + when(job.expiresMs) + tr("。"));
          const actions = el("div", "hi-export-actions"), get = libButton("下载", () => download(job, get), true);
          actions.append(get, libButton("删除", () => remove(job))); progress.append(line);
          if (job.partiallyUnreadable) progress.append(el("p", "hi-notice hi-attention", () => tr("部分历史数据块已损坏，相关时段未能导出。")));
          progress.append(actions);
        } else {
          uiText(line, () => job.state === "canceled" ? tr("导出已取消。") : tr("导出失败：") + tr(job.error || "未知原因"));
          progress.append(line);
        }
        sync();
      }
      async function watch() {
        clearTimeout(poll);
        if (closed || job?.state !== "running") return;
        poll = setTimeout(async () => {
          try {job = await api("/api/history/jobs/" + encodeURIComponent(job.id)); if (!closed) {renderJob(); if (job.state !== "running") refresh(); else watch();}}
          catch (error) {if (!closed) {notices(message, [{text:() => tr(error.message)}]); job = null; renderJob();}}
        }, 1000);
      }
      async function refresh() {
        try {
          const data = await api("/api/history/exports?datasetId=" + encodeURIComponent(state.route.id));
          if (closed) return;
          const running = (data.items || []).find(j => j.state === "running");
          if (running && !job) {job = running; renderJob(); watch();}
          recent.replaceChildren();
          const done = (data.items || []).filter(j => j.state === "done" && j.id !== job?.id);
          if (done.length) recent.append(text("h3", "hi-subtitle", "最近导出"));
          for (const j of done) {
            const row = el("div", "hi-export-item"), get = iconButton("下载", "down", () => download(j, get));
            row.append(el("span", "lib-muted", () => describe(j)), get, iconButton("删除", "close", () => remove(j)));
            recent.append(row);
          }
        } catch (_) { /* The list is a convenience; starting an export still works. */ }
      }
      async function create(extra = {}) {
        const from = fromBound.read(), to = toBound.read();
        if (!Number.isFinite(from) || !Number.isFinite(to) || to <= from) {notices(message, [{text:"请填写有效的开始和结束时间，结束需晚于开始。"}]); return;}
        busy = true; sync(); notices(message, []);
        try {
          job = await write("/api/history/exports", {datasetId:state.route.id, seriesIds:state.series.filter(s => chosen.has(s.id)).map(s => s.id), fromMs:from, toMs:to, ...extra});
          if (!closed) {renderJob(); watch();}
        } catch (error) {
          if (closed) return;
          const detail = error.detail || {};
          if (error.code === "partial_raw") {
            const row = el("div", "hi-notice"), go = button("导出可用部分", () => create({allowPartial:true}), "lib-button");
            row.append(text("span", "", "所选时段的部分原始数据已过期，可以导出仍保留的读数。"), go);
            message.replaceChildren(row); message.hidden = false;
          } else if (error.code === "too_large") notices(message, [{text:() => tr("预计约 ") + Math.ceil((detail.estimateBytes || 0) / 1024 / 1024) + tr(" MB，超过单个文件上限 ") + Math.round((detail.maxBytes || 0) / 1024 / 1024) + tr(" MB，请缩小时间范围或减少点位。")}]);
          else notices(message, [{text:() => tr(error.message)}]);
        } finally {busy = false; if (!closed) sync();}
      }
      sync(); refresh();
    }
    /* One device's history goes for good, with its exports (docs/91 §10.1). */
    async function removeHistory() {
      const d = state.dataset; if (!d) return;
      const name = d.name || tr("未命名设备"), source = d.sourceInstanceId && sources ? sources.get(d.sourceInstanceId) : undefined;
      const lines = ["将删除这台设备的全部历史，包括原始数据、各层摘要和导出文件，删除后不能恢复。对话里引用这段历史的卡片将无法再显示数据。"];
      if (source?.enabled && status?.recording !== false) lines.push("这台设备仍在采集，删除后会从下一次读数开始重新记录。");
      if (!await confirmDialog(() => tr("删除「") + name + tr("」的历史？"), lines, "删除历史")) return;
      try {
        await write("/api/history/manage", {action:"delete", datasetId:state.route.id});
        navigate({kind:"list"}, true, {notice:() => tr("已删除「") + name + tr("」的历史。")});
      } catch (error) {extraNotes = [{text:() => tr("删除失败：") + tr(error.message)}]; renderNotices();}
    }
    /* The visible points and period become a fixed reference (docs/91 §10.2). */
    function visibleReference() {
      if (!state.dataset || !state.selected.length) return null;
      const [from, to] = bounds(), ids = state.selected.slice(0, 8);
      return {kind:"history", datasetId:state.route.id, name:state.dataset.name, seriesIds:ids,
        series:ids.map(id => ({name:state.byId.get(id)?.name || "", unit:state.byId.get(id)?.unit || ""})), fromMs:Math.floor(from), toMs:Math.ceil(Math.min(to, Date.now()))};
    }
    function addToConversation() {
      const ref = visibleReference(); if (!ref) return;
      const error = addReference?.(ref);
      if (error) {extraNotes = [{text:error}]; renderNotices();}
    }
    function copyLink() {
      const url = location.origin + location.pathname + hashOf(state.route), done = () => {uiText(copy.lastChild, () => tr("已复制")); setTimeout(() => {if (copy.isConnected) uiText(copy.lastChild, () => tr("复制链接"));}, 1600);};
      if (navigator.clipboard && window.isSecureContext) {navigator.clipboard.writeText(url).then(done, () => fallback(url, done)); return;}
      fallback(url, done);
    }
    function fallback(url, done) {
      const area = el("textarea"); area.value = url; area.setAttribute("readonly", ""); area.className = "sr-only"; document.body.append(area); area.select();
      let ok = false; try {ok = document.execCommand("copy");} catch (_) { /* Reported below. */ }
      area.remove();
      if (ok) done(); else {extraNotes = [{text:() => tr("无法自动复制，请手动复制：") + url}]; renderNotices();}
    }
    function failed(error) {
      const box = el("div", "pl-empty hi-empty"), glyph = el("span", "pl-glyph pl-glyph-large"); glyph.append(icon("history"));
      const gone = error.status === 404, off = error.code === "disabled" || error.code === "unavailable";
      box.append(glyph, text("h2", "", gone ? "该历史资料已删除" : off ? "历史数据未启用" : "历史数据加载失败"),
        el("p", "pl-muted", () => gone ? tr("资料已不存在，可能已被删除或清理。") : off ? tr("请到历史数据页面查看启用状态。") : tr(error.message)),
        button("回到历史数据", () => navigate({kind:"list"}, false), "pl-button pl-primary"));
      root.replaceChildren(crumbs, box); crumbName.textContent = tr(gone ? "已删除" : "历史数据");
    }
    const resize = new ResizeObserver(() => {
      clearTimeout(resizeTimer);
      resizeTimer = setTimeout(() => {
        const next = Math.round(host.clientWidth); if (!next || !state.result || Math.abs(next - width) < 2) return;
        if (Math.abs(next - width) > 48) loadData(); else {width = next; draw();}
      }, 160);
    });
    resize.observe(host);
    const media = () => draw(); compact.addEventListener("change", media);
    (async () => {
      try {
        renderControls();
        if (!status) await loadStatus(controller.signal).catch(() => null);
        await loadSources(controller.signal);
        await loadMeta(true); await loadData(); schedule();
      } catch (error) {if (!disposed && !controller.signal.aborted) failed(error);}
    })();
    return {root, route:state.route, render:() => {renderHeader(); renderLatest(); renderControls(); draw();}, dispose() {
      disposed = true; controller.abort(); dataController?.abort(); clearTimeout(timer); clearTimeout(resizeTimer);
      clearTimeout(routeTimer); resize.disconnect(); compact.removeEventListener("change", media);
      document.removeEventListener("pointerdown", outside, true); document.removeEventListener("keydown", escape, true);
    }};
  }

  /* Attach menu: choose a history, its points and a period; the period is fixed when added. */
  function pickReference({target = "chat"} = {}) {
    return new Promise(async resolve => {
      try {await ensureStyles();} catch (error) {resolve(null); return;}
      const focus = document.activeElement, dialog = el("dialog", "lib-dialog lib-picker hi-pick"), heading = text("h2", "", "选择历史数据");
      heading.id = "history-pick-title"; dialog.setAttribute("aria-labelledby", heading.id);
      let done = false, chosen = null, series = [], picked = new Set(), range = "24h", timer, serial = 0;
      const finish = value => {if (done) return; done = true; clearTimeout(timer); dialog.close(); dialog.remove(); if (focus?.isConnected) focus.focus(); resolve(value);};
      const header = el("header", "lib-dialog-header"), back = iconButton("返回设备列表", "chevron", () => showDatasets());
      back.classList.add("hi-back"); back.hidden = true; header.append(back, heading, iconButton("关闭", "close", () => finish(null)));
      const message = el("p", "lib-feedback"); message.hidden = true; message.setAttribute("role", "status");
      const body = el("div", "lib-picker-body"), bar = el("div", "lib-search-bar"), tools = el("div", "lib-search-tools"), box = el("div", "lib-search"), search = el("input");
      search.type = "search"; search.maxLength = 120; search.autocomplete = "off"; uiAttr(search, "placeholder", "搜索设备或点位"); uiAttr(search, "aria-label", "搜索设备或点位");
      box.append(icon("search"), search); tools.append(box); bar.append(tools);
      const presets = el("div", "lib-tabs hi-pick-presets"), presetButtons = new Map();
      presets.setAttribute("role", "group"); uiAttr(presets, "aria-label", "时间范围");
      for (const [key, , name] of PRESETS) {const b = button(name, () => {range = key; sync();}, "lib-tab"); presetButtons.set(key, b); presets.append(b);}
      const list = el("div", "lib-list lib-select-list"), line = el("p", "lib-list-status lib-muted"); line.setAttribute("role", "status");
      body.append(bar, presets, list, line);
      const footer = el("footer", "lib-dialog-actions"), count = el("span", "lib-selection-count");
      const cancel = button("取消", () => finish(null), "lib-button"), submit = button(target === "app" ? "添加参考" : "添加到对话", () => {
        const to = Date.now(), from = to - (PRESETS.find(p => p[0] === range)?.[1] || DAY), ids = series.filter(s => picked.has(s.id)).map(s => s.id);
        finish({kind:"history", datasetId:chosen.id, name:chosen.name, seriesIds:ids, series:ids.map(id => {const s = series.find(x => x.id === id); return {name:s.name || s.key, unit:s.unit || ""};}), fromMs:from, toMs:to});
      }, "lib-button lib-primary");
      footer.append(count, cancel, submit);
      dialog.append(header, message, body, footer); dialog.oncancel = event => {event.preventDefault(); finish(null);};
      document.body.append(dialog); dialog.showModal();
      function sync() {
        const pointsStep = !!chosen;
        back.hidden = !pointsStep; bar.hidden = pointsStep; presets.hidden = footer.hidden = !pointsStep;
        uiText(heading, () => pointsStep ? chosen.name || tr("未命名设备") : tr("选择历史数据"));
        for (const [key, b] of presetButtons) b.setAttribute("aria-pressed", String(range === key));
        uiText(count, () => tr("点位 ") + picked.size + " / " + series.length + " · " + tr("添加时固定时段"));
        const full = target !== "app" && canReference?.() === false;
        submit.disabled = !picked.size || full;
        if (full) {uiText(message, () => tr("每条消息最多附 4 份历史数据。")); message.hidden = false;}
      }
      async function showDatasets() {
        const mine = ++serial; chosen = null; series = []; picked.clear(); list.replaceChildren(); sync();
        uiText(line, () => tr("正在加载历史数据…")); line.hidden = false;
        try {
          const s = await loadStatus();
          if (s.state !== "ready") {uiText(line, () => tr(s.state === "disabled" ? "历史数据未启用。" : "历史数据存储不可用：") + (s.error ? tr(s.error) : "")); return;}
          const query = search.value.trim();
          const data = await api("/api/history/datasets?limit=50&sort=recent" + (query ? "&search=" + encodeURIComponent(query) : ""));
          if (mine !== serial || done) return;
          for (const d of data.items || []) {
            const row = el("button", "lib-row hi-pick-row"), glyph = el("span", "lib-file-icon"), info = el("span", "lib-file-info");
            row.type = "button"; glyph.append(icon("history"));
            info.append(el("span", "lib-file-title", d.name || tr("未命名设备")), el("span", "lib-file-description", () => (d.seriesCount ?? 0) + tr(" 个点位") + " · " + tr("最后采集 ") + when(d.lastObservedMs)));
            row.append(glyph, info, icon("chevron")); row.onclick = () => showSeries(d); list.append(row);
          }
          line.hidden = !!(data.items || []).length;
          uiText(line, () => query ? tr("没有找到匹配的设备或点位。") : tr("暂无历史数据"));
          list.querySelector("button")?.focus();
        } catch (error) {if (mine === serial && !done) uiText(line, () => tr("历史数据加载失败：") + tr(error.message));}
      }
      async function showSeries(d) {
        const mine = ++serial; chosen = d; list.replaceChildren(); sync();
        uiText(line, () => tr("正在加载历史数据…")); line.hidden = false;
        try {
          const data = await api("/api/history/datasets/" + encodeURIComponent(d.id) + "/series");
          if (mine !== serial || done) return;
          series = data.items || []; picked = new Set(series.slice(0, 4).map(s => s.id));
          for (const s of series) {
            const row = el("label", "lib-row"), glyph = el("span", "lib-file-icon"), info = el("span", "lib-file-info"), action = el("span", "lib-row-actions"), toggle = el("input");
            glyph.append(icon("history")); toggle.type = "checkbox"; toggle.checked = picked.has(s.id);
            uiAttr(toggle, "aria-label", () => tr("选择 ") + (s.name || s.key));
            toggle.onchange = () => {
              if (toggle.checked && picked.size >= MAX_SELECTED) {toggle.checked = false; uiText(message, () => tr("最多同时查看 8 个点位")); message.hidden = false; return;}
              if (toggle.checked) picked.add(s.id); else picked.delete(s.id); message.hidden = true; sync();
            };
            info.append(el("span", "lib-file-title", s.name || s.key), el("span", "lib-file-description", () => (s.unit ? s.unit + " · " : "") + (s.lastObserved ? reading(s.lastObserved.value, s.unit, s.type === "bool") + " · " + when(s.lastObserved.timeMs) : tr("尚无数据"))));
            action.append(toggle); row.append(glyph, info, action); list.append(row);
          }
          line.hidden = !!series.length; uiText(line, () => tr("暂无数据。")); sync();
        } catch (error) {if (mine === serial && !done) uiText(line, () => tr("历史数据加载失败：") + tr(error.message));}
      }
      search.oninput = () => {clearTimeout(timer); timer = setTimeout(showDatasets, 220);};
      showDatasets();
    });
  }
  /* The device row in the plugin page links to the history of its instance. */
  async function openInstance(instanceId) {
    const s = await loadStatus().catch(() => null);
    if (s?.state !== "ready") return navigate({kind:"list"}, true);
    const data = await api("/api/history/datasets?limit=200&search=" + encodeURIComponent(instanceId));
    const d = (data.items || []).find(item => item.sourceInstanceId === instanceId);
    if (d) return navigate({kind:"detail", id:d.id, series:[], range:"1h", view:"split"}, true);
    await loadSources().catch(() => {});
    return navigate({kind:"list"}, true, {notice:sources?.get(instanceId)?.record === false ? "这台设备没有开启记录历史。在插件页的设备上勾选“记录历史”后开始记录。"
      : "这台设备还没有历史记录。设备开始采集后会自动记录。"});
  }
  store.closeHistory = close;
  store.resetHistory = () => {close(); status = null; sources = null;};
  store.renderHistoryLocale = () => current?.render();
  return {parse, show, navigate, close, openInstance, pickReference};
}
