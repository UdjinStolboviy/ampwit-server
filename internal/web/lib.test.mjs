import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { readdirSync, readFileSync } from "node:fs";
import { test } from "node:test";
import { sha256 } from "./hash.js";
import { albums, clock, common, find, folders, gather, move, problems } from "./lib.js";

const track = (x) => ({ id: Math.random().toString(36), root: "music", path: "a/b/c.flac", title: "T", artist: "A", album_artist: "", album: "B", composer: "", genre: "", year: 0, track_no: 0, disc_no: 0, duration_ms: 1000, cover: "", error: false, created: 1, ...x });
const file = (path, size = 1) => ({ path, file: { size } });

test("sha256 agrees with node whatever the pieces are", () => {
  for (const n of [0, 1, 55, 56, 63, 64, 65, 119, 120, 1000, 70001]) {
    const b = Buffer.alloc(n, 0).map((_, i) => (i * 31 + n) & 255), s = sha256();
    for (let i = 0, k = 1; i < n; i += k, k = (k * 7) % 97) s.add(b.subarray(i, i + k));
    assert.equal(s.hex(), createHash("sha256").update(b).digest("hex"), String(n));
  }
});
test("albums: same names of different artists stay apart, a compilation in one folder stays together", () => {
  const l = albums([track({ album: "Hits", album_artist: "X" }), track({ album: "Hits", album_artist: "Y" }), track({ album: "Mix", artist: "P", track_no: 2, path: "m/1" }), track({ album: "mix", artist: "Q", track_no: 1, path: "m/2", year: 1990 }), track({ album: "" })]);
  assert.equal(l.length, 3);
  assert.equal(l[2].artist, null);
  assert.equal(l[2].tracks[0].artist, "Q");
  assert.equal(l[2].year, 1990);
  assert.equal(albums([track({ artist: "A" }), track({ artist: "A feat. B" })])[0].artist, "A");
});
test("an uploaded compilation gets one album artist", () => {
  assert.deepEqual(gather([track({ artist: "A" }), track({ artist: "A" })]), []);
  assert.equal(gather([track({ artist: "A" }), track({ artist: "A feat. B" })])[0].album_artist, "A");
  assert.equal(gather([track({ artist: "A" }), track({ artist: "B" })])[0].album_artist, "Various Artists");
  assert.deepEqual(gather([track({ artist: "A", album_artist: "Z" }), track({ artist: "B", album_artist: "Z" })]), []);
});
test("search ignores accents and word order", () => {
  assert.equal(find([track({ title: "Déjà vu", artist: "Beyoncé" }), track({})], "beyonce deja").length, 1);
});
test("folders: pictures go with the music, the front cover first", () => {
  const { groups, skipped } = folders([file("X/A/2.flac", 5), file("X/A/10.flac", 5), file("X/A/back.jpg"), file("X/A/cover.jpg"), file("X/A/Scans/1.png"), file("X/A/log.txt"), file("X/.hidden/1.mp3"), file("photo.jpg"), file("X/B/a.mp3")]);
  assert.deepEqual(groups.map((g) => [g.name, g.audio.length, g.images.length, g.size]), [["A", 2, 3, 10], ["B", 1, 0, 1]]);
  assert.equal(groups[0].audio[0].path, "X/A/2.flac");
  assert.equal(groups[0].images[0].path, "X/A/cover.jpg");
  assert.equal(skipped, 3);
});
test("problems", () => {
  const p = problems([track({ duration_ms: 1000 }), track({ duration_ms: 2500 }), track({ duration_ms: 90000 }), track({ error: true }), track({ artist: "", album: "" })]);
  assert.equal(p.twins.length, 2);
  assert.deepEqual([p.broken.length, p.noArtist.length, p.noAlbum.length], [1, 1, 1]);
});
test("small things", () => {
  assert.equal(clock(3725000), "1:02:05");
  assert.equal(clock(65000), "1:05");
  assert.deepEqual(move([1, 2, 3], 0, 2), [2, 3, 1]);
  assert.equal(common([track({ year: 1 }), track({ year: 2 })], "year"), null);
});
test("every language has the same words and placeholders, and the page uses no unknown word", () => {
  const read = (f) => JSON.parse(readFileSync(new URL(f, import.meta.url)));
  const en = read("i18n/en.json"), marks = (s) => (s.match(/\{\w+\}/g) ?? []).sort().join();
  for (const f of readdirSync(new URL("i18n/", import.meta.url))) {
    const l = read(`i18n/${f}`);
    assert.deepEqual(Object.keys(l).sort(), Object.keys(en).sort(), f);
    for (const k in en) { assert.ok(l[k].trim(), `${f} ${k}`); assert.equal(marks(l[k]), marks(en[k]), `${f} ${k}`); }
  }
  for (const [, k] of readFileSync(new URL("app.js", import.meta.url), "utf8").matchAll(/\bt\("(\w+)"/g)) assert.ok(en[k], k);
});
