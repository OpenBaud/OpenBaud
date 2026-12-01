/* Gateway app cards in conversations (docs/96 §1): under the reply of the turn in which Codex deployed an app,
 * changed its registration or changed its files. app.js fetches the cards (POST /api/apps turn-cards) and loads
 * this module only when a conversation has some. Each card shows the app's state now, opens the app or its page,
 * and the latest change can be undone (rollback to the version saved before that turn). */
export function init({el, icon, api, store, tr, uiAttr, version, openApp, refresh}) {
  const post = body => api("/api/apps", {method:"POST", headers:{"Content-Type":"application/json", "X-GW-Setup":"1"}, body:JSON.stringify(body), timeoutMs:60000});
  const text = (tag, cls, value) => el(tag, cls, () => tr(value));
  const lockedUndoCards = new WeakSet();
  let styles = null;
  function ensureStyles() {
    if (!styles) {
      const sheet = el("link"); sheet.rel = "stylesheet"; sheet.href = "/app_cards.css?v=" + version;
      styles = new Promise((resolve, reject) => {
        const done = failed => {clearTimeout(timer); sheet.onload = sheet.onerror = null; if (failed) {sheet.remove(); styles = null; reject(new Error(tr("应用卡片加载失败")));} else resolve();};
        const timer = setTimeout(() => done(true), 15000); sheet.onload = () => done(false); sheet.onerror = () => done(true); document.head.append(sheet);
      });
    }
    return styles;
  }
  const titles = {register:"已部署应用", update:"已更新应用", turn:"已修改应用"};
  const fieldLabel = {name:"名称", description:"说明", dir:"应用目录", units:"系统服务", port:"端口", entry:"页面入口", data:"数据子目录", extraFiles:"目录外文件"};
  const stateLabel = {running:"运行中", stopped:"已停止", failed:"启动失败", "no-port":"端口未监听"};
  function button(value, action) {
    const node = el("button", "gac-button"); node.type = "button"; node.append(text("span", "", value)); node.onclick = action; return node;
  }
  function files(c) {
    const parts = [["新增 ", "新增：", c.added, c.addedCount], ["改动 ", "改动：", c.modified, c.modifiedCount], ["删去 ", "删去：", c.removed, c.removedCount]].filter(p => p[3] > 0);
    if (!parts.length) return null;
    const detail = el("details", "gac-files");
    detail.append(el("summary", "", () => parts.map(([label, , , n]) => tr(label) + n).join(" · ")));
    for (const [, label, list, n] of parts) detail.append(el("p", "gac-mono", () => tr(label) + list.join(", ") + (n > list.length ? " …" : "")));
    return detail;
  }
  function card(view, c) {
    const root = el("article", "gac-card"), head = el("div", "gac-head"), body = el("div", "gac-body"), error = el("p", "gac-error");
    error.hidden = true; error.setAttribute("role", "status");
    const undoHint = "撤销会回到这一轮之前的版本；当前状态先另存为新版本，可以在应用页恢复。";
    const note = el("p", "gac-meta"); note.hidden = true;
    root.dataset.turnId = c.turnId;
    head.append(icon("apps"), text("span", "gac-kind", titles[c.kind] || titles.turn));
    if (c.undone) head.append(text("span", "gac-badge", "已撤销"));
    const name = c.deleted ? el("span", "gac-name", c.name) : el("button", "gac-name gac-name-link", c.name);
    if (!c.deleted) {name.type = "button"; uiAttr(name, "title", "打开应用"); name.onclick = () => openApp(c.appId, name);}
    body.append(name);
    if (c.kind === "update" && c.fields?.length) body.append(el("p", "gac-meta", () => tr("改了：") + c.fields.map(f => tr(fieldLabel[f] || f)).join(tr("、"))));
    const changes = c.kind === "turn" ? files(c) : null;
    if (changes) body.append(changes);
    body.append(el("p", "gac-meta", () => c.deleted ? tr("应用已删除") : tr(stateLabel[c.state] || c.state || "未知") + (c.port ? " · " + tr("端口 ") + c.port : "") + (c.isolated ? " · " + tr("隔离运行") : "")));
    if (!c.deleted && c.isolationError) body.append(el("p", "gac-meta", () => tr("没有隔离运行：") + tr(c.isolationError)));
    root.append(head, body);
    if (!c.deleted) {
      const actions = el("div", "gac-actions");
      const open = button("打开应用", () => openApp(c.appId, open));
      actions.append(open);
      if (c.canUndo && !c.undone) {
        const undo = button("撤销这次修改", confirmUndo);
        let confirmed = false, completed = false;
        function showError(e) {error.replaceChildren(el("span", "", () => tr(e.message))); error.hidden = false;}
        function resetUndo() {
          lockedUndoCards.delete(root); confirmed = false; note.hidden = true;
          undo.onclick = confirmUndo; undo.replaceChildren(text("span", "", "撤销这次修改"));
        }
        async function refreshReceipt() {
          undo.disabled = true; error.hidden = true;
          if (!completed) lockedUndoCards.delete(root);
          try {if (await refresh(view) && !completed) resetUndo();}
          catch (e) {showError(e);}
          finally {undo.disabled = false;}
        }
        async function confirmUndo() {
          if (!confirmed) {confirmed = true; undo.replaceChildren(text("span", "", "确认撤销")); note.replaceChildren(text("span", "", undoHint)); note.hidden = false; return;}
          undo.disabled = true; error.hidden = true; lockedUndoCards.add(root);
          try {
            await post({action:"rollback", id:c.appId, seq:c.seq});
            completed = true;
          } catch (e) {
            showError(e);
            if (e.status >= 400 && e.status < 500 && e.status !== 408) {resetUndo(); undo.disabled = false; return;}
          }
          note.replaceChildren(text("span", "", completed ? "已撤销" : "回滚结果待核对，请刷新状态。"));
          undo.replaceChildren(text("span", "", "刷新状态")); undo.onclick = refreshReceipt; undo.disabled = false;
          if (completed) await refreshReceipt();
        }
        actions.append(undo);
      }
      root.append(actions, note);
    }
    root.append(error);
    return root;
  }
  /* Same placement as plugin cards (cards.js): under the last reply row of the card's turn, after that turn's
   * plugin cards. Turns on pages not loaded yet keep their cards back; with the whole history loaded, a card
   * whose turn is not on the page goes to the end. */
  function place(view) {
    if (!view?.node || store.views.get(view.id) !== view) return;
    const ends = new Map();
    for (const row of view.node.querySelectorAll(":scope > .msg-row")) {
      const body = row.firstElementChild; if (!body?.classList.contains("msg-assist")) continue;
      const turn = body.presentation?.turnId || (store.turn?.body === body ? store.turn.id : ""); if (turn) ends.set(turn, row);
    }
    const groups = new Map(), tail = [];
    for (const node of view.appCardNodes || []) {
      const row = ends.get(node.dataset.turnId);
      if (row) {if (!groups.has(row)) groups.set(row, []); groups.get(row).push(node);}
      else if (view.nextCursor) node.remove();
      else tail.push(node);
    }
    const used = new Set();
    for (const [row, list] of groups) {
      const anchor = row.nextElementSibling?.classList.contains("turn-cards") ? row.nextElementSibling : row;
      let host = anchor.nextElementSibling;
      if (!host?.classList.contains("app-turn-cards") || host.classList.contains("app-tail-cards")) {host = el("section", "app-turn-cards"); anchor.after(host);}
      used.add(host); if (list.length !== host.children.length || list.some((n, i) => host.children[i] !== n)) host.replaceChildren(...list);
    }
    if (tail.length) {
      let host = view.node.querySelector(":scope > .app-tail-cards");
      if (!host) host = el("section", "app-turn-cards app-tail-cards");
      if (host !== view.node.lastElementChild) view.node.append(host);
      used.add(host); host.replaceChildren(...tail);
    }
    for (const host of view.node.querySelectorAll(":scope > .app-turn-cards")) if (!used.has(host)) host.remove();
  }
  /* Cards are rebuilt only when their data changed, so a pending "确认撤销" survives unrelated refreshes. */
  async function render(view, cards, revision) {
    if (cards.length) await ensureStyles();
    if (store.views.get(view.id) !== view || revision !== view.appCardsRevision) return false;
    const old = view.appCardMap || new Map(), next = new Map();
    for (const c of cards) {
      const key = c.appId + ":" + c.turnId, sig = JSON.stringify(c), had = old.get(key);
      const locked = had && lockedUndoCards.has(had.node) && had.seq === c.seq && c.canUndo && !c.undone && !c.deleted;
      next.set(key, had && (had.sig === sig || locked) ? had : {sig, seq:c.seq, node:card(view, c)});
    }
    for (const [key, item] of old) if (!next.has(key)) item.node.remove();
    view.appCardMap = next; view.appCardNodes = [...next.values()].map(item => item.node);
    place(view);
    return true;
  }
  return {render, place};
}
