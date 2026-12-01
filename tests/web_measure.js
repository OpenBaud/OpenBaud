/* Synthetic loopback fixture only. No telemetry leaves the page or enters the product. */
(() => {
  let output, started = 0, ended = 0, collecting = false, lastFrame = 0, stats = {};
  const rounded = n => Math.round(n * 100) / 100;
  const publish = () => {
    if (output) output.textContent = JSON.stringify(stats);
  };
  try {
    new PerformanceObserver(list => {
      if (!started) return;
      for (const task of list.getEntries()) {
        if (task.startTime < started || (ended && task.startTime > ended)) continue;
        stats.longTasks++;
        stats.longestTaskMs = Math.max(stats.longestTaskMs, rounded(task.duration));
      }
      publish();
    }).observe({ entryTypes: ["longtask"] });
  } catch (_) {}
  const frame = now => {
    if (collecting && lastFrame && document.visibilityState === "visible")
      stats.maxFrameGapMs = Math.max(stats.maxFrameGapMs, rounded(now - lastFrame));
    lastFrame = document.visibilityState === "visible" ? now : 0;
    requestAnimationFrame(frame);
  };
  requestAnimationFrame(frame);
  document.addEventListener("DOMContentLoaded", () => {
    output = document.createElement("output");
    output.id = "fixture-metrics";
    output.hidden = true;
    document.body.append(output);
    const original = window.md;
    window.md = function(...args) {
      const begin = performance.now();
      const result = original.apply(this, args);
      if (collecting) {
        const elapsed = performance.now() - begin;
        stats.parseCalls++;
        stats.parseTotalMs = rounded(stats.parseTotalMs + elapsed);
        stats.parseMaxMs = Math.max(stats.parseMaxMs, rounded(elapsed));
      }
      return result;
    };
    document.addEventListener("click", event => {
      const button = event.target.closest(".t-item");
      if (!button) return;
      started = performance.now(); ended = 0; collecting = true; lastFrame = 0;
      stats = { scenario: button.textContent, parseCalls: 0, parseTotalMs: 0,
        parseMaxMs: 0, maxFrameGapMs: 0, longTasks: 0, longestTaskMs: 0, ready: false };
      publish();
    }, true);
    new MutationObserver(records => {
      for (const record of records) {
        const view = record.target;
        if (!collecting || view.hasAttribute("aria-busy")) continue;
        stats.renderCommitMs = rounded(performance.now() - started);
        requestAnimationFrame(() => requestAnimationFrame(() => {
          ended = performance.now(); collecting = false;
          stats.twoFramesAfterCommitMs = rounded(ended - started);
          stats.messageRows = view.querySelectorAll(".msg-row").length;
          stats.elements = view.querySelectorAll("*").length;
          stats.ready = true;
          publish();
        }));
      }
    }).observe(document.querySelector("#conv"), {
      subtree: true, attributes: true, attributeFilter: ["aria-busy"],
    });
    publish();
  });
})();
