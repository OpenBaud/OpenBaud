/* Loaded only on expansion; setup.js owns refresh/lifecycle. */
export function init(context) {
  const {$, el, store, tr, captureStaticLabels, filePicker, setupPost, reload, uiLocale} = context;
  const root = $("#setup-lanbridge");
  root.innerHTML = `<div id="lb-notice" class="setup-notice" hidden>
      <strong id="lb-countdown"></strong><ul id="lb-pending-changes" class="lb-changes"></ul><p id="lb-verify-note"></p>
      <p>未确认时，超时（120 秒）或重启网关服务会恢复原配置及运行状态。</p>
      <div class="setup-actions"><button id="lb-confirm" class="settings-action" type="button">确认保留</button><button id="lb-cancel" class="text-btn" type="button">恢复原配置</button></div>
    </div>
    <div id="lb-overview">
      <dl class="lb-overview">
        <div><dt>平台连接</dt><dd id="lb-status" role="status"></dd></div>
        <div><dt>现场网口</dt><dd id="lb-port-status"></dd></div>
        <div><dt>设备检测</dt><dd><span id="lb-device-status"></span><small id="lb-device-time"></small></dd></div>
      </dl>
      <p id="lb-next" class="settings-note"></p><p id="lb-connection" class="settings-note"></p>
      <div class="setup-actions"><button id="lb-edit" class="settings-action" type="button">修改设置</button><button id="lb-show-check" class="text-btn" type="button" aria-expanded="false" aria-controls="lb-check-panel">检测现场设备</button><button id="lb-reload" class="text-btn" type="button">刷新状态</button></div>
    </div>
    <p id="lb-result" class="settings-note" role="status" aria-live="polite" hidden></p>
    <form id="lb-form" class="setup-form" hidden>
      <h4 id="lb-edit-title" tabindex="-1">修改现场互联</h4>
      <details id="lb-source-panel" class="setup-advanced">
        <summary>平台授权</summary><div class="setup-fields">
          <label>配置来源<select id="lb-source"><option value="current">使用已有授权</option><option value="platform">从平台获取</option><option value="file">导入签名文件</option></select></label>
          <p id="lb-source-note" class="settings-note"></p>
          <div id="lb-identity-fields" class="setup-fields">
            <label>设备公钥<input id="lb-public" readonly autocomplete="off" spellcheck="false"></label>
            <div class="setup-actions"><button id="lb-copy" class="settings-action" type="button">复制公钥</button><button id="lb-identity" class="settings-action" type="button">生成设备身份</button></div>
            <p class="settings-note">先将公钥交给管理员登记，再获取配置。已有私钥保留在设备上。</p>
          </div>
          <div id="lb-file-fields" class="setup-fields" hidden>
            <label id="lb-file-label">签名配置文件<input id="lb-file" type="file" accept=".json,application/json"></label>
            <p class="settings-note">选择管理员为本设备提供的签名 JSON，最大 16 KB。</p>
          </div>
        </div>
      </details>
      <label>现场设备接在哪个网口？<select id="lb-port"><option value="">不接入现场网口</option></select></label>
      <p id="lb-port-note" class="settings-note"></p>
      <div id="lb-address-fields" class="setup-fields" hidden>
        <label>网关是否也要访问现场设备？<select id="lb-mode"><option value="none">仅让远端访问现场设备</option><option value="static">网关也要访问或采集现场设备</option></select></label>
        <label id="lb-address-row" hidden>网关在现场网络中的地址<input id="lb-address" maxlength="18" placeholder="192.168.20.2/24" autocomplete="off"></label>
        <p id="lb-address-note" class="settings-note"></p>
      </div>
      <label class="setup-check"><input id="lb-enabled" type="checkbox">应用后启用现场互联</label>
      <label class="setup-check"><input id="lb-autostart" type="checkbox">开机自动连接</label>
      <p id="lb-effect" class="settings-note"></p>
      <p id="lb-legacy" class="settings-note" hidden>当前使用网桥 DHCP。应用前请选择透明转发或静态地址，避免接管外网路由。</p>
      <p id="lb-conflict" class="settings-note" hidden>其他操作已更新配置，草稿保留。放弃修改可读取最新配置。</p>
      <ul id="lb-changes" class="lb-changes" aria-label="本次修改" hidden></ul>
      <div class="setup-actions"><button id="lb-save" class="settings-action" type="submit">应用更改</button><button id="lb-reset" class="text-btn" type="button" hidden>放弃修改</button><button id="lb-edit-cancel" class="text-btn" type="button">取消编辑</button></div>
    </form>
    <form id="lb-check-panel" class="setup-form" hidden>
      <h4>检测现场设备</h4>
      <label>现场设备 IP 地址<input id="lb-target" maxlength="15" placeholder="192.168.20.10" autocomplete="off" inputmode="decimal" required></label>
      <p id="lb-check-note" class="settings-note"></p>
      <p id="lb-check-result" class="settings-note" role="status" aria-live="polite"></p>
      <div class="setup-actions"><button id="lb-check" class="settings-action" type="submit">开始检测</button><button id="lb-check-close" class="text-btn" type="button">收起检测</button></div>
    </form>
    <details id="lb-technical" class="setup-advanced">
      <summary>技术详情</summary><dl id="lb-diagnostics" class="lb-diagnostics"></dl>
      <div class="setup-actions"><button id="lb-check-hub" class="settings-action" type="button">检测平台连接</button><button id="lb-download" class="text-btn" type="button">下载诊断信息</button></div>
      <p id="lb-hub-result" class="settings-note"></p>
    </details>
    <details id="lb-recovery" class="setup-advanced">
      <summary>连接恢复</summary><p class="settings-note">仅在连接异常时使用。重连会短暂中断现场互联；恢复配置会替换当前站点、网口和启用设置。</p>
      <div class="setup-actions"><button id="lb-reconnect" class="settings-action" type="button">重新连接</button><button id="lb-restore" class="text-btn" type="button">恢复上次配置</button></div>
      <div id="lb-recovery-confirm" class="setup-notice" hidden><p id="lb-recovery-note"></p><div class="setup-actions"><button id="lb-recovery-apply" class="settings-action" type="button"></button><button id="lb-recovery-cancel" class="text-btn" type="button">取消</button></div></div>
    </details>`;
  captureStaticLabels(root);
  const input = $("#lb-file"), picker = filePicker(input, "签名配置文件");
  $("#lb-file-label").replaceWith(picker.node);
  let dirty = false, editing = false, revision = null, sending = false, awaitingApply = false, wasPending = false, initialized = false;
  let error = "", feedback = "", portSignature = "", detailsSignature = "", lastConfigured = false, recovery = null;
  const value = id => $("#lb-" + id).value;
  const setText = (id, text) => { const node = $("#lb-" + id); if (node.textContent !== text) node.textContent = text; };
  const conflict = () => dirty && revision !== store.setup?.lanbridge?.revision;
  const localized = text => tr(text).replaceAll("LAN Bridge", tr("现场互联"));
  const date = seconds => new Date(seconds * 1000).toLocaleString(uiLocale());
  function fields() {
    $("#lb-address-fields").hidden = !value("port");
    $("#lb-address-row").hidden = value("mode") !== "static";
    $("#lb-address").required = !!value("port") && value("mode") === "static";
    $("#lb-identity-fields").hidden = value("source") === "current";
    $("#lb-file-fields").hidden = value("source") !== "file";
  }
  function localOptions() {
    return {revision, enabled:$("#lb-enabled").checked, autostart:$("#lb-autostart").checked,
      port:value("port"), addressMode:value("port") ? value("mode") : "none",
      address:value("port") && value("mode") === "static" ? value("address").trim() : ""};
  }
  function summary(s) { return {...s.config, configured:s.configured, active:s.enabled ?? s.active, autostart:s.autostart}; }
  function changes(before, after) {
    const rows = [], on = v => v ? tr("启用") : tr("停用"), port = v => v || tr("不接入现场网口");
    const address = s => !s.port ? tr("不使用现场地址") : s.addressMode === "dhcp" ? "DHCP" : s.address || tr("仅远端访问");
    const add = (label, a, b) => { if (a !== b) rows.push(label + "：" + a + " → " + b); };
    add(tr("站点"), before.configured ? String(before.siteId) : tr("尚未配置"), after.configured ? String(after.siteId) : tr("尚未配置"));
    add(tr("现场网口"), port(before.port), port(after.port)); add(tr("现场地址"), address(before), address(after));
    add(tr("运行状态"), on(before.active), on(after.active)); add(tr("开机自动连接"), on(before.autostart), on(after.autostart));
    return rows;
  }
  function list(id, rows) {
    const node = $("#lb-" + id), key = JSON.stringify(rows);
    if (node.dataset.rows !== key) { node.dataset.rows = key; node.replaceChildren(...rows.map(text => el("li", "", text))); }
    node.hidden = !rows.length;
  }
  function probeResult(s, kind) {
    const p = s.probe || {};
    if (!p.checkedAt || p.kind !== kind) return tr("尚未检测");
    const stale = p.revision && p.revision !== s.revision;
    return p.target + " · " + (stale ? tr("配置已变化，请重新检测") : p.result === "reachable" ? tr("收到回应") : tr("未收到回应"));
  }
  function render() {
    const s = store.setup?.lanbridge || {}, c = s.config || {}, runtime = s.runtime || {}, p = s.probe || {};
    if (awaitingApply && s.pending && s.canConfirm) { dirty = false; editing = false; awaitingApply = false; input.value = ""; $("#lb-source-panel").open = false; }
    if (awaitingApply && !s.busy && !s.pending) awaitingApply = false;
    if (!initialized && s.revision) { initialized = true; editing = !s.configured; $("#lb-source-panel").open = !s.configured; }
    if (lastConfigured && !s.configured && !s.pending) { editing = true; $("#lb-source-panel").open = true; }
    lastConfigured = !!s.configured;
    const choices = (s.ports || []).slice(0, 16), signature = JSON.stringify([choices.map(({name,label,blocked,reason}) => ({name,label,blocked,reason})), uiLocale()]);
    if (signature !== portSignature) {
      portSignature = signature;
      const previous = dirty ? value("port") : c.port || "", select = $("#lb-port");
      const none = el("option", "", tr("不接入现场网口")); none.value = "";
      select.replaceChildren(none, ...choices.map(p => {
        const option = el("option", "", p.label + (p.blocked ? " · " + tr("已占用") : ""));
        option.value = p.name; option.disabled = !!p.blocked; option.title = tr(p.reason || ""); return option;
      }));
      if (previous && !choices.some(p => p.name === previous)) {
        const missing = el("option", "", previous + " · " + tr("接口不可用")); missing.value = previous; missing.disabled = true; select.append(missing);
      }
      select.value = previous;
    }
    if (!dirty) {
      revision = s.revision ?? null;
      $("#lb-enabled").checked = !!(s.enabled ?? s.active); $("#lb-autostart").checked = !!s.autostart;
      $("#lb-port").value = c.port || ""; $("#lb-mode").value = c.addressMode === "static" ? "static" : "none";
      $("#lb-address").value = c.address || ""; $("#lb-source").value = s.configured ? "current" : "platform";
    }
    fields(); $("#lb-form").hidden = !editing || !!s.pending;
    setText("edit-title", s.configured ? tr("修改现场互联") : tr("设置现场互联"));
    $("#lb-edit").hidden = editing || !!s.pending; setText("edit", s.configured ? tr("修改设置") : tr("开始设置"));
    if (value("public") !== (s.publicKey || "")) $("#lb-public").value = s.publicKey || "";
    $("#lb-identity").hidden = !!s.keySet;
    $("#lb-legacy").hidden = c.addressMode !== "dhcp" || !c.port;
    $("#lb-conflict").hidden = !conflict(); $("#lb-reset").hidden = !dirty;
    const fresh = runtime.lastHandshake && (s.sampledAt || Date.now()/1000) - runtime.lastHandshake <= 180;
    setText("status", s.serviceKnown === false ? tr("状态未知") : !s.available ? tr("本地管理组件不可用")
      : !s.configured ? tr("尚未配置") : !s.active ? tr("已停用") : !runtime.wireguard || !runtime.vxlan ? tr("隧道接口不完整")
        : !runtime.lastHandshake ? tr("等待平台回应") : !fresh ? tr("近期未收到握手") : tr("隧道已连接"));
    const port = choices.find(p => p.name === c.port);
    setText("port-status", !c.port ? tr("未接入现场网口") : c.port + " · " + (!port ? tr("接口不可用") : !s.active ? tr("待启用")
      : !port.attached || !runtime.bridge ? tr("尚未接入网桥") : port.carrier === 0 ? tr("未检测到网线连接") : port.carrier === 1 ? tr("网线已连接") : tr("网线状态未知")));
    setText("device-status", probeResult(s, "lan")); setText("device-time", p.kind === "lan" && p.checkedAt ? tr("检测时间：") + date(p.checkedAt) : "");
    setText("check-result", probeResult(s, "lan") + (p.kind === "lan" && p.checkedAt ? " · " + date(p.checkedAt) : ""));
    setText("next", !s.configured ? tr("先完成平台授权，再选择现场网口。") : !s.active ? tr("现场互联已停用，可在修改设置中启用。")
      : !c.port ? tr("当前仅连接平台。接入现场设备前，请在“修改设置”中选择网口。")
        : !port || !port.attached || !runtime.bridge ? tr("现场网口尚未就绪，请检查接口状态。")
          : port.carrier === 0 ? tr("请检查现场网线和对端设备电源。") : !fresh ? tr("请检查网关上网和平台连接。")
            : p.kind === "lan" && p.checkedAt && (!p.revision || p.revision === s.revision) ? (p.result === "reachable" ? tr("地址有回应；采集等业务还需在对应功能中验证。") : tr("未收到回应，请检查地址、接线和设备；设备也可能禁用了 ICMP。"))
              : tr("隧道连接正常；现场设备是否可用，还需单独验证。"));
    setText("connection", s.configured ? tr("站点 ") + c.siteId + " · " + (s.autostart ? tr("开机自动连接") : tr("开机不自动连接"))
      : s.invalid ? tr("现有配置不完整或无效。获取平台配置或导入签名文件后可继续。") : "");
    setText("source-note", value("source") === "current" ? tr("保留当前站点和隧道参数，仅修改下方现场连接。")
      : value("source") === "platform" ? tr("用已登记的设备公钥获取授权配置。点击下方应用按钮即可获取并配置。")
        : tr("断网时可导入管理员配置；点击下方应用按钮会校验签名并配置现场连接。"));
    setText("port-note", choices.some(p => p.blocked) ? choices.filter(p => p.blocked).map(p => p.label).join("、") + tr(" 已用于其他连接，不可选择。") : tr("请选择连接现场设备的网口。"));
    setText("address-note", value("mode") === "static" ? tr("填写与现场设备同网段、未占用的地址（如 192.168.20.2/24）；不改变网关上网地址、默认路由或 DNS。") : tr("透明转发，不给网关分配现场地址。请从远端访问并验证现场设备。"));
    const options = localOptions(), source = value("source"), locked = sending || s.busy || s.pending;
    setText("effect", options.enabled ? tr("点击应用后连接；已有连接会短暂中断。随后需在 120 秒内确认保留。") : options.autostart ? tr("应用后保持停用，下次开机自动连接；仍需确认保留。") : tr("应用后保持停用，开机不自动连接；仍需确认保留。"));
    for (const node of $("#lb-form").elements) node.disabled = locked || !s.available;
    $("#lb-source option[value=current]").disabled = !s.configured;
    const draftChanges = changes(summary(s), {...summary(s), ...options, active:options.enabled});
    if (source !== "current") draftChanges.unshift(source === "platform" ? tr("重新获取平台授权配置") : tr("导入新的平台授权配置"));
    list("changes", draftChanges);
    $("#lb-save").disabled = !editing || locked || !s.available || conflict() || (source === "current" ? !s.configured || !draftChanges.length : !s.keySet || (source === "file" && !input.files?.length));
    setText("save", sending || s.busy ? tr("正在处理…") : source === "platform" ? (options.enabled ? tr("获取配置并启用") : tr("获取并保存配置")) : source === "file" ? (options.enabled ? tr("导入配置并启用") : tr("导入并保存配置")) : tr("应用更改"));
    $("#lb-reload").disabled = sending; $("#lb-edit").disabled = locked || !s.available;
    $("#lb-copy").disabled = !s.publicKey || locked; $("#lb-public").disabled = false; $("#lb-edit-cancel").disabled = locked; picker.update();
    const checkReady = s.active && !!c.port && runtime.bridge && ((c.addressMode === "static" && !!c.address) || c.addressMode === "dhcp");
    $("#lb-show-check").hidden = !s.configured; $("#lb-check").disabled = locked || !s.available || !checkReady; $("#lb-target").disabled = locked;
    setText("check-note", !s.active ? tr("请先启用现场互联。") : !c.port ? tr("尚未接入现场网口，请先修改设置。") : !runtime.bridge ? tr("现场网口尚未就绪，请检查接口状态。") : !checkReady ? tr("当前仅供远端访问，请从远端检测。网关需检测或采集时，请在“修改设置”中配置现场地址。") : tr("从网关检测这个地址。收到回应不代表采集业务正常；未回应也可能是设备禁用了 ICMP。"));
    $("#lb-check-hub").disabled = locked || !s.available || !s.active;
    for (const id of ["reconnect", "restore"]) $("#lb-"+id).disabled = locked || editing || !s.available || (id === "restore" ? !s.canRestore : !s.active);
    if (locked || editing) recovery = null;
    $("#lb-recovery-confirm").hidden = !recovery;
    setText("recovery-note", recovery?.action === "restore" ? tr("恢复上次保存前的配置及运行状态，连接可能中断；恢复后仍需确认保留。") : tr("重建当前隧道，现场通信会短暂中断；重连后仍需确认保留。"));
    setText("recovery-apply", recovery?.action === "restore" ? tr("确认恢复上次配置") : tr("确认重新连接"));
    $("#lb-confirm").disabled = sending || !s.canConfirm; $("#lb-cancel").disabled = sending || s.busy || !s.pending || s.canCancel === false;
    $("#lb-notice").hidden = !s.pending; list("pending-changes", s.pending && s.previous ? changes(s.previous, summary(s)) : []);
    setText("verify-note", !s.active ? tr("请确认停用状态和开机连接设置符合预期，再保留。") : c.port ? tr("请从预期访问端检查现场设备连接，确认网关仍可访问后再保留。") : tr("请确认平台连接和不接入现场网口符合预期，再保留。"));
    if (s.canConfirm && !wasPending && context.elms.settingsDialog.open && !$("#panel-network").hidden) {
      $("#lb-confirm").focus({preventScroll:true}); $("#lb-notice").scrollIntoView?.({block:"start"});
    }
    wasPending = s.pending ? wasPending || !!s.canConfirm : false;
    const recoveryFailed = s.phase === "recovering" && !s.busy;
    setText("countdown", recoveryFailed ? tr("恢复原配置失败") : s.remainingSec > 0 ? s.remainingSec + tr(" 秒后回退") : tr("正在处理或恢复，请等待结果"));
    const result = error || feedback || (s.phase === "error" || s.busy || recoveryFailed ? s.message || "" : "");
    setText("result", localized(result)); $("#lb-result").hidden = !result;
    setText("hub-result", probeResult(s, "hub") + (p.kind === "hub" && p.checkedAt ? " · " + date(p.checkedAt) : ""));
    const rows = [
      [tr("平台授权"), s.signatureVerified ? tr("已校验签名") : s.configured ? tr("设备已有配置，未保存签名凭据") : tr("尚未配置")],
      [tr("站点编号"), c.siteId || "—"], [tr("隧道地址"), c.tunnelAddress || "—"], [tr("中心节点"), c.endpoint || "—"],
      [tr("现场地址"), c.address || (c.addressMode === "dhcp" ? "DHCP" : tr("未分配"))],
      [tr("运行状态"), (s.serviceState || "—") + (s.serviceResult ? " · " + s.serviceResult : "")],
      [tr("状态采样时间"), s.sampledAt ? date(s.sampledAt) : tr("尚未检测")], [tr("最近握手"), runtime.lastHandshake ? date(runtime.lastHandshake) : tr("尚无握手记录")],
      [tr("隧道接收 / 发送"), (runtime.receivedBytes || 0) + " / " + (runtime.sentBytes || 0) + " B"]
    ];
    const diagnostics = JSON.stringify(rows);
    if (diagnostics !== detailsSignature) { detailsSignature = diagnostics; $("#lb-diagnostics").replaceChildren(...rows.flatMap(([key, val]) => [el("dt", "", key), el("dd", "", String(val))])); }
  }
  async function action(name, options = {}) {
    if (sending) return;
    sending = true; error = feedback = ""; render();
    try {
      store.setup.lanbridge = await setupPost("lanbridge", {action:name, ...options});
      if (["apply", "import", "provision", "restore", "restart"].includes(name)) awaitingApply = true;
    } catch (e) { error = e.message; }
    finally { sending = false; render(); await reload(); }
  }
  $("#lb-edit").onclick = () => { editing = true; render(); $("#lb-edit-title").focus({preventScroll:true}); $("#lb-edit-title").scrollIntoView?.({block:"start"}); };
  $("#lb-edit-cancel").onclick = () => { editing = false; dirty = false; error = feedback = ""; input.value = ""; render(); $("#lb-edit").focus(); };
  $("#lb-form").addEventListener("input", () => { dirty = true; feedback = ""; fields(); render(); });
  $("#lb-form").onsubmit = async event => {
    event.preventDefault(); if ($("#lb-save").disabled) return;
    const source = value("source"), options = localOptions();
    if (source !== "file") return action(source === "platform" ? "provision" : "apply", options);
    const file = input.files?.[0];
    if (!file || file.size > 16384) { error = "请选择不超过 16 KB 的签名 JSON 文件。"; render(); return; }
    sending = true; error = feedback = ""; render();
    let packageData;
    try { packageData = JSON.parse(await file.text()); if (!packageData || typeof packageData !== "object" || Array.isArray(packageData)) throw new Error(); }
    catch (_) { error = "签名配置不是有效的 JSON 文件。"; }
    sending = false; if (error) { render(); return; }
    return action("import", {...options, package:packageData});
  };
  $("#lb-reload").onclick = async () => { feedback = ""; await reload(); render(); };
  $("#lb-reset").onclick = () => { dirty = false; error = feedback = ""; input.value = ""; render(); };
  input.addEventListener("change", () => { dirty = true; render(); });
  $("#lb-identity").onclick = () => action("identity");
  $("#lb-copy").onclick = async () => {
    const field = $("#lb-public"); error = "";
    try {
      if (navigator.clipboard?.writeText) await navigator.clipboard.writeText(field.value);
      else { field.focus(); field.select(); if (!document.execCommand("copy")) throw new Error(); }
      feedback = "设备公钥已复制";
    } catch (_) { field.focus(); field.select(); feedback = "无法自动复制，请选中公钥后复制"; }
    render();
  };
  for (const name of ["confirm", "cancel"]) $("#lb-" + name).onclick = () => action(name, {actionId:store.setup?.lanbridge?.actionId});
  function showCheck(show) { $("#lb-check-panel").hidden = !show; $("#lb-show-check").setAttribute("aria-expanded", String(show)); if (show) $("#lb-target").focus(); }
  $("#lb-show-check").onclick = () => showCheck($("#lb-check-panel").hidden);
  $("#lb-check-close").onclick = () => { showCheck(false); $("#lb-show-check").focus(); };
  $("#lb-check-panel").onsubmit = event => {
    event.preventDefault(); if ($("#lb-check").disabled) return;
    const target = value("target").trim();
    if (!target) { error = "请填写现场设备 IP 地址。"; render(); $("#lb-target").focus(); return; }
    return action("check", {target});
  };
  $("#lb-check-hub").onclick = () => action("check", {target:""});
  for (const [id, name] of [["reconnect", "restart"], ["restore", "restore"]]) $("#lb-"+id).onclick = () => { recovery = {action:name, revision:store.setup?.lanbridge?.revision}; render(); $("#lb-recovery-apply").focus(); };
  $("#lb-recovery-cancel").onclick = () => { recovery = null; render(); };
  $("#lb-recovery-apply").onclick = () => { if (!recovery) return; const request = recovery; recovery = null; return action(request.action, {revision:request.revision}); };
  $("#lb-download").onclick = () => {
    const url = URL.createObjectURL(new Blob([JSON.stringify(store.setup?.lanbridge || {}, null, 2)], {type:"application/json"}));
    const link = document.createElement("a"); link.href = url; link.download = "lanbridge-diagnostics.json"; link.click();
    setTimeout(() => URL.revokeObjectURL(url), 1000);
  };
  render(); return render;
}
