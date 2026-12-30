/** Musepack SV7 і SV8: власний декодер. Кадр — 36 × 32 піддіапазони; синтез той самий, що в MPEG-1. Пошкоджений кадр мовчить, запис грає далі. */
#include "musepack-tables.h"
#include "source.h"
#include <algorithm>
#include <cmath>

namespace {
constexpr int FRAME = 1152, DELAY = 481;

/** Таблиця з прямим доступом за старшим байтом коду. */
struct Table {
  const Code *rows;
  const int8_t *symbols;
  uint8_t first[256];
  Table(const Code *r, const int8_t *s = nullptr) : rows(r), symbols(s) {
    for (int i = 0; i < 256; i++) {
      int k = 0;
      while ((i << 8 | 255) < r[k].from) k++;
      first[i] = (uint8_t)k;
    }
  }
  int read(Bits &b) const {
    const uint32_t code = b.peek(16);
    const Code *r = rows + first[code >> 8];
    // Останній рядок кожної таблиці починається з нуля: далі нього не зайти.
    while (code < r->from) r++;
    b.skip(r->bits);
    return symbols ? symbols[(r->value - (code >> (16 - r->bits))) & 0xFF] : r->value;
  }
};
struct Tables {
  Table head7{HEAD7}, scfi7{SCFI7}, dscf7{DSCF7};
  Table q7[7][2] = {{{Q7_1A}, {Q7_1B}}, {{Q7_2A}, {Q7_2B}}, {{Q7_3A}, {Q7_3B}}, {{Q7_4A}, {Q7_4B}}, {{Q7_5A}, {Q7_5B}}, {{Q7_6A}, {Q7_6B}}, {{Q7_7A}, {Q7_7B}}};
  Table scfi[2] = {{C8_SCFI_1, S8_SCFI_1}, {C8_SCFI_2, S8_SCFI_2}}, dscf[2] = {{C8_DSCF_1, S8_DSCF_1}, {C8_DSCF_2, S8_DSCF_2}};
  Table bands{C8_BANDS, S8_BANDS}, res[2] = {{C8_RES_1, S8_RES_1}, {C8_RES_2, S8_RES_2}}, q1{C8_Q1, S8_Q1}, q2[2] = {{C8_Q2_1, S8_Q2_1}, {C8_Q2_2, S8_Q2_2}};
  Table q34[2] = {{C8_Q3, S8_Q3}, {C8_Q4, S8_Q4}}, q9{C8_Q9UP, S8_Q9UP};
  Table q58[4][2] = {{{C8_Q5_1, S8_Q5_1}, {C8_Q5_2, S8_Q5_2}}, {{C8_Q6_1, S8_Q6_1}, {C8_Q6_2, S8_Q6_2}}, {{C8_Q7_1, S8_Q7_1}, {C8_Q7_2, S8_Q7_2}}, {{C8_Q8_1, S8_Q8_1}, {C8_Q8_2, S8_Q8_2}}};
  /** Скільки є способів обрати k із n. */
  uint32_t choose[33][18] = {};
  double step[19], gain[256], cosine[64][32], window[32][16];
  Tables() {
    for (int n = 0; n <= 32; n++)
      for (int k = 0; k <= 17; k++) choose[n][k] = !k ? 1 : !n ? 0 : choose[n - 1][k - 1] + choose[n - 1][k];
    // Крок квантувача; [0] — шум із тією самою силою.
    step[0] = 65536 / 2 / 255. * sqrt(3) / 2;
    for (int i = 1; i <= 18; i++) step[i] = 65536. / (2 * offset(i) + 1);
    for (int i = 0; i < 256; i++) gain[i] = pow(0.83298066476582673961, (i <= 128 ? i : i - 256) - 1) / 32768;
    for (int i = 0; i < 64; i++)
      for (int k = 0; k < 32; k++) cosine[i][k] = cos((16 + i) * (2 * k + 1) * M_PI / 64);
    for (int r = 0; r < 32; r++)
      for (int j = 0; j < 16; j++) window[r][j] = (r <= 16 ? WINDOW[r][j] : -WINDOW[32 - r][15 - j]) / 65536.;
  }
  static int offset(int res) { return res <= 4 ? res : (1 << (res - 2)) - 1; }
};
const Tables &tables() {
  static const Tables t;
  return t;
}

int widthOf(uint32_t n) { return n ? 32 - __builtin_clz(n) : 0; }
/** Число від 0 до max: коротші коди — меншим. */
uint32_t upTo(Bits &b, uint32_t max) {
  if (!max) return 0;
  const int n = widthOf(max);
  const uint32_t spare = (uint32_t)((1ull << n) - 1 - max), v = b.get(n - 1);
  return v < spare ? v : (v << 1 | b.get(1)) - spare;
}
/** Які k з n вибрано. */
uint32_t subset(Bits &b, int k, int n) {
  const auto &c = tables().choose;
  uint32_t code = upTo(b, c[n][k] - 1), out = 0;
  while (k > 0 && n > 0)
    if (code >= c[--n][k]) out |= 1u << n, code -= c[n][k--];
  return out;
}

/** Стан, що переходить від кадру до кадру. */
struct State {
  int scf[2][32][3] = {};
  int last = 0;
  bool fresh[2][32] = {};
  uint32_t r1 = 1, r2 = 1;
};

class Musepack : public PcmSource {
public:
  int open(std::unique_ptr<File> f) {
    file_ = std::move(f);
    uint8_t h[32];
    if (!file_->readAt(0, h, 10)) return AK_ERR_FORMAT;
    if (!memcmp(h, "ID3", 3)) start_ = 10 + ((h[6] & 127) << 21 | (h[7] & 127) << 14 | (h[8] & 127) << 7 | (h[9] & 127)) + (h[5] & 16 ? 10 : 0);
    if (!file_->readAt(start_, h, 28)) return AK_ERR_FORMAT;
    static const int RATES[8] = {44100, 48000, 37800, 32000, 0, 0, 0, 0};
    int64_t samples = 0;
    if (!memcmp(h, "MP+", 3) && (h[3] & 15) == 7) {
      Bytes w = words(1, 6);
      Bits b(w.data(), w.size());
      frames_ = b.get(32);
      b.skip(1);
      ms_ = b.bit();
      top_ = (int)b.get(6);
      b.skip(6);
      info.rate = RATES[b.get(2)];
      b.skip(16 + 32 + 32);
      const bool exact = b.bit();
      const int tail = (int)b.get(11);
      if (tail > FRAME) return AK_ERR_FORMAT;
      samples = frames_ * FRAME - (exact ? tail ? FRAME - tail : 0 : DELAY);
      info.channels = 2;
      at_ = 200;
      marks_.push_back({0, at_, State{}});
    } else if (is(h, "MPCK")) {
      at_ = start_ + 4;
      sv8_ = true;
      Block b;
      while (block(at_, b) && !(b.key[0] == 'A' && b.key[1] == 'P')) {
        if (!memcmp(b.key, "SH", 2)) {
          const Bytes p = file_->part(b.body, b.size, 4096);
          if (p.size() < 8 || p[4] != 8) return AK_ERR_FORMAT;
          size_t i = 5;
          samples = number(p, i);
          silence_ = number(p, i);
          if (i + 2 > p.size() || silence_ < 0 || silence_ > samples) return AK_ERR_FORMAT;
          Bits r(&p[i], p.size() - i);
          info.rate = RATES[r.get(3)];
          top_ = (int)r.get(5) + 1;
          info.channels = (int)r.get(4) + 1;
          ms_ = r.bit();
          power_ = (int)r.get(3) * 2;
          samples -= silence_;
        } else if (!memcmp(b.key, "SO", 2)) {
          const Bytes p = file_->part(b.body, b.size, 64);
          size_t i = 0;
          if (const int64_t to = number(p, i); to > 0) table_ = at_ + to;
        }
        at_ = b.next;
      }
      blocks_.push_back(at_);
    } else return AK_ERR_FORMAT;
    // Кадр займає щонайменше біт: інше — зіпсований заголовок.
    if (info.rate < 1 || info.channels < 1 || info.channels > 2 || top_ < 1 || top_ > 31 || samples < 0 || samples / FRAME > file_->size() * 8) return AK_ERR_FORMAT;
    strcpy(info.format, "mpc");
    info.out_rate = info.rate;
    info.subsongs = 1;
    setLength(samples);
    discard_ = DELAY + silence_;
    info.bitrate_kbps = info.duration > 0 ? (int)((file_->size() - start_) * 8 / info.duration / 1000 + 0.5) : 0;
    return 0;
  }

protected:
  int64_t locate(int64_t frame) override {
    // Фільтр памʼятає 480 відліків, і саме стільки їх лишається до потрібного місця.
    int64_t to = (frame + silence_) / FRAME;
    for (auto &c : v_) std::fill(c, c + 1024, 0.);
    if (sv8_) {
      int64_t n = to >> power_;
      if (blocks_.size() == 1 && table_) readTable();
      Block b;
      while ((int64_t)blocks_.size() <= n) {
        int64_t at = blocks_.back();
        if (!block(at, b)) break;
        at = b.next;
        while (block(at, b) && memcmp(b.key, "AP", 2) && memcmp(b.key, "SE", 2)) at = b.next;
        blocks_.push_back(at);
      }
      n = std::min(n, (int64_t)blocks_.size() - 1);
      at_ = blocks_[(size_t)n];
      left_ = 0;
      now_ = n << power_;
    } else {
      // Кадр SV7 відлічує гучність від попереднього: читаємо від найближчої позначки, не синтезуючи.
      to = std::min(to, frames_);
      auto m = std::upper_bound(marks_.begin(), marks_.end(), to, [](int64_t a, const Mark &x) { return a < x.frame; }) - 1;
      now_ = m->frame;
      at_ = m->at;
      s_ = m->state;
      while (now_ < to && !stop)
        if (!frame7()) break;
    }
    return now_ * FRAME - DELAY - silence_;
  }
  int pull(std::vector<double> &out) override {
    const bool ok = sv8_ ? frame8() : frame7();
    // Після останнього кадру з фільтра ще треба витиснути хвіст.
    if (!ok) {
      if (ended_) return AK_EOF;
      ended_ = true;
      silent();
    } else ended_ = false;
    synth(out);
    return 1;
  }

private:
  struct Block {
    char key[2];
    int64_t body, size, next;
  };
  struct Mark {
    int64_t frame, at;
    State state;
  };
  static int64_t number(const Bytes &p, size_t &i) {
    int64_t v = 0;
    for (int k = 0; k < 9 && i < p.size(); k++) {
      const uint8_t b = p[i++];
      v = v << 7 | (b & 127);
      if (b < 128) return v;
    }
    return -1;
  }
  bool block(int64_t at, Block &b) {
    uint8_t h[12];
    const int n = file_->readSome(at, h, 12);
    if (n < 3 || h[0] < 'A' || h[0] > 'Z' || h[1] < 'A' || h[1] > 'Z') return false;
    const Bytes p(h + 2, h + n);
    size_t i = 0;
    const int64_t size = number(p, i);
    if (size < (int64_t)i + 2 || size > file_->size() - at) return false;
    b = {{(char)h[0], (char)h[1]}, at + 2 + (int64_t)i, size - 2 - (int64_t)i, at + size};
    return true;
  }
  /** Таблиця перемотки: перші два місця, далі — відхилення від прямої. */
  void readTable() {
    Block b;
    if (!block(table_, b) || memcmp(b.key, "ST", 2)) return;
    const Bytes p = file_->part(b.body, b.size, 1 << 24);
    size_t i = 0;
    const int64_t n = number(p, i);
    if (n < 2 || i >= p.size() || n > (int64_t)p.size() * 8) return;
    // Таблиця буває рідша за блоки — тоді блоки між її рядками знайдемо самі, а це вже не потрібно.
    if (p[i] >> 4) return;
    Bits r(p.data(), p.size());
    r.skip(i * 8 + 4);
    auto far = [&] {
      int64_t v = 0;
      for (int k = 0; k < 9; k++) {
        const uint32_t x = r.get(8);
        v = v << 7 | (x & 127);
        if (x < 128) break;
      }
      return v;
    };
    std::vector<int64_t> to{far() + start_, far() + start_};
    while ((int64_t)to.size() < n && !r.over()) {
      const int64_t code = (int64_t)r.zeros() << 12 | r.get(12), d = code & 1 ? -(code & ~1ll) : code;
      to.push_back(2 * to[to.size() - 1] - to[to.size() - 2] + d / 2);
    }
    // Не збігається з файлом — віримо файлові.
    if (to[0] != blocks_[0]) return;
    for (size_t k = 1; k < to.size(); k++)
      if (to[k] <= to[k - 1] || !block(to[k], b) || memcmp(b.key, "AP", 2)) to.resize(k);
    blocks_ = std::move(to);
  }
  /** SV7 — 32-бітні слова молодшим байтом уперед. */
  Bytes words(int64_t from, int n) {
    Bytes w((size_t)n * 4);
    file_->readSome(start_ + from * 4, w.data(), n * 4);
    for (int i = 0; i < n; i++) std::swap(w[(size_t)i * 4], w[(size_t)i * 4 + 3]), std::swap(w[(size_t)i * 4 + 1], w[(size_t)i * 4 + 2]);
    return w;
  }
  void silent() { memset(res_, 0, sizeof res_); }

  bool frame7() {
    if (now_ > frames_ || start_ + at_ / 8 >= file_->size()) return false;
    if (now_ % 256 == 0 && now_ > marks_.back().frame) marks_.push_back({now_, at_, s_});
    Bytes head = words(at_ >> 5, 2);
    Bits h(head.data(), head.size());
    h.skip(at_ & 31);
    const int size = (int)h.get(20);
    // Після останнього оголошеного кадру — 11 бітів його довжини, а за ними ще кадр, якщо без нього хвіст не вміщається.
    if (!size) return false;
    const int64_t from = at_ + 20;
    Bytes data = words(from >> 5, (int)((from & 31) + size + 31) / 32);
    Bits b(data.data(), data.size());
    b.skip(from & 31);
    if (!read7(b) || b.at() != (size_t)((from & 31) + size)) silent();
    at_ = from + size + (now_ == frames_ - 1 ? 11 : 0);
    now_++;
    return true;
  }
  bool read7(Bits &b) {
    const Tables &t = tables();
    int used = 0;
    silent();
    for (int n = 0; n <= top_; n++) {
      for (int c = 0; c < 2; c++) {
        const int d = n ? t.head7.read(b) : 4;
        res_[c][n] = d == 4 ? (int)b.get(4) : res_[c][n - 1] + d;
        if (res_[c][n] < -1 || res_[c][n] > 17) return false;
      }
      if (!res_[0][n] && !res_[1][n]) continue;
      mid_[n] = ms_ && b.bit();
      used = n + 1;
    }
    int share[2][32];
    for (int n = 0; n < used; n++)
      for (int c = 0; c < 2; c++)
        if (res_[c][n]) share[c][n] = t.scfi7.read(b);
    for (int n = 0; n < used; n++)
      for (int c = 0; c < 2; c++) {
        if (!res_[c][n]) continue;
        int *s = s_.scf[c][n];
        auto next = [&](int was) {
          const int d = t.dscf7.read(b), v = d == 8 ? (int)b.get(6) : was + d;
          return v < -200 || v > 1024 ? 0x80 : v;
        };
        s[0] = next(s[2]);
        s[1] = share[c][n] & 2 ? s[0] : next(s[0]);
        s[2] = share[c][n] & 1 ? s[1] : next(s[1]);
      }
    for (int n = 0; n < used; n++)
      for (int c = 0; c < 2; c++) {
        int16_t *q = q_[c][n];
        const int r = res_[c][n];
        if (r == -1) noise(q);
        else if (r > 7)
          for (int k = 0; k < 36; k++) q[k] = (int16_t)((int)b.get(r - 1) - Tables::offset(r));
        else if (r) {
          const Table &h = t.q7[r - 1][b.get(1)];
          if (r > 2)
            for (int k = 0; k < 36; k++) q[k] = (int16_t)h.read(b);
          else if (r == 2)
            for (int k = 0; k < 36; k += 2) {
              const int x = h.read(b);
              q[k] = (int16_t)(x % 5 - 2), q[k + 1] = (int16_t)(x / 5 - 2);
            }
          else
            for (int k = 0; k < 36; k += 3) {
              const int x = h.read(b);
              q[k] = (int16_t)(x % 3 - 1), q[k + 1] = (int16_t)(x / 3 % 3 - 1), q[k + 2] = (int16_t)(x / 9 - 1);
            }
        }
      }
    return !b.over();
  }

  bool frame8() {
    const bool key = !left_;
    if (key) {
      Block b;
      while (block(at_, b) && memcmp(b.key, "AP", 2)) {
        if (!memcmp(b.key, "SE", 2)) return false;
        at_ = b.next;
      }
      if (!block(at_, b)) return false;
      data_ = file_->part(b.body, b.size, 64 << 20);
      bits_ = 0;
      left_ = 1 << power_;
      at_ = b.next;
      const int64_t n = now_ >> power_;
      if (n + 1 == (int64_t)blocks_.size()) {
        int64_t at = at_;
        while (block(at, b) && memcmp(b.key, "AP", 2) && memcmp(b.key, "SE", 2)) at = b.next;
        blocks_.push_back(at);
      }
    }
    Bits b(data_.data(), data_.size());
    b.skip(bits_);
    if (b.over() || !b.left() || !read8(b, key)) {
      silent();
      // Далі в цьому блоці все залежить від зіпсованого.
      bits_ = data_.size() * 8;
    } else bits_ = b.at();
    left_--;
    now_++;
    return true;
  }
  bool read8(Bits &b, bool key) {
    const Tables &t = tables();
    silent();
    int used = key ? (int)upTo(b, (uint32_t)top_ + 1) : s_.last + t.bands.read(b);
    if (used > 32) used -= 33;
    if (used < 0 || used > 32) return false;
    s_.last = used;
    if (key) memset(s_.fresh, 1, sizeof s_.fresh);
    for (int n = used - 1; n >= 0; n--)
      for (int c = 0; c < 2; c++) {
        const int was = n + 1 < used ? res_[c][n + 1] : 0;
        int r = was + t.res[was > 2].read(b);
        if (r > 15) r -= 17;
        if (r < -1 || r > 15) return false;
        res_[c][n] = r;
      }
    if (ms_) {
      int all = 0;
      for (int n = 0; n < used; n++) all += res_[0][n] || res_[1][n];
      const int some = (int)upTo(b, (uint32_t)all);
      uint32_t set = some && some != all ? subset(b, std::min(some, all - some), all) : 0;
      if (some * 2 > all) set = ~set;
      for (int n = used - 1; n >= 0; n--)
        if (res_[0][n] || res_[1][n]) mid_[n] = set & 1, set >>= 1;
    }
    int share[2][32];
    for (int n = 0; n < used; n++) {
      const int both = (res_[0][n] != 0) + (res_[1][n] != 0);
      if (!both) continue;
      const int v = t.scfi[both - 1].read(b);
      if (res_[0][n]) share[0][n] = v >> (2 * (both - 1));
      if (res_[1][n]) share[1][n] = v & 3;
    }
    for (int n = 0; n < used; n++)
      for (int c = 0; c < 2; c++) {
        if (!res_[c][n]) continue;
        int *s = s_.scf[c][n];
        if (s_.fresh[c][n]) s[0] = (int)b.get(7) - 6, s_.fresh[c][n] = false;
        else {
          int d = t.dscf[1].read(b);
          if (d == 64) d += (int)b.get(6);
          s[0] = ((s[2] - 25 + d) & 127) - 6;
        }
        for (int m = 0; m < 2; m++) {
          if (share[c][n] << m & 2) {
            s[m + 1] = s[m];
            continue;
          }
          int d = t.dscf[0].read(b);
          if (d == 31) d = 64 + (int)b.get(6);
          s[m + 1] = ((s[m] - 25 + d) & 127) - 6;
        }
      }
    for (int n = 0; n < used; n++)
      for (int c = 0; c < 2; c++) samples8(b, res_[c][n], q_[c][n]);
    return !b.over();
  }
  void samples8(Bits &b, int r, int16_t *q) {
    const Tables &t = tables();
    // Таблицю обирає гучність попередніх відліків.
    static const int LIMIT[9] = {0, 0, 3, 0, 0, 1, 3, 4, 8};
    if (r == -1) noise(q);
    else if (r == 1)
      for (int k = 0; k < 36; k += 18) {
        const int n = t.q1.read(b);
        uint32_t set = n > 0 && n < 18 ? subset(b, n <= 9 ? n : 18 - n, 18) : 0;
        if (n > 9) set = ~set;
        for (int i = 0; i < 18; i++) q[k + i] = set >> (17 - i) & 1 ? (int16_t)((int)b.get(1) * 2 - 1) : 0;
      }
    else if (r == 2)
      for (int k = 0, loud = 2 * LIMIT[2]; k < 36; k += 3) {
        const int x = t.q2[loud > LIMIT[2]].read(b), d[3] = {x % 5 - 2, x / 5 % 5 - 2, x / 25 - 2};
        for (int i = 0; i < 3; i++) q[k + i] = (int16_t)d[i];
        loud = (loud >> 1) + abs(d[0]) + abs(d[1]) + abs(d[2]);
      }
    else if (r == 3 || r == 4)
      for (int k = 0; k < 36; k += 2) {
        const int x = t.q34[r - 3].read(b);
        q[k] = (int16_t)((int8_t)(x << 4) >> 4), q[k + 1] = (int16_t)((int8_t)x >> 4);
      }
    else if (r >= 5 && r <= 8)
      for (int k = 0, loud = 2 * LIMIT[r]; k < 36; k++) {
        q[k] = (int16_t)t.q58[r - 5][loud > LIMIT[r]].read(b);
        loud = (loud >> 1) + abs(q[k]);
      }
    else if (r > 8)
      for (int k = 0; k < 36; k++) {
        int x = (uint8_t)t.q9.read(b);
        if (r > 9) x = x << (r - 9) | (int)b.get(r - 9);
        q[k] = (int16_t)(x - Tables::offset(r));
      }
  }
  /** Шум на місці відкинутого: два лічильники зі взаємно простими періодами, як у першоджерелі. */
  void noise(int16_t *q) {
    for (int k = 0; k < 36; k++) {
      s_.r1 = s_.r1 >> 1 | (uint32_t)__builtin_parity(s_.r1 & 0xF5) << 31;
      s_.r2 = s_.r2 << 1 | (uint32_t)__builtin_parity(s_.r2 >> 25 & 0x63);
      const uint32_t x = s_.r1 ^ s_.r2;
      q[k] = (int16_t)((int)((x >> 24) + (x >> 16 & 255) + (x >> 8 & 255) + (x & 255)) - 510);
    }
  }

  void synth(std::vector<double> &out) {
    const Tables &t = tables();
    double y[2][36][32] = {};
    for (int n = 0; n < 32; n++)
      for (int c = 0; c < 2; c++) {
        const int r = res_[c][n];
        if (!r) continue;
        for (int k = 0; k < 36; k++) {
          const double x = q_[c][n][k] * t.step[r < 0 ? 0 : r] * t.gain[s_.scf[c][n][k / 12] & 255];
          if (!mid_[n]) y[c][k][n] = x;
          else y[0][k][n] += x, y[1][k][n] += c ? -x : x;
        }
      }
    const size_t base = out.size();
    out.resize(base + FRAME * 2);
    double *o = &out[base];
    for (int c = 0; c < info.channels; c++) {
      double *v = v_[c];
      for (int k = 0; k < 36; k++) {
        turn_[c] = (turn_[c] - 64) & 1023;
        const double *in = y[c][k];
        for (int i = 0; i < 64; i++) {
          double x = 0;
          for (int j = 0; j < 32; j++) x += t.cosine[i][j] * in[j];
          v[turn_[c] + i] = x;
        }
        for (int i = 0; i < 32; i++) {
          double x = 0;
          for (int j = 0; j < 16; j++) x += v[(turn_[c] + j / 2 * 128 + (j & 1) * 96 + i) & 1023] * t.window[i][j];
          o[(k * 32 + i) * 2 + c] = x;
        }
      }
    }
    if (info.channels == 1)
      for (int i = 0; i < FRAME; i++) o[i * 2 + 1] = o[i * 2];
  }

  std::unique_ptr<File> file_;
  bool sv8_ = false, ms_ = false, ended_ = false;
  int top_ = 0, power_ = 0, left_ = 0;
  /** `at_`: у SV7 — біти від початку потоку, у SV8 — байти файлу. `now_` — номер наступного кадру. */
  int64_t start_ = 0, at_ = 0, now_ = 0, frames_ = 0, silence_ = 0, table_ = 0;
  std::vector<Mark> marks_;
  std::vector<int64_t> blocks_;
  Bytes data_;
  size_t bits_ = 0;
  State s_;
  int res_[2][32] = {};
  bool mid_[32] = {};
  int16_t q_[2][32][36] = {};
  double v_[2][1024] = {};
  int turn_[2] = {};
};
} // namespace

AkSource *openMusepack(std::unique_ptr<File> &file, int *error) {
  auto s = std::make_unique<Musepack>();
  if (const int e = s->open(std::move(file))) {
    *error = e;
    return nullptr;
  }
  return s.release();
}
