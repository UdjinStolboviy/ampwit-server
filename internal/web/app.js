import { albums, byText, clock, common, find, folders, gather, isImage, move, problems } from "/lib.js";

const $ = (s) => document.querySelector(s);
/** Text always goes in as text: names in files come from strangers. */
function h(tag, props, ...kids) {
  const el = document.createElement(tag);
  for (const [k, v] of Object.entries(props ?? {})) {
    if (v == null || v === false) continue;
    if (k.startsWith("on")) el.addEventListener(k.slice(2), v);
    else if (k in el && k !== "list" && k !== "form") el[k] = v;
    else el.setAttribute(k, v === true ? "" : v);
  }
  el.append(...kids.flat(9).filter((x) => x != null && x !== false));
  return el;
}
const ICONS = {
  albums: "M4 4h16v16H4zM12 9a3 3 0 1 0 0 6 3 3 0 0 0 0-6z", songs: "M9 18V5l11-2v13M9 18a3 3 0 1 1-6 0 3 3 0 0 1 6 0zM20 16a3 3 0 1 1-6 0 3 3 0 0 1 6 0z", lists: "M4 6h16M4 12h10M4 18h10M18 12v7M15 16h6",
  check: "M12 3l10 18H2zM12 10v5M12 18v.01", phone: "M7 2h10v20H7zM11 18h2", add: "M12 16V4M7 9l5-5 5 5M4 20h16", x: "M6 6l12 12M18 6L6 18", up: "M6 15l6-6 6 6", down: "M6 9l6 6 6-6",
  edit: "M4 20l1-5L16 4l4 4L9 19zM14 6l4 4", trash: "M4 7h16M9 7V4h6v3M6 7l1 14h10l1-14", save: "M12 4v12M7 11l5 5 5-5M4 20h16", shuffle: "M3 7h4l10 10h4M18 14l3 3-3 3M3 17h4l3-3M14 10l3-3h4M18 4l3 3-3 3", repeat: "M4 12V9a3 3 0 0 1 3-3h13M17 3l3 3-3 3M20 12v3a3 3 0 0 1-3 3H4M7 21l-3-3 3-3", volume: "M4 9v6h4l5 4V5L8 9zM16 9a4 4 0 0 1 0 6",
};
const SOLID = { play: "M7 4l14 8-14 8z", pause: "M6 4h4v16H6zM14 4h4v16h-4z", prev: "M6 5h2v14H6zM20 5v14L9 12z", next: "M16 5h2v14h-2zM4 5v14l11-7z" };
function icon(name) {
  const s = document.createElementNS("http://www.w3.org/2000/svg", "svg"), p = document.createElementNS(s.namespaceURI, "path");
  s.setAttribute("viewBox", "0 0 24 24");
  s.setAttribute("class", SOLID[name] ? "i f" : "i");
  s.setAttribute("aria-hidden", "true");
  p.setAttribute("d", SOLID[name] ?? ICONS[name]);
  s.append(p);
  return s;
}

// ── Language ──
const LANGS = { uk: "Українська", en: "English", us: "English (US)", es: "Español", ar: "العربية", bn: "বাংলা", cn: "中文（简体）", cs: "Čeština", da: "Dansk", de: "Deutsch", el: "Ελληνικά", fi: "Suomi", fr: "Français", he: "עברית", hi: "हिन्दी", hu: "Magyar", id: "Bahasa Indonesia", it: "Italiano", ja: "日本語", ko: "한국어", ms: "Bahasa Melayu", nl: "Nederlands", no: "Norsk", pl: "Polski", pt: "Português", ro: "Română", ru: "Русский", sv: "Svenska", th: "ไทย", tr: "Türkçe", vi: "Tiếng Việt" };
const TAGS = { us: "en-US", cn: "zh-CN", no: "nb" };
const kept = (k, v) => { try { return v === undefined ? localStorage.getItem(k) : localStorage.setItem(k, v); } catch { return null; } };
let lang = "en", words = {}, base = {};
const t = (k, vars) => (words[k] ?? base[k] ?? k).replace(/\{(\w+)\}/g, (_, n) => vars?.[n] ?? "");
async function speak(want) {
  const wish = [want, ...navigator.languages.map((l) => l.toLowerCase())].filter(Boolean);
  lang = wish.map((l) => (l === "en-us" ? "us" : l.startsWith("zh") ? "cn" : /^(nb|nn)/.test(l) ? "no" : l.slice(0, 2))).find((l) => LANGS[l]) ?? "en";
  const get = (l) => fetch(`/i18n/${l}.json`).then((r) => (r.ok ? r.json() : {}), () => ({}));
  [base, words] = await Promise.all([get("en"), lang === "us" || lang === "en" ? {} : get(lang)]);
  document.documentElement.lang = TAGS[lang] ?? lang;
  document.documentElement.dir = lang === "ar" || lang === "he" ? "rtl" : "ltr";
}
const num = (n) => n.toLocaleString(TAGS[lang] ?? lang);
const size = (b) => {
  const i = b < 1e6 ? 0 : b < 1e9 ? 1 : b < 1e12 ? 2 : 3;
  return new Intl.NumberFormat(TAGS[lang] ?? lang, { style: "unit", unit: ["kilobyte", "megabyte", "gigabyte", "terabyte"][i], maximumFractionDigits: i > 1 ? 1 : 0 }).format(b / 1000 ** (i + 1));
};

// ── Server ──
class Refused extends Error {
  constructor(status, text) { super(text); this.status = status; }
}
async function api(method, path, body) {
  const raw = body instanceof Blob;
  let r;
  try {
    r = await fetch(path, { method, body: raw ? body : body && JSON.stringify(body), headers: body ? { "Content-Type": raw ? "application/octet-stream" : "application/json" } : {} });
  } catch {
    throw new Refused(0, t("offline"));
  }
  const v = await r.json().catch(() => ({}));
  if (r.ok) return v;
  if (r.status === 401 && me) { me = null; gate(); }
  throw new Refused(r.status, t({ 403: "forbidden", 413: "tooBig", 415: "badFile", 422: "damaged", 507: "noSpace" }[r.status] ?? "failed"));
}
/** Runs an action and tells the person when it fails. */
const go = (f) => async (...a) => { try { return await f(...a); } catch (e) { if (!(e instanceof Refused)) console.error(e); if (e.status !== 401) toast(e instanceof Refused ? e.message : t("failed")); } };

let me = null, asks = [], rev = 0, scanning = null;
const tracks = new Map(), lists = new Map();
let cache = {};
const all = () => (cache.all ??= [...tracks.values()].sort((a, b) => byText(a.artist, b.artist) || byText(a.album, b.album) || a.disc_no - b.disc_no || a.track_no - b.track_no || byText(a.title, b.title)));
const allAlbums = () => (cache.albums ??= albums(all()).sort((a, b) => b.created - a.created));
const allProblems = () => (cache.problems ??= problems(all()));
let syncing = null;
const sync = () => (syncing ??= pull().finally(() => { syncing = null; }));
async function pull() {
  let l;
  try {
    l = await api("GET", `/v1/library?since=${rev}`);
  } catch (e) {
    if (e.status !== 410) throw e;
    rev = 0; tracks.clear(); lists.clear();
    l = await api("GET", "/v1/library?since=0");
  }
  const fresh = l.rev !== rev || String(l.scan) !== String(scanning);
  for (const x of l.tracks) tracks.set(x.id, x);
  for (const x of l.playlists) lists.set(x.id, x);
  for (const id of l.gone) { tracks.delete(id); lists.delete(id); picked.delete(id); }
  rev = l.rev; scanning = l.scan; cache = {};
  if (fresh) draw(true);
}
async function news() {
  if (document.hidden || !me) return;
  try {
    if (me.role === "owner") {
      const l = await api("GET", "/v1/asks");
      if (JSON.stringify(l) !== JSON.stringify(asks)) { asks = l; draw(true); }
    }
    await sync();
  } catch { /* the next round will tell */ }
}
const may = (role) => me && (me.role === "owner" || me.role === role);
const canEdit = () => may("add");

// ── Small pieces ──
let toastTimer;
function toast(text, label, action) {
  $("#toast")?.remove();
  clearTimeout(toastTimer);
  const el = h("div", { id: "toast", role: "status" }, h("span", {}, text), label && h("button", { onclick: () => { el.remove(); action(); } }, label));
  document.body.append(el);
  toastTimer = setTimeout(() => el.remove(), label ? 9000 : 4500);
}
const btn = (text, onclick, kind = "", ic) => h("button", { type: "button", className: `btn ${kind}`, onclick, "aria-label": text }, ic && icon(ic), h("span", {}, text));
const key = (ic, label, onclick, cls = "") => h("button", { type: "button", className: `icon ${cls}`, title: label, "aria-label": label, onclick }, icon(ic));
const art = (cover, ic = "albums") => (cover ? h("img", { className: "art", src: `/v1/covers/${cover}`, alt: "", loading: "lazy", decoding: "async" }) : h("span", { className: "art" }, icon(ic)));
const who = (a) => a.artist ?? t("various");
function modal(title, body, actions, big) {
  const d = h("dialog", { className: big ? "big" : "" }, h("form", { method: "dialog", onsubmit: (e) => { e.preventDefault(); actions?.[0]?.[1]?.(d); } },
    h("div", { className: "row" }, h("h2", { className: "grow" }, title), key("x", t("close"), () => d.close())), body,
    actions && h("div", { className: "row" }, actions.map(([text, , kind], i) => (i ? btn(text, () => actions[i][1](d), kind) : h("button", { className: `btn ${kind ?? "main"}` }, text))))));
  d.addEventListener("close", () => d.remove());
  d.addEventListener("click", (e) => { if (e.target === d) d.close(); });
  document.body.append(d);
  d.showModal();
  (d.querySelector("input:not([type=checkbox])") ?? d.querySelector(".btn.main"))?.focus();
  return d;
}
const field = (label, props) => { const i = h("input", { autocomplete: "off", ...props }); return [h("label", { className: "f" }, label, i), i]; };
async function copy(text) {
  try {
    await navigator.clipboard.writeText(text);
  } catch {
    // Browsers give no clipboard to plain http, which is what a home address is.
    const a = h("textarea", { value: text, readOnly: true });
    (document.querySelector("dialog[open]") ?? document.body).append(a);
    a.select();
    const ok = document.execCommand("copy");
    a.remove();
    if (!ok) return toast(t("copyFailed"));
  }
  toast(t("copied"));
}
function choose(accept, more, done) {
  const i = h("input", { type: "file", accept, multiple: more, hidden: true, onchange: () => { done([...i.files]); i.remove(); }, oncancel: () => i.remove() });
  document.body.append(i);
  i.click();
}

// ── Player ──
const audio = new Audio();
const can = Object.entries({ mp3: "audio/mpeg", flac: "audio/flac", wav: "audio/wav", ogg: 'audio/ogg; codecs="vorbis"', opus: 'audio/ogg; codecs="opus"', aac: 'audio/mp4; codecs="mp4a.40.2"', alac: 'audio/mp4; codecs="alac"' }).filter(([, m]) => audio.canPlayType(m)).map(([k]) => k).join(",");
const player = { queue: [], at: -1, shuffle: false, repeat: false, misses: 0 };
const current = () => tracks.get(player.queue[player.at]);
audio.volume = Number(kept("volume") ?? 1);
function play(ids, at = 0) {
  player.queue = ids; player.at = at; player.misses = 0;
  if (player.shuffle) mix();
  start();
}
function mix() {
  const now = player.queue[player.at], rest = player.queue.filter((_, i) => i !== player.at);
  for (let i = rest.length - 1; i > 0; i--) { const j = Math.floor(Math.random() * (i + 1)); [rest[i], rest[j]] = [rest[j], rest[i]]; }
  player.queue = [now, ...rest]; player.at = 0;
}
function start() {
  const x = current();
  if (!x) return drawBar();
  audio.src = `/v1/play/${x.id}?can=${can}`;
  audio.play().catch(() => {}); // the error event says why
  if ("mediaSession" in navigator) navigator.mediaSession.metadata = new MediaMetadata({ title: x.title, artist: x.artist, album: x.album, artwork: x.cover ? [{ src: `/v1/covers/${x.cover}` }] : [] });
  drawBar();
  for (const el of document.querySelectorAll(".track")) el.classList.toggle("on", el.dataset.id === x.id);
}
function skip(by, self) {
  let n = player.at + by;
  if (by < 0 && audio.currentTime > 4) { audio.currentTime = 0; return; }
  if (n >= player.queue.length) { if (self && !player.repeat) return drawBar(); n = 0; }
  player.at = Math.max(0, n);
  start();
}
audio.addEventListener("ended", () => skip(1, true));
audio.addEventListener("playing", () => { player.misses = 0; drawBar(); });
audio.addEventListener("pause", drawBar);
audio.addEventListener("error", () => {
  if (!audio.getAttribute("src")) return;
  toast(t("cannotPlay", { title: current()?.title ?? "" }));
  if (++player.misses < Math.min(4, player.queue.length)) skip(1, true);
  else drawBar();
});
audio.addEventListener("timeupdate", () => {
  const s = $("#seek"), x = current();
  if (!s || !x) return;
  if (!s.matches(":active")) s.value = audio.currentTime;
  $("#past").textContent = clock(audio.currentTime * 1000);
});
if ("mediaSession" in navigator) for (const [k, f] of [["play", () => audio.play()], ["pause", () => audio.pause()], ["previoustrack", () => skip(-1)], ["nexttrack", () => skip(1)]]) navigator.mediaSession.setActionHandler(k, f);
function drawBar() {
  const bar = $("#bar"), x = current();
  if (!bar) return;
  bar.hidden = !x;
  if (!x) return;
  const focus = bar.contains(document.activeElement) ? document.activeElement.getAttribute("aria-label") : null;
  bar.replaceChildren(
    h("div", { className: "now" }, art(x.cover, "songs"), h("div", {}, h("b", { className: "cut" }, x.title), h("span", { className: "cut small muted" }, x.artist))),
    h("div", { className: "mid" },
      h("div", { className: "keys" },
        key("shuffle", t("shuffle"), () => { player.shuffle = !player.shuffle; if (player.shuffle) mix(); drawBar(); }, `wide ${player.shuffle ? "on" : ""}`),
        key("prev", t("prev"), () => skip(-1)),
        key(audio.paused ? "play" : "pause", audio.paused ? t("play") : t("pause"), () => (audio.paused ? audio.play().catch(() => {}) : audio.pause()), "main"),
        key("next", t("next"), () => skip(1)),
        key("repeat", t("repeat"), () => { player.repeat = !player.repeat; drawBar(); }, `wide ${player.repeat ? "on" : ""}`)),
      h("div", { className: "seek" }, h("span", { id: "past" }, clock(audio.currentTime * 1000)), h("input", { id: "seek", type: "range", min: 0, max: x.duration_ms / 1000, step: 1, value: audio.currentTime, "aria-label": t("position"), onchange: (e) => { audio.currentTime = Number(e.target.value); } }), h("span", {}, clock(x.duration_ms)))),
    h("div", { className: "vol" }, icon("volume"), h("input", { type: "range", min: 0, max: 1, step: 0.02, value: audio.volume, "aria-label": t("volume"), oninput: (e) => { audio.volume = Number(e.target.value); kept("volume", e.target.value); } })));
  if (focus) [...bar.querySelectorAll("[aria-label]")].find((e) => e.getAttribute("aria-label") === focus)?.focus();
}

// ── Lists of tracks ──
const picked = new Set();
let lastPick = null, watcher = null;
/** Rows appear as they are scrolled to: a library may have a hundred thousand. */
function rows(list, { numbers, reorder } = {}) {
  const box = h("div"), ids = list.map((x) => x.id), end = h("div");
  let n = 0;
  const pick = (id, i, e) => {
    const on = !picked.has(id), from = e.shiftKey && lastPick != null ? lastPick : i;
    for (let j = Math.min(from, i); j <= Math.max(from, i); j++) on ? picked.add(ids[j]) : picked.delete(ids[j]);
    lastPick = i;
    for (const el of box.children) if (el.dataset.id) el.querySelector("input").checked = picked.has(el.dataset.id);
    drawBatch(list);
  };
  const more = () => {
    for (const x of list.slice(n, n + 150)) {
      const i = n++;
      const el = h("div", { className: `track ${current()?.id === x.id ? "on" : ""}` },
        h("input", { type: "checkbox", checked: picked.has(x.id), "aria-label": t("select", { title: x.title }), onclick: (e) => pick(x.id, i, e) }),
        h("button", { type: "button", className: "go", onclick: () => play(ids, i) },
          numbers ? h("span", { className: "no" }, x.track_no || "") : art(x.cover, "songs"),
          h("span", { className: "t" }, h("b", { className: "cut" }, x.title), h("span", { className: "cut small muted" }, numbers ? x.artist : [x.artist, x.album].filter(Boolean).join(" · "))),
          x.error ? h("span", { className: "tag" }, t("broken")) : h("span", { className: "tag wide" }, `${x.format.toUpperCase()}${x.lossless && x.sample_rate ? ` ${x.bit_depth || ""}/${x.sample_rate / 1000}` : x.bitrate_kbps ? ` ${x.bitrate_kbps}` : ""}`),
          h("time", {}, clock(x.duration_ms))),
        reorder && [key("up", t("moveUp"), () => reorder(i, i - 1), "wide"), key("down", t("moveDown"), () => reorder(i, i + 1), "wide")]);
      el.dataset.id = x.id;
      if (reorder) {
        el.draggable = true;
        el.addEventListener("dragstart", (e) => e.dataTransfer.setData("text/ampwit", String(i)));
        el.addEventListener("dragover", (e) => { if (e.dataTransfer.types.includes("text/ampwit")) e.preventDefault(); });
        el.addEventListener("drop", (e) => { const f = e.dataTransfer.getData("text/ampwit"); if (f) { e.preventDefault(); e.stopPropagation(); reorder(Number(f), i); } });
      }
      box.append(el);
    }
    box.append(end);
    page.rows = n;
    if (n >= list.length) end.remove();
  };
  const before = page.rows ?? 0; // redrawn while scrolled deep down
  do more(); while (n < Math.min(before, list.length));
  watcher?.disconnect();
  if (n < list.length) { watcher = new IntersectionObserver((e) => { if (e.some((x) => x.isIntersecting)) more(); }, { rootMargin: "1200px" }); watcher.observe(end); }
  return box;
}
const chosen = () => [...picked].map((id) => tracks.get(id)).filter(Boolean);
let shown = [];
function batch(list) { shown = list; return h("div", { id: "batch" }, batchBar()); }
function drawBatch(list) { shown = list; $("#batch")?.replaceChildren(...[batchBar()].filter(Boolean)); }
function batchBar() {
  if (!picked.size) return null;
  return h("div", { className: "batch row" }, h("b", { className: "grow" }, t("picked", { n: num(picked.size) })),
    btn(t("selectAll"), () => { for (const x of shown) picked.add(x.id); draw(true); }),
    canEdit() && [btn(t("toPlaylist"), () => toPlaylist([...picked])), btn(t("editTags"), () => editTags(chosen())), btn(t("remove"), () => remove([...picked]), "bad")],
    key("x", t("clear"), () => { picked.clear(); draw(true); }));
}
const remove = go(async (ids) => {
  const r = await api("POST", "/v1/tracks/trash", { ids });
  picked.clear();
  await sync();
  draw(true);
  if (r.refused) toast(t("readOnly", { n: num(r.refused) }));
  else toast(t("trashed", { n: num(r.ids.length) }), t("undo"), go(async () => { await api("POST", "/v1/tracks/restore", { ids: r.ids }); await sync(); }));
});
const newId = () => [...crypto.getRandomValues(new Uint8Array(12))].map((x) => x.toString(16).padStart(2, "0")).join("");
const saveList = (l) => api("PUT", `/v1/playlists/${l.id}`, { name: l.name, items: l.items }).then(sync);
function askName(title, value, done) {
  const [el, i] = field(t("name"), { value, required: true, maxLength: 60 });
  modal(title, el, [[t("save"), go(async (d) => { if (!i.value.trim()) return i.focus(); await done(i.value.trim()); d.close(); })]]);
}
function toPlaylist(ids) {
  const d = modal(t("toPlaylist"), h("div", { className: "page" },
    btn(t("newPlaylist"), () => { d.close(); askName(t("newPlaylist"), "", async (name) => { await saveList({ id: newId(), name, items: ids }); picked.clear(); draw(true); toast(t("saved")); }); }, "main"),
    [...lists.values()].sort((a, b) => byText(a.name, b.name)).map((l) => btn(l.name, go(async () => {
      const add = ids.filter((x) => !l.items.includes(x));
      await saveList({ ...l, items: [...l.items, ...add] });
      picked.clear(); draw(true); d.close(); toast(t("added", { n: num(add.length), name: l.name }));
    })))));
}

const uploadCover = async (file) => (await api("POST", "/v1/covers", await shrink(file))).cover;
/** Pictures over 8 MB do not pass; anything the browser can show becomes a JPEG of a sensible size. */
async function shrink(file) {
  if (file.size < 7e6 && /^image\/(jpeg|png|webp)$/.test(file.type)) return file;
  const b = await createImageBitmap(file).catch(() => { throw new Refused(415, t("badFile")); });
  const k = Math.min(1, 3000 / Math.max(b.width, b.height)), c = h("canvas", { width: Math.round(b.width * k), height: Math.round(b.height * k) });
  c.getContext("2d").drawImage(b, 0, 0, c.width, c.height);
  return new Promise((done) => c.toBlob(done, "image/jpeg", 0.92));
}
const setCover = go(async (list, file) => {
  toast(t("saving"));
  const cover = await uploadCover(file);
  await api("PATCH", "/v1/tracks", { ids: list.map((x) => x.id), fields: { cover } });
  await sync();
  toast(t("saved"));
});

function editTags(list) {
  if (!list.length) return;
  const one = list.length === 1, inputs = {};
  const make = (k, number) => {
    const v = common(list, k);
    const [el, i] = field(t(`tag_${k}`), { value: v || "", placeholder: v === null ? t("differ") : "", inputMode: number ? "numeric" : "text", maxLength: number ? 4 : 2000 });
    inputs[k] = [i, v === null ? null : String(v || ""), number];
    return el;
  };
  const order = h("input", { type: "checkbox" });
  let cover;
  const see = h("div", { className: "row" });
  const drawCover = () => {
    const c = cover ?? common(list, "cover");
    const a = art(c || "");
    a.style.width = "88px";
    see.replaceChildren(a, btn(t("chooseCover"), () => choose("image/*", false, go(async ([f]) => { cover = await uploadCover(f); drawCover(); }))), (c || c === null) && btn(t("removeCover"), () => { cover = ""; drawCover(); }));
  };
  drawCover();
  modal(one ? t("editTags") : t("editMany", { n: num(list.length) }), h("div", { className: "page" }, see,
    one && make("title"), make("artist"), make("album"), make("album_artist"),
    h("div", { className: "two" }, make("year", true), one && make("track_no", true), make("disc_no", true)), make("genre"), make("composer"),
    !one && h("label", { className: "row" }, order, t("number"))),
  [[t("save"), go(async (d) => {
    const fields = {};
    for (const [k, [i, was, number]] of Object.entries(inputs)) {
      const v = i.value.trim();
      if (was === null ? v === "" : v === was) continue;
      if (number && !/^\d*$/.test(v)) return i.focus();
      if (k === "title" && !v) return i.focus();
      fields[k] = number ? Number(v) : v;
    }
    if (cover !== undefined) fields.cover = cover;
    const save = d.querySelector(".btn.main");
    save.disabled = true;
    try {
      let left = 0;
      const step = async (ids, f) => { left += (await api("PATCH", "/v1/tracks", { ids, fields: f })).kept; };
      // Small portions: a tunnel cuts a request that takes minutes.
      if (order.checked) for (const [i, x] of list.entries()) { save.textContent = `${i + 1} / ${list.length}`; await step([x.id], { ...fields, track_no: i + 1 }); }
      else if (Object.keys(fields).length) for (let i = 0; i < list.length; i += 10) { save.textContent = `${i} / ${list.length}`; await step(list.slice(i, i + 10).map((x) => x.id), fields); }
      picked.clear();
      d.close();
      await sync();
      draw(true);
      toast(left ? t("savedHere", { n: num(left) }) : t("saved"));
    } finally { save.disabled = false; save.textContent = t("save"); }
  })]]);
}

// ── Uploading ──
const PIECE = 4 << 20, jobs = [];
let running = 0, hashId = 0, worker;
const waiting = new Map();
function hash(file) {
  if (!worker) {
    worker = new Worker("/hash.js", { type: "module" });
    worker.onmessage = ({ data }) => { waiting.get(data.id)?.(data.sha); waiting.delete(data.id); };
  }
  return new Promise((done) => { waiting.set(++hashId, done); worker.postMessage({ id: hashId, file }); });
}
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
async function insist(f) {
  for (let i = 0; ; i++) {
    try { return await f(); } catch (e) {
      const passing = e.status === 0 || e.status === 429 || (e.status >= 500 && e.status !== 507);
      if (!passing || i >= 8) throw e;
      await sleep(Math.min(30000, 500 * 2 ** i));
    }
  }
}
async function send(j) {
  j.state = "hash";
  const sha = await hash(j.file);
  if (!sha) throw new Refused(0, t("cannotRead"));
  j.state = "send";
  const had = (await insist(() => api("POST", "/v1/uploads/check", { sha256: [sha] })))[sha];
  if (had) { j.sent = j.file.size; j.state = "had"; j.track = had; return; }
  let at = Math.min((await insist(() => api("GET", `/v1/uploads/${sha}`))).got, j.file.size);
  j.sent = at;
  while (at < j.file.size) {
    if (j.stop) return;
    try {
      await insist(() => api("PUT", `/v1/uploads/${sha}?at=${at}`, j.file.slice(at, at + PIECE)));
      at = Math.min(at + PIECE, j.file.size);
    } catch (e) {
      if (e.status !== 409) throw e;
      at = (await api("GET", `/v1/uploads/${sha}`)).got; // the server lost some: go on from what it has
    }
    j.sent = at;
    drawLoads();
  }
  const r = await insist(() => api("POST", `/v1/uploads/${sha}`, { name: j.path }));
  j.track = r.track.id; j.full = r.track;
  j.state = r.had ? "had" : "done";
}
function pump() {
  while (running < 2) {
    const j = jobs.find((x) => x.state === "wait" && !x.stop);
    if (!j) break;
    running++;
    j.state = "hash";
    send(j).catch((e) => { j.state = "failed"; j.why = e instanceof Refused ? e.message : t("failed"); }).finally(async () => {
      running--;
      pump();
      drawLoads();
      if (j.group.jobs.every((x) => !["wait", "hash", "send"].includes(x.state)) && !j.group.ended) { j.group.ended = true; await finishGroup(j.group).catch((e) => { j.group.why = e instanceof Refused ? e.message : t("failed"); drawLoads(); }); }
      if (!running) go(sync)();
    });
  }
  drawLoads();
}
/** Once a folder is in: keep a compilation together, give it its cover and booklet. */
async function finishGroup(g) {
  const fresh = g.jobs.filter((j) => j.state === "done").map((j) => j.full);
  if (!fresh.length) return;
  for (const { ids, album_artist } of gather(fresh)) await api("PATCH", "/v1/tracks", { ids, fields: { album_artist } });
  const images = [...g.images], bare = fresh.filter((x) => !x.cover);
  if (images.length && bare.length) await api("PATCH", "/v1/tracks", { ids: bare.map((x) => x.id), fields: { cover: await uploadCover(images[0].file) } });
  for (const i of images.slice(0, 60)) await api("POST", `/v1/tracks/${fresh[0].id}/images?name=${encodeURIComponent(i.path.slice(i.path.lastIndexOf("/") + 1))}`, await shrink(i.file)).catch(() => {});
  await sync();
}
function drawLoads() {
  let el = $("#loads");
  if (!jobs.length) return el?.remove();
  if (!el) document.body.append((el = h("section", { id: "loads", "aria-label": t("upload") })));
  const total = jobs.reduce((s, j) => s + j.file.size, 0), sent = jobs.reduce((s, j) => s + (j.sent ?? 0), 0);
  const count = (s) => jobs.filter((j) => s.includes(j.state)).length;
  const busy = count(["wait", "hash", "send"]), failed = jobs.filter((j) => j.state === "failed"), had = count(["had"]);
  el.replaceChildren(h("div", { className: "row" }, h("b", { className: "grow" }, busy ? t("uploading", { done: num(jobs.length - busy), total: num(jobs.length) }) : t("uploaded", { n: num(count(["done"])) })),
    key("x", busy ? t("stop") : t("close"), () => { for (const j of jobs) j.stop = true; jobs.length = 0; drawLoads(); })),
  busy ? h("progress", { max: total || 1, value: sent }) : "",
  busy ? h("span", { className: "small muted" }, `${size(sent)} / ${size(total)}`) : "",
  had ? h("span", { className: "small muted" }, t("alreadyHere", { n: num(had) })) : "",
  failed.length ? h("ul", {}, failed.map((j) => h("li", {}, h("b", {}, j.path.slice(j.path.lastIndexOf("/") + 1)), " · ", j.why))) : "",
  failed.length ? btn(t("retry"), () => { for (const j of failed) { j.state = "wait"; j.group.ended = false; } pump(); }) : "");
}
addEventListener("beforeunload", (e) => { if (jobs.some((j) => ["wait", "hash", "send"].includes(j.state))) e.preventDefault(); });
function preview(files) {
  const { groups, skipped } = folders(files);
  if (!groups.length) return toast(t("noMusic"));
  const urls = [], boxes = new Map();
  const d = modal(t("upload"), h("div", { className: "page" }, h("ul", {}, groups.map((g) => {
    const box = h("input", { type: "checkbox", checked: true });
    boxes.set(g, box);
    let a = art("");
    if (g.images.length) { const u = URL.createObjectURL(g.images[0].file); urls.push(u); a = h("img", { className: "art", src: u, alt: "" }); }
    a.style.width = "56px";
    return h("li", {}, h("label", { className: "row" }, box, a, h("span", { className: "grow" }, h("b", {}, g.name || t("files")), h("br"), h("span", { className: "small muted" }, [t("tracksN", { n: num(g.audio.length) }), g.images.length && t("picturesN", { n: num(g.images.length) }), size(g.size)].filter(Boolean).join(" · ")))));
  })), skipped ? h("p", { className: "small muted" }, t("skipped", { n: num(skipped) })) : null),
  [[t("uploadNow"), () => {
    if (jobs.every((j) => ["done", "had", "failed"].includes(j.state))) jobs.length = 0;
    for (const g of groups) {
      if (!boxes.get(g).checked) continue;
      const group = { images: g.images, jobs: [] };
      group.jobs = g.audio.map((f) => ({ ...f, group, state: "wait" }));
      jobs.push(...group.jobs);
    }
    d.close();
    pump();
  }]]);
  d.addEventListener("close", () => urls.forEach((u) => URL.revokeObjectURL(u)));
}
function addMusic() {
  const from = (dir) => {
    const i = h("input", { type: "file", multiple: true, hidden: true, onchange: () => { d.close(); preview([...i.files].map((file) => ({ file, path: file.webkitRelativePath || file.name }))); i.remove(); } });
    if (dir) i.webkitdirectory = true;
    document.body.append(i);
    i.click();
  };
  const d = modal(t("addMusic"), h("div", { className: "page" }, h("p", { className: "muted" }, t("addHint")), h("div", { className: "row" }, btn(t("chooseFolder"), () => from(true), "main"), btn(t("chooseFiles"), () => from(false)))));
}
async function dropped(items) {
  const out = [], roots = [...items].map((i) => i.webkitGetAsEntry?.()).filter(Boolean);
  const walk = async (e) => {
    if (e.isFile) return out.push({ path: e.fullPath.slice(1), file: await new Promise((ok, no) => e.file(ok, no)) });
    const r = e.createReader();
    for (;;) {
      const l = await new Promise((ok, no) => r.readEntries(ok, no)); // a hundred at a time
      if (!l.length) break;
      for (const x of l) await walk(x);
    }
  };
  for (const e of roots) await walk(e);
  return out;
}
let over = 0;
const hasFiles = (e) => me && canEdit() && e.dataTransfer?.types.includes("Files");
addEventListener("dragenter", (e) => { if (hasFiles(e)) { over++; document.body.classList.add("drop"); } });
addEventListener("dragleave", (e) => { if (hasFiles(e) && --over <= 0) { over = 0; document.body.classList.remove("drop"); } });
addEventListener("dragover", (e) => { if (hasFiles(e)) e.preventDefault(); });
addEventListener("drop", go(async (e) => {
  if (!hasFiles(e)) return;
  e.preventDefault();
  over = 0;
  document.body.classList.remove("drop");
  const files = await dropped(e.dataTransfer.items);
  if (page.album && files.length === 1 && isImage(files[0].path)) return setCover(page.album.tracks, files[0].file);
  preview(files);
}));
addEventListener("paste", (e) => {
  const f = [...(e.clipboardData?.files ?? [])].find((x) => x.type.startsWith("image/"));
  if (f && page.album && canEdit() && !document.querySelector("dialog[open]")) { e.preventDefault(); setCover(page.album.tracks, f); }
});

// ── Pages ──
let page = {}, query = "";
const route = () => { const [, name = "", ...rest] = location.hash.replace(/^#/, "").split("/"); return [name || "albums", decodeURIComponent(rest.join("/"))]; };
const to = (name, arg) => `#/${name}${arg ? `/${encodeURIComponent(arg)}` : ""}`;
const total = (l) => [t("tracksN", { n: num(l.length) }), clock(l.reduce((s, x) => s + x.duration_ms, 0)), size(l.reduce((s, x) => s + x.size, 0))].join(" · ");
const empty = (text, ...more) => h("div", { className: "empty" }, icon("songs"), h("p", {}, text), more);
const tile = (a) => h("a", { className: "tile", href: to("album", a.key) }, art(a.cover), h("b", { className: "cut" }, a.title), h("span", { className: "cut small muted" }, [who(a), a.year || ""].filter(Boolean).join(" · ")));

const PAGES = {
  albums() {
    const l = query ? albums(find(all(), query)) : allAlbums();
    if (!tracks.size) return scanning ? empty(t("scanning", { done: num(scanning[0]), total: num(scanning[1]) })) : empty(canEdit() ? t("emptyLibrary") : t("emptyGuest"), canEdit() && btn(t("addMusic"), addMusic, "main", "add"));
    return [h("h1", {}, t("albums")), l.length ? h("div", { className: "grid" }, l.slice(0, page.more ?? 200).map(tile)) : empty(t("nothing")), l.length > (page.more ?? 200) && btn(t("more"), () => { page.more = (page.more ?? 200) + 400; draw(true); })];
  },
  songs() {
    const l = find(all(), query);
    return [h("h1", {}, t("songs")), l.length ? [h("div", { className: "row" }, h("span", { className: "muted grow" }, total(l)), btn(t("play"), () => play(l.map((x) => x.id)), "main", "play")), batch(l), rows(l)] : empty(t("nothing"))];
  },
  album(id) {
    const a = allAlbums().find((x) => x.key === id);
    if (!a) return empty(t("nothing"));
    page.album = a;
    const l = query ? find(a.tracks, query) : a.tracks;
    const shots = h("div", { className: "shots" });
    booklet(a, shots);
    return [h("div", { className: "album" },
      canEdit() ? h("button", { type: "button", className: "cover", "aria-label": t("chooseCover"), onclick: () => choose("image/*", false, ([f]) => setCover(a.tracks, f)) }, art(a.cover), h("span", {}, t("coverHint"))) : h("div", { className: "cover" }, art(a.cover)),
      h("div", {}, h("h1", {}, a.title), h("p", {}, [who(a), a.year || ""].filter(Boolean).join(" · ")), h("p", { className: "muted small" }, total(a.tracks)),
        h("div", { className: "row" }, btn(t("play"), () => play(a.tracks.map((x) => x.id)), "main", "play"), canEdit() && [btn(t("editTags"), () => editTags(a.tracks), "", "edit"), btn(t("toPlaylist"), () => toPlaylist(a.tracks.map((x) => x.id)), "", "lists")]))),
    batch(l), rows(l, { numbers: true }), shots];
  },
  playlists() {
    const l = [...lists.values()].filter((x) => !query || x.name.toLowerCase().includes(query.toLowerCase())).sort((a, b) => byText(a.name, b.name));
    const make = canEdit() && btn(t("newPlaylist"), () => askName(t("newPlaylist"), "", async (name) => { const id = newId(); await saveList({ id, name, items: [] }); location.hash = to("playlist", id); }), "main");
    return [h("div", { className: "row" }, h("h1", { className: "grow" }, t("playlists")), l.length > 0 && make),
      l.length ? h("div", { className: "grid" }, l.map((x) => h("a", { className: "tile", href: to("playlist", x.id) }, art(x.items.map((i) => tracks.get(i)?.cover).find(Boolean), "lists"), h("b", { className: "cut" }, x.name), h("span", { className: "small muted" }, t("tracksN", { n: num(x.items.filter((i) => tracks.has(i)).length) }))))) : empty(t("emptyPlaylists"), make)];
  },
  playlist(id) {
    const p = lists.get(id);
    if (!p) return empty(t("nothing"));
    const l = p.items.map((i) => tracks.get(i)).filter(Boolean);
    const reorder = go(async (from, at) => { if (at < 0 || at >= l.length) return; const items = move(l.map((x) => x.id), from, at); lists.set(id, { ...p, items }); draw(true); await saveList({ ...p, items }); });
    return [h("div", { className: "row" }, h("div", { className: "grow" }, h("h1", {}, p.name), h("p", { className: "muted small" }, total(l))), l.length > 0 && btn(t("play"), () => play(l.map((x) => x.id)), "main", "play"),
      canEdit() && [btn(t("rename"), () => askName(t("rename"), p.name, (name) => saveList({ ...p, name }))), btn(t("deletePlaylist"), go(async () => {
        await api("DELETE", `/v1/playlists/${id}`);
        location.hash = to("playlists");
        await sync();
        toast(t("playlistGone"), t("undo"), go(() => saveList(p)));
      }), "bad")]),
    l.length ? [picked.size > 0 && canEdit() && btn(t("outOfList"), go(async () => { const items = p.items.filter((x) => !picked.has(x)); picked.clear(); await saveList({ ...p, items }); draw(true); toast(t("saved"), t("undo"), go(() => saveList(p))); })), batch(l), rows(l, { reorder: canEdit() && !query && reorder })] : empty(t("emptyPlaylist"))];
  },
  attention(kind) {
    const p = allProblems();
    if (kind && p[kind]) return [h("div", { className: "row" }, h("h1", { className: "grow" }, t(kind)), h("a", { className: "btn", href: to("attention") }, t("back"))), h("p", { className: "muted" }, t(`${kind}Hint`)), p[kind].length ? [batch(p[kind]), rows(p[kind])] : empty(t("allGood"))];
    const l = Object.entries(p).filter(([, x]) => x.length);
    return [h("h1", {}, t("attention")), l.length ? l.map(([k, x]) => h("a", { className: "card row tile", href: to("attention", k) }, h("span", { className: "grow" }, h("b", {}, t(k)), h("br"), h("span", { className: "small muted" }, t(`${k}Hint`))), h("b", { className: "code" }, num(x.length)))) : empty(t("allGood"))];
  },
  phones() {
    const devices = h("ul"), status = h("p", { className: "muted" });
    if (may("owner")) go(async () => {
      devices.replaceChildren(...(await api("GET", "/v1/devices")).map((d) => h("li", {}, icon(d.kind === "web" ? "albums" : "phone"),
        h("span", { className: "grow" }, h("b", {}, d.name), h("br"), h("span", { className: "small muted" }, [t(`role_${d.role}`), d.id === me.device ? t("thisBrowser") : t("seen", { date: new Date(d.seen * 1000).toLocaleDateString(TAGS[lang] ?? lang) })].join(" · "))),
        d.id !== me.device && btn(t("disconnect"), () => modal(t("disconnectAsk", { name: d.name }), h("p", {}, t("disconnectHint")), [[t("disconnect"), go(async (m) => { await api("DELETE", `/v1/devices/${d.id}`); m.close(); draw(); }), "bad"]]), "bad"))));
    })();
    go(async () => { const s = await api("GET", "/v1/status"); status.textContent = [t("tracksN", { n: num(s.tracks) }), size(s.size), s.free >= 0 && t("free", { size: size(s.free) }), `Ampwit Server ${s.version}`].filter(Boolean).join(" · "); })();
    return [h("h1", {}, t("phones")),
      h("section", { className: "card" }, h("h2", {}, t("connect")), h("p", { className: "muted" }, t("connectHint")), linkBox()),
      may("owner") && h("section", { className: "card" }, h("h2", {}, t("devices")), devices),
      h("section", { className: "card" }, h("h2", {}, t("players")), h("p", { className: "muted" }, t("playersHint")), playerBox()),
      h("section", { className: "card" }, h("h2", {}, t("server")), status, scanning && h("p", {}, t("scanning", { done: num(scanning[0]), total: num(scanning[1]) })),
        h("label", { className: "f" }, t("language"), h("select", { onchange: async (e) => { kept("lang", e.target.value); await speak(e.target.value); frame(); } }, Object.entries(LANGS).map(([k, v]) => h("option", { value: k, selected: k === lang }, v)))),
        h("div", { className: "row" }, canEdit() && btn(t("rescan"), go(async () => { await api("POST", "/v1/scan"); toast(t("rescanning")); setTimeout(go(sync), 1500); })),
          btn(t("leave"), () => modal(t("leave"), h("p", {}, t("leaveHint")), [[t("leave"), go(async (m) => { await api("DELETE", `/v1/devices/${me.device}`); m.close(); audio.pause(); me = null; gate(); }), "bad"]]), "bad")))];
  },
};
function linkBox() {
  const box = h("div", { className: "page" }), role = h("select", {}, (may("owner") ? ["mine", "listen", "add", "owner"] : ["mine"]).map((r) => h("option", { value: r }, t(`role_${r}`))));
  const make = go(async () => {
    const r = await api("POST", "/v1/links", role.value === "mine" ? { mine: true } : { role: role.value });
    if (!r.links.length) return toast(t("noAddress"));
    let i = 0;
    const show = () => {
      const l = r.links[i];
      box.replaceChildren(h("div", { className: "qr" }, h("img", { src: `data:image/png;base64,${l.qr}`, alt: t("qr") }), h("div", {},
        r.links.length > 1 && h("label", { className: "f" }, t("address"), h("select", { onchange: (e) => { i = Number(e.target.value); show(); } }, r.links.map((x, j) => h("option", { value: j, selected: j === i }, x.url.split("/#")[0])))),
        h("input", { readOnly: true, value: l.url, "aria-label": t("link"), onfocus: (e) => e.target.select() }), btn(t("copyLink"), () => copy(l.url), "main"), h("p", { className: "small muted" }, t("linkLife")))));
    };
    show();
  });
  return h("div", { className: "page" }, h("label", { className: "f" }, t("allow"), role), h("div", {}, btn(t("makeLink"), make, "main")), box);
}
/** Other players (OpenSubsonic): the password is shown once. */
function playerBox() {
  const box = h("div", { className: "page" });
  const line = (k, v) => h("label", { className: "f" }, t(k), h("input", { readOnly: true, value: v, onfocus: (e) => e.target.select() }));
  const make = (name) => go(async () => {
    const p = await api("POST", "/v1/players", { name });
    box.classList.add("once");
    box.replaceChildren(line("address", p.addresses[0] ?? location.origin), line("login", p.user), line("password", p.password), h("p", { className: "small muted" }, t("passwordOnce")));
  })();
  return h("div", { className: "page" }, h("div", {}, btn(t("addPlayer"), () => askName(t("addPlayer"), "", make))), box);
}
const booklet = async (a, box) => {
  // One album may lie in several folders ("Disc 1", "Disc 2").
  const first = [...new Map(a.tracks.map((x) => [x.path.slice(0, x.path.lastIndexOf("/")), x])).values()].slice(0, 10);
  const l = (await Promise.all(first.map(async (x) => (await api("GET", `/v1/tracks/${x.id}/images`).catch(() => [])).map((n) => `/v1/tracks/${x.id}/images/${n.split("/").map(encodeURIComponent).join("/")}`)))).flat();
  const own = a.tracks.find((x) => x.root === "music");
  const add = canEdit() && own && btn(t("addPictures"), () => choose("image/*", true, go(async (files) => {
    for (const f of files) await api("POST", `/v1/tracks/${own.id}/images?name=${encodeURIComponent(f.name)}`, await shrink(f));
    draw(true);
  })));
  if (l.length || add) box.before(h("div", { className: "row" }, h("h2", { className: "grow" }, t("booklet")), add));
  const open = (i) => { const d = modal(`${i + 1} / ${l.length}`, h("img", { src: l[i], alt: "" }), l.length > 1 ? [[t("next"), () => { d.close(); open((i + 1) % l.length); }]] : null, true); };
  box.replaceChildren(...l.map((src, i) => h("button", { type: "button", className: "cover icon", onclick: () => open(i), "aria-label": `${t("booklet")} ${i + 1}` }, h("img", { src, alt: "", loading: "lazy" }))));
};
const askCards = () => asks.map((x) => h("section", { className: "card ask" }, h("div", { className: "row" }, h("div", { className: "grow" }, h("h2", {}, t("askTitle", { name: x.name })), h("p", { className: "muted" }, t("askHint"))), h("span", { className: "code" }, x.code)),
  h("div", { className: "row" }, [["mine", "allowMine", "main"], ["add", "allowAdd", ""], ["listen", "allowListen", ""], ["", "deny", "bad"]].map(([role, k, c]) => btn(t(k), go(async () => { await api("POST", `/v1/asks/${x.id}`, role === "mine" ? { mine: true } : { role }); asks = asks.filter((y) => y !== x); draw(true); }), c)))));

function draw(keep) {
  const main = $("main");
  if (!me || !main) return;
  const [name, arg] = route(), at = main.scrollTop;
  if (!keep) { page = {}; picked.clear(); lastPick = null; }
  // A page with an open link or password must not lose it when a poll brings news.
  if (keep && name === "phones" && main.querySelector(".qr, .once")) $("#asks").replaceChildren(...askCards());
  else {
    const body = [(PAGES[name] ?? PAGES.albums)(arg)].flat(9).filter((x) => x != null && x !== false);
    $("#body").replaceChildren(...body);
    $("#asks").replaceChildren(...askCards());
  }
  const count = Object.values(allProblems()).reduce((s, x) => s + x.length, 0);
  const side = { album: "albums", playlist: "playlists" }[name] ?? name;
  $("nav").replaceChildren(h("div", { className: "brand" }, h("img", { src: "/icon.png", alt: "" }), h("span", { className: "cut" }, me.name)),
    ...[["albums", "albums"], ["songs", "songs"], ["playlists", "lists"], canEdit() && ["attention", "check"], ["phones", "phone"]].filter(Boolean).map(([k, ic]) => h("a", { href: to(k), "aria-current": side === k ? "page" : null }, icon(ic), h("span", {}, t(k)), k === "phones" && asks.length > 0 && h("b", {}, asks.length), k === "attention" && count > 0 && h("b", { className: "wide" }, num(count)))),
    h("div", { className: "space small muted" }, scanning ? t("scanning", { done: num(scanning[0]), total: num(scanning[1]) }) : ""));
  if (keep) main.scrollTop = at;
  else { main.scrollTop = 0; document.title = me.name; }
}
function frame() {
  let wait;
  document.body.replaceChildren(h("div", { id: "app" }, h("nav", { "aria-label": t("sections") }),
    h("main", { tabIndex: -1 }, h("div", { className: "head" }, h("input", { type: "search", id: "q", value: query, placeholder: t("search"), "aria-label": t("search"), oninput: (e) => { clearTimeout(wait); wait = setTimeout(() => { query = e.target.value.trim(); if (["phones", "attention"].includes(route()[0]) && query) location.hash = to("songs"); else draw(true); }, 150); } }), canEdit() && btn(t("addMusic"), addMusic, "main", "add")),
      h("div", { className: "page", id: "asks" }), h("div", { className: "page", id: "body" })),
    h("footer", { id: "bar", hidden: true })), h("div", { id: "over" }, t("dropHere")));
  draw();
  drawBar();
  drawLoads();
}
addEventListener("hashchange", () => { if (claimable()) boot(); else draw(); });
addEventListener("keydown", (e) => {
  if (e.target.closest("input,select,textarea,button,a,dialog") || e.ctrlKey || e.metaKey || e.altKey || !current()) return;
  if (e.key === " ") { e.preventDefault(); audio.paused ? audio.play().catch(() => {}) : audio.pause(); }
  else if (e.key === "ArrowRight" || e.key === "ArrowLeft") audio.currentTime += e.key === "ArrowRight" ? 10 : -10;
});

// ── Way in ──
const claimable = () => location.hash.match(/^#([\w-]{20,64})$/)?.[1];
const browser = () => `${/Edg\//.test(navigator.userAgent) ? "Edge" : /Firefox/.test(navigator.userAgent) ? "Firefox" : /Chrome/.test(navigator.userAgent) ? "Chrome" : /Safari/.test(navigator.userAgent) ? "Safari" : "Browser"} · ${navigator.userAgentData?.platform || (/iPhone|iPad|Android|Windows|Mac|Linux/.exec(navigator.userAgent)?.[0] ?? "")}`;
function gate(wrong) {
  const [el, i] = field(t("link"), { required: true, placeholder: "http://…/#…" });
  document.body.replaceChildren(h("main", { className: "gate" }, h("img", { src: "/icon.png", alt: "" }), h("h1", {}, "Ampwit Server"), h("p", {}, wrong ? t("linkOld") : t("gate")),
    h("form", { onsubmit: (e) => { e.preventDefault(); const k = /#?([\w-]{20,64})\s*$/.exec(i.value)?.[1]; if (k) { history.replaceState(null, "", `#${k}`); boot(); } else i.focus(); } }, el, h("button", { className: "btn main" }, t("open"))),
    h("p", { className: "small muted" }, t("gateHint")), h("code", {}, "ampwit-server -link")));
}
async function boot() {
  const k = claimable();
  if (k) history.replaceState(null, "", "#/"); // the key must not stay in the address bar or history
  me = null;
  try {
    me = await api("GET", "/v1/me");
  } catch (e) {
    if (e.status !== 401) return offline();
  }
  // The phone's camera opens links in a browser, but the person most likely wants the app.
  if (!me && k && /Android|iPhone|iPad/.test(navigator.userAgent) && !(await chooseHere(k))) return;
  if (!me && k) {
    try { await api("POST", "/v1/claim", { link: k, name: browser(), kind: "web" }); me = await api("GET", "/v1/me"); } catch (e) { return e.status === 401 ? gate(true) : offline(); }
  }
  if (!me) return gate();
  rev = 0; tracks.clear(); lists.clear(); cache = {}; asks = [];
  frame();
  await go(sync)();
  draw();
  news();
}
const chooseHere = (k) => new Promise((done) => document.body.replaceChildren(h("main", { className: "gate" }, h("img", { src: "/icon.png", alt: "" }), h("h1", {}, "Ampwit Server"),
  h("a", { className: "btn main", href: `ampwit://connect?server=${encodeURIComponent(location.origin)}&token=${k}` }, t("openInApp")), btn(t("openHere"), () => done(true)))));
function offline() { document.body.replaceChildren(h("main", { className: "gate" }, h("img", { src: "/icon.png", alt: "" }), h("p", {}, t("offline")), btn(t("retry"), boot, "main"))); }
await speak(kept("lang"));
await boot();
setInterval(news, 4000);
document.addEventListener("visibilitychange", news);
