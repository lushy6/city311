// city311 dashboard: plain DOM + SVG, no framework. Data values are always set with textContent.
"use strict";

const SVG = "http://www.w3.org/2000/svg";
const fmt = new Intl.NumberFormat("en-US");
const pct = new Intl.NumberFormat("en-US", { style: "percent", maximumFractionDigits: 1 });
const tip = document.getElementById("tip");

function el(tag, attrs = {}, text) {
  const node = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, v);
  if (text !== undefined) node.textContent = text;
  return node;
}

function svgEl(tag, attrs = {}, text) {
  const node = document.createElementNS(SVG, tag);
  for (const [k, v] of Object.entries(attrs)) node.setAttribute(k, v);
  if (text !== undefined) node.textContent = text;
  return node;
}

async function getJSON(url) {
  const res = await fetch(url, { headers: { Accept: "application/json" } });
  if (res.status === 404) return null; // "nothing loaded yet" is an empty state, not an error
  if (!res.ok) throw new Error(`${url} returned ${res.status}`);
  return res.json();
}

function setState(root, state, message, retry) {
  painters.delete(root.id);
  root.dataset.state = state;
  root.replaceChildren();
  const p = el("p", { class: "state-msg", role: state === "error" ? "alert" : "status" }, message);
  root.append(p);
  if (retry) {
    const b = el("button", { type: "button" }, "Try again");
    b.addEventListener("click", retry);
    root.append(b);
  }
}

// ---------- tooltip ----------

function showTip(evt, title, body) {
  tip.replaceChildren(el("strong", {}, title), document.createTextNode(body));
  tip.hidden = false;
  const pad = 12;
  const r = tip.getBoundingClientRect();
  let x = evt.clientX + pad, y = evt.clientY + pad;
  if (x + r.width > window.innerWidth - 8) x = evt.clientX - r.width - pad;
  if (y + r.height > window.innerHeight - 8) y = evt.clientY - r.height - pad;
  tip.style.left = `${x}px`;
  tip.style.top = `${y}px`;
}
function hideTip() { tip.hidden = true; }

// ---------- table view ----------

function tableView(caption, columns, rows) {
  const d = el("details", { class: "table-view" });
  d.append(el("summary", {}, "Show as table"));
  const wrap = el("div", { class: "table-scroll" });
  const t = el("table");
  t.append(el("caption", { class: "visually-hidden" }, caption));
  const head = el("tr");
  for (const c of columns) head.append(el("th", { scope: "col", class: c.num ? "num" : "" }, c.label));
  const thead = el("thead");
  thead.append(head);
  t.append(thead);
  const body = el("tbody");
  for (const r of rows) {
    const tr = el("tr");
    columns.forEach((c, i) => tr.append(el(i === 0 ? "th" : "td", i === 0 ? { scope: "row" } : { class: c.num ? "num" : "" }, r[i])));
    body.append(tr);
  }
  t.append(body);
  wrap.append(t);
  d.append(wrap);
  return d;
}

// ---------- charts ----------

function niceMax(v) {
  if (v <= 0) return 1;
  const p = 10 ** Math.floor(Math.log10(v));
  for (const m of [1, 2, 2.5, 5, 10]) if (m * p >= v) return m * p;
  return 10 * p;
}

/** Horizontal bars: one row per item, label left, value right. */
function hbar(items, { label, value, format, summary, width }) {
  const W = width, narrow = W < 480;
  const rowH = 28, labelW = narrow ? 112 : 170, valueW = 64, maxChars = narrow ? 15 : 24;
  const H = items.length * rowH;
  const max = niceMax(Math.max(...items.map(value)));
  const plotW = W - labelW - valueW;
  const s = svgEl("svg", { class: "chart", viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": summary });
  items.forEach((d, i) => {
    const y = i * rowH;
    const w = Math.max(2, (value(d) / max) * plotW);
    const name = label(d);
    const shown = name.length > maxChars ? name.slice(0, maxChars - 1) + "…" : name;
    s.append(svgEl("text", { class: "label", x: labelW - 8, y: y + rowH / 2 + 4, "text-anchor": "end" }, shown));
    const bar = svgEl("rect", { class: "bar", x: labelW, y: y + 6, width: w, height: rowH - 12, rx: 4 });
    s.append(bar);
    s.append(svgEl("text", { class: "value", x: labelW + w + 6, y: y + rowH / 2 + 4 }, format(value(d))));
    const hit = svgEl("rect", { class: "hit", x: 0, y, width: W, height: rowH });
    hit.addEventListener("pointermove", (e) => { bar.classList.add("on"); showTip(e, name, format(value(d))); });
    hit.addEventListener("pointerleave", () => { bar.classList.remove("on"); hideTip(); });
    s.append(hit);
  });
  return s;
}

/** Vertical columns over an ordered x (months). */
function columns(items, { label, value, format, summary, tick, width }) {
  const W = width, H = 220, left = 48, bottom = 24, top = 8;
  const plotH = H - bottom - top, plotW = W - left;
  const max = niceMax(Math.max(...items.map(value)));
  const step = plotW / items.length, gap = 2;
  const s = svgEl("svg", { class: "chart", viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": summary });
  for (let k = 0; k <= 4; k++) {
    const v = (max * k) / 4, y = top + plotH - (v / max) * plotH;
    s.append(svgEl("line", { class: "gridline", x1: left, x2: W, y1: y, y2: y }));
    s.append(svgEl("text", { class: "axis", x: left - 6, y: y + 4, "text-anchor": "end" }, tick(v)));
  }
  items.forEach((d, i) => {
    const h = Math.max(2, (value(d) / max) * plotH);
    const x = left + i * step + gap / 2;
    const bar = svgEl("rect", { class: "bar", x, y: top + plotH - h, width: step - gap, height: h, rx: 4 });
    // Square off the baseline end: 4px rounding only at the data end.
    s.append(bar, svgEl("rect", { class: "bar", x, y: top + plotH - Math.min(h, 4), width: step - gap, height: Math.min(h, 4) }));
    if (i % Math.ceil(items.length / (W < 480 ? 4 : 6)) === 0)
      s.append(svgEl("text", { class: "axis", x: x + (step - gap) / 2, y: H - 6, "text-anchor": "middle" }, label(d)));
    const hit = svgEl("rect", { class: "hit", x: left + i * step, y: top, width: step, height: plotH });
    hit.addEventListener("pointermove", (e) => { bar.classList.add("on"); showTip(e, label(d), format(value(d))); });
    hit.addEventListener("pointerleave", () => { bar.classList.remove("on"); hideTip(); });
    s.append(hit);
  });
  return s;
}

/** Single-series line with a crosshair tooltip. */
function line(items, { label, value, format, summary, tick, yMin = 0, yMax, width }) {
  const W = width, H = 220, left = 48, right = 8, bottom = 24, top = 8;
  const plotH = H - bottom - top, plotW = W - left - right;
  const max = yMax ?? niceMax(Math.max(...items.map(value)));
  const x = (i) => left + (items.length === 1 ? plotW / 2 : (i / (items.length - 1)) * plotW);
  const y = (v) => top + plotH - ((v - yMin) / (max - yMin)) * plotH;
  const s = svgEl("svg", { class: "chart", viewBox: `0 0 ${W} ${H}`, role: "img", "aria-label": summary });
  for (let k = 0; k <= 4; k++) {
    const v = yMin + ((max - yMin) * k) / 4;
    s.append(svgEl("line", { class: "gridline", x1: left, x2: W - right, y1: y(v), y2: y(v) }));
    s.append(svgEl("text", { class: "axis", x: left - 6, y: y(v) + 4, "text-anchor": "end" }, tick(v)));
  }
  const every = Math.ceil(items.length / (W < 480 ? 4 : 6));
  items.forEach((d, i) => {
    if (i % every === 0) s.append(svgEl("text", { class: "axis", x: x(i), y: H - 6, "text-anchor": "middle" }, label(d).slice(5)));
  });
  s.append(svgEl("path", { class: "line", d: items.map((d, i) => `${i ? "L" : "M"}${x(i)},${y(value(d))}`).join("") }));
  const cross = svgEl("line", { class: "cross", y1: top, y2: top + plotH, visibility: "hidden" });
  const dot = svgEl("circle", { class: "dot", r: 5, visibility: "hidden" });
  s.append(cross, dot);
  const hit = svgEl("rect", { class: "hit", x: left, y: top, width: plotW, height: plotH });
  hit.addEventListener("pointermove", (e) => {
    const box = s.getBoundingClientRect();
    const px = ((e.clientX - box.left) / box.width) * W;
    const i = Math.max(0, Math.min(items.length - 1, Math.round(((px - left) / plotW) * (items.length - 1))));
    const d = items[i];
    cross.setAttribute("x1", x(i)); cross.setAttribute("x2", x(i)); cross.setAttribute("visibility", "visible");
    dot.setAttribute("cx", x(i)); dot.setAttribute("cy", y(value(d))); dot.setAttribute("visibility", "visible");
    showTip(e, label(d), format(value(d)));
  });
  hit.addEventListener("pointerleave", () => { cross.setAttribute("visibility", "hidden"); dot.setAttribute("visibility", "hidden"); hideTip(); });
  s.append(hit);
  return s;
}

// ---------- responsive mounting ----------

// Charts are drawn at their container's pixel width (so text stays 11-12px at any size) and redrawn on resize.
// The table view is created once, so an opened table stays open across redraws.
const painters = new Map();
function mount(root, draw, table, maxWidth = 1200) {
  const slot = el("div", { class: "chart-slot" });
  root.dataset.state = "ready";
  root.replaceChildren(slot, table);
  const paint = () => slot.replaceChildren(draw(Math.max(280, Math.min(maxWidth, Math.floor(root.clientWidth)))));
  painters.set(root.id, paint);
  paint();
}
let resizeTimer;
window.addEventListener("resize", () => {
  clearTimeout(resizeTimer);
  resizeTimer = setTimeout(() => painters.forEach((paint) => paint()), 120);
});

// ---------- sections ----------

const STATUS_ICON = {
  ok: "M3 8.5l3 3 7-7",
  failed: "M4 4l8 8M12 4l-8 8",
  running: "M8 3v5l3 2",
};

function statusBadge(status) {
  const span = el("span", { class: `status ${status}` });
  const icon = svgEl("svg", { width: 16, height: 16, viewBox: "0 0 16 16", "aria-hidden": "true" });
  icon.append(svgEl("path", { d: STATUS_ICON[status] || STATUS_ICON.running, stroke: "currentColor", "stroke-width": 2, fill: "none", "stroke-linecap": "round" }));
  span.append(icon, document.createTextNode({ ok: "Healthy", failed: "Failed", running: "Running" }[status] || status));
  return span;
}

async function loadSummary() {
  const root = document.getElementById("summary");
  try {
    const s = await getJSON("/api/summary");
    if (!s) return setState(root, "empty", "No scan report loaded yet. Run the loader (docker compose up) to fill this in.");
    root.dataset.state = "ready";
    root.replaceChildren();
    const tiles = [
      ["Requests scanned", fmt.format(s.rows)],
      ["Rejected rows", fmt.format(s.bad_rows)],
      ["Agencies", fmt.format(s.agencies)],
      ["Complaint types", fmt.format(s.complaint_types)],
    ];
    for (const [k, v] of tiles) {
      const t = el("div", { class: "tile" });
      t.append(el("div", { class: "label" }, k), el("div", { class: "value" }, v));
      root.append(t);
    }
  } catch (e) {
    setState(root, "error", `Could not load the summary (${e.message}).`, loadSummary);
  }
}

async function loadPipeline() {
  const root = document.getElementById("pipeline");
  try {
    const runs = await getJSON("/api/pipeline/runs?limit=5");
    if (!runs || !runs.length) return setState(root, "empty", "The nightly pipeline has not run against this database yet.");
    const r = runs[0];
    root.dataset.state = "ready";
    root.replaceChildren(statusBadge(r.status));
    const when = r.finished_at || r.started_at;
    root.append(el("p", { class: "run-meta" },
      `${r.message || ""} · days ${r.first_day} to ${r.last_day} · ${new Date(/(Z|[+-]\d\d:\d\d)$/.test(when) ? when : when + "Z").toLocaleString()}`));  // SQLite drops the offset; it is UTC
    if (r.failed_checks.length) {
      const ul = el("ul", { class: "checks" });
      for (const c of r.failed_checks) ul.append(el("li", {}, `${c.severity}: ${c.name} (${c.day}): ${c.detail}`));
      root.append(ul);
    }
  } catch (e) {
    setState(root, "error", `Could not load pipeline status (${e.message}).`, loadPipeline);
  }
}

async function loadDaily() {
  const a = document.getElementById("daily"), b = document.getElementById("share");
  try {
    const days = await getJSON("/api/daily?days=28");
    if (!days || !days.length) {
      setState(a, "empty", "No daily data yet: the nightly pipeline fills this.");
      return setState(b, "empty", "No daily data yet.");
    }
    const first = days[0].day, last = days[days.length - 1].day;
    mount(a, (width) =>
      line(days, { width, label: (d) => d.day, value: (d) => d.requests, format: (v) => `${fmt.format(v)} requests`, tick: (v) => fmt.format(v),
        summary: `Line chart of requests per day from ${first} to ${last}; range ${fmt.format(Math.min(...days.map((d) => d.requests)))} to ${fmt.format(Math.max(...days.map((d) => d.requests)))}.` }),
      tableView("Requests per day", [{ label: "Day" }, { label: "Requests", num: true }], days.map((d) => [d.day, fmt.format(d.requests)])));
    mount(b, (width) =>
      line(days, { width, label: (d) => d.day, value: (d) => d.share_closed_24h ?? 0, format: (v) => `${pct.format(v)} closed within 24 h`, tick: (v) => pct.format(v), yMax: 1,
        summary: `Line chart of the share of requests closed within 24 hours per day from ${first} to ${last}.` }),
      tableView("Share closed within 24 hours", [{ label: "Day" }, { label: "Closed ≤ 24 h", num: true }, { label: "Share", num: true }],
        days.map((d) => [d.day, fmt.format(d.closed_24h), d.share_closed_24h == null ? "–" : pct.format(d.share_closed_24h)])));
  } catch (e) {
    setState(a, "error", `Could not load daily data (${e.message}).`, loadDaily);
    setState(b, "error", "Could not load daily data.");
  }
}

async function loadBoroughs() {
  const root = document.getElementById("borough");
  try {
    const rows = await getJSON("/api/boroughs");
    const known = (rows || []).filter((r) => r.median_close_hours != null && r.borough.toUpperCase() !== "UNSPECIFIED");
    if (!known.length) return setState(root, "empty", "No borough data loaded yet.");
    known.sort((x, y) => y.median_close_hours - x.median_close_hours);
    mount(root, (width) =>
      hbar(known, { width, label: (d) => d.borough, value: (d) => d.median_close_hours, format: (v) => `${v.toFixed(1)} h`,
        summary: `Bar chart of median hours to close by borough, longest ${known[0].borough} at ${known[0].median_close_hours.toFixed(1)} hours.` }),
      tableView("Median hours to close by borough", [{ label: "Borough" }, { label: "Requests", num: true }, { label: "Closed", num: true }, { label: "Median hours", num: true }],
        known.map((r) => [r.borough, fmt.format(r.requests), fmt.format(r.closed), r.median_close_hours.toFixed(2)])));
  } catch (e) {
    setState(root, "error", `Could not load boroughs (${e.message}).`, loadBoroughs);
  }
}

async function loadMonths() {
  const root = document.getElementById("month");
  try {
    const rows = await getJSON("/api/months");
    if (!rows || !rows.length) return setState(root, "empty", "No monthly data loaded yet.");
    mount(root, (width) =>
      columns(rows, { width, label: (d) => d.month, value: (d) => d.requests, format: (v) => `${fmt.format(v)} requests`, tick: (v) => `${Math.round(v / 1000)}k`,
        summary: `Column chart of requests per month from ${rows[0].month} to ${rows[rows.length - 1].month}.` }),
      tableView("Requests per month", [{ label: "Month" }, { label: "Requests", num: true }], rows.map((r) => [r.month, fmt.format(r.requests)])));
  } catch (e) {
    setState(root, "error", `Could not load months (${e.message}).`, loadMonths);
  }
}

let complaintSeq = 0;
async function loadComplaints(q = "") {
  const root = document.getElementById("complaints");
  const count = document.getElementById("complaint-count");
  const seq = ++complaintSeq; // ignore responses that arrive after a newer query
  try {
    const url = `/api/complaint-types?limit=15${q ? `&q=${encodeURIComponent(q)}` : ""}`;
    const rows = await getJSON(url);
    if (seq !== complaintSeq) return;
    if (!rows || !rows.length) {
      count.textContent = q ? `No complaint types match “${q}”.` : "";
      return setState(root, "empty", q ? "No matches. Try a shorter word." : "No complaint data loaded yet.");
    }
    count.textContent = q ? `${rows.length} complaint type${rows.length === 1 ? "" : "s"} match “${q}”${rows.length === 15 ? " (top 15 shown)" : ""}.` : "Top 15 by request count.";
    mount(root, (width) =>
      hbar(rows, { width, label: (d) => d.complaint_type, value: (d) => d.requests, format: (v) => fmt.format(v),
        summary: `Bar chart of request counts for ${rows.length} complaint types; most frequent is ${rows[0].complaint_type} with ${fmt.format(rows[0].requests)}.` }),
      tableView("Complaint types by request count", [{ label: "Complaint type" }, { label: "Requests", num: true }], rows.map((r) => [r.complaint_type, fmt.format(r.requests)])), 900);
  } catch (e) {
    if (seq !== complaintSeq) return;
    setState(root, "error", `Could not load complaint types (${e.message}).`, () => loadComplaints(q));
  }
}

function wireSearch() {
  const input = document.getElementById("complaint-q");
  let timer;
  input.addEventListener("input", () => {
    clearTimeout(timer);
    timer = setTimeout(() => loadComplaints(input.value.trim()), 200);
  });
  document.getElementById("complaint-form").addEventListener("submit", (e) => {
    e.preventDefault();
    clearTimeout(timer);
    loadComplaints(input.value.trim());
  });
  document.getElementById("complaint-clear").addEventListener("click", () => {
    input.value = "";
    input.focus();
    loadComplaints();
  });
}

wireSearch();
loadSummary();
loadPipeline();
loadDaily();
loadBoroughs();
loadMonths();
loadComplaints();
