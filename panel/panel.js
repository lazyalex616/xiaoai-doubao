"use strict";

const el = id => document.getElementById(id);
const text = (id, value) => { el(id).textContent = value; };
const showMessage = (id, value) => {
  text(id, value);
  el(id).hidden = !value;
};
const selected = name => document.querySelector('input[name="' + name + '"]:checked')?.value;
const keyNames = ["doubao", "search", "gemini"];
const nativeSelects = [...document.querySelectorAll("select[data-native]")];
const nativeValue = input => state.native_reply_modes?.[input.dataset.native] ??
  (state.native_prompts?.[input.dataset.native] === true ? "stock" : "ack");
const names = {doubao: "豆包", gemini: "Gemini Live"};
const sensitivityNotes = {
  normal: "阈值 0.05，适合环境较吵、容易误唤醒时使用。",
  high: "阈值 0.035，适合日常对话。",
  max: "阈值 0.02，更容易听到远处的声音，也可能误唤醒。"
};

let state = null;
let editedRevision = null;
let reading = false;
let saving = false;
let stale = false;
let saved = false;
let selectedDate = "";
let previousChart = "";

function renderStatus() {
  const connected = !stale && state?.online;
  const pending = state && state.applied_revision !== state.revision;
  el("connection").classList.toggle("online", !!connected);
  text("connection", stale ? "状态未知" : connected ? (state.active ? "对话中" : "在线") : "离线");
  const seen = state?.last_seen;
  const time = seen && new Date(seen * 1000).toLocaleString("zh-CN", {
    timeZone: "Asia/Shanghai", month: "numeric", day: "numeric", hour: "2-digit", minute: "2-digit", hour12: false
  });
  text("seen", time ? "最近连接 " + time : "尚未连接音箱");
  if (!state) {
    text("current", "暂时无法读取助手设置");
    return;
  }
  const model = state.provider === "doubao" && !pending ? " · Seeduplex 3.0" : "";
  const label = pending ? "待应用" : connected ? "当前助手" : "已配置";
  text("current", label + " · " + names[state.provider] + model);
}

function useLatest() {
  editedRevision = state.revision;
  for (const name of ["provider", "sensitivity"]) {
    for (const input of document.getElementsByName(name)) input.checked = input.value === state[name];
  }
  el("search").checked = state.search;
  el("search_type").value = state.search_type;
  for (const input of nativeSelects) input.value = nativeValue(input);
  for (const field of ["gemini_model", "doubao_voice", "gemini_voice"]) el(field).value = state[field];
  for (const key of keyNames) el("key-" + key).value = "";
  showMessage("warning", "");
}

function additions() {
  return keyNames.filter(name => el("key-" + name).value.trim());
}

function changes() {
  const values = {
    provider: selected("provider"), sensitivity: selected("sensitivity"),
    search: el("search").checked, search_type: el("search_type").value,
    gemini_model: el("gemini_model").value, gemini_voice: el("gemini_voice").value,
    doubao_voice: el("doubao_voice").value
  };
  const patch = Object.fromEntries(Object.entries(values).filter(([name, value]) => state[name] !== value));
  const prompts = nativeSelects.filter(input => input.value !== nativeValue(input));
  if (prompts.length) {
    patch.native_reply_modes = Object.fromEntries(prompts.map(input => [input.dataset.native, input.value]));
  }
  return patch;
}

function modified() {
  return additions().length > 0 || Object.keys(changes()).length > 0;
}

function renderNative(pending) {
  const mask = !stale && state.online ? (state.native_filter ?? 0) : 0;
  let fallback = false;
  let edited = false;
  for (const input of nativeSelects) {
    const supported = !!(mask & Number(input.dataset.bit));
    const changed = nativeValue(input) !== input.value;
    const noAudio = supported && input.value === "ack" && !state.native_ack;
    edited ||= changed;
    fallback ||= noAudio;
    const status = el("status-" + input.dataset.native);
    status.textContent = changed ? "未保存" : !supported ? "未接入" :
      pending ? "待应用" : noAudio ? "暂用原厂" : "已应用";
    status.classList.toggle("pending", changed || (supported && (pending || noAudio)));
    status.classList.toggle("ready", supported && !pending && !changed && !noAudio);
  }
  const count = n => Number.isSafeInteger(n) ? n.toLocaleString("zh-CN") : "0";
  const replies = state.native_ack ? " · 简答 " + count(state.native_acknowledged) + " 次" : "";
  showMessage("native-count", mask ? "本次匹配 " + count(state.native_suppressed) + " 次" + replies : "");
  const notes = [];
  if (!mask) notes.push("可以先保存设置，音箱接入前不会生效。");
  else {
    if (mask !== 31) notes.push("未接入的项目可先保存，接入后再应用。");
    if (fallback) notes.push("“好的”音频尚未就绪，简答模式暂用原厂播报。");
    if (pending) notes.push("音箱正在等待应用已保存的设置。");
  }
  showMessage("native-sync", notes.join(""));
  return {edited, waiting: mask !== 31 || fallback};
}

function renderForm() {
  if (!state) return;
  const provider = selected("provider");
  const doubao = provider === "doubao";
  const search = el("search").checked;
  const entered = additions();
  const has = key => state.keys[key] || entered.includes(key);
  const conflict = state.revision !== editedRevision;
  const dirty = conflict || modified();
  const pending = state.applied_revision !== state.revision;
  const native = renderNative(pending);
  el("search-choice").hidden = !search || !doubao;
  el("gemini-model-row").hidden = doubao;
  el("doubao-voice-row").hidden = !doubao;
  el("gemini-voice-row").hidden = doubao;
  text("gemini-model", el("gemini_model").value === "gemini-4-live" ? "Gemini 4 Live" : "Gemini Live 1");
  text("model", doubao ? "实时语音 " + state.doubao_model + " · 全双工对话，支持随时打断" :
    el("gemini_model").value + " · 实时语音对话，支持随时打断");
  text("search-note", !search ? "仅使用模型已有知识回答。" :
    !doubao ? "使用 Gemini 自带的 Google 搜索。" :
    has("search") ? "使用豆包搜索，服务类型需与密钥匹配。" : "请在下方配置豆包搜索密钥。");
  text("sensitivity-note", sensitivityNotes[selected("sensitivity")]);
  text("key-count", entered.length ? entered.length + " 项待更新" :
    "已配置 " + keyNames.filter(key => state.keys[key]).length + " / 3");
  for (const key of keyNames) {
    text("has-" + key, entered.includes(key) ? "待更新" : state.keys[key] ? "已配置" : "未配置");
    el("has-" + key).classList.toggle("configured", !!has(key));
  }
  if (conflict) showMessage("warning", "设置已在其他页面更新。请载入最新设置后重新编辑，未保存的内容将被清除。");
  if (dirty && !has(provider) && !conflict) {
    text("model", el("model").textContent + " · 需配置密钥");
  }
  el("editor").disabled = saving;
  el("save").disabled = !dirty || conflict || stale || saving;
  el("reset").hidden = !dirty;
  text("reset", conflict ? "载入最新" : "撤销");
  text("save", saving ? "保存中…" : "保存设置");
  text("save-note", conflict ? "设置有更新" :
    native.edited ? "播报设置待保存" : dirty ? "下次对话生效" :
    pending ? (saved ? "已保存，等待音箱应用" : "等待音箱应用") :
    saved ? (native.waiting ? "设置已保存" : "已保存并同步") : "下次对话生效");
}

function duration(seconds) {
  const s = Math.round(seconds);
  if (s < 60) return s + " 秒";
  if (s < 3600) return Math.floor(s / 60) + " 分" + (s % 60 ? " " + s % 60 + " 秒" : "");
  return Math.floor(s / 3600) + " 小时 " + Math.floor(s % 3600 / 60) + " 分";
}

function money(amount, symbol) {
  if (amount > 0 && amount < 0.0001) return "< " + symbol + "0.0001";
  return symbol + amount.toLocaleString("zh-CN", {
    minimumFractionDigits: 2, maximumFractionDigits: amount < 1 ? 4 : 2
  });
}

function sum(rows, field, provider) {
  return rows.reduce((n, r) => n + (!provider || r.provider === provider ? (r[field] ?? 0) : 0), 0);
}

function renderUsage() {
  if (!state) return;
  // Treat the date supplied by the server as a calendar day, independent of client time zone.
  const weekdays = Array.from({length: 7}, (_, i) =>
    new Date(Date.parse(state.today) - (6 - i) * 86400000).toISOString().slice(0, 10));
  const period = selected("period");
  const rows = state.usage.filter(r => period === "day" ? r.date === state.today :
    period === "week" ? weekdays.includes(r.date) : r.date.startsWith(state.month + "-"));
  for (const provider of ["doubao", "gemini"]) {
    const incomplete = rows.some(r => r.provider === provider && r.partial);
    const amount = sum(rows, "cost", provider);
    text("cost-" + provider, incomplete && amount === 0 ? "待计价" :
      (incomplete ? "≥ " : "") + money(amount, provider === "doubao" ? "¥" : "$"));
  }
  text("sessions", sum(rows, "sessions").toLocaleString("zh-CN") + " 次");
  text("duration", duration(sum(rows, "seconds")));
  text("tokens", sum(rows, "tokens").toLocaleString("zh-CN"));
  text("searches", sum(rows, "searches").toLocaleString("zh-CN") + " 次");
  showMessage("partial", rows.some(row => row.partial) ? "部分记录缺少计价信息，仅统计可估算的费用。" : "");
  const days = weekdays.map(date => {
    const daily = state.usage.filter(row => row.date === date);
    return {date, doubao: sum(daily, "seconds", "doubao"), gemini: sum(daily, "seconds", "gemini")};
  });
  const signature = JSON.stringify(days);
  if (signature !== previousChart) {
    previousChart = signature;
    drawChart(days);
  }
}

function drawChart(days) {
  const peak = Math.max(...days.map(d => d.doubao + d.gemini));
  const bars = el("bars");
  bars.replaceChildren();
  text("peak", peak ? "最高 " + duration(peak) : "");
  showMessage("empty", peak ? "" : "最近 7 天暂无对话时长");
  const choose = button => {
    selectedDate = button.dataset.date;
    for (const child of bars.children) child.setAttribute("aria-pressed", String(child === button));
    text("day-detail", button.title);
  };
  for (const day of days) {
    const button = document.createElement("button");
    button.type = "button";
    button.dataset.date = day.date;
    const date = day.date.slice(5).replace("-", "/");
    button.title = date + " · 豆包 " + duration(day.doubao) + " · Gemini " + duration(day.gemini);
    button.setAttribute("aria-label", button.title);
    const ns = "http://www.w3.org/2000/svg";
    const chart = document.createElementNS(ns, "svg");
    chart.setAttribute("viewBox", "0 0 25 102");
    chart.setAttribute("preserveAspectRatio", "none");
    chart.setAttribute("aria-hidden", "true");
    let y = 102;
    for (const provider of ["doubao", "gemini"]) {
      if (!day[provider]) continue;
      const height = Math.max(2, 98 * day[provider] / peak);
      y -= height;
      const bar = document.createElementNS(ns, "rect");
      for (const [key, value] of Object.entries({y, width: 25, height, rx: Math.min(height / 2, 5), fill: "var(--" + provider + ")"}))
        bar.setAttribute(key, String(value));
      chart.append(bar);
    }
    button.append(chart, day.date === state.today ? "今天" : date);
    button.addEventListener("click", () => choose(button));
    bars.append(button);
  }
  choose([...bars.children].find(button => button.dataset.date === selectedDate) || bars.lastElementChild);
}

function update(next, replace) {
  const fill = replace || !state || (state.revision === editedRevision && !modified());
  state = next;
  stale = false;
  showMessage("alert", "");
  if (fill) useLatest();
  renderStatus();
  renderUsage();
  renderForm();
}

async function request(path, options) {
  const controller = new AbortController();
  const timer = window.setTimeout(() => controller.abort(), 10000);
  try {
    const response = await fetch(path, {cache: "no-store", credentials: "omit", redirect: "error", signal: controller.signal, ...options});
    const data = await response.json();
    if (response.ok && Number.isInteger(data?.revision) && data.keys && Array.isArray(data.usage)) return data;
    if (!response.ok && typeof data?.error === "string") return {error: data.error, conflict: response.status === 409};
    throw new Error("Invalid state");
  } finally {
    window.clearTimeout(timer);
  }
}

async function refresh() {
  if (reading || saving) return;
  reading = true;
  el("reload").setAttribute("aria-busy", "true");
  try {
    const next = await request("/api/state");
    if (saving || (state && next.revision < state.revision)) return;
    if (next.error) throw new Error("Unavailable");
    if (state && next.revision !== state.revision) saved = false;
    update(next, false);
  } catch {
    if (saving) return;
    stale = true;
    showMessage("alert", state ? "状态刷新失败，以下为上次读取的数据。恢复连接后可继续保存。" : "暂时无法连接面板服务，将自动重试。");
    renderStatus();
    renderForm();
  } finally {
    reading = false;
    el("reload").setAttribute("aria-busy", "false");
  }
}

el("settings").addEventListener("input", () => {
  saved = false;
  showMessage("warning", "");
  renderForm();
});
el("reset").addEventListener("click", () => {
  saved = false;
  useLatest();
  renderForm();
});
el("settings").addEventListener("submit", async event => {
  event.preventDefault();
  if (!state || saving || stale || state.revision !== editedRevision || !modified()) return;
  const pending = additions();
  const provider = selected("provider");
  const required = [provider];
  if (provider === "doubao" && el("search").checked) required.push("search");
  const missing = required.find(key => !state.keys[key] && !pending.includes(key));
  if (missing) {
    el("secrets").open = true;
    showMessage("warning", "请先填写" + (missing === "search" ? "豆包搜索" : names[missing]) + "密钥。");
    el("key-" + missing).focus();
    return;
  }
  const patch = {revision: editedRevision, ...changes()};
  if (pending.length) patch.keys = Object.fromEntries(pending.map(key => [key, el("key-" + key).value.trim()]));
  saving = true;
  renderForm();
  showMessage("warning", "");
  let verify = false;
  try {
    const next = await request("/api/settings", {
      method: "POST", headers: {"Content-Type": "application/json"}, body: JSON.stringify(patch)
    });
    if (next.error) {
      const containsKey = Object.values(patch.keys || {}).some(value => next.error.includes(value));
      showMessage("warning", containsKey ? "密钥未能保存，请检查后重试。" : next.error);
      verify = next.conflict;
      return;
    }
    saved = true;
    update(next, true);
  } catch {
    showMessage("warning", "未能确认保存结果，正在重新读取设置。");
    stale = true;
    verify = true;
  } finally {
    saving = false;
    renderForm();
    if (verify) refresh();
  }
});
for (const input of document.getElementsByName("period")) input.addEventListener("change", renderUsage);
el("reload").addEventListener("click", refresh);
document.addEventListener("visibilitychange", () => { if (!document.hidden) refresh(); });
window.addEventListener("pagehide", () => {
  for (const key of keyNames) el("key-" + key).value = "";
});
window.setInterval(() => { if (!document.hidden) refresh(); }, 15000);
refresh();
