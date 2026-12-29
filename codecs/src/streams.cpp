/** Ogg (Opus, Vorbis, FLAC) і Matroska / WebM. */
#include "source.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <functional>

// ── Ogg (RFC 3533) ──────────────────────────────────────────────────────────

struct Ogg : Demux {
  File &f;
  uint32_t serial = 0;
  int64_t dataAt = 0, last = 0;
  VorbisSizes sizes;

  struct Page {
    int64_t at = 0, size = 0, granule = -1;
    int flags = 0;
    uint32_t serial = 0;
    std::vector<uint8_t> lace;
  };
  explicit Ogg(File &file) : f(file) {}
  static uint32_t crc(const Bytes &b) {
    static const std::vector<uint32_t> t = [] {
      std::vector<uint32_t> t(256);
      for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i << 24;
        for (int k = 0; k < 8; k++) c = c & 0x80000000u ? c << 1 ^ 0x04C11DB7u : c << 1;
        t[i] = c;
      }
      return t;
    }();
    uint32_t c = 0;
    for (size_t i = 0; i < b.size(); i++) c = c << 8 ^ t[c >> 24 ^ (i >= 22 && i < 26 ? 0 : b[i])];
    return c;
  }
  bool header(int64_t at, Page &p) {
    uint8_t h[27];
    if (!f.readAt(at, h, 27) || !is(h, "OggS") || h[4]) return false;
    p.at = at;
    p.flags = h[5];
    p.granule = (int64_t)le64(h + 6);
    p.serial = le32(h + 14);
    p.lace.resize(h[26]);
    if (h[26] && !f.readAt(at + 27, p.lace.data(), h[26])) return false;
    p.size = 27 + h[26];
    for (uint8_t x : p.lace) p.size += x;
    return at + p.size <= f.size();
  }
  /** Наступна ціла сторінка нашого потоку від `at`. */
  bool page(int64_t at, int64_t to, Page &p, bool any = false) {
    while (at < to) {
      if (!header(at, p) || crc(f.part(p.at, p.size)) != stored(p.at)) {
        const Bytes b = f.part(at + 1, std::min<int64_t>(1 << 16, f.size() - at - 1));
        size_t i = 0;
        while (i + 4 <= b.size() && !is(&b[i], "OggS")) i++;
        if (b.size() < 4) return false;
        at += 1 + (int64_t)i;
        continue;
      }
      if (any || p.serial == serial) return true;
      at += p.size;
    }
    return false;
  }
  uint32_t stored(int64_t at) {
    uint8_t c[4] = {};
    f.readAt(at + 22, c, 4);
    return le32(c);
  }

  // Читання: сторінка → пакети з часом.
  int64_t pos = 0;
  Bytes partial;
  bool open = false;
  int64_t clock = -1;
  std::deque<Packet> queue;

  int duration(const Bytes &b) {
    if (b.empty()) return 0;
    if (codec == "opus") return opusFrames(b.data(), b.size());
    if (codec == "vorbis") return sizes.frames(b.data(), b.size());
    return flacFrame(b.data(), b.size());
  }
  bool fill() {
    Page p;
    if (!page(pos, f.size(), p)) return false;
    pos = p.at + p.size;
    // Ланцюжок записів: другий — уже інша музика.
    if (p.flags & 2 && p.at > dataAt) return false;
    const Bytes b = f.part(p.at, p.size);
    size_t at = 27 + p.lace.size();
    if (!(p.flags & 1)) partial.clear(), open = false;
    // Після перемотки початок чужого пакета пропускаємо.
    bool lost = (p.flags & 1) && !open;
    std::vector<Packet> done;
    for (uint8_t x : p.lace) {
      if (!lost) partial.insert(partial.end(), b.begin() + (long)at, b.begin() + (long)(at + x));
      at += x;
      open = true;
      if (x == 255) continue;
      if (!lost) {
        Packet k;
        k.data = std::move(partial);
        k.frames = duration(k.data);
        done.push_back(std::move(k));
      }
      partial.clear();
      lost = open = false;
    }
    if (lost) open = false;
    int64_t sum = 0;
    for (auto &k : done) sum += k.frames;
    // Гранула — кінець останнього пакета сторінки; на останній сторінці вона ще й відрізає хвіст.
    if (clock < 0 && p.granule >= 0 && !done.empty()) clock = std::max<int64_t>(0, p.granule - sum);
    for (auto &k : done) {
      k.pts = clock;
      if (clock >= 0) clock += k.frames;
      queue.push_back(std::move(k));
    }
    if (!done.empty() && p.granule >= 0 && !(p.flags & 4) && std::llabs(clock - p.granule) > rate / 50) clock = p.granule;
    return true;
  }
  bool next(Packet &p) override {
    while (queue.empty())
      if (!fill()) return false;
    p = std::move(queue.front());
    queue.pop_front();
    return true;
  }
  void restart(int64_t at) {
    pos = at;
    queue.clear();
    partial.clear();
    open = false;
    clock = at == dataAt ? 0 : -1;
    sizes.last = 0;
  }
  int64_t seek(int64_t frame) override {
    // Остання сторінка, що закінчилася до `frame`; звук починаємо з наступної за нею.
    int64_t lo = dataAt, hi = f.size(), from = dataAt, loAt = 0, hiAt = last;
    const double dense = last > 0 ? (double)(hi - dataAt) / last : 0;
    Page p;
    // Спершу близько: за пропорцією, кожна третя спроба — навпіл.
    for (int i = 0; hi - lo > 1 << 16 && !(dense > 0 && (frame - loAt) * dense < 1 << 16); i++) {
      int64_t mid = lo + (hi - lo) / 2;
      if (hiAt > loAt && i % 3 < 2) mid = std::max(lo + 1, std::min(hi - 2, lo + (int64_t)((double)(hi - lo) * (frame - loAt) / (hiAt - loAt)) - (1 << 15)));
      int64_t a = mid;
      bool found = false;
      while (page(a, hi, p)) {
        a = p.at + p.size;
        if (p.granule >= 0) {
          found = true;
          break;
        }
      }
      if (!found) hi = mid;
      else if (p.granule >= frame) hi = mid, hiAt = p.granule;
      else lo = p.at + p.size - 1, from = p.at, loAt = p.granule;
    }
    // Далі підряд.
    for (int64_t a = from; page(a, f.size(), p) && (p.granule < 0 || p.granule < frame); a = p.at + p.size)
      if (p.granule >= 0) from = p.at;
    // Сторінка перед потрібною віддає лише розгін для Vorbis; остання сторінка не знає свого початку — тому беремо на одну раніше.
    restart(from);
    while (queue.empty())
      if (!fill()) return -1;
    while (!queue.empty() && queue.front().pts < 0) queue.pop_front();
    return queue.empty() ? -1 : queue.front().pts;
  }
  bool start() {
    Page p;
    int64_t at = 0;
    std::vector<Bytes> heads;
    // Перші сторінки: початок кожного потоку; беремо перший звуковий.
    bool found = false;
    while (!found && page(at, std::min<int64_t>(f.size(), 1 << 20), p, true) && (p.flags & 2)) {
      const Bytes b = f.part(p.at + 27 + (int64_t)p.lace.size(), p.size - 27 - (int64_t)p.lace.size());
      if (b.size() >= 19 && !memcmp(b.data(), "OpusHead", 8)) {
        codec = "opus";
        rate = 48000;
        channels = b[9];
        skip = le16(&b[10]);
        config = b;
        found = true;
      } else if (b.size() >= 30 && !memcmp(b.data(), "\x01vorbis", 7)) {
        codec = "vorbis";
        channels = b[11];
        rate = (int)le32(&b[12]);
        found = true;
      } else if (b.size() >= 51 && !memcmp(b.data(), "\x7F" "FLAC", 5) && is(&b[9], "fLaC")) {
        codec = "flac";
        config.assign(b.begin() + 17, b.begin() + 51);
        rate = (int)(be24(&config[10]) >> 4);
        channels = (config[12] >> 1 & 7) + 1;
        bits = ((config[12] & 1) << 4 | config[13] >> 4) + 1;
        found = true;
      }
      serial = p.serial;
      at = p.at + p.size;
      if (found) heads.push_back(b);
    }
    if (!found || rate < 1 || rate > 1 << 20 || channels < 1) return false;
    int need = codec == "opus" ? 1 : codec == "vorbis" ? 2 : 1 << 20;
    // Заголовки: у FLAC — доки сторінки мають нульову гранулу.
    Bytes cur;
    while (need > 0 && page(at, f.size(), p)) {
      if (codec == "flac" && p.granule != 0) break;
      const Bytes b = f.part(p.at + 27 + (int64_t)p.lace.size(), p.size - 27 - (int64_t)p.lace.size());
      size_t o = 0;
      for (uint8_t x : p.lace) {
        if (cur.size() < 64 << 20) cur.insert(cur.end(), b.begin() + (long)o, b.begin() + (long)(o + x));
        o += x;
        if (x == 255) continue;
        heads.push_back(std::move(cur));
        cur.clear();
        need--;
      }
      at = p.at + p.size;
    }
    if (codec == "vorbis") {
      if (heads.size() < 3) return false;
      config.clear();
      for (int i = 0; i < 3; i++) {
        const uint32_t n = (uint32_t)heads[i].size();
        for (int k = 0; k < 4; k++) config.push_back((uint8_t)(n >> (k * 8)));
        config.insert(config.end(), heads[i].begin(), heads[i].end());
      }
      if (!sizes.parse(config)) return false;
    }
    dataAt = at;
    // Довжина — гранула останньої сторінки.
    for (int64_t back = 1 << 16;; back *= 4) {
      const int64_t from = std::max(dataAt, f.size() - back);
      for (int64_t a = from; page(a, f.size(), p); a = p.at + p.size)
        if (p.granule > 0) last = p.granule;
      if (last || from == dataAt || back > 1 << 26) break;
    }
    // Запис, вирізаний зі середини ефіру, починає лік не з нуля.
    restart(dataAt);
    clock = -1;
    int64_t origin = 0;
    if (fill() && !queue.empty() && queue.front().pts > rate / 10) origin = queue.front().pts;
    restart(dataAt);
    if (origin) clock = -1, skip += origin;
    frames = std::max<int64_t>(0, last - skip);
    bytes = f.size() - dataAt;
    return true;
  }
};
std::unique_ptr<Demux> oggDemux(File &f) {
  auto d = std::make_unique<Ogg>(f);
  return d->start() ? std::move(d) : nullptr;
}

// ── Matroska / WebM (RFC 9559) ──────────────────────────────────────────────

struct Element {
  uint32_t id = 0;
  int64_t body = 0, size = 0; // size −1 — невідомий
};
static bool element(File &f, int64_t at, int64_t end, Element &e) {
  uint8_t h[12];
  const int n = f.readSome(at, h, (int)std::min<int64_t>(12, end - at));
  if (n < 2 || !h[0]) return false;
  const int idLen = __builtin_clz((uint32_t)h[0] << 24) + 1;
  if (idLen > 4 || idLen >= n) return false;
  e.id = 0;
  for (int i = 0; i < idLen; i++) e.id = e.id << 8 | h[i];
  const uint8_t s = h[idLen];
  if (!s) return false;
  const int len = __builtin_clz((uint32_t)s << 24) + 1;
  if (idLen + len > n) return false;
  int64_t v = s & (0xFF >> len);
  bool ones = v == (0xFF >> len);
  for (int i = 1; i < len; i++) v = v << 8 | h[idLen + i], ones &= h[idLen + i] == 0xFF;
  e.body = at + idLen + len;
  e.size = ones ? -1 : v;
  return ones || e.size <= f.size() - e.body;
}
static void children(File &f, const Element &e, const std::function<void(const Element &)> &each) {
  const int64_t end = e.size < 0 ? f.size() : e.body + e.size;
  Element k;
  for (int64_t at = e.body; at < end && element(f, at, end, k) && k.size >= 0; at = k.body + k.size) each(k);
}
static uint64_t number(File &f, const Element &e) {
  uint8_t b[8];
  if (e.size < 1 || e.size > 8 || !f.readAt(e.body, b, (int)e.size)) return 0;
  uint64_t v = 0;
  for (int i = 0; i < e.size; i++) v = v << 8 | b[i];
  return v;
}
static int64_t signedNumber(File &f, const Element &e) {
  uint8_t b[8];
  if (e.size < 1 || e.size > 8 || !f.readAt(e.body, b, (int)e.size)) return 0;
  int64_t v = (int8_t)b[0];
  for (int i = 1; i < e.size; i++) v = v << 8 | b[i];
  return v;
}
static double decimal(File &f, const Element &e) {
  const uint64_t v = number(f, e);
  if (e.size == 4) {
    const uint32_t u = (uint32_t)v;
    float x;
    memcpy(&x, &u, 4);
    return x;
  }
  double x;
  memcpy(&x, &v, 8);
  return x;
}
static std::string text(File &f, const Element &e) {
  const Bytes b = f.part(e.body, e.size, 1 << 20);
  return std::string((const char *)b.data(), strnlen((const char *)b.data(), b.size()));
}

struct Matroska : Demux {
  File &f;
  uint64_t scale = 1000000, track = 0;
  struct Block {
    int64_t at, time;
    uint32_t size;
    int tail = 0;
  };
  std::vector<std::pair<int64_t, Element>> clusters; // час, тіло
  size_t cluster = 0;
  std::deque<Block> queue;
  VorbisSizes sizes;
  int flacBlock = 0;
  explicit Matroska(File &file) : f(file) {}

  int64_t toFrames(double ticks) const { return (int64_t)llround(ticks * (double)scale * rate / 1e9); }
  void block(const Element &e, int64_t base) {
    uint8_t h[16];
    const int got = f.readSome(e.body, h, (int)std::min<int64_t>(16, e.size));
    if (got < 4 || !h[0]) return;
    int len = __builtin_clz((uint32_t)h[0] << 24) + 1;
    if (len + 3 > got) return;
    uint64_t id = h[0] & (0xFF >> len);
    for (int i = 1; i < len; i++) id = id << 8 | h[i];
    if (id != track) return;
    const int64_t time = base + (int16_t)be16(h + len);
    const int lacing = h[len + 2] >> 1 & 3;
    int64_t at = e.body + len + 3, left = e.size - len - 3;
    if (!lacing) return queue.push_back({at, time, (uint32_t)left});
    const Bytes b = f.part(at, std::min<int64_t>(left, 1 << 16));
    if (b.empty()) return;
    const int count = b[0] + 1;
    size_t o = 1;
    std::vector<int64_t> n(count);
    int64_t sum = 0;
    if (lacing == 2) for (auto &x : n) x = (left - 1) / count;
    else {
      for (int i = 0; i + 1 < count; i++) {
        if (lacing == 1) {
          while (o < b.size()) {
            n[i] += b[o];
            if (b[o++] != 255) break;
          }
        } else {
          if (o >= b.size() || !b[o]) return;
          const int k = __builtin_clz((uint32_t)b[o] << 24) + 1;
          int64_t v = b[o] & (0xFF >> k);
          for (int j = 1; j < k && o + j < b.size(); j++) v = v << 8 | b[o + j];
          o += k;
          n[i] = i ? n[i - 1] + v - ((1ll << (7 * k - 1)) - 1) : v;
        }
        if (n[i] < 0) return;
        sum += n[i];
      }
      n[count - 1] = left - (int64_t)o - sum;
    }
    if (n[count - 1] < 0) return;
    int64_t a = at + (int64_t)o;
    for (int i = 0; i < count; i++) {
      if (a + n[i] > e.body + e.size) return;
      queue.push_back({a, i ? -1 : time, (uint32_t)n[i]});
      a += n[i];
    }
  }
  bool fill() {
    if (cluster >= clusters.size()) return false;
    const auto &c = clusters[cluster++];
    children(f, c.second, [&](const Element &e) {
      if (e.id == 0xA3) block(e, c.first);
      if (e.id == 0xA0) children(f, e, [&](const Element &k) {
        if (k.id == 0xA1) block(k, c.first);
        // DiscardPadding, нс: у наших форматів буває лише в останньому блоці.
        if (k.id == 0x75A2 && !queue.empty()) queue.back().tail = (int)std::min(1e6, std::max(0.0, (double)signedNumber(f, k)) * rate * 1e-9 + 0.5);
      });
    });
    return true;
  }
  bool next(Packet &p) override {
    while (queue.empty())
      if (!fill()) return false;
    const Block b = queue.front();
    queue.pop_front();
    p.data = f.part(b.at, b.size, 16 << 20);
    p.tail = b.tail;
    p.pts = b.time < 0 ? -1 : toFrames((double)b.time);
    p.frames = codec == "opus" ? opusFrames(p.data.data(), p.data.size()) : codec == "vorbis" ? sizes.frames(p.data.data(), p.data.size()) : codec == "flac" ? flacFrame(p.data.data(), p.data.size()) : 1024;
    return true;
  }
  int64_t seek(int64_t frame) override {
    size_t k = 0;
    while (k + 1 < clusters.size() && toFrames((double)clusters[k + 1].first) <= frame) k++;
    cluster = k;
    queue.clear();
    sizes.last = 0;
    while (queue.empty())
      if (!fill()) return -1;
    int64_t from = toFrames((double)std::max<int64_t>(0, queue.front().time));
    for (;;) {
      // Наступний блок зі своїм часом.
      size_t i = 1;
      while (i < queue.size() && queue[i].time < 0) i++;
      if (i >= queue.size() || toFrames((double)queue[i].time) > frame) break;
      queue.erase(queue.begin(), queue.begin() + (long)i);
      from = toFrames((double)queue.front().time);
    }
    // FLAC знає свій точний відлік.
    if (codec == "flac") {
      const Bytes b = f.part(queue.front().at, queue.front().size, 16 << 20);
      int64_t n;
      bool variable;
      if (const int s = flacFrame(b.data(), b.size(), nullptr, &n, &variable)) from = variable ? n : n * (flacBlock ? flacBlock : s);
    }
    return from;
  }
  bool start() {
    Element ebml, seg;
    if (!element(f, 0, f.size(), ebml) || ebml.size < 0 || !element(f, ebml.body + ebml.size, f.size(), seg) || seg.id != 0x18538067) return false;
    double duration = 0;
    uint64_t delay = 0;
    const int64_t end = seg.size < 0 ? f.size() : seg.body + seg.size;
    Element e;
    for (int64_t at = seg.body; at < end && element(f, at, end, e);) {
      if (e.id == 0x1549A966) children(f, e, [&](const Element &k) {
        if (k.id == 0x2AD7B1) scale = std::max<uint64_t>(1, number(f, k));
        if (k.id == 0x4489) duration = decimal(f, k);
      });
      if (e.id == 0x1654AE6B) children(f, e, [&](const Element &t) {
        if (t.id != 0xAE || track) return;
        std::string id;
        uint64_t type = 0, num = 0, wait = 0;
        int ch = 1, depth = 0;
        double hz = 8000, outHz = 0;
        Bytes priv;
        children(f, t, [&](const Element &k) {
          if (k.id == 0x83) type = number(f, k);
          if (k.id == 0xD7) num = number(f, k);
          if (k.id == 0x86) id = text(f, k);
          if (k.id == 0x63A2) priv = f.part(k.body, k.size, 16 << 20);
          if (k.id == 0x56AA) wait = number(f, k);
          if (k.id == 0xE1) children(f, k, [&](const Element &a) {
            if (a.id == 0xB5) hz = decimal(f, a);
            if (a.id == 0x78B5) outHz = decimal(f, a);
            if (a.id == 0x9F) ch = (int)number(f, a);
            if (a.id == 0x6264) depth = (int)number(f, a);
          });
        });
        if (type != 2 || !(hz >= 1 && hz < 1e7) || ch < 1 || ch > 64) return;
        rate = (int)lround(hz);
        channels = ch;
        bits = depth;
        config = priv;
        delay = wait;
        if (id == "A_FLAC") {
          codec = "flac";
          if (priv.size() >= 42 && is(priv.data(), "fLaC")) config.assign(priv.begin() + 8, priv.begin() + 42);
          if (config.size() < 34) return;
          flacBlock = be16(&config[0]) == be16(&config[2]) ? be16(&config[0]) : 0;
        } else if (id == "A_OPUS") codec = "opus", rate = 48000;
        else if (id == "A_ALAC") codec = "alac";
        else if (id.rfind("A_AAC", 0) == 0) codec = "aac";
        else if (id == "A_MPEG/L3" || id == "A_MPEG/L2") codec = "mpeg", block3(id == "A_MPEG/L3" ? 3 : 2);
        else if (id == "A_AC3" || id == "A_EAC3") codec = id == "A_AC3" ? "ac3" : "eac3";
        else if (id == "A_PCM/INT/LIT" || id == "A_PCM/INT/BIG" || id == "A_PCM/FLOAT/IEEE") {
          codec = "pcm";
          big = id == "A_PCM/INT/BIG";
          real_(id == "A_PCM/FLOAT/IEEE");
          Demux::block = ch * ((depth + 7) / 8);
          plain = depth == 8;
        } else if (id == "A_VORBIS") {
          codec = "vorbis";
          // Три заголовки в одному полі: кількість, довжини перших двох, дані.
          if (priv.size() < 3 || priv[0] != 2) return codec.clear();
          size_t o = 1, len[3] = {};
          for (int i = 0; i < 2; i++)
            while (o < priv.size()) {
              len[i] += priv[o];
              if (priv[o++] != 255) break;
            }
          if (o + len[0] + len[1] > priv.size()) return codec.clear();
          len[2] = priv.size() - o - len[0] - len[1];
          config.clear();
          for (int i = 0; i < 3; o += len[i++]) {
            for (int k = 0; k < 4; k++) config.push_back((uint8_t)(len[i] >> (k * 8)));
            config.insert(config.end(), priv.begin() + (long)o, priv.begin() + (long)(o + len[i]));
          }
          if (!sizes.parse(config)) return codec.clear();
        } else return;
        track = num;
      });
      if (e.id == 0x1F43B675) {
        Element t;
        int64_t time = 0;
        // Код часу — серед перших полів кластера.
        for (int64_t a = e.body, i = 0; i < 4 && element(f, a, f.size(), t) && t.size >= 0; i++, a = t.body + t.size)
          if (t.id == 0xE7) {
            time = (int64_t)number(f, t);
            break;
          }
        if (e.size < 0) {
          // Прямий ефір: кінець кластера — там, де починається наступний.
          int64_t a = e.body;
          while (element(f, a, end, t) && t.size >= 0 && t.id != 0x1F43B675 && t.id != 0x1C53BB6B) a = t.body + t.size;
          e.size = a - e.body;
        }
        clusters.push_back({time, e});
      }
      if (e.size < 0) break;
      at = e.body + e.size;
    }
    if (!track || clusters.empty()) return false;
    if (codec == "opus") {
      if (config.size() < 19) return false;
      skip = delay ? (int64_t)llround(delay * 48e-6) : le16(&config[10]);
    }
    about = std::max<int64_t>(0, toFrames(duration) - skip);
    if (codec == "flac" && config.size() >= 18) {
      const int64_t total = (int64_t)(config[13] & 15) << 32 | be32(&config[14]);
      if (total) frames = total;
    }
    for (auto &c : clusters) bytes += c.second.size;
    return true;
  }
  void block3(int layer) { Demux::block = layer; }
  void real_(bool v) { Demux::real = v; }
};
std::unique_ptr<Demux> matroskaDemux(File &f) {
  auto d = std::make_unique<Matroska>(f);
  return d->start() ? std::move(d) : nullptr;
}

MatroskaInfo matroskaInfo(File &f) {
  MatroskaInfo out;
  Element ebml, seg, e;
  if (!element(f, 0, f.size(), ebml) || ebml.size < 0 || !element(f, ebml.body + ebml.size, f.size(), seg)) return out;
  const int64_t end = seg.size < 0 ? f.size() : seg.body + seg.size;
  std::function<void(const Element &)> tag = [&](const Element &k) {
    if (k.id != 0x67C8) return;
    std::string name, value;
    children(f, k, [&](const Element &x) {
      if (x.id == 0x45A3) name = text(f, x);
      if (x.id == 0x4487) value = text(f, x);
    });
    if (!name.empty()) out.tags.push_back({name, value});
  };
  for (int64_t at = seg.body; at < end && element(f, at, end, e) && e.size >= 0; at = e.body + e.size) {
    if (e.id == 0x1549A966) children(f, e, [&](const Element &k) { if (k.id == 0x7BA9) out.tags.push_back({"title", text(f, k)}); });
    if (e.id == 0x1254C367) children(f, e, [&](const Element &t) { if (t.id == 0x7373) children(f, t, tag); });
    if (e.id == 0x1941A469) children(f, e, [&](const Element &a) {
      if (a.id != 0x61A7) return;
      std::string mime;
      Element data;
      children(f, a, [&](const Element &k) {
        if (k.id == 0x4660) mime = text(f, k);
        if (k.id == 0x465C) data = k;
      });
      if (out.cover.empty() && mime.rfind("image/", 0) == 0) out.cover = f.part(data.body, data.size, 64 << 20);
    });
    if (e.id == 0x1043A770) children(f, e, [&](const Element &x) {
      if (x.id == 0x45B9) children(f, x, [&](const Element &c) {
        if (c.id != 0xB6) return;
        NamedTrack t{"", "", 0, 0};
        double stop = 0;
        children(f, c, [&](const Element &k) {
          if (k.id == 0x91) t.start = (double)number(f, k) / 1e9;
          if (k.id == 0x92) stop = (double)number(f, k) / 1e9;
          if (k.id == 0x80) children(f, k, [&](const Element &d) { if (d.id == 0x85) t.title = text(f, d); });
        });
        t.duration = std::max(0.0, stop - t.start);
        out.chapters.push_back(t);
      });
    });
  }
  return out;
}
