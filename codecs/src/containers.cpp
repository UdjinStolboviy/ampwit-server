/** Контейнери: WAV, AIFF, AU, CAF, MP4, FLAC, MP3, ADTS, AC-3. Ogg і Matroska — у `streams.cpp`. */
#include "source.h"
#include <algorithm>
#include <cmath>
#include <functional>

// ── Суцільні дані: PCM і ADPCM ──────────────────────────────────────────────

struct Flat : Demux {
  File &f;
  int64_t start = 0, end = 0, at = 0;
  int per = 1; // кадрів у блоці
  explicit Flat(File &file) : f(file) {}
  bool finish() {
    if (channels < 1 || channels > 64 || rate < 1 || block < 1 || block > 1 << 20 || per < 1) return false;
    end = std::min(end, f.size());
    at = start;
    bytes = std::max<int64_t>(0, end - start);
    const int64_t whole = bytes / block * per;
    frames = frames >= 0 ? std::min(frames, whole) : whole;
    return true;
  }
  bool next(Packet &p) override {
    // Блоки IMA й Microsoft декодер бере по одному.
    const int64_t blocks = std::min<int64_t>((end - at) / block, codec == "ima" || codec == "ms" ? 1 : std::max(1, 4096 / per));
    if (blocks <= 0) return false;
    p.data = f.part(at, blocks * block);
    p.pts = (at - start) / block * per;
    p.frames = (int)blocks * per;
    at += blocks * block;
    return !p.data.empty();
  }
  int64_t seek(int64_t frame) override {
    const int64_t b = std::min(frame / per, (end - start) / block);
    at = start + b * block;
    return b * per;
  }
};

static std::unique_ptr<Demux> mpegRange(File &f, int64_t start, int64_t end);

std::unique_ptr<Demux> wavDemux(File &f) {
  auto d = std::make_unique<Flat>(f);
  uint8_t h[64];
  if (!f.readAt(0, h, 12)) return nullptr;
  const bool w64 = is(h, "riff");
  int64_t at = w64 ? 40 : 12, big = -1;
  int tag = 0, valid = 0;
  int64_t fact = -1;
  bool have = false;
  while (f.readAt(at, h, w64 ? 24 : 8)) {
    int64_t size = w64 ? (int64_t)le64(h + 16) - 24 : le32(h + 4);
    const int64_t body = at + (w64 ? 24 : 8);
    if (size < 0) break;
    uint8_t b[40] = {};
    if (is(h, "ds64") && f.readAt(body, b, 24)) big = (int64_t)le64(b + 8);
    if (is(h, "fmt ") && size >= 14 && f.readSome(body, b, (int)std::min<int64_t>(40, size)) >= 14) {
      tag = le16(b);
      d->channels = le16(b + 2);
      d->rate = (int)le32(b + 4);
      d->block = le16(b + 12);
      d->bits = size >= 16 ? le16(b + 14) : 8;
      if (size >= 20) valid = le16(b + 18);
      if (tag == 0xFFFE && size >= 40) tag = le16(b + 24);
      else if (tag == 0x11 || tag == 2) d->per = valid;
      have = true;
    }
    if (is(h, "fact") && size >= 4 && f.readAt(body, b, 4)) fact = le32(b);
    if (is(h, "data")) {
      if (big > 0 && (size == 0xFFFFFFFFll || size == 0)) size = big;
      d->start = body;
      // Запис обірвався й розмір не дописано: граємо до кінця файлу.
      d->end = size == 0 || size >= 0xFFFFFFF0ll ? f.size() : body + size;
      if (have) break;
    }
    at = body + (w64 ? (size + 7) & ~7ll : size + (size & 1));
  }
  if (!have || !d->start) return nullptr;
  if (tag == 0x55 || tag == 0x50) return mpegRange(f, d->start, std::min(d->end, f.size()));
  if (tag == 1 || tag == 3) {
    d->codec = "pcm";
    d->real = tag == 3;
    if (d->channels && (d->block < d->channels || d->block % d->channels)) d->block = d->channels * ((d->bits + 7) / 8);
    d->plain = d->channels && d->block / d->channels == 1;
  } else if (tag == 6 || tag == 7) d->codec = tag == 6 ? "alaw" : "mulaw", d->block = d->channels, d->per = 1;
  else if (tag == 0x11) d->codec = "ima", d->per = d->channels ? (d->block / d->channels - 4) * 2 + 1 : 0;
  else if (tag == 2) d->codec = "ms", d->per = d->channels ? (d->block / d->channels - 7) * 2 + 2 : 0;
  else return nullptr;
  // У стиснених блоках хвіст доповнено: справжню довжину каже «fact».
  if (d->per > 1 && fact > 0) d->frames = fact;
  return d->finish() ? std::move(d) : nullptr;
}

static double real80(const uint8_t *p) {
  const int e = (be16(p) & 0x7FFF) - 16383 - 63;
  return ldexp((double)be64(p + 2), e);
}
/** Спільні назви стиснення AIFF-C, CAF і QuickTime. */
static bool pcmTag(Flat &d, const uint8_t *id, int bits) {
  d.codec = "pcm";
  d.big = true;
  d.bits = bits;
  int size = (bits + 7) / 8;
  if (is(id, "sowt")) d.big = false;
  else if (is(id, "raw ")) d.plain = true;
  else if (is(id, "in24")) d.bits = 24, size = 3;
  else if (is(id, "in32")) d.bits = 32, size = 4;
  else if (is(id, "fl32") || is(id, "FL32")) d.real = true, d.bits = 32, size = 4;
  else if (is(id, "fl64") || is(id, "FL64")) d.real = true, d.bits = 64, size = 8;
  else if (is(id, "alaw") || is(id, "ALAW")) d.codec = "alaw", size = 1;
  else if (is(id, "ulaw") || is(id, "ULAW")) d.codec = "mulaw", size = 1;
  else if (is(id, "ima4")) {
    d.codec = "imaqt";
    d.block = 34 * d.channels;
    d.per = 64;
    return true;
  } else if (!is(id, "NONE") && !is(id, "twos")) return false;
  d.block = size * d.channels;
  return size > 0;
}
std::unique_ptr<Demux> aiffDemux(File &f) {
  auto d = std::make_unique<Flat>(f);
  uint8_t h[12], id[4] = {'N', 'O', 'N', 'E'};
  if (!f.readAt(0, h, 12) || !(is(h + 8, "AIFF") || is(h + 8, "AIFC"))) return nullptr;
  const bool c = is(h + 8, "AIFC");
  int bits = 0;
  int64_t count = 0;
  for (int64_t at = 12; f.readAt(at, h, 8);) {
    const int64_t size = be32(h + 4), body = at + 8;
    uint8_t b[26] = {};
    if (is(h, "COMM") && size >= 18 && f.readSome(body, b, (int)std::min<int64_t>(26, size)) >= 18) {
      d->channels = be16(b);
      count = be32(b + 2);
      bits = be16(b + 6);
      d->rate = (int)lround(std::min(1e9, real80(b + 8)));
      if (c && size >= 22) memcpy(id, b + 18, 4);
    }
    if (is(h, "SSND") && f.readAt(body, b, 8)) {
      d->start = body + 8 + be32(b);
      d->end = body + size;
    }
    at = body + size + (size & 1);
  }
  if (!d->start || !pcmTag(*d, id, bits)) return nullptr;
  d->frames = count * d->per;
  return d->finish() ? std::move(d) : nullptr;
}
std::unique_ptr<Demux> auDemux(File &f) {
  auto d = std::make_unique<Flat>(f);
  uint8_t h[24];
  if (!f.readAt(0, h, 24)) return nullptr;
  d->start = be32(h + 4);
  d->end = be32(h + 8) == 0xFFFFFFFF ? f.size() : d->start + be32(h + 8);
  d->rate = (int)be32(h + 16);
  d->channels = (int)be32(h + 20);
  if (d->channels > 64) return nullptr;
  bool ok = false;
  switch (be32(h + 12)) {
  case 1: ok = pcmTag(*d, (const uint8_t *)"ulaw", 8); break;
  case 2: ok = pcmTag(*d, (const uint8_t *)"twos", 8); break;
  case 3: ok = pcmTag(*d, (const uint8_t *)"twos", 16); break;
  case 4: ok = pcmTag(*d, (const uint8_t *)"twos", 24); break;
  case 5: ok = pcmTag(*d, (const uint8_t *)"twos", 32); break;
  case 6: ok = pcmTag(*d, (const uint8_t *)"fl32", 32); break;
  case 7: ok = pcmTag(*d, (const uint8_t *)"fl64", 64); break;
  case 27: ok = pcmTag(*d, (const uint8_t *)"alaw", 8); break;
  }
  return ok && d->finish() ? std::move(d) : nullptr;
}

// ── Таблиця пакетів: MP4 і CAF ──────────────────────────────────────────────

struct Table : Demux {
  File &f;
  struct Item {
    int64_t at, pts;
    uint32_t size;
  };
  std::vector<Item> items;
  int64_t total = 0;
  size_t i = 0;
  explicit Table(File &file) : f(file) {}
  bool next(Packet &p) override {
    if (i >= items.size()) return false;
    const Item &x = items[i++];
    p.data = f.part(x.at, x.size, 16 << 20);
    p.pts = x.pts;
    p.frames = (int)std::min<int64_t>(1 << 20, (i < items.size() ? items[i].pts : total) - x.pts);
    // Обірваний файл: за його межами нічого немає.
    return !p.data.empty() || x.size == 0 || x.at + x.size <= f.size();
  }
  int64_t seek(int64_t frame) override {
    auto it = std::upper_bound(items.begin(), items.end(), frame, [](int64_t v, const Item &x) { return v < x.pts; });
    i = it == items.begin() ? 0 : (size_t)(it - items.begin()) - 1;
    return items.empty() ? 0 : items[i].pts;
  }
  void size() {
    for (auto &x : items) bytes += x.size;
  }
};

/** AudioSpecificConfig → частота й канали. */
static bool audioConfig(const Bytes &c, int *rate, int *channels) {
  static const int R[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
  if (c.size() < 2) return false;
  Bits b(c.data(), c.size());
  int type = b.get(5);
  if (type == 31) type = 32 + b.get(6);
  const int i = b.get(4);
  *rate = i == 15 ? (int)b.get(24) : i < 13 ? R[i] : 0;
  const int ch = b.get(4);
  *channels = ch == 7 ? 8 : ch;
  return *rate > 0;
}
/** Дескриптор ES: тип кодека й AudioSpecificConfig. */
static int esds(const uint8_t *p, size_t n, Bytes *config) {
  int object = 0;
  size_t at = 0;
  while (at + 2 <= n) {
    const int tag = p[at++];
    size_t len = 0;
    for (int k = 0; k < 4 && at < n; k++) {
      len = len << 7 | (p[at] & 0x7F);
      if (!(p[at++] & 0x80)) break;
    }
    if (tag == 3) {
      if (at + 3 > n) break;
      const int flags = p[at + 2];
      at += 3 + (flags & 0x80 ? 2 : 0) + (flags & 0x20 ? 2 : 0);
      if ((flags & 0x40) && at < n) at += 1 + p[at];
    } else if (tag == 4) {
      if (at >= n) break;
      object = p[at];
      at += 13;
    } else if (tag == 5) {
      if (at + len > n) len = n - at;
      config->assign(p + at, p + at + len);
      break;
    } else at += len;
  }
  return object;
}

std::unique_ptr<Demux> cafDemux(File &f) {
  uint8_t h[32], desc[32] = {};
  int64_t data = 0, end = 0;
  Bytes kuki, pakt;
  for (int64_t at = 8; f.readAt(at, h, 12);) {
    int64_t size = (int64_t)be64(h + 4);
    if (size < 0) size = f.size() - at - 12;
    if (is(h, "desc")) f.readAt(at + 12, desc, 32);
    if (is(h, "kuki")) kuki = f.part(at + 12, size, 1 << 20);
    if (is(h, "pakt")) pakt = f.part(at + 12, size, 64 << 20);
    if (is(h, "data")) data = at + 16, end = std::min(f.size(), at + 12 + size);
    if (size > f.size() - at) break;
    at += 12 + size;
  }
  double rate;
  const uint64_t raw = be64(desc);
  memcpy(&rate, &raw, 8);
  if (!data || !(rate >= 1 && rate < 1e8)) return nullptr;
  const int perPacket = (int)be32(desc + 16), framesPer = (int)be32(desc + 20), ch = (int)be32(desc + 24), bits = (int)be32(desc + 28);
  const uint32_t flags = be32(desc + 12);
  if (ch < 1 || ch > 64) return nullptr;
  if (is(desc + 8, "lpcm") || is(desc + 8, "ima4") || is(desc + 8, "ulaw") || is(desc + 8, "alaw")) {
    auto d = std::make_unique<Flat>(f);
    d->rate = (int)lround(rate);
    d->channels = ch;
    d->start = data;
    d->end = end;
    if (is(desc + 8, "lpcm")) {
      d->codec = "pcm";
      d->real = flags & 1;
      d->big = !(flags & 2);
      d->bits = bits;
      d->block = perPacket;
    } else if (!pcmTag(*d, desc + 8, bits)) return nullptr;
    return d->finish() ? std::move(d) : nullptr;
  }
  auto d = std::make_unique<Table>(f);
  d->rate = (int)lround(rate);
  d->channels = ch;
  d->config = kuki;
  if (is(desc + 8, "alac")) d->codec = "alac";
  else if (is(desc + 8, "flac")) d->codec = "flac";
  else if (is(desc + 8, "opus")) d->codec = "opus";
  else if (is(desc + 8, "aac ") || is(desc + 8, "aach") || is(desc + 8, "aacp")) {
    d->codec = "aac";
    Bytes c;
    esds(kuki.data(), kuki.size(), &c);
    if (!c.empty()) d->config = c;
  } else return nullptr;
  if (pakt.size() < 24) return nullptr;
  size_t p = 24;
  auto number = [&] {
    uint64_t v = 0;
    while (p < pakt.size()) {
      v = v << 7 | (pakt[p] & 0x7F);
      if (!(pakt[p++] & 0x80)) break;
    }
    return v;
  };
  const int64_t count = (int64_t)be64(&pakt[0]);
  int64_t at = data, t = 0;
  for (int64_t k = 0; k < count && p < pakt.size() && at < end; k++) {
    const uint32_t size = perPacket ? perPacket : (uint32_t)number();
    const int64_t n = framesPer ? framesPer : (int64_t)number();
    d->items.push_back({at, t, size});
    at += size;
    t += n;
  }
  d->total = t;
  d->skip = (int32_t)be32(&pakt[16]);
  d->frames = std::min<int64_t>((int64_t)be64(&pakt[8]), t - d->skip);
  d->size();
  return d->items.empty() || d->skip < 0 || d->frames < 0 ? nullptr : std::move(d);
}

// ── MP4, M4A, M4B, QuickTime ────────────────────────────────────────────────

using Box = std::function<void(const char *type, const uint8_t *p, size_t n)>;
static void boxes(const uint8_t *p, size_t n, const Box &f) {
  while (n >= 8) {
    uint64_t size = be32(p);
    size_t head = 8;
    if (size == 1 && n >= 16) size = be64(p + 8), head = 16;
    if (size == 0) size = n;
    if (size < head || size > n) return;
    char type[5] = {(char)p[4], (char)p[5], (char)p[6], (char)p[7], 0};
    f(type, p + head, size - head);
    p += size;
    n -= size;
  }
}
struct Mp4Track {
  uint32_t id = 0, chapters = 0, scale = 0;
  bool sound = false, text = false, drm = false;
  Bytes entry;
  std::vector<uint8_t> stts, stsc, stsz, stco;
  bool wide = false, small = false;
  int64_t editStart = 0, editLength = -1;
  uint32_t dDuration = 0, dSize = 0;
  std::vector<Table::Item> items;
  int64_t total = 0;
  void build(int64_t fileSize) {
    if (!items.empty() || stsz.size() < 12 || stsc.size() < 8 || stco.size() < 8 || stts.size() < 8) return;
    uint32_t count = be32(&stsz[8]);
    const uint32_t fixed = small ? 0 : be32(&stsz[4]);
    const int width = small ? stsz[7] : 32;
    if (!fixed && width) count = (uint32_t)std::min<uint64_t>(count, (stsz.size() - 12) * 8 / width);
    if (fixed) count = (uint32_t)std::min<int64_t>(count, fileSize / fixed + 1);
    const uint32_t chunks = (uint32_t)std::min<size_t>(be32(&stco[4]), (stco.size() - 8) / (wide ? 8 : 4));
    const uint32_t runs = (uint32_t)std::min<size_t>(be32(&stsc[4]), (stsc.size() - 8) / 12);
    const uint32_t times = (uint32_t)std::min<size_t>(be32(&stts[4]), (stts.size() - 8) / 8);
    items.reserve(count);
    uint32_t run = 0, time = 0, left = times ? be32(&stts[8]) : 0;
    int64_t t = 0;
    for (uint32_t c = 0; c < chunks && items.size() < count; c++) {
      while (run + 1 < runs && be32(&stsc[8 + (run + 1) * 12]) <= c + 1) run++;
      const uint32_t per = runs ? be32(&stsc[8 + run * 12 + 4]) : 1;
      int64_t at = wide ? (int64_t)be64(&stco[8 + c * 8]) : be32(&stco[8 + c * 4]);
      for (uint32_t k = 0; k < per && items.size() < count; k++) {
        const size_t i = items.size();
        const uint32_t size = fixed ? fixed : width == 32 ? be32(&stsz[12 + i * 4]) : width == 16 ? be16(&stsz[12 + i * 2]) : width == 8 ? stsz[12 + i] : stsz[12 + i / 2] >> (i & 1 ? 0 : 4) & 15;
        items.push_back({at, t, size});
        at += size;
        while (!left && time + 1 < times) left = be32(&stts[8 + ++time * 8]);
        if (left) left--;
        if (times) t += be32(&stts[12 + time * 8]);
      }
    }
    total = t;
  }
};
struct Mp4 {
  File &f;
  uint32_t scale = 0;
  std::vector<Mp4Track> tracks;
  std::vector<NamedTrack> nero;
  std::string smpb;
  explicit Mp4(File &file) : f(file) {
    uint8_t h[16];
    for (int64_t at = 0; f.readAt(at, h, 8);) {
      int64_t size = be32(h), head = 8;
      if (size == 1 && f.readAt(at, h, 16)) size = (int64_t)be64(h + 8), head = 16;
      if (size == 0) size = f.size() - at;
      if (size < head) break;
      if (is(h + 4, "moov")) {
        const Bytes b = f.part(at + head, std::min(size, f.size() - at) - head);
        boxes(b.data(), b.size(), [&](const char *t, const uint8_t *p, size_t n) { moov(t, p, n); });
      }
      if (is(h + 4, "moof")) {
        // Записане до фрагментів — перше; довжина монтажного листа їх не враховує.
        for (auto &t : tracks) t.build(f.size()), t.editLength = -1;
        const Bytes b = f.part(at + head, size - head, 16 << 20);
        boxes(b.data(), b.size(), [&](const char *t, const uint8_t *p, size_t n) { if (!strcmp(t, "traf")) fragment(p, n, at); });
      }
      if (size > f.size() - at) break;
      at += size;
    }
    for (auto &t : tracks) t.build(f.size());
  }
  void moov(const char *t, const uint8_t *p, size_t n) {
    if (!strcmp(t, "mvhd") && n >= 24) scale = be32(p + (p[0] == 1 ? 20 : 12));
    if (!strcmp(t, "trak")) {
      tracks.emplace_back();
      walk(p, n);
    }
    if (!strcmp(t, "mvex"))
      boxes(p, n, [&](const char *t, const uint8_t *p, size_t n) {
        if (strcmp(t, "trex") || n < 24) return;
        for (auto &x : tracks)
          if (x.id == be32(p + 4)) x.dDuration = be32(p + 12), x.dSize = be32(p + 16);
      });
    if (!strcmp(t, "udta"))
      boxes(p, n, [&](const char *t, const uint8_t *p, size_t n) {
        if (!strcmp(t, "chpl") && n >= 5) {
          size_t at = p[0] ? 8 : 4;
          for (int left = at < n ? p[at++] : 0; left && at + 9 <= n; left--) {
            const double start = (double)be64(p + at) / 1e7;
            const size_t len = std::min<size_t>(p[at + 8], n - at - 9);
            nero.push_back({std::string((const char *)p + at + 9, len), "", start, 0});
            at += 9 + len;
          }
        }
        if (!strcmp(t, "meta") && n > 4)
          boxes(p + 4, n - 4, [&](const char *t, const uint8_t *p, size_t n) {
            if (!strcmp(t, "ilst"))
              boxes(p, n, [&](const char *t, const uint8_t *p, size_t n) {
                if (strcmp(t, "----")) return;
                std::string name, value;
                boxes(p, n, [&](const char *t, const uint8_t *p, size_t n) {
                  if (!strcmp(t, "name") && n > 4) name.assign((const char *)p + 4, n - 4);
                  if (!strcmp(t, "data") && n > 8) value.assign((const char *)p + 8, n - 8);
                });
                if (name == "iTunSMPB") smpb = value;
              });
          });
      });
  }
  void walk(const uint8_t *p, size_t n) {
    Mp4Track &x = tracks.back();
    boxes(p, n, [&](const char *t, const uint8_t *p, size_t n) {
      auto eq = [&](const char *k) { return !strcmp(t, k); };
      if (eq("mdia") || eq("minf") || eq("stbl") || eq("edts")) walk(p, n);
      else if (eq("tkhd") && n >= 24) x.id = be32(p + (p[0] == 1 ? 20 : 12));
      else if (eq("mdhd") && n >= 24) x.scale = be32(p + (p[0] == 1 ? 20 : 12));
      else if (eq("hdlr") && n >= 12) x.sound |= is(p + 8, "soun"), x.text |= is(p + 8, "text") || is(p + 8, "sbtl");
      else if (eq("tref")) boxes(p, n, [&](const char *t, const uint8_t *p, size_t n) { if (!strcmp(t, "chap") && n >= 4) x.chapters = be32(p); });
      else if (eq("stts")) x.stts.assign(p, p + n);
      else if (eq("stsc")) x.stsc.assign(p, p + n);
      else if (eq("stsz") || eq("stz2")) x.stsz.assign(p, p + n), x.small = eq("stz2");
      else if (eq("stco") || eq("co64")) x.stco.assign(p, p + n), x.wide = eq("co64");
      else if (eq("stsd") && n >= 16) x.entry.assign(p + 8, p + n);
      else if (eq("elst") && n >= 8) {
        const bool v1 = p[0] == 1;
        const size_t step = v1 ? 20 : 12;
        for (size_t at = 8, k = be32(p + 4); k && at + step <= n; k--, at += step) {
          const int64_t len = v1 ? (int64_t)be64(p + at) : be32(p + at), start = v1 ? (int64_t)be64(p + at + 8) : (int32_t)be32(p + at + 4);
          if (start < 0) continue;
          x.editStart = start;
          x.editLength = len;
          break;
        }
      }
    });
  }
  void fragment(const uint8_t *p, size_t n, int64_t moof) {
    Mp4Track *x = nullptr;
    int64_t base = moof, at = moof;
    uint32_t dDuration = 0, dSize = 0;
    boxes(p, n, [&](const char *t, const uint8_t *p, size_t n) {
      if (!strcmp(t, "tfhd") && n >= 8) {
        const uint32_t flags = be24(p + 1), id = be32(p + 4);
        for (auto &k : tracks)
          if (k.id == id) x = &k;
        if (!x) return;
        dDuration = x->dDuration;
        dSize = x->dSize;
        size_t o = 8;
        auto take = [&](uint32_t flag, size_t size) { const size_t was = o; if (!(flags & flag) || o + size > n) return (const uint8_t *)nullptr; o += size; return p + was; };
        if (auto q = take(1, 8)) base = (int64_t)be64(q);
        take(2, 4);
        if (auto q = take(8, 4)) dDuration = be32(q);
        if (auto q = take(16, 4)) dSize = be32(q);
        at = base;
      }
      if (!strcmp(t, "trun") && x && n >= 8) {
        const uint32_t flags = be24(p + 1);
        size_t o = 8;
        if (flags & 1 && o + 4 <= n) at = base + (int32_t)be32(p + o), o += 4;
        if (flags & 4) o += 4;
        const size_t step = (flags & 0x100 ? 4 : 0) + (flags & 0x200 ? 4 : 0) + (flags & 0x400 ? 4 : 0) + (flags & 0x800 ? 4 : 0);
        for (uint32_t k = be32(p + 4); k && x->items.size() < 1 << 24; k--, o += step) {
          if (step && o + step > n) break;
          size_t q = o;
          uint32_t duration = dDuration, size = dSize;
          if (flags & 0x100) duration = be32(p + q), q += 4;
          if (flags & 0x200) size = be32(p + q);
          x->items.push_back({at, x->total, size});
          at += size;
          x->total += duration;
        }
      }
    });
  }
};

std::unique_ptr<Demux> mp4Demux(File &f, bool *drm) {
  Mp4 m(f);
  Mp4Track *x = nullptr;
  for (auto &t : m.tracks)
    if (t.sound && !t.items.empty() && t.entry.size() >= 36 && t.scale) {
      x = &t;
      break;
    }
  if (!x) return nullptr;
  const uint8_t *e = x->entry.data();
  const size_t n = std::min<size_t>(be32(e), x->entry.size());
  if (n < 36) return nullptr;
  if (is(e + 4, "drms") || is(e + 4, "enca")) return *drm = true, nullptr;
  auto d = std::make_unique<Table>(f);
  d->channels = be16(e + 24);
  d->bits = be16(e + 26);
  int rate = (int)be16(e + 32);
  size_t kids = 36;
  const int version = be16(e + 16);
  if (version == 1) kids += 16;
  if (version == 2 && n >= 72) {
    const uint64_t raw = be64(e + 40);
    double r;
    memcpy(&r, &raw, 8);
    if (r >= 1 && r < 1e7) rate = (int)lround(r);
    d->channels = (int)be32(e + 48);
    kids = 72;
  }
  Bytes es;
  int object = 0;
  std::function<void(const char *, const uint8_t *, size_t)> child = [&](const char *t, const uint8_t *p, size_t n) {
    if (!strcmp(t, "wave")) boxes(p, n, child);
    if (!strcmp(t, "esds") && n > 4) object = esds(p + 4, n - 4, &es);
    if (!strcmp(t, "alac") && n > 4) d->config.assign(p + 4, p + n);
    if (!strcmp(t, "dfLa") && n >= 42) d->config.assign(p + 8, p + n);
    if (!strcmp(t, "dOps") && n >= 11) {
      // Такі самі поля, що в OpusHead, але від старшого байта.
      d->config = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, p[1], p[3], p[2], p[7], p[6], p[5], p[4], p[9], p[8]};
      d->config.insert(d->config.end(), p + 10, p + n);
      d->channels = p[1];
    }
  };
  if (kids < n) boxes(e + kids, n - kids, child);
  if (is(e + 4, "alac")) {
    d->codec = "alac";
    if (d->config.size() >= 24) rate = (int)be32(&d->config[20]);
  } else if (is(e + 4, "fLaC")) d->codec = "flac";
  else if (is(e + 4, "Opus")) d->codec = "opus", rate = 48000;
  else if (is(e + 4, "ac-3") || is(e + 4, "ec-3")) d->codec = is(e + 4, "ac-3") ? "ac3" : "eac3";
  else if (is(e + 4, "mp4a") && (object == 0x69 || object == 0x6B)) d->codec = "mpeg", d->block = 3;
  else if (is(e + 4, "mp4a") && !es.empty()) {
    d->codec = "aac";
    d->config = es;
    int r = 0, c = 0;
    if (!audioConfig(es, &r, &c)) return nullptr;
    rate = r;
    if (c) d->channels = c;
  } else if (is(e + 4, ".mp3")) d->codec = "mpeg", d->block = 3;
  else {
    // PCM у QuickTime: один блок таблиці — один кадр; читаємо шматками.
    auto flat = std::make_unique<Flat>(f);
    flat->channels = d->channels;
    flat->rate = rate ? rate : (int)x->scale;
    int bits = d->bits;
    const uint8_t *id = e + 4;
    if (is(id, "lpcm") && version == 2) {
      const uint32_t flags = be32(e + 60);
      bits = (int)be32(e + 56);
      id = (const uint8_t *)(flags & 1 ? bits == 64 ? "fl64" : "fl32" : flags & 2 ? "twos" : "sowt");
      if (flags & 1 && !(flags & 2)) return nullptr;
    }
    if (!pcmTag(*flat, id, bits)) return nullptr;
    // Дані йдуть підряд, лише коли доріжка одна.
    flat->start = x->items.front().at;
    // Для IMA таблиця рахує відліки, а не байти: 64 відліки — 34 байти на канал.
    flat->end = flat->per > 1 ? flat->start + (x->total + 63) / 64 * flat->block : x->items.back().at + x->items.back().size;
    if (flat->per > 1) flat->frames = x->total;
    return flat->finish() ? std::move(flat) : nullptr;
  }
  if (d->channels < 1) d->channels = 2;
  // Час доріжки буває в мілісекундах: переводимо у відліки.
  d->rate = x->scale >= 8000 ? (int)x->scale : rate;
  if (d->rate < 1) return nullptr;
  d->items = std::move(x->items);
  d->total = x->total;
  if (d->rate != (int)x->scale) {
    for (auto &i : d->items) i.pts = i.pts * d->rate / x->scale;
    d->total = d->total * d->rate / x->scale;
    x->editStart = x->editStart * d->rate / x->scale;
  }
  d->skip = std::min(x->editStart, d->total);
  d->frames = d->total - d->skip;
  if (x->editLength > 0 && m.scale) {
    const int64_t edit = (int64_t)((double)x->editLength * d->rate / m.scale + 0.5);
    // Довжина в мовленні заголовка округлена: малу різницю не беремо до уваги.
    if (edit + d->rate / m.scale + 1 < d->frames) d->frames = edit;
  }
  unsigned zero, priming, padding;
  unsigned long long valid;
  if (d->codec == "aac" && !d->skip && sscanf(m.smpb.c_str(), " %x %x %x %llx", &zero, &priming, &padding, &valid) == 4 && priming < 100000 && (int64_t)(valid + priming) <= d->total * 2) {
    const int k = (int64_t)(valid + priming) > d->total ? 2 : 1;
    d->skip = priming / k;
    d->frames = (int64_t)(valid / k);
  }
  d->size();
  return d;
}

std::vector<NamedTrack> mp4Chapters(File &f) {
  Mp4 m(f);
  std::vector<NamedTrack> out = m.nero;
  double end = 0;
  for (auto &x : m.tracks) {
    if (!x.sound || !x.scale) continue;
    end = std::max(end, x.total / (double)x.scale);
    if (!out.empty() || !x.chapters) continue;
    for (auto &c : m.tracks)
      if (c.id == x.chapters && c.text && c.scale)
        for (auto &i : c.items) {
          const Bytes b = f.part(i.at, i.size, 1 << 16);
          std::string s;
          if (b.size() > 2) {
            const size_t n = std::min<size_t>(be16(b.data()), b.size() - 2);
            if (n >= 2 && be16(&b[2]) == 0xFEFF) {
              for (size_t k = 2; k + 1 < n; k += 2) {
                const uint32_t u = be16(&b[2 + k]);
                if (u < 0x80) s += (char)u;
                else if (u < 0x800) s += (char)(0xC0 | u >> 6), s += (char)(0x80 | (u & 63));
                else s += (char)(0xE0 | u >> 12), s += (char)(0x80 | (u >> 6 & 63)), s += (char)(0x80 | (u & 63));
              }
            } else s.assign((const char *)&b[2], n);
          }
          out.push_back({s, "", i.pts / (double)c.scale, 0});
        }
  }
  for (size_t i = 0; i < out.size(); i++) out[i].duration = std::max(0.0, (i + 1 < out.size() ? out[i + 1].start : end) - out[i].start);
  return out;
}

// ── FLAC ────────────────────────────────────────────────────────────────────

struct FlacStream : Demux {
  File &f;
  int64_t first = 0, at = 0, now = 0;
  int fixed = 0, largest = 0;
  Bytes buf;
  int64_t bufAt = 0;
  explicit FlacStream(File &file) : f(file) { codec = "flac"; }
  /** Заголовок кадру на місці `p`: перший відлік, або −1. */
  int64_t sample(const uint8_t *p, size_t n, int *size) const {
    int64_t number;
    bool variable;
    *size = flacFrame(p, n, nullptr, &number, &variable);
    if (!*size || (largest && *size > largest)) return -1;
    return variable ? number : number * (fixed ? fixed : *size);
  }
  bool load(int64_t from, size_t want) {
    if (from >= bufAt && from + (int64_t)want <= bufAt + (int64_t)buf.size()) return true;
    const size_t n = (size_t)std::min<int64_t>(std::max<size_t>(want, 1 << 17), f.size() - from);
    buf = f.part(from, (int64_t)n);
    bufAt = from;
    return buf.size() >= std::min<size_t>(want, n) && !buf.empty();
  }
  bool next(Packet &p) override {
    for (;;) {
      if (at >= f.size() || !load(at, 16)) return false;
      int size = 0;
      int64_t s = sample(&buf[at - bufAt], buf.size() - (at - bufAt), &size);
      if (s < 0) {
        // Збилися: шукаємо наступний заголовок.
        const int64_t found = find(at + 1, f.size(), nullptr);
        if (found < 0) return false;
        at = found;
        continue;
      }
      const int64_t end = boundary(at, s + size);
      load(at, (size_t)(end - at));
      if (bufAt > at || bufAt + (int64_t)buf.size() < end) return false;
      p.data.assign(buf.begin() + (at - bufAt), buf.begin() + (end - bufAt));
      p.pts = s;
      p.frames = size;
      at = end;
      now = s + size;
      return true;
    }
  }
  /** Наступний заголовок у межах; `pts` — його відлік. */
  int64_t find(int64_t from, int64_t to, int64_t *pts) {
    Bytes b;
    for (int64_t a = from; a < to;) {
      b = f.part(a, std::min<int64_t>(1 << 16, f.size() - a));
      if (b.size() < 16) return -1;
      const size_t stop = a + (int64_t)b.size() >= f.size() ? b.size() - 1 : b.size() - 16;
      for (size_t i = 0; i < stop && a + (int64_t)i < to; i++) {
        if (b[i] != 0xFF || (b[i + 1] & 0xFE) != 0xF8) continue;
        int size;
        const int64_t s = sample(&b[i], b.size() - i, &size);
        if (s < 0 || (frames > 0 && s >= frames)) continue;
        if (pts) *pts = s;
        return a + (int64_t)i;
      }
      a += (int64_t)stop;
      if (stop >= b.size() - 1) return -1;
    }
    return -1;
  }
  /** Де кінчається кадр, що почався на `from`: там, де стоїть заголовок відліку `want`. */
  int64_t boundary(int64_t from, int64_t want) {
    int64_t near = -1;
    for (size_t reach = 1 << 14;; reach *= 4) {
      const int64_t to = std::min<int64_t>(f.size(), from + (int64_t)reach);
      if (!load(from, (size_t)(to - from))) break;
      const uint8_t *p = &buf[from - bufAt];
      const size_t n = buf.size() - (from - bufAt);
      for (size_t i = 6; i + 6 < n; i++) {
        if (p[i] != 0xFF || (p[i + 1] & 0xFE) != 0xF8) continue;
        int size;
        const int64_t s = sample(p + i, n - i, &size);
        if (s == want) return from + (int64_t)i;
        if (s > want && near < 0 && s - want < 1 << 20) near = from + (int64_t)i;
      }
      if (to >= f.size() || reach > 1 << 22) break;
    }
    return near > 0 ? near : f.size();
  }
  int64_t seek(int64_t frame) override {
    int64_t lo = first, hi = f.size(), pts = 0, best = first, bestPts = 0, hiPts = frames;
    const double dense = frames > 0 ? (double)(hi - first) / frames : 0;
    for (int i = 0; hi - lo > 1 << 14 && !(dense > 0 && (frame - bestPts) * dense < 1 << 16); i++) {
      // Де це має бути за пропорцією, трохи раніше; кожна третя спроба — навпіл, щоб не топтатися.
      int64_t mid = lo + (hi - lo) / 2;
      if (hiPts > bestPts && i % 3 < 2) mid = std::max(lo, std::min(mid + (hi - lo) / 2 - 1, lo + (int64_t)((double)(hi - lo) * (frame - bestPts) / (hiPts - bestPts)) - (1 << 15)));
      const int64_t found = find(mid > lo ? mid : lo + 1, hi, &pts);
      if (found < 0) hi = mid;
      else if (pts > frame) hi = mid, hiPts = pts;
      else lo = best = found, bestPts = pts;
    }
    for (int64_t a = best; (a = find(a + 1, f.size(), &pts)) >= 0 && pts <= frame;) best = a, bestPts = pts;
    at = best;
    return bestPts;
  }
};
std::unique_ptr<Demux> flacDemux(File &f) {
  auto d = std::make_unique<FlacStream>(f);
  int64_t at = afterId3(f) + 4;
  uint8_t h[4];
  for (bool last = false; !last && f.readAt(at, h, 4); at += 4 + be24(h + 1)) {
    last = h[0] & 0x80;
    if ((h[0] & 0x7F) == 0) d->config = f.part(at + 4, be24(h + 1));
  }
  if (d->config.size() < 34) return nullptr;
  const uint8_t *c = d->config.data();
  d->fixed = be16(c) == be16(c + 2) ? be16(c) : 0;
  d->largest = be16(c + 2);
  d->rate = (int)(be24(c + 10) >> 4);
  d->channels = (c[12] >> 1 & 7) + 1;
  d->bits = ((c[12] & 1) << 4 | c[13] >> 4) + 1;
  const int64_t total = (int64_t)(c[13] & 15) << 32 | be32(c + 14);
  d->first = d->at = at;
  d->bytes = f.size() - at;
  if (total) d->frames = total;
  else {
    // Довжини в заголовку немає: дивимося на останній кадр.
    int64_t pts = 0;
    for (int64_t a = std::max(at, f.size() - (1 << 18)); (a = d->find(a, f.size(), &pts)) >= 0; a++) d->about = pts;
  }
  return d->rate ? std::move(d) : nullptr;
}

// ── Кадри з власними заголовками: MP3, ADTS, AC-3 ───────────────────────────

struct Framed : Demux {
  File &f;
  int64_t start = 0, end = 0, at = 0, count = 0;
  int per = 0;
  uint32_t same = 0;
  /** Початок кожного кадру: будується, коли треба перемотати. */
  std::vector<int64_t> index;
  explicit Framed(File &file) : f(file) {}
  /** Довжина кадру в байтах за заголовком; 0 — не він. */
  virtual int size(const uint8_t *h) = 0;
  int sizeAt(int64_t a) {
    uint8_t h[8];
    if (a + 8 > end || !f.readAt(a, h, 8)) return 0;
    const int n = size(h);
    return a + n <= end ? n : 0;
  }
  /** Наступний кадр від `a`; за межами музики вимагаємо двох підряд. */
  int64_t sync(int64_t a, int *bytes) {
    if (int n = sizeAt(a)) return *bytes = n, a;
    Bytes b;
    for (int64_t from = a + 1; from + 8 < end && !(from - a > 1 << 21);) {
      b = f.part(from, std::min<int64_t>(1 << 15, end - from));
      if (b.size() < 9) return -1;
      for (size_t i = 0; i + 8 < b.size(); i++) {
        const int n = size(&b[i]);
        if (n && from + (int64_t)i + n <= end && (from + (int64_t)i + n + 8 > end || sizeAt(from + (int64_t)i + n))) return *bytes = n, from + (int64_t)i;
      }
      from += (int64_t)b.size() - 8;
    }
    return -1;
  }
  bool next(Packet &p) override {
    int n = 0;
    at = sync(at, &n);
    if (at < 0) return at = end, false;
    p.data = f.part(at, n);
    p.pts = count++ * per;
    p.frames = per;
    at += n;
    return true;
  }
  void scan(int64_t until) {
    int64_t a = index.empty() ? start : index.back();
    int n = 0;
    if (!index.empty()) a += sizeAt(a);
    while ((int64_t)index.size() <= until && (a = sync(a, &n)) >= 0) index.push_back(a), a += n;
  }
  /** Частка запису → частка байтів (таблиця Xing, 0–255); порожньо — рівномірно. */
  Bytes toc;
  /** Де приблизно кадр `k`: іти до нього заголовками означало б завантажити все до нього. */
  int64_t guess(int64_t k, int64_t all) {
    const double share = std::min(1.0, (double)k / all) * 100;
    double part = share / 100;
    if (toc.size() == 100) {
      const int i = std::min(99, (int)share);
      const double a = toc[i], b = i < 99 ? toc[i + 1] : 256;
      part = (a + (b - a) * (share - i)) / 256;
    }
    int n = 0;
    for (int64_t a = start + (int64_t)(part * (end - start)); (a = sync(a, &n)) >= 0; a++) {
      // Чотири кадри підряд — не збіг у даних.
      int64_t b = a;
      int i = 0;
      for (int m; i < 4 && (m = sizeAt(b)); i++) b += m;
      if (i == 4 || b + 8 > end) return a;
    }
    return -1;
  }
  int64_t seek(int64_t frame) override {
    const int64_t k = frame / per, all = (frames > 0 ? frames + skip : about) / per;
    if (f.slow() && k > (int64_t)index.size() + 100 && all > 0) {
      const int64_t a = guess(std::min(k, all - 1), all);
      if (a >= 0) return at = a, count = k, k * per;
    }
    scan(k);
    if (index.empty()) return -1;
    count = std::min<int64_t>(k, (int64_t)index.size() - 1);
    at = index[count];
    return count * per;
  }
  bool finish() {
    int n = 0;
    start = sync(start, &n);
    if (start < 0) return false;
    at = start;
    return true;
  }
  void measure() {
    if (f.slow()) {
      // Перші сто кадрів кажуть середню довжину; точну дізнаємося, коли файл буде весь.
      scan(99);
      const int64_t span = index.back() - index.front();
      if (index.size() == 100 && span > 0) {
        about = (int64_t)((double)(end - start) * 99 / span) * per;
        bytes = end - start;
        return;
      }
    }
    // Точна довжина — лише за всіма кадрами; дуже великий файл оцінюємо за першими.
    scan(end - start > 400 << 20 ? 4000 : INT64_MAX - 1);
    if (index.size() < 4001 || end - start <= 400 << 20) frames = (int64_t)index.size() * per - skip;
    else about = (int64_t)((double)(end - start) / (index.back() - start) * index.size()) * per;
    bytes = end - start;
  }
};

struct Mpeg : Framed {
  explicit Mpeg(File &f) : Framed(f) { codec = "mpeg"; }
  int size(const uint8_t *h) override {
    if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return 0;
    const int version = h[1] >> 3 & 3, layer = 4 - (h[1] >> 1 & 3), br = h[2] >> 4, sr = h[2] >> 2 & 3;
    if (version == 1 || layer == 4 || !br || br == 15 || sr == 3 || (h[3] & 3) == 2) return 0;
    const uint32_t key = be24(h) & 0x00FE0C;
    if (same && key != same) return 0;
    static const uint16_t K1[3][15] = {{0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448}, {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384}, {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320}};
    static const uint16_t K2[2][15] = {{0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256}, {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160}};
    static const int R[3] = {44100, 48000, 32000};
    const int hz = R[sr] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
    const int k = version == 3 ? K1[layer - 1][br] : K2[layer > 1][br];
    const int pad = h[2] >> 1 & 1;
    per = layer == 1 ? 384 : layer == 3 && version != 3 ? 576 : 1152;
    rate = hz;
    channels = h[3] >> 6 == 3 ? 1 : 2;
    block = layer;
    return layer == 1 ? (12000 * k / hz + pad) * 4 : per * 125 * k / hz + pad;
  }
};
static std::unique_ptr<Demux> mpegRange(File &f, int64_t start, int64_t end) {
  auto d = std::make_unique<Mpeg>(f);
  d->start = start;
  d->end = end;
  // Підпис ID3v1 — не звук.
  uint8_t tag[3];
  if (end == f.size() && end > 128 && f.readAt(end - 128, tag, 3) && !memcmp(tag, "TAG", 3)) d->end -= 128;
  if (!d->finish()) return nullptr;
  uint8_t h[200] = {};
  f.readSome(d->start, h, 200);
  d->same = be24(h) & 0x00FE0C;
  const int per = d->per, rate = d->rate, channels = d->channels;
  const bool one = (h[1] >> 3 & 3) == 3;
  const int side = 4 + (one ? channels == 1 ? 17 : 32 : channels == 1 ? 9 : 17);
  const uint8_t *x = h + side;
  if (d->block == 3 && (is(x, "Xing") || is(x, "Info") || is(h + 36, "VBRI"))) {
    int n = 0;
    d->sync(d->start, &n);
    d->start += n;
    d->at = d->start;
    uint32_t count = 0;
    if (is(h + 36, "VBRI")) count = be32(h + 36 + 14);
    else {
      const uint32_t flags = be32(x + 4);
      size_t o = 8;
      if (flags & 1) count = be32(x + o), o += 4;
      if (flags & 2) o += 4;
      if (flags & 4) d->toc.assign(x + o, x + o + 100), o += 100;
      if (flags & 8) o += 4;
      if (side + o + 24 <= 200 && x[o]) {
        // Розгін кодувальника й хвіст, а ще 529 відліків самого декодера.
        const int delay = x[o + 21] << 4 | x[o + 22] >> 4, tail = (x[o + 22] & 15) << 8 | x[o + 23];
        d->skip = delay + 529;
        if (count) d->frames = std::max<int64_t>(0, (int64_t)count * per - delay - tail);
      }
    }
    if (count && d->frames < 0) d->frames = (int64_t)count * per;
    // Обрізаний файл не довший за свої байти.
    if (d->frames > 0 && (double)(d->end - d->start) * 8 / 8 < (double)d->frames / per * 24) d->frames = -1;
    d->bytes = d->end - d->start;
  }
  if (d->frames < 0) d->measure();
  d->per = per;
  d->rate = rate;
  d->channels = channels;
  return d;
}
std::unique_ptr<Demux> mpegDemux(File &f) { return mpegRange(f, afterId3(f), f.size()); }

struct Adts : Framed {
  explicit Adts(File &f) : Framed(f) { codec = "aac"; }
  int size(const uint8_t *h) override {
    if (h[0] != 0xFF || (h[1] & 0xF6) != 0xF0 || (h[2] >> 2 & 15) > 12) return 0;
    const uint32_t key = be24(h) & 0xFFFC;
    if (same && key != same) return 0;
    const int n = (h[3] & 3) << 11 | h[4] << 3 | h[5] >> 5;
    return n > 7 ? n : 0;
  }
  bool next(Packet &p) override {
    if (!Framed::next(p)) return false;
    // Декодерові — без заголовка.
    const size_t head = p.data[1] & 1 ? 7 : 9;
    if (p.data.size() > head) p.data.erase(p.data.begin(), p.data.begin() + (long)head);
    return true;
  }
};
std::unique_ptr<Demux> adtsDemux(File &f) {
  auto d = std::make_unique<Adts>(f);
  d->start = afterId3(f);
  d->end = f.size();
  d->per = 1024;
  uint8_t h[8];
  if (!d->finish() || !f.readAt(d->start, h, 8)) return nullptr;
  d->same = be24(h) & 0xFFFC;
  const int type = (h[2] >> 6) + 1, hz = h[2] >> 2 & 15, ch = (h[2] & 1) << 2 | h[3] >> 6;
  d->config = {(uint8_t)(type << 3 | hz >> 1), (uint8_t)(hz << 7 | ch << 3)};
  if (!audioConfig(d->config, &d->rate, &d->channels)) return nullptr;
  if (!d->channels) d->channels = 2;
  d->measure();
  return d;
}

struct Ac3 : Framed {
  explicit Ac3(File &f) : Framed(f) { codec = "ac3"; }
  int size(const uint8_t *h) override {
    if (h[0] != 0x0B || h[1] != 0x77) return 0;
    static const int R[3] = {48000, 44100, 32000};
    static const int CH[8] = {2, 1, 2, 3, 3, 4, 4, 5};
    const int bsid = h[5] >> 3, fs = h[4] >> 6;
    if (bsid > 10 && bsid <= 16) {
      if ((h[2] >> 6) == 1) return 0;
      static const int B[4] = {256, 512, 768, 1536};
      codec = "eac3";
      per = fs == 3 ? 1536 : B[h[4] >> 4 & 3];
      rate = fs == 3 ? R[std::min(2, h[4] >> 4 & 3)] / 2 : R[fs];
      channels = CH[h[4] >> 1 & 7] + (h[4] & 1);
      return (((h[2] & 7) << 8 | h[3]) + 1) * 2;
    }
    const int code = h[4] & 63;
    if (bsid > 10 || fs == 3 || code > 37) return 0;
    static const int K[19] = {32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 448, 512, 576, 640};
    per = 1536;
    rate = R[fs];
    channels = CH[h[6] >> 5];
    const int k = K[code >> 1];
    return fs == 0 ? k * 4 : fs == 2 ? k * 6 : (320 * k / 147 + (code & 1)) * 2;
  }
};
std::unique_ptr<Demux> ac3Demux(File &f) {
  auto d = std::make_unique<Ac3>(f);
  d->end = f.size();
  if (!d->finish()) return nullptr;
  d->measure();
  return d;
}

std::vector<std::pair<std::string, std::string>> cafInfo(File &f) {
  std::vector<std::pair<std::string, std::string>> out;
  uint8_t h[12];
  for (int64_t at = 8; f.readAt(at, h, 12);) {
    const int64_t size = (int64_t)be64(h + 4);
    if (size < 0 || size > f.size() - at) break;
    if (is(h, "info")) {
      const Bytes b = f.part(at + 12, size, 1 << 20);
      std::vector<std::string> s;
      for (size_t i = 4, from = 4; i < b.size(); i++)
        if (!b[i]) s.emplace_back((const char *)&b[from], i - from), from = i + 1;
      for (size_t i = 0; i + 1 < s.size(); i += 2) out.push_back({s[i], s[i + 1]});
    }
    at += 12 + size;
  }
  return out;
}
