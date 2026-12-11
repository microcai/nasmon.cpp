// nasmon dashboard — vanilla JS, no external assets
//
// v3 data model: every series is identified by a key like "io:sda:procfs"
// or "temp:exp-0-disk-1 sda:hwmon". The backend stores per-entity records;
// counter kinds store deltas between passes, so rates here are
// sum(deltas) / Δts. Duplicate temperature sources (hwmon vs smart) are
// already deduplicated server-side.
(() => {
"use strict";

const $ = id => document.getElementById(id);
const rangeSecs = [600, 3600, 21600, 86400];
let range = 3600;
let interval = 5;
let meta = { series: [] };
let history = {};   // key -> {kind, entity, display, source, points:[{ts,data}]}
let lastTs = {};    // key -> newest ts already ingested
let ws = null;
let wsRetry = 0;
let cmdId = 0;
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
const fmtHours = h => h == null || h < 0 ? "–" : fmtCount(h) + "h";
const fmtDateTime = ts => ts ? new Date(ts * 1000).toLocaleString() : "–";
const fmtAgo = ts => {
  if (!ts) return "–";
  const s = Math.max(0, Math.floor(Date.now() / 1000) - ts);
  return s < 60 ? `${s}s 前` : `${fmtUptime(s)}前`;
};
// client names and bay labels come from outside: never inject raw HTML
const esc = s => String(s).replace(/[&<>"']/g,
  c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));

async function jget(url) {
  const r = await fetch(url);
  if (!r.ok) throw new Error(url + " -> " + r.status);
  return r.json();
}

// ---------------------------------------------------------------- series

function seriesKeys(kind) {
  return Object.keys(history).filter(k => history[k].kind === kind);
}

function latestOf(key) {
  const h = history[key];
  return h && h.points.length ? h.points[h.points.length - 1] : null;
}

// sum deltas of several series per timestamp bucket, divide by Δts
function sumRate(keys, field, scale = 1) {
  const buckets = new Map();
  for (const k of keys)
    for (const p of history[k].points)
      buckets.set(p.ts, (buckets.get(p.ts) ?? 0) + (p.data[field] ?? 0));
  const sorted = [...buckets.entries()].sort((a, b) => a[0] - b[0]);
  const pts = [];
  for (let i = 1; i < sorted.length; i++) {
    const dt = sorted[i][0] - sorted[i - 1][0];
    if (dt > 0) pts.push({ t: sorted[i][0], v: Math.max(0, sorted[i][1]) * scale / dt });
  }
  return pts;
}

// ---------------------------------------------------------------- charts

// series: [{name, color, pts: [{t, v}]}]
const charts = {
  cpumem: { el: "chart-cpumem", pct: true, series: [
    { name: "CPU", color: "#58a6ff", pts: [] },
    { name: "内存", color: "#d29922", pts: [] } ] },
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

  // anchor the window to this chart's newest sample, not the wall clock:
  // a chart with no fresh data stays frozen, and browser/server clock skew
  // no longer leaves a gap at the right edge. hidden series still count so
  // toggling a chip does not shift the window.
  let t1 = 0;
  for (const s of chart.series)
    if (s.pts.length && s.pts[s.pts.length - 1].t > t1) t1 = s.pts[s.pts.length - 1].t;
  if (!t1) return;  // nothing sampled yet: leave the canvas blank
  const t0 = t1 - range;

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

// rebuild all derived series from the grouped history
function rebuildSeries() {
  charts.cpumem.series.forEach(s => s.pts = []);
  charts.net.series.forEach(s => s.pts = []);
  charts.io.series.forEach(s => s.pts = []);

  for (const k of seriesKeys("cpu"))
    for (const p of history[k].points)
      charts.cpumem.series[0].pts.push({ t: p.ts, v: p.data.busy });

  for (const k of seriesKeys("ram"))
    for (const p of history[k].points)
      if (p.data.total > 0)
        charts.cpumem.series[1].pts.push({ t: p.ts, v: 100 * (p.data.total - p.data.avail) / p.data.total });

  charts.net.series[0].pts = sumRate(seriesKeys("net"), "rx");
  charts.net.series[1].pts = sumRate(seriesKeys("net"), "tx");
  charts.io.series[0].pts = sumRate(seriesKeys("io"), "rd", 512);
  charts.io.series[1].pts = sumRate(seriesKeys("io"), "wr", 512);

  rebuildTempSeries();
}

// one line per temperature series (deduplicated by the backend);
// disk temps live in the smart_temp kind, board temps in temp
function rebuildTempSeries() {
  const keys = [...seriesKeys("temp"), ...seriesKeys("smart_temp")];
  const prevOn = new Map(charts.temp.series.map(x => [x.name, x.on]));

  charts.temp.series = keys.map((k, i) => ({
    key: k,
    name: history[k].display || history[k].entity || k,
    color: `hsl(${(i * 137.5) % 360} 70% 60%)`,
    pts: history[k].points.map(p => ({ t: p.ts, v: p.data.c })),
    on: prevOn.has(history[k].display || history[k].entity)
      ? prevOn.get(history[k].display || history[k].entity)
      : undefined,
  }));

  // first load: enable the three hottest sensors so the chart isn't empty
  if (prevOn.size === 0 && charts.temp.series.length) {
    const hottest = [...charts.temp.series].sort((a, b) =>
      (b.pts.at(-1)?.v ?? 0) - (a.pts.at(-1)?.v ?? 0));
    for (const x of hottest.slice(0, 3)) x.on = true;
  }
}

// replace the whole dataset from /api/history's grouped object
function resetFromHistory(grouped) {
  history = {};
  lastTs = {};
  for (const [key, g] of Object.entries(grouped || {})) {
    const points = (g.points || []).map(p => ({ ts: p.ts, data: p.data }));
    history[key] = {
      kind: g.kind, entity: g.entity || "",
      display: g.display || g.entity || g.kind, source: g.source, points,
    };
    if (points.length) lastTs[key] = points[points.length - 1].ts;
  }
}

// merge one pushed array of flat records
function appendRecords(batch) {
  let added = false;
  for (const r of batch) {
    if (!r || !r.type || !r.ts) continue;
    const key = r.entity ? `${r.type}:${r.entity}:${r.source}` : r.type;
    if (!history[key]) {
      const known = (meta.series || []).find(s => s.key === key);
      history[key] = {
        kind: r.type, entity: r.entity || "",
        display: known ? known.display : (r.entity || r.type),
        source: r.source, points: [],
      };
    }
    if (r.ts <= (lastTs[key] || 0)) continue;
    lastTs[key] = r.ts;
    history[key].points.push({ ts: r.ts, data: r.data });
    added = true;
  }
  if (!added) return;

  // prune relative to the newest data timestamp, not the browser clock, so
  // sparse series (smart every N passes) are not pruned early by clock skew
  let maxTs = 0;
  for (const h of Object.values(history))
    if (h.points.length && h.points[h.points.length - 1].ts > maxTs)
      maxTs = h.points[h.points.length - 1].ts;
  const cutoff = maxTs - range - 5;
  for (const h of Object.values(history))
    h.points = h.points.filter(p => p.ts >= cutoff);

  rebuildSeries();
  renderTables();
  redrawAll();
}

// ---------------------------------------------------------------- tables

// NFS server health + client sessions. v3 nfsd counters are already deltas,
// so rates are delta / Δts of the two newest records.
function renderNfs() {
  const nfsKeys = seriesKeys("nfs");
  const pts = nfsKeys.length ? history[nfsKeys[0]].points : [];
  const cur = pts.at(-1)?.data;
  const prev = pts.length >= 2 ? pts[pts.length - 2].data : null;
  const dt = pts.length >= 2 ? pts.at(-1).ts - pts[pts.length - 2].ts : 0;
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

// systemd-machined containers/VMs: one record per machine, newest record
// wins. state is opening/running/closing; class is container/vm.
function renderMachines() {
  const typeText = c => c === "container" ? "容器"
    : c === "vm" ? "虚拟机" : (c || "–");
  const badge = s => {
    const cls = s === "running" ? "online" : s === "opening" ? "degraded" : "faulted";
    return `<span class="badge ${cls}">${esc(s || "?")}</span>`;
  };

  const rows = [];
  let running = 0;
  for (const k of seriesKeys("machine")) {
    const rec = latestOf(k);
    if (!rec) continue;
    const d = rec.data || {};
    if (d.state === "running") running++;
    const name = history[k].display || history[k].entity || k;
    const cls = d.state === "running" ? "" : d.state === "opening" ? "warn" : "crit";
    rows.push({
      name,
      html: `<tr class="${cls}">
        <td title="${esc(name)}">${esc(name)}</td>
        <td>${esc(typeText(d.class))}</td>
        <td>${badge(d.state)}</td>
        <td>${d.leader ? d.leader : "–"}</td>
        <td title="${esc(fmtDateTime(d.started))}">${fmtAgo(d.started)}</td>
      </tr>`,
    });
  }
  rows.sort((a, b) => a.name.localeCompare(b.name));

  $("machines").querySelector("tbody").innerHTML = rows.map(r => r.html).join("")
    || `<tr><td colspan="5" style="color:var(--muted)">无容器 / 虚拟机（machined 未运行？）</td></tr>`;
  $("machines-now").textContent = rows.length
    ? `${rows.length} 个 · ${running} 运行`
      + (running < rows.length ? ` · ${rows.length - running} 异常` : "")
    : "";
}

// per-disk SMART health summary from the newest smart_health records
function renderDiskHealth() {
  const rows = [];
  for (const k of seriesKeys("smart_health")) {
    const rec = latestOf(k);
    if (!rec) continue;
    const d = rec.data;
    const cls = d.status === 2 ? "crit"
      : d.reallocated > 0 || d.pending > 0 || d.uncorrectable > 0 ||
        d.media_errors > 0 ? "warn" : "";
    const badge = d.status === 1 ? `<span class="badge online">PASSED</span>`
      : d.status === 2 ? `<span class="badge faulted">FAILED</span>`
      : `<span class="badge degraded">?</span>`;
    const wear = d.wear_pct >= 0 ? `${d.wear_pct}%` : "–";
    rows.push(`<tr class="${cls}">
      <td>${esc(history[k].display || k)}</td>
      <td>${badge}</td>
      <td>${fmtHours(d.power_on_hours)}</td>
      <td>${fmtCount(d.reallocated)}</td>
      <td>${fmtCount(d.pending)}</td>
      <td>${fmtCount(d.uncorrectable)}</td>
      <td>${fmtCount(d.media_errors)}</td>
      <td>${wear}</td>
    </tr>`);
  }
  $("disk-health").querySelector("tbody").innerHTML = rows.join("")
    || `<tr><td colspan="8" style="color:var(--muted)">无 SMART 数据（smartctl 不可用？）</td></tr>`;
}

function renderTables() {
  // zfs pools: one record per pool
  const pools = [];
  for (const k of seriesKeys("zfs")) {
    const rec = latestOf(k);
    if (rec) pools.push({ display: history[k].display || rec.data.name, ...rec.data });
  }
  const tb = $("pools").querySelector("tbody");
  tb.innerHTML = pools.map(p => {
    const cls = p.cap >= 90 ? "crit" : p.cap >= 80 ? "warn" : "";
    const health = p.health.toLowerCase();
    return `<tr>
      <td>${esc(p.display)}</td>
      <td style="min-width:110px"><div class="bar-wrap"><div class="bar ${cls}" style="width:${p.cap}%"></div></div></td>
      <td>${fmtBytes(p.alloc)} / ${fmtBytes(p.size)}</td>
      <td>${p.frag}%</td>
      <td><span class="badge ${health}">${esc(p.health)}</span></td>
    </tr>`;
  }).join("") || `<tr><td colspan="5" style="color:var(--muted)">无 ZFS 池</td></tr>`;

  // temps grouped: nvme -> bay disks -> other disks -> board sensors;
  // each display name belongs to its FIRST matching group only
  const tmax = {};
  for (const k of [...seriesKeys("temp"), ...seriesKeys("smart_temp")]) {
    const rec = latestOf(k);
    if (!rec) continue;
    const label = history[k].display || history[k].entity || k;
    if (!(label in tmax) || rec.data.c > tmax[label]) tmax[label] = rec.data.c;
  }
  const tempGroups = [
    { title: "NVMe",      match: l => /nvme/.test(l) },
    { title: "盘位硬盘",  match: l => /disk-\d+/.test(l) },
    { title: "其他硬盘",  match: l => /\bsd[a-z]\b/.test(l) },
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
        return `<div class="temp ${cls}"><span class="label" title="${esc(label)}">${esc(label)}</span><span class="value">${c.toFixed(1)}°C</span></div>`;
      }).join("") + "</div></div>";
  }).join("") || `<span style="color:var(--muted)">无温度传感器</span>`;

  // temperature-history chips + hottest-sensor corner value
  $("temp-chips").innerHTML = charts.temp.series.map(ser =>
    `<button class="chip ${ser.on !== false ? "on" : ""}" data-sensor="${esc(ser.name)}" style="--c:${ser.color}">${esc(ser.name)}</button>`
  ).join("");
  const hottest = Object.entries(tmax).sort((a, b) => b[1] - a[1])[0];
  $("temp-now").textContent = hottest ? `最热 ${hottest[0]} ${hottest[1].toFixed(0)}°C` : "";

  // procs: one bundled record per pass
  const procRec = latestOf(seriesKeys("proc")[0] ?? "");
  const procs = procRec?.data?.procs || [];
  $("procs").querySelector("tbody").innerHTML = procs.map(p =>
    `<tr><td>${esc(p.comm)}</td><td>${p.pid}</td><td>${fmtPct(p.cpu)}</td><td>${fmtBytes(p.rss)}</td></tr>`
  ).join("") || `<tr><td colspan="4" style="color:var(--muted)">–</td></tr>`;

  renderDiskHealth();
  renderNfs();
  renderMachines();

  // header stats
  const cpuRec = latestOf("cpu");
  $("load").textContent = cpuRec ? cpuRec.data.load.map(x => x.toFixed(2)).join(" / ") : "–";
  $("uptime").textContent = cpuRec ? fmtUptime(cpuRec.data.uptime) : "–";

  const bad = pools.filter(p => p.health !== "ONLINE");
  $("health").textContent = bad.length
    ? `⚠ ${bad.map(p => `${p.display}:${p.health}`).join("  ")}`
    : (pools.length ? "所有池 ONLINE" : "无 ZFS 池");
  $("health").style.color = bad.length ? "var(--orange)" : "var(--muted)";

  // card corner values
  const lastCpu = charts.cpumem.series[0].pts.at(-1);
  const lastMem = charts.cpumem.series[1].pts.at(-1);
  const ramRec = latestOf("ram");
  $("cpumem-now").textContent = lastCpu
    ? `CPU ${fmtPct(lastCpu.v)} · 内存 ${lastMem ? fmtPct(lastMem.v) : "–"}`
      + (ramRec ? " · " + fmtBytes(ramRec.data.total - ramRec.data.avail) : "")
    : "";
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
  const grouped = await jget(`/api/history?seconds=${range}&points=1200`);
  resetFromHistory(grouped);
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

    // data frames are JSON arrays of per-entity records
    if (Array.isArray(msg)) {
      appendRecords(msg);
      return;
    }

    if (msg.type === "hello") {
      // hello only carries host info: merge it so /api/meta's series list survives
      meta = { ...meta, ...(msg.meta || {}) };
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
