/**
 * SACD ISO (Scarlet Book): таблиця треків і потік кадрів. Кадр — 1/75 с: чистий DSD (4704 байти на канал) або стиснений DST.
 * Захищені диски зі споживчих приводів сюди не потрапляють: читаємо лише вже знятий образ людини.
 */
#include "source.h"
#include <algorithm>
#include <cmath>

static const int SECTOR = 2048;
static int frameOf(const uint8_t *t) { return (t[0] * 60 + t[1]) * 75 + t[2]; }

struct Area {
  int channels = 0;
  bool dst = false;
  struct Track {
    uint32_t lsn, sectors;
    int start, frames;
    std::string title, artist;
  };
  std::vector<Track> tracks;
};

bool isSacd(File &file) {
  char id[8];
  return file.size() > 512ll * SECTOR && file.readAt(510ll * SECTOR, id, 8) && !memcmp(id, "SACDMTOC", 8);
}

static std::string utf8(const char *s, size_t max) {
  // Тексти SACD — ISO 8859-1 або ISO 646.
  std::string out;
  for (size_t i = 0; i < max && s[i]; i++) {
    const uint8_t c = s[i];
    if (c < 0x80) out += (char)c;
    else out += (char)(0xC0 | c >> 6), out += (char)(0x80 | (c & 0x3F));
  }
  return out;
}

static bool readArea(File &file, Area &area) {
  uint8_t master[SECTOR];
  if (!file.readAt(510ll * SECTOR, master, SECTOR)) return false;
  // Стерео — перше; якщо його немає, багатоканальна частина.
  for (int k = 0; k < 2; k++) {
    const uint32_t lsn = be32(master + (k ? 72 : 64));
    const int size = be16(master + (k ? 86 : 84));
    if (!lsn || !size || size > 512 || (int64_t)(lsn + size) * SECTOR > file.size()) continue;
    std::vector<uint8_t> toc((size_t)size * SECTOR);
    if (!file.readAt((int64_t)lsn * SECTOR, toc.data(), (int)toc.size())) continue;
    if (memcmp(toc.data(), "TWOCHTOC", 8) && memcmp(toc.data(), "MULCHTOC", 8)) continue;
    area = Area{};
    area.channels = toc[32];
    area.dst = (toc[21] & 0x0F) == 0;
    const int count = toc[69];
    if (area.channels < 1 || area.channels > 6 || !count) continue;
    area.tracks.resize(count);
    bool places = false, times = false;
    for (size_t at = SECTOR; at + SECTOR <= toc.size(); at += SECTOR) {
      const uint8_t *s = toc.data() + at;
      if (!memcmp(s, "SACDTRL1", 8)) {
        for (int i = 0; i < count; i++) area.tracks[i].lsn = be32(s + 8 + i * 4), area.tracks[i].sectors = be32(s + 8 + 255 * 4 + i * 4);
        places = true;
      } else if (!memcmp(s, "SACDTRL2", 8)) {
        for (int i = 0; i < count; i++) area.tracks[i].start = frameOf(s + 8 + i * 4), area.tracks[i].frames = frameOf(s + 8 + 255 * 4 + i * 4);
        times = true;
      } else if (!memcmp(s, "SACDTTxt", 8)) {
        for (int i = 0; i < count; i++) {
          size_t p = at + be16(s + 8 + i * 2);
          if (p == at || p + 4 > toc.size()) continue;
          int amount = toc[p];
          p += 4;
          for (; amount > 0 && p + 2 < toc.size(); amount--) {
            const int type = toc[p];
            p += 2;
            const std::string text = utf8((const char *)&toc[p], toc.size() - p);
            if (type == 1 && area.tracks[i].title.empty()) area.tracks[i].title = text;
            if (type == 2 && area.tracks[i].artist.empty()) area.tracks[i].artist = text;
            while (p < toc.size() && toc[p]) p++;
            while (p < toc.size() && !toc[p]) p++;
          }
        }
      }
    }
    if (places && times) return true;
  }
  return false;
}

class SacdSource : public DsdSource {
public:
  std::unique_ptr<File> disc;
  Area area;
  Area::Track track;
  int open(int dsd) {
    const int e = start(2822400, area.channels, (int64_t)track.frames * FRAME, dsd, "sacd_iso");
    if (e) return e;
    if (area.dst && track.frames) info.bitrate_kbps = (int)((int64_t)track.sectors * SECTOR * 8 * 75 / track.frames / 1000);
    info.subsongs = (int)area.tracks.size();
    seekBytes(0);
    return 0;
  }

protected:
  /** Байтів на канал у кадрі 1/75 с. */
  static const int FRAME = 4704;
  /** Наступний цілий кадр треку. */
  bool bytes(Bytes &out) override {
    while (!stop) {
      if (queue_.empty()) {
        if (sector_ < track.lsn + track.sectors && load(sector_)) {
          sector_++;
          continue;
        }
        // Останній кадр закінчується разом із доріжкою.
        if (frame_.empty() || flushed_) return false;
        flushed_ = true;
        if (give(out)) return true;
        continue;
      }
      Piece piece = std::move(queue_.front());
      queue_.erase(queue_.begin());
      if (!piece.start) {
        if (!frame_.empty()) frame_.insert(frame_.end(), piece.data.begin(), piece.data.end());
        continue;
      }
      const bool got = !frame_.empty() && give(out);
      frame_ = std::move(piece.data);
      time_ = piece.time;
      if (got) return true;
    }
    return false;
  }
  int64_t seekBytes(int64_t at) override {
    const int want = track.start + (int)std::min<int64_t>(track.frames, at / FRAME);
    // Часові мітки зростають: двійковий пошук сектора.
    uint32_t lo = track.lsn, hi = track.lsn + track.sectors;
    while (hi - lo > 8) {
      const uint32_t mid = lo + (hi - lo) / 2;
      int t = -1;
      for (uint32_t s = mid; s < hi && t < 0; s++) t = timeAt(s);
      if (t < 0 || t >= want) hi = mid;
      else lo = mid;
    }
    sector_ = lo > track.lsn + 16 ? lo - 16 : track.lsn;
    queue_.clear();
    frame_.clear();
    flushed_ = false;
    from_ = want;
    return (int64_t)(want - track.start) * FRAME;
  }

private:
  struct Piece {
    bool start;
    int time;
    Bytes data;
  };
  bool give(Bytes &out) {
    const Bytes f = std::move(frame_);
    frame_.clear();
    if (time_ >= 0 && (time_ < from_ || time_ >= track.start + track.frames)) return false;
    out.assign((size_t)FRAME * area.channels, 0x69);
    if (!area.dst) std::copy_n(f.begin(), std::min(f.size(), out.size()), out.begin());
    else if (!Dst(area.channels, FRAME).decode(f.data(), f.size(), out.data())) std::fill(out.begin(), out.end(), 0x69);
    return true;
  }
  bool parse(uint32_t sector, std::vector<Piece> *out, int *first) {
    uint8_t b[SECTOR];
    if (!disc->readAt((int64_t)sector * SECTOR, b, SECTOR)) return false;
    const bool dst = b[0] & 1;
    const int frames = b[0] >> 2 & 7, packets = b[0] >> 5;
    size_t at = 1;
    struct { bool start; int type, size; } pk[8];
    for (int i = 0; i < packets; i++, at += 2) pk[i] = {(bool)(b[at] >> 7), b[at] >> 3 & 7, (b[at] & 7) << 8 | b[at + 1]};
    int times[8];
    for (int i = 0; i < frames; i++, at += dst ? 4 : 3) times[i] = frameOf(b + at);
    if (first) *first = frames ? times[0] : -1;
    if (!out) return true;
    int f = 0;
    for (int i = 0; i < packets && at < SECTOR; i++) {
      const size_t n = std::min<size_t>(pk[i].size, SECTOR - at);
      if (pk[i].type == 2) {
        const bool s = pk[i].start;
        out->push_back({s, s && f < frames ? times[f] : -1, std::vector<uint8_t>(b + at, b + at + n)});
        if (s) f++;
      }
      at += n;
    }
    return true;
  }
  bool load(uint32_t sector) { return parse(sector, &queue_, nullptr); }
  int timeAt(uint32_t sector) {
    int t = -1;
    return parse(sector, nullptr, &t) ? t : -1;
  }
  std::vector<Piece> queue_;
  Bytes frame_;
  uint32_t sector_ = 0;
  int time_ = -1, from_ = 0;
  bool flushed_ = false;
};

AkSource *openSacd(std::unique_ptr<File> &file, const AkOptions &o, int *error) {
  auto s = std::make_unique<SacdSource>();
  if (!readArea(*file, s->area)) {
    *error = AK_ERR_FORMAT;
    return nullptr;
  }
  s->track = s->area.tracks[std::min<size_t>(std::max(0, o.subsong), s->area.tracks.size() - 1)];
  s->disc = std::move(file);
  *error = s->open(o.dsd);
  return *error ? nullptr : s.release();
}
std::vector<NamedTrack> sacdTracks(File &file) {
  std::vector<NamedTrack> out;
  Area a;
  if (readArea(file, a))
    for (auto &t : a.tracks) out.push_back({t.title, t.artist, 0, t.frames / 75.0});
  return out;
}
