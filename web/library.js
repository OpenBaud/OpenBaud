/* Shared, on-demand library. File bytes are fetched only for explicit previews or grid thumbnails. */
export function init(ctx) {
  const {$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, closeSidebarMobile, validFileId, uploadRequestId, openThread, openTask, openAppCreation} = ctx;
  const post = (body, signal) => api("/api/library", {method:"POST", signal, headers:{"Content-Type":"application/json", "X-GW-Setup":"1"}, body:JSON.stringify(body)});
  const text = (tag, cls, value) => el(tag, cls, () => tr(value));
  function button(value, action, primary = false) {
    const node = el("button", primary ? "lib-button lib-primary" : "lib-button");
    node.append(text("span", "", value));
    node.type = "button"; node.onclick = action; return node;
  }
  function iconButton(value, glyph, action) {
    const node = el("button", "lib-button lib-icon-button"); node.type = "button";
    uiAttr(node, "aria-label", value); uiAttr(node, "title", value); node.append(icon(glyph)); node.onclick = action; return node;
  }
  function layoutIcon(grid) {
    const svg = document.createElementNS("http://www.w3.org/2000/svg", "svg");
    svg.setAttribute("viewBox", "0 0 24 24"); svg.setAttribute("aria-hidden", "true");
    svg.setAttribute("fill", "none"); svg.setAttribute("stroke", "currentColor"); svg.setAttribute("stroke-width", "1.5");
    for (const [x,y] of grid ? [[4,4],[14,4],[4,14],[14,14]] : [[4,5],[4,11],[4,17]]) {
      const shape = document.createElementNS("http://www.w3.org/2000/svg", grid ? "rect" : "path");
      if (grid) for (const [key,value] of Object.entries({x,y,width:6,height:6,rx:1})) shape.setAttribute(key,value);
      else shape.setAttribute("d", "M" + x + " " + y + "h2m3 0h11");
      svg.append(shape);
    }
    return svg;
  }
  function dialogHeader(title, close) {
    const header = el("header", "lib-dialog-header");
    header.append(title, iconButton("关闭", "close", close)); return header;
  }
  function size(value) {
    const bytes = Number(value) || 0;
    if (bytes < 1024) return bytes + " B";
    if (bytes < 1024 * 1024) return (bytes / 1024).toFixed(1) + " KB";
    if (bytes < 1024 * 1024 * 1024) return (bytes / (1024 * 1024)).toFixed(1) + " MB";
    return (bytes / (1024 * 1024 * 1024)).toFixed(2) + " GB";
  }
  function date(value) {
    return Number.isFinite(value) && value > 0 && value < 8640000000000 ? new Intl.DateTimeFormat(uiLocale() === "en" ? "en" : "zh-CN", {dateStyle:"medium"}).format(value * 1000) : tr("未知");
  }
  function pickerDate(value) {
    return Number.isFinite(value) && value > 0 && value < 8640000000000 ? new Intl.DateTimeFormat(uiLocale() === "en" ? "en" : "zh-CN", {month:"short",day:"numeric",hour:"numeric",minute:"2-digit"}).format(value * 1000) : tr("未知");
  }
  let styles, picker, detail, epoch = 0, uploading = false, uploadController, refreshTimer, storageRevision = 0, collectionSequence = 0;
  let cleaning = false, uploadBatch = [];
  const confirmations = new Set();
  const page = el("section", "library-page"); page.id = "library-page"; page.hidden = true; page.tabIndex = -1;
  uiAttr(page, "aria-label", "资料库"); elms.main.append(page);
  const header = el("header", "lib-header"), heading = el("div");
  heading.append(text("h1", "", "资料库"));
  const uploadInput = el("input"); uploadInput.type = "file"; uploadInput.multiple = true; uploadInput.hidden = true;
  const uploadButton = button("上传", () => uploadInput.click(), true); uploadButton.prepend(icon("plus"));
  const storageButton = iconButton("存储空间", "settings", openStorage), headerActions = el("div", "lib-header-actions");
  storageButton.id = "btn-library-storage"; storageButton.setAttribute("aria-haspopup", "dialog");
  headerActions.append(uploadButton, storageButton); header.append(heading, headerActions); page.append(header, uploadInput);
  const feedback = el("p", "lib-feedback"); feedback.hidden = true; feedback.setAttribute("role", "status"); feedback.setAttribute("aria-live", "polite"); page.append(feedback);
  const batchResults = el("ul", "lib-upload-results"), retryUploads = button("重试失败的文件", () => uploadFiles(true));
  retryUploads.hidden = batchResults.hidden = true;
  page.append(batchResults, retryUploads);
  function note(value, bad = false) {
    uiText(feedback, typeof value === "function" ? value : () => tr(value));
    feedback.hidden = !value; feedback.classList.toggle("lib-error", bad);
  }
  const storageDialog = el("dialog", "lib-dialog lib-storage-dialog"); storageDialog.setAttribute("aria-labelledby", "library-storage-title");
  const storage = el("section", "lib-storage"), storageTitle = text("h2", "", "存储空间"); storageTitle.id = "library-storage-title";
  const storageHeader = dialogHeader(storageTitle, closeStorage);
  const storageBody = el("div", "lib-storage-body"), storageNumbers = el("dl", "lib-storage-numbers");
  const storageNote = el("p", "lib-muted"), cleanup = button("清理临时文件", clean);
  const device = el("p", "lib-device-space"), freeSpace = el("p", "lib-muted"), storageStatus = el("p", "lib-muted"), quota = el("progress"); quota.max = 1; quota.value = 0;
  storageStatus.hidden = true; storageStatus.setAttribute("role", "status");
  uiAttr(quota, "aria-label", "资料存储占用");
  storageBody.append(device, quota, text("h3", "lib-storage-section-title", "管理存储空间"), text("p", "lib-storage-description", "管理存储空间以释放空间"), storageNumbers, freeSpace, storageNote, storageStatus, cleanup); storage.append(storageHeader, storageBody); storageDialog.append(storage); document.body.append(storageDialog);
  storageDialog.oncancel = event => {event.preventDefault(); closeStorage();};
  function closeStorage() {storageRevision++; if (storageDialog.open) storageDialog.close();}
  async function openStorage() {
    const revision = ++storageRevision, auth = epoch; storageStatus.hidden = true;
    if (!storageDialog.open) storageDialog.showModal();
    try {const next = await post({action:"storage", refresh:true}); if (revision === storageRevision && auth === epoch) renderStorage(next);}
    catch (error) {if (revision === storageRevision && auth === epoch) storageFeedback(() => tr(error.message), true);}
  }
  let snapshot = {storage:{}, workspaces:{}};
  const cleanupBlocked = storage => storage?.cleanupBlocked ?? !!storage?.invalidFiles;
  function cleanupBytes(next) {
    return (cleanupBlocked(next.storage) ? 0 : next.storage?.expiredBytes || 0) + (next.workspaces?.reclaimableBuildBytes || 0);
  }
  function syncCleanup() {cleanup.disabled = uploading || cleaning || !cleanupBytes(snapshot);}
  function storageFeedback(value, bad = false) {
    uiText(storageStatus, typeof value === "function" ? value : () => tr(value));
    storageStatus.hidden = !value;
    storageStatus.classList.toggle("lib-error", bad);
  }
  function renderStorage(next) {
    snapshot = next;
    const s = next.storage || {}, w = next.workspaces || {};
    uiText(device, () => tr("资料数据 ") + size(s.usedBytes) + " / " + size(s.quotaBytes));
    uiText(freeSpace, () => tr("设备可用 ") + size(s.deviceFreeBytes));
    quota.value = Math.min(1, (s.usedBytes || 0) / (s.quotaBytes || 1));
    storageNumbers.replaceChildren();
    for (const [title, bytes] of [["资料原件",s.usedBytes], ["旧任务资料副本",w.materialsBytes], ["任务源码与记录",w.sourceBytes], ["构建缓存",w.buildBytes], ["去重节省",s.deduplicatedBytes], ["本次可清理",cleanupBytes(next)]])
      storageNumbers.append(text("dt", "", title), el("dd", "", size(bytes)));
    uiText(storageNote, () => cleanupBlocked(s) ? tr("资料清理暂停：部分资料索引无法读取。") :
      s.unavailableFiles ? tr("部分资料原件缺失或已损坏。") :
      next.migrationPending ? tr("部分旧任务资料尚未登记，原文件已保留。") :
      w.complete === false ? tr("部分关联或目录未能完整读取，相关内容已保护保留。") :
      tr("未使用且未长期保留的资料，连续 7 天未使用后可清理。清理构建缓存会保留源码、设备资料和已安装插件。"));
    syncCleanup();
  }
  function collection(parent, options = {}) {
    let revision = 0, timer, cursor = null, files = [], loading = false, controller, failure = "", type = "all", grid = false;
    let thumbnailRevision = 0, thumbnailController, thumbnailObserver;
    const thumbnailUrls = new Set();
    function clearThumbnails() {
      thumbnailRevision++; thumbnailController?.abort(); thumbnailObserver?.disconnect();
      for (const url of thumbnailUrls) URL.revokeObjectURL(url);
      thumbnailUrls.clear();
    }
    const bar = el("div", "lib-search-bar"), tabs = el("div", "lib-tabs"), tools = el("div", "lib-search-tools"), box = el("div", "lib-search"), search = el("input");
    const listId = "library-list-" + (++collectionSequence); tabs.setAttribute("role", "tablist"); uiAttr(tabs, "aria-label", "资料类型");
    const filters = new Map();
    for (const [key, title] of options.selected ? [] : [["all", "全部"], ["image", "图片"], ["file", "文件"]]) {
      const tab = button(title, () => chooseType(key)); tab.className = "lib-tab"; tab.setAttribute("role", "tab"); tab.setAttribute("aria-controls", listId); filters.set(key, tab); tabs.append(tab);
    }
    function chooseType(key) {if (type !== key) {type = key; load();}}
    tabs.onkeydown = event => {
      const keys = [...filters.keys()], index = keys.indexOf(type);
      const next = {ArrowLeft:(index+2)%3, ArrowRight:(index+1)%3, Home:0, End:2}[event.key];
      if (next === undefined) return; event.preventDefault(); chooseType(keys[next]); filters.get(keys[next]).focus();
    };
    search.type = "search"; search.maxLength = 240; search.autocomplete = "off";
    uiAttr(search, "placeholder", "搜索资料"); uiAttr(search, "aria-label", "搜索资料");
    box.append(icon("search"), search);
    const refresh = iconButton("刷新资料", "retry", () => load(false, true));
    const gridButton = iconButton("网格视图", "library", () => setGrid(options.selected ? !grid : true));
    const listButton = iconButton("列表视图", "library", () => setGrid(false));
    gridButton.classList.add("lib-view-toggle"); listButton.classList.add("lib-view-toggle");
    if (options.selected) {tools.append(box, gridButton); bar.append(tools);}
    else {tools.append(refresh, gridButton, listButton, box); bar.append(tabs); (options.toolsHost || bar).prepend(tools);}
    function setGrid(value) {if (grid !== value) {grid = value; render();}}
    const columns = el("div", "lib-table-head"), nameHeading = text("span", "lib-column-name", "名称");
    columns.setAttribute("aria-hidden", "true"); columns.append(nameHeading, text("span", "", "添加时间"), text("span", "", "大小"), el("span"));
    const list = el("div", options.selected ? "lib-list lib-select-list" : "lib-list"), status = el("p", "lib-list-status lib-muted"); list.id = listId; list.setAttribute("role", "list"); status.setAttribute("role", "status");
    const more = button("加载更多", () => load(true)); more.hidden = true;
    parent.append(bar); if (!options.selected) parent.append(columns); parent.append(list, status, more);
    function render() {
      clearThumbnails();
      list.classList.toggle("lib-grid", grid); columns.hidden = grid;
      uiAttr(gridButton, "aria-label", options.selected && grid ? "列表视图" : "网格视图");
      uiAttr(gridButton, "title", options.selected && grid ? "列表视图" : "网格视图");
      gridButton.replaceChildren(layoutIcon(!options.selected || !grid)); listButton.replaceChildren(layoutIcon(false));
      if (!options.selected) {gridButton.setAttribute("aria-pressed", String(grid)); listButton.setAttribute("aria-pressed", String(!grid));}
      const thumbSerial = thumbnailRevision, auth = epoch;
      thumbnailController = new AbortController();
      const thumbSignal = thumbnailController.signal;
      async function thumbnail(glyph, file) {
        try {
          const blob = await api("/api/uploads/" + encodeURIComponent(file.id) + "/content", {responseType:"blob",signal:thumbSignal});
          if (thumbSerial !== thumbnailRevision || auth !== epoch || !glyph.isConnected) return;
          const url = URL.createObjectURL(blob); thumbnailUrls.add(url);
          const image = el("img"); image.alt = ""; image.src = url; image.decoding = "async";
          image.onerror = () => {image.remove(); glyph.classList.remove("lib-thumbnail"); thumbnailUrls.delete(url); URL.revokeObjectURL(url);};
          glyph.append(image); glyph.classList.add("lib-thumbnail");
        } catch (error) { /* Keep the file icon when a thumbnail is unavailable. */ }
      }
      if (grid && typeof IntersectionObserver === "function") thumbnailObserver = new IntersectionObserver(entries => {
        for (const entry of entries) if (entry.isIntersecting) {thumbnailObserver.unobserve(entry.target); thumbnail(entry.target, files.find(file => file.id === entry.target.dataset.fileId));}
      }, {root:options.selected ? list : page,rootMargin:"100px"});
      for (const [key, tab] of filters) {tab.setAttribute("aria-selected", String(type === key)); tab.tabIndex = type === key ? 0 : -1;}
      const pickerName = name => name.replace(/\.[a-z0-9]{1,12}$/i, "") || name;
      const nameCounts = new Map();
      if (options.selected) for (const file of files) {
        const name = pickerName(file.name).toLowerCase();
        nameCounts.set(name, (nameCounts.get(name) || 0) + 1);
      }
      list.replaceChildren();
      for (const file of files) {
        const row = el(options.selected ? "label" : "article", "lib-row"), glyph = el("span", "lib-file-icon"); glyph.append(icon(file.image ? "image" : "file"));
        row.setAttribute("role", "listitem");
        const available = file.available !== false, base = pickerName(file.name);
        const extension = base !== file.name && nameCounts.get(base.toLowerCase()) > 1 ?
          file.name.slice(base.length + 1).toUpperCase() + " · " : "";
        const title = el(options.selected ? "span" : "button", "lib-file-title", options.selected ? base : file.name);
        title.title = file.name;
        if (!options.selected) {title.type = "button"; title.onclick = () => showDetail(file.id);}
        const description = el("div", "lib-file-description");
        uiText(description, () => !available ? tr("资料原件缺失或已损坏") : options.selected ? extension + pickerDate(file.newestAt || file.createdAt) :
          size(file.size) + " · " + date(file.createdAt) + " · " + tr(file.kept ? "长期保留" : file.protected ? "使用中" : "未使用"));
        const info = el("div", "lib-file-info"); info.append(title, description);
        const added = el("time", "lib-cell-date", () => date(file.newestAt || file.createdAt)), bytes = el("span", "lib-cell-size", size(file.size));
        if (Number.isFinite(file.newestAt || file.createdAt) && (file.newestAt || file.createdAt) > 0 && (file.newestAt || file.createdAt) < 8640000000000) added.dateTime = new Date((file.newestAt || file.createdAt) * 1000).toISOString();
        const action = el("div", "lib-row-actions");
        if (options.selected) {
          const toggle = el("input"); toggle.type = "checkbox"; toggle.checked = available && options.selected.has(file.id);
          toggle.disabled = !available;
          uiAttr(toggle, "aria-label", () => tr("选择 ") + file.name);
          toggle.onchange = () => {
            if (!available || options.submitting()) {toggle.checked = available && options.selected.has(file.id); return;}
            if (toggle.checked) {
              const total = [...options.selected.values()].reduce((n, item) => n + item.size, 0) + file.size;
              if (options.selected.size >= options.maxFiles || total > options.maxBytes) {
                toggle.checked = false; options.error(() => tr("所选资料超过本次附件数量或大小限制。")); return;
              }
              options.selected.set(file.id, file);
            } else options.selected.delete(file.id);
            options.changed();
          };
          toggle.onkeydown = event => {if (event.key === "Enter") {event.preventDefault(); toggle.click();}};
          action.append(toggle);
        } else {
          const view = iconButton("查看资料详情", "more", () => showDetail(file.id)); view.setAttribute("aria-haspopup", "dialog"); action.append(view);
        }
        row.append(glyph, info); if (!options.selected) row.append(added, bytes); row.append(action); list.append(row);
        if (grid && available && file.image && (options.selected || !page.hidden)) {
          glyph.dataset.fileId = file.id;
          if (thumbnailObserver) thumbnailObserver.observe(glyph); else thumbnail(glyph,file);
        }
      }
      status.classList.toggle("sr-only", !loading && !failure && !!files.length);
      status.classList.toggle("lib-error", !!failure);
      uiText(status, () => loading ? tr("正在加载资料…") : failure ? tr("资料加载失败：") + tr(failure) : files.length ? tr("已显示 ") + files.length + tr(" 份资料") : type !== "all" || search.value.trim() ? tr("没有找到匹配的资料。") : tr("暂无资料，上传文件后即可在这里重复使用。"));
      more.hidden = !cursor; more.disabled = loading;
    }
    async function load(append = false, force = false) {
      const serial = ++revision, auth = epoch, query = search.value.trim(), filter = type; let after = append ? cursor : null;
      controller?.abort(); controller = new AbortController(); loading = true; failure = ""; refresh.disabled = true;
      if (!append) {files = []; cursor = null;} render();
      try {
        const before = files.length, cursors = new Set(); let pages = 0;
        do {
          const next = force && !after ? await post({action:"list", searchTerm:query, refresh:true}) :
            await api("/api/library?search=" + encodeURIComponent(query) + (after ? "&cursor=" + encodeURIComponent(after) : ""), {signal:controller.signal});
          if (serial !== revision || auth !== epoch) return;
          const known = new Set(files.map(file => file.id)); files.push(...(next.files || []).filter(file => !known.has(file.id) && (filter === "all" || !!file.image === (filter === "image"))));
          cursor = next.nextCursor; options.storage?.(next); pages++;
          if (cursor && (cursors.has(cursor) || pages > 22)) throw new Error(tr("资料加载失败"));
          if (cursor) cursors.add(cursor); after = cursor;
        } while (filter !== "all" && cursor && files.length - before < 50);
      } catch (error) {
        if (serial === revision && auth === epoch && error.name !== "AbortError") {
          failure = error.message;
        }
      } finally {
        if (serial === revision && auth === epoch) {loading = false; refresh.disabled = false; render();}
      }
    }
    search.oninput = () => {clearTimeout(timer); timer = setTimeout(() => load(), 220);};
    return {load, render, clearThumbnails, focus:() => search.focus(), reset:() => {revision++; controller?.abort(); clearTimeout(timer); files = []; cursor = null; failure = ""; loading = false; type = "all"; grid = false; search.value = ""; render();}};
  }
  const catalog = collection(page, {toolsHost:headerActions, storage:renderStorage, error:value => note(value, true)});
  async function ensureStyles() {
    if (!styles) {
      const sheet = el("link"); sheet.rel = "stylesheet"; sheet.href = "/library.css?v=0.3.10-20261222";
      styles = new Promise((resolve, reject) => {
        const done = failed => {clearTimeout(timer); sheet.onload = sheet.onerror = null; if (failed) {sheet.remove(); styles = null; reject(new Error(tr("资料库加载失败")));} else resolve();};
        const timer = setTimeout(() => done(true), 15000); sheet.onload = () => done(false); sheet.onerror = () => done(true); document.head.append(sheet);
      });
    }
    return styles;
  }
  function closeDetail() {
    if (!detail) return;
    const old = detail; detail = null; old.cancel?.abort(); if (old.url) URL.revokeObjectURL(old.url);
    old.dialog.close(); old.dialog.remove(); if (old.focus?.isConnected) old.focus.focus();
  }
  function closePicker(value = []) {
    if (!picker) return;
    closeDetail(); const old = picker; picker = null; old.cancel.abort(); old.collection.reset(); old.dialog.close(); old.dialog.remove(); old.resolve(value);
    if (old.focus?.isConnected) old.focus.focus();
  }
  function close() {
    catalog.clearThumbnails(); page.hidden = true; elms.main.classList.remove("library-open"); $("#btn-library").removeAttribute("aria-current"); closeDetail(); closeStorage();store.resumeCards?.();
  }
  async function open() {
    const auth = epoch; await ensureStyles(); if (auth !== epoch) return;
    store.closePlugins?.(); store.closeHistory?.(); closePicker(); closeSidebarMobile();
    page.hidden = false; elms.main.classList.add("library-open"); $("#btn-library").setAttribute("aria-current", "page");
    note(""); await catalog.load(); if (auth === epoch && !page.hidden) page.focus({preventScroll:true});
  }
  async function pick({maxFiles = 5, maxBytes = 20 * 1024 * 1024, target = "chat"} = {}) {
    if (maxFiles < 1 || maxBytes < 1) return [];
    const auth = epoch; await ensureStyles(); if (auth !== epoch) return [];
    closePicker(); closeStorage();
    return new Promise(resolve => {
      const dialog = el("dialog", "lib-dialog lib-picker"), title = text("h2", "", "从资料库选择");
      title.id = "library-picker-title"; dialog.setAttribute("aria-labelledby", title.id);
      const message = el("p", "lib-feedback"); message.hidden = true; message.setAttribute("role", "status");
      const body = el("div", "lib-picker-body"), footer = el("footer", "lib-dialog-actions"), selected = new Map();
      const controller = new AbortController(); let submitting = false;
      const cancel = button("取消", () => {if (!submitting) {selected.clear(); changed(); view.render(); view.focus();}});
      const submit = button(target === "plugin" ? "添加到插件" : target === "app" ? "添加参考" : "添加到对话", async () => {
        if (submitting || !selected.size) return;
        const chosen = [...selected.values()], current = picker;
        submitting = submit.disabled = cancel.disabled = body.inert = true;
        message.hidden = true;
        try {
          for (const file of chosen) {
            if (picker !== current) return;
            await post({action:"touch", id:file.id}, controller.signal);
          }
          if (picker === current) closePicker(chosen);
        } catch (error) {if (picker === current) {uiText(message, () => tr(error.message)); message.hidden = false;}}
        finally {
          if (picker === current) {
            submitting = cancel.disabled = body.inert = false;
            submit.disabled = !selected.size;
            submit.focus();
          }
        }
      }, true);
      uiAttr(submit, "aria-label", "添加所选资料");
      const count = el("span", "lib-selection-count"); count.setAttribute("role", "status"); count.setAttribute("aria-live", "polite");
      const changed = () => {message.hidden = true; submit.disabled = submitting || !selected.size; footer.hidden = !selected.size; uiText(count, () => selected.size + tr(" 份已选"));};
      const error = value => {uiText(message, value); message.hidden = false;};
      const view = collection(body, {selected, maxFiles, maxBytes, changed, error, submitting:() => submitting});
      const hint = text("p", "sr-only", "选择已有资料，无需重新上传。"); hint.id = "library-picker-hint"; dialog.setAttribute("aria-describedby", hint.id);
      footer.append(count, cancel, submit); dialog.append(dialogHeader(title, () => closePicker()), hint, message, body, footer);
      picker = {dialog, resolve, collection:view, cancel:controller, focus:document.activeElement}; dialog.oncancel = event => {event.preventDefault(); closePicker();};
      document.body.append(dialog); dialog.showModal(); changed(); view.load(); view.focus();
    });
  }
  async function showDetail(id) {
    closeDetail();
    const dialog = el("dialog", "lib-dialog lib-detail"), title = el("h2"), closeButton = button("关闭", closeDetail);
    title.id = "library-detail-title"; dialog.setAttribute("aria-labelledby", title.id);
    const body = el("div", "lib-detail-body"), status = text("p", "lib-muted", "正在加载资料…");
    status.setAttribute("role", "status"); body.append(status);
    const footer = el("footer", "lib-dialog-actions"); footer.append(closeButton); dialog.append(dialogHeader(title, closeDetail), body, footer);
    const current = {dialog, cancel:new AbortController(), focus:document.activeElement}; detail = current;
    dialog.oncancel = event => {event.preventDefault(); closeDetail();}; document.body.append(dialog); dialog.showModal();
    try {
      const file = await post({action:"detail", id}); if (detail !== current) return;
      title.textContent = file.name; body.replaceChildren();
      const summary = el("div", "lib-file-summary"), meta = el("p", "lib-muted");
      uiText(meta, () => size(file.size) + " · " + tr("上传于 ") + date(file.createdAt)); summary.append(icon(file.image ? "image" : "file"), meta); body.append(summary);
      const actions = el("div", "lib-file-actions"), download = button("下载", () => getBytes(false));
      const preview = button("预览", () => getBytes(true));
      const keep = button(file.kept ? "取消长期保留" : "长期保留", async () => {
        keep.disabled = true;
        try {await post({action:"keep", id, kept:!file.kept}); if (detail === current) {closeDetail(); await showDetail(id); if (detail) await catalog.load();}}
        catch (error) {if (detail === current) {uiText(status, () => tr(error.message)); body.append(status);}}
        finally {keep.disabled = false;}
      });
      actions.append(preview, download, keep); body.append(actions);
      if (openAppCreation && file.available !== false) {
        const create = button("创建应用", async () => {
          create.disabled = true;
          try {
            await post({action:"touch", id:file.id}, current.cancel.signal);
            if (detail === current) await openAppCreation({files:[file]});
          } catch (error) {if (detail === current) {uiText(status, () => tr(error.message)); body.append(status);}}
          finally {create.disabled = false;}
        });
        actions.append(create);
      }
      if (file.available === false) {
        preview.disabled = download.disabled = keep.disabled = true;
        body.append(text("p", "lib-error", "资料原件缺失或已损坏"));
      }
      const display = el("div", "lib-preview"); display.hidden = true; body.append(display);
      async function getBytes(show) {
        preview.disabled = download.disabled = true;
        try {
          const blob = await api("/api/uploads/" + encodeURIComponent(id) + "/content", {responseType:"blob", signal:current.cancel.signal});
          if (detail !== current) return;
          if (current.url) URL.revokeObjectURL(current.url);
          if (!show) {
            current.url = URL.createObjectURL(blob); const link = el("a"); link.href = current.url; link.download = file.name;
            document.body.append(link); link.click(); link.remove(); return;
          }
          display.replaceChildren(); display.hidden = false;
          if (file.image) {
            current.url = URL.createObjectURL(blob); const image = el("img"); image.src = current.url; image.alt = file.name; display.append(image);
          } else if (/\.pdf$/i.test(file.name) && await blob.slice(0,5).text() === "%PDF-") {
            if (detail !== current) return;
            current.url = URL.createObjectURL(new Blob([blob], {type:"application/pdf"}));
            const frame = el("iframe"); frame.src = current.url; frame.title = file.name; frame.referrerPolicy = "no-referrer"; display.append(frame);
          } else if (/\.(txt|csv|md|json|log|xml|yaml|yml|ini|c|h|py)$/i.test(file.name)) {
            const pre = el("pre"); pre.textContent = await blob.slice(0,256*1024).text();
            if (detail !== current) return; display.append(pre);
            if (blob.size > 256*1024) display.append(text("p", "lib-muted", "仅预览前 256 KB，完整内容请下载。"));
          } else display.append(text("p", "lib-muted", "此格式请下载后查看。"));
        } catch (error) {if (detail === current && error.name !== "AbortError") {uiText(status, () => tr(error.message)); body.append(status);}}
        finally {if (detail === current) preview.disabled = download.disabled = false;}
      }
      const usage = el("section", "lib-usage"); usage.append(text("h3", "", "使用位置"));
      for (const ref of file.references || []) {
        const task = ref.kind === "task", threadId=task?ref.threadId:ref.owner;
        if(task&&ref.unbound){usage.append(text("p","lib-muted",ref.title||"创建任务"));continue;}
        const conversation = store.threads.find(item => item.id === threadId);
        const link = el("button", "lib-reference"); link.type = "button";
        uiText(link, () => task ? ref.title || tr("创建任务") : conversation?.title || tr(ref.kind === "result" ? "生成文件所在会话" : "历史会话"));
        link.onclick = async () => {closeDetail(); closePicker(); close(); if (threadId) openThread(threadId); else await openTask(ref.owner);};
        usage.append(link);
      }
      const legacyUsageUnknown = !!(file.legacyUsageUnknown || file.legacyProtected);
      if (legacyUsageUnknown) usage.append(text("p", "lib-muted", "历史使用记录不完整，不会自动清理；可确认后手动删除。"));
      else if (!(file.references || []).length) usage.append(text("p", "lib-muted", "尚未被会话或插件任务使用。"));
      body.append(usage);
      const remove = button("删除资料", async () => {
        const description = legacyUsageUnknown ? "文件将永久删除。若历史会话引用过此文件，将无法再次打开或复用原文；已安装插件仍可正常运行。" :
          "文件将永久删除，之后无法查阅或复用原文。已安装插件仍可正常运行。";
        if (!await confirm("删除资料", description, "永久删除", file.name, true) || detail !== current) return;
        remove.disabled = true;
        try {await post({action:"delete", id, confirm:true}); closeDetail(); await catalog.load(); note("资料已删除");}
        catch (error) {if (detail === current) {uiText(status, () => tr(error.message)); body.append(status);}}
        finally {remove.disabled = false;}
      });
      remove.classList.add("lib-danger"); remove.disabled = !!file.protected; remove.hidden = !!picker;
      if (file.protected) {
        const taskActive = (file.references || []).some(ref => ref.kind === "task" && ref.blocking !== false);
        body.append(text("p", "lib-muted", taskActive ? "创建任务尚未结束，暂不能删除。" : "资料被会话引用，暂不能删除。"));
      } else if ((file.references || []).some(ref => ref.kind === "task")) {
        body.append(text("p", "lib-muted", "创建任务已结束，可删除原始资料；已安装插件仍可正常运行。"));
      }
      footer.prepend(remove);
    } catch (error) {if (detail === current) uiText(status, () => tr(error.message));}
  }
  function confirm(title, description, action, summary, destructive = false) {
    return new Promise(resolve => {
      const dialog = el("dialog", "lib-dialog lib-confirm"), label = text("h2", "", title);
      label.id = "library-confirm-title"; dialog.setAttribute("aria-labelledby", label.id);
      const focus = document.activeElement;
      const finish = value => {if (!confirmations.delete(finish)) return; dialog.close(); dialog.remove(); if (focus?.isConnected) focus.focus(); resolve(value);};
      const cancel = button("取消", () => finish(false)), submit = button(action, () => finish(true), true); cancel.autofocus = true;
      if (destructive) submit.classList.add("lib-destructive");
      const actions = el("footer", "lib-dialog-actions"); actions.append(cancel, submit);
      const content = text("p", "lib-dialog-description", description); content.id = "library-confirm-description"; dialog.setAttribute("aria-describedby", content.id);
      dialog.append(dialogHeader(label, () => finish(false)), content);
      if (summary) dialog.append(el("p", "lib-confirm-summary", summary));
      dialog.append(actions); dialog.oncancel = event => {event.preventDefault(); finish(false);};
      confirmations.add(finish); document.body.append(dialog); dialog.showModal();
    });
  }
  async function clean() {
    if (cleaning) return;
    cleaning = true; syncCleanup(); storageFeedback("");
    const auth = epoch, revision = storageRevision;
    try {
      const next = await post({action:"cleanup-preview", refresh:true}); if (auth !== epoch || revision !== storageRevision) return; renderStorage(next);
      const bytes = cleanupBytes(next);
      if (!bytes) {
        if (!cleanupBlocked(next.storage)) storageFeedback("暂无可清理的临时文件");
        return;
      }
      if (!await confirm("清理临时文件", "将清理过期且未被使用的临时资料，以及已结束任务的构建缓存。源码、设备资料和已安装插件会保留。", "确认清理", () => tr("本次可清理") + " · " + size(bytes)) || auth !== epoch || revision !== storageRevision) return;
      const result = await post({action:"cleanup", confirm:true, includeBuild:true});
      if (auth !== epoch) return;
      if (revision === storageRevision) {
        const incomplete = result.workspaces?.complete === false;
        storageFeedback(() => (result.blocked ? tr("资料清理暂停：部分资料索引无法读取。") :
          tr("资料已释放 ") + size(result.releasedBytes)) + " · " +
          tr("构建缓存已释放 ") + size(result.workspaces?.releasedBytes) +
          (incomplete ? " · " + tr("部分构建缓存未能清理") : ""), result.blocked || incomplete);
      }
      await catalog.load(false, true);
    } catch (error) {if (auth === epoch && revision === storageRevision) storageFeedback(() => tr(error.message), true);}
    finally {if (auth === epoch) {cleaning = false; syncCleanup();}}
  }
  uploadInput.onchange = () => {
    const files = [...(uploadInput.files || [])]; uploadInput.value = "";
    if (uploading || !files.length) return;
    if (files.length > 20) {note("每次最多上传 20 个文件", true); return;}
    const previous = uploadBatch;
    uploadBatch = files.map(file => ({file, name:file.name, requestId:uploadRequestId()}));
    uploadFiles(false, previous);
  };
  async function uploadOriginal(entry, send, signal) {
    const {file} = entry;
    const matches = stored => stored?.id === entry.id && stored.size === file.size;
    const metadata = () => api("/api/uploads/" + entry.id, {signal});
    if (entry.completeAttempted) {
      const stored = await metadata().catch(error => {if (error.status !== 404) throw error; return null;});
      if (matches(stored)) return;
    }

    const created = await send("/api/uploads", {name:file.name, size:file.size,
      mime:file.type || "application/octet-stream", requestId:entry.requestId});
    const offset = created.offset ?? 0;
    if (!validFileId(created.id) || !Number.isInteger(offset) || offset < 0 || offset > file.size)
      throw new Error("上传响应无效");
    entry.id = created.id;
    entry.completeAttempted = false;
    for (let at = offset; at < file.size;) {
      const chunk = file.slice(at,at+48*1024), response = await send("/api/uploads/" + entry.id + "/" + at, chunk, true);
      at += chunk.size;
      if (response.offset !== at) throw new Error("上传进度不一致，请重试");
      note(() => tr("正在上传：") + file.name + " · " + Math.round(at/file.size*100) + "%");
    }
    entry.completeAttempted = true;
    const stored = await send("/api/uploads/" + entry.id + "/complete", {}).catch(error => {
      if (signal.aborted) throw error;
      return metadata().catch(() => {throw error;});
    });
    if (!matches(stored)) throw new Error("附件校验失败，请重试");
  }
  async function uploadFiles(retry, previous = []) {
    if (uploading) return;
    const auth = epoch, controller = new AbortController(), batch = uploadBatch;
    uploadController = controller; uploading = uploadButton.disabled = true; syncCleanup();
    retryUploads.hidden = batchResults.hidden = true;
    const send = (path, body, binary = false) => api(path, {method:"POST", signal:controller.signal,
      headers:{"Content-Type":binary ? "application/octet-stream" : "application/json"}, body:binary ? body : JSON.stringify(body)});
    try {
      await Promise.allSettled(previous.filter(entry => entry.id && !entry.completeAttempted)
        .map(entry => send("/api/uploads/" + entry.id + "/delete", {})));
      for (const entry of batch) {
        if (auth !== epoch) return;
        if (entry.saved || entry.invalid || (retry && !entry.error)) continue;
        const {file} = entry;
        if (!file.size || file.size > 10*1024*1024) {
          entry.invalid = true; entry.file = null; entry.error = "每个文件需为 1 字节至 10 MB"; continue;
        }
        try {
          if (!entry.uploaded) {
            await uploadOriginal(entry, send, controller.signal);
            entry.uploaded = true;
          }
          if (auth !== epoch) return;
          await post({action:"keep", id:entry.id, kept:true}, controller.signal);
          entry.saved = true; entry.file = null; entry.error = "";
        } catch (error) {
          if (auth !== epoch || controller.signal.aborted) return;
          entry.error = error.message;
        }
      }
      const completed = batch.filter(entry => entry.saved).length;
      const failed = batch.filter(entry => entry.error);
      note(() => tr("已保存 ") + completed + tr(" 份资料") + (failed.length ?
        " · " + failed.length + tr(" 份未保存") : ""), !!failed.length);
      batchResults.replaceChildren(...(failed.length ? batch.map(entry => el("li", "", () =>
        entry.name + " · " + tr(entry.saved ? "已保存" : entry.error))) : []));
      batchResults.hidden = !failed.length;
      retryUploads.hidden = !failed.some(entry => !entry.invalid);
    } finally {
      if (auth === epoch) {uploading = uploadButton.disabled = false; syncCleanup(); await catalog.load(false,true);}
    }
  }
  store.closeLibrary = close;
  store.resetLibrary = () => {
    epoch++; clearTimeout(refreshTimer);
    for (const cancel of [...confirmations]) cancel(false);
    uploadController?.abort(); uploadBatch = []; uploading = cleaning = uploadButton.disabled = false;
    batchResults.replaceChildren(); retryUploads.hidden = batchResults.hidden = true;
    closePicker(); close(); catalog.reset(); note("");
  };
  store.refreshLibrary = () => {clearTimeout(refreshTimer); if (!page.hidden && !uploading) refreshTimer = setTimeout(() => {if (!page.hidden && !uploading) catalog.load();}, 300);};
  store.renderLibraryLocale = () => {catalog.render(); if (snapshot.storage) renderStorage(snapshot);};
  return {open, pick};
}
