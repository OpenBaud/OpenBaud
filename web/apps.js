/* Gateway apps page (docs/95): registered programs with their state and controls, programs found
 * unregistered, registration, details (files, logs, credential), export and delete. Loaded on demand. */
export function init(ctx) {
  const {$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, closeSidebarMobile, openThread, resolveAppThread, version, create, editInConversation} = ctx;
  const post = body => api("/api/apps", {method:"POST", headers:{"Content-Type":"application/json", "X-GW-Setup":"1"}, body:JSON.stringify(body), timeoutMs:60000});
  const text = (tag, cls, value) => el(tag, cls, () => tr(value));
  let styles, epoch = 0, snapshot = null, loading, listRevision = 0, noteRevision = 0, dialog = null, showIgnored = false;
  const appOperations = new Map();
  function button(value, action, kind = "") {
    const node = el("button", "ga-button" + (kind ? " ga-" + kind : ""));
    node.type = "button"; node.append(text("span", "", value)); node.onclick = action; return node;
  }
  function iconButton(value, glyph, action) {
    const node = el("button", "ga-icon-button");
    node.type = "button";
    uiAttr(node, "aria-label", value);
    uiAttr(node, "title", value);
    node.append(icon(glyph));
    node.onclick = action;
    return node;
  }
  function size(value) {
    const bytes = Number(value) || 0;
    if (bytes < 1024) return bytes + " B";
    if (bytes < 1048576) return (bytes / 1024).toFixed(1) + " KB";
    if (bytes < 1073741824) return (bytes / 1048576).toFixed(1) + " MB";
    return (bytes / 1073741824).toFixed(2) + " GB";
  }
  function when(ms) {
    return Number.isFinite(ms) && ms > 0 ? new Intl.DateTimeFormat(uiLocale() === "en" ? "en" : "zh-CN", {dateStyle:"medium", timeStyle:"short"}).format(ms) : tr("未知");
  }
  const page = el("section", "apps-page"); page.id = "apps-page"; page.hidden = true; page.tabIndex = -1;
  uiAttr(page, "aria-label", "应用"); elms.main.append(page);
  const header = el("div", "ga-header"), heading = text("h1", "", "应用");
  heading.tabIndex = -1;
  const createButton = button("创建应用", () => openCreate(), "primary");
  createButton.prepend(icon("plus"));
  header.append(heading, createButton);
  $("#topbar").append(header);
  const scanButton = iconButton("重新检查", "retry", checkPrograms);
  scanButton.classList.add("ga-scan");
  async function checkPrograms() {
    const auth = epoch;
    scanButton.disabled = true;
    try {
      await run(async () => {
        const data = await post({action:"scan"});
        if (auth === epoch) render(data);
      }, "正在检查未登记的程序…");
    } finally {scanButton.disabled = false;}
  }
  const feedback = el("p", "ga-feedback"); feedback.hidden = true; feedback.setAttribute("role", "status"); feedback.setAttribute("aria-live", "polite");
  const found = el("section", "ga-found"), list = el("section", "ga-list");
  const creating = el("section", "ga-creating"), creationList = el("ul", "ga-creation-list");
  creating.hidden = true;
  creating.append(text("h2", "", "创建中的应用"), creationList);
  page.append(feedback, creating, found, list);
  const listHeader = el("header", "ga-list-head"), listTitle = text("h2", "", "已登记的应用");
  const count = el("span", "ga-list-count"), views = el("div", "ga-view-switch");
  views.hidden = true;
  uiAttr(views, "aria-label", "应用视图");
  views.setAttribute("role", "group");
  const types = {web:"网页应用", service:"后台服务", timer:"定时任务"};
  const serviceStates = {running:"服务运行中", stopped:"服务已停止", failed:"服务启动失败"};
  const toolbar = el("div", "ga-list-tools"), filters = el("div", "ga-list-filters");
  toolbar.hidden = filters.hidden = true;
  filters.id = "ga-app-filters";
  const filterToggle = button("筛选", () => setFilterPanel(filters.hidden), "filter-toggle");
  const filterCount = el("span", "ga-filter-count"); filterCount.hidden = true;
  filterToggle.prepend(icon("connection"));
  filterToggle.append(filterCount);
  filterToggle.setAttribute("aria-controls", filters.id);
  filterToggle.setAttribute("aria-expanded", "false");
  function setFilterPanel(expanded) {
    filters.hidden = !expanded;
    filterToggle.setAttribute("aria-expanded", String(expanded));
  }
  toolbar.onkeydown = event => {
    if (event.key !== "Escape" || filters.hidden) return;
    event.preventDefault();
    setFilterPanel(false);
    filterToggle.focus();
  };
  const search = el("label", "ga-list-search"), query = el("input");
  query.type = "search";
  uiAttr(query, "aria-label", "搜索应用"); uiAttr(query, "placeholder", "搜索应用");
  search.append(icon("search"), query);
  function filterSelect(label, all, options) {
    const select = el("select"); uiAttr(select, "aria-label", label);
    for (const [value, name] of [["", all], ...Object.entries(options)]) {
      const option = text("option", "", name); option.value = value; select.append(option);
    }
    select.onchange = redrawApps;
    return select;
  }
  const typeFilter = filterSelect("按类型筛选", "全部类型", types);
  const stateFilter = filterSelect("按状态筛选", "全部状态", serviceStates);
  query.oninput = redrawApps;
  const searchRow = el("div", "ga-search-row");
  searchRow.append(search, filterToggle);
  filters.append(typeFilter, stateFilter);
  toolbar.append(searchRow, filters);
  const grid = el("div", "ga-grid");
  let layout = "cards";
  try {if (localStorage.getItem("gw-apps-layout") === "list") layout = "list";} catch (_) {}
  const cardsButton = iconButton("卡片视图", "grid", () => setLayout("cards"));
  const listButton = iconButton("列表视图", "list", () => setLayout("list"));
  views.append(cardsButton, listButton);
  const listLabel = el("div", "ga-list-label");
  const listActions = el("div", "ga-list-actions");
  listLabel.append(listTitle, count);
  listActions.append(views, scanButton);
  listHeader.append(listLabel, listActions);
  list.append(listHeader, toolbar, grid);
  function setLayout(mode, persist = true) {
    layout = mode;
    grid.dataset.layout = mode;
    cardsButton.setAttribute("aria-pressed", String(mode === "cards"));
    listButton.setAttribute("aria-pressed", String(mode === "list"));
    if (persist) {
      closeMenu();
      try {localStorage.setItem("gw-apps-layout", mode);} catch (_) {}
    }
  }
  setLayout(layout, false);
  function note(value, bad = false) {
    noteRevision++;
    const target = viewer?.hidden === false ? vnote : feedback;
    if (!value) {feedback.hidden = true; if (vnote) vnote.hidden = true; return;}
    uiText(target, typeof value === "function" ? value : () => tr(value)); target.hidden = false; target.classList.toggle("ga-error", bad);
  }
  async function run(task, busy) {
    const auth = epoch; if (busy) note(busy);
    const progress = noteRevision;
    try {await task(); if (auth === epoch && busy && progress === noteRevision) note("");}
    catch (error) {if (auth === epoch) note(() => tr(error.message), true);}
  }
  async function mutate(appId, task) {
    if (appOperations.has(appId)) return;
    const operation = {};
    appOperations.set(appId, operation);
    try {await task();}
    finally {
      if (appOperations.get(appId) === operation) appOperations.delete(appId);
    }
  }
  async function ensureStyles() {
    if (!styles) {
      const sheet = el("link"); sheet.rel = "stylesheet"; sheet.href = "/apps.css?v=" + version;
      styles = new Promise((resolve, reject) => {
        const done = failed => {clearTimeout(timer); sheet.onload = sheet.onerror = null; if (failed) {sheet.remove(); styles = null; reject(new Error(tr("应用页加载失败")));} else resolve();};
        const timer = setTimeout(() => done(true), 15000); sheet.onload = () => done(false); sheet.onerror = () => done(true); document.head.append(sheet);
      });
    }
    return styles;
  }
  const stateLabel = {running:"运行中", stopped:"已停止", failed:"启动失败", "no-port":"端口未监听"};
  const kindLabel = {service:"系统服务", process:"后台程序", temporary:"临时运行", cron:"定时任务"};
  function badge(value, kind = "") {return text("span", "ga-badge" + (kind ? " ga-badge-" + kind : ""), value);}
  function appType(app) {return app.port ? "web" : app.units?.some(unit => unit.endsWith(".timer")) ? "timer" : "service";}
  function serviceState(app) {return app.state === "no-port" ? "running" : app.state;}
  function serviceBadge(app, labels = serviceStates) {
    const state = serviceState(app);
    return badge(labels[state] || "服务状态未知", state === "running" ? "running" : state === "failed" ? "fault" : "");
  }
  function webIssue(app) {
    if (app.listening === false || app.state === "no-port") return "网页未监听";
    if (app.embed === "frame-options" || app.embed === "csp") return "网页无法嵌入";
    return "";
  }
  function webAccess(app) {return app.lan ? "网页在局域网监听" : "网页仅在本机监听";}
  function webBadge(app) {
    const issue = webIssue(app);
    return issue ? badge(issue, "warning") : badge(webAccess(app));
  }
  function threadLink(id) {
    if (!id) return text("span", "ga-muted", "来源未知");
    const link = text("button", "ga-link", "来源对话"); link.type = "button";
    link.onclick = () => {close(); openThread(id);}; return link;
  }
  function address(app) {
    if (!app.port) return null;
    const url = location.protocol + "//" + location.hostname + ":" + app.port + (app.entry || "/");
    const link = el("a", "ga-address", url); link.href = url; link.target = "_blank"; link.rel = "noopener noreferrer"; return link;
  }
  function renderFound(items) {
    found.replaceChildren();
    const active = items.filter(c => !c.ignored), ignored = items.filter(c => c.ignored);
    store.setAppsCount?.(active.length);
    /* Normally there is nothing unregistered: then the whole section stays away, ignored programs included. */
    if (!active.length) { showIgnored = false; return; }
    const head = el("header", "ga-section-head");
    head.append(el("h2", "", () => tr("发现 ") + active.length + tr(" 个未登记的程序")),
      text("p", "", "这些程序不是网关自带的，也没有登记。确认是你需要的就登记，否则可以忽略。未登记的程序不能在这里删除。"));
    found.append(head);
    for (const c of showIgnored ? items : active) found.append(foundRow(c));
    if (ignored.length) {
      const toggle = el("button", "ga-link", () => tr(showIgnored ? "收起已忽略的程序" : "显示已忽略的程序") + " (" + ignored.length + ")");
      toggle.type = "button"; toggle.onclick = () => {showIgnored = !showIgnored; renderFound(items);}; found.append(toggle);
    }
  }
  function foundRow(c) {
    const row = el("article", "ga-row ga-found-row" + (c.ignored ? " ga-ignored" : "")), main = el("div", "ga-row-main"), name = el("div", "ga-row-title");
    name.append(el("span", "ga-title", c.unit || (c.port ? tr("端口 ") + c.port : "") || c.file || c.key), badge(kindLabel[c.kind] || c.kind));
    if (c.fullToken) name.append(badge("含完整口令", "attn"));
    if (c.lan || c.ports?.some(p => p.lan)) name.append(badge("局域网可访问", "attn"));
    main.append(name);
    if (c.description) main.append(el("p", "ga-muted", c.description));
    const command = c.execStart || c.command || c.line;
    if (command) main.append(el("p", "ga-command", command));
    const meta = el("div", "ga-meta"), ports = (c.ports || []).map(p => p.port).join(", ") || (c.port ? String(c.port) : "");
    if (ports && c.kind === "service") meta.append(el("span", "", () => tr("端口 ") + ports));
    for (const value of [c.workingDirectory, c.file || c.scope]) if (value) meta.append(el("span", "", value));
    meta.append(el("span", "", () => tr("发现于 ") + when(c.firstSeen)));
    main.append(meta);
    if (c.kind === "temporary") main.append(text("p", "ga-muted", "这个程序由 Codex 直接启动，网关重启后会停止。需要长期运行的话，请让 Codex 把它做成系统服务。"));
    if (c.kind === "process") main.append(text("p", "ga-muted", "这个程序不是系统服务，不能直接登记。需要保留的话，请让 Codex 把它做成系统服务。"));
    const actions = el("div", "ga-actions");
    if (c.kind === "service" && !c.ignored) actions.append(button("登记", () => run(async () => openRegister(await post({action:"adopt", key:c.key})))));
    actions.append(button(c.ignored ? "取消忽略" : "忽略", () => run(async () => render(await post({action:c.ignored ? "unignore" : "ignore", key:c.key})))));
    row.append(main, actions); return row;
  }
  function redrawApps() {renderApps(snapshot?.apps || []);}
  function clearFilters() {
    query.value = typeFilter.value = stateFilter.value = "";
  }
  function renderApps(apps) {
    closeMenu();
    const keyword = query.value.trim().toLocaleLowerCase();
    const selectedFilters = Number(Boolean(typeFilter.value)) + Number(Boolean(stateFilter.value));
    const filtering = Boolean(keyword || selectedFilters);
    const matches = filtering ? apps.filter(app =>
      (!typeFilter.value || appType(app) === typeFilter.value) &&
      (!stateFilter.value || serviceState(app) === stateFilter.value) &&
      (!keyword || [app.name, app.description].some(value => value?.toLocaleLowerCase().includes(keyword)))) : apps;
    count.textContent = filtering ? `${matches.length} / ${apps.length}` : apps.length;
    views.hidden = !apps.length;
    toolbar.hidden = apps.length < 2 && !filtering;
    filterCount.textContent = selectedFilters;
    filterCount.hidden = !selectedFilters;
    if (!apps.length) {
      grid.replaceChildren(text("p", "ga-empty", (snapshot?.discovered || []).some(c => !c.ignored) ? "还没有登记的应用。Codex 部署程序后会自动登记；也可以在上面登记发现的程序。" : "还没有登记的应用。Codex 部署程序后会自动登记。"));
      return;
    }
    if (!matches.length) {
      const empty = el("div", "ga-empty ga-filter-empty");
      empty.append(text("span", "", "没有匹配的应用"), button("清除筛选", () => {
        clearFilters(); redrawApps(); (toolbar.hidden ? page : query).focus();
      }));
      grid.replaceChildren(empty);
      return;
    }
    grid.replaceChildren(...matches.map(appCard));
  }
  /* Less used actions sit in a "…" menu, like the composer "+" menu. */
  let menu = null;
  function closeMenu(focus = false) {
    if (!menu) return;
    const old = menu; menu = null; old.node.remove(); document.removeEventListener("pointerdown", outside, true);
    old.anchor.setAttribute("aria-expanded", "false"); if (focus) old.anchor.focus();
  }
  function outside(event) {if (menu && !menu.node.contains(event.target) && event.target !== menu.anchor && !menu.anchor.contains(event.target)) closeMenu();}
  function openMenu(anchor, items) {
    const again = menu?.anchor === anchor; closeMenu(); if (again) return;
    const node = el("div", "ga-menu"); node.setAttribute("role", "menu");
    for (const [label, action, danger, glyph, disabled] of items) {
      const item = el("button", danger ? "ga-menu-danger" : ""); item.type = "button"; item.setAttribute("role", "menuitem");
      item.disabled = !!disabled;
      if (glyph) item.append(icon(glyph));
      item.append(el("span", "", () => tr(label)));
      item.onclick = () => {closeMenu(); action();}; node.append(item);
    }
    node.onkeydown = event => {
      const all = [...node.querySelectorAll("button:not(:disabled)")], at = all.indexOf(document.activeElement);
      if (event.key === "Escape") {event.preventDefault(); closeMenu(true);}
      else if (all.length && (event.key === "ArrowDown" || event.key === "ArrowUp")) {event.preventDefault(); all[(at + (event.key === "ArrowDown" ? 1 : all.length - 1)) % all.length].focus();}
    };
    anchor.parentElement.append(node); anchor.setAttribute("aria-expanded", "true");
    /* Open upwards when the page has no room below the row (found live on 147: the last item was cut off). */
    const box = page.getBoundingClientRect(), at = anchor.getBoundingClientRect(), size = node.getBoundingClientRect();
    if (size.height && at.bottom + 6 + size.height > box.bottom - 8 && at.top - box.top > size.height + 14) node.classList.add("ga-menu-up");
    menu = {node, anchor}; document.addEventListener("pointerdown", outside, true); node.querySelector("button:not(:disabled)")?.focus();
  }
  function appCard(app) {
    const link = address(app);
    const issue = link ? webIssue(app) : "";
    const running = serviceState(app) === "running";
    const previewBlocked = link && (Boolean(issue) || app.lan === false);
    const row = el("article", "ga-app-row");
    const show = () => run(() => openViewer(app.id));
    const cover = el("button", "ga-app-cover " + (link ? "ga-app-web" : "ga-app-service"));
    cover.type = "button";
    cover.tabIndex = -1;
    uiAttr(cover, "aria-label", () => tr("打开应用 ") + app.name);
    cover.onclick = show;
    const frame = el("div", "ga-cover-frame");
    if (link && app.units?.includes("tp1608-dashboard.service")) {
      const preview = el("img", "ga-cover-preview");
      preview.alt = "";
      preview.loading = "lazy";
      preview.src = "/tp1608-preview.jpg?v=" + version;
      frame.append(preview);
    } else {
      const preview = el("div", "ga-cover-placeholder");
      preview.append(icon(link ? "apps" : "terminal"));
      frame.append(preview);
    }
    cover.append(frame);
    const content = el("div", "ga-app-content"), main = el("div", "ga-app-main");
    const name = el("div", "ga-app-title"), title = el("h3");
    const nameButton = el("button", "ga-title", app.name);
    nameButton.type = "button";
    uiAttr(nameButton, "title", link ? "打开应用" : "管理应用");
    nameButton.onclick = show;
    title.append(nameButton);
    name.append(title, running && previewBlocked
      ? badge(issue === "网页未监听" ? issue : "无法预览", "warning")
      : serviceBadge(app, stateLabel));
    main.append(name);
    if (app.stats?.fullToken) {
      const warn = el("div", "ga-warning-row");
      warn.append(text("p", "ga-warning", "这个应用的文件里含有网关的完整访问口令，拿到它就能控制整个网关。可以一键改用只读凭据；口令写在程序代码里的，请让 Codex 删除。"));
      const fix = button("改用只读凭据", () => useCredential(app, fix)); fix.classList.add("ga-fix"); warn.append(fix); main.append(warn);
    }
    const actions = el("div", "ga-actions");
    const open = button(link ? "打开应用" : "管理应用", show, "app-open");
    const details = appDetails(app, link, issue);
    const more = el("button", "ga-icon-button ga-more"); more.type = "button"; more.append(icon("more"));
    uiAttr(more, "aria-label", "更多操作"); uiAttr(more, "title", "更多操作"); more.setAttribute("aria-haspopup", "menu"); more.setAttribute("aria-expanded", "false");
    more.onclick = () => openMenu(more, [
      [details.hidden ? "详情" : "收起详情", () => {
        details.hidden = !details.hidden;
        (details.hidden ? more : details).focus();
      }, false, "apps"],
      ["在对话中修改", () => editApp(app), false, "chat"],
      ...serviceActions(app, running),
      ["导出", () => exportApp(app), false, "down"],
      ["删除", () => run(() => openDelete(app)), true, "trash", appOperations.has(app.id)],
    ]);
    actions.append(open, more);
    content.append(main, actions);
    row.append(cover, content, details);
    return row;
  }
  function appDetails(app, link, issue) {
    const details = el("div", "ga-app-details"), facts = el("dl", "ga-facts");
    details.hidden = true; details.tabIndex = -1; details.setAttribute("role", "region");
    uiAttr(details, "aria-label", () => app.name + " · " + tr("详情"));
    const fact = (label, ...content) => {
      const value = el("dd");
      value.append(...content);
      facts.append(text("dt", "", label), value);
    };
    if (app.description) fact("说明", app.description);
    fact("类型", text("span", "", types[appType(app)]));
    fact("服务状态", serviceBadge(app));
    if (app.isolation?.on) fact("隔离运行", text("span", "", "已启用"));
    if (link) {
      if (issue !== "网页未监听") fact("访问范围", text("span", "", webAccess(app)));
      if (issue) fact("网页状态", badge(issue, "warning"));
      fact("地址", link, button("复制地址", () => copyAddress(link.href)));
    }
    fact("应用目录", el("code", "ga-mono", app.dir));
    fact("占用空间", size(app.stats?.bytes) + (app.stats?.truncated ? "+" : ""));
    fact("来源", threadLink(app.thread));
    const last = app.changes?.[0], updated = last?.at || app.updatedAt;
    if (updated) fact("最近修改", el("span", "", () => (last ? tr(changeLabel[last.kind] || last.kind) + " · " : "") + when(updated)));
    details.append(facts);
    if (link) details.append(button("管理应用", () => run(() => openViewer(app.id, {panel:"info"}))));
    return details;
  }
  function serviceActions(app, running) {
    const locked = appOperations.has(app.id);
    return [
      [running ? "停止" : "启动", () => control(app, running ? "stop" : "start"), false, running ? "halt" : "play", locked],
      ...(running ? [["重启", () => control(app, "restart"), false, "retry", locked]] : []),
      [app.enabled ? "取消开机自启" : "设为开机自启", () => control(app, app.enabled ? "disable" : "enable"), false, "power", locked],
    ];
  }
  function control(app, verb) {
    const progress = {start:"正在启动…", stop:"正在停止…", restart:"正在重启…", enable:"正在设置开机自启…", disable:"正在取消开机自启…"}[verb];
    return mutate(app.id, () => run(async () => {
      try {await post({action:verb, id:app.id});}
      finally {await reload();}
    }, progress));
  }
  const changeLabel = {turn:"对话中修改", rollback:"回滚", credential:"改用只读凭据", register:"登记", update:"更新登记", isolate:"开启隔离运行", unisolate:"关闭隔离运行"};
  const fieldLabel = {name:"名称", description:"说明", dir:"应用目录", units:"系统服务", port:"端口", entry:"页面入口", data:"数据子目录", extraFiles:"目录外文件"};
  const versionLabel = {turn:"修改前", "before-rollback":"回滚前", credential:"改用只读凭据前"};
  async function useCredential(app, control) {
    if (!control.dataset.confirm) {control.dataset.confirm = "1"; uiText(control.firstChild, () => tr("确认改用只读凭据？会先存一个版本，再重启服务")); return;}
    return mutate(app.id, async () => {
      control.disabled = true;
      try {
        await run(async () => {
          try {const r = await post({action:"use-credential", id:app.id}); await reload(); note(r.warning ? () => tr(r.warning) : "已改用只读凭据，服务已重启。改动前的版本已保存，可以在“版本”里回滚。", !!r.warning);}
          catch (error) {await reload(); throw error;}
        }, "正在改用只读凭据…");
      } finally {control.disabled = false;}
    });
  }
  function changeRow(change, id) {
    const item = el("li", "ga-change"), head = el("div", "ga-change-head");
    head.append(el("strong", "", () => tr(changeLabel[change.kind] || change.kind)), el("span", "ga-muted", when(change.at)));
    if (change.kind === "rollback") head.append(el("span", "ga-muted", () => tr("回到版本 ") + change.to));
    if (change.kind === "update" && change.fields?.length) head.append(el("span", "ga-muted", () => tr("改了：") + change.fields.map(f => tr(fieldLabel[f] || f)).join(tr("、"))));
    if (change.thread) {const link = text("button", "ga-link", "对话"); link.type = "button"; link.onclick = () => {closeDialog(); close(); openThread(change.thread);}; head.append(link);}
    if (change.state) head.append(badge(stateLabel[change.state] || change.state, change.state === "failed" || change.state === "no-port" ? "attn" : ""));
    if (change.error) head.append(badge(change.restored ? "失败，已恢复" : "失败", "attn"));
    item.append(head);
    const files = [["新增 ", "新增：", change.added], ["改动 ", "改动：", change.modified], ["删去 ", "删去：", change.removed]].filter(([, , list]) => list?.length);
    if (files.length) {
      const detail = el("details", "ga-change-files"), summary = el("summary", "", () => files.map(([label, , list]) => tr(label) + list.length).join(" · "));
      detail.append(summary);
      for (const [, label, list] of files) detail.append(el("p", "ga-mono", () => tr(label) + list.join(", ")));
      item.append(detail);
    }
    return item;
  }
  function versionRow(version, id) {
    const item = el("li", "ga-version");
    item.append(el("span", "", () => tr("第 ") + version.seq + tr(" 版 · ") + tr(versionLabel[version.kind] || version.kind) + " · " + when(version.createdAt) + " · " + size(version.bytes)));
    if (version.restorable === false) {
      item.append(text("span", "ga-muted", "此版本不可回滚"));
      return item;
    }
    const back = button("回滚到这个版本", () => {
      if (appOperations.has(id)) return;
      if (!back.dataset.confirm) {back.dataset.confirm = "1"; uiText(back.firstChild, () => tr("确认回滚？当前状态会先另存为新版本")); return;}
      return mutate(id, async () => {
        back.disabled = true;
        try {await post({action:"rollback", id, seq:version.seq}); await reload(); note(() => tr("已回滚到版本 ") + version.seq + tr("。回滚前的状态已另存，可以再回滚回去。"));}
        catch (error) {await reload(); note(() => tr(error.message), true); back.disabled = false;}
      });
    });
    item.append(back); return item;
  }
  async function exportApp(app) {
    await run(async () => {
      const blob = await api("/api/apps/" + app.id + "/package", {responseType:"blob", timeoutMs:120000});
      const base = String(app.name || app.id).replace(/[\\/:*?"<>|\u0000-\u001f]/g, "_").trim().slice(0, 80) || app.id;
      const url = URL.createObjectURL(blob), link = el("a"); link.href = url; link.download = base + ".tar.gz";
      document.body.append(link); link.click(); link.remove(); setTimeout(() => URL.revokeObjectURL(url), 1000);
      note("已导出应用包：含应用文件、服务定义和目录外文件，不含数据子目录；已过滤环境文件中的 GW_TOKEN。分享前请检查其他密钥和敏感信息。");
    }, "正在打包…");
  }
  function render(data) {
    snapshot = data;
    renderFound(data.discovered || []);
    renderApps(data.apps || []);
    renderCreations();
  }
  function refresh(force = false) {
    if (loading && !force) return loading;
    const auth = epoch, revision = ++listRevision;
    const current = () => auth === epoch && revision === listRevision;
    loading = (async () => {
      try {
        const data = await api("/api/apps", {timeoutMs:60000});
        if (current()) render(data);
      } catch (error) {
        if (current()) note(() => tr(error.message), true);
      } finally {
        if (current()) loading = null;
      }
    })();
    return loading;
  }
  /* ── dialogs ── */
  function openDialog(title, body, footer) {
    closeDialog();
    const node = el("dialog", "ga-dialog"), head = el("header", "ga-dialog-header"), close = el("button", "ga-icon-button");
    close.type = "button"; uiAttr(close, "aria-label", "关闭"); close.append(icon("close")); close.onclick = closeDialog;
    head.append(el("h2", "", title), close);
    node.append(head, body); if (footer) node.append(footer);
    node.oncancel = event => {event.preventDefault(); closeDialog();};
    document.body.append(node); node.showModal(); dialog = node; return node;
  }
  function closeDialog() {closeMenu(); if (dialog) {const old = dialog; dialog = null; old.close(); old.remove();}}
  const creationKey = "gw-app-creation:";
  const creationIds = new Set();
  let creationDialog = null, creationSignature = "", creationIdsLoaded = false;
  let creationDraft = {goal:"", preset:"", references:[]};
  function rememberCreation(id) {
    creationIds.add(id);
    try {localStorage.setItem(creationKey + id, "1");} catch (_) {}
  }
  function forgetCreation(id) {
    creationIds.delete(id);
    try {localStorage.removeItem(creationKey + id);} catch (_) {}
    renderCreations();
  }
  function renderCreations() {
    if (page.hidden) return;
    if (!creationIdsLoaded) {
      creationIdsLoaded = true;
      try {
        for (let index = 0; index < localStorage.length; index++) {
          const key = localStorage.key(index);
          const id = key?.startsWith(creationKey) ? key.slice(creationKey.length) : "";
          if (/^[A-Za-z0-9_-]{1,79}$/.test(id)) creationIds.add(id);
        }
      } catch (_) {}
    }
    for (const app of snapshot?.apps || []) {
      if (creationIds.delete(app.thread)) {
        try {localStorage.removeItem(creationKey + app.thread);} catch (_) {}
      }
    }
    const records = [...creationIds].reverse().map(id => [id,
      store.threads.find(thread => thread.id === id)?.title || "", store.turn?.threadId === id]);
    const signature = JSON.stringify(records);
    if (creationSignature === signature) return;
    creationSignature = signature;
    creating.hidden = !records.length;
    creationList.replaceChildren(...records.map(([id, title, busy]) => {
      const row = el("li", "ga-creation-item"), name = el("span", "", () => title || tr("应用创建会话"));
      row.append(name, button(busy ? "查看创建进度" : "继续创建", () => openThread(id)));
      return row;
    }));
  }
  window.addEventListener("storage", event => {
    if (!event.key?.startsWith(creationKey)) return;
    const id = event.key.slice(creationKey.length);
    if (!/^[A-Za-z0-9_-]{1,79}$/.test(id)) return;
    if (event.newValue === null) creationIds.delete(id);
    else creationIds.add(id);
    renderCreations();
  });
  function closeCreate(restore = false) {
    if (!creationDialog) return;
    const {node, opener} = creationDialog;
    creationDialog = null;
    node.close(); node.remove();
    if (restore && opener?.isConnected) opener.focus({preventScroll:true});
  }
  function referenceKey(ref) {
    return ref.kind === "device" ? "device:" + ref.instanceId :
      JSON.stringify([ref.datasetId, ref.seriesIds, ref.fromMs, ref.toMs]);
  }
  function addCreationReference(ref) {
    if (!ref || creationDraft.references.some(item => referenceKey(item) === referenceKey(ref))) return "";
    if (creationDraft.references.length >= 4) return tr("每条消息最多附 4 份历史数据或插件。");
    const historyPoints = creationDraft.references.reduce((n, item) => n + (item.seriesIds?.length || 0), 0);
    if (historyPoints + (ref.seriesIds?.length || 0) > 16) return tr("历史引用合计最多 16 个点位");
    creationDraft.references.push(ref);
    return "";
  }
  async function openCreate(source) {
    const auth = epoch;
    await ensureStyles();
    if (auth !== epoch || creationDialog) return;
    const errors = (source?.references || []).map(addCreationReference).filter(Boolean);
    if (source?.files?.length) errors.push(...create.addLibrary(source.files));
    if (source?.name && (!creationDraft.goal.trim() || creationDraft.goal === creationDraft.preset)) {
      creationDraft.goal = creationDraft.preset = tr("基于 {name}，创建一个…").replace("{name}", () => source.name);
    }
    const opener = document.activeElement, node = el("dialog", "ga-dialog ga-create-dialog");
    const head = el("header", "ga-dialog-header"), title = text("h2", "", "创建应用");
    title.id = "ga-create-title"; node.setAttribute("aria-labelledby", title.id);
    const close = iconButton("关闭", "close", () => closeCreate(true));
    head.append(title, close);
    const form = el("form", "ga-create-form"), body = el("div", "ga-dialog-body");
    const field = el("label", "ga-create-goal"), goal = el("textarea");
    goal.rows = 4; goal.required = true; goal.maxLength = 16000;
    uiAttr(goal, "placeholder", "例如：做一个八通道看板，显示实时读数和今天的趋势。");
    goal.value = creationDraft.goal;
    field.append(text("span", "", "你想创建什么应用？"), goal);
    const picked = el("ul", "ga-create-picked"), additions = el("details", "ga-create-add"), attach = el("summary", "ga-button");
    attach.append(icon("plus"), text("span", "", "添加参考"));
    const fileInput = el("input"); fileInput.type = "file"; fileInput.multiple = true; fileInput.hidden = true;
    const choices = el("div", "ga-create-choices");
    const notice = el("p", "ga-feedback"); notice.setAttribute("role", "status");
    function showNotice(message = "") {notice.textContent = message; notice.hidden = !message;}
    let choosing = false, sending = false, selectedSignature = "";
    const isCurrent = () => creationDialog?.node === node && auth === epoch;
    async function choose(work, add) {
      if (choosing || sending) return;
      choosing = true; additions.open = false; showNotice(); sync();
      try {
        const value = await work();
        if (isCurrent() && value) showNotice(add(value));
      } catch (error) {if (isCurrent()) showNotice(tr(error.message));}
      finally {if (isCurrent()) {choosing = false; sync(); attach.focus();}}
    }
    choices.append(button("设备", () => choose(() => create.chooseDevice(creationDraft.references.filter(ref => ref.kind === "device").map(ref => ref.instanceId)), addCreationReference)),
      button("历史数据", () => choose(create.chooseHistory, addCreationReference)),
      button("从资料库选择", () => choose(create.chooseLibrary, files => create.addLibrary(files).join(" · "))),
      button("上传文件", () => {additions.open = false; fileInput.click();}));
    additions.append(attach, choices);
    fileInput.onchange = () => {
      if (isCurrent() && !sending) showNotice(create.addFiles([...fileInput.files]).join(" · "));
      fileInput.value = ""; sync();
    };
    body.append(field, picked, additions, fileInput, notice);
    const wait = text("p", "ga-muted ga-create-wait", "等待连接或附件就绪后再开始创建。");
    body.append(wait);
    const footer = el("div", "ga-dialog-actions"), cancel = button("取消", () => closeCreate(true));
    const submit = button("开始创建", null, "primary"); submit.type = "submit";
    footer.append(cancel, submit); form.append(body, footer); node.append(head, form);
    function sync() {
      close.disabled = cancel.disabled = goal.disabled = sending;
      for (const option of choices.children) option.disabled = choosing || sending;
      const value = goal.value.trim();
      const ready = create.canStart();
      submit.disabled = choosing || sending || !value || value === creationDraft.preset.trim() || !ready;
      wait.hidden = sending || ready || !value || value === creationDraft.preset.trim();
      const files = create.files();
      const signature = JSON.stringify([creationDraft.references, files.map(file => [file.name,file.state,file.error]), sending]);
      if (signature === selectedSignature) return;
      selectedSignature = signature;
      const item = (glyph, name, info, remove, retry) => {
        const row = el("li", "ga-create-reference"), description = el("div");
        description.append(el("span", "", name));
        if (info) description.append(el("small", "ga-muted", info));
        const x = iconButton("移除", "close", () => {remove(); sync(); attach.focus();}); x.disabled = sending;
        uiAttr(x, "aria-label", () => tr("移除 ") + name);
        row.append(icon(glyph), description);
        if (retry) {const again = button("重试", retry); again.disabled = sending; row.append(again);}
        row.append(x);
        return row;
      };
      picked.replaceChildren(...creationDraft.references.map(ref => item(ref.kind === "device" ? "plugins" : "history", ref.name,
        ref.kind === "device" ? () => [tr("设备"), Number.isInteger(ref.pointCount) ? ref.pointCount + tr(" 个点位") : ""].filter(Boolean).join(" · ") : () =>
          [ref.series?.map(point => point.name).filter(Boolean).join("、"), `${when(ref.fromMs)} – ${when(ref.toMs)}`].filter(Boolean).join(" · "),
        () => {creationDraft.references = creationDraft.references.filter(value => value !== ref);})),
      ...files.map(file => item("file", file.name, () => file.state === "ready" ? size(file.size) :
        file.state === "error" ? tr("上传失败：") + file.error : tr("正在上传…"),
        () => create.removeFile(file), file.state === "error" ? () => {create.retryFile(file); sync();} : null)));
      picked.hidden = !picked.childElementCount;
    }
    goal.oninput = () => {creationDraft.goal = goal.value; showNotice(); sync();};
    form.onsubmit = async event => {
      event.preventDefault();
      if (submit.disabled) return;
      sending = true; showNotice(); sync();
      try {
        await create.start(goal.value.trim(), creationDraft.references.slice(), id => {
          rememberCreation(id);
          creationDraft = {goal:"", preset:"", references:[]};
          closeCreate();
        });
      } catch (error) {if (isCurrent()) showNotice(tr(error.message));}
      finally {if (isCurrent()) {sending = false; sync();}}
    };
    node.oncancel = event => {event.preventDefault(); if (!sending) closeCreate(true);};
    creationDialog = {node, opener, sync};
    document.body.append(node); node.showModal(); showNotice(errors.join(" · ")); sync(); goal.focus();
    if (goal.value && goal.value === creationDraft.preset) goal.setSelectionRange(goal.value.length-1, goal.value.length);
  }
  function field(label, value, {list = false, hint = "", readonly = false, type = "text"} = {}) {
    const wrap = el("label", "ga-field"), input = el("input");
    input.type = type; input.value = list ? (value || []).join(", ") : value ?? ""; input.readOnly = readonly;
    wrap.append(text("span", "", label), input); if (hint) wrap.append(text("small", "ga-muted", hint));
    return {wrap, get:() => list ? input.value.split(",").map(s => s.trim()).filter(Boolean) : input.value.trim()};
  }
  function openRegister(prefill, existing = null) {
    const body = el("div", "ga-dialog-body"), message = el("p", "ga-feedback ga-error"); message.hidden = true;
    const f = {
      name:field("名称", prefill.name), description:field("说明", prefill.description),
      dir:field("应用目录", prefill.dir, {hint:"程序和页面文件所在的目录，导出和删除都以它为单位。"}),
      units:field("系统服务", prefill.units, {list:true, hint:"多个用逗号分隔，例如 xxx.service, xxx.timer"}),
      port:field("端口", prefill.port || "", {type:"number"}), entry:field("页面入口", prefill.entry || "", {hint:"例如 /，用来生成“打开”链接"}),
      data:field("数据子目录", prefill.data, {list:true, hint:"应用运行时写入的数据，导出时不包含。相对于应用目录。"}),
      extraFiles:field("目录外文件", prefill.extraFiles, {list:true, hint:"服务用到的环境文件等，删除应用时一并删除。"}),
    };
    if (prefill.fullToken) body.append(text("p", "ga-warning", "这个程序的文件里含有网关的完整访问口令。登记后请让 Codex 改用只读凭据。"));
    for (const item of Object.values(f)) body.append(item.wrap);
    body.append(message);
    const footer = el("footer", "ga-dialog-actions");
    const submit = button(existing ? "保存" : "登记", async () => {
      submit.disabled = true; message.hidden = true;
      const port = Number(f.port.get()) || null;
      const request = {name:f.name.get(), description:f.description.get(), dir:f.dir.get(), units:f.units.get(), port, entry:f.entry.get(), data:f.data.get(), extraFiles:f.extraFiles.get()};
      try {
        if (existing) await post({...request, action:"update", id:existing.id});
        else await post({...request, action:"register", source:"page"});
        closeDialog(); if (existing) await reload(); else await refresh(); note(existing ? "已保存。" : "已登记。应用的只读凭据文件已生成，请让 Codex 把服务改为使用它。");
      } catch (error) {uiText(message, () => tr(error.message)); message.hidden = false; submit.disabled = false;}
    }, "primary");
    footer.append(button("取消", closeDialog), submit);
    openDialog(() => tr(existing ? "编辑登记信息" : "登记应用"), body, footer);
  }
  /* ── app viewer (docs/96 §2): the app itself fills the page; versions, files, logs and details slide in from the
   * right over it; less used actions sit in the name menu. Apps without a web page show those parts in the middle. ── */
  const viewer = el("section", "ga-viewer"); viewer.hidden = true; viewer.tabIndex = -1; uiAttr(viewer, "aria-label", "应用");
  const splitter = el("div", "ga-vsplitter"); splitter.hidden = true; splitter.tabIndex = 0;
  splitter.setAttribute("role", "separator"); splitter.setAttribute("aria-orientation", "vertical");
  splitter.setAttribute("aria-controls", elms.conv.id);
  uiAttr(splitter, "aria-label", "调整会话宽度");
  const vnote = el("p", "ga-feedback ga-vnote"); vnote.hidden = true; vnote.setAttribute("role", "status"); vnote.setAttribute("aria-live", "polite");
  elms.main.append(splitter, viewer);
  let shown = null, panelKey = "", origin = null, viewerRequest = 0;
  const wide = matchMedia("(min-width: 1000px)");
  const defaultChatShare = 1 / 3;
  let chatShare = defaultChatShare, chatPixels = 0, splitDrag = null;
  const splitObserver = typeof ResizeObserver === "function" ? new ResizeObserver(() => sizeSplit()) : null;

  function sizeSplit(requested) {
    const width = elms.main.clientWidth;
    if (splitter.hidden || !width) return;
    const maximum = Math.max(0, width - 368), minimum = Math.min(320, maximum);
    chatPixels = Math.min(maximum, Math.max(minimum, Math.round(requested ?? width * chatShare)));
    if (requested !== undefined) chatShare = chatPixels / width;
    elms.main.style.setProperty("--ga-chat-width", chatPixels + "px");
    for (const [name, pixels] of [["min", minimum], ["max", maximum], ["now", chatPixels]]) {
      splitter.setAttribute("aria-value" + name, String(Math.round(pixels * 100 / width)));
    }
  }
  function finishSplitDrag(event) {
    if (!splitDrag || (event && event.pointerId !== splitDrag.id)) return;
    const {id} = splitDrag;
    splitDrag = null;
    elms.main.classList.remove("apps-split-resizing");
    if (splitter.hasPointerCapture?.(id)) splitter.releasePointerCapture(id);
  }
  splitter.onpointerdown = event => {
    if (event.button !== 0 || event.isPrimary === false || splitter.hidden || splitDrag) return;
    sizeSplit();
    splitter.setPointerCapture(event.pointerId);
    splitDrag = {id:event.pointerId, x:event.clientX, start:chatPixels};
    elms.main.classList.add("apps-split-resizing");
    splitter.focus({preventScroll:true});
    event.preventDefault();
  };
  splitter.onpointermove = event => {
    if (splitDrag?.id === event.pointerId) sizeSplit(splitDrag.start + event.clientX - splitDrag.x);
  };
  splitter.onpointerup = splitter.onpointercancel = splitter.onlostpointercapture = finishSplitDrag;
  splitter.onkeydown = event => {
    const target = {ArrowLeft:chatPixels - 24, ArrowRight:chatPixels + 24, Home:0, End:elms.main.clientWidth}[event.key];
    if (target === undefined || splitter.hidden) return;
    event.preventDefault(); sizeSplit(target);
  };
  function showViewerChat(visible) {
    elms.main.classList.toggle("apps-viewer-chat", visible);
    splitter.hidden = !visible || !wide.matches;
    if (splitter.hidden) {
      finishSplitDrag();
      splitObserver?.disconnect();
    } else {
      sizeSplit();
      splitObserver?.observe(elms.main);
    }
    const toggle = viewer.querySelector(".ga-vchat-toggle");
    if (toggle) updateChatToggle(toggle, visible);
  }
  wide.addEventListener("change", () => showViewerChat(elms.main.classList.contains("apps-viewer-chat")));
  const unitState = {active:"运行中", inactive:"已停止", failed:"启动失败", activating:"正在启动", deactivating:"正在停止"}, bootState = {enabled:"开机自启", disabled:"不自启", static:"随其他服务启动"};
  const panels = [["versions", "版本", "history"], ["files", "文件", "file"], ["logs", "日志", "terminal"], ["info", "详情", "apps"]];
  const narrow = () => matchMedia("(max-width: 720px)").matches;
  const otherPageOpen = () => /\b(plugins|library|history)-open\b/.test(elms.main.className);
  function infoSection(app) {
    const box = el("div", "ga-section"), facts = el("dl", "ga-facts");
    const fact = (label, value, mono = false) => {if (value) facts.append(text("dt", "", label), el("dd", mono ? "ga-mono" : "", value));};
    fact("应用目录", app.dir, true);
    if (app.unitStatus?.length) facts.append(text("dt", "", "系统服务"), el("dd", "", () => app.unitStatus.map(u => u.name + " · " + tr(unitState[u.active] || u.active || "未知") + (u.file ? " · " + tr(bootState[u.file] || u.file) : "")).join("\n")));
    fact("地址", address(app)?.href || ""); fact("数据子目录", (app.data || []).join(", "));
    fact("目录外文件", (app.extraFiles || []).join("\n"), true); fact("占用空间", size(app.stats?.bytes) + " · " + (app.stats?.files || 0) + tr(" 个文件"));
    facts.append(text("dt", "", "隔离运行"), el("dd", "", () => app.isolation?.on ? tr("已开启 · ") + app.isolation.user : tr("未开启")));
    fact("登记时间", when(app.createdAt)); fact("最近修改", when(app.updatedAt));
    const source = el("dd"); source.append(app.thread ? threadLink(app.thread) : text("span", "", "未知")); facts.append(text("dt", "", "来源"), source);
    box.append(facts);
    const editRow = el("div", "ga-actions"); editRow.append(button("编辑登记信息", () => openRegister(app, app))); box.append(editRow);
    /* Isolation (docs/96 §3): its own user, read-only but for the data subdirectories, no devices. A trial: put back when the service does not run. */
    const iso = app.isolation || {}, on = !!iso.on, needsRestore = on || !!iso.drift;
    box.append(text("h3", "ga-subtitle", "隔离运行"));
    box.append(el("p", "", () => on ? tr("已开启：应用以单独的用户 ") + iso.user + tr(" 运行。") : tr("未开启：应用按服务原来的设置运行（通常是 root）。")));
    if (!on && iso.error) {
      box.append(el("p", "ga-warning", () => tr("上次开启没有成功：") + tr(iso.error)));
      if (iso.detail) box.append(el("pre", "ga-preview ga-iso-detail", iso.detail));
    }
    if (on && iso.untested) box.append(text("p", "ga-warning", "已开启，部分服务未试运行：当时未运行的服务没有被主动启动，请检查它们下次运行的结果。"));
    if (app.failureReason) box.append(text("p", "ga-warning", app.failureReason));
    box.append(text("p", "ga-muted", "应用以独立用户运行，应用文件只读，数据子目录可写，另有私有临时目录；看不到串口等设备，不能访问系统总线和网关应用凭据目录。隔离不限制网络，仍能连接本机其他端口；其他公开文件也可能可读。开启时重启正在运行的服务并试运行，失败时尝试恢复，结果会在这里显示。"));
    const limits = app.isolationLimits || iso.limits || {memoryMB:256,tasks:64,cpuPercent:50};
    const inputs = {};
    for (const [key, title, min, max] of [["memoryMB","内存上限（MB）",16,16384],["tasks","进程和线程上限",8,4096],["cpuPercent","CPU 上限（%）",1,6400]]) {
      const label = text("label", "ga-muted", title), input = el("input", "ga-input");
      input.type = "number"; input.min = String(min); input.max = String(max); input.step = "1"; input.value = String(limits[key]); input.disabled = needsRestore;
      input.setAttribute("aria-label", title); inputs[key] = input; label.append(input); box.append(label);
    }
    const saveLimits = button("保存资源上限", async () => {
      if (Object.values(inputs).some(input => !input.reportValidity() || input.value === "")) return;
      saveLimits.disabled = true;
      try {await post({action:"isolation-limits",id:app.id,limits:Object.fromEntries(Object.entries(inputs).map(([key,input])=>[key,Number(input.value)]))}); await reload(); note("资源上限已保存，下次开启隔离时生效。");}
      catch (error) {note(() => tr(error.message), true); saveLimits.disabled = false;}
    });
    saveLimits.disabled = needsRestore; box.append(saveLimits);
    if (needsRestore) box.append(text("p", "ga-muted", "调整上限请先关闭隔离，保存后重新开启并试运行。"));
    const toggle = button(needsRestore ? "关闭隔离运行" : "开启隔离运行", () => {
      if (appOperations.has(app.id)) return;
      if (!toggle.dataset.confirm) {toggle.dataset.confirm = "1"; uiText(toggle.firstChild, () => tr(needsRestore ? "确认关闭？服务会重启" : "确认开启？服务会重启")); return;}
      return mutate(app.id, async () => {
        toggle.disabled = true; note(needsRestore ? "正在关闭隔离运行…" : "正在开启隔离运行，最多需要十几秒…");
        try {const result = await post({action:needsRestore ? "unisolate" : "isolate", id:app.id}); await reload(); note(needsRestore ? "已关闭隔离运行。" : result.app?.isolation?.untested ? "已开启隔离，部分服务未试运行，请检查下次运行结果。" : "已开启隔离运行，试运行通过。");}
        catch (error) {await reload(); note(() => tr(error.message), true);}
        finally {toggle.disabled = false;}
      });
    });
    toggle.classList.add("ga-wrap"); box.append(toggle);
    box.append(text("h3", "ga-subtitle", "只读凭据"));
    box.append(el("p", "ga-mono", app.credential?.path || ""), el("p", "ga-muted", () => tr("生成时间：") + when(app.credential?.createdAt)));
    box.append(text("p", "ga-muted", "只能读取设备实时值和设备历史，不能对话、改设置或写设备。删除应用时自动作废；修改登录口令不影响它。"));
    const rotate = button(app.credential?.rotationPending ? "继续轮换凭据" : "重新生成凭据", () => {
      if (appOperations.has(app.id)) return;
      if (!rotate.dataset.confirm) {rotate.dataset.confirm = "1"; uiText(rotate.firstChild, () => tr("确认轮换？服务恢复后旧凭据将失效")); return;}
      return mutate(app.id, async () => {
        rotate.disabled = true;
        try {
          const result = await post({action:"credential", id:app.id});
          await reload();
          note(result.restarted ? "已重新生成凭据，正在运行的服务已重启。" : "已重新生成凭据。");
        } catch (error) {await reload(); note(() => tr(error.message), true);}
        finally {rotate.disabled = false;}
      });
    });
    rotate.classList.add("ga-wrap"); box.append(rotate);
    return box;
  }
  function versionsSection(app) {
    const box = el("div", "ga-section");
    box.append(text("h3", "ga-subtitle", "修改记录"));
    const changes = el("ul", "ga-changes");
    for (const change of app.changes || []) changes.append(changeRow(change, app.id));
    if (!app.changes?.length) changes.append(text("li", "ga-muted", "还没有修改记录。在对话中修改这个应用后，这里会列出每次改了哪些文件。"));
    box.append(changes, text("h3", "ga-subtitle", "保存的版本"));
    box.append(text("p", "ga-muted", "每次在对话中修改、回滚或改用只读凭据之前自动保存，保留最近 5 个。数据子目录不在版本里，回滚不会动它。"));
    const versions = el("ul", "ga-versions");
    for (const version of [...(app.versions || [])].reverse()) versions.append(versionRow(version, app.id));
    if (!app.versions?.length) versions.append(text("li", "ga-muted", "还没有版本。"));
    box.append(versions); return box;
  }
  function filesSection(app) {
    const box = el("div", "ga-section"), files = el("ul", "ga-files"), preview = el("pre", "ga-preview"); preview.hidden = true;
    for (const f of app.files || []) {
      const item = el("li", "ga-file ga-file-" + f.type), label = el("span", "", f.path + (f.type === "dir" ? "/" : ""));
      item.append(label);
      if (f.type === "file") {
        item.append(el("span", "ga-muted", size(f.size)));
        const view = text("button", "ga-link", "预览"); view.type = "button";
        view.onclick = async () => {
          try {const r = await post({action:"file", id:app.id, path:f.path}); preview.textContent = r.text; preview.hidden = false; preview.scrollIntoView({block:"nearest"});}
          catch (error) {preview.textContent = tr(error.message); preview.hidden = false;}
        };
        item.append(view);
      }
      files.append(item);
    }
    if (!app.files?.length) files.append(text("li", "ga-muted ga-file", "目录是空的。"));
    if (app.filesTruncated) files.append(text("li", "ga-muted ga-file", "文件较多，只列出前 500 项。"));
    box.append(files, preview); return box;
  }
  function logsSection(app, auto = false) {
    const box = el("div", "ga-section"), logs = el("pre", "ga-preview ga-logs"); logs.hidden = true;
    const load = button("刷新日志", async () => {
      load.disabled = true;
      try {const r = await post({action:"logs", id:app.id}); logs.textContent = r.text || tr("没有日志。"); logs.hidden = false;}
      catch (error) {logs.textContent = tr(error.message); logs.hidden = false;}
      finally {load.disabled = false;}
    });
    box.append(text("p", "ga-muted", "最近 200 行，口令已遮盖。"), load, logs);
    if (auto) void load.onclick();
    return box;
  }
  const sections = {versions:versionsSection, files:filesSection, logs:app => logsSection(app, true), info:infoSection};
  function viewerMenu(app) {
    const running = app.state === "running" || app.state === "no-port", link = address(app);
    return [
      ...(origin || app.thread || narrow() ? [["在对话中修改", () => editApp(app), false, "chat"]] : []),
      ...serviceActions(app, running),
      ...(link ? [["复制地址", () => copyAddress(link.href), false, "copy"]] : []),
      ["导出", () => exportApp(app), false, "down"],
      ["删除", () => run(() => openDelete(app)), true, "trash", appOperations.has(app.id)],
    ];
  }
  async function copyAddress(url) {
    try {
      if (navigator.clipboard?.writeText) await navigator.clipboard.writeText(url);
      else {
        // LAN deployments can run on HTTP, where the Clipboard API is unavailable.
        const active = document.activeElement, field = el("textarea", "sr-only");
        field.value = url;
        document.body.append(field);
        field.select();
        try {if (!document.execCommand("copy")) throw new Error();}
        finally {field.remove(); active?.focus({preventScroll:true});}
      }
      note("已复制地址。");
    }
    catch {note(() => tr("没能复制，请手动复制：") + url, true);}
  }
  function editApp(app) {close(); editInConversation?.({kind:"app", id:app.id, name:app.name, dir:app.dir});}
  /* What fills the middle: the app, or why it is not shown here and what can be done. */
  function stage(app) {
    const box = el("div", "ga-vstage"), link = address(app);
    const message = (title, detail, ...actions) => {
      const m = el("div", "ga-vmessage"); m.append(text("h2", "", title), text("p", "ga-muted", detail));
      if (actions.length) {const row = el("div", "ga-actions"); row.append(...actions); m.append(row);}
      box.append(m); return box;
    };
    if (!app.port) {
      const flat = el("div", "ga-vflat");
      flat.append(text("p", "ga-muted", "这个应用没有网页（定时任务或后台服务），下面是它的状态、记录和日志。"));
      for (const [key, label] of [["info", "详情"], ["versions", "版本"], ["logs", "日志"]]) flat.append(text("h2", "ga-vflat-title", label), (key === "logs" ? logsSection(app) : sections[key](app)));
      box.classList.add("ga-vstage-flat"); box.append(flat); return box;
    }
    if (app.state === "stopped" || app.state === "failed")
      return message(app.state === "failed" ? "应用启动失败" : "应用已停止", app.state === "failed" ? "可以先看日志找原因，再重新启动。" : "启动后会在这里显示。",
        button("启动", () => control(app, "start"), "primary"), button("看日志", () => togglePanel("logs")));
    if (app.state === "no-port") return message("服务在运行，但端口没有在监听", "程序可能还在启动，或者出错了。可以稍后刷新，或者看看日志。", button("刷新", () => reload()), button("看日志", () => togglePanel("logs")));
    if (!app.lan) return message("这个应用只能在网关本机访问", "它只监听了网关自己的地址，浏览器连不上。需要的话，请让 Codex 改为监听局域网地址。", button("看详情", () => togglePanel("info")));
    if (app.embed === "frame-options" || app.embed === "csp") return message("这个应用不允许嵌入显示", "它的网页禁止被别的页面嵌入，请在新窗口里打开。", button("新窗口打开", () => window.open(link.href, "_blank", "noopener"), "primary"));
    const frame = el("iframe", "ga-vframe"); frame.src = link.href; frame.title = app.name;
    frame.setAttribute("sandbox", "allow-scripts allow-same-origin allow-forms allow-popups allow-downloads");
    frame.setAttribute("referrerpolicy", "no-referrer");
    box.append(frame); return box;
  }
  function renderViewer(app) {
    shown = app;
    const bar = el("header", "ga-vbar"), nameWrap = el("div", "ga-vname-wrap"), name = el("button", "ga-vname");
    name.type = "button"; name.setAttribute("aria-haspopup", "menu"); name.setAttribute("aria-expanded", "false"); uiAttr(name, "title", "应用操作");
    name.append(el("span", "", app.name), icon("chevron")); name.onclick = () => openMenu(name, viewerMenu(app));
    nameWrap.append(name);
    const tools = el("div", "ga-vtools"), link = address(app);
    if (link) tools.append(button("新窗口打开", () => window.open(link.href, "_blank", "noopener")));
    if (origin || app.thread) {
      const chat = button("显示会话", async () => {
        if (!origin) {
          const request = viewerRequest;
          const current = () => request === viewerRequest && chat.isConnected;
          chat.disabled = true;
          const from = await openAppConversation(app, current);
          if (!current()) return;
          chat.disabled = false;
          if (!from) {note("找不到可显示的来源会话。", true); return;}
          origin = {...from, returnToList:true};
          note("");
        }
        const visible = !elms.main.classList.contains("apps-viewer-chat");
        showViewerChat(visible);
        if (visible) elms.conv.focus({preventScroll:true});
      }, "vchat-toggle");
      chat.setAttribute("aria-controls", elms.conv.id);
      updateChatToggle(chat, elms.main.classList.contains("apps-viewer-chat"));
      tools.append(chat);
    } else {
      tools.append(button("在对话中修改", () => editApp(app), "vedit"));
    }
    const x = el("button", "ga-icon-button ga-vclose"); x.type = "button"; x.append(icon("close")); uiAttr(x, "aria-label", "关闭"); uiAttr(x, "title", "关闭"); x.onclick = () => closeViewer();
    tools.append(x); bar.append(nameWrap, tools);
    const sub = el("div", "ga-vsub"), status = el("p", "ga-vstatus");
    status.append(serviceBadge(app), badge(types[appType(app)]));
    if (link) status.append(webBadge(app));
    if (app.isolation?.on) status.append(badge("隔离运行"));
    if (app.stats?.fullToken) status.append(badge("含完整口令", "attn"));
    sub.append(status);
    let warn = null;
    if (app.stats?.fullToken) {
      warn = el("div", "ga-warning-row ga-vwarn");
      warn.append(text("p", "ga-warning", "这个应用的文件里含有网关的完整访问口令，拿到它就能控制整个网关。可以一键改用只读凭据；口令写在程序代码里的，请让 Codex 删除。"));
      const fix = button("改用只读凭据", () => useCredential(app, fix)); fix.classList.add("ga-fix"); warn.append(fix);
    }
    if (app.port) {
      const nav = el("nav", "ga-vtabs"); uiAttr(nav, "aria-label", "应用信息");
      for (const [key, label, glyph] of panels) {
        const tab = el("button", "ga-vtab"); tab.type = "button"; tab.dataset.panel = key; tab.setAttribute("aria-pressed", String(panelKey === key));
        tab.append(icon(glyph), text("span", "", label)); uiAttr(tab, "aria-label", label); uiAttr(tab, "title", label);
        tab.onclick = () => togglePanel(key); nav.append(tab);
      }
      sub.append(nav);
    }
    const body = el("div", "ga-vbody"), panel = el("aside", "ga-vpanel"); panel.hidden = true;
    body.append(stage(app), panel);
    viewer.replaceChildren(bar, sub, ...(warn ? [warn] : []), vnote, body);
    if (panelKey && app.port) togglePanel(panelKey, true); else panelKey = "";
  }
  function updateChatToggle(button, visible) {
    button.setAttribute("aria-expanded", String(visible));
    uiText(button.lastElementChild, () => tr(visible ? (wide.matches ? "展开预览" : "隐藏会话") : "显示会话"));
  }
  function togglePanel(key, keep = false) {
    const panel = viewer.querySelector(".ga-vpanel"); if (!panel || !shown) return;
    if (!keep && panelKey === key && !panel.hidden) key = "";
    panelKey = key;
    for (const tab of viewer.querySelectorAll(".ga-vtab")) tab.setAttribute("aria-pressed", String(tab.dataset.panel === key));
    if (!key) {
      viewer.insertBefore(vnote, panel.parentElement);
      panel.hidden = true; panel.replaceChildren();
      return;
    }
    const head = el("header", "ga-vpanel-head"), x = el("button", "ga-icon-button"); x.type = "button"; x.append(icon("close")); uiAttr(x, "aria-label", "关闭"); x.onclick = () => togglePanel("");
    head.append(text("h2", "", panels.find(p => p[0] === key)[1]), x);
    const content = el("div", "ga-vpanel-body"); content.append(sections[key](shown));
    panel.replaceChildren(head, vnote, content); panel.hidden = false;
  }
  async function reload() {
    if (!shown) return refresh(true);
    const id = shown.id, auth = epoch;
    try {const app = await post({action:"detail", id}); if (auth === epoch && shown?.id === id) renderViewer(app);}
    catch (error) {if (auth === epoch) note(() => tr(error.message), true);}
  }
  async function openAppConversation(app, current) {
    const threadId = await resolveAppThread(app);
    if (!threadId || !current()) return null;
    openThread(threadId, {keepAppViewer:true});
    return {threadId};
  }
  async function openViewer(id, {from = null, panel = "", linkHash = ""} = {}) {
    const auth = epoch, request = ++viewerRequest;
    const current = () => auth === epoch && request === viewerRequest &&
      (!linkHash || location.hash === linkHash) &&
      (!from || (store.curThreadId === from.threadId && !otherPageOpen()));
    await ensureStyles(); if (!current()) return;
    const app = await post({action:"detail", id}); if (!current()) return;
    if (linkHash) {
      from = await openAppConversation(app, current);
      if (!current()) return;
    }
    closeMenu(); closeDialog(); store.closePlugins?.(); store.closeLibrary?.(); store.closeHistory?.(); closeSidebarMobile();
    const sameConversation = from && from.threadId === origin?.threadId;
    const showChat = !!from && (sameConversation ? elms.main.classList.contains("apps-viewer-chat") : wide.matches);
    if (!sameConversation) chatShare = defaultChatShare;
    origin = from;
    page.hidden = true; viewer.hidden = false; elms.main.classList.add("apps-open", "apps-viewer-open"); $("#btn-apps")?.setAttribute("aria-current", "page");
    showViewerChat(showChat);
    vnote.hidden = true; panelKey = app.port ? panel : ""; renderViewer(app);
    const want = "#/apps/" + id; if (location.hash !== want) history.replaceState(null, "", want);
    viewer.focus({preventScroll:true});
  }
  function leaveViewer() {
    viewerRequest++;
    if (viewer.hidden) return;
    viewer.hidden = true; viewer.replaceChildren(); shown = null; panelKey = ""; origin = null;
    showViewerChat(false);
    elms.main.classList.remove("apps-viewer-open");
    elms.main.style.removeProperty("--ga-chat-width");
    if (location.hash.startsWith("#/apps/")) history.replaceState(null, "", location.pathname + location.search);
  }
  function closeViewer(returnToList = false) {
    const from = origin;
    if (!returnToList && from && !from.returnToList && store.curThreadId === from.threadId) {
      close(); note("");
      (from.trigger?.isConnected ? from.trigger : elms.conv).focus({preventScroll:true});
      return;
    }
    leaveViewer(); closeMenu(); page.hidden = false; note(""); void refresh(); heading.focus({preventScroll:true});
  }
  viewer.addEventListener("keydown", event => {
    if (event.key !== "Escape" || event.defaultPrevented || menu || dialog) return;
    event.preventDefault(); if (panelKey) togglePanel(""); else closeViewer();
  });
  async function openDelete(app) {
    if (appOperations.has(app.id)) return;
    const plan = await post({action:"delete-preview", id:app.id});
    const body = el("div", "ga-dialog-body");
    body.append(el("p", "", () => plan.blocked ? tr("应用“") + app.name + tr("”现在不能自动删除。它包括：") : tr("将删除应用“") + app.name + tr("”，以下内容会被清除，无法恢复：")));
    const items = el("ul", "ga-plan");
    for (const u of plan.units || []) items.append(el("li", "", () => tr("停止并取消开机自启：") + u.name));
    const kind = {unit:"服务定义：", "unit-dropins":"服务附加配置：", dir:"应用目录：", file:"目录外文件："};
    for (const p of plan.paths || []) items.append(el("li", "", () => tr(kind[p.kind] || "") + p.path + (p.bytes != null ? " (" + size(p.bytes) + ")" : "")));
    for (const k of plan.kept || []) items.append(el("li", "ga-muted", () => tr("保留（还有别的服务在用）：") + k.path + " ← " + (k.usedBy || []).join(", ")));
    items.append(el("li", "", () => tr("只读凭据：") + plan.credential));
    if (plan.user) items.append(el("li", "", () => tr("隔离用的系统用户：") + plan.user));
    body.append(items);
    const footer = el("footer", "ga-dialog-actions");
    if (plan.blocked) {
      body.append(el("p", "ga-feedback ga-error", () => tr(plan.blocked)));
      footer.append(button("关闭", closeDialog));
    } else {
      const confirm = el("label", "ga-confirm"), check = el("input"); check.type = "checkbox";
      confirm.append(check, text("span", "", "我已核对，确认删除以上全部内容"));
      body.append(confirm);
      const remove = button("删除", () => mutate(app.id, async () => {
        remove.disabled = true;
        try {
          const result = await post({action:"delete", id:app.id, confirm:true, fingerprint:plan.fingerprint});
          closeDialog();
          if (result.deleted === false) {
            await reload();
            note(() => tr("删除未完成，应用仍保留。未清除：") + result.failed.join(", "), true);
            return;
          }
          if (shown?.id === app.id) closeViewer(true);
          await refresh(true);
          note(result.failed?.length ? () => tr("已删除，但以下内容没能清除：") + result.failed.join(", ") : result.portReleased ? "已删除，端口已释放。" : "已删除，但端口仍被占用，请检查。", !!result.failed?.length || !result.portReleased);
        } catch (error) {closeDialog(); await reload(); note(() => tr(error.message), true);}
      }), "danger");
      remove.disabled = true; check.onchange = () => {remove.disabled = !check.checked;};
      footer.append(button("取消", closeDialog), remove);
    }
    openDialog(() => tr("删除应用"), body, footer);
  }
  /* ── page ── */
  function close() {
    closeMenu(); closeDialog(); closeCreate(); leaveViewer(); page.hidden = true; elms.main.classList.remove("apps-open"); $("#btn-apps")?.removeAttribute("aria-current");
  }
  async function open() {
    const auth = epoch; await ensureStyles(); if (auth !== epoch) return;
    store.closePlugins?.(); store.closeLibrary?.(); store.closeHistory?.(); closeSidebarMobile();
    leaveViewer(); page.hidden = false; elms.main.classList.add("apps-open"); $("#btn-apps")?.setAttribute("aria-current", "page");
    heading.focus({preventScroll:true});
    renderCreations();
    note(""); if (snapshot) render(snapshot); await refresh();
  }
  /* Another page opening adds its class to #main: give way. */
  new MutationObserver(() => {if ((!page.hidden || !viewer.hidden) && otherPageOpen()) close();})
    .observe(elms.main, {attributes:true, attributeFilter:["class"]});
  /* Composer "+" -> 应用: one registered app to attach to the message. */
  async function pick(already = []) {
    await ensureStyles();
    const data = await api("/api/apps", {timeoutMs:60000});
    return new Promise(resolve => {
      const body = el("div", "ga-dialog-body"), choices = el("ul", "ga-pick");
      for (const app of data.apps || []) {
        const item = el("li"), choose = el("button", "ga-pick-item"); choose.type = "button";
        const label = el("span", "ga-pick-label"); label.append(el("span", "ga-pick-name", app.name), el("span", "ga-muted", app.dir));
        choose.append(label, badge(stateLabel[app.state] || app.state, app.state === "failed" || app.state === "no-port" ? "attn" : ""));
        choose.disabled = already.includes(app.id);
        choose.onclick = () => {done = true; closeDialog(); resolve({kind:"app", id:app.id, name:app.name, dir:app.dir});};
        item.append(choose); choices.append(item);
      }
      if (!data.apps?.length) body.append(text("p", "ga-muted", "还没有登记的应用。"));
      body.append(text("p", "ga-muted", "选中的应用会附在这条消息里，发送前会先自动保存一个版本，改坏了可以在应用页回滚。"), choices);
      let done = false;
      const node = openDialog(() => tr("选择要修改的应用"), body, null);
      node.addEventListener("close", () => {if (!done) resolve(null);});
    });
  }
  store.closeApps = close;
  store.syncAppCreation = () => {creationDialog?.sync(); renderCreations();};
  store.forgetAppCreation = forgetCreation;
  store.leaveAppViewer = () => {if (!viewer.hidden) closeViewer();};
  store.resetApps = () => {
    epoch++; snapshot = null; loading = null; appOperations.clear(); close();
    creationDraft = {goal:"", preset:"", references:[]};
    clearFilters(); setFilterPanel(false); toolbar.hidden = views.hidden = true; count.textContent = "";
    found.replaceChildren(); grid.replaceChildren(); note("");
  };
  store.renderAppsLocale = () => {if (snapshot) render(snapshot); if (shown) renderViewer(shown);};
  return {open, openCreate, refresh, pick, show:openViewer};
}
