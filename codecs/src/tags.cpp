/** Теги: ID3v1/v2, Vorbis comment, APEv2, MP4, RIFF INFO — читання й запис; Matroska і CAF — лише читання. */
#include "source.h"
#include <algorithm>
#include <functional>
#include <map>
#include <unistd.h>
#include <zlib.h>

uint32_t oggCrc(const Bytes &b) {
  uint32_t c = 0;
  for (size_t i = 0; i < b.size(); i++) {
    c ^= (uint32_t)(i >= 22 && i < 26 ? 0 : b[i]) << 24;
    for (int k = 0; k < 8; k++) c = c & 0x80000000u ? c << 1 ^ 0x04C11DB7u : c << 1;
  }
  return c;
}

namespace {
using Field = std::pair<std::string, std::string>; // КЛЮЧ, значення (кілька — через «; »)
struct Tag {
  std::vector<Field> fields;
  Bytes cover;
  bool frontCover = false;
  void add(const std::string &key, const std::string &value) {
    if (key.empty() || value.empty()) return;
    for (auto &f : fields)
      if (f.first == key) return void(f.second += "; " + value);
    fields.push_back({key, value});
  }
  /** Поля з менш важливого джерела — лише яких іще немає. */
  void merge(const Tag &o) {
    for (auto &f : o.fields)
      if (std::none_of(fields.begin(), fields.end(), [&](const Field &x) { return x.first == f.first; })) fields.push_back(f);
    if (cover.empty()) cover = o.cover;
  }
  void picture(const uint8_t *p, size_t n, bool front) {
    if (n > 8 && (cover.empty() || (front && !frontCover))) cover.assign(p, p + n), frontCover = front;
  }
};
/** Що змінити: порожнє значення — прибрати. */
struct Change {
  std::vector<Field> set;
  bool touchCover = false;
  Bytes cover;
  bool has(const std::string &key) const { return std::any_of(set.begin(), set.end(), [&](const Field &f) { return f.first == key; }); }
};

std::string upper(std::string s) {
  for (char &c : s)
    if (c >= 'a' && c <= 'z') c = (char)(c - 32);
  return s;
}
/** Одна назва для того самого поля в різних форматах. */
std::string canonical(const std::string &key) {
  const std::string k = upper(key);
  static const std::map<std::string, std::string> alias = {{"ALBUM ARTIST", "ALBUMARTIST"}, {"ALBUM_ARTIST", "ALBUMARTIST"}, {"TRACK", "TRACKNUMBER"}, {"DISC", "DISCNUMBER"}, {"PART_NUMBER", "TRACKNUMBER"}, {"DATE_RELEASED", "DATE"}, {"DESCRIPTION", "COMMENT"}, {"UNSYNCEDLYRICS", "LYRICS"}, {"UNSYNCED LYRICS", "LYRICS"}};
  const auto i = alias.find(k);
  return i == alias.end() ? k : i->second;
}
void utf8(std::string &out, uint32_t u) {
  if (u < 0x80) out += (char)u;
  else if (u < 0x800) out += (char)(0xC0 | u >> 6), out += (char)(0x80 | (u & 63));
  else if (u < 0x10000) out += (char)(0xE0 | u >> 12), out += (char)(0x80 | (u >> 6 & 63)), out += (char)(0x80 | (u & 63));
  else out += (char)(0xF0 | u >> 18), out += (char)(0x80 | (u >> 12 & 63)), out += (char)(0x80 | (u >> 6 & 63)), out += (char)(0x80 | (u & 63));
}
/** Байти невідомого кодування не мають зламати JSON: старі теги Windows-1251 чи Latin-1 розбирає TypeScript, тож байт лишаємо як символ U+0080…00FF. */
std::string clean(const std::string &s) {
  std::string out;
  for (size_t i = 0; i < s.size() && s[i];) {
    const uint8_t c = (uint8_t)s[i];
    const int n = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : c >= 0xF0 && c < 0xF5 ? 4 : 0;
    bool ok = n > 0 && i + n <= s.size();
    for (int k = 1; k < n && ok; k++) ok = ((uint8_t)s[i + k] & 0xC0) == 0x80;
    if (ok) out.append(s, i, n), i += n;
    else utf8(out, c), i++;
  }
  return out;
}
std::string latin(const uint8_t *p, size_t n) {
  std::string s;
  for (size_t i = 0; i < n && p[i]; i++) utf8(s, p[i]);
  while (!s.empty() && s.back() == ' ') s.pop_back();
  return s;
}
std::vector<std::string> split(const std::string &s) {
  std::vector<std::string> out;
  size_t at = 0;
  for (size_t i; (i = s.find("; ", at)) != std::string::npos; at = i + 2) out.push_back(s.substr(at, i - at));
  out.push_back(s.substr(at));
  return out;
}
bool whole(const std::string &key) { return key == "LYRICS" || key == "COMMENT" || key == "CUESHEET"; }
std::vector<std::string> values(const Field &f) { return whole(f.first) ? std::vector<std::string>{f.second} : split(f.second); }
void put(Bytes &b, const std::string &s) { b.insert(b.end(), s.begin(), s.end()); }
void put(Bytes &b, const Bytes &s) { b.insert(b.end(), s.begin(), s.end()); }
void putBe(Bytes &b, uint64_t v, int n) {
  while (n--) b.push_back((uint8_t)(v >> (n * 8)));
}
void putLe(Bytes &b, uint64_t v, int n) {
  for (int i = 0; i < n; i++) b.push_back((uint8_t)(v >> (i * 8)));
}
void edit(File &f, int64_t at, const Bytes &b) { f.writeAt(at, b.data(), b.size()); }

const char *GENRES =
    "Blues|Classic Rock|Country|Dance|Disco|Funk|Grunge|Hip-Hop|Jazz|Metal|New Age|Oldies|Other|Pop|R&B|Rap|Reggae|Rock|Techno|Industrial|Alternative|Ska|Death Metal|Pranks|Soundtrack|Euro-Techno|Ambient|Trip-Hop|Vocal|Jazz+Funk|Fusion|Trance|Classical|Instrumental|Acid|House|Game|Sound Clip|Gospel|Noise|Alternative Rock|Bass|Soul|Punk|Space|Meditative|Instrumental Pop|Instrumental Rock|Ethnic|Gothic|Darkwave|Techno-Industrial|Electronic|Pop-Folk|Eurodance|Dream|Southern Rock|Comedy|Cult|Gangsta|Top 40|Christian Rap|Pop/Funk|Jungle|Native American|Cabaret|New Wave|Psychedelic|Rave|Showtunes|Trailer|Lo-Fi|Tribal|Acid Punk|Acid Jazz|Polka|Retro|Musical|Rock & Roll|Hard Rock|Folk|Folk-Rock|National Folk|Swing|Fast Fusion|Bebop|Latin|Revival|Celtic|Bluegrass|Avantgarde|Gothic Rock|Progressive Rock|Psychedelic Rock|Symphonic Rock|Slow Rock|Big Band|Chorus|Easy Listening|Acoustic|Humour|Speech|Chanson|Opera|Chamber Music|Sonata|Symphony|Booty Bass|Primus|Porn Groove|Satire|Slow Jam|Club|Tango|Samba|Folklore|Ballad|Power Ballad|Rhythmic Soul|Freestyle|Duet|Punk Rock|Drum Solo|A Cappella|Euro-House|Dance Hall|Goa|Drum & Bass|Club-House|Hardcore|Terror|Indie|BritPop|Afro-Punk|Polsk Punk|Beat|Christian Gangsta Rap|Heavy Metal|Black Metal|Crossover|Contemporary Christian|Christian Rock|Merengue|Salsa|Thrash Metal|Anime|Jpop|Synthpop";
std::string genre(int n) {
  const char *p = GENRES;
  for (; n > 0; n--) {
    if (!(p = strchr(p, '|'))) return "";
    p++;
  }
  return n < 0 ? "" : std::string(p, strcspn(p, "|"));
}
std::string genreOf(const std::string &s) {
  size_t at = !s.empty() && s[0] == '(' ? 1 : 0, i = at;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') i++;
  if (i == at || i - at > 3 || (at ? i >= s.size() || s[i] != ')' : i != s.size())) return s;
  if (at && i + 1 < s.size()) return s.substr(i + 1);
  const std::string g = genre(atoi(s.c_str() + at));
  return g.empty() ? s : g;
}

// ── ID3v2 ───────────────────────────────────────────────────────────────────

struct Frame {
  std::string id;
  Bytes data;
};
const std::map<std::string, std::string> ID3 = {{"TIT2", "TITLE"}, {"TPE1", "ARTIST"}, {"TPE2", "ALBUMARTIST"}, {"TALB", "ALBUM"}, {"TCOM", "COMPOSER"}, {"TCON", "GENRE"}, {"TDRC", "DATE"}, {"TRCK", "TRACKNUMBER"}, {"TPOS", "DISCNUMBER"}, {"TDOR", "ORIGINALDATE"}, {"TBPM", "BPM"}, {"TSRC", "ISRC"}, {"TCMP", "COMPILATION"}, {"TPE3", "CONDUCTOR"}, {"TPE4", "REMIXER"}, {"TEXT", "LYRICIST"}, {"TPUB", "LABEL"}, {"TCOP", "COPYRIGHT"}, {"TIT1", "GROUPING"}, {"TIT3", "SUBTITLE"}, {"TKEY", "INITIALKEY"}, {"TMOO", "MOOD"}, {"TSOA", "ALBUMSORT"}, {"TSOP", "ARTISTSORT"}, {"TSOT", "TITLESORT"}, {"TSO2", "ALBUMARTISTSORT"}, {"TENC", "ENCODEDBY"}, {"TSSE", "ENCODING"}, {"TLAN", "LANGUAGE"}};
const std::map<std::string, std::string> OLD = {{"TT1", "TIT1"}, {"TT2", "TIT2"}, {"TT3", "TIT3"}, {"TP1", "TPE1"}, {"TP2", "TPE2"}, {"TP3", "TPE3"}, {"TP4", "TPE4"}, {"TAL", "TALB"}, {"TCM", "TCOM"}, {"TCO", "TCON"}, {"TYE", "TDRC"}, {"TRK", "TRCK"}, {"TPA", "TPOS"}, {"TOR", "TDOR"}, {"TBP", "TBPM"}, {"TRC", "TSRC"}, {"TCP", "TCMP"}, {"TXT", "TEXT"}, {"TPB", "TPUB"}, {"TCR", "TCOP"}, {"TKE", "TKEY"}, {"TEN", "TENC"}, {"TSS", "TSSE"}, {"TXX", "TXXX"}, {"COM", "COMM"}, {"ULT", "USLT"}, {"PIC", "APIC"}, {"UFI", "UFID"}, {"POP", "POPM"}, {"SLT", "SYLT"}, {"WXX", "WXXX"}, {"TS2", "TSO2"}, {"TSA", "TSOA"}, {"TSP", "TSOP"}, {"TST", "TSOT"}, {"TYER", "TDRC"}, {"TORY", "TDOR"}};

size_t syncsafe(const uint8_t *p) { return (size_t)(p[0] & 127) << 21 | (size_t)(p[1] & 127) << 14 | (size_t)(p[2] & 127) << 7 | (p[3] & 127); }
Bytes resync(const uint8_t *p, size_t n) {
  Bytes b;
  b.reserve(n);
  for (size_t i = 0; i < n; i++) {
    b.push_back(p[i]);
    if (p[i] == 0xFF && i + 1 < n && !p[i + 1]) i++;
  }
  return b;
}
/** `size` — скільки займає тег у файлі. */
std::vector<Frame> readId3(File &f, int64_t at, int64_t limit, int64_t *size) {
  std::vector<Frame> out;
  uint8_t h[10];
  *size = 0;
  if (limit < 10 || !f.readAt(at, h, 10) || memcmp(h, "ID3", 3) || h[3] < 2 || h[3] > 4) return out;
  const int version = h[3];
  const size_t n = syncsafe(h + 6);
  *size = std::min<int64_t>(limit, 10 + (int64_t)n + (h[5] & 0x10 ? 10 : 0));
  Bytes b = f.part(at + 10, std::min<int64_t>((int64_t)n, limit - 10), 256 << 20);
  if (h[5] & 0x80 && version < 4) b = resync(b.data(), b.size());
  size_t p = 0;
  if (h[5] & 0x40 && version > 2 && b.size() >= 4) p = version == 4 ? syncsafe(b.data()) : be32(b.data()) + 4;
  const size_t head = version == 2 ? 6 : 10, idLen = version == 2 ? 3 : 4;
  while (p + head <= b.size() && b[p]) {
    std::string id((const char *)&b[p], idLen);
    size_t len = version == 2 ? be24(&b[p + 3]) : version == 3 ? be32(&b[p + 4]) : syncsafe(&b[p + 4]);
    // iTunes колись писав у 2.4 звичайні довжини.
    if (version == 4 && len > 127) {
      const size_t plain = be32(&b[p + 4]);
      auto good = [&](size_t l) { const size_t q = p + 10 + l; return q == b.size() || (q + 4 <= b.size() && (!b[q] || (b[q] >= 'A' && b[q] <= 'Z' && b[q + 3] >= '0' && b[q + 3] <= 'Z'))); };
      if (!good(len) && good(plain)) len = plain;
    }
    const int flags = version == 2 ? 0 : b[p + 9];
    p += head;
    if (len > b.size() - p) break;
    const uint8_t *d = &b[p];
    size_t left = len;
    p += len;
    if (!len) continue;
    if (version == 2 || version == 3) {
      const auto i = OLD.find(id);
      if (i != OLD.end()) id = i->second;
      else if (version == 2) continue;
      if (id == "TDAT" || id == "TIME" || id == "TRDA" || id == "TSIZ") continue;
    }
    bool packed = false;
    size_t full = 0;
    Bytes data;
    if (version == 3) {
      if (flags & 0x40) continue;
      if (flags & 0x80 && left > 4) packed = true, full = be32(d), d += 4, left -= 4;
      if (flags & 0x20 && left) d++, left--;
    } else if (version == 4) {
      if (flags & 0x04) continue;
      if (flags & 0x40 && left) d++, left--;
      if (flags & 0x01 && left > 4) full = syncsafe(d), d += 4, left -= 4;
      packed = flags & 0x08;
      if (flags & 0x02) data = resync(d, left);
    }
    if (data.empty()) data.assign(d, d + left);
    if (packed) {
      if (!full || full > 64 << 20) continue;
      Bytes z(full);
      uLongf got = full;
      if (uncompress(z.data(), &got, data.data(), data.size()) != Z_OK) continue;
      data.assign(z.begin(), z.begin() + (long)got);
    }
    if (version == 2 && id == "APIC" && data.size() > 5) {
      // Три літери формату → тип MIME.
      const std::string mime = data[1] == 'P' ? "image/png" : "image/jpeg";
      Bytes x = {data[0]};
      put(x, mime);
      x.push_back(0);
      x.insert(x.end(), data.begin() + 4, data.end());
      data = x;
    }
    out.push_back({id, std::move(data)});
  }
  return out;
}
/** Рядок ID3 до нуля; `p` стає за ним. */
std::string idText(const uint8_t *&p, const uint8_t *end, int encoding) {
  std::string s;
  if (encoding == 1 || encoding == 2) {
    bool big = encoding == 2;
    if (end - p >= 2 && ((p[0] == 0xFF && p[1] == 0xFE) || (p[0] == 0xFE && p[1] == 0xFF))) big = p[0] == 0xFE, p += 2;
    while (end - p >= 2) {
      uint32_t u = big ? be16(p) : le16(p);
      p += 2;
      if (!u) break;
      if (u >= 0xD800 && u < 0xDC00 && end - p >= 2) {
        const uint32_t v = big ? be16(p) : le16(p);
        if (v >= 0xDC00 && v < 0xE000) u = 0x10000 + ((u - 0xD800) << 10) + (v - 0xDC00), p += 2;
      }
      if (u >= 0xD800 && u < 0xE000) u = 0xFFFD;
      utf8(s, u);
    }
    return s;
  }
  const uint8_t *from = p;
  while (p < end && *p) p++;
  const std::string raw((const char *)from, p - from);
  if (p < end) p++;
  if (encoding == 3) return clean(raw);
  for (char c : raw) utf8(s, (uint8_t)c);
  return s;
}
std::string keyOf(const Frame &x) {
  const uint8_t *p = x.data.data(), *end = p + x.data.size();
  if (x.id == "TXXX" && p < end) {
    const int e = *p++;
    return canonical(idText(p, end, e));
  }
  if (x.id == "COMM") {
    if (x.data.size() < 5) return "";
    p += 4;
    const std::string about = idText(p, end, x.data[0]);
    // Службові коментарі iTunes: у назвах «iTun…» — не слова людини.
    return about.empty() ? "COMMENT" : upper("COMMENT:" + about);
  }
  if (x.id == "USLT") return "LYRICS";
  const auto i = ID3.find(x.id);
  return i == ID3.end() ? "" : i->second;
}
Tag tagOf(const std::vector<Frame> &frames) {
  Tag t;
  for (auto &x : frames) {
    const uint8_t *p = x.data.data(), *end = p + x.data.size();
    if (x.id == "APIC" && x.data.size() > 4) {
      const int e = *p++;
      while (p < end && *p) p++;
      if (end - p < 3) continue;
      p++;
      const bool front = *p++ == 3;
      idText(p, end, e);
      t.picture(p, end - p, front);
      continue;
    }
    std::string key = keyOf(x);
    if (key.empty() || p >= end) continue;
    if (key.rfind("COMMENT:", 0) == 0) {
      if (key.find("ITUN") != std::string::npos || key.find("ID3V1") != std::string::npos) continue;
      key = "COMMENT";
      if (std::any_of(t.fields.begin(), t.fields.end(), [](const Field &f) { return f.first == "COMMENT"; })) continue;
    }
    const int e = *p++;
    if (x.id == "COMM" || x.id == "USLT") {
      if (end - p < 3) continue;
      p += 3;
      idText(p, end, e);
      t.add(key, idText(p, end, e));
      continue;
    }
    if (x.id == "TXXX") idText(p, end, e);
    while (p < end) {
      const std::string v = idText(p, end, e);
      t.add(key, key == "GENRE" ? genreOf(v) : v);
    }
  }
  return t;
}
Bytes makeId3(std::vector<Frame> frames, const Change &c, size_t room) {
  frames.erase(std::remove_if(frames.begin(), frames.end(), [&](const Frame &x) { return (x.id == "APIC" && c.touchCover) || c.has(keyOf(x)); }), frames.end());
  for (auto &f : c.set) {
    if (f.second.empty()) continue;
    Frame x;
    x.data = {3};
    if (f.first == "COMMENT" || f.first == "LYRICS") {
      x.id = f.first == "COMMENT" ? "COMM" : "USLT";
      put(x.data, "und");
      x.data.push_back(0);
      put(x.data, f.second);
    } else {
      for (auto &[id, key] : ID3)
        if (key == f.first) x.id = id;
      if (x.id.empty()) x.id = "TXXX", put(x.data, f.first), x.data.push_back(0);
      const auto v = values(f);
      for (size_t i = 0; i < v.size(); i++) {
        if (i) x.data.push_back(0);
        put(x.data, v[i]);
      }
    }
    frames.push_back(std::move(x));
  }
  if (!c.cover.empty()) {
    Frame x{"APIC", {3}};
    put(x.data, c.cover[0] == 0x89 ? "image/png" : "image/jpeg");
    x.data.insert(x.data.end(), {0, 3, 0});
    put(x.data, c.cover);
    frames.push_back(std::move(x));
  }
  Bytes body;
  auto safe = [&](Bytes &b, size_t n) { for (int k = 3; k >= 0; k--) b.push_back((uint8_t)(n >> (7 * k) & 127)); };
  for (auto &x : frames) {
    if (x.data.empty()) continue;
    put(body, x.id);
    safe(body, x.data.size());
    putBe(body, 0, 2);
    put(body, x.data);
  }
  if (body.empty() && !room) return {};
  // Запас: наступна зміна тегів не зсуватиме весь файл.
  const size_t want = body.size() + 10 <= room && room < body.size() + (1 << 20) ? room - 10 : room ? body.size() + 2048 : body.size();
  Bytes out = {'I', 'D', '3', 4, 0, 0};
  safe(out, want);
  put(out, body);
  out.resize(want + 10, 0);
  return out;
}

Tag readId3v1(File &f) {
  Tag t;
  uint8_t b[128];
  if (f.size() < 128 || !f.readAt(f.size() - 128, b, 128) || memcmp(b, "TAG", 3)) return t;
  t.add("TITLE", latin(b + 3, 30));
  t.add("ARTIST", latin(b + 33, 30));
  t.add("ALBUM", latin(b + 63, 30));
  t.add("DATE", latin(b + 93, 4));
  t.add("COMMENT", latin(b + 97, 30));
  if (!b[125] && b[126]) t.add("TRACKNUMBER", std::to_string(b[126]));
  if (b[127] < 255) t.add("GENRE", genre(b[127]));
  return t;
}

// ── APEv2 ───────────────────────────────────────────────────────────────────

struct Ape {
  int64_t at = 0, size = 0; // де лежить
  struct Item {
    std::string key;
    uint32_t flags;
    Bytes data;
  };
  std::vector<Item> items;
};
std::string apeKey(const std::string &k) {
  const std::string u = canonical(k);
  return u == "YEAR" ? "DATE" : u;
}
Ape readApe(File &f) {
  Ape a;
  uint8_t h[32];
  int64_t end = f.size();
  if (end >= 128 && f.readAt(end - 128, h, 3) && !memcmp(h, "TAG", 3)) end -= 128;
  a.at = end;
  if (end < 32 || !f.readAt(end - 32, h, 32) || memcmp(h, "APETAGEX", 8)) return a;
  const int64_t size = le32(h + 12);
  if (size < 32 || size > end) return a;
  const int64_t body = end - size;
  a.at = body - (le32(h + 20) & 0x80000000u && body >= 32 ? 32 : 0);
  a.size = end - a.at;
  const Bytes b = f.part(body, size - 32, 256 << 20);
  size_t p = 0;
  for (uint32_t n = le32(h + 16); n && p + 9 < b.size(); n--) {
    const uint32_t len = le32(&b[p]), flags = le32(&b[p + 4]);
    p += 8;
    const size_t k = p;
    while (p < b.size() && b[p]) p++;
    if (p >= b.size() || len > b.size() - p - 1) break;
    a.items.push_back({std::string((const char *)&b[k], p - k), flags, Bytes(b.begin() + (long)p + 1, b.begin() + (long)(p + 1 + len))});
    p += 1 + len;
  }
  return a;
}
Tag tagOf(const Ape &a) {
  Tag t;
  for (auto &i : a.items) {
    const std::string k = upper(i.key);
    if (k.rfind("COVER ART", 0) == 0) {
      const auto z = std::find(i.data.begin(), i.data.end(), 0);
      if (z != i.data.end()) t.picture(&*z + 1, (size_t)(i.data.end() - z) - 1, k.find("FRONT") != std::string::npos);
      continue;
    }
    if (i.flags & 6) continue;
    for (size_t p = 0; p < i.data.size();) {
      const auto z = std::find(i.data.begin() + (long)p, i.data.end(), 0);
      t.add(apeKey(i.key), clean(std::string(i.data.begin() + (long)p, z)));
      p = (size_t)(z - i.data.begin()) + 1;
    }
  }
  return t;
}
bool writeApe(File &f, const Change &c) {
  Ape a = readApe(f);
  a.items.erase(std::remove_if(a.items.begin(), a.items.end(), [&](const Ape::Item &i) { return c.has(apeKey(i.key)) || (c.touchCover && upper(i.key).rfind("COVER ART", 0) == 0); }), a.items.end());
  static const std::map<std::string, std::string> names = {{"TITLE", "Title"}, {"ARTIST", "Artist"}, {"ALBUMARTIST", "Album Artist"}, {"ALBUM", "Album"}, {"COMPOSER", "Composer"}, {"GENRE", "Genre"}, {"COMMENT", "Comment"}, {"DATE", "Year"}, {"TRACKNUMBER", "Track"}, {"DISCNUMBER", "Disc"}, {"LYRICS", "Lyrics"}, {"CUESHEET", "Cuesheet"}};
  for (auto &s : c.set) {
    if (s.second.empty()) continue;
    const auto n = names.find(s.first);
    Ape::Item i{n == names.end() ? s.first : n->second, 0, {}};
    const auto v = values(s);
    for (size_t k = 0; k < v.size(); k++) {
      if (k) i.data.push_back(0);
      put(i.data, v[k]);
    }
    a.items.push_back(std::move(i));
  }
  if (!c.cover.empty()) {
    Ape::Item i{"Cover Art (Front)", 2, {}};
    put(i.data, c.cover[0] == 0x89 ? "cover.png" : "cover.jpg");
    i.data.push_back(0);
    put(i.data, c.cover);
    a.items.push_back(std::move(i));
  }
  Bytes body;
  for (auto &i : a.items) {
    putLe(body, i.data.size(), 4);
    putLe(body, i.flags, 4);
    put(body, i.key);
    body.push_back(0);
    put(body, i.data);
  }
  Bytes out;
  auto mark = [&](uint32_t flags) {
    put(out, "APETAGEX");
    putLe(out, 2000, 4);
    putLe(out, body.size() + 32, 4);
    putLe(out, a.items.size(), 4);
    putLe(out, flags, 4);
    putLe(out, 0, 8);
  };
  if (!a.items.empty()) mark(0xA0000000u), put(out, body), mark(0x80000000u);
  // Старий ID3v1 суперечив би новому тегу.
  return f.splice(a.at, f.size() - a.at, out);
}

// ── Vorbis comment ──────────────────────────────────────────────────────────

Bytes base64(const std::string &s) {
  Bytes out;
  uint32_t v = 0;
  int n = 0;
  for (unsigned char c : s) {
    const int d = c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 71 : c >= '0' && c <= '9' ? c + 4 : c == '+' ? 62 : c == '/' ? 63 : -1;
    if (d < 0) continue;
    v = v << 6 | (uint32_t)d;
    if ((n += 6) >= 8) out.push_back((uint8_t)(v >> (n -= 8)));
  }
  return out;
}
std::string base64(const Bytes &b) {
  static const char *A = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string s;
  for (size_t i = 0; i < b.size(); i += 3) {
    const uint32_t v = (uint32_t)b[i] << 16 | (i + 1 < b.size() ? b[i + 1] : 0) << 8 | (i + 2 < b.size() ? b[i + 2] : 0);
    s += A[v >> 18];
    s += A[v >> 12 & 63];
    s += i + 1 < b.size() ? A[v >> 6 & 63] : '=';
    s += i + 2 < b.size() ? A[v & 63] : '=';
  }
  return s;
}
void flacPicture(const Bytes &b, Tag &t) {
  if (b.size() < 32) return;
  size_t p = 4;
  for (int k = 0; k < 2; k++) {
    const size_t n = p + 4 <= b.size() ? be32(&b[p]) : b.size();
    if (n > b.size() - p - 4) return;
    p += 4 + n;
  }
  p += 16;
  if (p + 4 > b.size()) return;
  t.picture(&b[p + 4], std::min<size_t>(be32(&b[p]), b.size() - p - 4), be32(&b[0]) == 3);
}
Bytes makePicture(const Bytes &cover) {
  const bool png = cover[0] == 0x89;
  uint32_t w = 0, h = 0;
  if (png && cover.size() > 24) w = be32(&cover[16]), h = be32(&cover[20]);
  for (size_t i = 2; !png && i + 9 < cover.size() && cover[i] == 0xFF; i += 2 + be16(&cover[i + 2]))
    if (cover[i + 1] >= 0xC0 && cover[i + 1] <= 0xCF && cover[i + 1] != 0xC4 && cover[i + 1] != 0xC8 && cover[i + 1] != 0xCC) {
      h = be16(&cover[i + 5]);
      w = be16(&cover[i + 7]);
      break;
    }
  const std::string mime = png ? "image/png" : "image/jpeg";
  Bytes b;
  putBe(b, 3, 4);
  putBe(b, mime.size(), 4);
  put(b, mime);
  putBe(b, 0, 4);
  putBe(b, w, 4);
  putBe(b, h, 4);
  putBe(b, 24, 4);
  putBe(b, 0, 4);
  putBe(b, cover.size(), 4);
  put(b, cover);
  return b;
}
struct Comments {
  std::string vendor;
  std::vector<Field> items; // ключ, як у файлі
  bool read(const uint8_t *p, size_t n) {
    if (n < 8) return false;
    size_t len = le32(p);
    if (len > n - 8) return false;
    vendor.assign((const char *)p + 4, len);
    size_t at = 4 + len;
    for (uint32_t k = le32(p + at), i = (at += 4, 0); i < k && at + 4 <= n; i++) {
      len = le32(p + at);
      at += 4;
      if (len > n - at) break;
      const std::string s((const char *)p + at, len);
      at += len;
      const size_t eq = s.find('=');
      if (eq != std::string::npos) items.push_back({s.substr(0, eq), s.substr(eq + 1)});
    }
    return true;
  }
  void to(Tag &t) const {
    for (auto &i : items) {
      const std::string k = upper(i.first);
      if (k == "METADATA_BLOCK_PICTURE") flacPicture(base64(i.second), t);
      else if (k == "COVERART") {
        const Bytes b = base64(i.second);
        t.picture(b.data(), b.size(), false);
      } else if (canonical(k) == "LYRICS" || canonical(k) == "COMMENT") {
        // «DESCRIPTION» поруч із «COMMENT» не дублюємо.
        Tag one;
        one.add(canonical(k), clean(i.second));
        t.merge(one);
      } else t.add(canonical(k), clean(i.second));
    }
  }
  void apply(const Change &c, bool pictures) {
    items.erase(std::remove_if(items.begin(), items.end(), [&](const Field &i) { const std::string k = upper(i.first); return c.has(canonical(k)) || (c.touchCover && (k == "METADATA_BLOCK_PICTURE" || k == "COVERART")); }), items.end());
    for (auto &s : c.set)
      if (!s.second.empty())
        for (auto &v : values(s)) items.push_back({s.first, v});
    if (pictures && !c.cover.empty()) items.push_back({"METADATA_BLOCK_PICTURE", base64(makePicture(c.cover))});
  }
  Bytes make() const {
    Bytes b;
    putLe(b, vendor.size(), 4);
    put(b, vendor);
    putLe(b, items.size(), 4);
    for (auto &i : items) {
      putLe(b, i.first.size() + 1 + i.second.size(), 4);
      put(b, i.first);
      b.push_back('=');
      put(b, i.second);
    }
    return b;
  }
};

struct FlacBlocks {
  int64_t start = 0, end = 0;
  std::vector<std::pair<int, Bytes>> blocks;
  explicit FlacBlocks(File &f) {
    start = end = afterId3(f) + 4;
    uint8_t h[4];
    for (bool last = false; !last && f.readAt(end, h, 4);) {
      last = h[0] & 0x80;
      const int64_t n = be24(h + 1);
      if (n > f.size() - end - 4) break;
      blocks.push_back({h[0] & 127, f.part(end + 4, n)});
      end += 4 + n;
    }
  }
};
Tag readFlac(File &f) {
  Tag t;
  for (auto &[type, b] : FlacBlocks(f).blocks) {
    Comments c;
    if (type == 4 && c.read(b.data(), b.size())) c.to(t);
    if (type == 6) flacPicture(b, t);
  }
  return t;
}
bool writeFlac(File &f, const Change &c) {
  FlacBlocks x(f);
  if (x.blocks.empty() || x.blocks[0].first != 0) return false;
  Comments v;
  v.vendor = "do1ob";
  for (auto &[type, b] : x.blocks)
    if (type == 4) v.read(b.data(), b.size());
  v.apply(c, false);
  x.blocks.erase(std::remove_if(x.blocks.begin(), x.blocks.end(), [&](const auto &b) { return b.first == 4 || b.first == 1 || (b.first == 6 && c.touchCover); }), x.blocks.end());
  x.blocks.insert(x.blocks.begin() + 1, {4, v.make()});
  if (!c.cover.empty()) x.blocks.push_back({6, makePicture(c.cover)});
  int64_t need = 4;
  for (auto &[type, b] : x.blocks) {
    if (b.size() >= 1 << 24) return false;
    need += 4 + (int64_t)b.size();
  }
  // Запас: якщо влізло в старе місце — музику не зсуваємо.
  const int64_t have = x.end - x.start, pad = have >= need && have - need < 1 << 20 ? have - need : 4096;
  x.blocks.push_back({1, Bytes((size_t)pad)});
  Bytes out;
  for (size_t i = 0; i < x.blocks.size(); i++) {
    out.push_back((uint8_t)(x.blocks[i].first | (i + 1 == x.blocks.size() ? 0x80 : 0)));
    putBe(out, x.blocks[i].second.size(), 3);
    put(out, x.blocks[i].second);
  }
  return f.splice(x.start, have, out);
}

/** Заголовки потоку Ogg: пакети й де кінчаються їхні сторінки. */
struct OggHead {
  bool ok = false, opus = false, flac = false;
  uint32_t serial = 0, pages = 0;
  int64_t start = 0, end = 0; // сторінки після першої
  std::vector<Bytes> packets; // другий і далі
  explicit OggHead(File &f) {
    int64_t at = 0;
    Bytes cur;
    size_t need = 1;
    for (int n = 0; n < 4096; n++) {
      uint8_t h[27 + 255];
      if (!f.readAt(at, h, 27) || !is(h, "OggS") || !f.readAt(at + 27, h + 27, h[26])) return;
      int64_t size = 0;
      for (int i = 0; i < h[26]; i++) size += h[27 + i];
      const Bytes b = f.part(at + 27 + h[26], size);
      if (!n) {
        serial = le32(h + 14);
        opus = b.size() > 8 && !memcmp(b.data(), "OpusHead", 8);
        flac = b.size() > 13 && !memcmp(b.data(), "\x7F" "FLAC", 5);
        if (!opus && !flac && !(b.size() > 7 && !memcmp(b.data(), "\x01vorbis", 7))) return;
        need = opus ? 1 : flac ? be16(&b[7]) : 2;
        if (flac && !need) need = 1 << 16;
        start = at + 27 + h[26] + size;
      } else if (le32(h + 14) == serial) {
        // Кілька потоків упереміш правити не беремося.
        if (flac && need == 1 << 16 && le64(h + 6)) { ok = !packets.empty(); return; }
        size_t o = 0;
        for (int i = 0; i < h[26]; i++) {
          cur.insert(cur.end(), b.begin() + (long)o, b.begin() + (long)(o + h[27 + i]));
          o += h[27 + i];
          if (h[27 + i] < 255) packets.push_back(std::move(cur)), cur.clear();
        }
        pages++;
        end = at + 27 + h[26] + size;
        if (packets.size() >= need && cur.empty()) { ok = packets.size() == need; return; }
        if (flac && !packets.empty() && packets.back().size() && packets.back()[0] & 0x80 && cur.empty()) { ok = true; return; }
      } else return;
      at += 27 + h[26] + size;
    }
  }
  size_t skip() const { return opus ? 8 : flac ? 4 : 7; }
};
Tag readOgg(File &f) {
  Tag t;
  const OggHead o(f);
  if (o.packets.empty()) return t;
  Comments c;
  const Bytes &b = o.packets[0];
  if (b.size() > o.skip() && c.read(&b[o.skip()], b.size() - o.skip())) c.to(t);
  if (o.flac)
    for (auto &p : o.packets)
      if (p.size() > 4 && (p[0] & 127) == 6) flacPicture(Bytes(p.begin() + 4, p.end()), t);
  return t;
}
bool writeOgg(File &f, const Change &c) {
  OggHead o(f);
  if (!o.ok || o.packets.empty()) return false;
  const Bytes old = o.packets[0];
  if (old.size() <= o.skip()) return false;
  Comments v;
  if (!v.read(&old[o.skip()], old.size() - o.skip())) return false;
  v.apply(c, true);
  const Bytes body = v.make();
  Bytes b(old.begin(), old.begin() + (long)o.skip());
  if (o.flac) b[1] = (uint8_t)(body.size() >> 16), b[2] = (uint8_t)(body.size() >> 8), b[3] = (uint8_t)body.size();
  put(b, body);
  if (!o.opus && !o.flac) b.push_back(1);
  o.packets[0] = b;
  // Сторінки наново: пакети підряд, по 255 відтинків.
  Bytes lace, data, out;
  for (auto &p : o.packets) {
    lace.insert(lace.end(), p.size() / 255, 255);
    lace.push_back((uint8_t)(p.size() % 255));
    put(data, p);
  }
  uint32_t seq = 1;
  for (size_t i = 0, d = 0; i < lace.size();) {
    const size_t n = std::min<size_t>(255, lace.size() - i);
    size_t size = 0;
    bool ends = false;
    for (size_t k = 0; k < n; k++) size += lace[i + k], ends |= lace[i + k] < 255;
    Bytes p = {'O', 'g', 'g', 'S', 0, (uint8_t)(i && lace[i - 1] == 255 ? 1 : 0)};
    putLe(p, ends ? 0 : UINT64_MAX, 8);
    putLe(p, o.serial, 4);
    putLe(p, seq++, 4);
    putLe(p, 0, 4);
    p.push_back((uint8_t)n);
    p.insert(p.end(), lace.begin() + (long)i, lace.begin() + (long)(i + n));
    p.insert(p.end(), data.begin() + (long)d, data.begin() + (long)(d + size));
    const uint32_t crc = oggCrc(p);
    for (int k = 0; k < 4; k++) p[22 + k] = (uint8_t)(crc >> (k * 8));
    put(out, p);
    i += n;
    d += size;
  }
  const uint32_t pages = seq - 1;
  if (!f.splice(o.start, o.end - o.start, out)) return false;
  if (pages == o.pages) return true;
  // Кількість сторінок змінилася: решті — нові номери й контрольні суми.
  uint8_t h[27 + 255];
  for (int64_t at = o.start + (int64_t)out.size(); f.readAt(at, h, 27) && is(h, "OggS") && f.readAt(at + 27, h + 27, h[26]);) {
    int64_t size = 27 + h[26];
    for (int i = 0; i < h[26]; i++) size += h[27 + i];
    if (le32(h + 14) == o.serial) {
      Bytes p = f.part(at, size);
      if (p.empty()) break;
      const uint32_t n = le32(&p[18]) - o.pages + pages;
      for (int k = 0; k < 4; k++) p[18 + k] = (uint8_t)(n >> (k * 8));
      const uint32_t crc = oggCrc(p);
      for (int k = 0; k < 4; k++) p[22 + k] = (uint8_t)(crc >> (k * 8));
      if (!f.writeAt(at + 18, &p[18], 8)) return false;
    }
    at += size;
  }
  return true;
}

// ── MP4 ─────────────────────────────────────────────────────────────────────

struct Atom {
  std::string type;
  int64_t at = 0, head = 8, size = 0;
  int64_t body() const { return at + head; }
  int64_t end() const { return at + size; }
};
std::vector<Atom> atoms(File &f, int64_t from, int64_t to) {
  std::vector<Atom> out;
  uint8_t h[16];
  while (from + 8 <= to && f.readAt(from, h, 8)) {
    Atom a{std::string((const char *)h + 4, 4), from, 8, be32(h)};
    if (a.size == 1 && f.readAt(from, h, 16)) a.size = (int64_t)be64(h + 8), a.head = 16;
    if (!a.size) a.size = to - from;
    if (a.size < a.head || a.size > to - from) break;
    out.push_back(a);
    from += a.size;
  }
  return out;
}
struct Ilst {
  std::vector<Atom> path; // moov, udta, meta, ilst — скільки є
  int64_t metaSkip = 4;
  explicit Ilst(File &f) {
    int64_t from = 0, to = f.size();
    for (const char *want : {"moov", "udta", "meta", "ilst"}) {
      bool found = false;
      for (auto &a : atoms(f, from, to))
        if (a.type == want) {
          path.push_back(a);
          from = a.body();
          to = a.end();
          found = true;
          break;
        }
      if (!found) return;
      if (!strcmp(want, "meta")) {
        // У QuickTime «meta» — без версії попереду.
        uint8_t h[8];
        if (f.readAt(from, h, 8) && is(h + 4, "hdlr")) metaSkip = 0;
        from += metaSkip;
      }
    }
  }
};
const std::map<std::string, std::string> MP4 = {{"\xA9nam", "TITLE"}, {"\xA9" "ART", "ARTIST"}, {"aART", "ALBUMARTIST"}, {"\xA9" "alb", "ALBUM"}, {"\xA9wrt", "COMPOSER"}, {"\xA9gen", "GENRE"}, {"\xA9" "cmt", "COMMENT"}, {"\xA9" "day", "DATE"}, {"\xA9lyr", "LYRICS"}, {"trkn", "TRACKNUMBER"}, {"disk", "DISCNUMBER"}, {"tmpo", "BPM"}, {"cpil", "COMPILATION"}, {"\xA9grp", "GROUPING"}, {"cprt", "COPYRIGHT"}, {"soar", "ARTISTSORT"}, {"soal", "ALBUMSORT"}, {"sonm", "TITLESORT"}, {"soaa", "ALBUMARTISTSORT"}, {"\xA9too", "ENCODING"}, {"gnre", "GENRE"}};
struct Item {
  std::string key;
  Bytes raw; // увесь атом
  std::vector<std::string> values;
  Bytes picture;
};
std::vector<Item> readItems(File &f, const Atom &ilst) {
  std::vector<Item> out;
  for (auto &a : atoms(f, ilst.body(), ilst.end())) {
    Item i;
    i.raw = f.part(a.at, a.size);
    const auto k = MP4.find(a.type);
    if (k != MP4.end()) i.key = k->second;
    for (auto &d : atoms(f, a.body(), a.end())) {
      const Bytes b = f.part(d.body(), d.size - d.head);
      if (a.type == "----" && d.type == "name" && b.size() > 4) i.key = canonical(std::string(b.begin() + 4, b.end()));
      if (d.type != "data" || b.size() < 8) continue;
      const uint8_t *p = b.data() + 8;
      const size_t n = b.size() - 8;
      if (a.type == "covr") {
        if (i.picture.empty()) i.picture.assign(p, p + n);
      } else if (a.type == "trkn" || a.type == "disk") {
        if (n >= 6) i.values.push_back(std::to_string(be16(p + 2)) + (be16(p + 4) ? "/" + std::to_string(be16(p + 4)) : ""));
      } else if (a.type == "gnre") {
        if (n >= 2) i.values.push_back(genre(be16(p) - 1));
      } else if (a.type == "tmpo" || a.type == "cpil") {
        int v = 0;
        for (size_t q = 0; q < n && q < 4; q++) v = v << 8 | p[q];
        i.values.push_back(std::to_string(v));
      } else if ((be32(b.data()) & 0xFFFFFF) <= 1) i.values.push_back(clean(std::string((const char *)p, n)));
    }
    out.push_back(std::move(i));
  }
  return out;
}
Tag readMp4(File &f) {
  Tag t;
  const Ilst x(f);
  if (x.path.size() < 4) return t;
  for (auto &i : readItems(f, x.path[3])) {
    for (auto &v : i.values) t.add(i.key, v);
    if (!i.picture.empty()) t.picture(i.picture.data(), i.picture.size(), true);
  }
  return t;
}
Bytes atom(const std::string &type, const Bytes &body) {
  Bytes b;
  putBe(b, body.size() + 8, 4);
  put(b, type);
  put(b, body);
  return b;
}
Bytes dataAtom(uint32_t kind, const Bytes &v) {
  Bytes b;
  putBe(b, kind, 4);
  putBe(b, 0, 4);
  put(b, v);
  return atom("data", b);
}
void shiftOffsets(File &f, int64_t from, int64_t to, int64_t beyond, int64_t by) {
  for (auto &a : atoms(f, from, to)) {
    if (a.type == "trak" || a.type == "mdia" || a.type == "minf" || a.type == "stbl") shiftOffsets(f, a.body(), a.end(), beyond, by);
    if (a.type != "stco" && a.type != "co64") continue;
    Bytes b = f.part(a.body(), a.size - a.head);
    const size_t w = a.type == "stco" ? 4 : 8;
    for (size_t p = 8; p + w <= b.size(); p += w) {
      const uint64_t v = w == 4 ? be32(&b[p]) : be64(&b[p]);
      if ((int64_t)v < beyond) continue;
      for (size_t k = 0; k < w; k++) b[p + k] = (uint8_t)((v + (uint64_t)by) >> ((w - 1 - k) * 8));
    }
    edit(f, a.body(), b);
  }
}
bool writeMp4(File &f, const Change &c) {
  const Ilst x(f);
  if (x.path.empty()) return false;
  // Фрагментований файл має зсуви в кожному фрагменті: такий не чіпаємо.
  for (auto &a : atoms(f, 0, f.size()))
    if (a.type == "moof") return false;
  Bytes body;
  if (x.path.size() == 4)
    for (auto &i : readItems(f, x.path[3]))
      if (!c.has(i.key) && !(c.touchCover && !i.picture.empty())) put(body, i.raw);
  for (auto &s : c.set) {
    if (s.second.empty()) continue;
    if (s.first == "TRACKNUMBER" || s.first == "DISCNUMBER") {
      const int n = atoi(s.second.c_str());
      const size_t slash = s.second.find('/');
      Bytes v;
      putBe(v, 0, 2);
      putBe(v, (uint64_t)n, 2);
      putBe(v, slash == std::string::npos ? 0 : (uint64_t)atoi(s.second.c_str() + slash + 1), 2);
      if (s.first == "TRACKNUMBER") putBe(v, 0, 2);
      put(body, atom(s.first == "TRACKNUMBER" ? "trkn" : "disk", dataAtom(0, v)));
      continue;
    }
    std::string type;
    for (auto &[id, key] : MP4)
      if (key == s.first && id != "gnre" && id != "tmpo" && id != "cpil") type = id;
    Bytes v;
    if (type.empty()) {
      type = "----";
      Bytes mean, name;
      putBe(mean, 0, 4);
      put(mean, "com.apple.iTunes");
      putBe(name, 0, 4);
      put(name, s.first);
      put(v, atom("mean", mean));
      put(v, atom("name", name));
    }
    for (auto &one : values(s)) put(v, dataAtom(1, Bytes(one.begin(), one.end())));
    put(body, atom(type, v));
  }
  if (!c.cover.empty()) put(body, atom("covr", dataAtom(c.cover[0] == 0x89 ? 14 : 13, c.cover)));
  // Чого бракує в ланцюжку moov → udta → meta → ilst, додаємо.
  Bytes fresh = atom("ilst", body);
  const size_t have = x.path.size();
  if (have < 3) {
    Bytes hdlr;
    putBe(hdlr, 0, 8);
    put(hdlr, "mdirappl");
    putBe(hdlr, 0, 9);
    Bytes meta;
    putBe(meta, 0, 4);
    put(meta, atom("hdlr", hdlr));
    put(meta, fresh);
    fresh = atom("meta", meta);
  }
  if (have < 2) fresh = atom("udta", fresh);
  const Atom &last = x.path.back();
  const int64_t at = have == 4 ? last.at : last.end(), old = have == 4 ? last.size : 0, by = (int64_t)fresh.size() - old;
  const Atom moov = x.path[0];
  for (size_t i = 0; i < std::min<size_t>(have, 3); i++) {
    const Atom &a = x.path[i];
    if (a.head == 8 && a.size + by > 0xFFFFFFFFll) return false;
  }
  if (!f.splice(at, old, fresh)) return false;
  for (size_t i = 0; i < std::min<size_t>(have, 3); i++) {
    const Atom &a = x.path[i];
    Bytes n;
    putBe(n, (uint64_t)(a.size + by), a.head == 16 ? 8 : 4);
    edit(f, a.head == 16 ? a.at + 8 : a.at, n);
  }
  shiftOffsets(f, moov.body(), moov.end() + by, at + old, by);
  return true;
}

// ── RIFF, AIFF, DSF, DFF: ID3 у власному шматку ─────────────────────────────

struct Chunk {
  std::string id;
  int64_t at, body, size;
};
/** kind: 'R' — RIFF, 'A' — AIFF, 'D' — DFF. */
std::vector<Chunk> chunks(File &f, char kind) {
  std::vector<Chunk> out;
  uint8_t h[12];
  const int head = kind == 'D' ? 12 : 8;
  for (int64_t at = kind == 'D' ? 16 : 12; f.readAt(at, h, head);) {
    int64_t size = kind == 'R' ? le32(h + 4) : kind == 'A' ? be32(h + 4) : (int64_t)be64(h + 4);
    if (size < 0) break;
    size = std::min(size, f.size() - at - head);
    out.push_back({std::string((const char *)h, 4), at, at + head, size});
    at += head + size + (size & 1);
  }
  return out;
}
bool isId3(const Chunk &c) { return c.id == "id3 " || c.id == "ID3 "; }
const std::map<std::string, std::string> INFO = {{"INAM", "TITLE"}, {"IART", "ARTIST"}, {"IPRD", "ALBUM"}, {"ICRD", "DATE"}, {"IGNR", "GENRE"}, {"ICMT", "COMMENT"}, {"ITRK", "TRACKNUMBER"}, {"IPRT", "TRACKNUMBER"}, {"IMUS", "COMPOSER"}};
Tag readInfo(File &f, const Chunk &c) {
  Tag t;
  const Bytes b = f.part(c.body, c.size, 1 << 20);
  if (b.size() < 4 || !is(b.data(), "INFO")) return t;
  for (size_t p = 4; p + 8 <= b.size();) {
    const size_t n = std::min<size_t>(le32(&b[p + 4]), b.size() - p - 8);
    const auto k = INFO.find(std::string((const char *)&b[p], 4));
    if (k != INFO.end()) t.add(k->second, clean(std::string((const char *)&b[p + 8], n)));
    p += 8 + n + (n & 1);
  }
  return t;
}
Tag readChunked(File &f, char kind) {
  Tag t, info;
  for (auto &c : chunks(f, kind)) {
    int64_t n;
    if (isId3(c)) t.merge(tagOf(readId3(f, c.body, c.size, &n)));
    if (c.id == "LIST" && kind == 'R') info.merge(readInfo(f, c));
    if (kind == 'A' && (c.id == "NAME" || c.id == "AUTH")) {
      const Bytes b = f.part(c.body, c.size, 1 << 16);
      info.add(c.id == "NAME" ? "TITLE" : "ARTIST", clean(std::string(b.begin(), b.end())));
    }
  }
  t.merge(info);
  return t;
}
bool writeChunked(File &f, char kind, Change c) {
  auto list = chunks(f, kind);
  std::vector<Frame> frames;
  Tag before;
  for (auto &k : list) {
    int64_t n;
    if (isId3(k) && frames.empty()) frames = readId3(f, k.body, k.size, &n);
  }
  if (frames.empty()) {
    // Поля зі старого INFO переходять у ID3.
    before = readChunked(f, kind);
    for (auto &x : before.fields)
      if (!c.has(x.first)) c.set.push_back(x);
  }
  for (size_t i = list.size(); i--;) {
    const Chunk &k = list[i];
    const bool info = kind == 'R' && k.id == "LIST" && !readInfo(f, k).fields.empty();
    if (!isId3(k) && !info) continue;
    const int64_t size = std::min(k.body + k.size + (k.size & 1), f.size()) - k.at;
    if (!f.splice(k.at, size, {})) return false;
  }
  const Bytes tag = makeId3(frames, c, 0);
  Bytes out;
  if (f.size() & 1) out.push_back(0);
  if (!tag.empty()) {
    put(out, kind == 'R' ? "id3 " : "ID3 ");
    if (kind == 'R') putLe(out, tag.size(), 4);
    else putBe(out, tag.size(), kind == 'D' ? 8 : 4);
    put(out, tag);
    if (tag.size() & 1) out.push_back(0);
  }
  if (!f.splice(f.size(), 0, out)) return false;
  Bytes n;
  if (kind == 'R') {
    uint8_t h[4];
    // У RF64 справжній розмір — у ds64; там лишаємо все як є.
    if (f.readAt(0, h, 4) && !is(h, "RIFF")) return true;
    putLe(n, (uint64_t)f.size() - 8, 4);
  } else putBe(n, (uint64_t)f.size() - (kind == 'D' ? 12 : 8), kind == 'D' ? 8 : 4);
  edit(f, 4, n);
  return true;
}
bool writeDsf(File &f, const Change &c) {
  uint8_t h[28];
  if (!f.readAt(0, h, 28)) return false;
  int64_t at = (int64_t)le64(h + 20), n = 0;
  std::vector<Frame> frames;
  if (at >= 28 && at < f.size()) frames = readId3(f, at, f.size() - at, &n);
  else at = f.size();
  const Bytes tag = makeId3(frames, c, 0);
  if (!f.splice(at, f.size() - at, tag)) return false;
  Bytes b;
  putLe(b, (uint64_t)f.size(), 8);
  putLe(b, tag.empty() ? 0 : (uint64_t)at, 8);
  edit(f, 12, b);
  return true;
}

enum Kind { None, Id3File, Apev2, FlacFile, OggFile, Mp4File, Riff, Aiff, Dff, Dsf, Mkv, Caf };
Kind kindOf(File &f) {
  uint8_t h[16] = {};
  const int64_t at = afterId3(f);
  f.readSome(at, h, 16);
  if (is(h, "fLaC")) return FlacFile;
  if (is(h, "OggS")) return OggFile;
  if (is(h, "wvpk") || is(h, "MAC ") || is(h, "MPCK") || !memcmp(h, "MP+", 3)) return Apev2;
  if (is(h, "TTA1")) return Id3File;
  if (is(h, "RIFF") || is(h, "RF64")) return is(h + 8, "WAVE") ? Riff : None;
  if (is(h, "FORM")) return Aiff;
  if (is(h, "FRM8")) return Dff;
  if (is(h, "DSD ")) return Dsf;
  if (is(h, "caff")) return Caf;
  if (be32(h) == 0x1A45DFA3) return Mkv;
  if (is(h + 4, "ftyp") || is(h + 4, "moov") || is(h + 4, "mdat") || is(h + 4, "wide") || is(h + 4, "free") || is(h + 4, "skip")) return Mp4File;
  if (at > 0 || (h[0] == 0xFF && (h[1] & 0xE0) == 0xE0)) return Id3File;
  return None;
}
Tag readTag(File &f, std::vector<NamedTrack> *parts) {
  Tag t;
  switch (kindOf(f)) {
  case FlacFile: t = readFlac(f); break;
  case OggFile: t = readOgg(f); break;
  case Mp4File:
    t = readMp4(f);
    if (parts) *parts = mp4Chapters(f);
    break;
  case Riff: t = readChunked(f, 'R'); break;
  case Aiff: t = readChunked(f, 'A'); break;
  case Dff: t = readChunked(f, 'D'); break;
  case Dsf: {
    uint8_t h[28];
    int64_t n;
    if (f.readAt(0, h, 28)) t = tagOf(readId3(f, (int64_t)le64(h + 20), f.size() - (int64_t)le64(h + 20), &n));
    break;
  }
  case Mkv: {
    const MatroskaInfo m = matroskaInfo(f);
    for (auto &x : m.tags) t.add(canonical(x.first), clean(x.second));
    t.cover = m.cover;
    if (parts) *parts = m.chapters;
    break;
  }
  case Caf:
    for (auto &x : cafInfo(f)) t.add(canonical(x.first == "year" ? "date" : x.first), clean(x.second));
    break;
  case Apev2:
  case Id3File: {
    int64_t n;
    Tag id = tagOf(readId3(f, 0, f.size(), &n));
    const Tag ape = tagOf(readApe(f));
    t = kindOf(f) == Apev2 ? ape : id;
    t.merge(kindOf(f) == Apev2 ? id : ape);
    t.merge(readId3v1(f));
    break;
  }
  case None: break;
  }
  return t;
}
bool writeTag(File &f, const Change &c) {
  switch (kindOf(f)) {
  case FlacFile: return writeFlac(f, c);
  case OggFile: return writeOgg(f, c);
  case Mp4File: return writeMp4(f, c);
  case Riff: return writeChunked(f, 'R', c);
  case Aiff: return writeChunked(f, 'A', c);
  case Dff: return writeChunked(f, 'D', c);
  case Dsf: return writeDsf(f, c);
  case Apev2: return writeApe(f, c);
  case Id3File: {
    Change now = c;
    int64_t size = 0;
    const auto frames = readId3(f, 0, f.size(), &size);
    // Те, що було лише в APEv2 чи ID3v1, не губимо: переносимо в ID3v2, а старі теги прибираємо.
    const Tag id = tagOf(frames), all = readTag(f, nullptr);
    for (auto &x : all.fields)
      if (!now.has(x.first) && std::none_of(id.fields.begin(), id.fields.end(), [&](const Field &y) { return y.first == x.first; })) now.set.push_back(x);
    if (!now.touchCover && id.cover.empty() && !all.cover.empty()) now.touchCover = true, now.cover = all.cover;
    const Ape ape = readApe(f);
    if (ape.at < f.size() && !f.splice(ape.at, f.size() - ape.at, {})) return false;
    return f.splice(0, size, makeId3(frames, now, (size_t)std::max<int64_t>(size, 1)));
  }
  default: return false;
  }
}

std::string quote(const std::string &s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') out += '\\', out += (char)c;
    else if (c < 0x20 || c == 0x7F) {
      char b[8];
      snprintf(b, sizeof b, "\\u%04x", c);
      out += b;
    } else out += (char)c;
  }
  return out + "\"";
}
/** Тип — за байтами: у тегах він буває неправдивим. */
const char *mimeOf(const Bytes &b) { return b.size() < 9 ? "" : b[0] == 0x89 ? "image/png" : is(b.data(), "RIFF") ? "image/webp" : "image/jpeg"; }
} // namespace

char *ak_tags(const char *path, const char *name) {
  auto file = File::open(path);
  if (!file) return nullptr;
  std::vector<NamedTrack> tracks;
  Tag t;
  if (isSacd(*file)) tracks = sacdTracks(*file);
  else {
    std::string title, artist;
    tracks = synthTracks(*file, name ? name : path, &title, &artist);
    if (title.empty() && artist.empty() && tracks.empty()) t = readTag(*file, &tracks);
    t.add("TITLE", clean(title));
    t.add("ARTIST", clean(artist));
  }
  std::map<std::string, std::string> sorted;
  for (auto &f : t.fields) {
    std::string k = clean(f.first);
    std::transform(k.begin(), k.end(), k.begin(), [](unsigned char c) { return c < 0x80 ? (char)std::tolower(c) : (char)c; });
    sorted[k] = clean(f.second);
  }
  std::string out = "{\"tags\":{";
  bool first = true;
  for (auto &[k, v] : sorted) out += (first ? "" : ",") + quote(k) + ":" + quote(v), first = false;
  out += "},\"cover\":" + quote(mimeOf(t.cover)) + ",\"tracks\":[";
  for (size_t i = 0; i < tracks.size(); i++) {
    char n[80];
    snprintf(n, sizeof n, ",\"start\":%.3f,\"duration\":%.3f}", tracks[i].start, tracks[i].duration);
    out += (i ? ",{" : "{") + std::string("\"title\":") + quote(clean(tracks[i].title)) + ",\"artist\":" + quote(clean(tracks[i].artist)) + n;
  }
  return strdup((out + "]}").c_str());
}
int ak_cover(const char *path, const char *, const char *out) {
  auto file = File::open(path);
  if (!file || isSacd(*file)) return 0;
  const Bytes b = readTag(*file, nullptr).cover;
  if (b.size() < 9) return 0;
  FILE *f = fopen(out, "wb");
  if (!f) return 0;
  const bool ok = fwrite(b.data(), 1, b.size(), f) == b.size();
  return fclose(f) == 0 && ok;
}
int ak_tags_write(const char *path, const char *, const char *const *pairs, const char *cover) {
  Change c;
  for (int i = 0; pairs && pairs[i] && pairs[i + 1]; i += 2) c.set.push_back({canonical(pairs[i]), clean(pairs[i + 1])});
  if (cover) {
    c.touchCover = true;
    if (*cover) {
      auto f = File::open(cover);
      if (f) c.cover = f->all(32 << 20);
      if (c.cover.size() < 9) return -3;
    }
  }
  auto file = File::open(path, true);
  if (!file) return -1;
  if (isSacd(*file) || kindOf(*file) == None || kindOf(*file) == Mkv || kindOf(*file) == Caf) return -2;
  return writeTag(*file, c) ? 0 : -5;
}
