/* The entire production script runs against the production HTML, with only network/browser APIs mocked. */
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const { JSDOM } = require("jsdom");
const root = path.join(__dirname, "..");
const source = fs.readFileSync(path.join(root, "web/app.js"), "utf8");
const setupSource = fs.readFileSync(path.join(root, "web/setup.js"), "utf8");
const lanbridgeSource = fs.readFileSync(path.join(root, "web/lanbridge.js"), "utf8");
const speechSource = fs.readFileSync(path.join(root, "web/speech.js"), "utf8");
const pluginsSource = fs.readFileSync(path.join(root, "web/plugins.js"), "utf8");
const librarySource = fs.readFileSync(path.join(root, "web/library.js"), "utf8");
const historySource = fs.readFileSync(path.join(root, "web/history.js"), "utf8");
const cardsSource = fs.readFileSync(path.join(root, "web/cards.js"), "utf8");
const appsSource = fs.readFileSync(path.join(root, "web/apps.js"), "utf8");
const appCardsSource = fs.readFileSync(path.join(root, "web/app_cards.js"), "utf8");
const englishSource = fs.readFileSync(path.join(root, "web/language.en.js"), "utf8");
const english = JSON.parse(englishSource.slice(englishSource.indexOf("{"), englishSource.lastIndexOf("}") + 1));
const html = fs.readFileSync(path.join(root, "web/index.html"), "utf8");
const build = fs.readFileSync(path.join(root, "src/gw.h"), "utf8")
  .match(/^#define GW_BUILD "([^"]+)"/m)[1];
const version = fs.readFileSync(path.join(root, "src/gw.h"), "utf8")
  .match(/^#define GW_VERSION "([^"]+)"/m)[1];
const approvalKey = id => id.toString(16).padStart(32, "0");
const settle = async () => {
  // History rendering yields through a timer; drain timers as well as microtasks.
  for (let i = 0; i < 6; i++)
    await new Promise((resolve) => setTimeout(resolve, 0));
};
const deferred = () => {
  let resolve, reject;
  const promise = new Promise((a, b) => {
    resolve = a;
    reject = b;
  });
  return { promise, resolve, reject };
};
const response = (data, status = 200) => ({
  ok: status >= 200 && status < 300,
  status,
  json: async () => data,
});
async function harness({
  storageDenied = false,
  auth = false,
  mobile = false,
  state = "ready",
  imageInput = true,
  autoOpen = true,
  browserLanguages = ["zh-CN"],
  languageChoice = null,
  loadEnglish = null,
  gatewayUrl = "http://gateway.test/",
} = {}) {
  const dom = new JSDOM(html, {
    url: gatewayUrl,
    runScripts: "outside-only",
    pretendToBeVisual: true,
  });
  const w = dom.window,
    calls = [],
    streams = [],
    resizeObservers = [];
  const routes = new Map();
  Object.defineProperty(w.navigator, "languages", {value:browserLanguages, configurable:true});
  Object.defineProperty(w.navigator, "language", {value:browserLanguages[0], configurable:true});
  if (languageChoice) w.localStorage.setItem("gw-language", languageChoice);
  let languageLoads = 0;
  w.__loadEnglish = () => { languageLoads++; return loadEnglish ? loadEnglish() : Promise.resolve({default:english}); };
  w.matchMedia = (query) => ({
    matches: query.includes("max-width")
      ? mobile
      : query.includes("min-width") && !mobile,
    addEventListener() {},
    removeEventListener() {},
  });
  w.TextEncoder = TextEncoder;
  w.ResizeObserver = class {
    constructor(callback) { this.callback = callback; this.targets = new Set(); resizeObservers.push(this); }
    observe(target) { this.targets.add(target); }
    disconnect() { this.targets.clear(); }
  };
  w.URL.createObjectURL = () => "blob:fixture-" + Math.random();
  w.URL.revokeObjectURL = () => {};
  w.HTMLDialogElement.prototype.showModal = function () {
    this.open = true;
  };
  w.HTMLDialogElement.prototype.close = function () {
    this.open = false;
  };
  if (storageDenied)
    for (const name of ["localStorage", "sessionStorage"])
      Object.defineProperty(w, name, {
        get() {
          throw new Error("denied");
        },
      });
  w.fetch = async (url, opts = {}) => {
    const key = (opts.method || "GET") + " " + url;
    calls.push({ key, opts });
    if (routes.has(key)) return routes.get(key)(opts);
    if (key === "POST /api/events/ticket") {
      assert.equal(opts.headers["X-GW-Token"], "test-token");
      assert.equal(opts.headers["X-GW-Setup"], "1");
      return response({ticket: (calls.length + 100).toString(16).padStart(32, "0")});
    }
    if (url === "/api/status")
      return auth && opts.headers?.["X-GW-Token"] !== "test-token"
        ? response({ error: "unauthorized" }, 401)
        : response({
            auth,
            version,
            build,
            sampledAt: Math.floor(Date.now()/1000),
            uploads: {maxFileBytes: 10*1024*1024, maxTotalBytes:20*1024*1024, maxFiles:5, chunkBytes:48*1024, imageInput},
            conn: { state },
            modem: {available:true,sim:"READY",registration:"REGISTERED",operator:"TEST",csq:-75},
            net: {host:"fixture-gateway",uptime:3600,load1:0.3,
              mem:{totalKb:524288,availKb:262144},storage:{totalBytes:2147483648,availBytes:1073741824},
              wan:{managed:true,internetOnline:true,hasDefaultRoute:true,activeInterface:"eth0",error:false},
              ifs: [{ name: "eth0", state:"up", ip: "192.0.2.7" }] },
            led:{hwManaged:true,mode:"gpio"},
          });
    if (url === "/api/threads")
      return response(
        opts.method === "POST"
          ? { thread: { id: "new-thread" } }
          : {
              threads: [
                { id: "a", title: "会话 A" },
                { id: "b", title: "会话 B" },
              ],
            },
      );
    if (url.endsWith("/items"))
      return response({
        items: [
          {
            type: "user_message",
            input: [{ text: "question " + url.split("/")[3] }],
          },
          { type: "agent_message", text: "saved answer" },
        ],
      });
    return response({});
  };
  w.EventSource = class {
    constructor(url) {
      this.url = url;
      this.handlers = {};
      streams.push(this);
    }
    addEventListener(name, fn) {
      this.handlers[name] = fn;
    }
    close() {
      this.closed = true;
    }
    emit(name, data) {
      this.handlers[name]?.({ data: JSON.stringify(data) });
    }
  };
  w.eval(fs.readFileSync(path.join(root, "web/markdown-it.min.js"), "utf8"));
  w.eval(lanbridgeSource.replace("export function init(context)", "window.__lanbridgeInit = function(context)"));
  w.eval(setupSource.replace("export function init(context)", "window.__setupInit = function(context)")
    .replace(/import\("\/lanbridge\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__lanbridgeInit})"));
  w.eval(speechSource.replace("export function init(", "window.__speechInit = function("));
  w.eval(pluginsSource.replace("export function init(", "window.__pluginsInit = function("));
  w.eval(librarySource.replace("export function init(", "window.__libraryInit = function("));
  w.eval(historySource.replace("export function init(", "window.__historyInit = function("));
  w.eval(cardsSource.replace("export function init(", "window.__cardsInit = function("));
  w.eval(appsSource.replace("export function init(", "window.__appsInit = function("));
  w.eval(appCardsSource.replace("export function init(", "window.__appCardsInit = function("));
  w.eval(
    source.replace(/import\("\/setup\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__setupInit})")
      .replace(/import\("\/speech\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__speechInit})")
      .replace(/import\("\/plugins\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__pluginsInit})")
      .replace(/import\("\/library\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__libraryInit})")
      .replace(/import\("\/history\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__historyInit})")
      .replace(/import\("\/cards\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__cardsInit})")
      .replace(/import\("\/apps\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__appsInit})")
      .replace(/import\("\/app_cards\.js\?v=[^"]+"\)/, "Promise.resolve({init:window.__appCardsInit})")
      .replace(/import\("\/language\.en\.js\?v=[^"]+"\)/, "window.__loadEnglish()") +
      "\nwindow.test = {store, elms, selectThread, loadHistory, getView, doSend, doStop, md, textBlocks, historyRow, applyTelemetry, refreshTelemetry, connectSse, approvalCard, answerApproval, finishApproval, setPanel, syncInput, addFiles, currentFiles, renderAttachments, renderThreads, scrollBottom, diagnosticSnapshot, refreshThreads, openThreadOptions, queueSearch, syncSettings, setLanguage, language};",
  );
  await settle();
  const es = streams.at(-1);
  if (autoOpen) es?.onopen();
  const $ = (selector) => w.document.querySelector(selector);
  return {
    w,
    $,
    t: w.test,
    calls,
    routes,
    streams,
    resize: (entries) => {
      for (const observer of resizeObservers) {
        const observed = entries.filter(entry => observer.targets.has(entry.target));
        if (observed.length) observer.callback(observed);
      }
    },
    get languageLoads() { return languageLoads; },
    emit: (name, data) => streams.at(-1).emit(name, data),
    close: () => w.close(),
  };
}
const tests = [];
const test = (name, run) => tests.push([name, run]);
test("floating composer survives history navigation and logout without losing its controls", async () => {
  const h = await harness();
  try {
    const composer = h.$("#composer-wrap"), input = h.$("#input"), send = h.$("#btn-send");
    assert.equal(h.$("#conv").contains(composer), true, "wheel scrolling belongs to the native conversation container");
    for (const id of ["a", "b", null]) {
      h.t.selectThread(id); await settle();
      assert.equal(h.$("#composer-wrap"), composer);
      assert.equal(h.$("#input"), input);
      assert.equal(h.$("#btn-send"), send);
      assert.equal(h.$("#thread-content").contains(composer), false);
    }
    h.$("#btn-clear-token").click(); await settle();
    assert.equal(h.$("#input"), input);
    assert.equal(h.$("#thread-content").childElementCount, 0);
    assert.equal(h.$("#token-gate").open, true);
  } finally { h.close(); }
});
test("footer resizing follows the live bottom but preserves reading position and hidden-page insets", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle();
    h.w.cancelAnimationFrame(h.t.store.scrollFrame); h.t.store.scrollFrame = null;
    let height = 900, top = 600, frame;
    const conv = h.$("#conv"), footer = h.$("#composer-wrap"), main = h.$("#main");
    Object.defineProperties(conv, {
      scrollHeight: {get: () => height}, clientHeight: {get: () => 300},
      scrollTop: {get: () => top, set: value => { top = Math.min(value, height - 300); }},
    });
    h.w.requestAnimationFrame = callback => { frame = callback; return 1; };
    const resizeFooter = size => h.resize([{target:footer,borderBoxSize:[{blockSize:size,inlineSize:816}]}]);
    h.t.store.follow = true; h.t.store.lastScrollTop = top;
    height = 1060; resizeFooter(258); frame();
    assert.equal(top, 760, "growing input or notices must leave the newest message above the footer");
    assert.equal(main.style.getPropertyValue("--composer-height"), "258px");
    top = 200; conv.dispatchEvent(new h.w.Event("scroll"));
    height = 1140; resizeFooter(338); frame();
    assert.equal(top, 200, "resizing while reading history must not jump to the bottom");
    main.classList.add("plugins-open"); resizeFooter(0);
    assert.equal(main.style.getPropertyValue("--composer-height"), "338px", "hidden plugin navigation must not erase the conversation inset");
    main.classList.remove("plugins-open"); resizeFooter(338); frame();
    assert.equal(top, 200);
  } finally { h.close(); }
});
test("delayed layout keeps following while upward scrolling cancels a queued follow", async () => {
  const h = await harness();
  try {
    let height = 600, top = 100, frame;
    const conv = h.$("#conv");
    Object.defineProperties(conv, {
      scrollHeight: {get: () => height},
      clientHeight: {get: () => 100},
      scrollTop: {get: () => top, set: value => { top = Math.min(value, height - 100); }},
    });
    h.w.requestAnimationFrame = callback => { frame = callback; return 1; };
    h.t.store.lastScrollTop = top;
    h.t.scrollBottom(true);
    conv.dispatchEvent(new h.w.Event("scroll"));
    frame();
    assert.equal(top, 500, "content growth cannot cancel following before its frame");
    height = 800;
    h.t.scrollBottom();
    conv.scrollTop = 400;
    conv.dispatchEvent(new h.w.Event("scroll"));
    frame();
    assert.equal(top, 400, "reading older content must win over a queued frame");
    assert.equal(h.t.store.follow, false);
    h.t.scrollBottom(true);
    frame();
    assert.equal(top, 700);
  } finally {
    h.close();
  }
});
test("boot, safe denied storage, actual disabled empty send and SIM errors", async () => {
  const h = await harness({ storageDenied: true });
  try {
    assert.equal(h.t.store.curThreadId, null);
    assert.equal(h.$("#btn-send").disabled, true);
    h.t.applyTelemetry({
      modem: { available: true, sim: "ERROR", csq: -75 },
      net: { ifs: [null, { name: "eth0", ip: "192.0.2.8" }] },
    });
    assert.match(h.$("#chip-4g").textContent, /SIM ERROR/);
    assert.equal(h.$("#chip-ip").textContent, "eth0 192.0.2.8");
    assert.equal(h.$("#token-gate").open, false);
  } finally {
    h.close();
  }
});
test("Markdown cannot create attributes, raw HTML or executable URL; code stays literal", async () => {
  const h = await harness();
  try {
    const content =
      '[click](https://example.com/"onmouseover="alert(1))\n<script>alert(1)</script>\n[x](javascript:alert(1))\n`**literal** [link](https://example.com)`\n\n```html\n<img src=x onerror=alert(1)>\n```';
    const container = h.w.document.createElement("div");
    container.innerHTML = h.t.md(content);
    assert.equal(
      container.querySelectorAll("script,img,[onmouseover],[onerror]").length,
      0,
    );
    for (const a of container.querySelectorAll("a")) {
      assert.match(a.getAttribute("href"), /^https?:\/\//);
      assert.equal(a.getAttribute("rel"), "noopener noreferrer");
    }
    assert.equal(
      container.querySelector("code").textContent,
      "**literal** [link](https://example.com)",
    );
    assert.match(container.querySelector("pre code").textContent, /<img/);
    container.innerHTML = h.t.md(
      "3. three\n4. four\n\n| Name | Value |\n| --- | ---: |\n| a | 1 |\n\n```c\nunterminated",
    );
    assert.equal(container.querySelector("ol").start, 3);
    assert.equal(container.querySelectorAll("li").length, 2);
    assert.equal(container.querySelectorAll("td").length, 2);
    assert.equal(
      container.querySelector("pre code").textContent,
      "unterminated",
    );
  } finally {
    h.close();
  }
});
test("late history responses stay in their own views; userMessage and agentMessage histories render", async () => {
  const h = await harness(),
    pending = deferred();
  try {
    h.routes.set("GET /api/threads/a/items", () => pending.promise);
    h.t.selectThread("a");
    h.t.selectThread("b");
    await settle();
    assert.match(h.$("#conv").textContent, /question b/);
    pending.resolve(
      response({
        items: [
          { type: "userMessage", content: [{ text: "late A" }] },
          { type: "agentMessage", text: "answer A" },
        ],
      }),
    );
    await settle();
    assert.doesNotMatch(h.$("#conv").textContent, /late A/);
    h.t.selectThread("a");
    assert.match(h.$("#conv").textContent, /late Aanswer A/);
  } finally {
    h.close();
  }
});
test("navigation during thread creation cannot redirect send; double-submit creates only one thread", async () => {
  const h = await harness(),
    pending = deferred();
  try {
    h.routes.set("POST /api/threads", () => pending.promise);
    h.$("#input").value = "new question";
    const send = h.t.doSend();
    h.t.doSend();
    assert.equal(h.$("#input").disabled, true);
    h.t.selectThread("b");
    await settle();
    pending.resolve(response({ thread: { id: "new-thread" } }));
    await send;
    assert.equal(h.t.store.curThreadId, "b");
    assert.doesNotMatch(h.$("#conv").textContent, /new question/);
    assert.equal(
      h.calls.filter((c) => c.key === "POST /api/threads").length,
      1,
    );
    assert(h.calls.some((c) => c.key === "POST /api/threads/new-thread/turns"));
    h.t.selectThread("new-thread");
    assert.match(h.$("#conv").textContent, /new question/);
  } finally {
    h.close();
  }
});
test("stream stays attached to originating thread; stop targets running thread after navigation", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.t.store.outgoingThreadId = "a";
    h.emit("turn_started", { threadId: "a", turnId: "run1" });
    h.emit("text_delta", {
      threadId: "a",
      turnId: "run1",
      itemId: "m",
      delta: "first ",
    });
    h.t.selectThread("b");
    await settle();
    h.emit("text_delta", {
      threadId: "b",
      turnId: "other",
      itemId: "wrong",
      delta: "WRONG",
    });
    h.emit("text_delta", {
      threadId: "a",
      turnId: "run1",
      itemId: "m",
      delta: "second",
    });
    assert.doesNotMatch(h.$("#conv").textContent, /first|second|WRONG/);
    await h.t.doStop();
    assert(h.calls.some((c) => c.key === "POST /api/threads/a/interrupt"));
    h.emit("conn_state", { state: "ready", threadId: "a" });
    h.emit("turn_completed", { threadId: "a", status: "interrupted" });
    assert.equal(h.$("#input").disabled, false);
    h.t.selectThread("a");
    assert.match(h.$("#conv").textContent, /first second/);
    assert.match(h.$("#conv").textContent, /回合已停止/);
    assert.equal(h.$("#conv").querySelectorAll(".stream-raw").length, 0);
  } finally {
    h.close();
  }
});
test("HTTP acknowledgement before SSE keeps the turn locked without starting a duplicate", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.$("#input").value = "ack before event";
    await h.t.doSend();
    assert.equal(h.$("#input").disabled, true);
    assert.equal(h.t.store.turn.threadId, "a");
    const rows = h.$("#conv").querySelectorAll(".msg-assist").length;
    h.emit("turn_started", { threadId: "a", turnId: "t" });
    assert.equal(h.$("#conv").querySelectorAll(".msg-assist").length, rows);
    h.emit("turn_completed", { threadId: "a", status: "completed" });
    assert.equal(h.$("#input").disabled, false);
  } finally {
    h.close();
  }
});
test("user/unknown SSE items cannot break completion or leave input locked", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.t.store.outgoingThreadId = "a";
    h.emit("turn_started", { threadId: "a", turnId: "live" });
    for (const type of [
      "userMessage",
      "user_message",
      "fileChange",
      "futureUnknownItem",
    ]) {
      h.emit("item_started", { threadId: "a", itemId: type, type });
      h.emit("item_completed", {
        threadId: "a",
        item: { id: type, type, content: [{ text: "ignore duplicate" }] },
      });
    }
    h.emit("item_completed", {
      threadId: "a",
      item: { id: "r", type: "reasoning", text: "complete reasoning" },
    });
    h.emit("text_delta", { threadId: "a", itemId: "m", delta: "LIVE_OK" });
    h.emit("item_completed", {
      threadId: "a",
      item: { id: "m", type: "agentMessage", text: "LIVE_OK" },
    });
    h.emit("turn_completed", { threadId: "a", status: "completed" });
    assert.equal(h.$("#input").disabled, false);
    assert.equal(h.$("#conv").querySelectorAll(".stream-raw").length, 0);
    assert.match(h.$("#conv").textContent, /LIVE_OK/);
    assert.match(h.$("#conv").textContent, /complete reasoning/);
    assert.doesNotMatch(h.$("#conv").textContent, /ignore duplicate/);
  } finally {
    h.close();
  }
});
test("oversized command output keeps earlier text and a single localized notice", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle();
    const ids = {threadId:"a", turnId:"t"};
    h.emit("turn_started", ids);
    h.emit("cmd_delta", {...ids, itemId:"read", delta:"first line"});
    h.emit("cmd_output_omitted", {...ids, itemId:"read"});
    h.emit("item_completed", {...ids, item:{id:"read", type:"commandExecution", status:"completed", outputTruncated:true}});
    assert.match(h.$(".c-out").textContent, /first line.*工具输出过大/s);
    assert.equal(h.$(".c-out").querySelectorAll(".cmd-output-notice").length, 1);
    h.emit("turn_completed", {...ids,status:"completed"});
    assert.equal(h.t.store.turn, null);
    await settle();
  } finally { h.close(); }
});

test("interleaved command items retain correct outputs; completed-only messages render", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.emit("turn_started", { threadId: "a", turnId: "run1" });
    for (const id of ["c1", "c2"])
      h.emit("item_started", {
        threadId: "a",
        itemId: id,
        type: "commandExecution",
        command: id,
      });
    h.emit("cmd_delta", { threadId: "a", itemId: "c1", delta: "out1" });
    h.emit("cmd_delta", { threadId: "a", itemId: "c2", delta: "out2" });
    h.emit("item_completed", {
      threadId: "a",
      item: { id: "final", type: "agentMessage", text: "## Result\npassed" },
    });
    const out = [...h.$("#conv").querySelectorAll(".c-out")].map(
      (n) => n.textContent,
    );
    assert.deepEqual(out, ["out1", "out2"]);
    assert.equal(h.$("#conv h2").textContent, "Result");
    const group = h.$(".activity-group");
    assert.equal(group.open, false);
    assert.equal(group.querySelector(".activity-count").textContent, "2 项");
    group.open = true;
    h.emit("cmd_delta", { threadId: "a", itemId: "c1", delta: " appended" });
    assert.equal(group.querySelector(".c-out").textContent, "out1 appended");
    assert.equal(group.open, true);
    h.emit("item_started", { threadId: "a", itemId: "r2", type: "reasoning" });
    assert.equal(h.$("#conv").querySelectorAll(".activity-group").length, 1);
    h.emit("approval_request", { threadId: "a", id: 99, approvalKey: approvalKey(99), kind: "fixture", ttlSec: 60 });
    assert.equal(h.$(".appr-card").closest(".activity-group"), null);
    assert.equal(h.$(".inline-status").closest(".activity-group"), null);
  } finally {
    h.close();
  }
});
test("approval strings are inert; HTTP failure retains retry; success closes; timeout releases timer", async () => {
  const h = await harness();
  try {
    const card = h.t.approvalCard({
      id: 1,
      approvalKey: approvalKey(1),
      kind: "<img src=x onerror=alert(1)>",
      threadId: "a",
      ttlSec: 60,
    });
    h.$("#conv").append(card);
    assert.equal(card.querySelector("img"), null);
    assert.match(card.querySelector(".a-timer").textContent, /60/);
    h.routes.set("POST /api/approvals/1", () =>
      response({ error: "busy" }, 503),
    );
    await h.t.answerApproval(approvalKey(1), "accept");
    assert.equal(card.classList.contains("done"), false);
    assert.match(card.textContent, /审批提交失败/);
    assert.equal(card.querySelector("button").disabled, false);
    h.routes.set("POST /api/approvals/1", (opts) => {
      assert.deepEqual(JSON.parse(opts.body), {decision:"accept", approvalKey:approvalKey(1)});
      return response({});
    });
    await h.t.answerApproval(approvalKey(1), "accept");
    assert.equal(card.classList.contains("done"), false);
    assert.match(card.textContent, /等待服务端确认/);
    h.emit("approval_closed", { id: 1, approvalKey: approvalKey(1), by: "web", decision: "accept" });
    assert.equal(card.classList.contains("done"), true);
    assert.match(card.textContent, /已通过/);
    assert.equal(h.t.store.approvals.size, 0);
    const expired = h.t.approvalCard({ id: 2, approvalKey: approvalKey(2), ttlSec: 0 });
    assert.match(expired.textContent, /超时自动拒绝/);
    assert.equal(h.t.store.approvals.size, 0);
  } finally {
    h.close();
  }
});
test("failed history continuation keeps its original thread and draft; UTF-8 limit and IME do not submit", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.routes.set("POST /api/threads/a/turns", () =>
      response({ error: "thread not found: a" }, 502),
    );
    h.$("#input").value = "must preserve";
    await h.t.doSend();
    assert.equal(h.t.store.curThreadId, "a");
    assert.ok(h.$('[data-thread-id="a"]'));
    assert.match(h.t.store.notices.get("a").message, /当前会话/);
    assert.equal(h.$("#input").value, "must preserve");
    assert.equal(h.$("#input").disabled, false);
    const count = h.calls.length;
    h.$("#input").value = "中".repeat(5334);
    await h.t.doSend();
    assert.equal(h.calls.length, count);
    h.$("#input").value = "拼音";
    h.$("#input").dispatchEvent(
      new h.w.KeyboardEvent("keydown", {
        key: "Enter",
        isComposing: true,
        bubbles: true,
      }),
    );
    assert.equal(h.calls.length, count);
  } finally {
    h.close();
  }
});
test("resume failure preserves attachments and history across navigation; retry sends once to the same thread", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle();
    const pending = deferred();
    h.routes.set("POST /api/threads/a/turns", () => pending.promise);
    h.t.store.files.set("a", [{id:"fixture-file", name:"draft.txt", size:5, state:"ready", type:"text/plain"}]);
    h.t.renderAttachments(); h.$("#input").value = "continue history";
    const sending = h.t.doSend(); await settle();
    h.t.selectThread("b"); await settle();
    h.$("#input").value = "draft B"; h.$("#input").dispatchEvent(new h.w.Event("input"));
    h.emit("turn_error", {threadId:"a", message:"thread not found: a"});
    pending.resolve(response({error:"thread not found: a"}, 502)); await sending;
    assert.equal(h.t.store.curThreadId, "b"); assert.equal(h.$("#input").value, "draft B");
    assert.equal(h.t.store.draft.get("a"), "continue history");
    assert.equal(h.t.store.files.get("a")[0].id, "fixture-file");
    assert.ok(h.$('[data-thread-id="a"]'));
    h.t.selectThread("a"); await settle();
    assert.equal(h.$("#input").value, "continue history");
    assert.equal(h.$(".attachment-name").textContent, "draft.txt");
    assert.match(h.t.getView("a").node.textContent, /saved answer/);
    h.routes.set("POST /api/threads/a/turns", () => response({turn:{id:"continued"}}));
    await h.t.doSend();
    assert.equal(h.t.store.turn.threadId, "a");
    assert.equal(h.calls.filter(c => c.key === "POST /api/threads/a/turns").length, 2);
    assert.equal(h.calls.filter(c => c.key === "POST /api/threads").length, 0);
    assert.equal(h.t.store.files.has("a"), false);
  } finally { h.close(); }
});
test("manual card cleanup loads only on demand, preserves threads and requires confirmation", async () => {
  const h=await harness({mobile:true});
  try {
    const first={id:"one",threadId:"a",revision:2,stateVersion:3,receipts:1,title:"<b>Meter</b>",createdAt:1700000000,busy:false};
    const busy={...first,id:"two",threadId:"b",title:"Pump",busy:true};
    let calls=[], allow=false, fail=true;
    h.routes.set("POST /api/plugins",opts=>{
      const body=JSON.parse(opts.body); calls.push(body);
      assert.equal(opts.headers["X-GW-Setup"],"1");
      if(body.action==="card.manage")return response({cards:[first,busy],limit:64});
      assert.deepEqual(body,{action:"card.remove",confirm:true,cards:[{id:"one",threadId:"a",revision:2,stateVersion:3,receipts:1}]});
      return fail ? response({error:"卡片已变化，请刷新列表后重新选择"},409) : response({cards:[busy],limit:64});
    });
    h.$("#btn-settings").click();await settle();
    h.$("#tab-device").click();await settle();
    assert.equal(calls.length,0);
    h.$("#conversation-card-settings").open=true;await settle();
    assert.equal(calls.length,1);
    assert.match(h.$("#card-usage").textContent,/2 \/ 64/);
    const panel=h.$("#card-inventory"), remove=h.$("#card-remove");
    assert.equal(panel.querySelector("b"),null); assert.match(panel.textContent,/<b>Meter<\/b>/);
    assert.ok(remove.disabled && panel.querySelectorAll("input")[1].disabled);
    h.w.confirm=msg=>{assert.match(msg,/永久删除.*\(1\)/);return allow;};
    panel.querySelector("input").click();assert.equal(remove.disabled,false);
    remove.click();await settle();assert.equal(calls.length,1);
    allow=true;remove.click();await settle();
    assert.equal(calls.length,2);assert.equal(panel.children.length,2);
    assert.match(h.$("#card-cleanup-status").textContent,/卡片已变化/);
    fail=false;remove.click();await settle();
    assert.equal(calls.length,3);assert.equal(panel.children.length,1);
    assert.ok(remove.disabled && panel.textContent.includes("Pump"));
    assert.match(h.$("#card-usage").textContent,/1 \/ 64/);
    h.$("#conversation-card-settings").open=false;await settle();
    assert.equal(panel.children.length,0);
    assert.equal(h.calls.some(c=>c.key.includes("/delete")),false);
  } finally {h.close();}
});
test("hardware checks read the board on demand, without a catalog or a write", async () => {
  const h = await harness({mobile:true});
  try {
    const route = "GET /api/settings/hardware";
    const first = {
      sampledAtMs:1700000000000, serialMappingStatus:"ready",
      serial:[{name:"COM1",state:"busy"},{name:"COM2",state:"detected"},{name:"COM3",state:"missing"}],
      digital:[{name:"DI1",direction:"input",level:false},{name:"DI2",direction:"input",level:null},
        {name:"DO1",direction:"output",level:true},{name:"DO2",direction:"output",level:false}],
    };
    h.routes.set(route, () => response(first));
    h.$("#btn-settings").click(); await settle();
    assert.equal(h.calls.filter(c => c.key === route).length,0);
    const start = h.calls.length;
    h.$("#tab-hardware").click(); await settle();
    assert.equal(h.$("#panel-hardware").hidden,false);
    assert.equal(h.$("#hardware-results").hidden,false);
    assert.match(h.$("#hardware-serial").textContent,/COM1使用中.*COM2已识别.*COM3未检测到/);
    assert.match(h.$("#hardware-di").textContent,/DI1低电平（0）DI2无法读取/);
    assert.match(h.$("#hardware-do").textContent,/DO1高电平（1）点检DO2低电平（0）点检/);
    assert.equal(h.$("#hardware-results").querySelectorAll(".setting-row").length,7);
    assert.equal(h.$("#hardware-di").querySelector("button"),null);
    assert.equal(h.$("#hardware-do").querySelectorAll("button").length,2);
    const ports = [...h.$("#hardware-serial").querySelectorAll("button")];
    assert.deepEqual(ports.map(p=>p.disabled),[true,false,true]);
    const pending = deferred(), check = h.$("#btn-hardware-check");
    h.routes.set(route, () => pending.promise);
    check.click(); check.click(); await settle();
    assert(check.disabled);
    assert.deepEqual(h.calls.slice(start).map(c => c.key),[route,route]);
    pending.resolve(response({...first, sampledAtMs:first.sampledAtMs+5000,
      digital:first.digital.map(d => d.name==="DI1" ? {...d,level:true} : d)}));
    await settle();
    assert(!check.disabled);
    assert.match(h.$("#hardware-di").textContent,/DI1高电平/);
    await h.t.setLanguage("en");
    assert.match(h.$("#hardware-status").textContent,/Last read/);
    assert.match(h.$("#hardware-serial").textContent,/In use.*Detected.*Not detected/);
    assert.match(h.$("#hardware-di").textContent,/High.*Unreadable/);
    h.routes.set(route, () => response({},503));
    check.click(); await settle();
    assert(h.$("#hardware-results").hidden);
    assert.match(h.$("#hardware-status").textContent,/Could not read/);
    h.routes.set(route, () => response({...first,serial:[],digital:[],serialMappingStatus:"invalid"}));
    check.click(); await settle();
    assert.equal(h.$("#hardware-results").hidden,false);
    assert.match(h.$("#hardware-serial-note").textContent,/Invalid serial/);
    assert(h.$("#hardware-digital").hidden);
    assert.equal(h.$("#hardware-digital-note").hidden,false);
    assert.equal(h.$("#hardware-do").textContent,"");
  } finally { h.close(); }
});
test("DO check confirms a single two-second pulse and only claims restoration on matching readback", async () => {
  const h = await harness();
  try {
    const route = "POST /api/settings/hardware/do", refresh = h.$("#btn-hardware-check");
    const sent = () => h.calls.filter(c => c.key === route);
    const buttons = () => h.$("#hardware-do").querySelectorAll("button");
    const text = () => h.$("#hardware-do").querySelector("p").textContent;
    const digital = [{name:"DO1",direction:"output",level:false},{name:"DO2",direction:"output",level:null}];
    h.routes.set("GET /api/settings/hardware", () => response({sampledAtMs:1700000000000,
      serial:[{name:"COM2",state:"detected"}],digital}));
    h.$("#btn-settings").click(); h.$("#tab-hardware").click(); await settle();
    const [low, unavailable] = buttons(), serial = h.$("#hardware-serial button");
    let confirmed = false;
    h.w.confirm = message => {
      assert.match(message,/DO1.*低电平（0）.*高电平（1）\n.*2 秒.*恢复.*隔离/);
      return confirmed;
    };
    assert(unavailable.disabled && !low.disabled);
    low.click(); unavailable.click(); await settle();
    assert.equal(sent().length,0);
    confirmed = true;
    const pending = deferred();
    h.routes.set(route, () => pending.promise);
    low.click(); low.click(); serial.click(); refresh.click(); await settle();
    assert(low.disabled && serial.disabled && refresh.disabled);
    assert.match(text(),/正在点检.*2 秒/);
    assert.equal(sent().length,1);
    assert.deepEqual(JSON.parse(sent()[0].opts.body),{port:"DO1",expected:false});
    assert.equal(sent()[0].opts.headers["X-GW-Setup"],"1");
    pending.resolve(response({port:"DO1",status:"ok",level:false,sampledAtMs:1700000002000}));
    await settle();
    assert.match(text(),/低电平.*回读通过，已恢复/);
    assert(!low.disabled && !serial.disabled && !refresh.disabled && unavailable.disabled);
    for (const [status, level, pattern] of [["changed",null,/电平已变化/],["restore_failed",null,/立即检查/],
        ["ok",true,/结果未知/],["test_failed",false,/点检失败，已恢复/],["network",null,/立即检查/]]) {
      refresh.click(); await settle();
      h.routes.set(route, () => {
        if (status==="network") throw new Error("offline");
        return response({port:"DO1",status,level},status==="changed" ? 409 : 200);
      });
      buttons()[0].click(); await settle();
      assert.match(text(),pattern);
      assert.equal(buttons()[0].disabled,status!=="test_failed");
    }
    assert.equal(sent().length,6);
    digital[0]={...digital[0],checking:true,level:null};
    refresh.click(); await settle();
    assert(buttons()[0].disabled);
    assert.match(text(),/正在点检，请稍后刷新/);
    await h.t.setLanguage("en");
    assert.match(text(),/Test in progress/);
    assert.equal(sent().length,6);
  } finally { h.close(); }
});
test("a rejected check leaves both port types retryable, unknown serial ownership blocks transmission", async () => {
  const h = await harness();
  try {
    const serial="POST /api/settings/hardware/serial", output="POST /api/settings/hardware/do";
    const requests=()=>h.calls.filter(c=>[serial, output].includes(c.key));
    h.routes.set("GET /api/settings/hardware",()=>response({sampledAtMs:1700000000000,
      serial:[{name:"COM1",state:"detected"},{name:"COM2",state:"owner_unknown"}],
      digital:[{name:"DO1",direction:"output",level:false}]}));
    h.$("#btn-settings").click(); h.$("#tab-hardware").click(); await settle();
    const [com,blocked,do1]=h.$("#hardware-results").querySelectorAll("button");
    const text=button=>button.closest(".setting-row").querySelector("p").textContent;
    h.w.confirm=()=>true;
    assert(blocked.disabled);
    assert.match(text(blocked),/无法确认串口占用/);
    for (const [path,button,port] of [[output,do1,"DO1"],[serial,com,"COM1"]]) {
      h.routes.set(path,()=>response({status:"checking"},409));
      button.click(); await settle();
      assert.match(text(button),/已有接口正在点检/);
      assert(!button.disabled && blocked.disabled);
      h.routes.set(path,()=>response({port,status:"ok",value:42,level:false}));
      button.click(); await settle();
      assert.match(text(button),/通过/);
    }
    assert.equal(requests().length,4);
    h.routes.set(serial,()=>response({port:"COM1",status:"owner_unknown"}));
    com.click(); await settle();
    assert.match(text(com),/无法确认串口占用.*未发送/);
    assert(com.disabled && blocked.disabled && !do1.disabled);
    com.click(); blocked.click(); await settle();
    await h.t.setLanguage("en");
    assert.match(text(com),/Port usage unknown.*Nothing sent/);
    assert.equal(requests().length,5);
  } finally { h.close(); }
});
test("DO restoration warnings survive failed refreshes without exposing stale controls", async () => {
  const h = await harness();
  try {
    const get="GET /api/settings/hardware", post="POST /api/settings/hardware/do";
    const output=(name,level)=>({name,direction:"output",level});
    const snapshot=digital=>response({sampledAtMs:1700000000000,serial:[],digital});
    const refresh=async()=>{ h.$("#btn-hardware-check").click(); await settle(); };
    const message=()=>h.$("#hardware-status").textContent;
    h.routes.set(get,()=>snapshot([output("DO1",false),output("DO2",true)]));
    h.$("#btn-settings").click(); h.$("#tab-hardware").click(); await settle();
    h.w.confirm=()=>true;
    h.routes.set(post,()=>response({port:"DO1",status:"restore_failed"}));
    h.$("#hardware-do button").click(); await settle();
    assert.match(h.$("#hardware-do [role=alert]").textContent,/立即检查/);
    h.routes.set(get,()=>{throw new Error("offline");});
    await refresh();
    assert(h.$("#hardware-results").hidden);
    assert.match(message(),/读取失败.*DO1.*无法确认已恢复/);
    assert.doesNotMatch(message(),/DO2/);
    h.routes.set(get,()=>snapshot([]));
    await refresh();
    assert.match(message(),/DO1.*无法确认已恢复/);
    const first={...output("DO1",null),restoreFailed:true,original:false};
    const second={...output("DO2",false),restoreFailed:true,original:true};
    h.routes.set(get,()=>snapshot([first,second]));
    await refresh();
    assert.equal(h.$("#hardware-do").querySelectorAll("[role=alert]").length,2);
    h.routes.set(get,()=>response({},503));
    await refresh();
    assert.match(message(),/DO1.*DO2.*无法确认已恢复/);
    await h.t.setLanguage("en");
    assert.match(message(),/DO1.*DO2.*Restoration unconfirmed/);
    h.routes.set(get,()=>snapshot([output("DO1",false),second]));
    await refresh();
    h.routes.set(get,()=>response({},503));
    await refresh();
    assert.doesNotMatch(message(),/DO1/);
    assert.match(message(),/DO2.*Restoration unconfirmed/);
    h.routes.set(get,()=>snapshot([output("DO1",false),output("DO2",true)]));
    await refresh();
    assert(!h.$("#hardware-results").hidden && !h.$("#hardware-do button").disabled);
    h.routes.set(get,()=>response({},503));
    await refresh();
    assert.doesNotMatch(message(),/DO[12]|Restoration unconfirmed/);
    assert.equal(h.calls.filter(c=>c.key===post).length,1);
  } finally { h.close(); }
});
test("DO warning survives a lost reply and a new check never hides other ports", async () => {
  const h=await harness();
  try {
    const get="GET /api/settings/hardware", post="POST /api/settings/hardware/do";
    const point={name:"DO1",direction:"output",level:false};
    const peer={name:"DO2",direction:"output",level:true};
    const snapshot=rows=>response({sampledAtMs:1700000000000,
      serial:[{name:"COM2",state:"detected"}],digital:[{name:"DI1",direction:"input",level:true},...rows]});
    const offline=()=>{throw new Error("offline");};
    const refresh=async reply=>{h.routes.set(get,reply);h.$("#btn-hardware-check").click();await settle();};
    const message=()=>h.$("#hardware-status").textContent;
    const buttons=()=>h.$("#hardware-do").querySelectorAll("button");
    h.routes.set(get,()=>snapshot([point,peer]));
    h.routes.set(post,offline);
    h.$("#btn-settings").click();h.$("#tab-hardware").click();await settle();
    h.w.confirm=()=>true;
    buttons()[0].click();await settle();
    assert.match(h.$("#hardware-do").textContent,/点检结果未知/);
    await refresh(offline);
    assert.match(message(),/读取失败.*DO1.*点检结果未知/);
    assert.doesNotMatch(message(),/DO2|无法确认已恢复/);
    await refresh(()=>snapshot([peer]));
    assert(!h.$("#hardware-results").hidden && !buttons()[0].disabled);
    assert.match(message(),/DO1.*点检结果未知/);
    assert.doesNotMatch(message(),/读取失败/);
    await refresh(()=>snapshot([{...point,level:true,restoreFailed:true,original:false},peer]));
    await refresh(()=>snapshot([{...point,level:null,checking:true},peer]));
    assert(!h.$("#hardware-results").hidden);
    assert.doesNotMatch(message(),/读取失败|无法确认已恢复/);
    assert.match(h.$("#hardware-do").textContent,/DO1正在点检.*DO2高电平/);
    assert(buttons()[0].disabled && !buttons()[1].disabled);
    assert(!h.$("#hardware-serial button").disabled);
    assert.match(h.$("#hardware-di").textContent,/DI1高电平/);
    await refresh(()=>snapshot([point,peer]));
    await refresh(offline);
    assert.doesNotMatch(message(),/DO1|结果未知|无法确认已恢复/);
    assert.equal(h.calls.filter(c=>c.key===post).length,1);
  } finally { h.close(); }
});
test("DO warning clears on matching readback without another write", async () => {
  const h = await harness();
  try {
    const row=()=>h.$("#hardware-do .setting-row"), button=()=>row().querySelector("button");
    const state={name:"DO1",direction:"output",level:true,restoreFailed:true,original:false};
    h.routes.set("GET /api/settings/hardware",()=>response({sampledAtMs:1700000000000,serial:[],digital:[state]}));
    h.$("#btn-settings").click(); h.$("#tab-hardware").click(); await settle();
    assert.match(row().textContent,/高电平.*恢复未确认.*低电平/);
    assert.equal(button().textContent,"点检");
    assert(button().disabled);
    button().click(); await settle();
    state.level=null;
    h.$("#btn-hardware-check").click(); await settle();
    assert.match(row().textContent,/无法读取.*恢复未确认.*低电平/);
    assert(button().disabled);
    await h.t.setLanguage("en");
    assert.match(row().textContent,/Restoration unconfirmed/);
    state.level=false;
    delete state.restoreFailed;
    delete state.original;
    h.$("#btn-hardware-check").click(); await settle();
    assert(!button().disabled);
    assert.doesNotMatch(row().textContent,/Restoration unconfirmed/);
    assert(!h.calls.some(c=>c.key.startsWith("POST /api/settings/hardware/")));
  } finally { h.close(); }
});
test("RTU check pauses only the timed-out port and never schedules a retry", async () => {
  const h = await harness();
  try {
    const route="POST /api/settings/hardware/serial";
    h.routes.set("GET /api/settings/hardware", () => response({sampledAtMs:1700000000000,digital:[],
      serial:[{name:"COM2",state:"detected"},{name:"COM3",state:"detected"}]}));
    h.$("#btn-settings").click(); h.$("#tab-hardware").click(); await settle();
    h.w.confirm=()=>true;
    const [first,other]=h.$("#hardware-serial").querySelectorAll("button");
    const sent=()=>h.calls.filter(c=>c.key===route).length;
    const timers=[], original=h.w.setTimeout.bind(h.w);
    h.w.setTimeout=(cb,ms,...args)=>[1000,410].includes(ms) ? timers.push([ms,cb]) : original(cb,ms,...args);
    h.routes.set(route,()=>response({port:"COM2",status:"timeout",retryAfterMs:1000}));
    first.click(); await settle();
    assert(first.disabled && !other.disabled && !h.$("#btn-hardware-check").disabled);
    first.click(); await settle(); assert.equal(sent(),1);
    assert.equal(timers[0][0],1000);
    const pending=deferred();
    h.routes.set(route,()=>pending.promise);
    other.click(); await settle();
    timers.shift()[1]();
    assert(first.disabled && other.disabled);
    pending.resolve(response({port:"COM3",status:"ok",value:42})); await settle();
    assert(!first.disabled && !other.disabled);
    h.routes.set(route,()=>response({port:"COM2",status:"cooldown",retryAfterMs:410},409));
    first.click(); await settle();
    assert.match(h.$("#hardware-serial").textContent,/稍后重试.*未发送/);
    assert(first.disabled && !other.disabled);
    assert.equal(timers[0][0],410);
    timers.shift()[1](); await settle();
    assert(!first.disabled && !other.disabled);
    assert.equal(sent(),3);
  } finally { h.close(); }
});
test("RTU check requires one confirmed idle port, never retries and distinguishes failed replies", async () => {
  const h = await harness();
  try {
    const route = "POST /api/settings/hardware/serial";
    h.routes.set("GET /api/settings/hardware", () => response({sampledAtMs:1700000000000,digital:[],
      serial:[{name:"COM1",state:"busy"},{name:"COM2",state:"detected"},{name:"COM3",state:"detected"}]}));
    const sent = () => h.calls.filter(c => c.key === route);
    h.$("#btn-settings").click(); h.$("#tab-hardware").click(); await settle();
    const [busy, testPort, other] = h.$("#hardware-serial").querySelectorAll("button");
    const text = () => testPort.closest(".setting-row").querySelector("p").textContent;
    let confirmed=false;
    h.w.confirm = message => { assert.match(message,/COM2.*\n.*9600.*8N1.*03.*0/); return confirmed; };
    busy.click(); testPort.click(); await settle();
    assert.equal(sent().length,0);
    confirmed=true;
    const pending=deferred();
    h.routes.set(route, () => pending.promise);
    testPort.click(); testPort.click(); other.click(); h.$("#tab-hardware").click(); await settle();
    assert.equal(sent().length,1);
    assert.deepEqual(JSON.parse(sent()[0].opts.body),{port:"COM2"});
    assert.equal(sent()[0].opts.headers["X-GW-Setup"],"1");
    assert(testPort.disabled && other.disabled && h.$("#btn-hardware-check").disabled);
    pending.resolve(response({port:"COM2",status:"ok",value:0,sampledAtMs:1700000002000}));
    await settle();
    assert.match(text(),/收发通过.*值 0/);
    assert(busy.disabled && !testPort.disabled && !other.disabled);
    for (const [status, pattern] of [["crc",/CRC/],["echo",/回显/],["timeout",/未收到/],
        ["busy",/串口使用中，未发送点检请求/],["exception",/异常码 2/],["invalid",/不匹配/]]) {
      h.routes.set(route, () => response({port:"COM2",status,exception:2},status==="busy"?409:200));
      testPort.click(); await settle();
      assert.match(text(),pattern);
      assert.doesNotMatch(text(),/通过/);
    }
    h.routes.set(route, () => { throw new Error("offline"); });
    testPort.click(); await settle();
    assert.match(text(),/未确认/);
    assert.equal(sent().length,8);
    await h.t.setLanguage("en");
    assert.match(text(),/unknown/);
    assert.equal(sent().length,8);
  } finally { h.close(); }
});
test("gateway update checks the release and installs only the confirmed tag and digest", async () => {
  const h = await harness();
  try {
    h.t.store.token = "console-test-token";
    const path = "/api/settings/gateway-update";
    const prior = {phase:"idle", installedVersion:"0.3.1", configured:true};
    const release = {tag:"v0.4.0", digest:"9".repeat(64)};
    const available = {...prior, phase:"available", release};
    let snap = prior, installs = 0;
    h.routes.set("GET "+path, () => response(snap));
    h.routes.set("POST "+path+"/check", opts => {
      assert.equal(opts.headers["X-GW-Setup"],"1");
      snap = available;
      return response(available);
    });
    h.routes.set("POST "+path+"/install", opts => {
      assert.equal(opts.headers["X-GW-Token"],"console-test-token");
      assert.equal(opts.headers["X-GW-Setup"],"1");
      assert.deepEqual(JSON.parse(opts.body),{tag:release.tag,digest:release.digest});
      installs++;
      return response({...available,phase:"downloading"});
    });
    h.$("#btn-settings").click();
    h.$("#tab-device").click();
    await settle();
    h.$("#gateway-update").open = true;
    await settle();
    h.$("#gateway-update-check").click();
    await settle();
    assert.equal(h.$("#gateway-update-install").hidden,false);
    assert.equal(h.$("#gateway-update-notes").href,"https://github.com/OpenBaud/OpenBaud/releases/tag/v0.4.0");
    h.w.confirm = () => false;
    h.$("#gateway-update-install").click();
    assert.equal(installs,0);
    h.w.confirm = () => true;
    h.$("#gateway-update-install").click();
    await settle();
    assert.equal(installs,1);
    assert.equal(h.$("#gateway-update-install").hidden,true);
  } finally { h.close(); }
});
test("device settings change access token and require sign-in with the new token", async () => {
  const h = await harness({auth:true});
  try {
    const submit = (selector) => h.$(selector).dispatchEvent(new h.w.Event("submit", {cancelable:true}));
    h.$("#token-keep").checked = true;
    h.$("#token-input").value = "test-token";
    submit("#token-form");
    await settle();
    assert.equal(h.$("#token-gate").open, false);
    assert.equal(h.w.localStorage.getItem("gw_token"), "test-token");
    h.$("#btn-settings").click();
    h.$("#tab-device").click();
    h.$("#access-token-settings").open = true;
    h.$("#access-token-current").value = "test-token";
    h.$("#access-token-new").value = "replacement-token";
    h.$("#access-token-confirm").value = "different-token";
    submit("#access-token-form");
    assert.match(h.$("#access-token-result").textContent, /不一致/);
    assert.equal(h.calls.filter(call => call.key === "POST /api/settings/access-token").length, 0);

    h.routes.set("POST /api/settings/access-token", (opts) => {
      assert.equal(opts.headers["X-GW-Token"], "test-token");
      assert.equal(opts.headers["X-GW-Setup"], "1");
      assert.deepEqual(JSON.parse(opts.body), {currentToken:"test-token", newToken:"replacement-token"});
      return response({changed:true});
    });
    h.$("#access-token-confirm").value = "replacement-token";
    submit("#access-token-form");
    await settle();
    assert.equal(h.$("#token-gate").open, true);
    assert.equal(h.$("#settings-dialog").open, false);
    assert.match(h.$("#token-description").textContent, /使用新口令重新登录/);
    assert.equal(h.w.localStorage.getItem("gw_token"), null);
    assert.equal(h.w.sessionStorage.getItem("gw_token"), null);
    assert.equal(h.$("#access-token-current").value, "");
    assert.equal(h.$("#access-token-new").value, "");

    h.routes.set("GET /api/status", (opts) =>
      opts.headers["X-GW-Token"] === "replacement-token" ? response({auth:true,conn:{state:"ready"}}) : response({},401));
    h.routes.set("POST /api/events/ticket", (opts) => {
      assert.equal(opts.headers["X-GW-Token"], "replacement-token");
      return response({ticket:"1".repeat(32)});
    });
    h.$("#token-input").value = "replacement-token";
    submit("#token-form");
    await settle();
    assert.equal(h.$("#token-gate").open, false);
    assert.equal(h.t.store.token, "replacement-token");
  } finally {h.close();}
});
test("auth errors gate login; bad token recovers; session login removes old persistent token; logout closes SSE", async () => {
  const h = await harness({ auth: true });
  try {
    assert.equal(h.$("#token-gate").open, true);
    assert.equal(h.streams.length, 0);
    h.$("#token-input").value = "bad";
    h.$("#token-form").dispatchEvent(
      new h.w.Event("submit", { cancelable: true }),
    );
    await settle();
    assert.equal(h.$("#btn-token").disabled, false);
    assert.match(h.$("#token-err").textContent, /口令错误/);
    h.w.localStorage.setItem("gw_token", "old");
    h.$("#token-keep").checked = false;
    h.$("#token-input").value = "test-token";
    h.$("#token-form").dispatchEvent(
      new h.w.Event("submit", { cancelable: true }),
    );
    await settle();
    assert.equal(h.$("#token-gate").open, false);
    assert.equal(h.w.localStorage.getItem("gw_token"), null);
    assert.equal(h.w.sessionStorage.getItem("gw_token"), "test-token");
    assert.equal(h.$("#token-input").value, "");
    const es = h.streams.at(-1);
    assert.match(es.url, /^\/api\/events\?ticket=[a-f0-9]{32}$/);
    const lateTicket = deferred();
    h.routes.set("POST /api/events/ticket", () => lateTicket.promise);
    const pending = h.t.connectSse();
    assert.equal(es.closed, true);
    h.$("#btn-clear-token").click();
    lateTicket.resolve(response({ticket: "a".repeat(32)}));
    await pending;
    assert.equal(h.streams.length, 1, "a ticket issued before logout cannot reopen the stream");
    assert.equal(h.$("#token-gate").open, true);
    assert.equal(h.t.store.token, "");
    assert.equal(h.$("#thread-content").textContent, "");
    assert.equal(h.t.store.approvals.size, 0);
  } finally {
    h.close();
  }
});
test("disconnected SSE disables send, old stream callbacks are ignored, reconnect recovers view", async () => {
  const h = await harness();
  try {
    h.$("#input").value = "draft";
    h.t.syncInput();
    assert.equal(h.$("#btn-send").disabled, false);
    const old = h.streams.at(-1);
    old.onerror();
    assert.equal(h.$("#btn-send").disabled, true);
    h.t.connectSse();
    const current = h.streams.at(-1);
    current.onopen();
    old.emit("turn_started", { threadId: "bad" });
    assert.equal(h.t.store.turn, null);
    assert.equal(h.$("#btn-send").disabled, true);
    const pending = deferred();
    h.routes.set("GET /api/status", () => pending.promise);
    const refresh = h.t.refreshTelemetry();
    h.emit("conn_state", { state: "turn_running", threadId: "a" });
    pending.resolve(response({ conn: { state: "ready" } }));
    await refresh;
    assert.equal(h.t.store.connState, "turn_running");
  } finally {
    h.close();
  }
});

test("reconnect replaces the stale active turn and reloads history missed during the gap", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle();
    h.t.selectThread("b"); await settle();
    h.t.selectThread("a"); await settle();
    h.emit("turn_started", {threadId:"a", turnId:"old"});
    h.streams.at(-1).onerror();
    h.t.connectSse(); h.streams.at(-1).onopen();
    assert.equal(h.$("#btn-stop").disabled, true);
    h.routes.set("GET /api/threads/a/items", () =>
      response({items:[{type:"agent_message", text:"A completed while offline"}]}));
    h.emit("conn_state", {state:"turn_running", threadId:"b", turnId:"current"});
    await settle();
    assert.match(h.$("#conv").textContent, /A completed while offline/);
    h.t.selectThread("b"); await settle();
    h.emit("item_completed", {threadId:"b", turnId:"current", item:{type:"agentMessage", id:"reply", text:"B live answer"}});
    assert.match(h.$("#conv").textContent, /B live answer/);
    h.emit("turn_completed", {threadId:"b", turnId:"earlier", status:"completed"});
    assert.equal(h.t.store.turn.id, "current");
    await h.t.doStop();
    assert.equal(h.calls.at(-1).key, "POST /api/threads/b/interrupt");
    assert.equal(JSON.parse(h.calls.at(-1).opts.body).turnId, "current");
    h.emit("turn_completed", {threadId:"b", turnId:"current", status:"interrupted"});
    await settle();

    h.t.selectThread("a"); await settle();
    h.streams.at(-1).onerror();
    h.routes.set("GET /api/threads/a/items", () =>
      response({items:[{type:"agent_message", text:"A missed entire turn"}]}));
    h.routes.set("GET /api/threads/b/items", () =>
      response({items:[{type:"agent_message", text:"B missed entire turn"}]}));
    h.t.connectSse(); h.streams.at(-1).onopen();
    h.emit("conn_state", {state:"ready", threadId:""});
    await settle();
    assert.match(h.$("#conv").textContent, /A missed entire turn/);
    h.t.selectThread("b"); await settle();
    assert.match(h.$("#conv").textContent, /B missed entire turn/);

    const ack = deferred();
    h.routes.set("POST /api/threads/b/turns", () => ack.promise);
    h.$("#input").value = "question with slow acknowledgement";
    const send = h.t.doSend();
    h.streams.at(-1).onerror();
    h.t.connectSse(); h.streams.at(-1).onopen();
    h.emit("conn_state", {state:"ready", threadId:""});
    h.routes.set("GET /api/threads/b/items", () =>
      response({items:[{type:"agent_message", text:"answer before HTTP acknowledgement"}]}));
    ack.resolve(response({ok:true, turn:{id:"completed-offline"}})); await send;
    await settle();
    assert.equal(h.t.store.turn, null);
    assert.match(h.$("#conv").textContent, /answer before HTTP acknowledgement/);
  } finally { h.close(); }
});

test("latest history sync holds sending until the snapshot has been rendered", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle();
    const history = deferred(), ack = deferred();
    h.routes.set("GET /api/threads/a/items", () => history.promise);
    h.routes.set("POST /api/threads/a/turns", () => ack.promise);
    h.emit("turn_started", {threadId:"a", turnId:"previous"});
    h.emit("turn_completed", {threadId:"a", turnId:"previous", status:"completed"});
    h.$("#input").value = "keep this question visible";
    h.t.syncInput();
    assert.equal(h.$("#btn-send").disabled, true);
    await h.t.doSend();
    assert.equal(h.calls.some(c => c.key.endsWith("/turns")), false);
    history.resolve(response({items:[{type:"agent_message", text:"previous answer"}]}));
    await settle();
    assert.equal(h.$("#btn-send").disabled, false);
    const send = h.t.doSend();
    await h.t.loadHistory(h.t.getView("a"));
    assert.match(h.$("#conv").textContent, /keep this question visible/);
    h.routes.set("GET /api/threads/a/items", () => response({items:[
      {type:"user_message", input:[{text:"keep this question visible"}]},
      {type:"agent_message", text:"new answer"},
    ]}));
    ack.resolve(response({ok:true, turn:{id:"current"}})); await send;
    h.emit("turn_completed", {threadId:"a", turnId:"current", status:"completed"});
    await settle();
    assert.match(h.$("#conv").textContent, /keep this question visible/);
    assert.match(h.$("#conv").textContent, /new answer/);
  } finally { h.close(); }
});

test("failed completion shows a failure with or without a diagnostic message", async () => {
  for (const message of ["fixture provider timed out", ""]) {
    const h = await harness();
    try {
      h.t.selectThread("a"); await settle();
      h.routes.set("POST /api/threads/a/turns", () => response({ok:true, turn:{id:"failed"}}));
      h.$("#input").value = "a failing turn"; await h.t.doSend();
      h.emit("conn_state", {state:"ready", threadId:"a"});
      h.emit("turn_completed", {threadId:"a", turnId:"failed", status:"failed", message});
      assert.equal(h.t.store.turn, null);
      assert.equal(h.$(".turn-ended").hidden, false);
      assert.ok(h.t.store.notices.get("a").message.includes(message || "运行发生错误"));
      assert.doesNotMatch(h.w.document.body.textContent, /回复已完成/);
    } finally { h.close(); }
  }
});
test("settings tabs and search expose keyboard state; no missing ID references", async () => {
  const h = await harness();
  try {
    h.t.setPanel("ai", true);
    assert.equal(h.$("#tab-ai").getAttribute("aria-selected"), "true");
    assert.equal(h.$("#panel-ai").hidden, false);
    h.$("#tab-ai").dispatchEvent(
      new h.w.KeyboardEvent("keydown", { key: "ArrowRight", bubbles: true }),
    );
    assert.equal(h.$("#tab-codex").getAttribute("aria-selected"), "true");
    h.$(".settings-panels").scrollTop = 120;
    h.t.setPanel("device");
    assert.equal(h.$(".settings-panels").scrollTop, 0);
    h.$("#btn-search-toggle").click();
    h.$("#search-modal-input").value = "会话 B";
    h.$("#search-modal-input").dispatchEvent(new h.w.Event("input"));
    assert.equal(h.$("#search-results").querySelectorAll("button").length, 1);
    h.$("#search-modal-input").dispatchEvent(
      new h.w.KeyboardEvent("keydown", { key: "Enter", bubbles: true }),
    );
    await settle();
    assert.equal(h.t.store.curThreadId, "b");
    const ids = [...h.w.document.querySelectorAll("[id]")].map((n) => n.id);
    assert.equal(ids.length, new Set(ids).size);
    for (const node of h.w.document.querySelectorAll(
      "[aria-controls],[aria-labelledby],[aria-describedby]",
    ))
      for (const attr of [
        "aria-controls",
        "aria-labelledby",
        "aria-describedby",
      ])
        for (const id of (node.getAttribute(attr) || "")
          .split(" ")
          .filter(Boolean))
          assert(h.w.document.getElementById(id), "Missing " + id);
  } finally {
    h.close();
  }
});
test("replayed approval survives history loading and exposes a navigation action", async () => {
  const h = await harness();
  try {
    h.emit("conn_state", { state: "turn_running", threadId: "a" });
    h.emit("approval_request", {
      id: 7,
      approvalKey: approvalKey(7),
      threadId: "a",
      kind: "恢复审批",
      ttlSec: 40,
    });
    assert.equal(h.$("#btn-stop").hidden, false);
    assert.match(h.$("#banner").textContent, /等待审批/);
    h.$("#btn-reconnect").click();
    await settle();
    assert.equal(h.t.store.curThreadId, "a");
    assert.match(h.$("#conv").textContent, /恢复审批/);
    const card = h.$(".appr-card"), jump = h.$("#btn-view-approval");
    assert.equal(h.$("#input-hint").textContent, "等待审批");
    assert.equal(jump.hidden, false);
    assert.deepEqual([...card.querySelectorAll(".a-btn")].map(button => button.textContent), ["允许一次", "拒绝", "会话内允许"]);
    assert.equal(card.querySelector(".a-btn.acc").textContent, "允许一次");
    let target;
    card.scrollIntoView = options => { target = options.block; };
    jump.click();
    assert.equal(h.w.document.activeElement, card);
    assert.equal(target, "center");
    assert.equal(h.calls.some(call => call.key.startsWith("POST /api/approvals/")), false);
    h.t.selectThread("b");
    assert.equal(jump.hidden, true);
    await settle();
    h.t.selectThread("a");
    assert.equal(jump.hidden, false);
    await settle();
    h.emit("approval_closed", { id: 7, approvalKey: approvalKey(7), by: "timeout", decision: "decline" });
    assert.equal(jump.hidden, true);
    assert.doesNotMatch(h.$("#input-hint").textContent, /等待审批/);
    assert.match(h.$("#conv").textContent, /超时自动拒绝/);
    assert.equal(h.t.store.approvals.size, 0);
  } finally {
    h.close();
  }
});
test("manual theme works with denied storage; persistent logout invalidates other tabs", async () => {
  const h = await harness({ storageDenied: true });
  try {
    h.$("#btn-settings").click(); await settle();
    h.$('[data-theme-choice="dark"]').click();
    assert.equal(h.w.document.documentElement.dataset.theme, "dark");
    assert.equal(
      h.$('[data-theme-choice="dark"]').getAttribute("aria-pressed"),
      "true",
    );
    h.t.store.token = "old-test-token";
    h.w.dispatchEvent(
      new h.w.StorageEvent("storage", {
        key: "gw_token",
        oldValue: "old-test-token",
        newValue: null,
      }),
    );
    assert.equal(h.$("#token-gate").open, true);
    assert.equal(h.t.store.token, "");
  } finally {
    h.close();
  }
});
test("turn completion during an in-flight history request refreshes a complete snapshot", async () => {
  const h = await harness(),
    pending = deferred();
  try {
    h.emit("turn_started", { threadId: "a", turnId: "t" });
    h.routes.set("GET /api/threads/a/items", () => pending.promise);
    h.t.selectThread("a");
    // A rejoined turn has no live body; reconnect/history must eventually show the final snapshot.
    h.emit("turn_completed", { threadId: "a", status: "completed" });
    h.routes.set("GET /api/threads/a/items", () =>
      response({ items: [{ type: "agent_message", text: "final snapshot" }] }),
    );
    pending.resolve(
      response({ items: [{ type: "agent_message", text: "stale partial" }] }),
    );
    await settle();
    assert.match(h.$("#conv").textContent, /final snapshot/);
    assert.equal(h.$("#input").disabled, false);
    assert.doesNotMatch(h.$("#conv").textContent, /stale partial/);
  } finally {
    h.close();
  }
});
test("normal and initial states stay quiet; details distinguish Codex and browser transport", async () => {
  const h = await harness({ autoOpen: false, state: "init" });
  try {
    assert.equal(h.$("#banner").hidden, true);
    assert.equal(h.$("#topbar").contains(h.$("#tb-conn")), false);
    h.streams.at(-1).onopen();
    h.emit("conn_state", { state: "ready" });
    assert.equal(h.$("#banner").hidden, true);
    h.t.applyTelemetry({ modem: { available: true, sim: "ERROR" } });
    assert.equal(
      h.$("#banner").hidden,
      true,
      "SIM alone does not imply a chat failure",
    );
    h.$("#btn-settings").click();
    assert.equal(h.$("#panel-general").hidden, false);
    assert.match(h.$("#tb-conn").textContent, /就绪/);
    assert.match(h.$("#settings-conn").textContent, /已连接/);
  } finally {
    await settle();
    h.close();
  }
});
test("disconnection describes task impact and automatically becomes quiet after recovery", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.emit("turn_started", { threadId: "a", turnId: "t" });
    h.streams.at(-1).onerror();
    assert.equal(h.$("#banner").hidden, false);
    assert.match(h.$("#banner-text").textContent, /可能仍在运行/);
    assert.match(h.$("#banner-text").textContent, /请勿重复发送/);
    assert.equal(h.$("#btn-stop").disabled, true);
    assert.match(h.$("#tb-conn").textContent, /未知/);
    h.t.connectSse();
    h.streams.at(-1).onopen();
    h.emit("conn_state", { state: "turn_running", threadId: "a" });
    assert.equal(h.$("#banner").hidden, true);
    assert.equal(h.$("#btn-stop").disabled, false);
    h.emit("conn_state", { state: "dead" });
    assert.match(h.$("#banner-title").textContent, /Codex/);
    assert.match(h.$("#task-notice-text").textContent, /回复可能不完整/);
    h.$("#btn-reconnect").click();
    assert.equal(h.$("#settings-dialog").open, true);
    h.emit("conn_state", { state: "ready" });
    assert.equal(h.$("#banner").hidden, true);
    assert.equal(
      h.$("#task-notice").hidden,
      false,
      "recovery cannot erase an interrupted task",
    );
  } finally {
    await settle();
    h.close();
  }
});
test("send failures persist with their draft; cross-thread failure navigation is contextual", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.routes.set("POST /api/threads/a/turns", () =>
      response({ error: "模拟拒绝" }, 503),
    );
    h.$("#input").value = "keep this draft";
    await h.t.doSend();
    assert.equal(h.$("#task-notice").hidden, false);
    assert.match(h.$("#task-notice-text").textContent, /消息和附件已保留/);
    assert.equal(h.$("#input").value, "keep this draft");
    h.t.selectThread("b");
    await settle();
    assert.equal(h.$("#task-notice").hidden, true);
    assert.match(h.$("#banner-title").textContent, /另一个会话/);
    h.$("#btn-reconnect").click();
    assert.equal(h.t.store.curThreadId, "a");
    assert.equal(h.$("#task-notice").hidden, false);
    h.$("#btn-dismiss-notice").click();
    assert.equal(h.$("#task-notice").hidden, true);
    assert.equal(h.w.document.activeElement, h.$("#input"));
  } finally {
    await settle();
    h.close();
  }
});
test("an explicit rejection restores the draft when another tab starts a turn in the same thread", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle();
    uploadRoutes(h);
    h.t.addFiles([new h.w.File(["notes"], "notes.txt")]); await settle();
    const reference = {kind:"device", instanceId:"meter", name:"Meter"};
    h.t.store.resources.set("a", [reference]);
    const draft = "Keep these calibration notes", reply = deferred();
    h.$("#input").value = draft;
    h.routes.set("POST /api/threads/a/turns", () => reply.promise);
    const send = h.t.doSend();
    h.emit("turn_started", {threadId:"a", turnId:"other-tab"});
    reply.resolve(response({error:"agent 未就绪", turnRejected:true}, 409));
    await send;
    assert.equal(h.$("#input").value, draft);
    assert.equal(h.t.store.draft.get("a"), draft);
    assert.equal(h.t.currentFiles()[0].name, "notes.txt");
    assert.equal(h.t.store.resources.get("a")[0].instanceId, "meter");
    assert.equal(h.t.store.turn.id, "other-tab");
    assert.equal(h.t.store.turn.local, false);
    assert.ok(!h.$("#thread-content").textContent.includes(draft));
    assert.match(h.$("#task-notice-text").textContent, /消息和附件已保留/);
    h.emit("turn_completed", {threadId:"a", turnId:"other-tab", status:"completed"});
    await settle(); h.t.selectThread("b"); h.t.selectThread("a"); await settle();
    assert.equal(h.$("#input").value, draft);
    assert.equal(h.t.currentFiles()[0].state, "ready");
    assert.equal(h.calls.filter(call=>call.key==="POST /api/threads/a/turns").length, 1);
  } finally {h.close();}
});

test("stop request uncertainty clears only when the task ends", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a");
    await settle();
    h.emit("turn_started", { threadId: "a", turnId: "t" });
    h.routes.set("POST /api/threads/a/interrupt", () =>
      response({ error: "模拟超时" }, 503),
    );
    await h.t.doStop();
    assert.match(h.$("#task-notice-text").textContent, /可能仍在运行/);
    assert.equal(h.$("#btn-stop").disabled, false);
    h.emit("turn_completed", { threadId: "a", status: "interrupted" });
    assert.equal(h.$("#task-notice").hidden, true);
  } finally {
    await settle();
    h.close();
  }
});
test("mobile Enter keeps a draft; sending is explicit and settings expose mobile tabs", async () => {
  const h = await harness({ mobile: true });
  try {
    h.$("#input").value = "中文第一行";
    const enter = new h.w.KeyboardEvent("keydown", {
      key: "Enter",
      bubbles: true,
      cancelable: true,
    });
    h.$("#input").dispatchEvent(enter);
    await settle();
    assert.equal(enter.defaultPrevented, false);
    assert.equal(
      h.calls.filter((c) => c.key === "POST /api/threads").length,
      0,
    );
    h.$("#btn-settings").focus();
    h.$("#btn-settings").click();
    assert.equal(h.$(".settings-tabs").getAttribute("aria-orientation"), "vertical");
    assert.equal(h.$("#settings-dialog").open, true);
    assert.equal(h.w.document.activeElement, h.$("#btn-menu"));
    h.$("#settings-dialog").close();
    h.t.syncInput();
    h.$("#btn-send").click();
    await settle();
    assert.equal(
      h.calls.filter((c) => c.key === "POST /api/threads").length,
      1,
    );
  } finally {
    await settle();
    h.close();
  }
});

function uploadRoutes(h) {
  let seq = 0;
  const files = new Map();
  h.routes.set("POST /api/uploads", (opts) => {
    const id = (++seq).toString(16).padStart(32, "0"), meta = {...JSON.parse(opts.body), id, image:false};
    files.set(id, meta);
    for (let offset = 0; offset < meta.size; offset += 48*1024)
      h.routes.set("POST /api/uploads/" + id + "/" + offset, (opts) => response({offset:offset+opts.body.size}));
    h.routes.set("POST /api/uploads/" + id + "/complete", () => response(meta));
    h.routes.set("GET /api/uploads/" + id, () => response(meta));
    return response(meta);
  });
  return files;
}

test("attachments enforce file, count and aggregate limits before upload; attachment-only sends", async () => {
  const h = await harness();
  try {
    uploadRoutes(h);
    h.t.addFiles([{name:"empty.txt",size:0,type:"text/plain"},{name:"large.bin",size:10*1024*1024+1,type:""}]);
    assert.equal(h.calls.filter(c=>c.key==="POST /api/uploads").length,0);
    assert.match(h.$("#task-notice-text").textContent,/不能超过/);
    h.t.addFiles(Array.from({length:6},(_,i)=>new h.w.File(["x".repeat(60*1024)],"file"+i+".txt")));
    await settle();
    assert.equal(h.t.currentFiles().length,5);
    assert.ok(h.t.currentFiles().every(f=>f.state==="ready"));
    assert.equal(h.$("#btn-send").disabled,false);
    assert.equal(h.calls.filter(c=>/POST \/api\/uploads\/[0-9a-f]+\/49152$/.test(c.key)).length,5);
    await h.t.doSend();
    const sent=h.calls.find(c=>c.key==="POST /api/threads/new-thread/turns");
    assert.equal(JSON.parse(sent.opts.body).text,"");
    assert.equal(JSON.parse(sent.opts.body).attachments.length,5);
    assert.equal(h.$(".msg-user .message-files").children.length,5);
    assert.equal(h.$("#attachments").hidden,true);
  } finally { h.close(); }
});

test("upload failure disables send, retry uses a fresh upload, and send failure preserves attachments", async () => {
  const h=await harness();
  try {
    uploadRoutes(h);
    const create=h.routes.get("POST /api/uploads");let first=true;
    h.routes.set("POST /api/uploads", opts=>{
      const result=create(opts);
      if(first){first=false;h.routes.set("POST /api/uploads/"+"1".padStart(32,"0")+"/0",()=>response({error:"连接中断"},503));}
      return result;
    });
    h.t.addFiles([new h.w.File(["hello"],"draft.txt")]);await settle();
    assert.equal(h.t.currentFiles()[0].state,"error");
    assert.equal(h.$("#btn-send").disabled,true);
    h.$(".attachment-retry").click();await settle();
    assert.equal(h.t.currentFiles()[0].state,"ready");
    h.routes.set("POST /api/threads/new-thread/turns",()=>response({error:"fixture failed"},503));
    await h.t.doSend();
    assert.equal(h.t.currentFiles()[0].name,"draft.txt");
    assert.equal(h.$("#attachments").hidden,false);
    assert.equal(h.$(".msg-user"),null);
  } finally {h.close();}
});

test("attachments stay with their conversation while uploads finish, and removal cancels", async()=>{
  const h=await harness();
  try {
    uploadRoutes(h);
    const create=h.routes.get("POST /api/uploads"), hold=deferred();
    h.routes.set("POST /api/uploads",opts=>{
      const result=create(opts);
      h.routes.set("POST /api/uploads/"+"1".padStart(32,"0")+"/0",()=>hold.promise);
      return result;
    });
    h.t.selectThread("a");await settle();h.t.addFiles([new h.w.File(["hello"],"a.txt")]);await settle();
    h.t.selectThread("b");await settle();assert.equal(h.$("#attachments").hidden,true);
    hold.resolve(response({offset:5}));await settle();
    assert.equal(h.$("#attachments").hidden,true);
    h.t.selectThread("a");assert.equal(h.$(".attachment-name").textContent,"a.txt");
    h.$(".attachment-remove").click();await settle();
    assert.equal(h.t.currentFiles().length,0);
    assert.ok(h.calls.some(c=>c.key.endsWith("/delete")));
  } finally {h.close();}
});

test("retry after a lost upload creation acknowledgement reuses the reservation key", async () => {
  const h = await harness();
  try {
    uploadRoutes(h);
    const create = h.routes.get("POST /api/uploads");
    let reservation;
    h.routes.set("POST /api/uploads", opts => {
      if (reservation) return reservation;
      reservation = create(opts);
      return Promise.reject(new Error("network"));
    });
    h.t.addFiles([new h.w.File(["hello"],"retry.txt")]);
    await settle();
    assert.equal(h.t.currentFiles()[0].state,"error");
    h.$(".attachment-retry").click();
    await settle();
    assert.equal(h.t.currentFiles()[0].state,"ready");
    const keys = h.calls.filter(call => call.key === "POST /api/uploads").map(call => JSON.parse(call.opts.body).requestId);
    assert.equal(keys.length,2);
    assert.match(keys[0],/^[0-9a-f]{32}$/);
    assert.equal(keys[0],keys[1]);
  } finally {h.close();}
});

test("lost upload completion acknowledgement recovers metadata without duplicate content", async()=>{
  const h=await harness();
  try {
    uploadRoutes(h);
    const create=h.routes.get("POST /api/uploads");
    h.routes.set("POST /api/uploads",opts=>{
      const result=create(opts);
      h.routes.set("POST /api/uploads/"+"1".padStart(32,"0")+"/complete",()=>Promise.reject(new Error("network")));
      return result;
    });
    h.t.addFiles([new h.w.File(["file"],"ack.txt")]);await settle();
    assert.equal(h.t.currentFiles()[0].state,"ready");
    assert.equal(h.calls.filter(c=>c.key==="POST /api/uploads").length,1);
  } finally {h.close();}
});

test("image drafts preview with forwarding status, invalid file IDs cannot create download URLs",async()=>{
  const h=await harness({imageInput:false});
  try {
    uploadRoutes(h);
    const hold=deferred();h.routes.set("POST /api/uploads",()=>hold.promise);
    h.t.addFiles([new h.w.File(["fake-image"],"image.png",{type:"image/png"})]);
    assert.equal(h.$("#attachment-note").hidden,false);
    assert.match(h.$("#attachment-note").textContent,/网关已关闭图片输入，图片将作为普通附件发送/);
    assert.match(h.$(".attachment-thumb").src,/^blob:/);
    const signal = h.calls.find(c=>c.key==="POST /api/uploads").opts.signal;
    h.$(".attachment-remove").click();assert.equal(signal.aborted,true);
    hold.resolve(response({id:"f".repeat(32)}));await settle();
    assert.equal(h.$("#attachment-note").hidden,true);
    assert.equal(h.t.currentFiles().length,0);
    const parent=h.w.document.createElement("div");
    h.t.historyRow({type:"user_message",text:"<b>literal</b>",attachments:[{id:"../status",name:"x"}]},parent);
    assert.equal(parent.querySelector(".message-file"),null);
    assert.equal(parent.querySelector(".bubble").textContent,"<b>literal</b>");
    assert.equal(parent.querySelector(".copy-message").getAttribute("aria-label"),"复制消息");
    h.t.historyRow({type:"user_message",text:"",attachments:[{id:"a".repeat(32),name:"image.png",image:true}]},parent);
    assert.ok(parent.querySelector(".message-file"));
    assert.doesNotMatch(parent.textContent,/关闭图片输入|不支持识图/);
  } finally {h.close();}
});

test("image drafts show no warning when image forwarding is enabled",async()=>{
  const h=await harness();
  try {
    uploadRoutes(h);
    h.t.addFiles([new h.w.File(["fake-image"],"image.png",{type:"image/png"})]);
    await settle();
    assert.match(h.$(".attachment-thumb").src,/^blob:/);
    assert.equal(h.$("#attachment-note").hidden,true);
  } finally {h.close();}
});

test("attachment total limit and per-conversation failure recovery are independent",async()=>{
  const h=await harness();
  try {
    h.routes.set("POST /api/uploads",()=>response({error:"offline"},503));
    const big=()=>new h.w.File([new Uint8Array(10*1024*1024)],"10mb.bin");
    h.t.addFiles([big(),big(),new h.w.File(["x"],"extra.txt")]);await settle();
    assert.equal(h.t.currentFiles().length,2);
    assert.match(h.$("#task-notice-text").textContent,/合计不能超过/);
    h.t.selectThread("b");await settle();
    assert.equal(h.$("#attachments").hidden,true);
    h.t.selectThread(null);
    assert.equal(h.t.currentFiles().length,2);
  } finally {h.close();}
});


test("evicted history cannot create detached attachment previews after its response arrives",async()=>{
  const h=await harness();
  try {
    const hold=deferred();h.routes.set("GET /api/threads/evicted/items",()=>hold.promise);
    h.t.selectThread("evicted");await settle();h.t.selectThread("b");await settle();
    for(let i=0;i<10;i++)h.t.getView("cache-"+i);
    assert.equal(h.t.store.views.has("evicted"),false);
    hold.resolve(response({items:[{type:"user_message",attachments:[{id:"a".repeat(32),name:"old.png",size:4,image:true}]}]}));
    await settle();
    assert.equal(h.calls.filter(c=>c.key.includes("/api/uploads/")).length,0);
    assert.equal(h.t.store.curThreadId,"b");
  } finally {h.close();}
});

test("startup defers the pinned Markdown parser before the application script and all visible/asset versions match the binary", async () => {
  const h = await harness();
  try {
    const scripts = h.w.document.querySelectorAll('script[src]');
    assert.equal(scripts.length, 2);
    assert.match(scripts[0].src, /markdown-it.min.js/);
    assert.match(scripts[1].src, /app.js/);
    for (const script of scripts) {
      assert.equal(script.parentNode, h.w.document.head);
      assert.equal(script.defer, true);
      assert.equal(new URL(script.src).searchParams.get("v"), build);
    }
    for (const link of h.w.document.querySelectorAll('link[rel="stylesheet"]'))
      assert.equal(new URL(link.href).searchParams.get("v"), build);
    assert.equal(h.$(".gate-ver").textContent, "GW-AGENT build " + build);
    assert.equal(h.$("#settings-version").textContent, "v" + version + " · build " + build);
  } finally { h.close(); }
});
test("generic WAN settings show the observed uplink independently of internet reachability", async () => {
  const h = await harness();
  try {
    h.$("#btn-settings").click(); await settle();
    h.t.setPanel("network");
    const show = (activeInterface, checked, internetOnline) =>
      h.t.applyTelemetry({sampledAt:Date.now()/1000,net:{wan:{managed:false,activeInterface,
        hasDefaultRoute:!!activeInterface,checked,internetOnline}}});
    show("usb1", true, true);
    assert.equal(h.$("#settings-wan").textContent, "当前上网：移动网络 · usb1");
    assert.equal(h.$("#settings-internet").textContent, "互联网可用");
    show("wlan0", true, false);
    assert.equal(h.$("#settings-wan").textContent, "当前上网：Wi-Fi · wlan0");
    assert.equal(h.$("#settings-internet").textContent, "暂时无法访问互联网");
    show("", true, false);
    assert.equal(h.$("#settings-wan").textContent, "当前上网方式未确认");
    assert.equal(h.$("#ready-network").textContent, "没有外网出口，请配置网络");
    show("", false, false);
    assert.equal(h.$("#settings-internet").textContent, "互联网状态未检测");
  } finally { h.close(); }
});

test("settings use sampled device status and redact credentials and SIM identifiers from diagnostics", async () => {
  const h = await harness();
  try {
    h.$("#btn-settings").click(); await settle();
    h.t.store.token = "private-token";
    h.t.applyTelemetry({sampledAt:1,
      modem:{available:true,sim:"ERROR",registration:"UNREGISTERED",error:"PDP activation rejected",iccid:"private-iccid",imei:"private-imei"},
      net:{host:"fixture-gateway",uptime:90061,load1:0.5,
        mem:{totalKb:102400,availKb:51200},storage:{totalBytes:2147483648,availBytes:1073741824},
        wan:{managed:true,internetOnline:false,hasDefaultRoute:true,activeInterface:"eth0",error:false},
        ifs:[{name:"lo",state:"up",ip:"127.0.0.1"},{name:"eth0",state:"up",ip:"192.0.2.7"}]},
      led:{hwManaged:true,mode:"gpio"}});
    h.t.setPanel("network");
    assert.match(h.$("#settings-wan").textContent,/eth0/);
    assert.match(h.$("#settings-internet").textContent,/连接状态待刷新/);
    assert.match(h.$("#settings-modem-detail").textContent,/未注册.*PDP 激活被拒绝/);
    assert.match(h.$("#settings-interfaces").textContent,/eth0.*192.0.2.7/);
    assert.doesNotMatch(h.$("#settings-interfaces").textContent,/127.0.0.1/);
    assert.match(h.$("#settings-runtime").textContent,/1 天/);
    assert.match(h.$("#settings-capacity").textContent,/存储可用 1.0 \/ 2.0 GB/);
    assert.match(h.$("#settings-sampled").textContent,/状态可能已过期/);
    const diagnostic=JSON.stringify(h.t.diagnosticSnapshot());
    for(const secret of ["private-token","private-iccid","private-imei"])
      assert.equal(diagnostic.includes(secret),false,secret);
    assert.match(diagnostic,/192.0.2.7/);
  } finally {h.close();}
});
test("desktop Ctrl+Enter preference persists while plain Enter keeps the draft", async () => {
  const h = await harness();
  try {
    h.$('[data-send-choice="ctrl-enter"]').click();
    assert.equal(h.t.store.sendChoice,"ctrl-enter");
    assert.equal(h.w.localStorage.getItem("gw-send-key"),"ctrl-enter");
    assert.match(h.$("#input-hint").textContent,/Ctrl\+Enter 发送/);
    h.$("#input").value="保持草稿";
    const plain=new h.w.KeyboardEvent("keydown",{key:"Enter",bubbles:true,cancelable:true});
    h.$("#input").dispatchEvent(plain);
    assert.equal(plain.defaultPrevented,false);
    assert.equal(h.calls.filter(c=>c.key==="POST /api/threads").length,0);
    const modified=new h.w.KeyboardEvent("keydown",{key:"Enter",ctrlKey:true,bubbles:true,cancelable:true});
    h.$("#input").dispatchEvent(modified);
    await settle();
    assert.equal(modified.defaultPrevented,true);
    assert.equal(h.calls.filter(c=>c.key==="POST /api/threads").length,1);
  } finally {h.close();}
});

test("oversize Markdown stays complete inert text and table expansion is bounded", async () => {
  const h = await harness();
  try {
    const texts = [
      "**large** <img src=x onerror=alert(1)>" + "x".repeat(128*1024),
      "# heading\n".repeat(2001),
      "| x | y |\n| --- | --- |\n" + "| a | b |\n".repeat(1200),
      "**b** ".repeat(6000),
    ];
    for (const text of texts) {
      const node=h.w.document.createElement("div");node.innerHTML=h.t.md(text);
      assert.equal(node.textContent, text);
      assert.equal(node.querySelectorAll("*").length, 1);
      assert.equal(node.querySelector("img,table,script"), null);
    }
    const normal=h.w.document.createElement("div");
    normal.innerHTML=h.t.md("[[broken\n[ok](https://example.com/a?x=1&y=2)\n**bold**");
    assert.equal(normal.querySelector("a").getAttribute("href"), "https://example.com/a?x=1&y=2");
    assert.equal(normal.querySelector("strong").textContent, "bold");
    normal.innerHTML=h.t.md("[IPv6](http://[::1]:8080/a?key[]=value)");
    assert.equal(normal.querySelector("a").getAttribute("href"), "http://[::1]:8080/a?key%5B%5D=value");
  } finally { h.close(); }
});

test("long history yields to UI work and a superseded render cannot publish", async () => {
  const h=await harness();
  try {
    const items=Array.from({length:160},(_,i)=>({type:"agent_message",turnId:"turn-"+i,text:"## Row "+i+"\n\n**content**"}));
    h.routes.set("GET /api/threads/large/items",()=>response({items}));
    const view=h.t.getView("large");
    let yielded=false;
    h.w.setTimeout(()=>{yielded=view.loading && !view.loaded;},0);
    await h.t.loadHistory(view);
    assert.equal(yielded,true);
    assert.equal(view.node.querySelectorAll(".msg-row").length,160);
    assert.equal(view.node.querySelectorAll("h2")[159].textContent,"Row 159");
    const stale=h.t.getView("stale-render");
    h.routes.set("GET /api/threads/stale-render/items",()=>response({items}));
    const pending=h.t.loadHistory(stale);
    h.w.setTimeout(()=>{stale.revision++;},0);
    await pending;
    assert.equal(stale.loaded,false);
    assert.equal(stale.node.querySelectorAll(".msg-row").length,0);
  } finally { h.close(); }
});

test("list refresh reuses buttons and preserves focused search/navigation targets", async () => {
  const h=await harness();
  try {
    const first=h.$(".t-item");first.focus();
    h.t.renderThreads();
    assert.equal(h.$(".t-item"),first);
    assert.equal(h.w.document.activeElement,first);
    h.t.store.threads.reverse();h.t.renderThreads();
    assert.equal(h.w.document.activeElement,first);
    assert.equal(h.$("#thread-list").lastChild,first.parentNode);
    h.t.store.threads=[];h.t.renderThreads();
    assert.equal(h.$(".t-empty").textContent,"暂无会话");
  } finally { h.close(); }
});

test("telemetry and background uploads do not rebuild focused attachment controls", async () => {
  const h=await harness();
  try {
    uploadRoutes(h);
    h.t.addFiles([new h.w.File(["data"],"focus.txt")]);await settle();
    const card=h.$(".attachment-draft"),remove=h.$(".attachment-remove");
    remove.focus();h.t.renderAttachments();
    assert.equal(h.$(".attachment-draft"),card);
    assert.equal(h.w.document.activeElement,remove);
    await h.t.refreshTelemetry();await settle();
    assert.equal(h.$(".attachment-draft"),card);
    assert.equal(h.w.document.activeElement,remove);
    remove.click();await settle();
    assert.equal(h.$("#attachments").hidden,true);
  } finally { h.close(); }
});

test("bootstrap model configuration works with Codex down, preserves edits and never stores API keys in the browser", async () => {
  const h = await harness({state:"dead"});
  try {
    const setup = {model:{configured:false,model:"",baseUrl:"",keySet:false,revision:0},codex:{modelMessage:"尚未验证模型调用"},
      network:{available:false,phase:"idle",devices:[]}};
    h.routes.set("GET /api/settings", async()=>response(setup));
    h.$("#btn-settings").click(); await settle();
    assert.equal(h.$("#panel-general").hidden,false);
    assert.match(h.$("#ready-model").textContent,/尚未配置/);
    assert.equal(h.$("#btn-save-model").disabled,false);
    h.$("#model-name").value="local-model";
    h.$("#model-name").dispatchEvent(new h.w.Event("input",{bubbles:true}));
    h.$("#model-url").value="http://localhost:8000/v1";
    h.$("#model-key").value="fixture-secret";
    h.t.applyTelemetry({model:{configured:false},modem:{available:false}});
    assert.equal(h.$("#model-name").value,"local-model");
    h.routes.set("POST /api/settings/model",async opts=>{
      assert.equal(opts.headers["X-GW-Setup"],"1");
      const req=JSON.parse(opts.body); assert.equal(req.apiKey,"fixture-secret");
      return response({...req,apiKey:undefined,revision:1,configured:true,keySet:true,restartQueued:true});
    });
    await h.$("#model-form").onsubmit({preventDefault(){}}); await settle();
    assert.equal(h.$("#model-key").value,"");
    assert.match(h.$("#model-result").textContent,/已保存/);
    assert.doesNotMatch(JSON.stringify(h.t.diagnosticSnapshot()),/fixture-secret/);
    assert.doesNotMatch(JSON.stringify(Object.entries(h.w.localStorage)),/fixture-secret/);
    assert.equal(h.calls.filter(c=>c.key==="POST /api/threads").length,0);
  } finally {h.close();}
});
function modelSaveSettings(changes={}) {
  return {model:{configured:true,model:'initial-model',baseUrl:'https://provider.test/v1',keySet:true,
    keyless:false,revision:7,source:'gateway',...changes},modelTest:{checkedAt:0,busy:false},
    network:{available:true,phase:'idle',devices:[]},codex:{}};
}
async function openModelSaveSettings(h,data) {
  h.routes.set('GET /api/settings',()=>response(data));
  h.$('#btn-settings').click();await settle();h.$('#tab-ai').click();await settle();
}
const modelSaveInput = (h,id,value) => {
  h.$('#'+id).value=value;h.$('#'+id).dispatchEvent(new h.w.Event('input',{bubbles:true}));
};
const submitModelSave = h => h.$('#model-form').onsubmit({preventDefault(){}});
const refreshModelSaveSettings = h => h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});

test("model save: inputs stay locked across refreshes and language changes",async()=>{
  for(const keyless of [false,true]) {
    const h=await harness();try{
      const data=modelSaveSettings({keyless,keySet:!keyless});await openModelSaveSettings(h,data);
      modelSaveInput(h,'model-name','submitted-model');modelSaveInput(h,'model-url','https://saved.test/v1');
      if(!keyless) modelSaveInput(h,'model-key','fixture-model-save-key');
      const post=deferred();let body;
      h.routes.set('POST /api/settings/model',opts=>{body=JSON.parse(opts.body);return post.promise;});
      const saving=submitModelSave(h);
      const assertLocked=()=>{
        for(const id of ['model-name','model-url','model-key','model-keyless']) assert.equal(h.$('#'+id).disabled,true,id);
        assert.equal(h.$('#btn-save-model').disabled,true);assert.equal(h.$('#btn-test-model').disabled,true);
      };
      assertLocked();h.$('#model-keyless').click();assert.equal(h.$('#model-keyless').checked,keyless);
      h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000});await refreshModelSaveSettings(h);assertLocked();
      await h.t.setLanguage('en',true);assertLocked();await h.t.setLanguage('zh',true);
      assert.equal(h.$('#model-name').value,'submitted-model');assert.equal(h.$('#model-url').value,'https://saved.test/v1');
      h.$('#btn-save-model').click();await submitModelSave(h);
      assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/model').length,1);
      assert.equal(body.revision,7);assert.equal(body.keyless,keyless);
      const next=modelSaveSettings({model:body.model,baseUrl:body.baseUrl,revision:8,keyless,keySet:!keyless,restartQueued:true});
      h.routes.set('GET /api/settings',()=>response(next));post.resolve(response(next.model));await saving;
      assert.equal(h.$('#model-name').value,'submitted-model');assert.equal(h.$('#model-url').value,'https://saved.test/v1');
      for(const id of ['model-name','model-url','model-keyless']) assert.equal(h.$('#'+id).disabled,false);
      assert.equal(h.$('#model-key').disabled,keyless);assert.equal(h.$('#model-key').value,'');
      assert.equal(h.t.store.modelDirty,false);assert.equal(h.$('#btn-save-model').disabled,false);
      assert.doesNotMatch(JSON.stringify(h.t.diagnosticSnapshot()),/fixture-model-save-key/);
      assert.doesNotMatch(JSON.stringify(Object.entries(h.w.localStorage)),/fixture-model-save-key/);
    }finally{h.close();}
  }
});

test("model save: refreshed revisions block an old draft until explicitly reloaded",async()=>{
  const h=await harness();try{
    await openModelSaveSettings(h,modelSaveSettings());modelSaveInput(h,'model-name','local-draft');
    modelSaveInput(h,'model-key','fixture-conflict-draft-key');
    const external=modelSaveSettings({model:'external-model',revision:8});h.routes.set('GET /api/settings',()=>response(external));
    await refreshModelSaveSettings(h);
    assert.equal(h.$('#model-name').value,'local-draft');assert.equal(h.$('#model-key').value,'fixture-conflict-draft-key');
    assert.equal(h.$('#btn-save-model').disabled,true);assert.equal(h.$('#btn-reload-model').hidden,false);
    assert.equal(h.$('#model-conflict-note').hidden,false);assert.match(h.$('#model-conflict-note').textContent,/草稿已保留.*替换草稿/);
    modelSaveInput(h,'model-name','newer-local-draft');await submitModelSave(h);h.$('#btn-save-model').click();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/model').length,0);
    await h.t.setLanguage('en',true);
    assert.match(h.$('#model-conflict-note').textContent,/draft is preserved.*Reloading replaces the draft/);
    assert.equal(h.$('#btn-reload-model').textContent,'Reload configuration');
    assert.equal(h.$('#model-key').value,'fixture-conflict-draft-key');await h.t.setLanguage('zh',true);
    await h.$('#btn-reload-model').onclick();
    assert.equal(h.$('#model-name').value,'external-model');assert.equal(h.$('#model-key').value,'');
    assert.equal(h.$('#btn-reload-model').hidden,true);assert.equal(h.$('#model-conflict-note').hidden,true);
    assert.equal(h.t.store.modelDirty,false);
    modelSaveInput(h,'model-name','reviewed-model');
    h.routes.set('POST /api/settings/model',opts=>{
      const body=JSON.parse(opts.body);assert.equal(body.revision,8);assert.equal(body.model,'reviewed-model');
      return response({...external.model,model:body.model,revision:9,restartQueued:true});
    });
    await submitModelSave(h);assert.equal(h.t.store.setup.model.revision,9);assert.match(h.$('#model-result').textContent,/已保存/);
  }finally{h.close();}
});

test("model save: a server conflict preserves credentials and blocks blind retries",async()=>{
  const h=await harness();try{
    await openModelSaveSettings(h,modelSaveSettings());modelSaveInput(h,'model-name','pending-model');
    modelSaveInput(h,'model-key','fixture-server-conflict-key');
    h.routes.set('POST /api/settings/model',opts=>{
      assert.equal(JSON.parse(opts.body).revision,7);return response({error:'fixture model conflict'},409);
    });
    await submitModelSave(h);assert.equal(h.$('#btn-save-model').disabled,true);
    assert.equal(h.$('#btn-reload-model').hidden,false);assert.equal(h.$('#model-name').value,'pending-model');
    assert.equal(h.$('#model-key').value,'fixture-server-conflict-key');assert.match(h.$('#model-result').textContent,/fixture model conflict/);
    modelSaveInput(h,'model-name','still-pending');h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000});
    await submitModelSave(h);assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/model').length,1);
    const external=modelSaveSettings({model:'external-model',revision:8});h.routes.set('GET /api/settings',()=>response(external));
    await h.$('#btn-reload-model').onclick();assert.equal(h.$('#model-name').value,'external-model');
    assert.equal(h.$('#model-key').value,'');modelSaveInput(h,'model-name','explicitly-reviewed');
    h.routes.set('POST /api/settings/model',opts=>{
      assert.equal(JSON.parse(opts.body).revision,8);return response({...external.model,model:'explicitly-reviewed',revision:9,restartQueued:true});
    });
    await submitModelSave(h);assert.equal(h.$('#btn-save-model').disabled,false);assert.equal(h.t.store.setup.model.revision,9);
  }finally{h.close();}
});

test("model save: old reads before or during a save cannot restore old model values",async()=>{
  for(const timing of ['before','during']) for(const completion of ['after','during']) {
    const h=await harness();try{
      const data=modelSaveSettings();await openModelSaveSettings(h,data);modelSaveInput(h,'model-name','newly-saved-model');
      const get=deferred(),post=deferred();let checking,body;
      h.routes.set('GET /api/settings',()=>get.promise);
      if(timing==='before') {checking=refreshModelSaveSettings(h);await settle();}
      h.routes.set('POST /api/settings/model',opts=>{body=JSON.parse(opts.body);return post.promise;});
      const saving=submitModelSave(h);
      if(timing==='during') {checking=refreshModelSaveSettings(h);await settle();}
      assert.equal(h.t.store.setupLoading,true);
      const next=modelSaveSettings({model:body.model,revision:8,restartQueued:true});
      const old={...data,network:{...data.network,marker:'read result'},modelTest:{checkedAt:1700000000,revision:7,status:'ok',message:'obsolete probe'}};
      h.routes.set('GET /api/settings',()=>response(next));
      if(completion==='during') {get.resolve(response(old));await checking;assert.equal(h.$('#model-name').disabled,true);}
      post.resolve(response(next.model));await saving;
      if(completion==='after') {get.resolve(response(old));await checking;}
      assert.equal(h.t.store.setup.model.revision,8);assert.equal(h.$('#model-name').value,'newly-saved-model');
      assert.equal(h.t.store.setup.network.marker,'read result','unrelated settings still refresh');
      assert.doesNotMatch(h.$('#model-test-result').textContent,/obsolete probe/);assert.match(h.$('#model-result').textContent,/已保存/);
      assert.equal(h.$('#btn-save-model').disabled,false);
    }finally{h.close();}
  }
});

test("model save: partial and stale telemetry cannot overwrite model settings or draft revisions",async()=>{
  const h=await harness();try{
    const data=modelSaveSettings();await openModelSaveSettings(h,data);modelSaveInput(h,'model-name','saved-eight');
    h.t.applyTelemetry({model:{configured:false},modem:{available:false}});
    assert.equal(h.t.store.setup.model.revision,7);assert.equal(h.$('#btn-save-model').disabled,false);
    const post=deferred();h.routes.set('POST /api/settings/model',opts=>{
      assert.equal(JSON.parse(opts.body).revision,7);return post.promise;
    });
    const saving=submitModelSave(h),saved=modelSaveSettings({model:'saved-eight',revision:8,restartQueued:true});
    h.t.applyTelemetry({...h.t.store.deviceStatus,model:data.model});
    assert.equal(h.$('#model-name').disabled,true);assert.equal(h.$('#model-name').value,'saved-eight');
    post.resolve(response(saved.model));await saving;
    h.t.applyTelemetry({...h.t.store.deviceStatus,model:data.model});
    assert.equal(h.t.store.setup.model.revision,8);assert.equal(h.$('#model-name').value,'saved-eight');
    assert.match(h.$('#model-result').textContent,/已保存/);
    const nine=modelSaveSettings({model:'external-nine',revision:9});
    h.t.applyTelemetry({...h.t.store.deviceStatus,model:nine.model});
    assert.equal(h.t.store.setup.model.revision,9);assert.equal(h.$('#model-name').value,'external-nine');
    assert.equal(h.$('#model-result').textContent,'');modelSaveInput(h,'model-name','local-draft-from-nine');
    const ten=modelSaveSettings({model:'external-ten',revision:10});
    h.t.applyTelemetry({...h.t.store.deviceStatus,model:ten.model});
    assert.equal(h.$('#model-name').value,'local-draft-from-nine');assert.equal(h.$('#btn-save-model').disabled,true);
    await submitModelSave(h);assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/model').length,1);
    const get=deferred();h.routes.set('GET /api/settings',()=>get.promise);
    const checking=refreshModelSaveSettings(h);await settle();assert.equal(h.t.store.setupLoading,true);
    const eleven=modelSaveSettings({model:'external-eleven',revision:11});
    h.t.applyTelemetry({...h.t.store.deviceStatus,model:eleven.model});
    get.resolve(response(ten));await checking;
    assert.equal(h.t.store.setup.model.revision,11);assert.equal(h.$('#model-name').value,'local-draft-from-nine');
    assert.equal(h.$('#btn-save-model').disabled,true);assert.equal(h.$('#btn-reload-model').hidden,false);
  }finally{h.close();}
});

test("model reload: failed reads keep the draft and late background reads cannot undo recovery",async()=>{
  const h=await harness();try{
    await openModelSaveSettings(h,modelSaveSettings());modelSaveInput(h,'model-name','recoverable-draft');
    modelSaveInput(h,'model-key','fixture-reload-draft-key');
    const external=modelSaveSettings({model:'external-eight',revision:8});h.routes.set('GET /api/settings',()=>response(external));
    await refreshModelSaveSettings(h);assert.equal(h.$('#btn-save-model').disabled,true);
    h.routes.set('GET /api/settings',()=>{throw new TypeError('fixture reload failure');});
    await h.$('#btn-reload-model').onclick();
    assert.equal(h.$('#model-name').value,'recoverable-draft');assert.equal(h.$('#model-key').value,'fixture-reload-draft-key');
    assert.equal(h.t.store.modelDirty,true);assert.equal(h.$('#btn-save-model').disabled,true);
    assert.equal(h.$('#btn-reload-model').disabled,false);assert.match(h.$('#model-result').textContent,/fixture reload failure/);
    const oldRead=deferred(),reloadRead=deferred();let reads=0;
    h.routes.set('GET /api/settings',()=>++reads===1 ? oldRead.promise : reloadRead.promise);
    const checking=refreshModelSaveSettings(h);await settle();const reloading=h.$('#btn-reload-model').onclick();
    assert.equal(h.$('#btn-reload-model').disabled,true);
    for(const id of ['model-name','model-url','model-key','model-keyless']) assert.equal(h.$('#'+id).disabled,true);
    await h.$('#btn-reload-model').onclick();assert.equal(reads,2);
    const latest=modelSaveSettings({model:'external-nine',revision:9});h.routes.set('GET /api/settings',()=>response(latest));
    reloadRead.resolve(response(latest));await reloading;oldRead.resolve(response(external));await checking;
    assert.equal(h.t.store.setup.model.revision,9);assert.equal(h.$('#model-name').value,'external-nine');
    assert.equal(h.$('#model-key').value,'');assert.equal(h.$('#btn-save-model').disabled,false);
    assert.equal(h.$('#btn-reload-model').hidden,true);assert.equal(h.$('#model-result').textContent,'');
  }finally{h.close();}
});

test("model save: failed requests unlock inputs and preserve private drafts for retry",async()=>{
  for(const status of [507,0]) {
    const h=await harness();try{
      const data=modelSaveSettings();await openModelSaveSettings(h,data);modelSaveInput(h,'model-name','retry-draft');
      modelSaveInput(h,'model-key','fixture-save-retry-key');
      h.routes.set('POST /api/settings/model',()=>{
        if(!status) throw new TypeError('fixture save disconnect');return response({error:'fixture save failure'},status);
      });
      await submitModelSave(h);await refreshModelSaveSettings(h);
      assert.equal(h.$('#model-name').value,'retry-draft');assert.equal(h.$('#model-key').value,'fixture-save-retry-key');
      assert.equal(h.t.store.modelDirty,true);assert.equal(h.$('#btn-save-model').disabled,false);
      for(const id of ['model-name','model-url','model-key','model-keyless']) assert.equal(h.$('#'+id).disabled,false);
      assert.match(h.$('#model-result').textContent,/fixture save/);
      assert.doesNotMatch(JSON.stringify(h.t.diagnosticSnapshot()),/fixture-save-retry-key/);
      assert.doesNotMatch(JSON.stringify(Object.entries(h.w.localStorage)),/fixture-save-retry-key/);
      modelSaveInput(h,'model-name','updated-retry');
      h.routes.set('POST /api/settings/model',opts=>{
        const body=JSON.parse(opts.body);assert.equal(body.revision,7);assert.equal(body.apiKey,'fixture-save-retry-key');
        return response({...data.model,model:body.model,revision:8,restartQueued:!!status});
      });
      await submitModelSave(h);assert.equal(h.$('#model-key').value,'');assert.equal(h.t.store.modelDirty,false);
      assert.equal(h.$('#model-name').value,'updated-retry');assert.match(h.$('#model-result').textContent,status ? /已保存并请求重连/ : /已保存，但未能请求 Codex 重连/);
    }finally{h.close();}
  }
});

test("network setup displays a rollback countdown, requires confirmation and keeps edited fields on refresh", async () => {
  const h=await harness();
  try {
    const net={available:true,phase:"idle",devices:[{name:"eth0",kind:"wired",state:100,current:{known:true,supported:true,method:"auto",dns:[]}},{name:"wlan0",kind:"wifi",state:30,current:{known:true,supported:true,method:"auto",dns:[]}}]};
    h.routes.set("GET /api/settings",async()=>response({model:{revision:0},network:net}));
    h.$("#btn-settings").click(); await settle();
    h.$("#network-wifi-devices button").click();
    assert.equal(h.$("#network-wifi").hidden,false);
    h.$("#network-ssid").value="Test Network";
    h.$("#network-password").value="test-password"; h.$("#network-password").dispatchEvent(new h.w.Event("input",{bubbles:true}));
    h.routes.set("POST /api/settings/network/apply",async opts=>{
      assert.equal(opts.headers["X-GW-Setup"],"1");
      assert.equal(JSON.parse(opts.body).ssid,"Test Network");
      return response({...net,phase:"confirm",remainingSec:85,canConfirm:false,message:"正在连接",actionId:3});
    });
    await h.$("#network-form").onsubmit({preventDefault(){}}); await settle();
    assert.equal(h.$("#btn-confirm-network").disabled,true);
    assert.equal(h.$("#network-countdown").hidden,false);
    assert.match(h.$("#network-countdown").textContent,/剩余 85 秒，未确认将撤销本次修改/);
    assert.doesNotMatch(h.$("#network-result").textContent,/剩余 85 秒/);
    assert.equal(h.$("#network-ssid").value,"Test Network");
    assert.equal(h.$("#network-password").value,"");
    assert.equal(h.calls.filter(c=>c.key==="POST /api/settings/network/confirm").length,0);
    assert.equal(h.$("#btn-apply-network").disabled,true);
  } finally {h.close();}
});

test("connected Wi-Fi can be disconnected after confirmation and reconnected from the same row", async () => {
  const h=await harness();
  try {
    const wifi={name:"wlan0",kind:"wifi",state:100,canDisconnect:true,current:{known:true,supported:true,ssid:"Office",revision:"wifi-1",method:"auto"}};
    const net={available:true,phase:"idle",devices:[wifi]};
    h.routes.set("GET /api/settings",()=>response({network:net}));
    h.$("#btn-settings").click();await settle();
    const buttons=()=>Array.from(h.$("#network-wifi-devices").querySelectorAll("button"));
    const disconnect=()=>buttons().find(b=>b.textContent==="断开 Wi-Fi");
    let accepted=false,calls=0;
    h.w.confirm=msg=>{assert.match(msg,/Office/);return accepted;};
    h.routes.set("POST /api/settings/network/disconnect",opts=>{
      const cmd=JSON.parse(opts.body);assert.equal(cmd.interface,"wlan0");assert.equal(cmd.baseRevision,"wifi-1");
      assert.match(cmd.requestId,/^[0-9a-f]{32}$/);calls++;
      return response({...net,phase:"applying",disconnect:true,requestId:cmd.requestId,interface:"wlan0",message:"正在断开 Wi-Fi…"});
    });
    disconnect().click();await settle();assert.equal(calls,0);
    accepted=true;disconnect().click();await settle();assert.equal(calls,1);
    assert.equal(h.$("#network-countdown").hidden,true);assert.equal(h.$("#btn-confirm-network").hidden,true);
    wifi.state=30;wifi.canDisconnect=false;
    h.t.store.setup.network={...net,phase:"saved",disconnect:true,message:"Wi-Fi 已断开，连接配置已保留。"};
    h.t.syncSettings();
    assert.equal(disconnect(),undefined);assert.equal(buttons()[0].textContent,"连接");
  } finally {h.close();}
});

test("unplugged Ethernet displays the saved profile and saves without an activation countdown", async () => {
  const h=await harness();
  try {
    const current={offline:true,profile:"primary",known:true,supported:true,method:"manual",address:"192.168.88.222",prefix:24,gateway:"192.168.88.1",revision:"offline-1"};
    const net={available:true,phase:"idle",devices:[{name:"eth1",kind:"wired",state:20,current}]};
    h.routes.set("GET /api/settings",()=>response({network:net}));
    h.$("#btn-settings").click();await settle();
    assert.match(h.$("#network-wired-devices").textContent,/primary.*192\.168\.88\.222\/24/);
    h.$("#network-wired-devices button").click();
    assert.equal(h.$("#network-gateway").value,"192.168.88.1");
    assert.equal(h.$("#network-apply-note").hidden,true);
    const button=h.$("#btn-apply-network");assert.equal(button.disabled,true);
    assert.equal(button.textContent,"保存离线配置");
    const input=h.$("#network-address");input.value="192.168.88.223";input.dispatchEvent(new h.w.Event("input",{bubbles:true}));
    let body;
    h.routes.set("POST /api/settings/network/apply",opts=>{
      body=JSON.parse(opts.body);return response({...net,offline:true,phase:"applying",requestId:body.requestId});
    });
    button.click();await settle();
    assert.equal(body.address,input.value);assert.equal(body.baseRevision,"offline-1");
    assert.equal(h.$("#network-countdown").hidden,true);assert.equal(h.$("#btn-confirm-network").hidden,true);
  } finally {h.close();}
});

test("network editing starts with effective settings, blocks unchanged values and detects conflicts", async () => {
  const h=await harness();
  try {
    const net={available:true,phase:'idle',devices:[{name:'eth0',kind:'wired',state:100,current:{known:true,supported:true,method:'manual',address:'192.0.2.7',prefix:23,gateway:'192.0.2.1',dns:['192.0.2.2']}}]};
    h.routes.set('GET /api/settings',()=>response({network:net}));h.$('#btn-settings').click();await settle();
    assert.equal(h.$('#network-form').hidden,true);assert.match(h.$('#network-wired-devices').textContent,/192.0.2.7/);
    h.$('#network-wired-devices button').click();
    assert.equal(h.$('#network-method').value,'manual');assert.equal(h.$('#network-prefix').value,'23');assert.equal(h.$('#network-dns').value,'192.0.2.2');
    assert.equal(h.$('#btn-apply-network').disabled,true);
    const address=h.$('#network-address');address.value='192.0.2.9';address.dispatchEvent(new h.w.Event('input',{bubbles:true}));
    assert.equal(h.$('#btn-apply-network').disabled,false);
    address.value='192.0.2.7';address.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(h.$('#btn-apply-network').disabled,true);
    address.value='192.0.2.9';net.devices[0].current.gateway='192.0.2.3';h.t.syncSettings();
    assert.equal(address.value,'192.0.2.9');assert.equal(h.$('#btn-apply-network').disabled,true);assert.match(h.$('#network-change-hint').textContent,/当前配置已变化/);
    h.$('#btn-cancel-network-edit').click();assert.equal(h.$('#network-form').hidden,true);h.$('#network-wired-devices button').click();assert.equal(h.$('#network-gateway').value,'192.0.2.3');
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/network/apply').length,0);
  }finally{h.close();}
});
function eth0Network(changes={}) {
  return {available:true,phase:'idle',actionId:5,canConfirm:false,devices:[{name:'eth0',kind:'wired',state:100,
    current:{known:true,supported:true,method:'manual',purpose:'internet',address:'192.0.2.7',prefix:24,gateway:'192.0.2.1',dns:['192.0.2.2']}}],...changes};
}
async function openEth0Settings(h,network,edit=true) {
  h.routes.set('GET /api/settings',()=>response({network}));
  h.$('#btn-settings').click();await settle();h.$('#tab-network').click();await settle();
  if(edit) {
    h.$('#network-wired-devices button').click();
    h.$('#network-address').value='192.0.2.9';h.$('#network-address').dispatchEvent(new h.w.Event('input',{bubbles:true}));
  }
}
const refreshNetworkSettings = async h => {
  h.w.document.dispatchEvent(new h.w.Event('visibilitychange'));await settle();
};

test("ETH0 DHCP ignores hidden invalid static fields and preserves the manual draft",async()=>{
  const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
    await openEth0Settings(h,eth0Network());
    const prefix=h.$('#network-prefix'),method=h.$('#network-method'),form=h.$('#network-form');
    prefix.value='33';prefix.dispatchEvent(new h.w.Event('input',{bubbles:true}));
    assert.equal(form.checkValidity(),false);
    method.value='auto';method.dispatchEvent(new h.w.Event('change',{bubbles:true}));
    h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000});
    assert.equal(h.$('#network-static').hidden,true);
    for(const id of ['address','prefix','gateway']) assert.equal(h.$('#network-'+id).disabled,true);
    assert.equal(prefix.willValidate,false);assert.equal(form.checkValidity(),true);
    assert.equal(h.$('#btn-apply-network').disabled,false);
    method.value='manual';method.dispatchEvent(new h.w.Event('change',{bubbles:true}));
    assert.equal(prefix.value,'33');assert.equal(prefix.disabled,false);assert.equal(form.checkValidity(),false);
    prefix.value='';assert.equal(prefix.validity.valueMissing,true);
    method.value='auto';method.dispatchEvent(new h.w.Event('change',{bubbles:true}));
    const pending=deferred();
    h.routes.set('POST /api/settings/network/apply',opts=>{
      const body=JSON.parse(opts.body);assert.equal(body.interface,'eth0');assert.equal(body.method,'auto');
      assert.equal(body.prefix,24);assert.equal(body.address,'');assert.equal(body.gateway,'');return pending.promise;
    });
    h.$('#btn-apply-network').click();await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/network/apply').length,1);
    pending.resolve(response(eth0Network({phase:'applying',actionId:6,interface:'eth0',message:'正在应用此接口设置'})));await settle();
  }finally{h.close();}
});

test("ETH0 apply stays locked when old terminal polls arrive during the request",async()=>{
  for(const phase of ['saved','error']) {
    const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
      const old=eth0Network({phase});await openEth0Settings(h,old);
      const get=deferred(),post=deferred();h.routes.set('GET /api/settings',()=>get.promise);
      await refreshNetworkSettings(h);assert.equal(h.t.store.setupLoading,true);
      h.routes.set('POST /api/settings/network/apply',()=>post.promise);
      const applying=h.$('#network-form').onsubmit({preventDefault(){}});
      get.resolve(response({network:old}));await settle();
      h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000});
      assert.equal(h.$('#btn-apply-network').disabled,true);
      assert.equal(h.$('#network-address').disabled,true);assert.ok(h.t.store.networkAttemptUntil>Date.now());
      h.$('#btn-apply-network').click();await h.$('#network-form').onsubmit({preventDefault(){}});
      assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/network/apply').length,1);
      const next={...old,phase:'applying',actionId:6,interface:'eth0'};
      h.routes.set('GET /api/settings',()=>response({network:next}));post.resolve(response(next));await applying;
      assert.equal(h.t.store.setup.network.actionId,6);
    }finally{h.close();}
  }
});

test("ETH0 completed writes cannot be overwritten by polls started before or during them",async()=>{
  for(const action of ['apply','confirm','cancel']) for(const timing of ['before','during']) {
    const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
      const old=eth0Network(action==='apply' ? {} : {phase:'confirm',interface:'eth0',canConfirm:true,remainingSec:70,message:'等待确认'});
      await openEth0Settings(h,old,action==='apply');
      const get=deferred(),post=deferred();h.routes.set('GET /api/settings',()=>get.promise);
      if(timing==='before') await refreshNetworkSettings(h);
      h.routes.set('POST /api/settings/network/'+action,()=>post.promise);
      const writing=action==='apply' ? h.$('#network-form').onsubmit({preventDefault(){}})
        : h.$('#btn-'+action+'-network').onclick({currentTarget:h.$('#btn-'+action+'-network')});
      if(timing==='during') await refreshNetworkSettings(h);
      const next={...old,phase:action==='apply' ? 'confirm' : action==='confirm' ? 'saved' : 'error',
        actionId:action==='apply' ? 6 : 5,interface:'eth0',canConfirm:action==='apply',message:'new '+action+' result'};
      h.routes.set('GET /api/settings',()=>response({network:next,model:{revision:42}}));
      post.resolve(response(next));await writing;
      get.resolve(response({network:old,model:{revision:42}}));await settle();
      assert.equal(h.t.store.setup.network.phase,next.phase);assert.equal(h.t.store.setup.network.actionId,next.actionId);
      assert.match(h.$('#network-result').textContent,new RegExp('new '+action+' result'));
      assert.equal(h.$('#btn-confirm-network').hidden,action!=='apply');
      assert.equal(h.t.store.setup.model.revision,42,'unrelated settings still refresh');
    }finally{h.close();}
  }
});

test("ETH0 lost apply replies remain uncertain until its exact request is observed",async()=>{
  const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
    const old=eth0Network({phase:'saved'});await openEth0Settings(h,old);
    let requestId;
    h.routes.set('POST /api/settings/network/apply',opts=>{
      requestId=JSON.parse(opts.body).requestId;
      assert.match(requestId,/^[a-f0-9]{32}$/);
      throw new TypeError('Failed to fetch');
    });
    await h.$('#network-form').onsubmit({preventDefault(){}});
    await refreshNetworkSettings(h);
    assert.ok(h.t.store.networkAttemptUntil>Date.now());assert.equal(h.$('#btn-apply-network').disabled,true);
    assert.match(h.$('#network-result').textContent,/接口最新状态未知/);
    assert.match(h.$('#network-confirm-title').textContent,/eth0/);
    const pending={...old,phase:'confirm',interface:'eth0',actionId:'new-action',
      canConfirm:true,remainingSec:65,message:'此接口已激活，等待确认保留'};
    h.routes.set('GET /api/settings',()=>response({network:{...pending,interface:'eth1',requestId:'another-tab'}}));
    await refreshNetworkSettings(h);
    assert.ok(h.t.store.networkAttemptUntil>Date.now());
    assert.equal(h.$('#btn-confirm-network').disabled,true);
    assert.match(h.$('#network-confirm-title').textContent,/eth0/);
    assert.match(h.$('#network-result').textContent,/接口最新状态未知/);
    h.routes.set('GET /api/settings',()=>response({network:{...pending,requestId}}));
    await refreshNetworkSettings(h);
    assert.equal(h.t.store.networkAttemptUntil,0);assert.equal(h.$('#btn-confirm-network').disabled,false);
    assert.doesNotMatch(h.$('#network-result').textContent,/接口最新状态未知/);
  }finally{h.close();}
});

test("ETH0 accepts a matching snapshot before the apply response and ignores its late result",async()=>{
  const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
    const old=eth0Network({phase:'saved'});old.devices[0].current.revision='fixture-base';
    await openEth0Settings(h,old);
    const post=deferred();
    let submitted;
    h.routes.set('POST /api/settings/network/apply',opts=>{submitted=JSON.parse(opts.body);return post.promise;});
    const writing=h.$('#network-form').onsubmit({preventDefault(){}});
    assert.equal(submitted.baseRevision,'fixture-base');
    const pending={...old,phase:'confirm',interface:'eth0',actionId:'snapshot-action',requestId:submitted.requestId,
      canConfirm:true,remainingSec:65};
    h.routes.set('GET /api/settings',()=>response({network:pending}));
    await refreshNetworkSettings(h);
    assert.equal(h.$('#btn-confirm-network').disabled,false);
    assert.equal(h.t.store.setup.network.actionId,pending.actionId);
    post.resolve(response({...pending,phase:'applying',canConfirm:false}));
    await writing;
    assert.equal(h.t.store.setup.network.phase,'confirm');
    assert.equal(h.$('#btn-confirm-network').disabled,false);
  }finally{h.close();}
});

test("ETH0 confirm and cancel stay locked across telemetry and settings polling",async()=>{
  for(const action of ['confirm','cancel']) {
    const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
      const net=eth0Network({phase:'confirm',interface:'eth0',canConfirm:true,remainingSec:70,message:'等待确认'});
      await openEth0Settings(h,net,false);
      const post=deferred();h.routes.set('POST /api/settings/network/'+action,opts=>{
        assert.deepEqual(JSON.parse(opts.body),{actionId:5});return post.promise;
      });
      const button=h.$('#btn-'+action+'-network'),writing=button.onclick({currentTarget:button});
      h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000});await refreshNetworkSettings(h);
      for(const other of ['confirm','cancel']) {
        const control=h.$('#btn-'+other+'-network');assert.equal(control.disabled,true);control.click();
        await control.onclick({currentTarget:control});
      }
      assert.equal(h.calls.filter(c=>/POST \/api\/settings\/network\/(confirm|cancel)$/.test(c.key)).length,1);
      const next={...net,phase:action==='confirm' ? 'saved' : 'error',canConfirm:false,message:'操作已完成'};
      h.routes.set('GET /api/settings',()=>response({network:next}));post.resolve(response(next));
      await writing;assert.equal(h.$('#btn-confirm-network').hidden,true);assert.equal(h.$('#btn-cancel-network').hidden,true);
    }finally{h.close();}
  }
});

test("ETH0 request errors survive telemetry and unchanged status and permit explicit retries",async()=>{
  for(const action of ['apply','confirm','cancel']) {
    const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
      const net=eth0Network(action==='apply' ? {phase:'saved'} : {phase:'confirm',interface:'eth0',canConfirm:true,remainingSec:70,message:'等待确认'});
      await openEth0Settings(h,net,action==='apply');
      const submit=()=>action==='apply' ? h.$('#network-form').onsubmit({preventDefault(){}})
        : h.$('#btn-'+action+'-network').onclick({currentTarget:h.$('#btn-'+action+'-network')});
      h.routes.set('POST /api/settings/network/'+action,()=>response({error:'fixture network action failure'},503));
      await submit();h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000});await refreshNetworkSettings(h);
      assert.equal(h.$('#network-result').textContent,'fixture network action failure');
      await h.t.setLanguage('en',true);assert.equal(h.$('#network-result').textContent,'fixture network action failure');
      await h.t.setLanguage('zh',true);
      const button=h.$(action==='apply' ? '#btn-apply-network' : '#btn-'+action+'-network');assert.equal(button.disabled,false);
      if(action==='apply') {assert.equal(h.$('#network-address').value,'192.0.2.9');assert.equal(h.$('#network-form').hidden,false);}
      h.routes.set('POST /api/settings/network/'+action,()=>response({...net,phase:action==='apply' ? 'confirm' : 'saved',
        actionId:action==='apply' ? 6 : 5,interface:'eth0',canConfirm:action==='apply',message:'成功处理此接口设置'}));
      await submit();assert.match(h.$('#network-result').textContent,/成功处理此接口设置/);
      assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/network/'+action).length,2);
    }finally{h.close();}
  }
});

test("ETH0 interrupted confirmation waits for fresh status before allowing another action",async()=>{
  const h=await harness({gatewayUrl:'http://192.0.2.7/'});try{
    const net=eth0Network({phase:'confirm',interface:'eth0',canConfirm:true,remainingSec:70,message:'等待确认'});
    await openEth0Settings(h,net,false);
    h.routes.set('POST /api/settings/network/confirm',()=>{throw new TypeError('Failed to fetch');});
    const button=h.$('#btn-confirm-network');await button.onclick({currentTarget:button});
    h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000});
    assert.match(h.$('#network-result').textContent,/接口最新状态未知/);
    assert.equal(button.disabled,true);assert.equal(h.$('#btn-cancel-network').disabled,true);
    const get=deferred();h.routes.set('GET /api/settings',()=>get.promise);await refreshNetworkSettings(h);
    assert.equal(button.disabled,true);get.resolve(response({network:net}));await settle();
    assert.equal(button.disabled,false);assert.equal(h.$('#btn-cancel-network').disabled,false);
    assert.match(h.$('#network-result').textContent,/等待确认/);
    h.routes.set('POST /api/settings/network/confirm',()=>response({...net,phase:'saved',canConfirm:false,message:'此接口设置已保存并生效'}));
    await button.onclick({currentTarget:button});assert.match(h.$('#network-result').textContent,/已保存并生效/);
  }finally{h.close();}
});

test("unknown network configuration cannot overwrite an existing connection",async()=>{
  const h=await harness();try{
    h.routes.set('GET /api/settings',()=>response({network:{available:true,devices:[{name:'eth0',kind:'wired',state:100,current:{known:false}}]}}));
    h.$('#btn-settings').click();await settle();assert.equal(h.$('#network-wired-devices button').disabled,true);assert.equal(h.$('#btn-apply-network').disabled,true);
    await h.$('#network-form').onsubmit({preventDefault(){}});assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/network/apply').length,0);
  }finally{h.close();}
});
test("Wi-Fi discovery deduplicates SSIDs, applies security mode and keeps secrets out of storage",async()=>{
  const h=await harness();try{
    const current={known:true,supported:true,method:'auto',dns:[]};
    const networks=[{ssid:'Guest',open:true,supported:true,strength:30},{ssid:'Guest',open:true,supported:true,strength:80},{ssid:'Office',open:false,supported:true,strength:60},{ssid:'Enterprise',supported:false,strength:90}];
    h.routes.set('GET /api/settings',()=>response({network:{available:true,phase:'idle',devices:[{name:'wlan0',kind:'wifi',state:30,current,networks}]}}));
    h.$('#btn-settings').click();await settle();h.$('#network-wifi-devices button').click();
    assert.equal(h.$('#network-form').closest('details').id,'section-wifi');
    const select=h.$('#network-list');assert.equal(select.options.length,4);assert.equal(select.options[1].disabled,true);
    select.value='Guest';select.onchange();assert.equal(h.$('#network-ssid').value,'Guest');assert.equal(h.$('#network-password').disabled,true);
    select.value='Office';select.onchange();assert.equal(h.$('#network-open').checked,false);assert.equal(h.$('#network-password').required,true);
    h.$('#network-password').value='fixture-secret';h.$('#network-password').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    await h.t.setLanguage('en',true);assert.equal(h.$('#network-password').value,'fixture-secret');assert.equal(h.$('#network-ssid').value,'Office');
    h.$('#btn-cancel-network-edit').click();assert.equal(h.$('#network-password').value,'');assert.doesNotMatch(JSON.stringify(Object.entries(h.w.localStorage)),/fixture-secret/);
  }finally{h.close();}
});
test("network confirmation is visible above collapsed groups and offers safe recovery addresses",async()=>{
  const h=await harness();try{
    h.routes.set('GET /api/settings',()=>response({network:{available:true,phase:'confirm',interface:'eth0',address:'192.0.2.9',remainingSec:70,canConfirm:true,message:'等待确认',devices:[]},recovery:{rescue:{profile:'ap'}},platform:{hotspot:{active:true,profiles:[{uuid:'ap',address:'192.0.2.1'}]}}}));
    h.$('#btn-settings').click();await settle();assert.equal(h.$('#network-pending').hidden,false);assert.equal(h.$('#network-pending').closest('details'),null);
    assert.equal(h.$('#btn-confirm-network').disabled,false);assert.equal(h.$('#network-address-hint').querySelectorAll('a').length,3);
    assert.match(h.$('#network-address-hint').textContent,/192.0.2.9/);assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/network/confirm').length,0);
  }finally{h.close();}
});
test("ETH1 confirmation names the edited interface while the current page stays on ETH0",async()=>{
  const fixture=await harness({gatewayUrl:'http://192.0.2.7:8080/'});
  try {
    const network={available:true,phase:'confirm',interface:'eth1',purpose:'local',method:'manual',address:'198.51.100.8',remainingSec:65,canConfirm:true,message:'此接口已激活，等待确认保留',actionId:4,devices:[]};
    fixture.routes.set('GET /api/settings',()=>response({network}));
    fixture.$('#btn-settings').click();await settle();
    assert.match(fixture.$('#network-confirm-title').textContent,/eth1/);
    assert.match(fixture.$('#network-access-note').textContent,/当前网页通过以下接口访问.*eth0/);
    assert.match(fixture.$('#network-validation-note').textContent,/与现场设备的通信/);
    assert.match(fixture.$('#network-validation-note').textContent,/网页可访问不代表现场设备已连通/);
    const addresses=[...fixture.$('#network-address-hint').querySelectorAll('a')];
    assert.equal(addresses[0].href,'http://192.0.2.7:8080/');assert.match(addresses[0].textContent,/当前网页访问地址.*eth0/);
    assert.equal(addresses[1].href,'http://198.51.100.8:8080/');assert.match(addresses[1].textContent,/eth1.*接口地址/);
    assert.doesNotMatch(fixture.$('#network-pending').textContent,/新管理地址|原管理地址|请用新地址|恢复原网络/);
    assert.equal(fixture.$('#btn-confirm-network').textContent,'保留 eth1 设置');
    fixture.routes.set('POST /api/settings/network/confirm',options=>{assert.deepEqual(JSON.parse(options.body),{actionId:4});return response({...network,phase:'saved',canConfirm:false,message:'此接口设置已保存并生效'});});
    await fixture.$('#btn-confirm-network').onclick({currentTarget:fixture.$('#btn-confirm-network')});
    assert.equal(fixture.calls.filter(call=>call.key==='POST /api/settings/network/confirm').length,1);
    assert.equal(fixture.$('#btn-confirm-network').hidden,true);
  }finally{fixture.close();}
});

test("reopening the changed interface deduplicates its address and shows disruption guidance",async()=>{
  const fixture=await harness({gatewayUrl:'http://192.0.2.7/'});
  try {
    fixture.routes.set('GET /api/settings',()=>response({network:{available:true,phase:'confirm',interface:'eth0',address:'192.0.2.7',canConfirm:true,remainingSec:42,devices:[]}}));
    fixture.$('#btn-settings').click();await settle();
    assert.equal(fixture.$('#network-address-hint').querySelectorAll('a').length,1);
    assert.match(fixture.$('#network-access-note').textContent,/网页使用的接口/);
    assert.doesNotMatch(fixture.$('#network-pending').textContent,/新管理地址|原管理地址/);
  }finally{fixture.close();}
});

test("local device purpose hides uplink fields, preserves drafts and submits no gateway or DNS",async()=>{
  const fixture=await harness({gatewayUrl:'http://192.0.2.7:8080/'});
  try {
    const current={known:true,supported:true,method:'manual',purpose:'internet',address:'198.51.100.8',prefix:24,gateway:'198.51.100.1',dns:['198.51.100.2']};
    const network={available:true,phase:'idle',devices:[{name:'eth1',kind:'wired',state:100,current}]};
    fixture.routes.set('GET /api/settings',()=>response({network}));
    fixture.$('#btn-settings').click();await settle();fixture.$('#network-wired-devices button').click();
    const purpose=fixture.$('#network-purpose');purpose.value='local';purpose.onchange();
    assert.equal(fixture.$('#network-gateway-field').hidden,true);assert.equal(fixture.$('#network-dns-field').hidden,true);
    assert.equal(fixture.$('#btn-apply-network').disabled,false);
    purpose.value='internet';purpose.onchange();assert.equal(fixture.$('#network-gateway').value,current.gateway);assert.equal(fixture.$('#network-dns').value,current.dns[0]);assert.equal(fixture.$('#btn-apply-network').disabled,true);
    purpose.value='local';purpose.onchange();
    await fixture.t.setLanguage('en',true);assert.equal(purpose.value,'local');assert.equal(fixture.$('#network-gateway-field').hidden,true);
    await fixture.t.setLanguage('zh',true);
    fixture.routes.set('POST /api/settings/network/apply',options=>{const body=JSON.parse(options.body);assert.equal(body.interface,'eth1');assert.equal(body.purpose,'local');assert.equal(body.gateway,'');assert.deepEqual(body.dns,[]);return response({...network,phase:'applying',interface:'eth1',purpose:'local',address:body.address,canConfirm:false});});
    await fixture.$('#network-form').onsubmit({preventDefault(){}});await settle();
    assert.match(fixture.$('#network-confirm-title').textContent,/eth1/);
    assert.equal(fixture.calls.filter(call=>call.key==='POST /api/settings/network/confirm').length,0);
  }finally{fixture.close();}
});

test("mixed existing routing restrictions can be retained without a silent purpose change",async()=>{
  const fixture=await harness();
  try {
    const current={known:true,supported:true,method:'manual',purpose:'keep',address:'198.51.100.8',prefix:24,dns:[]};
    fixture.routes.set('GET /api/settings',()=>response({network:{available:true,phase:'idle',devices:[{name:'eth1',kind:'wired',state:100,current}]}}));
    fixture.$('#btn-settings').click();await settle();fixture.$('#network-wired-devices button').click();
    assert.equal(fixture.$('#network-purpose').value,'keep');assert.equal(fixture.$('#network-purpose option[value=keep]').hidden,false);
    assert.equal(fixture.$('#btn-apply-network').disabled,true);
  }finally{fixture.close();}
});

test("Wi-Fi DHCP confirmation does not require replacing the current management entry",async()=>{
  const fixture=await harness({gatewayUrl:'http://192.0.2.7:8080/'});
  try {
    fixture.routes.set('GET /api/settings',()=>response({network:{available:true,phase:'confirm',interface:'wlan0',purpose:'internet',method:'auto',canConfirm:false,remainingSec:72,devices:[]}}));
    fixture.$('#btn-settings').click();await settle();
    assert.match(fixture.$('#network-confirm-title').textContent,/Wi-Fi.*wlan0/);
    assert.match(fixture.$('#network-address-hint').textContent,/此接口地址尚未获取/);
    assert.match(fixture.$('#network-access-note').textContent,/无需主动切换网页地址/);
    assert.match(fixture.$('#network-validation-note').textContent,/接口激活不代表互联网可用/);
    assert.equal(fixture.$('#btn-confirm-network').disabled,true);
  }finally{fixture.close();}
});

test("an interrupted apply keeps interface context and allows a retry through the current address",async()=>{
  const fixture=await harness({gatewayUrl:'http://192.0.2.7:8080/'});
  try {
    const current={known:true,supported:true,method:'manual',purpose:'local',address:'198.51.100.8',prefix:24,dns:[]};
    fixture.routes.set('GET /api/settings',()=>response({network:{available:true,phase:'idle',devices:[{name:'eth1',kind:'wired',state:100,current}]}}));
    fixture.$('#btn-settings').click();await settle();fixture.$('#network-wired-devices button').click();
    fixture.$('#network-address').value='198.51.100.9';fixture.$('#network-address').dispatchEvent(new fixture.w.Event('input',{bubbles:true}));
    fixture.routes.set('POST /api/settings/network/apply',()=>{throw new TypeError('Failed to fetch');});
    await fixture.$('#network-form').onsubmit({preventDefault(){}});await settle();
    assert.match(fixture.$('#network-confirm-title').textContent,/eth1/);
    assert.match(fixture.$('#network-result').textContent,/接口最新状态未知/);
    assert.match(fixture.$('#network-result').textContent,/重试当前地址/);
    assert.equal(fixture.$('#network-address-hint a').href,'http://192.0.2.7:8080/');
    assert.equal(fixture.$('#btn-confirm-network').disabled,true);
    assert.equal(fixture.calls.filter(call=>call.key==='POST /api/settings/network/confirm').length,0);
  }finally{fixture.close();}
});

test("mobile settings navigate list to detail and preserve drafts on back",async()=>{
  const h=await harness({mobile:true});try{
    h.$('#btn-settings').click();await settle();assert.equal(h.$('#settings-dialog').dataset.view,'menu');
    h.$('#tab-ai').click();assert.equal(h.$('#settings-dialog').dataset.view,'detail');h.$('#model-name').value='unsaved-model';
    h.$('#btn-settings-back').click();assert.equal(h.$('#settings-dialog').dataset.view,'menu');
    h.$('#tab-ai').click();assert.equal(h.$('#model-name').value,'unsaved-model');assert(h.$('#panel-preferences').contains(h.$('#btn-clear-token')));
  }finally{h.close();}
});
function hotspotFixture({profile="ap-a", active=false, available=true, profiles, enabled=true}={}) {
  return {network:{devices:[]}, recovery:{rescue:{revision:1, enabled, profile, delay:90}}, platform:{time:{}, hotspot:{available, active, message:"热点尚未开启", profiles:profiles || [
    {uuid:"ap-a",ssid:"Hotspot A",interface:"p2p0",address:"192.0.2.1"},
    {uuid:"ap-b",ssid:"Hotspot B",interface:"wlan1",address:"192.0.2.2"}]}}};
}
async function openHotspotFixture(data) {
  const h=await harness();h.routes.set("GET /api/settings",()=>response(structuredClone(data)));
  h.$("#btn-settings").click();await settle();return h;
}
function hotspotInput(h,id,value) {
  const node=h.$("#"+id);if(node.type==="checkbox")node.checked=value;else node.value=value;
  node.dispatchEvent(new h.w.Event("input",{bubbles:true}));
}
test("hotspot target changes require a saved revision and pending operations lock edits until observed",async()=>{
  const data=hotspotFixture(),h=await openHotspotFixture(data);try{
    assert.equal(h.$('#btn-save-rescue').disabled,true);
    hotspotInput(h,'rescue-profile','ap-b');assert.equal(h.$('#btn-start-rescue').disabled,true);
    assert.match(h.$('#rescue-profile-note').textContent,/先保存/);await h.$('#btn-start-rescue').onclick();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/hotspot/start').length,0);
    const save=deferred();h.routes.set('POST /api/settings/rescue',opts=>{
      assert.deepEqual(JSON.parse(opts.body),{revision:1,enabled:true,profile:'ap-b',delay:90});return save.promise;
    });
    const saving=h.$('#rescue-form').onsubmit({preventDefault(){}});await settle();
    for(const id of ['rescue-profile','rescue-delay','rescue-enabled','btn-start-rescue','btn-save-rescue'])assert.equal(h.$('#'+id).disabled,true,id);
    assert.match(h.$('#rescue-result').textContent,/正在保存/);
    Object.assign(data.recovery.rescue,{profile:'ap-b',revision:2});save.resolve(response(structuredClone(data.recovery)));await saving;
    h.$('#btn-refresh-status').click();await settle();assert.equal(h.$('#btn-start-rescue').disabled,false);
    const start=deferred();h.routes.set('POST /api/settings/hotspot/start',opts=>{
      assert.deepEqual(JSON.parse(opts.body),{revision:2,profile:'ap-b'});return start.promise;
    });
    const starting=h.$('#btn-start-rescue').onclick();await settle();
    assert.equal(h.$('#rescue-state').textContent,'正在开启热点…');assert.equal(h.$('#rescue-result').textContent,'正在开启热点…');
    start.resolve(response(structuredClone(data.platform)));await starting;
    assert.equal(h.$('#rescue-state').textContent,'正在开启热点…');assert.equal(h.$('#btn-start-rescue').disabled,true);
    data.platform.hotspot.active=true;h.$('#btn-refresh-status').click();await settle();
    assert.equal(h.$('#rescue-state').textContent,'热点已开启');assert.equal(h.$('#rescue-result').textContent,'热点已开启。');
    assert.equal(h.$('#rescue-link').href,'http://192.0.2.2/');assert.equal(h.$('#btn-start-rescue').hidden,true);
  }finally{h.close();}
});
test("hotspot empty, unsaved, deleted and unread states have distinct actionable guidance",async()=>{
  for(const [data,pattern] of [
    [hotspotFixture({profile:'',profiles:[{uuid:'ap-a',ssid:'Only',address:'192.0.2.1'}]}),/先保存/],
    [hotspotFixture({profile:'deleted'}),/原热点已不存在/],
    [hotspotFixture({profiles:[]}),/暂无可用的加密热点/],
    [hotspotFixture({available:false,profiles:[]}),/未读取/],
  ]){
    const h=await openHotspotFixture(data);try{
      assert.match(h.$('#rescue-profile-note').textContent,pattern);assert.equal(h.$('#btn-start-rescue').disabled,true);
      if(!data.platform.hotspot.available){assert.equal(h.$('#btn-save-rescue').disabled,true);assert.equal(h.$('#rescue-enabled').disabled,true);}
      if(data.recovery.rescue.profile==='')assert.equal(h.$('#btn-save-rescue').disabled,false);
      if(data.recovery.rescue.profile==='deleted'){
        assert.equal(h.$('#rescue-profile').value,'');assert.equal(h.$('#rescue-profile').options.length,3);
        hotspotInput(h,'rescue-profile','ap-b');assert.equal(h.$('#btn-save-rescue').disabled,false);
      }
    }finally{h.close();}
  }
});
test("hotspot failures survive old status polls and revision conflicts preserve drafts until explicit reload",async()=>{
  const data=hotspotFixture(),h=await openHotspotFixture(data);try{
    h.routes.set('POST /api/settings/hotspot/start',()=>response({error:'fixture start failure'},503));
    await h.$('#btn-start-rescue').onclick();h.$('#btn-refresh-status').click();await settle();
    assert.equal(h.$('#rescue-result').textContent,'fixture start failure');assert.equal(h.$('#btn-start-rescue').disabled,false);
    hotspotInput(h,'rescue-delay','120');h.routes.set('POST /api/settings/rescue',()=>response({error:'fixture revision conflict'},409));
    await h.$('#rescue-form').onsubmit({preventDefault(){}});assert.equal(h.$('#rescue-delay').value,'120');
    assert.equal(h.$('#btn-reload-rescue').hidden,false);assert.equal(h.$('#btn-save-rescue').disabled,true);
    data.recovery.rescue={...data.recovery.rescue,revision:2,delay:150};await h.$('#btn-reload-rescue').onclick();
    assert.equal(h.$('#rescue-delay').value,'150');assert.equal(h.$('#btn-reload-rescue').hidden,true);
    assert.equal(h.$('#btn-save-rescue').disabled,true);assert.match(h.$('#rescue-result').textContent,/重新读取/);
  }finally{h.close();}
});
test("hotspot save cannot be undone by an older in-flight settings read",async()=>{
  const data=hotspotFixture(),h=await openHotspotFixture(data);try{
    const old=deferred();h.routes.set('GET /api/settings',()=>old.promise);
    h.$('#btn-refresh-status').click();await settle();assert.equal(h.t.store.setupLoading,true);
    hotspotInput(h,'rescue-delay','120');h.routes.set('POST /api/settings/rescue',()=>response({rescue:{...data.recovery.rescue,delay:120,revision:2}}));
    await h.$('#rescue-form').onsubmit({preventDefault(){}});old.resolve(response(structuredClone(data)));await settle();
    assert.equal(h.t.store.setup.recovery.rescue.revision,2);assert.equal(h.$('#rescue-delay').value,'120');
    assert.equal(h.$('#btn-save-rescue').disabled,true);assert.match(h.$('#rescue-result').textContent,/已保存/);
  }finally{h.close();}
});
test("hotspot policy toggles do not stop active access and address controls handle clipboard and unsafe input",async()=>{
  const data=hotspotFixture({active:true,profiles:[{uuid:'ap-a',ssid:'Only AP',interface:'p2p0',address:'192.0.2.1'}]}),h=await openHotspotFixture(data);try{
    assert.equal(h.$('#section-rescue').parentElement.id,'panel-network');assert.equal(h.$('#rescue-profile-row').hidden,true);
    assert.equal(h.$('#rescue-name').textContent,'Only AP');assert.doesNotMatch(h.$('#rescue-name').textContent,/p2p0/);
    assert.equal(h.$('#btn-save-rescue').disabled,true);hotspotInput(h,'rescue-delay','29');assert.equal(h.$('#btn-save-rescue').disabled,true);
    hotspotInput(h,'rescue-delay','90');assert.equal(h.$('#btn-save-rescue').disabled,true);
    hotspotInput(h,'rescue-enabled',false);assert.equal(h.$('#rescue-delay-row').hidden,true);
    assert.equal(h.$('#rescue-state').textContent,'热点已开启');assert.equal(h.$('#btn-start-rescue').hidden,true);
    let copied;Object.defineProperty(h.w.navigator,'clipboard',{value:{writeText:async text=>{copied=text;}},configurable:true});
    await h.$('#btn-copy-rescue').onclick();assert.equal(copied,'http://192.0.2.1:80/');assert.match(h.$('#rescue-result').textContent,/已复制/);
    Object.defineProperty(h.w.navigator,'clipboard',{value:{writeText:async()=>{throw Error('denied');}},configurable:true});
    await h.$('#btn-copy-rescue').onclick();assert.match(h.$('#rescue-result').textContent,/手动复制/);
    Object.defineProperty(h.w.navigator,'clipboard',{value:undefined,configurable:true});
    h.w.document.execCommand=command=>{assert.equal(command,'copy');assert.equal(h.$('#recovery-rescue textarea').value,'http://192.0.2.1:80/');return true;};
    await h.$('#btn-copy-rescue').onclick();assert.match(h.$('#rescue-result').textContent,/已复制/);
    assert.equal(h.$('#recovery-rescue textarea'),null);assert.equal(h.w.document.activeElement,h.$('#btn-copy-rescue'));
    data.platform.hotspot.profiles[0].address='javascript:alert(1)';h.$('#btn-refresh-status').click();await settle();
    assert.equal(h.$('#rescue-link').getAttribute('href'),null);assert.equal(h.$('#btn-copy-rescue').hidden,true);
    assert.equal(h.calls.filter(c=>c.key.startsWith('POST ')).length,0);
    data.platform.hotspot.profiles[0].ssid='热点已开启';h.$('#btn-refresh-status').click();await settle();
    await h.t.setLanguage('en');await settle();assert.equal(h.$('#rescue-state').textContent,'Hotspot is on');
    assert.equal(h.$('#rescue-name').textContent,'热点已开启','The SSID is connection data and must not be translated.');
    assert.match(h.$('#section-rescue > summary').textContent,/Wi-Fi hotspot/);
  }finally{h.close();}
});

test("hotspot confirmation polling failures end in an explicit uncertain state instead of a permanent spinner",async()=>{
  const data=hotspotFixture(),h=await openHotspotFixture(data);try{
    h.routes.set('POST /api/settings/hotspot/start',()=>response(structuredClone(data.platform)));
    await h.$('#btn-start-rescue').onclick();assert.equal(h.$('#rescue-state').textContent,'正在开启热点…');
    const now=h.w.Date.now();h.w.Date.now=()=>now+15000;
    h.routes.set('GET /api/settings',()=>response({error:'fixture settings unavailable'},503));
    h.$('#btn-refresh-status').click();await settle();
    assert.equal(h.$('#rescue-state').textContent,'热点状态未确认');assert.match(h.$('#rescue-result').textContent,/尚未确认开启/);
    assert.equal(h.$('#btn-start-rescue').disabled,false);
    data.platform.hotspot.active=true;h.routes.set('GET /api/settings',()=>response(structuredClone(data)));
    h.$('#btn-refresh-status').click();await settle();assert.equal(h.$('#rescue-state').textContent,'热点已开启');
  }finally{h.close();}
});

test("active hotspot hides start and automatic time exposes one state-aware switch",async()=>{
  const h=await harness();try{
    h.routes.set('GET /api/settings',()=>response({network:{},recovery:{rescue:{profile:'ap'}},platform:{hotspot:{active:true,available:true,profiles:[]},time:{available:true,ntpAvailable:true,ntpRunning:true}}}));
    h.$('#btn-settings').click();await settle();assert.equal(h.$('#btn-start-rescue').hidden,true);assert.equal(h.$('#btn-start-rescue').disabled,true);
    assert.equal(h.$('#ntp-auto').checked,true);assert.equal(h.$('#ntp-auto').disabled,false);
    const hold=deferred();h.routes.set('POST /api/settings/time/auto',opts=>{assert.equal(JSON.parse(opts.body).enabled,false);return hold.promise;});
    h.$('#ntp-auto').checked=false;const saving=h.$('#ntp-auto').onchange();assert.equal(h.$('#ntp-auto').disabled,true);
    hold.resolve(response({time:{available:true,ntpAvailable:true,ntpRunning:false}}));await saving;assert.equal(h.$('#ntp-auto').checked,false);
  }finally{h.close();}
});
test("recovery forms work without Codex, keep passwords private and preserve failed-action messages", async () => {
  const h = await harness({state:"dead"});
  try {
    const setup={model:{revision:0},codex:{},network:{devices:[]},
      recovery:{apn:{apn:"old",revision:0,auth:0,passwordSet:true},proxy:{revision:0,mode:"inherit",passwordSet:true},rescue:{revision:0,delay:90},ntp:{servers:"time.invalid"}},
      platform:{time:{available:true,ntpAvailable:true,epochMs:Date.now(),message:"旧的时间消息"},hotspot:{available:true,profiles:[{uuid:"ap",ssid:"Rescue",interface:"p2p0",address:"192.0.2.1"}]}},
      installer:{arch:"aarch64",installed:false,phase:"idle",message:"原状态"}};
    h.routes.set("GET /api/settings",async()=>response(setup));
    h.$("#btn-settings").click();await settle();
    assert.equal(h.$("#apn-password").value,"");assert.match(h.$("#apn-password").placeholder,/已保存/);
    h.$("#apn-name").value="carrier";h.$("#apn-user").value="user";h.$("#apn-password").value="only-apn-fixture";
    h.routes.set("POST /api/settings/apn/apply",async opts=>{
      assert.equal(opts.headers["X-GW-Setup"],"1");const body=JSON.parse(opts.body);assert.equal(body.password,"only-apn-fixture");
      return response({...setup.recovery,apn:{...setup.recovery.apn,apn:body.apn,pending:true,remainingSec:120,actionId:42}});
    });
    await h.$("#apn-form").onsubmit({preventDefault(){}});
    assert.equal(h.$("#apn-password").value,"");assert.equal(h.$("#apn-pending").hidden,false);assert.match(h.$("#apn-result").textContent,/120/);
    h.$("#proxy-mode").value="manual";h.$("#proxy-mode").onchange();assert.equal(h.$("#proxy-fields").hidden,false);
    h.$("#proxy-password").value="only-proxy-fixture";
    h.routes.set("POST /api/settings/proxy",async opts=>{
      assert.equal(JSON.parse(opts.body).password,"only-proxy-fixture");return response({...setup.recovery,proxy:{...setup.recovery.proxy,revision:1}});
    });
    await h.$("#proxy-form").onsubmit({preventDefault(){}});assert.equal(h.$("#proxy-password").value,"");
    h.routes.set("POST /api/settings/time/sync",async()=>response({error:"fixture time failure"},503));
    await h.$("#btn-sync-time").onclick();assert.match(h.$("#time-result").textContent,/fixture time failure/);
    h.routes.set("POST /api/settings/codex/check",async()=>response({error:"fixture update failure"},503));
    await h.$("#install-form").onsubmit({preventDefault(){}});assert.match(h.$("#install-result").textContent,/fixture update failure/);
    assert.doesNotMatch(JSON.stringify(h.t.diagnosticSnapshot()),/only-apn|only-proxy/);
    assert.doesNotMatch(JSON.stringify(Object.entries(h.w.localStorage)),/only-apn|only-proxy/);
    assert.equal(h.calls.filter(c=>c.key==="POST /api/threads").length,0);
  } finally {h.close();}
});

test("recovery overview opens and focuses the exact section without discarding another form's draft", async () => {
  const h = await harness({state:"dead"});
  try {
    const setup={model:{configured:false,revision:0},codex:{},network:{devices:[]},
      recovery:{apn:{},proxy:{},rescue:{}},installer:{arch:"aarch64",installed:false,phase:"idle"}};
    h.routes.set("GET /api/settings",async()=>response(setup));
    assert.equal(h.$("#apn-form"),null,"recovery forms are not built during chat startup");
    h.$("#btn-settings").click();await settle();
    h.$("#model-name").value="unsaved-model";
    h.$("#model-name").dispatchEvent(new h.w.Event("input",{bubbles:true}));
    h.$("#open-codex").click();
    assert.equal(h.$("#panel-codex").hidden,false);
    assert.equal(h.w.document.activeElement.id,"section-install");
    assert.match(h.$("#open-codex").textContent,/安装/);
    h.t.applyTelemetry({...h.t.store.deviceStatus,modem:{available:true,sim:"ERROR",registration:"UNREGISTERED",error:"PDP activation rejected"}});
    assert.equal(h.$("#overview-mobile").hidden,false);
    h.$("#overview-mobile button").click();
    assert.equal(h.$("#panel-network").hidden,false);
    assert.equal(h.$("#section-apn").open,true);
    assert.equal(h.w.document.activeElement,h.$("#section-apn > summary"));
    assert(h.$("#section-apn").contains(h.$("#settings-modem-detail")));
    assert.match(h.$("#settings-modem-detail").textContent,/未注册.*PDP/);
    assert.equal(h.$("#model-name").value,"unsaved-model");
    h.$('#panel-ai [data-open-target="section-time"]').click();
    assert.equal(h.$("#panel-device").hidden,false);
    assert.equal(h.w.document.activeElement.id,"section-time");
    assert.equal(h.calls.filter(c=>c.key.startsWith("POST ")).length,0);
    setup.model.configured=true;setup.codex.modelCall="ok";setup.installer.installed=true;
    h.t.store.connState="ready";
    h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:1});
    assert.match(h.$("#setup-summary").textContent,/状态尚未更新/);
    h.t.applyTelemetry({...h.t.store.deviceStatus,sampledAt:Date.now()/1000,net:{wan:{managed:false,internetOnline:false}}});
    assert.match(h.$("#setup-summary").textContent,/外网状态尚未确认/);
  } finally {h.close();}
});

test("Codex installer accepts the version tag and sha256: digest exactly as copied from GitHub releases", async () => {
  const h=await harness();
  try {
    const setup={model:{revision:0},network:{devices:[]},installer:{arch:"aarch64",installed:false,phase:"idle"}};
    h.routes.set("GET /api/settings",async()=>response(setup));
    h.$("#btn-settings").click();await settle();
    h.$('[data-install-mode="offline"]').click();
    const hex="843489acb4d4b1079745c36b03c5963b887b83155af208fd53584e33ee8eb281";
    for(const [version,digest] of [["rust-v0.156.0","sha256:"+hex],["v0.156.0"," SHA256:"+hex.toUpperCase()+" "],["0.156.0",hex]]){
      h.$("#offline-version").value=version;h.$("#install-sha").value=digest;
      assert.equal(h.$("#offline-version").checkValidity(),true,version);assert.equal(h.$("#install-sha").checkValidity(),true,digest);
    }
    for(const bad of ["sha256:"+hex.slice(1),"md5:"+hex,hex+"0"]){h.$("#install-sha").value=bad;assert.equal(h.$("#install-sha").checkValidity(),false,bad);}
    h.$("#offline-version").value="rust-v0.156.0";h.$("#install-sha").value="sha256:"+hex.toUpperCase();
    const size=1024;let posted;
    Object.defineProperty(h.$("#install-file"),"files",{value:[{size,slice:(start,end)=>({arrayBuffer:async()=>new Uint8Array(Math.min(end,size)-start).buffer})}]});
    h.routes.set("POST /api/settings/codex/upload",async opts=>{posted=JSON.parse(opts.body);return response({error:"stop here"},409);});
    h.$("#offline-form").dispatchEvent(new h.w.Event("submit",{cancelable:true}));await settle();
    assert.deepEqual(posted,{version:"0.156.0",sha256:hex,size});
    h.$('[data-install-mode="online"]').click();h.$("#install-version").value="rust-v0.156.0";
    h.routes.set("POST /api/settings/codex/check",async opts=>{posted=JSON.parse(opts.body);return response({error:"stop here"},409);});
    h.$("#install-form").dispatchEvent(new h.w.Event("submit",{cancelable:true}));await settle();
    assert.deepEqual(posted,{version:"0.156.0"});
  } finally {h.close();}
});

test("offline installation uses its own version and bounded chunks while mode changes keep drafts", async () => {
  const h=await harness();
  try {
    const setup={model:{revision:0},network:{devices:[]},installer:{arch:"aarch64",installed:false,phase:"idle"}};
    h.routes.set("GET /api/settings",async()=>response(setup));
    h.$("#btn-settings").click();await settle();
    h.$("#install-version").value="9.9.9";
    h.$('[data-install-mode="offline"]').click();
    assert.equal(h.$("#install-offline").hidden,false);assert.equal(h.$("#install-online").hidden,true);
    h.$("#offline-version").value="1.2.3";h.$("#install-sha").value="a".repeat(64);
    h.$('[data-install-mode="online"]').click();
    assert.equal(h.$("#install-version").value,"9.9.9");assert.equal(h.$("#offline-version").value,"1.2.3");
    h.$('[data-install-mode="offline"]').click();
    const size=150000;
    Object.defineProperty(h.$("#install-file"),"files",{value:[{size,slice:(start,end)=>({arrayBuffer:async()=>new Uint8Array(Math.min(end,size)-start).buffer})}]});
    h.routes.set("POST /api/settings/codex/upload",async opts=>{
      assert.equal(JSON.parse(opts.body).version,"1.2.3");
      return response({arch:"aarch64",phase:"uploading",busy:true,actionId:7,total:size,received:0});
    });
    for(const offset of [0,65536,131072]) h.routes.set("POST /api/settings/codex/7/"+offset,async opts=>{
      assert.equal(opts.body.byteLength,Math.min(65536,size-offset));assert.equal(opts.headers["X-GW-Setup"],"1");
      return response({arch:"aarch64",phase:"uploading",busy:true,actionId:7,total:size,received:offset+opts.body.byteLength});
    });
    h.routes.set("POST /api/settings/codex/finish",async opts=>{
      assert.equal(JSON.parse(opts.body).actionId,7);
      return response({arch:"aarch64",phase:"verifying",busy:true,total:size,received:size});
    });
    await h.$("#offline-form").onsubmit({preventDefault(){}});
    assert.equal(h.calls.filter(c=>c.key.startsWith("POST /api/settings/codex/7/")).length,3);
    assert.equal(h.calls.filter(c=>c.key==="POST /api/settings/codex/install").length,0);
  } finally {h.close();}
});

test("offline upload resumes from confirmed bytes after reopening settings and losing a chunk response", async () => {
  const h=await harness();
  try {
    const version="1.2.3", sha256="a".repeat(64), size=150000, actionId=7;
    const progress = received => ({arch:"aarch64",phase:"uploading",busy:true,canCancel:true,actionId,total:size,received,version,sha256});
    const setup={model:{revision:0},network:{devices:[]},installer:progress(65536)};
    h.routes.set("GET /api/settings",async()=>response(setup));
    h.$("#btn-settings").click();await settle();
    h.$('[data-install-mode="offline"]').click();
    assert.equal(h.$("#offline-version").value,version);
    assert.equal(h.$("#install-sha").value,sha256);
    assert.equal(h.$("#install-file").disabled,false);
    assert.equal(h.$("#btn-upload-install").textContent,"继续上传");
    Object.defineProperty(h.$("#install-file"),"files",{value:[{size,slice:(start,end)=>({
      arrayBuffer:async()=>new Uint8Array(Math.min(end,size)-start).buffer
    })}]});
    let received=65536;
    const offsets=[];
    h.routes.set("POST /api/settings/codex/upload",async opts=>{
      assert.deepEqual(JSON.parse(opts.body),{version,sha256,size,actionId});
      return response(progress(received));
    });
    h.routes.set("POST /api/settings/codex/7/65536",async opts=>{
      offsets.push(65536);received+=opts.body.byteLength;
      throw new TypeError("lost response");
    });
    h.routes.set("POST /api/settings/codex/7/131072",async opts=>{
      offsets.push(131072);received+=opts.body.byteLength;
      return response(progress(received));
    });
    h.routes.set("POST /api/settings/codex/finish",async opts=>{
      assert.equal(received,size);assert.deepEqual(JSON.parse(opts.body),{actionId});
      setup.installer={...progress(size),phase:"waiting"};
      return response(setup.installer);
    });
    await h.$("#offline-form").onsubmit({preventDefault(){}});
    assert.deepEqual(offsets,[65536,131072]);
    assert.equal(h.calls.filter(c=>c.key==="POST /api/settings/codex/upload").length,2);
    assert.equal(h.$("#btn-cancel-install").hidden,false);
    h.routes.set("POST /api/settings/codex/cancel",async opts=>{
      assert.deepEqual(JSON.parse(opts.body),{actionId});
      return response({...setup.installer,phase:"error",busy:false,canCancel:false});
    });
    await h.$("#btn-cancel-install").onclick();
    assert.equal(h.$("#btn-cancel-install").hidden,true);
  } finally {h.close();}
});

test("clock synchronization replaces an obsolete waiting message without hiding action errors", async () => {
  const h=await harness();
  try {
    const setup={model:{revision:0},network:{devices:[]},platform:{time:{available:true,ntpAvailable:true,ntpRunning:true,
      epochMs:Date.now(),synchronized:false,message:"自动校时服务已运行，正在等待上游同步"}}};
    h.routes.set("GET /api/settings",async()=>response(setup));h.$("#btn-settings").click();await settle();
    assert.match(h.$("#time-result").textContent,/等待/);
    setup.platform.time.synchronized=true;
    await h.$("#btn-refresh-status").onclick({currentTarget:h.$("#btn-refresh-status")});
    assert.match(h.$("#time-result").textContent,/已同步/);assert.doesNotMatch(h.$("#time-result").textContent,/等待/);
    for (const message of ["自动校时已运行，等待时间服务器同步", "自动校时服务已运行"]) {
      setup.platform.time.message=message;setup.platform.time.synchronized=false;
      await h.$("#btn-refresh-status").onclick({currentTarget:h.$("#btn-refresh-status")});
      assert.doesNotMatch(h.$("#time-result").textContent,/已同步/);
      setup.platform.time.synchronized=true;
      await h.$("#btn-refresh-status").onclick({currentTarget:h.$("#btn-refresh-status")});
      assert.match(h.$("#time-result").textContent,/已同步/);assert.doesNotMatch(h.$("#time-result").textContent,/等待/);
    }
    h.routes.set("POST /api/settings/time/sync",async()=>response({error:"fixture time rejected"},503));
    await h.$("#btn-sync-time").onclick();
    await h.$("#btn-refresh-status").onclick({currentTarget:h.$("#btn-refresh-status")});
    assert.match(h.$("#time-result").textContent,/fixture time rejected/);
  } finally {h.close();}
});

test("conversation model follows the selected conversation and is outside global settings", async () => {
  const h=await harness();
  try {
    h.t.store.threads[0].model="model-for-a";h.t.store.threads[0].modelProvider="provider-a";
    h.t.selectThread("a");await settle();
    assert.equal(h.$("#thread-model").hidden,false);assert.equal(h.$("#thread-model").textContent,"model-for-a");
    assert.equal(h.$("#settings-dialog").contains(h.$("#thread-model")),false);
    h.t.selectThread("b");await settle();assert.equal(h.$("#thread-model").hidden,true);
    assert(h.$(".settings-footer").contains(h.$("#btn-clear-token")));
  } finally {h.close();}
});

test("list calls coalesce and cursor pages retain earlier rows without duplicates", async () => {
  const h = await harness();
  try {
    const hold = deferred(); h.routes.set("GET /api/threads", () => hold.promise);
    const before = h.calls.length;
    const a = h.t.refreshThreads(false, true), b = h.t.refreshThreads();
    assert.equal(h.calls.slice(before).filter(c=>c.key==="GET /api/threads").length,1);
    hold.resolve(response({threads:[{id:"a",title:"A"}],nextCursor:"next:+/"})); await Promise.all([a,b]);
    h.routes.set("GET /api/threads?cursor=next%3A%2B%2F",()=>response({threads:[{id:"a",title:"A"},{id:"older",title:"Older"}],nextCursor:null}));
    await h.t.refreshThreads(true);
    assert.deepEqual([...h.t.store.threads].map(t=>t.id),["a","older"]);
    assert.equal(h.$("#btn-more-threads"),null);
    h.t.selectThread("older"); await settle();
    await h.t.refreshThreads(false, true);
    assert.equal(h.$('[data-thread-id="older"] .t-item').getAttribute("aria-current"), "page");
    assert.equal(h.$("#btn-more-threads"),null);
  } finally {h.close();}
});

test("latest history pages preserve chronological order and prepend older messages once", async () => {
  const h=await harness();
  try {
    h.routes.set("GET /api/threads/a/items",()=>response({items:[{type:"agent_message",text:"last"},{type:"user_message",text:"recent"}],order:"desc",nextCursor:"old:+"}));
    h.t.selectThread("a");await settle();
    assert.match(h.$("#conv").textContent,/recent.*last/);
    assert.doesNotMatch(h.$("#conv").textContent,/oldest/);
    h.routes.set("GET /api/threads/a/items?cursor=old%3A%2B",()=>response({items:[{type:"agent_message",text:"oldest"}],order:"desc",nextCursor:null}));
    const view=h.t.getView("a");await h.t.loadHistory(view,true);
    assert.match(h.$("#conv").textContent,/oldest.*recent.*last/s);
    assert.equal(h.$(".history-more"),null);
    assert.equal(h.$("#conv").querySelectorAll(".msg-row").length,3);
  } finally {h.close();}
});

test("one history load reaches the start of a turn instead of only growing its collapsed process", async () => {
  const h=await harness();
  try {
    const steps=(from,n)=>Array.from({length:n},(_,i)=>({type:"command_execution",command:"step "+(from+i),turnId:"t2"}));
    const asked=[];const page=(items,next)=>()=>(asked.push(next),response({items:items.slice().reverse(),order:"desc",nextCursor:next}));
    h.routes.set("GET /api/threads/a/items",page([...steps(20,10),{type:"agent_message",text:"second answer",turnId:"t2"}],"p1"));
    h.routes.set("GET /api/threads/a/items?cursor=p1",page(steps(10,10),"p2"));
    h.routes.set("GET /api/threads/a/items?cursor=p2",page([{type:"user_message",text:"second question",turnId:"t2"},...steps(0,10)],"p3"));
    h.routes.set("GET /api/threads/a/items?cursor=p3",page(Array.from({length:12},(_,i)=>({type:"reasoning",text:"r"+i,turnId:"t1"})),"p4"));
    h.routes.set("GET /api/threads/a/items?cursor=p4",page([{type:"user_message",text:"first question",turnId:"t1"},{type:"agent_message",text:"first answer",turnId:"t1"}],null));
    h.t.selectThread("a");
    const view=h.t.getView("a");
    const waitForPages=async()=>{
      const deadline=Date.now()+2000;
      while(view.loading&&Date.now()<deadline)await settle();
      assert.equal(view.loading,false,"the history page chain finished");
    };
    await waitForPages();
    // Opening stops at the question of the newest turn; the page above it waits for the button.
    assert.match(h.$("#conv").textContent,/second question.*second answer/s);
    assert.doesNotMatch(h.$("#conv").textContent,/first question/);
    assert.equal(h.$("#conv").querySelectorAll(".c-cmd").length,30);
    assert.ok(h.$(".history-more"));assert.equal(h.$("#conv").querySelectorAll(".history-status").length,0);
    // One click fetches p3 (only process of the first turn) and p4 (its question) together.
    asked.length=0;h.$(".history-more").click();await waitForPages();
    assert.deepEqual(asked,["p4",null]);
    assert.match(h.$("#conv").textContent,/first question.*first answer.*second question.*second answer/s);
    assert.equal(h.$(".history-more"),null);
    // A turn longer than the chain limit stops after ten pages and keeps the button.
    let n=0;h.routes.set("GET /api/threads/b/items",()=>(n++,response({items:steps(0,30),order:"desc",nextCursor:"b"+n})));
    for(let i=1;i<20;i++)h.routes.set("GET /api/threads/b/items?cursor=b"+i,()=>(n++,response({items:steps(0,30),order:"desc",nextCursor:"b"+n})));
    await h.t.loadHistory(h.t.getView("b"));
    assert.equal(n,10);assert.equal(h.t.getView("b").nextCursor,"b10");
  } finally {h.close();}
});

test("delete requires an explicit action, preserves failed history and blocks sends in flight", async () => {
  const h=await harness();
  try {
    h.t.selectThread("a");await settle(); h.t.openThreadOptions("a");
    assert.equal(h.calls.filter(c=>c.key.endsWith("/delete")).length,0);
    h.routes.set("POST /api/threads/a/delete",()=>response({error:"fixture refusal"},409));
    await h.$("#btn-thread-delete").onclick();
    assert.equal(h.t.store.curThreadId,"a");assert.match(h.$("#thread-delete-result").textContent,/fixture refusal/);
    const hold=deferred(); h.routes.set("POST /api/threads/a/delete",opts=>{
      assert.equal(opts.headers["X-GW-Setup"],"1");assert.equal(JSON.parse(opts.body).confirm,true);return hold.promise;
    });
    const pending=h.$("#btn-thread-delete").onclick();
    h.$("#input").value="do not send";await h.t.doSend();
    assert.equal(h.calls.filter(c=>c.key.endsWith("/turns")).length,0);
    hold.resolve(response({}));await pending;
    assert.equal(h.t.store.curThreadId,null);assert.equal(h.t.store.views.has("a"),false);
    assert.equal(h.t.store.threads.some(t=>t.id==="a"),false);
    assert.equal(h.$("#thread-dialog").open,false);
  } finally {h.close();}
});

test("server search reaches unloaded conversations and discards obsolete results", async () => {
  const h=await harness();
  try {
    const hold=deferred();h.routes.set("GET /api/threads?search=old",()=>hold.promise);
    h.$("#btn-search-toggle").click();h.$("#search-modal-input").value="old";h.t.queueSearch();
    await new Promise(r=>setTimeout(r,220));
    h.routes.set("GET /api/threads?search=new",()=>response({threads:[{id:"unloaded",title:"new distant history",model:"recorded-model"}]}));
    h.$("#search-modal-input").value="new";h.t.queueSearch();
    hold.resolve(response({threads:[{id:"stale",title:"obsolete"}]}));
    await new Promise(r=>setTimeout(r,220));await settle();
    assert.doesNotMatch(h.$("#search-results").textContent,/obsolete/);
    assert.match(h.$("#search-results").textContent,/distant/);
    h.$(".search-result").click();await settle();assert.equal(h.t.store.curThreadId,"unloaded");
    assert.equal(h.$("#thread-model").textContent,"recorded-model");
    await h.t.refreshThreads(false,true);
    assert.equal(h.t.store.threads.some(thread=>thread.id==="unloaded"),false);
    assert.equal(h.$("#thread-model").hidden,false);
    assert.equal(h.$("#thread-model").textContent,"recorded-model");
    h.routes.set("GET /api/threads",()=>response({threads:[{id:"unloaded",title:"new distant history",model:"newer-model"}]}));
    await h.t.refreshThreads(false,true);
    assert.equal(h.$("#thread-model").textContent,"newer-model");
  } finally {h.close();}
});

test("message actions copy exact text and edit drafts without submitting or overwriting", async () => {
  const h=await harness();
  try {
    h.t.selectThread("a");await settle();let copied;
    Object.defineProperty(h.w.navigator,"clipboard",{value:{writeText:async text=>{copied=text;}}});
    h.$(".msg-user .copy-message").click();await settle();assert.equal(copied,"question a");
    h.$(".msg-user .reuse-message").click();assert.equal(h.$("#input").value,"question a");
    h.$("#input").value="existing draft";h.$(".msg-assist .reuse-message").click();
    assert.equal(h.$("#input").value,"existing draft");
    assert.equal(h.calls.filter(c=>c.key.endsWith("/turns")).length,0);
    const parent=h.w.document.createElement("div");
    h.t.historyRow({type:"command_execution",command:"test",output:"large output",status:"completed"},parent);
    assert.equal(parent.querySelector("details.cmd-card").open,false);
  } finally {h.close();}
});

test("history groups each turn's process items without hiding a lone reply or crossing user boundaries", async () => {
  const h = await harness();
  try {
    const parent = h.w.document.createElement("div");
    const items = [
      {type: "user_message", text: "first question"},
      {type: "reasoning", text: "reason <img src=x>"},
      {type: "command_execution", command: "echo one", output: "output one"},
      {type: "command_execution", command: "echo two", output: "output two"},
      {type: "agent_message", text: "visible reply"},
      {type: "reasoning", text: "another reason"},
      {type: "user_message", text: "second question"},
      {type: "command_execution", command: "echo three", output: "output three"},
    ];
    h.t.historyRow({items}, parent);
    const groups = [...parent.querySelectorAll(".activity-group")];
    assert.deepEqual(groups.map(g => g.querySelector(".activity-count").textContent), ["4 项", "1 项"]);
    assert(groups.every(g => !g.open));
    assert.equal(parent.querySelector(".md").closest(".activity-group"), null);
    assert.equal(parent.querySelectorAll(".msg-user").length, 2);
    assert.equal(parent.querySelector("img"), null);
    assert.deepEqual([...parent.querySelectorAll(".c-out")].map(n => n.textContent), ["output one", "output two", "output three"]);
    groups[0].open = true;
    assert.match(groups[0].textContent, /reason <img src=x>/);
    assert.equal(parent.querySelector(".copy-message").closest(".activity-group"), null);
  } finally { h.close(); }
});

test("process history survives render batches and older-page boundaries in chronological order", async () => {
  const h = await harness();
  try {
    const commands = Array.from({length: 30}, (_, i) => ({type: "command_execution", command: "cmd " + i, output: "out " + i}));
    h.routes.set("GET /api/threads/a/items", () => response({items: commands.slice(10).reverse(), order: "desc", nextCursor: "older"}));
    h.routes.set("GET /api/threads/a/items?cursor=older", () => response({items: commands.slice(0, 10).reverse(), order: "desc"}));
    const view = h.t.getView("a");
    await h.t.loadHistory(view);
    h.t.selectThread("a");
    await h.t.loadHistory(view, true);
    assert.deepEqual([...h.$("#conv").querySelectorAll(".c-cmd")].map(n => n.textContent), commands.map(c => c.command));
    assert.equal(h.$("#conv").querySelectorAll(".activity-group[open]").length, 0);
    assert.equal(h.$(".history-more"), null);
    h.routes.set("GET /api/threads/a/items", () => response({items: commands}));
    await h.t.loadHistory(h.t.store.views.get("a"));
    assert.equal(h.$("#conv").querySelectorAll(".activity-group").length, 1);
    assert.equal(h.$(".activity-count").textContent, "30 项");
  } finally { h.close(); }
});

test("hidden settings defer detailed DOM updates until opened", async () => {
  const h=await harness();
  try {
    const before=h.$("#settings-host").textContent;
    h.t.applyTelemetry({net:{host:"new-host"}});assert.equal(h.$("#settings-host").textContent,before);
    h.$("#btn-settings").click();await settle();assert.equal(h.$("#settings-host").textContent,"new-host");
  } finally {h.close();}
});

test("dictation on HTTP explains fallback without starting microphone capture", async () => {
  const h=await harness();
  try {
    let started=0;h.w.SpeechRecognition=class {start(){started++;}};
    h.$("#btn-dictate").click();await settle();
    assert.equal(h.$("#speech-dialog").open,true);assert.match(h.$("#speech-dialog").textContent,/HTTP.*Win\+H/);
    assert.equal(h.$("#speech-dialog .dialog-actions").lastChild.hidden,true);assert.equal(started,0);
  } finally {h.close();}
});

test("secure dictation needs explicit start, keeps finalized text and stops on navigation", async () => {
  const h=await harness();
  try {
    let recognition,started=0,aborted=0;
    Object.defineProperty(h.w,"isSecureContext",{value:true});
    h.w.SpeechRecognition=class {constructor(){recognition=this;}start(){started++;}stop(){this.onend?.();}abort(){aborted++;this.onend?.();}};
    h.$("#btn-dictate").click();await settle();assert.equal(started,0);
    h.$("#speech-dialog .dialog-actions").lastChild.click();assert.equal(started,1);
    const final=[{transcript:"语音草稿"}];final.isFinal=true;
    const interim=[{transcript:"未确认"}];interim.isFinal=false;
    recognition.onresult({results:[final,interim]});assert.equal(h.$("#input").value,"语音草稿未确认");
    await h.t.doSend();assert.equal(h.calls.filter(c=>c.key==="POST /api/threads").length,0);
    h.t.selectThread("a");await settle();assert.equal(aborted,1);assert.equal(h.t.store.draft.get(null),"语音草稿");
    recognition.onresult({results:[final]});assert.equal(h.$("#input").value,"");
    h.$("#input").value="保留选中文本";h.$("#input").setSelectionRange(2,4);
    h.$("#btn-dictate").click();await settle();h.$("#speech-dialog .dialog-actions").lastChild.click();
    recognition.onerror({error:"not-allowed"});
    assert.equal(h.$("#input").value,"保留选中文本");assert.equal(h.$("#input").readOnly,false);
  } finally {h.close();}
});

test("language follows supported browser preferences and English loads only when needed", async () => {
  const zh=await harness(), en=await harness({browserLanguages:["fr-FR","en-GB"]});
  try {
    assert.equal(zh.w.document.documentElement.lang,"zh-CN");assert.equal(zh.languageLoads,0);
    assert.equal(en.w.document.documentElement.lang,"en");assert.equal(en.languageLoads,1);
    assert.equal(en.$("#btn-settings").textContent.trim(),"Settings");
    assert.equal(en.$("#input").placeholder,"Ask the gateway…");
    assert.equal(en.$("#language-choice").value,"auto");
    en.$("#btn-settings").click();await settle();
    assert.equal(en.$("#btn-save-proxy").textContent,"Save proxy and reconnect");
    assert.equal(en.$("#btn-upload-install").textContent,"Upload and install");
    assert.equal(en.$("#language-choice option[value='zh-CN']").textContent,"简体中文");
    await en.t.setLanguage("zh-CN",true);await en.t.setLanguage("en",true);
    assert.equal(en.languageLoads,1);assert.equal(en.w.localStorage.getItem("gw-language"),"en");
    assert.equal(en.calls.filter(c=>c.key.startsWith("POST ")).length,0);
  } finally {zh.close();en.close();}
});
test("language switching preserves history nodes, draft selection, attachment identity and unsaved settings", async () => {
  const h=await harness();
  try {
    h.t.selectThread("a");await settle();
    const view=h.t.getView("a"),user=view.node.querySelector(".bubble"),answer=view.node.querySelector(".md");
    const userText=user.textContent,answerText=answer.textContent;
    h.$("#input").value="设置 Draft retained";h.$("#input").dispatchEvent(new h.w.Event("input"));h.$("#input").setSelectionRange(2,7);
    const file={id:"a".repeat(32),name:"设置.txt",size:5,state:"ready",type:"text/plain"};
    h.t.store.files.set("a",[file]);h.t.renderAttachments();const card=file.card;
    h.$("#btn-settings").click();await settle();
    h.$("#model-url").value="https://unsaved.example/v1";h.$("#model-url").dispatchEvent(new h.w.Event("input",{bubbles:true}));
    h.t.setPanel("preferences");h.$("#language-choice").focus();
    const calls=h.calls.length;
    await h.t.setLanguage("en",true);
    assert.equal(h.t.getView("a"),view);assert.equal(view.node.querySelector(".md"),answer);
    assert.equal(user.textContent,userText);assert.equal(answer.textContent,answerText);
    assert.equal(h.$("#input").value,"设置 Draft retained");assert.equal(h.$("#input").selectionStart,2);assert.equal(h.$("#input").selectionEnd,7);
    assert.equal(h.t.store.files.get("a")[0],file);assert.equal(file.card,card);assert.equal(h.$(".attachment-name").textContent,"设置.txt");
    assert.equal(h.$("#model-url").value,"https://unsaved.example/v1");assert.equal(h.w.document.activeElement,h.$("#language-choice"));
    assert.equal(h.calls.length,calls);
    assert.equal(view.node.querySelector(".copy-message").getAttribute("aria-label"),"Copy message");
    assert.equal(view.node.querySelector(".reuse-message").getAttribute("aria-label"),"Edit and ask again");
    await h.t.setLanguage("zh-CN",true);
    assert.equal(view.node.querySelector(".reuse-message").title,"编辑后重新提问");
    assert.equal(h.$("#model-url").value,"https://unsaved.example/v1");
  } finally {h.close();}
});
test("running turns, approval decisions and raw output survive locale changes",async()=>{
  const h=await harness();
  try {
    h.t.selectThread("a");await settle();
    h.emit("turn_started",{threadId:"a",turnId:"turn-a"});
    const turn=h.t.store.turn;
    h.emit("item_started",{threadId:"a",itemId:"cmd-locale",type:"command_execution",command:"echo 设置"});
    h.t.approvalCard({id:42,approvalKey:approvalKey(42),threadId:"a",kind:"审批原文",command:"echo 设置",reason:"理由原文"});
    const approval=h.t.store.approvals.get(approvalKey(42));h.t.getView("a").node.append(approval.card);
    await h.t.setLanguage("en",true);
    assert.equal(h.t.store.turn,turn);assert.equal(h.t.store.approvals.get(approvalKey(42)),approval);
    assert.match(approval.card.textContent,/Allow for this session/);assert.match(approval.card.textContent,/理由原文/);
    const command=h.t.getView("a").node.querySelector(".cmd-card");
    assert.equal(command.querySelector(".c-cmd").textContent,"echo 设置");
    assert.equal(command.querySelector(".c-state").textContent,"Running");
    h.t.finishApproval(approvalKey(42),"accept");assert.equal(approval.card.querySelector(".a-timer").textContent,"");
    await h.t.setLanguage("zh-CN",true);
    assert.equal(command.querySelector(".c-state").textContent,"运行中");
    assert.equal(approval.card.querySelector(".a-verdict").textContent,"已通过");
    assert.equal(approval.card.querySelector(".a-timer").textContent,"");
    assert.equal(h.calls.filter(c=>c.key.startsWith("POST ")).length,0);
  } finally {h.close();}
});
test("locale module failures retry safely; stale loads cannot override a newer language choice",async()=>{
  let attempts=0;
  const h=await harness({loadEnglish:()=>++attempts===1?Promise.reject(new Error("offline")):Promise.resolve({default:english})});
  try {
    h.$("#input").value="保留草稿";
    await h.t.setLanguage("en",true);
    assert.equal(h.w.document.documentElement.lang,"zh-CN");assert.equal(h.w.localStorage.getItem("gw-language"),null);
    assert.match(h.$("#language-result").textContent,/加载失败/);assert.equal(h.$("#language-choice").disabled,false);
    await h.t.setLanguage("en",true);assert.equal(h.w.document.documentElement.lang,"en");assert.equal(attempts,2);
    assert.equal(h.$("#input").value,"保留草稿");
  } finally {h.close();}
  const hold=deferred(),r=await harness({loadEnglish:()=>hold.promise});
  try {
    const earlier=r.t.setLanguage("en",true);await r.t.setLanguage("zh-CN",true);
    hold.resolve({default:english});await earlier;
    assert.equal(r.w.document.documentElement.lang,"zh-CN");assert.equal(r.$("#language-choice").value,"zh-CN");
    assert.equal(r.w.localStorage.getItem("gw-language"),"zh-CN");
  } finally {r.close();}
});
test("explicit language overrides browser defaults and denied storage remains usable",async()=>{
  const saved=await harness({browserLanguages:["en-US"],languageChoice:"zh-CN"});
  const blocked=await harness({storageDenied:true});
  try {
    assert.equal(saved.w.document.documentElement.lang,"zh-CN");assert.equal(saved.languageLoads,0);
    saved.w.dispatchEvent(new saved.w.Event("languagechange"));await settle();assert.equal(saved.w.document.documentElement.lang,"zh-CN");
    await saved.t.setLanguage("auto",true);assert.equal(saved.w.document.documentElement.lang,"en");assert.equal(saved.w.localStorage.getItem("gw-language"),null);
    await blocked.t.setLanguage("en",true);assert.equal(blocked.w.document.documentElement.lang,"en");
    assert.match(blocked.$("#language-result").textContent,/cannot save preferences/);
    assert.equal(blocked.$("#language-choice").disabled,false);
  } finally {saved.close();blocked.close();}
});

test("Plugins loads on demand, preserves chat drafts and renders package data as text",async()=>{
  const h=await harness();
  try {
    assert.equal(h.$('#plugins-page'),null);
    assert.equal(h.calls.filter(c=>c.key.includes('/api/plugins')).length,0);
    h.$('#input').value='保留聊天草稿';
    const data={plugins:[{id:'demo',name:'<img src=x onerror=alert(1)>',description:'Custom device',version:'1.0.0',installed:true,enabled:true,configSchema:{type:'object',properties:{address:{type:'string',title:'Address'}}},tools:[]}],instances:[],runtime:[],tasks:[],serialPorts:[]};
    h.routes.set('GET /api/plugins',()=>response(data));
    h.$('#btn-plugins').click();await settle();h.$('link[href^="/plugins.css"]').dispatchEvent(new h.w.Event('load'));await settle();
    assert.equal(h.$('#plugins-page').hidden,false);assert.equal(h.$('#input').value,'保留聊天草稿');
    assert.equal(h.$('#plugins-page img'),null);assert.match(h.$('#plugins-page').textContent,/<img src=x/);
    h.t.selectThread(null);assert.equal(h.$('#plugins-page').hidden,true);assert.equal(h.$('#input').value,'保留聊天草稿');
    h.$('#btn-plugins').click();await settle();await h.t.setLanguage('en',true);
    h.$('.pl-row').click();
    assert.match(h.$('#plugins-page').textContent,/Add device/);
    const add=[...h.w.document.querySelectorAll('#plugins-page button')].find(b=>b.textContent==='Add device');add.click();
    const inputs=h.$('.pl-editor form').querySelectorAll('input');inputs[0].value='Second device';inputs[1].value='192.0.2.4';
    h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);assert.equal(body.action,'instance.save');assert.equal(body.config.address,'192.0.2.4');assert.equal(body.enabled,false);return response({id:'new-device'});});
    h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,1);
    assert.equal(h.$('#input').value,'保留聊天草稿');
  } finally {h.close();}
});
test("Device forms reuse a creation ID and preserve stale edits until the user reloads",async()=>{
  const h=await harness();try{
    const pkg=packageFixture('meter'),data=pluginData([pkg]),posted=[];
    const device={id:'device',plugin:pkg.id,name:'Meter',revision:'before-stop',enabled:true,config:{address:'127.0.0.1'}};
    data.instances=[device];
    h.routes.set('POST /api/plugins',opts=>{
      const body=JSON.parse(opts.body);posted.push(body);
      return body.id?response({code:'instance_conflict',error:'配置已更新，请重新载入并核对后再确认'},409):response({error:'Start failed'},422);
    });
    await openPluginFixture(h,data);h.$('.pl-row').click();
    const button=(root,title)=>[...root.querySelectorAll('button')].find(b=>b.textContent===title);
    button(h.$('.pl-instance'),'配置').click();
    const form=h.$('.pl-editor form');
    form.querySelector('input').value='Unsaved name';
    data.instances=[{...device,name:'Current name',enabled:false,revision:'after-stop'}];
    form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(posted[0].revision,'before-stop');
    assert.equal(form.querySelector('input').value,'Unsaved name');
    const reload=button(form,'重新载入配置');assert.equal(reload.hidden,false);reload.click();await settle();
    assert.equal(h.$('.pl-editor form input').value,'Current name');
    assert.equal(h.$('.pl-editor form input[type=checkbox]').checked,false);
    button(h.$('.pl-crumbs'),'meter').click();
    button(h.$('.pl-editor'),'添加另一台设备').click();
    const newForm=h.$('.pl-editor form');newForm.querySelector('input').value='New meter';
    newForm.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    newForm.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.match(posted[1].createId,/^[0-9a-f]{32}$/);
    assert.equal(posted[1].createId,posted[2].createId);
  }finally{h.close();}
});
test("Plugins retries a failed stylesheet and reports a failed catalog inside its own page",async()=>{
  const h=await harness();
  try {
    h.$('#input').value='Keep this draft';
    h.$('#btn-plugins').click();await settle();
    h.$('link[href^="/plugins.css"]').dispatchEvent(new h.w.Event('error'));await settle();
    assert.equal(h.$('#btn-plugins').disabled,false);assert.equal(h.$('#plugins-page').hidden,true);
    assert.equal(h.$('link[href^="/plugins.css"]'),null);
    h.routes.set('GET /api/plugins',()=>response({error:'catalog unavailable'},503));
    h.$('#btn-plugins').click();await settle();
    h.$('link[href^="/plugins.css"]').dispatchEvent(new h.w.Event('load'));await settle();
    assert.equal(h.$('#plugins-page').hidden,false);assert.equal(h.$('.pl-feedback').hidden,false);
    assert.match(h.$('.pl-feedback').textContent,/catalog unavailable/);
    h.routes.set('GET /api/plugins',()=>response({plugins:[],instances:[],runtime:[],tasks:[],serialPorts:[]}));
    h.$('#btn-plugins').click();await settle();
    assert.equal(h.w.document.querySelectorAll('link[href^="/plugins.css"]').length,1);
    assert.equal(h.$('#input').value,'Keep this draft');
  } finally {h.close();}
});

test("offline plugin creation keeps the input in this tab without creating a server record",async()=>{
  const h=await harness({state:'dead'});
  try {
    await openPluginFixture(h,pluginData());await submitPluginGoal(h,'Read my meter');
    assert.match(h.$('.pl-create-status').textContent,/模型连接/);
    assert.equal(h.$('.pl-composer textarea').value,'Read my meter');
    assert.equal(h.calls.some(c=>['POST /api/plugins','POST /api/threads'].includes(c.key)),false);
  }finally{h.close();}
});
test("plugin task thread context and binding precede the first visible goal message",async()=>{
  const h=await harness();
  try {
    const task={id:'saved-task',goal:'Create a reader',phase:'draft'};
    h.routes.set('GET /api/plugins',()=>response({plugins:[],instances:[],runtime:[],tasks:[task],serialPorts:[]}));
    h.routes.set('POST /api/threads',opts=>{assert.equal(JSON.parse(opts.body).pluginTaskId,task.id);return response({thread:{id:'plugin-thread'}});});
    h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);if(b.action==='task.create')return response(task);assert.equal(b.action,'task.update');assert.equal(b.threadId,'plugin-thread');return response(task);});
    h.$('#btn-plugins').click();await settle();h.$('link[href^="/plugins.css"]').dispatchEvent(new h.w.Event('load'));await settle();
    await submitPluginGoal(h,task.goal);
    const binding=h.calls.findIndex(c=>c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).action==='task.update'),turn=h.calls.findIndex(c=>c.key==='POST /api/threads/plugin-thread/turns');
    assert.ok(binding>=0&&turn>binding);assert.equal(JSON.parse(h.calls[turn].opts.body).text,task.goal);
    assert.equal(h.$('#plugins-page').hidden,true);
  } finally {h.close();}
});

test("a second tab opens the winning plugin conversation without sending another goal",async()=>{
  for(const alreadyBound of [false,true]){
    const h=await harness();try{
      const task={id:'shared-task',goal:'Read temperature',phase:'draft'};
      const bound={...task,threadId:'winning-thread',phase:'working'};
      const data=pluginData();data.tasks=[task];
      h.routes.set('POST /api/threads',opts=>{
        assert.equal(JSON.parse(opts.body).reuseBound,true);
        return response(alreadyBound?{thread:{id:bound.threadId},pluginTask:bound}:{thread:{id:'unbound-thread'}});
      });
      h.routes.set('POST /api/plugins',opts=>{
        if(JSON.parse(opts.body).action==='task.create')return response(task);
        assert.equal(JSON.parse(opts.body).threadId,'unbound-thread');
        return response({code:'task_thread_conflict',task:bound},409);
      });
      h.routes.set('GET /api/threads/winning-thread/items',()=>response({items:[
        {type:'user_message',input:[{text:task.goal}]},
      ],pluginTask:bound}));
      await openPluginFixture(h,data);
      await submitPluginGoal(h,task.goal);
      assert.equal(h.t.store.curThreadId,bound.threadId);
      assert.equal(h.$('#input').value,'');
      assert.equal(h.t.store.threads.some(t=>t.id==='unbound-thread'),false);
      assert.equal(h.calls.some(call=>call.key.endsWith('/turns')),false);
      assert.equal(h.calls.filter(call=>call.key==='POST /api/plugins'&&JSON.parse(call.opts.body).action==='task.update').length,alreadyBound?0:1);
    }finally{h.close();}
  }
});

async function submitPluginGoal(h,text) {
  pluginCreate(h);
  const goal=h.$('.pl-composer textarea');goal.value=text;goal.dispatchEvent(new h.w.Event('input'));
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
}
async function openFixtureReview(h,data) {
  const task=data.tasks[0],id=task.threadId||'review-thread';
  h.routes.set('GET /api/threads/'+id+'/items',()=>response({
    items:[{type:'user_message',input:[{text:task.goal}]}],pluginTask:{...task,threadId:id}
  }));
  h.t.selectThread(id);await settle();
  [...h.$('.plugin-task-view').querySelectorAll('button')].find(b=>b.textContent==='查看配置').click();
  await settle();
}
async function openPluginFixture(h, data) {
  h.routes.set('GET /api/plugins',()=>response(data));
  h.$('#btn-plugins').click();await settle();
  const sheet=h.$('link[href^="/plugins.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));
  await settle();
}
const packageFixture=(id,name=id)=>({id,name,description:'Local device integration',version:'1.0.0',installed:true,enabled:true,configSchema:{type:'object',properties:{address:{type:'string',title:'Address'}}},tools:[]});
const pluginData=(plugins=[])=>({plugins,instances:[],runtime:[],tasks:[],serialPorts:[]});
function pluginCreate(h) {
  h.$('#pl-add').click();
}

test("the existing chat plugin picker attaches an installed package with zero instances",async()=>{
  const h=await harness();try{
    const pkg=packageFixture("empty-package","Meter definition");
    const other=packageFixture("other-meter",pkg.name);
    await openPluginFixture(h,pluginData([pkg,other]));
    h.t.selectThread("edit-chat");await settle();
    h.$("#btn-attach").click();h.$("#attach-plugin").click();
    await settle();await loadLibraryStyles(h);await settle();
    const choices=[...h.w.document.querySelectorAll(".pl-pick-row")];
    assert.equal(choices.length,2);
    for(const candidate of [pkg,other])assert.ok(choices.some(row=>row.textContent.includes(candidate.id)));
    choices.find(row=>row.textContent.includes(pkg.id)).click();await settle();
    assert.equal(h.t.store.resources.get("edit-chat")[0].kind,"plugin");
    h.routes.set("POST /api/threads/edit-chat/turns",()=>response({ok:true}));
    h.t.elms.input.value="Change the display name";await h.t.doSend();await settle();
    const sent=h.calls.find(c=>c.key==="POST /api/threads/edit-chat/turns");
    assert.deepEqual(JSON.parse(sent.opts.body).resources,[{kind:"plugin",id:pkg.id}]);
    assert.ok(!h.calls.some(c=>c.key==="POST /api/plugins"&&JSON.parse(c.opts.body).action==="task.create"));
  }finally{h.close();}
});
test("local I/O prepares its fixed points with no connection parameters or model turn",async()=>{
  const h=await harness({state:"dead"});
  try {
    const data=pluginData(),calls=[];
    data.protocols=[{id:"local-io",name:"本机数字量 I/O",connection:"local"}];
    await openPluginFixture(h,data);pluginCreate(h);
    const protocol=h.$("[data-protocol]");protocol.value="local-io";protocol.dispatchEvent(new h.w.Event("change"));
    const submit=h.$(".pl-create-send");
    assert.equal(submit.disabled,false);assert.equal(submit.getAttribute("aria-label"),"创建插件");
    h.routes.set("POST /api/plugins",opts=>{
      const body=JSON.parse(opts.body);calls.push(body);
      data.plugins.push({...packageFixture(body.definition.id),...body.definition});
      return response(data.plugins[0]);
    });
    h.$(".pl-create-form").dispatchEvent(new h.w.Event("submit",{cancelable:true}));await settle();
    assert.equal(data.instances.length,0);
    assert.deepEqual(calls.map(c=>c.action),["native.save"]);
    assert.equal(calls[0].definition.protocol,"local-io");
    assert.equal(h.calls.some(c=>c.key.endsWith("/turns")),false);
  }finally{h.close();}
});

test("local I/O shows fixed permissions and sends only an explicitly chosen output level",async()=>{
  const h=await harness();
  try {
    const points=["DI1","DI2","DO1","DO2"].map((key,i)=>({key,name:key,type:"bool",writable:i>=2}));
    const pkg={...packageFixture("local-board"),runtime:"native",protocol:"local-io",points};
    const data=pluginData([pkg]);
    data.instances=[{id:"board",plugin:pkg.id,enabled:true}];
    data.runtime=[{id:"board",phase:"running",data:{protocol:"local-io",channels:points.map(p=>({...p,value:!p.writable,quality:"good"}))}}];
    const calls=[];
    h.routes.set("POST /api/plugins",opts=>{
      const body=JSON.parse(opts.body);calls.push(body);
      return response({accepted:true,delivery:"output_verified",...body.arguments.values[0]});
    });
    await openPluginFixture(h,data);
    h.$(".pl-row").click();
    h.$(".pl-data").open=true;h.$(".pl-data").dispatchEvent(new h.w.Event("toggle"));
    const rows=[...h.$(".pl-data tbody").rows].map(row=>[...row.cells].map(c=>c.textContent));
    assert.deepEqual(rows.map(c=>[c[0],c[1],c[3]]),points.map(p=>[p.key,p.writable?"低电平（0）":"高电平（1）",p.writable?"可写":"只读"]));
    [...h.$(".pl-instance").querySelectorAll("button")].find(b=>b.textContent==="设置输出电平").click();
    const form=h.$(".pl-editor form"),[key,value]=form.querySelectorAll("select");
    assert.deepEqual([...key.options].map(o=>o.value),["DO1","DO2"]);
    assert.equal(value.required,true);assert.equal(value.value,"");
    form.dispatchEvent(new h.w.Event("submit",{cancelable:true}));await settle();assert.equal(calls.length,0);
    key.value="DO2";value.value="0";
    form.dispatchEvent(new h.w.Event("submit",{cancelable:true}));await settle();
    assert.deepEqual(calls,[{action:"call",id:"board",tool:"local_io_write",arguments:{values:[{key:"DO2",value:0}]}}]);
    assert.match(form.textContent,/DO2 · 低电平（0） · 输出电平已读回/);
  } finally {h.close();}
});

test("plugin search is local, retains rows and filters when returning from a detail",async()=>{
  const h=await harness();
  try {
    const data=pluginData([packageFixture('meter','Meter reader'),packageFixture('relay','Relay control')]);
    data.instances=[{id:'device',plugin:'meter',name:'Workshop',enabled:true}];
    data.runtime=[{id:'device',phase:'running',data:{large:'payload'}}];
    await openPluginFixture(h,data);
    const rows=[...h.w.document.querySelectorAll('.pl-row')],reads=h.calls.filter(c=>c.key==='GET /api/plugins').length;
    assert.equal(h.$('.pl-instance'),null);assert.equal(h.$('.pl-output'),null);
    h.$('#pl-search').value='METER';h.$('#pl-search').dispatchEvent(new h.w.Event('input'));
    assert.equal(rows[0].hidden,false);assert.equal(rows[1].hidden,true);assert.equal(h.$('.pl-count').textContent,'1 / 2');
    rows[0].click();assert.equal(h.$('.pl-catalog').hidden,true);assert.match(h.$('.pl-editor h1').textContent,/Meter/);
    assert.equal(h.$('.pl-output').textContent,'');assert.equal(h.$('.pl-data').open,false);
    h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));assert.match(h.$('.pl-output').textContent,/payload/);
    h.$('.pl-crumbs button').click();assert.equal(h.$('#pl-search').value,'METER');assert.equal(h.w.document.activeElement,h.$('.pl-row'));
    const visible=[...h.w.document.querySelectorAll('.pl-row')].filter(r=>!r.hidden);assert.equal(visible.length,1);
    h.$('#pl-search').value='unknown';h.$('#pl-search').dispatchEvent(new h.w.Event('input'));assert.equal(h.$('.pl-empty').hidden,false);
    h.$('.pl-search button').click();assert.equal(h.$('#pl-search').value,'');assert.equal(h.$('.pl-count').textContent,'2');
    assert.equal(h.calls.filter(c=>c.key==='GET /api/plugins').length,reads);
  } finally {h.close();}
});

test("Add plugin opens the focused creation form directly and import has its own action",async()=>{
  const h=await harness();
  try {
    await openPluginFixture(h,pluginData());
    const add=h.$('#pl-add');assert.equal(add.getAttribute('aria-haspopup'),null);
    assert.equal(h.$('#pl-catalog-menu'),null);assert.equal(h.$('#pl-catalog-label').textContent,'已安装');
    await h.t.setLanguage('en',true);assert.equal(add.textContent,'Add plugin');assert.ok(add.querySelector('svg'));
    assert.equal(h.$('#pl-import').textContent,'Import plugin');
    add.click();assert.equal(h.w.document.activeElement,h.$('.pl-composer textarea'));
    await h.t.setLanguage('zh-CN',true);assert.ok(h.$('.pl-create-send svg'));assert.equal(h.$('.pl-create-send').getAttribute('aria-label'),'开始分析');
  } finally {h.close();}
});

test("installed plugins filter by protocol and update issue counts without replacing focused rows",async()=>{
  const h=await harness();try{
    const narrow=new h.w.EventTarget(), matchMedia=h.w.matchMedia;
    narrow.matches=false;
    h.w.matchMedia=query=>query==="(max-width: 767px)"?narrow:matchMedia(query);
    const meter={...packageFixture('meter','Workshop meter'),protocol:'modbus-tcp'};
    const broker={...packageFixture('broker','Broker'),protocol:'mqtt-broker'};
    const data=pluginData([meter,broker,{...packageFixture('disabled'),enabled:false}]);
    data.protocols=[{id:'modbus-tcp',name:'Modbus TCP'},{id:'mqtt-broker',name:'MQTT Broker'}];
    data.instances=[
      {id:'m1',plugin:'meter',name:'Meter 1',enabled:true},
      {id:'m2',plugin:'meter',name:'Meter 2',enabled:false},
      {id:'b1',plugin:'broker',name:'Service',enabled:true}
    ];
    data.runtime=[
      {id:'m1',phase:'running',error:'timeout',data:{protocol:'modbus-tcp'}},
      {id:'m2',phase:'failed',error:'previous error'},
      {id:'b1',phase:'running',data:{protocol:'mqtt-broker',state:'listening'}}
    ];
    await openPluginFixture(h,data);
    const filter=h.$('[aria-label="按协议筛选"]');
    const issue=h.$('.pl-catalog-filters [aria-pressed]');
    const rows=[...h.w.document.querySelectorAll('.pl-catalog-item')];
    assert.equal(rows[0].querySelector('.pl-row-count').textContent,'2 台设备');
    assert.equal(rows[0].querySelector('.pl-status').textContent,'1 台异常');
    assert.equal(rows[0].querySelector('.pl-status').dataset.tone,'error');
    assert.equal(rows[1].querySelector('.pl-status').textContent,'运行中');
    assert.equal(rows[1].querySelector('.pl-status').dataset.tone,'success');
    assert.equal(rows[2].querySelector('.pl-status').textContent,'已禁用');
    filter.value='mqtt-broker';filter.dispatchEvent(new h.w.Event('change'));
    assert.deepEqual(rows.map(row=>row.hidden),[true,false,true]);
    issue.click();
    assert.equal(h.$('.pl-count').textContent,'0 / 3');
    narrow.matches=true;narrow.dispatchEvent(new h.w.Event('change'));
    assert.equal(h.$('.pl-count').textContent,'0 / 3');
    assert.equal(h.$('.pl-header').parentElement,h.$('.pl-toolbar'));
    narrow.matches=false;narrow.dispatchEvent(new h.w.Event('change'));
    assert.equal(h.$('.pl-count').textContent,'0 / 3');
    assert.equal(h.$('.pl-header').parentElement,h.$('.pl-catalog'));
    [...h.$('.pl-empty').querySelectorAll('button')].find(b=>b.textContent==='清除筛选').click();
    assert.equal(h.$('.pl-count').textContent,'3');
    const toggle=h.$('.pl-filter-toggle');
    assert.equal(toggle.getAttribute('aria-expanded'),'false');
    assert.equal(h.w.document.activeElement,toggle);
    toggle.click();assert.equal(h.$('#pl-catalog-filters').hidden,false);
    issue.click();assert.equal(h.$('.pl-filter-count').textContent,'1');
    h.$('#btn-plugins').click();await settle();assert.equal(h.$('#pl-catalog-filters').hidden,false);
    assert.equal(h.$('.pl-count').textContent,'1 / 3');
    const meterRow=h.$('.pl-catalog-item');meterRow.querySelector('.pl-row').focus();
    data.runtime[0]={id:'m1',phase:'running',data:{ok:false}};
    h.t.store.refreshPlugins();await new Promise(resolve=>setTimeout(resolve,470));await settle();
    assert.equal(h.$('.pl-catalog-item'),meterRow);
    assert.equal(meterRow.hidden,true);
    assert.equal(meterRow.querySelector('.pl-status').textContent,'连接中');
    assert.equal(meterRow.querySelector('.pl-status').dataset.tone,'pending');
    assert.equal(h.w.document.activeElement,issue);
    assert.equal(h.$('.pl-count').textContent,'0 / 3');
    await h.t.setLanguage('en',true);
    assert.equal(filter.getAttribute('aria-label'),'Filter by protocol');
    assert.equal(issue.textContent,'Issues only');
    assert.equal(h.$('.pl-catalog-item .pl-row .sr-only').textContent,'View devices');
    assert.equal(h.$('.pl-catalog-item:nth-child(2) .pl-row-count').textContent,'1 service');
    assert.equal(h.$('.pl-catalog-item:nth-child(2) .pl-row .sr-only').textContent,'View service');
  }finally{h.close();}
});

test("plugin detail defaults to devices and keeps its information tab through refresh and editing",async()=>{
  const h=await harness();try{
    const pkg={...packageFixture('meter','Workshop meter'),runtime:'native',protocol:'modbus-tcp',canRollback:true,
      points:[{key:'temperature',name:'Temperature',type:'float32',unit:'°C'}]};
    const data=pluginData([pkg]);
    data.instances=[{id:'m1',plugin:pkg.id,name:'Meter 1',enabled:true}];
    data.runtime=[{id:'m1',phase:'running',error:'timeout'}];
    await openPluginFixture(h,data);
    assert.equal(h.$('.pl-catalog-item .pl-row .sr-only').textContent,'查看设备');
    h.$('.pl-catalog-item .pl-row').click();
    assert.equal(h.$('#pl-package-devices').getAttribute('aria-selected'),'true');
    assert.match(h.$('.pl-package-meta').textContent,/modbus-tcp.*1.0.0/);
    assert.equal(h.$('.pl-instance .pl-status').dataset.tone,'error');
    assert.equal(h.$('.pl-package-management'),null);
    h.$('#pl-package-devices').dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'End',bubbles:true,cancelable:true}));
    assert.equal(h.w.document.activeElement,h.$('#pl-package-info'));
    assert.equal(h.$('#pl-package-panel').getAttribute('aria-labelledby'),'pl-package-info');
    assert.equal(h.$('.pl-instance'),null);
    assert.equal(h.$('.pl-package-points summary').textContent,'点位定义（1）');
    assert.match(h.$('.pl-package-points dd').textContent,/temperature.*float32.*°C/);
    const management=()=>[...h.$('.pl-package-management').querySelectorAll('button')];
    assert.deepEqual(management().map(button=>button.textContent),['导出插件','回滚版本','卸载']);
    pkg.version='1.1.0';
    h.t.store.refreshPlugins();await new Promise(resolve=>setTimeout(resolve,470));await settle();
    assert.equal(h.$('#pl-package-info').getAttribute('aria-selected'),'true');
    assert.equal(h.w.document.activeElement,h.$('#pl-package-info'));
    assert.match(h.$('.pl-package-meta').textContent,/1.1.0/);
    const attach=[...h.$('.pl-detail-header').querySelectorAll('button')].find(b=>b.textContent==='添加到对话');
    attach.click();await settle();
    assert.equal(h.$('#plugins-page').hidden,true);
    assert.equal(h.t.store.resources.get(h.t.store.curThreadId)[0].id,pkg.id);
    h.$('#btn-plugins').click();await settle();
    h.$('.pl-catalog-item .pl-menu-wrap > button').click();
    h.$('.pl-catalog-item [role=menuitem]').click();
    assert.equal(h.$('#pl-package-info').getAttribute('aria-selected'),'true');
  }finally{h.close();}
});

test("plugin creation keeps its goal and optional connection drafts across navigation and language",async()=>{
  const h=await harness();
  try {
    await openPluginFixture(h,pluginData([packageFixture('meter')]));pluginCreate(h);
    const goal=h.$('.pl-composer textarea'),connection=h.$('.pl-connection select');goal.value='Create a meter reader';goal.dispatchEvent(new h.w.Event('input'));
    assert.equal(h.$('.pl-connection').hidden,true);
    connection.value='network';connection.dispatchEvent(new h.w.Event('change'));
    const address=[...h.$('.pl-connection').querySelectorAll('input')].at(-1);address.value='192.0.2.8';
    h.$('.pl-crumbs button').click();h.$('.pl-row').click();
    await h.t.setLanguage('en',true);h.$('.pl-crumbs button').click();pluginCreate(h);
    assert.equal(h.$('.pl-composer textarea'),goal);assert.equal(goal.value,'Create a meter reader');assert.equal(address.value,'192.0.2.8');
    assert.equal(h.$('.pl-create h1').textContent,'Which plugin would you like to create?');
    h.t.selectThread(null);h.$('#btn-plugins').click();await settle();assert.equal(h.$('#pl-catalog-label').textContent,'Installed');pluginCreate(h);assert.equal(h.$('.pl-composer textarea'),goal);
    const hold=deferred();h.routes.set('POST /api/plugins',()=>hold.promise);
    h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));
    h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,1);assert.equal(goal.disabled,true);
    hold.resolve(response({error:'offline'},503));await settle();assert.equal(goal.disabled,false);assert.equal(goal.value,'Create a meter reader');
  } finally {h.close();}
});

test("plugin runtime refresh preserves expanded output, form edits and resumes after close",async()=>{
  const h=await harness();
  try {
    const data=pluginData([packageFixture('meter')]);data.instances=[{id:'i',plugin:'meter',name:'Meter',enabled:true,config:{address:'192.0.2.1'}}];
    let serializations=0;data.runtime=[{id:'i',phase:'running',connectedChannels:1,data:{toJSON(){serializations++;return {sample:42};}}}];
    await openPluginFixture(h,data);assert.equal(serializations,0);h.$('.pl-row').click();assert.equal(serializations,0);
    const row=h.$('.pl-instance'),disclosure=h.$('.pl-data');disclosure.open=true;disclosure.dispatchEvent(new h.w.Event('toggle'));
    assert.ok(serializations>0);const before=serializations;
    h.t.store.refreshPlugins();await new Promise(r=>setTimeout(r,1100));await settle();
    assert.equal(h.$('.pl-instance'),row);assert.equal(disclosure.open,true);assert.ok(serializations>before);
    [...h.w.document.querySelectorAll('.pl-instance button')].find(b=>b.textContent==='配置').click();
    const name=h.$('.pl-editor input');name.value='Unsaved device';name.focus();
    h.t.store.refreshPlugins();await new Promise(r=>setTimeout(r,1100));await settle();
    assert.equal(h.$('.pl-editor input'),name);assert.equal(name.value,'Unsaved device');assert.equal(h.w.document.activeElement,name);
    h.t.store.refreshPlugins();h.t.selectThread(null);h.$('#btn-plugins').click();await settle();
    const reads=h.calls.filter(c=>c.key==='GET /api/plugins').length;
    h.t.store.refreshPlugins();await new Promise(r=>setTimeout(r,1100));await settle();
    assert.equal(h.calls.filter(c=>c.key==='GET /api/plugins').length,reads+1);
  } finally {h.close();}
});

test("plugin uninstall opens a cancellable confirmation and preserves errors for retry",async()=>{
  const h=await harness();
  try {
    await openPluginFixture(h,pluginData([packageFixture('meter')]));h.$('.pl-row').click();
    h.$('#pl-package-info').click();
    const show=()=>{[...h.w.document.querySelectorAll('.pl-package-management button')].find(n=>n.textContent==='卸载').click();};
    show();assert.equal(h.$('.pl-confirm').open,true);assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
    h.$('.pl-confirm').dispatchEvent(new h.w.Event('cancel',{cancelable:true}));assert.equal(h.$('.pl-confirm'),null);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
    show();h.routes.set('POST /api/plugins',()=>response({error:'device busy'},409));
    h.$('.pl-confirm .pl-primary').click();await settle();assert.equal(h.$('.pl-confirm').open,true);assert.equal(h.$('.pl-confirm .pl-error').textContent,'device busy');
    assert.equal(h.$('.pl-confirm .pl-primary').disabled,false);
  } finally {h.close();}
});

test("plugin task updates keep answers and focus while displaying the latest progress",async()=>{
  const h=await harness();
  try {
    const data=pluginData();data.tasks=[{id:'t',goal:'Connect a meter',phase:'needs_input',questions:[{id:'address',title:'Address'}]}];
    await openPluginFixture(h,data);await openFixtureReview(h,data);
    const address=h.$('[data-question]');address.value='192.0.2.12';address.dispatchEvent(new h.w.Event('input'));address.focus();address.setSelectionRange(3,5);
    data.tasks[0].message='Protocol selected';h.t.store.refreshPlugins();await new Promise(r=>setTimeout(r,1100));await settle();
    assert.equal(h.$('[data-question]').value,'192.0.2.12');assert.equal(h.w.document.activeElement,h.$('[data-question]'));assert.equal(h.$('[data-question]').selectionStart,3);
    assert.match(h.$('.pl-editor').textContent,/Protocol selected/);
  } finally {h.close();}
});


test("plugin archive upload retries a lost creation acknowledgement with the same reservation key",async()=>{
  const h=await harness();
  try {
    await openPluginFixture(h,pluginData());h.$('#pl-import').click();
    const file=new h.w.File(['archive'],'plugin.tar.gz',{type:'application/gzip'});
    Object.defineProperty(h.$('.pl-editor input[type=file]'),'files',{value:[file]});
    h.routes.set('POST /api/uploads',()=>Promise.reject(new Error("network")));
    h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
    h.routes.set('POST /api/uploads',()=>response({id:'upload'}));
    h.routes.set('POST /api/uploads/upload/0',()=>response({offset:file.size}));
    h.routes.set('POST /api/uploads/upload/complete',()=>response({id:'upload',size:file.size}));
    h.routes.set('POST /api/plugins',opts=>{assert.equal(JSON.parse(opts.body).uploadId,'upload');return response({ok:true});});
    h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    const keys=h.calls.filter(c=>c.key==='POST /api/uploads').map(c=>JSON.parse(c.opts.body).requestId);
    assert.equal(keys.length,2);
    assert.match(keys[0],/^[0-9a-f]{32}$/);
    assert.equal(keys[0],keys[1]);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,1);
    assert.match(h.$('.pl-feedback').textContent,/插件已安装/);
  } finally {h.close();}
});


test("plugin export downloads the installed package, names it after the plugin and reports failures",async()=>{
  const h=await harness();
  try {
    await openPluginFixture(h,pluginData([{...packageFixture('meter','Meter/Main: A'),canRollback:true}]));h.$('.pl-row').click();
    h.$('#pl-package-info').click();
    const items=()=>[...h.w.document.querySelectorAll('.pl-package-management button')];
    assert.deepEqual(items().map(n=>n.textContent),['导出插件','回滚版本','卸载']);
    let filename,revoked=0,clicks=0;
    h.w.HTMLAnchorElement.prototype.click=function(){filename=this.download;clicks++;};h.w.URL.revokeObjectURL=()=>revoked++;
    h.routes.set('GET /api/plugins/meter/package',()=>({ok:true,status:200,blob:async()=>new h.w.Blob(['package'])}));
    items().find(n=>n.textContent==='导出插件').click();await settle();
    assert.equal(filename,'Meter_Main_ A-1.0.0.tar.gz');assert.equal(clicks,1);
    assert.match(h.$('.pl-feedback').textContent,/导入插件/);assert.equal(h.$('.pl-feedback').classList.contains('pl-error'),false);
    assert.equal(h.$('a[download]'),null,'the temporary link is removed');
    h.routes.set('GET /api/plugins/meter/package',()=>response({error:'插件不存在或未安装'},404));
    items().find(n=>n.textContent==='导出插件').click();await settle();
    assert.equal(clicks,1);assert.equal(h.$('.pl-feedback').textContent,'导出插件失败：插件不存在或未安装');assert.equal(h.$('.pl-feedback').classList.contains('pl-error'),true);
    assert.equal(h.calls.filter(c=>c.key==='GET /api/plugins/meter/package').length,2);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0,'export never changes plugin state');
    await h.t.setLanguage('en');await settle();
    assert.deepEqual(items().map(n=>n.textContent),['Export plugin','Roll back','Uninstall']);
  } finally {h.close();}
});

test("plugin navigation and detail fallback localize in both directions without changing user metadata",async()=>{
  const h=await harness();
  try {
    const data=pluginData([packageFixture('custom','My Plugins device')]);
    await openPluginFixture(h,data);
    for(const node of [h.$('#btn-plugins'),h.$('.pl-header h1')])assert.equal(node.textContent,'插件');
    assert.equal(h.$('#pl-catalog-label').textContent,'已安装');
    assert.equal(h.$('#btn-plugins').title,'插件');assert.equal(h.$('#plugins-page').getAttribute('aria-label'),'插件');
    h.$('.pl-row').click();h.$('#pl-package-info').click();assert.equal(h.$('.pl-info dd:last-child').textContent,'无');
    await h.t.setLanguage('en',true);assert.equal(h.$('.pl-crumbs button').textContent,'Plugins');assert.equal(h.$('.pl-info dd:last-child').textContent,'None');
    assert.equal(h.$('.pl-editor h1').textContent,'My Plugins device');
    assert.equal(h.$('.pl-detail-top svg').getAttribute('viewBox'),'0 0 20 20');
    assert.equal(h.$('#icon-plugins path').getAttribute('stroke'),'none');
    await h.t.setLanguage('zh-CN',true);assert.equal(h.$('.pl-crumbs button').textContent,'插件');assert.equal(h.$('.pl-info dd:last-child').textContent,'无');
    h.$('.pl-crumbs button').click();assert.equal(h.$('.pl-header h1').textContent,'插件');
    h.$('#btn-settings').click();await settle();assert.match(h.$('#model-key').parentElement.textContent,/API 密钥/);
  } finally {h.close();}
});

test("localized plugin file picker validates, keeps File identity across language changes and never uploads on selection",async()=>{
  const h=await harness();
  try {
    await openPluginFixture(h,pluginData());h.$('#pl-import').click();
    const file=h.$('.pl-editor input[type=file]'),choose=h.$('.pl-editor .file-picker-button'),name=h.$('.pl-editor .file-picker-name');
    assert.equal(choose.textContent,'选择文件');assert.equal(name.textContent,'未选择文件');assert.equal(file.hidden,true);
    const invalid=new h.w.Event('invalid',{cancelable:true});file.dispatchEvent(invalid);
    assert.equal(invalid.defaultPrevented,true);assert.equal(h.w.document.activeElement,choose);assert.equal(name.textContent,'请先选择文件');
    const selected=new h.w.File(['x'],'中文资料 <img src=x>.tar.gz');Object.defineProperty(file,'files',{value:[selected],configurable:true});
    file.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(name.textContent,selected.name);assert.equal(h.$('.file-picker img'),null);
    assert.equal(choose.getAttribute('aria-invalid'),'false');
    await h.t.setLanguage('en',true);assert.equal(choose.textContent,'Choose file');assert.equal(name.textContent,selected.name);assert.equal(file.files[0],selected);
    assert.equal(choose.getAttribute('aria-label'),'Choose file · Plugin package');
    await h.t.setLanguage('zh-CN',true);assert.equal(choose.textContent,'选择文件');assert.equal(file.files[0],selected);
    assert.equal(h.calls.filter(c=>c.key.startsWith('POST ')).length,0);
  } finally {h.close();}
});

test("Codex offline installer shares the translated file control and locks it only while busy",async()=>{
  const h=await harness();
  try {
    const setup={model:{revision:0},network:{devices:[]},installer:{arch:'aarch64',installed:true,phase:'idle'}};
    h.routes.set('GET /api/settings',()=>response(setup));h.$('#btn-settings').click();await settle();
    h.$('[data-install-mode="offline"]').click();
    const file=h.$('#install-file'),choose=h.$('#offline-form .file-picker-button'),name=h.$('#offline-form .file-picker-name');
    assert.equal(choose.textContent,'选择文件');assert.equal(choose.disabled,false);assert.equal(name.textContent,'未选择文件');
    const selected=new h.w.File(['archive'],'codex-aarch64.tar.gz');Object.defineProperty(file,'files',{value:[selected]});file.dispatchEvent(new h.w.Event('change'));
    await h.t.setLanguage('en',true);assert.equal(choose.textContent,'Choose file');assert.equal(name.textContent,selected.name);
    setup.installer.busy=true;await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(file.disabled,true);assert.equal(choose.disabled,true);
    setup.installer.busy=false;await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(file.disabled,false);assert.equal(choose.disabled,false);assert.equal(file.files[0],selected);
    assert.equal(h.calls.filter(c=>c.key.startsWith('POST ')).length,0);
  } finally {h.close();}
});

test("plugin archive selection remains locked during upload and unlocks after an error",async()=>{
  const h=await harness();
  try {
    await openPluginFixture(h,pluginData());h.$('#pl-import').click();
    const file=h.$('.pl-editor input[type=file]'),choose=h.$('.pl-editor .file-picker-button');
    Object.defineProperty(file,'files',{value:[new h.w.File(['x'],'plugin.tar.gz')]});file.dispatchEvent(new h.w.Event('change'));
    const pending=deferred();h.routes.set('POST /api/uploads',()=>pending.promise);
    h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));assert.equal(file.disabled,true);assert.equal(choose.disabled,true);
    pending.resolve(response({error:'offline'},503));await settle();assert.equal(file.disabled,false);assert.equal(choose.disabled,false);
    assert.equal(h.$('.file-picker-name').textContent,'plugin.tar.gz');
  } finally {h.close();}
});

const comFixture = () => [
  {name:'COM1',path:'/dev/ttyS8',available:true,allowed:true},
  {name:'COM2',path:'/dev/ttyS3',available:true,allowed:true},
  {name:'COM5',path:'/dev/ttyACM0',available:false,allowed:true},
  {name:'COM10',path:'/dev/ttyS10',available:true,allowed:false}
];
const serialSchema = path => ({type:'object',properties:{channels:{type:'object',properties:{device:{type:'object',required:['path'],properties:{
  transport:{type:'string',enum:['serial'],default:'serial'},path:{type:'string',format:'serial-port',...path}
}}}}}});
test("plugin creation presents physical COM labels, keeps selection across language changes and saves COM answers",async()=>{
  const h=await harness();
  try {
    const data={...pluginData(),serialPortOptions:comFixture()};await openPluginFixture(h,data);pluginCreate(h);
    const form=h.$('.pl-editor form'),selects=h.$('.pl-connection').querySelectorAll('select'),port=selects[1];
    selects[0].value='serial';selects[0].dispatchEvent(new h.w.Event('change'));
    assert.deepEqual([...port.options].map(o=>o.textContent),['暂不确定','COM1','COM2','COM5 · 未连接','COM10 · 不可用']);
    assert.equal(port.options[4].disabled,true);assert.equal(port.options[3].disabled,false);
    assert.doesNotMatch(form.textContent,/\/dev\/tty/);port.value='COM2';form.querySelector('textarea').value='Read COM2 meter';form.querySelector('textarea').dispatchEvent(new h.w.Event('input'));
    await h.t.setLanguage('en',true);assert.equal(port.value,'COM2');assert.equal(port.options[3].textContent,'COM5 · Disconnected');
    await h.t.setLanguage('zh-CN',true);assert.equal(port.value,'COM2');
    h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);if(b.action==='task.update')return response({...data.tasks[0],...b});assert.deepEqual(b.answers,{connection:'serial',port:'COM2'});data.tasks=[{id:'com-task',goal:b.goal,phase:'draft'}];return response(data.tasks[0]);});
    form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).action==='task.create').length,1);assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,1);
  } finally {h.close();}
});
test("serial device configuration renders a COM selector and preserves a mapped legacy path and schema enum",async()=>{
  const h=await harness();
  try {
    const pkg=packageFixture('serial-reader');pkg.configSchema=serialSchema({enum:['/dev/ttyS8','/dev/ttyS3'],default:'/dev/ttyS3'});
    await openPluginFixture(h,{...pluginData([pkg]),serialPortOptions:comFixture()});h.$('.pl-row').click();
    [...h.w.document.querySelectorAll('.pl-editor button')].find(b=>b.textContent==='添加设备').click();
    const form=h.$('.pl-editor form'),port=[...form.querySelectorAll('select')].find(s=>s.options[0]?.value==='');
    assert.equal(port.value,'/dev/ttyS3');assert.deepEqual([...port.options].map(o=>o.textContent),['暂不确定','COM1','COM2']);
    assert.doesNotMatch(form.textContent,/\/dev\/tty/);form.querySelector('input').value='Serial meter';port.value='/dev/ttyS8';
    h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);assert.equal(b.config.channels.device.path,'/dev/ttyS8');return response({id:'serial-device'});});
    form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,1);
  } finally {h.close();}
});
test("missing COM metadata never invents labels from tty order or discards an existing configured path",async()=>{
  const h=await harness();
  try {
    const pkg=packageFixture('serial-reader');pkg.configSchema=serialSchema({default:'/dev/ttyS7'});
    await openPluginFixture(h,{...pluginData([pkg]),serialPorts:['/dev/ttyS3','/dev/ttyS7']});pluginCreate(h);
    let port=h.$('.pl-connection').querySelectorAll('select')[1];assert.equal(port.options.length,1);assert.match(h.$('.pl-editor').textContent,/未读取到串口映射/);
    h.$('.pl-crumbs button').click();h.$('.pl-row').click();
    [...h.w.document.querySelectorAll('.pl-editor button')].find(b=>b.textContent==='添加设备').click();
    port=[...h.$('.pl-editor form').querySelectorAll('select')].find(s=>s.options[0]?.value==='');
    assert.equal(port.value,'/dev/ttyS7');assert.equal(port.selectedOptions[0].textContent,'原串口（映射不可用）');
    assert.doesNotMatch(h.$('.pl-editor').textContent,/\/dev\/tty/);
  } finally {h.close();}
});
test("legacy serial channel schemas and task choices show COM labels without changing answer values",async()=>{
  const h=await harness({state:'dead'});
  try {
    const pkg=packageFixture('legacy-serial');pkg.configSchema=serialSchema({default:'COM2'});delete pkg.configSchema.properties.channels.properties.device.properties.path.format;
    const task={id:'legacy-task',goal:'Choose port',phase:'needs_input',questions:[{id:'port',title:'串口',options:['/dev/ttyS8','/dev/ttyS3']}]};
    const data={...pluginData([pkg]),tasks:[task],serialPortOptions:comFixture()};await openPluginFixture(h,data);
    h.$('.pl-row').click();[...h.w.document.querySelectorAll('.pl-editor button')].find(b=>b.textContent==='添加设备').click();
    assert.equal([...h.$('.pl-editor form').querySelectorAll('select')].find(s=>s.value==='COM2').selectedOptions[0].textContent,'COM2');
    h.$('#btn-plugins').click();await settle();await openFixtureReview(h,data);
    const form=h.$('.pl-editor form'),port=form.querySelector('select');assert.deepEqual([...port.options].map(o=>o.textContent),['请选择','COM1','COM2']);
    port.value='/dev/ttyS3';port.dispatchEvent(new h.w.Event('input'));
    h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);assert.equal(b.answers.port,'/dev/ttyS3');return response(task);});
    form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,1);
  } finally {h.close();}
});

test("permissions preserve native defaults, require full-access confirmation and save without Codex",async()=>{
  const h=await harness({state:'dead'});
  try {
    const setup={permissions:{configured:false,invalid:false,revision:0},model:{revision:0},network:{devices:[]}};
    h.routes.set('GET /api/settings',()=>response(setup));h.$('#btn-settings').click();await settle();
    assert.equal(h.$('#permissions-mode').value,'');assert.equal(h.$('#btn-save-permissions').disabled,true);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/permissions').length,0);
    const mode=h.$('#permissions-mode');mode.value='full';mode.dispatchEvent(new h.w.Event('input',{bubbles:true}));mode.dispatchEvent(new h.w.Event('change'));
    assert.equal(h.$('#permissions-confirm-row').hidden,false);assert.equal(h.$('#btn-save-permissions').disabled,true);
    h.$('#permissions-confirm').checked=true;h.$('#permissions-confirm').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    const pending=deferred();h.routes.set('POST /api/settings/permissions',opts=>{const b=JSON.parse(opts.body);assert.deepEqual(b,{revision:0,sandbox:'danger-full-access',approvalPolicy:'never',networkAccess:true,confirmFullAccess:true});assert.equal(opts.headers['X-GW-Setup'],'1');return pending.promise;});
    h.$('#permissions-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));
    assert.equal(mode.disabled,true);assert.equal(h.$('#btn-save-permissions').disabled,true);
    h.$('#permissions-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));
    pending.resolve(response({configured:true,revision:1,sandbox:'danger-full-access',approvalPolicy:'never',networkAccess:true,restartQueued:true}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/permissions').length,1);assert.equal(mode.value,'full');assert.equal(h.$('#permissions-confirm').checked,false);
    assert.match(h.$('#permissions-result').textContent,/下一轮/);
  } finally {h.close();}
});
test("permission drafts and revision conflicts survive refresh and language changes",async()=>{
  const h=await harness();
  try {
    const setup={permissions:{configured:true,revision:2,sandbox:'workspace-write',approvalPolicy:'on-request',networkAccess:false},model:{revision:0},network:{devices:[]}};
    h.routes.set('GET /api/settings',()=>response(setup));h.$('#btn-settings').click();await settle();
    const mode=h.$('#permissions-mode');assert.equal(mode.value,'workspace');mode.value='custom';mode.dispatchEvent(new h.w.Event('input',{bubbles:true}));mode.dispatchEvent(new h.w.Event('change'));
    h.$('#permissions-network').checked=true;h.$('#permissions-network').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    await h.t.setLanguage('en',true);assert.equal(mode.value,'custom');assert.equal(h.$('#permissions-network').checked,true);assert.equal(h.$('#section-permissions h4').textContent,'Permissions');
    setup.permissions={...setup.permissions,revision:3,sandbox:'read-only',approvalPolicy:'never'};
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});assert.equal(mode.value,'custom');
    h.routes.set('POST /api/settings/permissions',opts=>{assert.equal(JSON.parse(opts.body).revision,2);return response({error:'权限配置已更新，请重新读取后保存'},409);});
    h.$('#permissions-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.$('#btn-save-permissions').disabled,true);assert.equal(h.$('#btn-reload-permissions').hidden,false);assert.match(h.$('#permissions-result').textContent,/Reload/);
    await h.$('#btn-reload-permissions').onclick();assert.equal(mode.value,'read-only');assert.equal(h.$('#btn-reload-permissions').hidden,true);
    await h.t.setLanguage('zh-CN',true);assert.equal(h.$('#section-permissions h4').textContent,'权限');
  } finally {h.close();}
});
test("permission approvals display exact scope as text and only offer a turn grant",async()=>{
  const h=await harness();
  try {
    h.t.selectThread('a'); await settle();
    const details=JSON.stringify({permissions:{fileSystem:{write:['/tmp/<img onerror=bad>']},network:{enabled:true}}});
    h.streams.at(-1).emit('approval_request',{threadId:'a',id:314,approvalKey:approvalKey(314),kind:'permissions',allowSession:false,details,ttlSec:60});
    const card=h.$('.appr-card');assert.ok(card);assert.equal(card.querySelector('pre').textContent,details);assert.equal(card.querySelector('img'),null);
    assert.deepEqual([...card.querySelectorAll('.a-btn')].map(b=>b.textContent),['本轮允许','拒绝']);assert.equal(card.querySelector('details').open,true);
    await h.t.setLanguage('en',true);assert.equal(card.querySelector('.a-kind').textContent,'Additional permissions');assert.equal(card.querySelector('pre').textContent,details);
  } finally {h.close();}
});

function lanbridgeState() {
  return {available:true,configured:true,keySet:true,active:false,autostart:false,revision:"r1",phase:"idle",busy:false,pending:false,
    publicKey:"public-test",config:{port:"",addressMode:"none",siteId:42,tunnelAddress:"100.64.42.2",endpoint:"hub.example:51820"},runtime:{},
    ports:[{name:"eth0",label:"eth0",blocked:true,reason:"网口已有网络地址、外网路由或其他网桥用途"},{name:"eth1",label:"eth1",blocked:false}]};
}
async function openLanbridge(h, state) {
  h.routes.set('GET /api/settings',()=>response({lanbridge:state,network:{},permissions:{},recovery:{},platform:{},installer:{}}));
  h.routes.set('GET /api/settings/lanbridge',()=>response(state));
  h.$('#btn-settings').click();await settle();
  assert.equal(h.$('#lb-form'),null,'form must not parse at settings open');
  h.$('#tab-network').click();h.$('#section-lanbridge').open=true;
  h.$('#section-lanbridge').dispatchEvent(new h.w.Event('toggle'));await settle();
  assert.ok(h.$('#lb-form'));
}
test('LAN Bridge loads on expansion, preserves drafts and focus, translates and detects revision conflicts',async()=>{
  const h=await harness();const state=lanbridgeState();
  try {
    await openLanbridge(h,state);if(state.configured)h.$("#lb-edit").click();
    assert.equal(h.$('#lb-port option[value="eth0"]').disabled,true);
    const port=h.$('#lb-port');port.value='eth1';port.dispatchEvent(new h.w.Event('input',{bubbles:true}));
    const mode=h.$('#lb-mode');mode.value='static';mode.dispatchEvent(new h.w.Event('input',{bubbles:true}));
    const address=h.$('#lb-address');address.value='192.168.20.2/24';address.dispatchEvent(new h.w.Event('input',{bubbles:true}));address.focus();
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#lb-address'),address);assert.equal(address.value,'192.168.20.2/24');assert.equal(h.w.document.activeElement,address);
    await h.t.setLanguage('en',true);
    assert.equal(h.$('#lb-save').textContent,'Apply changes');assert.equal(address.value,'192.168.20.2/24');
    assert.equal(h.$('#lb-port option[value="eth0"]').textContent,'eth0 · In use');
    state.revision='r2';await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#lb-conflict').hidden,false);assert.equal(h.$('#lb-save').disabled,true);assert.equal(address.value,'192.168.20.2/24');
    await h.$('#lb-reload').onclick();assert.equal(address.value,'192.168.20.2/24','refresh must preserve edits');
    h.$('#lb-reset').click();assert.equal(h.$('#lb-conflict').hidden,true);assert.equal(h.$('#lb-port').value,'');
    await h.t.setLanguage('zh-CN',true);assert.equal(h.$('#lb-save').textContent,'应用更改');
  } finally {h.close();}
});
test('LAN Bridge preserves enabled intent when editing autostart during a disconnection',async()=>{
  const h=await harness(), state={...lanbridgeState(), enabled:true, active:false, autostart:true};
  try {
    await openLanbridge(h,state);h.$('#lb-edit').click();
    assert.equal(h.$('#lb-enabled').checked,true);
    assert.equal(h.$('#lb-save').disabled,true);
    const autostart=h.$('#lb-autostart');
    autostart.checked=false;autostart.dispatchEvent(new h.w.Event('input',{bubbles:true}));
    h.routes.set('POST /api/settings/lanbridge',opts=>{
      const body=JSON.parse(opts.body);
      assert.equal(body.enabled,true);assert.equal(body.autostart,false);
      return response(state);
    });
    await h.$('#lb-form').onsubmit({preventDefault(){}});
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,1);
  } finally {h.close();}
});
test('LAN Bridge uses the signed API, prevents duplicate submission and requires explicit keep',async()=>{
  const h=await harness(), state=lanbridgeState(), sent=deferred();
  try {
    await openLanbridge(h,state);if(state.configured)h.$("#lb-edit").click();
    h.routes.set('POST /api/settings/lanbridge',opts=>{
      assert.equal(opts.headers['X-GW-Setup'],'1');const body=JSON.parse(opts.body);assert.equal(body.action,'apply');assert.equal(body.revision,'r1');return sent.promise;
    });
    h.$('#lb-enabled').checked=true;h.$('#lb-enabled').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    h.$('#lb-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));h.$('#lb-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,1);
    assert.equal(h.$('#lb-save').disabled,true);assert.equal(h.$('#lb-file').disabled,true);
    Object.assign(state,{pending:true,canConfirm:true,actionId:'transaction1',remainingSec:119,active:true});sent.resolve(response(state));await settle();
    assert.equal(h.$('#lb-notice').hidden,false);assert.equal(h.$('#lb-confirm').disabled,false);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,1,'confirmation must never be automatic');
    h.routes.set('POST /api/settings/lanbridge',opts=>{assert.deepEqual(JSON.parse(opts.body),{action:'confirm',actionId:'transaction1'});Object.assign(state,{pending:false,canConfirm:false});return response(state);});
    h.$('#lb-confirm').click();await settle();assert.equal(h.$('#lb-notice').hidden,true);
    Object.assign(state,{pending:true,phase:'recovering',busy:false,canCancel:true,canConfirm:false});
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#lb-confirm').disabled,true);assert.equal(h.$('#lb-cancel').disabled,false,'failed recovery must offer retry');
    state.canCancel=false;await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});assert.equal(h.$('#lb-cancel').disabled,true);
  } finally {h.close();}
});
test('LAN Bridge validates file size before reading and preserves the file picker across language changes',async()=>{
  const h=await harness(),state=lanbridgeState();
  try {
    await openLanbridge(h,state);if(state.configured)h.$("#lb-edit").click();const input=h.$('#lb-file');let reads=0;
    h.$('#lb-source').value='file';h.$('#lb-source').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    const file={name:'signed.json',size:16385,text:async()=>{reads++;return '{}';}};
    Object.defineProperty(input,'files',{configurable:true,value:[file]});input.dispatchEvent(new h.w.Event('change'));
    assert.equal(h.$('#lb-save').disabled,false);await h.$('#lb-form').onsubmit({preventDefault(){}});
    assert.equal(reads,0);assert.match(h.$('#lb-result').textContent,/16 KB/);
    await h.t.setLanguage('en',true);assert.equal(input.files[0],file);assert.equal(h.$('#lb-file').closest('.file-field').querySelector('.file-picker-button').textContent,'Choose file');
    file.size=20;file.text=async()=>'{broken';await h.$('#lb-form').onsubmit({preventDefault(){}});assert.match(h.$('#lb-result').textContent,/valid JSON/);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,0);
  } finally {h.close();}
});

test('LAN Bridge first setup combines configuration retrieval and local choices in one submission',async()=>{
  const h=await harness(),state={...lanbridgeState(),configured:false,invalid:true};
  try {
    await openLanbridge(h,state);if(state.configured)h.$("#lb-edit").click();
    assert.equal(h.$('#lb-source-panel').open,true);assert.equal(h.$('#lb-source').value,'platform');
    assert.match(h.$('#lb-connection').textContent,/不完整或无效/);
    for(const [id,v] of [['port','eth1'],['enabled',true],['autostart',true]]) {
      const node=h.$('#lb-'+id);if(typeof v==='boolean')node.checked=v;else node.value=v;
      node.dispatchEvent(new h.w.Event('input',{bubbles:true}));
    }
    assert.equal(h.$('#lb-save').textContent,'获取配置并启用');
    h.routes.set('POST /api/settings/lanbridge',opts=>{
      assert.deepEqual(JSON.parse(opts.body),{action:'provision',revision:'r1',port:'eth1',addressMode:'none',address:'',enabled:true,autostart:true});
      Object.assign(state,{phase:'error',message:'设备公钥尚未在平台登记'});return response(state);
    });
    await h.$('#lb-form').onsubmit({preventDefault(){}});
    assert.equal(h.$('#lb-port').value,'eth1');assert.equal(h.$('#lb-enabled').checked,true);
    assert.match(h.$('#lb-result').textContent,/尚未在平台登记/);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,1);
    assert.equal(h.$('#lb-save').disabled,false,'registration failure leaves the same choices ready to retry');
  }finally{h.close();}
});

test('LAN Bridge background refresh preserves interactive controls; copying and unchanged forms are safe',async()=>{
  const h=await harness(),state={...lanbridgeState(),active:true,autostart:true,refreshing:true,runtime:{wireguard:true,vxlan:true,lastHandshake:Math.floor(Date.now()/1000)}};
  try {
    await openLanbridge(h,state);if(state.configured)h.$("#lb-edit").click();
    assert.equal(h.$('#lb-save').disabled,true,'unchanged configuration must not restart the tunnel');
    assert.equal(h.$('#lb-enabled').disabled,false);assert.equal(h.$('#lb-port').disabled,false);
    assert.match(h.$('#lb-status').textContent,/隧道已连接/);
    h.$('#lb-source').value='platform';h.$('#lb-source').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    let copied='';h.w.document.execCommand=command=>{assert.equal(command,'copy');copied=h.$('#lb-public').value;return true;};
    await h.$('#lb-copy').onclick();assert.equal(copied,'public-test');
    const publicInput=h.$('#lb-public');await h.$('#lb-reload').onclick();
    assert.equal(h.$('#lb-public'),publicInput);assert.equal(publicInput.selectionEnd,publicInput.value.length);
    assert.equal(h.$('#lb-source').value,'platform');
    state.runtime.lastHandshake=1;await h.$('#lb-reload').onclick();assert.match(h.$('#lb-status').textContent,/近期未收到握手/);
  }finally{h.close();}
});

test('LAN Bridge polling uses its small endpoint and resumes when the settings tab is revisited',async()=>{
  const h=await harness(),state=lanbridgeState();
  try {
    await openLanbridge(h,state);if(state.configured)h.$("#lb-edit").click();
    const oldTimeout=h.w.setTimeout.bind(h.w);let poll;
    h.w.setTimeout=(fn,ms)=>{if(ms===5000)poll=fn;return oldTimeout(fn,ms);};
    await h.$('#lb-reload').onclick();assert.ok(poll);
    const fullReads=h.calls.filter(c=>c.key==='GET /api/settings').length;
    h.t.setPanel('codex');h.w.clearTimeout(h.t.store.setupTimer);await poll();
    assert.equal(h.t.store.setupTimer,null,'polling stops once another panel is visible');
    const reads=h.calls.filter(c=>c.key==='GET /api/settings/lanbridge').length;
    h.$('#tab-network').click();await settle();
    assert.equal(h.calls.filter(c=>c.key==='GET /api/settings/lanbridge').length,reads+1);
    assert.equal(h.calls.filter(c=>c.key==='GET /api/settings').length,fullReads);
    assert.ok(h.t.store.setupTimer,'returning to the open network section resumes polling');
  }finally{h.close();}
});

test('LAN Bridge locks signed-file reading before awaiting and submits one package',async()=>{
  const h=await harness(),state=lanbridgeState(),read=deferred();let reads=0;
  try {
    await openLanbridge(h,state);if(state.configured)h.$("#lb-edit").click();h.$('#lb-source').value='file';h.$('#lb-source').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    Object.defineProperty(h.$('#lb-file'),'files',{value:[{name:'signed.json',size:20,text:()=>{reads++;return read.promise;}}]});
    h.$('#lb-file').dispatchEvent(new h.w.Event('change'));
    h.routes.set('POST /api/settings/lanbridge',opts=>{assert.equal(JSON.parse(opts.body).action,'import');return response(state);});
    const first=h.$('#lb-form').onsubmit({preventDefault(){}});await h.$('#lb-form').onsubmit({preventDefault(){}});
    assert.equal(reads,1);assert.equal(h.$('#lb-file').disabled,true);
    read.resolve('{"signed":"fixture"}');await first;
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,1);
  }finally{h.close();}
});

test('field interconnection starts read-only; cancelling edits sends nothing and restores focus',async()=>{
  const h=await harness(),s=lanbridgeState();
  try {
    await openLanbridge(h,s);assert.equal(h.$('#lb-form').hidden,true);
    assert.equal(h.$('#lb-technical').open,false);assert.equal(h.$('#lb-recovery').open,false);
    h.$('#lb-edit').click();assert.equal(h.$('#lb-form').hidden,false);assert.equal(h.$('#lb-save').disabled,true);
    h.$('#lb-port').value='eth1';h.$('#lb-port').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    assert.match(h.$('#lb-changes').textContent,/eth1/);assert.equal(h.$('#lb-save').disabled,false);
    h.$('#lb-edit-cancel').click();assert.equal(h.$('#lb-form').hidden,true);assert.equal(h.w.document.activeElement,h.$('#lb-edit'));
    h.$('#lb-edit').click();assert.equal(h.$('#lb-port').value,'');assert.equal(h.$('#lb-save').disabled,true);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,0);
  }finally{h.close();}
});

test('field status distinguishes hub responses, local probes, cable evidence and stale results',async()=>{
  const h=await harness(),s={...lanbridgeState(),active:true,runtime:{wireguard:true,vxlan:true,bridge:true,lastHandshake:Date.now()/1000},probe:{kind:'hub',checkedAt:10,target:'100.64.0.1',result:'reachable',revision:'r1'}};
  try {
    await openLanbridge(h,s);assert.match(h.$('#lb-status').textContent,/隧道已连接/);assert.match(h.$('#lb-port-status').textContent,/未接入/);
    assert.equal(h.$('#lb-device-status').textContent,'尚未检测');assert.match(h.$('#lb-hub-result').textContent,/100.64.0.1/);
    s.config.port='eth1';s.ports[1].attached=true;s.ports[1].carrier=-1;
    await h.$('#lb-reload').onclick();assert.match(h.$('#lb-port-status').textContent,/状态未知/);
    s.ports[1].carrier=0;await h.$('#lb-reload').onclick();assert.match(h.$('#lb-next').textContent,/网线/);
    s.ports[1].carrier=1;s.probe={kind:'lan',checkedAt:20,target:'192.168.20.10',result:'reachable',revision:'r1'};
    await h.$('#lb-reload').onclick();assert.match(h.$('#lb-device-status').textContent,/192.168.20.10.*收到回应/);assert.match(h.$('#lb-device-time').textContent,/检测时间/);
    s.revision='r2';await h.$('#lb-reload').onclick();assert.match(h.$('#lb-device-status').textContent,/重新检测/);
  }finally{h.close();}
});

test('field check requires its own target and explains missing local address without probing the hub',async()=>{
  const h=await harness(),s={...lanbridgeState(),active:true,runtime:{wireguard:true,vxlan:true,bridge:true}};
  try {
    s.config.port='eth1';await openLanbridge(h,s);h.$('#lb-show-check').click();
    assert.equal(h.$('#lb-check').disabled,true);assert.match(h.$('#lb-check-note').textContent,/远端检测/);
    s.config.addressMode='static';s.config.address='192.168.20.2/24';await h.$('#lb-reload').onclick();assert.equal(h.$('#lb-check').disabled,false);
    await h.$('#lb-check-panel').onsubmit({preventDefault(){}});assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,0);
    h.routes.set('POST /api/settings/lanbridge',opts=>{assert.deepEqual(JSON.parse(opts.body),{action:'check',target:'192.168.20.10'});return response(s);});
    h.$('#lb-target').value='192.168.20.10';await h.$('#lb-check-panel').onsubmit({preventDefault(){}});
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,1);
  }finally{h.close();}
});

test('pending changes are reconstructed from the server and never confirm automatically',async()=>{
  const h=await harness(),s={...lanbridgeState(),pending:true,canConfirm:true,canCancel:true,remainingSec:90,active:true,actionId:'pending-one',previous:{configured:true,siteId:42,port:'',addressMode:'none',address:'',active:false,autostart:false}};
  try {
    s.config.port='eth1';await openLanbridge(h,s);
    assert.equal(h.$('#lb-form').hidden,true);assert.equal(h.$('#lb-notice').hidden,false);
    assert.match(h.$('#lb-pending-changes').textContent,/eth1/);assert.match(h.$('#lb-pending-changes').textContent,/停用 → 启用/);
    assert.equal(h.w.document.activeElement,h.$('#lb-confirm'));
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,0);
  }finally{h.close();}
});

test('field rollback failures display the server reason and keep recovery retry available',async()=>{
  const h=await harness(), s={...lanbridgeState(),pending:true,phase:'recovering',canConfirm:false,canCancel:true,actionId:'rollback-one',
    message:'LAN Bridge 配置被其他程序修改，已保留回退记录，请本地检查'};
  try {
    await openLanbridge(h,s);
    assert.equal(h.$('#lb-countdown').textContent,'恢复原配置失败');
    assert.equal(h.$('#lb-result').hidden,false);
    assert.match(h.$('#lb-result').textContent,/配置被其他程序修改/);
    assert.equal(h.$('#lb-confirm').disabled,true);
    assert.equal(h.$('#lb-cancel').disabled,false);
    h.routes.set('POST /api/settings/lanbridge',opts=>{
      assert.deepEqual(JSON.parse(opts.body),{action:'cancel',actionId:'rollback-one'});
      Object.assign(s,{busy:true,message:'正在恢复 LAN Bridge 原配置'});
      return response(s);
    });
    await h.$('#lb-cancel').onclick();
    assert.equal(h.$('#lb-countdown').textContent,'正在处理或恢复，请等待结果');
    assert.equal(h.$('#lb-cancel').disabled,true);
  }finally{h.close();}
});
test('connection recovery reviews impact and keeps the reviewed revision on submission',async()=>{
  const h=await harness(),s={...lanbridgeState(),active:true,canRestore:true};
  try {
    await openLanbridge(h,s);h.$('#lb-reconnect').click();assert.equal(h.$('#lb-recovery-confirm').hidden,false);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/lanbridge').length,0);
    h.$('#lb-recovery-cancel').click();assert.equal(h.$('#lb-recovery-confirm').hidden,true);
    h.$('#lb-restore').click();s.revision='r2';await h.$('#lb-reload').onclick();
    h.routes.set('POST /api/settings/lanbridge',opts=>{assert.deepEqual(JSON.parse(opts.body),{action:'restore',revision:'r1'});return response({error:'配置已变化'},409);});
    await h.$('#lb-recovery-apply').onclick();assert.match(h.$('#lb-result').textContent,/配置已变化/);
  }finally{h.close();}
});

test('generated files merge delayed history and SSE without duplicates or cross-thread cards', async () => {
  const h=await harness(), pending=deferred(),file={id:'a'.repeat(32),name:'结果 <test>.tar.gz',size:7000};
  try {
    h.routes.set('GET /api/threads/a/files',()=>pending.promise);
    h.t.selectThread('a');await settle();
    h.emit('file_ready',{...file,threadId:'a'});
    const button=h.$('.generated-files .message-file');assert.ok(button);
    h.emit('file_ready',{...file,threadId:'a'});
    pending.resolve(response({threadId:'a',files:[file]}));await settle();
    assert.equal(h.$('.generated-files .message-file'),button);
    assert.equal(h.$('.generated-files').querySelectorAll('button').length,1);
    assert.equal(button.querySelector('test'),null);assert.ok(button.textContent.includes(file.name));
    h.t.selectThread('b');await settle();
    h.emit('file_ready',{threadId:'a',id:'b'.repeat(32),name:'next.bin',size:2});
    assert.equal(h.$('.generated-files').hidden,true);
    h.t.selectThread('a');await settle();
    assert.equal(h.$('.generated-files').querySelectorAll('button').length,2);
    await h.t.loadHistory(h.t.getView('a'));
    assert.equal(h.$('.generated-files .message-file'),button,'history replacement preserves download controls');
    h.t.selectThread('b');await settle();await h.t.setLanguage('en');h.t.selectThread('a');await settle();
    assert.equal(h.$('.generated-title').textContent,'Generated files');
    assert.equal(h.$('.generated-files .message-file'),button);
    let filename,revoked=0;
    h.w.HTMLAnchorElement.prototype.click=function(){filename=this.download;};
    h.w.URL.revokeObjectURL=()=>revoked++;
    h.routes.set('GET /api/uploads/'+file.id+'/content',()=>({ok:true,status:200,blob:async()=>new h.w.Blob(['result'])}));
    await button.onclick();assert.equal(filename,file.name);assert.equal(button.disabled,false);
    assert.equal(h.calls.filter(c=>c.key.endsWith('/files')).length,2,'cached view navigation does not poll');
  }finally{h.close();}
});
test('file catalogs recover after SSE reconnect and errors; stale logout responses cannot publish', async () => {
  const h=await harness(),file={id:'c'.repeat(32),name:'file.bin',size:1};
  try {
    h.routes.set('GET /api/threads/a/files',()=>response({error:'offline'},503));
    h.t.selectThread('a');await settle();assert.ok(h.$('.files-error button'));
    h.routes.set('GET /api/threads/a/files',()=>response({threadId:'a',files:[file]}));
    await h.$('.files-error button').onclick();assert.equal(h.$('.files-error'),null);
    h.routes.set('GET /api/threads/a/files',()=>response({threadId:'a',files:[file,{...file,id:'d'.repeat(32)}]}));
    h.emit('hello',{});await settle();assert.equal(h.$('.generated-files').querySelectorAll('.message-file').length,2);
    for (const invalid of [{...file,id:'../../etc/shadow'},{...file,id:'e'.repeat(32),size:12*1024*1024}])h.emit('file_ready',{...invalid,threadId:'a'});
    assert.equal(h.$('.generated-files').querySelectorAll('.message-file').length,2);
    const pending=deferred();h.routes.set('GET /api/threads/b/files',()=>pending.promise);
    h.t.selectThread('b');await settle();h.$('#btn-clear-token').click();await settle();
    pending.resolve(response({threadId:'b',files:[file]}));await settle();
    assert.equal(h.$('#thread-content').childElementCount,0);
  }finally{h.close();}
});

test("viewing an installed plugin task never restarts it or sends a model message",async()=>{
  const h=await harness({state:'dead'});
  try {
    const data=pluginData([packageFixture('meter')]);
    data.tasks=[{id:'done',goal:'Read meter',phase:'installed',plugin:'meter',threadId:'a'}];
    await openPluginFixture(h,data);
    h.t.selectThread('a');
    await settle();
    assert.equal(h.t.store.curThreadId,'a');assert.equal(h.$('#plugins-page').hidden,true);
    assert.equal(h.calls.filter(c=>c.key.startsWith('POST ')).length,0);
  }finally{h.close();}
});
test("channel readings show units and quality without treating arbitrary 1999.9 as a fault",async()=>{
  const h=await harness();
  try {
    const data=pluginData([packageFixture('tp1608-modbus')]);
    data.instances=[{id:'i',plugin:'tp1608-modbus',name:'Card',enabled:true}];
    data.runtime=[{id:'i',phase:'running',data:{channels:[26.5,1999.9,null,{name:'<img src=x>',value:12,unit:'mA',status:'valid'}]}}];
    await openPluginFixture(h,data);h.$('.pl-row').click();
    const disclosure=h.$('.pl-data');disclosure.open=true;disclosure.dispatchEvent(new h.w.Event('toggle'));
    assert.equal(h.$('.pl-channel-table tbody').children.length,4);
    assert.match(h.$('.pl-channel-table').textContent,/通道 1.*26.5.*未提供/);
    assert.match(h.$('.pl-channel-table').textContent,/疑似无输入或超量程/);
    assert.match(h.$('.pl-channel-table').textContent,/无有效数值/);assert.equal(h.$('.pl-channel-table img'),null);
    const raw=h.$('.pl-raw');raw.open=true;raw.dispatchEvent(new h.w.Event('toggle'));assert.match(h.$('.pl-output').textContent,/1999.9/);
    await h.t.setLanguage('en',true);assert.match(h.$('.pl-channel-table').textContent,/Channel 1/);
    h.$('.pl-crumbs button').click();data.plugins=[packageFixture('meter')];data.instances[0].plugin='meter';
    await openPluginFixture(h,data);h.$('.pl-row').click();h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));
    assert.doesNotMatch(h.$('.pl-channel-table').textContent,/Suspected/);
  }finally{h.close();}
});
test("model connection test uses saved revision, blocks duplicate requests and preserves unsaved input",async()=>{
  const h=await harness();
  try {
    const data={model:{configured:true,model:'local',baseUrl:'https://example.test/v1',keySet:true,revision:7},network:{},codex:{}};
    h.routes.set('GET /api/settings',()=>response(data));
    h.$('#btn-settings').click();await settle();
    const hold=deferred();h.routes.set('POST /api/settings/model/test',opts=>{assert.deepEqual(JSON.parse(opts.body),{revision:7});return hold.promise;});
    h.$('#btn-test-model').click();h.$('#btn-test-model').click();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/settings/model/test').length,1);
    data.modelTest={status:'ok',revision:7,checkedAt:1700000000,elapsedMs:230,message:'模型连接测试成功'};
    hold.resolve(response(data.modelTest));await settle();
    assert.match(h.$('#model-test-result').textContent,/模型连接测试成功/);
    h.$('#model-name').value='unsaved';h.$('#model-name').dispatchEvent(new h.w.Event('input',{bubbles:true}));
    assert.equal(h.$('#btn-test-model').disabled,true);assert.equal(h.$('#model-name').value,'unsaved');
    assert.match(h.$('#model-test-result').textContent,/请先保存/);
  }finally{h.close();}
});

test("model overview requires the applied revision and a real conversation before showing normal", async () => {
  const h=await harness({state:"ready"});
  try {
    const setup=modelSaveSettings({revision:8});
    setup.recovery={proxy:{revision:2}};
    setup.modelTest={status:"ok",revision:8,proxyRevision:2,checkedAt:1700000000};
    setup.codex={modelCall:"ok",appliedRevision:7,appliedProxyRevision:1,restartPending:true};
    await openModelSaveSettings(h,setup);
    h.t.store.deviceStatus={sampledAt:Date.now()/1000,net:{wan:{internetOnline:true,managed:true}}};
    h.t.syncSettings();
    assert.equal(h.$("#overview-model").dataset.state,"unknown");
    assert.match(h.$("#setup-summary").textContent,/新配置尚未应用/);
    h.t.store.setup.codex={modelCall:"unknown",appliedRevision:8,appliedProxyRevision:2};
    h.t.syncSettings();
    assert.equal(h.$("#overview-model").dataset.state,"unknown");
    assert.match(h.$("#ready-call").textContent,/基础流式连接测试通过/);
    h.t.store.setup.codex.modelCall="ok";
    h.t.store.setup.codex.modelMessage="最近一次模型调用成功";
    h.t.syncSettings();
    assert.equal(h.$("#overview-model").dataset.state,"ok");
    assert.match(h.$("#ready-call").textContent,/模型调用成功/);
  } finally {h.close();}
});

test("Markdown preserves nested semantics, soft breaks, escaped pipes and safe mixed inline formatting", async () => {
  const h = await harness();
  try {
    const node = h.w.document.createElement("div");
    node.innerHTML = h.t.md('1. **`wg0`：加密通道**\n   - 用途\n   - 状态\n\n     补充说明\n2. 网桥\n\n同一段\n自动折行\n\n> 第一行\n> 第二行\n\n| 名称 | 值 |\n| --- | --- |\n| a\\|b | **`x`** |');
    assert.equal(node.querySelectorAll("ol > li > ul > li").length, 2);
    assert.match(node.querySelector("ol ul li:last-child").textContent, /补充说明/);
    assert.equal(node.querySelector("strong code").textContent, "wg0");
    assert.equal(node.querySelectorAll("blockquote").length, 1);
    assert.equal(node.querySelectorAll("br").length, 0);
    assert.equal(node.querySelector("td").textContent, "a|b");
    assert.equal(node.querySelector("td strong code").textContent, "x");
    node.innerHTML = h.t.md('![remote](https://example.com/image.png)\n[x](data:text/html,bad)\n[x](//example.com)\n[x](javascript&#58;alert(1))');
    assert.equal(node.querySelector("img,script"), null);
    assert.equal(node.querySelectorAll("a").length, 1);
    assert.equal(node.querySelector("a").getAttribute("href"), "https://example.com/image.png");
  } finally { h.close(); }
});

test("narrow chat table hints follow horizontal overflow and viewport changes", async () => {
  const h = await harness({mobile:true});
  try {
    h.routes.set("GET /api/threads/a/items", () => response({items:[
      {type:"agent_message", text:"| 设备 | 状态 | 建议 |\n| --- | --- | --- |\n| A | 在线 | 观察 |"},
    ]}));
    h.t.selectThread("a"); await settle();
    const frame = h.$(".table-frame"), wrap = frame.querySelector(".table-wrap");
    let width = 280;
    Object.defineProperties(wrap, {clientWidth:{get:() => width},scrollWidth:{value:420}});
    const onResize = size => h.resize([{target:h.$("#conv"),borderBoxSize:[{inlineSize:size}]}]);
    onResize(320);
    assert.equal(frame.dataset.tableScroll, "start");
    const onScroll = left => { wrap.scrollLeft = left; wrap.dispatchEvent(new h.w.Event("scroll")); };
    onScroll(60); assert.equal(frame.dataset.tableScroll, "middle");
    onScroll(140); assert.equal(frame.dataset.tableScroll, "end");
    width = 460; onResize(500);
    assert.equal(frame.dataset.tableScroll, undefined);
    await h.t.setLanguage("en");
    assert.equal(frame.querySelector(".table-hint").textContent, "Swipe to see more columns");
    assert.equal(wrap.querySelector("th").getAttribute("scope"), "col");
  } finally { h.close(); }
});

test("live Markdown appears before completion and keeps stable blocks, code scroll and focus", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle(); h.t.store.outgoingThreadId = "a";
    h.emit("turn_started", {threadId:"a",turnId:"stream"});
    const first = '**结论**\n\n1. 父项\n   - 子项\n\n```sh\nprintf long';
    h.emit("text_delta", {threadId:"a",itemId:"answer",delta:first});
    await new Promise(resolve => h.w.setTimeout(resolve, 90));
    const body = h.t.store.turn.body;
    assert.equal(body.querySelector("strong").textContent, "结论");
    assert.equal(body.querySelector("ol ul li").textContent, "子项");
    const lead = body.querySelector("p"), pre = body.querySelector("pre"), button = body.querySelector(".copy-code");
    pre.scrollLeft = 50; button.focus(); h.t.store.follow = false;
    h.emit("text_delta", {threadId:"a",itemId:"answer",delta:' line\n```\n\n完成。'});
    await new Promise(resolve => h.w.setTimeout(resolve, 90));
    assert.equal(body.querySelector("p"), lead);
    assert.equal(body.querySelector("pre"), pre); assert.equal(pre.scrollLeft, 50);
    assert.equal(h.w.document.activeElement, button); assert.equal(h.t.store.follow, false);
    h.emit("turn_completed", {threadId:"a",status:"interrupted"});
    assert.equal(body.querySelector("pre"), pre);
    assert.match(body.textContent, /完成。/);
    assert.equal(body.querySelectorAll(".message-actions").length, 1);
  } finally { h.close(); }
});

test("phase-aware history shows one final answer and preserves progress in one disclosure", async () => {
  const h = await harness();
  try {
    const parent = h.w.document.createElement("div");
    h.t.historyRow({items:[
      {type:"user_message",text:"question"},
      {type:"reasoning",text:"reason"},
      {type:"agent_message",phase:"commentary",text:"checking"},
      {type:"command_execution",command:"check",output:"facts"},
      {type:"agent_message",phase:"final_answer",text:"**result**"},
    ]}, parent);
    assert.equal(parent.querySelectorAll(".activity-group").length, 1);
    assert.match(parent.querySelector(".activity-list").textContent, /checking/);
    assert.equal(parent.querySelector(".msg-assist > .bubble strong").textContent, "result");
    assert.equal(parent.querySelectorAll(".msg-assist .message-actions").length, 1);
    assert.equal(parent.querySelector(".activity-group").open, false);
  } finally { h.close(); }
});

test("legacy progress merges across history pages without collapsing separate answers or user turns", async () => {
  const h = await harness();
  try {
    h.routes.set("GET /api/threads/a/items", () => response({items:[
      {type:"command_execution",command:"last command"}, {type:"agent_message",text:"final"},
    ],nextCursor:"older"}));
    h.routes.set("GET /api/threads/a/items?cursor=older", () => response({items:[
      {type:"user_message",text:"question"}, {type:"reasoning",text:"reason"},
      {type:"agent_message",text:"checking"}, {type:"command_execution",command:"first command"},
    ]}));
    h.t.selectThread("a"); await settle();
    const finalNode = h.$(".msg-assist > .bubble");
    await h.t.loadHistory(h.t.store.views.get("a"), true);
    assert.equal(h.$("#conv").querySelectorAll(".activity-group").length, 1);
    assert.equal(h.$(".msg-assist > .bubble"), finalNode);
    assert.match(h.$(".activity-list").textContent, /reason.*checking.*first command.*last command/s);
    assert.equal(h.$("#conv").querySelectorAll(".msg-assist > .message-actions").length, 1);
    const parent = h.w.document.createElement("div");
    h.t.historyRow({items:[{type:"agent_message",text:"part one"},{type:"agent_message",text:"part two"}]}, parent);
    assert.equal(parent.querySelectorAll(".msg-assist > .bubble").length, 2);
    assert.equal(parent.querySelector(".activity-group"), null);
  } finally { h.close(); }
});

test("live progress classification matches history and never hides an approval", async () => {
  const h = await harness();
  try {
    h.t.selectThread("a"); await settle(); h.t.store.outgoingThreadId = "a";
    h.emit("turn_started", {threadId:"a",turnId:"phase"});
    h.emit("item_completed", {threadId:"a",item:{id:"c",type:"agentMessage",phase:"commentary",text:"checking"}});
    h.emit("approval_request", {threadId:"a",id:501,approvalKey:approvalKey(501),kind:"fixture",ttlSec:60});
    const body = h.t.store.turn.body, group = body.querySelector(".activity-group"); group.open = true;
    h.emit("item_started", {threadId:"a",itemId:"r",type:"reasoning"});
    h.emit("item_completed", {threadId:"a",item:{id:"f",type:"agentMessage",phase:"final_answer",text:"result"}});
    assert.equal(body.querySelectorAll(".activity-group").length, 1); assert.equal(group.open, true);
    assert.equal(body.querySelector(".appr-card").closest(".activity-group"), null);
    h.emit("turn_completed", {threadId:"a",status:"completed"});
    assert.equal(body.querySelectorAll(".message-actions").length, 1);
    let copied; Object.defineProperty(h.w.navigator,"clipboard",{value:{writeText:async value=>{copied=value;}}});
    body.querySelector(".copy-message").click(); await settle(); assert.equal(copied, "result");
  } finally { h.close(); }
});

test("built-in creation defaults to conversation and preserves one draft while changing protocol",async()=>{
  const h=await harness();
  try {
    const data=pluginData();data.protocols=[{id:'modbus-rtu',configSchema:{type:'object',properties:{}}},{id:'modbus-tcp',configSchema:{type:'object',properties:{}}}];
    await openPluginFixture(h,data);pluginCreate(h);
    assert.equal(h.$('[data-protocol]').value,'auto');assert.ok(h.$('.pl-composer'));assert.equal(h.$('.pl-native'),null);
    assert.equal(h.w.document.querySelectorAll('.pl-point').length,0);assert.ok(!h.$('.pl-editor').textContent.includes('插件 ID'));
    const goal=h.$('.pl-composer textarea');goal.value='Read the uploaded meter map';goal.dispatchEvent(new h.w.Event('input'));
    const protocol=h.$('[data-protocol]');protocol.value='modbus-tcp';protocol.dispatchEvent(new h.w.Event('change'));
    assert.equal(h.$('.pl-composer textarea'),goal);assert.equal(goal.value,'Read the uploaded meter map');
    const hold=deferred();let saved;
    h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return hold.promise;});
    h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(saved.action,'task.create');assert.equal(saved.protocol,'modbus-tcp');assert.equal(protocol.disabled,true);
    hold.resolve(response({id:'native',goal:goal.value,protocol:saved.protocol,phase:'draft'}));await settle();
    assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,1);
  }finally{h.close();}
});

test("native creation binds the selected protocol task before starting its goal conversation",async()=>{
  const h=await harness();
  try{
    const data=pluginData();data.protocols=[{id:'modbus-rtu',configSchema:{type:'object',properties:{}}}];
    const task={id:'native-conversation',goal:'Read two documented inputs',phase:'draft',protocol:'modbus-rtu'};
    h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='task.create'){assert.equal(body.protocol,'modbus-rtu');data.tasks=[task];return response(task);}assert.equal(body.action,'task.update');assert.equal(body.id,task.id);return response({...task,...body});});
    await openPluginFixture(h,data);pluginCreate(h);h.$('[data-protocol]').value='modbus-rtu';h.$('[data-protocol]').dispatchEvent(new h.w.Event('change'));h.$('.pl-composer textarea').value=task.goal;h.$('.pl-composer textarea').dispatchEvent(new h.w.Event('input'));
    h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    const creation=h.calls.findIndex(c=>c.key==='POST /api/threads');assert.ok(creation>=0);
    assert.equal(JSON.parse(h.calls[creation].opts.body).pluginTaskId,task.id);
    const binding=h.calls.findIndex((c,i)=>i>creation&&c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).threadId);
    const turn=h.calls.findIndex((c,i)=>i>creation&&/POST \/api\/threads\/[^/]+\/turns$/.test(c.key));
    assert.ok(binding>creation&&turn>binding);assert.equal(JSON.parse(h.calls[turn].opts.body).text,task.goal);
    assert.equal(h.$('#plugins-page').hidden,true);
  }finally{h.close();}
});

test("a server-bound plugin conversation sends its first goal without a second bind or a catalog record",async()=>{
  const h=await harness(),goal='Read the documented channels';
  try{
    const staged={id:'server-bound',goal,phase:'draft',conversationOnly:true};
    const bound={...staged,phase:'working',threadId:'bound-here'};
    h.routes.set('POST /api/plugins',opts=>{
      const req=JSON.parse(opts.body);
      if(req.action==='task.get')return response(bound);
      assert.equal(req.action,'task.create');return response(staged);
    });
    h.routes.set('POST /api/threads',()=>response({thread:{id:bound.threadId},boundPluginTask:bound}));
    await openPluginFixture(h,pluginData());pluginCreate(h);
    const input=h.$('.pl-composer textarea');input.value=goal;input.dispatchEvent(new h.w.Event('input'));
    h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(h.t.store.curThreadId,bound.threadId);
    const turns=h.calls.filter(c=>c.key==='POST /api/threads/bound-here/turns');
    assert.equal(turns.length,1);assert.equal(JSON.parse(turns[0].opts.body).text,goal);
    assert.equal(h.calls.some(c=>c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).action==='task.update'),false);
  }finally{h.close();}
});
test("plugin conversation opening failure preserves the form and retries without repeating its initial goal",async()=>{
 const h=await harness();try{
  const data=pluginData(),task={id:'recover-thread-start',goal:'Read eight documented channels',phase:'draft',protocol:'modbus-rtu'};
  let starts=0;
  h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='task.create'){data.tasks=[task];return response(task);}assert.ok(['task.get','task.update'].includes(body.action));return response({...task,...body});});
  h.routes.set('POST /api/threads',()=>++starts===1?response({error:'codex 请求参数超过长度限制'},413):response({thread:{id:'recovered-plugin-thread'}}));
  await openPluginFixture(h,data);pluginCreate(h);
  const goal=h.$('.pl-composer textarea');goal.value=task.goal;goal.dispatchEvent(new h.w.Event('input'));
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.match(h.$('.pl-create-status').textContent,/打开对话失败/);
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(starts,2);
  assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).action==='task.create').length,1);
  const turns=h.calls.filter(c=>c.key==='POST /api/threads/recovered-plugin-thread/turns');
  assert.equal(turns.length,1);assert.equal(JSON.parse(turns[0].opts.body).text,task.goal);
  assert.equal(h.$('#plugins-page').hidden,true);
 }finally{h.close();}
});

const creationProtocols=()=>['modbus-rtu','dlt645-2007','modbus-tcp','melsec-mc','siemens-s7','opcua-client','mqtt-client','mqtt-broker','modbus-tcp-server','modbus-rtu-slave','opcua-server'].map(id=>({id,name:id,configSchema:{type:'object',properties:{}}}));
async function submitReturnFixture(h,fixture) {
 const task={id:fixture.task.id,goal:fixture.task.goal,protocol:fixture.task.protocol,phase:'draft'};
 fixture.data.tasks=[];
 h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);
  if(body.action==='task.create'){fixture.data.tasks=[task];return response(task);}
  if(body.action==='task.update'){Object.assign(task,body);return response(task);}
  assert.equal(body.action,'task.get');return response(fixture.data.tasks.find(t=>t.id===body.id));
 });
 h.routes.set('POST /api/threads',()=>response({thread:{id:'created-plugin-thread'}}));
 await openPluginFixture(h,fixture.data);pluginCreate(h);
 const goal=h.$('.pl-composer textarea');goal.value=task.goal;goal.dispatchEvent(new h.w.Event('input'));
 const nonce=JSON.parse(h.w.sessionStorage.getItem('gw-plugin-create-v1')).nonce;
 h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
 return {task,nonce};
}
test('plugin creation opens its conversation and the Plugins entry always opens the installed list',async()=>{
 const h=await harness(),f=confirmationFixture();try{
  const {task,nonce}=await submitReturnFixture(h,f);
  assert.equal(h.t.store.curThreadId,task.threadId);
  assert.equal(h.$('#plugins-page').hidden,true);
  assert.match(h.$('.plugin-task-view').textContent,/创建进度/);
  f.task.threadId=task.threadId;f.data.tasks=[f.task];h.emit('turn_completed',{threadId:task.threadId});await settle();
  assert.equal(h.$('.plugin-task-view .pl-status').textContent,'待确认');
  h.$('#btn-plugins').click();await settle();
  assert.equal(h.$('#pl-catalog-label').textContent,'已安装');
  assert.equal(h.$('.pl-task-goal'),null);
  h.t.selectThread(task.threadId);await settle();
  assert.equal(h.$('#plugins-page').hidden,true);
  assert.equal(h.$('.plugin-task-view .pl-primary').textContent,'确认并开始采集');
  assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,1);
  assert.equal(h.calls.filter(c=>c.key.endsWith('/turns')).length,1);
  h.$('#btn-plugins').click();await settle();pluginCreate(h);
  const goal=h.$('.pl-composer textarea');assert.equal(goal.value,'');goal.value='A different device';goal.dispatchEvent(new h.w.Event('input'));
  assert.notEqual(JSON.parse(h.w.sessionStorage.getItem('gw-plugin-create-v1')).nonce,nonce);
  assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).action==='task.create').length,1);
 }finally{h.close();}
});
test('saved plugin creation shows device status in chat and its installed package in Plugins on mobile',async()=>{
 const h=await harness({mobile:true}),f=confirmationFixture();try{
  const {task}=await submitReturnFixture(h,f);f.task.threadId=task.threadId;f.saved(false);f.data.tasks=[f.task];
  h.emit('turn_completed',{threadId:task.threadId});await settle();
  assert.equal(h.$('.plugin-task-view .pl-status').textContent,'已保存未启动');
  assert.equal(h.$('.plugin-task-view .pl-primary').textContent,'启动采集');
  h.$('#btn-plugins').click();await settle();
  assert.equal(h.$('.pl-row-title').textContent,f.definition.name);
  assert.equal(h.$('.pl-task-goal'),null);
  assert.equal(f.data.instances.length,1);
  assert.equal(h.calls.some(c=>c.key==='POST /api/plugins'&&['native.save','task.activate','instance.save'].includes(JSON.parse(c.opts.body).action)),false);
 }finally{h.close();}
});
test('offline plugin input survives navigation as a local draft',async()=>{
 const h=await harness({state:'dead'});try{
  await openPluginFixture(h,pluginData());await submitPluginGoal(h,'Change my existing meter');
  h.t.selectThread(null);h.$('#btn-plugins').click();await settle();pluginCreate(h);
  assert.equal(h.$('.pl-composer textarea').value,'Change my existing meter');
  assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
 }finally{h.close();}
});
test("creation groups all protocols, identifies unknown protocols and keeps protocol hints without example buttons",async()=>{
 const h=await harness();try{
  const data=pluginData();data.protocols=creationProtocols();await openPluginFixture(h,data);pluginCreate(h);
  const protocol=h.$('[data-protocol]'),goal=h.$('.pl-composer textarea');assert.equal(protocol.value,'auto');
  assert.deepEqual([...protocol.querySelectorAll('optgroup')].map(g=>g.label),['采集设备','消息接入','提供数据服务','自定义开发']);
  assert.equal(protocol.options.length,13);assert.equal(new Set([...protocol.options].map(o=>o.value)).size,13);
  assert.match(goal.placeholder,/识别协议/);assert.equal(h.$('.pl-create-examples'),null);
  for(const [id,expected] of [['mqtt-client',/主题|消息/],['opcua-client',/NodeId/],['melsec-mc',/软元件/],['siemens-s7',/绝对地址/],['custom',/私有协议/]]){
   protocol.value=id;protocol.dispatchEvent(new h.w.Event('change'));assert.match(goal.placeholder,expected);assert.equal(h.$('.pl-create-examples'),null);
  }
  protocol.value='mqtt-client';protocol.dispatchEvent(new h.w.Event('change'));goal.value='Subscribe to temperature messages';goal.dispatchEvent(new h.w.Event('input'));
  protocol.value='modbus-rtu';protocol.dispatchEvent(new h.w.Event('change'));assert.equal(goal.value,'Subscribe to temperature messages','switching protocol never replaces entered text');
  protocol.value='auto';protocol.dispatchEvent(new h.w.Event('change'));
  let sent;h.routes.set('POST /api/plugins',opts=>{if(!sent)sent=JSON.parse(opts.body);return response({id:'identify',goal:sent.goal,protocol:sent.protocol,phase:'draft'});});
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.equal(sent.protocol,'auto');assert.equal(sent.answers.connection,'unknown');
 }finally{h.close();}
});
test("creation restores a tab draft after reload, preserves retry identity and explains missing attachments",async()=>{
 const data=pluginData();data.protocols=creationProtocols();let snapshot;
 const first=await harness({state:'dead'});try{
  await openPluginFixture(first,data);pluginCreate(first);const goal=first.$('.pl-composer textarea'),protocol=first.$('[data-protocol]');
  goal.value='Receive documented temperature messages';goal.dispatchEvent(new first.w.Event('input'));protocol.value='mqtt-client';protocol.dispatchEvent(new first.w.Event('change'));
  const address=[...first.$('.pl-connection').querySelectorAll('label')].find(l=>l.textContent.includes('设备或服务器地址')).querySelector('input');address.value='127.0.0.1:1883';address.dispatchEvent(new first.w.Event('input',{bubbles:true}));
  const drop=new first.w.Event('drop',{cancelable:true});Object.defineProperty(drop,'dataTransfer',{value:{types:['Files'],files:[new first.w.File(['sample'],'message.txt')]}});first.$('.pl-composer').dispatchEvent(drop);
  snapshot=first.w.sessionStorage.getItem('gw-plugin-create-v1');assert.equal(JSON.parse(snapshot).hasFiles,true);
 }finally{first.close();}
 const h=await harness();try{
  h.w.sessionStorage.setItem('gw-plugin-create-v1',snapshot);await openPluginFixture(h,data);pluginCreate(h);
  assert.equal(h.$('[data-protocol]').value,'mqtt-client');assert.equal(h.$('.pl-composer textarea').value,'Receive documented temperature messages');assert.match(h.$('.pl-draft-banner').textContent,/附件需重新添加/);assert.equal(h.$('.pl-attachment'),null);
  const address=[...h.$('.pl-connection').querySelectorAll('label')].find(l=>l.textContent.includes('设备或服务器地址')).querySelector('input');assert.equal(address.value,'127.0.0.1:1883');
  assert.equal(h.calls.some(c=>c.key.startsWith('POST /api/plugins')),false);
  let sent;h.routes.set('POST /api/plugins',opts=>{sent=JSON.parse(opts.body);return response({error:'retry later'},503);});h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(sent.requestId,JSON.parse(snapshot).nonce);assert.equal(h.$('.pl-create-send').disabled,false);assert.ok(h.w.sessionStorage.getItem('gw-plugin-create-v1'));
  h.$('.pl-draft-banner button').click();assert.equal(h.$('[data-protocol]').value,'auto');assert.equal(h.$('.pl-composer textarea').value,'');assert.equal(h.w.sessionStorage.getItem('gw-plugin-create-v1'),null);
 }finally{h.close();}
});
test("editing an unacknowledged plugin submission starts the edited request with a fresh identity",async()=>{
 const h=await harness();try{
  const requests=[],data=pluginData();data.protocols=creationProtocols();
  await openPluginFixture(h,data);pluginCreate(h);
  const goal=h.$('.pl-composer textarea'),protocol=h.$('[data-protocol]');
  h.routes.set('POST /api/plugins',opts=>{
    const body=JSON.parse(opts.body);if(body.action==='task.update')return response(body);requests.push(body);assert.equal(body.matchSubmission,true);
    if(requests.length<=2)return response({error:'response lost'},503);
    if(body.requestId===requests[0].requestId)return response({code:'task_request_changed'},409);
    return response({id:'edited-task',goal:body.goal,phase:'draft',protocol:body.protocol});
  });
  const type=text=>{goal.value=text;goal.dispatchEvent(new h.w.Event('input'));};
  const submit=async()=>{h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();};
  type('Read temperature');await submit();await submit();
  assert.deepEqual(requests[0],requests[1]);
  type('Read humidity');protocol.value='modbus-rtu';protocol.dispatchEvent(new h.w.Event('change'));await submit();
  assert.equal(requests.length,4);
  assert.equal(requests[2].requestId,requests[0].requestId);
  assert.notEqual(requests[3].requestId,requests[0].requestId);
  assert.equal(requests[3].goal,'Read humidity');assert.equal(requests[3].protocol,'modbus-rtu');
  assert.equal(h.$('.msg-user .bubble').textContent,'Read humidity');
 }finally{h.close();}
});
test("creation handles unavailable or malformed draft storage and clears a submitted or logged-out draft",async()=>{
 for(const saved of ['{broken',JSON.stringify({version:1,updatedAt:Date.now()-8*86400000,goal:'expired'}),JSON.stringify({version:1,updatedAt:Date.now(),goal:{bad:true},protocol:'nonexistent'})]){
  const h=await harness({state:'dead'});try{h.w.sessionStorage.setItem('gw-plugin-create-v1',saved);await openPluginFixture(h,pluginData());pluginCreate(h);assert.equal(h.$('[data-protocol]').value,'auto');assert.equal(h.$('.pl-composer textarea').value,'');}finally{h.close();}
 }
 for(const storageDenied of [false,true]){
  const h=await harness({storageDenied});try{
   await openPluginFixture(h,pluginData());pluginCreate(h);const goal=h.$('.pl-composer textarea');goal.value='Identify device protocol';goal.dispatchEvent(new h.w.Event('input'));
   h.routes.set('POST /api/plugins',()=>response({id:'durable',goal:goal.value,phase:'draft',protocol:'auto'}));h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.match(h.$('.msg-user .bubble').textContent,/Identify device protocol/);
   if(!storageDenied){assert.equal(h.w.sessionStorage.getItem('gw-plugin-create-v1'),null);h.w.sessionStorage.setItem('gw-plugin-create-v1','private draft');h.t.store.resetPlugins();assert.equal(h.w.sessionStorage.getItem('gw-plugin-create-v1'),null);}
  }finally{h.close();}
 }
});
test("creation materials menu supports keyboard and Escape without adding toolbar rows",async()=>{
 const h=await harness({mobile:true});try{
  await openPluginFixture(h,pluginData());pluginCreate(h);const trigger=h.$('.pl-create-materials > button'),menu=h.$('.pl-create-materials [role=menu]');
  assert.equal(trigger.getAttribute('aria-label'),'添加资料');assert.equal(menu.hidden,true);assert.equal(h.$('.pl-composer-tools').contains(h.$('[data-protocol]')),true);
  trigger.dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'ArrowDown',bubbles:true}));assert.equal(menu.hidden,false);assert.equal(h.w.document.activeElement,menu.firstElementChild);
  menu.dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'ArrowDown',bubbles:true}));assert.equal(h.w.document.activeElement,menu.lastElementChild);
  menu.dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'Escape',bubbles:true}));assert.equal(menu.hidden,true);assert.equal(h.w.document.activeElement,trigger);
  await h.t.setLanguage('en',true);assert.equal(trigger.getAttribute('aria-label'),'Add material');assert.equal(h.$('[data-protocol] optgroup').label,'Custom development');
 }finally{h.close();}
});
test("service creation restores goal and document drafts and migrates an old service name",async()=>{
 const data=pluginData();data.protocols=creationProtocols();let saved;
 const h=await harness({state:'dead'});try{
  h.w.sessionStorage.setItem('gw-plugin-create-v1',JSON.stringify({version:1,updatedAt:Date.now(),protocol:'opcua-server',services:{'opcua-server':{id:'old-unsaved-id',name:'车间温度服务'}}}));
  await openPluginFixture(h,data);pluginCreate(h);const protocol=h.$('[data-protocol]'),composer=h.$('.pl-composer'),tools=h.$('.pl-composer-tools'),goal=h.$('.pl-composer textarea');
  assert.match(goal.value,/车间温度服务/);goal.value='提供已采集的温度';goal.dispatchEvent(new h.w.Event('input'));
  const file=new h.w.File(['register map'],'registers.txt',{type:'text/plain'}),drop=new h.w.Event('drop',{cancelable:true});Object.defineProperty(drop,'dataTransfer',{value:{types:['Files'],files:[file]}});composer.dispatchEvent(drop);
  for(const id of ['mqtt-broker','modbus-tcp-server','modbus-rtu-slave','opcua-server']){
   protocol.value=id;protocol.dispatchEvent(new h.w.Event('change'));assert.equal(h.$('.pl-composer'),composer);assert.equal(tools.contains(protocol),true);assert.equal(goal.hidden,false);assert.equal(h.$('.pl-create-form').hidden,false);assert.equal(h.$('.pl-create-send').hidden,false);assert.equal(h.$('.pl-service-create'),null);assert.equal(h.w.document.querySelector('form form'),null);assert.equal(goal.value,'提供已采集的温度');assert.equal(h.$('.pl-attachments').children.length,1);
  }
  saved=h.w.sessionStorage.getItem('gw-plugin-create-v1');
 }finally{h.close();}
 const next=await harness({state:'dead'});try{next.w.sessionStorage.setItem('gw-plugin-create-v1',saved);await openPluginFixture(next,data);pluginCreate(next);assert.equal(next.$('[data-protocol]').value,'opcua-server');assert.equal(next.$('.pl-composer textarea').value,'提供已采集的温度');assert.match(next.$('.pl-draft-banner').textContent,/附件需重新添加/);}finally{next.close();}
});
test("an unfinished service continues from its package and reaches start only after saving configuration",async()=>{
 const h=await harness({state:'dead'});try{
  const pkg={...packageFixture('unfinished'),runtime:'native',protocol:'modbus-tcp-server',configSchema:modbusServerSchema()},data=pluginData([pkg]);await openPluginFixture(h,data);h.$('.pl-row').click();
  assert.equal(h.$('.pl-create-steps [aria-current=step]').textContent,'2配置服务');[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='继续配置').click();
  const form=h.$('.pl-editor form');assert.equal(modbusField(form,'服务名称').value,pkg.name);assert.equal(modbusField(form,'保存后启动').checked,false);
  const actions=[];h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);actions.push(body.action);if(body.action==='instance.save'){assert.equal(body.enabled,false);data.instances=[{id:'configured',plugin:pkg.id,name:body.name,config:body.config,enabled:false}];return response(data.instances[0]);}assert.equal(body.action,'instance.start');data.instances[0].enabled=true;data.runtime=[{id:'configured',phase:'running'}];return response({ok:true});});
  form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(actions,['instance.save']);assert.equal(h.$('.pl-create-steps [aria-current=step]').textContent,'3启动服务');
  [...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='启动').click();await settle();assert.deepEqual(actions,['instance.save','instance.start']);assert.equal(h.$('.pl-create-steps [aria-current=step]'),null);
 }finally{h.close();}
});

function nativeReviewFixture(config=true){
  const draft={id:'generated-meter',name:'Generated meter',description:'Parsed from device documentation',version:'1.0.0',protocol:'modbus-tcp',points:[{key:'temperature',name:'Temperature',function:3,address:0,type:'float32',byteOrder:'ABCD',unit:'C'}],configSchema:{type:'object',properties:{}}};
  const task={id:'review-native',goal:'Read the meter temperature',protocol:'modbus-tcp',phase:'review',nativeDraft:draft,questions:[]};
  if(config)task.nativeConfig={channels:{device:{transport:'tcp',host:'192.0.2.10',port:502}},unitId:1,pollInterval:10,timeoutMs:1000};
  const data=pluginData();data.protocols=[{id:'modbus-tcp',configSchema:{type:'object',properties:{}}}];data.tasks=[task];return {data,task,draft};
}
test("DL/T 645-2007 creation keeps leading zeroes and a serial-only meter address",async()=>{
  const h=await harness();
  try{
    const data=pluginData();data.protocols=creationProtocols();data.serialPorts=['COM1'];
    data.serialPortOptions=[{name:'COM1',path:'/dev/ttyS8'}];await openPluginFixture(h,data);pluginCreate(h);
    const protocol=h.$('[data-protocol]'),meter=h.$('input[name=meterAddress]');
    assert.equal(protocol.querySelector('[value="dlt645-2007"]').parentElement.label,'采集设备');
    protocol.value='dlt645-2007';protocol.dispatchEvent(new h.w.Event('change'));h.$('.pl-connection-toggle').click();
    assert.ok(!meter.disabled&&!meter.closest('[hidden]'));
    meter.value='001234567890';meter.dispatchEvent(new h.w.Event('input'));
    assert.equal(JSON.parse(h.w.sessionStorage.getItem('gw-plugin-create-v1')).meterAddress,meter.value);
    protocol.value='modbus-rtu';protocol.dispatchEvent(new h.w.Event('change'));assert.ok(meter.disabled);
    protocol.value='dlt645-2007';protocol.dispatchEvent(new h.w.Event('change'));
    let created;h.routes.set('POST /api/plugins',opts=>{
      const body=JSON.parse(opts.body);
      if(body.action==='task.create'){
        created=body;
        data.tasks=[{id:'meter-task',goal:body.goal,protocol:body.protocol,phase:'draft',
          messageContext:{source:'submission',protocol:body.protocol,answers:body.answers}}];
      }
      return response(data.tasks[0]);
    });
    const goal=h.$('.pl-composer textarea');goal.value='读取正向有功总电能';goal.dispatchEvent(new h.w.Event('input'));
    h.$('.pl-create-send').click();await settle();
    assert.equal(created.answers.meterAddress,'001234567890');assert.equal(created.answers.connection,'serial');
    assert.match(h.$('.msg-user .bubble').textContent,/DL\/T 645-2007[\s\S]*电表地址：001234567890/);
  }finally{h.close();}
});
test("DL/T 645-2007 review edits DI and optional signed BCD without Modbus or write controls",async()=>{
  const h=await harness();
  try{
    const {data,task,draft}=nativeReviewFixture(false);
    const point={key:'voltage',name:'Voltage',di:'02010100',unit:'V'};
    task.protocol=draft.protocol='dlt645-2007';draft.points=[point];data.protocols=creationProtocols();
    task.nativeConfig={meterAddress:'00123',channels:{device:{transport:'serial',path:'COM1',baud:2400,dataBits:8,parity:'even',stopBits:1}},pollInterval:10,timeoutMs:1000};
    await openPluginFixture(h,data);await openFixtureReview(h,data);
    assert.match(h.$('.pl-review-table').textContent,/Voltage.*02010100.*按 DI 自动识别/);
    assert.match(h.$('.pl-native-review').textContent,/电表地址00123/);
    const advanced=h.$('.pl-review-advanced');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));
    const card=advanced.querySelector('.pl-point');
    assert.doesNotMatch(card.textContent,/功能码|字节序|允许写入/);
    const field=title=>[...card.querySelectorAll('label')].find(l=>l.textContent===title).querySelector('input');
    const custom=field('自定义 BCD 格式');custom.checked=true;custom.dispatchEvent(new h.w.Event('change'));
    field('数据标识 DI').value='f0020100';field('数据字节数').value='3';field('最高位为符号位').checked=true;
    let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({configurationValid:true});});
    [...advanced.querySelectorAll('button')].find(b=>b.textContent==='校验配置').click();await settle();
    assert.deepEqual(saved.definition.points,[{...point,di:'F0020100',type:'float64',bytes:3,decimals:2,signed:true}]);
  }finally{h.close();}
});
test("DL/T 645-2007 shows units and per-DI failures and allows history only",async()=>{
  const h=await harness();
  try{
    const points=[{key:'p',di:'02030000',name:'Power',unit:'kW'},{key:'u',di:'02010100',name:'Voltage',unit:'V'}];
    const pkg={...packageFixture('meter'),runtime:'native',protocol:'dlt645-2007',points};
    const data=pluginData([pkg]);data.instances=[{id:'electricity',plugin:pkg.id,enabled:true}];
    data.runtime=[{id:'electricity',phase:'running',data:{protocol:pkg.protocol,ok:false,channels:[
      {...points[0],value:-2.3456,quality:'good'},{...points[1],value:null,quality:'bad',status:'电表异常应答',exceptionCode:2}]}}];
    await openPluginFixture(h,data);h.$('.pl-row').click();
    h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));
    assert.match(h.$('.pl-data tbody').textContent,/02030000.*-2.3456 kW.*只读.*02010100.*电表异常应答 0x02/);
    assert.match(h.$('.pl-instance').textContent,/部分点位读取失败/);
    assert.ok(h.$('.pl-instance .pl-row-toggle input'));assert.doesNotMatch(h.$('.pl-instance').textContent,/写入设备/);
  }finally{h.close();}
});
test("native generated draft is a read-only preview and advanced forms load only on demand",async()=>{
  const h=await harness();
  try{
    const {data,task,draft}=nativeReviewFixture();await openPluginFixture(h,data);await openFixtureReview(h,data);
    assert.ok(h.$('.pl-native-review'));assert.equal(h.$('.pl-native-review input'),null);assert.match(h.$('.pl-review-table').textContent,/Temperature.*float32.*ABCD/);
    assert.match(h.$('.pl-native-review').textContent,/192.0.2.10:502/);assert.ok(!h.$('.pl-native-review').textContent.includes('generated-meter'));
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
    const advanced=h.$('.pl-review-advanced');assert.equal(advanced.open,false);advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));
    const name=[...advanced.querySelectorAll('label')].find(l=>l.textContent.includes('插件名称')).querySelector('input');assert.equal(name.value,draft.name);
    name.value='Edited name';name.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(h.$('.pl-native-review > .pl-actions').hidden,true);
    // Background task notifications must not discard edits in the explicitly opened editor.
    task.message='new progress';await h.t.store.refreshPlugins();await new Promise(r=>setTimeout(r,1100));await settle();
    assert.equal(h.$('.pl-review-advanced input'),name);assert.equal(name.value,'Edited name');
  }finally{h.close();}
});
test("native preview saves generated metadata directly and missing connections resume the task",async()=>{
  const h=await harness({state:'dead'});
  try{
    const {data,task,draft}=nativeReviewFixture(false);await openPluginFixture(h,data);await openFixtureReview(h,data);
    const actions=h.$('.pl-native-review > .pl-actions');assert.ok(!actions.textContent.includes('试读一次'));assert.ok(actions.textContent.includes('补齐连接信息'));
    let submitted;h.routes.set('POST /api/plugins',opts=>{submitted=JSON.parse(opts.body);data.plugins=[{...draft,installed:true,enabled:true,tools:[]}];task.phase='installed';return response({id:draft.id});});
    [...actions.querySelectorAll('button')].find(b=>b.textContent==='保存插件').click();await settle();
    assert.equal(submitted.action,'native.save');assert.equal(submitted.taskId,task.id);assert.deepEqual(submitted.definition,draft);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,0);
  }finally{h.close();}
});


test("a native draft asks only persisted missing facts when the conversation needs input",async()=>{
  const h=await harness({state:'dead'});
  try{
    const {data,task}=nativeReviewFixture(false);task.phase='needs_input';task.questions=[{id:'device-host',title:'设备地址是多少？'},{id:'station',title:'站号是多少？'}];
    await openPluginFixture(h,data);await openFixtureReview(h,data);
    assert.equal(h.$('.pl-native-review'),null);assert.equal(h.w.document.querySelectorAll('[data-question]').length,2);assert.equal(h.$('.pl-point'),null);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,0);
  }finally{h.close();}
});

test("creation actions follow content and enable analysis from an entered requirement",async()=>{
 const h=await harness();try{
  const data=pluginData();data.protocols=[{id:'modbus-rtu'},{id:'modbus-tcp'}];await openPluginFixture(h,data);pluginCreate(h);
  const goal=h.$('.pl-composer textarea'),submit=h.$('.pl-create-send'),protocol=h.$('[data-protocol]');
  assert.equal(submit.disabled,true);assert.ok(h.$('.pl-composer-tools').contains(protocol));
  assert.equal(h.$('.pl-create-hint'),null);assert.equal(h.$('.pl-create-subtitle'),null);
  const connectionToggle=h.$('.pl-connection-toggle');assert.equal(connectionToggle.getAttribute('aria-expanded'),'false');
  connectionToggle.click();assert.equal(h.$('.pl-connection').hidden,false);assert.equal(connectionToggle.getAttribute('aria-expanded'),'true');
  h.$('.pl-connection').dispatchEvent(new h.w.KeyboardEvent('keydown',{key:'Escape',bubbles:true,cancelable:true}));
  assert.equal(h.$('.pl-connection').hidden,true);assert.equal(h.w.document.activeElement,connectionToggle);
  protocol.value='modbus-rtu';protocol.dispatchEvent(new h.w.Event('change'));
  goal.value='读取电表的电压和电流';goal.dispatchEvent(new h.w.Event('input'));
  assert.match(goal.value,/电压和电流/);assert.equal(submit.disabled,false);assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
  goal.value='  ';goal.dispatchEvent(new h.w.Event('input'));assert.equal(submit.disabled,true);
  const mode=h.$('.pl-connection select'),wrap=mode.closest('div');assert.equal(wrap.hidden,true);
  const serialFields=h.$('.pl-connection').querySelector('select').parentElement.parentElement.nextElementSibling;
  assert.equal(serialFields.hidden,false);
  protocol.value='modbus-tcp';protocol.dispatchEvent(new h.w.Event('change'));assert.equal(serialFields.hidden,true);assert.equal(serialFields.nextElementSibling.hidden,false);
  protocol.value='custom';protocol.dispatchEvent(new h.w.Event('change'));assert.equal(wrap.hidden,false);
 }finally{h.close();}
});
test("dropped documents enable analysis without a typed goal and failed uploads preserve selected files",async()=>{
 const h=await harness();try{
  await openPluginFixture(h,pluginData());pluginCreate(h);const file=new h.w.File(['register map'],'registers.txt',{type:'text/plain'});
  const drop=new h.w.Event('drop',{cancelable:true});Object.defineProperty(drop,'dataTransfer',{value:{types:['Files'],files:[file]}});
  h.$('.pl-composer').dispatchEvent(drop);assert.equal(drop.defaultPrevented,true);assert.equal(h.$('.pl-create-send').disabled,false);
  assert.match(h.$('.pl-attachment').textContent,/registers.txt.*KB.*已选择/);
  let uploaded;h.routes.set('POST /api/uploads',opts=>{uploaded=JSON.parse(opts.body);return response({error:'upload unavailable'},503);});
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(uploaded.name,file.name);assert.match(h.$('.pl-attachment').textContent,/上传失败/);assert.equal(h.$('.pl-create-send').disabled,false);
  assert.match(h.$('.pl-create-status').textContent,/upload unavailable/);assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
  h.$('.pl-attachment button').click();assert.equal(h.$('.pl-create-send').disabled,true);
 }finally{h.close();}
});
test("document-only analysis saves a task after verified upload and starts the conversation",async()=>{
 const h=await harness();try{
  const data=pluginData();data.protocols=[{id:'modbus-rtu'}];await openPluginFixture(h,data);pluginCreate(h);h.$('[data-protocol]').value='modbus-rtu';h.$('[data-protocol]').dispatchEvent(new h.w.Event('change'));
  const file=new h.w.File(['x'],'meter.txt',{type:'text/plain'}),input=h.$('.pl-create-form input[type=file]');
  Object.defineProperty(input,'files',{value:[file],configurable:true});input.dispatchEvent(new h.w.Event('change'));
  const picker=h.$('.pl-attachment');assert.equal(h.calls.filter(c=>c.key==='POST /api/uploads').length,0);
  h.routes.set('POST /api/uploads',()=>response({id:'material'}));h.routes.set('POST /api/uploads/material/0',()=>response({offset:1}));
  h.routes.set('POST /api/uploads/material/complete',()=>response({id:'material',size:1}));
  let taskRequest;h.routes.set('POST /api/plugins',opts=>{if(!taskRequest)taskRequest=JSON.parse(opts.body);return response({id:'docs',goal:'Analyze the uploaded materials',documentsOnly:true,phase:'draft'});});
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(taskRequest.goal,'');assert.equal(taskRequest.protocol,'modbus-rtu');assert.equal(taskRequest.answers.connection,'serial');assert.deepEqual(taskRequest.attachments,['material']);
  assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,1);
  assert.match(h.$('.msg-user .bubble').textContent,/Analyze the uploaded materials/);
 }finally{h.close();}
});
test("failed thread binding resumes the same saved task and sends the initial goal once",async()=>{
 const h=await harness();try{
  const data=pluginData(),task={id:'binding-recovery',goal:'Read this documented meter',phase:'draft'};
  let binds=0;h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);if(b.action==='task.create')return response(task);assert.equal(b.action,'task.update');if(++binds===1)return response({error:'binding failed'},503);return response({...task,threadId:b.threadId});});
  await openPluginFixture(h,data);pluginCreate(h);const goal=h.$('.pl-composer textarea');goal.value=task.goal;goal.dispatchEvent(new h.w.Event('input'));
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.match(h.$('.pl-create-status').textContent,/binding failed/);assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,1);
  h.$('.pl-create-form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,1);const turns=h.calls.filter(c=>/POST \/api\/threads\/[^/]+\/turns$/.test(c.key));
  assert.equal(turns.length,1);assert.equal(JSON.parse(turns[0].opts.body).text,task.goal);
  assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).action==='task.create').length,1);
 }finally{h.close();}
});

test("HTTP Client under messaging configures JSON, previews, confirms and keeps secrets out of the template",async()=>{
 const h=await harness({state:'dead'});try{
  const data=pluginData(),calls=[],button=title=>[...h.w.document.querySelectorAll('.pl-editor button')].find(b=>b.textContent===title);
  data.protocols=[{id:'mqtt-client',name:'MQTT Client'},{id:'http-client',name:'HTTP/HTTPS Client'}];
  const points=[{key:'temp',name:'Temperature'},{key:'running',name:'Running'}];
  data.plugins=[{...packageFixture('meter','Meter'),protocol:'modbus-tcp',runtime:'native',points}];
  data.instances=[{plugin:'meter',id:'sensor-1',name:'1 号锅炉',enabled:true,config:{}}];
  data.runtime=[{id:'sensor-1',phase:'running',data:{protocol:'modbus-tcp',ok:true,channels:[{key:'temp',value:61.5,quality:'good'},{key:'running',value:true,quality:'good'}]}}];
  await openPluginFixture(h,data);pluginCreate(h);
  const protocol=h.$('[data-protocol]'),manual=button('手动配置 HTTP 接口');
  const choose=value=>{protocol.value=value;protocol.dispatchEvent(new h.w.Event('change'));};
  assert.equal(manual.hidden,true);
  choose('http-client');
  assert.equal(protocol.selectedOptions[0].parentNode.label,'消息接入');
  assert.equal(manual.hidden,false);
  assert.equal(manual.type,'button');
  assert.equal(protocol.closest('.pl-protocol-control').nextElementSibling,manual);
  assert.ok(h.$('.pl-composer-tools').contains(manual));
  h.$('.pl-connection-toggle').click();
  assert.equal(h.$('.pl-connection').hidden,false);
  assert.ok(!h.$('.pl-connection').contains(manual));
  choose('mqtt-client');assert.equal(manual.hidden,true);
  choose('http-client');assert.equal(manual.hidden,false);
  h.$('.pl-connection input[placeholder*="https://"]').value='https://edge.example.org/v1';
  manual.click();
  const form=h.$('.pl-http-client');
  const input=(title,host=form)=>[...host.querySelectorAll('label.pl-field')].find(l=>l.firstChild.textContent===title).querySelector('input,select,textarea');
  const set=(control,value)=>{control.value=value;for(const type of ['input','change'])control.dispatchEvent(new h.w.Event(type,{bubbles:true}));};
  assert.equal(input('平台地址').value,'https://edge.example.org/v1');
  set(input('平台地址'),'https://api.example.org');
  set(input('身份认证'),'bearer');set(input('凭据'),'mock-credential');
  button('添加上报').click();
  h.routes.set('POST /api/plugins',opts=>response({points,total:2,nextOffset:null}));
  button('选择来源设备').click();await settle();await loadLibraryStyles(h);await settle();
  assert.equal(h.$('.pl-pick-row .lib-file-title').textContent,'1 号锅炉');
  h.$('.pl-pick-row').click();await settle();await settle();
  const live=JSON.parse(h.$('.pl-report-preview').textContent);
  assert.equal(live.temp,61.5);assert.equal(live.running,true);
  const check=form.querySelectorAll('.pl-report-point input')[1];check.click();
  assert.doesNotMatch(input('JSON 消息模板').value,/running/);
  set(input('接口路径'),'/upload');set(input('JSON 消息模板'),'{"ts":${timestampSec},"v":[true,2]}');
  assert.deepEqual(JSON.parse(h.$('.pl-report-preview').textContent).v,[true,2]);
  h.routes.set('POST /api/plugins',opts=>{
    const b=JSON.parse(opts.body);calls.push(b);
    if(b.action==='native.save'){data.plugins=[{...packageFixture(b.definition.id),...b.definition,runtime:'native'}];return response({id:b.definition.id});}
    if(b.action==='native.trial')return response({id:b.httpTest});
    if(b.action==='native.trial.get')return response({phase:'trial_success',data:{reports:[{key:'report',httpStatus:200,result:'success',elapsedMs:10}],
      preview:{method:'POST',url:'https://api.example.org/upload',headers:['Authorization: Bearer ***'],body:'{"v":[true,2]}'}}});
    return response({});
  });
  button('测试连接').click();await settle();
  assert.match(h.$('.pl-http-response').textContent,/连接成功/);
  button('预览并试发').click();await settle();
  assert.doesNotMatch(h.$('.pl-http-response').textContent,/mock-credential/);
  assert.deepEqual(calls.filter(c=>c.httpTest).map(c=>c.httpTest),['connect','preview']);
  set(input('接口路径'),'/changed');assert.equal(button('确认发送一次'),undefined);
  button('预览并试发').click();await settle();button('确认发送一次').click();await settle();
  assert.equal(calls.find(c=>c.httpTest==='send').confirmed,true);
  for(const c of calls.filter(c=>c.action==='native.trial'))assert.equal(c.config.baseUrl,'https://api.example.org');
  assert.match(h.$('.pl-http-response').textContent,/HTTP 200/);
  button('添加命名凭据').click();set(input('凭据名称'),'tenant');
  const named=host=>host.querySelector('.pl-http-pairs input[type=password]');
  set(named(form),'mock-tenant');
  input('平台支持去重，允许断线补发').click();
  assert.match(form.textContent,/自动发送 Idempotency-Key/);
  set(input('缓存目标标识'),'device-31');
  button('添加轮询').click();
  const poll=form.querySelectorAll('.pl-report')[1];
  set(input('请求周期（秒）',poll),'600');
  assert.equal(input('数据过期（秒）',poll).value,'1800');
  set(input('粘贴脱敏 JSON 样例'),'{"data":{"values":[{"v":2,"run":true}]},"sensitive":"demo-private-value"}');
  button('data.values[0].v = 2').click();button('data.values[0].run = true').click();
  assert.equal(input('字段路径').value,'data.values[0].v');set(input('点位标识'),'voltage');
  assert.ok(form.closest('form').checkValidity());
  button('保存并配置设备').click();await settle();
  const save=calls.find(c=>c.action==='native.save');
  assert.equal(save.definition.operations[0].path,'/changed');assert.equal(save.definition.points[0].rule,'poll');
  assert.equal(save.definition.points[1].type,'bool');
  assert.equal(save.definition.operations[0].instanceId,undefined);
  assert.doesNotMatch(JSON.stringify(save),/mock-credential|mock-tenant|device-31|demo-private-value/);
  assert.equal(save.definition.operations[1].staleAfter,1800);
  assert.equal(save.definition.operations[0].cache,true);
  const device=h.$('.pl-http-client');
  const pollEdit=device.querySelectorAll('.pl-report')[1];
  set(input('请求周期（秒）',pollEdit),'300');
  assert.equal(input('数据过期（秒）',pollEdit).value,'900');
  set(input('数据过期（秒）',pollEdit),'30');set(input('请求周期（秒）',pollEdit),'120');
  assert.equal(input('数据过期（秒）',pollEdit).value,'30');
  assert.ok([...pollEdit.querySelectorAll('p')].some(p=>!p.hidden&&p.textContent.includes('过期时间短于')));
  assert.equal(input('平台地址',device).value,'https://api.example.org');
  assert.equal(input('凭据',device).value,'mock-credential');
  assert.equal(named(device).value,'mock-tenant');
  set(input('平台地址',device),'https://updated.example.org');
  const cleared=()=>{
    assert.equal(input('凭据',device).value,'');assert.equal(named(device).value,'');
    assert.ok(!device.closest('form').checkValidity());
  };
  cleared();
  const trials=calls.length;
  button('预览并试发').click();await settle();
  assert.ok(!calls.slice(trials).some(c=>c.action==='native.trial'));
  set(input('凭据',device),'second');set(named(device),'second-tenant');
  set(device.querySelector('[data-config-key="caCertificate"]'),'mock-ca');cleared();
  set(input('身份认证',device),'basic');
  set(input('用户名',device),'operator');
  set(input('凭据',device),'third');set(named(device),'third-tenant');
  input('允许访问指定平台的内网地址',device).click();
  cleared();
  set(input('凭据',device),'replacement');set(named(device),'new-tenant');
  button('预览并试发').click();await settle();
  const preview=calls.slice(trials).find(c=>c.httpTest==='preview');
  assert.equal(preview.config.password,'replacement');assert.equal(preview.config.secrets[0].password,'new-tenant');
  assert.equal(button('试读一次'),undefined);
  button('保存配置').click();await settle();
  const instance=calls.find(c=>c.action==='instance.save');
  assert.equal(instance.config.baseUrl,'https://updated.example.org');
  assert.equal(instance.config.auth,'basic');assert.equal(instance.config.username,'operator');
  assert.equal(instance.config.password,'replacement');assert.equal(instance.config.allowPrivate,true);
  assert.equal(instance.config.secrets[0].password,'new-tenant');
  assert.equal(instance.config.reports[0].targetId,'device-31');
  assert.equal(instance.config.reports[1].staleAfter,30);
  assert.doesNotMatch(JSON.stringify(calls.slice(trials)),/mock-credential|mock-tenant|second-tenant|third-tenant/);
  assert.equal(instance.config.reports.length,2);assert.equal(instance.history,false);assert.equal(instance.enabled,false);
  assert.equal(instance.config.reports[0].instanceId,'sensor-1');assert.deepEqual(instance.config.reports[0].points,['temp']);
 }finally{h.close();}
});

test("HTTP Client shows healthy isolated queues as a warning and confirms individual retry or discard",async()=>{
 const h=await harness({state:'dead'});try{
  const pkg={...packageFixture('http-qa','HTTP Queue'),runtime:'native',protocol:'http-client',tools:[{name:'read_status'}]};
  const data=pluginData([pkg]),calls=[],issueId='a'.repeat(32),issueVersion='b'.repeat(32);
  data.instances=[{id:'qa-one',plugin:pkg.id,name:'HTTP status',enabled:true,config:{}}];
  data.runtime=[{id:'qa-one',phase:'running',data:{protocol:'http-client',state:'warning',ok:true,
    reports:[{key:'push',method:'POST',httpStatus:200,result:'success',sent:2,failed:0,rejected:1,issueId,issueVersion,issueReason:'业务回执不符合预期',issueStatus:200,issueMs:Date.now()}],
    spool:{capacityBytes:8388608,messages:0,quarantined:1,quarantinedBytes:144,resent:0}}}];
  h.routes.set('POST /api/plugins',opts=>{calls.push(JSON.parse(opts.body));return response({});});
  await openPluginFixture(h,data);
  [...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('HTTP Queue')).click();
  const open=()=>{h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));};
  open();
  const badge=h.$('.pl-instance-title .pl-status');
  assert.equal(badge.dataset.tone,'warning');assert.match(badge.textContent,/请求正常/);
  const box=()=>h.$('.pl-report-status');
  assert.match(box().textContent,/已隔离 1 条/);assert.match(box().textContent,/业务回执不符合预期 · HTTP 200/);
  assert.doesNotMatch(box().textContent,/请求失败|已补发/);
  const pick=label=>[...box().querySelectorAll('button')].find(b=>b.textContent===label).click();
  pick('丢弃此条');h.$('dialog.pl-confirm button').click();assert.equal(calls.length,0);
  for(const [title,decision] of [['重试此条','retry'],['丢弃此条','discard']]){
    open();pick(title);assert.ok(h.$('.pl-confirm').textContent.includes(issueId));
    h.$('.pl-confirm .pl-primary').click();await settle();
    assert.deepEqual(calls.at(-1),{action:'http.resolve',id:'qa-one',rule:'push',messageId:issueId,issueVersion,decision,confirmed:true});
  }
 }finally{h.close();}
});

test("MQTT protocol selection uses network fields and previews topics without metadata forms",async()=>{
 const h=await harness({state:'dead'});try{
  const data=pluginData(),draft={id:'generated-mqtt',name:'Line messages',version:'1.0.0',protocol:'mqtt-client',subscriptions:[{key:'telemetry',name:'Telemetry',topic:'line/+/telemetry',qos:1}],publications:[{key:'status',name:'Status',topic:'line/status',qos:0}]};
  data.protocols=[{id:'modbus-rtu'},{id:'mqtt-client',name:'MQTT Client（TLS）'}];data.tasks=[{id:'mqtt-task',goal:'Receive line messages',protocol:'mqtt-client',phase:'review',nativeDraft:draft}];
  await openPluginFixture(h,data);pluginCreate(h);const protocol=h.$('[data-protocol]');protocol.value='mqtt-client';protocol.dispatchEvent(new h.w.Event('change'));
  assert.match([...protocol.options].find(o=>o.value==='mqtt-client').textContent,/MQTT/);const address=[...h.$('.pl-connection').querySelectorAll('label')].find(n=>n.textContent.includes('设备或服务器地址'));assert.equal(address.parentElement.hidden,false);
  await openFixtureReview(h,data);assert.equal(h.$('.pl-native-review input'),null);
  assert.match(h.$('.pl-review-table').textContent,/订阅.*Telemetry.*line\/\+\/telemetry.*发布.*Status/);assert.doesNotMatch(h.$('.pl-review-table').textContent,/寄存器|协议地址/);
  assert.ok([...h.$('.pl-native-review').querySelectorAll('button')].some(b=>b.textContent==='保存并配置设备'));assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
 }finally{h.close();}
});
const dialinPackage=()=>({...packageFixture('meter','DTU meter'),runtime:'native',protocol:'modbus-dialin',points:[{key:'temp',name:'Temperature',function:3,address:0,type:'int16'}],
  configSchema:{type:'object',required:['channels','unitId','pollInterval','timeoutMs'],properties:{unitId:{type:'integer',title:'站号 / Unit ID',minimum:1,maximum:247,default:1},
    pollInterval:{type:'number',title:'采集周期（秒）',default:10},timeoutMs:{type:'integer',title:'响应超时（毫秒）',default:3000},
    channels:{type:'object',title:'连接设置',required:['device'],properties:{device:{type:'object',title:'设备连入',required:['transport','port','registration'],properties:{
      transport:{type:'string',title:'传输方式',enum:['dialin'],default:'dialin'},port:{type:'integer',title:'监听端口',minimum:1,maximum:65535,default:1502},
      registration:{type:'string',title:'注册包',format:'dialin-bytes',maxLength:800},heartbeat:{type:'string',title:'心跳包（可选）',format:'dialin-bytes',maxLength:200}}}}}}}});
const dialinDevices=(count,start=0)=>Array.from({length:count},(_,k)=>{const i=start+k;return {id:'m'+i,plugin:'meter',name:'Meter '+i,enabled:true,history:false,
  config:{unitId:1,pollInterval:10,timeoutMs:3000,channels:{device:{transport:'dialin',port:1502,registration:'DEV-'+String(i).padStart(4,'0')}}}};});
test("Dial-in devices: the model page shows one page of devices from the gateway with counts, search, state and paging; a rejected packet starts a new device",async()=>{
 const h=await harness();try{
  const data=pluginData([dialinPackage()]);data.instances=dialinDevices(120);const queries=[],runtime=[];
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);
    if(b.action==='instances.query'){queries.push(b);const all=data.instances.filter(i=>!b.q||i.name.toLowerCase().includes(b.q.toLowerCase()));
      const rows=all.slice(b.offset,b.offset+b.limit).map((i,k)=>({id:i.id,name:i.name,plugin:'meter',enabled:true,unitId:1,port:1502,registration:i.config.channels.device.registration,heartbeat:'',
        state:b.offset===0&&k===0?'online':'never',peer:'10.0.0.5:4000',sinceMs:Date.now()-120000,publishedAt:0,phase:'running',error:''}));
      return response({rows,total:all.length,offset:b.offset,counts:{all:120,online:1,offline:0,never:119,disabled:0}});}
    if(b.action==='dialin.status')return response({ports:[{port:1502,listening:true,error:'',registrationLength:8,devices:120,online:1,registering:0,accepted:3,rejectedTotal:1,dropped:0,
      rejected:[{at:Date.now(),peer:'10.0.0.9:5000',hex:'44 45 56 2D 39 39 39 39',text:'DEV-9999',length:8,reason:'不认识的注册包'}]}]});
    if(b.action==='runtime'){runtime.push(b.ids);return response({runtime:[{id:b.ids[0],plugin:'meter',phase:'running',error:'',data:{protocol:'modbus-dialin',ok:true,
      connection:{state:'online',peer:'10.0.0.5:4000',sinceMs:Date.now()-60000,heartbeatMs:0,port:1502,reason:'',portError:''},channels:[{key:'temp',name:'Temperature',value:21.5,quality:'good',status:'ok',area:'holding',address:0}]}}]});}
    return response({});});
  await openPluginFixture(h,data);[...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('DTU meter')).click();await settle();await settle();
  const rows=()=>[...h.w.document.querySelectorAll('.pl-dialin-row')];
  assert.equal(h.w.document.querySelectorAll('.pl-instance').length,0,'no card per device');
  assert.deepEqual(queries[0],{action:'instances.query',plugin:'meter',q:'',state:'',offset:0,limit:50});
  assert.equal(rows().length,50);assert.deepEqual([...rows()[0].cells].slice(0,4).map(c=>c.textContent),['Meter 0','在线10.0.0.5:4000','1','DEV-0000']);assert.deepEqual([...rows()[0].cells[1].children].map(c=>c.textContent),['在线','10.0.0.5:4000']);
  assert.equal(rows()[1].cells[1].textContent,'从未连入');
  assert.equal(h.$('.pl-dialin-status').textContent,'第 1–50 台，共 120 台');
  assert.equal(h.$('.pl-dialin-port p').textContent,'端口 1502 · 注册包 8 字节 · 在线 1 / 120');
  assert.deepEqual([...h.$('.pl-dialin-bar select').options].map(o=>o.textContent),['全部 · 120','在线 · 1','离线 · 0','从未连入 · 119','已停用 · 0']);
  const pager=()=>[...h.$('.pl-dialin-pager').querySelectorAll('button')];
  assert.equal(pager().find(b=>b.textContent==='上一页').disabled,true);
  pager().find(b=>b.textContent==='下一页').click();await settle();await settle();
  assert.equal(queries.at(-1).offset,50);assert.equal(h.$('.pl-dialin-status').textContent,'第 51–100 台，共 120 台');
  const search=h.$('.pl-dialin-bar input');search.value='meter 11';search.dispatchEvent(new h.w.Event('input'));await new Promise(r=>setTimeout(r,320));await settle();
  assert.deepEqual([queries.at(-1).q,queries.at(-1).offset,rows().length],['meter 11',0,11]);assert.equal(h.$('.pl-dialin-pager').hidden,true);
  const filter=h.$('.pl-dialin-bar select');filter.value='never';filter.dispatchEvent(new h.w.Event('change'));await settle();assert.equal(queries.at(-1).state,'never');
  // A device opens on its own, with its readings fetched for it alone.
  rows()[0].querySelector('.pl-link').click();await settle();await settle();
  assert.equal(h.$('.pl-instance h3').textContent,'Meter 11');assert.deepEqual(runtime.at(-1),['m11']);
  assert.match(h.$('.pl-instance .pl-muted').textContent,/^已连入 10\.0\.0\.5:4000 · 连入 1 分钟/);assert.equal(h.$('.pl-instance .pl-status').textContent,'采集中');
  // Back on the model page, a rejected connection starts a new device with its bytes.
  [...h.w.document.querySelectorAll('button')].find(b=>b.textContent==='DTU meter').click();await settle();await settle();
  h.$('.pl-dialin-rejected').open=true;[...h.w.document.querySelectorAll('.pl-dialin-rejected button')].find(b=>b.textContent==='用它添加设备').click();await settle();
  const box=h.$('.pl-editor form .pl-dialin-bytes');assert.equal(h.$('.pl-editor h1').textContent,'添加设备');
  assert.deepEqual([box.querySelector('select').value,box.querySelector('input').value],['hex','44 45 56 2D 39 39 39 39']);
 }finally{h.close();}
});
test("Dial-in settings: packet bytes switch between text and hex and are counted; import checks the CSV first and lists failing rows; export writes the same columns",async()=>{
 const h=await harness();try{
  const data=pluginData([dialinPackage()]);data.instances=dialinDevices(2);const posted=[],files=[];
  const RealBlob=h.w.Blob;h.w.Blob=class extends RealBlob{constructor(parts,options){super(parts,options);this.parts=parts;}};
  h.w.URL.createObjectURL=b=>{files.push(b.parts.join(''));return 'blob:dialin';};h.w.URL.revokeObjectURL=()=>{};
  h.w.HTMLAnchorElement.prototype.click=function(){files.push(this.download);};
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);posted.push(b);
    if(b.action==='instance.import'&&b.rows.some(r=>r.registration==='SHORT'))return response({error:'有 1 行不能导入，整批未导入',errorCount:1,errors:[{row:3,message:'端口 1502 的注册包固定为 8 字节'}]},400);
    if(b.action==='instance.import'&&b.dryRun)return response({ok:true,count:b.rows.length});
    if(b.action==='instance.import')return response({created:b.rows.length,started:b.rows.length,failed:0,ids:[]});
    if(b.action==='instances.query')return response({rows:[],total:0,offset:0,counts:{all:2,online:0,offline:0,never:2,disabled:0}});
    if(b.action==='dialin.status')return response({ports:[]});
    return response({id:'new'});});
  await openPluginFixture(h,data);[...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('DTU meter')).click();await settle();await settle();
  // Export: the columns import reads back.
  [...h.w.document.querySelectorAll('.pl-dialin-bar button')].find(b=>b.textContent==='导出 CSV').click();await settle();
  assert.deepEqual(files,['﻿名称,注册包,站号,心跳包,启用\r\nMeter 0,DEV-0000,1,,是\r\nMeter 1,DEV-0001,1,,是\r\n','DTU meter-设备.csv']);
  // A new device: bytes as text or hex, counted, broken hex refused.
  [...h.w.document.querySelectorAll('.pl-detail-header button')].find(b=>b.textContent==='添加另一台设备').click();await settle();
  const form=h.$('.pl-editor form'),box=form.querySelector('.pl-dialin-bytes'),mode=box.querySelector('select'),bytes=box.querySelector('input'),count=box.parentElement.nextElementSibling;
  bytes.value='DEV-0003';bytes.dispatchEvent(new h.w.Event('input'));assert.equal(count.textContent,'8 字节');
  mode.value='hex';mode.dispatchEvent(new h.w.Event('change'));assert.equal(bytes.value,'44 45 56 2D 30 30 30 33');assert.equal(count.textContent,'8 字节');
  bytes.value='4 45';bytes.dispatchEvent(new h.w.Event('input'));assert.equal(bytes.validationMessage,'十六进制要成对填写，例如 44 45 56');
  bytes.value='44 45 56 2D 30 30 30 33';bytes.dispatchEvent(new h.w.Event('input'));assert.equal(bytes.validationMessage,'');
  form.querySelector('.pl-field input').value='Meter 3';
  form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  const saved=posted.find(b=>b.action==='instance.save');
  assert.deepEqual(saved.config.channels.device,{transport:'dialin',port:1502,registration:'hex:44 45 56 2D 30 30 30 33'},'an empty heartbeat is left out');
  // Import: check first, failing rows listed with their file line, then the import itself.
  [...h.w.document.querySelectorAll('.pl-dialin-bar button')].find(b=>b.textContent==='批量导入').click();await settle();
  const file=h.$('.pl-editor input[type=file]'),result=h.$('.pl-import-result'),choose=text=>{const chosen=Object.assign(new h.w.File([text],'devices.csv'),{text:async()=>text});Object.defineProperty(file,'files',{value:[chosen],configurable:true});file.dispatchEvent(new h.w.Event('change'));};
  choose('名称,注册包\r\nA,DEV-1000\r\nB,DEV-1001\r\nC,SHORT\r\n');await new Promise(r=>setTimeout(r,20));await settle();
  assert.equal(result.textContent,'读取到 3 台设备，可以先预检。');
  [...h.w.document.querySelectorAll('.pl-editor form button')].find(b=>b.textContent==='预检').click();await settle();await settle();
  assert.equal(result.querySelector('p').textContent,'有 1 行不能导入，整批未导入');assert.equal(result.querySelector('li').textContent,'第 4 行：端口 1502 的注册包固定为 8 字节');
  choose('名称,注册包,站号,启用\r\n"Meter, east",DEV-1000,2,否\r\nB,hex:44 45 56 2D 31 30 30 31,,\r\n');await new Promise(r=>setTimeout(r,20));await settle();
  [...h.w.document.querySelectorAll('.pl-editor form button')].find(b=>b.textContent==='预检').click();await settle();await settle();
  assert.equal(result.textContent,'预检通过，可以导入 2 台设备。');
  const check=posted.filter(b=>b.action==='instance.import').at(-1);
  assert.deepEqual(check,{action:'instance.import',plugin:'meter',defaults:{port:1502,pollInterval:10,timeoutMs:3000},dryRun:true,
    rows:[{name:'Meter, east',registration:'DEV-1000',unitId:2,enabled:false},{name:'B',registration:'hex:44 45 56 2D 31 30 30 31'}]});
  h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();await settle();
  assert.equal(posted.filter(b=>b.action==='instance.import').at(-1).dryRun,false);
  assert.ok(h.$('.pl-dialin')&&!h.$('.pl-import-result'),'back on the model page after the import');
 }finally{h.close();}
});
test("Dial-in at scale: past 200 devices the page stops polling, asks the list for shown devices only and refreshes just those on plugin_data",async()=>{
 const h=await harness();try{
  const data=pluginData([dialinPackage()]);data.instances=dialinDevices(250);const posted=[];
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);posted.push(b);
    if(b.action==='list')return response(data);
    if(b.action==='instances.query')return response({rows:dialinDevices(1).map(i=>({id:i.id,name:i.name,plugin:'meter',enabled:true,unitId:1,port:1502,registration:'DEV-0000',heartbeat:'',state:'never',peer:'',sinceMs:0,publishedAt:0,phase:'running',error:''})),total:250,offset:0,counts:{all:250,online:0,offline:0,never:250,disabled:0}});
    if(b.action==='dialin.status')return response({ports:[]});
    if(b.action==='runtime')return response({runtime:[]});
    return response({});});
  await openPluginFixture(h,data);[...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('DTU meter')).click();await settle();await settle();
  h.$('.pl-dialin-row .pl-link').click();await settle();await settle();
  h.t.store.refreshPlugins();await new Promise(r=>setTimeout(r,450));await settle();
  assert.deepEqual(posted.filter(b=>b.action==='list').at(-1),{action:'list',view:'catalog',runtimeData:['m0']});
  const before=posted.length;
  h.t.store.pluginData({ids:['m7','m9']});await new Promise(r=>setTimeout(r,350));await settle();
  assert.equal(posted.slice(before).filter(b=>b.action==='runtime').length,0,'devices not on screen are not fetched');
  h.t.store.pluginData({ids:['m7','m0']});await new Promise(r=>setTimeout(r,350));await settle();
  assert.deepEqual(posted.slice(before).filter(b=>b.action==='runtime').map(b=>b.ids),[['m0']]);
 }finally{h.close();}
});
test("Large plugin detail refreshes over 200 devices and combines pending reading events",async()=>{
  const h=await harness();try{
    const pkg=packageFixture('meter'),data=pluginData([pkg]),posted=[];
    const id=n=>'d'+n;
    for(let n=1;n<=201;n++){
      data.instances.push({id:id(n),plugin:pkg.id,name:'Meter '+n,enabled:true,config:{}});
      data.runtime.push({id:id(n),phase:'running',runtimeGeneration:id(n),connectedChannels:1,data:{ok:true,channels:[{key:'temp',value:n}]}});
    }
    h.routes.set('POST /api/plugins',opts=>{
      const body=JSON.parse(opts.body);posted.push(body);
      if(body.action==='runtime')return response({runtime:data.runtime.filter(row=>body.ids.includes(row.id))});
      return response({...data,runtime:data.runtime.map(row=>body.runtimeData.includes(row.id)?row:{...row,data:{ok:true}})});
    });
    await openPluginFixture(h,data);h.$('.pl-row').click();
    const wait=async ms=>{await new Promise(r=>setTimeout(r,ms));await settle();};
    await wait(400);
    assert.deepEqual(posted.filter(b=>b.action==='runtime').map(b=>b.ids.length),[200,1]);
    assert.deepEqual(posted.at(-1).ids,[id(201)]);
    const last=[...h.w.document.querySelectorAll('.pl-instance')].at(-1);
    assert.match(last.textContent,/Meter 201/);assert.equal(last.querySelector('.pl-status').textContent,'采集中');
    h.t.store.refreshPlugins();await wait(450);
    assert.equal(posted.find(b=>b.action==='list').runtimeData.length,200);
    assert.equal(last.querySelector('.pl-status').textContent,'采集中');
    await wait(350);
    assert.deepEqual(posted.at(-1).ids,[id(201)]);
    const count=posted.length;
    h.t.store.pluginData({ids:[id(1)]});h.t.store.pluginData({ids:[id(201)]});
    await wait(350);
    assert.deepEqual(posted.slice(count).map(b=>b.ids),[[id(1),id(201)]]);
  }finally{h.close();}
});
test("MQTT platform control: the device row lists commands and results; rules name a writable point, show the command to send and the reply",async()=>{
 const h=await harness();try{
  const schema={type:'object',properties:{controls:{type:'array',title:'平台控制',format:'mqtt-controls',items:{type:'object'}}}};
  const uplink={...packageFixture('uplink','Platform uplink'),runtime:'native',protocol:'mqtt-client',configSchema:schema,publications:[],subscriptions:[],tools:[{name:'read_status'}]};
  const boiler={...packageFixture('boiler','Boiler MQTT'),runtime:'native',protocol:'mqtt-client',points:[{key:'temp',name:'Water temperature'},{key:'setpoint',name:'Setpoint',writable:true},{key:'run',name:'Running',type:'bool',writable:true}]};
  const meter={...packageFixture('meter','Read-only meter'),runtime:'native',protocol:'modbus-tcp',points:[{key:'kwh',name:'Energy'}]};
  const rule={key:'boiler_setpoint',name:'Setpoint',instanceId:'boiler-1',point:'setpoint',topic:'plant/${gateway}/boiler/set',qos:1,valuePath:'data.value',match:{path:'cmd',equals:'set'},
              min:30,max:90,idPath:'id',timePath:'ts',maxAgeSeconds:30,replyTopic:'plant/${gateway}/boiler/reply',replyQos:1,replyTemplate:'{"id": "${id}", "result": "${result}", "value": ${value}}'};
  const data=pluginData([uplink,boiler,meter]);data.gateway='gw-test';
  data.instances=[{id:'uplink-1',plugin:'uplink',name:'Platform',enabled:true,config:{controls:[rule]}},{id:'boiler-1',plugin:'boiler',name:'1 号锅炉',enabled:true},{id:'meter-1',plugin:'meter',name:'Meter',enabled:true}];
  data.runtime=[{id:'boiler-1',phase:'running',data:{protocol:'mqtt-client',ok:true,channels:[{key:'setpoint',value:65,quality:'good',writable:true},{key:'run',value:true,quality:'good',writable:true}]}},
    {id:'uplink-1',phase:'running',data:{protocol:'mqtt-client',ok:true,controls:{rules:1,topics:1,received:3,executed:1,pending:0,log:[
      {atMs:Date.now(),rule:'Setpoint',point:'setpoint',value:63,result:'busy',reason:'设备上一个写入还没有完成',id:'c2',replied:true},
      {atMs:Date.now()-5000,rule:'Setpoint',point:'setpoint',value:62,result:'ok',id:'c1',replied:true}]}}}];
  let saved;
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);
    if(b.action==='variables')return response({points:[{key:'temp',name:'Water temperature',writable:false},{key:'setpoint',name:'Setpoint',writable:true},{key:'run',name:'Running',type:'bool',writable:true}],total:3,nextOffset:null});
    if(b.action==='instance.save'){saved=b;return response({id:'uplink-1'});}
    return response({});});
  await openPluginFixture(h,data);[...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('Platform uplink')).click();
  h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));
  const box=[...h.w.document.querySelectorAll('.pl-report-status')].find(b=>b.textContent.includes('平台控制'));assert.ok(box&&!box.hidden);
  assert.equal(box.querySelector('.pl-field-help').textContent,'1 条规则，已收到 3 条命令，执行成功 1 条');
  const cells=[...box.querySelectorAll('tbody tr')].map(r=>[...r.cells].slice(1).map(c=>c.textContent));
  assert.deepEqual(cells,[['Setpoint · setpoint','63','设备忙','设备上一个写入还没有完成 · 请求号 c2'],['Setpoint · setpoint','62','已执行','请求号 c1']]);
  [...h.w.document.querySelectorAll('.pl-instance .pl-actions button')].find(b=>b.textContent==='配置').click();await settle();
  const group=h.$('.pl-mqtt-controls');assert.ok(group);
  const cards=()=>[...group.querySelectorAll('fieldset.pl-report')];
  let card=cards()[0];const previews=()=>[...card.querySelectorAll('.pl-report-preview')].map(p=>p.textContent);
  const [command,answer]=previews(),sent=JSON.parse(command.split('\n')[1]);
  assert.equal(command.split('\n')[0],'plant/gw-test/boiler/set');
  assert.deepEqual({id:sent.id,cmd:sent.cmd,value:sent.data.value,fresh:Math.abs(sent.ts-Date.now())<60000},{id:'c1',cmd:'set',value:60,fresh:true},'the middle of the allowed range');
  assert.equal(answer,'plant/gw-test/boiler/reply\n{"id": "c1", "result": "ok", "value": 60}');
  // Add a rule: only devices with writable points, and only their writable points.
  [...group.querySelectorAll('button')].find(b=>b.textContent==='添加控制').click();await settle();await loadLibraryStyles(h);await settle();
  const picks=[...h.w.document.querySelectorAll('.pl-pick-row')].map(r=>r.querySelector('.lib-file-title').textContent);assert.deepEqual(picks,['1 号锅炉']);
  h.$('.pl-pick-row').click();await settle();await settle();
  card=cards()[1];const fieldOf=t=>[...card.querySelectorAll('.pl-field')].find(f=>f.querySelector('span')?.textContent===t).querySelector('input,select,textarea');
  assert.deepEqual([...fieldOf('点位').options].map(o=>o.value),['setpoint','run']);
  assert.equal(fieldOf('控制主题').value,'gateway/${gateway}/boiler/set');assert.equal(fieldOf('回执主题').value,'gateway/${gateway}/boiler/reply');
  fieldOf('点位').value='run';fieldOf('点位').dispatchEvent(new h.w.Event('change'));
  assert.equal(fieldOf('名称').value,'Running');assert.equal(fieldOf('值字段').value,'run');assert.equal(fieldOf('最小值（可选）').disabled,true);
  assert.deepEqual(JSON.parse(previews()[0].split('\n')[1]),{id:'c1',run:false},'on/off: the opposite of the current reading');
  fieldOf('点位').value='setpoint';fieldOf('点位').dispatchEvent(new h.w.Event('change'));
  fieldOf('最小值（可选）').value='10';fieldOf('最大值（可选）').value='5';fieldOf('最大值（可选）').dispatchEvent(new h.w.Event('input'));
  assert.equal(fieldOf('回执模板').validationMessage,'最小值不能大于最大值');
  fieldOf('最大值（可选）').value='95';fieldOf('最大值（可选）').dispatchEvent(new h.w.Event('input'));assert.equal(fieldOf('回执模板').validationMessage,'');
  fieldOf('回执模板').value='{"id": "${id}", "x": "${nope}"}';fieldOf('回执模板').dispatchEvent(new h.w.Event('input'));
  assert.equal(fieldOf('回执模板').validationMessage,'回执模板里的占位符无效：${nope}');
  fieldOf('回执模板').value='{"id": "${id}", "result": "${result}"}';fieldOf('回执模板').dispatchEvent(new h.w.Event('input'));
  h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.deepEqual(saved.config.controls[0],rule);
  assert.deepEqual(saved.config.controls[1],{key:'boiler_setpoint_2',name:'Setpoint',instanceId:'boiler-1',point:'setpoint',topic:'gateway/${gateway}/boiler/set',qos:1,valuePath:'setpoint',
    min:10,max:95,idPath:'id',replyTopic:'gateway/${gateway}/boiler/reply',replyQos:1,replyTemplate:'{"id": "${id}", "result": "${result}"}'});
 }finally{h.close();}
});
test("MQTT reports: device row shows what was sent and waits on disk; the editor picks a device, fills a template from its points and previews live readings",async()=>{
 const h=await harness();try{
  const reportsSchema={type:'object',properties:{reports:{type:'array',title:'数据上报',format:'mqtt-reports',items:{type:'object'}},spoolMb:{type:'integer',title:'断线缓存（MB）',minimum:8,maximum:1024,default:64}}};
  const uplink={...packageFixture('uplink','Platform uplink'),runtime:'native',protocol:'mqtt-client',configSchema:reportsSchema,publications:[],subscriptions:[],tools:[{name:'read_status'}]};
  const boiler={...packageFixture('boiler','Boiler MQTT'),runtime:'native',protocol:'mqtt-client',points:[{key:'temp',name:'Water temperature',unit:'℃'},{key:'running',name:'Running',type:'bool'}]};
  const report={key:'boiler',name:'1 号锅炉',instanceId:'boiler-1',points:['temp'],topic:'plant/${gateway}/boiler',qos:1,interval:30,template:'{"dev": "${device}", "t": ${temp}}'};
  const data=pluginData([uplink,boiler]);data.gateway='gw-test';
  data.instances=[{id:'uplink-1',plugin:'uplink',name:'Platform',enabled:true,config:{reports:[report],spoolMb:32}},{id:'boiler-1',plugin:'boiler',name:'1 号锅炉',enabled:true}];
  data.runtime=[{id:'boiler-1',phase:'running',data:{protocol:'mqtt-client',ok:true,channels:[{key:'temp',value:61.5,quality:'good'},{key:'running',value:true,quality:'good'}]}},
    {id:'uplink-1',phase:'running',data:{protocol:'mqtt-client',ok:true,state:'online',reports:[{key:'boiler',name:'1 号锅炉',topic:'plant/${gateway}/boiler',lastMs:Date.now(),result:'broker_acknowledged',sent:12,cached:3}],
      spool:{messages:3,bytes:900,oldestMs:Date.now()-60000,dropped:0,resending:true,resent:0}}}];
  let saved,catalog=0;
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);
    if(b.action==='variables'){catalog++;return response({points:[{key:'temp',name:'Water temperature',unit:'℃',type:'float64'},{key:'running',name:'Running',type:'bool'}],total:2,nextOffset:null});}
    if(b.action==='instance.save'){saved=b;return response({id:'uplink-1'});}
    return response({});});
  await openPluginFixture(h,data);[...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('Platform uplink')).click();
  h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));
  const status=h.$('.pl-report-status');assert.ok(status&&!status.hidden);
  const cells=[...status.querySelectorAll('tbody td')].map(c=>c.textContent);
  assert.deepEqual([cells[0],cells[1],cells[3],cells[4]],['1 号锅炉','plant/gw-test/boiler','Broker 已确认','12 / 3']);
  assert.match(status.querySelector('.pl-field-help').textContent,/^断线缓存：待补发 3 条（900 B），最早 .+，正在补发$/);
  [...h.w.document.querySelectorAll('.pl-instance .pl-actions button')].find(b=>b.textContent==='配置').click();await settle();
  const group=h.$('.pl-mqtt-reports');assert.ok(group);
  const cards=()=>[...group.querySelectorAll('fieldset.pl-report')];
  let card=cards()[0],template=card.querySelector('textarea');
  assert.equal(template.value,report.template);
  assert.equal(card.querySelector('.pl-report-preview').textContent,'{"dev": "1 号锅炉", "t": 61.5}');
  assert.ok([...card.querySelectorAll('.pl-field-help')].some(n=>n.textContent==='发布到 plant/gw-test/boiler'));
  assert.equal(catalog,1,'the source catalog names the points');
  assert.deepEqual([...card.querySelectorAll('.pl-report-point')].map(n=>[n.textContent,n.querySelector('input').checked]),[['Water temperature · temp',true],['Running · running',false]]);
  assert.match(group.querySelector(':scope > .pl-field-help:last-of-type').textContent,/32 MB 缓存约可保存/);
  // Add a report: the picker lists the other devices that have points, not this one.
  [...group.querySelectorAll('button')].find(b=>b.textContent==='添加上报').click();await settle();await loadLibraryStyles(h);await settle();
  const picks=[...h.w.document.querySelectorAll('.pl-pick-row')];
  assert.deepEqual(picks.map(r=>r.querySelector('.lib-file-title').textContent),['1 号锅炉']);assert.equal(picks[0].disabled,false);
  picks[0].click();await settle();await settle();
  card=cards()[1];template=card.querySelector('textarea');
  assert.equal(template.value,'{\n  "ts": ${timestamp},\n  "temp": ${temp},\n  "running": ${running}\n}');
  const topic=[...card.querySelectorAll('.pl-field')].find(f=>f.textContent.includes('发布主题')).querySelector('input');assert.equal(topic.value,'gateway/${gateway}/boiler_2');
  const running=[...card.querySelectorAll('.pl-report-point')].find(n=>n.textContent.includes('running')).querySelector('input');
  running.checked=false;running.dispatchEvent(new h.w.Event('change'));
  assert.equal(template.value,'{\n  "ts": ${timestamp},\n  "temp": ${temp}\n}','the template follows the points until edited');
  const chip=[...card.querySelectorAll('.pl-chip')].find(c=>c.textContent==='${device}');template.focus();template.setSelectionRange(1,1);chip.click();
  assert.equal(template.value.slice(0,12),'{${device}\n ');
  template.value='{"name": "${device}", "at": "${time}", "temp": ${temp}, "x": ${running}}';template.dispatchEvent(new h.w.Event('input',{bubbles:true}));
  assert.equal(template.validationMessage,'模板里的占位符不是所选点位：${running}');
  template.value='{"name": "${device}", "temp": ${temp}';template.dispatchEvent(new h.w.Event('input',{bubbles:true}));
  assert.equal(template.validationMessage,'模板代入数值后不是有效 JSON');
  template.value='{"name": "${device}", "at": "${time}", "temp": ${temp}}';template.dispatchEvent(new h.w.Event('input',{bubbles:true}));
  assert.equal(template.validationMessage,'');assert.match(card.querySelector('.pl-report-preview').textContent,/^\{"name": "1 号锅炉", "at": "\d{4}-\d\d-\d\dT[\d:.]+Z", "temp": 61\.5\}$/);
  const change=[...card.querySelectorAll('.pl-field')].find(f=>f.textContent.includes('变化时立即发送')).querySelector('input');change.checked=true;change.dispatchEvent(new h.w.Event('change'));
  const form=h.$('.pl-editor form');form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(saved.config.spoolMb,32);
  assert.deepEqual(saved.config.reports[0],{...report,name:'1 号锅炉'});
  assert.deepEqual(saved.config.reports[1],{key:'boiler_2',name:'1 号锅炉',instanceId:'boiler-1',points:['temp'],topic:'gateway/${gateway}/boiler_2',qos:1,interval:60,onChange:true,
    template:'{"name": "${device}", "at": "${time}", "temp": ${temp}}'});
 }finally{h.close();}
});
const modelMeter=()=>({...dialinPackage(),points:[{key:'temp',name:'Temperature',function:3,address:0,type:'int16'},{key:'setpoint',name:'Setpoint',function:3,address:10,type:'uint16',writable:true}]});
test("Model-wide MQTT rules: one report and one control cover a model's devices, previewed with an online device; the device row counts devices and names them",async()=>{
 const h=await harness();try{
  const schema={type:'object',properties:{reports:{type:'array',title:'数据上报',format:'mqtt-reports',items:{type:'object'}},controls:{type:'array',title:'平台控制',format:'mqtt-controls',items:{type:'object'}}}};
  const uplink={...packageFixture('uplink','Platform uplink'),runtime:'native',protocol:'mqtt-client',configSchema:schema,publications:[],subscriptions:[],tools:[{name:'read_status'}]};
  const single={...packageFixture('boiler','Boiler MQTT'),runtime:'native',protocol:'mqtt-client',points:[{key:'setpoint',name:'Setpoint',writable:true}]};
  const report={key:'fleet',name:'Fleet',model:'meter',points:['temp'],topic:'plant/${gateway}/${registration}/${unit}',qos:1,interval:10,template:'{"t": ${temp}, "unit": ${unit}, "d": "${device}"}'};
  const data=pluginData([uplink,modelMeter(),single]);data.gateway='gw-test';
  data.instances=[{id:'uplink-1',plugin:'uplink',name:'Platform',enabled:true,config:{reports:[report],controls:[]}},{id:'boiler-1',plugin:'boiler',name:'Boiler',enabled:true},...dialinDevices(3)];
  data.instances[3].config.unitId=7;
  data.runtime=[{id:'m1',plugin:'meter',phase:'running',data:{protocol:'modbus-dialin',ok:true,connection:{state:'online',peer:'10.0.0.5:4000'}}},
    {id:'uplink-1',phase:'running',data:{protocol:'mqtt-client',ok:true,state:'online',
      reports:[{key:'fleet',name:'Fleet',model:'meter',devices:3,online:1,perMinute:6,warning:'设备“A”和“B”的上报主题相同',topic:report.topic,lastMs:Date.now(),result:'broker_acknowledged',sent:40,cached:0}],spool:{messages:0,bytes:0},
      controls:{rules:1,topics:1,received:1,executed:1,pending:0,log:[{atMs:Date.now(),rule:'Fleet set',device:'Meter 1',point:'setpoint',value:30,result:'ok',id:'c9',replied:true}]}}}];
  let saved;const fetched=[];
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);
    if(b.action==='runtime'){fetched.push(b.ids);return response({runtime:[{id:b.ids[0],plugin:'meter',phase:'running',data:{protocol:'modbus-dialin',ok:true,connection:{state:'online'},
      channels:[{key:'temp',value:215,quality:'good'},{key:'setpoint',value:30,quality:'good'}]}}]});}
    if(b.action==='instance.save'){saved=b;return response({id:'uplink-1'});}
    return response({});});
  await openPluginFixture(h,data);[...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('Platform uplink')).click();
  h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));
  const status=h.$('.pl-report-status');assert.equal(status.querySelector('tbody td').textContent,'Fleet · 1 / 3 台在线，每分钟 6 条');
  assert.match(status.querySelectorAll('tbody td')[3].textContent,/ · 设备“A”和“B”的上报主题相同$/);
  const control=[...h.w.document.querySelectorAll('.pl-report-status')].find(b=>b.textContent.includes('平台控制'));
  assert.equal(control.querySelectorAll('tbody td')[1].textContent,'Fleet set · Meter 1 · setpoint');
  [...h.w.document.querySelectorAll('.pl-instance .pl-actions button')].find(b=>b.textContent==='配置').click();await settle();await settle();
  const reports=h.$('.pl-mqtt-reports');let card=reports.querySelector('fieldset.pl-report');
  assert.equal(card.querySelector('legend').textContent,'DTU meter');assert.equal(card.querySelector('.pl-report-source').textContent,'整个型号 · 3 台设备，每台一条消息');
  assert.deepEqual(fetched.filter(ids=>ids.includes('m1')),[['m1']],'the online device renders the preview');
  assert.equal(card.querySelector('.pl-report-preview').textContent,'{"t": 215, "unit": 7, "d": "Meter 1"}');
  const helps=()=>[...card.querySelectorAll('.pl-field-help')].map(n=>n.textContent);
  assert.ok(helps().includes('发布到 plant/gw-test/DEV-0001/7 · 例如 Meter 1'),helps());
  assert.ok(helps().some(t=>/^3 台设备，每秒约 0\.3 条，定时发送每天约 [\d.]+ (KB|MB)$/.test(t)),helps());
  assert.ok(['${deviceId}','${registration}','${unit}'].every(t=>[...card.querySelectorAll('.pl-chip')].some(c=>c.textContent===t)));
  const topicOf=c=>[...c.querySelectorAll('.pl-field')].find(f=>f.querySelector('span')?.textContent==='发布主题').querySelector('input');
  topicOf(card).value='plant/${gateway}/data';topicOf(card).dispatchEvent(new h.w.Event('input'));
  assert.equal(card.querySelector('textarea').validationMessage,'按型号上报的主题须能区分设备：带 ${deviceId}、${registration} 或 ${device}，例如 ${registration}/${unit}');
  topicOf(card).value='plant/${gateway}/${unit}';topicOf(card).dispatchEvent(new h.w.Event('input'));   /* the unit alone repeats across DTUs */
  assert.equal(card.querySelector('textarea').validationMessage,'按型号上报的主题须能区分设备：带 ${deviceId}、${registration} 或 ${device}，例如 ${registration}/${unit}');
  topicOf(card).value=report.topic;topicOf(card).dispatchEvent(new h.w.Event('input'));assert.equal(card.querySelector('textarea').validationMessage,'');
  // Add a report for a model: only Modbus RTU over TCP models with devices are offered.
  [...reports.querySelectorAll('button')].find(b=>b.textContent==='按型号添加上报').click();await settle();await loadLibraryStyles(h);await settle();
  let picks=[...h.w.document.querySelectorAll('.pl-pick-row')];
  assert.deepEqual(picks.map(r=>[r.querySelector('.lib-file-title').textContent,r.querySelector('.lib-file-description').textContent]),[['DTU meter','3 台设备 · Modbus RTU over TCP']]);
  picks[0].click();await settle();await settle();
  card=[...reports.querySelectorAll('fieldset.pl-report')][1];assert.equal(topicOf(card).value,'gateway/${gateway}/meter/${registration}/${unit}');
  // Add a control for a model: the writable points, the device on whole topic levels or in message fields.
  const controls=h.$('.pl-mqtt-controls');
  [...controls.querySelectorAll('button')].find(b=>b.textContent==='按型号添加控制').click();await settle();await settle();
  picks=[...h.w.document.querySelectorAll('.pl-pick-row')];assert.deepEqual(picks.map(r=>r.querySelector('.lib-file-title').textContent),['DTU meter']);
  picks[0].click();await settle();await settle();
  const rule=controls.querySelector('fieldset.pl-report'),fieldOf=t=>[...rule.querySelectorAll('.pl-field')].find(f=>f.querySelector('span')?.textContent===t).querySelector('input,select,textarea');
  assert.deepEqual([...fieldOf('点位').options].map(o=>o.value),['setpoint']);
  assert.equal(rule.querySelector('.pl-report-source').textContent,'整个型号 · 3 台设备，命令按注册包和站号找到设备');
  assert.equal(fieldOf('控制主题').value,'gateway/${gateway}/meter/${registration}/${unit}/set');
  const [command,answer]=[...rule.querySelectorAll('.pl-report-preview')].map(p=>p.textContent);
  assert.equal(command.split('\n')[0],'gateway/gw-test/meter/DEV-0001/7/set');
  assert.equal(answer.split('\n')[0],'gateway/gw-test/meter/DEV-0001/7/reply');assert.match(answer,/"registration": "DEV-0001", "unit": 7, "point": "setpoint"/);
  fieldOf('控制主题').value='plant/${gateway}/x${registration}/set';fieldOf('控制主题').dispatchEvent(new h.w.Event('input'));
  assert.equal(fieldOf('回执模板').validationMessage,'设备占位符须单独占一级主题，例如 …/${registration}/${unit}/set');
  fieldOf('控制主题').value='plant/${gateway}/set';fieldOf('控制主题').dispatchEvent(new h.w.Event('input'));
  assert.equal(fieldOf('回执模板').validationMessage,'按型号控制须在控制主题里放设备占位符，或填写设备所在的消息字段');
  fieldOf('注册包字段（可选）').value='dtu';fieldOf('站号字段（可选）').value='slave';fieldOf('站号字段（可选）').dispatchEvent(new h.w.Event('input'));
  assert.equal(fieldOf('回执模板').validationMessage,'');
  assert.deepEqual(JSON.parse(rule.querySelector('.pl-report-preview').textContent.split('\n')[1]),{id:'c1',dtu:'DEV-0001',slave:7,setpoint:1},'the command names the device in its fields');
  h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.deepEqual(saved.config.reports.map(r=>[r.model,r.instanceId,r.topic]),[['meter',undefined,report.topic],['meter',undefined,'gateway/${gateway}/meter/${registration}/${unit}']]);
  const sent=saved.config.controls[0];
  assert.deepEqual([sent.model,sent.instanceId,sent.point,sent.topic,sent.devicePaths],['meter',undefined,'setpoint','plant/${gateway}/set',{registration:'dtu',unit:'slave'}]);
 }finally{h.close();}
});
test("dial-in filters discard stale lists and batch previews, including during search debounce",async()=>{
 const h=await harness();try{
   const data=pluginData([dialinPackage()]);data.instances=dialinDevices(2);
   const preview=deferred(), oldList=deferred(), posts=[];
   const row=name=>({id:name,name,unitId:1,registration:name,state:"online"});
   const page=names=>response({rows:names.map(row),total:names.length,counts:{all:2,online:1}});
   let holdList=false;
   h.routes.set("POST /api/plugins",opts=>{
     const req=JSON.parse(opts.body);posts.push(req);
     if(req.action==="instances.query")return holdList&&!req.state?oldList.promise:page(req.state?["online-meter"]:["online-meter","offline-meter"]);
     if(req.action==="dialin.status")return response({ports:[]});
     if(req.action==="instances.history"&&req.dryRun)return !req.q?preview.promise:response({selected:1,changing:1});
     if(req.action==="instances.history")return response({selected:1,changed:1});
     return response({});
   });
   await openPluginFixture(h,data);h.$(".pl-row").click();await settle();
   const bar=h.$(".pl-dialin-bar"), filter=bar.querySelector("select"), search=bar.querySelector("input");
   const button=(parent,title)=>[...parent.querySelectorAll("button")].find(b=>b.textContent===title);
   const change=value=>{filter.value=value;filter.dispatchEvent(new h.w.Event("change"));};
   button(bar,"停止记录").click();
   holdList=true;change("");change("online");await settle();
   oldList.resolve(page(["online-meter","offline-meter"]));preview.resolve(response({selected:2,changing:2}));await settle();
   assert.equal(h.$("dialog.pl-confirm"),null);
   assert.deepEqual([...h.w.document.querySelectorAll(".pl-dialin-row .pl-link")].map(n=>n.textContent),["online-meter"]);
   assert.equal(h.$(".pl-dialin-status").textContent,"第 1–1 台，共 1 台");
   search.value="meter";search.dispatchEvent(new h.w.Event("input"));
   button(bar,"停止记录").click();await settle();
   const dialog=h.$("dialog.pl-confirm");
   assert.match(dialog.querySelector(".pl-muted").textContent,/“meter” · 在线/);
   button(dialog,"确认停止").click();await settle();
   assert.deepEqual(posts.filter(r=>r.action==="instances.history"&&!r.dryRun),
     [{action:"instances.history",plugin:"meter",q:"meter",state:"online",enabled:false}]);
 }finally{h.close();}
});
test("Model history: the filtered devices of a model switch history together after a look at what it costs",async()=>{
 const h=await harness();try{
  const data=pluginData([dialinPackage()]);data.instances=dialinDevices(120);const posted=[];
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);posted.push(b);
    if(b.action==='instances.query')return response({rows:[{id:'m1',name:'Meter 1',plugin:'meter',enabled:true,history:true,unitId:1,port:1502,registration:'DEV-0001',heartbeat:'',state:'never',peer:'',sinceMs:0,publishedAt:0,lastDataMs:0,phase:'running',error:''},
      {id:'m10',name:'Meter 10',plugin:'meter',enabled:true,history:false,unitId:1,port:1502,registration:'DEV-0010',heartbeat:'',state:'never',peer:'',sinceMs:0,publishedAt:0,lastDataMs:0,phase:'running',error:''}],
      total:2,offset:0,counts:{all:120,online:0,offline:0,never:120,disabled:0}});
    if(b.action==='dialin.status')return response({ports:[]});
    if(b.action==='instances.history'&&b.dryRun)return response({selected:11,changing:b.enabled?9:2,estimate:{ready:true,quotaMb:512,recordingPoints:20,
      before:{bytesPerDay:2*1048576,rawDays:30},after:{bytesPerDay:9*1048576,rawDays:5}}});
    if(b.action==='instances.history')return response({selected:11,changed:b.enabled?9:2});
    return response({});});
  await openPluginFixture(h,data);[...h.w.document.querySelectorAll('.pl-row')].find(r=>r.textContent.includes('DTU meter')).click();await settle();await settle();
  assert.deepEqual([...h.w.document.querySelectorAll('.pl-dialin-row')].map(r=>r.cells[0].textContent),['Meter 1记录历史','Meter 10'],'the table shows which devices record');
  const search=h.$('.pl-dialin-bar input');search.value='meter 1';search.dispatchEvent(new h.w.Event('input'));await new Promise(r=>setTimeout(r,320));await settle();
  [...h.w.document.querySelectorAll('.pl-dialin-bar button')].find(b=>b.textContent==='记录历史').click();await settle();
  assert.deepEqual(posted.at(-1),{action:'instances.history',plugin:'meter',q:'meter 1',state:'',enabled:true,dryRun:true});
  let dialog=h.$('dialog.pl-confirm');assert.equal(dialog.querySelector('h2').textContent,'记录这些设备的历史');
  const lines=[...dialog.querySelectorAll('.pl-muted')].map(n=>n.textContent);
  assert.deepEqual(lines.slice(0,2),['范围：当前筛选出的设备（“meter 1”），共 11 台。','将为 9 台设备打开记录历史；另外 2 台已经在记录。']);
  assert.match(lines[2],/^开启后设备历史每天约写入 9(\.0)? MB（现在 2(\.0)? MB），原始数据预计约可保留 5 天（现在约 30 天）。$/);
  assert.equal(lines[3],'原始数据保留不到一周。建议只给关键设备打开，其余设备的长期数据按型号上报到平台保存。');
  [...dialog.querySelectorAll('button')].find(b=>b.textContent==='确认打开').click();await settle();await settle();
  assert.deepEqual(posted.filter(b=>b.action==='instances.history').at(-1),{action:'instances.history',plugin:'meter',q:'meter 1',state:'',enabled:true});
  assert.equal(h.$('dialog.pl-confirm'),null);assert.ok([...h.w.document.querySelectorAll('.pl-feedback,[role=status]')].some(n=>n.textContent==='已为 9 台设备打开记录历史'));
  [...h.w.document.querySelectorAll('.pl-dialin-bar button')].find(b=>b.textContent==='停止记录').click();await settle();
  dialog=h.$('dialog.pl-confirm');assert.equal(dialog.querySelector('h2').textContent,'停止记录这些设备的历史');
  assert.equal(dialog.querySelectorAll('.pl-muted')[1].textContent,'将为 2 台设备停止记录历史，另外 9 台本来就没有记录；已保存的历史保留。');
  [...dialog.querySelectorAll('button')].find(b=>b.textContent==='取消').click();await settle();
  assert.equal(h.$('dialog.pl-confirm'),null);assert.equal(posted.filter(b=>b.action==='instances.history'&&!b.dryRun).length,1,'cancel sends nothing');
 }finally{h.close();}
});
test("MQTT writes: device row shows its last write, the form follows the readback, a ticked point fills in its template",async()=>{
 const h=await harness();try{
  const points=[{key:'setpoint',name:'Setpoint',unit:'℃',subscription:'telemetry',path:'data.setpoint',scale:0.1,writable:true,publication:'set',template:'{"setpoint": ${value}}',confirmSeconds:5},
                {key:'temp',name:'Temperature',unit:'℃',subscription:'telemetry',path:'data.temp'}];
  const pkg={...packageFixture('boiler','Boiler'),runtime:'native',protocol:'mqtt-client',subscriptions:[{key:'telemetry',name:'Telemetry',topic:'site/boiler/telemetry',qos:0}],
             publications:[{key:'set',name:'Set',topic:'site/boiler/set',qos:1}],points,tools:[{name:'read_status'},{name:'mqtt_publish'},{name:'mqtt_write'}]};
  const data=pluginData([pkg]);data.instances=[{id:'boiler-1',plugin:'boiler',name:'Boiler 1',enabled:true,history:true}];
  data.runtime=[{id:'boiler-1',phase:'running',data:{protocol:'mqtt-client',ok:true,channels:[
    {key:'setpoint',name:'Setpoint',unit:'℃',path:'data.setpoint',value:65,quality:'good',timestampMs:Date.now(),writable:true,writeResult:'not_confirmed',writeValue:95},
    {key:'temp',name:'Temperature',unit:'℃',path:'data.temp',value:62,quality:'good',timestampMs:Date.now(),writable:false}]}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();
  const controls=[...h.w.document.querySelectorAll('.pl-instance .pl-actions > *')].map(c=>c.textContent.trim());
  assert.ok(['写入设备','记录历史','发布消息'].every(t=>controls.includes(t)),controls);   // publishing stays next to the history switch
  h.$('.pl-data').open=true;h.$('.pl-data').dispatchEvent(new h.w.Event('toggle'));
  assert.equal([...h.w.document.querySelectorAll('.pl-channel-table th')].at(-1).textContent,'最近写入');
  const cells=[...h.w.document.querySelectorAll('.pl-channel-table tbody tr')].map(r=>[...r.cells].map(c=>c.textContent));
  assert.equal(cells[0].at(-1),'Broker 已收到，设备未确认执行 · 95 ℃');assert.equal(cells[1].at(-1),'—');
  let reads=0,written,saved;
  h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);
    if(b.tool==='mqtt_write'){written=b.arguments;return response({accepted:true,requestId:7,delivery:'pending_puback'});}
    if(b.tool==='read_status'){reads++;const done=reads>=2;return response({lastWrite:{requestId:7,delivery:done?'device_confirmed':'awaiting_readback',values:[{key:'setpoint',value:72,brokerAcknowledged:true,confirmed:done,readback:done?72:null}]}});}
    if(b.action==='native.save'){saved=b.definition;return response({id:'boiler'});}
    return response({});});
  [...h.w.document.querySelectorAll('.pl-instance .pl-actions button')].find(b=>b.textContent==='写入设备').click();
  let form=h.$('.pl-editor form');const value=form.querySelector('input[type=number]');value.value='72';
  form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.deepEqual(written,{values:[{key:'setpoint',value:72}]});
  const result=form.querySelector('.pl-feedback');assert.equal(result.textContent,'写入 72 ℃ · Broker 已确认，等待设备读回');
  await new Promise(r=>setTimeout(r,650));await settle();
  assert.equal(result.textContent,'写入 72 ℃ · 设备已执行 · 读回 72 ℃');assert.equal(reads,2);
  // Advance just the receipt and API timers. A slow reply from this request
  // and a newer request's receipt must both leave the timeout visible.
  const originalTimer=h.w.setTimeout,originalClear=h.w.clearTimeout;
  const timers=new Map();let nextTimer=-1;
  h.w.setTimeout=(fn,ms,...args)=>{
    if(ms!==500&&ms!==20000)return originalTimer.call(h.w,fn,ms,...args);
    const id=nextTimer--;timers.set(id,{fn,ms});return id;
  };
  h.w.clearTimeout=id=>{if(!timers.delete(id))originalClear.call(h.w,id);};
  const advance=async ms=>{
    for(const [id,timer] of [...timers])if(timer.ms===ms&&timers.delete(id))timer.fn();
    await settle();
  };
  const late=deferred(),oldRoute=h.routes.get('POST /api/plugins');let polls=0;
  h.routes.set('POST /api/plugins',opts=>{
    const body=JSON.parse(opts.body);
    if(body.tool==='mqtt_write')return response({accepted:true,requestId:8,delivery:'pending_puback'});
    if(body.tool!=='read_status')return oldRoute(opts);
    polls++;
    if(polls===1)return response({lastWrite:{requestId:8,delivery:'awaiting_readback',values:[{key:'setpoint',value:72,brokerAcknowledged:true}]}});
    if(polls===2)return response({lastWrite:{requestId:9,delivery:'device_confirmed'}});
    return late.promise;
  });
  try{
    form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    await advance(500);
    assert.equal(result.textContent,'写入 72 ℃ · Broker 已确认，等待设备读回');
    await advance(500);assert.equal(polls,3);
    await advance(20000);
    const expired='未取得本次写入的最终回执 · 请求号 8 · Broker 已确认';
    assert.equal(result.textContent,expired);
    late.resolve(response({lastWrite:{requestId:8,delivery:'device_confirmed'}}));
    await settle();await advance(500);
    assert.equal(result.textContent,expired);assert.equal(polls,3);
  }finally{
    h.w.setTimeout=originalTimer;h.w.clearTimeout=originalClear;h.routes.set('POST /api/plugins',oldRoute);
  }
  [...h.w.document.querySelectorAll('button')].find(b=>b.textContent==='返回设备状态').click();
  h.$('#pl-package-info').click();
  assert.equal([...h.$('.pl-package-management').querySelectorAll('button')].some(b=>b.textContent==='编辑主题'),false);
  [...h.$('.pl-detail-header').querySelectorAll('button')].find(b=>b.textContent==='添加到对话').click();
  assert.equal(h.t.store.resources.get(h.t.store.curThreadId)[0].id,pkg.id);
  // Older chats can still finish a new, uninstalled MQTT draft.
  data.tasks=[{id:'mqtt-draft',goal:'Create MQTT plugin',phase:'review',protocol:'mqtt-client',nativeDraft:{...pkg,id:'new-boiler'}}];
  await openFixtureReview(h,data);
  const advanced=h.$('.pl-review-advanced');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));
  const pointCards=()=>[...h.w.document.querySelectorAll('fieldset.pl-point')].filter(f=>f.querySelector('legend').textContent==='消息点位');
  const pubCards=()=>[...h.w.document.querySelectorAll('fieldset.pl-point')].filter(f=>f.querySelector('legend').textContent==='发布主题');
  const [first,second]=pointCards(),area=first.querySelector('.pl-write');
  assert.equal(area.hidden,false);assert.equal(area.querySelector('select').value,'set');assert.equal(area.querySelector('input').value,'{"setpoint": ${value}}');
  assert.match(area.textContent,/例如写入 50 ℃ 时发送：\{"setpoint": 500\}/);assert.equal(second.querySelector('.pl-write').hidden,true);
  const tick=[...second.querySelectorAll('.pl-field')].find(f=>f.textContent.includes('允许写入')).querySelector('input');tick.checked=true;tick.dispatchEvent(new h.w.Event('change'));
  const to=second.querySelector('.pl-write select'),template=second.querySelector('.pl-write input');
  assert.equal(template.value,'{"temp": ${value}}');assert.equal(to.value,'set');
  const path=[...second.querySelectorAll('.pl-field')].find(f=>f.textContent.includes('字段路径')).querySelector('input');
  path.value='data.target';path.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(template.value,'{"target": ${value}}','the template follows the path until edited');
  to.value='+';to.dispatchEvent(new h.w.Event('change'));
  assert.equal(pubCards().length,2);assert.equal(to.value,'set2');
  const topic=pubCards()[1].querySelectorAll('input')[2];assert.equal(topic.value,'','site/boiler/set is already taken');
  topic.value='site/boiler/cmd';topic.dispatchEvent(new h.w.Event('input',{bubbles:true}));
  form=h.$('.pl-native form');[...form.parentElement.querySelectorAll('button')].find(b=>b.textContent==='保存插件').click();await settle();
  assert.deepEqual(saved.publications.map(p=>p.topic),['site/boiler/set','site/boiler/cmd']);
  assert.deepEqual(saved.points[1],{name:'Temperature',key:'temp',subscription:'telemetry',path:'data.target',type:'float64',unit:'℃',writable:true,publication:'set2',template:'{"target": ${value}}',confirmSeconds:10});
  assert.equal(saved.points[0].template,'{"setpoint": ${value}}');assert.equal(saved.points[0].confirmSeconds,5);
 }finally{h.close();}
});
test("MQTT credentials stay blank on edit and PEM import enters configuration without an upload request",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('mqtt'),runtime:'native',protocol:'mqtt-client',configSchema:{type:'object',required:['caCertificate'],properties:{caCertificate:{type:'string',title:'受信任 CA 证书',format:'certificate-pem',maxLength:16384},password:{type:'string',title:'密码',format:'password',writeOnly:true},clearPassword:{type:'boolean',title:'清除已保存密码',default:false}}}};
  const data=pluginData([pkg]);data.instances=[{id:'mqtt-device',plugin:pkg.id,name:'Line MQTT',enabled:false,config:{passwordSet:true,caCertificate:'old-pem'}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();
  const form=h.$('.pl-editor form'),password=form.querySelector('input[type=password]');assert.equal(password.value,'');assert.equal(password.autocomplete,'new-password');assert.match(form.textContent,/密码已保存/);
  const file=form.querySelector('input[type=file]'),pem='-----BEGIN CERTIFICATE-----\nfixture\n-----END CERTIFICATE-----';
  Object.defineProperty(file,'files',{value:[{size:pem.length,text:async()=>pem,name:'ca.pem'}],configurable:true});file.dispatchEvent(new h.w.Event('change'));await settle();
  assert.equal(form.querySelector('textarea').value,pem);assert.equal(h.calls.filter(c=>/POST \/api\/uploads/.test(c.key)).length,0);
  let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'mqtt-device'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(saved.config.caCertificate,pem);assert.equal(Object.hasOwn(saved.config,'password'),false);assert.equal(saved.config.clearPassword,false);
 }finally{h.close();}
});
test("MQTT Will settings validate byte limits and binary encoding and disable without stale fields",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('mqtt'),runtime:'native',protocol:'mqtt-client',configSchema:{type:'object',properties:{will:{type:'object',format:'mqtt-will'}}}};
  const data=pluginData([pkg]);data.instances=[{id:'mqtt-device',plugin:pkg.id,name:'Line MQTT',enabled:false,config:{will:{enabled:false}}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();
  const form=h.$('.pl-editor form'),will=form.querySelector('.pl-mqtt-will'),enabled=will.querySelector('input[type=checkbox]'),body=will.querySelector('.pl-native-grid'),topic=will.querySelector('input[type=text]'),payload=will.querySelector('textarea'),[encoding,qos]=will.querySelectorAll('select'),retain=will.querySelectorAll('input[type=checkbox]')[1];
  assert.equal(body.hidden,true);assert.equal(topic.disabled,true);assert.equal(form.checkValidity(),true);
  enabled.checked=true;enabled.dispatchEvent(new h.w.Event('change'));assert.equal(body.hidden,false);assert.equal(form.checkValidity(),false);
  topic.value='line/status';topic.dispatchEvent(new h.w.Event('input'));payload.value='offline';payload.dispatchEvent(new h.w.Event('input'));assert.equal(form.checkValidity(),true);
  topic.value='line/+';topic.dispatchEvent(new h.w.Event('input'));assert.equal(form.checkValidity(),false);
  topic.value='温'.repeat(86);topic.dispatchEvent(new h.w.Event('input'));assert.equal(form.checkValidity(),false);
  topic.value='line/status';topic.dispatchEvent(new h.w.Event('input'));payload.value='温'.repeat(2731);payload.dispatchEvent(new h.w.Event('input'));assert.equal(form.checkValidity(),false);
  encoding.value='base64';encoding.dispatchEvent(new h.w.Event('change'));payload.value='YR==';payload.dispatchEvent(new h.w.Event('input'));assert.equal(form.checkValidity(),false);
  payload.value='AP8=';payload.dispatchEvent(new h.w.Event('input'));qos.value='1';retain.checked=true;assert.equal(form.checkValidity(),true);
  let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'mqtt-device'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.deepEqual(saved.config.will,{enabled:true,topic:'line/status',payload:'AP8=',encoding:'base64',qos:1,retain:true});
 }finally{h.close();}
});
test("MQTT saved Will settings round-trip and switching off clears required payload controls",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('mqtt'),runtime:'native',protocol:'mqtt-client',configSchema:{type:'object',properties:{will:{type:'object',format:'mqtt-will'}}}};
  const data=pluginData([pkg]);data.instances=[{id:'mqtt-device',plugin:pkg.id,name:'Line MQTT',enabled:false,config:{will:{enabled:true,topic:'line/status',payload:'offline',encoding:'utf8',qos:1,retain:true}}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();
  const form=h.$('.pl-editor form'),will=form.querySelector('.pl-mqtt-will'),enabled=will.querySelector('input[type=checkbox]');assert.equal(will.querySelector('textarea').value,'offline');assert.equal(form.checkValidity(),true);
  enabled.checked=false;enabled.dispatchEvent(new h.w.Event('change'));assert.equal(form.checkValidity(),true);assert.equal(will.querySelector('.pl-native-grid').hidden,true);
  let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'mqtt-device'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(saved.config.will,{enabled:false});
 }finally{h.close();}
});
test("MQTT status distinguishes authentication and delivery without formatting hidden payloads",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('mqtt'),runtime:'native',protocol:'mqtt-client'},data=pluginData([pkg]);data.instances=[{id:'mqtt-device',plugin:pkg.id,name:'Line MQTT',enabled:true}];
  data.runtime=[{id:'mqtt-device',phase:'running',connectedChannels:1,data:{protocol:'mqtt-client',state:'tls_verifying',tlsAuthenticated:false,mqttConnected:false,subscriptionsConfirmed:0,subscriptionCount:1}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance-title').textContent,/正在验证证书/);
  const disclosure=h.$('.pl-data');disclosure.open=true;disclosure.dispatchEvent(new h.w.Event('toggle'));assert.match(h.$('.pl-channel-table').textContent,/TLS 身份认证尚未通过/);assert.equal(h.$('.pl-output').textContent,'');
  data.runtime[0].data={...data.runtime[0].data,state:'online',tlsAuthenticated:true,mqttConnected:true,subscriptionsConfirmed:1,message:{topic:'line/raw',payload:'AAE=',encoding:'base64',bytes:2,timestamp:1},lastPublish:{key:'cmd',delivery:'uncertain'}};
  h.t.store.refreshPlugins();await new Promise(r=>setTimeout(r,1100));await settle();assert.match(h.$('.pl-instance-title').textContent,/MQTT 已就绪/);assert.match(h.$('.pl-channel-table').textContent,/交付结果不确定/);assert.equal(h.$('.pl-output').textContent,'');
  const raw=h.$('.pl-raw');raw.open=true;raw.dispatchEvent(new h.w.Event('toggle'));assert.match(h.$('.pl-output').textContent,/AAE=/);
 }finally{h.close();}
});

test("MQTT publishing selects a configured topic and reports queue acceptance without claiming delivery",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('mqtt'),runtime:'native',protocol:'mqtt-client',publications:[{key:'status',name:'Line status',topic:'line/status',qos:1}],tools:[{name:'mqtt_publish'}]},data=pluginData([pkg]);
  data.instances=[{id:'mqtt-device',plugin:pkg.id,name:'Line MQTT',enabled:true}];await openPluginFixture(h,data);h.$('.pl-row').click();
  [...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='发布消息').click();
  const form=h.$('.pl-editor form');assert.match(form.querySelector('select').textContent,/Line status.*line\/status/);assert.doesNotMatch(form.textContent,/mqtt_publish|packetId/);
  form.querySelector('textarea').value='hello';let submitted;h.routes.set('POST /api/plugins',opts=>{submitted=JSON.parse(opts.body);return response({accepted:true,delivery:'pending_puback'});});
  form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(submitted.arguments,{key:'status',payload:'hello',encoding:'utf8'});
  assert.match(form.textContent,/消息已排队，等待 Broker 确认/);assert.doesNotMatch(form.querySelector('.pl-feedback').textContent,/发送成功|已执行/);
 }finally{h.close();}
});

function brokerSchema(){return {type:'object',required:['certificate','accounts'],properties:{listenAddress:{type:'string',title:'监听 IP',default:'127.0.0.1'},port:{type:'integer',title:'TLS 端口',default:8883},maxConnections:{type:'integer',title:'连接上限',default:256},certificate:{type:'string',title:'服务器证书链',format:'certificate-pem',maxLength:32768},privateKey:{type:'string',title:'服务器私钥',format:'private-key-pem',writeOnly:true,maxLength:6144},accounts:{type:'array',format:'broker-accounts'}}};}
test("Broker manual configuration remains available as an explicit alternative",async()=>{
 const h=await harness({state:'dead'});try{
  const pkg={...packageFixture('broker-manual'),runtime:'native',protocol:'mqtt-broker',configSchema:brokerSchema()},data=pluginData([pkg]);data.protocols=[{id:'mqtt-broker',configSchema:brokerSchema()}];await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='继续配置').click();
  assert.equal(h.$('.pl-editor h1').textContent,'添加服务');assert.equal(h.$('.pl-editor input[type=password]').required,true);assert.match(h.$('.pl-editor').textContent,/重启服务后清空/);assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,0);
 }finally{h.close();}
});
test("Broker account cards and private key stay blank on edit; saving preserves secrets and changing a username requires a password",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('broker'),runtime:'native',protocol:'mqtt-broker',configSchema:brokerSchema()},data=pluginData([pkg]);
  data.instances=[{id:'service',plugin:pkg.id,name:'Local Broker',enabled:false,config:{certificate:'saved-certificate',privateKeySet:true,accounts:[{username:'line',passwordSet:true,clientPrefix:'device-',publishPrefix:'line/',subscribePrefix:'line/'}]}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();
  const form=h.$('.pl-editor form'),texts=form.querySelectorAll('textarea'),password=form.querySelector('input[type=password]');assert.equal(texts.length,2);assert.equal(texts[1].value,'');assert.equal(texts[1].required,false);assert.equal(password.value,'');assert.equal(password.required,false);
  assert.equal(form.querySelectorAll('textarea').length,2,'accounts have cards, not a JSON editor');const user=[...form.querySelectorAll('input')].find(n=>n.value==='line');user.value='new-line';user.dispatchEvent(new h.w.Event('input'));assert.equal(password.required,true);user.value='line';user.dispatchEvent(new h.w.Event('input'));assert.equal(password.required,false);
  let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'service'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
  assert.equal(Object.hasOwn(saved.config,'privateKey'),false);assert.equal(Object.hasOwn(saved.config.accounts[0],'password'),false);assert.equal(saved.config.accounts[0].clientPrefix,'device-');
 }finally{h.close();}
});
test("Broker service state and online counters remain visible without formatting hidden data",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('broker'),runtime:'native',protocol:'mqtt-broker'},data=pluginData([pkg]);data.instances=[{id:'service',plugin:pkg.id,name:'Local Broker',enabled:true}];
  data.runtime=[{id:'service',phase:'running',data:{protocol:'mqtt-broker',state:'listening',listenAddress:'127.0.0.1',port:8883,maxConnections:256,connections:24,sessions:28,subscriptions:32,queued:3,published:80,delivered:100}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance-title').textContent,/服务运行中/);assert.match(h.$('.pl-instance > .pl-muted').textContent,/在线连接 24 \/ 256/);assert.equal(h.$('.pl-output').textContent,'');
  const disclosure=h.$('.pl-data');disclosure.open=true;disclosure.dispatchEvent(new h.w.Event('toggle'));assert.match(h.$('.pl-channel-table').textContent,/会话数量28/);assert.match(h.$('.pl-channel-table').textContent,/排队消息3/);assert.equal(h.$('.pl-output').textContent,'');
  assert.equal([...h.$('.pl-editor').querySelectorAll('button')].some(b=>b.textContent==='编辑点位'),false);
 }finally{h.close();}
});

function modbusServerSchema(){return {type:'object',required:['listenAddress','port','unitId','maxConnections','idleTimeoutSec','allowedClients','mappings'],properties:{
 listenAddress:{type:'string',title:'监听 IPv4',default:'127.0.0.1'},port:{type:'integer',title:'端口',default:502},unitId:{type:'integer',title:'站号 / Unit ID',default:1},
 maxConnections:{type:'integer',title:'连接上限',default:64},idleTimeoutSec:{type:'integer',title:'空闲超时（秒）',default:60},allowedClients:{type:'array',title:'允许访问的客户端',format:'cidr-list',default:['127.0.0.1/32']},mappings:{type:'array',format:'modbus-mappings'}}};}
function rtuSlaveSchema(){return {type:'object',properties:{path:{type:'string',title:'串口',format:'serial-port'},baud:{type:'integer',title:'波特率',enum:[9600,19200,115200],default:9600},parity:{type:'string',title:'校验',enum:['even','odd','none'],default:'even'},stopBits:{type:'integer',title:'停止位',enum:[1,2],default:1},rs485:{type:'boolean',title:'内核 RS485 方向控制',default:false},unitId:{type:'integer',title:'站号 / Unit ID',default:1},mappings:{type:'array',format:'modbus-mappings'}}};}
test("RTU Slave advanced configuration retains COM defaults and shared mapping cards",async()=>{
 const h=await harness({state:'dead'});try{
  const pkg={...packageFixture('rtu-manual'),runtime:'native',protocol:'modbus-rtu-slave',configSchema:rtuSlaveSchema()},data=pluginData([pkg]);data.protocols=[{id:'modbus-rtu-slave',configSchema:rtuSlaveSchema()}];await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='继续配置').click();
  const form=h.$('.pl-editor form');assert.equal(h.$('.pl-editor h1').textContent,'添加服务');assert.equal(modbusField(form,'校验').selectedOptions[0].textContent,'even');assert.equal(modbusField(form,'停止位').selectedOptions[0].textContent,'1');assert.equal(modbusField(form,'内核 RS485 方向控制').checked,false);assert.equal(modbusField(form,'保存后启动').checked,false);assert.equal(form.querySelectorAll('.pl-point').length,1);
  assert.match(form.textContent,/串口由本服务独占/);assert.equal(form.textContent.includes('监听 IPv4'),false);assert.equal(form.textContent.includes('允许访问的客户端'),false);assert.ok([...form.querySelectorAll('button')].some(b=>b.textContent==='校验串口与映射'));
 }finally{h.close();}
});
test("RTU Slave status exposes CRC and broadcast diagnostics and local value tools",async()=>{
 const h=await harness();try{
  const point=localModbusMapping(),pkg={...packageFixture('rtu-service'),runtime:'native',protocol:'modbus-rtu-slave'},data=pluginData([pkg]);data.instances=[{id:'serial',plugin:pkg.id,name:'Serial registers',enabled:true,config:{mappings:[point]}}];
  data.runtime=[{id:'serial',phase:'running',data:{protocol:'modbus-rtu-slave',state:'listening',path:'COM2',baud:9600,requests:12,writes:3,exceptions:1,crcErrors:2,broadcasts:4,channels:[{...point,value:23,quality:'good',writeResult:'applied_local'}]}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance > .pl-muted').textContent,/请求次数 12.*CRC 2.*广播次数 4/);
  assert.ok([...h.$('.pl-instance').querySelectorAll('button')].some(b=>b.textContent==='更新本地值'));
  const disclosure=h.$('.pl-instance > details');disclosure.open=true;disclosure.dispatchEvent(new h.w.Event('toggle'));assert.match(disclosure.textContent,/Temperature.*有效/);
 }finally{h.close();}
});
const localModbusMapping=(overrides={})=>({key:'temperature',name:'Temperature',unit:'C',area:'holding',address:0,type:'uint16',byteOrder:'AB',source:'local',initial:23,writable:true,...overrides});
function modbusField(parent,title){const field=[...parent.querySelectorAll('.pl-field')].find(n=>n.firstElementChild.textContent===title);assert.ok(field,title);return field.querySelector('input,select,textarea');}
async function openModbusForm(h,mappings=[localModbusMapping()],extra={}){
 const pkg={...packageFixture('modbus-service'),runtime:'native',protocol:'modbus-tcp-server',configSchema:modbusServerSchema()},data=pluginData([pkg]);
 data.instances=[{id:'modbus-instance',plugin:pkg.id,name:'Data service',enabled:false,config:{listenAddress:'127.0.0.1',port:1502,unitId:1,maxConnections:64,idleTimeoutSec:60,allowedClients:['127.0.0.1/32'],mappings}},...(extra.instances||[])];data.runtime=extra.runtime||[];data.plugins.push(...(extra.plugins||[]));
 await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();return {pkg,data,form:h.$('.pl-editor form')};
}
test("Modbus Server advanced configuration retains safe defaults and mapping cards",async()=>{
 const h=await harness({state:'dead'});try{
  const pkg={...packageFixture('tcp-manual'),runtime:'native',protocol:'modbus-tcp-server',configSchema:modbusServerSchema()},data=pluginData([pkg]);data.protocols=[{id:'modbus-tcp-server',configSchema:modbusServerSchema()}];await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='继续配置').click();
  const form=h.$('.pl-editor form');assert.equal(h.$('.pl-editor h1').textContent,'添加服务');assert.equal(modbusField(form,'监听 IPv4').value,'127.0.0.1');assert.equal(modbusField(form,'允许访问的客户端').value,'127.0.0.1/32');assert.equal(form.querySelectorAll('.pl-point').length,1);assert.equal(modbusField(form,'允许上位机写入').checked,false);assert.equal(modbusField(form,'保存后启动').checked,false);assert.equal(h.calls.filter(c=>c.key==='POST /api/threads').length,0);
 }finally{h.close();}
});
test("Modbus mapping edits preserve 32-bit byte order and optional source fields without JSON editors",async()=>{
 const h=await harness();try{
  const mappings=[localModbusMapping({type:'uint32',byteOrder:'BADC',initial:4294967295}),localModbusMapping({key:'source',name:'Collected',address:10,type:'float32',byteOrder:'DCBA',source:'instance',sourceInstance:'offline',sourceKey:'channel_1',maxAgeMs:30000,writable:false})];delete mappings[1].initial;
  const {form}=await openModbusForm(h,mappings);assert.equal(form.querySelectorAll('textarea').length,1,'only the line-oriented client allowlist uses a textarea');
  assert.equal(modbusField(form.querySelector('.pl-point'),'字节序').value,'BADC');let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'modbus-instance'});});
  form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.equal(saved.action,'instance.save');assert.deepEqual(saved.config.mappings,mappings);
 }finally{h.close();}
});
test("Modbus CSV accepts quoted names and boundaries and rejects overlaps, incomplete values and malformed quoting",async()=>{
 const h=await harness();try{
  const header='key,name,area,address,type,byteOrder,writable,source,initial';
  const csv='\uFEFF'+header+'\r\na,"Temperature, ""A""",holding,0,uint32,DCBA,true,local,4294967295\r\nb,Input,input,65535,int16,BA,false,local,-32768\r\n';
  const rows=JSON.parse(JSON.stringify(h.w.parseModbusCsv(csv)));assert.equal(rows[0].name,'Temperature, "A"');assert.equal(rows[0].initial,4294967295);assert.equal(rows[1].address,65535);
  assert.throws(()=>h.w.parseModbusCsv(csv+'a,Duplicate,holding,9,uint16,AB,false,local,0\n'),/标识不能重复/);
  assert.throws(()=>h.w.parseModbusCsv(header+'\nx,Overlap,holding,0,uint32,ABCD,true,local,0\ny,Overlap,holding,1,uint16,AB,false,local,0'),/不能重叠/);
  assert.throws(()=>h.w.parseModbusCsv(header+'\nx,Missing,holding,0,uint16,AB,true,local,'),/不能为空/);
  assert.throws(()=>h.w.parseModbusCsv(header+'\nx,"Unclosed,holding,0,uint16,AB,true,local,0'),/未闭合/);
  assert.throws(()=>h.w.parseModbusCsv(header+'\nx,Overflow,holding,65535,uint32,ABCD,true,local,1'),/地址/);
  assert.throws(()=>h.w.parseModbusCsv(header+'\nx,ReadOnly,input,0,uint16,AB,true,local,1'),/只有线圈/);
 }finally{h.close();}
});
test("Modbus CSV import validates every row before replacing editable mappings",async()=>{
 const h=await harness();try{
  const {form}=await openModbusForm(h),file=form.querySelector('input[type=file]'),template=form.querySelector('a[download]');
  assert.equal(h.w.parseModbusCsv(decodeURIComponent(template.getAttribute('href').split(',')[1])).length,2);
  let csv='key,name,area,address,type,byteOrder,writable,source,initial\na,One,holding,0,uint16,BA,true,local,7\nb,Two,input,10,float32,CDAB,false,local,8.5\n';
  Object.defineProperty(file,'files',{configurable:true,value:[{name:'map.csv',size:csv.length,text:async()=>csv}]});file.dispatchEvent(new h.w.Event('change'));await settle();assert.equal(form.querySelectorAll('.pl-point').length,2);assert.match(form.querySelector('.pl-modbus-mappings > .pl-feedback').textContent,/已导入映射：2/);
  csv+='a,Duplicate,input,20,uint16,AB,false,local,1\n';file.dispatchEvent(new h.w.Event('change'));await settle();assert.equal(form.querySelectorAll('.pl-point').length,2);assert.match(form.querySelector('.pl-modbus-mappings > .pl-feedback').textContent,/标识不能重复/);
  let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'modbus-instance'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(saved.config.mappings.map(p=>[p.key,p.initial,p.byteOrder]),[['a',7,'BA'],['b',8.5,'CDAB']]);
 }finally{h.close();}
});
test("Modbus source mapping suggests legacy channel keys and closes local write permissions",async()=>{
 const h=await harness();try{
  const extra={plugins:[packageFixture('legacy')],instances:[{id:'collector',plugin:'legacy',name:'Existing collector',enabled:true}],runtime:[{id:'collector',data:{channels:[{name:'Sensor',value:12.5}]}}]};
  const {form}=await openModbusForm(h,undefined,extra),card=form.querySelector('.pl-point'),source=modbusField(card,'数据来源');source.value='instance';source.dispatchEvent(new h.w.Event('change'));
  const type=modbusField(card,'数据类型');type.value='float32';type.dispatchEvent(new h.w.Event('change'));
  assert.equal(modbusField(card,'允许上位机写入').checked,false);assert.equal(modbusField(card,'允许上位机写入').disabled,true);assert.equal(modbusField(card,'来源点位').value,'channel_1');assert.equal(modbusField(card,'来源点位').tagName,'SELECT');assert.equal(modbusField(card,'本地初始值').disabled,true);
  let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'modbus-instance'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();const row=saved.config.mappings[0];assert.equal(row.sourceInstance,'collector');assert.equal(row.sourceKey,'channel_1');assert.equal(row.maxAgeMs,30000);assert.equal(row.byteOrder,'ABCD');assert.equal(Object.hasOwn(row,'initial'),false);
 }finally{h.close();}
});
test("Modbus service shows counters, data quality and local write outcome while keeping hidden JSON lazy",async()=>{
 const h=await harness();try{
  const mapping=localModbusMapping(),pkg={...packageFixture('modbus-service'),runtime:'native',protocol:'modbus-tcp-server'},data=pluginData([pkg]);data.instances=[{id:'service',plugin:pkg.id,name:'Registers',enabled:true,config:{mappings:[mapping]}}];
  data.runtime=[{id:'service',phase:'running',data:{protocol:'modbus-tcp-server',state:'listening',listenAddress:'127.0.0.1',port:1502,connections:8,maxConnections:64,requests:80,writes:5,exceptions:2,channels:[{...mapping,value:23,quality:'uncertain',writeResult:'applied_local'}]}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance > .pl-muted').textContent,/在线连接 8 \/ 64.*请求次数 80.*写入次数 5.*异常响应 2/);assert.equal(h.$('.pl-output').textContent,'');
  const detail=h.$('.pl-data');detail.open=true;detail.dispatchEvent(new h.w.Event('toggle'));assert.match(h.$('.pl-channel-table').textContent,/保持寄存器 \/ 0/);assert.match(h.$('.pl-channel-table').textContent,/已采集，未标注质量/);assert.match(h.$('.pl-channel-table').textContent,/已写入网关/);assert.equal(h.$('.pl-output').textContent,'');assert.equal([...h.$('.pl-editor').querySelectorAll('button')].some(b=>b.textContent==='编辑点位'),false);
  [...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='更新本地值').click();const form=h.$('.pl-editor form');modbusField(form,'新数值').value=44;let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({applied:true,scope:'local',updated:1});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(saved.arguments,{values:[{key:'temperature',value:44}]});assert.match(form.textContent,/已更新网关本地点位/);
 }finally{h.close();}
});

test("device clock describes direction and browser reference in both languages without inferring NTP sync",async()=>{
  const h=await harness();
  try {
    const now=Date.now();h.w.Date.now=()=>now;
    const time={available:true,ntpAvailable:true,ntpRunning:true,synchronized:false,epochMs:now+60000};
    const setup={model:{revision:0},network:{devices:[]},platform:{time}};
    h.routes.set('GET /api/settings',()=>response(setup));h.$('#btn-settings').click();await settle();
    assert.equal(h.$('#time-offset').textContent,'设备时间比浏览器快约 60 秒');
    assert.equal(h.$('#time-ntp-state').textContent,'NTP 服务运行中');
    assert.match(h.$('#time-state').textContent,/尚未确认与时间服务器同步/);
    time.epochMs=now-60000;
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#time-offset').textContent,'设备时间比浏览器慢约 60 秒');
    assert.doesNotMatch(h.$('#time-offset').textContent,/-60/);
    await h.t.setLanguage('en',true);
    assert.match(h.$('#time-offset').textContent,/behind browser time.*60 seconds/);
    assert.match(h.$('#time-state').textContent,/not yet confirmed/);
    time.epochMs=now;
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.match(h.$('#time-offset').textContent,/approximately aligned/);
    delete time.epochMs;
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#time-offset').hidden,true);assert.equal(h.$('#time-offset').textContent,'');
    assert.match(h.$('#time-ntp-state').textContent,/running/);
  } finally {h.close();}
});

test("network confirmation separates live countdown from status and preserves the interface checks",async()=>{
  const h=await harness();
  try {
    const net={available:true,phase:'applying',interface:'eth0',purpose:'local',remainingSec:82,canConfirm:false,
      message:'正在应用此接口设置；90 秒内未确认将撤销本次修改',devices:[]};
    h.routes.set('GET /api/settings',()=>response({model:{revision:0},network:net}));
    h.$('#btn-settings').click();await settle();
    assert.equal(h.$('#network-result').textContent,'正在应用此接口设置…');
    assert.match(h.$('#network-countdown').textContent,/剩余 82 秒，未确认将撤销本次修改/);
    assert.equal(h.$('#btn-confirm-network').disabled,true);
    assert.match(h.$('#network-validation-note').textContent,/此接口与现场设备的通信/);
    assert.match(h.$('#network-validation-note').textContent,/网页可访问不代表现场设备已连通/);
    net.phase='confirm';net.remainingSec=60;net.canConfirm=true;
    net.message='此接口已激活，等待确认保留；请按连接用途检查通信';
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#network-result').textContent,'此接口已激活，等待确认保留。');
    assert.match(h.$('#network-countdown').textContent,/剩余 60 秒/);
    assert.equal(h.$('#btn-confirm-network').disabled,false);
    await h.t.setLanguage('en',true);
    assert.match(h.$('#network-result').textContent,/Interface active/);
    assert.match(h.$('#network-countdown').textContent,/60/);
    net.phase='idle';net.remainingSec=0;net.canConfirm=false;net.message='此接口设置已保存并生效';
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#network-countdown').hidden,true);assert.equal(h.$('#network-countdown').textContent,'');
  } finally {h.close();}
});

test("installer headlines keep technical causes and model verification separate and clear stale details on failure",async()=>{
  const h=await harness();
  try {
    const installer={arch:'aarch64',installed:true,phase:'verifying',busy:true,
      message:'新 Codex 已替换，正在验证本地握手'};
    const setup={model:{revision:0},network:{devices:[]},installer};
    h.routes.set('GET /api/settings',()=>response(setup));h.$('#btn-settings').click();await settle();
    assert.match(h.$('#install-result').textContent,/正在验证启动状态/);
    assert.doesNotMatch(h.$('#install-result').textContent,/握手/);
    assert.equal(h.$('#install-details').hidden,false);assert.equal(h.$('#install-details').open,false);
    assert.match(h.$('#install-detail-message').textContent,/本地握手/);
    await h.t.setLanguage('en',true);
    assert.match(h.$('#install-result').textContent,/verifying startup/);
    assert.match(h.$('#install-detail-message').textContent,/local handshake/);
    installer.busy=false;installer.phase='done';
    installer.message='Codex 安装完成，本地握手通过；模型调用仍需新建会话验证';
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.match(h.$('#install-result').textContent,/Verify model calls in a new conversation/);
    h.$('#install-details').open=true;
    installer.message='新版本已运行，但升级结果保存失败；重启网关会恢复原版';
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.match(h.$('#install-result').textContent,/Restarting the gateway restores the previous version/);
    assert.match(h.$('#install-detail-message').textContent,/commit marker/);
    installer.phase='idle';installer.message='';
    h.routes.set('POST /api/settings/codex/check',()=>response({error:'fixture installer request rejected'},503));
    await h.$('#install-form').onsubmit({preventDefault(){}});
    await h.$('#btn-refresh-status').onclick({currentTarget:h.$('#btn-refresh-status')});
    assert.equal(h.$('#install-result').textContent,'fixture installer request rejected');
    assert.equal(h.$('#install-details').hidden,true);assert.equal(h.$('#install-details').open,false);
    assert.equal(h.$('#install-detail-message').textContent,'');
  } finally {h.close();}
});

function mcReviewFixture(){
 const f=nativeReviewFixture();f.task.protocol=f.draft.protocol='melsec-mc';f.draft.points=[{key:'value',name:'Value',device:'D100',type:'uint16',byteOrder:'BA',writable:false}];f.task.nativeConfig={channels:{device:{transport:'tcp',host:'192.0.2.10',port:5000}},pollInterval:1,timeoutMs:700};f.data.protocols=[{id:'melsec-mc',name:'MELSEC MC（3E TCP）',configSchema:{type:'object',properties:{}}}];return f;
}
test("MC generated preview shows symbolic devices and omits Modbus function codes and station fields",async()=>{
 const h=await harness();try{
  const {data}=mcReviewFixture();await openPluginFixture(h,data);await openFixtureReview(h,data);
  const root=h.$('.pl-native-review');assert.match(root.textContent,/MELSEC MC.*D100/);assert.equal(root.textContent.includes('FCundefined'),false);assert.equal(root.textContent.includes('站号 / Unit ID'),false);assert.equal(root.querySelector('input'),null);
  assert.match(root.textContent,/192.0.2.10:5000/);assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
 }finally{h.close();}
});
test("MC advanced point editing handles bit devices, read-only word bits and native byte order without JSON",async()=>{
 const h=await harness();try{
  const {data,draft}=mcReviewFixture();await openPluginFixture(h,data);await openFixtureReview(h,data);const advanced=h.$('.pl-review-advanced');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));
  const point=advanced.querySelector('.pl-point'),device=modbusField(point,'软元件地址'),type=modbusField(point,'数据类型'),order=modbusField(point,'字节序'),write=modbusField(point,'允许写入 PLC'),bit=modbusField(point,'位序号（0–15）');
  assert.equal(advanced.textContent.includes('功能码'),false);assert.equal(write.checked,false);assert.equal(order.value,'BA');assert.equal(bit.disabled,true);
  device.value='m10';device.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(device.value,'M10');assert.equal(type.value,'bool');assert.equal(bit.disabled,true);assert.equal(write.disabled,false);
  device.value='D100';device.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(bit.disabled,false);assert.equal(bit.value,'0');assert.equal(write.disabled,true);
  type.value='uint32';type.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(order.value,'DCBA');assert.equal(bit.disabled,true);assert.equal(write.disabled,false);
  let saved;h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='native.save')saved=body;return response({id:draft.id});});
  [...advanced.querySelectorAll('button')].find(b=>b.textContent==='保存插件').click();await settle();assert.equal(saved.definition.protocol,'melsec-mc');const p=saved.definition.points[0];assert.equal(p.device,'D100');assert.equal(p.type,'uint32');assert.equal(p.writable,false);assert.equal(Object.hasOwn(p,'function'),false);assert.equal(Object.hasOwn(p,'address'),false);assert.equal(Object.hasOwn(p,'bit'),false);
 }finally{h.close();}
});
test("MC status keeps write uncertainty visible and the write form sends only an explicitly writable point",async()=>{
 const h=await harness();try{
  const point={key:'value',name:'Value',device:'D100',type:'uint16',byteOrder:'BA',writable:true},pkg={...packageFixture('mc'),runtime:'native',protocol:'melsec-mc',points:[point]},data=pluginData([pkg]);data.instances=[{id:'mc-i',plugin:pkg.id,name:'PLC',enabled:true,config:{}}];data.runtime=[{id:'mc-i',phase:'running',connectedChannels:1,data:{protocol:'melsec-mc',ok:true,readBatches:1,lastWrite:{delivery:'uncertain'},channels:[{...point,value:123,quality:'good',writeResult:'uncertain'}]}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance > .pl-muted').textContent,/读取批次 1.*写入结果不确定/);
  [...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='写入 PLC').click();let sent;h.routes.set('POST /api/plugins',opts=>{sent=JSON.parse(opts.body);return response({accepted:true,delivery:'queued'});});const form=h.$('.pl-editor form');modbusField(form,'新数值').value='456';form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(sent,{action:'call',id:'mc-i',tool:'mc_write',arguments:{values:[{key:'value',value:456}]}});assert.match(form.textContent,/写请求已排队.*超时不会自动重发/);
 }finally{h.close();}
});

function s7ReviewFixture(){
 const f=mcReviewFixture();f.task.protocol=f.draft.protocol='siemens-s7';f.draft.points=[{key:'value',name:'Value',device:'DB1.DBW0',type:'uint16',byteOrder:'AB',writable:false}];Object.assign(f.task.nativeConfig,{rack:0,slot:1});f.task.nativeConfig.channels.device.port=102;
 f.data.protocols=[{id:'siemens-s7',name:'Siemens S7（经典 TCP）',configSchema:{type:'object',properties:{rack:{type:'integer',title:'机架号',default:0},slot:{type:'integer',title:'插槽号',default:1},remoteTsap:{type:'integer',title:'远端 TSAP（0 使用 S7 数据通信，按机架和插槽计算）',default:0,advanced:true}}}}];return f;
}
test("S7 generated review shows absolute addresses and rack/slot without Modbus fields or manual metadata",async()=>{
 const h=await harness();try{const {data}=s7ReviewFixture();await openPluginFixture(h,data);await openFixtureReview(h,data);const root=h.$('.pl-native-review');assert.match(root.textContent,/Siemens S7.*DB1.DBW0/);assert.equal(root.textContent.includes('FCundefined'),false);assert.equal(root.textContent.includes('站号 / Unit ID'),false);assert.match(root.textContent,/机架号0插槽号1/);assert.equal(root.querySelector('input'),null);assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);}finally{h.close();}
});
test("S7 point editor derives address width, protects inputs and keeps TSAP overrides folded",async()=>{
 const h=await harness();try{
  const {data,draft}=s7ReviewFixture();await openPluginFixture(h,data);await openFixtureReview(h,data);const advanced=h.$('.pl-review-advanced');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));
  const card=advanced.querySelector('.pl-point'),address=modbusField(card,'绝对地址'),type=modbusField(card,'数据类型'),write=modbusField(card,'允许写入 PLC'),order=modbusField(card,'字节序');assert.equal(advanced.textContent.includes('功能码'),false);assert.equal(card.textContent.includes('位序号'),false);assert.equal(write.checked,false);assert.equal(order.value,'AB');
  address.value='db1.dbx2.3';address.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(address.value,'DB1.DBX2.3');assert.equal(type.value,'bool');assert.equal(write.disabled,false);
  write.checked=true;address.value='I0.0';address.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(write.disabled,true);assert.equal(write.checked,false);
  address.value='DB1.DBB2';address.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.equal(type.value,'uint8');assert.equal(order.value,'AB');
  address.value='DB1.DBD4';address.dispatchEvent(new h.w.Event('input',{bubbles:true}));type.value='float32';type.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(order.value,'ABCD');assert.equal(write.disabled,false);
  const tsap=modbusField(advanced,'远端 TSAP（0 使用 S7 数据通信，按机架和插槽计算）');assert.equal(tsap.closest('details').open,false);
  let saved;h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='native.save')saved=body;return response({id:draft.id});});[...advanced.querySelectorAll('button')].find(b=>b.textContent==='保存插件').click();await settle();assert.equal(saved.definition.protocol,'siemens-s7');const p=saved.definition.points[0];assert.equal(p.device,'DB1.DBD4');assert.equal(p.type,'float32');assert.equal(p.writable,false);for(const key of ['function','address','bit'])assert.equal(Object.hasOwn(p,key),false);
 }finally{h.close();}
});
test("S7 write form sends a single explicitly writable bit and preserves uncertain delivery in status",async()=>{
 const h=await harness();try{
  const point={key:'flag',name:'Flag',device:'DB1.DBX0.3',type:'bool',byteOrder:'AB',writable:true},pkg={...packageFixture('s7'),runtime:'native',protocol:'siemens-s7',points:[point]},data=pluginData([pkg]);data.instances=[{id:'s7-i',plugin:pkg.id,name:'S7 PLC',enabled:true,config:{}}];data.runtime=[{id:'s7-i',phase:'running',connectedChannels:1,data:{protocol:'siemens-s7',ok:true,readBatches:1,lastWrite:{delivery:'uncertain'},channels:[{...point,value:false,quality:'good',writeResult:'uncertain'}]}}];await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance > .pl-muted').textContent,/读取批次 1.*写入结果不确定/);
  [...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='写入 PLC').click();let sent;h.routes.set('POST /api/plugins',opts=>{sent=JSON.parse(opts.body);return response({accepted:true,delivery:'queued'});});const form=h.$('.pl-editor form');modbusField(form,'新数值').checked=true;form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(sent,{action:'call',id:'s7-i',tool:'s7_write',arguments:{values:[{key:'flag',value:1}]}});assert.match(form.textContent,/写请求已排队.*超时不会自动重发/);
 }finally{h.close();}
});

test("UA generated review keeps metadata automatic and its array editor closes write permission",async()=>{
 const h=await harness();try{
  const f=mcReviewFixture();f.task.protocol=f.draft.protocol='opcua-client';f.draft.points=[{key:'temperature',name:'Temperature',nodeId:'ns=2;s=Temperature',type:'float64',scale:1,offset:0,writable:true}];f.data.protocols=[{id:'opcua-client',name:'OPC UA Client（签名加密）',configSchema:{type:'object',properties:{}}}];
  await openPluginFixture(h,f.data);await openFixtureReview(h,f.data);const review=h.$('.pl-native-review');assert.match(review.textContent,/ns=2;s=Temperature/);assert.equal(review.querySelector('input'),null);assert.doesNotMatch(review.textContent,/FCundefined|字节序|站号/);
  const advanced=review.querySelector('details');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));const card=advanced.querySelector('.pl-point');assert.equal(modbusField(card,'节点 NodeId').value,'ns=2;s=Temperature');const index=modbusField(card,'数组下标（-1 表示标量）'),write=modbusField(card,'允许写入节点');index.value='2';index.dispatchEvent(new h.w.Event('input'));assert.equal(write.checked,false);assert.equal(write.disabled,true);
  let saved;h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='native.save')saved=body;return response({id:f.draft.id});});[...advanced.querySelectorAll('button')].find(b=>b.textContent==='保存插件').click();await settle();assert.equal(saved.definition.points[0].arrayIndex,2);assert.equal(saved.definition.points[0].writable,false);assert.equal(Object.hasOwn(saved.definition.points[0],'address'),false);
 }finally{h.close();}
});

function uaSchema(){return {type:'object',required:['certificate'],properties:{endpointUrl:{type:'string',title:'端点地址'},securityPolicy:{type:'string',title:'安全策略（签名并加密）',enum:['Aes256_Sha256_RsaPss','Basic256Sha256'],default:'Aes256_Sha256_RsaPss'},certificate:{type:'string',title:'本机应用证书',format:'certificate-pem'},privateKey:{type:'string',title:'本机应用私钥',format:'private-key-pem',writeOnly:true},trustedPeers:{type:'array',format:'ua-trust'},mappings:{type:'array',format:'ua-mappings'}}};}
test("UA Server advanced configuration keeps trust and source cards with closed write access",async()=>{
 const h=await harness({state:'dead'});try{
  const pkg={...packageFixture('ua-manual'),runtime:'native',protocol:'opcua-server',configSchema:uaSchema()},data=pluginData([pkg]);data.instances=[{id:'source',name:'Source meter'}];data.protocols=[{id:'opcua-server',configSchema:uaSchema()}];await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='继续配置').click();
  const form=h.$('.pl-editor form');[...form.querySelectorAll('button')].find(b=>b.textContent==='添加客户端证书').click();assert.equal(modbusField(form,'允许此应用写入').checked,false);
  [...form.querySelectorAll('button')].find(b=>b.textContent==='添加节点').click();const node=[...form.querySelectorAll('.pl-point')].find(p=>p.textContent.includes('数据来源'));const write=modbusField(node,'允许写入节点');assert.equal(write.checked,false);const source=modbusField(node,'数据来源');write.checked=true;source.value='instance';source.dispatchEvent(new h.w.Event('change'));assert.equal(write.checked,false);assert.equal(write.disabled,true);assert.equal(modbusField(node,'来源设备').required,true);assert.equal([...form.querySelectorAll('textarea')].some(t=>t.value.trim().startsWith('[')),false);
 }finally{h.close();}
});

test("UA runtime summary uses the reported signing and encryption mode",async()=>{
  const h=await harness();try{
    const pkg={...packageFixture('ua'),runtime:'native',protocol:'opcua-client'},data=pluginData([pkg]);
    const modes=['None','Sign','SignAndEncrypt','Unknown'];
    data.instances=modes.map(mode=>({id:mode,plugin:pkg.id,name:mode,enabled:true,config:{}}));
    data.runtime=modes.map(mode=>({id:mode,phase:'running',data:{protocol:pkg.protocol,state:'connected',securityMode:mode}}));
    await openPluginFixture(h,data);h.$('.pl-row').click();
    const summaries=[...h.w.document.querySelectorAll('.pl-instance > .pl-muted')].map(row=>row.textContent);
    assert.deepEqual(summaries.slice(0,3).map(line=>line.split(' · ').at(-1)),['无签名与加密','仅签名','签名并加密']);
    assert.doesNotMatch(summaries.at(-1),/签名|加密/);
  }finally{h.close();}
});
test("UA write status uses server acknowledgements and its form sends only one explicitly writable numeric node",async()=>{
 const h=await harness();try{
  const point={key:'enabled',name:'Enabled',nodeId:'ns=2;s=enabled',type:'bool',writable:true},pkg={...packageFixture('ua'),runtime:'native',protocol:'opcua-client',points:[point]},data=pluginData([pkg]);data.instances=[{id:'ua-i',plugin:pkg.id,name:'UA device',enabled:true,config:{}}];data.runtime=[{id:'ua-i',phase:'running',data:{protocol:'opcua-client',state:'connected',securityMode:'SignAndEncrypt',ok:true,lastWrite:{delivery:'server_acknowledged'},channels:[{...point,value:1,quality:'good'}]}}];await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance > .pl-muted').textContent,/签名并加密.*服务器已确认/);assert.doesNotMatch(h.$('.pl-instance > .pl-muted').textContent,/读取批次|PLC 已确认/);
  [...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='写入节点').click();const form=h.$('.pl-editor form');modbusField(form,'新数值').checked=true;let sent;h.routes.set('POST /api/plugins',opts=>{sent=JSON.parse(opts.body);return response({accepted:true});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(sent,{action:'call',id:'ua-i',tool:'opcua_write',arguments:{values:[{key:'enabled',value:1}]}});assert.match(h.$('.pl-editor').textContent,/断线不会自动重发/);
 }finally{h.close();}
});

test("UA browsing renders server names as text and requires a type before adding a read-only point",async()=>{
 const h=await harness();try{
  const point={key:'value',name:'Value',nodeId:'ns=2;s=value',type:'float64',writable:false},pkg={...packageFixture('ua-browse'),runtime:'native',protocol:'opcua-client',points:[point]},data=pluginData([pkg]);data.instances=[{id:'browse-i',plugin:pkg.id,name:'UA device',enabled:true,config:{}}];await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='浏览节点').click();
  const old=h.w.setTimeout.bind(h.w);h.w.setTimeout=(fn,ms,...rest)=>old(fn,ms===250?0:ms,...rest);let calls=[];h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);calls.push(body);return response(body.tool==='opcua_browse'?{accepted:true,requestId:8}:{browse:{requestId:8,pending:false,statusCode:0,hasMore:false,nodes:[{nodeId:'ns=2;s=temp',browseName:'temp',displayName:'<img src=x onerror=alert(1)>',nodeClass:2}]}});});h.$('.pl-editor form').dispatchEvent(new h.w.Event('submit',{cancelable:true}));await new Promise(resolve=>setTimeout(resolve,15));await settle();assert.equal(calls[0].tool,'opcua_browse');assert.equal(calls[0].arguments.nodeId,'i=85');assert.equal(h.$('.pl-editor img'),null);assert.match(h.$('.pl-editor').textContent,/<img src=x/);
  const add=[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='添加到对话');
  assert.equal(add.disabled,true);const type=modbusField(add.parentNode,'数据类型');type.value='float32';type.dispatchEvent(new h.w.Event('change'));assert.equal(add.disabled,false);
  h.t.elms.input.value='Existing draft';add.click();await settle();
  assert.equal(h.t.store.resources.get(h.t.store.curThreadId)[0].id,pkg.id);
  assert.match(h.t.elms.input.value,/Existing draft[\s\S]*ns=2;s=temp[\s\S]*float32/);
  assert.ok(!calls.some(c=>c.action==='native.save'));

 }finally{h.close();}
});

test("UA server validation reports certificate/config checks without claiming that a listener or device was tested",async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('ua-trial'),name:'UA Server',runtime:'native',protocol:'opcua-server',configSchema:uaSchema()},data=pluginData([pkg]);data.instances=[{id:'ua-service',plugin:pkg.id,name:'Saved UA service',enabled:false,config:{certificate:'saved-certificate',privateKeySet:true,trustedPeers:[],mappings:[]}}];await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();
  const old=h.w.setTimeout.bind(h.w);h.w.setTimeout=(fn,ms,...rest)=>old(fn,ms===500?0:ms,...rest);let trial;h.routes.set('POST /api/plugins',opts=>{const b=JSON.parse(opts.body);if(b.action==='native.trial'){trial=b;return response({id:'check'});}if(b.action==='native.trial.get')return response({phase:'trial_success',data:{protocol:'opcua-server',state:'configuration_verified',ok:true,channels:[]}});return response({});});
  [...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='校验配置').click();await new Promise(resolve=>setTimeout(resolve,15));await settle();assert.equal(trial.instanceId,'ua-service');assert.equal(Object.hasOwn(trial.config,'privateKey'),false);assert.match(h.$('.pl-editor').textContent,/证书、访问权限与节点配置校验通过，尚未启动监听/);assert.doesNotMatch(h.$('.pl-editor').textContent,/实机试读成功/);
 }finally{h.close();}
});

const libraryFile = (id, name = "device-manual.txt", extra = {}) => ({id:id.repeat(32), name, size:128,
  mime:"application/octet-stream", image:false, createdAt:1750000000, copies:1, references:[], ...extra});
function libraryFixture(h, initial = []) {
  let files = initial.slice();
  const snapshot = () => ({files, nextCursor:null, storage:{usedBytes:256, quotaBytes:256*1024*1024,
    deviceFreeBytes:1024*1024*1024, fileCount:files.length, expiredBytes:0},
    workspaces:{complete:true, totalBytes:100, sourceBytes:100, materialsBytes:0, buildBytes:0, reclaimableBuildBytes:0}});
  h.routes.set("GET /api/library?search=", () => response(snapshot()));
  h.routes.set("POST /api/library", opts => {
    const body = JSON.parse(opts.body);
    if (body.action === "detail") return response(files.find(file => file.id === body.id));
    if (body.action === "keep") files = files.map(file => file.id === body.id ? {...file, kept:body.kept} : file);
    if (body.action === "delete") files = files.filter(file => file.id !== body.id);
    if (["list", "storage", "cleanup-preview"].includes(body.action)) return response(snapshot());
    return response({ok:true});
  });
  return snapshot;
}
async function loadLibraryStyles(h) {
  await settle(); const sheet = h.$('link[href^="/library.css"]');
  if (sheet?.onload) sheet.dispatchEvent(new h.w.Event("load")); await settle();
}
async function openLibraryFixture(h, files) {
  libraryFixture(h, files); h.$("#btn-library").click(); await loadLibraryStyles(h);
}
const libraryButton = (h, root, label) => [...h.$(root).querySelectorAll("button")].find(button => button.textContent === label);

test("library loads only on demand, keeps chat drafts and renders untrusted file names as text", async () => {
  const libraryCss = fs.readFileSync(path.join(root,"web/library.css"),"utf8");
  const baseCss = fs.readFileSync(path.join(root,"web/style.css"),"utf8");
  const tokens = new Set([...baseCss.matchAll(/(--[a-zA-Z0-9-]+)\s*:/g)].map(match=>match[1]));
  for (const match of libraryCss.matchAll(/var\((--[a-zA-Z0-9-]+)/g)) assert.ok(tokens.has(match[1]), "Library theme token exists: " + match[1]);
  const h = await harness(); try {
    assert.equal(h.$("#library-page"), null);
    assert.equal(h.calls.some(call => call.key.includes("/api/library")), false);
    h.t.selectThread("a"); await settle(); h.$("#input").value = "keep this draft";
    const file = libraryFile("d", '<img src=x onerror="bad()">.txt');
    await openLibraryFixture(h, [file]);
    assert.equal(h.$("#library-page").hidden, false);
    assert.equal(h.$("#main").classList.contains("library-open"), true);
    assert.equal(h.$(".lib-file-title").textContent, file.name);
    assert.equal(h.$(".lib-file-title img"), null);
    assert.equal(h.calls.some(call => call.key.endsWith("/content")), false);
    assert.match(h.$(".lib-storage").textContent, /设备可用|资料原件/);
    h.t.selectThread("a"); assert.equal(h.$("#library-page").hidden, true);
    assert.equal(h.$("#input").value, "keep this draft");
  } finally {h.close();}
});

test("chat reuses library IDs without uploading bytes and removing a draft preserves its source", async () => {
  const h = await harness(); try {
    const file = libraryFile("d"); libraryFixture(h, [file]); h.t.selectThread("a"); await settle();
    h.$("#btn-attach").click(); assert.equal(h.$("#attach-menu").hidden, false);
    h.$("#attach-library").click(); await loadLibraryStyles(h);
    const toggle = h.$('.lib-picker input[type="checkbox"]'); toggle.click();
    [...h.$(".lib-picker .lib-dialog-actions").querySelectorAll("button")].at(-1).click(); await settle();
    assert.equal(h.t.currentFiles()[0].id, file.id); assert.equal(h.t.currentFiles()[0].fromLibrary, true);
    assert.equal(h.t.currentFiles()[0].state, "ready");
    assert.equal(h.calls.some(call => call.key.startsWith("POST /api/uploads")), false);
    h.$(".attachment-remove").click(); await settle();
    assert.equal(h.calls.some(call => call.key.includes("/" + file.id + "/delete")), false);
    h.$("#btn-attach").click(); h.$("#attach-library").click(); await settle();
    h.$('.lib-picker input[type="checkbox"]').click();
    [...h.$(".lib-picker .lib-dialog-actions").querySelectorAll("button")].at(-1).click(); await settle();
    await h.t.doSend();
    const sent = h.calls.find(call => call.key === "POST /api/threads/a/turns");
    assert.deepEqual(JSON.parse(sent.opts.body).attachments, [file.id]);
    assert.equal(h.calls.some(call => call.key.startsWith("POST /api/uploads")), false);
  } finally {h.close();}
});

test("plugin creation passes an existing document into the new conversation", async () => {
  const h = await harness(); try {
    const file = libraryFile("e"); libraryFixture(h, [file]); await openPluginFixture(h, pluginData()); pluginCreate(h);
    h.$(".pl-create-library").click(); await loadLibraryStyles(h);
    h.$('.lib-picker input[type="checkbox"]').click();
    [...h.$(".lib-picker .lib-dialog-actions").querySelectorAll("button")].at(-1).click(); await settle();
    assert.match(h.$(".pl-attachments").textContent, /device-manual/);
    let submitted;
    h.routes.set("POST /api/plugins", opts => {
      const body = JSON.parse(opts.body);
      if (body.action === "task.create") {submitted = body; return response({id:"library-task", goal:"Analyze document", phase:"draft", protocol:"custom", references:[]});}
      return response({ok:true});
    });
    h.$(".pl-editor form").dispatchEvent(new h.w.Event("submit", {cancelable:true})); await settle();
    assert.deepEqual(submitted.attachments, [file.id]);
    assert.equal(h.calls.some(call => call.key.startsWith("POST /api/uploads")), false);
    assert.match(h.$(".msg-user .bubble").textContent, /Analyze document/);
  } finally {h.close();}
});

test("library details defer bytes, protect referenced files and cancel destructive prompts on logout", async () => {
  const h = await harness(); try {
    const protectedFile = libraryFile("e", "in-use.txt", {protected:true, references:[{kind:"thread", owner:"a", title:"a"}]}), unused = libraryFile("f", "unused.txt");
    await openLibraryFixture(h, [protectedFile, unused]); h.$(".lib-file-title").click(); await settle();
    assert.equal(libraryButton(h, ".lib-detail", "删除资料").disabled, true);
    assert.equal(h.calls.some(call => call.key.endsWith("/content")), false);
    assert.equal(h.$(".lib-reference").textContent, "会话 A");
    libraryButton(h, ".lib-detail", "关闭").click();
    [...h.$(".lib-list").querySelectorAll(".lib-file-title")][1].click(); await settle();
    libraryButton(h, ".lib-detail", "删除资料").click(); await settle(); assert.ok(h.$(".lib-confirm"));
    libraryButton(h, ".lib-confirm", "取消").click(); await settle();
    assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete"), false);
    libraryButton(h, ".lib-detail", "删除资料").click(); await settle();
    h.$("#btn-clear-token").click(); await settle();
    assert.equal(h.$(".lib-confirm"), null); assert.equal(h.$(".lib-detail"), null);
    assert.equal(h.$("#library-page").hidden, true);
    assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete"), false);
  } finally {h.close();}
});

test("completed plugin task material remains traceable and can be deleted only after confirmation", async () => {
  const h = await harness(); try {
    const file = libraryFile("d", "completed-device.txt", {references:[{kind:"task", owner:"done", title:"Installed meter", blocking:false}]});
    await openLibraryFixture(h, [file]); h.$(".lib-file-title").click(); await settle();
    assert.equal(h.$(".lib-reference").textContent, "Installed meter");
    assert.equal(libraryButton(h, ".lib-detail", "删除资料").disabled, false);
    assert.match(h.$(".lib-detail").textContent, /创建任务已结束.*已安装插件仍可正常运行/);
    libraryButton(h, ".lib-detail", "删除资料").click(); await settle();
    assert.match(h.$(".lib-confirm").textContent, /无法查阅或复用原文.*已安装插件仍可正常运行/);
    libraryButton(h, ".lib-confirm", "取消").click(); await settle();
    assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete"), false);
    libraryButton(h, ".lib-detail", "删除资料").click(); await settle();
    libraryButton(h, ".lib-confirm", "永久删除").click(); await settle();
    const removed = h.calls.filter(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete");
    assert.equal(removed.length, 1); assert.deepEqual(JSON.parse(removed[0].opts.body), {action:"delete", id:file.id, confirm:true});
    assert.equal(h.$(".lib-detail"), null);
    assert.equal(h.calls.some(call => call.key.startsWith("POST /api/plugins") || call.key.includes("/turns")), false);
  } finally {h.close();}
});

test("library deletion explains real active protections even when legacy usage is unknown", async () => {
  const cases = [
    [{references:[{kind:"task", owner:"active", blocking:true}]}, /创建任务尚未结束，暂不能删除/],
    [{references:[{kind:"thread", owner:"a", blocking:true}]}, /资料被会话引用，暂不能删除/],
    [{legacyProtected:true, references:[{kind:"task", owner:"active", blocking:true}]}, /创建任务尚未结束，暂不能删除/],
    [{legacyUsageUnknown:true, references:[{kind:"thread", owner:"a", blocking:true}]}, /资料被会话引用，暂不能删除/]
  ];
  for (const [extra, message] of cases) {
    const h = await harness(); try {
      await openLibraryFixture(h, [libraryFile("a", "protected.txt", {protected:true, ...extra})]);
      h.$(".lib-file-title").click(); await settle();
      assert.equal(libraryButton(h, ".lib-detail", "删除资料").disabled, true);
      assert.match(h.$(".lib-detail").textContent, message);
      assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete"), false);
    } finally {h.close();}
  }
});

test("unknown legacy usage permits confirmed manual deletion and describes the historical attachment impact", async () => {
  for (const flags of [{legacyProtected:true}, {legacyUsageUnknown:true}]) {
    const h = await harness(); try {
      const file = libraryFile("a", "legacy-file.txt", flags);
      await openLibraryFixture(h, [file]); h.$(".lib-file-title").click(); await settle();
      assert.equal(libraryButton(h, ".lib-detail", "删除资料").disabled, false);
      assert.match(h.$(".lib-detail").textContent, /历史使用记录不完整，不会自动清理；可确认后手动删除/);
      assert.doesNotMatch(h.$(".lib-detail").textContent, /尚未被会话或插件任务使用|暂不能删除|尚未完整识别/);
      libraryButton(h, ".lib-detail", "删除资料").click(); await settle();
      assert.match(h.$(".lib-confirm").textContent, /若历史会话引用过此文件.*无法再次打开或复用原文.*已安装插件仍可正常运行/s);
      libraryButton(h, ".lib-confirm", "取消").click(); await settle();
      assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete"), false);
      libraryButton(h, ".lib-detail", "删除资料").click(); await settle();
      libraryButton(h, ".lib-confirm", "永久删除").click(); await settle();
      const request = h.calls.find(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete");
      assert.deepEqual(JSON.parse(request.opts.body), {action:"delete", id:file.id, confirm:true});
    } finally {h.close();}
  }
});

test("library ignores delayed style and cleanup responses after logout", async () => {
  const h = await harness(); try {
    libraryFixture(h, [libraryFile("a")]); h.$("#btn-library").click(); await settle();
    h.$("#btn-clear-token").click(); await settle(); await loadLibraryStyles(h);
    assert.equal(h.$("#library-page").hidden, true);
    assert.equal(h.calls.some(call => call.key.startsWith("GET /api/library")), false);
  } finally {h.close();}
  const active = await harness(); try {
    await openLibraryFixture(active, [libraryFile("b")]);
    const pending = deferred(), route = active.routes.get("POST /api/library");
    active.routes.set("POST /api/library", opts => JSON.parse(opts.body).action === "cleanup-preview" ? pending.promise : route(opts));
    const cleanup = libraryButton(active, ".lib-storage", "清理临时文件"); cleanup.disabled = false; cleanup.click(); await settle();
    active.$("#btn-clear-token").click(); await settle();
    pending.resolve(response({storage:{expiredBytes:100}, workspaces:{}})); await settle();
    assert.equal(active.$(".lib-confirm"), null); assert.equal(active.$("#library-page").hidden, true);
    assert.equal(active.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "cleanup"), false);
  } finally {active.close();}
});

test("library pagination retains earlier rows and server search reaches files beyond the current page", async () => {
  const h = await harness(); try {
    const a = libraryFile("a", "first.txt"), b = libraryFile("b", "older.txt"); libraryFixture(h, [a]);
    h.routes.set("GET /api/library?search=", () => response({files:[a], nextCursor:"50", storage:{}, workspaces:{}}));
    h.routes.set("GET /api/library?search=&cursor=50", () => response({files:[b], nextCursor:null, storage:{}, workspaces:{}}));
    h.$("#btn-library").click(); await loadLibraryStyles(h);
    libraryButton(h, "#library-page", "加载更多").click(); await settle();
    assert.equal(h.$(".lib-list").children.length, 2);
    const timeout = h.w.setTimeout.bind(h.w); h.w.setTimeout = (fn, ms, ...args) => timeout(fn, ms === 220 ? 0 : ms, ...args);
    h.routes.set("GET /api/library?search=older", () => response({files:[b], nextCursor:null, storage:{}, workspaces:{}}));
    const search = h.$("#library-page input[type=search]"); search.value = "older"; search.dispatchEvent(new h.w.Event("input"));
    await new Promise(resolve => setTimeout(resolve, 10)); await settle();
    assert.equal(h.$(".lib-list").children.length, 1); assert.equal(h.$(".lib-file-title").textContent, "older.txt");
  } finally {h.close();}
});

test("library language updates, picker limits and Escape preserve keyboard navigation", async () => {
  const h = await harness(); try {
    const file = libraryFile("a"); await openLibraryFixture(h, [file]); await h.t.setLanguage("en"); await settle();
    assert.equal(h.$("#library-page h1").textContent, "Library");
    assert.match(h.$(".lib-storage").textContent, /Device free space|Original files/);
    h.t.selectThread("a"); h.$("#btn-attach").click();
    h.$("#attach-menu").dispatchEvent(new h.w.KeyboardEvent("keydown", {key:"Escape", bubbles:true}));
    assert.equal(h.$("#attach-menu").hidden, true); assert.equal(h.w.document.activeElement, h.$("#btn-attach"));
    h.$("#btn-attach").click(); h.$("#attach-library").click(); await settle();
    const dialog = h.$(".lib-picker"); dialog.dispatchEvent(new h.w.Event("cancel", {cancelable:true})); await settle();
    assert.equal(h.$(".lib-picker"), null); assert.equal(h.t.currentFiles().length, 0);
    assert.equal(h.w.document.activeElement, h.$("#btn-attach"));
  } finally {h.close();}
});

test("library type filters reach files beyond the first server page and keep pagination correct", async () => {
  const h = await harness(); try {
    const docs = Array.from({length:50}, (_,index) => libraryFile("a", "manual-" + index + ".txt", {id:index.toString(16).padStart(32,"0")}));
    const image = libraryFile("f", "diagram.png", {image:true}), extra = libraryFile("e", "older-manual.txt");
    libraryFixture(h, docs);
    h.routes.set("GET /api/library?search=", () => response({files:docs, nextCursor:"50", storage:{}, workspaces:{}}));
    h.routes.set("GET /api/library?search=&cursor=50", () => response({files:[image,extra], nextCursor:null, storage:{}, workspaces:{}}));
    h.$("#btn-library").click(); await loadLibraryStyles(h);
    const tabs = [...h.$("#library-page .lib-tabs").querySelectorAll("button")];
    tabs[1].click(); await settle();
    assert.equal(h.$(".lib-list").children.length, 1); assert.equal(h.$(".lib-file-title").textContent, "diagram.png");
    assert.equal(tabs[1].getAttribute("aria-selected"), "true");
    assert.ok(h.calls.some(call => call.key.endsWith("cursor=50")));
    tabs[2].click(); await settle(); assert.equal(h.$(".lib-list").children.length, 50);
    libraryButton(h,"#library-page","加载更多").click(); await settle();
    assert.equal(h.$(".lib-list").children.length, 51);
    assert.equal([...h.$(".lib-list").querySelectorAll(".lib-file-title")].some(node=>node.textContent==="diagram.png"), false);
    h.$("#library-page .lib-tabs").dispatchEvent(new h.w.KeyboardEvent("keydown", {key:"Home",bubbles:true})); await settle();
    assert.equal(tabs[0].getAttribute("aria-selected"), "true"); assert.equal(h.w.document.activeElement,tabs[0]);
    assert.equal(h.calls.some(call=>call.key.startsWith("POST /api/uploads")),false);
  } finally {h.close();}
});

test("library storage stays in a separate dialog and late previews cannot reopen a closed modal", async () => {
  const h = await harness(); try {
    await openLibraryFixture(h, [libraryFile("c")]);
    assert.equal(h.$("#library-page .lib-storage"),null); assert.equal(h.$(".lib-storage-dialog").open,false);
    h.$("#btn-library-storage").click(); await settle(); assert.equal(h.$(".lib-storage-dialog").open,true);
    assert.match(h.$(".lib-storage").textContent,/资料原件/);
    const pending = deferred(), route = h.routes.get("POST /api/library");
    h.routes.set("POST /api/library",opts=>JSON.parse(opts.body).action==="cleanup-preview"?pending.promise:route(opts));
    const cleanup = libraryButton(h,".lib-storage","清理临时文件"); cleanup.disabled=false; cleanup.click(); await settle();
    h.$(".lib-storage-dialog").dispatchEvent(new h.w.Event("cancel",{cancelable:true}));
    pending.resolve(response({storage:{expiredBytes:100},workspaces:{}})); await settle();
    assert.equal(h.$(".lib-storage-dialog").open,false); assert.equal(h.$(".lib-confirm"),null);
    h.$("#btn-library-storage").click(); await settle(); h.$("#btn-new").click(); await settle();
    assert.equal(h.$(".lib-storage-dialog").open,false);
    await h.t.setLanguage("en"); await settle();
    assert.equal(h.$(".lib-header .lib-primary svg")?.querySelector("use")?.getAttribute("href"),"#icon-plus");
  } finally {h.close();}
});

test("library header close controls cancel selection and show the exact deletion target safely", async () => {
  const h = await harness(); try {
    const file = libraryFile("d", '<img src=x onerror="bad()">.txt');
    await openLibraryFixture(h, [file]); h.$(".lib-file-title").click(); await settle();
    libraryButton(h, ".lib-detail", "删除资料").click(); await settle();
    const prompt = h.$(".lib-confirm");
    assert.equal(prompt.querySelector(".lib-confirm-summary").textContent, file.name);
    assert.equal(prompt.querySelector("img"), null);
    assert.ok(h.$("#" + prompt.getAttribute("aria-describedby")));
    assert.equal(libraryButton(h, ".lib-confirm", "取消").autofocus, true);
    h.$(".lib-confirm .lib-dialog-header button").click(); await settle();
    assert.equal(h.$(".lib-confirm"), null); assert.ok(h.$(".lib-detail"));
    assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "delete"), false);
    h.$(".lib-detail .lib-dialog-header button").click(); await settle(); assert.equal(h.$(".lib-detail"), null);
    h.$("#btn-new").click(); await settle(); h.$("#btn-attach").click(); h.$("#attach-library").click(); await settle();
    h.$('.lib-picker input[type="checkbox"]').click();
    h.$(".lib-picker .lib-dialog-header button").click(); await settle();
    assert.equal(h.$(".lib-picker"), null); assert.equal(h.t.currentFiles().length, 0);
    assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "touch"), false);
  } finally {h.close();}
});

test("library cleanup summarizes reclaimable space and header or Escape cancellation never cleans", async () => {
  const h = await harness(); try {
    await openLibraryFixture(h, [libraryFile("c")]);
    const route = h.routes.get("POST /api/library");
    h.routes.set("POST /api/library", opts => ["storage", "cleanup-preview"].includes(JSON.parse(opts.body).action) ?
      response({storage:{expiredBytes:2048},workspaces:{reclaimableBuildBytes:1024}}) : route(opts));
    h.$("#btn-library-storage").click(); await settle();
    const cleanup = libraryButton(h, ".lib-storage", "清理临时文件");
    for (const close of [() => h.$(".lib-confirm .lib-dialog-header button").click(),
      () => h.$(".lib-confirm").dispatchEvent(new h.w.Event("cancel", {cancelable:true}))]) {
      cleanup.click(); await settle();
      assert.equal(h.$(".lib-confirm-summary").textContent, "本次可清理 · 3.0 KB"); close(); await settle();
      assert.equal(h.$(".lib-confirm"), null); assert.equal(h.$(".lib-storage-dialog").open, true);
    }
    assert.equal(h.calls.some(call => call.key === "POST /api/library" && JSON.parse(call.opts.body).action === "cleanup"), false);
    h.$(".lib-storage-dialog .lib-dialog-header button").click(); await settle();
    assert.equal(h.$(".lib-storage-dialog").open, false);
  } finally {h.close();}
});

test("library picker freezes confirmed selection and distinguishes conflicting names", async () => {
  const h = await harness();
  try {
    const files = [libraryFile("a","manual.pdf"), libraryFile("b","manual.docx"),
      libraryFile("c","missing.txt",{available:false})];
    libraryFixture(h,files);
    const pending = deferred();
    h.routes.set("POST /api/library",() => pending.promise);
    h.$("#btn-attach").click(); h.$("#attach-library").click(); await loadLibraryStyles(h);
    const descriptions = [...h.$(".lib-picker").querySelectorAll(".lib-file-description")].map(el => el.textContent);
    assert.match(descriptions[0],/^PDF · /);
    assert.match(descriptions[1],/^DOCX · /);
    assert.match(descriptions[2],/资料原件缺失/);
    const [first,second,missing] = h.$(".lib-picker").querySelectorAll("input[type=checkbox]");
    assert.equal(missing.disabled,true);
    first.click();
    const submit = h.$(".lib-picker button[aria-label='添加所选资料']");
    submit.click(); await settle();
    assert.equal(submit.disabled,true);
    assert.equal(h.$(".lib-picker-body").inert,true);
    second.click();
    assert.equal(second.checked,false);
    assert.equal(submit.disabled,true);
    pending.resolve(response({ok:true})); await settle();
    assert.deepEqual(Array.from(h.t.currentFiles(),file => file.id),[files[0].id]);
    assert.equal(h.calls.filter(call => call.key === "POST /api/library").length,1);
  } finally {h.close();}
});

test("library cleanup explains blocked files and build cache results within the storage dialog", async () => {
  const h = await harness();
  try {
    await openLibraryFixture(h,[]);
    const preview = {storage:{expiredBytes:100,invalidFiles:1,cleanupBlocked:true},
      workspaces:{reclaimableBuildBytes:40}};
    h.routes.set("POST /api/library", opts => response(JSON.parse(opts.body).action === "cleanup"
      ? {blocked:true,releasedBytes:0,workspaces:{releasedBytes:40,complete:true}}
      : preview));
    h.$("#btn-library-storage").click(); await settle();
    libraryButton(h,".lib-storage","清理临时文件").click(); await settle();
    assert.match(h.$(".lib-confirm-summary").textContent,/40 B/);
    libraryButton(h,".lib-confirm","确认清理").click(); await settle();
    const status = h.$(".lib-storage-dialog [role=status]");
    assert.equal(status.hidden,false);
    assert.match(status.textContent,/资料清理暂停/);
    assert.match(status.textContent,/构建缓存已释放 40 B/);
  } finally {h.close();}
});

test("library batch continues after bad files and retries retention without uploading again", async () => {
  const h = await harness();
  try {
    await openLibraryFixture(h,[]);
    const uploads = uploadRoutes(h);
    const library = h.routes.get("POST /api/library");
    let fail = true;
    h.routes.set("POST /api/library", opts => {
      const req = JSON.parse(opts.body);
      if (req.action === "keep" && uploads.get(req.id)?.name === "last.txt" && fail) {
        fail = false;
        return response({error:"保存失败"},503);
      }
      return library(opts);
    });
    const input = h.$("#library-page input[type=file]");
    Object.defineProperty(input,"files",{value:[new h.w.File(["aa"],"first.txt"),new h.w.File([],"empty.txt"),new h.w.File(["bb"],"last.txt")]});
    input.onchange(); await settle();
    assert.deepEqual([...uploads.values()].map(file => file.name),["first.txt","last.txt"]);
    const list = h.$(".lib-upload-results");
    assert.match(list.textContent,/first\.txt · 已保存/);
    assert.match(list.textContent,/empty\.txt · 每个文件/);
    assert.match(list.textContent,/last\.txt · 保存失败/);
    const retry = libraryButton(h,"#library-page","重试失败的文件");
    assert.equal(retry.hidden,false);
    retry.click(); await settle();
    assert.match(list.textContent,/last\.txt · 已保存/);
    assert.equal(uploads.size,2);
    assert.equal(retry.hidden,true);
  } finally {h.close();}
});

test("library picker selects whole file rows, supports Enter and enforces the attachment limit", async () => {
  const h = await harness(); try {
    const files = Array.from({length:6}, (_,i) => libraryFile((i+1).toString(16), "manual-"+i+".txt"));
    await openLibraryFixture(h,files); h.$("#btn-new").click(); await settle();
    h.$("#btn-attach").click(); h.$("#attach-library").click(); await settle();
    const rows = [...h.$(".lib-picker").querySelectorAll(".lib-row")];
    for (const row of rows) row.querySelector(".lib-file-title").click();
    assert.equal(h.$(".lib-picker").querySelectorAll("input:checked").length,5);
    assert.equal(rows[5].querySelector("input").checked,false);
    assert.match(h.$(".lib-picker .lib-feedback").textContent,/超过/);
    assert.equal(h.$(".lib-detail"),null);
    assert.equal(h.calls.some(call=>call.key.endsWith("/content")),false);
    assert.equal(h.calls.some(call=>call.key==="POST /api/library"&&JSON.parse(call.opts.body).action==="touch"),false);
    rows[0].querySelector("input").dispatchEvent(new h.w.KeyboardEvent("keydown",{key:"Enter",bubbles:true,cancelable:true}));
    assert.equal(rows[0].querySelector("input").checked,false);
    rows[5].click(); assert.equal(rows[5].querySelector("input").checked,true);
    assert.equal(h.$(".lib-picker .lib-primary").textContent,"添加到对话");
    assert.equal(h.$(".lib-selection-count").textContent,"5 份已选");
    h.$(".lib-picker .lib-primary").click(); await settle();
    assert.deepEqual([...h.t.currentFiles()].map(file=>file.id),files.slice(1).map(file=>file.id));
    assert.equal(h.calls.some(call=>call.key.startsWith("POST /api/uploads")),false);
  } finally {h.close();}
});

test("library picker retains selected IDs through view switches and server search", async () => {
  const h = await harness(); try {
    const manual=libraryFile("d","manual.txt"),other=libraryFile("e","diagram.pdf");
    await openLibraryFixture(h,[manual,other]);h.$("#btn-new").click();await settle();
    h.$("#btn-attach").click();h.$("#attach-library").click();await settle();
    h.$(".lib-picker .lib-file-title").click();
    h.$(".lib-picker .lib-view-toggle").click();await settle();
    assert.equal(h.$(".lib-select-list").classList.contains("lib-grid"),true);
    [...h.$(".lib-picker").querySelectorAll(".lib-file-title")][1].click();
    assert.equal(h.$(".lib-selection-count").textContent,"2 份已选");
    h.$(".lib-picker .lib-view-toggle").click();await settle();
    assert.equal(h.$(".lib-picker").querySelectorAll("input:checked").length,2);
    h.routes.set("GET /api/library?search=manual",()=>response({files:[manual],nextCursor:null}));
    const search=h.$(".lib-picker input[type=search]");search.value="manual";search.dispatchEvent(new h.w.Event("input"));
    await new Promise(resolve=>setTimeout(resolve,250));await settle();
    assert.equal(h.$(".lib-picker").querySelectorAll(".lib-row").length,1);
    assert.equal(h.$(".lib-picker input[type=checkbox]").checked,true);
    h.$(".lib-picker .lib-primary").click();await settle();
    assert.deepEqual([...h.t.currentFiles()].map(file=>file.id),[manual.id,other.id]);
    assert.equal(h.calls.some(call=>call.key.startsWith("POST /api/uploads")||call.key.endsWith("/content")),false);
  } finally {h.close();}
});


test("library picker Cancel clears filtered selection while Close dismisses without attaching", async () => {
  const h=await harness();try {
    const files=[libraryFile("a","manual.txt"),libraryFile("b","drawing.pdf")];
    await openLibraryFixture(h,files);h.$("#btn-new").click();await settle();
    h.$("#btn-attach").click();h.$("#attach-library").click();await settle();
    assert.equal(h.$(".lib-picker .lib-dialog-actions").hidden,true);
    assert.equal(h.$(".lib-picker .lib-tabs"),null);
    h.$(".lib-picker .lib-file-title").click();
    assert.equal(h.$(".lib-picker .lib-dialog-actions").hidden,false);
    h.routes.set("GET /api/library?search=missing",()=>response({files:[],nextCursor:null}));
    const search=h.$(".lib-picker input[type=search]");search.value="missing";search.dispatchEvent(new h.w.Event("input"));
    await new Promise(resolve=>setTimeout(resolve,250));await settle();
    libraryButton(h,".lib-picker","取消").click();await settle();
    assert.ok(h.$(".lib-picker"));assert.equal(h.$(".lib-picker .lib-dialog-actions").hidden,true);
    search.value="";search.dispatchEvent(new h.w.Event("input"));
    await new Promise(resolve=>setTimeout(resolve,250));await settle();
    assert.equal(h.$(".lib-picker").querySelectorAll("input:checked").length,0);
    h.$(".lib-picker .lib-file-title").click();h.$(".lib-picker .lib-dialog-header .lib-icon-button").click();await settle();
    assert.equal(h.$(".lib-picker"),null);assert.equal(h.t.currentFiles().length,0);
    assert.equal(h.calls.some(c=>c.key==="POST /api/library"&&JSON.parse(c.opts.body).action==="touch"),false);
    assert.equal(h.calls.some(c=>c.key.startsWith("POST /api/uploads")),false);
  }finally{h.close();}
});


test("library image thumbnails are explicit, aborted on close and release object URLs on view changes", async () => {
  const h=await harness();try {
    const image=libraryFile("a","diagram.png",{image:true});let created=0,revoked=0;
    h.w.URL.createObjectURL=()=>{created++;return "blob:thumbnail";};h.w.URL.revokeObjectURL=()=>revoked++;
    await openLibraryFixture(h,[image]);h.$("#btn-new").click();await settle();
    h.$("#btn-attach").click();h.$("#attach-library").click();await settle();
    assert.equal(h.calls.some(c=>c.key.endsWith("/content")),false);
    const pending=deferred();h.routes.set("GET /api/uploads/"+image.id+"/content",()=>pending.promise);
    h.$(".lib-picker .lib-view-toggle").click();await settle();
    const request=h.calls.find(c=>c.key.endsWith("/content"));assert.ok(request);
    h.$(".lib-picker .lib-dialog-header .lib-icon-button").click();await settle();assert.equal(request.opts.signal.aborted,true);
    pending.resolve({...response({}),blob:async()=>new h.w.Blob(["image"],{type:"image/png"})});await settle();
    assert.equal(created,0);
    h.routes.set("GET /api/uploads/"+image.id+"/content",()=>({...response({}),blob:async()=>new h.w.Blob(["image"],{type:"image/png"})}));
    h.$("#btn-attach").click();h.$("#attach-library").click();await settle();
    h.$(".lib-picker .lib-view-toggle").click();await settle();
    assert.equal(created,1);assert.ok(h.$(".lib-picker .lib-file-icon img"));
    h.$(".lib-picker .lib-view-toggle").click();await settle();assert.equal(revoked,1);
    assert.equal(h.$(".lib-picker .lib-file-icon img"),null);
    assert.equal(h.calls.some(c=>c.key.startsWith("POST /api/uploads")),false);
  }finally{h.close();}
});

test("plaintext MQTT verification reports TCP readiness without claiming TLS authentication",async()=>{
  const h=await harness();try{
    const pkg={...packageFixture('plain-trial'),runtime:'native',protocol:'mqtt-client',configSchema:{type:'object',properties:{}}},data=pluginData([pkg]);
    data.instances=[{id:'plain-trial-device',plugin:pkg.id,name:'Plain MQTT',enabled:false,config:{transportSecurity:'none'}}];
    await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();
    h.routes.set('POST /api/plugins',opts=>{const request=JSON.parse(opts.body);if(request.action==='native.trial'){assert.equal(request.config.transportSecurity,'none');return response({id:'trial-plain'});}if(request.action==='native.trial.get')return response({phase:'trial_success',data:{protocol:'mqtt-client',state:'online',ok:true,tlsAuthenticated:false,transportSecurity:'none'}});return response({});});
    [...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='验证连接与订阅').click();
    await new Promise(resolve=>setTimeout(resolve,650));await settle();assert.match(h.$('.pl-editor').textContent,/TCP 与 MQTT 验证成功/);assert.doesNotMatch(h.$('.pl-editor').textContent,/TLS 与 MQTT 验证成功/);
  }finally{h.close();}
});
test("MQTT security selection hides certificate requirements, updates standard ports and preserves a custom port",async()=>{
  const h=await harness();try{
    const pkg={...packageFixture('mode-mqtt'),runtime:'native',protocol:'mqtt-client',configSchema:{type:'object',properties:{
      transportSecurity:{type:'string',title:'通信模式',enum:['tls','none'],enumNames:['TLS（加密）','TCP（明文）'],default:'none'},
      channels:{type:'object',properties:{device:{type:'object',properties:{port:{type:'integer',title:'端口',default:1883,mqttPort:true}}}}},
      caCertificate:{type:'string',title:'受信任 CA 证书',format:'certificate-pem',requiredWhenVisible:true,visibleWhen:{key:'transportSecurity',values:['tls']}}
    }}};
    const data=pluginData([pkg]);
    await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='添加设备').click();
    const form=h.$('.pl-editor form'),mode=modbusField(form,'通信模式'),port=modbusField(form,'端口'),cert=modbusField(form,'受信任 CA 证书');
    assert.equal(mode.value,'1');assert.equal(port.value,'1883');assert.equal(cert.disabled,true);assert.equal(cert.closest('.pl-conditional-fields').hidden,true);
    modbusField(form,'设备名称').value='MQTT';assert.equal(form.checkValidity(),true);
    mode.value='0';mode.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(port.value,'8883');assert.equal(cert.required,true);assert.equal(cert.disabled,false);
    mode.value='1';mode.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(port.value,'1883');assert.equal(form.checkValidity(),true);
    port.value='11883';mode.value='0';mode.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(port.value,'11883');assert.equal(cert.disabled,false);assert.equal(form.checkValidity(),false);
    mode.value='1';mode.dispatchEvent(new h.w.Event('change',{bubbles:true}));let saved;
    h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'mode-device'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(saved.config.transportSecurity,'none');assert.equal(saved.config.channels.device.port,11883);assert.equal(Object.hasOwn(saved.config,'caCertificate'),false);
  }finally{h.close();}
});
test("new OPC UA defaults to None without certificates and restores signing controls when selected",async()=>{
  const h=await harness();try{
    const visibleWhen={key:'securityMode',values:['Sign','SignAndEncrypt']};
    const pkg={...packageFixture('mode-ua'),runtime:'native',protocol:'opcua-server',configSchema:{type:'object',properties:{
      securityMode:{type:'string',title:'安全模式',enum:['SignAndEncrypt','Sign','None'],default:'None'},
      securityPolicy:{type:'string',title:'安全策略',enum:['Aes256_Sha256_RsaPss','Basic256Sha256','None'],default:'Aes256_Sha256_RsaPss',hiddenValue:'None',visibleWhen},
      certificate:{type:'string',title:'本机应用证书',format:'certificate-pem',requiredWhenVisible:true,visibleWhen},
      privateKey:{type:'string',title:'本机应用私钥',format:'private-key-pem',writeOnly:true,requiredWhenVisible:true,visibleWhen},
      allowWrite:{type:'boolean',title:'允许非加密连接写入本地节点',default:false,visibleWhen:{key:'securityMode',values:['None']}}
    }}};
    const data=pluginData([pkg]);
    await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-editor').querySelectorAll('button')].find(b=>b.textContent==='继续配置').click();
    const form=h.$('.pl-editor form'),mode=modbusField(form,'安全模式'),cert=modbusField(form,'本机应用证书'),key=modbusField(form,'本机应用私钥'),policy=modbusField(form,'安全策略'),write=modbusField(form,'允许非加密连接写入本地节点');
    assert.equal(mode.value,'2');assert.equal(policy.options.length,2);
    assert.equal(cert.disabled,true);assert.equal(key.disabled,true);assert.equal(write.disabled,false);assert.equal(write.checked,false);assert.equal(form.checkValidity(),true);
    mode.value='1';mode.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(cert.disabled,false);assert.equal(key.required,true);assert.equal(form.checkValidity(),false);
    mode.value='2';mode.dispatchEvent(new h.w.Event('change',{bubbles:true}));let saved;
    h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'mode-service'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();
    assert.equal(saved.config.securityMode,'None');assert.equal(saved.config.securityPolicy,'None');assert.equal(saved.config.allowWrite,false);assert.equal(Object.hasOwn(saved.config,'certificate'),false);assert.equal(Object.hasOwn(saved.config,'privateKey'),false);
  }finally{h.close();}
});

test("editing existing implicit and explicit encrypted instances preserves their selected modes",async()=>{
  for(const [protocol,key,mode] of [['mqtt-client','transportSecurity','tls'],['mqtt-broker','transportSecurity','tls'],['opcua-client','securityMode','SignAndEncrypt'],['opcua-server','securityMode','Sign']]){
    const h=await harness();try{
      const ua=protocol.startsWith('opcua'),pkg={...packageFixture('legacy-mode'),runtime:'native',protocol,configSchema:{type:'object',properties:{[key]:{type:'string',title:'Mode',enum:ua?['SignAndEncrypt','Sign','None']:['tls','none'],default:ua?'None':'none'}}}};
      const data=pluginData([pkg]);data.instances=[{id:'legacy-device',plugin:pkg.id,name:'Existing',enabled:false,config:mode==='Sign'?{[key]:mode}:{}}];
      await openPluginFixture(h,data);h.$('.pl-row').click();[...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='配置').click();
      const form=h.$('.pl-editor form');assert.equal(modbusField(form,'Mode').value,mode==='Sign'?'1':'0');
      let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'legacy-device'});});
      form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.equal(saved.config[key],mode);
    }finally{h.close();}
  }
});

const submittedPluginContext = (file, source='submission') => ({source,protocol:'modbus-rtu',
  answers:{connection:'serial',port:'COM1',parameters:'9600 8 N 1',password:'do-not-render'},
  attachments:[file],workspace:'/private/workspace',developerInstructions:'do-not-render'});

test("plugin history displays submitted settings and documents with safe text, translated copying and reusable file ownership",async()=>{
  const h=await harness();try{
    const file={id:'c'.repeat(32),name:'TP1608P1.1 TP1708P1.1 采集板规格书 <literal>.docx',mime:'application/octet-stream',size:512,image:false};
    const context=submittedPluginContext(file),goal='每10秒采集8通道的数据';
    h.routes.set('GET /api/threads/a/items',()=>response({items:[{type:'user_message',input:[{text:goal}],attachments:[file],pluginContext:context}]}));
    h.t.selectThread('a');await settle();const body=h.$('.msg-user');
    assert.match(body.querySelector('.bubble').textContent,/每10秒采集8通道的数据\n\n协议：Modbus RTU\n串口：COM1\n通信参数：9600 8 N 1/);
    assert.equal(body.querySelectorAll('.message-file').length,1);assert.equal(body.querySelector('.attachment-name').textContent,file.name);
    assert.equal(body.querySelector('img'),null);assert.doesNotMatch(body.textContent,/do-not-render|\/private\/workspace/);
    let copied;Object.defineProperty(h.w.navigator,'clipboard',{value:{writeText:async text=>{copied=text;}}});
    body.querySelector('.copy-message').click();await settle();assert.equal(copied,body.querySelector('.bubble').textContent);
    await h.t.setLanguage('en',true);body.querySelector('.copy-message').click();await settle();
    assert.match(copied,/Protocol：Modbus RTU/);assert.match(copied,/Serial port：COM1/);assert.match(copied,/Communication settings：9600 8 N 1/);
    body.querySelector('.reuse-message').click();assert.equal(h.$('#input').value,copied);assert.equal(h.t.currentFiles()[0].fromLibrary,true);
    h.$('.attachment-remove').click();await settle();assert.equal(h.calls.some(c=>c.key.endsWith('/'+file.id+'/delete')),false);
  }finally{h.close();}
});

test("plugin creation shows the same complete initial context live and after history reload without changing the model message",async()=>{
  const h=await harness();try{
    const file={id:'d'.repeat(32),name:'protocol.docx',size:600,image:false},context=submittedPluginContext(file);
    const task={id:'complete-context',goal:'Read eight channels',phase:'draft',protocol:'modbus-rtu',messageContext:context};
    const data=pluginData();data.tasks=[task];h.routes.set('POST /api/threads',()=>response({thread:{id:'context-thread'}}));
    h.routes.set('POST /api/plugins',opts=>response({...task,...JSON.parse(opts.body)}));
    await openPluginFixture(h,data);await submitPluginGoal(h,task.goal);
    const shown=h.$('.msg-user .bubble').textContent;assert.match(shown,/COM1/);assert.match(shown,/9600 8 N 1/);assert.equal(h.$('.msg-user .attachment-name').textContent,file.name);
    const sent=JSON.parse(h.calls.find(c=>c.key==='POST /api/threads/context-thread/turns').opts.body);
    const {timeZone,...body}=sent;assert.deepEqual(body,{text:task.goal});assert.ok(Number.isInteger(timeZone.offsetMinutes)&&typeof timeZone.name==='string');
    assert.equal(h.calls.some(c=>c.key==='POST /api/uploads'),false);
    h.emit('turn_completed',{threadId:'context-thread',status:'completed'});
    h.routes.set('GET /api/threads/context-thread/items',()=>response({items:[{type:'user_message',input:[{text:task.goal}],attachments:[],pluginContext:context}]}));
    await h.t.loadHistory(h.t.getView('context-thread'));
    assert.equal(h.$('.msg-user .bubble').textContent,shown);assert.equal(h.$('.msg-user').querySelectorAll('.message-file').length,1);
  }finally{h.close();}
});

test("unavailable plugin documents keep their names and task provenance without downloads or reuse",async()=>{
  const h=await harness();try{
    const file={id:'e'.repeat(32),name:'deleted-reference.docx',unavailable:true};
    h.routes.set('GET /api/threads/a/items',()=>response({items:[{type:'user_message',input:[{text:'Read a meter'}],pluginContext:submittedPluginContext(file,'task')}]}));
    h.t.selectThread('a');await settle();const body=h.$('.msg-user');
    assert.match(body.querySelector('.bubble').textContent,/任务信息/);assert.equal(body.querySelector('.message-file').disabled,true);
    assert.match(body.querySelector('.attachment-state').textContent,/原件已删除或不可用/);assert.equal(body.querySelector('.attachment-name').textContent,file.name);
    body.querySelector('.message-file').click();assert.equal(h.calls.some(c=>c.key.endsWith('/content')),false);
    body.querySelector('.reuse-message').click();assert.equal(h.t.currentFiles().length,0);assert.match(h.$('#input').value,/COM1/);
  }finally{h.close();}
});

test("a failed initial plugin send preserves display context for a manual retry and clears it after acceptance",async()=>{
  const h=await harness();try{
    const file={id:'f'.repeat(32),name:'meter.docx',size:100,image:false},task={id:'retry-context',goal:'Read documented values',phase:'draft',messageContext:submittedPluginContext(file)};
    const data=pluginData();data.tasks=[task];h.routes.set('POST /api/threads',()=>response({thread:{id:'context-retry'}}));
    h.routes.set('POST /api/plugins',opts=>response({...task,...JSON.parse(opts.body)}));
    h.routes.set('POST /api/threads/context-retry/turns',()=>response({error:'offline'},503));
    await openPluginFixture(h,data);await submitPluginGoal(h,task.goal);
    assert.equal(h.$('.msg-user'),null);assert.equal(h.$('#input').value,task.goal);
    h.routes.set('POST /api/threads/context-retry/turns',()=>response({turn:{id:'accepted'}}));
    await h.t.doSend();assert.match(h.$('.msg-user .bubble').textContent,/9600 8 N 1/);assert.equal(h.$('.msg-user .attachment-name').textContent,file.name);
    assert.equal(h.t.getView('context-retry').pluginSubmission,undefined);
    h.emit('turn_completed',{threadId:'context-retry',status:'completed'});
    h.$('#input').value='A later question';await h.t.doSend();
    const bubbles=[...h.w.document.querySelectorAll('.msg-user .bubble')];assert.equal(bubbles.at(-1).textContent,'A later question');
  }finally{h.close();}
});
test("a bound plugin task restores its first goal only when the saved chat history is empty",async()=>{
  const file={id:'f'.repeat(32),name:'meter.docx',size:100,image:false};
  const task={id:'restored-task',threadId:'restored-plugin-thread',goal:'Read the documented meter',phase:'working'};
  const details={...task,messageContext:submittedPluginContext(file)};
  for(const [hasHistory,replacement,recover,direct] of [[false,false,true],[true,false,false],[false,true,false],[false,false,true,true]]){
    const h=await harness();try{
      const data=pluginData();data.tasks=[{...task,replacementThread:replacement}];
      const thread='/api/threads/'+task.threadId;
      h.routes.set('GET '+thread+'/items',()=>response({
        items:hasHistory?[{type:'user_message',input:[{text:task.goal}]}]:[],
        pluginTask:{...details,replacementThread:replacement},
      }));
      if(direct)h.t.selectThread(task.threadId);
      else{
        await openPluginFixture(h,data);
        h.t.store.showPluginTask(task.id);
      }
      await settle();
      assert.equal(h.t.store.curThreadId,task.threadId);
      assert.equal(h.calls.some(call=>call.key.endsWith('/turns')),false);
      assert.equal(h.$('#input').value,recover?task.goal:'');
      if(recover){
        h.routes.set('POST '+thread+'/turns',()=>response({turn:{id:'accepted'}}));
        await h.t.doSend();
        assert.equal(h.$('.msg-user .attachment-name').textContent,file.name);
        assert.equal(h.calls.filter(call=>call.key==='POST '+thread+'/turns').length,1);
      }
    }finally{h.close();}
  }
});

function confirmationFixture({installed=false,missing=false,service=false}={}) {
  const channel={type:'object',required:['transport','path','baud','dataBits','parity','stopBits'],properties:{
    transport:{type:'string',enum:['serial'],default:'serial'},path:{type:'string',title:'串口',format:'serial-port'},
    baud:{type:'integer',title:'波特率',enum:[9600,19200],default:9600},dataBits:{type:'integer',title:'数据位',enum:[8],default:8},
    parity:{type:'string',title:'校验',enum:['none','even'],default:'none'},stopBits:{type:'integer',title:'停止位',enum:[1,2],default:1}}};
  const schema=service?{type:'object',required:['allowWrite'],properties:{allowWrite:{type:'boolean',title:'允许写入',default:false}}}:
    {type:'object',required:['channels','unitId','pollInterval','timeoutMs'],properties:{channels:{type:'object',properties:{device:channel}},
      unitId:{type:'integer',title:'站号',default:1},pollInterval:{type:'number',title:'采集周期',default:10},timeoutMs:{type:'integer',title:'超时',default:1000}}};
  const config=service?{allowWrite:false}:{channels:{device:{transport:'serial',path:missing?'':'COM1',baud:9600,dataBits:8,parity:'none',stopBits:1}},unitId:1,pollInterval:10,timeoutMs:1000};
  const definition={id:'confirmed-meter',name:'温度采集',protocol:service?'modbus-tcp-server':'modbus-rtu',runtime:'native',version:'1.0.0',
    points:[{key:'temperature',name:'温度',address:0,type:'float32',function:3,byteOrder:'ABCD'}],configSchema:schema,installed:true,enabled:true,tools:[]};
  const task={id:'f'.repeat(32),threadId:'a',goal:'每10秒采集温度',phase:installed?'installed':missing?'needs_input':'review',protocol:definition.protocol,nativeDraft:definition,
    setup:{ready:!missing,revision:'review-v1',config,name:definition.name,instanceId:'',enabled:false,state:missing?'needs_input':'review'}};
  if(installed)task.plugin=definition.id;
  const data={...pluginData(installed?[definition]:[]),tasks:[task],protocols:[{id:definition.protocol,name:service?'Modbus TCP Server':'Modbus RTU',configSchema:schema}],
    serialPorts:['COM1'],serialPortOptions:[{name:'COM1',path:'COM1'}]};
  function saved(start){
    task.plugin=definition.id;task.phase='installed';task.setup={...task.setup,revision:start?'active-v2':'saved-v2',instanceId:task.id,enabled:start,state:start?'active':'saved'};
    if(!data.plugins.length)data.plugins.push(definition);
    if(!data.instances.length)data.instances.push({id:task.id,plugin:definition.id,name:definition.name,config:task.setup.config,enabled:start});
    else data.instances[0].enabled=start;
  }
  return {data,task,definition,saved};
}
async function openConfirmation(h,fixture) {
  h.routes.set('GET /api/plugins',()=>response(fixture.data));
  h.routes.set('GET /api/threads/a/items',()=>response({items:[{type:'user_message',input:[{text:fixture.task.goal}]},{type:'agent_message',text:'配置已生成。'}],pluginTask:fixture.task}));
  h.t.selectThread('a');await settle();
  const sheet=h.$('link[href^="/plugins.css"]');if(sheet?.onload)sheet.dispatchEvent(new h.w.Event('load'));
  await settle();assert.ok(h.$('.plugin-task-view .pl-task-card'));
}
const confirmationField=(h,title)=>[...h.$('.pl-task-card').querySelectorAll('.pl-field')]
  .find(label=>label.querySelector(':scope > span')?.textContent===title)?.querySelector(':scope > input,:scope > select,:scope > textarea');
test('a legacy definition proposal attaches the installed plugin to the current chat without applying it',async()=>{
  const h=await harness(),f=confirmationFixture();
  try{
    f.data.tasks=[];f.data.plugins=[{...f.definition,version:'1.0.0',installed:true}];
    f.task.conversationOnly=true;f.task.nativeDraft={...f.definition,version:'1.0.1'};
    f.task.setup={definitionOnly:true,ready:true,state:'review',revision:'package-v1'};
    await openConfirmation(h,f);
    let card=h.$('.pl-task-card');
    assert.equal(card.querySelector('input,select,form'),null);
    assert.equal(card.querySelector('button').textContent,'添加到对话');
    assert.match(card.textContent,/1\.0\.1/);
    card.querySelector('button').click();await settle();
    assert.equal(h.t.store.resources.get(h.t.store.curThreadId)[0].id,f.definition.id);
    assert.ok(!h.calls.some(c=>c.key==='POST /api/plugins'&&['task.activate','native.save','task.create'].includes(JSON.parse(c.opts.body).action)));
  }finally{h.close();}
});
test('task confirmation stays in conversation and save-for-later creates its device through one request',async()=>{
  const h=await harness(),f=confirmationFixture();
  try {
    await openConfirmation(h,f);assert.equal(h.$('#plugins-page').hidden,true);assert.match(h.$('.pl-task-card').textContent,/COM1/);
    assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
    h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);assert.equal(body.action,'task.activate');assert.equal(body.start,false);assert.equal(body.revision,'review-v1');assert.equal(body.config.channels.device.path,'COM1');f.saved(false);return response(f.task);});
    [...h.$('.pl-task-card').querySelectorAll('button')].find(b=>b.textContent==='保存，稍后启动').click();await settle();
    assert.match(h.$('.pl-task-card .pl-status').textContent,/已保存未启动/);assert.equal(f.data.instances.length,1);
    assert.equal(h.$('#plugins-page').hidden,true);assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,1);
    assert.equal(h.$('.pl-task-card .pl-task-actions .pl-primary').textContent,'启动采集');
  }finally{h.close();}
});
test('task confirmation keeps a missing-configuration action visible and submits only the completed fields',async()=>{
  const h=await harness(),f=confirmationFixture({missing:true});
  try {
    await openConfirmation(h,f);let primary=h.$('.pl-task-card .pl-primary');assert.equal(primary.textContent,'补充配置');primary.click();await settle();
    assert.equal(h.$('.pl-task-connection').open,true);primary.click();await settle();assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
    const port=confirmationField(h,'串口（COM 口）');assert.ok(port);port.value='COM1';port.dispatchEvent(new h.w.Event('change',{bubbles:true}));
    h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);assert.equal(body.action,'task.activate');assert.equal(body.start,true);assert.equal(body.config.channels.device.path,'COM1');f.task.setup.config=body.config;f.task.setup.ready=true;f.saved(true);return response(f.task);});
    primary.click();await settle();assert.equal(f.data.instances.length,1);assert.equal(h.$('.pl-task-card .pl-task-actions .pl-primary').textContent,'停止采集');
  }finally{h.close();}
});
test('task confirmation distinguishes queued connection from valid data and offers stop in place',async()=>{
  const h=await harness(),f=confirmationFixture();
  try {
    await openConfirmation(h,f);
    h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='task.activate')f.saved(true);else{assert.equal(body.action,'instance.stop');f.saved(false);}return response(f.task);});
    h.$('.pl-task-card .pl-primary').click();await settle();assert.equal(h.$('.pl-task-card .pl-status').textContent,'正在连接');
    f.data.runtime=[{id:f.task.id,phase:'running',connectedChannels:1,data:{protocol:'modbus-rtu',ok:false,channels:[]}}];
    await h.t.store.mountPluginTask(f.task,h.$('.plugin-task-view'));assert.equal(h.$('.pl-task-card .pl-status').textContent,'已连接，等待数据');
    f.data.runtime[0].data={protocol:'modbus-rtu',ok:true,channels:[{name:'温度',key:'temperature',value:25.5,status:'ok'}]};
    await h.t.store.mountPluginTask(f.task,h.$('.plugin-task-view'));assert.equal(h.$('.pl-task-card .pl-status').textContent,'采集中');
    h.$('.pl-task-card > details.pl-data').open=true;h.$('.pl-task-card > details.pl-data').dispatchEvent(new h.w.Event('toggle'));
    assert.match(h.$('.pl-task-card > details.pl-data .pl-channel-table').textContent,/25.5/);assert.match(h.$('.pl-task-card > details.pl-data .pl-channel-table').textContent,/有效/);
    h.$('.pl-task-card .pl-primary').click();await settle();assert.equal(f.task.setup.enabled,false);assert.equal(h.$('.pl-task-card .pl-status').textContent,'已保存未启动');
  }finally{h.close();}
});
test('task confirmation blocks duplicate starts and preserves user configuration after a failed request',async()=>{
  const h=await harness(),f=confirmationFixture(),pending=deferred();
  try {
    await openConfirmation(h,f);let requests=0;
    h.routes.set('POST /api/plugins',()=>{requests++;return pending.promise;});
    const primary=h.$('.pl-task-card .pl-primary');primary.click();primary.click();await settle();assert.equal(requests,1);assert.equal(primary.disabled,true);
    pending.resolve(response({error:'串口暂不可用'},503));await settle();assert.match(h.$('.pl-task-error').textContent,/串口暂不可用/);
    assert.equal(primary.disabled,false);assert.equal(confirmationField(h,'串口（COM 口）').value,'COM1');
    h.routes.set('POST /api/plugins',opts=>{assert.equal(JSON.parse(opts.body).config.channels.device.path,'COM1');f.saved(true);return response(f.task);});
    primary.click();await settle();assert.equal(f.data.instances.length,1);assert.equal(f.task.setup.enabled,true);
  }finally{h.close();}
});
test('task confirmation preserves edits on background updates and requires explicit reload after a conflict',async()=>{
  const h=await harness(),f=confirmationFixture();
  try {
    await openConfirmation(h,f);const host=h.$('.plugin-task-view'),name=confirmationField(h,'设备名称');
    h.$('.pl-task-connection').open=true;name.value='My revised device';name.dispatchEvent(new h.w.Event('input',{bubbles:true}));name.focus();
    f.task.setup={...f.task.setup,revision:'external-update',name:'Changed elsewhere'};await h.t.store.mountPluginTask(f.task,host);
    assert.equal(confirmationField(h,'设备名称'),name);assert.equal(name.value,'My revised device');assert.equal(h.w.document.activeElement,name);
    assert.equal([...h.$('.pl-task-card').querySelectorAll('button')].find(b=>b.textContent==='重新载入配置').hidden,false);
    h.routes.set('POST /api/plugins',opts=>{assert.equal(JSON.parse(opts.body).revision,'review-v1');return response({error:'配置已更新，请重新载入并核对后再确认'},409);});
    h.$('.pl-task-card .pl-primary').click();await settle();assert.equal(name.value,'My revised device');assert.match(h.$('.pl-task-error').textContent,/配置已更新/);
    [...h.$('.pl-task-card').querySelectorAll('button')].find(b=>b.textContent==='重新载入配置').click();await settle();assert.equal(confirmationField(h,'设备名称').value,'Changed elsewhere');
  }finally{h.close();}
});
test('a saved template keeps its submitted settings in chat and the package offers device configuration',async()=>{
  const h=await harness(),f=confirmationFixture({installed:true});
  try {
    await openConfirmation(h,f);assert.equal(h.$('.pl-task-card .pl-primary').textContent,'继续配置并启动');
    h.$('#btn-plugins').click();await settle();h.$('.pl-row').click();await settle();
    assert.equal(h.$('.pl-editor .pl-task-card'),null);
    assert.ok([...h.$('.pl-editor').querySelectorAll('button')].some(b=>b.textContent==='添加设备'));
    h.t.selectThread('a');await settle();
    assert.equal(h.$('#plugins-page').hidden,true);
    assert.match(h.$('.plugin-task-view .pl-task-card').textContent,/9600 8 N 1/);
    h.$('#btn-new').click();await settle();await h.t.setLanguage('en');assert.equal(h.$('.plugin-task-view .pl-task-card'),null);
  }finally{h.close();}
});
test('task confirmation supports service startup with required false boolean settings',async()=>{
  const h=await harness(),f=confirmationFixture({service:true});
  try {
    await openConfirmation(h,f);assert.equal(h.$('.pl-task-card .pl-primary').textContent,'确认并启动服务');
    assert.equal(h.$('.pl-task-card input'),null);assert.equal(h.$('.pl-task-connection').open,false);
    h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);assert.equal(body.config.allowWrite,false);assert.equal(body.start,true);f.saved(true);return response(f.task);});
    h.$('.pl-task-card .pl-primary').click();await settle();assert.equal(f.data.instances.length,1);assert.equal(h.$('.pl-task-card .pl-primary').textContent,'停止服务');
    await h.t.setLanguage('en');assert.equal(h.$('.pl-task-card .pl-primary').textContent,'Stop service');
  }finally{h.close();}
});
test('task confirmation remains lazy for ordinary conversations and ignores a late snapshot after logout',async()=>{
  const h=await harness(),f=confirmationFixture(),pending=deferred();
  try {
    h.t.selectThread('a');await settle();assert.equal(h.calls.filter(c=>c.key==='GET /api/plugins').length,0);
    h.routes.set('GET /api/plugins',()=>pending.promise);
    h.routes.set('GET /api/threads/b/items',()=>response({items:[],pluginTask:{...f.task,threadId:'b'}}));
    h.t.selectThread('b');await settle();const sheet=h.$('link[href^="/plugins.css"]');sheet.dispatchEvent(new h.w.Event('load'));await settle();
    h.$('#btn-clear-token').click();await settle();pending.resolve(response(f.data));await settle();
    assert.equal(h.$('.plugin-task-view .pl-task-card'),null);assert.equal(h.t.store.views.size,0);
  }finally{h.close();}
});
test('task confirmation refreshes generated cards through the signed local API without navigating away',async()=>{
  const h=await harness(),f=confirmationFixture();
  try {
    h.routes.set('GET /api/plugins',()=>response(f.data));
    h.routes.set('GET /api/threads/a/items',()=>response({items:[],pluginTask:{id:f.task.id,threadId:'a',goal:f.task.goal,phase:'working'}}));
    h.t.selectThread('a');await settle();assert.equal(h.$('.pl-task-card'),null);
    h.routes.set('POST /api/plugins',opts=>{assert.equal(opts.headers['X-GW-Setup'],'1');assert.equal(JSON.parse(opts.body).action,'task.get');return response(f.task);});
    h.emit('plugins_changed',{});await settle();const sheet=h.$('link[href^="/plugins.css"]');sheet.dispatchEvent(new h.w.Event('load'));await settle();
    assert.ok(h.$('.plugin-task-view .pl-task-card'));assert.equal(h.$('#plugins-page').hidden,true);assert.equal(h.$('.pl-task-card .pl-primary').textContent,'确认并开始采集');
  }finally{h.close();}
});

test('deleting a conversation removes its creation workflow and a fresh form can modify the installed plugin',async()=>{
  for(const remote of [false,true]){
    const h=await harness(),f=confirmationFixture({installed:true});f.saved(true);
    try {
      await openConfirmation(h,f);
      const before=JSON.stringify([f.data.plugins,f.data.instances]);
      if(remote){
        h.emit('thread_deleted',{threadId:'unrelated'});await settle();
        assert.equal(h.t.store.curThreadId,'a');
        f.data.tasks=[];h.emit('thread_deleted',{threadId:'a'});
      }else{
        h.t.openThreadOptions('a');
        h.routes.set('POST /api/threads/a/delete',()=>response({error:'busy'},409));
        await h.$('#btn-thread-delete').onclick();assert.equal(h.t.store.curThreadId,'a');
        h.routes.set('POST /api/threads/a/delete',()=>{f.data.tasks=[];return response({ok:true});});
        await h.$('#btn-thread-delete').onclick();
      }
      await settle();assert.equal(h.t.store.curThreadId,null);
      h.$('#btn-plugins').click();await settle();assert.equal(h.$('#pl-catalog-menu'),null);
      assert.equal(JSON.stringify([f.data.plugins,f.data.instances]),before);
      pluginCreate(h);assert.equal(h.$('.pl-composer textarea').value,'');
      assert.equal(h.calls.some(c=>c.key==='POST /api/threads'),false);
    }finally{h.close();}
  }
});
test('cross-tab task deletion removes cached configuration cards and ignores late history snapshots',async()=>{
  const h=await harness(),f=confirmationFixture();
  try {
    await openConfirmation(h,f);const hold=deferred();h.routes.set('GET /api/threads/b/items',()=>hold.promise);h.t.selectThread('b');await settle();
    h.emit('plugin_task_deleted',{id:f.task.id});await settle();hold.resolve(response({items:[],pluginTask:{...f.task,threadId:'b'}}));await settle();
    assert.equal(h.t.getView('b').pluginNode.querySelector('.pl-task-card'),null);assert.match(h.t.getView('b').pluginNode.textContent,/创建任务已删除/);
    assert.equal(h.t.getView('a').pluginNode.querySelector('button'),null);assert.equal(h.calls.some(c=>c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).action==='task.delete'),false);
  }finally{h.close();}
});
test('a deleted task returned in history is informational and a not-found refresh removes stale actions',async()=>{
  const h=await harness(),f=confirmationFixture();
  try {
    h.routes.set('GET /api/threads/a/items',()=>response({items:[],pluginTask:{id:f.task.id,deleted:true}}));h.t.selectThread('a');await settle();
    assert.match(h.t.getView('a').pluginNode.textContent,/创建任务已删除/);assert.equal(h.$('.pl-task-card'),null);
    h.routes.set('GET /api/plugins',()=>response(f.data));h.routes.set('GET /api/threads/b/items',()=>response({items:[],pluginTask:f.task}));h.t.selectThread('b');await settle();h.$('link[href^="/plugins.css"]').dispatchEvent(new h.w.Event('load'));await settle();
    h.routes.set('POST /api/plugins',()=>response({error:'gone'},404));h.emit('plugins_changed',{});await settle();assert.equal(h.t.getView('b').pluginNode.querySelector('button'),null);
    assert.match(h.t.getView('b').pluginNode.textContent,/创建任务已删除/);
  }finally{h.close();}
});

test('all four service protocols create and bind a goal conversation before any installation',async()=>{
 for(const protocol of ['mqtt-broker','modbus-tcp-server','modbus-rtu-slave','opcua-server']){
  const h=await harness();try{
   const data=pluginData();data.protocols=creationProtocols();const task={id:'service-'+protocol,goal:'向客户端提供已有数据或消息服务',phase:'draft',protocol};
   h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='task.create'){assert.equal(body.protocol,protocol);assert.equal(body.goal,task.goal);data.tasks=[task];return response(task);}assert.equal(body.action,'task.update');return response({...task,...body});});
   await openPluginFixture(h,data);pluginCreate(h);const select=h.$('[data-protocol]');select.value=protocol;select.dispatchEvent(new h.w.Event('change'));const goal=h.$('.pl-composer textarea');assert.equal(goal.hidden,false);assert.equal(h.$('.pl-create-send').hidden,false);assert.equal(h.$('.pl-service-create'),null);assert.equal(h.$('.pl-create-form input[type=text]'),null);goal.value=task.goal;goal.dispatchEvent(new h.w.Event('input'));h.$('.pl-create-send').click();await settle();
   const created=h.calls.findIndex(c=>c.key==='POST /api/threads'),bound=h.calls.findIndex((c,i)=>i>created&&c.key==='POST /api/plugins'&&JSON.parse(c.opts.body).threadId),turn=h.calls.findIndex((c,i)=>i>created&&/POST \/api\/threads\/[^/]+\/turns$/.test(c.key));
   assert.ok(created>=0&&bound>created&&turn>bound);assert.equal(JSON.parse(h.calls[created].opts.body).pluginTaskId,task.id);assert.equal(JSON.parse(h.calls[turn].opts.body).text,task.goal);assert.equal(h.$('#plugins-page').hidden,true);assert.equal(data.plugins.length,0);assert.equal(data.instances.length,0);
  }finally{h.close();}
 }
});
test('generated service confirmation shows real source names and starts without opening manual fields',async()=>{
 const h=await harness(),f=confirmationFixture({service:true});try{
  delete f.definition.points;f.definition.configSchema=modbusServerSchema();const mapping=localModbusMapping({source:'instance',sourceInstance:'source-meter',sourceKey:'temperature',writable:false,type:'float32',byteOrder:'ABCD',maxAgeMs:30000});delete mapping.initial;
  f.task.setup.config={listenAddress:'127.0.0.1',port:1502,unitId:1,maxConnections:64,idleTimeoutSec:60,allowedClients:['127.0.0.1/32'],mappings:[mapping]};
  f.data.plugins.push({...packageFixture('source-package'),points:[{key:'temperature',name:'一号温度',type:'float32'}]});f.data.instances.push({id:'source-meter',plugin:'source-package',name:'车间采集器',enabled:true});f.data.runtime.push({id:'source-meter',phase:'running',data:{channels:[{key:'temperature',value:25.5,quality:'good'}]}});
  await openConfirmation(h,f);assert.equal(h.$('.pl-task-card input'),null);assert.match(h.$('.pl-task-points').textContent,/车间采集器 · 一号温度/);assert.match(h.$('.pl-task-card').textContent,/127.0.0.1:1502/);assert.equal(h.calls.filter(c=>c.key==='POST /api/plugins').length,0);
  let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);assert.equal(posted.action,'task.activate');assert.equal(posted.start,true);assert.deepEqual(posted.config.mappings,[mapping]);f.task.phase='installed';f.task.plugin=f.definition.id;f.task.setup={...f.task.setup,enabled:true,ready:true,instanceId:f.task.id,revision:'service-started'};f.data.instances.push({id:f.task.id,plugin:f.definition.id,enabled:true,config:posted.config});return response(f.task);});
  h.$('.pl-task-card .pl-primary').click();await settle();assert.ok(posted);assert.equal(h.$('.pl-task-connection').open,false);assert.equal(h.$('.pl-task-card .pl-primary').textContent,'停止服务');
 }finally{h.close();}
});
test('generated Broker asks only for passwords in its card and preserves them through language and retry',async()=>{
 const h=await harness(),f=confirmationFixture({service:true,missing:true});try{
  delete f.definition.points;f.task.protocol=f.definition.protocol='mqtt-broker';f.definition.configSchema=brokerSchema();f.task.setup.credentialsOnly=true;f.task.setup.config={transportSecurity:'none',listenAddress:'127.0.0.1',port:1883,maxConnections:256,accounts:[{username:'line',clientPrefix:'line-',publishPrefix:'line/',subscribePrefix:'line/',allTopics:false}]};
  await openConfirmation(h,f);const pass=h.$('.pl-task-credentials input');assert.equal(pass.type,'password');assert.equal(h.$('.pl-task-card').querySelectorAll('input').length,1);assert.equal(h.$('.pl-task-connection').open,false);assert.match(h.$('.pl-task-card').textContent,/line\/.*line\//);pass.value='private-local-password';pass.dispatchEvent(new h.w.Event('input',{bubbles:true}));await h.t.setLanguage('en',true);assert.equal(h.$('.pl-task-credentials input'),pass);assert.equal(pass.value,'private-local-password');
  let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({error:'Retry service save'},503);});h.$('.pl-task-card .pl-primary').click();await settle();assert.equal(posted.action,'task.activate');assert.equal(posted.config.accounts[0].password,'private-local-password');assert.equal(pass.value,'private-local-password');assert.equal(f.task.setup.config.accounts[0].password,undefined);assert.equal(Object.values(h.w.sessionStorage).join('').includes('private-local-password'),false);
  h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);f.task.setup.config.accounts[0].passwordSet=true;f.task.setup.credentialsOnly=false;f.task.setup.ready=true;f.saved(true);return response(f.task);});h.$('.pl-task-card .pl-primary').click();await settle();assert.equal(h.$('.pl-task-credentials input'),null);assert.equal(h.$('.pl-task-card .pl-primary').textContent,'Stop service');
 }finally{h.close();}
});
test('a service with missing non-secret facts continues the same conversation instead of opening a blank form',async()=>{
 const h=await harness(),f=confirmationFixture({service:true,missing:true});try{
  await openConfirmation(h,f);assert.equal(h.$('.pl-task-card input'),null);assert.equal(h.$('.pl-task-card .pl-primary').textContent,'继续对话补齐');h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);assert.notEqual(body.action,'task.activate');assert.notEqual(body.action,'native.save');return response({...f.task,...body});});
  h.$('.pl-task-card .pl-primary').click();await settle();assert.equal(h.$('.pl-task-connection').open,false);assert.ok(h.calls.some(c=>c.key==='POST /api/threads/a/turns'));assert.equal(f.data.instances.length,0);
 }finally{h.close();}
});

test('service connection prefill remains optional and reaches the bound conversation with protocol-specific labels',async()=>{
 for(const protocol of ['modbus-tcp-server','modbus-rtu-slave','opcua-server','mqtt-broker']){
  const h=await harness();try{
   const data=pluginData();data.protocols=creationProtocols();data.serialPorts=['COM1','COM2'];data.serialPortOptions=[{name:'COM1',path:'/dev/ttyS8'},{name:'COM2',path:'/dev/ttyS3'}];await openPluginFixture(h,data);pluginCreate(h);
   const selector=h.$('[data-protocol]');selector.value=protocol;selector.dispatchEvent(new h.w.Event('change'));
   const toggle=h.$('.pl-connection-toggle');assert.equal(toggle.hidden,false);assert.equal(h.$('.pl-connection').hidden,true);toggle.click();
   const serial=protocol==='modbus-rtu-slave',address=protocol==='opcua-server'?'opc.tcp://192.0.2.7:4840':'192.0.2.7:2502';
   if(serial){const port=h.$('.pl-connection select[aria-label]')||[...h.$('.pl-connection').querySelectorAll('select')].find(c=>c.querySelector('option[value="COM2"]'));port.value='COM2';port.dispatchEvent(new h.w.Event('change',{bubbles:true}));const params=modbusField(h.$('.pl-connection'),'通信参数（知道时填写）');params.value='19200 8 E 2';params.dispatchEvent(new h.w.Event('input',{bubbles:true}));}
   else{const control=modbusField(h.$('.pl-connection'),protocol==='opcua-server'?'端点地址（知道时填写）':'监听地址（知道时填写）');control.value=address;control.dispatchEvent(new h.w.Event('input',{bubbles:true}));}
   let created;h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='task.create'){created=body;const task={id:'prefill-'+protocol,goal:body.goal,protocol,phase:'draft',answers:body.answers,messageContext:{source:'submission',protocol,answers:body.answers}};data.tasks=[task];return response(task);}return response({...data.tasks[0],...body});});
   const goal=h.$('.pl-composer textarea');goal.value='提供已有数据服务';goal.dispatchEvent(new h.w.Event('input'));h.$('.pl-create-send').click();await settle();
   assert.deepEqual(created.answers,serial?{connection:'serial',port:'COM2',parameters:'19200 8 E 2'}:{connection:'network',address});
   assert.equal(data.instances.length,0);const turn=h.calls.find(c=>/POST \/api\/threads\/[^/]+\/turns$/.test(c.key));assert.ok(turn);const {timeZone,...body}=JSON.parse(turn.opts.body);assert.deepEqual(body,{text:created.goal});assert.ok(Number.isInteger(timeZone.offsetMinutes));assert.match(h.$('.msg-user .bubble').textContent,serial?/COM2.*\n.*19200 8 E 2/:new RegExp((protocol==='opcua-server'?'端点地址':'监听地址')+'：'));
  }finally{h.close();}
 }
});

const plcModelCases = [
  {title:'Siemens S7', protocol:'siemens-s7', fieldName:'plcModel', value:'S7-200 SMART', goal:'Read DB1.DBW0'},
  {title:'MELSEC MC', protocol:'melsec-mc', fieldName:'mcPlcModel', value:'MELSEC iQ-F (FX5)', goal:'Read D100'},
];
for (const {title, protocol, fieldName, value, goal} of plcModelCases) {
  test(title+' PLC model is optional, survives draft restore, and appears in the first message',async()=>{
    const data=pluginData();data.protocols=creationProtocols();
    const selector='select[name="'+fieldName+'"]';
    const other=plcModelCases.find(item=>item.protocol!==protocol);
    const first=await harness();let snapshot;
    try {
      await openPluginFixture(first,data);pluginCreate(first);
      const protocolSelect=first.$('[data-protocol]'),model=first.$(selector);
      const otherModel=first.$('select[name="'+other.fieldName+'"]');
      const modelField=model.closest('.pl-field').parentElement;
      first.$('.pl-connection-toggle').click();
      assert.equal(modelField.hidden,true);
      protocolSelect.value=protocol;protocolSelect.dispatchEvent(new first.w.Event('change'));
      assert.equal(modelField.hidden,false);
      assert.equal(model.value,'');
      assert.equal(model.required,false);
      assert.equal([...model.options].some(option=>option.value===other.value),false);
      model.value=value;model.dispatchEvent(new first.w.Event('change'));
      protocolSelect.value=other.protocol;protocolSelect.dispatchEvent(new first.w.Event('change'));
      assert.equal(modelField.hidden,true);
      assert.equal(otherModel.value,'');
      otherModel.value=other.value;otherModel.dispatchEvent(new first.w.Event('change'));
      protocolSelect.value=protocol;protocolSelect.dispatchEvent(new first.w.Event('change'));
      assert.equal(model.value,value);
      snapshot=first.w.sessionStorage.getItem('gw-plugin-create-v1');
      assert.equal(JSON.parse(snapshot)[fieldName],value);
    } finally {first.close();}

    const h=await harness();
    try {
      h.w.sessionStorage.setItem('gw-plugin-create-v1',snapshot);
      await openPluginFixture(h,data);pluginCreate(h);
      assert.equal(h.$('[data-protocol]').value,protocol);
      assert.equal(h.$(selector).value,value);
      let created;
      h.routes.set('POST /api/plugins',opts=>{
        const body=JSON.parse(opts.body);
        if(body.action==='task.create'){
          created=body;
          const task={id:protocol+'-model',goal:body.goal,protocol:body.protocol,phase:'draft',
            messageContext:{source:'submission',protocol:body.protocol,answers:body.answers}};
          data.tasks=[task];return response(task);
        }
        return response({...data.tasks[0],...body});
      });
      const input=h.$('.pl-composer textarea');input.value=goal;input.dispatchEvent(new h.w.Event('input'));
      h.$('.pl-create-send').click();await settle();
      assert.deepEqual(created.answers,{connection:'network',plcModel:value});
      assert.ok(h.$('.msg-user .bubble').textContent.includes('PLC 型号：'+value));
    } finally {h.close();}
  });
}

test('large confirmation mappings stay lazy and compact while individual edits preserve every other row',async()=>{
 for(const count of [8,128]){
  const h=await harness(),f=confirmationFixture({service:true});try{
   delete f.definition.points;f.definition.configSchema=modbusServerSchema();const mappings=Array.from({length:count},(_,i)=>localModbusMapping({key:'point_'+i,name:'通道'+(i+1),address:i*2,type:'float32',byteOrder:'DCBA',initial:i+.5}));
   f.task.setup.config={listenAddress:'127.0.0.1',port:1502,unitId:1,maxConnections:64,idleTimeoutSec:60,allowedClients:['127.0.0.1/32'],mappings};await openConfirmation(h,f);
   const advanced=h.$('.pl-task-connection');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));const section=h.$('.pl-task-mappings');assert.equal(section.open,false);assert.equal(section.querySelector('input'),null);assert.match(section.querySelector('summary').textContent,new RegExp('寄存器映射 · '+count+'$'));
   let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({error:'Keep editable fixture'},503);});[...h.$('.pl-task-actions').querySelectorAll('button')].find(b=>b.textContent==='保存，稍后启动').click();await settle();assert.deepEqual(posted.config.mappings,mappings);
   section.open=true;section.dispatchEvent(new h.w.Event('toggle'));const rows=[...section.querySelectorAll('.pl-mapping-row')];assert.equal(rows.length,count);assert.ok(rows.every(r=>!r.open));assert.match(rows[0].querySelector('summary').textContent,/通道1.*保持寄存器 \/ 0.*float32.*网关本地点位/);
   rows[2].open=true;const name=modbusField(rows[2],'点位名称');name.value='Changed one';name.dispatchEvent(new h.w.Event('input',{bubbles:true}));assert.match(rows[2].querySelector('summary').textContent,/Changed one/);assert.equal(rows[1].open,false);section.open=false;
   [...h.$('.pl-task-actions').querySelectorAll('button')].find(b=>b.textContent==='保存，稍后启动').click();await settle();const expected=mappings.map((m,i)=>i===2?{...m,name:'Changed one'}:m);assert.deepEqual(posted.config.mappings,expected);
   const key=modbusField(rows[2],'点位标识');rows[2].open=false;advanced.open=false;key.dispatchEvent(new h.w.Event('invalid'));assert.equal(advanced.open,true);assert.equal(section.open,true);assert.equal(rows[2].open,true);assert.equal(key.closest('details').open,true);
   if(count===8){[...section.querySelectorAll('button')].find(b=>b.textContent==='添加映射').click();assert.match(section.firstElementChild.textContent,/9$/);const last=[...section.querySelectorAll('.pl-mapping-row')].at(-1);assert.equal(last.open,true);assert.equal(h.w.document.activeElement,modbusField(last,'点位名称'));[...last.querySelectorAll('button')].find(b=>b.textContent==='移除映射').click();assert.match(section.firstElementChild.textContent,/8$/);}
  }finally{h.close();}
 }
});

test('OPC UA confirmation defers node fields and tracks node additions and removals as unsaved edits',async()=>{
 const h=await harness(),f=confirmationFixture({service:true});try{
  delete f.definition.points;f.task.protocol=f.definition.protocol='opcua-server';f.definition.configSchema={type:'object',properties:{endpointUrl:{type:'string',title:'端点地址'},mappings:{type:'array',format:'ua-mappings'}}};
  const mapping={key:'temperature',name:'Temperature',type:'float64',unit:'C',source:'local',initial:23.5,writable:false};f.task.setup.config={endpointUrl:'opc.tcp://127.0.0.1:4840',mappings:[mapping]};await openConfirmation(h,f);
  const advanced=h.$('.pl-task-connection');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));const section=h.$('.pl-task-mappings');assert.equal(section.open,false);assert.match(section.firstElementChild.textContent,/业务节点 · 1/);assert.equal(section.querySelector('input'),null);
  section.open=true;section.dispatchEvent(new h.w.Event('toggle'));[...section.querySelectorAll('button')].find(b=>b.textContent==='添加节点').click();assert.match(section.firstElementChild.textContent,/2$/);const last=[...section.querySelectorAll('.pl-point')].at(-1);[...last.querySelectorAll('button')].find(b=>b.textContent==='移除点位').click();assert.match(section.firstElementChild.textContent,/1$/);
  let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({error:'Keep fixture'},503);});[...h.$('.pl-task-actions').querySelectorAll('button')].find(b=>b.textContent==='保存，稍后启动').click();await settle();assert.deepEqual(posted.config.mappings,[mapping]);
 }finally{h.close();}
});

test('source selectors show device states, prefer running devices and save named point selections as stable keys',async()=>{
 const h=await harness();try{
  const extra={plugins:[{...packageFixture('source-native'),points:[{key:'temperature',name:'温度'},{key:'pressure',name:'压力'}]}],instances:[{id:'old',plugin:'source-native',name:'Old collector',enabled:false},{id:'live',plugin:'source-native',name:'Live collector',enabled:true}],runtime:[{id:'live',phase:'running',data:{channels:[{key:'temperature',value:25.5},{key:'pressure',value:2.3}]}}]};
  const {form}=await openModbusForm(h,undefined,extra),card=form.querySelector('.pl-point'),device=modbusField(card,'来源设备'),point=modbusField(card,'来源点位');
  assert.equal(device.value,'live');assert.deepEqual([...device.options].map(o=>o.value),['live','old']);assert.match(device.options[0].textContent,/Live collector · 运行中/);assert.match(device.options[1].textContent,/Old collector · 已停用/);assert.equal(point.tagName,'SELECT');assert.equal(card.querySelector('datalist'),null);assert.equal(point.options[0].textContent,'温度（temperature）');assert.equal(point.options[1].textContent,'压力（pressure）');
  const source=modbusField(card,'数据来源');source.value='instance';source.dispatchEvent(new h.w.Event('change'));point.value='pressure';point.dispatchEvent(new h.w.Event('change',{bubbles:true}));
  await h.t.setLanguage('en',true);assert.equal(point.value,'pressure');assert.match(device.options[0].textContent,/Running/);assert.match(device.options[1].textContent,/Disabled/);
  let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({id:'modbus-instance'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.equal(posted.config.mappings[0].sourceInstance,'live');assert.equal(posted.config.mappings[0].sourceKey,'pressure');assert.equal(posted.config.mappings[0].writable,false);
 }finally{h.close();}
});

test('source selectors retain undiscovered saved keys and clear stale choices when switching devices',async()=>{
 const h=await harness();try{
  const mapping=localModbusMapping({source:'instance',sourceInstance:'offline',sourceKey:'saved_key',maxAgeMs:30000,writable:false});delete mapping.initial;
  const extra={plugins:[packageFixture('legacy')],instances:[{id:'offline',plugin:'legacy',name:'Offline collector',enabled:false,config:{mappings:[{key:'other_key',name:'Other point'}]}},{id:'live',plugin:'legacy',name:'Live collector',enabled:true},{id:'empty',plugin:'legacy',name:'Empty collector',enabled:false}],runtime:[{id:'live',phase:'running',data:{channels:[{name:'Legacy sensor',value:12.5}]}}]};
  const {form}=await openModbusForm(h,[mapping],extra),card=form.querySelector('.pl-point'),device=modbusField(card,'来源设备'),point=modbusField(card,'来源点位');assert.equal(device.value,'offline');assert.equal(point.value,'saved_key');assert.match(point.selectedOptions[0].textContent,/已保存点位（暂未发现）：saved_key/);assert.equal(point.options[1].textContent,'Other point（other_key）');
  let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({error:'Keep fixture'},503);});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.deepEqual(posted.config.mappings,[mapping]);
  device.value='live';device.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(point.value,'channel_1');assert.equal(point.selectedOptions[0].textContent,'Legacy sensor（channel_1）');assert.equal([...point.options].some(o=>o.value==='saved_key'),false);
  device.value='empty';device.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(point.value,'');assert.equal(point.selectedOptions[0].textContent,'暂无可选点位');assert.equal(point.checkValidity(),false);
  device.value='offline';device.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(point.value,'other_key');assert.equal([...point.options].some(o=>o.value==='saved_key'),false);
 }finally{h.close();}
});

test('OPC UA source selectors offer configured and legacy runtime points while preserving a stopped saved source',async()=>{
 const h=await harness(),f=confirmationFixture({service:true});try{
  delete f.definition.points;f.task.protocol=f.definition.protocol='opcua-server';f.definition.configSchema={type:'object',properties:{endpointUrl:{type:'string',title:'端点地址'},mappings:{type:'array',format:'ua-mappings'}}};
  const mapping={key:'temperature',name:'Temperature',type:'float64',unit:'C',source:'instance',sourceInstance:'offline',sourceKey:'configured',maxAgeMs:30000,writable:false};f.task.setup.config={endpointUrl:'opc.tcp://127.0.0.1:4840',mappings:[mapping]};
  f.data.plugins.push(packageFixture('legacy'));f.data.instances.push({id:'offline',plugin:'legacy',name:'Offline collector',enabled:false,config:{mappings:[{key:'configured',name:'Configured sensor'}]}},{id:'live',plugin:'legacy',name:'Live collector',enabled:true});f.data.runtime.push({id:'live',phase:'running',data:{channels:[{name:'Legacy first',value:1},{name:'Legacy second',value:2}]}});
  await openConfirmation(h,f);const advanced=h.$('.pl-task-connection');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));const section=h.$('.pl-task-mappings');section.open=true;section.dispatchEvent(new h.w.Event('toggle'));const device=modbusField(section,'来源设备'),point=modbusField(section,'来源点位');assert.equal(device.value,'offline');assert.equal(point.value,'configured');assert.equal(point.selectedOptions[0].textContent,'Configured sensor（configured）');assert.match(device.options[0].textContent,/运行中/);
  device.value='live';device.dispatchEvent(new h.w.Event('change',{bubbles:true}));point.value='channel_2';point.dispatchEvent(new h.w.Event('change',{bubbles:true}));assert.equal(point.selectedOptions[0].textContent,'Legacy second（channel_2）');let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({error:'Keep fixture'},503);});[...h.$('.pl-task-actions').querySelectorAll('button')].find(b=>b.textContent==='保存，稍后启动').click();await settle();assert.deepEqual(posted.config.mappings,[{...mapping,sourceInstance:'live',sourceKey:'channel_2'}]);
 }finally{h.close();}
});

test('new source choices exclude uninstalled and missing plugins even with preserved configs and stale runtime samples',async()=>{
 const h=await harness();try{
  const extra={plugins:[{...packageFixture('live-package'),points:[{key:'temperature',name:'Temperature'}]},{...packageFixture('removed-package'),installed:false,points:[{key:'old_key',name:'Old point'}]}],instances:[{id:'removed',plugin:'removed-package',name:'Removed collector',enabled:false,config:{mappings:[{key:'old_key',name:'Old point'}]}},{id:'missing',plugin:'missing-package',name:'Missing collector',enabled:false},{id:'stopped',plugin:'live-package',name:'Stopped collector',enabled:false},{id:'live',plugin:'live-package',name:'Live collector',enabled:true}],runtime:[{id:'removed',phase:'running',data:{channels:[{key:'old_key',name:'Stale point',value:3}]}},{id:'missing',phase:'running',data:{channels:[{key:'ghost',value:4}]}},{id:'live',phase:'running',data:{channels:[{key:'temperature',value:25.5}]}}]};
  const {form,data}=await openModbusForm(h,undefined,extra),card=form.querySelector('.pl-point'),device=modbusField(card,'来源设备'),point=modbusField(card,'来源点位');assert.deepEqual([...device.options].map(o=>o.value),['live','stopped']);assert.equal(point.value,'temperature');assert.equal(data.instances.length,5);assert.equal(data.plugins.find(p=>p.id==='removed-package').installed,false);assert.equal(h.calls.some(c=>c.key==='POST /api/plugins'),false);
 }finally{h.close();}
});

test('saved unavailable source bindings remain labelled and unchanged without appearing as choices for other mappings',async()=>{
 for(const protocol of ['modbus-tcp-server','opcua-server']){
  const h=await harness(),f=confirmationFixture({service:true});try{
   delete f.definition.points;f.task.protocol=f.definition.protocol=protocol;f.definition.configSchema=protocol==='modbus-tcp-server'?modbusServerSchema():{type:'object',properties:{endpointUrl:{type:'string',title:'端点地址'},mappings:{type:'array',format:'ua-mappings'}}};
   const mapping=protocol==='modbus-tcp-server'?localModbusMapping({source:'instance',sourceInstance:'removed',sourceKey:'old_key',writable:false,maxAgeMs:30000}):{key:'temperature',name:'Temperature',type:'float64',unit:'C',source:'instance',sourceInstance:'removed',sourceKey:'old_key',writable:false,maxAgeMs:30000};delete mapping.initial;
   const current={...mapping,key:'current',name:'Current',address:2,sourceInstance:'live',sourceKey:'temperature'};if(protocol==='opcua-server')delete current.address;
   f.task.setup.config=protocol==='modbus-tcp-server'?{listenAddress:'127.0.0.1',port:1502,unitId:1,maxConnections:64,idleTimeoutSec:60,allowedClients:['127.0.0.1/32'],mappings:[mapping,current]}:{endpointUrl:'opc.tcp://127.0.0.1:4840',mappings:[mapping,current]};
   f.data.plugins.push({...packageFixture('removed-package'),installed:false,points:[{key:'old_key',name:'Old point'}]}, {...packageFixture('live-package'),points:[{key:'temperature',name:'Live temperature'}]});f.data.instances.push({id:'removed',plugin:'removed-package',name:'Removed collector',enabled:false},{id:'live',plugin:'live-package',name:'Live collector',enabled:true});f.data.runtime.push({id:'removed',phase:'running',data:{channels:[{key:'old_key',value:2}]}},{id:'live',phase:'running',data:{channels:[{key:'temperature',value:25.5}]}});
   await openConfirmation(h,f);assert.match(h.$('.pl-task-points').textContent,/插件已卸载/);const advanced=h.$('.pl-task-connection');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));const section=h.$('.pl-task-mappings');section.open=true;section.dispatchEvent(new h.w.Event('toggle'));const rows=[...section.querySelectorAll('.pl-point')],savedDevice=modbusField(rows[0],'来源设备'),savedPoint=modbusField(rows[0],'来源点位');assert.equal(savedDevice.value,'removed');assert.match(savedDevice.selectedOptions[0].textContent,/Removed collector · 插件已卸载/);assert.equal(savedPoint.value,'old_key');assert.equal(savedPoint.options.length,1);assert.match(savedPoint.selectedOptions[0].textContent,/已保存点位（暂未发现）/);assert.equal([...modbusField(rows[1],'来源设备').options].some(o=>o.value==='removed'),false);
   let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({error:'Keep fixture'},503);});[...h.$('.pl-task-actions').querySelectorAll('button')].find(b=>b.textContent==='保存，稍后启动').click();await settle();assert.deepEqual(posted.config.mappings,[mapping,current]);await h.t.setLanguage('en',true);assert.match(savedDevice.selectedOptions[0].textContent,/Plugin uninstalled/);
  }finally{h.close();}
 }
});

test('Modbus device write permissions follow coil/holding and bit rules and remain explicit when saved',async()=>{
 const h=await harness();try{
  const f=nativeReviewFixture();f.draft.points[0].writable=true;await openPluginFixture(h,f.data);await openFixtureReview(h,f.data);const advanced=h.$('.pl-review-advanced');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));
  const card=advanced.querySelector('.pl-point'),write=modbusField(card,'允许写入设备'),fc=modbusField(card,'功能码'),type=modbusField(card,'数据类型');assert.equal(write.checked,true);assert.equal(write.disabled,false);
  fc.value='4';fc.dispatchEvent(new h.w.Event('change'));assert.equal(write.checked,false);assert.equal(write.disabled,true);
  fc.value='3';fc.dispatchEvent(new h.w.Event('change'));type.value='bool';type.dispatchEvent(new h.w.Event('change'));assert.equal(write.disabled,true);
  fc.value='1';fc.dispatchEvent(new h.w.Event('change'));assert.equal(type.value,'bool');assert.equal(write.disabled,false);write.checked=true;
  let saved;h.routes.set('POST /api/plugins',opts=>{const body=JSON.parse(opts.body);if(body.action==='native.save')saved=body;return response({id:f.draft.id});});[...advanced.querySelectorAll('button')].find(b=>b.textContent==='保存插件').click();await settle();assert.equal(saved.definition.points[0].writable,true);assert.equal(saved.definition.points[0].function,1);assert.equal(saved.definition.points[0].type,'bool');
 }finally{h.close();}
});

test('Modbus source writes require native point permission and switching to a readonly source closes write access',async()=>{
 const h=await harness();try{
  const collector={...packageFixture('writer'),runtime:'native',protocol:'modbus-tcp',points:[{key:'command',name:'Command',writable:true},{key:'reading',name:'Reading',writable:false}]};
  const extra={plugins:[collector],instances:[{id:'collector',plugin:collector.id,name:'Collector',enabled:true}]},mapping=localModbusMapping({source:'instance',sourceInstance:'collector',sourceKey:'command',writable:true,maxAgeMs:1000});delete mapping.initial;
  const {form}=await openModbusForm(h,[mapping],extra),card=form.querySelector('.pl-point'),write=modbusField(card,'允许上位机写入'),point=modbusField(card,'来源点位');assert.equal(write.disabled,false);assert.equal(write.checked,true);
  point.value='reading';point.dispatchEvent(new h.w.Event('change'));assert.equal(write.disabled,true);assert.equal(write.checked,false);point.value='command';point.dispatchEvent(new h.w.Event('change'));assert.equal(write.disabled,false);assert.equal(write.checked,false);write.checked=true;
  let saved;h.routes.set('POST /api/plugins',opts=>{saved=JSON.parse(opts.body);return response({id:'service'});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.equal(saved.config.mappings[0].writable,true);assert.equal(saved.config.mappings[0].sourceInstance,'collector');assert.equal(saved.config.mappings[0].sourceKey,'command');
 }finally{h.close();}
});

test('Modbus CSV cannot silently grant writes to an unavailable or readonly source',async()=>{
 const h=await harness();try{
  const {form}=await openModbusForm(h),file=form.querySelector('.pl-modbus-mappings input[type="file"]');const csv='key,name,area,address,type,byteOrder,writable,source,initial,sourceInstance,sourceKey,maxAgeMs\ncommand,Command,holding,0,uint16,AB,true,instance,,missing,value,1000\n';
  Object.defineProperty(file,'files',{configurable:true,value:[{name:'map.csv',size:csv.length,text:async()=>csv}]});file.dispatchEvent(new h.w.Event('change'));await settle();assert.match(form.querySelector('.pl-modbus-mappings > .pl-feedback').textContent,/来源点位未开放设备写权限/);assert.equal(modbusField(form.querySelector('.pl-point'),'点位标识').value,'temperature');
 }finally{h.close();}
});

test('Modbus device status and write tool distinguish queued commands from device acknowledgements and readback',async()=>{
 const h=await harness();try{
  const pkg={...packageFixture('master'),runtime:'native',protocol:'modbus-tcp',points:[{key:'command',name:'Command',address:10,type:'uint16',writable:true},{key:'readonly',name:'Read only',address:11,type:'uint16',writable:false}]},data=pluginData([pkg]);data.instances=[{id:'master-i',plugin:pkg.id,name:'Device',enabled:true,config:{}}];data.runtime=[{id:'master-i',phase:'running',data:{protocol:'modbus-tcp',ok:true,lastWrite:{delivery:'plc_acknowledged'},channels:[{key:'command',name:'Command',area:'holding',address:10,value:124,quality:'good',writable:true,writeResult:'plc_acknowledged'}]}}];
  await openPluginFixture(h,data);h.$('.pl-row').click();assert.match(h.$('.pl-instance > .pl-muted').textContent,/设备已确认/);const detail=h.$('.pl-data');detail.open=true;detail.dispatchEvent(new h.w.Event('toggle'));assert.match(h.$('.pl-channel-table').textContent,/124.*可写.*设备已确认/);
  [...h.$('.pl-instance').querySelectorAll('button')].find(b=>b.textContent==='写入设备').click();const form=h.$('.pl-editor form');assert.equal(modbusField(form,'选择点位').options.length,1);modbusField(form,'新数值').value=125;let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({accepted:true,delivery:'queued',requestId:1});});form.dispatchEvent(new h.w.Event('submit',{cancelable:true}));await settle();assert.equal(posted.tool,'modbus_write');assert.deepEqual(posted.arguments,{values:[{key:'command',value:125}]});assert.match(form.textContent,/写请求已排队/);
 }finally{h.close();}
});

test('UA confirmation shows source write permission before editing and preserves the separate application permission',async()=>{
 const h=await harness(),f=confirmationFixture({service:true});try{
  f.task.protocol=f.definition.protocol='opcua-server';delete f.definition.points;f.definition.configSchema={type:'object',properties:{allowWrite:{type:'boolean',title:'允许写入',default:false},mappings:{type:'array',format:'ua-mappings'}}};
  f.task.setup.config={allowWrite:false,mappings:[{key:'command',name:'Command',type:'float64',unit:'',source:'instance',sourceInstance:'collector',sourceKey:'command',maxAgeMs:1000,writable:true}]};f.data.plugins.push({...packageFixture('source'),runtime:'native',protocol:'modbus-tcp',points:[{key:'command',name:'Command',writable:true}]});f.data.instances.push({id:'collector',plugin:'source',name:'Collector',enabled:false});
  await openConfirmation(h,f);assert.match(h.$('.pl-task-points').textContent,/可写/);assert.match(h.$('.pl-task-card').textContent,/等待设备应答后返回结果/);const advanced=h.$('.pl-task-connection');advanced.open=true;advanced.dispatchEvent(new h.w.Event('toggle'));const mappings=h.$('.pl-task-mappings');mappings.open=true;mappings.dispatchEvent(new h.w.Event('toggle'));const write=modbusField(advanced,'允许写入节点');assert.equal(write.disabled,false);assert.equal(write.checked,true);
  let posted;h.routes.set('POST /api/plugins',opts=>{posted=JSON.parse(opts.body);return response({error:'Keep fixture'},503);});[...h.$('.pl-task-actions').querySelectorAll('button')].find(b=>b.textContent==='保存，稍后启动').click();await settle();assert.equal(posted.config.allowWrite,false);assert.equal(posted.config.mappings[0].writable,true);assert.equal(posted.start,false);
 }finally{h.close();}
});

test('app creation keeps its draft, submits once, and returns to its own conversation', async () => {
  const h = await harness();
  try {
    let apps = [], turns = [];
    h.routes.set('GET /api/apps', () => response({apps, discovered: []}));
    h.routes.set('POST /api/threads/new-thread/turns', opts => {
      turns.push(JSON.parse(opts.body));
      return response({error:'fixture send failure'},503);
    });
    const input = h.$('#input');
    input.value = 'New conversation draft';
    h.t.selectThread('a');
    await settle();
    input.value = 'Existing conversation draft';
    h.$('#btn-apps').click();
    await settle();
    h.$('link[href^="/apps.css"]').dispatchEvent(new h.w.Event('load'));
    await settle();

    const page = h.$('#apps-page');
    const header = h.$('#topbar > .ga-header');
    const create = header.querySelector('.ga-primary');
    const scan = page.querySelector('.ga-list-head .ga-scan');
    assert.equal(page.hidden, false);
    assert.equal(h.w.document.activeElement, header.querySelector('h1'));
    assert.equal(create.textContent, '创建应用');
    assert.equal(scan.getAttribute('aria-label'), '重新检查');
    await h.t.setLanguage('en');
    assert.equal(create.textContent, 'Create app');
    assert.equal(scan.getAttribute('aria-label'), 'Check again');

    const before = h.calls.length;
    create.click();
    await settle();
    const panel = h.$('.ga-create-dialog'), goal = panel.querySelector('textarea');
    assert.equal(page.hidden, false);
    assert.equal(h.t.store.curThreadId, 'a');
    assert.equal(h.w.document.activeElement, goal);
    assert.equal(panel.querySelector('button[type="submit"]').disabled, true);
    assert.equal(h.calls.slice(before).some(call => call.key.startsWith('POST ')), false);
    goal.value = 'Build a two-channel history dashboard'; goal.dispatchEvent(new h.w.Event('input'));
    panel.querySelector('.ga-dialog-header button').click();
    create.click(); await settle();
    const form = h.$('.ga-create-form');
    assert.equal(form.querySelector('textarea').value, 'Build a two-channel history dashboard');
    const submit = () => form.onsubmit(new h.w.Event('submit',{cancelable:true}));
    await Promise.all([submit(),submit()]);
    assert.equal(h.calls.slice(before).filter(call => call.key === 'POST /api/threads').length, 1);
    assert.equal(turns.length, 1);
    assert.equal(turns[0].text, 'Build a two-channel history dashboard\n\nCreate an app for this gateway.');
    assert.equal(h.t.store.curThreadId, 'new-thread');
    assert.equal(input.value, turns[0].text, 'the failed turn leaves a draft in the creation conversation');
    assert.equal(h.$('.ga-create-dialog'), null);
    assert.equal(h.t.store.draft.get(null), 'New conversation draft');
    h.t.selectThread('a');
    assert.equal(input.value, 'Existing conversation draft');
    h.$('#btn-apps').click(); await settle(); await settle();
    assert.equal(h.$('.ga-creating').hidden, false);
    assert.match(h.$('.ga-creating').textContent,/Build a two-channel history dashboard/);
    h.$('.ga-creation-item button').click();
    assert.equal(h.t.store.curThreadId, 'new-thread');
    apps = [{id:'a'.repeat(32), name:'Two-channel dashboard', thread:'new-thread', units:['board.service'], state:'running'}];
    h.$('#btn-apps').click(); await settle(); await settle();
    assert.equal(h.$('.ga-creating').hidden, true);
    assert.equal(h.w.localStorage.getItem('gw-app-creation:new-thread'), null);
  } finally {h.close();}
});

test('app creation carries the current plugin device and library file into the first turn', async () => {
  const h = await harness();
  try {
    const pkg = packageFixture('app-meter','Meter reader'), data = pluginData([pkg]);
    data.instances = [{id:'app-meter-device',plugin:pkg.id,name:'Workshop meter',enabled:true}];
    data.runtime = [{id:'app-meter-device',phase:'running',data:{value:42}}];
    const file = libraryFile('a','point-map.csv');
    libraryFixture(h,[file]);
    let turn;
    h.routes.set('POST /api/threads/new-thread/turns', opts => {turn = JSON.parse(opts.body); return response({turn:{id:'app-turn'}});});
    await openPluginFixture(h,data);
    h.$('.pl-row').click();
    const deviceCreate = [...h.$('.pl-instance').querySelectorAll('button')].find(b => b.textContent === '创建应用');
    deviceCreate.click(); await settle();
    h.$('link[href^="/apps.css"]').dispatchEvent(new h.w.Event('load')); await settle();
    assert.equal(h.$('.ga-create-goal textarea').value, '基于 Workshop meter，创建一个…');
    assert.match(h.$('.ga-create-picked').textContent,/Workshop meter/);
    assert.equal(h.$('.ga-create-form button[type="submit"]').disabled,true);
    h.$('.ga-create-dialog .ga-dialog-header button').click();

    h.$('#btn-library').click(); await loadLibraryStyles(h);
    h.$('.library-page .lib-file-title').click(); await settle();
    const fileCreate = [...h.$('.lib-file-actions').querySelectorAll('button')].find(b => b.textContent === '创建应用');
    await fileCreate.onclick(); await settle();
    assert.match(h.$('.ga-create-picked').textContent,/point-map\.csv/);
    assert.equal(h.calls.some(call => call.key === 'POST /api/uploads'),false);
    const form = h.$('.ga-create-form'), goal = form.querySelector('textarea');
    goal.value='做一个车间读数看板'; goal.dispatchEvent(new h.w.Event('input'));
    await form.onsubmit(new h.w.Event('submit',{cancelable:true}));
    assert.deepEqual(turn.resources,[{kind:'device',instanceId:'app-meter-device'}]);
    assert.deepEqual(turn.attachments,[file.id]);
    assert.equal(h.$('.lib-detail'),null);
    assert.equal(h.t.store.curThreadId,'new-thread');
  } finally {h.close();}
});

test('app creation takes the selected point and fixed range from device history', async () => {
  const h = await harness();
  try {
    const dataset = {id:'d'.repeat(32),name:'Heat logger',sourceInstanceId:'heat-meter'};
    const point = {id:'c'.repeat(32),key:'temp',name:'Temperature',unit:'°C'};
    const other = {id:'b'.repeat(32),key:'pressure',name:'Pressure',unit:'kPa'};
    const to = Date.now()-60000, from = to-3600000;
    h.routes.set('GET /api/history/status', () => response({state:'ready',recording:true}));
    h.routes.set('GET /api/plugins', () => response({...pluginData(),instances:[{id:'heat-meter',name:'Heat logger',enabled:true}]}));
    h.routes.set('GET /api/history/datasets/'+dataset.id+'/series?includeRetired=1', () => response({dataset,items:[point,other]}));
    h.routes.set('POST /api/history/query', () => response({series:[]}));
    let turn;
    h.routes.set('POST /api/threads/new-thread/turns', opts => {turn = JSON.parse(opts.body); return response({turn:{id:'app-turn'}});});
    h.w.location.hash = `#/history/${dataset.id}?series=${point.id}&from=${from}&to=${to}`;
    await settle();
    for (const name of ['plugins','library','cards','history']) h.$(`link[href^="/${name}.css"]`)?.dispatchEvent(new h.w.Event('load'));
    await settle(); await settle();
    const sourceCreate = [...h.$('.hi-hero').querySelectorAll('button')].find(b => b.textContent === '创建应用');
    assert.equal(sourceCreate.disabled,false);
    sourceCreate.click(); await settle(); h.$('link[href^="/apps.css"]').dispatchEvent(new h.w.Event('load')); await settle();
    assert.match(h.$('.ga-create-picked').textContent,/Temperature/);
    assert.doesNotMatch(h.$('.ga-create-picked').textContent,/Pressure/);
    const form = h.$('.ga-create-form'), goal = form.querySelector('textarea');
    goal.value='展示昨天的温度曲线'; goal.dispatchEvent(new h.w.Event('input'));
    await form.onsubmit(new h.w.Event('submit',{cancelable:true}));
    assert.deepEqual(turn.resources,[{kind:'device',instanceId:'heat-meter'},
      {kind:'history',datasetId:dataset.id,seriesIds:[point.id],fromMs:from,toMs:to}]);
  } finally {h.close();}
});

test('gateway apps page: unregistered programs, registration, controls, export and confirmed delete',async()=>{
  const app={id:'a'.repeat(32),name:'TP1608 看板',description:'八路通道',dir:'/root/tp1608',units:['tp1608.service'],port:8090,entry:'/',data:['data'],extraFiles:['/etc/tp1608.env'],
    thread:'01a1afa5-16f5-72d3-8a57-18b140ed9903',source:'cli',createdAt:1,updatedAt:2,credential:{path:'/usr/local/gw-agent/apps/x/credential.env',createdAt:3},
    stats:{bytes:147456,files:3,fullToken:true},unitStatus:[{name:'tp1608.service',active:'active',file:'enabled'}],state:'running',enabled:true,listening:true,lan:true};
  const discovered=[{key:'unit:board.service',kind:'service',unit:'board.service',description:'Board',execStart:'/usr/bin/python3 /root/board/app.py',workingDirectory:'/root/board',enabled:true,ports:[{port:8091,lan:true}],fullToken:false,ignored:false,firstSeen:5},
    {key:'port:9000:/usr/bin/python3',kind:'temporary',port:9000,lan:true,exe:'/usr/bin/python3',command:'python3 x.py',scope:'gw-agent.service',ignored:false,firstSeen:6},
    {key:'cron:abc',kind:'cron',file:'/etc/cron.d/x',line:'* * * * * root /root/x.sh',ignored:true,firstSeen:7}];
  let state={apps:[app],discovered};const posts=[];
  const h=await harness();
  try{
    h.routes.set('GET /api/apps',()=>response(state));
    h.routes.set('POST /api/apps',opts=>{const body=JSON.parse(opts.body);posts.push(body);
      if(body.action==='adopt')return response({name:'Board',description:'',dir:'/root/board',units:['board.service'],port:8091,entry:'/',extraFiles:[],data:[]});
      if(body.action==='delete-preview')return response({units:[{name:'tp1608.service'}],paths:[{path:'/etc/systemd/system/tp1608.service',kind:'unit'},{path:'/root/tp1608',kind:'dir',bytes:147456},{path:'/etc/tp1608.env',kind:'file',bytes:80}],credential:'/usr/local/gw-agent/apps/x/credential.env',fingerprint:'f'.repeat(32)});
      if(body.action==='delete'){state={apps:[],discovered};return response({removed:['/root/tp1608'],failed:[],portReleased:true});}
      if(body.action==='register'){return response({app:{...app,id:'b'.repeat(32),name:body.name},credentialPath:'/x'});}
      return response({app});});
    h.t.store.setAppsCount(0);
    // The sidebar counts programs found unregistered (ignored ones excluded) without opening the page.
    h.t.store.setAppsCount(discovered.filter(c=>!c.ignored).length);
    assert.equal(h.$('#btn-apps .apps-count').textContent,'2');
    h.$('#btn-apps').click();await settle();h.$('link[href^="/apps.css"]').dispatchEvent(new h.w.Event('load'));await settle();await settle();
    const page=h.$('#apps-page');assert.equal(page.hidden,false);assert.ok(h.$('#main').classList.contains('apps-open'));
    assert.equal(h.$('#btn-apps span').textContent,'应用');assert.equal(h.$('#topbar .ga-header h1').textContent,'应用');
    assert.equal(h.$('#btn-apps').getAttribute('aria-current'),'page');
    assert.match(page.textContent,/发现 2 个未登记的程序/);assert.match(page.textContent,/临时运行/);assert.match(page.textContent,/网关重启后会停止/);
    assert.doesNotMatch(page.textContent,/root \/root\/x\.sh/,'ignored entries stay folded');
    const row=[...page.querySelectorAll('.ga-app-row')][0];
    assert.match(row.querySelector('.ga-app-main').textContent,/TP1608 看板运行中/);
    assert.match(row.querySelector('.ga-warning').textContent,/含有网关的完整访问口令/);
    assert.doesNotMatch(row.querySelector('.ga-app-main').textContent,/网页在局域网监听|八路通道/);
    assert.equal(page.querySelector('.ga-grid').dataset.layout,'cards');
    assert.equal(page.querySelector('.ga-list-count').textContent,'1');
    const views=[...page.querySelectorAll('.ga-view-switch button')];
    views[1].click();assert.equal(page.querySelector('.ga-grid').dataset.layout,'list');
    assert.equal(views[1].getAttribute('aria-pressed'),'true');
    assert.equal(h.w.localStorage.getItem('gw-apps-layout'),'list');
    views[0].click();assert.equal(page.querySelector('.ga-grid').dataset.layout,'cards');
    const details=row.querySelector('.ga-app-details');
    const more=row.querySelector('.ga-more');
    assert.equal(details.hidden,true);
    assert.doesNotMatch(row.querySelector('.ga-app-main').textContent,/\/root\/tp1608/);
    more.click();assert.equal(more.getAttribute('aria-expanded'),'true');
    assert.deepEqual([...row.querySelectorAll('.ga-menu button')].map(b=>b.textContent),['详情','在对话中修改','停止','重启','取消开机自启','导出','删除']);
    row.querySelector('.ga-menu button').click();assert.equal(details.hidden,false);
    assert.equal(h.w.document.activeElement,details);
    assert.match(details.textContent,/说明八路通道.*类型网页应用.*访问范围网页在局域网监听/);
    assert.equal(details.querySelector('.ga-address').getAttribute('href'),'http://gateway.test:8090/');
    more.click();assert.equal(row.querySelector('.ga-menu button').textContent,'收起详情');
    row.querySelector('.ga-menu button').click();assert.equal(details.hidden,true);
    assert.equal(h.w.document.activeElement,more);
    // Stop goes to the gateway with this app's id only.
    // Less used actions sit in the row's "…" menu.
    more.click();
    [...row.querySelectorAll('.ga-menu button')].find(b=>b.textContent==='停止').click();await settle();assert.equal(row.querySelector('.ga-menu'),null);
    assert.deepEqual(posts.at(-1),{action:'stop',id:app.id});
    // Registering a discovered service: the gateway prefills, the page posts the reviewed fields.
    [...page.querySelectorAll('.ga-found-row button')].find(b=>b.textContent==='登记').click();await settle();await settle();
    const dialog=h.w.document.querySelector('dialog.ga-dialog');assert.ok(dialog?.open);
    const inputs=[...dialog.querySelectorAll('input')];assert.equal(inputs[2].value,'/root/board');assert.equal(inputs[3].value,'board.service');
    inputs[0].value='主看板';
    [...dialog.querySelectorAll('button')].find(b=>b.textContent==='登记').click();await settle();await settle();
    const reg=posts.find(p=>p.action==='register');
    assert.deepEqual({...reg,action:undefined},{action:undefined,source:'page',name:'主看板',description:'',dir:'/root/board',units:['board.service'],port:8091,entry:'/',data:[],extraFiles:[]});
    // Delete lists everything first and needs an explicit tick before the button works.
    const row2=[...h.$('#apps-page').querySelectorAll('.ga-app-row')][0];
    row2.querySelector('.ga-more').click();[...row2.querySelectorAll('.ga-menu button')].find(b=>b.textContent==='删除').click();await settle();await settle();
    const del=h.w.document.querySelector('dialog.ga-dialog');assert.match(del.textContent,/\/root\/tp1608/);assert.match(del.textContent,/\/etc\/tp1608\.env/);assert.match(del.textContent,/停止并取消开机自启：tp1608\.service/);
    const remove=[...del.querySelectorAll('button')].find(b=>b.textContent==='删除');assert.equal(remove.disabled,true);
    remove.click();await settle();assert.ok(!posts.some(p=>p.action==='delete'),'no delete without the tick');
    const tick=del.querySelector('.ga-confirm input');tick.checked=true;tick.dispatchEvent(new h.w.Event('change'));assert.equal(remove.disabled,false);
    remove.click();await settle();await settle();
    assert.deepEqual(posts.find(p=>p.action==='delete'),{action:'delete',id:app.id,confirm:true,fingerprint:'f'.repeat(32)});
    assert.match(h.$('#apps-page .ga-feedback').textContent,/端口已释放/);assert.match(h.$('#apps-page').textContent,/还没有登记的应用/);
    // English, then another page or a conversation takes over.
    await h.t.setLanguage('en');await settle();assert.match(h.$('#apps-page').textContent,/Found 2 unregistered programs/);assert.match(h.$('#apps-page').textContent,/Registered apps/);
    await h.t.setLanguage('zh-CN');await settle();
    h.$('#btn-library').click();await settle();h.$('link[href^="/library.css"]')?.dispatchEvent(new h.w.Event('load'));await settle();await settle();
    assert.equal(h.$('#apps-page').hidden,true);assert.ok(!h.$('#main').classList.contains('apps-open'));
    h.$('#btn-apps').click();await settle();await settle();assert.equal(h.$('#apps-page').hidden,false);
    h.t.selectThread('a');await settle();assert.equal(h.$('#apps-page').hidden,true);
    // Normally nothing is unregistered: with only ignored programs left the section is gone entirely.
    h.routes.set('GET /api/apps',()=>response({apps:[],discovered:discovered.filter(c=>c.ignored)}));
    h.$('#btn-apps').click();await settle();await settle();
    assert.equal(h.$('#apps-page .ga-found').children.length,0);assert.doesNotMatch(h.$('#apps-page').textContent,/未登记|已忽略/);assert.equal(h.$('#btn-apps .apps-count'),null);
    h.t.store.setAppsCount(0);assert.equal(h.$('#btn-apps .apps-count'),null);
  }finally{h.close();}
});

test('gateway apps in conversations: attach from the composer, edit in a new conversation, records, versions and rollback',async()=>{
  const app={id:'c'.repeat(32),name:'看板',description:'',dir:'/root/board',units:['board.service'],port:8091,entry:'/',data:[],extraFiles:[],source:'cli',createdAt:1,updatedAt:2,
    credential:{path:'/usr/local/gw-agent/apps/c/credential.env',createdAt:3},stats:{bytes:2048,files:2,fullToken:true},unitStatus:[{name:'board.service',active:'active',file:'enabled'}],state:'running',enabled:true,listening:true,lan:false,
    changes:[{seq:2,kind:'turn',thread:'a',at:5,added:['new.txt'],modified:['app.py'],removed:[],state:'running',listening:true}]};
  const detail={...app,files:[{path:'app.py',type:'file',size:10}],versions:[{seq:1,kind:'credential',createdAt:4,bytes:900},{seq:2,kind:'turn',thread:'a',createdAt:5,bytes:1000}]};
  const posts=[];let turn;
  const h=await harness();
  try{
    h.routes.set('GET /api/apps',()=>response({apps:[app],discovered:[]}));
    h.routes.set('POST /api/apps',opts=>{const body=JSON.parse(opts.body);posts.push(body);
      if(body.action==='detail')return response(detail);
      if(body.action==='use-credential')return response({app,warning:'服务已改用只读凭据，但应用目录的文件里仍有完整口令，请让 Codex 删除'});
      return response({app,savedVersion:3});});
    h.routes.set('POST /api/threads/a/turns',opts=>{turn=JSON.parse(opts.body);return response({turn:{id:'t1'}});});
    // Composer "+" -> 应用 attaches the app; the turn names it by id only.
    h.t.selectThread('a');await settle();
    h.$('#btn-attach').disabled=false;h.$('#btn-attach').click();assert.equal(h.$('#attach-app').disabled,false);
    h.$('#attach-app').click();await settle();h.$('link[href^="/apps.css"]')?.dispatchEvent(new h.w.Event('load'));await settle();await settle();
    const pick=h.w.document.querySelector('dialog.ga-dialog');assert.ok(pick?.open);assert.match(pick.textContent,/选择要修改的应用/);
    pick.querySelector('.ga-pick-item').click();await settle();
    assert.equal(h.t.currentResources?.()?.length ?? h.t.store.resources.get('a').length,1);
    const chip=h.$('#attachments .history-ref');assert.match(chip.textContent,/看板/);assert.match(chip.textContent,/\/root\/board/);
    h.$('#input').value='把标题改成蓝色';await h.t.doSend();await settle();
    assert.deepEqual(turn.resources,[{kind:'app',id:app.id}]);
    // A sent message shows the app as a reference with the version saved before it; it opens the app's details.
    const parent=h.w.document.createElement('div');
    h.t.historyRow({type:'user_message',input:[{text:'改一下'}],resources:[{kind:'app',id:app.id,name:'看板',dir:'/root/board',savedVersion:2}]},parent);
    const ref=parent.querySelector('.message-resources button');assert.match(ref.textContent,/已存版本 2/);
    // The name opens the app viewer; its "版本" panel lists the change history and versions; rollback asks once more.
    h.$('#btn-apps').click();await settle();await settle();
    const row=h.$('#apps-page .ga-app-row');assert.match(row.querySelector('.ga-app-details').textContent,/最近修改对话中修改/);
    row.querySelector('.ga-title').click();await settle();await settle();
    const viewer=h.$('.ga-viewer');assert.equal(viewer.hidden,false);assert.equal(h.$('#apps-page').hidden,true);
    assert.match(viewer.querySelector('.ga-vstage').textContent,/只能在网关本机访问/);   // listens on loopback only
    [...viewer.querySelectorAll('.ga-vtab')].find(b=>b.dataset.panel==='versions').click();await settle();
    const panel=viewer.querySelector('.ga-vpanel');assert.equal(panel.hidden,false);
    assert.match(panel.textContent,/修改记录/);assert.match(panel.textContent,/新增 1 · 改动 1/);assert.match(panel.textContent,/第 2 版 · 修改前/);assert.match(panel.textContent,/第 1 版 · 改用只读凭据前/);
    const back=[...panel.querySelectorAll('.ga-version button')][0];
    back.click();await settle();assert.ok(!posts.some(p=>p.action==='rollback'),'first click only asks');assert.match(back.textContent,/确认回滚/);
    back.click();await settle();await settle();
    assert.deepEqual(posts.find(p=>p.action==='rollback'),{action:'rollback',id:app.id,seq:2});
    assert.match(h.$('.ga-vnote').textContent,/已回滚到版本 2/);assert.equal(h.$('.ga-vpanel').hidden,false,'the panel stays open after the reload');
    // The full-token warning offers the switch to the read-only credential, also confirmed first.
    const fix=h.$('.ga-vwarn .ga-fix');fix.click();await settle();assert.ok(!posts.some(p=>p.action==='use-credential'));
    fix.click();await settle();await settle();assert.deepEqual(posts.find(p=>p.action==='use-credential'),{action:'use-credential',id:app.id});
    assert.match(h.$('.ga-vnote').textContent,/仍有完整口令/);
    h.$('.ga-vclose').click();await settle();assert.equal(h.$('.ga-viewer').hidden,true);assert.equal(h.$('#apps-page').hidden,false);
    // "在对话中修改" opens a new conversation with the app attached.
    h.$('#apps-page .ga-app-row .ga-more').click();
    [...h.$('#apps-page .ga-app-row').querySelectorAll('.ga-menu button')].find(b=>b.textContent==='在对话中修改').click();await settle();
    assert.equal(h.$('#apps-page').hidden,true);assert.equal(h.t.store.curThreadId,null);
    assert.equal(JSON.stringify(h.t.store.resources.get(null).map(r=>[r.kind,r.id])),JSON.stringify([['app',app.id]]));
    // At most two apps per message.
    const second={kind:'app',id:'d'.repeat(32),name:'B',dir:'/root/b'};
    h.t.store.resources.set(null,[...h.t.store.resources.get(null),second]);
    h.$('#btn-attach').disabled=false;h.$('#attach-app').click();await settle();await settle();
    const again=h.w.document.querySelector('dialog.ga-dialog');assert.equal(again.querySelector('.ga-pick-item').disabled,true,'already attached');
  }finally{h.close();}
});

test("a failed conversation search replaces its pending state and retries the same query", async () => {
  const h = await harness();
  try {
    const pending = deferred(), route = "GET /api/threads?search=missing";
    h.routes.set(route, () => pending.promise);
    h.$("#btn-search-toggle").click();
    h.$("#search-modal-input").value = "missing";
    h.t.queueSearch();
    const results = h.$("#search-results");
    assert.match(results.textContent, /正在搜索/);
    assert.doesNotMatch(results.textContent, /没有匹配/);
    pending.resolve(response({error:"连接中断"}, 503));
    await new Promise(resolve => setTimeout(resolve, 230)); await settle();
    assert.match(results.textContent, /搜索失败/);
    assert.doesNotMatch(results.textContent, /正在搜索|没有匹配/);
    h.routes.set(route, () => response({threads:[]}));
    results.querySelector("button").click(); await settle();
    assert.match(results.textContent, /没有匹配/);
    assert.doesNotMatch(results.textContent, /正在搜索|搜索失败/);
  } finally { h.close(); }
});

test("the library reports a failed list read once and clears it when the list recovers", async () => {
  const h = await harness();
  try {
    const file = libraryFile("b", "restored.txt");
    libraryFixture(h, [file]);
    h.routes.set("GET /api/library?search=", () => response({error:"Temporary library error"}, 503));
    h.$("#btn-library").click(); await loadLibraryStyles(h);
    const scope = h.$("#library-page");
    assert.equal(scope.querySelector(".lib-feedback").hidden, true);
    assert.match(scope.querySelector(".lib-list-status").textContent, /Temporary library error/);
    h.routes.set("POST /api/library", () => response({files:[file],storage:{},workspaces:{}}));
    scope.querySelector('[aria-label="刷新资料"]').click(); await settle();
    assert.match(scope.querySelector(".lib-list").textContent, /restored.txt/);
    assert.doesNotMatch(scope.textContent, /Temporary library error/);
  } finally { h.close(); }
});

if(require.main===module)(async () => {
  for (const [name, run] of tests) {
    await run();
    console.log("PASS " + name);
  }
  console.log("PASS " + tests.length + " frontend regression groups");
})().catch((error) => {
  console.error(error);
  process.exitCode = 1;
});
module.exports={harness,response,settle,deferred,confirmationFixture};
