function validateModbusMappings(rows) {
  if(!Array.isArray(rows)||rows.length<1||rows.length>128)throw new Error("寄存器映射需要 1–128 个点位");
  const keys=new Set(),spans=[];
  return rows.map(row=>{
    const key=String(row.key||"").trim(),name=String(row.name||"").trim(),unit=String(row.unit||"").trim();
    if(!/^[a-zA-Z0-9_]{1,48}$/.test(key)||keys.has(key)||!name||new Blob([name]).size>96||new Blob([unit]).size>32)throw new Error("请检查映射标识、名称和单位，标识不能重复");
    keys.add(key);const area=row.area,type=row.type,address=Number(row.address),wide=["int32","uint32","float32"].includes(type),width=wide?2:1;
    if(!["coil","discrete","holding","input"].includes(area)||!["bool","int16","uint16","int32","uint32","float32"].includes(type)||
      (["coil","discrete"].includes(area)!==(type==="bool"))||!Number.isInteger(address)||address<0||address+width>65536||
      !(wide?["ABCD","BADC","CDAB","DCBA"]:type==="bool"?["AB"]:["AB","BA"]).includes(row.byteOrder))throw new Error("请检查映射区域、地址、类型和字节序");
    if(spans.some(s=>s.area===area&&address<s.end&&address+width>s.start))throw new Error("同一区域的映射地址不能重叠");
    spans.push({area,start:address,end:address+width});
    if(typeof row.writable!=="boolean"||!["local","instance"].includes(row.source)||row.writable&&!["coil","holding"].includes(area))throw new Error("只有线圈或保持寄存器可以开放写入");
    const result={key,name,unit,area,address,type,byteOrder:row.byteOrder,writable:row.writable,source:row.source};
    if(row.source==="local"){
      const n=row.initial,limits={bool:[0,1],int16:[-32768,32767],uint16:[0,65535],int32:[-2147483648,2147483647],uint32:[0,4294967295]};
      if(typeof n!=="number"||!Number.isFinite(n)||(type==="float32"?!Number.isFinite(Math.fround(n)):!Number.isInteger(n)||n<limits[type][0]||n>limits[type][1]))throw new Error("初始值必须符合映射的数据类型");
      result.initial=n;
    }else{
      const instance=String(row.sourceInstance||"").trim(),sourceKey=String(row.sourceKey||"").trim(),age=Number(row.maxAgeMs);
      if(!/^[a-zA-Z0-9_-]{1,64}$/.test(instance)||!/^[a-zA-Z0-9_]{1,48}$/.test(sourceKey)||!Number.isInteger(age)||age<100||age>3600000)throw new Error("请填写来源实例、点位标识及有效期");
      Object.assign(result,{sourceInstance:instance,sourceKey,maxAgeMs:age});
    }
    return result;
  });
}
function parseModbusCsv(text) {
  if(typeof text!=="string"||new Blob([text]).size>262144)throw new Error("CSV 文件不能超过 256 KiB");
  text=text.replace(/^\uFEFF/,"");const rows=[];let row=[],value="",quoted=false,closed=false;
  for(let i=0;i<=text.length;i++){
    const c=text[i];
    if(quoted){if(c===undefined)throw new Error("CSV 引号未闭合");if(c==='"'){if(text[i+1]==='"'){value+='"';i++;}else{quoted=false;closed=true;}}else value+=c;continue;}
    if(c==='"'){if(value||closed)throw new Error("CSV 引号位置无效");quoted=true;continue;}
    if(c===","||c==="\r"||c==="\n"||c===undefined){row.push(value);value="";closed=false;if(c!==","){if(row.some(v=>v.trim()))rows.push(row);row=[];if(c==="\r"&&text[i+1]==="\n")i++;}continue;}
    if(closed)throw new Error("CSV 引号后存在多余字符");value+=c;
  }
  const headers=rows.shift()?.map(s=>s.trim()),required=["key","name","area","address","type","byteOrder","writable","source","initial"],optional=["unit","sourceInstance","sourceKey","maxAgeMs"];
  if(!headers||new Set(headers).size!==headers.length||required.some(k=>!headers.includes(k))||headers.some(k=>![...required,...optional].includes(k)))throw new Error("CSV 列名不完整或不受支持，请使用模板");
  return validateModbusMappings(rows.map(cells=>{
    if(cells.length!==headers.length)throw new Error("CSV 每行的列数必须与表头一致");
    const raw=Object.fromEntries(headers.map((k,i)=>[k,cells[i].trim()]));
    if(!["true","false","1","0"].includes(raw.writable.toLowerCase()))throw new Error("CSV 写入权限请使用 true、false、1 或 0");
    if(!raw.address||raw.source==="local"&&!raw.initial)throw new Error("CSV 地址和本地初始值不能为空");
    return {...raw,address:Number(raw.address),writable:["true","1"].includes(raw.writable.toLowerCase()),initial:Number(raw.initial),maxAgeMs:Number(raw.maxAgeMs)};
  }));
}
function parseCsvRows(text, limit = 2097152) {
  if(typeof text!=="string"||new Blob([text]).size>limit)throw new Error("CSV 文件不能超过 2 MiB");
  text=text.replace(/^\uFEFF/,"");const rows=[];let row=[],value="",quoted=false,closed=false;
  for(let i=0;i<=text.length;i++){
    const c=text[i];
    if(quoted){if(c===undefined)throw new Error("CSV 引号未闭合");if(c==='"'){if(text[i+1]==='"'){value+='"';i++;}else{quoted=false;closed=true;}}else value+=c;continue;}
    if(c==='"'){if(value||closed)throw new Error("CSV 引号位置无效");quoted=true;continue;}
    if(c===","||c==="\r"||c==="\n"||c===undefined){row.push(value);value="";closed=false;if(c!==","){if(row.some(v=>v.trim()))rows.push(row);row=[];if(c==="\r"&&text[i+1]==="\n")i++;}continue;}
    if(closed)throw new Error("CSV 引号后存在多余字符");value+=c;
  }
  return rows;
}
/* Dial-in device list (docs/94 §3.3): 名称,注册包,站号,心跳包,启用 — the last three may be left out. */
function parseDialinCsv(text) {
  const rows=parseCsvRows(text),names={"名称":"name",name:"name","注册包":"registration",registration:"registration","站号":"unitId",unitid:"unitId",unit:"unitId","心跳包":"heartbeat",heartbeat:"heartbeat","启用":"enabled",enabled:"enabled"};
  const headers=(rows.shift()||[]).map(h=>names[h.trim()]||names[h.trim().toLowerCase()]||"");
  if(!headers.includes("name")||!headers.includes("registration")||headers.some(h=>!h)||new Set(headers).size!==headers.length)throw new Error("CSV 表头须为：名称,注册包,站号,心跳包,启用");
  if(!rows.length||rows.length>5000)throw new Error("每次导入 1–5000 台设备");
  return rows.map((cells,index)=>{
    const raw=Object.fromEntries(headers.map((h,i)=>[h,(cells[i]??"").trim()])),row={name:raw.name,registration:raw.registration};
    const issue=(text,row)=>Object.assign(new Error(text),{params:{row}});
    if(raw.unitId){const unit=Number(raw.unitId);if(!Number.isInteger(unit))throw issue("第 {row} 行的站号不是整数",index+2);row.unitId=unit;}
    if(raw.heartbeat)row.heartbeat=raw.heartbeat;
    if(raw.enabled){const v=raw.enabled.toLowerCase();if(["否","停用","false","0","no"].includes(v))row.enabled=false;else if(!["是","启用","true","1","yes"].includes(v))throw issue("第 {row} 行的启用请写“是”或“否”",index+2);}
    return row;
  });
}
function dialinCsv(rows) {
  const cell=v=>{v=String(v??"");return /[",\r\n]/.test(v)?'"'+v.replace(/"/g,'""')+'"':v;};
  return "\uFEFF"+[["名称","注册包","站号","心跳包","启用"],...rows].map(r=>r.map(cell).join(",")).join("\r\n")+"\r\n";
}
/* Lazy Plugins workspace. Catalog navigation never constructs device forms or parses output.
 * Remote metadata is text. Only the active detail subscribes to runtime DOM updates. */
export function init(ctx) {
  const {$, el, icon, api, store, elms, tr, uiText, uiAttr, uiLocale, filePicker, pickLibrary, uploadRequestId, openConversation, onTaskDeleted, closeSidebarMobile, openHistory, addReference, canReference, openAppCreation} = ctx;
  const label = (tag, cls, value) => el(tag, cls, typeof value==="function"?value:() => tr(value));
  const emptyData = () => ({plugins:[], instances:[], tasks:[], runtime:[], protocols:[], serialPorts:[], serialPortOptions:[]});
  const phases = {draft:"已保存", working:"处理中", needs_input:"需要补充信息", review:"待确认", building:"正在编译", testing:"正在测试", ready:"待安装", installed:"已保存", failed:"需要处理"};
  const isModbusService=protocol=>["modbus-tcp-server","modbus-rtu-slave"].includes(protocol);
  const isUa=protocol=>protocol==="opcua-client"||protocol==="opcua-server";
  const uaSecurityLabel={None:"无签名与加密",Sign:"仅签名",SignAndEncrypt:"签名并加密"};
  const instanceCreateId=()=>Array.from(crypto.getRandomValues(new Uint8Array(16)),n=>n.toString(16).padStart(2,"0")).join("");
  const isService=protocol=>protocol==="mqtt-broker"||protocol==="opcua-server"||isModbusService(protocol);
  const request = body => api("/api/plugins", {method:"POST", headers:{"Content-Type":"application/json", "X-GW-Setup":"1"}, body:JSON.stringify(body)});
  let data = emptyData(), view = {kind:"catalog"};
  let styled, loading, refreshTimer, serial = 0, signature = "", activeMenu, createDraft, detailSignature = "";
  const answers = new Map(), runtimeNodes = new Map(), pendingStarts = new Map(), openingTasks = new Map();
  const taskCards=new Map(), conversationTasks=new Map();let pollTimer;
  function currentSetup(id) {return data.tasks.find(task=>task.id===id)||conversationTasks.get(id);}
  async function refreshSetup(id) {
    const previous=conversationTasks.get(id),epoch=store.authEpoch;
    if(!previous||data.tasks.some(task=>task.id===id))return;
    try {
      const task=await request({action:"task.get",id});
      if(epoch===store.authEpoch&&conversationTasks.get(id)===previous)conversationTasks.set(id,task);
    }catch(error){
      if(error.status===404&&epoch===store.authEpoch&&conversationTasks.get(id)===previous)store.forgetPluginTask(id);
      else throw error;
    }
  }
  let catalogRows = [], returnRow = "", catalogScroll = 0, catalogLoaded = false;
  const createDraftKey = "gw-plugin-create-v1";
  function clearCreateDraft() {try {sessionStorage.removeItem(createDraftKey);} catch {}}
  function readCreateDraft() {
    try {
      const raw=sessionStorage.getItem(createDraftKey);
      if(!raw||raw.length>12000)return {};
      const value=JSON.parse(raw);
      if(value?.version!==1||!Number.isFinite(value.updatedAt)||Date.now()-value.updatedAt>7*86400000||value.updatedAt>Date.now()+60000)return {};
      const result={restored:true,hasFiles:value.hasFiles===true,services:{}};
      for(const [key,max] of [["goal",2500],["protocol",48],["connection",16],["port",256],["parameters",200],["meterAddress",12],["address",512],["plcModel",32],["mcPlcModel",32],["nonce",29]])
        if(typeof value[key]==="string"&&value[key].length<=max)result[key]=value[key];
      for(const id of ["mqtt-broker","modbus-tcp-server","modbus-rtu-slave","opcua-server"]){
        const service=value.services?.[id];
        if(service&&/^[a-zA-Z0-9_-]{1,64}$/.test(service.id)&&typeof service.name==="string"&&service.name.length<=100)
          result.services[id]={id:service.id,name:service.name};
      }
      return result;
    }catch{return {};}
  }
  function creationSteps(current,complete=false) {
    const steps=el("ol","pl-create-steps");uiAttr(steps,"aria-label","服务创建进度");
    ["创建插件","配置服务","启动服务"].forEach((title,index)=>{
      const step=el("li",index+1<current||complete?"pl-step-done":"");
      if(index+1===current&&!complete)step.setAttribute("aria-current","step");
      const number=el("span","pl-step-number",String(index+1));number.setAttribute("aria-hidden","true");
      step.append(number,label("span","",title));steps.append(step);
    });return steps;
  }

  function button(title, handler, primary = false) {
    const node = el("button", primary ? "pl-button pl-primary" : "pl-button");
    node.append(label("span", "", title));
    node.type = "button"; node.onclick = handler; return node;
  }
  function iconButton(title, name, handler) {
    const node = el("button", "pl-icon-button"); node.type = "button";
    uiAttr(node, "aria-label", title); uiAttr(node, "title", title);
    node.append(icon(name)); node.onclick = handler; return node;
  }
  function glyph(name, large = false) {
    const node = el("span", large ? "pl-glyph pl-glyph-large" : "pl-glyph");
    node.setAttribute("aria-hidden", "true"); node.append(icon(name)); return node;
  }
  const page = el("section", "plugins-page"); page.id = "plugins-page"; page.hidden = true; page.tabIndex = -1;
  uiAttr(page, "aria-label", "插件"); elms.main.append(page);
  const toolbar = el("div", "pl-toolbar"); toolbar.hidden = true; $("#topbar").append(toolbar);
  const catalogLabel = label("span", "", "已安装");
  catalogLabel.id = "pl-catalog-label";
  const nav = el("div","pl-catalog-context");nav.append(catalogLabel);
  const crumbs = el("nav", "pl-crumbs"); uiAttr(crumbs, "aria-label", "插件导航"); crumbs.hidden = true;
  const add = button("添加插件", showCreate, true), importPlugin = button("导入插件", showImport);
  add.id = "pl-add"; add.prepend(icon("plus")); importPlugin.id = "pl-import";
  toolbar.append(crumbs);
  const feedback = el("div", "pl-feedback pl-page-feedback"); feedback.setAttribute("role", "status"); feedback.hidden = true;
  const catalog = el("div", "pl-catalog");
  const header = el("div", "pl-header"), heading = label("h1", "", "插件");
  const catalogActions=el("div","pl-actions");catalogActions.append(importPlugin,add);
  header.append(heading,catalogActions);
  const searchBar = el("div", "pl-search-bar"), searchBox = el("div", "pl-search"), search = input("search");
  search.id = "pl-search"; search.maxLength = 200; search.autocomplete = "off";
  const clearSearch = iconButton("清空搜索", "close", () => {search.value = ""; filterRows(); search.focus();}); clearSearch.hidden = true;
  search.oninput = filterRows; searchBox.append(icon("search"), search, clearSearch);
  const filters = el("div", "pl-catalog-filters"); filters.id = "pl-catalog-filters"; filters.hidden = true;
  const filterToggle = button("筛选", () => {
    filters.hidden = !filters.hidden;
    filterToggle.setAttribute("aria-expanded", String(!filters.hidden));
  });
  filterToggle.classList.add("pl-filter-toggle");
  filterToggle.setAttribute("aria-controls", filters.id); filterToggle.setAttribute("aria-expanded", "false");
  const filterCount = el("span", "pl-filter-count"); filterCount.hidden = true;
  filterToggle.prepend(icon("connection")); filterToggle.append(filterCount);
  const protocolFilter = select([["", "全部协议"]], "");
  const protocolField = el("label", "pl-protocol-field");
  protocolField.append(label("span", "", "协议"), protocolFilter);
  uiAttr(protocolFilter, "aria-label", "按协议筛选");
  protocolFilter.onchange = filterRows;
  const issuesOnly = button("仅异常", () => {
    issuesOnly.setAttribute("aria-pressed", String(issuesOnly.getAttribute("aria-pressed") !== "true"));
    filterRows();
  });
  issuesOnly.setAttribute("aria-pressed", "false");
  const clearFilters = button("清除筛选", () => {resetFilters(); protocolFilter.focus();});
  clearFilters.classList.add("pl-clear-filters");
  filters.append(protocolField, issuesOnly, clearFilters);
  const refreshButton = iconButton("刷新", "retry", event => run(event.currentTarget, async () => {await request({action:"refresh"}); await refresh(true);}));
  searchBar.append(searchBox, filterToggle, refreshButton);
  const controls = el("div", "pl-catalog-controls"); controls.append(nav, searchBar);
  const panel = el("section", "pl-catalog-panel"); panel.id = "pl-catalog"; panel.setAttribute("aria-labelledby", catalogLabel.id);
  const columns = el("div", "pl-columns"); columns.setAttribute("aria-hidden", "true");
  const nameColumn = label("span", "", "插件名称"), instancesColumn = label("span", "", "实例");
  columns.append(nameColumn, instancesColumn, label("span", "", "状态"));
  const count = el("span", "pl-count");nav.append(count);
  const results = el("span", "sr-only"); results.setAttribute("role", "status");
  const list = el("ul", "pl-list"); list.id = "pl-list"; list.setAttribute("role", "list");
  const empty = el("div", "pl-empty"); empty.hidden = true;
  panel.append(filters, columns, list, empty, results); catalog.append(header, controls, panel);
  const editor = el("section", "pl-editor"); editor.hidden = true;
  const draftCache = el("div"); draftCache.hidden = true;
  page.append(catalog, editor, draftCache);
  const mobileHeader = matchMedia("(max-width: 767px)");
  function positionCatalogHeader() {
    const host = mobileHeader.matches ? toolbar : catalog;
    if (header.parentElement === host) return;
    if (activeMenu && header.contains(activeMenu.wrap)) closeMenu(true);
    const focused = header.contains(document.activeElement) ? document.activeElement : null;
    host.prepend(header);
    focused?.focus({preventScroll:true});
  }
  mobileHeader.addEventListener("change", positionCatalogHeader); positionCatalogHeader();

  function ensureStyles() {
    if (styled) return styled;
    const sheet = el("link"); sheet.rel = "stylesheet"; sheet.href = "/plugins.css?v=0.3.11-20261228";
    styled = new Promise((resolve, reject) => {
      const finish = error => {
        clearTimeout(timer); sheet.onload = sheet.onerror = null;
        if (error) {sheet.remove(); styled = null; reject(new Error(tr("插件加载失败")));}
        else resolve();
      };
      const timer = setTimeout(() => finish(true), 15000);
      sheet.onload = () => finish(false); sheet.onerror = () => finish(true); document.head.append(sheet);
    });
    return styled;
  }
  let refreshErrorVisible = false;
  function note(text, bad = false, refreshError = false) {
    refreshErrorVisible = refreshError;
    uiText(feedback, typeof text === "function" ? text : () => tr(text)); feedback.hidden = !text; feedback.classList.toggle("pl-error", bad);
  }
  async function run(control, work) {
    control.disabled = true; note("");
    try {await work();} catch (error) {note(error.message, true);}
    finally {control.disabled = false;}
  }
  function closeMenu(restoreFocus = false) {
    if (!activeMenu) return;
    const {trigger, popup} = activeMenu; popup.hidden = true; trigger.setAttribute("aria-expanded", "false"); activeMenu = null;
    if (restoreFocus && trigger.isConnected) trigger.focus();
  }
  function menu(title, name, actions, primary = false) {
    const wrap = el("div", "pl-menu-wrap");
    const trigger = primary ? button(title, null, true) : iconButton(title, name, null);
    if (primary) trigger.prepend(icon(name));
    trigger.setAttribute("aria-haspopup", "menu"); trigger.setAttribute("aria-expanded", "false");
    const popup = el("div", "pl-menu"); popup.setAttribute("role", "menu"); uiAttr(popup, "aria-label", title); popup.hidden = true;
    for (const [text, action, symbol] of actions) {
      const item = button(text, () => {closeMenu(true); action();}); item.setAttribute("role", "menuitem"); item.tabIndex = -1;
      if (symbol) item.prepend(icon(symbol)); popup.append(item);
    }
    function open(last = false) {
      closeMenu(); popup.hidden = false; trigger.setAttribute("aria-expanded", "true"); activeMenu = {wrap, trigger, popup};
      (last ? popup.lastElementChild : popup.firstElementChild).focus();
    }
    trigger.onclick = () => popup.hidden ? open() : closeMenu(true);
    trigger.onkeydown = event => {if (["ArrowDown", "ArrowUp"].includes(event.key)) {event.preventDefault(); open(event.key === "ArrowUp");}};
    popup.onkeydown = event => {
      const items = [...popup.children], at = items.indexOf(document.activeElement);
      const next = {ArrowDown:(at+1)%items.length, ArrowUp:(at+items.length-1)%items.length, Home:0, End:items.length-1}[event.key];
      if (next !== undefined) {event.preventDefault(); items[next].focus();}
    };
    wrap.onfocusout = event => {if (!wrap.contains(event.relatedTarget)) closeMenu();};
    wrap.append(trigger, popup); return wrap;
  }
  document.addEventListener("pointerdown", event => {if (activeMenu && !activeMenu.wrap.contains(event.target)) closeMenu();});
  document.addEventListener("keydown", event => {
    if (activeMenu && event.key === "Escape") {event.preventDefault(); event.stopPropagation(); closeMenu(true);}
  }, true);
  function close() {
    if (page.hidden) return;
    closeMenu(); page.hidden = toolbar.hidden = true; elms.main.classList.remove("plugins-open");
    store.resumeCards?.();
    $("#btn-plugins").removeAttribute("aria-current"); clearTimeout(refreshTimer); refreshTimer = null;
    clearTimeout(runtimeTimer); runtimeTimer = null; pendingRuntime.clear();
    $("#btn-plugins").focus({preventScroll:true});
  }
  function showCatalog(restore = false) {
    closeMenu();
    if (createDraft && editor.contains(createDraft)) draftCache.append(createDraft);
    editor.replaceChildren();
    view = {kind:"catalog"}; note("");
    catalog.insertBefore(feedback, controls);
    editor.hidden = true; catalog.hidden = header.hidden = false; crumbs.hidden = true;
    filters.hidden = filterToggle.getAttribute("aria-expanded") !== "true";
    uiAttr(search,"placeholder","搜索插件");uiAttr(search,"aria-label","搜索插件");
    render(true);page.scrollTop = restore ? catalogScroll : 0;
    if (restore) (catalogRows.find(row => row.id === returnRow && !row.node.hidden)?.node || search).focus({preventScroll:true});
  }
  function section(title, nextView, parent) {
    closeMenu();
    if (view.kind === "catalog") {catalogScroll = page.scrollTop; returnRow = nextView.id || "";}
    const parentPanel = view.kind === "package" && view.id === parent?.id ? view.panel
      : view.parentId === parent?.id ? view.parentPanel : undefined;
    view = {...nextView, parentId:parent?.id, parentPanel}; runtimeNodes.clear(); signature = ""; note("");
    if (createDraft && editor.contains(createDraft)) draftCache.append(createDraft);
    editor.replaceChildren(feedback); editor.className = "pl-editor"; editor.hidden = false;
    catalog.hidden = header.hidden = true; crumbs.hidden = false;
    crumbs.replaceChildren(button("插件", () => showCatalog(true)), icon("chevron"));
    if (parent) {crumbs.append(button(parent.name || parent.id, () => showPackage(parent.id, parentPanel)), icon("chevron"));}
    const current = label("span", "pl-crumb-current", title); current.setAttribute("aria-current", "page"); crumbs.append(current);
    page.scrollTop = 0; editor.tabIndex = -1; editor.focus({preventScroll:true}); return editor;
  }
  function field(parent, title, control) {
    const wrap = el("label", "pl-field"); wrap.append(label("span", "", title), control); parent.append(wrap); return control;
  }
  function input(type = "text", value = "") {const node = el("input"); node.type = type; node.value = value; return node;}
  function select(values, value) {
    const node = el("select");
    for (const [key, name] of values) {const option = label("option", "", name); option.value = key; node.append(option);}
    node.value = value; return node;
  }
  function serialSelect(current = "", permitted) {
    const control = select([["", "暂不确定"]], "");
    for (const port of data.serialPortOptions) {
      let value = current === port.path ? port.path : port.name;
      if (permitted && !permitted.includes(value)) value = permitted.includes(port.name) ? port.name : port.path;
      if (permitted && !permitted.includes(value)) continue;
      const option = el("option"); option.value = value; option.disabled = port.allowed === false;
      uiText(option, () => port.name+(port.allowed === false ? " · "+tr("不可用") : port.available === false ? " · "+tr("未连接") : ""));
      control.append(option);
    }
    if (current && ![...control.options].some(o => o.value === current)) {
      const option = label("option", "", "原串口（映射不可用）"); option.value = current; control.append(option);
    }
    control.value = current; return control;
  }
  function serialHint(parent) {
    parent.append(label("p", "pl-field-help", data.serialPortOptions.length ? "按设备外壳上的 COM 编号选择。" : "未读取到串口映射，可稍后在对话中确认 COM 口。"));
  }
  function formAction(form, title, action) {
    const submit = button(title, null, true); submit.type = "submit"; form.append(submit);
    form.onsubmit = event => {event.preventDefault(); if (!submit.disabled) void run(submit, action);}; return submit;
  }
  function resetFilters() {
    protocolFilter.value = ""; issuesOnly.setAttribute("aria-pressed", "false"); filterRows();
  }
  function filterRows() {
    const query = search.value.trim().toLocaleLowerCase(); clearSearch.hidden = !search.value;
    const protocol = protocolFilter.value;
    const abnormal = issuesOnly.getAttribute("aria-pressed") === "true";
    const activeFilters = Number(!!protocol) + Number(abnormal);
    if (filterCount.textContent !== String(activeFilters)) filterCount.textContent = String(activeFilters);
    filterCount.hidden = !activeFilters;
    count.hidden = !catalogLoaded;
    if (!catalogLoaded) {
      columns.hidden = list.hidden = empty.hidden = true; results.textContent = ""; return;
    }
    const focused = document.activeElement;
    let matches = 0, focusFiltered = false;
    for (const row of catalogRows) {
      const hidden = !row.text().includes(query) || (protocol && row.protocol !== protocol) || (abnormal && !row.issues);
      if (hidden && row.container.contains(focused)) focusFiltered = true;
      row.node.hidden = row.container.hidden = !!hidden;
      if (!hidden) matches++;
    }
    if (focusFiltered) (activeFilters && filters.hidden ? filterToggle : abnormal ? issuesOnly : protocol ? protocolFilter : search).focus({preventScroll:true});
    clearFilters.hidden = !activeFilters || !matches;
    const displayCount = query || activeFilters ? matches+" / "+catalogRows.length : String(matches);
    if (count.textContent !== displayCount) count.textContent = displayCount;
    const resultText = fill("显示 {shown} 项，共 {total} 项", {shown:matches,total:catalogRows.length});
    if (results.textContent !== resultText) results.textContent = resultText;
    columns.hidden = list.hidden = !matches;
    empty.hidden = matches > 0;
    const mode = protocol || abnormal ? "filtered" : query ? "search" : "installed";
    if (matches || empty.dataset.mode === mode) return;
    empty.dataset.mode = mode;
    const narrowed = mode === "filtered" || mode === "search";
    empty.replaceChildren(glyph(narrowed ? "search" : "plugins", true),
      label("h2", "", narrowed ? "没有匹配的结果" : "还没有安装插件"));
    if (mode === "filtered") empty.append(button("清除筛选", () => {
      resetFilters(); (filters.hidden ? filterToggle : protocolFilter).focus();
    }));
    else if (mode === "search") empty.append(label("p", "pl-muted", "试试其他关键词。"));
    else empty.append(button("创建插件", showCreate));
  }
  function protocolName(id) {
    return tr(data.protocols.find(protocol => protocol.id === id)?.name || (id === "custom" ? "自定义协议" : id));
  }
  function protocolGlyph(protocol, large = false) {
    const symbol = isService(protocol) ? "apps" : ["mqtt-client","http-client"].includes(protocol) ? "send"
      : protocol?.startsWith("modbus-") || isDlt645(protocol) || isPlcClient(protocol) ? "terminal" : protocol === "opcua-client" ? "connection" : "plugins";
    return glyph(symbol, large);
  }
  function updateCatalogCounts() {
    const states = new Map(data.runtime.map(runtime => [runtime.id, runtime]));
    const totals = new Map();
    for (const device of data.instances) {
      const group = totals.get(device.plugin) || {count:0, issues:0, issueTone:"warning", running:false, pending:false};
      group.count++;
      if (device.enabled) {
        const tone = runtimeTone(states.get(device.id));
        if (tone === "error" || tone === "warning") group.issues++;
        if (tone === "error") group.issueTone = "error";
        if (tone === "success") group.running = true;
        if (tone === "pending") group.pending = true;
      }
      totals.set(device.plugin, group);
    }
    for (const row of catalogRows) {
      const {count = 0, issues = 0, issueTone, running, pending} = totals.get(row.id) || {};
      row.issues = row.enabled ? issues : 0;
      const service = isService(row.protocol);
      const devices = service ? (count === 1 ? tr("1 个服务") : fill("{n} 个服务", {n:count}))
        : count === 1 ? tr("1 台设备") : fill("{n} 台设备", {n:count});
      const badge = row.issues ? fill(service ? "{n} 个服务异常" : "{n} 台异常", {n:row.issues})
        : tr(!row.enabled ? "已禁用" : !count ? "尚未配置" : running ? "运行中" : pending ? "连接中" : "已停止");
      if (row.devices.textContent !== devices) row.devices.textContent = devices;
      row.badge.dataset.tone = row.issues ? issueTone : !row.enabled ? "neutral" : running ? "success" : pending ? "pending" : "neutral";
      if (row.badge.textContent !== badge) row.badge.textContent = badge;
    }
    filterRows();
  }
  function render(force = false) {
    updateRuntime();
    renderTaskCards();
    if (view.kind === "package" || view.kind === "task") {
      if (view.kind === "package" && dialinView?.box.isConnected) dialinView.soon();
      const next = detailVersion();
      if (next !== detailSignature) {
        const scroll = page.scrollTop, active = document.activeElement, question = active?.dataset.question;
        const start = active?.selectionStart, end = active?.selectionEnd;
        const opened = [...runtimeNodes].filter(([, node]) => node.disclosure.open).map(([id]) => id);
        if (view.kind === "package") showPackage(view.id, view.panel); else showTask(view.id);
        for (const id of opened) {const node = runtimeNodes.get(id); if (node) {node.disclosure.open = true; writeOutput(node);}}
        page.scrollTop = scroll;
        const control = question && [...editor.querySelectorAll("[data-question]")].find(node => node.dataset.question === question);
        if (control) {control.focus({preventScroll:true}); if (typeof start === "number") control.setSelectionRange(start, end);}
        if (active?.matches(".pl-package-tabs [role=tab]")) document.getElementById(active.id)?.focus({preventScroll:true});
      }
      return;
    }
    if (view.kind !== "catalog") return;
    const next = JSON.stringify(data.plugins);
    if (!force && signature === next) {updateCatalogCounts(); return;}
    if (activeMenu && list.contains(activeMenu.wrap)) closeMenu();
    signature = next; list.replaceChildren(); runtimeNodes.clear(); catalogRows = [];
    const items = data.plugins.filter(p => p.installed);
    {
      const value = protocolFilter.value;
      const protocols = [...new Set(items.map(item => item.protocol || "custom"))];
      protocols.sort((a, b) => protocolName(a).localeCompare(protocolName(b), uiLocale()));
      protocolFilter.replaceChildren(label("option", "", "全部协议"));
      protocolFilter.firstChild.value = "";
      for (const id of protocols) {
        const option = label("option", "", () => protocolName(id)); option.value = id; protocolFilter.append(option);
      }
      protocolFilter.value = protocols.includes(value) ? value : "";
    }
    for (const item of items) {
      const title=item.name||item.id,protocol=item.protocol||"custom";
      const container=el("li","pl-catalog-item"),row=el("button","pl-row");
      row.type="button";row.onclick=()=>showPackage(item.id);container.append(row);
      const name=el("span","pl-row-title",title);
      const entry={id:item.id,node:row,container,protocol,enabled:item.enabled,issues:0,
        text:()=>[title,item.description||"",item.id,protocolName(protocol),protocol].join(" ").toLocaleLowerCase()};
      const overview = el("span", "pl-row-overview");
      const devices = el("span", "pl-row-count"), badge = el("span", "pl-status"), runtime = el("span", "pl-row-runtime");
      runtime.append(devices, badge);
      overview.append(label("span", "pl-row-protocol", () => protocolName(protocol)), runtime);
      row.append(protocolGlyph(protocol), name, overview, label("span", "sr-only", isService(protocol) ? "查看服务" : "查看设备"));
      const actions = menu("更多操作", "more", [["插件信息", () => showPackage(item.id, "info")], ["添加到对话",()=>attachPackage(item)], ["卸载", () => confirmPackage(item, "uninstall")]]);
      uiAttr(actions.firstChild, "aria-label", () => fill("{name}的更多操作", {name:title}));
      container.append(actions); Object.assign(entry, {devices, badge});
      list.append(entry.container); catalogRows.push(entry);
    }
    updateCatalogCounts();
  }
  function detailVersion() {
    return JSON.stringify(view.kind === "package"
      ? [data.plugins.find(p => p.id === view.id), data.instances.filter(i => i.plugin === view.id)]
      : currentSetup(view.id));
  }
  function isDlt645(protocol) { return protocol==="dlt645-2007"; }
  function isPlcClient(protocol) { return protocol==="melsec-mc"||protocol==="siemens-s7"; }
  // Devices whose readings can be recorded as history: polled acquisition, and MQTT with message points.
  function recordable(pkg) { return pkg?.protocol==="http-client"||pkg?.protocol==="local-io"||isDlt645(pkg?.protocol)||isPlcClient(pkg?.protocol)||isModbusMaster(pkg?.protocol)||(pkg?.protocol==="mqtt-client"&&(pkg.points||[]).length>0); }
  function isModbusMaster(protocol) { return protocol==="modbus-tcp"||protocol==="modbus-rtu"||protocol==="modbus-dialin"; }
  const isDialin=protocol=>protocol==="modbus-dialin";
  function deviceDelivery(sample) {
    const write=sample?.lastWrite;if(!write)return "";
    return tr({queued:"写请求已排队",pending_response:"等待设备确认",plc_acknowledged:"设备已确认",device_acknowledged:"设备已确认",server_acknowledged:"设备已确认",device_rejected:"设备返回错误",plc_rejected:"设备返回错误",server_rejected:"设备返回错误",partially_applied:"部分点位写入成功",uncertain:"写入结果不确定",not_sent:"写请求未发送"}[write.delivery]||"尚未写入");
  }
  function stateText(runtime) {
    if (runtime?.phase === "stopping") return tr("正在关闭连接");
    if(runtime?.phase==="running"&&isDialin(runtime.data?.protocol)){
      const c=runtime.data.connection||{};
      if(c.portError)return tr("端口不可用");
      return tr(c.state==="online"?runtime.data.ok?"采集中":"已连入，读取异常":c.state==="offline"?"设备未连入":"等待设备连入");
    }
    if(isService(runtime?.data?.protocol)&&runtime.phase==="running")return tr({starting:"正在启动服务",listening:"服务运行中",failed:"服务启动失败",stopped:"已停止"}[runtime.data.state]||"正在启动服务");
    if(runtime?.phase==="running"&&isDlt645(runtime.data?.protocol)&&runtime.data.ok===false)
      return tr(runtime.data.channels?.some(p=>p.quality==="good")?"部分点位读取失败":"抄表失败");
    if(runtime?.phase==="running"&&runtime.data?.protocol==="http-client")
      return tr({waiting:"等待首次响应",requesting:"正在请求平台…",ready:"等待下次请求",warning:"请求正常，有隔离缓存",failed:"请求失败"}[runtime.data.state]||"等待首次响应");
    if(runtime?.phase==="running"&&!isService(runtime.data?.protocol)&&runtime.error)return tr("连接失败");
    if(runtime?.phase==="running"&&runtime.data?.ok===true&&runtime.data?.channels?.length)return tr("采集中");
    if(runtime?.phase==="running"&&["opcua-client","melsec-mc","siemens-s7"].includes(runtime.data?.protocol)&&runtime.data?.channels?.some(p=>p.quality==="good"&&p.value!==null))return tr("采集中");
    if (runtime?.phase === "running" && runtime.data?.protocol === "mqtt-client") {
      const states={idle:"等待连接",resolving:"正在解析地址",connecting:"正在连接服务器",tls_handshake:"正在协商 TLS",tls_verifying:"正在验证证书",mqtt_connecting:"正在连接 MQTT",subscribing:"正在确认订阅",online:"MQTT 已就绪",retrying:"等待重连",failed:"连接失败",stopping:"正在关闭连接",stopped:"已停止"};
      return tr(states[runtime.data.state] || "等待连接");
    }
    if(runtime?.phase==="running"&&runtime.data?.protocol==="opcua-client")return tr({connected:"已连接",reconnecting:"等待重连",stopped:"已停止"}[runtime.data.state]||"连接中");
    if(runtime?.phase==="running"&&isPlcClient(runtime.data?.protocol))return tr({connecting:"连接中",connected:"已连接",reconnecting:"等待重连",stopped:"已停止"}[runtime.data.state]||"连接中");
    if (!runtime || runtime.phase === "stopped") return tr("已停止");
    if (runtime.phase === "failed") return tr("运行失败");
    if (runtime.connectedChannels > 0) return tr("已连接，等待数据");
    if (runtime.connectingChannels > 0) return tr("连接中");
    if (runtime.listeningChannels > 0) return tr("等待设备接入");
    return tr("正在连接");
  }
  function runtimeTone(runtime) {
    if (!runtime || runtime.phase === "stopped" || runtime.phase === "stopping") return "neutral";
    const sample = runtime.data;
    if (runtime.phase === "failed" || runtime.error || sample?.state === "failed" || sample?.connection?.portError) return "error";
    if(sample?.protocol==="http-client"&&sample.state==="warning")return "warning";
    if (isDlt645(sample?.protocol) && sample.ok === false) return "warning";
    if (sample?.state === "stopped" || sample?.state === "stopping") return "neutral";
    const connection = sample?.connection?.state;
    if (["retrying","reconnecting"].includes(sample?.state) || connection === "offline" ||
        (connection === "online" && sample?.ok === false)) return "warning";
    if (sample?.ok === true || ["online","connected","listening"].includes(sample?.state)) return "success";
    return "pending";
  }
  function updateRuntime() {
    if (!runtimeNodes.size) return;
    const states = new Map(data.runtime.map(r => [r.id, r]));
    for (const [id, node] of runtimeNodes) {
      const runtime = states.get(id), summary = stateText(runtime);
      if (node.state.textContent !== summary) node.state.textContent = summary;
      node.state.dataset.tone = runtimeTone(runtime);
      const broker=isService(runtime?.data?.protocol),sample=runtime?.data;
      const basic = isDialin(sample?.protocol)?dialinLine(runtime):runtime?.error || (sample?.protocol==="modbus-rtu-slave"?sample.path+" · "+sample.baud+" · "+tr("站号 / Unit ID")+" "+sample.unitId:broker?sample.listenAddress+":"+sample.port+" · "+tr("在线连接")+" "+(sample.connections||0)+" / "+sample.maxConnections:runtime?.receivedAt ? tr("最近收包：")+new Date(runtime.receivedAt*1000).toLocaleString(uiLocale()) : tr("尚未收到设备数据"));
      const line=basic+(isModbusService(sample?.protocol)&&!runtime?.error?" · "+tr("请求次数")+" "+(sample.requests||0)+" · "+tr("写入次数")+" "+(sample.writes||0)+" · "+tr("异常响应")+" "+(sample.exceptions||0)+(sample.protocol==="modbus-rtu-slave"?" · CRC "+(sample.crcErrors||0)+" · "+tr("广播次数")+" "+(sample.broadcasts||0):""):"");
      const uaDelivery={queued:"写请求已排队",pending_response:"等待服务器确认",server_acknowledged:"服务器已确认",server_rejected:"服务器返回错误",partially_applied:"部分点位写入成功",uncertain:"写入结果不确定",not_sent:"写请求未发送"};
      const mode=Object.hasOwn(uaSecurityLabel,sample?.securityMode)?uaSecurityLabel[sample.securityMode]:"";
      const displayed=isUa(sample?.protocol)?line+(mode?" · "+tr(mode):"")+(sample.lastWrite?" · "+tr(uaDelivery[sample.lastWrite.delivery]||"尚未写入"):""):isPlcClient(sample?.protocol)?line+" · "+tr("读取批次")+" "+(sample.readBatches||0)+(sample.lastWrite?" · "+tr({queued:"写请求已排队",pending_response:"等待 PLC 确认",plc_acknowledged:"PLC 已确认",uncertain:"写入结果不确定",plc_rejected:"PLC 返回错误",not_sent:"写请求未发送"}[sample.lastWrite.delivery]||"尚未写入"):""):line;
      const delivery=deviceDelivery(sample),detail=isModbusMaster(sample?.protocol)||sample?.lastWrite?.scope==="source"?line+(delivery?" · "+delivery:""):displayed;
      if(node.detail.textContent!==detail)node.detail.textContent=detail;
      node.latest = runtime;
      // Do not stringify potentially large samples until the user expands them.
      if (node.disclosure.open) writeOutput(node);
    }
  }
  // MQTT writes (southbound): broker acknowledgement is not execution; only the device's own report is.
  const mqttWriteText={pending_puback:"已发出，等待 Broker 确认",device_confirmed:"设备已执行",not_confirmed:"Broker 已收到，设备未确认执行",uncertain:"交付结果不确定",not_sent:"未发出"};
  const mqttShown=(value,unit)=>typeof value==="boolean"?tr(value?"开":"关"):String(value)+(unit?" "+unit:"");
  function mqttWriteResult(last,point){
    const entry=(last.values||[]).find(v=>v.key===point.key)||{},waiting=last.delivery==="awaiting_readback";
    let text=tr(waiting?(entry.brokerAcknowledged?"Broker 已确认，等待设备读回":"已发出，等待设备读回"):mqttWriteText[last.delivery]||"交付结果不确定");
    if(entry.value!==undefined)text=tr("写入")+" "+mqttShown(entry.value,point.unit)+" · "+text;
    if(last.delivery==="device_confirmed"&&entry.readback!=null)text+=" · "+tr("读回")+" "+mqttShown(entry.readback,point.unit);
    else if(last.reason&&!waiting)text+=" · "+tr(last.reason);
    return text;
  }
  // MQTT northbound reports (docs/53): what was sent, and what waits on disk for the platform.
  const reportResult={sent:"已发出",pending_puback:"等待 Broker 确认",broker_acknowledged:"Broker 已确认",cached:"已缓存，待补发",not_sent:"未发出"};
  const fill=(text,values)=>tr(text).replace(/\{(\w+)\}/g,(m,k)=>values[k]??m);
  const reportBytes=n=>n<1024?Math.round(n)+" B":n<1048576?(n/1024).toFixed(1)+" KB":(n/1048576).toFixed(1)+" MB";
  function spoolText(s,http=false){
    const parts=[s.messages>0?fill(s.resending?"断线缓存：待补发 {n} 条（{size}），最早 {time}，正在补发":"断线缓存：待补发 {n} 条（{size}），最早 {time}，连接恢复后补发",
      {n:s.messages,size:reportBytes(s.bytes||0),time:new Date(s.oldestMs).toLocaleString(uiLocale())}):s.resent?fill("断线缓存为空，已补发 {n} 条",{n:s.resent}):tr("断线缓存为空")];
    if(s.quarantined)parts.push(fill("已隔离 {n} 条（{size}）",{n:s.quarantined,size:reportBytes(s.quarantinedBytes||0)}));
    if(s.dropped)parts.push(fill(http?"未能保留或投递 {n} 条":"缓存满后丢弃了最旧的 {n} 条",{n:s.dropped}));
    if(s.full)parts.push(tr("磁盘剩余空间不足 10%，新消息没有缓存"));
    if(s.error)parts.push(tr(http?s.error:"断线缓存读写出错"));
    return parts.join(tr("；"));
  }
  function mqttReportStatus(node,sample){
    const reports=Array.isArray(sample.reports)?sample.reports:[];
    if(!reports.length){if(node.reportBox)node.reportBox.hidden=true;return;}
    if(!node.reportBox){node.reportBox=el("div","pl-report-status");node.table.after(node.reportBox);}
    const time=ms=>ms?new Date(ms).toLocaleString(uiLocale()):"—";
    const rows=reports.map(r=>[(r.name||r.key)+(r.model?" · "+fill(r.perMinute?"{online} / {devices} 台在线，每分钟 {n} 条":"{online} / {devices} 台在线",{online:r.online||0,devices:r.devices||0,n:r.perMinute}):""),String(r.topic||"").replaceAll("${gateway}",data.gateway||"${gateway}"),time(r.lastMs),(r.enabled===false?tr("已停用"):tr(reportResult[r.result]||"尚未发送"))+(r.error?" · "+tr(r.error):"")+(r.warning?" · "+r.warning:""),String(r.sent||0)+" / "+String(r.cached||0)]);
    const signature=JSON.stringify([rows,sample.spool,uiLocale()]);node.reportBox.hidden=false;
    if(signature===node.reportSignature)return;node.reportSignature=signature;
    const table=el("table","pl-channel-table"),head=el("thead"),heading=el("tr"),body=el("tbody");
    for(const title of ["上报","发布主题","最近发送","结果","已发 / 已缓存"]){const cell=label("th","",title);cell.scope="col";heading.append(cell);}head.append(heading);
    for(const values of rows){const row=el("tr");for(const v of values)row.append(el("td","",v));body.append(row);}table.append(head,body);
    node.reportBox.replaceChildren(label("h3","pl-report-title","数据上报"),table,el("p","pl-field-help",spoolText(sample.spool||{})));
  }
  // MQTT platform control (docs/53): what the platform asked for and what came of it.
  const controlResult={ok:"已执行",rejected:"已拒绝",uncertain:"结果不确定",busy:"设备忙",expired:"已过期",ignored:"已忽略"};
  function mqttControlStatus(node,sample){
    const c=sample.controls;
    if(!c){if(node.controlBox)node.controlBox.hidden=true;return;}
    if(!node.controlBox){node.controlBox=el("div","pl-report-status");(node.reportBox||node.table).after(node.controlBox);}
    const shown=v=>v===null||v===undefined?"—":typeof v==="boolean"?tr(v?"开":"关"):String(v);
    const rows=(c.log||[]).map(e=>[new Date(e.atMs).toLocaleString(uiLocale()),[e.rule,e.device,e.point].filter(Boolean).join(" · "),shown(e.value),tr(controlResult[e.result]||e.result),[e.reason?tr(e.reason):"",e.id?tr("请求号")+" "+e.id:""].filter(Boolean).join(" · ")||"—"]);
    const signature=JSON.stringify([rows,c.received,c.executed,c.pending,uiLocale()]);node.controlBox.hidden=false;
    if(signature===node.controlSignature)return;node.controlSignature=signature;
    const parts=[label("h3","pl-report-title","平台控制"),el("p","pl-field-help",fill("{rules} 条规则，已收到 {received} 条命令，执行成功 {executed} 条",{rules:c.rules,received:c.received,executed:c.executed})+(c.pending?fill("，{n} 条在等设备结果",{n:c.pending}):""))];
    if(rows.length){
      const table=el("table","pl-channel-table"),head=el("thead"),heading=el("tr"),body=el("tbody");
      for(const title of ["时间","规则 · 点位","写入值","结果","原因"]){const cell=label("th","",title);cell.scope="col";heading.append(cell);}head.append(heading);
      for(const values of rows){const row=el("tr");for(const v of values)row.append(el("td","",v));body.append(row);}table.append(head,body);parts.push(table);
    }else parts.push(label("p","pl-field-help","还没有收到平台命令。"));
    node.controlBox.replaceChildren(...parts);
  }
  function writeOutput(node) {
    const sample = node.latest?.data, channels = sample?.channels;
    if(sample?.protocol==="http-client"){httpStatus(node,sample);if(!channels?.length)return;}
    if(sample?.protocol==="mqtt-client"){mqttReportStatus(node,sample);mqttControlStatus(node,sample);}
    if(isUa(sample?.protocol)||sample?.protocol==="local-io"||isDlt645(sample?.protocol)){
      const local=sample.protocol==="local-io",meter=isDlt645(sample.protocol);
      const rows=(channels||[]).map(p=>[...(local?[p.key]:[p.name+" · "+p.key,meter?p.di:p.nodeId]),local?(p.value==null?"—":tr(p.value?"高电平（1）":"低电平（0）")):p.value===null?"—":String(p.value)+(p.unit?" "+p.unit:""),local&&(p.checking||p.restoreFailed)?tr(p.checking?"正在点检":"输出恢复未确认"):meter&&p.quality!=="good"?tr(p.status||"无有效数值")+(p.exceptionCode===undefined?"":" 0x"+p.exceptionCode.toString(16).toUpperCase().padStart(2,"0")):tr({good:"有效",uncertain:"数据质量不确定",stale:"等待重新采集",bad:"无有效数值"}[p.quality]||"无有效数值"),tr(p.writable?"可写":"只读")]);
      const signature=JSON.stringify([rows,uiLocale()]);node.table.hidden=node.raw.hidden=false;
      if(signature!==node.sampleSignature){const head=el("thead"),heading=el("tr"),body=el("tbody");for(const title of (local?["点位","电平","质量","访问权限"]:["点位",meter?"数据标识 DI":"NodeId","数值","质量","访问权限"])){const cell=label("th","",title);cell.scope="col";heading.append(cell);}head.append(heading);for(const values of rows){const row=el("tr");for(const v of values)row.append(el("td","",v));body.append(row);}node.table.replaceChildren(head,body);node.sampleSignature=signature;}
      if(node.output.parentNode!==node.raw)node.raw.append(node.output);if(node.raw.open)node.output.textContent=JSON.stringify(sample,null,2);return;
    }
    if(isModbusService(sample?.protocol)||isPlcClient(sample?.protocol)||isModbusMaster(sample?.protocol)){
      const mc=isPlcClient(sample.protocol);
      const rows=(channels||[]).map(p=>[p.name+" · "+p.key,mc?p.device:tr({coil:"线圈",discrete:"离散输入",holding:"保持寄存器",input:"输入寄存器"}[p.area])+" / "+p.address,
        p.value===null?"—":String(p.value)+(p.unit?" "+p.unit:""),tr({good:"有效",uncertain:"已采集，未标注质量",stale:mc||isModbusMaster(sample.protocol)?"等待重新采集":"来源数据已过期",bad:mc||isModbusMaster(sample.protocol)?"无有效数值":"无有效来源数据"}[p.quality]||"无有效来源数据"),tr(p.writable?"可写":"只读"),mc?tr({plc_acknowledged:"PLC 已确认",uncertain:"写入结果不确定",plc_rejected:"PLC 返回错误"}[p.writeResult]||"尚未写入"):isModbusMaster(sample.protocol)||p.source==="instance"?deviceDelivery({lastWrite:{delivery:p.writeResult}}):tr(p.writeResult==="applied_local"?"已写入网关":"未写入")]);
      const signature=JSON.stringify([rows,uiLocale()]);node.table.hidden=node.raw.hidden=false;
      if(signature!==node.sampleSignature){const head=el("thead"),heading=el("tr"),body=el("tbody");
        for(const title of ["点位",sample.protocol==="siemens-s7"?"绝对地址":mc?"软元件地址":"区域 / 地址","数值","质量","访问权限","最近写入"]){const cell=label("th","",title);cell.scope="col";heading.append(cell);}head.append(heading);
        for(const values of rows){const row=el("tr");for(const v of values)row.append(el("td","",v));body.append(row);}node.table.replaceChildren(head,body);node.sampleSignature=signature;
      }
      if(node.output.parentNode!==node.raw)node.raw.append(node.output);
      if(node.raw.open){const text=JSON.stringify(sample,null,2);if(node.output.textContent!==text)node.output.textContent=text;}
      return;
    }
    if(["mqtt-client","http-client"].includes(sample?.protocol)&&Array.isArray(channels)&&channels.length){   // southbound: points parsed from messages
      const writes=channels.some(p=>p.writable);
      const rows=channels.map(p=>[(p.name||p.key)+" · "+p.key,p.path||tr("整条消息"),p.value===null||p.value===undefined?"—":mqttShown(p.value,p.unit),
        p.quality==="good"?tr("有效"):tr(p.status||"无有效数值"),p.timestampMs?new Date(p.timestampMs).toLocaleString(uiLocale()):"—",
        ...(writes?[!p.writable?"—":!p.writeResult?tr("尚未写入"):tr(p.writeResult==="awaiting_readback"?"等待设备读回":mqttWriteText[p.writeResult]||"交付结果不确定")+" · "+mqttShown(p.writeValue,p.unit)]:[])]);
      const signature=JSON.stringify([rows,uiLocale()]);node.table.hidden=node.raw.hidden=false;
      if(signature!==node.sampleSignature){node.sampleSignature=signature;const head=el("thead"),heading=el("tr"),body=el("tbody");
        for(const title of ["点位","字段","数值","状态","收到时间",...(writes?["最近写入"]:[])]){const cell=label("th","",title);cell.scope="col";heading.append(cell);}head.append(heading);
        for(const values of rows){const row=el("tr");for(const v of values)row.append(el("td","",v));body.append(row);}node.table.replaceChildren(head,body);}
      if(node.output.parentNode!==node.raw)node.raw.append(node.output);
      if(node.raw.open){const text=JSON.stringify(sample,null,2);if(node.output.textContent!==text)node.output.textContent=text;}
      return;
    }
    if (["mqtt-client","mqtt-broker"].includes(sample?.protocol)) {
      node.table.hidden=node.raw.hidden=false;
      const rows=sample.protocol==="mqtt-broker"?[["监听地址",sample.listenAddress+":"+sample.port],["在线连接",String(sample.connections||0)+" / "+String(sample.maxConnections||0)],["会话数量",sample.sessions||0],["订阅数量",sample.subscriptions||0],["保留消息",sample.retained||0],["排队消息",sample.queued||0],["接收发布",sample.published||0],["转发消息",sample.delivered||0],["认证拒绝",sample.authRefused||0],["权限拒绝",sample.denied||0]]:[["TLS 身份认证",sample.transportSecurity==="none"?tr("未使用（TCP 明文）"):sample.tlsAuthenticated?tr("已通过"):tr("尚未通过")],["MQTT 连接",sample.mqttConnected?tr("已连接"):tr("未连接")],["已确认订阅",String(sample.subscriptionsConfirmed||0)+" / "+String(sample.subscriptionCount||0)],["收到消息",String(sample.messagesReceived||0)]];
      if(sample.message)rows.push(["最近主题",sample.message.topic],["载荷大小",String(sample.message.bytes)+" bytes"],["消息时间",new Date(sample.message.timestamp*1000).toLocaleString(uiLocale())]);
      if(sample.lastPublish)rows.push(["最近发布",sample.lastPublish.key],["发布结果",tr({broker_acknowledged:"Broker 已确认",uncertain:"交付结果不确定",pending_puback:"等待 Broker 确认",unconfirmed:"已排队，无交付确认"}[sample.lastPublish.delivery]||"等待 Broker 确认")]);
      const signature=JSON.stringify([rows,uiLocale()]);
      if(node.sampleSignature!==signature){
        node.sampleSignature=signature;const head=el("thead"),heading=el("tr"),body=el("tbody");
        for(const title of ["项目","状态 / 值"]){const cell=label("th","",title);cell.scope="col";heading.append(cell);}head.append(heading);
        for(const [title,value] of rows){const row=el("tr");row.append(label("td","",title),el("td","",String(value)));body.append(row);}
        node.table.replaceChildren(head,body);
      }
      if(node.output.parentNode!==node.raw)node.raw.append(node.output);
      if(node.raw.open){const text=JSON.stringify(sample,null,2);if(node.output.textContent!==text)node.output.textContent=text;}
      return;
    }
    const structured = Array.isArray(channels) && channels.length > 0 && channels.length <= 64;
    node.table.hidden = !structured; node.raw.hidden = !structured;
    if (structured) {
      const rows = channels.map((channel, index) => {
        const item = channel && typeof channel === "object" ? channel : {value:channel};
        const value = item.value, valid = typeof value === "boolean" || (typeof value === "number" && Number.isFinite(value));
        // This legacy plugin provides raw values only. Flag its known suspicious
        // marker for inspection; do not invent a unit or certify sensor health.
        const suspect = node.plugin === "tp1608-modbus" && valid && Math.abs(value - 1999.9) < 0.01;
        return [item.name || tr("通道 ") + (index + 1), valid ? String(value) : "—", item.unit || tr("未提供"),
          (item.status==="ok"?tr("有效"):item.status) || (!valid ? tr("无有效数值") : suspect ? tr("疑似无输入或超量程，待核对") : tr("已采集，未标注质量"))];
      });
      const signature = JSON.stringify([rows, uiLocale()]);
      if (node.sampleSignature !== signature) {
        node.sampleSignature = signature;
        const head = el("thead"), headings = el("tr");
        for (const title of ["通道", "数值", "单位", "数值状态"]) {const cell = label("th", "", title); cell.scope = "col"; headings.append(cell);}
        head.append(headings); const body = el("tbody");
        for (const values of rows) {const row = el("tr"); for (const value of values) row.append(el("td", "", String(value))); body.append(row);}
        node.table.replaceChildren(head, body);
      }
      if (node.output.parentNode !== node.raw) node.raw.append(node.output);
    } else if (node.output.parentNode !== node.disclosure) node.disclosure.append(node.output);
    if (!structured || node.raw.open) {
      const text = sample === undefined ? tr("尚未收到设备数据") : JSON.stringify(sample, null, 2);
      if (node.output.textContent !== text) node.output.textContent = text;
    }
  }
  function instanceRow(instance, pkg) {
    const row = el("article", "pl-instance"), title = el("div", "pl-instance-title"), state = el("span", "pl-status");
    title.append(el("h3", "", instance.name || pkg.name || pkg.id), state);
    const detail = el("p", "pl-muted"), disclosure = el("details", "pl-data"), output = el("pre", "pl-output"); output.translate = false;
    const table = el("table", "pl-channel-table"), raw = el("details", "pl-raw"); table.hidden = raw.hidden = true;
    raw.append(label("summary", "", "原始数据"));
    disclosure.append(label("summary", "", isService(pkg.protocol)?"服务状态":"最近数据"), table, raw, output);
    const node = {state, detail, disclosure, output, table, raw, plugin:pkg.id}; runtimeNodes.set(instance.id, node);
    raw.ontoggle = () => {if (raw.open) writeOutput(node);};
    disclosure.ontoggle = () => {if (disclosure.open) writeOutput(node);};
    const controls = el("div", "pl-actions");
    const toggleRuntime = button(instance.enabled ? "停止" : "启动", event => run(event.currentTarget, async () => {
      await request({action:instance.enabled ? "instance.stop" : "instance.start", id:instance.id}); await refresh(true);
      if (view.kind === "package" && view.id === pkg.id) showPackage(pkg.id);
    }));
    if (instance.enabled) toggleRuntime.classList.add("pl-stop-action");
    controls.append(button("配置", () => editInstance(pkg, instance)), toggleRuntime);
    if(pkg.protocol==="local-io"&&instance.enabled)controls.append(button("设置输出电平",()=>showLocalIoWrite(pkg,instance)));
    if(isUa(pkg.protocol)){if(pkg.protocol==="opcua-client"){controls.append(button("浏览节点",()=>showUaBrowse(pkg,instance)));if(pkg.points?.some(p=>p.writable))controls.append(button("写入节点",()=>showUaWrite(pkg,instance)));}else if(instance.config?.mappings?.some(p=>p.source==="local"&&p.writable))controls.append(button("更新本地值",()=>showModbusValues(pkg,instance)));}
    else if(isPlcClient(pkg.protocol)||isModbusMaster(pkg.protocol)){if(pkg.points?.some(p=>p.writable))controls.append(button(isModbusMaster(pkg.protocol)?"写入设备":"写入 PLC",()=>showPlcWrite(pkg,instance)));}
    else if(pkg.protocol==="mqtt-client"&&pkg.points?.some(p=>p.writable))controls.append(button("写入设备",()=>showMqttWrite(pkg,instance)));
    // Polled acquisition is recorded as device history (docs/91 §8.1, §10.1).
    if(openHistory&&recordable(pkg)){
      const toggle=el("label","pl-row-toggle"),box=input("checkbox");box.checked=instance.history!==false;
      box.onchange=()=>run(box,async()=>{try{await request({action:"instance.history",id:instance.id,enabled:box.checked});}finally{await refresh(true);}});
      toggle.append(box,label("span","","记录历史"));
      controls.append(toggle,button(store.historyEnabled===false?"历史未启用":"历史",event=>run(event.currentTarget,()=>openHistory(instance.id))));
    }
    else if (isModbusService(pkg.protocol)) { if(instance.config?.mappings?.some(p=>p.source==="local"))controls.append(button("更新本地值",()=>showModbusValues(pkg,instance))); }
    else if (pkg.protocol!=="mqtt-broker"&&pkg.protocol!=="mqtt-client"&&pkg.protocol!=="http-client"&&pkg.tools?.length) controls.append(button("设备操作", () => showTools(pkg, instance)));
    if (pkg.protocol==="mqtt-client"&&pkg.publications?.length) controls.append(button("发布消息", () => showMqttPublish(pkg, instance)));
    // The device as a reference in the conversation (composer "+" -> 插件).
    if(addReference)controls.append(button("添加到对话",()=>{const error=addReference(deviceRef(instance,pkg));if(error)note(error,true);}));
    if(openAppCreation)controls.append(button("创建应用",()=>{
      const ref = deviceRef(instance,pkg);
      return openAppCreation({name:ref.name, references:[ref]});
    }));
    row.append(title, detail, controls, disclosure); return row;
  }
  const packageRef=pkg=>({kind:"plugin",id:pkg.id,name:pkg.name||pkg.id,version:pkg.version});
  function attachPackage(pkg, draft="") {
    const error=addReference(packageRef(pkg),draft);
    if(error)note(error,true);
  }
  const deviceRef=(instance,pkg)=>({kind:"device",instanceId:instance.id,name:instance.name||pkg?.name||instance.id,plugin:pkg?.name||pkg?.id||"",
    pointCount:(pkg?.protocol!=="http-client"&&Array.isArray(pkg?.points)&&pkg.points.length?pkg.points:Array.isArray(instance.config?.mappings)?instance.config.mappings:[]).length});
  let libraryStyled=null;
  function libraryStyles() {   // the picker uses the library's dialog and list styles
    if(!libraryStyled)libraryStyled=new Promise((resolve,reject)=>{
      if(document.querySelector('link[href^="/library.css"]'))return resolve();
      const sheet=el("link");sheet.rel="stylesheet";sheet.href="/library.css?v=0.3.11-20261228";
      sheet.onload=()=>resolve();sheet.onerror=()=>{sheet.remove();libraryStyled=null;reject(new Error(tr("插件加载失败")));};
      document.head.append(sheet);
    });
    return libraryStyled;
  }
  /* Composer "+" -> 插件: one device or service per pick; ones already attached are shown as added. */
  function pickerError(error) {
    note(error.message, true);
    return null;
  }
  async function pickDevice(taken=[],options={}) {
    await Promise.all([ensureStyles(), libraryStyles()]);
    await refresh();
    return new Promise(resolve=>{
      const chat=options.target==="chat";
      const focus=document.activeElement,dialog=el("dialog","lib-dialog lib-picker pl-pick"),heading=label("h2","",options.title||(chat?"选择插件或设备":"选择插件设备"));
      heading.id="plugin-pick-title";dialog.setAttribute("aria-labelledby",heading.id);
      const finish=value=>{dialog.close();dialog.remove();if(focus?.isConnected)focus.focus();resolve(value);};
      const header=el("header","lib-dialog-header");header.append(heading,iconButton("关闭","close",()=>finish(null)));
      const body=el("div","lib-picker-body"),bar=el("div","lib-search-bar"),tools=el("div","lib-search-tools"),box=el("div","lib-search"),search=el("input");
      search.type="search";search.maxLength=120;search.autocomplete="off";uiAttr(search,"placeholder","搜索设备或插件");uiAttr(search,"aria-label","搜索设备或插件");
      box.append(icon("search"),search);tools.append(box);bar.append(tools);
      const list=el("div","lib-list lib-select-list"),line=el("p","lib-list-status lib-muted");line.setAttribute("role","status");
      const hint=label("p","pl-field-help pl-pick-hint",options.hint||(chat?"选择插件可在对话中修改定义，选择设备可查看读数或调整设备配置。":options.target==="app"?"将所选设备的点位和读数作为创建应用的参考。":"加入后，模型会拿到这台设备当前的状态、点位和读数，并按你说的去读取或操作它；写入仍按网关的写入规则。"));
      body.append(bar,hint,list,line);dialog.append(header,body);dialog.oncancel=event=>{event.preventDefault();finish(null);};
      document.body.append(dialog);dialog.showModal();
      const name=(x,y)=>String(x||"").localeCompare(String(y||""),"zh-CN");
      const items=(data.instances||[]).map(instance=>({instance,pkg:data.plugins.find(p=>p.id===instance.plugin&&p.installed)})).filter(x=>x.pkg&&(!options.filter||options.filter(x)));
      if(chat)for(const pkg of data.plugins.filter(p=>p.installed))items.push({pkg});
      items.sort((a,b)=>name(a.pkg.name||a.pkg.id,b.pkg.name||b.pkg.id)||name(a.instance?.name,b.instance?.name));
      const draw=()=>{
        const q=search.value.trim().toLowerCase();list.replaceChildren();
        const matched=items.filter(({instance,pkg})=>!q||[instance?.name,pkg.name,pkg.id].some(v=>String(v||"").toLowerCase().includes(q))),shown=matched.slice(0,100);
        if(matched.length>shown.length)list.append(el("p","pl-field-help",()=>fill("共 {n} 项匹配，只显示前 100 项；继续输入可缩小范围。",{n:matched.length})));
        for(const {instance,pkg} of shown){
          const ref=instance?deviceRef(instance,pkg):packageRef(pkg);
          const added=taken.includes(instance?instance.id:"plugin:"+pkg.id);
          const runtime=instance&&(data.runtime||[]).find(r=>r.id===instance.id);
          const row=el("button","lib-row pl-pick-row"),glyph=el("span","lib-file-icon"),info=el("span","lib-file-info");
          row.type="button";row.disabled=added||(!options.report&&options.target!=="app"&&canReference?.()===false);glyph.append(icon("plugins"));
          const details=()=>instance?[ref.plugin!==ref.name?ref.plugin:"",stateText(runtime),ref.pointCount+tr(" 个点位")]:[tr("插件定义"),ref.version,ref.id];
          info.append(el("span","lib-file-title",ref.name),el("span","lib-file-description",()=>[...details(),added?tr("已添加"):""].filter(Boolean).join(" · ")));
          row.append(glyph,info);row.onclick=()=>finish(ref);list.append(row);
        }
        line.hidden=!!shown.length;uiText(line,()=>items.length?tr("没有找到匹配的设备或插件。"):chat?tr("还没有已安装的插件。"):tr("还没有设备。在插件页添加设备后，可以把它加入对话。"));
      };
      search.oninput=draw;draw();search.focus();
    });
  }
  store.pickPluginDevice=(taken,options)=>pickDevice(taken,options);
  store.showPluginPackage=async id=>{await refresh();showPackage(id);};
  store.showPluginInstance=async id=>{   // a device reference opened from a message
    await refresh();const instance=(data.instances||[]).find(i=>i.id===id);
    if(!instance||!data.plugins.some(p=>p.id===instance.plugin&&p.installed)){showCatalog(true);note(tr("这台设备已不在插件中。"),true);return;}
    showPackage(instance.plugin);
  };
  /* Export: the installed package as the same tar.gz that "导入插件" accepts; devices and credentials stay here. */
  async function exportPackage(pkg) {
    note("");
    try {
      const blob = await api("/api/plugins/" + encodeURIComponent(pkg.id) + "/package", {responseType: "blob"});
      const base = String(pkg.name || pkg.id).replace(/[\\/:*?"<>|\u0000-\u001f]/g, "_").trim().slice(0, 80) || pkg.id;
      const url = URL.createObjectURL(blob), link = el("a");
      link.href = url; link.download = base + "-" + (pkg.version || "1") + ".tar.gz"; document.body.append(link); link.click(); link.remove();
      setTimeout(() => URL.revokeObjectURL(url), 1000);
      note("已导出插件包。在其他网关的插件页点击“导入插件”即可安装。设备和凭据可在目标网关配置。");
    } catch (error) {note(() => tr("导出插件失败：") + tr(error.message), true);}
  }
  function showPackage(id, currentPanel = view.parentId === id ? view.parentPanel || "devices" : "devices") {
    const pkg = data.plugins.find(p => p.id === id && p.installed);
    if (!pkg) {showCatalog(true); return;}
    const entering = view.kind !== "package" || view.id !== id || view.panel !== "devices";
    const root = section(pkg.name || pkg.id, {kind:"package", id, panel:currentPanel});
    root.classList.add("pl-package");
    detailSignature = detailVersion();
    const hero = el("header", "pl-detail-header"), top = el("div", "pl-detail-top"), actions = el("div", "pl-actions");
    const instances = data.instances.filter(i => i.plugin === id),service=isService(pkg.protocol);
    const actionTitle=service ? (instances.length?"添加服务":"继续配置") : (instances.length?"添加另一台设备":"添加设备");
    if(addReference)actions.append(button("添加到对话",()=>attachPackage(pkg)));
    actions.append(button(actionTitle,()=>editInstance(pkg),true));
    const identity = el("div", "pl-package-identity"), summary = el("div", "pl-package-summary");
    const meta = el("p", "pl-package-meta");
    meta.append(label("span", "", () => protocolName(pkg.protocol || "custom")));
    if (pkg.version) meta.append(label("span", "", () => fill("版本 {version}", {version:pkg.version})));
    if (!pkg.enabled) meta.append(label("span", "pl-status", "已在 Codex 中禁用"));
    summary.append(el("h1", "", pkg.name || pkg.id), meta);
    identity.append(protocolGlyph(pkg.protocol, true), summary);
    top.append(identity, actions); hero.append(top); root.append(hero);

    const sections = el("div", "pl-package-tabs"), panel = el("section", "pl-package-panel"), controls = new Map();
    sections.setAttribute("role", "tablist"); uiAttr(sections, "aria-label", "插件详情");
    panel.id = "pl-package-panel"; panel.setAttribute("role", "tabpanel"); panel.tabIndex = 0;
    for (const [key, title] of [["devices", service?"服务":"设备"], ["info", "插件信息"]]) {
      const control = button(title, () => selectPanel(key, true));
      control.id = "pl-package-" + key; control.setAttribute("role", "tab");
      control.setAttribute("aria-controls", panel.id); sections.append(control); controls.set(key, control);
    }
    sections.onkeydown = event => {
      const next = {ArrowLeft:view.panel === "devices" ? "info" : "devices", ArrowRight:view.panel === "devices" ? "info" : "devices", Home:"devices", End:"info"}[event.key];
      if (next) {event.preventDefault(); selectPanel(next, true);}
    };
    root.append(sections, panel);
    selectPanel(currentPanel, false);

    function selectPanel(key, focus) {
      const changed = panel.getAttribute("aria-labelledby") !== controls.get(key).id;
      if (changed) {
        closeMenu(); view.panel = key; runtimeNodes.clear();
        for (const [id, control] of controls) {
          control.setAttribute("aria-selected", String(id === key)); control.tabIndex = id === key ? 0 : -1;
        }
        panel.setAttribute("aria-labelledby", controls.get(key).id);
        panel.replaceChildren();
        if (key === "info") showPackageInfo(panel, pkg);
        else {
          if (service) panel.append(creationSteps(instances.length?3:2,instances.some(i=>data.runtime.some(r=>r.id===i.id&&r.phase==="running"))));
          if (!instances.length) {
            panel.append(label("p", "pl-muted", service?"插件已创建，继续配置连接与访问范围，保存后再启动服务。":"添加设备并配置连接后，即可开始使用。"));
          } else if (isDialin(pkg.protocol)) dialinSection(panel, pkg);
          else for (const instance of instances) panel.append(instanceRow(instance, pkg));
          updateRuntime();
          if ((entering || focus) && largeFleet()) queueRuntime(runtimeWanted());
        }
      }
      if (focus) controls.get(key).focus({preventScroll:true});
    }
  }
  function showPackageInfo(panel, pkg) {
    if (pkg.description) panel.append(el("p", "pl-package-description", pkg.description));
    const info = el("dl", "pl-info");
    info.append(label("dt", "", "插件 ID"), el("dd", "", pkg.id));
    info.append(label("dt", "", "设备操作"), pkg.tools?.length ? el("dd", "", pkg.tools.map(t => t.name).join(", ")) : label("dd", "", "无"));
    panel.append(info);
    if (pkg.points?.length) {
      const points = el("details", "pl-package-points"), rows = el("dl", "pl-info");
      for (const point of pkg.points) {
        rows.append(el("dt", "", point.name || point.key), el("dd", "", [point.key, isDlt645(pkg.protocol)?point.di:point.type, point.unit].filter(Boolean).join(" · ")));
      }
      points.append(label("summary", "", () => fill("点位定义（{n}）", {n:pkg.points.length})), rows);
      panel.append(points);
    }
    const controls = el("div", "pl-actions pl-package-management");
    controls.append(button("导出插件", () => exportPackage(pkg)));
    if (pkg.canRollback) controls.append(button("回滚版本", () => confirmPackage(pkg, "rollback")));
    const remove = button("卸载", () => confirmPackage(pkg, "uninstall")); remove.classList.add("pl-danger-action");
    controls.append(remove);
    panel.append(controls);
  }
  function openTaskRecord(task, control) {
    if (task?.threadId) return run(control, () => continueTask(task));
    showCatalog();
  }
  function showTask(id) {
    const task = currentSetup(id);
    if (!task) {showCatalog(true); return;}
    const root=section("查看配置",{kind:"task",id});
    detailSignature=detailVersion();
    root.append(el("h1","pl-task-goal",task.goal),label("span","pl-status",phases[task.phase]||"已保存"));
    if (task.message) root.append(el("p", "pl-muted", task.message));
    if(task.setup){root.append(taskCardHost(task));return;}
    if (task.nativeDraft && task.phase !== "installed" && !task.questions?.length) {
      const installed=data.plugins.find(p=>p.installed&&p.id===task.nativeDraft.id);
      if(installed)root.append(button("添加到对话",()=>attachPackage(installed),true));
      else root.append(buildNativeReview(task));
      return;
    }
    const questions = (task.questions || []).slice(0, 3);
    if (!questions.length) {root.append(button(pendingStarts.has(task.id)?"继续分析":task.threadId ? "查看对话" : "继续对话", event => run(event.currentTarget, () => continueTask(task)), true)); return;}
    const form = el("form"), values = answers.get(task.id) || {}; answers.set(task.id, values);
    for (const q of questions) {
      const options = Array.isArray(q.options) ? q.options.filter(v => typeof v === "string") : [];
      const control = options.length ? select([["", "请选择"], ...options.map(v => [v, data.serialPortOptions.find(p => p.path === v)?.name || v])], values[q.id] || "") : input("text", values[q.id] || "");
      field(form, q.title, control); control.dataset.question = q.id; control.required = true; control.oninput = () => values[q.id] = control.value;
    }
    formAction(form, "保存并继续", async () => {
      await request({action:"task.update", id:task.id, answers:{...task.answers, ...values}});
      await continueTask(task, Object.entries(values).map(([key, value]) => (questions.find(q => q.id === key)?.title || key)+"："+value).join("\n"));
    }); root.append(form);
  }
  async function continueTask(task, message) {
    if(openingTasks.has(task.id))return openingTasks.get(task.id);
    const work=resumeTask(task,message);openingTasks.set(task.id,work);
    try{return await work;}finally{if(openingTasks.get(task.id)===work)openingTasks.delete(task.id);}
  }
  async function resumeTask(task, message) {
    if(!pendingStarts.get(task.id)?._pluginGoalPending&&(task.nativeDraft||task.questions?.length||task.phase==="installed"))pendingStarts.delete(task.id);
    const pending=pendingStarts.get(task.id);
    if(pending){task.threadId=pending.threadId;task._pluginGoalPending=pending._pluginGoalPending;}
    if (task.threadId && !message && !task._pluginGoalPending) {await openConversation(task);return true;}
    if (!store.transport || store.connState !== "ready") {note("模型连接后即可继续对话。");return false;}
    if (store.sending || store.turn) {note("请等待当前回复完成，再继续对话。");return false;}
    pendingStarts.set(task.id,task);
    await openConversation(task, message, threadId => {
      const progress=task.phase==="installed"?{}:{phase:"working",questions:[]};
      if(threadId||progress.phase)return request({action:"task.update",id:task.id,...progress,
        ...(threadId?{threadId,bindThread:true}:{})});
    });
    if(!task._pluginGoalPending)pendingStarts.delete(task.id);
    return true;
  }
  const uploadRequests = new WeakMap();
  async function upload(file,onProgress) {
    if (!file?.size || file.size > 10*1024*1024) throw new Error(tr("文件需小于 10MB 且不能为空"));
    const send = (path, body) => api(path, {method:"POST", headers:{"Content-Type":"application/json"}, body:JSON.stringify(body)});
    if(onProgress)onProgress(0);
    const requestId = uploadRequests.get(file) || uploadRequestId();
    uploadRequests.set(file,requestId);
    const created = await send("/api/uploads", {name:file.name, size:file.size,
      mime:file.type || "application/octet-stream", requestId});
    uploadRequests.delete(file);
    const path = "/api/uploads/"+created.id;
    for (let at = 0; at < file.size;) {
      const chunk = file.slice(at, at+48*1024);
      const done = await api(path+"/"+at, {method:"POST", headers:{"Content-Type":"application/octet-stream"}, body:chunk});
      at += chunk.size; if (done.offset !== at) throw new Error(tr("上传进度不一致，请重试"));
      const percent = Math.floor(at/file.size*100);
      if(onProgress)onProgress(percent);
      else note(() => tr("正在上传：")+file.name+" "+percent+"%");
    }
    const done = await send(path+"/complete", {});
    if (done.id !== created.id || done.size !== file.size) throw new Error(tr("附件校验失败，请重试"));
    return done.id;
  }
  function showImport() {
    const root = section("导入插件", {kind:"import"}), form = el("form");
    root.append(glyph("file", true), label("h1", "", "导入插件"), label("p", "pl-muted", "选择从其他网关导出的插件包，或包含网关模块的 Codex 原生插件包（.tar.gz）。安装后再配置设备。"));
    const file = input("file"); file.accept = ".tar.gz,.tgz"; file.required = true;
    const picker = filePicker(file, "插件包"); form.append(picker.node);
    let uploadId, previous;
    formAction(form, "安装插件", async () => {
      const chosen = file.files[0]; file.disabled = true; picker.update();
      try {
        if (!uploadId || previous !== chosen) {uploadId = await upload(chosen); previous = chosen;}
        await request({action:"import", uploadId}); await refresh(true); showCatalog(); note("插件已安装，请添加设备");
      } finally {file.disabled = false; picker.update();}
    }); root.append(form);
  }
  function showCreate() {
    const root = section("创建插件", {kind:"create"}); root.classList.add("pl-create");
    if (!createDraft) createDraft = buildProtocolForm();
    root.append(createDraft);
    const visible=selector=>Array.from(root.querySelectorAll(selector)).find(node=>!node.closest("[hidden]"));
    const goal=visible("textarea");if(goal)resizeCreateGoal(goal);
    (visible("textarea")||visible("input:not([type=file])")||visible("select"))?.focus();
  }

  function buildProtocolForm() {
    const protocol=select([["auto","自动识别"]],"auto"),known=new Set();protocol.dataset.protocol="true";
    for(const [title,ids] of [["采集设备",["local-io","dlt645-2007","modbus-rtu","modbus-tcp","modbus-dialin","melsec-mc","siemens-s7","opcua-client"]],["消息接入",["mqtt-client","http-client","mqtt-broker"]],["提供数据服务",["modbus-tcp-server","modbus-rtu-slave","opcua-server"]]]){
      const group=el("optgroup");uiAttr(group,"label",title);
      for(const id of ids){const item=data.protocols.find(p=>p.id===id);if(!item)continue;known.add(id);const option=label("option","",id==="modbus-dialin"?item.name:(item.name||id).replace(/[（(].*$/,"").trim());option.value=id;group.append(option);}
      if(group.children.length)protocol.append(group);
    }
    const custom=el("optgroup");uiAttr(custom,"label","自定义开发");
    for(const item of data.protocols.filter(p=>!known.has(p.id))){const option=label("option","",item.name||item.id);option.value=item.id;custom.append(option);}
    const option=label("option","","自定义协议（开发）");option.value="custom";custom.append(option);protocol.append(custom);
    const draft=readCreateDraft();if(Array.from(protocol.options).some(o=>o.value===draft.protocol))protocol.value=draft.protocol;
    const root=buildCreateForm(protocol,draft);root.classList.add("pl-protocol-create");return root;
  }
  function taskCardHost(task) {
    const host=el("div","pl-task-host");
    taskCards.set(host,{host,taskId:task.id,task,editing:false,busy:false});
    renderTaskCard(taskCards.get(host),task);return host;
  }
  function taskCardState(task) {
    const setup=task.setup;
    if(task.threadId&&store.turn?.threadId===task.threadId)return tr("正在更新配置");
    if(setup.enabled)return stateText(data.runtime.find(r=>r.id===setup.instanceId)||{phase:"running"});
    if(setup.error)return tr("启动未完成");
    return tr(!setup.ready?"待补充配置":setup.instanceId?"已保存未启动":"待确认");
  }
  function sourcePointsFor(instanceId) {
    const instance=data.instances.find(i=>i.id===instanceId),pkg=data.plugins.find(p=>p.id===instance?.plugin),runtime=data.runtime.find(r=>r.id===instanceId),points=new Map();
    if(pkg?.installed!==true)return [];
    function add(point,key){if(point&&typeof point==="object"&&/^[a-zA-Z0-9_]{1,48}$/.test(key||"")&&(points.has(key)||points.size<128))points.set(key,{key,name:point.name||points.get(key)?.name||key});}
    for(const point of pkg?.protocol!=="http-client"&&Array.isArray(pkg?.points)?pkg.points:Array.isArray(instance?.config?.mappings)?instance.config.mappings:[])add(point,point?.key);
    for(const [index,point] of (Array.isArray(runtime?.data?.channels)?runtime.data.channels.slice(0,128):[]).entries())add(point,point?.key||"channel_"+(index+1));
    return [...points.values()];
  }
  function sourceFields(parent,value={},instanceId="") {
    const running=new Set(data.runtime.filter(r=>r.phase==="running").map(r=>r.id)),rank=instance=>running.has(instance.id)?0:instance.enabled?1:2;
    const installed=new Set(data.plugins.filter(p=>p.installed===true).map(p=>p.id));
    const sources=data.instances.filter(i=>i.id!==instanceId&&installed.has(i.plugin)).sort((a,b)=>rank(a)-rank(b)||(a.name||a.id).localeCompare(b.name||b.id));
    const choices=sources.map(instance=>[instance.id,()=> (instance.name||instance.id)+" · "+tr(rank(instance)===0?"运行中":instance.enabled?"未运行":"已停用")]);
    if(value.sourceInstance&&!choices.some(([id])=>id===value.sourceInstance)){
      const saved=data.instances.find(i=>i.id===value.sourceInstance),pkg=data.plugins.find(p=>p.id===saved?.plugin);
      choices.push([value.sourceInstance,()=> (saved?.name||tr("已保存来源：")+value.sourceInstance)+" · "+tr(pkg&&!pkg.installed?"插件已卸载":"来源设备不可用")]);
    }
    if(!choices.length)choices.push(["","尚无可用实例"]);
    const instance=field(parent,"来源设备",select(choices,value.sourceInstance||choices[0][0])),point=field(parent,"来源点位",select([],""));
    function fill(reset=false){
      const points=sourcePointsFor(instance.value),saved=reset?"":value.sourceKey||"",options=points.map(p=>[p.key,p.name===p.key?p.key:p.name+"（"+p.key+"）"]);
      if(saved&&!points.some(p=>p.key===saved))options.unshift([saved,()=>tr("已保存点位（暂未发现）：")+saved]);
      if(!options.length)options.push(["","暂无可选点位"]);
      const selected=saved||options[0][0],replacement=select(options,selected);point.replaceChildren(...replacement.children);point.value=selected;
    }
    instance.onchange=()=>fill(true);fill();return {instance,point};
  }
  function sourceWritable(instanceId,key) {
    const instance=data.instances.find(i=>i.id===instanceId),pkg=data.plugins.find(p=>p.id===instance?.plugin);
    return pkg?.installed===true&&pkg.runtime==="native"&&["local-io","modbus-tcp","modbus-rtu","modbus-dialin","melsec-mc","siemens-s7","opcua-client"].includes(pkg.protocol)&&pkg.points?.some(p=>p.key===key&&p.writable===true);
  }
  function sourcePointLabel(point) {
    if(point.source!=="instance")return tr("网关本地点位");
    const instance=data.instances.find(i=>i.id===point.sourceInstance),pkg=data.plugins.find(p=>p.id===instance?.plugin),metadata=sourcePointsFor(point.sourceInstance).find(p=>p.key===point.sourceKey);
    const runtime=data.runtime.find(r=>r.id===point.sourceInstance);
    const status=!pkg?"来源设备不可用":!pkg.installed?"插件已卸载":runtime?.phase==="running"?"":"未运行";
    return [instance?.name||point.sourceInstance,metadata?.name||point.sourceKey||tr("暂无可选点位"),status?tr(status):""].filter(Boolean).join(" · ");
  }
  function renderTaskCards() {
    for(const [host,record] of taskCards) {
      if(!host.isConnected){if(![...store.views.values()].some(view=>view.pluginNode===host||view.cardsNode?.contains(host)||view.node?.contains(host)))taskCards.delete(host);continue;}
      const task=currentSetup(record.taskId);
      if(!task){host.replaceChildren(label("p","pl-field-help","创建任务已删除，已安装插件、设备和采集仍保留。"));taskCards.delete(host);continue;}
      if(task?.setup)renderTaskCard(record,task);
    }
  }
  function renderTaskCard(record,task) {
    record.task=task;
    const signature=JSON.stringify([task.setup,task.nativeDraft,task.protocol,uiLocale()]);
    if(record.signature===signature||record.editing||record.busy){record.update?.(task);return;}
    record.signature=signature;record.baseRevision=task.setup.revision;
    const setup=task.setup,definition=task.phase==="installed"?data.plugins.find(p=>p.id===task.plugin)||task.nativeDraft:task.nativeDraft;
    if(setup.definitionOnly){
      const draft=task.nativeDraft||definition,applied=setup.state==="updated";
      const plugin=setup.plugin||draft?.id,version=setup.version||draft?.version;
      const root=el("article","pl-task-card");
      root.append(label("span","pl-status",applied?"插件已更新":"待确认"),el("h2","pl-task-card-title",setup.name||draft?.name),
        el("p","pl-muted",plugin+" · "+version),label("p","pl-field-help","更新插件定义，已有设备沿用各自的配置。"));
      if(draft?.version===version&&draft?.points?.length){
        const points=el("details","pl-task-points");
        points.append(label("summary","","查看点位"));
        for(const point of draft.points)points.append(el("div","",point.name||point.key));
        root.append(points);
      }
      const status=el("p","pl-error");
      const apply=button(applied?"查看插件":"添加到对话",()=>{
        if(applied){page.hidden=toolbar.hidden=false;elms.main.classList.add("plugins-open");showPackage(plugin);return;}
        const pkg=data.plugins.find(p=>p.installed&&p.id===plugin);
        if(!pkg){uiText(status,"插件未安装");return;}
        const error=addReference(packageRef(pkg));
        if(error)status.textContent=error;
      },true);
      record.update=()=>{};
      root.append(apply,status);record.host.replaceChildren(root);return;
    }
    if(!definition)return;
    const service=isService(task.protocol||definition.protocol),root=el("article","pl-task-card"),head=el("div","pl-task-card-head"),state=el("span","pl-status");
    uiAttr(root,"aria-label","设备配置确认");
    head.append(label("span","pl-muted",service?"服务配置":"设备配置"),state);root.append(head,el("h2","pl-task-card-title",setup.name||definition.name));
    const summary=el("dl","pl-info"),config=setup.config||{},channel=config.channels?.device;
    const entries=[["协议",data.protocols.find(p=>p.id===task.protocol)?.name||task.protocol||definition.protocol]];
    if(task.createOnly&&task.phase==="installed")entries.unshift(["插件",()=>tr("已安装")+" · "+definition.version]);
    if(channel?.transport==="serial")entries.push(["串口",channel.path||tr("尚未填写")],["通信参数",channel.baud?[channel.baud,channel.dataBits,{none:"N",even:"E",odd:"O"}[channel.parity]||channel.parity,channel.stopBits].join(" "):tr("尚未填写")]);
    if(channel?.host)entries.push(["设备地址",channel.host+":"+channel.port]);
    if(config.endpointUrl)entries.push(["端点地址",config.endpointUrl]);
    if(config.listenAddress)entries.push(["监听地址",config.listenAddress+(config.port?":"+config.port:"")]);
    if(service&&config.path)entries.push(["串口",config.path],["通信参数",[config.baud,8,{none:"N",even:"E",odd:"O"}[config.parity]||config.parity,config.stopBits].join(" ")]);
    if(service&&config.allowedClients?.length)entries.push(["允许访问的客户端",config.allowedClients.join(", ")]);
    if(service&&config.securityMode)entries.push(["安全模式",config.securityMode]);
    if(service&&config.transportSecurity)entries.push(["通信模式",tr(config.transportSecurity==="none"?"TCP（明文）":"TLS（加密）")]);
    if(isDlt645(definition.protocol))entries.push(["电表地址",config.meterAddress||tr("尚未填写")]);
    if(config.unitId!==undefined)entries.push(["站号 / Unit ID",String(config.unitId)]);
    if(config.pollInterval!==undefined)entries.push(["采集周期（秒）",String(config.pollInterval)]);
    if(task.protocol==="http-client"&&config.baseUrl)entries.push(["平台地址",config.baseUrl]);
    const points=task.protocol==="http-client"?config.mappings||[]:definition.points||config.mappings||[];
    if(points.length)entries.push([service?"服务点数":"采集点数",String(points.length)]);
    if(service&&definition.protocol==="opcua-server"&&points.some(p=>p.writable)){
      if(config.securityMode==="None"||!config.securityMode&&Object.hasOwn(config,"allowWrite"))entries.push(["客户端写入权限",tr(config.allowWrite?"已开放":"未开放")]);
      else if(config.trustedPeers?.length)entries.push(["允许写入的客户端",String(config.trustedPeers.filter(p=>p.allowWrite).length)+" / "+config.trustedPeers.length]);
    }
    if(service&&config.accounts?.length)entries.push(["接入账号数",String(config.accounts.length)]);
    for(const [title,value] of entries){summary.append(label("dt","",title),el("dd","",value));}root.append(summary);
    const helper=label("p","pl-field-help","已带入提交的信息；其余默认值请核对后确认。");root.append(helper);
    if(service&&config.mappings?.some(p=>p.writable))root.append(label("p","pl-field-help","本地写入只更新网关内存，重启恢复初始值；采集来源写入会发送设备命令，等待设备应答后返回结果。"));
    if(points.length) {
      const detail=el("details","pl-task-points"),table=el("table","pl-channel-table"),body=el("tbody");detail.append(label("summary","",service?"查看服务点位与来源":"查看点位"));
      for(const point of points.slice(0,128)){
        const row=el("tr"),address=definition.protocol==="local-io"?tr(point.writable?"可写":"只读"):service?(definition.protocol==="opcua-server"?"ns=2;s="+point.key:(tr({holding:"保持寄存器",input:"输入寄存器",coil:"线圈",discrete:"离散输入"}[point.area]||point.area)+" / "+point.address)):point.di||point.nodeId||point.device||point.path||String(point.address??"");
        row.append(el("td","",point.name||point.key),el("td","",address),el("td","",isDlt645(definition.protocol)?point.unit||"—":point.type||""));if(service)row.append(label("td","",()=>sourcePointLabel(point)),label("td","",point.writable?"可写":"只读"));body.append(row);
      }
      table.append(body);const viewport=el("div","pl-task-point-table");viewport.append(table);detail.append(viewport);root.append(detail);
    }
    if(service&&config.accounts?.length){const detail=el("details","pl-task-points");detail.append(label("summary","","查看账号与主题权限"));for(const account of config.accounts)detail.append(label("p","pl-field-help",()=>account.username+" · "+account.clientPrefix+" · "+tr("发布：")+(account.allTopics?tr("全部主题"):account.publishPrefix||tr("禁止"))+" · "+tr("订阅：")+(account.allTopics?tr("全部主题"):account.subscribePrefix||tr("禁止"))));root.append(detail);}
    const form=el("form"),connection=el("details","pl-task-connection"),fields=el("div","pl-native-grid"),credentials=el("div","pl-task-credentials"),passwords=[];
    connection.append(label("summary","",service?"高级编辑":"修改配置"),fields);form.append(credentials,connection);let name=null,manual=!service;
    if(service&&setup.credentialsOnly)for(const [index,account] of (config.accounts||[]).entries())if(!account.passwordSet){
      const pass=field(credentials,()=>tr("设置账号密码：")+account.username,input("password"));pass.required=true;pass.minLength=8;pass.maxLength=256;pass.autocomplete="new-password";passwords.push([index,pass]);
    }
    const schema=definition.configSchema||data.protocols.find(p=>p.id===task.protocol)?.configSchema||{};
    let read=()=>{const values=JSON.parse(JSON.stringify(config));for(const [index,pass] of passwords)if(pass.value)values.accounts[index].password=pass.value;return values;};
    function editFields(values){name=field(fields,service?"服务名称":"设备名称",input("text",setup.name||definition.name||""));name.required=true;name.maxLength=160;return schemaFields(fields,schema,values,[],{instanceId:setup.instanceId,confirmation:true,definition});}
    if(task.protocol==="http-client")connection.open=true;
    if(!service)read=editFields(config);
    const error=el("p","pl-task-error"),stale=label("p","pl-field-help","配置已有更新，请重新载入后核对。"),reload=button("重新载入配置",()=>{record.editing=false;record.signature="";record.error="";renderTaskCard(record,record.task);});
    error.setAttribute("role","status");stale.hidden=reload.hidden=true;form.append(error,stale,reload);
    const actions=el("div","pl-actions pl-task-actions");
    const primary=button("确认并开始采集",()=>submit(true),true),save=button("保存，稍后启动",()=>submit(false));actions.append(primary,save);if(service)actions.append(button("通过对话调整",()=>runTask(()=>continueTask(record.task))));form.append(actions);root.append(form);
    const more=[];
    const installed=data.plugins.find(p=>p.installed&&p.id===(task.nativeDraft?.id||task.plugin));
    if(installed&&addReference)more.push(["添加到对话",()=>attachPackage(installed),"plugins"]);
    if(!installed&&!task.createOnly&&task.nativeDraft&&task.phase!=="installed")more.push(["仅保存为模板",()=>runTask(async()=>{await request({action:"native.save",definition:task.nativeDraft,taskId:task.id});}),"file"]);
    if(task.plugin)more.push(["查看插件",async()=>{await ensureStyles();page.hidden=toolbar.hidden=false;elms.main.classList.add("plugins-open");showPackage(task.plugin);},"plugins"]);
    if(!installed&&!task.createOnly&&task.nativeDraft&&!service&&task.protocol!=="local-io")more.push(["高级编辑点位",()=>{const target=section("配置插件",{kind:"form"},definition);target.append(buildNativeForm(task.protocol,task.nativeDraft,task.id,read(),()=>continueTask(task)));page.hidden=toolbar.hidden=false;elms.main.classList.add("plugins-open");},"edit"]);
    if(more.length)root.append(menu("更多操作","more",more));
    const sample=el("details","pl-data"),table=el("table","pl-channel-table"),raw=el("details","pl-raw"),output=el("pre","pl-output");
    raw.append(label("summary","","原始数据"),output);sample.append(label("summary","","查看最新数据"),table,raw);root.append(sample);
    const sampleNode={disclosure:sample,table,raw,output,plugin:task.plugin};sample.hidden=!setup.instanceId;
    sample.ontoggle=()=>{if(sample.open)writeOutput(sampleNode);};raw.ontoggle=()=>{if(raw.open)writeOutput(sampleNode);};
    form.oninput=()=>{record.editing=true;record.update(task);};form.onchange=form.oninput;
    form.onsubmit=event=>{event.preventDefault();void submit(true);};
    connection.ontoggle=()=>{
      if(service&&connection.open&&!manual){
        const values=read();manual=true;credentials.hidden=true;for(const [,pass] of passwords)pass.disabled=true;read=editFields(values);
        if(definition.protocol==="mqtt-broker")for(const [index,pass] of [...fields.querySelectorAll('input[type="password"]')].entries())if(values.accounts?.[index]?.password)pass.value=values.accounts[index].password;
      }
      record.update(record.task);
    };
    async function runTask(work) {
      if(record.busy)return;
      record.busy=true;record.error="";record.update(record.task);
      const controls=[...root.querySelectorAll("button,input,select,textarea")].map(control=>[control,control.disabled]);for(const [control] of controls)control.disabled=true;
      let success=false;
      try {
        const result=await work();
        if(result?.id===task.id&&result.setup&&conversationTasks.has(task.id))conversationTasks.set(task.id,result);
        else await refreshSetup(task.id);
        success=true;record.editing=false;await refresh(true);
      }
      catch(failure){record.error=failure.message;record.editing=true;try{await refresh(true);}catch(_){}}
      finally {
        record.busy=false;for(const [control,disabled] of controls)control.disabled=disabled;
        if(taskCards.get(record.host)!==record)return;
        if(success){record.signature="";renderTaskCard(record,currentSetup(record.taskId)||record.task);}
        else record.update(record.task);
      }
    }
    async function submit(start) {
      if(record.busy||(task.threadId&&store.turn?.threadId===task.threadId))return;
      if(start&&record.task.setup.enabled&&!record.editing){await runTask(()=>request({action:"instance.stop",id:record.task.setup.instanceId}));return;}
      if(setup.chooseInstance){await ensureStyles();page.hidden=toolbar.hidden=false;elms.main.classList.add("plugins-open");showPackage(task.plugin);return;}
      if(!setup.ready&&!connection.open&&!setup.credentialsOnly){
        if(service&&!manual){await runTask(()=>continueTask(record.task,tr("请继续补齐这个服务的配置，只询问缺失信息，更新确认卡供我核对，暂不启动。")));return;}
        connection.open=true;record.update(record.task);fields.querySelector("input:invalid,select:invalid,textarea:invalid")?.focus();return;
      }
      if(!form.reportValidity()){connection.open=true;record.update(record.task);return;}
      let values;try{values=read();}catch(failure){record.error=failure.message;record.update(record.task);return;}
      await runTask(()=>request({action:"task.activate",id:task.id,revision:record.baseRevision,name:name?name.value.trim():setup.name||definition.name,config:values,start}));
    }
    record.update=latest=>{
      uiText(state,()=>taskCardState(latest));state.classList.toggle("pl-error",!!latest.setup.error);
      const blocked=record.busy||!!task.threadId&&store.turn?.threadId===task.threadId;
      primary.disabled=save.disabled=blocked;save.hidden=latest.setup.enabled||latest.setup.chooseInstance||(service&&!setup.ready&&!setup.credentialsOnly&&!manual);
      const title=latest.setup.chooseInstance?"查看设备":latest.setup.enabled?(record.editing?"应用并重新启动":service?"停止服务":"停止采集"):latest.setup.error?"重试启动":!setup.ready&&!connection.open&&!setup.credentialsOnly?(service&&!manual?"继续对话补齐":"补充配置"):service?"确认并启动服务":setup.instanceId?"启动采集":task.phase==="installed"?"继续配置并启动":"确认并开始采集";
      uiText(primary.querySelector("span"),()=>tr(record.busy?"正在保存配置…":title));
      error.textContent=tr(record.error||latest.setup.error||(!setup.ready&&!connection.open?setup.reason:"")||"");error.hidden=!error.textContent;error.classList.toggle("pl-error",!!record.error||!!latest.setup.error);
      stale.hidden=reload.hidden=!(record.editing&&record.baseRevision!==latest.setup.revision);
      const runtime=data.runtime.find(r=>r.id===latest.setup.instanceId);sampleNode.latest=runtime;sample.hidden=!latest.setup.instanceId;
      if(sample.open)writeOutput(sampleNode);
    };
    record.host.replaceChildren(root);record.update(task);
  }
  function buildNativeReview(task) {
    if(task.protocol==="http-client")return buildHttpForm(task.nativeDraft,task.id,task.nativeConfig||{},()=>continueTask(task));
    if(task.protocol==="local-io")return localIoPoints(task.nativeDraft);
    if(isService(task.protocol)){
      const root=el("div","pl-native-review");root.append(el("h2","pl-section-title",task.nativeDraft.name),label("p","pl-field-help","服务配置由对话生成，请在确认卡中核对后启动。"),button("通过对话调整",()=>continueTask(task)));
      return root;
    }
    if(task.protocol==="opcua-client")return buildUaReview(task);
    const draft=task.nativeDraft, root=el("div","pl-native-review"), actions=el("div","pl-actions"), trial=el("div");
    const meter=isDlt645(task.protocol),mqtt=task.protocol==="mqtt-client",mc=task.protocol==="melsec-mc",s7=task.protocol==="siemens-s7",plc=mc||s7;
    root.append(el("h2","pl-section-title",draft.name),el("p","pl-muted",draft.description || ""));
    const summary=el("dl","pl-info");
    summary.append(label("dt","","协议"),label("dd","",meter?"DL/T 645-2007":mqtt?"MQTT Client":s7?"Siemens S7（经典 TCP）":mc?"MELSEC MC（3E TCP）":task.protocol==="modbus-rtu"?"Modbus RTU（串口）":task.protocol==="modbus-dialin"?"Modbus RTU over TCP":"Modbus TCP（网络）"),label("dt","",mqtt?"主题数量":"采集点数"),el("dd","",String(mqtt?(draft.subscriptions?.length||0)+(draft.publications?.length||0):draft.points.length)));
    root.append(summary,label("h2","pl-section-title",mqtt?"生成的主题":"生成的点位"));
    const table=el("table","pl-channel-table"), head=el("thead"), headers=el("tr"), body=el("tbody");
    for(const title of mqtt?["方向","名称","主题","QoS","保留消息"]:meter?["点位名称","数据标识 DI","数据格式","换算","单位"]:["点位名称",s7?"绝对地址":mc?"软元件地址":"协议地址","数据类型","字节序","换算","单位"]){const th=label("th","",title);th.scope="col";headers.append(th);}
    head.append(headers);
    if(mqtt){
      for(const [kind,items] of [["订阅",draft.subscriptions||[]],["发布",draft.publications||[]]])for(const p of items){const row=el("tr");for(const value of [tr(kind),p.name,p.topic,String(p.qos),kind==="发布"?tr(p.retain?"是":"否"):"—"])row.append(el("td","",value));body.append(row);}
    }
    for(const p of mqtt?[]:draft.points){
      const row=el("tr");
      const conversion=p.type==="bool"?(p.bit===undefined?"—":"bit "+p.bit):"× "+(p.scale??1)+" + "+(p.offset??0);
      const format=meter&&p.bytes?(p.signed?"±":"")+"BCD "+p.bytes+" B · "+tr("小数位数")+" "+p.decimals:tr("按 DI 自动识别");
      for(const value of meter?[p.name,p.di,format,conversion,p.unit||"—"]:[p.name,plc?p.device:String(p.address)+" (FC"+String(p.function).padStart(2,"0")+")",p.type,p.byteOrder||"—",conversion,p.unit||tr("未提供")])row.append(el("td","",value));
      body.append(row);
    }
    table.append(head,body);const scroll=el("div","pl-review-table");scroll.append(table);root.append(scroll);
    root.append(label("p","pl-field-help",meter?"请按电表点表核对 DI、换算和单位。":mqtt?"请核对主题与方向。证书和凭据在设备配置中填写；生成配置尚未代表连接成功。":"请核对设备文档中的地址、字节序和单位。生成配置尚未代表实机验证通过。"));
    const config=task.nativeConfig;
    if(config){
      root.append(label("h2","pl-section-title","连接设置"));
      const details=el("dl","pl-info"), ch=config.channels?.device || {};
      const connection=ch.transport==="serial"?(data.serialPortOptions.find(p=>p.path===ch.path)?.name||ch.path)+" · "+ch.baud+" / "+ch.dataBits+({none:"N",even:"E",odd:"O"}[ch.parity]||ch.parity)+ch.stopBits:ch.host+":"+ch.port;
      const values=mqtt?[["MQTT 服务器",connection],["通信模式",tr(config.transportSecurity==="none"?"TCP（明文）":"TLS（加密）")],...(config.transportSecurity==="none"?[]:[["TLS 服务身份",config.serverName||ch.host],["CA 证书",config.caCertificate?tr("已导入"):tr("未导入")]]),["心跳间隔（秒）",config.keepAlive]]:[["设备连接",connection],...(meter?[["电表地址",config.meterAddress||tr("尚未填写")]]:plc?[]:[["站号 / Unit ID",config.unitId]]),...(s7?[["机架号",config.rack],["插槽号",config.slot]]:[]),["采集周期（秒）",config.pollInterval],["响应超时（毫秒）",config.timeoutMs]];
      for(const [title,value] of values)details.append(label("dt","",title),el("dd","",String(value)));
      root.append(details);
    }else root.append(label("p","pl-muted","连接信息尚未补齐，可继续对话后试读，也可先保存插件。"));
    actions.append(button("通过对话调整",e=>run(e.currentTarget,()=>continueTask(task))));
    if(!config)actions.append(button("补齐连接信息",e=>run(e.currentTarget,()=>continueTask(task,tr("请通过对话补齐这个插件的设备连接信息，只询问缺失项，然后更新点位草稿和连接设置。")))));
    else if(!mqtt)actions.append(button("试读一次",e=>run(e.currentTarget,()=>nativeTrial(draft,config,trial))));
    let saving=false;
    const createId=mqtt?null:instanceCreateId();
    async function save(start){
      if(saving)return;saving=true;
      for(const c of actions.querySelectorAll("button"))c.disabled=true;
      try{
        const pkg=await request({action:"native.save",definition:draft,taskId:task.id});
        if(start&&!mqtt)await request({action:"instance.save",createId,plugin:pkg.id,name:draft.name,config,enabled:true});
        await refresh(true);showPackage(pkg.id);note(start?"插件已保存并启动，请查看采集结果":"配置插件已保存，尚未代表实机验证通过");
        if(start&&mqtt){editInstance(data.plugins.find(p=>p.id===pkg.id)||draft,{name:draft.name,config:config||{}});note("主题配置已保存，请确认服务器、证书和凭据后运行。");}
      }finally{saving=false;for(const c of actions.querySelectorAll("button"))c.disabled=false;}
    }
    actions.append(button("保存插件",e=>run(e.currentTarget,()=>save(false)),true));
    if(mqtt||config)actions.append(button(mqtt?"保存并配置设备":"保存并运行",e=>run(e.currentTarget,()=>save(true))));
    root.append(actions,trial);
    const advanced=el("details","pl-review-advanced");advanced.append(label("summary","","高级编辑"));
    let editing=false;
    advanced.ontoggle=()=>{
      if(advanced.open)view={kind:"form"};else if(!editing)view={kind:"task",id:task.id};
      if(advanced.open&&advanced.childElementCount===1){
        invalidateTrial(trial);
        advanced.append(buildNativeForm(task.protocol,draft,task.id,config,()=>continueTask(task)));
      }
    };
    // Advanced edits have their own validated save actions; preview actions refer to the original draft.
    advanced.addEventListener("input",()=>{editing=true;actions.hidden=true;invalidateTrial(trial);});
    advanced.addEventListener("change",()=>{editing=true;actions.hidden=true;invalidateTrial(trial);});
    root.append(advanced);return root;
  }
  const uaTypes=["bool","int8","uint8","int16","uint16","int32","uint32","int64","uint64","float32","float64"];
  function uaKey(){return "ua_"+Array.from(crypto.getRandomValues(new Uint8Array(4)),n=>n.toString(16).padStart(2,"0")).join("");}
  function buildUaReview(task){
    const draft=task.nativeDraft,root=el("div","pl-native-review");root.append(el("h2","pl-section-title",draft.name),label("p","pl-muted","先核对生成的 NodeId、类型和换算，再在设备配置中选择安全模式和凭据。"));
    const table=el("table","pl-channel-table"),head=el("thead"),heading=el("tr"),body=el("tbody");
    for(const t of ["点位名称","NodeId","数据类型","换算","访问权限"]){const th=label("th","",t);th.scope="col";heading.append(th);}head.append(heading);
    for(const p of draft.points||[]){const row=el("tr");for(const v of [p.name,p.nodeId,p.type,"× "+(p.scale??1)+" + "+(p.offset??0),tr(p.writable?"可写":"只读")])row.append(el("td","",v));body.append(row);}table.append(head,body);root.append(table);
    root.append(button("通过对话调整",()=>continueTask(task)),button("保存并配置设备",e=>run(e.currentTarget,async()=>{const saved=await request({action:"native.save",definition:draft,taskId:task.id});await refresh(true);editInstance(data.plugins.find(p=>p.id===saved.id)||draft,{name:draft.name,config:task.nativeConfig||{}});}),true));
    const advanced=el("details");advanced.append(label("summary","","高级编辑"));advanced.ontoggle=()=>{if(advanced.open&&advanced.childElementCount===1)advanced.append(buildUaForm(draft,task.id,()=>continueTask(task)));};root.append(advanced);return root;
  }
  function buildUaForm(draft={},taskId="",continueConversation){
    const root=el("div","pl-native"),form=el("form"),cards=el("div","pl-points"),rows=[],meta=el("details"),grid=el("div","pl-native-grid");
    root.append(label("h2","pl-section-title","OPC UA 采集点位"),label("p","pl-muted","NodeId 支持数值和字符串标识。数组按下标读取；默认只读，写入须明确开放。"));
    if(continueConversation)root.append(button("通过对话调整",continueConversation));
    meta.append(label("summary","","插件信息"),grid);const name=field(grid,"插件名称",input("text",draft.name||"OPC UA Client"));name.required=true;name.maxLength=100;
    const id=draft.id||"ua-client-"+uaKey(),version=draft.version||"1.0.0";form.append(meta,cards);
    function add(p={}){
      if(rows.length>=32){note("最多配置 32 个点位",true);return;}
      const card=el("fieldset","pl-point"),g=el("div","pl-native-grid");card.append(label("legend","","采集点位"),g);
      const title=field(g,"点位名称",input("text",p.name||"")),key=field(g,"点位标识",input("text",p.key||uaKey())),node=field(g,"节点 NodeId",input("text",p.nodeId||"")),type=field(g,"数据类型",select(uaTypes.map(v=>[v,v]),p.type||"float64"));
      title.required=key.required=node.required=true;title.maxLength=96;key.pattern="[a-zA-Z0-9_]{1,48}";node.maxLength=223;node.placeholder="ns=2;s=Temperature";
      const extra=el("details"),eg=el("div","pl-native-grid");extra.append(label("summary","","换算与访问权限"),eg);
      const scale=field(eg,"倍率",input("number",p.scale??1)),offset=field(eg,"偏移",input("number",p.offset??0)),unit=field(eg,"单位",input("text",p.unit||"")),index=field(eg,"数组下标（-1 表示标量）",input("number",p.arrayIndex??-1)),write=field(eg,"允许写入节点",input("checkbox"));
      scale.step=offset.step="any";scale.required=offset.required=true;index.min=-1;index.max=4095;index.step=1;index.required=true;write.checked=!!p.writable;
      const sync=()=>{write.disabled=Number(index.value)>=0;if(write.disabled)write.checked=false;};index.oninput=sync;sync();
      const row={read:()=>({key:key.value.trim(),name:title.value.trim(),nodeId:node.value.trim(),type:type.value,scale:Number(scale.value),offset:Number(offset.value),unit:unit.value,arrayIndex:Number(index.value),writable:write.checked})};rows.push(row);
      card.append(extra,button("移除点位",()=>{rows.splice(rows.indexOf(row),1);card.remove();}));cards.append(card);
    }
    for(const p of draft.points?.length?draft.points:[{}])add(p);form.append(button("添加点位",()=>add()));
    formAction(form,"保存插件",async()=>{const definition={id,name:name.value.trim(),version,description:draft.description||"",protocol:"opcua-client",points:rows.map(r=>r.read())};await request({action:"native.validate",definition});const pkg=await request({action:"native.save",definition,taskId});await refresh(true);showPackage(pkg.id);});root.append(form);return root;
  }
  function uaTrustFields(parent,initial){
    const box=el("fieldset"),cards=el("div","pl-points"),rows=[];box.append(label("legend","","受信任客户端"),label("p","pl-field-help","每张证书对应一个受信任应用。默认只读；同时开放应用和节点的写权限后，才允许客户端写入。"),cards);parent.append(box);
    function add(value={}){
      if(rows.length>=8){note("最多导入 8 张客户端证书",true);return;}
      const card=el("fieldset","pl-point");card.append(label("legend","","客户端应用证书"));
      const read=schemaFields(card,{required:["certificate"],properties:{certificate:{type:"string",title:"客户端应用证书",format:"certificate-pem",maxLength:6144}}},value);
      const write=field(card,"允许此应用写入",input("checkbox"));write.checked=!!value.allowWrite;const row={read:()=>({...read(),allowWrite:write.checked})};rows.push(row);
      card.append(button("移除证书",()=>{rows.splice(rows.indexOf(row),1);card.remove();}));cards.append(card);
    }
    for(const v of initial)add(v);box.append(button("添加客户端证书",()=>add()));return ()=>rows.map(r=>r.read());
  }
  function uaMappingsFields(parent,initial,instanceId){
    const box=el("fieldset"),cards=el("div","pl-points"),rows=[];box.append(label("legend","","业务节点"),label("p","pl-field-help","节点地址自动生成为 ns=2;s=点位标识。采集来源默认只读，开放写入需要来源点位同时允许设备写入。"),cards);parent.append(box);
    function add(p={}){
      if(rows.length>=32){note("最多配置 32 个点位",true);return;}
      const card=el("fieldset","pl-point"),g=el("div","pl-native-grid");card.append(label("legend","","业务节点"),g);
      const name=field(g,"点位名称",input("text",p.name||"")),key=field(g,"点位标识",input("text",p.key||uaKey())),type=field(g,"数据类型",select(uaTypes.map(v=>[v,v]),p.type||"float64")),unit=field(g,"单位",input("text",p.unit||"")),source=field(g,"数据来源",select([["local","网关本地点位"],["instance","已有采集点"]],p.source||"local"));name.required=key.required=true;key.pattern="[a-zA-Z0-9_]{1,48}";name.maxLength=96;
      const local=el("div"),external=el("div");let initialValue;const initialHost=el("div");local.append(initialHost);const write=field(g,"允许写入节点",input("checkbox"));write.checked=!!p.writable;
      const writeHelp=label("p","pl-field-help","本地写入只更新网关内存，重启恢复初始值；采集来源写入会发送设备命令，等待设备应答后返回结果。");card.append(writeHelp);
      const {instance,point:sourceKey}=sourceFields(external,p,instanceId),age=field(external,"有效期（毫秒）",input("number",p.maxAgeMs??10000));age.min=100;age.max=3600000;age.step=1;
      const drawInitial=()=>{initialHost.replaceChildren();initialValue=field(initialHost,"初始值",input(type.value==="bool"?"checkbox":"number",type.value==="bool"?"":p.initial??0));if(type.value==="bool")initialValue.checked=!!p.initial;else initialValue.step=["float32","float64"].includes(type.value)?"any":"1";};type.onchange=drawInitial;drawInitial();
      const sync=()=>{const ext=source.value==="instance";local.hidden=ext;external.hidden=!ext;instance.required=sourceKey.required=age.required=ext;instance.disabled=sourceKey.disabled=age.disabled=!ext;write.disabled=ext&&!sourceWritable(instance.value,sourceKey.value);if(write.disabled)write.checked=false;initialValue.required=!ext&&initialValue.type!=="checkbox";};source.onchange=sync;instance.addEventListener("change",sync);sourceKey.addEventListener("change",sync);type.onchange=()=>{drawInitial();sync();};sync();card.append(local,external);
      const row={read:()=>({key:key.value.trim(),name:name.value.trim(),type:type.value,unit:unit.value,source:source.value,writable:!write.disabled&&write.checked,...(source.value==="instance"?{sourceInstance:instance.value,sourceKey:sourceKey.value.trim(),maxAgeMs:Number(age.value)}:{initial:initialValue.type==="checkbox"?Number(initialValue.checked):Number(initialValue.value)})})};rows.push(row);card.append(button("移除点位",()=>{rows.splice(rows.indexOf(row),1);card.remove();}));cards.append(card);
    }
    for(const p of initial)add(p);box.append(button("添加节点",()=>add()));return ()=>rows.map(r=>r.read());
  }
  function showUaWrite(pkg,instance){
    const root=section("写入 OPC UA 节点",{kind:"form"},pkg),form=el("form"),points=(pkg.points||[]).filter(p=>p.writable);
    root.append(label("h1","","写入 OPC UA 节点"),label("p","pl-field-help","只向明确开放的节点发送工程量。服务器确认后仍会重新读取，不把请求值当作读回；断线不会自动重发。"));
    if(!points.length){root.append(label("p","pl-muted","没有开放写入的点位"));return;}
    const key=field(form,"选择点位",select(points.map(p=>[p.key,p.name+" · "+p.nodeId]),points[0].key)),host=el("div");let value;
    const redraw=()=>{const p=points.find(p=>p.key===key.value);host.replaceChildren();value=field(host,"新数值",input(p.type==="bool"?"checkbox":"number"));value.required=p.type!=="bool";value.step="any";};key.onchange=redraw;redraw();form.append(host);const result=el("p","pl-feedback");result.setAttribute("role","status");
    formAction(form,"发送写请求",async()=>{await request({action:"call",id:instance.id,tool:"opcua_write",arguments:{values:[{key:key.value,value:value.type==="checkbox"?Number(value.checked):Number(value.value)}]}});uiText(result,()=>tr("写请求已排队，请在设备状态核对结果；超时不会自动重发。"));});form.append(result);root.append(form);
  }
  function showUaBrowse(pkg,instance){
    const root=section("浏览 OPC UA 节点",{kind:"form"},pkg),form=el("form"),results=el("div"),feedback=el("p","pl-feedback");root.append(label("h1","","浏览 OPC UA 节点"),label("p","pl-muted","浏览已认证服务器的节点，再选择需要采集的数值类型。新增点位默认只读。"));
    const start=field(form,"起始 NodeId",input("text","i=85"));start.required=true;start.maxLength=223;feedback.setAttribute("role","status");
    async function browse(next=false){
      const accepted=await request({action:"call",id:instance.id,tool:"opcua_browse",arguments:{nodeId:start.value.trim(),next}});uiText(feedback,()=>tr("正在浏览节点…"));
      for(let i=0;i<40&&root.isConnected;i++){await new Promise(resolve=>setTimeout(resolve,250));const status=await request({action:"call",id:instance.id,tool:"read_status",arguments:{}}),b=status.browse;if(!b||b.requestId!==accepted.requestId||b.pending)continue;
        if(b.statusCode)throw new Error(tr("节点浏览失败")+" · 0x"+Number(b.statusCode).toString(16));results.replaceChildren();
        for(const node of b.nodes||[]){const row=el("div","pl-point");row.append(el("strong","",node.displayName||node.browseName),el("code","",node.nodeId));
          if(node.nodeClass===1)row.append(button("浏览子节点",e=>run(e.currentTarget,async()=>{start.value=node.nodeId;await browse();})));
          if(node.nodeClass===2){const type=select([["","请选择数据类型"],...uaTypes.map(v=>[v,v])],"");field(row,"数据类型",type);const add=button("添加到对话",()=>{
            if((pkg.points||[]).length>=32){note("最多配置 32 个点位",true);return;}
            attachPackage(pkg,fill("请为这个插件添加 OPC UA 采集点 {name}，节点 {node}，数据类型 {type}。",{name:node.displayName||node.browseName,node:node.nodeId,type:type.value}));
          });add.disabled=true;type.onchange=()=>add.disabled=!type.value;row.append(add);}results.append(row);
        }
        if(b.hasMore)results.append(button("下一页",e=>run(e.currentTarget,()=>browse(true))));uiText(feedback,()=>tr("节点已读取"));return;
      }
      if(root.isConnected)throw new Error(tr("节点浏览超时，请检查连接后重试"));
    }
    formAction(form,"浏览节点",()=>browse());root.append(form,feedback,results);
  }
  async function nativeTrial(definition, config, target, instanceId="") {
    const mqtt=definition.protocol==="mqtt-client",broker=definition.protocol==="mqtt-broker",uaServer=definition.protocol==="opcua-server",server=isModbusService(definition.protocol);
    const plain=(mqtt||broker)?config.transportSecurity==="none":uaServer&&config.securityMode==="None";
    target.replaceChildren(label("p", "pl-muted", uaServer?plain?"正在校验访问范围与节点配置…":"正在校验证书、访问权限与节点配置…":server?definition.protocol==="modbus-rtu-slave"?"正在校验串口与映射配置…":"正在校验监听与映射配置…":broker?plain?"正在校验账号与通信配置…":"正在校验证书与配置…":mqtt?plain?"正在验证 TCP、MQTT 与订阅，最长 15 秒…":"正在验证 TLS、MQTT 与订阅，最长 15 秒…":"正在试读，最长 15 秒…"));
    const revision=target.dataset.revision || "0";
    let created;
    try {created=await request({action:"native.trial", definition, config, instanceId});}
    catch(error){target.replaceChildren(el("p","pl-error",error.message));throw error;}
    let canceled = false;
    const cancel = button("取消试读", () => {canceled = true; request({action:"native.trial.stop", id:created.id}).catch(() => {});});
    target.append(cancel);
    try {
      for (let i=0; i<36 && !canceled && target.isConnected && !page.hidden; i++) {
        await new Promise(resolve => setTimeout(resolve, 500));
        const result = await request({action:"native.trial.get", id:created.id});
        if ((target.dataset.revision || "0") !== revision) {
          target.replaceChildren(label("p","pl-muted","配置已更改，请重新试读"));return;
        }
        if (result.phase !== "running") {
          if (definition.protocol === "local-io" && result.error) {
            target.replaceChildren(label("p", "pl-error", result.error));
          } else {
            target.replaceChildren(label("p", result.phase === "trial_success" ? "" : "pl-error", result.phase === "trial_success" ? uaServer?plain?"访问范围与节点配置校验通过，尚未启动监听。":"证书、访问权限与节点配置校验通过，尚未启动监听。":server?definition.protocol==="modbus-rtu-slave"?"串口与映射配置有效，尚未占用串口；接线和来源数据请在运行后核对。":"监听与映射配置有效，尚未占用端口；来源数据请在运行后核对。":broker?plain?"账号与通信配置校验通过，尚未启动监听。":"证书与配置校验通过，尚未启动监听。":mqtt?plain?"TCP 与 MQTT 验证成功，已确认订阅；消息接收请查看运行状态。":"TLS 与 MQTT 验证成功，已确认订阅；消息接收请查看运行状态。":"实机试读成功，请核对数值和单位" : plain?"验证失败，请检查地址、账号、访问权限和配置。":uaServer?"配置校验失败，请检查端点、证书、信任权限和节点。":server?definition.protocol==="modbus-rtu-slave"?"配置校验失败，请检查串口参数和寄存器映射。":"配置校验失败，请检查监听参数和寄存器映射。":broker?"配置校验失败，请检查证书、私钥和设备账号。":mqtt?"验证失败，请检查服务器、证书、凭据和主题权限。":"试读失败，请检查连接与点位"));
            if (result.error) target.append(el("p", "pl-error", result.error));
          }
          if (result.data) {
            const table=el("table","pl-channel-table"), raw=el("details","pl-raw"), output=el("pre","pl-output");
            raw.append(label("summary","","原始数据"));target.append(table,raw);
            const node={latest:result,table,raw,output,disclosure:target,plugin:definition.id};
            writeOutput(node);raw.ontoggle=()=>writeOutput(node);
          }
          return;
        }
      }
      target.replaceChildren(label("p", "pl-muted", canceled ? "试读已取消" : "试读已结束"));
    } finally {await request({action:"native.trial.stop", id:created.id}).catch(() => {});}
  }
  function invalidateTrial(target) {
    target.dataset.revision=String(Number(target.dataset.revision || 0)+1);
    if(target.childNodes.length)target.replaceChildren(label("p","pl-muted","配置已更改，请重新试读"));
  }
  function meterPointFields(card,grid,point,controls) {
    const di=field(grid,"数据标识 DI",input("text",point.di||""));
    di.required=true;di.pattern="[0-9A-Fa-f]{8}";di.maxLength=8;di.placeholder="00010000";di.spellcheck=false;
    const unit=field(grid,"单位",input("text",point.unit||""));
    const scale=field(grid,"倍率",input("number",point.scale??1)),offset=field(grid,"偏移",input("number",point.offset??0));
    scale.step=offset.step="any";scale.required=offset.required=true;
    const custom=field(grid,"自定义 BCD 格式",input("checkbox")),format=el("div","pl-native-grid");
    const bytes=field(format,"数据字节数",input("number",point.bytes??4));
    const decimals=field(format,"小数位数",input("number",point.decimals??2));
    const signed=field(format,"最高位为符号位",input("checkbox"));
    bytes.min=1;bytes.max=7;decimals.min=0;bytes.required=decimals.required=true;
    signed.checked=point.signed===true;custom.checked=point.bytes!==undefined;
    function update(){
      format.hidden=bytes.disabled=decimals.disabled=signed.disabled=!custom.checked;
      decimals.max=String(2*Number(bytes.value));
    }
    custom.onchange=bytes.oninput=update;update();card.append(format);
    return ()=>{
      const p={name:controls.name.value.trim(),key:controls.key.value,di:di.value.toUpperCase(),type:"float64"};
      if(unit.value.trim())p.unit=unit.value.trim();
      if(Number(scale.value)!==1)p.scale=Number(scale.value);
      if(Number(offset.value)!==0)p.offset=Number(offset.value);
      if(custom.checked)Object.assign(p,{bytes:Number(bytes.value),decimals:Number(decimals.value),signed:signed.checked});
      return p;
    };
  }
  function buildNativeForm(protocol, draft = {}, taskId = "", config = {}, continueConversation) {
    if(protocol==="local-io")return localIoPoints(draft);
    if(isService(protocol))return buildServiceCreate(protocol,draft,taskId);
    if(protocol==="opcua-client")return buildUaForm(draft,taskId,continueConversation);
    if(protocol==="http-client")return buildHttpForm(draft,taskId,config,continueConversation);
    if(protocol==="mqtt-client")return buildMqttForm(draft,taskId,config,continueConversation);
    const root=el("div", "pl-native"), form=el("form"), pointsBox=el("div", "pl-points"), rows=[];
    const meter=isDlt645(protocol),mc=protocol==="melsec-mc",s7=protocol==="siemens-s7",plc=mc||s7;
    const capabilities=(data.protocols || []).find(p=>p.id===protocol);
    root.append(label("h2", "pl-section-title", "高级编辑"), label("p", "pl-muted", "仅在需要时手工调整生成的配置。"));
    if(continueConversation)root.append(button("通过对话调整",continueConversation));
    const meta=el(plc?"details":"div", "pl-native-grid");if(plc)meta.append(label("summary","","插件信息"));
    const name=field(meta,"插件名称",input("text",draft.name || (meter?"DL/T 645-2007":s7?"Siemens S7":mc?"MELSEC MC":"")));name.required=true;name.maxLength=100;
    const id=field(meta,"插件 ID",input("text",draft.id || (meter?"dlt645-":s7?"s7-":mc?"melsec-":"modbus-")+Array.from(crypto.getRandomValues(new Uint8Array(4)),n=>n.toString(16).padStart(2,"0")).join("")));id.required=true;id.pattern="[a-z0-9][a-z0-9-]{0,63}";
    const version=field(meta,"版本",input("text",draft.version || "1.0.0"));version.required=true;version.maxLength=32;
    form.append(meta,label("h2","","点位表"),label("p","pl-field-help",meter?"DI 按电表点表填写 8 位十六进制数。常用数据项自动换算，其他单值可自定义 BCD 格式。":s7?"填写绝对地址，例如 DB1.DBW0、DB1.DBX2.3、MW10、I0.0。地址使用十进制，类型宽度须匹配；I 区只读。":mc?"输入完整软元件地址，例如 D100、M10、X1A。X/Y/B/W/SB/SW/ZR 使用十六进制，其他支持区域使用十进制。":"地址填写从 0 开始的协议地址，例如 40001 对应 0。请按设备文档确认。"),pointsBox);
    function addPoint(point={}) {
      if(rows.length>=32){note("最多配置 32 个点位",true);return;}
      const card=el("fieldset","pl-point"), grid=el("div","pl-native-grid");card.append(label("legend","","采集点位"),grid);
      const controls={};
      function prop(key,title,control,required=true){controls[key]=field(grid,title,control);control.required=required;return control;}
      prop("name","点位名称",input("text",point.name||""));
      const key=prop("key","点位标识",input("text",point.key||(plc||meter?(meter?"di_":s7?"s7_":"mc_")+Array.from(crypto.getRandomValues(new Uint8Array(4)),n=>n.toString(16).padStart(2,"0")).join(""):"")));key.pattern="[a-zA-Z0-9_]{1,48}";
      function appendPoint(read){
        const row={card,read};
        card.append(button("移除点位",()=>{rows.splice(rows.indexOf(row),1);card.remove();form.dispatchEvent(new Event("input",{bubbles:true}));}));
        rows.push(row);pointsBox.append(card);
      }
      if(meter){appendPoint(meterPointFields(card,grid,point,controls));return;}
      if(plc){const device=prop("device",s7?"绝对地址":"软元件地址",input("text",(point.device||"").toUpperCase()));device.maxLength=s7?31:16;device.placeholder=s7?"DB1.DBW0":"D100";device.pattern=s7?"(?:DB[0-9]+\\.DB(?:X[0-9]+\\.[0-7]|[BWD][0-9]+)|[IQM](?:[0-9]+\\.[0-7]|[BWD][0-9]+))":"(?:(?:SM|SD|D|R|M|L|F)[0-9]+|(?:SB|SW|ZR|X|Y|W|B)[0-9A-F]+)";}
      else {
      prop("function","功能码",select([["1","01 读取线圈"],["2","02 读取离散输入"],["3","03 读取保持寄存器"],["4","04 读取输入寄存器"]],String(point.function??3)));
      const address=prop("address","协议地址",input("number",point.address??""));address.min=0;address.max=65535;address.step=1;
      }
      prop("type","数据类型",select((s7?["bool","int8","uint8","int16","uint16","int32","uint32","float32"]:["bool","int16","uint16","int32","uint32","float32"]).map(v=>[v,v]),point.type||(plc?"uint16":"float32")));
      const order=prop("byteOrder","字节序",select(["ABCD","BADC","CDAB","DCBA","AB","BA"].map(v=>[v,v]),point.byteOrder||(mc?(["int32","uint32","float32"].includes(point.type)?"DCBA":"BA"):"ABCD")));
      const extra=el("details"), extraGrid=el("div","pl-native-grid");extra.append(label("summary","",s7?"换算与单位":"换算、单位与位提取"),extraGrid);
      for(const [key,title,value] of [["scale","倍率",point.scale??1],["offset","偏移",point.offset??0],["unit","单位",point.unit||""],["bit","位序号（0–15）",point.bit??""]]) {
        if(s7&&key==="bit")continue;
        const c=input(key==="unit"?"text":"number",value);c.step=key==="bit"?"1":"any";
        if(key==="bit"){c.min=0;c.max=15;} controls[key]=field(extraGrid,title,c);
      }
      controls.writable=field(extraGrid,plc?"允许写入 PLC":"允许写入设备",input("checkbox"));controls.writable.checked=!!point.writable;
      controls.type.onchange=()=>{
        const bitDevice=mc&&/^(SM|SB|M|X|Y|L|F|B)[0-9A-F]+$/i.test(controls.device.value);
        if(bitDevice)controls.type.value="bool";
        if(s7){const address=controls.device.value;const options=/\.[0-7]$/.test(address)?["bool"]:/B[0-9]+$/.test(address)?["uint8","int8"]:/W[0-9]+$/.test(address)?["uint16","int16"]:/D[0-9]+$/.test(address)?["uint32","int32","float32"]:null;
          if(options&&!options.includes(controls.type.value))controls.type.value=options[0];
          const readonly=/^I/.test(address);controls.writable.disabled=readonly;if(readonly)controls.writable.checked=false;
          if(controls.type.value==="bool")order.value="AB";
        }
        const wide=["int32","uint32","float32"].includes(controls.type.value);
        if(wide&&order.value.length!==4)order.value=mc?"DCBA":"ABCD";
        if(!wide&&order.value.length!==2)order.value=mc?"BA":"AB";
        if(mc){const extract=!bitDevice&&controls.type.value==="bool";controls.bit.disabled=!extract;if(extract&&controls.bit.value==="")controls.bit.value="0";controls.writable.disabled=extract;if(extract)controls.writable.checked=false;if(controls.type.value==="bool")order.value="BA";}
        if(!plc){const fc=Number(controls.function.value),bits=controls.type.value==="bool";controls.scale.disabled=controls.offset.disabled=bits;controls.writable.disabled=![1,3].includes(fc)||bits&&fc!==1||controls.bit.value!=="";if(controls.writable.disabled)controls.writable.checked=false;}
      };
      if(plc){controls.device.oninput=()=>{const a=controls.device.selectionStart,b=controls.device.selectionEnd;controls.device.value=controls.device.value.toUpperCase();controls.device.setSelectionRange(a,b);controls.type.onchange();};controls.type.onchange();}
      else {controls.function.onchange=()=>{if(Number(controls.function.value)<3){controls.type.value="bool";controls.bit.value="";}controls.type.onchange();};controls.bit.oninput=()=>controls.type.onchange();controls.type.onchange();}
      card.append(extra);
      appendPoint(()=>{const p={};for(const [k,c] of Object.entries(controls)){if(c.disabled&&(k==="bit"&&mc||!plc&&(k==="scale"||k==="offset"))||k==="writable"&&!plc&&!c.checked&&!Object.hasOwn(point,"writable"))continue;if(c.type==="checkbox")p[k]=c.checked;else if(c.value!=="")p[k]=c.type==="number"||k==="function"?Number(c.value):c.value;}return p;});
    }
    for(const point of draft.points || [{}])addPoint(point);
    form.append(button("添加点位",()=>{addPoint();form.dispatchEvent(new Event("input",{bubbles:true}));}));
    const definition=()=>({id:id.value.trim(),name:name.value.trim(),version:version.value.trim(),description:draft.description||"",protocol,points:rows.map(r=>r.read())});
    const connection=el("details","pl-native-connection"), configForm=el("form"), trial=el("div");
    connection.append(label("summary","","连接设备并试读（可选）"),configForm);
    const read=schemaFields(configForm, capabilities?.configSchema || draft.configSchema || {},config);
    configForm.append(label("p","pl-field-help","试读只读取数据；串口被其他设备实例占用时，请先停止该实例。"));
    configForm.append(button("试读一次",e=>run(e.currentTarget,async()=>{
      if(!form.reportValidity()||!configForm.reportValidity())return;
      await nativeTrial(definition(),read(),trial);
    })),trial);
    const actions=el("div","pl-actions"), status=el("p","pl-muted");
    let saving=false;
    const createId=instanceCreateId();
    async function save(start) {
      if(saving)return;
      if(!form.reportValidity()||(start&&!configForm.reportValidity()))return;
      saving=true;
      try {
      const d=definition();await request({action:"native.validate",definition:d});
      const pkg=await request({action:"native.save",definition:d,taskId});
      if(start)await request({action:"instance.save",createId,plugin:d.id,name:name.value.trim(),config:read(),enabled:true});
      createDraft=null;await refresh(true);showPackage(pkg.id);note(start?"插件已保存并启动，请查看采集结果":"配置插件已保存，尚未代表实机验证通过");
      } finally {saving=false;}
    }
    actions.append(button("校验配置",e=>run(e.currentTarget,async()=>{
      if(!form.reportValidity())return;await request({action:"native.validate",definition:definition()});
      uiText(status,()=>tr("配置校验通过，尚未进行实机验证"));
    })),button("保存插件",e=>run(e.currentTarget,()=>save(false)),true),button("保存并运行",e=>run(e.currentTarget,()=>{connection.open=true;return save(true);}))); 
    const changed=()=>{status.textContent="";invalidateTrial(trial);};
    form.addEventListener("input",changed);form.addEventListener("change",changed);
    configForm.addEventListener("input",changed);configForm.addEventListener("change",changed);
    pointsBox.addEventListener("click",e=>{if(e.target.closest("button"))changed();});
    form.onsubmit=e=>e.preventDefault();configForm.onsubmit=e=>e.preventDefault();
    root.append(form,connection,status,actions);return root;
  }
  function buildMqttForm(draft,taskId,config,continueConversation) {
    const root=el("div","pl-native"),form=el("form"),meta=el("details"),grid=el("div","pl-native-grid");
    root.append(label("h2","pl-section-title","高级编辑"),label("p","pl-muted","仅在需要时手工调整生成的配置。"));
    if(continueConversation)root.append(button("通过对话调整",continueConversation));
    meta.append(label("summary","","插件信息"),grid);
    const name=field(grid,"插件名称",input("text",draft.name||""));name.required=true;name.maxLength=100;
    const id=field(grid,"插件 ID",input("text",draft.id||"mqtt-"+Array.from(crypto.getRandomValues(new Uint8Array(4)),n=>n.toString(16).padStart(2,"0")).join("")));id.required=true;id.pattern="[a-z0-9][a-z0-9-]{0,63}";
    const version=field(grid,"版本",input("text",draft.version||"1.0.0"));version.required=true;version.maxLength=32;form.append(meta);
    const groups={},adders={};
    for(const [kind,title,addTitle] of [["subscriptions","订阅主题","添加订阅主题"],["publications","发布主题","添加发布主题"]]){
      const box=el("div","pl-points"),rows=[];groups[kind]=rows;form.append(label("h2","pl-section-title",title),box);
      function add(topic={}){
        if(rows.length>=16){note("每类最多 16 个主题",true);return;}
        const card=el("fieldset","pl-point"),grid=el("div","pl-native-grid");card.append(label("legend","",title),grid);
        const name=field(grid,"主题名称",input("text",topic.name||""));name.required=true;name.maxLength=96;
        const key=field(grid,"主题标识",input("text",topic.key||""));key.required=true;key.pattern="[a-zA-Z0-9_]{1,48}";
        const address=field(grid,"主题",input("text",topic.topic||""));address.required=true;address.maxLength=256;
        const qos=field(grid,"QoS",select([["0","0"],["1","1"]],String(topic.qos??1)));
        const retain=kind==="publications"?field(grid,"保留消息",input("checkbox")):null;if(retain)retain.checked=!!topic.retain;
        const row={read:()=>({name:name.value.trim(),key:key.value,topic:address.value,qos:Number(qos.value),...(retain?{retain:retain.checked}:{})})};rows.push(row);
        card.append(button("移除主题",()=>{rows.splice(rows.indexOf(row),1);card.remove();form.dispatchEvent(new Event("input",{bubbles:true}));}));box.append(card);
      }
      for(const topic of draft[kind]||[])add(topic);
      adders[kind]=add;
      form.append(button(addTitle,()=>{add();form.dispatchEvent(new Event("input",{bubbles:true}));}));
    }
    form.append(label("p","pl-field-help","订阅可使用 + 或 #；发布须为具体主题。QoS 1 确认表示 Broker 接收，不代表下游设备执行。"));
    // Southbound: points read from subscribed messages (custom JSON); they behave like any acquired point.
    const pointBox=el("div","pl-points"),pointRows=[];
    form.append(label("h2","pl-section-title","消息点位"),label("p","pl-field-help","从订阅到的消息里取值，取到的读数和其他采集设备一样可以记录历史、显示在卡片里和加入对话。字段路径按 JSON 层级填写：消息为 {\"data\":{\"temp\":23.5}} 时填 data.temp，数组写 values[0]；整条消息就是一个数时留空。"),pointBox);
    const subscriptionOptions=()=>[["","请选择订阅主题"],...groups.subscriptions.map(r=>r.read()).filter(s=>s.key).map(s=>[s.key,(s.name||s.key)+" · "+(s.topic||"")])];
    let optionsSignature="";
    function fillOptions(target,value){
      const options=subscriptionOptions();target.replaceChildren(...options.map(([key,title],i)=>{const o=el("option");o.value=key;o.textContent=i?title:tr(title);return o;}));
      target.value=options.some(([key])=>key===value)?value:"";
    }
    function addPoint(point={}){
      if(pointRows.length>=32){note("最多 32 个点位",true);return;}
      const card=el("fieldset","pl-point"),grid=el("div","pl-native-grid");card.append(label("legend","","消息点位"),grid);
      const name=field(grid,"点位名称",input("text",point.name||""));name.required=true;name.maxLength=96;
      const key=field(grid,"点位标识",input("text",point.key||""));key.required=true;key.pattern="[a-zA-Z0-9_]{1,48}";
      const from=field(grid,"订阅主题",el("select"));from.required=true;fillOptions(from,point.subscription||"");
      const path=field(grid,"字段路径",input("text",point.path||""));path.maxLength=128;uiAttr(path,"placeholder","例如 data.temp；留空表示整条消息");
      const type=field(grid,"类型",select([["float64","数值"],["bool","开关量"]],point.type||"float64"));
      const unit=field(grid,"单位",input("text",point.unit||""));unit.maxLength=32;
      const scale=field(grid,"倍率",input("number",point.scale??1));scale.step="any";
      const offset=field(grid,"偏移",input("number",point.offset??0));offset.step="any";
      const sync=()=>{scale.disabled=offset.disabled=type.value==="bool";};type.onchange=sync;sync();
      // Writes (southbound): tick it, check the topic; the template fills itself in from the field path.
      const writable=field(grid,"允许写入",input("checkbox"));writable.checked=!!point.writable;
      const writeArea=el("div","pl-write"),writeGrid=el("div","pl-native-grid");writeArea.append(writeGrid);card.append(writeArea);
      const to=field(writeGrid,"写入主题",el("select"));
      const template=field(writeGrid,"消息模板",input("text",point.template||""));template.maxLength=512;template.translate=false;
      const wait=field(writeGrid,"等待读回（秒）",input("number",point.confirmSeconds??10));wait.min=1;wait.max=15;wait.step=1;wait.required=true;
      const preview=el("p","pl-field-help");preview.translate=false;
      writeArea.append(label("p","pl-field-help","写入时把消息模板发到所选主题：${value} 换成写入值（按倍率和偏移换回消息里的原始值），${timestamp} 换成毫秒时间戳。设备在订阅消息里报告了写入值，才显示“设备已执行”。"),preview);
      let automatic=!point.template;
      const suggested=()=>{const leaf=(path.value.trim().split(".").pop()||"").replace(/\[\d+\]$/,"");return leaf?"{"+JSON.stringify(leaf)+": ${value}}":"${value}";};
      const publicationOptions=()=>[...groups.publications.map(r=>r.read()).filter(p=>p.key).map(p=>[p.key,(p.name||p.key)+" · "+(p.topic||"")]),["+","＋ 新建发布主题"]];
      function fillTo(value){
        const options=publicationOptions();to.replaceChildren(...options.map(([k,t])=>{const o=el("option");o.value=k;o.textContent=k==="+"?tr(t):t;return o;}));
        to.value=options.some(([k])=>k===value&&k!=="+")?value:options[0][0];
      }
      function createPublication(){   // next to the subscription: site/boiler/state -> site/boiler/set
        const levels=(groups.subscriptions.map(r=>r.read()).find(s=>s.key===from.value)?.topic||"").split("/");
        let topic=levels.length>1&&!levels.some(l=>l==="+"||l==="#")?levels.slice(0,-1).concat("set").join("/"):"";
        if(groups.publications.some(r=>r.read().topic===topic))topic="";   // taken: the user names the new one
        const used=new Set(groups.publications.map(r=>r.read().key));let k="set";for(let i=2;used.has(k);i++)k="set"+i;
        adders.publications({key:k,name:tr("写入命令"),topic,qos:1});fillTo(k);form.dispatchEvent(new Event("input",{bubbles:true}));
      }
      function updatePreview(){
        if(!writable.checked)return;
        const bool=type.value==="bool",example=bool?true:50,s=Number(scale.value)||1,o=Number(offset.value)||0;let raw=bool?true:(example-o)/s;
        if(!bool&&Math.abs(raw-Math.round(raw))<=1e-9*Math.max(1,Math.abs(raw)))raw=Math.round(raw);
        const sent=template.value.replaceAll("${value}",String(raw)).replaceAll("${timestamp}",String(Date.now()));
        uiText(preview,()=>tr("例如写入")+" "+mqttShown(example,bool?"":unit.value.trim())+" "+tr("时发送：")+sent);
      }
      const show=user=>{
        writeArea.hidden=!writable.checked;template.required=writable.checked;
        if(user&&writable.checked&&!groups.publications.length)createPublication();
        if(writable.checked&&automatic)template.value=suggested();updatePreview();
      };
      fillTo(point.publication||"");show(false);
      writable.onchange=()=>show(true);to.onchange=()=>{if(to.value==="+")createPublication();};
      template.oninput=()=>{automatic=!template.value;updatePreview();};
      path.addEventListener("input",()=>{if(automatic&&writable.checked)template.value=suggested();updatePreview();});
      for(const control of [scale,offset,unit])control.addEventListener("input",updatePreview);type.addEventListener("change",updatePreview);
      const row={from,to,refill:()=>{fillOptions(from,from.value);fillTo(to.value);},read:()=>({name:name.value.trim(),key:key.value,subscription:from.value,path:path.value.trim(),type:type.value,
        ...(unit.value.trim()?{unit:unit.value.trim()}:{}),...(type.value==="float64"&&Number(scale.value)!==1?{scale:Number(scale.value)}:{}),...(type.value==="float64"&&Number(offset.value)!==0?{offset:Number(offset.value)}:{}),
        ...(writable.checked?{writable:true,publication:to.value,template:template.value,confirmSeconds:Number(wait.value)||10}:{})})};
      pointRows.push(row);
      card.append(button("移除点位",()=>{pointRows.splice(pointRows.indexOf(row),1);card.remove();form.dispatchEvent(new Event("input",{bubbles:true}));}));pointBox.append(card);
    }
    for(const point of draft.points||[])addPoint(point);
    form.append(button("添加消息点位",()=>{addPoint();form.dispatchEvent(new Event("input",{bubbles:true}));}));
    const topicLists=()=>JSON.stringify([subscriptionOptions(),groups.publications.map(r=>r.read())]);
    form.addEventListener("input",event=>{   // the subscription and publication choices follow their lists
      if(pointRows.some(r=>r.from===event.target||r.to===event.target))return;
      const signature=topicLists();if(signature===optionsSignature)return;optionsSignature=signature;
      for(const row of pointRows)row.refill();
    });
    optionsSignature=topicLists();
    const definition=()=>({id:id.value.trim(),name:name.value.trim(),version:version.value.trim(),description:draft.description||"",protocol:"mqtt-client",subscriptions:groups.subscriptions.map(r=>r.read()),publications:groups.publications.map(r=>r.read()),
      ...(pointRows.length?{points:pointRows.map(r=>r.read())}:{})});
    const connection=el("details","pl-native-connection"),configForm=el("form"),trial=el("div");
    connection.append(label("summary","","连接设置"),configForm);const capabilities=data.protocols.find(p=>p.id==="mqtt-client");
    const read=schemaFields(configForm,capabilities?.configSchema||draft.configSchema||{},config);configForm.onsubmit=e=>e.preventDefault();
    configForm.append(label("p","pl-field-help","验证使用临时客户端 ID，不发布业务消息。按客户端 ID 授权的服务需在实际运行时再次核对。"),button("验证连接与订阅",e=>run(e.currentTarget,async()=>{if(!form.reportValidity()||!configForm.reportValidity())return;await nativeTrial(definition(),read(),trial);})),trial);
    const actions=el("div","pl-actions"),feedback=el("p","pl-feedback");feedback.setAttribute("role","status");
    async function save(configure){
      if(!form.reportValidity())return;const d=definition();await request({action:"native.validate",definition:d});const result=await request({action:"native.save",definition:d,taskId});
      await refresh(true);showPackage(result.id);if(configure)editInstance(data.plugins.find(p=>p.id===result.id)||d,{name:d.name,config:read()});
    }
    actions.append(button("保存插件",e=>run(e.currentTarget,()=>save(false)),true),button("保存并配置设备",e=>run(e.currentTarget,()=>save(true))));
    form.append(button("校验配置",e=>run(e.currentTarget,async()=>{if(!form.reportValidity())return;await request({action:"native.validate",definition:definition()});uiText(feedback,()=>tr("配置校验通过，尚未代表实机验证通过"));})),feedback,actions);
    for(const event of ["input","change"]){form.addEventListener(event,()=>invalidateTrial(trial));configForm.addEventListener(event,()=>invalidateTrial(trial));}
    root.append(form,connection);return root;
  }
  function creationGuide(protocol) {
    if(protocol==="local-io")return {placeholder:"本机数字量 I/O",hint:"DI1、DI2 只读。DO1、DO2 可设置高低电平。"};
    if(protocol==="modbus-tcp-server")return {placeholder:"例如：把已采集的温度和湿度通过 Modbus TCP 提供给上位机。",hint:"会查找已有采集点并生成寄存器映射，核对后再启动。",address:"例如：192.168.0.159:502，填写网关的监听地址与端口。"};
    if(protocol==="modbus-rtu-slave")return {placeholder:"例如：通过 COM2 向上位机提供已采集的温度。",hint:"会关联采集点并生成从站配置，只询问缺失的串口信息。"};
    if(protocol==="opcua-server")return {placeholder:"例如：通过 OPC UA 向客户端提供已采集的温度和压力。",hint:"会关联采集点并生成业务节点，核对后再启动。",address:"例如：opc.tcp://192.168.0.159:4840，填写网关的端点地址。"};
    if(protocol==="mqtt-broker")return {placeholder:"例如：让车间设备接入 MQTT，使用各自账号发布和订阅消息。",hint:"会生成监听和账号权限配置，密码在确认卡中填写。",address:"例如：192.168.0.159:1883，填写网关的监听地址与端口。"};
    const meter={placeholder:"例如：每 10 秒读取电表的电压和电流。"};
    if(isDlt645(protocol))return {...meter,hint:"通过 RS-485 只读抄表。请提供电表地址和要读取的数据项，默认使用 2400、8E1。"};
    if(["modbus-rtu","modbus-tcp"].includes(protocol))return {...meter,hint:protocol==="modbus-rtu"?"通过串口采集设备数据，连接参数可稍后确认。":"通过网络采集 Modbus 设备数据，地址与站号可稍后确认。",address:"例如：192.168.1.10:502，以设备配置为准。"};
    if(protocol==="modbus-dialin")return {placeholder:"例如：现场 DTU 带注册包连到网关 1502 端口，每 10 秒读取电表的电压和电流。",hint:"设备主动连到网关，按注册包识别后由网关轮询；点位定义一次，设备可批量导入。"};
    if(protocol==="http-client")return {placeholder:"例如，每分钟把温度和湿度以 JSON 上报到 /telemetry。",hint:"网关主动请求 HTTP/HTTPS 接口，可上报或轮询 JSON。请在配置页填写密钥。",address:"例如 https://api.example.com/v1，请勿填写密钥。"};
    if(protocol==="mqtt-client")return {placeholder:"例如：订阅温度主题，解析收到的消息。",hint:"连接已有 MQTT 服务器，按主题订阅或发布消息。",address:"例如：mqtt.example.com:1883，请注明 TCP 或 TLS。"};
    if(protocol==="opcua-client")return {placeholder:"例如：读取温度节点。可添加 NodeId 清单。",hint:"连接 OPC UA 服务器，读取指定节点的数据。",address:"例如：opc.tcp://192.168.1.10:4840"};
    if(["melsec-mc","siemens-s7"].includes(protocol))return {placeholder:protocol==="siemens-s7"?"例如：读取 PLC 数据块，可添加绝对地址表。":"例如：读取 PLC 寄存器，可添加软元件点表。",hint:protocol==="siemens-s7"?"通过经典 S7 TCP 访问 PLC，需确认 CPU 和绝对地址访问设置。":"通过 MC 3E 二进制 TCP 访问 PLC，需确认软元件地址和数据类型。",address:protocol==="siemens-s7"?"例如：192.168.1.10:102，以 PLC 配置为准。":"例如：192.168.1.10:5000，以 PLC 配置为准。"};
    if(protocol==="custom")return {placeholder:"描述通信方式和所需数据，可添加私有协议或报文样例。",hint:"根据协议资料生成并测试插件，完成后供你检查。",address:"填写设备地址与端口，并注明 TCP 或 UDP。"};
    return {placeholder:"描述需求，或上传说明书来识别协议。",hint:"先根据需求或资料识别协议，信息不足时会在对话中确认。",address:"填写已知的设备或服务器地址，并注明端口。"};
  }
  function resizeCreateGoal(goal) {
    goal.style.height="auto";goal.style.height=Math.max(64,Math.min(240,goal.scrollHeight))+"px";
  }
  function buildCreateForm(protocol,draft={}) {
    const content=el("div"), form=el("form","pl-create-form"), composer=el("div","pl-composer"), goal=el("textarea");
    const heading=label("h1","","你想创建什么插件？");form.id="pl-create-form";
    const restored=el("div","pl-draft-banner");restored.hidden=!draft.restored;restored.setAttribute("role","status");
    restored.append(label("span","",draft.hasFiles?"已恢复上次草稿，附件需重新添加。":"已恢复上次草稿。"),button("清空草稿",()=>{clearCreateDraft();createDraft=null;showCreate();}));
    content.append(heading,restored);
    goal.rows=2;goal.maxLength=2500;goal.value=draft.goal||(draft.services?.[protocol.value]?.name?tr("创建服务：")+draft.services[protocol.value].name:"");
    uiAttr(goal,"aria-label","插件需求");uiAttr(goal,"placeholder","例如：每 10 秒读取电表的电压和电流。" );
    const files=input("file");files.multiple=true;files.hidden=true;
    const attachments=el("div","pl-attachments"), tools=el("div","pl-composer-tools"), context=el("div","pl-composer-context");
    const status=el("p","pl-create-status pl-muted");status.hidden=true;status.setAttribute("role","status");status.setAttribute("aria-live","polite");
    let references=[],busy=false,savedTask=null,savedSubmission="",ready=false;
    const newNonce=()=>"task-"+Array.from(crypto.getRandomValues(new Uint8Array(12)),n=>n.toString(16).padStart(2,"0")).join("");
    let nonce=/^task-[a-f0-9]{24}$/.test(draft.nonce)?draft.nonce:newNonce();
    const uploaded=new Map(),progress=new Map();
    function report(value,bad=false){uiText(status,typeof value==="function"?value:()=>tr(value));status.hidden=!value;status.classList.toggle("pl-error",bad);}
    function persist(){
      if(!ready)return;
      try {
        sessionStorage.setItem(createDraftKey,JSON.stringify({
          version:1,updatedAt:Date.now(),nonce,goal:goal.value,protocol:protocol.value,
          connection:connection.value,port:port.value,parameters:parameters.value,address:address.value,meterAddress:meterAddress.value,
          plcModel:s7Model.control.value,mcPlcModel:mcModel.control.value,
          hasFiles:!!references.length||draft.hasFiles===true,services:draft.services||{}
        }));
      } catch {}
    }
    function syncSubmit(){
      const empty=!goal.value.trim()&&!references.length,local=protocol.value==="local-io";
      submit.disabled=busy||(!local&&empty);
      const title=local&&empty?"创建插件":"开始分析";
      uiAttr(submit,"aria-label",title);uiAttr(submit,"title",title);
    }
    function renderFiles(){
      attachments.replaceChildren();
      for(const file of references){
        const chip=el("div","pl-attachment file-card"), info=el("span","pl-attachment-info file-card-info"), name=el("span","pl-attachment-name file-card-name",file.name);
        name.title=file.name;
        const state=progress.get(file)||{phase:"selected"};
        const size=file.size<1024*1024?(file.size/1024).toFixed(1)+" KB":(file.size/(1024*1024)).toFixed(1)+" MB";
        const details=el("span","pl-attachment-detail file-card-state",()=>size+" · "+tr(state.phase==="done"?"已上传":state.phase==="uploading"?"上传中":state.phase==="failed"?"上传失败":"已选择")+(state.percent!==undefined?" "+state.percent+"%":""));
        const remove=iconButton("移除附件","close",()=>{if(!busy){
          const id=uploaded.get(file);
          if(id&&!file.fromLibrary&&!savedTask)api("/api/uploads/"+id+"/delete",{method:"POST",headers:{"Content-Type":"application/json"},body:"{}"}).catch(()=>{});
          references=references.filter(f=>f!==file);uploaded.delete(file);progress.delete(file);renderFiles();syncSubmit();persist();}});
        remove.classList.add("file-card-remove");uiAttr(remove,"aria-label",()=>tr("移除 ")+file.name);remove.disabled=busy;
        info.append(name,details);chip.append(icon("file"),info,remove);attachments.append(chip);
      }
    }
    function addFiles(selected){
      if(busy)return;
      const next=[...references,...selected];
      if(next.length>5||next.reduce((sum,f)=>sum+f.size,0)>20*1024*1024){report("最多 5 个文件，合计不超过 20MB",true);return;}
      if(next.some(f=>!f.size||f.size>10*1024*1024)){report("文件需小于 10MB 且不能为空",true);return;}
      references=next;draft.hasFiles=false;report("");renderFiles();syncSubmit();persist();
    }
    files.onchange=()=>{addFiles([...files.files]);files.value="";};
    const materials=menu("添加资料","plus",[["上传文档",()=>files.click(),"file"],["从资料库选择",async()=>{
      if(busy||!pickLibrary)return;library.disabled=true;
      try{
        const selected=await pickLibrary({target:"plugin",maxFiles:5-references.length,maxBytes:20*1024*1024-references.reduce((sum,file)=>sum+file.size,0)});
        if(busy||!content.isConnected)return;
        const known=new Set(references.map(file=>uploaded.get(file)));
        const chosen=selected.filter(file=>!known.has(file.id)).map(file=>({...file,fromLibrary:true}));
        for(const file of chosen){uploaded.set(file,file.id);progress.set(file,{phase:"done"});}
        addFiles(chosen);
      }catch(error){report(error.message,true);}finally{library.disabled=busy;}
    },"library"]],true);
    materials.classList.add("pl-create-materials");const materialsToggle=materials.querySelector(":scope > button");materialsToggle.classList.remove("pl-primary");
    uiAttr(materialsToggle,"aria-label","添加资料");uiAttr(materialsToggle,"title","添加资料");
    const [attach,library]=materials.querySelectorAll("[role=menuitem]");attach.classList.add("pl-create-attach");library.classList.add("pl-create-library");
    uiAttr(attach,"title","说明书、寄存器表或报文样例；单个 10MB，最多 5 个");
    const protocolWrap=el("label","pl-protocol-control");protocolWrap.append(protocol,icon("chevron"));
    protocol.classList.add("pl-protocol-select");uiAttr(protocol,"aria-label","选择协议");
    const protocolHint=label("p","pl-field-help pl-protocol-hint","");protocolHint.id="pl-create-protocol-hint";
    protocol.setAttribute("aria-describedby",protocolHint.id);
    const manualHttp=button("手动配置 HTTP 接口",()=>{
      const baseUrl=address.value.trim(),target=section("配置插件",{kind:"form"});
      target.append(buildHttpForm({},"",/^https?:\/\/[^?#@]+$/.test(baseUrl)?{baseUrl}:{}));
    });
    manualHttp.classList.add("pl-manual-http");
    context.append(materials,protocolWrap,manualHttp);tools.append(context);
    form.append(goal,attachments,files,status);composer.append(form,tools);
    const connectionDetails=el("div","pl-connection"), connectionBody=el("div");connectionDetails.id="pl-create-connection";connectionDetails.hidden=true;
    const connectionToggle=iconButton("连接信息（可选）","connection",()=>{closeMenu();setConnection(connectionDetails.hidden);});
    connectionToggle.classList.add("pl-connection-toggle");connectionToggle.setAttribute("aria-controls",connectionDetails.id);connectionToggle.setAttribute("aria-expanded","false");
    connectionDetails.append(protocolHint,connectionBody);composer.append(connectionDetails);tools.append(connectionToggle);
    function setConnection(open){connectionDetails.hidden=!open;connectionToggle.setAttribute("aria-expanded",String(open));}
    connectionDetails.onkeydown=event=>{if(event.key==="Escape"){event.preventDefault();event.stopPropagation();setConnection(false);connectionToggle.focus();}};
    const customConnectionWrap=el("div"), connection=field(customConnectionWrap,"连接方式",select([["unknown","暂不确定"],["serial","串口"],["network","网络"]],["serial","network"].includes(draft.connection)?draft.connection:"unknown"));
    const serialFields=el("div"),networkFields=el("div");
    const port=field(serialFields,"串口（COM 口）",serialSelect(draft.port||""));serialHint(serialFields);
    const parameters=field(serialFields,"通信参数（知道时填写）",input("text",draft.parameters||""));parameters.maxLength=200;
    const meterAddress=field(serialFields,"电表地址（1–12 位数字）",input("text",draft.meterAddress||""));
    meterAddress.name="meterAddress";meterAddress.maxLength=12;meterAddress.inputMode="numeric";meterAddress.pattern="[0-9]{1,12}";
    function plcModelField(name, models) {
      const choices = [["", "暂不确定"], ...models.map(model => [model, model])];
      const value = models.includes(draft[name]) ? draft[name] : "";
      const wrapper = el("div");
      const control = field(wrapper, "PLC 型号", select(choices, value));
      control.name = name;
      networkFields.append(wrapper);
      return {wrapper, control};
    }
    const s7Model = plcModelField("plcModel", ["S7-200", "S7-200 SMART", "S7-300", "S7-400", "S7-1200", "S7-1500", "LOGO!"]);
    const mcModel = plcModelField("mcPlcModel", ["MELSEC iQ-R", "MELSEC iQ-F (FX5)", "MELSEC-Q", "MELSEC-L", "MELSEC-F (FX)"]);
    const address=field(networkFields,()=>tr(isService(protocol.value)?protocol.value==="opcua-server"?"端点地址（知道时填写）":"监听地址（知道时填写）":"设备或服务器地址（知道时填写）"),input("text",draft.address||""));address.maxLength=512;
    connectionBody.append(customConnectionWrap,serialFields,networkFields,label("p","pl-field-help","不确定的连接信息可以在对话中补齐。"));
    function connectionMode(){return protocol.value==="local-io"?"local":protocol.value==="modbus-dialin"?"dialin":["modbus-rtu","modbus-rtu-slave","dlt645-2007"].includes(protocol.value)?"serial":["modbus-tcp","mqtt-client","http-client","melsec-mc","siemens-s7","opcua-client","modbus-tcp-server","mqtt-broker","opcua-server"].includes(protocol.value)?"network":connection.value;}
    let submit=null;
    function updateConnection(){
      closeMenu();manualHttp.hidden=protocol.value!=="http-client";
      const mode=connectionMode(),guide=creationGuide(protocol.value),focused=document.activeElement===protocol;
      customConnectionWrap.hidden=!["custom","auto"].includes(protocol.value);serialFields.hidden=mode!=="serial";networkFields.hidden=mode!=="network";
      meterAddress.closest(".pl-field").hidden=meterAddress.disabled=!isDlt645(protocol.value);
      s7Model.wrapper.hidden=protocol.value!=="siemens-s7";
      mcModel.wrapper.hidden=protocol.value!=="melsec-mc";
      connectionToggle.hidden=mode==="local";
      connectionDetails.hidden=connectionToggle.hidden||connectionToggle.getAttribute("aria-expanded")!=="true";
      syncSubmit();
      uiText(address.previousElementSibling,()=>tr(isService(protocol.value)?protocol.value==="opcua-server"?"端点地址（知道时填写）":"监听地址（知道时填写）":"设备或服务器地址（知道时填写）"));
      uiAttr(goal,"placeholder",guide.placeholder);uiAttr(address,"placeholder",guide.address||"");uiAttr(parameters,"placeholder",isDlt645(protocol.value)?"2400 8E1":"例如：9600，8E1，以设备设置为准。");
      uiText(protocolHint,()=>tr(guide.hint));
      if(focused)protocol.focus({preventScroll:true});
    }
    protocol.onchange=()=>{updateConnection();persist();};connection.onchange=()=>{updateConnection();persist();};
    for(const control of [port,parameters,meterAddress,address,s7Model.control,mcModel.control]){control.addEventListener("input",persist);control.addEventListener("change",persist);}
    goal.oninput=()=>{resizeCreateGoal(goal);report("");syncSubmit();persist();};
    let dragDepth=0;
    const fileDrag=event=>Array.from(event.dataTransfer?.types||[]).includes("Files");
    composer.ondragenter=event=>{if(fileDrag(event)){event.preventDefault();dragDepth++;if(!busy)composer.classList.add("pl-file-drag");}};
    composer.ondragover=event=>{if(fileDrag(event)){event.preventDefault();event.dataTransfer.dropEffect=busy?"none":"copy";}};
    composer.ondragleave=event=>{if(fileDrag(event)&&--dragDepth<=0){dragDepth=0;composer.classList.remove("pl-file-drag");}};
    composer.ondrop=event=>{if(fileDrag(event)){event.preventDefault();dragDepth=0;composer.classList.remove("pl-file-drag");addFiles([...event.dataTransfer.files]);}};
    submit=formAction(form,"开始分析",async()=>{
      if(protocol.value!=="local-io"&&!goal.value.trim()&&!references.length){syncSubmit();return;}
      if(protocol.value==="local-io" && !references.length && !goal.value.trim()){
        const definition={id:"local-io-"+nonce.slice(5),name:tr("本机数字量 I/O"),version:"1.0.0",protocol:"local-io"};
        const installed=await request({action:"native.save",definition});
        await refresh(true);
        clearCreateDraft();createDraft=null;draftCache.replaceChildren();
        showPackage(installed.id);
        return;
      }
      if(!store.transport || store.connState!=="ready" || store.sending || store.turn){
        persist();report("请在模型连接且空闲后发起对话，需求已保留在此页面。");return;
      }
      persist();closeMenu();busy=true;for(const control of content.querySelectorAll("input,select,textarea,button"))control.disabled=true;
      renderFiles();composer.classList.remove("pl-file-drag");form.setAttribute("aria-busy","true");
      try{
        const selectedProtocol=protocol.value, text=goal.value.trim()||(selectedProtocol==="local-io"?tr("本机数字量 I/O"):""), mode=connectionMode(), initial=mode==="local"?{}:{connection:mode};
        if(mode==="serial"){if(port.value)initial.port=port.value;if(parameters.value)initial.parameters=parameters.value;}
        if(isDlt645(selectedProtocol)&&meterAddress.value)initial.meterAddress=meterAddress.value;
        if(mode==="network"&&address.value)initial.address=address.value;
        const model = selectedProtocol === "siemens-s7" ? s7Model.control.value :
          selectedProtocol === "melsec-mc" ? mcModel.control.value : "";
        if (model) initial.plcModel = model;
        for(const file of references)if(!uploaded.has(file)){
          try{
            const id=await upload(file,percent=>{progress.set(file,{phase:"uploading",percent});renderFiles();report(()=>tr("正在上传资料：")+file.name+" "+percent+"%");});
            uploaded.set(file,id);progress.set(file,{phase:"done"});renderFiles();
          }catch(error){progress.set(file,{phase:"failed"});renderFiles();throw error;}
        }
        report("正在准备插件对话…");
        const submission={action:"task.create",protocol:selectedProtocol,goal:text,locale:uiLocale(),
          attachments:references.map(f=>uploaded.get(f)),answers:initial,matchSubmission:true,conversationOnly:true};
        const signature=JSON.stringify(submission);
        if (!savedTask || signature!==savedSubmission) {
          try{savedTask=await request({...submission,requestId:nonce});}
          catch(error){
            if(error.code!=="task_request_changed")throw error;
            nonce=newNonce();persist();
            savedTask=await request({...submission,requestId:nonce});
          }
          savedSubmission=signature;
        }
        if(createDraft!==content)return;
        const viewingSubmission = !page.hidden && editor.contains(content) && view.kind==="create";
        conversationTasks.set(savedTask.id,savedTask);
        if(!viewingSubmission)return;
        report("正在打开插件对话…");
        try{
          const started=await continueTask(savedTask);
          if(started && createDraft===content){clearCreateDraft();createDraft=null;draftCache.replaceChildren();}
          if(!started && editor.contains(content) && !page.hidden){
            report("请在模型连接且空闲后发起对话，需求已保留在此页面。");
          }
        }catch(error){
          if(error.status===404){pendingStarts.delete(savedTask.id);savedTask=null;savedSubmission="";}
          else savedTask._pluginGoalPending=true;
          if(!editor.contains(content) || page.hidden)return;
          report(()=>tr("打开对话失败，请重试：")+error.message,true);
        }
      }catch(error){report(error.message,true);throw error;}
      finally{busy=false;form.removeAttribute("aria-busy");for(const c of content.querySelectorAll("input,select,textarea,button"))c.disabled=false;renderFiles();syncSubmit();}
    });
    submit.className="pl-button pl-primary pl-create-send";submit.setAttribute("form",form.id);submit.append(icon("send"));tools.append(submit);
    uiAttr(submit,"aria-label","开始分析");uiAttr(submit,"title","开始分析");
    content.append(composer);
    syncSubmit();updateConnection();ready=true;
    if(draft.restored)persist();return content;
  }
  function brokerAccountsFields(parent,initial=[]) {
    const group=el("fieldset"),cards=el("div","pl-points"),rows=[];
    group.append(label("legend","","设备账号"),label("p","pl-field-help","每个账号限定客户端 ID 前缀和主题范围。主题前缀以 / 结尾，留空禁止对应操作。"),cards);parent.append(group);
    function add(value={}) {
      if(rows.length>=64){note("最多配置 64 个设备账号",true);return;}
      const card=el("fieldset","pl-point"),grid=el("div","pl-native-grid");card.append(label("legend","","接入账号"),grid);
      const user=field(grid,"用户名",input("text",value.username||""));user.required=true;user.maxLength=128;
      const pass=field(grid,"密码",input("password"));pass.required=!value.passwordSet;pass.minLength=8;pass.maxLength=256;pass.autocomplete="new-password";
      user.oninput=()=>{pass.required=!value.passwordSet||user.value.trim()!==value.username;};
      if(value.passwordSet)grid.append(label("p","pl-field-help","密码已保存，留空保留；更换时输入新密码。"));
      const client=field(grid,"客户端 ID 前缀",input("text",value.clientPrefix||"device-"));client.required=true;client.maxLength=128;
      const pub=field(grid,"允许发布的主题前缀",input("text",value.publishPrefix||""));pub.maxLength=256;
      const sub=field(grid,"允许订阅的主题前缀",input("text",value.subscribePrefix||""));sub.maxLength=256;
      const all=field(grid,"允许全部主题（含系统主题）",input("checkbox"));all.checked=!!value.allTopics;
      const row={read:()=>({username:user.value.trim(),...(pass.value?{password:pass.value}:{}),clientPrefix:client.value,publishPrefix:pub.value,subscribePrefix:sub.value,allTopics:all.checked})};rows.push(row);
      card.append(button("移除账号",()=>{rows.splice(rows.indexOf(row),1);card.remove();group.dispatchEvent(new Event("input",{bubbles:true}));}));cards.append(card);
    }
    for(const value of initial)add(value);
    if(!initial.length)add();group.append(button("添加设备账号",()=>{add();group.dispatchEvent(new Event("input",{bubbles:true}));}));return ()=>rows.map(r=>r.read());
  }
  function modbusMappingsFields(parent,initial=[],instanceId="") {
    const group=el("fieldset","pl-modbus-mappings"),cards=el("div","pl-points"),rows=[];let sequence=0;
    const help=label("p","pl-field-help","地址从 0 开始。32 位数占两个寄存器，写入时需要一次覆盖整个点位。"),status=el("p","pl-feedback");status.hidden=true;status.setAttribute("role","status");
    group.append(label("legend","",()=>tr("寄存器映射")+" · "+rows.length),help);
    const controls=el("div","pl-actions"),file=input("file");file.accept=".csv,text/csv";
    const picker=filePicker(file,"导入 CSV");
    const template="key,name,area,address,type,byteOrder,writable,source,initial,unit,sourceInstance,sourceKey,maxAgeMs\r\ntemperature,Temperature,input,0,float32,ABCD,false,local,23.5,C,,,\r\ncommand,Command,holding,10,uint16,AB,true,local,0,,,,\r\n";
    const download=label("a","pl-button","下载 CSV 模板");download.href="data:text/csv;charset=utf-8,"+encodeURIComponent("\uFEFF"+template);download.download="modbus-mappings.csv";
    controls.append(picker.node,download);group.append(controls,label("p","pl-field-help","导入将替换当前映射，保存前可检查；文件中所有行校验通过后才会替换。"),status,cards);parent.append(group);
    const changed=()=>{uiText(group.querySelector("legend"),()=>tr("寄存器映射")+" · "+rows.length);group.dispatchEvent(new Event("input",{bubbles:true}));};
    function add(value={},open=false) {
      if(rows.length>=128){note("寄存器映射需要 1–128 个点位",true);return;}
      const index=++sequence,card=el("details","pl-point pl-mapping-row"),overview=el("summary","pl-mapping-overview"),heading=el("span","pl-mapping-heading"),origin=el("span","pl-mapping-source"),body=el("div","pl-mapping-body"),grid=el("div","pl-native-grid"),advanced=el("details"),advancedGrid=el("div","pl-native-grid");
      overview.append(heading,origin);card.append(overview,body);body.append(grid);card.open=open;advanced.append(label("summary","","标识、单位与字节序"),advancedGrid);
      const name=field(grid,"点位名称",input("text",value.name||tr("点位 ")+index));name.required=true;name.maxLength=96;
      const area=field(grid,"映射区域",select([["holding","保持寄存器"],["input","输入寄存器"],["coil","线圈"],["discrete","离散输入"]],value.area||"holding"));
      const address=field(grid,"协议地址（从 0 开始）",input("number",value.address??0));address.required=true;address.min=0;address.max=65535;address.step=1;
      const type=field(grid,"数据类型",select([],""));
      const source=field(grid,"数据来源",select([["local","网关本地点位"],["instance","已有采集点"]],value.source||"local"));
      const local=el("div"),remote=el("div","pl-native-grid"),inputHost=el("div");local.append(inputHost);body.append(local,remote,advanced);
      const {instance:sourceInstance,point:sourceKey}=sourceFields(remote,value,instanceId);
      const maxAge=field(remote,"来源有效期（毫秒）",input("number",value.maxAgeMs??30000));maxAge.min=100;maxAge.max=3600000;maxAge.step=1;
      let generated="point_"+index;for(let n=index;rows.some(r=>r.read().key===generated);)generated="point_"+(++n);
      const key=field(advancedGrid,"点位标识",input("text",value.key||generated));key.required=true;key.pattern="[a-zA-Z0-9_]{1,48}";key.maxLength=48;
      const unit=field(advancedGrid,"单位",input("text",value.unit||""));unit.maxLength=32;
      const byteOrder=field(advancedGrid,"字节序",select([],""));
      const writable=field(advancedGrid,"允许上位机写入",input("checkbox"));writable.checked=!!value.writable;
      advancedGrid.append(label("p","pl-field-help","本地写入只更新网关内存，重启恢复初始值；采集来源写入会发送设备命令，等待设备应答后返回结果。"));
      let initialControl,readInitial=()=>0;
      function initialField(n=0) {
        inputHost.replaceChildren();initialControl=field(inputHost,"本地初始值",input(type.value==="bool"?"checkbox":"number",type.value==="bool"?"":n));
        if(type.value==="bool"){initialControl.checked=n!==0;readInitial=()=>Number(initialControl.checked);}
        else{initialControl.required=source.value==="local";initialControl.step=type.value==="float32"?"any":"1";readInitial=()=>Number(initialControl.value);}
      }
      function orders(preferred) {
        const options=type.value==="bool"?["AB"]:["int32","uint32","float32"].includes(type.value)?["ABCD","BADC","CDAB","DCBA"]:["AB","BA"];
        const selected=options.includes(preferred)?preferred:options[0],replacement=select(options.map(v=>[v,v]),selected);byteOrder.replaceChildren(...replacement.children);byteOrder.value=selected;
      }
      function types(preferred) {
        const options=["coil","discrete"].includes(area.value)?["bool"]:["uint16","int16","uint32","int32","float32"],selected=options.includes(preferred)?preferred:options[0];
        const replacement=select(options.map(v=>[v,v]),selected);type.replaceChildren(...replacement.children);type.value=selected;
      }
      function sync() {
        const external=source.value==="instance",canWrite=["holding","coil"].includes(area.value)&&(!external||sourceWritable(sourceInstance.value,sourceKey.value));
        local.hidden=external;remote.hidden=!external;sourceInstance.required=sourceKey.required=maxAge.required=external;
        sourceInstance.disabled=sourceKey.disabled=maxAge.disabled=!external;
        initialControl.disabled=external;if(initialControl.type!=="checkbox")initialControl.required=!external;
        writable.disabled=!canWrite;if(!canWrite)writable.checked=false;
      }
      types(value.type);orders(value.byteOrder);initialField(value.initial??0);sync();
      area.onchange=()=>{const n=readInitial();types(type.value);orders(byteOrder.value);initialField(n);sync();};
      type.onchange=()=>{const n=readInitial();orders(byteOrder.value);initialField(n);sync();};source.onchange=sync;sourceInstance.addEventListener("change",sync);sourceKey.addEventListener("change",sync);
      const row={read:()=>({key:key.value.trim(),name:name.value.trim(),unit:unit.value.trim(),area:area.value,address:Number(address.value),type:type.value,byteOrder:byteOrder.value,writable:writable.checked,source:source.value,
        ...(source.value==="local"?{initial:readInitial()}:{sourceInstance:sourceInstance.value,sourceKey:sourceKey.value.trim(),maxAgeMs:Number(maxAge.value)})})};rows.push(row);
      function summarize(){
        uiText(heading,()=>name.value+" · "+tr({holding:"保持寄存器",input:"输入寄存器",coil:"线圈",discrete:"离散输入"}[area.value])+" / "+address.value+" · "+type.value);
        uiText(origin,()=>sourcePointLabel(row.read()));
      }
      card.addEventListener("input",summarize);card.addEventListener("change",summarize);
      card.addEventListener("invalid",event=>{for(let node=event.target.parentElement;node;node=node.parentElement)if(node.tagName==="DETAILS")node.open=true;},true);
      body.append(button("移除映射",()=>{rows.splice(rows.indexOf(row),1);card.remove();changed();}));cards.append(card);summarize();
      if(open)name.focus();
    }
    file.onchange=async()=>{const chosen=file.files?.[0];if(!chosen)return;try{
      if(chosen.size>262144)throw new Error(tr("CSV 文件不能超过 256 KiB"));const imported=parseModbusCsv(await chosen.text());
      if(imported.some(p=>p.source==="instance"&&p.writable&&!sourceWritable(p.sourceInstance,p.sourceKey)))throw new Error(tr("来源点位未开放设备写权限"));
      rows.length=0;cards.replaceChildren();for(const value of imported)add(value);uiText(status,()=>tr("已导入映射：")+imported.length);status.hidden=false;status.classList.remove("pl-error");changed();
    }catch(error){uiText(status,()=>tr(error.message));status.hidden=false;status.classList.add("pl-error");}finally{file.value="";picker.update();}};
    for(const value of initial)add(value);if(!initial.length)add({},true);
    uiText(group.querySelector("legend"),()=>tr("寄存器映射")+" · "+rows.length);
    group.append(button("添加映射",()=>{const max=rows.reduce((n,r)=>Math.max(n,r.read().address+(["int32","uint32","float32"].includes(r.read().type)?2:1)),0);add({address:max<=65535?max:0},true);changed();}));
    return ()=>validateModbusMappings(rows.map(r=>r.read()));
  }
  const reportReserved=["device","gateway","timestamp","time"];
  // Model-wide rules (docs/94 §15): a model is a plugin; its devices are its instances.
  const deviceFields=["deviceId","registration","unit"];
  const hasDevicePlaceholder=t=>/\$\{(device|deviceId|registration|unit)\}/.test(t);
  const namesDevice=t=>/\$\{(device|deviceId|registration)\}/.test(t);   /* ${unit} alone repeats across DTUs */
  const modelPkg=id=>data.plugins.find(p=>p.id===id&&p.installed);
  const modelDevices=id=>(data.instances||[]).filter(i=>i.plugin===id);
  function sampleDevice(model){   // an online device of the model renders the previews
    const list=modelDevices(model),run=new Map((data.runtime||[]).map(r=>[r.id,r]));
    const pick=list.find(i=>run.get(i.id)?.data?.connection?.state==="online")||list.find(i=>run.get(i.id)?.phase==="running")||list[0];
    if(!pick)return {instanceId:"",name:"device",id:"id",registration:"REG",unit:1};
    const reg=String(pick.config?.channels?.device?.registration||"");
    return {instanceId:pick.id,name:pick.name||pick.id,id:pick.id,registration:reg.startsWith("hex:")?reg.slice(4).replace(/\s+/g,"").toUpperCase():reg,unit:pick.config?.unitId??0};
  }
  const deviceTopic=(topic,device)=>topic.replaceAll("${gateway}",data.gateway||"gateway").replace(/\$\{(device|deviceId|registration|unit)\}/g,(m,k)=>String(k==="device"?device.name:k==="deviceId"?device.id:device[k]));
  async function pickModel(options={}){   // one model, with how many devices it has
    await Promise.all([ensureStyles(), libraryStyles()]);
    await refresh();
    return new Promise(resolve=>{
      const focus=document.activeElement,dialog=el("dialog","lib-dialog lib-picker pl-pick pl-pick-model"),heading=label("h2","",options.title||"选择型号");
      heading.id="plugin-model-title";dialog.setAttribute("aria-labelledby",heading.id);
      const finish=value=>{dialog.close();dialog.remove();if(focus?.isConnected)focus.focus();resolve(value);};
      const header=el("header","lib-dialog-header");header.append(heading,iconButton("关闭","close",()=>finish(null)));
      const body=el("div","lib-picker-body"),list=el("div","lib-list lib-select-list"),line=el("p","lib-list-status lib-muted");line.setAttribute("role","status");
      body.append(label("p","pl-field-help pl-pick-hint",options.hint||"一条规则覆盖这个型号的全部设备，设备增减时自动跟随。"),list,line);dialog.append(header,body);
      dialog.oncancel=event=>{event.preventDefault();finish(null);};document.body.append(dialog);dialog.showModal();
      const models=data.plugins.filter(p=>p.installed&&p.protocol==="modbus-dialin"&&modelDevices(p.id).length&&(!options.filter||options.filter(p)));
      for(const pkg of models){
        const row=el("button","lib-row pl-pick-row"),glyph=el("span","lib-file-icon"),info=el("span","lib-file-info");row.type="button";glyph.append(icon("plugins"));
        info.append(el("span","lib-file-title",pkg.name||pkg.id),el("span","lib-file-description",()=>fill("{n} 台设备",{n:modelDevices(pkg.id).length})+" · Modbus RTU over TCP"));
        row.append(glyph,info);row.onclick=()=>finish(pkg.id);list.append(row);
      }
      line.hidden=!!models.length;uiText(line,()=>tr("还没有带设备的 Modbus RTU over TCP 型号。"));
      list.querySelector("button")?.focus();
    });
  }
  function reportRender(template,values,device,gateway,now=Date.now()){   // the gateway's rules (plugin_mqtt_report.inc)
    const escape=s=>JSON.stringify(String(s)).slice(1,-1),d=device&&typeof device==="object"?device:null;
    return template.replace(/\$\{([^}]*)\}/g,(whole,name)=>{
      if(name==="device")return escape(d?d.name:device);if(name==="gateway")return escape(gateway);
      if(d&&deviceFields.includes(name)&&!Object.hasOwn(values,name))return escape(name==="deviceId"?d.id:d[name]);
      if(name==="timestamp")return String(now);if(name==="time")return new Date(now).toISOString();
      if(!Object.hasOwn(values,name))throw new Error(name);
      const v=values[name];return typeof v==="boolean"?String(v):Number.isFinite(v)?String(v):"null";
    });
  }
  // HTTP Client uses the same device picker, point chips, templates and
  // status cards as MQTT. Preview never calls the configured cloud service.
  function httpFields(parent,config,context){
    const definition=context.definition||{},root=el("div","pl-http-client");
    parent.append(root);
    const rows=[],list=el("div","pl-points"),simple=el("div","pl-native-grid");
    const notify=()=>root.dispatchEvent(new Event("input",{bubbles:true}));
    const flagField=(host,title,checked)=>{
      const control=field(host,title,input("checkbox"));control.checked=!!checked;return control;
    };
    const numberField=(host,title,value,min,max,step=1)=>{
      const control=field(host,title,input("number",value));
      Object.assign(control,{min,max,step,required:true});return control;
    };
    const textField=(host,title,value,placeholder="",max=1024)=>{
      const control=field(host,title,input("text",value||""));
      control.maxLength=max;control.placeholder=placeholder;control.translate=false;control.spellcheck=false;
      return control;
    };
    const slot=(host,value)=>{
      const pass=field(host,"凭据",input("password"));
      if(value.password)pass.value=value.password;
      pass.maxLength=2048;pass.autocomplete="new-password";pass.placeholder=tr(value.passwordSet?"已保存，留空保留":"请在此填写，避免将密钥写入模板");
      return pass;
    };
    // Ordered rows allow repeated query keys. Avoid treating user input as object property names.
    function pairs(host,title,initial=[],kind="text"){
      const area=el("details","pl-http-pairs"),box=el("div"),items=[];
      const summary=label("summary","",title),checks=kind==="checks",secret=kind==="secret";
      area.open=!!initial.length;area.append(summary,box);host.append(area);
      function append(item={}){
        if(items.length>=(checks?8:16))return;
        const line=el("div","pl-http-row");
        const key=textField(line,checks?"字段路径":secret?"凭据名称":"参数名",checks?item.path:item.key,checks?"data.code":"",checks?128:96);
        key.required=true;
        const val=secret?slot(line,item):textField(line,checks?"等于（JSON 值）":"参数值",checks?JSON.stringify(item.equals??0):item.value,checks?'0 / true / "ok"':"",2048);
        if(secret&&!item.passwordSet)val.required=true;
        if(checks)val.required=true;
        const read=()=>{
          if(checks){
            let equals;
            try{equals=JSON.parse(val.value);}catch{throw Error(tr("回执值请填写 JSON 数字、布尔值或带引号的字符串"));}
            return {path:key.value.trim(),equals};
          }
          return {key:key.value.trim(),...(secret?{password:val.value}:{value:val.value})};
        };
        items.push(read);
        line.append(button("移除",()=>{items.splice(items.indexOf(read),1);line.remove();notify();}));box.append(line);
      }
      for(const item of initial)append(item);
      area.append(button(checks?"添加成功条件":secret?"添加命名凭据":"添加参数",()=>{append();notify();}));
      return ()=>items.map(read=>read());
    }
    const base=textField(root,"平台地址",config.baseUrl||"https://","https://api.example.com/v1");
    base.type="url";base.required=true;base.dataset.configKey="baseUrl";
    const warning=label("p","pl-field-help","HTTP 明文仅用于可信网络，不允许携带凭据。");
    root.append(warning,simple);
    const auth=field(simple,"身份认证",select([["none","无认证"],["bearer","Bearer Token"],["basic","Basic"],["custom","自定义凭据"]],config.auth||"none"));
    const username=textField(simple,"用户名",config.username,"",128);
    const pass=slot(simple,config),clear=flagField(simple,"清除已保存密码",false);
    let retained=!!config.passwordSet;
    const hint=label("p","pl-field-help","在路径、参数或 JSON 中用 ${secret} 引用凭据，用 ${secret.name} 引用命名凭据。");
    function showAuth(){
      warning.hidden=!base.value.startsWith("http://");hint.hidden=auth.value!=="custom";
      username.closest("label").hidden=auth.value!=="basic";
      pass.closest("label").hidden=auth.value==="none";
      pass.required=!retained&&["basic","bearer"].includes(auth.value);
      clear.closest("label").hidden=!retained;
    }
    auth.addEventListener("change",showAuth);base.addEventListener("input",showAuth);showAuth();
    root.append(hint);
    const secrets=pairs(root,"命名凭据",config.secrets,"secret");
    const headers=pairs(root,"公共请求头",config.headers);
    root.append(label("p","pl-field-help","业务参数用 ${arg.name}，命名凭据用 ${secret.name}。字符串占位符在 JSON 中需要双引号。"));
    const advanced=el("details"),limits=el("div","pl-native-grid");
    advanced.append(label("summary","","高级连接设置"),limits);
    const conn=numberField(limits,"连接超时（毫秒）",config.connectTimeoutMs??5000,200,30000);
    const timeout=numberField(limits,"请求超时（毫秒）",config.timeoutMs??15000,200,120000);
    const spool=numberField(limits,"断线缓存（MB）",config.spoolMb??64,8,1024);
    const allowPrivate=flagField(advanced,"允许访问指定平台的内网地址",config.allowPrivate);
    // schemaFields preserves unlisted keys. Only pass the CA so it cannot restore stale connection settings.
    const ca=schemaFields(advanced,{properties:{caCertificate:{type:"string",title:"受信任 CA 证书",format:"certificate-pem",maxLength:16384}}},{caCertificate:config.caCertificate});
    advanced.append(label("p","pl-field-help","留空使用系统 CA。更改平台地址、CA 或内网权限后，请重新填写凭据。"));
    const reenter=label("p","pl-field-help","连接目标已改变，原凭据已清空。请重新填写所需凭据。");
    reenter.hidden=true;reenter.setAttribute("role","status");
    root.append(advanced,reenter);
    const destination=()=>JSON.stringify([base.value.trim(),ca().caCertificate||"",allowPrivate.checked]);
    let bound=destination();
    function checkDestination(){
      const current=destination();
      if(current===bound)return;
      bound=current;
      const inputs=[...root.querySelectorAll('input[type="password"]')];
      if(retained||inputs.some(p=>p.value||p!==pass))reenter.hidden=false;
      for(const p of inputs){
        p.value="";p.placeholder=tr("请在此填写，避免将密钥写入模板");
        if(p!==pass)p.required=true;
      }
      clear.checked=false;retained=false;showAuth();
    }
    const response=el("div","pl-http-response");response.setAttribute("role","status");
    let revision=0;
    function reset(){checkDestination();revision++;response.replaceChildren();}
    root.addEventListener("input",reset);root.addEventListener("change",reset);
    async function test(control,mode,row){
      await run(control,async()=>{
        if(!base.reportValidity())return;
        const cfg=read(),rev=++revision;
        const rule=row?.key;
        const target=row?.result||connectionResult;
        target.after(response);
        response.replaceChildren(label("p","pl-field-help",mode==="connect"?"正在验证连接…":mode==="preview"?"正在生成预览…":"正在请求平台…"));
        let job,cancelled=false;
        try{
          const d=context.create?.()||definition;
          job=await request({action:"native.trial",definition:d,config:cfg,instanceId:context.instanceId||"",httpTest:mode,httpRule:rule,confirmed:mode==="send"});
          if(rev!==revision)return;
          response.append(button("取消",()=>{cancelled=true;reset();}));
          for(let count=0;count<Math.ceil((cfg.timeoutMs+5000)/200)&&!cancelled&&root.isConnected&&rev===revision;count++){
            const item=await request({action:"native.trial.get",id:job.id});
            if(rev!==revision||cancelled)return;
            if(item.phase==="running"){await new Promise(resolve=>setTimeout(resolve,200));continue;}
            const data=item.data||{},report=data.reports?.find(r=>r.key===rule)||data.reports?.[0];
            const good=item.phase==="trial_success";
            response.replaceChildren();
            if(!good){
              response.append(el("p","pl-error",[report?.httpStatus?"HTTP "+report.httpStatus:"",tr(item.error||report?.error||"请求失败")].filter(Boolean).join(" · ")));return;
            }
            if(mode==="preview"){
              const p=data.preview;
              if(!p)throw Error(tr("未收到报文预览"));
              const text=[p.method+" "+p.url,...p.headers,"",p.body?JSON.stringify(JSON.parse(p.body),null,2):""].join("\n");
              response.append(label("p","pl-field-help","预览不会访问平台。确认后将向以上地址发送一次真实请求。"),el("pre","pl-output pl-report-preview",text),
                button("确认发送一次",e=>test(e.currentTarget,"send",row),true),button("取消",reset));
            }else{
              const message=mode==="connect"?tr("连接成功，尚未发送业务数据"):["HTTP "+report.httpStatus,tr(report.result==="accepted"?"平台已受理":"请求成功"),report.elapsedMs+" ms"].join(" · ");
              response.append(el("p","pl-field-help",message));
              if(data.channels?.length)response.append(el("pre","pl-output",JSON.stringify(data.channels,null,2)));
            }
            return;
          }
          if(!cancelled&&rev===revision)throw Error(tr("请求超时"));
        }catch(error){if(rev===revision)response.replaceChildren(el("p","pl-error",error.message));}
        finally{if(job)await request({action:"native.trial.stop",id:job.id}).catch(()=>{});}
      });
    }
    const connectionResult=button("测试连接",e=>test(e.currentTarget,"connect"));
    const rules=el("fieldset","pl-mqtt-reports");
    root.append(connectionResult,rules);
    rules.append(label("legend","","接口规则"),label("p","pl-field-help","每条规则单独设置请求和触发方式。只发送 JSON，GET 不带正文。"),list);
    function add(spec={},catalog=[]){
      if(rows.length>=16){note("每台设备最多 16 条上报",true);return;}
      const poll=spec.mode==="poll",baseKey=poll?"poll":"report";
      let key=spec.key||baseKey;
      if(!spec.key)for(let i=2;rows.some(r=>r.key===key);i++)key=baseKey+"_"+i;
      const card=el("fieldset","pl-point pl-report"),grid=el("div","pl-native-grid");
      card.append(label("legend","",poll?"轮询数据":"数据上报"),grid);list.append(card);
      const enabled=flagField(grid,"启用",spec.enabled!==false);
      const name=textField(grid,"名称",spec.name||key,"",96);
      const method=field(grid,"请求方法",select((poll?["GET","POST"]:["POST","PUT","PATCH"]).map(k=>[k,k]),spec.method||(poll?"GET":"POST")));
      const path=textField(card,"接口路径",spec.path||"/","/devices/${deviceId}/data");
      path.required=true;
      const args=pairs(card,"业务参数",spec.args),query=pairs(card,"查询参数",spec.query),headers=pairs(card,"请求头",spec.headers);
      const interval=numberField(grid,"请求周期（秒）",spec.interval??60,1,86400);
      const manual=flagField(grid,"仅手动发送",spec.manual);
      const changes=el("div","pl-native-grid");
      const change=flagField(changes,"变化时立即发送",spec.onChange);
      const deadband=numberField(changes,"变化死区",spec.deadband??0,0,1e20,"any");
      const missing=field(changes,"点位缺测",select([["skip","跳过本次"],["null","发送 null"]],spec.missing||"skip"));
      const cache=flagField(changes,"平台支持去重，允许断线补发",spec.cache);
      const targetId=textField(changes,"缓存目标标识",spec.targetId,"",96);
      const replayHelp=label("p","pl-field-help","未引用 ${messageId} 时自动发送 Idempotency-Key。需要轮换认证令牌时，请先填写稳定的设备或租户标识，切换目标时同步更改。");
      const chooser=el("div"),pointsBox=el("div","pl-report-points");
      const device=()=>data.instances.find(i=>i.id===spec.instanceId);
      const source=el("p","pl-report-source");
      const picks=new Map();
      const template=el("textarea");template.rows=5;template.maxLength=4096;template.spellcheck=false;template.translate=false;
      template.value=spec.template||"";
      const body=el("div"),chips=el("div","pl-report-chips"),preview=el("pre","pl-output pl-report-preview");
      field(body,"JSON 消息模板",template);body.append(chips,label("p","pl-field-help","预览（当前读数）"),preview);
      const selected=()=>[...picks].filter(([,node])=>node.checked).map(([key])=>key);
      let automatic=!spec.template;
      function drawPoints(items,checked){
        picks.clear();pointsBox.replaceChildren();
        source.textContent=device()?.name||spec.instanceId||tr("未选择来源设备，可发送固定 JSON");
        for(const p of items){
          if(picks.has(p.key))continue;
          const check=input("checkbox");check.checked=!checked||checked.includes(p.key);picks.set(p.key,check);
          const wrap=el("label","pl-report-point");wrap.append(check,el("span","",p.name&&p.name!==p.key?p.name+" · "+p.key:p.key));pointsBox.append(wrap);
        }
      }
      const picker=button("选择来源设备",async()=>{
        const ref=await pickDevice([],{report:true,title:"选择要上报的设备",hint:"选择一台设备及要发送的点位。",
          filter:x=>x.instance.id!==context.instanceId&&deviceRef(x.instance,x.pkg).pointCount>0}).catch(pickerError);
        if(!ref)return;
        try{
          const points=(await request({action:"variables",instanceId:ref.instanceId,limit:128}))?.points||[];
          spec.instanceId=ref.instanceId;
          if(name.value===key)name.value=device()?.name||key;
          drawPoints(points);refreshBody();notify();
        }catch(error){note(error.message,true);}
      });
      chooser.append(source,picker,pointsBox);
      if(!poll){
        const existing=catalog.length?catalog:sourcePointsFor(spec.instanceId);
        drawPoints([...existing,...(spec.points||[]).map(key=>({key}))],spec.points);
        card.append(chooser,changes,replayHelp);
      }
      card.append(body);
      function example(){
        const values=Object.create(null);
        const channels=data.runtime.find(r=>r.id===spec.instanceId)?.data?.channels||[];
        for(const k of selected()){
          const c=channels.find(p=>p.key===k);
          values[k]=c&&(!c.quality||["good","uncertain"].includes(c.quality))?c.value:null;
        }
        const now=Date.now(),variable={"timestampSec":String(Math.floor(now/1000)),messageId:"preview",deviceId:spec.instanceId||"",secret:"***"};
        for(const p of args())variable["arg."+p.key]=p.value;
        try{
          const sample=template.value.replace(/\$\{(secret\.[^}]+|arg\.[^}]+|secret|deviceId|timestampSec|messageId)\}/g,(_,k)=>{
            if(k.startsWith("secret."))return "***";
            if(!Object.hasOwn(variable,k))throw Error(k);
            return JSON.stringify(variable[k]).slice(1,-1);
          });
          const result=JSON.parse(reportRender(sample,values,name.value,data.gateway||"gateway",now));
          if(!result||typeof result!=="object")throw Error();
          preview.textContent=JSON.stringify(result,null,2);preview.classList.remove("pl-error");
        }catch{preview.textContent=tr("请检查 JSON 模板和占位符");preview.classList.add("pl-error");}
      }
      function refreshBody(){
        const keys=selected(),get=method.value==="GET";
        interval.disabled=manual.checked;change.disabled=manual.checked;deadband.disabled=manual.checked||!change.checked;
        cache.closest("label").hidden=method.value!=="POST"||manual.checked;
        targetId.closest("label").hidden=replayHelp.hidden=poll||method.value!=="POST"||manual.checked||!cache.checked;
        body.hidden=get;
        if(automatic)template.value=poll?"{}":"{\n  "+['"ts": ${timestamp}',...keys.map(k=>JSON.stringify(k)+": ${"+k+"}")].join(",\n  ")+"\n}";
        chips.replaceChildren(label("span","pl-field-help","点击插入："));
        for(const k of [...keys,"gateway",...(poll?[]:["device","deviceId"]),"timestamp","timestampSec","time","messageId","secret"]){
          const value="${"+k+"}",chip=el("button","pl-chip",value);
          chip.type="button";chip.translate=false;
          chip.onclick=()=>{template.setRangeText(value,template.selectionStart,template.selectionEnd,"end");template.focus();template.dispatchEvent(new Event("input",{bubbles:true}));};
          chips.append(chip);
        }
        example();
      }
      template.addEventListener("input",()=>{automatic=!template.value;if(automatic)refreshBody();});
      card.addEventListener("change",refreshBody);card.addEventListener("input",example);
      const criteria=el("details"),ack=el("div","pl-native-grid");
      criteria.append(label("summary","","成功条件"),ack);
      const status=textField(ack,"HTTP 状态码",spec.status,"2xx",3);status.pattern="2[0-9]{2}";
      const checks=pairs(criteria,"JSON 业务回执",spec.checks,"checks");card.append(criteria);
      const maps=[],mapping=el("div","pl-points");
      let timePath,stale,staleAuto=spec.staleAuto===true||spec.staleAfter==null;
      function addMapping(p={}){
        const row=el("div","pl-native-grid pl-http-map");
        const k=textField(row,"点位标识",p.key,"temperature",48);k.pattern="[a-zA-Z0-9_]{1,48}";k.required=true;
        const labelName=textField(row,"点位名称",p.name,"",96);
        const jsonPath=textField(row,"字段路径",p.path,"data.values[0].v",128);jsonPath.required=true;
        const type=field(row,"数值类型",select([["float64","数值"],["bool","开关量"]],p.type||"float64"));
        const unit=textField(row,"单位",p.unit,"",32);
        const scale=numberField(row,"倍率",p.scale??1,-1e20,1e20,"any");
        const offset=numberField(row,"偏移",p.offset??0,-1e20,1e20,"any");
        const read=()=>({rule:key,key:k.value.trim(),name:labelName.value||k.value.trim(),path:jsonPath.value.trim(),type:type.value,unit:unit.value,scale:+scale.value,offset:+offset.value});
        read.fill=p=>{k.value=p.key;labelName.value=p.name;jsonPath.value=p.path;type.value=p.type;};
        row.append(button("移除点位",()=>{row.remove();maps.splice(maps.indexOf(read),1);notify();}));mapping.append(row);maps.push(read);
      }
      if(poll){
        const timing=el("div","pl-native-grid");
        timePath=textField(timing,"来源时间路径（毫秒）",spec.timePath,"data.ts",128);
        stale=numberField(timing,"数据过期（秒）",spec.staleAfter??Math.min(604800,interval.value*3),1,604800);
        const expiryHint=label("p","pl-field-help","过期时间短于请求周期，点位将在下一次轮询前过期。");
        timing.append(expiryHint);
        function expiry(){
          if(staleAuto&&interval.validity.valid)stale.value=String(Math.min(604800,+interval.value*3));
          expiryHint.hidden=manual.checked||!stale.value||+stale.value>=+interval.value;
        }
        for(const type of ["input","change"]){
          interval.addEventListener(type,expiry);
          stale.addEventListener(type,()=>{staleAuto=false;expiry();});
        }
        manual.addEventListener("change",expiry);expiry();
        const helper=el("details","pl-http-sample"),sample=el("textarea"),options=el("div","pl-report-chips");
        sample.rows=4;sample.maxLength=65536;sample.spellcheck=false;sample.translate=false;
        sample.placeholder='{"data":[{"temperature":25.6,"running":true}]}';
        helper.append(label("summary","","从响应样例选择点位"));
        field(helper,"粘贴脱敏 JSON 样例",sample);
        helper.append(label("p","pl-field-help","样例仅在当前页面解析。点击数值或布尔字段即可添加点位。"),options);
        sample.addEventListener("input",()=>{
          options.replaceChildren();
          if(!sample.value.trim())return;
          function visit(value,path="",depth=0){
            if(depth>16||path.length>128||options.childElementCount>=128)return;
            if(value&&typeof value==="object"){
              for(const [key,v] of Object.entries(value)){
                if(!key||/[.\[\]]/.test(key))continue;
                visit(v,Array.isArray(value)?path+"["+key+"]":path?path+"."+key:key,depth+1);
              }
            }else if(path&&(Number.isFinite(value)||typeof value==="boolean")){
              const pick=el("button","pl-chip",path+" = "+value);pick.type="button";pick.translate=false;
              pick.onclick=()=>{
                const current=rows.flatMap(r=>r.maps.map(read=>read()));
                if(maps.some(read=>read().path===path))return;
                const empty=maps.find(read=>!read().path&&!read().key);
                if(!empty&&current.length>=32){note("最多配置 32 个响应点位",true);return;}
                const base=path.replace(/[^a-zA-Z0-9_]+/g,"_").replace(/^_+|_+$/g,"").slice(0,42)||"value";
                let k=base;
                for(let i=2;current.some(p=>p.key===k);i++)k=base+"_"+i;
                const p={key:k,name:k,path,type:typeof value==="boolean"?"bool":"float64"};
                if(empty)empty.fill(p);else addMapping(p);
                notify();
              };
              options.append(pick);
            }
          }
          try{visit(JSON.parse(sample.value));}catch{options.append(label("p","pl-field-help","请检查 JSON 样例"));return;}
          if(!options.childElementCount)options.append(label("p","pl-field-help","样例中没有可用的数值或布尔字段"));
        });
        card.append(label("h3","pl-report-title","响应点位"),helper,timing,mapping,button("添加点位",()=>{addMapping();notify();}));
        for(const p of (config.mappings||definition.points||[]).filter(m=>m.rule===key))addMapping(p);
        if(!maps.length)addMapping();
      }
      const actions=el("div","pl-actions");
      const row={key,result:actions,maps,read:()=>{
        const cached=!poll&&!manual.checked&&method.value==="POST"&&cache.checked;
        return {mode:poll?"poll":"push",key,enabled:enabled.checked,name:name.value,method:method.value,path:path.value.trim(),interval:+interval.value,manual:manual.checked,
          args:args(),query:query(),headers:headers(),checks:checks(),...(status.value?{status:+status.value}:{}),
          ...(method.value==="GET"?{}:{template:template.value}),
          ...(poll?{timePath:timePath.value.trim(),staleAfter:+stale.value,staleAuto}:{instanceId:spec.instanceId||"",points:selected(),onChange:!manual.checked&&change.checked,
            ...(targetId.value.trim()?{targetId:targetId.value.trim()}:{}),
            deadband:+deadband.value,missing:missing.value,cache:cached,idempotent:cached})};
      }};
      actions.append(button(poll?"预览并试读":"预览并试发",e=>test(e.currentTarget,"preview",row)),
        button("移除规则",()=>{rows.splice(rows.indexOf(row),1);card.remove();notify();}));
      card.append(actions);rows.push(row);refreshBody();
    }
    for(const r of config.reports||definition.operations||[])add({...r});
    rules.append(button("添加上报",()=>{add();notify();}),button("添加轮询",()=>{add({mode:"poll"});notify();}));
    function read(){
      checkDestination();
      for(const p of root.querySelectorAll('input[type="password"]')){
        if(p.required&&!p.value)throw Error(tr("请补齐平台认证凭据"));
      }
      return {baseUrl:base.value.trim(),auth:auth.value,username:auth.value==="basic"?username.value:"",
        password:auth.value==="none"?"":pass.value,clearPassword:clear.checked||auth.value==="none",secrets:secrets(),headers:headers(),allowPrivate:allowPrivate.checked,
        ...ca(),connectTimeoutMs:+conn.value,timeoutMs:+timeout.value,spoolMb:+spool.value,
        reports:rows.map(r=>r.read()),mappings:rows.flatMap(r=>r.maps.map(read=>read()))};
    }
    return read;
  }
  function buildHttpForm(draft={},taskId="",config={},continueConversation){
    const root=el("div","pl-native"),form=el("form"),meta=el("div","pl-native-grid");
    root.append(label("h2","pl-section-title","HTTP/HTTPS Client"),form);
    if(continueConversation)form.append(button("通过对话调整",continueConversation));
    const name=field(meta,"插件名称",input("text",draft.name||"HTTP/HTTPS Client"));name.required=true;
    const id=field(meta,"插件 ID",input("text",draft.id||"http-"+instanceCreateId().slice(0,12)));
    id.required=true;id.pattern="[a-z0-9][a-z0-9\\-]{0,63}";
    const version=field(meta,"版本",input("text",draft.version||"1.0.0"));version.required=true;
    const definition=()=>({protocol:"http-client",id:id.value,name:name.value,version:version.value});
    form.append(meta);
    const read=httpFields(form,config,{definition:draft,create:definition});
    const actions=el("div","pl-actions"),feedback=el("p","pl-field-help");
    const portable=()=>{
      const cfg=read();
      const operations=cfg.reports.map(({instanceId,targetId,...operation})=>operation);
      return {...definition(),operations,points:cfg.mappings};
    };
    actions.append(button("校验配置",e=>run(e.currentTarget,async()=>{
      if(!form.reportValidity())return;
      await request({action:"native.validate",definition:portable()});
      uiText(feedback,()=>tr("接口定义有效，请预览并试发以验证平台。"));
    })),button("保存并配置设备",e=>run(e.currentTarget,async()=>{
      if(!form.reportValidity())return;
      const cfg=read(),d=portable();
      const saved=await request({action:"native.save",taskId,definition:d});
      await refresh(true);createDraft=null;clearCreateDraft();
      editInstance(data.plugins.find(p=>p.id===saved.id)||d,null,cfg);
    }),true));
    form.append(actions,feedback);
    return root;
  }
  function resolveHttpIssue(node,r,retry){
    const dialog=el("dialog","pl-confirm"),title=label("h2","",retry?"重试这条异常消息？":"丢弃这条异常消息？");
    title.id="pl-http-issue-title";dialog.setAttribute("aria-labelledby",title.id);
    const desc=label("p","pl-muted",retry?"将按原消息 ID 和采样值重新投递。请先确认平台未入库或支持去重。":"仅丢弃当前这条消息，操作无法撤销。");
    const error=el("p","pl-error"),actions=el("div","pl-actions");
    let busy=false;
    const dismiss=()=>{if(!busy){dialog.close();dialog.remove();}};
    const cancel=button("取消",dismiss),confirm=button(retry?"确认重试":"确认丢弃",async()=>{
      busy=true;cancel.disabled=confirm.disabled=true;
      try{
        await request({action:"http.resolve",id:node.latest.id,rule:r.key,messageId:r.issueId,issueVersion:r.issueVersion,decision:retry?"retry":"discard",confirmed:true});
        busy=false;dismiss();await refresh(true);
      }catch(e){error.textContent=e.message;}
      finally{busy=false;cancel.disabled=confirm.disabled=false;}
    },true);
    if(!retry)confirm.classList.add("pl-destructive");
    actions.append(cancel,confirm);
    dialog.append(title,el("p","pl-confirm-name",(r.name||r.key)+" · "+r.issueId),desc,error,actions);
    dialog.oncancel=e=>{e.preventDefault();dismiss();};document.body.append(dialog);dialog.showModal();cancel.focus();
  }
  function httpStatus(node,sample){
    const results={waiting:"等待首次响应",connected:"连接成功",success:"请求成功",accepted:"平台已受理",failed:"请求失败",skipped:"跳过本次",cached:"已缓存",unknown:"结果不确定"};
    const time=ms=>ms?new Date(ms).toLocaleString(uiLocale()):"—";
    const rows=(sample.reports||[]).map(r=>[r.name||r.key,r.method,r.httpStatus||"—",
      tr(results[r.result]||r.result)+(r.error?" · "+tr(r.error):""),time(r.lastMs),time(r.successMs),time(r.nextMs),
      r.lastMs?r.elapsedMs+" ms":"—",r.sent+" / "+r.failed]);
    if(!node.reportBox){node.reportBox=el("div","pl-report-status");node.table.after(node.reportBox);}
    const issues=(sample.reports||[]).filter(r=>r.issueId);
    const sig=JSON.stringify([rows,sample.spool,issues,uiLocale()]);if(node.reportSignature===sig){
      if(node.raw.open)node.output.textContent=JSON.stringify(sample,null,2);
      return;
    }
    node.reportSignature=sig;
    const table=el("table","pl-channel-table"),head=el("thead"),titles=el("tr"),body=el("tbody");
    node.reportBox.style.overflowX="auto";
    for(const t of ["规则","请求方法","HTTP","结果","最近请求","最近成功","下次请求","耗时","成功 / 失败"])titles.append(label("th","",t));
    for(const values of rows){const row=el("tr");for(const v of values)row.append(el("td","",String(v)));body.append(row);}
    head.append(titles);table.append(head,body);
    node.reportBox.replaceChildren(label("h3","pl-report-title","接口请求"),table);
    if(sample.spool?.capacityBytes||sample.spool?.quarantined)node.reportBox.append(el("p","pl-field-help",spoolText(sample.spool,true)));
    for(const r of issues){
      const line=el("div","pl-actions");
      const why=[r.issueReason?tr(r.issueReason):"",r.issueStatus?"HTTP "+r.issueStatus:""].filter(Boolean).join(" · ")||tr("报文渲染失败");
      line.append(el("span","pl-field-help",[r.name||r.key,fill("异常消息 {n} 条",{n:r.rejected}),time(r.issueMs),why].join(" · ")),
        button("重试此条",()=>resolveHttpIssue(node,r,true)),button("丢弃此条",()=>resolveHttpIssue(node,r,false)));
      node.reportBox.append(line);
    }
    if(!sample.channels?.length){
      node.table.hidden=true;node.raw.hidden=false;
      if(node.output.parentNode!==node.raw)node.raw.append(node.output);
      if(node.raw.open)node.output.textContent=JSON.stringify(sample,null,2);
    }
  }
  function mqttReportsFields(parent,list,context){
    const group=el("fieldset","pl-mqtt-reports"),box=el("div","pl-points"),rows=[],summary=el("p","pl-field-help");
    group.append(label("legend","","数据上报"),label("p","pl-field-help","把网关上其他设备的点位发到平台：一台设备一条消息，消息格式完全按你写的模板。断线期间的消息存到磁盘，重连后补发，实时数据优先。"),box);
    parent.append(group);
    const spoolMb=()=>Number(group.closest("form")?.querySelector('[data-config-key="spoolMb"]')?.value)||64;
    function estimate(){
      const perDay=rows.reduce((sum,r)=>sum+r.perDay(),0),cap=spoolMb()*1048576;summary.hidden=!rows.length||!perDay;
      uiText(summary,()=>perDay?fill("断线时每天约产生 {size}，{cap} MB 缓存约可保存 {days} 天（按定时发送估算）",{size:reportBytes(perDay),cap:spoolMb(),days:cap/perDay>=10?Math.floor(cap/perDay):(cap/perDay).toFixed(1)}):"");
    }
    function add(report,catalog){
      if(rows.length>=16){note("每台设备最多 16 条上报",true);return;}
      const model=report.model?modelPkg(report.model)||{id:report.model,name:report.model,points:[]}:null;
      const instance=model?null:(data.instances||[]).find(i=>i.id===report.instanceId),pkg=model||instance&&data.plugins.find(p=>p.id===instance.plugin);
      const card=el("fieldset","pl-point pl-report"),grid=el("div","pl-native-grid"),source=el("p","pl-report-source");
      const legend=el("legend");uiText(legend,()=>model?model.name||model.id:instance?.name||tr("设备已删除"));
      uiText(source,()=>model?fill("整个型号 · {n} 台设备，每台一条消息",{n:modelDevices(model.id).length}):instance?(pkg?.name||pkg?.id||""):report.instanceId);
      const count=()=>model?Math.max(1,modelDevices(model.id).length):1;let shown=null,sampleRow=null;const device=()=>model?shown??=sampleDevice(model.id):null;
      card.append(legend,source,grid);
      const enabled=field(grid,"启用",input("checkbox"));enabled.checked=report.enabled!==false;
      const name=field(grid,"名称",input("text",report.name||instance?.name||""));name.maxLength=96;
      const topic=field(grid,"发布主题",input("text",report.topic||""));topic.required=true;topic.maxLength=256;topic.translate=false;
      const qos=field(grid,"QoS",select([["0","0"],["1","1"]],String(report.qos??1)));
      const retain=field(grid,"保留消息",input("checkbox"));retain.checked=!!report.retain;
      const interval=field(grid,"定时发送（秒）",input("number",report.interval??60));interval.min=1;interval.max=86400;interval.step=1;interval.required=true;
      const change=field(grid,"变化时立即发送",input("checkbox"));change.checked=!!report.onChange;
      const deadband=field(grid,"变化死区",input("number",report.deadband??0));deadband.min=0;deadband.step="any";
      grid.after(label("p","pl-field-help","变化死区对这条上报的所有数值点位生效：变化超过这个值才立即发送；开关量一变就发送。两次发送至少间隔 1 秒。"));
      const pointsBox=el("div","pl-report-points");card.append(label("p","pl-field-help","上报的点位"),pointsBox);
      const template=el("textarea");template.rows=6;template.maxLength=4096;template.translate=false;template.spellcheck=false;template.value=report.template||"";
      field(card,"消息模板",template);
      const chips=el("div","pl-report-chips"),problem=el("p","pl-field-help pl-report-problem"),where=el("p","pl-field-help"),preview=el("pre","pl-output pl-report-preview"),volume=el("p","pl-field-help");
      where.translate=preview.translate=false;card.append(chips,problem,label("p","pl-field-help","预览（当前读数）"),where,preview,volume);
      let automatic=!report.template,perDay=0,known=new Map(),keys=[...(report.points||[])];const checks=new Map();
      const selected=()=>keys.filter(k=>checks.get(k)?.checked);
      const suggested=()=>"{\n  "+['"ts": ${timestamp}',...selected().map(k=>JSON.stringify(k)+": ${"+k+"}")].join(",\n  ")+"\n}";
      function values(){
        const channels=(model?sampleRow:(data.runtime||[]).find(r=>r.id===report.instanceId))?.data?.channels||[],out={};
        for(const k of selected()){const c=channels.find(c=>c.key===k);out[k]=c&&c.value!==null&&c.value!==undefined&&(!c.quality||["good","uncertain"].includes(c.quality))?c.value:null;}
        return out;
      }
      function drawPoints(){
        pointsBox.replaceChildren();
        for(const k of keys){
          if(!checks.has(k)){const box=input("checkbox");box.checked=automatic&&!report.points?true:(report.points||[]).includes(k);checks.set(k,box);box.onchange=()=>{if(automatic)template.value=suggested();drawChips();check();};}
          const wrap=el("label","pl-report-point"),p=known.get(k);wrap.append(checks.get(k),el("span","",p?.name&&p.name!==k?p.name+" · "+k:k));pointsBox.append(wrap);
        }
      }
      function drawChips(){   // click to insert a placeholder where the cursor is
        chips.replaceChildren(label("span","pl-field-help","点击插入："));
        for(const k of [...selected(),...reportReserved,...(model?deviceFields:[])]){
          const chip=el("button","pl-chip","${"+k+"}");chip.type="button";chip.translate=false;if(known.get(k)?.name)chip.title=known.get(k).name;
          chip.onclick=()=>{const start=template.selectionStart??template.value.length,end=template.selectionEnd??start;template.setRangeText("${"+k+"}",start,end,"end");automatic=false;template.focus();check();template.dispatchEvent(new Event("input",{bubbles:true}));};
          chips.append(chip);
        }
      }
      let issue=null;
      function check(){
        const chosen=selected(),names=[...template.value.matchAll(/\$\{([^}]*)\}/g)].map(m=>m[1]);let text="";issue=null;
        if(!chosen.length)issue={key:"请至少选择一个点位"};
        else if(/\$\{(?![^}]*\})/.test(template.value))issue={key:"占位符缺少右花括号 }"};
        else{const bad=names.find(n=>!reportReserved.includes(n)&&!chosen.includes(n)&&!(model&&deviceFields.includes(n)));if(bad!==undefined)issue={key:"模板里的占位符不是所选点位：",extra:"${"+bad+"}"};}
        if(!issue&&model&&!namesDevice(topic.value))issue={key:"按型号上报的主题须能区分设备：带 ${deviceId}、${registration} 或 ${device}，例如 ${registration}/${unit}"};
        if(!issue)try{
          text=reportRender(template.value,values(),model?device():name.value.trim()||instance?.name||"",data.gateway||"gateway");
          const sample=reportRender(template.value,Object.fromEntries(chosen.map(k=>[k,1])),model?{name:"x",id:"x",registration:"x",unit:1}:"x","gw");if(/^\s*[{[]/.test(sample))JSON.parse(sample);
          if(new Blob([text]).size>8192)issue={key:"消息超过 8 KiB"};
        }catch(error){issue={key:error instanceof SyntaxError?"模板代入数值后不是有效 JSON":"模板里的占位符不是所选点位：",extra:error instanceof SyntaxError?"":"${"+error.message+"}"};}
        template.setCustomValidity(issue?tr(issue.key)+(issue.extra||""):"");problem.hidden=!issue;uiText(problem,()=>issue?tr(issue.key)+(issue.extra||""):"");
        preview.textContent=issue?"":text;preview.hidden=!!issue;
        uiText(where,()=>tr("发布到")+" "+(model?deviceTopic(topic.value.trim(),device()):topic.value.trim().replaceAll("${gateway}",data.gateway||"gateway"))+(model?" · "+fill("例如 {name}",{name:device().name}):""));
        perDay=count()*86400/Math.max(1,Number(interval.value)||60)*(new Blob([text||template.value]).size+topic.value.length+40);
        uiText(volume,()=>model?fill("{n} 台设备，每秒约 {rate} 条，定时发送每天约 {size}",{n:count(),rate:(count()/Math.max(1,Number(interval.value)||60)).toFixed(count()/Math.max(1,Number(interval.value)||60)>=10?0:1),size:reportBytes(perDay)}):fill("定时发送每天约 {size}",{size:reportBytes(perDay)}));deadband.disabled=!change.checked;estimate();
      }
      for(const control of [name,topic,interval])control.addEventListener("input",check);change.onchange=check;
      template.oninput=()=>{automatic=!template.value;if(automatic)template.value=suggested();check();};
      function learn(points){   // the device's catalog: names, and keys added since
        known=new Map(points.map(p=>[p.key,p]));for(const p of points)if(!keys.includes(p.key))keys.push(p.key);
        drawPoints();if(automatic)template.value=suggested();drawChips();check();
      }
      if(catalog)learn(catalog);else if(model){learn(model.points||[]);   // the sample device's readings fill the preview
        if(device().instanceId)request({action:"runtime",ids:[device().instanceId]}).then(r=>{sampleRow=r?.runtime?.[0]||null;if(card.isConnected)check();}).catch(()=>{});}else{drawPoints();drawChips();check();
        if(instance)request({action:"variables",instanceId:report.instanceId,limit:128}).then(r=>{if(card.isConnected)learn(r?.points||[]);}).catch(()=>{});}
      const row={perDay:()=>perDay,key:()=>report.key,read:()=>({key:report.key,name:name.value.trim(),...(model?{model:model.id}:{instanceId:report.instanceId}),points:selected(),topic:topic.value.trim(),qos:Number(qos.value),
        ...(retain.checked?{retain:true}:{}),interval:Number(interval.value),...(change.checked?{onChange:true,...(Number(deadband.value)>0?{deadband:Number(deadband.value)}:{})}:{}),
        ...(enabled.checked?{}:{enabled:false}),template:template.value})};
      rows.push(row);
      card.append(button("移除上报",()=>{rows.splice(rows.indexOf(row),1);card.remove();estimate();group.dispatchEvent(new Event("input",{bubbles:true}));}));box.append(card);
    }
    for(const report of list)add(report,null);
    group.append(button("添加上报",async()=>{
      const ref=await pickDevice([],{report:true,title:"选择要上报的设备",hint:"选择一台采集设备，它的点位会按你写的消息模板发到平台；一台设备一条消息。",
        filter:x=>x.instance.id!==context.instanceId&&deviceRef(x.instance,x.pkg).pointCount>0}).catch(pickerError);
      if(!ref)return;
      let points=[];try{points=(await request({action:"variables",instanceId:ref.instanceId,limit:128}))?.points||[];}catch(error){note(error.message,true);return;}
      const instance=(data.instances||[]).find(i=>i.id===ref.instanceId),pkg=data.plugins.find(p=>p.id===instance?.plugin);
      const base=(String(pkg?.id||"device").replace(/[^a-zA-Z0-9]+/g,"_").replace(/^_+|_+$/g,"")||"device").slice(0,40);let k=base;
      for(let i=2;rows.some(r=>r.key()===k);i++)k=base+"_"+i;
      add({key:k,name:instance?.name||ref.name,instanceId:ref.instanceId,topic:"gateway/${gateway}/"+k,qos:1,interval:60},points);
      group.dispatchEvent(new Event("input",{bubbles:true}));
    }),button("按型号添加上报",async()=>{
      const id=await pickModel({title:"选择要上报的型号",hint:"这个型号的全部设备各发一条消息，主题里用 ${registration}/${unit} 区分设备；设备增减时自动跟随。",filter:p=>(p.points||[]).length>0}).catch(pickerError);
      if(!id)return;
      const pkg=modelPkg(id),base=(String(id).replace(/[^a-zA-Z0-9]+/g,"_").replace(/^_+|_+$/g,"")||"model").slice(0,40);let k=base;
      for(let i=2;rows.some(r=>r.key()===k);i++)k=base+"_"+i;
      add({key:k,name:pkg?.name||id,model:id,topic:"gateway/${gateway}/"+k+"/${registration}/${unit}",qos:1,interval:60},null);
      group.dispatchEvent(new Event("input",{bubbles:true}));
    }),summary);
    group.closest("form")?.addEventListener("input",event=>{if(event.target?.dataset?.configKey==="spoolMb")estimate();});
    return ()=>rows.map(r=>r.read());
  }
  const controlReserved=["id","result","value","readback","reason","point","device","gateway","timestamp","time"];
  function setPath(target,path,value){   // the example command: data.value, values[0]
    const parts=path.match(/[^.[\]]+|\[\d+\]/g)||[];let at=target;
    parts.forEach((part,i)=>{const key=part.startsWith("[")?Number(part.slice(1,-1)):part;if(i===parts.length-1){at[key]=value;return;}if(at[key]===undefined)at[key]=parts[i+1].startsWith("[")?[]:{};at=at[key];});
    return target;
  }
  function mqttControlsFields(parent,list,context){
    const group=el("fieldset","pl-mqtt-reports pl-mqtt-controls"),box=el("div","pl-points"),rows=[];
    group.append(label("legend","","平台控制"),label("p","pl-field-help","订阅平台的控制主题，把命令里的值写到这里列出的点位，并在设备给出最终结果后回执一次。没加进规则的点位平台写不了；设备上一个写入没完成时回执 busy。"),box);
    parent.append(group);
    const gateway=()=>data.gateway||"gateway";
    function add(rule,catalog){
      if(rows.length>=32){note("每台设备最多 32 条控制规则",true);return;}
      const model=rule.model?modelPkg(rule.model)||{id:rule.model,name:rule.model,points:[]}:null;
      const instance=model?null:(data.instances||[]).find(i=>i.id===rule.instanceId),pkg=model||instance&&data.plugins.find(p=>p.id===instance.plugin);
      const card=el("fieldset","pl-point pl-report"),grid=el("div","pl-native-grid"),source=el("p","pl-report-source"),legend=el("legend");
      uiText(legend,()=>model?model.name||model.id:instance?.name||tr("设备已删除"));
      uiText(source,()=>model?fill("整个型号 · {n} 台设备，命令按注册包和站号找到设备",{n:modelDevices(model.id).length}):instance?(pkg?.name||pkg?.id||""):rule.instanceId);
      card.append(legend,source,grid);
      const device=()=>model?sampleDevice(model.id):{name:instance?.name||"",id:rule.instanceId,instanceId:rule.instanceId};
      let points=(catalog||(model?model.points:null)||[]).filter(p=>p.writable);if(!points.some(p=>p.key===rule.point))points=[...points,{key:rule.point,name:rule.point}];
      const enabled=field(grid,"启用",input("checkbox"));enabled.checked=rule.enabled!==false;
      const point=field(grid,"点位",select(points.map(p=>[p.key,(p.name&&p.name!==p.key?p.name+" · ":"")+p.key]),rule.point));
      const name=field(grid,"名称",input("text",rule.name||""));name.maxLength=96;
      const topic=field(grid,"控制主题",input("text",rule.topic||""));topic.required=true;topic.maxLength=256;topic.translate=false;
      const valuePath=field(grid,"值字段",input("text",rule.valuePath??rule.point));valuePath.maxLength=128;valuePath.translate=false;uiAttr(valuePath,"placeholder","留空表示整条消息就是值");
      const min=field(grid,"最小值（可选）",input("number",rule.min??""));min.step="any";
      const max=field(grid,"最大值（可选）",input("number",rule.max??""));max.step="any";
      const replyTopic=field(grid,"回执主题",input("text",rule.replyTopic??""));replyTopic.maxLength=256;replyTopic.translate=false;uiAttr(replyTopic,"placeholder","留空表示不回执");
      // Less common settings fold away; they open when one is in use.
      const more=el("details","pl-control-more"),moreGrid=el("div","pl-native-grid");more.append(label("summary","",model?"更多设置：匹配条件、请求号、命令有效期、QoS、设备字段":"更多设置：匹配条件、请求号、命令有效期、QoS"),moreGrid);grid.after(more);
      more.open=!!(rule.match||rule.timePath||rule.maxAgeSeconds||rule.acceptRetained||(rule.idPath&&rule.idPath!=="id")||rule.qos===0||rule.replyQos===0);
      const qos=field(moreGrid,"QoS",select([["0","0"],["1","1"]],String(rule.qos??1)));
      const matchPath=field(moreGrid,"匹配字段（可选）",input("text",rule.match?.path||""));matchPath.maxLength=128;matchPath.translate=false;
      const matchValue=field(moreGrid,"要等于",input("text",rule.match?String(rule.match.equals):""));matchValue.maxLength=128;matchValue.translate=false;
      const idPath=field(moreGrid,"请求号字段",input("text",rule.idPath??"id"));idPath.maxLength=128;idPath.translate=false;
      const timePath=field(moreGrid,"时间字段（可选）",input("text",rule.timePath||""));timePath.maxLength=128;timePath.translate=false;
      const maxAge=field(moreGrid,"命令有效期（秒）",input("number",rule.maxAgeSeconds??0));maxAge.min=0;maxAge.max=86400;maxAge.step=1;
      const retained=field(moreGrid,"执行保留消息",input("checkbox"));retained.checked=!!rule.acceptRetained;
      const replyQos=field(moreGrid,"回执 QoS",select([["0","0"],["1","1"]],String(rule.replyQos??1)));
      const regPath=model?field(moreGrid,"注册包字段（可选）",input("text",rule.devicePaths?.registration||"")):null,unitPath=model?field(moreGrid,"站号字段（可选）",input("text",rule.devicePaths?.unit||"")):null;
      for(const f of [regPath,unitPath])if(f){f.maxLength=128;f.translate=false;}
      if(model){more.open=more.open||!!rule.devicePaths;more.append(label("p","pl-field-help","平台把设备写在消息里时，填写注册包和站号所在的字段；控制主题里有 ${registration}、${unit} 时可以不填。"));}
      more.append(label("p","pl-field-help","匹配条件用于多个点位共用一个主题：消息里这个字段等于设定值时才执行。有效期为 0 时不检查时间；大于 0 时，命令里时间字段（毫秒或秒）早于这个时间就不执行，回执 expired。保留消息默认不执行，免得重连后重复执行旧命令。"));
      more.addEventListener("invalid",()=>{more.open=true;},true);
      const template=el("textarea");template.rows=4;template.maxLength=4096;template.translate=false;template.spellcheck=false;template.value=rule.replyTemplate||"";field(card,"回执模板",template);
      const chips=el("div","pl-report-chips"),problem=el("p","pl-field-help pl-report-problem"),example=el("pre","pl-output pl-report-preview"),answer=el("pre","pl-output pl-report-preview");
      example.translate=answer.translate=false;card.append(chips,problem,label("p","pl-field-help","平台发这样的命令："),example,label("p","pl-field-help","网关这样回执（执行成功时）："),answer);
      chips.append(label("span","pl-field-help","点击插入："));
      for(const k of [...controlReserved,...(model?deviceFields:[])]){const chip=el("button","pl-chip","${"+k+"}");chip.type="button";chip.translate=false;
        chip.onclick=()=>{const start=template.selectionStart??template.value.length,end=template.selectionEnd??start;template.setRangeText("${"+k+"}",start,end,"end");template.focus();check();};chips.append(chip);}
      const selected=()=>points.find(p=>p.key===point.value)||{key:point.value};
      const boolean=()=>selected().type==="bool";
      function sample(){
        const current=(data.runtime||[]).find(r=>r.id===device().instanceId)?.data?.channels?.find(c=>c.key===point.value)?.value;
        if(boolean())return typeof current==="boolean"?!current:true;
        const lo=min.value===""?null:Number(min.value),hi=max.value===""?null:Number(max.value);
        return lo!==null&&hi!==null?Math.round((lo+hi)/2*100)/100:Number.isFinite(current)?current:1;
      }
      let issue=null;
      function check(){
        issue=null;min.disabled=max.disabled=boolean();
        const names=[...template.value.matchAll(/\$\{([^}]*)\}/g)].map(m=>m[1]),bad=names.find(n=>!controlReserved.includes(n)&&!(model&&deviceFields.includes(n)));
        if(min.value!==""&&max.value!==""&&Number(min.value)>Number(max.value))issue={key:"最小值不能大于最大值"};
        else if(Number(maxAge.value)>0&&!timePath.value.trim())issue={key:"设置命令有效期时须填写时间字段"};
        else if((matchPath.value.trim()==="")!==(matchValue.value===""))issue={key:"匹配条件须同时填写字段和要等于的值"};
        else if(replyTopic.value.trim()&&!template.value.trim())issue={key:"请填写回执模板"};
        else if(bad!==undefined)issue={key:"回执模板里的占位符无效：",extra:"${"+bad+"}"};
        else if(model&&!hasDevicePlaceholder(topic.value)&&!regPath.value.trim()&&!unitPath.value.trim())issue={key:"按型号控制须在控制主题里放设备占位符，或填写设备所在的消息字段"};
        else if(model&&topic.value.split("/").some(level=>hasDevicePlaceholder(level)&&!/^\$\{(device|deviceId|registration|unit)\}$/.test(level)))issue={key:"设备占位符须单独占一级主题，例如 …/${registration}/${unit}/set"};
        const value=sample(),now=Date.now(),idKey=idPath.value.trim()||"id";let command;
        const d=device();
        if(valuePath.value.trim()){command={};setPath(command,idKey,"c1");if(matchPath.value.trim())setPath(command,matchPath.value.trim(),matchValue.value);
          if(regPath?.value.trim())setPath(command,regPath.value.trim(),d.registration);if(unitPath?.value.trim())setPath(command,unitPath.value.trim(),d.unit);
          setPath(command,valuePath.value.trim(),value);if(timePath.value.trim())setPath(command,timePath.value.trim(),now);command=JSON.stringify(command);}
        else command=String(value);
        const topicText=model?deviceTopic(topic.value.trim(),d):topic.value.trim().replaceAll("${gateway}",gateway());
        example.textContent=topicText+"\n"+command;
        let reply="";
        if(!issue&&replyTopic.value.trim())try{
          const texts={id:"c1",result:"ok",reason:"",point:point.value,device:d.name,gateway:gateway(),time:new Date(now).toISOString(),...(model?{deviceId:d.id,registration:d.registration,unit:String(d.unit)}:{})},literals={value:String(value),readback:String(value),timestamp:String(now)};
          const render=(t)=>t.replace(/\$\{([^}]*)\}/g,(m,k)=>Object.hasOwn(texts,k)?JSON.stringify(texts[k]).slice(1,-1):literals[k]);
          reply=render(template.value);
          if(/^\s*[{[]/.test(template.value)){const sampleText=template.value.replace(/\$\{([^}]*)\}/g,(m,k)=>Object.hasOwn(texts,k)&&k!=="unit"?"x":"1");JSON.parse(sampleText);}
        }catch{issue={key:"回执模板代入数值后不是有效 JSON"};}
        answer.textContent=replyTopic.value.trim()?(model?deviceTopic(replyTopic.value.trim(),d):replyTopic.value.trim().replaceAll("${gateway}",gateway()))+"\n"+reply:tr("（不回执）");
        const message=()=>issue?tr(issue.key)+(issue.extra||""):"";
        template.setCustomValidity(message());problem.hidden=!issue;uiText(problem,message);
      }
      point.onchange=()=>{const p=selected();if(!name.dataset.edited)name.value=p.name||p.key;if(!valuePath.dataset.edited)valuePath.value=p.key;check();};
      name.oninput=()=>{name.dataset.edited="1";};valuePath.addEventListener("input",()=>{valuePath.dataset.edited="1";});
      for(const control of [topic,valuePath,matchPath,matchValue,min,max,idPath,timePath,maxAge,replyTopic,template,regPath,unitPath].filter(Boolean))control.addEventListener("input",check);
      const paths=()=>model&&(regPath.value.trim()||unitPath.value.trim())?{devicePaths:{...(regPath.value.trim()?{registration:regPath.value.trim()}:{}),...(unitPath.value.trim()?{unit:unitPath.value.trim()}:{})}}:{};
      const row={key:()=>rule.key,read:()=>({key:rule.key,name:name.value.trim(),...(model?{model:model.id}:{instanceId:rule.instanceId}),point:point.value,topic:topic.value.trim(),qos:Number(qos.value),...paths(),
        valuePath:valuePath.value.trim(),...(matchPath.value.trim()?{match:{path:matchPath.value.trim(),equals:/^-?\d+(\.\d+)?$/.test(matchValue.value)?Number(matchValue.value):matchValue.value==="true"||matchValue.value==="false"?matchValue.value==="true":matchValue.value}}:{}),
        ...(min.value!==""&&!boolean()?{min:Number(min.value)}:{}),...(max.value!==""&&!boolean()?{max:Number(max.value)}:{}),idPath:idPath.value.trim()||"id",
        ...(timePath.value.trim()?{timePath:timePath.value.trim()}:{}),...(Number(maxAge.value)>0?{maxAgeSeconds:Number(maxAge.value)}:{}),...(retained.checked?{acceptRetained:true}:{}),
        replyTopic:replyTopic.value.trim(),replyQos:Number(replyQos.value),...(replyTopic.value.trim()?{replyTemplate:template.value}:{}),...(enabled.checked?{}:{enabled:false})})};
      rows.push(row);check();
      if(!catalog&&!model&&instance)request({action:"variables",instanceId:rule.instanceId,limit:128}).then(r=>{
        if(!card.isConnected)return;const keep=point.value;points=(r?.points||[]).filter(p=>p.writable);if(!points.some(p=>p.key===keep))points.push({key:keep,name:keep});
        point.replaceChildren(...points.map(p=>{const o=el("option");o.value=p.key;o.textContent=(p.name&&p.name!==p.key?p.name+" · ":"")+p.key;return o;}));point.value=keep;check();
      }).catch(()=>{});
      card.append(button("移除控制",()=>{rows.splice(rows.indexOf(row),1);card.remove();group.dispatchEvent(new Event("input",{bubbles:true}));}));box.append(card);
    }
    for(const rule of list)add(rule,null);
    group.append(button("添加控制",async()=>{
      const ref=await pickDevice([],{report:true,title:"选择要控制的设备",hint:"只列出有开放写入点位的设备。加入后，平台可以通过命令写这个点位。",
        filter:x=>x.instance.id!==context.instanceId&&(x.pkg.points||[]).some(p=>p.writable)}).catch(pickerError);
      if(!ref)return;
      let points=[];try{points=(await request({action:"variables",instanceId:ref.instanceId,limit:128}))?.points||[];}catch(error){note(error.message,true);return;}
      const writable=points.filter(p=>p.writable);if(!writable.length){note("这台设备没有开放写入的点位",true);return;}
      const instance=(data.instances||[]).find(i=>i.id===ref.instanceId),pkg=data.plugins.find(p=>p.id===instance?.plugin);
      const base=(String(pkg?.id||"device").replace(/[^a-zA-Z0-9]+/g,"_").replace(/^_+|_+$/g,"")||"device").slice(0,32),p=writable[0];let k=base+"_"+p.key;
      for(let i=2;rows.some(r=>r.key()===k);i++)k=base+"_"+p.key+"_"+i;
      add({key:k.slice(0,48),name:p.name||p.key,instanceId:ref.instanceId,point:p.key,topic:"gateway/${gateway}/"+base+"/set",qos:1,valuePath:p.key,idPath:"id",
        replyTopic:"gateway/${gateway}/"+base+"/reply",replyQos:1,replyTemplate:'{"id": "${id}", "point": "${point}", "result": "${result}", "reason": "${reason}", "value": ${value}, "readback": ${readback}, "time": "${time}"}'},points);
      group.dispatchEvent(new Event("input",{bubbles:true}));
    }),button("按型号添加控制",async()=>{
      const id=await pickModel({title:"选择要控制的型号",hint:"只列出有开放写入点位的型号。平台在主题里用注册包和站号指明设备，一条规则覆盖整个型号。",filter:p=>(p.points||[]).some(x=>x.writable)}).catch(pickerError);
      if(!id)return;
      const pkg=modelPkg(id),p=(pkg?.points||[]).find(x=>x.writable),base=(String(id).replace(/[^a-zA-Z0-9]+/g,"_").replace(/^_+|_+$/g,"")||"model").slice(0,32);
      let k=base+"_"+p.key;for(let i=2;rows.some(r=>r.key()===k);i++)k=base+"_"+p.key+"_"+i;
      add({key:k.slice(0,48),name:p.name||p.key,model:id,point:p.key,topic:"gateway/${gateway}/"+base+"/${registration}/${unit}/set",qos:1,valuePath:p.key,idPath:"id",
        replyTopic:"gateway/${gateway}/"+base+"/${registration}/${unit}/reply",replyQos:1,replyTemplate:'{"id": "${id}", "registration": "${registration}", "unit": ${unit}, "point": "${point}", "result": "${result}", "reason": "${reason}", "value": ${value}, "readback": ${readback}, "time": "${time}"}'},null);
      group.dispatchEvent(new Event("input",{bubbles:true}));
    }));
    return ()=>rows.map(r=>r.read());
  }
  function mqttWillFields(parent,value={}) {
    const group=el("fieldset","pl-mqtt-will"),body=el("div","pl-native-grid");
    group.append(label("legend","","异常离线通知（遗嘱）"));parent.append(group);
    const enabled=field(group,"启用异常离线通知",input("checkbox"));enabled.checked=!!value.enabled;
    group.append(label("p","pl-field-help","连接异常断开时由 Broker 发布；正常停止不发送。验证连接时不注册遗嘱。"),body);
    const topic=field(body,"遗嘱主题",input("text",value.topic||""));topic.maxLength=256;
    const encoding=field(body,"消息编码",select([["utf8","文本"],["base64","二进制（Base64）"]],value.encoding||"utf8"));
    const payload=el("textarea");payload.rows=3;payload.value=value.payload||"";field(body,"遗嘱消息",payload);
    const qos=field(body,"QoS",select([["0","0"],["1","1"]],String(value.qos??0)));
    const retain=field(body,"保留消息",input("checkbox"));retain.checked=!!value.retain;
    function validate(){
      topic.setCustomValidity("");payload.setCustomValidity("");payload.maxLength=encoding.value==="base64"?10924:8192;
      if(!enabled.checked)return;
      if(!topic.value||/[+#\u0000]/.test(topic.value)||new Blob([topic.value]).size>256)topic.setCustomValidity(tr("请填写不含通配符且不超过 256 字节的遗嘱主题"));
      if(encoding.value==="base64"){
        try{const decoded=atob(payload.value);if(decoded.length>8192||btoa(decoded)!==payload.value)throw new Error();}
        catch{payload.setCustomValidity(tr("请填写规范 Base64，解码后最多 8 KiB"));}
      }else if(new Blob([payload.value]).size>8192)payload.setCustomValidity(tr("遗嘱消息最多 8 KiB"));
    }
    function sync(){body.hidden=!enabled.checked;for(const c of [topic,encoding,payload,qos,retain])c.disabled=!enabled.checked;topic.required=enabled.checked;validate();}
    enabled.onchange=sync;encoding.onchange=validate;topic.oninput=payload.oninput=validate;sync();
    return ()=>enabled.checked?{enabled:true,topic:topic.value,payload:payload.value,encoding:encoding.value,qos:Number(qos.value),retain:retain.checked}:{enabled:false};
  }
  function schemaFields(parent,schema,value={},path=[],context={}) {
    if(!path.length&&(schema?.format==="http-client"||context.definition?.protocol==="http-client"))return httpFields(parent,value,context);
    const getters=[],conditions=[],disabled=new WeakMap();let advanced=null;
    for(const [key,spec] of Object.entries(schema.properties || {})){
      if(["__proto__","constructor","prototype"].includes(key))continue;
      if(spec.visibleWhen){
        const group=el("div","pl-conditional-fields"),plain={...spec};delete plain.visibleWhen;parent.append(group);
        const read=schemaFields(group,{properties:{[key]:plain},required:(schema.required||[]).includes(key)?[key]:[]},value,path,context);
        conditions.push(()=>{
          const rule=spec.visibleWhen,controller=getters.find(([name])=>name===rule.key);
          const selected=controller?controller[1]():value?.[rule.key]??schema.properties?.[rule.key]?.default;
          const hidden=!rule.values?.includes(selected);group.hidden=hidden;
          for(const control of group.querySelectorAll("input,select,textarea,button")){
            if(hidden){if(!disabled.has(control))disabled.set(control,control.disabled);control.disabled=true;}
            else if(disabled.has(control)){control.disabled=disabled.get(control);disabled.delete(control);}
          }
        });
        getters.push([key,()=>group.hidden?(Object.hasOwn(spec,"hiddenValue")?spec.hiddenValue:value?.[key]):read()[key]]);continue;
      }
      const current=spec.writeOnly?undefined:value?.[key] ?? spec.default, title=spec.title || key;
      if(context.confirmation&&spec.enum?.length===1&&Object.hasOwn(spec,"default")){getters.push([key,()=>spec.enum[0]]);continue;}
      if(context.confirmation&&["modbus-mappings","ua-mappings"].includes(spec.format)){
        const detail=el("details","pl-task-mappings"),body=el("div","pl-task-mappings-body"),title=spec.format==="modbus-mappings"?"寄存器映射":"业务节点";
        let count=(current||[]).length,built=false,read=()=>JSON.parse(JSON.stringify(current||[]));
        const summary=label("summary","",()=>tr(title)+" · "+count);detail.append(summary,body);parent.append(detail);
        detail.ontoggle=()=>{if(!detail.open||built)return;built=true;read=(spec.format==="modbus-mappings"?modbusMappingsFields:uaMappingsFields)(body,current||[],context.instanceId);};
        detail.addEventListener("invalid",event=>{for(let node=event.target.parentElement;node;node=node.parentElement)if(node.tagName==="DETAILS")node.open=true;},true);
        body.addEventListener("input",()=>{count=body.querySelectorAll(".pl-point").length;uiText(summary,()=>tr(title)+" · "+count);});
        if(spec.format==="ua-mappings")body.addEventListener("click",event=>{if(event.target.closest("button"))body.dispatchEvent(new Event("input",{bubbles:true}));});
        getters.push([key,()=>read()]);continue;
      }
      if(spec.format==="dialin-bytes"){getters.push([key,dialinBytesField(parent,title,current,(schema.required||[]).includes(key),key==="heartbeat"?64:256)]);continue;}
      if(spec.format==="broker-accounts"){getters.push([key,brokerAccountsFields(parent,current||[])]);continue;}
      if(spec.format==="modbus-mappings"){getters.push([key,modbusMappingsFields(parent,current||[],context.instanceId)]);continue;}
      if(spec.format==="ua-trust"){getters.push([key,uaTrustFields(parent,current||[])]);continue;}
      if(spec.format==="ua-mappings"){getters.push([key,uaMappingsFields(parent,current||[],context.instanceId)]);continue;}
      if(spec.format==="mqtt-will"){getters.push([key,mqttWillFields(parent,current||{})]);continue;}
      if(spec.format==="mqtt-controls"){getters.push([key,Object.hasOwn(context,"instanceId")?mqttControlsFields(parent,current||[],context):()=>current]);continue;}   // device configuration only
      if(spec.format==="mqtt-reports"){getters.push([key,Object.hasOwn(context,"instanceId")?mqttReportsFields(parent,current||[],context):()=>current]);continue;}   // device configuration only
      if(spec.type==="object"&&spec.properties){
        const group=el("fieldset");group.append(el("legend","",title));parent.append(group);
        const read=schemaFields(group,spec,current||{},[...path,key],context);getters.push([key,read]);continue;
      }
      let fieldParent=parent;
      if(spec.advanced){if(!advanced){advanced=el("details");advanced.append(label("summary","","高级连接设置"));parent.append(advanced);}fieldParent=advanced;}
      let control,read;
      const transport=value?.transport ?? schema.properties?.transport?.default;
      const serialPath=spec.format==="serial-port" || (path.length===2&&path[0]==="channels"&&key==="path"&&
        (transport==="serial"||schema.properties?.transport?.enum?.includes("serial")));
      if(spec.format==="cidr-list"){
        control=el("textarea");control.rows=3;control.value=(current||[]).join("\n");control.maxLength=512;read=()=>control.value.split(/[\n,]+/).map(s=>s.trim()).filter(Boolean);
      }else if(serialPath){control=serialSelect(current??"",spec.enum);read=()=>control.value||undefined;
      }else if(Array.isArray(spec.enum)){
        const choices=spec.enum.filter(v=>!(key==="securityPolicy"&&spec.hiddenValue==="None"&&v==="None"));
        control=select(choices.map((v,i)=>[String(i),spec.enumNames?.[spec.enum.indexOf(v)]||String(v)]),String(Math.max(0,choices.indexOf(current))));read=()=>choices[Number(control.value)];
      }else if(spec.type==="boolean"){control=input("checkbox");control.checked=!!current;read=()=>control.checked;
      }else if(["certificate-pem","private-key-pem","multiline"].includes(spec.format)){
        control=el("textarea");control.rows=5;control.value=current||"";if(spec.maxLength)control.maxLength=spec.maxLength;
        read=()=>control.value||undefined;
      }else if(spec.type==="object"||spec.type==="array"){
        control=el("textarea");control.rows=4;control.value=JSON.stringify(current ?? (spec.type==="array"?[]:{}),null,2);read=()=>JSON.parse(control.value);
      }else{control=input(spec.type==="number"||spec.type==="integer"?"number":spec.format==="password"?"password":"text",current??"");
        if(control.type==="number"){control.step=spec.type==="integer"?"1":"any";if(spec.minimum!==undefined)control.min=spec.minimum;if(spec.maximum!==undefined)control.max=spec.maximum;}
        if(spec.maxLength)control.maxLength=spec.maxLength;
        if(key==="meterAddress"){control.inputMode="numeric";control.pattern="[0-9]{1,12}";}
        if(spec.writeOnly)control.autocomplete="new-password";
        read=()=>control.value===""&&(!control.required||spec.writeOnly)?undefined:control.type==="number"?Number(control.value):control.value;
      }
      control.dataset.configKey=[...path,key].join(".");
      control.required=spec.type!=="boolean"&&((schema.required || []).includes(key)||!!spec.requiredWhenVisible);field(fieldParent,serialPath?"串口（COM 口）":title,control);
      if(spec.mqttPort){control.dataset.mqttPort="true";control.dataset.configuredPort=String(value?.[key]!==undefined);}
      if(spec.format==="certificate-pem"||spec.format==="private-key-pem"){
        const privateKey=spec.format==="private-key-pem",file=input("file");file.accept=privateKey?".pem,.key":".pem,.crt,.cer";const picker=filePicker(file,privateKey?"导入私钥":"导入证书");parent.append(picker.node);
        file.onchange=async()=>{const chosen=file.files?.[0];if(!chosen)return;try{
          if(chosen.size>(spec.maxLength||16384))throw new Error(tr("证书文件超过允许大小"));
          const pem=await chosen.text();if(privateKey?!/^-----BEGIN (RSA )?PRIVATE KEY-----/.test(pem.trim()):!pem.trim().startsWith("-----BEGIN CERTIFICATE-----"))throw new Error(tr(privateKey?"请选择未加密的 PEM 私钥文件":"请选择 PEM 格式的证书文件"));
          control.value=pem;control.dispatchEvent(new Event("input",{bubbles:true}));picker.update();
        }catch(error){note(error.message,true);}};
      }
      if(spec.writeOnly&&value?.passwordSet)parent.append(label("p","pl-field-help","密码已保存，留空保留；更换时输入新密码。"));
      if(spec.format==="private-key-pem"){
        control.autocomplete="off";control.required=!value?.privateKeySet;
        if(value?.privateKeySet)parent.append(label("p","pl-field-help","私钥已保存，留空保留；更换时导入新私钥。"));
      }
      if(serialPath)serialHint(parent);
      if(spec.description)fieldParent.append(label("p","pl-field-help",spec.description));getters.push([key,read]);
    }
    let previousSecurity=value?.transportSecurity??schema.properties?.transportSecurity?.default,first=true;
    const sync=()=>{
      for(const condition of conditions)condition();
      const security=getters.find(([key])=>key==="transportSecurity");
      if(security){
        const selected=security[1](),port=selected==="none"?1883:8883,previousPort=previousSecurity==="none"?1883:8883;
        for(const control of parent.querySelectorAll("[data-mqtt-port]"))
          if((first&&control.dataset.configuredPort==="false")||(!first&&selected!==previousSecurity&&Number(control.value)===previousPort))control.value=String(port);
        previousSecurity=selected;
      }
      first=false;
    };
    parent.addEventListener("change",sync);sync();
    return ()=>{const result={...value};for(const [key,read] of getters){const v=read();if(v===undefined)delete result[key];else result[key]=v;}return result;};
  }
  // Modbus RTU dial-in (docs/94): bytes fields, the paged device table, port status, import and export.
  const runtimeBatchSize=200;
  const largeFleet=()=>(data.instances||[]).length>runtimeBatchSize;
  const runtimeWanted=()=>[...runtimeNodes.keys()];
  const pendingRuntime=new Set();
  let runtimeLoading=false;
  let runtimeTimer=null,dialinView=null,dialinQuery={plugin:"",q:"",state:"",offset:0};
  async function refreshRuntime(ids){
    const epoch=store.authEpoch, revision=serial;
    const fresh=new Map();
    for(let at=0;at<ids.length;at+=runtimeBatchSize){
      const batch=ids.slice(at,at+runtimeBatchSize).filter(id=>runtimeNodes.has(id));
      if(!batch.length)continue;
      const reply=await request({action:"runtime",ids:batch});
      if(epoch!==store.authEpoch||page.hidden)return;
      if(revision!==serial){queueRuntime(ids);return;}
      for(const row of reply.runtime||[])fresh.set(row.id,row);
    }
    const rows=new Map(data.runtime.map(row=>[row.id,row]));
    for(const [id,row] of fresh)if(runtimeNodes.has(id))rows.set(id,row);
    data.runtime=[...rows.values()];updateRuntime();
  }
  function queueRuntime(ids){
    for(const id of ids)if(runtimeNodes.has(id))pendingRuntime.add(id);
    if(runtimeTimer||runtimeLoading||!pendingRuntime.size)return;
    runtimeTimer=setTimeout(async()=>{
      runtimeTimer=null;
      if(page.hidden||document.hidden){pendingRuntime.clear();return;}
      const ids=[...pendingRuntime];pendingRuntime.clear();
      runtimeLoading=true;
      try{await refreshRuntime(ids);}catch(_){/* the next event or catalog refresh retries */}
      finally{runtimeLoading=false;queueRuntime([]);}
    },300);
  }
  function dialinBytes(value){   // bytes of "hex:44 45" or of the text; -1 when the hex is broken
    if(value.startsWith("hex:")){const hex=value.slice(4).replace(/\s+/g,"");return /^([0-9a-fA-F]{2})*$/.test(hex)?hex.length/2:-1;}
    return new TextEncoder().encode(value).length;
  }
  function dialinBytesField(parent,title,current,required,max){
    const text=String(current||""),row=el("div","pl-dialin-bytes"),mode=select([["text","文本"],["hex","十六进制"]],text.startsWith("hex:")?"hex":"text");
    const control=input("text",text.replace(/^hex:/,"")),count=el("p","pl-field-help");control.maxLength=max*3+8;control.required=required;control.spellcheck=false;control.autocomplete="off";
    uiAttr(mode,"aria-label","字节格式");row.append(mode,control);field(parent,title,row);parent.append(count);
    const value=()=>control.value===""?"":mode.value==="hex"?"hex:"+control.value.trim().toUpperCase().replace(/\s+/g," "):control.value;
    const check=()=>{const v=value(),n=v?dialinBytes(v):0;
      control.setCustomValidity(n<0?tr("十六进制要成对填写，例如 44 45 56"):n>max?fill("最长 {max} 字节",{max}):"");
      uiText(count,()=>n>0?fill("{n} 字节",{n}):"");};
    mode.onchange=()=>{
      if(mode.value==="hex")control.value=Array.from(new TextEncoder().encode(control.value),b=>b.toString(16).padStart(2,"0").toUpperCase()).join(" ");
      else{const hex=control.value.replace(/\s+/g,"");
        try{if(!/^([0-9a-fA-F]{2})*$/.test(hex))throw 0;control.value=new TextDecoder("utf-8",{fatal:true}).decode(new Uint8Array(hex.match(/../g)?.map(h=>parseInt(h,16))||[]));}
        catch{mode.value="hex";note("这些字节不是文本，请保持十六进制",true);}}
      check();};
    control.oninput=check;check();
    return ()=>value()||undefined;
  }
  const dialinState={online:"在线",offline:"离线",never:"从未连入",disabled:"已停用"};
  function ago(ms){const s=Math.max(0,Math.round((Date.now()-ms)/1000));
    return s<60?fill("{n} 秒",{n:s}):s<3600?fill("{n} 分钟",{n:Math.floor(s/60)}):s<86400?fill("{n} 小时",{n:Math.floor(s/3600)}):fill("{n} 天",{n:Math.floor(s/86400)});}
  function dialinLine(runtime){
    const c=runtime?.data?.connection;if(!c)return runtime?.error||tr("等待设备连入");
    if(c.portError)return c.portError;
    if(c.state==="online")return [tr("已连入")+" "+c.peer,tr("连入")+" "+ago(c.sinceMs),...(c.heartbeatMs?[tr("最近心跳")+" "+ago(c.heartbeatMs)]:[]),...(runtime.error?[runtime.error]:[])].join(" · ");
    return runtime.error||tr("等待设备连入");
  }
  function dialinSection(root,pkg){
    if(dialinQuery.plugin!==pkg.id)dialinQuery={plugin:pkg.id,q:"",state:"",offset:0};
    const box=el("section","pl-dialin"),ports=el("div","pl-dialin-ports"),bar=el("div","pl-dialin-bar"),search=input("search"),find=el("div","pl-search pl-dialin-search");
    const states=[["","全部","all"],["online","在线","online"],["offline","离线","offline"],["never","从未连入","never"],["disabled","已停用","disabled"]];
    const filter=select(states.map(([v,t])=>[v,t]),dialinQuery.state);
    search.maxLength=120;search.value=dialinQuery.q;uiAttr(search,"placeholder","搜索名称、注册包或站号");uiAttr(search,"aria-label","搜索名称、注册包或站号");uiAttr(filter,"aria-label","按状态筛选");
    const tools=el("div","pl-actions");tools.append(button("批量导入",()=>showDialinImport(pkg)),button("导出 CSV",()=>exportDialin(pkg)),
      button("记录历史",()=>previewHistory(true)),button("停止记录",()=>previewHistory(false)));
    find.append(icon("search"),search);bar.append(find,filter,tools);
    const table=el("table","pl-channel-table pl-dialin-table"),status=el("p","pl-muted pl-dialin-status"),pager=el("div","pl-actions pl-dialin-pager");status.setAttribute("role","status");
    box.append(ports,bar,table,status,pager);root.append(box);
    let typing=null,waiting=null,last=0,listRevision=0,previewRevision=0,loading=false;
    function previewHistory(on){
      const revision=++previewRevision;
      const scope={action:"instances.history",plugin:pkg.id,q:dialinQuery.q,state:dialinQuery.state,enabled:on};
      return historyBatch(pkg,scope,()=>revision===previewRevision&&box.isConnected&&!page.hidden&&!editor.hidden);
    }
    async function load(quiet=false){
      if(!box.isConnected||(quiet&&loading))return;
      const revision=++listRevision, {q,state,offset}=dialinQuery;
      loading=true;
      last=Date.now();
      let page,stats;
      try{
        [page,stats]=await Promise.all([request({action:"instances.query",plugin:pkg.id,q,state,offset,limit:50}),request({action:"dialin.status"})]);
      }catch(error){
        if(!quiet&&box.isConnected&&revision===listRevision)note(error.message,true);
        return;
      }finally{if(revision===listRevision)loading=false;}
      if(!box.isConnected||revision!==listRevision)return;
      const used=new Set(data.instances.filter(i=>i.plugin===pkg.id).map(i=>i.config?.channels?.device?.port));
      ports.replaceChildren(...(stats.ports||[]).filter(p=>used.has(p.port)).map(portCard));
      states.forEach(([,t,k],i)=>uiText(filter.options[i],()=>tr(t)+" · "+(page.counts?.[k]??0)));
      const head=el("tr");for(const t of ["名称","状态","站号","注册包","最近数据"])head.append(label("th","",t));
      const rows=page.rows.map(r=>{
        const tr_=el("tr","pl-dialin-row"),open=el("button","pl-link",r.name);open.type="button";open.onclick=()=>showDialinDevice(pkg,r.id);
        const name=el("td");name.append(open);if(r.history)name.append(label("span","pl-dialin-detail","记录历史"));
        const state=el("td"),detail=r.state==="online"?r.peer+(r.error?" · "+r.error:""):r.state==="offline"&&r.sinceMs?ago(r.sinceMs):"";
        state.append(el("span","",tr(dialinState[r.state]||r.state)));if(detail)state.append(el("span","pl-dialin-detail",detail));
        tr_.append(name,state,el("td","",String(r.unitId)),el("td","pl-code",r.registration),el("td","",r.lastDataMs?new Date(r.lastDataMs).toLocaleString(uiLocale()):"—"));
        return tr_;});
      table.replaceChildren(head,...rows);table.hidden=!rows.length;
      const from=offset+1,to=offset+rows.length;
      uiText(status,()=>rows.length?fill("第 {from}–{to} 台，共 {total} 台",{from,to,total:page.total}):tr("没有匹配的设备"));
      const prev=button("上一页",()=>{dialinQuery.offset=Math.max(0,offset-50);void load();}),next=button("下一页",()=>{dialinQuery.offset=offset+50;void load();});
      prev.disabled=offset===0;next.disabled=to>=page.total;pager.replaceChildren(prev,next);pager.hidden=page.total<=50;
    }
    function portCard(p){
      const card=el("div","pl-dialin-port"),line=el("p","");
      uiText(line,()=>fill("端口 {port} · 注册包 {len} 字节 · 在线 {online} / {devices}",{port:p.port,len:p.registrationLength,online:p.online,devices:p.devices}));
      card.append(line);if(p.error)card.append(el("p","pl-dialin-notice",p.error));
      if(p.rejected?.length){
        const more=el("details","pl-dialin-rejected"),list=el("table","pl-channel-table pl-dialin-rejects"),groups=new Map();
        for(const r of p.rejected){const g=groups.get(r.hex);if(g)g.count++;else groups.set(r.hex,{...r,count:1});}   // newest first, one row per packet
        more.append(el("summary","",()=>fill("被拒绝的连接 · {n}",{n:p.rejectedTotal})),label("p","pl-field-help","按收到的字节合并，只列最近 50 次。"),list);
        const head=el("tr");for(const t of ["收到的字节","次数","最近一次","原因",""])head.append(label("th","",t));list.append(head);
        for(const r of groups.values()){
          const row=el("tr"),bytes=el("td","pl-code"),act=el("td");bytes.append(el("div","",r.hex),el("div","pl-muted",r.text));
          act.append(button("用它添加设备",()=>editInstance(pkg,null,{...dialinPreset(pkg),channels:{device:{transport:"dialin",port:p.port,registration:"hex:"+r.hex}}})));
          const when=el("td");when.append(el("span","",new Date(r.at).toLocaleString(uiLocale())),el("span","pl-dialin-detail",r.peer));
          row.append(bytes,el("td","",String(r.count)),when,el("td","",r.reason),act);list.append(row);
        }
        card.append(more);
      }
      return card;
    }
    function changeFilter(){
      clearTimeout(typing);++previewRevision;++listRevision;
      dialinQuery.q=search.value.trim();dialinQuery.state=filter.value;dialinQuery.offset=0;
      pager.hidden=true;
    }
    search.oninput=()=>{changeFilter();typing=setTimeout(()=>void load(),250);};
    filter.onchange=()=>{changeFilter();void load();};
    const soon=()=>{if(waiting)return;waiting=setTimeout(()=>{waiting=null;void load(true);},Math.max(0,3000-(Date.now()-last)));};
    dialinView={box,soon};void load();
  }
  const days=d=>d>=2?fill("{n} 天",{n:Math.round(d)}):fill("{n} 小时",{n:Math.max(1,Math.round(d*24))});
  async function historyBatch(pkg,scope,isCurrent){
    const {enabled:on,q}=scope;
    let plan;try{plan=await request({...scope,dryRun:true});}catch(error){if(isCurrent())note(error.message,true);return;}
    if(!isCurrent())return;
    const dialog=el("dialog","pl-confirm"),title=label("h2","",on?"记录这些设备的历史":"停止记录这些设备的历史");title.id="pl-history-title";dialog.setAttribute("aria-labelledby",title.id);
    const e=plan.estimate||{},lines=[],state={online:"在线",offline:"离线",never:"从未连入",disabled:"已停用"}[scope.state];
    lines.push(q||state?fill("范围：当前筛选出的设备（{what}），共 {n} 台。",{what:[q?"“"+q+"”":"",state?tr(state):""].filter(Boolean).join(" · "),n:plan.selected}):fill("范围：这个型号的全部 {n} 台设备。",{n:plan.selected}));
    const n=plan.changing,skip=plan.selected-plan.changing;
    lines.push(!n?tr(on?"这些设备都已经在记录历史。":"这些设备都没有在记录历史。"):on?fill(skip?"将为 {n} 台设备打开记录历史；另外 {skip} 台已经在记录。":"将为 {n} 台设备打开记录历史。",{n,skip})
      :fill(skip?"将为 {n} 台设备停止记录历史，另外 {skip} 台本来就没有记录；已保存的历史保留。":"将为 {n} 台设备停止记录历史；已保存的历史保留。",{n,skip}));
    if(on&&plan.changing&&e.ready&&e.after){
      const cost={after:reportBytes(e.after.bytesPerDay),before:reportBytes(e.before?.bytesPerDay||0),days:days(e.after.rawDays),now:e.before?.rawDays?days(e.before.rawDays):""};
      lines.push(fill(cost.now?"开启后设备历史每天约写入 {after}（现在 {before}），原始数据预计约可保留 {days}（现在约 {now}）。":"开启后设备历史每天约写入 {after}，原始数据预计约可保留 {days}。",cost));
      if(e.after.rawDays<7)lines.push(tr("原始数据保留不到一周。建议只给关键设备打开，其余设备的长期数据按型号上报到平台保存。"));
    }else if(on&&plan.changing&&!e.ready)lines.push(tr("历史数据还没有启用：在“历史数据”页面启用后才会开始记录。"));
    const error=el("p","pl-error");error.hidden=true;error.setAttribute("role","alert");
    const controls=el("div","pl-actions");let busy=false;
    const dismiss=()=>{if(!busy){dialog.close();dialog.remove();}};
    const cancel=button("取消",dismiss),confirm=button(on?"确认打开":"确认停止",async()=>{
      if(page.hidden||view.kind!=="package"||view.id!==pkg.id||view.panel!=="devices"||dialinQuery.q!==scope.q||dialinQuery.state!==scope.state){dismiss();return;}
      busy=true;cancel.disabled=confirm.disabled=true;
      try{const done=await request(scope);busy=false;dismiss();await refresh(true);note(()=>fill(on?"已为 {n} 台设备打开记录历史":"已为 {n} 台设备停止记录历史",{n:done.changed}));}
      catch(failure){error.textContent=failure.message;error.hidden=false;}finally{busy=false;cancel.disabled=confirm.disabled=false;}
    },true);
    confirm.disabled=!plan.changing;controls.append(cancel,confirm);
    dialog.append(title,el("p","pl-confirm-name",pkg.name||pkg.id),...lines.map(t=>el("p","pl-muted",t)),error,controls);
    dialog.oncancel=event=>{event.preventDefault();dismiss();};document.body.append(dialog);dialog.showModal();cancel.focus();
  }
  async function showDialinDevice(pkg,id){
    const instance=data.instances.find(i=>i.id===id);if(!instance)return;
    const root=section(instance.name||id,{kind:"form"},pkg);root.append(instanceRow(instance,pkg));
    await refreshRuntime([id]).catch(()=>{});
  }
  function dialinPreset(pkg){
    const c=data.instances.find(i=>i.plugin===pkg.id)?.config;
    return c?{unitId:c.unitId,pollInterval:c.pollInterval,timeoutMs:c.timeoutMs,channels:{device:{transport:"dialin",port:c.channels?.device?.port}}}:undefined;
  }
  function exportDialin(pkg){
    const rows=data.instances.filter(i=>i.plugin===pkg.id).map(i=>{const c=i.config||{},d=c.channels?.device||{};return [i.name,d.registration,c.unitId,d.heartbeat||"",i.enabled?"是":"否"];});
    const link=el("a");link.href=URL.createObjectURL(new Blob([dialinCsv(rows)],{type:"text/csv"}));link.download=(pkg.name||pkg.id)+"-"+tr("设备")+".csv";
    document.body.append(link);link.click();link.remove();setTimeout(()=>URL.revokeObjectURL(link.href),1000);
  }
  function showDialinImport(pkg){
    const root=section("批量导入",{kind:"form"},pkg),form=el("form"),sample=data.instances.find(i=>i.plugin===pkg.id)?.config||{};
    root.append(label("h1","","批量导入设备"),el("p","pl-muted",pkg.name||pkg.id),
      label("p","pl-field-help","CSV 第一行是表头：名称,注册包,站号,心跳包,启用。站号、心跳包和启用可以省略，省略时站号为 1、设备启用。十六进制的注册包写成 hex:44 45 56。"),
      label("p","pl-field-help","导入只新增设备，不改已有设备。有一行不能导入时，整批都不导入。"));
    const port=field(form,"监听端口",input("number",sample.channels?.device?.port??1502)),poll=field(form,"采集周期（秒）",input("number",sample.pollInterval??10)),timeout=field(form,"响应超时（毫秒）",input("number",sample.timeoutMs??3000));
    Object.assign(port,{min:1,max:65535,step:1,required:true});Object.assign(poll,{min:.1,max:3600,step:"any",required:true});Object.assign(timeout,{min:200,max:10000,step:1,required:true});
    const file=input("file");file.accept=".csv,text/csv";const picker=filePicker(file,"选择 CSV 文件");form.append(picker.node);
    form.append(button("下载模板",()=>{const link=el("a");link.href=URL.createObjectURL(new Blob([dialinCsv([[tr("1 号电表"),"DEV-0001",1,"","是"],[tr("2 号电表"),"hex:44 45 56 2D 30 30 30 32",1,"","是"]])],{type:"text/csv"}));link.download=tr("设备导入模板")+".csv";document.body.append(link);link.click();link.remove();}));
    const result=el("div","pl-feedback pl-import-result");result.setAttribute("role","status");
    let rows=null;
    file.onchange=async()=>{rows=null;result.replaceChildren();const chosen=file.files?.[0];if(!chosen)return;
      try{rows=parseDialinCsv(await chosen.text());picker.update();uiText(result,()=>fill("读取到 {n} 台设备，可以先预检。",{n:rows.length}));}
      catch(error){uiText(result,()=>fill(error.message,error.params||{}));}};
    async function submit(dry){
      if(!form.reportValidity())return;
      if(!rows)throw new Error(tr("请先选择 CSV 文件"));
      const defaults={port:Number(port.value),pollInterval:Number(poll.value),timeoutMs:Number(timeout.value)};
      const post=body=>api("/api/plugins",{method:"POST",headers:{"Content-Type":"application/json","X-GW-Setup":"1"},body:JSON.stringify(body),timeoutMs:180000});
      const parts=[];let part=[],size=0;   // a request body is at most 64 KiB
      for(const row of rows){const n=new Blob([JSON.stringify(row)]).size+1;if(part.length&&size+n>48000){parts.push(part);part=[];size=0;}part.push(row);size+=n;}
      parts.push(part);
      try{
        let reply;
        if(parts.length===1)reply=await post({action:"instance.import",plugin:pkg.id,defaults,rows,dryRun:dry});
        else{
          const id=Array.from(crypto.getRandomValues(new Uint8Array(12)),n=>n.toString(16).padStart(2,"0")).join(""),errors=[];let count=0;
          for(const [index,rows_] of parts.entries()){
            uiText(result,()=>fill("正在检查第 {part} / {parts} 段…",{part:index+1,parts:parts.length}));
            try{await post({action:"instance.import",plugin:pkg.id,defaults,rows:rows_,batch:{id,part:index,parts:parts.length}});}
            catch(error){if(!error.detail?.errors)throw error;count+=error.detail.errorCount;errors.push(...error.detail.errors);}
          }
          if(count){const error=new Error(fill("有 {n} 行不能导入，整批未导入",{n:count}));error.detail={errors:errors.slice(0,50)};throw error;}
          if(dry)reply={count:rows.length};
          else{uiText(result,()=>tr("正在导入…"));reply=await post({action:"instance.import",plugin:pkg.id,batch:{id,commit:true}});}
        }
        if(dry){uiText(result,()=>fill("预检通过，可以导入 {n} 台设备。",{n:reply.count}));return;}
        await refresh(true);showPackage(pkg.id);note(()=>fill("已导入 {created} 台设备，已启动 {started} 台。",{created:reply.created,started:reply.started}));
      }catch(error){
        const list=el("ul","pl-import-errors");
        for(const e of error.detail?.errors||[])list.append(el("li","",()=>fill("第 {row} 行：",{row:e.row+1})+tr(e.message)));
        result.replaceChildren(el("p","",error.message),list);
      }
    }
    form.append(button("预检",e=>run(e.currentTarget,()=>submit(true))));
    formAction(form,"导入",()=>submit(false));root.append(form,result);
  }
  function editInstance(pkg, instance, preset) {
    const broker=pkg.protocol==="mqtt-broker",server=isModbusService(pkg.protocol),service=isService(pkg.protocol),title = service?instance?"配置服务":"添加服务":instance ? "配置设备" : "添加设备", root = section(title, {kind:"form"}, pkg), form = el("form");
    root.append(label("h1", "", title), el("p", "pl-muted", pkg.name || pkg.id));
    if(service)root.append(creationSteps(2),label("p","pl-field-help","保存服务配置后，可在服务详情中启动。"));
    if(isUa(pkg.protocol))form.append(label("p","pl-field-help","新建默认不签名、不加密，可选择仅签名或签名并加密。签名模式需导入应用证书、私钥和对端证书；连接失败不会自动切换模式。"));
    const name = field(form, service?"服务名称":"设备名称", input("text", instance?.name || (service||pkg.protocol==="http-client"?pkg.name||pkg.id:isUa(pkg.protocol)?pkg.name||"OPC UA":""))); name.required = true; name.maxLength = 160;
    if(broker)form.append(label("p","pl-field-help","可选择 TLS 或 TCP 通信，设备通过账号密码接入。会话、离线消息及保留消息保存在内存中，重启服务后清空。"));
    if(broker)form.append(label("p","pl-field-help","同一网关同时运行一个 Broker 服务，可在其中配置多个设备账号。"));
    if(server)form.append(label("p","pl-field-help","本地写入只更新网关内存，重启恢复初始值；采集来源写入会发送设备命令，等待设备应答后返回结果。"),...(pkg.protocol==="modbus-rtu-slave"?[]:[label("p","pl-field-help","Modbus TCP 使用明文通信。请设置监听地址和允许访问的客户端，仅向可信网络开放。"),label("p","pl-field-help","配置站号同时兼容直连访问的 0 和 255；其他站号不应答。客户端范围每行填写一个 IPv4 或 CIDR 网段。") ]));
    if(isDlt645(pkg.protocol))form.append(label("p","pl-field-help","每个串口由一个实例独占。请填写电表通信地址，默认使用 2400、8E1。"));
    if(pkg.protocol==="modbus-rtu-slave")form.append(label("p","pl-field-help","串口由本服务独占，同一总线只接一个主站；站号 0 的广播写入不应答。校验配置不会打开串口。"),label("p","pl-field-help","默认使用 8E1；无校验建议使用两个停止位。仅在串口驱动支持时启用内核 RS485 方向控制；自动方向转换器通常无需启用。"));
    const config={...(instance?.config||preset||(isDialin(pkg.protocol)?dialinPreset(pkg):undefined))};
    if(instance?.id&&pkg.runtime==="native"){
      const key=isUa(pkg.protocol)?"securityMode":["mqtt-client","mqtt-broker"].includes(pkg.protocol)?"transportSecurity":null;
      if(key&&!Object.hasOwn(config,key))config[key]=isUa(pkg.protocol)?"SignAndEncrypt":"tls";
    }
    const read = schemaFields(form, pkg.configSchema, config,[],{instanceId:instance?.id,definition:pkg});
    if (pkg.runtime === "native"&&pkg.protocol!=="http-client") {
      const trial = el("div");
      form.addEventListener("input",()=>invalidateTrial(trial));form.addEventListener("change",()=>invalidateTrial(trial));
      form.append(button(pkg.protocol==="opcua-server"?"校验配置":server?pkg.protocol==="modbus-rtu-slave"?"校验串口与映射":"校验监听与映射":broker?"校验配置":pkg.protocol==="mqtt-client"?"验证连接与订阅":"试读一次", e => run(e.currentTarget, async () => {
        if (!form.reportValidity()) return;
        await nativeTrial(pkg, read(), trial,instance?.id||"");
      })), trial);
    }
    // Device history (docs/91 §8.1): new devices record only when switched on; older ones have no field and record.
    const history = recordable(pkg) ? field(form, "记录历史", input("checkbox")) : null;
    if (history) {history.checked = !!instance && instance.history !== false; form.append(label("p", "pl-field-help", "打开后，网关保存这台设备的全部点位读数，可在“历史数据”中查看曲线和导出；新添加的设备默认不记录。"));}
    const enabled = field(form, "保存后启动", input("checkbox")); enabled.checked = !!instance?.enabled;
    const createId=instance?.id?undefined:instanceCreateId();
    const reload=button("重新载入配置",e=>run(e.currentTarget,async()=>{
      await refresh(true);
      const latest=data.instances.find(i=>i.id===(instance?.id||createId));
      const plugin=data.plugins.find(p=>p.id===pkg.id&&p.installed);
      if(latest&&plugin)editInstance(plugin,latest);
      else showPackage(pkg.id);
    }));reload.hidden=true;
    const save=formAction(form, "保存配置", async () => {
      try{
        await request({action:"instance.save", id:instance?.id || "", createId, revision:instance?.revision, plugin:pkg.id, name:name.value, config:read(), enabled:enabled.checked, ...(history ? {history:history.checked} : {})});
      }catch(error){
        if(error.code==="instance_conflict")reload.hidden=false;
        throw error;
      }
      await refresh(true); showPackage(pkg.id);
    });save.after(reload); root.append(form); name.focus();
  }
  function showTools(pkg, instance) {
    if(pkg.protocol==="opcua-client")return showUaWrite(pkg,instance);
    if(pkg.protocol==="opcua-server")return showModbusValues(pkg,instance);
    if(isPlcClient(pkg.protocol)||isModbusMaster(pkg.protocol))return showPlcWrite(pkg,instance);
    if(isModbusService(pkg.protocol))return showModbusValues(pkg,instance);
    if(pkg.protocol==="mqtt-client")return showMqttPublish(pkg,instance);
    const root = section("设备操作", {kind:"form"}, pkg);
    root.append(label("h1", "", "设备操作"), el("p", "pl-muted", instance.name));
    for (const tool of pkg.tools) {
      const form = el("form", "pl-tool"); form.append(el("h2", "", tool.name), el("p", "pl-muted", tool.description));
      const read = schemaFields(form, tool.inputSchema), result = el("pre", "pl-output"); result.hidden = true; result.setAttribute("role", "status");
      formAction(form, "执行", async () => {const value = await request({action:"call", id:instance.id, tool:tool.name, arguments:read()}); result.textContent = JSON.stringify(value, null, 2); result.hidden = false;});
      form.append(result); root.append(form);
    }
  }
  function showModbusValues(pkg,instance) {
    const root=section("更新本地值",{kind:"form"},pkg),form=el("form"),points=(instance.config?.mappings||[]).filter(p=>p.source==="local"&&(pkg.protocol!=="opcua-server"||p.writable));
    root.append(label("h1","","更新本地值"),el("p","pl-muted",instance.name),label("p","pl-field-help","更新立即作用于网关内存，不修改配置的初始值，也不触发下游 PLC 写入。"));
    if(!points.length){root.append(label("p","pl-muted","此服务没有可更新的本地点位。"));return;}
    const point=field(form,"选择点位",select(points.map(p=>[p.key,p.name+" · "+p.key]),points[0].key)),host=el("div");let value;
    const redraw=()=>{const p=points.find(p=>p.key===point.value),sample=data.runtime.find(r=>r.id===instance.id)?.data?.channels?.find(v=>v.key===p.key);host.replaceChildren();value=field(host,"新数值",input(p.type==="bool"?"checkbox":"number",p.type==="bool"?"":sample?.value??p.initial));
      if(p.type==="bool")value.checked=!!(sample?.value??p.initial);else{value.required=true;value.step=["float32","float64"].includes(p.type)?"any":"1";}};
    point.onchange=redraw;redraw();form.append(host);const result=el("p","pl-feedback");result.hidden=true;result.setAttribute("role","status");
    formAction(form,"更新本地值",async()=>{await request({action:"call",id:instance.id,tool:pkg.protocol==="opcua-server"?"opcua_set_values":"set_values",arguments:{values:[{key:point.value,value:value.type==="checkbox"?Number(value.checked):Number(value.value)}]}});uiText(result,()=>tr("已更新网关本地点位。"));result.hidden=false;});
    form.append(result,button("返回服务状态",()=>showPackage(pkg.id)));root.append(form);
  }
  function localIoPoints(definition) {
    const rows=el("dl","pl-info");
    for(const point of definition.points||[])rows.append(el("dt","",point.key),label("dd","",point.writable?"可写":"只读"));
    return rows;
  }
  function showLocalIoWrite(pkg,instance) {
    const root=section("设置输出电平",{kind:"form"},pkg),form=el("form");
    root.append(label("h1","","设置输出电平"),el("p","pl-muted",instance.name));
    const key=field(form,"选择点位",select([["DO1","DO1"],["DO2","DO2"]],"DO1"));
    const value=field(form,"电平",select([["","请选择"],["0","低电平（0）"],["1","高电平（1）"]],""));
    value.required=true;
    const result=el("p","pl-feedback");result.setAttribute("role","status");
    key.onchange=()=>{value.value="";result.textContent="";};
    formAction(form,"设置输出电平",async()=>{
      if(value.value!=="0"&&value.value!=="1")return;
      result.textContent="";
      const receipt=await request({action:"call",id:instance.id,tool:"local_io_write",arguments:{values:[{key:key.value,value:Number(value.value)}]}});
      const level=receipt.value?"高电平（1）":"低电平（0）";
      uiText(result,()=>receipt.delivery==="output_verified"?receipt.key+" · "+tr(level)+" · "+tr("输出电平已读回"):tr("写入结果不确定"));
    });
    form.append(result,button("返回设备状态",()=>showPackage(pkg.id)));root.append(form);
  }
  function showPlcWrite(pkg,instance) {
    const points=(pkg.points||[]).filter(p=>p.writable),title=isModbusMaster(pkg.protocol)?"写入设备":"写入 PLC",root=section(title,{kind:"form"},pkg),form=el("form");
    root.append(label("h1","",title),el("p","pl-muted",instance.name),label("p","pl-field-help","只向显式开放的点位写入；填写换算后的数值。排队成功不代表 PLC 已确认，超时不会自动重发。"));
    if(!points.length){root.append(label("p","pl-muted","没有开放写入的点位"));return;}
    const key=field(form,"选择点位",select(points.map(p=>[p.key,p.name+" · "+(p.device??p.address)]),points[0].key)),host=el("div");let value;
    const redraw=()=>{const p=points.find(p=>p.key===key.value);host.replaceChildren();value=field(host,"新数值",input(p.type==="bool"?"checkbox":"number"));value.required=p.type!=="bool";value.step="any";};key.onchange=redraw;redraw();form.append(host);
    const result=el("p","pl-feedback");result.setAttribute("role","status");result.hidden=true;
    formAction(form,"发送写请求",async()=>{result.hidden=true;await request({action:"call",id:instance.id,tool:isModbusMaster(pkg.protocol)?"modbus_write":pkg.protocol==="siemens-s7"?"s7_write":"mc_write",arguments:{values:[{key:key.value,value:value.type==="checkbox"?Number(value.checked):Number(value.value)}]}});uiText(result,()=>tr("写请求已排队，请在设备状态核对结果；超时不会自动重发。"));result.hidden=false;});
    form.append(result,button("返回设备状态",()=>showPackage(pkg.id)));root.append(form);
  }
  function showMqttWrite(pkg,instance) {
    const points=(pkg.points||[]).filter(p=>p.writable),root=section("写入设备",{kind:"form"},pkg),form=el("form");
    root.append(label("h1","","写入设备"),el("p","pl-muted",instance.name),label("p","pl-field-help","按点位的消息模板发到它的写入主题。Broker 确认只表示消息到了 Broker；设备在订阅消息里报告了写入值，才算设备已执行。不会自动重发。"));
    if(!points.length){root.append(label("p","pl-muted","没有开放写入的点位"));return;}
    const key=field(form,"选择点位",select(points.map(p=>[p.key,p.name+" · "+p.key+(p.unit?"（"+p.unit+"）":"")]),points[0].key)),host=el("div");let value;
    const redraw=()=>{
      const p=points.find(p=>p.key===key.value),sample=data.runtime.find(r=>r.id===instance.id)?.data?.channels?.find(c=>c.key===p.key);host.replaceChildren();
      if(p.type==="bool")value=field(host,"新数值",select([["1","开"],["0","关"]],sample?.value===false?"0":"1"));
      else{value=field(host,"新数值",input("number",sample?.value??""));value.required=true;value.step="any";}
    };
    key.onchange=redraw;redraw();form.append(host);
    const result=el("p","pl-feedback");result.setAttribute("role","status");result.hidden=true;
    let stopTracking;
    formAction(form,"发送写请求",async()=>{
      const p=points.find(p=>p.key===key.value),written=Number(value.value);
      const response=await request({action:"call",id:instance.id,tool:"mqtt_write",arguments:{values:[{key:p.key,value:written}]}});
      stopTracking?.();
      if(!result.isConnected)return;
      let last={delivery:response.delivery,values:[{key:p.key,value:p.type==="bool"?written===1:written}]};
      let tracking=true,pollTimer;
      const stop=()=>{tracking=false;clearTimeout(pollTimer);clearTimeout(deadlineTimer);};
      const deadlineTimer=setTimeout(()=>{
        stop();
        if(result.isConnected)uiText(result,()=>[
          tr("未取得本次写入的最终回执"),
          tr("请求号")+" "+response.requestId,
          last.values?.find(v=>v.key===p.key)?.brokerAcknowledged?tr("Broker 已确认"):""
        ].filter(Boolean).join(" · "));
      },20000);
      stopTracking=stop;
      uiText(result,()=>mqttWriteResult(last,p));result.hidden=false;
      const follow=async()=>{
        if(!result.isConnected){stop();return;}
        let received;
        try{received=(await request({action:"call",id:instance.id,tool:"read_status",arguments:{}}))?.lastWrite;}catch{}
        if(!tracking)return;
        if(!result.isConnected){stop();return;}
        if(received?.requestId===response.requestId){
          last=received;
          uiText(result,()=>mqttWriteResult(last,p));
          if(!["pending_puback","awaiting_readback"].includes(last.delivery)){stop();return;}
        }
        pollTimer=setTimeout(follow,500);
      };
      void follow();
    });
    form.append(result,button("返回设备状态",()=>showPackage(pkg.id)));root.append(form);
  }
  function showMqttPublish(pkg,instance) {
    const root=section("发布消息",{kind:"form"},pkg),form=el("form"),topics=pkg.publications||[];
    root.append(label("h1","","发布消息"),el("p","pl-muted",instance.name));
    const topic=field(form,"发布主题",select(topics.map(p=>[p.key,p.name+" · "+p.topic]),topics[0]?.key||""));
    const payload=el("textarea");payload.rows=6;payload.maxLength=10924;field(form,"消息内容",payload);
    const advanced=el("details");advanced.append(label("summary","","载荷格式"));
    const encoding=field(advanced,"编码",select([["utf8","文本（UTF-8）"],["base64","二进制（Base64）"]],"utf8"));form.append(advanced);
    form.append(label("p","pl-field-help","发送后请查看设备状态中的发布结果。Broker 确认不代表下游设备已执行。"));
    const result=el("p","pl-feedback");result.setAttribute("role","status");result.hidden=true;
    formAction(form,"发送消息",async()=>{
      const response=await request({action:"call",id:instance.id,tool:"mqtt_publish",arguments:{key:topic.value,payload:payload.value,encoding:encoding.value}});
      uiText(result,()=>tr(response.delivery==="pending_puback"?"消息已排队，等待 Broker 确认。":"消息已排队，此 QoS 不提供交付确认。"));result.hidden=false;
    });
    form.append(result,button("返回设备状态",()=>showPackage(pkg.id)));root.append(form);
  }
  function confirmPackage(pkg, action) {
    const origin = document.activeElement;
    const dialog = el("dialog", "pl-confirm"), title = label("h2", "", action === "uninstall" ? "卸载插件" : "回滚版本");
    title.id = "pl-confirm-title"; dialog.setAttribute("aria-labelledby", title.id);
    const description = label("p", "pl-muted", action === "uninstall" ? "相关设备将停止，串口和网络连接会释放。设备配置保留，重新安装后可恢复。" : "将切换到上一个版本，并重新启动已启用的设备。");
    const error = el("p", "pl-error"); error.hidden = true; error.setAttribute("role", "alert");
    const controls = el("div", "pl-actions"); let busy = false;
    const dismiss = () => {
      if (busy) return;
      dialog.close(); dialog.remove();
      (origin?.isConnected ? origin : catalog.hidden ? editor : search).focus({preventScroll:true});
    };
    const cancel = button("取消", dismiss), confirm = button(action === "uninstall" ? "确认卸载" : "确认回滚", async () => {
      busy = true; cancel.disabled = confirm.disabled = true; error.hidden = true;
      try {
        await request({action, id:pkg.id}); await refresh(true); busy = false; dismiss();
        if (action === "uninstall") showCatalog(true); else showPackage(pkg.id, "info");
        note(action === "uninstall" ? "插件已卸载" : "已切换版本");
      } catch (failure) {error.textContent = tr(failure.message); error.hidden = false;}
      finally {busy = false; cancel.disabled = confirm.disabled = false;}
    }, true);
    if (action === "uninstall") confirm.classList.add("pl-destructive");
    controls.append(cancel, confirm); dialog.append(title, el("p", "pl-confirm-name", pkg.name || pkg.id), description, error, controls);
    dialog.oncancel = event => {event.preventDefault(); dismiss();}; document.body.append(dialog); dialog.showModal(); cancel.focus();
  }
  async function refresh(afterWrite = false) {
    if (loading) {
      if (!afterWrite) return loading;
      try {await loading;} catch (_) { /* The committed mutation still needs a fresh snapshot. */ }
    }
    const revision = ++serial;
    const epoch=store.authEpoch,large=largeFleet();
    const wanted=large?runtimeWanted().slice(0,runtimeBatchSize):[];
    const pending = (large?request({action:"list",view:"catalog",runtimeData:wanted}):api("/api/plugins")).then(next => {
      if (revision !== serial||epoch!==store.authEpoch) return;
      if(large){
        const full=new Set(wanted),old=new Map(data.runtime.map(row=>[row.id,row]));
        for(const row of next.runtime||[]){
          const prior=old.get(row.id);
          if(full.has(row.id)||row.phase!=="running"||!row.runtimeGeneration||prior?.runtimeGeneration!==row.runtimeGeneration)continue;
          for(const [key,value] of Object.entries(prior.data||{}))
            if(Array.isArray(value)&&row.data&&!Object.hasOwn(row.data,key))row.data[key]=value;
        }
      }
      const firstSnapshot = !catalogLoaded;
      data = {...emptyData(), ...next}; catalogLoaded = true; render(firstSnapshot);
      if (refreshErrorVisible) note("");
      if(large){const full=new Set(wanted);queueRuntime(runtimeWanted().filter(id=>!full.has(id)));}
    }).finally(() => {
      if (loading === pending) loading = null;
      clearTimeout(pollTimer);
      if(epoch===store.authEpoch&&!document.hidden&&!largeFleet()&&(!page.hidden||[...taskCards.keys()].some(host=>host.isConnected)))
        pollTimer=setTimeout(()=>refresh().catch(()=>{}),2500);
    });
    loading = pending; return pending;
  }
  store.closePlugins = close;
  store.syncPluginCards=renderTaskCards;
  store.serviceCardEditing=root=>[...root.querySelectorAll(".gc-service")].some(host=>{
    const record=taskCards.get(host);
    return record?.editing||record?.busy;
  });
  store.showPluginTask = id => openTaskRecord(currentSetup(id), $("#btn-plugins"));
  store.mountPluginTask=async(task,host)=>{
    const epoch=store.authEpoch;
    conversationTasks.set(task.id,task);
    if (!task.setup) {
      taskCards.delete(host);
      const status=label("p","history-status",()=>tr("创建进度")+" · "+tr(phases[task.phase]||"已保存"));
      host.replaceChildren(status);
      if(task.message)host.append(el("p","pl-field-help",task.message));
      for(const question of task.questions||[])host.append(el("p","pl-field-help",question.title));
      if(task.phase!=="installed" && (task.nativeDraft || task.questions?.length)){
        host.append(button("查看配置",event=>run(event.currentTarget,async()=>{
          await ensureStyles();
          await refresh();
          if(!host.isConnected)return;
          page.hidden=toolbar.hidden=false;elms.main.classList.add("plugins-open");
          showTask(task.id);
        })));
      }
      host.hidden=false;
      return;
    }
    await ensureStyles();if(epoch!==store.authEpoch)return;
    if(taskCards.get(host)?.taskId!==task.id)taskCards.set(host,{host,taskId:task.id,task,editing:false,busy:false});
    await refresh();if(epoch!==store.authEpoch||!host.isConnected)return;
    const record=taskCards.get(host);if(record?.taskId!==task.id)return;
    host.hidden=false;renderTaskCard(record,currentSetup(task.id)||task);
  };
  /* Readings changed (docs/94 §5.3): small fleets refetch as before; large ones fetch what is on screen. */
  store.pluginData = event => {
    if (page.hidden || document.hidden) return;
    if (dialinView?.box.isConnected) dialinView.soon();
    const shown = new Set(runtimeNodes.keys()), ids = event?.many ? [...shown] : (event?.ids || []).filter(id => shown.has(id));
    if (!ids.length) return;
    if (!largeFleet()) {store.refreshPlugins(); return;}
    queueRuntime(ids);
  };
  document.addEventListener("visibilitychange",()=>{if(!document.hidden&&!page.hidden&&largeFleet())store.refreshPlugins();});
  store.refreshPlugins = () => {
    if ((page.hidden&&![...taskCards.keys()].some(host=>host.isConnected)) || document.hidden || refreshTimer) return;
    refreshTimer = setTimeout(async () => {
      refreshTimer=null;
      try {
        const ids=new Set([...taskCards.values()].filter(r=>r.host.isConnected&&r.task.serviceCard).map(r=>r.taskId));
        await Promise.all([...ids].map(refreshSetup));await refresh();
      }catch(error){if(!page.hidden)note(error.message,true,true);}
    },400);
  };
  store.forgetPluginThread = id => {
    for(const task of [...conversationTasks.values(),...data.tasks])if(task.threadId===id)store.forgetPluginTask(task.id);
  };
  store.forgetPluginTask=id=>{
    serial++;loading=null;
    conversationTasks.delete(id);data.tasks=data.tasks.filter(task=>task.id!==id);answers.delete(id);pendingStarts.delete(id);openingTasks.delete(id);
    for(const [host,record] of taskCards)if(record.taskId===id){host.replaceChildren(label("p","pl-field-help","创建任务已删除，已安装插件、设备和采集仍保留。"));taskCards.delete(host);}
    if((view.kind==="task"||view.kind==="retry")&&view.id===id)showCatalog(true);else render(true);
  };
  store.renderPluginsLocale = () => {signature = ""; render(true);};
  store.resetPlugins = () => {
    clearCreateDraft();clearTimeout(pollTimer);clearTimeout(refreshTimer);pollTimer=refreshTimer=null;taskCards.clear();conversationTasks.clear();
    clearTimeout(runtimeTimer);runtimeTimer=null;pendingRuntime.clear();
    serial++; loading = null; data = emptyData(); answers.clear(); runtimeNodes.clear(); pendingStarts.clear(); openingTasks.clear(); createDraft = null;
    catalogLoaded = false; search.value=""; editor.replaceChildren(); draftCache.replaceChildren(); close(); showCatalog();
    filters.hidden = true; filterToggle.setAttribute("aria-expanded", "false"); resetFilters();
    $(".pl-confirm")?.remove();
  };
  showCatalog();
  return async ({installed=false}={}) => {
    await ensureStyles();
    if(installed && view.kind!=="catalog")showCatalog();
    page.hidden = toolbar.hidden = false; elms.main.classList.add("plugins-open");
    $("#btn-plugins").setAttribute("aria-current", "page"); closeSidebarMobile(); note("");
    try {
      await refresh();
    } catch (error) {note(error.message, true, true);}
    page.focus({preventScroll:true});
  };
}
