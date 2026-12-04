// SPDX-License-Identifier: GPL-3.0-or-later
// Bounce Encoder meter wall: the public screen of level meters (spec §3). It needs no session: the
// layout comes from GET /api/meters and the levels from the SSE feed GET /api/meters/live (a
// "levels" event every 50 ms, a "layout" event when the layout changed). Ballistics, scale and
// ticks are in logic.js (L.meter*). Each meter is one <canvas> redrawn in requestAnimationFrame
// only when what it shows changed, so a frame does no layout work (no style or size reads).
// window.MeterWall.open(layout) shows the screen, .close() stops the feed and the loop.
"use strict";

(function () {
  const L = window.EncoderLogic;
  const $ = (sel) => document.querySelector(sel);

  const RETRY_MS = 10000;     // the next try after a failed feed or layout
  const MAX_DBFS = 20;        // a sample above this is clamped (the scale ends at full scale)
  const SEG_PITCH = 5;        // px per LED segment on a short bar (4 lit + 1 gap, like the horizontal .meter); tall bars get at most SEG_MAX segments
  const SEG_MAX = 72;
  const BAR_MIN = 10, BAR_MAX = 72;
  const SCALE_W = 30;         // the shared scale between the two bars
  const GAP = 4;              // bar to scale
  const LAMP_H = 6, LAMP_GAP = 3;
  const FOOT_H = 14;          // the "L" and "P" under the bars
  const TOP_PAD = 7;          // room for half of the "FS" label above the top segment
  const TICK_FONT = 10;       // px, within 9.5 to 11

  const wall = {
    layout: null,
    meters: [],               // { key, el, canvas, ctx, w, h, dpr, st: [L, R], pending: [L, R], signal, drawn }
    shown: false,
    source: null,
    retryTimer: null,
    reloading: false,
    raf: 0,
    last: null,               // performance.now() of the previous frame
    colors: null,
    ticks: [],
    onEmpty: null,            // called when the layout became empty (nothing is on the wall any more)
  };

  function readColors() {
    const cs = getComputedStyle(document.documentElement);
    const v = (name) => cs.getPropertyValue(name).trim();
    return { green: v("--led-green"), red: v("--err-fg"), off: v("--led-off"), brand: v("--brand"), ink: v("--ink"),
      muted: v("--muted"), mono: v("--mono") };
  }

  function el(tag, cls, text) {
    const e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text != null) e.textContent = text;
    return e;
  }

  // ---------------------------------------------------------------- layout
  function build(layout) {
    wall.layout = layout;
    wall.colors = readColors();
    wall.ticks = L.meterTicks(layout.reference_dbfs);
    wall.meters = [];
    resizer.disconnect();
    const groups = $("#mw-groups");
    groups.replaceChildren();
    for (const g of layout.groups) {
      const section = el("section", "mw-group");
      section.style.setProperty("--n", g.meters.length);
      const row = el("div", "mw-row");
      for (const m of g.meters) {
        const canvas = el("canvas");
        canvas.setAttribute("aria-hidden", "true");
        const name = el("div", "mw-name", m.label);
        name.title = m.label;
        const state = el("div", "mw-state", "brak sygnału");
        const box = el("div", "mw-meter off");  // dimmed until the first sample says there is a signal
        box.append(canvas, name, state);
        row.append(box);
        const now = performance.now();
        const fresh = () => ({ level: -Infinity, hold: -Infinity, holdAt: now, clipAt: -Infinity });
        wall.meters.push({ key: m.key, el: box, state, canvas, ctx: canvas.getContext("2d"), w: 0, h: 0, dpr: 1,
          st: [fresh(), fresh()], pending: [-Infinity, -Infinity], signal: 0, drawn: null });
      }
      const h2 = el("h2", null, g.station);
      h2.title = g.station;
      section.append(h2, row);
      groups.append(section);
    }
    for (const m of wall.meters) resizer.observe(m.canvas);
  }

  const resizer = new ResizeObserver((entries) => {
    for (const e of entries) {
      const m = wall.meters.find((x) => x.canvas === e.target);
      if (!m) continue;
      const dpr = window.devicePixelRatio || 1;
      m.w = e.contentRect.width;
      m.h = e.contentRect.height;
      m.dpr = dpr;
      m.canvas.width = Math.max(1, Math.round(m.w * dpr));
      m.canvas.height = Math.max(1, Math.round(m.h * dpr));
      m.drawn = null;
    }
  });

  // ---------------------------------------------------------------- drawing
  // What a meter shows, reduced to what changes the picture: lit segments, hold segment, clip lamp.
  function geometry(m) {
    const barW = Math.max(BAR_MIN, Math.min(BAR_MAX, Math.floor((m.w - SCALE_W - 2 * GAP) / 2)));
    const total = 2 * barW + SCALE_W + 2 * GAP;
    const x0 = Math.round((m.w - total) / 2);
    const top = TOP_PAD + LAMP_H + LAMP_GAP;
    const barH = Math.max(SEG_PITCH * 4, m.h - top - FOOT_H);
    const seg = Math.max(8, Math.min(SEG_MAX, Math.round(barH / SEG_PITCH)));
    return { barW, x0, top, barH, seg, xs: [x0, x0 + barW + 2 * GAP + SCALE_W] };
  }

  function draw(m, now) {
    const ref = wall.layout.reference_dbfs;
    const g = geometry(m);
    const view = [m.signal ? 1 : 0];  // the signal flag: a silent meter has dimmed LEDs, readable labels
    for (let c = 0; c < 2; ++c) {
      const st = m.st[c];
      const lit = Math.round(L.meterPos(st.level, ref) * g.seg);
      const hold = L.meterPos(st.hold, ref) > 0 ? Math.min(g.seg - 1, Math.floor(L.meterPos(st.hold, ref) * g.seg)) : -1;
      view.push(lit, hold, L.meterClip(st, now) ? 1 : 0);
    }
    const key = view.join(",");
    if (m.drawn === key) return;
    m.drawn = key;

    const { ctx } = m;
    const col = wall.colors;
    ctx.setTransform(m.dpr, 0, 0, m.dpr, 0, 0);
    ctx.clearRect(0, 0, m.w, m.h);
    const pitch = g.barH / g.seg;
    const span = L.meterTopRel(ref) - L.METER.floorRel;
    for (let c = 0; c < 2; ++c) {
      const x = g.xs[c];
      const lit = view[1 + c * 3], hold = view[2 + c * 3], clip = view[3 + c * 3];
      ctx.globalAlpha = view[0] ? 1 : 0.4;  // LEDs only; the labels below stay fully readable
      ctx.fillStyle = clip ? col.brand : col.off;  // the clip lamp: pink only here
      ctx.fillRect(x, TOP_PAD, g.barW, LAMP_H);
      for (let i = 0; i < g.seg; ++i) {
        const y = g.top + g.barH - (i + 1) * pitch;
        const rel = L.METER.floorRel + ((i + 0.5) / g.seg) * span;
        ctx.fillStyle = i === hold ? col.ink : i < lit ? (L.meterZone(rel) === "red" ? col.red : col.green) : col.off;
        ctx.fillRect(x, y, g.barW, Math.max(1, pitch - (pitch >= 8 ? 2 : 1)));
      }
      ctx.globalAlpha = 1;
      ctx.fillStyle = col.muted;
      ctx.font = `${TICK_FONT}px ${col.mono}`;
      ctx.textAlign = "center";
      ctx.textBaseline = "alphabetic";
      ctx.fillText(c === 0 ? "L" : "P", x + g.barW / 2, g.top + g.barH + FOOT_H - 3);
    }
    // the shared scale: a label at each tick that has room (from the top; the next one needs one text height)
    ctx.textBaseline = "middle";
    ctx.fillStyle = col.muted;
    let lastY = -Infinity;
    const sx = g.x0 + g.barW + GAP + SCALE_W / 2;
    for (const t of wall.ticks) {
      const y = g.top + g.barH - t.pos * g.barH;
      if (y - lastY < TICK_FONT + 2) continue;
      ctx.fillText(t.label, sx, y);
      lastY = y;
    }
  }

  // ---------------------------------------------------------------- frame loop
  function frame() {
    wall.raf = requestAnimationFrame(frame);
    const now = performance.now();
    const dt = wall.last == null ? 0 : now - wall.last;
    wall.last = now;
    for (const m of wall.meters) {
      for (let c = 0; c < 2; ++c) {
        m.st[c] = L.meterStep(m.st[c], m.signal ? m.pending[c] : -Infinity, now, dt);
        m.pending[c] = -Infinity;  // a sample counts once; between samples the level falls
      }
      if (m.w > 0) draw(m, now);
    }
  }

  function startLoop() {
    if (wall.raf) return;
    wall.last = null;
    wall.raf = requestAnimationFrame(frame);
  }

  function stopLoop() {
    cancelAnimationFrame(wall.raf);
    wall.raf = 0;
  }

  // ---------------------------------------------------------------- feed
  function note(on) { $("#mw-note").hidden = !on; }

  function closeFeed() {
    clearTimeout(wall.retryTimer);
    wall.retryTimer = null;
    if (wall.source) { wall.source.close(); wall.source = null; }
  }

  function retryLater(fn) {
    note(true);
    clearTimeout(wall.retryTimer);
    wall.retryTimer = setTimeout(fn, RETRY_MS);
  }

  function peak(v) {  // JSON null (not a number) and anything missing count as silence
    return typeof v === "number" ? Math.min(v, MAX_DBFS) : -Infinity;
  }

  function onLevels(msg) {
    if (msg.v !== wall.layout.version) { reloadLayout(); return; }
    for (const m of wall.meters) {
      const a = msg.m && msg.m[m.key];
      const signal = a && a[2] ? 1 : 0;
      if (signal !== m.signal) {
        m.signal = signal;
        m.el.classList.toggle("off", !signal);
        m.state.style.visibility = signal ? "hidden" : "visible";
      }
      if (!a) continue;
      for (let c = 0; c < 2; ++c) m.pending[c] = Math.max(m.pending[c], peak(a[c]));
    }
  }

  function connect() {
    closeFeed();
    if (!wall.shown || document.hidden) return;
    const es = new EventSource("/api/meters/live");
    wall.source = es;
    es.addEventListener("levels", (e) => {
      if (wall.source !== es) return;
      note(false);
      try { onLevels(JSON.parse(e.data)); } catch { /* a broken event is skipped */ }
    });
    es.addEventListener("layout", () => {  // the feed ends after this event: fetch the new layout
      if (wall.source !== es) return;
      closeFeed();
      reloadLayout();
    });
    es.onerror = () => {  // also the 503 of too many open screens: the browser would not retry that
      if (wall.source !== es) return;
      closeFeed();
      retryLater(connect);
    };
  }

  async function fetchLayout() {
    const res = await fetch("/api/meters", { credentials: "same-origin" });
    if (!res.ok) throw new Error(`HTTP ${res.status}`);
    return res.json();
  }

  async function reloadLayout() {
    if (wall.reloading || !wall.shown) return;
    wall.reloading = true;
    closeFeed();
    try {
      const layout = await fetchLayout();
      if (!wall.shown) return;
      if (!layout.groups || !layout.groups.length) {
        if (wall.onEmpty) wall.onEmpty();
        return;
      }
      build(layout);
      connect();
    } catch {
      if (wall.shown) retryLater(reloadLayout);
    } finally {
      wall.reloading = false;
    }
  }

  document.addEventListener("visibilitychange", () => {
    if (!wall.shown) return;
    if (document.hidden) closeFeed();
    else connect();
  });

  // ---------------------------------------------------------------- fullscreen
  const fsButton = $("#mw-fullscreen");
  function syncFullscreen() {
    fsButton.textContent = document.fullscreenElement ? "Zamknij pełny ekran" : "Pełny ekran";
  }
  if (document.fullscreenEnabled) {
    fsButton.hidden = false;
    fsButton.addEventListener("click", () => {
      if (document.fullscreenElement) document.exitFullscreen();
      else document.documentElement.requestFullscreen().catch(() => {});
    });
    document.addEventListener("fullscreenchange", syncFullscreen);
  }

  // ---------------------------------------------------------------- public
  window.MeterWall = {
    set onEmpty(fn) { wall.onEmpty = fn; },
    open(layout) {
      if (wall.shown && wall.layout && wall.layout.version === layout.version) return;
      $("#meters").classList.remove("hidden");
      wall.shown = true;
      build(layout);
      note(false);
      startLoop();
      connect();
    },
    close() {
      if (!wall.shown) return;
      wall.shown = false;
      closeFeed();
      stopLoop();
      note(false);
      if (document.fullscreenElement) document.exitFullscreen().catch(() => {});
      $("#meters").classList.add("hidden");
      resizer.disconnect();
      $("#mw-groups").replaceChildren();
      wall.meters = [];
      wall.layout = null;
    },
  };
})();
