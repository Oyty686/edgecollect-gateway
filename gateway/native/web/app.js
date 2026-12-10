'use strict';

/* EdgeCollect 前端：SSE 快照 + 设备卡片 + 曲线 + 设备管理（REST CRUD） */

const MAX_POINTS = 300;      // 每序列保留点数
const GAP_MS = 4000;         // 超过该间隔视为断线，曲线断开
const WATCHDOG_MS = 3500;    // 超过该时间没收到快照 -> 显示离线

const state = {
  devices: new Map(),        // id -> device
  series: new Map(),         // "id|point" -> [{ts, v}]
  selected: { device: null, point: null },
  lastRecv: 0,
  paused: false,
  editing: null,             // 正在编辑的设备 id（null 表示新增）
  timer: null,
  updates: {},               // device id -> 最近一次 firmware-check 结果
};

const $ = (id) => document.getElementById(id);

/* ---------------- 工具 ---------------- */

function fmtNum(v, scale) {
  if (v === null || v === undefined || Number.isNaN(v)) return '--';
  const n = Number(v);
  if (!Number.isFinite(n)) return '--';
  // 有 scale 就按精度显示：scale=0.01 -> 两位小数（版本 1.01），0.1 -> 一位
  if (typeof scale === 'number' && scale > 0) {
    const dec = scale >= 1 ? 0 : scale >= 0.1 ? 1 : 2;
    return n.toFixed(dec);
  }
  const a = Math.abs(n);
  if (a >= 1000) return n.toFixed(0);
  if (a >= 100) return n.toFixed(1);
  if (a >= 1) return n.toFixed(1);
  return n.toFixed(2);
}

function fmtUptime(sec) {
  sec = Math.max(0, Math.floor(sec || 0));
  const d = Math.floor(sec / 86400);
  const h = Math.floor((sec % 86400) / 3600);
  const m = Math.floor((sec % 3600) / 60);
  const s = sec % 60;
  if (d) return `${d}天 ${h}h`;
  if (h) return `${h}h ${m}m`;
  if (m) return `${m}m ${s}s`;
  return `${s}s`;
}

function fmtClock(ts) {
  const d = new Date(ts);
  const p = (n) => String(n).padStart(2, '0');
  return `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
}

function fmtAgo(ts) {
  if (!ts) return '从未';
  const s = Math.max(0, (Date.now() - ts) / 1000);
  if (s < 2) return '刚刚';
  if (s < 60) return `${Math.floor(s)} 秒前`;
  if (s < 3600) return `${Math.floor(s / 60)} 分钟前`;
  return `${Math.floor(s / 3600)} 小时前`;
}

function parseParams(d) {
  try {
    const v = typeof d.params === 'string' ? JSON.parse(d.params || '{}') : (d.params || {});
    return v && typeof v === 'object' ? v : {};
  } catch (e) {
    return {};
  }
}

function setLive(ok) {
  const dot = $('live');
  if (ok) dot.classList.add('on');
  else dot.classList.remove('on');
}

function el(tag, cls, text) {
  const n = document.createElement(tag);
  if (cls) n.className = cls;
  if (text !== undefined && text !== null) n.textContent = text;
  return n;
}

/* ---------------- 健康条 ---------------- */

async function refreshHealth() {
  try {
    const res = await fetch('/api/v1/health', { cache: 'no-store' });
    if (!res.ok) throw new Error(res.status);
    const h = await res.json();
    $('hUptime').textContent = fmtUptime(h.uptime_s);
    $('hPolls').textContent = `${h.polls} / ${h.ok} / ${h.fail}`;
    $('hRetry').textContent = `${h.retries} / ${h.dropped}`;
    $('hRows').textContent = h.db_rows >= 0 ? h.db_rows : '--';
    $('hSse').textContent = h.sse_clients;
    $('hMqtt').textContent = h.mqtt_enabled
      ? `${h.mqtt_connected ? '已连接' : '离线'} / ${h.outbox_pending >= 0 ? h.outbox_pending : '--'}`
      : '未启用';
    $('hDev').textContent = h.devices;
  } catch (e) {
    $('hUptime').textContent = '--';
  }
}

/* ---------------- 设备卡片 ---------------- */

function renderDevices() {
  const box = $('devices');
  box.innerHTML = '';
  const list = [...state.devices.values()];

  if (!list.length) {
    const empty = el('div', 'panel muted', '还没有设备。点下方「新增设备」添加一台。');
    empty.style.gridColumn = '1 / -1';
    box.appendChild(empty);
    return;
  }

  for (const d of list) {
    const st = d.status || {};
    const online = !!st.online;
    const card = el('div', 'card');

    const head = el('div', 'card-head');
    const left = el('div');
    left.appendChild(el('div', 'card-title', d.name || d.id));
    const params = parseParams(d);
    left.appendChild(el('div', 'card-sub',
      `${d.id} · ${d.driver} · slave ${params.slave !== undefined ? params.slave : '?'} · ${d.interval_ms}ms`));
    head.appendChild(left);
    const actions = el('div', 'card-actions');
    const otaBtn = el('button', 'ota-btn', '升级');
    otaBtn.type = 'button';
    otaBtn.dataset.id = d.id;
    otaBtn.title = '上传 .bin 固件并远程升级该设备';
    actions.appendChild(otaBtn);
    const upd = state.updates[d.id];
    if (upd && upd.current_version > 0 && !upd.up_to_date && upd.latest_version > 0) {
      const up = el('button', 'upd-badge', '可升级 ' + upd.latest_text);
      up.type = 'button';
      up.title = '点击推送 ' + upd.release_id + ' 到该设备';
      up.onclick = () => pushRelease(d.id, upd.release_id);
      actions.appendChild(up);
    }
    actions.appendChild(el('span', 'badge ' + (online ? 'ok' : 'bad'), online ? '在线' : '离线'));
    head.appendChild(actions);
    card.appendChild(head);

    const vals = el('div', 'values');
    const values = st.values || {};
    const shown = d.points.slice(0, 4);
    for (const p of shown) {
      const v = values[p.key];
      const wrap = el('div', 'value');
      wrap.appendChild(el('div', 'k', p.label || p.key));
      const big = el('div', 'v', fmtNum(v, p.scale));
      if (p.unit) big.appendChild(el('small', '', ' ' + p.unit));
      wrap.appendChild(big);
      vals.appendChild(wrap);
    }
    if (!shown.length) vals.appendChild(el('div', 'muted small', '未配置点位'));
    card.appendChild(vals);

    const foot = el('div', 'card-foot');
    foot.appendChild(el('span', '', `RTT ${st.rtt_ms >= 0 ? st.rtt_ms + ' ms' : '--'}`));
    foot.appendChild(el('span', '', `帧数 ${st.frames || 0}`));
    foot.appendChild(el('span', '', `最近 ${fmtAgo(st.last_seen)}`));
    if (st.last_error && !online) foot.appendChild(el('span', 'err', st.last_error));
    card.appendChild(foot);

    box.appendChild(card);
  }
}

/* ---------------- 选择器 ---------------- */

function fillSelectors() {
  const devSel = $('selDevice');
  const ptSel = $('selPoint');
  const list = [...state.devices.values()];
  const keepDev = state.selected.device;

  devSel.innerHTML = '';
  for (const d of list) {
    const opt = new Option(d.name || d.id, d.id);
    devSel.appendChild(opt);
  }
  if (!list.length) return;

  if (!list.some((d) => d.id === keepDev)) {
    // 默认选中第一台在线设备，避免开局停在一台离线设备的空图上
    const online = list.find((d) => d.status && d.status.online && d.points.length);
    state.selected.device = (online || list[0]).id;
  }
  devSel.value = state.selected.device;

  const dev = state.devices.get(state.selected.device);
  ptSel.innerHTML = '';
  for (const p of (dev ? dev.points : [])) {
    ptSel.appendChild(new Option(`${p.label || p.key}${p.unit ? ' (' + p.unit + ')' : ''}`, p.key));
  }
  if (!dev || !dev.points.some((p) => p.key === state.selected.point)) {
    state.selected.point = dev && dev.points.length ? dev.points[0].key : null;
  }
  if (state.selected.point) ptSel.value = state.selected.point;
}

/* ---------------- 曲线 ---------------- */

function currentSeries() {
  const { device, point } = state.selected;
  if (!device || !point) return null;
  return state.series.get(device + '|' + point) || null;
}

function scheduleDraw() {
  if (state.timer) return;
  state.timer = requestAnimationFrame(() => {
    state.timer = null;
    drawChart();
  });
}

function drawChart() {
  const c = $('chart');
  const W = c.clientWidth || 800;
  const H = c.clientHeight || 300;
  const dpr = window.devicePixelRatio || 1;
  if (c.width !== Math.round(W * dpr) || c.height !== Math.round(H * dpr)) {
    c.width = Math.round(W * dpr);
    c.height = Math.round(H * dpr);
  }
  const g = c.getContext('2d');
  g.setTransform(dpr, 0, 0, dpr, 0, 0);
  g.clearRect(0, 0, W, H);

  const arr = currentSeries();
  const meta = $('chartMeta');
  const pad = { l: 52, r: 14, t: 16, b: 26 };
  const iw = W - pad.l - pad.r;
  const ih = H - pad.t - pad.b;

  if (!arr || arr.length < 2) {
    meta.textContent = '等待数据…';
    g.fillStyle = '#7d8fa3';
    g.font = '13px system-ui, sans-serif';
    g.textAlign = 'center';
    g.fillText('还没有可绘制的数据点', W / 2, H / 2);
    return;
  }

  const ts0 = arr[0].ts;
  const ts1 = arr[arr.length - 1].ts;
  const span = Math.max(60000, ts1 - ts0);
  const t0 = ts1 - span;
  const t1 = ts1;

  let vmin = Infinity;
  let vmax = -Infinity;
  for (const p of arr) {
    if (p.ts < t0) continue;
    if (p.v < vmin) vmin = p.v;
    if (p.v > vmax) vmax = p.v;
  }
  if (!Number.isFinite(vmin)) { vmin = 0; vmax = 1; }
  if (vmax - vmin < 1e-6) { vmin -= 0.5; vmax += 0.5; }
  const vpad = (vmax - vmin) * 0.12;
  vmin -= vpad;
  vmax += vpad;

  const x = (ts) => pad.l + ((ts - t0) / (t1 - t0 || 1)) * iw;
  const y = (v) => pad.t + (1 - (v - vmin) / (vmax - vmin)) * ih;

  // 网格与坐标
  g.strokeStyle = '#1d2a36';
  g.fillStyle = '#7d8fa3';
  g.font = '11px system-ui, sans-serif';
  g.textAlign = 'right';
  g.textBaseline = 'middle';
  for (let i = 0; i <= 4; i++) {
    const v = vmin + ((vmax - vmin) * i) / 4;
    const yy = y(v);
    g.beginPath();
    g.moveTo(pad.l, yy);
    g.lineTo(W - pad.r, yy);
    g.stroke();
    g.fillText(fmtNum(v), pad.l - 8, yy);
  }
  g.textBaseline = 'top';
  for (let i = 0; i <= 4; i++) {
    const ts = t0 + ((t1 - t0) * i) / 4;
    const xx = Math.min(Math.max(x(ts), pad.l), W - pad.r);
    g.textAlign = i === 0 ? 'left' : (i === 4 ? 'right' : 'center');
    g.fillText(fmtClock(ts), xx, H - pad.b + 8);
  }

  // 按时间断口切段
  const segs = [];
  let seg = [];
  let prev = null;
  for (const p of arr) {
    if (p.ts < t0) { prev = p; continue; }
    if (prev && p.ts - prev.ts > GAP_MS) {
      if (seg.length) segs.push(seg);
      seg = [];
    }
    seg.push(p);
    prev = p;
  }
  if (seg.length) segs.push(seg);

  const accent = '#40c4b4';
  for (const s of segs) {
    if (s.length === 1) continue;
    // 面积
    const grad = g.createLinearGradient(0, pad.t, 0, pad.t + ih);
    grad.addColorStop(0, 'rgba(64,196,180,0.22)');
    grad.addColorStop(1, 'rgba(64,196,180,0.01)');
    g.beginPath();
    g.moveTo(x(s[0].ts), y(s[0].v));
    for (let i = 1; i < s.length; i++) g.lineTo(x(s[i].ts), y(s[i].v));
    g.lineTo(x(s[s.length - 1].ts), pad.t + ih);
    g.lineTo(x(s[0].ts), pad.t + ih);
    g.closePath();
    g.fillStyle = grad;
    g.fill();

    // 折线
    g.beginPath();
    g.moveTo(x(s[0].ts), y(s[0].v));
    for (let i = 1; i < s.length; i++) g.lineTo(x(s[i].ts), y(s[i].v));
    g.strokeStyle = accent;
    g.lineWidth = 1.6;
    g.lineJoin = 'round';
    g.stroke();
  }

  // 末点
  const last = arr[arr.length - 1];
  if (last.ts >= t0) {
    g.beginPath();
    g.arc(x(last.ts), y(last.v), 3.2, 0, Math.PI * 2);
    g.fillStyle = accent;
    g.fill();
  }

  const dev = state.devices.get(state.selected.device);
  const pt = dev ? dev.points.find((p) => p.key === state.selected.point) : null;
  meta.textContent = `${pt ? (pt.label || pt.key) : ''} · ${arr.length} 点 · 更新 ${fmtClock(last.ts)}`;
}

/* ---------------- SSE ---------------- */

function onSnapshot(ev) {
  let snap;
  try { snap = JSON.parse(ev.data); } catch (e) { return; }
  state.lastRecv = snap.ts || Date.now();
  setLive(true);
  $('topmeta').textContent = `更新 ${fmtClock(state.lastRecv)} · ${(snap.devices || []).length} 台设备`;

  const seen = new Set();
  for (const d of snap.devices || []) {
    seen.add(d.id);
    state.devices.set(d.id, d);
    const st = d.status || {};
    if (!st.online) continue;
    for (const [k, v] of Object.entries(st.values || {})) {
      const key = d.id + '|' + k;
      let arr = state.series.get(key);
      if (!arr) { arr = []; state.series.set(key, arr); }
      if (arr.length && arr[arr.length - 1].ts === snap.ts) continue;
      arr.push({ ts: snap.ts, v: Number(v) });
      if (arr.length > MAX_POINTS) arr.splice(0, arr.length - MAX_POINTS);
    }
  }
  for (const id of [...state.devices.keys()]) {
    if (!seen.has(id)) state.devices.delete(id);
  }

  renderDevices();
  fillSelectors();
  renderTable();
  scheduleDraw();
}

function connectStream() {
  if (state._es) { state._es.close(); state._es = null; }
  if (state.paused) return;
  const es = new EventSource('/api/v1/stream');
  es.addEventListener('snapshot', onSnapshot);
  es.onerror = () => setLive(false);
  state._es = es;
}

async function loadSeries(device, point) {
  try {
    const res = await fetch(`/api/v1/series?device=${encodeURIComponent(device)}&point=${encodeURIComponent(point)}&limit=${MAX_POINTS}`, { cache: 'no-store' });
    if (!res.ok) return;
    const j = await res.json();
    state.series.set(device + '|' + point, (j.points || []).map((p) => ({ ts: p[0], v: Number(p[1]) })));
    scheduleDraw();
  } catch (e) { /* ignore */ }
}

async function loadInitial() {
  try {
    const res = await fetch('/api/v1/latest', { cache: 'no-store' });
    if (!res.ok) throw new Error(res.status);
    const j = await res.json();
    for (const d of j.devices || []) state.devices.set(d.id, d);
    renderDevices();
    fillSelectors();
    renderTable();
    if (state.selected.device && state.selected.point) {
      await loadSeries(state.selected.device, state.selected.point);
    }
  } catch (e) {
    console.warn('initial load failed', e);
  }
}

/* ---------------- 设备管理 ---------------- */

function renderTable() {
  const tb = document.querySelector('#devTable tbody');
  tb.innerHTML = '';
  const list = [...state.devices.values()];
  if (!list.length) {
    const tr = el('tr');
    const td = el('td', 'muted', '暂无设备');
    td.colSpan = 6;
    tr.appendChild(td);
    tb.appendChild(tr);
    return;
  }
  for (const d of list) {
    const st = d.status || {};
    const tr = el('tr');
    tr.appendChild(el('td', '', d.id));
    tr.appendChild(el('td', '', d.name || ''));
    const params = parseParams(d);
    tr.appendChild(el('td', 'num', params.slave !== undefined ? params.slave : '?'));
    tr.appendChild(el('td', 'num', d.points.length));
    const s = el('td');
    s.appendChild(el('span', 'badge ' + (st.online ? 'ok' : 'bad'), st.online ? '在线' : '离线'));
    tr.appendChild(s);

    const ops = el('td');
    const edit = el('button', 'ghost small', '编辑');
    edit.type = 'button';
    edit.onclick = () => openEditor(d.id);
    const del = el('button', 'danger small', '删除');
    del.type = 'button';
    del.onclick = () => removeDevice(d.id);
    ops.appendChild(edit);
    ops.appendChild(document.createTextNode(' '));
    ops.appendChild(del);
    tr.appendChild(ops);
    tb.appendChild(tr);
  }
}

async function removeDevice(id) {
  if (!confirm(`删除设备 ${id}？该设备的配置与点位会被移除，历史采样保留。`)) return;
  const res = await fetch('/api/v1/devices/' + encodeURIComponent(id), { method: 'DELETE' });
  if (!res.ok) {
    alert('删除失败：' + (await res.text()));
    return;
  }
  state.devices.delete(id);
  renderDevices(); fillSelectors(); renderTable();
}

function addPointRow(p) {
  p = p || {};
  const tb = document.querySelector('#ptTable tbody');
  const tr = el('tr');
  tr.dataset.pt = '1';

  const mkInput = (name, value, attrs) => {
    const td = el('td');
    const i = document.createElement('input');
    i.name = name;
    i.value = value === undefined || value === null ? '' : value;
    if (attrs) Object.assign(i, attrs);
    td.appendChild(i);
    return { td, i };
  };

  const key = mkInput('pt_key', p.key || '', { required: true, placeholder: 'temp' });
  tr.appendChild(key.td);
  tr.appendChild(mkInput('pt_label', p.label || '', { placeholder: '温度' }).td);
  tr.appendChild(mkInput('pt_unit', p.unit || '', { placeholder: '°C' }).td);

  const tdType = el('td');
  const type = document.createElement('select');
  type.name = 'pt_type';
  for (const t of ['int16', 'uint16', 'int32', 'uint32', 'float32']) type.appendChild(new Option(t, t));
  type.value = p.type || 'int16';
  tdType.appendChild(type);
  tr.appendChild(tdType);

  const tdFunc = el('td');
  const func = document.createElement('select');
  func.name = 'pt_func';
  for (const f of [3, 4]) func.appendChild(new Option('0x0' + f, f));
  func.value = p.func === 4 ? '4' : '3';
  tdFunc.appendChild(func);
  tr.appendChild(tdFunc);

  tr.appendChild(mkInput('pt_addr', p.addr === undefined ? 0 : p.addr, { type: 'number', min: 0, max: 65535 }).td);
  tr.appendChild(mkInput('pt_scale', p.scale === undefined ? 1 : p.scale, { type: 'number', step: 'any' }).td);
  tr.appendChild(mkInput('pt_offset', p.offset === undefined ? 0 : p.offset, { type: 'number', step: 'any' }).td);

  const tdDel = el('td');
  const del = el('button', 'danger small', '×');
  del.type = 'button';
  del.onclick = () => tr.remove();
  tdDel.appendChild(del);
  tr.appendChild(tdDel);

  tb.appendChild(tr);
}

function openEditor(id) {
  state.editing = id || null;
  const span = $('editorPanel');
  span.hidden = false;
  $('editorTitle').textContent = id ? `编辑设备 · ${id}` : '新增设备';
  $('formErr').textContent = '';
  document.querySelector('#ptTable tbody').innerHTML = '';

  const form = $('devForm');
  const d = id ? state.devices.get(id) : null;
  const params = d ? parseParams(d) : {};
  form.id.value = d ? d.id : '';
  form.id.disabled = !!d;
  form.name.value = d ? d.name || '' : '';
  form.port.value = params.port || '/dev/serial0';
  form.baud.value = String(params.baud || 115200);
  form.slave.value = params.slave !== undefined ? params.slave : 1;
  form.interval_ms.value = d ? d.interval_ms : 1000;
  form.timeout_ms.value = d ? d.timeout_ms : 300;
  form.retries.value = d ? d.retries : 1;

  const pts = d ? d.points : [
    { key: 'temp', label: '温度', unit: '°C', type: 'int16', func: 3, addr: 0, scale: 0.1, offset: 0 },
  ];
  for (const p of pts) addPointRow(p);
  span.scrollIntoView({ behavior: 'smooth', block: 'start' });
}

function collectForm() {
  const form = $('devForm');
  const params = {
    port: form.port.value.trim(),
    baud: Number(form.baud.value),
    slave: Number(form.slave.value),
  };
  const points = [];
  for (const tr of document.querySelectorAll('#ptTable tbody tr')) {
    const get = (sel) => tr.querySelector(`[name="${sel}"]`).value;
    points.push({
      key: get('pt_key').trim(),
      label: get('pt_label').trim(),
      unit: get('pt_unit').trim(),
      type: get('pt_type'),
      func: Number(get('pt_func')),
      addr: Number(get('pt_addr')),
      scale: Number(get('pt_scale')),
      offset: Number(get('pt_offset')),
    });
  }
  return {
    id: form.id.value.trim(),
    name: form.name.value.trim(),
    driver: form.driver.value,
    transport: 'serial',
    params,
    interval_ms: Number(form.interval_ms.value),
    timeout_ms: Number(form.timeout_ms.value),
    retries: Number(form.retries.value),
    enabled: true,
    points,
  };
}

async function submitForm(ev) {
  ev.preventDefault();
  const errBox = $('formErr');
  errBox.textContent = '';
  const body = collectForm();
  const url = state.editing ? '/api/v1/devices/' + encodeURIComponent(state.editing) : '/api/v1/devices';
  const method = state.editing ? 'PUT' : 'POST';
  try {
    const res = await fetch(url, {
      method,
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
    });
    const text = await res.text();
    if (!res.ok) {
      let msg = text;
      try { msg = JSON.parse(text).error || text; } catch (e) { /* raw */ }
      errBox.textContent = msg;
      return;
    }
    const list = JSON.parse(text);
    state.devices.clear();
    for (const d of list) state.devices.set(d.id, d);
    $('editorPanel').hidden = true;
    renderDevices(); fillSelectors(); renderTable(); scheduleDraw();
    refreshHealth();
  } catch (e) {
    errBox.textContent = '网络错误：' + e.message;
  }
}

/* ---------------- 启动 ---------------- */

/* ---------------- 网页 OTA ---------------- */

let otaTimer = null;

function showOta(text, pct, failed) {
  const box = $('otaToast');
  if (!box) return;
  box.hidden = false;
  box.classList.toggle('bad', !!failed);
  $('otaText').textContent = text;
  $('otaFill').style.width = Math.max(0, Math.min(100, pct || 0)) + '%';
}

function hideOta() {
  const box = $('otaToast');
  if (box) box.hidden = true;
  clearTimeout(otaTimer);
}

function pickFirmware(devId) {
  let inp = $('otaFile');
  if (!inp) {
    inp = document.createElement('input');
    inp.type = 'file';
    inp.id = 'otaFile';
    inp.accept = '.bin,application/octet-stream';
    inp.style.display = 'none';
    document.body.appendChild(inp);
  }
  inp.value = '';
  inp.onchange = () => {
    if (inp.files && inp.files.length) uploadFirmware(devId, inp.files[0]);
  };
  inp.click();
}

function uploadFirmware(devId, file) {
  if (file.size > 24576) {
    showOta('固件超过 24KB，设备 Slot B 放不下', 0, true);
    return;
  }
  const xhr = new XMLHttpRequest();
  xhr.open('POST', '/api/v1/devices/' + encodeURIComponent(devId) + '/ota');
  xhr.setRequestHeader('Content-Type', 'application/octet-stream');
  xhr.upload.onprogress = (e) => {
    if (e.lengthComputable) {
      const pct = Math.round((e.loaded / e.total) * 100);
      showOta('上传固件 ' + pct + '%', pct);
    }
  };
  xhr.onload = () => {
    let r = {};
    try { r = JSON.parse(xhr.responseText); } catch (e) { /* ignore */ }
    if (xhr.status !== 200) {
      showOta('上传失败：' + (r.error || xhr.status), 0, true);
      return;
    }
    showOta('设备开始接收固件…', 0);
    pollOta();
  };
  xhr.onerror = () => showOta('上传失败：网络错误', 0, true);
  xhr.send(file);
}

function pollOta() {
  clearTimeout(otaTimer);
  fetch('/api/v1/ota')
    .then((r) => r.json())
    .then((d) => {
      const pct = d.total ? Math.round((d.done / d.total) * 100) : 0;
      if (d.state === 'queued') {
        showOta('等待采集线程接手…', 0);
        otaTimer = setTimeout(pollOta, 300);
      } else if (d.state === 'flashing') {
        showOta('写入固件 ' + pct + '%（' + d.done + '/' + d.total + ' 字节）', pct);
        otaTimer = setTimeout(pollOta, 250);
      } else if (d.state === 'done') {
        showOta('升级完成，设备重启中…', 100);
        if (d.device) delete state.updates[d.device];
        otaTimer = setTimeout(() => { hideOta(); loadInitial(); refreshFirmware(); }, 3000);
      } else if (d.state === 'failed') {
        showOta('升级失败：' + (d.message || '未知错误'), 0, true);
      } else {
        otaTimer = setTimeout(pollOta, 500);
      }
    })
    .catch(() => { otaTimer = setTimeout(pollOta, 500); });
}

/* ---------------- 固件库：检查更新 / 回滚 ---------------- */

function fmtSize(n) {
  if (n >= 1024) return (n / 1024).toFixed(1) + ' KB';
  return n + ' B';
}

function flashMsg(text, failed) {
  showOta(text, failed ? 0 : 100, !!failed);
  clearTimeout(otaTimer);
  otaTimer = setTimeout(() => hideOta(), failed ? 7000 : 4500);
}

function renderFirmware(releases) {
  const tbody = $('fwTable').querySelector('tbody');
  tbody.innerHTML = '';
  if (!releases.length) {
    const tr = document.createElement('tr');
    const td = el('td', 'muted', '还没有固件，先「选择 .bin」并填版本号再点「入库」。');
    td.colSpan = 6;
    tr.appendChild(td);
    tbody.appendChild(tr);
    return;
  }
  for (const r of releases) {
    const tr = document.createElement('tr');
    tr.appendChild(el('td', '', 'v' + r.version_text));
    tr.appendChild(el('td', 'mono', fmtSize(r.size)));
    tr.appendChild(el('td', 'mono', '0x' + (r.crc32 >>> 0).toString(16).toUpperCase().padStart(8, '0')));
    tr.appendChild(el('td', 'muted small', fmtClock(r.created_at)));
    tr.appendChild(el('td', 'muted small', r.note || '—'));
    const td = document.createElement('td');
    td.className = 'fw-push';
    const sel = document.createElement('select');
    for (const d of state.devices.values()) {
      const o = document.createElement('option');
      o.value = d.id;
      o.textContent = d.name || d.id;
      sel.appendChild(o);
    }
    const btn = el('button', 'ghost small', '推送');
    btn.type = 'button';
    btn.title = '把 ' + r.id + ' 烧到所选设备（回滚也可用）';
    btn.onclick = () => pushRelease(sel.value, r.id);
    td.appendChild(sel);
    td.appendChild(btn);
    tr.appendChild(td);
    tbody.appendChild(tr);
  }
}

async function refreshFirmware() {
  try {
    const r = await fetch('/api/v1/firmware');
    if (!r.ok) return;
    const d = await r.json();
    renderFirmware(d.releases || []);
  } catch (e) { /* 忽略：下次刷新再试 */ }
}

async function uploadRelease() {
  const inp = $('fwFile');
  if (!inp.files || !inp.files.length) {
    flashMsg('先选择一个 .bin 文件', true);
    return;
  }
  const file = inp.files[0];
  let ver = parseInt($('fwVersion').value, 10);
  if (!ver) {
    const m = /(\d+)\.(\d+)/.exec(file.name);
    if (m) ver = parseInt(m[1], 10) * 100 + parseInt(m[2], 10);
  }
  if (!ver) {
    flashMsg('请填写版本号（103 表示 1.03）', true);
    return;
  }
  try {
    const r = await fetch('/api/v1/firmware?version=' + ver, {
      method: 'POST',
      headers: { 'Content-Type': 'application/octet-stream' },
      body: file,
    });
    const d = await r.json();
    if (!r.ok) {
      flashMsg('入库失败：' + (d.error || r.status), true);
      return;
    }
    flashMsg('已入库 ' + d.id + '（' + fmtSize(d.size) + '）', false);
    inp.value = '';
    await refreshFirmware();
    await checkUpdates(true);
  } catch (e) {
    flashMsg('入库失败：网络错误', true);
  }
}

async function pushRelease(devId, releaseId) {
  if (!devId) {
    flashMsg('没有可推送的设备', true);
    return;
  }
  try {
    const r = await fetch('/api/v1/devices/' + encodeURIComponent(devId) +
      '/ota?release=' + encodeURIComponent(releaseId), { method: 'POST' });
    const d = await r.json();
    if (!r.ok) {
      flashMsg('推送失败：' + (d.error || r.status), true);
      return;
    }
    showOta('推送 ' + releaseId + ' → ' + devId, 0);
    pollOta();
  } catch (e) {
    flashMsg('推送失败：网络错误', true);
  }
}

// silent=true 时只在有可升级项时弹提示，避免入库后刷屏
async function checkUpdates(silent) {
  const devs = [...state.devices.values()];
  const lines = [];
  let suggest = 0;
  for (const d of devs) {
    try {
      const r = await fetch('/api/v1/devices/' + encodeURIComponent(d.id) + '/firmware-check');
      if (!r.ok) continue;
      const c = await r.json();
      if (!(c.current_version > 0)) continue;
      state.updates[d.id] = c;
      lines.push((d.name || d.id) + ' ' + c.current_text +
        (c.up_to_date ? '（最新）' : ' → ' + c.latest_text));
      if (!c.up_to_date) suggest++;
    } catch (e) { /* 单台失败不影响其它设备 */ }
  }
  renderDevices();
  if (!lines.length) {
    if (!silent) flashMsg('没有设备上报版本号', true);
    return;
  }
  if (silent && !suggest) return;
  flashMsg(lines.join('；') + (suggest ? '，建议升级' : ''), false);
}

function boot() {
  setLive(false);
  loadInitial();
  refreshFirmware();
  refreshHealth();
  setInterval(refreshHealth, 5000);
  connectStream();
  setInterval(() => {
    if (Date.now() - state.lastRecv > WATCHDOG_MS) setLive(false);
  }, 1000);

  $('selDevice').addEventListener('change', (e) => {
    state.selected.device = e.target.value;
    state.selected.point = null;
    fillSelectors();
    if (state.selected.device && state.selected.point) loadSeries(state.selected.device, state.selected.point);
    scheduleDraw();
  });

  $('selPoint').addEventListener('change', (e) => {
    state.selected.point = e.target.value;
    if (state.selected.device && state.selected.point) loadSeries(state.selected.device, state.selected.point);
    scheduleDraw();
  });

  $('btnPause').addEventListener('click', () => {
    state.paused = !state.paused;
    $('btnPause').textContent = state.paused ? '继续实时' : '暂停实时';
    if (state.paused) {
      if (state._es) { state._es.close(); state._es = null; }
      setLive(false);
    } else {
      state.lastRecv = Date.now();
      connectStream();
    }
  });

  $('btnNew').addEventListener('click', () => openEditor(null));
  $('btnCheckUpdate').addEventListener('click', () => checkUpdates(false));
  $('btnFwUpload').addEventListener('click', uploadRelease);
  $('fwFile').addEventListener('change', (e) => {
    const f = e.target.files && e.target.files[0];
    if (!f) return;
    const m = /(\d+)\.(\d+)/.exec(f.name);
    if (m && !$('fwVersion').value) {
      $('fwVersion').value = String(parseInt(m[1], 10) * 100 + parseInt(m[2], 10));
    }
  });
  $('btnCancel').addEventListener('click', () => { $('editorPanel').hidden = true; });
  $('btnAddPoint').addEventListener('click', () => addPointRow(null));
  $('devForm').addEventListener('submit', submitForm);

  // 网页 OTA：设备卡片上的「升级固件」按钮 + 进度浮层
  $('devices').addEventListener('click', (e) => {
    const btn = e.target.closest('.ota-btn');
    if (btn) pickFirmware(btn.dataset.id);
  });
  $('otaClose').addEventListener('click', hideOta);

  // 配置导出 / 导入（整表替换，采集线程热重载）
  $('btnExport').addEventListener('click', async () => {
    try {
      const res = await fetch('/api/v1/config', { cache: 'no-store' });
      if (!res.ok) throw new Error('HTTP ' + res.status);
      const cfg = await res.json();
      const blob = new Blob([JSON.stringify(cfg, null, 2)], { type: 'application/json' });
      const a = document.createElement('a');
      a.href = URL.createObjectURL(blob);
      const d = new Date();
      const ts = `${d.getFullYear()}${String(d.getMonth() + 1).padStart(2, '0')}${String(d.getDate()).padStart(2, '0')}`;
      a.download = `edgecollect-config-${ts}.json`;
      a.click();
      setTimeout(() => URL.revokeObjectURL(a.href), 2000);
    } catch (e) {
      alert('导出失败：' + e.message);
    }
  });

  $('fileImport').addEventListener('change', async (ev) => {
    const file = ev.target.files && ev.target.files[0];
    if (!file) return;
    ev.target.value = '';
    let cfg;
    try {
      cfg = JSON.parse(await file.text());
    } catch (e) {
      alert('不是合法 JSON：' + e.message);
      return;
    }
    const devs = Array.isArray(cfg) ? cfg : (cfg.devices || []);
    if (!Array.isArray(devs) || devs.length === 0) {
      alert('文件里没有 devices 数组');
      return;
    }
    if (!confirm(`导入 ${devs.length} 台设备？会整体替换现有设备配置（历史采样保留）。`)) return;
    try {
      const res = await fetch('/api/v1/config', {
        method: 'POST',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(cfg),
      });
      if (!res.ok) {
        const j = await res.json().catch(() => ({}));
        throw new Error(j.error || ('HTTP ' + res.status));
      }
      await loadInitial();
    } catch (e) {
      alert('导入失败：' + e.message);
    }
  });

  window.addEventListener('resize', scheduleDraw);
  scheduleDraw();
}

document.addEventListener('DOMContentLoaded', boot);
