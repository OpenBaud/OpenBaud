/* Optional browser dictation. Loaded on demand; no gateway audio service. */
export function init({el, store, elms, showDialog, autosize, toast, tr, uiText, uiAttr}) {
  const button = document.querySelector("#btn-dictate"),
    Recognition = window.SpeechRecognition || window.webkitSpeechRecognition,
    supported = window.isSecureContext && !!Recognition;
  const dialog = el("dialog", "action-dialog");
  dialog.id = "speech-dialog"; dialog.setAttribute("aria-labelledby", "speech-title");
  const title = el("h2", "", () => (tr("语音输入"))); title.id = "speech-title";
  const description = el("p", "", () => (!window.isSecureContext
    ? tr("当前使用 HTTP 地址，网页口述需要可信的 HTTPS 连接。现在可点击输入框，使用 Windows Win+H，或手机键盘的麦克风输入文字。")
    : !Recognition ? tr("此浏览器没有提供网页语音识别。可使用操作系统或手机键盘的口述功能。")
      : tr("使用浏览器语音识别，音频可能发送到浏览器厂商的识别服务，需要联网及麦克风权限。文字只填入输入框，检查后由你发送。网关不保存音频。")));
  const actions = el("div", "dialog-actions"), close = el("button", "settings-action", () => (tr("关闭"))),
    start = el("button", "settings-action", () => (tr("开始口述")));
  close.autofocus = true; close.onclick = () => dialog.close();
  start.hidden = !supported; actions.append(close, start);
  dialog.append(title, description, actions); document.body.append(dialog);
  let session = null;
  function finish(abort = false) {
    const current = session; if (!current) return;
    session = null; clearTimeout(current.timer);
    if (abort) { try { current.recognition.abort(); } catch (_) {} }
    if (current.thread === store.curThreadId) elms.input.value = current.prefix + (current.final || current.selected) + current.suffix;
    elms.input.readOnly = false; store.dictating = false;
    button.classList.remove("recording"); uiAttr(button, "title", () => (tr("语音输入"))); uiAttr(button, "aria-label", () => (tr("语音输入")));
    autosize();
  }
  store.stopDictation = () => finish(true);
  document.addEventListener("visibilitychange", () => { if (document.hidden) finish(true); });
  start.onclick = () => {
    if (!supported || session || elms.input.disabled) return;
    dialog.close();
    const recognition = new Recognition(), current = {
      recognition, thread:store.curThreadId, final:"",
      prefix:elms.input.value.slice(0, elms.input.selectionStart),
      selected:elms.input.value.slice(elms.input.selectionStart, elms.input.selectionEnd),
      suffix:elms.input.value.slice(elms.input.selectionEnd), timer:null,
    };
    recognition.lang = document.documentElement.lang || "zh-CN";
    recognition.continuous = true; recognition.interimResults = true;
    session = current; store.dictating = true; elms.input.readOnly = true;
    button.classList.add("recording"); uiAttr(button, "title", () => (tr("停止口述"))); uiAttr(button, "aria-label", () => (tr("停止口述")));
    recognition.onresult = event => {
      if (session !== current) return;
      let final = "", interim = "";
      for (const result of event.results) {
        if (result.isFinal) final += result[0].transcript;
        else interim += result[0].transcript;
      }
      if (new TextEncoder().encode(current.prefix + final + interim + current.suffix).length > 16000) {
        toast(() => (tr("口述已停止，消息达到长度限制"))); finish(true); return;
      }
      current.final = final;
      elms.input.value = current.prefix + final + interim + current.suffix; autosize();
    };
    recognition.onerror = event => {
      if (session !== current) return;
      const messages = {"not-allowed":tr("麦克风权限未允许"), "audio-capture":tr("找不到可用的麦克风"), network:tr("语音识别服务连接失败"), "no-speech":tr("没有识别到语音"), "language-not-supported":tr("识别服务不支持当前语言")};
      if (event.error !== "aborted") toast(() => (messages[event.error] || tr("语音识别不可用，请使用键盘口述")));
      finish(true);
    };
    recognition.onend = () => { if (session === current) finish(); };
    try {
      recognition.start(); current.timer = setTimeout(() => { if (session === current) finish(true); }, 60000);
      autosize();
    } catch (_) { finish(true); toast(() => (tr("无法启动语音识别，请检查浏览器权限"))); }
  };
  return () => {
    if (session) { session.recognition.stop(); return; }
    showDialog(dialog);
  };
}
