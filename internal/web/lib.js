// Pure rules of the page, tested by lib.test.mjs. Albums are grouped exactly as in the Ampwit app.
export const fold = (s) => s.normalize("NFKD").replace(/\p{M}/gu, "").toLowerCase().replace(/\s+/g, " ").trim();
export const folderOf = (t) => `${t.root}/${t.path.slice(0, Math.max(0, t.path.lastIndexOf("/")))}`;
const text = new Intl.Collator(undefined, { numeric: true, sensitivity: "base" });
export const byText = (a, b) => text.compare(a, b);
export const people = (s) => [...new Set(s.split(/\s*(?:;|\0|\s\/\s|\s(?:feat\.?|ft\.?|featuring)\s)\s*/i).map((x) => x.replace(/^\(|\)$/g, "").trim()).filter(Boolean))];
const byPlace = (a, b) => (a.disc_no || 1) - (b.disc_no || 1) || a.track_no - b.track_no || text.compare(a.title, b.title);

export function albums(tracks) {
  const all = new Map();
  for (const t of tracks) {
    if (!t.album) continue;
    const key = `${fold(t.album)}|${t.album_artist ? fold(t.album_artist) : `dir:${folderOf(t)}`}`;
    const a = all.get(key);
    if (a) a.tracks.push(t);
    else all.set(key, { key, title: t.album, tracks: [t] });
  }
  for (const a of all.values()) {
    a.tracks.sort(byPlace);
    const names = new Set(a.tracks.map((t) => fold(people(t.album_artist || t.artist)[0] ?? "")).filter(Boolean));
    a.artist = a.tracks[0].album_artist || (names.size > 1 ? null : (people(a.tracks[0].artist)[0] ?? "")); // null: various artists
    a.cover = a.tracks.find((t) => t.cover)?.cover ?? "";
    a.year = Math.min(...a.tracks.map((t) => t.year || 9999)) % 9999;
    a.created = Math.max(...a.tracks.map((t) => t.created));
  }
  return [...all.values()];
}

export const find = (tracks, q) => {
  const words = fold(q).split(" ").filter(Boolean);
  if (!words.length) return tracks;
  return tracks.filter((t) => {
    const s = fold(`${t.title} ${t.artist} ${t.album_artist} ${t.album} ${t.composer} ${t.genre} ${t.year || ""}`);
    return words.every((w) => s.includes(w));
  });
};

/** What a person may want to put right. */
export function problems(tracks) {
  const twins = new Map();
  for (const t of tracks) {
    if (t.error || !t.artist) continue;
    const k = `${fold(t.artist)}|${fold(t.title)}|${fold(t.album)}`;
    twins.set(k, [...(twins.get(k) ?? []), t]);
  }
  const same = [];
  for (const l of twins.values()) {
    l.sort((a, b) => a.duration_ms - b.duration_ms);
    const near = l.filter((t, i) => (i > 0 && t.duration_ms - l[i - 1].duration_ms < 2000) || (i + 1 < l.length && l[i + 1].duration_ms - t.duration_ms < 2000));
    same.push(...near);
  }
  return {
    broken: tracks.filter((t) => t.error),
    noArtist: tracks.filter((t) => !t.error && !t.artist),
    noAlbum: tracks.filter((t) => !t.error && !t.album),
    noCover: tracks.filter((t) => !t.error && !t.cover),
    twins: same,
  };
}

const AUDIO = new Set("flac wav wave w64 rf64 bwf aif aiff aifc au snd caf mp3 mp2 mp1 mpga aac m4a m4b mp4 alac ogg oga opus mka webm wv ape tta mpc mp+ mpp dsf dff ac3 eac3 ec3 mod xm it s3m mptm stm mtm med okt 669 far ult nsf nsfe gbs spc vgm vgz ay sap hes kss gym mid midi kar rmi iso".split(" ")); // as in scan.go
const IMAGE = new Set(["jpg", "jpeg", "png", "webp"]);
const ext = (p) => p.slice(p.lastIndexOf(".") + 1).toLowerCase();
export const isImage = (p) => IMAGE.has(ext(p));

/** files: [{path, file}] → one group per folder that has music. Pictures of "Scans" inside belong to the folder above. */
export function folders(files) {
  const all = new Map();
  const at = (dir) => all.get(dir) ?? all.set(dir, { dir, audio: [], images: [], size: 0 }).get(dir);
  const dirOf = (p) => p.slice(0, Math.max(0, p.lastIndexOf("/")));
  const clean = files.filter((f) => !f.path.split("/").some((x) => x.startsWith(".")));
  for (const f of clean) if (AUDIO.has(ext(f.path))) (at(dirOf(f.path)).audio.push(f), (at(dirOf(f.path)).size += f.file.size));
  let skipped = files.length;
  for (const f of clean) {
    if (!isImage(f.path)) continue;
    const g = all.get(dirOf(f.path)) ?? all.get(dirOf(dirOf(f.path)));
    if (g && dirOf(f.path) !== "") g.images.push(f);
  }
  for (const g of all.values()) {
    g.audio.sort((a, b) => text.compare(a.path, b.path));
    g.images.sort((a, b) => rank(a.path) - rank(b.path) || text.compare(a.path, b.path));
    g.name = g.dir.slice(g.dir.lastIndexOf("/") + 1);
    skipped -= g.audio.length + g.images.length;
  }
  return { groups: [...all.values()].sort((a, b) => text.compare(a.dir, b.dir)), skipped };
}
const rank = (p) => {
  const i = ["cover", "folder", "front", "album"].indexOf(p.slice(p.lastIndexOf("/") + 1, p.lastIndexOf(".")).toLowerCase());
  return i < 0 ? 9 : i;
};

/** The common value of a field, or null when the tracks differ. */
export const common = (tracks, k) => (tracks.every((t) => t[k] === tracks[0][k]) ? tracks[0][k] : null);

export const clock = (ms) => {
  const s = Math.round(ms / 1000), h = Math.floor(s / 3600), m = Math.floor(s / 60) % 60;
  return (h ? `${h}:${String(m).padStart(2, "0")}` : m) + `:${String(s % 60).padStart(2, "0")}`;
};
export const move = (list, from, to) => {
  const l = [...list];
  l.splice(to, 0, ...l.splice(from, 1));
  return l;
};

/** An album uploaded together, whose tracks name different artists and no album artist, would fall apart: say who it is by. */
export function gather(tracks) {
  const by = new Map();
  for (const t of tracks) if (t.album && !t.album_artist) by.set(fold(t.album), [...(by.get(fold(t.album)) ?? []), t]);
  const out = [];
  for (const l of by.values()) {
    if (new Set(l.map((t) => t.artist)).size < 2) continue;
    const main = new Map(l.map((t) => people(t.artist)[0]).filter(Boolean).map((x) => [fold(x), x]));
    out.push({ ids: l.map((t) => t.id), album_artist: main.size === 1 ? [...main.values()][0] : "Various Artists" });
  }
  return out;
}
