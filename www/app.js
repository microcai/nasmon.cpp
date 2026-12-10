// nasmon dashboard — vanilla JS, no external assets
(() => {
"use strict";

const $ = id => document.getElementById(id);
const rangeSecs = [600, 3600, 21600, 86400];
let range = 3600;
let interval = 5;
let history = [];        // typed records, ascending by ts
let latest = {};         // type -> newest record
let meta = {};
let ws = null;
let wsRetry = 0;
let cmdId = 0;
let lastTs = {};         // type -> newest ts already rendered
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
const fmtNum = n => n == null ? "–"
  : n >= 100 ? Math.round(n).toLocaleString()
  : n.toFixed(n >= 10 ? 1 : 2);
const fmtCount = n => n == null ? "–"
  : n >= 1e9 ? (n / 1e9).toFixed(1) + "G"
  : n >= 1e6 ? (n / 1e6).toFixed(1) + "M"
  : n >= 1e3 ? (n / 1e3).toFixed(1) + "k"
  : String(n);
// client names come from remote hosts: never inject them as raw HTML
const esc = s => String(s).replace(/[&<>"']/g,
  c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));

async function jget(url) {
  const r = await fetch(url);
  if (!r.ok) throw new Error(url + " -> " + r.status);
  return r.json();
}

// cpu busy % between two consecutive cpu records (jiffie deltas)
function cpuBusy(cur, prev) {
  if (!prev) return null;
  const a = cur.data.cpu, b = prev.data.cpu;
  let total = 0;
  for (let i = 0; i < 8; i++) total += a[i] - b[i];
  const idle = (a[3] + a[4]) - (b[3] + b[4]);
  if (total <= 0) return 0;
  return Math.max(0, Math.min(100, 100 * (1 - idle / total)));
}

const sumBy = (arr, f) => arr.reduce((a, x) => a + f(x), 0);

function netRate(cur, prev) {
  if (!prev) return null;
  const dt = cur.ts - prev.ts;
  if (dt <= 0) return null;
  const c = cur.data.devices, p = prev.data.devices;
  const rx = sumBy(c, n => n.rx) - sumBy(p, n => n.rx);
  const tx = sumBy(c, n => n.tx) - sumBy(p, n => n.tx);
  return { rx: Math.max(0, rx) / dt, tx: Math.max(0, tx) / dt };
}

function ioRate(cur, prev) {
  if (!prev) return null;
  const dt = cur.ts - prev.ts;
  if (dt <= 0) return null;
  const c = cur.data.devices, p = prev.data.devices;
  const rd = sumBy(c, d => d.rd) - sumBy(p, d => d.rd);
  const wr = sumBy(c, d => d.wr) - sumBy(p, d => d.wr);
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
  temp: { el: "chart-temp", pct: false, unit: "°C", noLegend: true, noFill: true, series: [] },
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
    if (!chart.noFill) {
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
    }
    // line
    ctx.beginPath();
    let started = false;
    for (const p of s.pts) {
      if (p.t < t0) continue;
      if (!started) { ctx.moveTo(X(p.t), Y(p.v)); started = true; }
      else ctx.lineTo(X(p.t), Y(p.v));
    }
    if (!started) continue;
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

// typed records of one kind, in arrival order (monotonic per type)
function recordsOf(type) {
  return history.filter(r => r.type === type);
}

// temperature-history chart: one series per sensor, rebuilt from history
function rebuildTempSeries() {
  const temps = recordsOf("temp");
  const labels = [];
  const seen = new Set();
  for (const r of temps)
    for (const s of r.data.sensors)
      if (!seen.has(s.label)) { seen.add(s.label); labels.push(s.label); }

  const prevOn = new Map(charts.temp.series.map(x => [x.name, x.on]));
  charts.temp.series = labels.map((l, i) => ({
    name: l,
    color: `hsl(${(i * 137.5) % 360} 70% 60%)`,
    pts: [],
    on: prevOn.has(l) ? prevOn.get(l) : undefined,
  }));
  const byLabel = new Map(charts.temp.series.map(x => [x.name, x]));
  for (const r of temps)
    for (const s of r.data.sensors)
      byLabel.get(s.label)?.pts.push({ t: r.ts, v: s.c });

  // first load: enable the three hottest sensors so the chart isn't empty
  if (prevOn.size === 0 && charts.temp.series.length) {
    const hottest = [...charts.temp.series].sort((a, b) =>
      (b.pts.at(-1)?.v ?? 0) - (a.pts.at(-1)?.v ?? 0));
    for (const x of hottest.slice(0, 3)) x.on = true;
  }
}

// rebuild all derived series from the full typed record array
function rebuildSeries() {
  charts.cpu.series[0].pts = [];
  charts.mem.series[0].pts = [];
  charts.net.series.forEach(s => s.pts = []);
  charts.io.series.forEach(s => s.pts = []);

  const cpu = recordsOf("cpu");
  for (let i = 1; i < cpu.length; i++) {
    const v = cpuBusy(cpu[i], cpu[i - 1]);
    if (v !== null) charts.cpu.series[0].pts.push({ t: cpu[i].ts, v });
  }

  for (const r of recordsOf("ram")) {
    const d = r.data;
    if (d.total > 0)
      charts.mem.series[0].pts.push({ t: r.ts, v: 100 * (d.total - d.avail) / d.total });
  }

  const net = recordsOf("net");
  for (let i = 1; i < net.length; i++) {
    const r = netRate(net[i], net[i - 1]);
    if (r) {
      charts.net.series[0].pts.push({ t: net[i].ts, v: r.rx });
      charts.net.series[1].pts.push({ t: net[i].ts, v: r.tx });
    }
  }

  const disk = recordsOf("disk");
  for (let i = 1; i < disk.length; i++) {
    const r = ioRate(disk[i], disk[i - 1]);
    if (r) {
      charts.io.series[0].pts.push({ t: disk[i].ts, v: r.rd });
      charts.io.series[1].pts.push({ t: disk[i].ts, v: r.wr });
    }
  }

  rebuildTempSeries();
}

// replace the whole dataset (initial load, range switch, reconnect)
function resetFromRecords(batch) {
  history = (batch || []).slice().sort((a, b) => a.ts - b.ts);
  latest = {};
  lastTs = {};
  for (const r of history) {
    if (!r || !r.type || !r.ts) continue;
    lastTs[r.type] = r.ts;
    latest[r.type] = r;
  }
}

// merge one pushed sample array; records arrive per type and per interval
function appendRecords(batch) {
  let added = false;
  for (const r of batch) {
    if (!r || !r.type || !r.ts) continue;
    if (r.ts <= (lastTs[r.type] || 0)) continue;
    lastTs[r.type] = r.ts;
    latest[r.type] = r;
    history.push(r);
    added = true;
  }
  if (!added) return;

  const cutoff = Date.now() / 1000 - range - 5;
  history = history.filter(r => r.ts >= cutoff);

  rebuildSeries();
  renderTables();
  redrawAll();
}

// ---------------------------------------------------------------- tables

// NFS server health + client sessions. All nfsd counters are cumulative,
// so rates are derived from the two newest nfs records.
function renderNfs() {
  const cur = latest.nfs?.data;
  const recs = recordsOf("nfs");
  const prev = recs.length >= 2 ? recs[recs.length - 2].data : null;
  const dt = prev ? latest.nfs.ts - recs[recs.length - 2].ts : 0;
  const rate = get => {
    if (!prev || dt <= 0) return null;
    const a = get(cur), b = get(prev);
    return a >= b ? (a - b) / dt : null;
  };
  const sumPools = (d, k) => (d.pools || []).reduce((a, p) => a + p[k], 0);

  const box = (k, v, cls) =>
    `<div class="mini ${cls || ""}"><span class="k">${k}</span><span class="v">${v}</span></div>`;

  const clients = cur?.clients || [];

  if (!cur || !cur.present) {
    $("nfs-stats").innerHTML = box("状态", "未启用", "crit");
    $("nfs-now").textContent = "";
  } else {
    const rcTotal = cur.rc.hits + cur.rc.misses + cur.rc.nocache;
    const hit = rcTotal ? 100 * cur.rc.hits / rcTotal : null;
    const reqs = rate(d => d.rpc.calls);
    const rd = rate(d => d.io.read);
    const wr = rate(d => d.io.write);
    const qps = rate(d => sumPools(d, "enqueued"));
    const errs = cur.rpc.badcalls;

    $("nfs-stats").innerHTML = [
      box("线程", cur.threads),
      box("请求", reqs == null ? "–" : fmtNum(reqs) + "/s"),
      box("读", rd == null ? "–" : fmtNum(rd) + "/s"),
      box("写", wr == null ? "–" : fmtNum(wr) + "/s"),
      box("队列压力", qps == null ? "–" : fmtNum(qps) + "/s", qps > 0 ? "warn" : ""),
      box("缓存命中", hit == null ? "–" : fmtPct(hit)),
      box("陈旧句柄", fmtCount(cur.fh.stale), cur.fh.stale > 0 ? "warn" : ""),
      box("错误", fmtCount(errs), errs > 0 ? "warn" : ""),
      box("客户端", clients.length),
      box("调用 v4/v3", `${fmtCount(cur.v4)}/${fmtCount(cur.v3)}`),
    ].join("");

    $("nfs-now").textContent =
      `${clients.length} 客户端 · ${reqs == null ? "–" : fmtNum(reqs) + " req/s"}`;
  }

  const cleanName = n => (n.replace(/^Linux NFSv\d+(\.\d+)?\s*/, "").trim() || n);
  $("nfs-clients").querySelector("tbody").innerHTML = clients.map(c => {
    const status = c.courtesy
      ? `<span class="badge degraded">courtesy</span>`
      : `<span class="badge online">在线</span>`;
    return `<tr>
      <td title="${esc(c.name)}">${esc(cleanName(c.name))}</td>
      <td>${esc(c.addr)}</td>
      <td>${c.minor}</td>
      <td>${c.last_renew ? c.last_renew + "s 前" : "–"}</td>
      <td>${status}</td>
    </tr>`;
  }).join("") || `<tr><td colspan="5" style="color:var(--muted)">无 NFSv4 客户端</td></tr>`;
}

function renderTables() {
  const pools = latest.zfs?.data?.pools || [];
  const sensors = latest.temp?.data?.sensors || [];
  const procs = latest.proc?.data?.procs || [];
  const cpu = latest.cpu?.data;
  const ram = latest.ram?.data;

  // pools
  const tb = $("pools").querySelector("tbody");
  tb.innerHTML = pools.map(p => {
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
  for (const t of sensors) {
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
  $("procs").querySelector("tbody").innerHTML = procs.map(p =>
    `<tr><td>${p.comm}</td><td>${p.pid}</td><td>${fmtPct(p.cpu)}</td><td>${fmtBytes(p.rss)}</td></tr>`
  ).join("") || `<tr><td colspan="4" style="color:var(--muted)">–</td></tr>`;

  renderNfs();

  // header stats
  $("load").textContent = cpu ? cpu.load.map(x => x.toFixed(2)).join(" / ") : "–";
  $("uptime").textContent = cpu ? fmtUptime(cpu.uptime) : "–";

  const bad = pools.filter(p => p.health !== "ONLINE");
  $("health").textContent = bad.length
    ? `⚠ ${bad.map(p => `${p.name}:${p.health}`).join("  ")}`
    : (pools.length ? "所有池 ONLINE" : "无 ZFS 池");
  $("health").style.color = bad.length ? "var(--orange)" : "var(--muted)";

  // card corner values
  const lastCpu = charts.cpu.series[0].pts.at(-1);
  $("cpu-now").textContent = lastCpu ? fmtPct(lastCpu.v) : "";
  const lastMem = charts.mem.series[0].pts.at(-1);
  $("mem-now").textContent = lastMem
    ? fmtPct(lastMem.v) + (ram ? " · " + fmtBytes(ram.total - ram.avail) : "") : "";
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
  const batch = await jget(`/api/history?seconds=${range}&points=1200`);
  resetFromRecords(batch);
  rebuildSeries();
  renderTables();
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

    // data frames are JSON arrays of typed records
    if (Array.isArray(msg)) {
      appendRecords(msg);
      return;
    }

    if (msg.type === "hello") {
      meta = msg.meta || meta;
      if (meta.hostname) $("hostname").textContent = meta.hostname;
      if (meta.interval) {
        interval = meta.interval;
        $("interval").textContent = interval;
      }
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

  // restore previously selected time range (chart resolution)
  const savedRange = +localStorage.getItem("nasmon.range");
  if (rangeSecs.includes(savedRange)) range = savedRange;

  $("range-nav").querySelectorAll("button").forEach(b => {
    b.classList.toggle("active", +b.dataset.sec === range);
    b.addEventListener("click", () => {
      $("range-nav").querySelectorAll("button").forEach(x => x.classList.remove("active"));
      b.classList.add("active");
      range = +b.dataset.sec;
      localStorage.setItem("nasmon.range", range);
      loadHistory();
    });
  });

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
