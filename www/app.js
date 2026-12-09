// nasmon dashboard — vanilla JS, no external assets
(() => {
"use strict";

const $ = id => document.getElementById(id);
const rangeSecs = [600, 3600, 21600, 86400];
let range = 3600;
let interval = 5;
let prevSample = null;   // for delta-based metrics
let history = [];        // ascending by ts
let meta = {};
let ws = null;
let wsRetry = 0;
let cmdId = 0;
let lastTs = 0;          // newest sample already rendered
let pingTimer = 0;
let firstOpen = true;

// ---------------------------------------------------------------- utils

const fmtBytes = b => {
  if (!isFinite(b) || b === null) return "–";
  const u = ["B", "KiB", "MiB", "GiB", "TiB", "PiB"];
  let i = 0;
  while (Math.abs(b) >= 1024 && i < u.length - 1) { b /= 1024; i++; }
  return b.toFixed(i ? 1 : 0) + " " + u[i];
};
const fmtRate = bps => fmtBytes(bps) + "/s";
const fmtPct = p => p.toFixed(1) + "%";
const hhmmss = ts => new Date(ts * 1000).toTimeString().slice(0, 8);
const fmtUptime = s => {
  const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600);
  return d ? `${d}天${h}时` : `${h}时${Math.floor(s % 3600 / 60)}分`;
};

async function jget(url) {
  const r = await fetch(url);
  if (!r.ok) throw new Error(url + " -> " + r.status);
  return r.json();
}

// cpu busy % between two consecutive samples (jiffie deltas)
function cpuBusy(cur, prev) {
  if (!prev) return null;
  let total = 0, idle = 0;
  for (let i = 0; i < 8; i++) total += cur.cpu[i] - prev.cpu[i];
  idle = (cur.cpu[3] + cur.cpu[4]) - (prev.cpu[3] + prev.cpu[4]);
  if (total <= 0) return 0;
  return Math.max(0, Math.min(100, 100 * (1 - idle / total)));
}

const sumBy = (arr, f) => arr.reduce((a, x) => a + f(x), 0);

function netRate(cur, prev) {
  if (!prev) return null;
  const dt = cur.ts - prev.ts;
  if (dt <= 0) return null;
  const rx = sumBy(cur.net, n => n.rx) - sumBy(prev.net, n => n.rx);
  const tx = sumBy(cur.net, n => n.tx) - sumBy(prev.net, n => n.tx);
  return { rx: Math.max(0, rx) / dt, tx: Math.max(0, tx) / dt };
}

function ioRate(cur, prev) {
  if (!prev) return null;
  const dt = cur.ts - prev.ts;
  if (dt <= 0) return null;
  const rd = sumBy(cur.disks, d => d.rd) - sumBy(prev.disks, d => d.rd);
  const wr = sumBy(cur.disks, d => d.wr) - sumBy(prev.disks, d => d.wr);
  return { rd: Math.max(0, rd) * 512 / dt, wr: Math.max(0, wr) * 512 / dt };
}

// ---------------------------------------------------------------- charts

// series: [{name, color, pts: [{t, v}]}]
const charts = {
  cpu: { el: "chart-cpu", pct: true, series: [ { name: "占用", color: "#58a6ff", pts: [] } ] },
  mem: { el: "chart-mem", pct: true, series: [ { name: "已用", color: "#d29922", pts: [] } ] },
  net: { el: "chart-net", pct: false, series: [
    { name: "接收", color: "#3fb950", pts: [] },
    { name: "发送", color: "#f78166", pts: [] } ] },
  io:  { el: "chart-io", pct: false, series: [
    { name: "读", color: "#a371f7", pts: [] },
    { name: "写", color: "#f778ba", pts: [] } ] },
  temp: { el: "chart-temp", pct: false, unit: "°C", noLegend: true, series: [] },
};

function niceMax(v) {
  if (v <= 0) return 1;
  const exp = Math.pow(10, Math.floor(Math.log10(v)));
  for (const m of [1, 2, 5, 10]) if (m * exp >= v) return m * exp;
  return 10 * exp;
}

function drawChart(chart) {
  const cv = $(chart.el);
  const dpr = window.devicePixelRatio || 1;
  const w = cv.clientWidth, h = cv.clientHeight;
  if (cv.width !== w * dpr || cv.height !== h * dpr) {
    cv.width = w * dpr; cv.height = h * dpr;
  }
  const ctx = cv.getContext("2d");
  ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
  ctx.clearRect(0, 0, w, h);

  const padL = 52, padR = 8, padT = 8, padB = 18;
  const cw = w - padL - padR, ch = h - padT - padB;
  if (cw <= 0 || ch <= 0) return;

  const now = Date.now() / 1000;
  const t0 = now - range, t1 = now;

  let ymax = chart.pct ? 100 : 0;
  for (const s of chart.series) {
    if (s.on === false) continue;
    for (const p of s.pts)
      if (!chart.pct && p.v > ymax) ymax = p.v;
  }
  if (!chart.pct) ymax = niceMax(ymax * 1.1);

  // y grid
  ctx.font = "10px sans-serif";
  ctx.textAlign = "right";
  ctx.textBaseline = "middle";
  const yfmt = chart.unit ? v => Math.round(v) + chart.unit
                          : v => chart.pct ? Math.round(v) + "%" : fmtBytes(v);
  for (let i = 0; i <= 4; i++) {
    const v = ymax * i / 4, y = padT + ch - ch * i / 4;
    ctx.strokeStyle = "#21262d";
    ctx.beginPath(); ctx.moveTo(padL, y); ctx.lineTo(w - padR, y); ctx.stroke();
    ctx.fillStyle = "#8b949e";
    ctx.fillText(yfmt(v), padL - 6, y);
  }

  // x ticks
  ctx.textAlign = "center";
  ctx.textBaseline = "alphabetic";
  for (let i = 0; i <= 4; i++) {
    const t = t0 + (t1 - t0) * i / 4;
    ctx.fillStyle = "#8b949e";
    ctx.fillText(hhmmss(t), padL + cw * i / 4, h - 4);
  }

  const X = t => padL + cw * (t - t0) / (t1 - t0);
  const Y = v => padT + ch - ch * (chart.pct ? v / 100 : v / ymax);

  for (const s of chart.series) {
    if (s.on === false || s.pts.length === 0) continue;
    // area
    ctx.beginPath();
    let started = false;
    for (const p of s.pts) {
      if (p.t < t0) continue;
      if (!started) { ctx.moveTo(X(p.t), Y(p.v)); started = true; }
      else ctx.lineTo(X(p.t), Y(p.v));
    }
    if (!started) continue;
    const lastX = X(s.pts[s.pts.length - 1].t);
    ctx.lineTo(lastX, padT + ch);
    const firstPt = s.pts.find(p => p.t >= t0) || s.pts[0];
    ctx.lineTo(Math.max(X(firstPt.t), padL), padT + ch);
    ctx.closePath();
    ctx.fillStyle = s.color + "22";
    ctx.fill();
    // line
    ctx.beginPath();
    started = false;
    for (const p of s.pts) {
      if (p.t < t0) continue;
      if (!started) { ctx.moveTo(X(p.t), Y(p.v)); started = true; }
      else ctx.lineTo(X(p.t), Y(p.v));
    }
    ctx.strokeStyle = s.color;
    ctx.lineWidth = 1.5;
    ctx.stroke();
  }

  // legend
  if (!chart.noLegend) {
    ctx.textAlign = "left";
    let lx = padL + 4;
    for (const s of chart.series) {
      if (s.on === false) continue;
      ctx.fillStyle = s.color;
      ctx.fillRect(lx, padT + 2, 8, 3);
      ctx.fillStyle = "#c9d1d9";
      ctx.fillText(s.name, lx + 12, padT + 8);
      lx += 12 + ctx.measureText(s.name).width + 16;
    }
  }
}

// ---------------------------------------------------------- data plumbing

// temperature-history chart: one series per sensor, rebuilt from history
function rebuildTempSeries() {
  const labels = [];
  const seen = new Set();
  for (const s of history)
    for (const t of s.temps)
      if (!seen.has(t.label)) { seen.add(t.label); labels.push(t.label); }

  const prevOn = new Map(charts.temp.series.map(x => [x.name, x.on]));
  charts.temp.series = labels.map((l, i) => ({
    name: l,
    color: `hsl(${(i * 137.5) % 360} 70% 60%)`,
    pts: [],
    on: prevOn.has(l) ? prevOn.get(l) : undefined,
  }));
  const byLabel = new Map(charts.temp.series.map(x => [x.name, x]));
  for (const s of history)
    for (const t of s.temps)
      byLabel.get(t.label)?.pts.push({ t: s.ts, v: t.c });

  // first load: enable the three hottest sensors so the chart isn't empty
  if (prevOn.size === 0 && charts.temp.series.length) {
    const hottest = [...charts.temp.series].sort((a, b) =>
      (b.pts.at(-1)?.v ?? 0) - (a.pts.at(-1)?.v ?? 0));
    for (const x of hottest.slice(0, 3)) x.on = true;
  }
}

// rebuild all derived series from the full history array
function rebuildSeries() {
  charts.cpu.series[0].pts = [];
  charts.mem.series[0].pts = [];
  charts.net.series.forEach(s => s.pts = []);
  charts.io.series.forEach(s => s.pts = []);
  for (let i = 0; i < history.length; i++) {
    const s = history[i], p = i > 0 ? history[i - 1] : null;
    const cpu = cpuBusy(s, p);
    if (cpu !== null) charts.cpu.series[0].pts.push({ t: s.ts, v: cpu });
    if (s.mem_total > 0)
      charts.mem.series[0].pts.push({ t: s.ts, v: 100 * (s.mem_total - s.mem_avail) / s.mem_total });
    const net = netRate(s, p);
    if (net) {
      charts.net.series[0].pts.push({ t: s.ts, v: net.rx });
      charts.net.series[1].pts.push({ t: s.ts, v: net.tx });
    }
    const io = ioRate(s, p);
    if (io) {
      charts.io.series[0].pts.push({ t: s.ts, v: io.rd });
      charts.io.series[1].pts.push({ t: s.ts, v: io.wr });
    }
  }
  rebuildTempSeries();
}

function appendSample(s) {
  history.push(s);
  const cutoff = s.ts - range - 5;
  while (history.length && history[0].ts < cutoff) history.shift();
  const p = history.length >= 2 ? history[history.length - 2] : null;
  const cpu = cpuBusy(s, p);
  if (cpu !== null) charts.cpu.series[0].pts.push({ t: s.ts, v: cpu });
  if (s.mem_total > 0)
    charts.mem.series[0].pts.push({ t: s.ts, v: 100 * (s.mem_total - s.mem_avail) / s.mem_total });
  const net = netRate(s, p);
  if (net) {
    charts.net.series[0].pts.push({ t: s.ts, v: net.rx });
    charts.net.series[1].pts.push({ t: s.ts, v: net.tx });
  }
  const io = ioRate(s, p);
  if (io) {
    charts.io.series[0].pts.push({ t: s.ts, v: io.rd });
    charts.io.series[1].pts.push({ t: s.ts, v: io.wr });
  }
  for (const t of s.temps)
    charts.temp.series.find(x => x.name === t.label)?.pts.push({ t: s.ts, v: t.c });
}

// ---------------------------------------------------------------- tables

function renderTables(s) {
  // pools
  const tb = $("pools").querySelector("tbody");
  tb.innerHTML = s.pools.map(p => {
    const cls = p.cap >= 90 ? "crit" : p.cap >= 80 ? "warn" : "";
    const health = p.health.toLowerCase();
    return `<tr>
      <td>${p.name}</td>
      <td style="min-width:110px"><div class="bar-wrap"><div class="bar ${cls}" style="width:${p.cap}%"></div></div></td>
      <td>${fmtBytes(p.alloc)} / ${fmtBytes(p.size)}</td>
      <td>${p.frag}%</td>
      <td><span class="badge ${health}">${p.health}</span></td>
    </tr>`;
  }).join("") || `<tr><td colspan="5" style="color:var(--muted)">无 ZFS 池</td></tr>`;

  // temps — grouped like the backend sorts them:
  // nvme -> bay disks -> other disks -> board sensors
  // each label belongs to its FIRST matching group only
  const tmax = {};
  for (const t of s.temps) {
    const key = t.label;
    if (!(key in tmax) || t.c > tmax[key]) tmax[key] = t.c;
  }
  const tempGroups = [
    { title: "NVMe",      match: l => /^nvme/.test(l) },
    { title: "盘位硬盘",  match: l => /disk-\d+/.test(l) },
    { title: "其他硬盘",  match: l => /^sd..?$/.test(l) },
    { title: "板载",      match: () => true },
  ];
  const byGroup = new Map(tempGroups.map(g => [g.title, []]));
  for (const e of Object.entries(tmax))
    byGroup.get(tempGroups.find(g => g.match(e[0])).title).push(e);
  $("temps").innerHTML = tempGroups.map(g => {
    const items = byGroup.get(g.title);
    if (!items.length) return "";
    return `<div class="temp-group"><h3>${g.title}</h3><div class="temp-grid">` +
      items.map(([label, c]) => {
        const cls = c >= 75 ? "t-hot" : c >= 60 ? "t-warm" : "t-ok";
        return `<div class="temp ${cls}"><span class="label" title="${label}">${label}</span><span class="value">${c.toFixed(1)}°C</span></div>`;
      }).join("") + "</div></div>";
  }).join("") || `<span style="color:var(--muted)">无温度传感器</span>`;

  // temperature-history chips + hottest-sensor corner value
  $("temp-chips").innerHTML = charts.temp.series.map(ser =>
    `<button class="chip ${ser.on !== false ? "on" : ""}" data-sensor="${ser.name}" style="--c:${ser.color}">${ser.name}</button>`
  ).join("");
  const hottest = Object.entries(tmax).sort((a, b) => b[1] - a[1])[0];
  $("temp-now").textContent = hottest ? `最热 ${hottest[0]} ${hottest[1].toFixed(0)}°C` : "";

  // procs
  $("procs").querySelector("tbody").innerHTML = s.procs.map(p =>
    `<tr><td>${p.comm}</td><td>${p.pid}</td><td>${fmtPct(p.cpu)}</td><td>${fmtBytes(p.rss)}</td></tr>`
  ).join("") || `<tr><td colspan="4" style="color:var(--muted)">–</td></tr>`;

  // header stats
  $("load").textContent = s.load.map(x => x.toFixed(2)).join(" / ");
  $("uptime").textContent = fmtUptime(s.uptime);

  const bad = s.pools.filter(p => p.health !== "ONLINE");
  $("health").textContent = bad.length
    ? `⚠ ${bad.map(p => `${p.name}:${p.health}`).join("  ")}`
    : "所有池 ONLINE";
  $("health").style.color = bad.length ? "var(--orange)" : "var(--muted)";

  // card corner values
  const lastCpu = charts.cpu.series[0].pts.at(-1);
  $("cpu-now").textContent = lastCpu ? fmtPct(lastCpu.v) : "";
  const lastMem = charts.mem.series[0].pts.at(-1);
  $("mem-now").textContent = lastMem
    ? fmtPct(lastMem.v) + " · " + fmtBytes(s.mem_total - s.mem_avail) : "";
  const lastNet = charts.net.series[0].pts.at(-1);
  const lastTx = charts.net.series[1].pts.at(-1);
  $("net-now").textContent = lastNet
    ? `↓${fmtRate(lastNet.v)} ↑${fmtRate(lastTx ? lastTx.v : 0)}` : "";
  const lastRd = charts.io.series[0].pts.at(-1);
  const lastWr = charts.io.series[1].pts.at(-1);
  $("io-now").textContent = lastRd
    ? `读${fmtRate(lastRd.v)} 写${fmtRate(lastWr ? lastWr.v : 0)}` : "";
}

function redrawAll() { Object.values(charts).forEach(drawChart); }

// ---------------------------------------------------------------- main

async function loadHistory() {
  const samples = await jget(`/api/history?seconds=${range}&points=1200`);
  history = samples;
  rebuildSeries();
  const last = history[history.length - 1];
  if (last) renderTables(last);
  lastTs = last ? last.ts : 0;
  redrawAll();
}

// ------------------------------------------------------------- websocket

function setConnState(state) {
  const el = $("conn-status");
  if (!el) return;
  el.classList.remove("live", "retry");
  el.classList.add(state);
  el.textContent = state === "live" ? "实时" : "重连中";
}

function sendCmd(action, params) {
  if (!ws || ws.readyState !== WebSocket.OPEN) return;
  ws.send(JSON.stringify({ type: "cmd", id: ++cmdId, action, params: params || {} }));
}

// no polling fallback: keep reconnecting with exponential backoff + jitter
function scheduleReconnect() {
  const delay = Math.min(30000, 1000 * Math.pow(2, Math.min(wsRetry, 5)))
              + Math.floor(Math.random() * 500);
  wsRetry++;
  setTimeout(connect, delay);
}

function connect() {
  const proto = location.protocol === "https:" ? "wss://" : "ws://";
  try {
    ws = new WebSocket(proto + location.host + "/ws");
  } catch (e) {
    setConnState("retry");
    scheduleReconnect();
    return;
  }

  ws.onopen = () => {
    wsRetry = 0;
    setConnState("live");
    // first open is covered by init(); later opens refill the gap
    if (firstOpen) firstOpen = false;
    else loadHistory();
    sendCmd("ping");
    clearInterval(pingTimer);
    pingTimer = setInterval(() => sendCmd("ping"), 30000);
  };

  ws.onmessage = ev => {
    let msg;
    try { msg = JSON.parse(ev.data); } catch (e) { return; }

    if (msg.type === "hello") {
      meta = msg.meta || meta;
      if (meta.hostname) $("hostname").textContent = meta.hostname;
      if (meta.interval) {
        interval = meta.interval;
        $("interval").textContent = interval;
      }
    } else if (msg.type === "sample") {
      const s = msg.data;
      if (!s || !s.ts || s.ts <= lastTs) return;
      lastTs = s.ts;
      appendSample(s);
      renderTables(s);
      redrawAll();
    } else if (msg.type === "error") {
      console.warn("ws error:", msg.code, msg.message);
    }
  };

  ws.onclose = () => {
    clearInterval(pingTimer);
    setConnState("retry");
    scheduleReconnect();
  };
  ws.onerror = () => { /* onclose follows */ };
}

async function init() {
  try { meta = await jget("/api/meta"); } catch (e) { /* ignore */ }
  $("hostname").textContent = meta.hostname || "nasmon";
  interval = meta.interval || 5;
  $("interval").textContent = interval;

  $("range-nav").querySelectorAll("button").forEach(b =>
    b.addEventListener("click", () => {
      $("range-nav").querySelectorAll("button").forEach(x => x.classList.remove("active"));
      b.classList.add("active");
      range = +b.dataset.sec;
      loadHistory();
    }));

  setInterval(() => $("clock").textContent = hhmmss(Date.now() / 1000), 500);
  window.addEventListener("resize", redrawAll);

  // click a chip to toggle its sensor line on the temp chart
  $("temp-chips").addEventListener("click", e => {
    const b = e.target.closest(".chip");
    if (!b) return;
    const ser = charts.temp.series.find(x => x.name === b.dataset.sensor);
    if (!ser) return;
    ser.on = ser.on === false;
    b.classList.toggle("on", ser.on);
    drawChart(charts.temp);
  });

  await loadHistory();
  connect();
}

init();
})();
