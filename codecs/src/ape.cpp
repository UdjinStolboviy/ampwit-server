/**
 * Monkey's Audio 3.80 і новіші: власний декодер за відкритим SDK (BSD-3-Clause, © Matthew T. Ashland).
 * Кадр незалежний: коди → пристосовні фільтри → сума й різниця каналів. Не збіглася контрольна сума — замість кадру тиша.
 */
#include "source.h"
#include <algorithm>
#include <cmath>
#include <zlib.h>

namespace {
/** Суми частот переповнення; далі сімнадцятого — кожне важить 1. */
constexpr uint16_t WIDE1[22] = {0, 14824, 28224, 39348, 47855, 53994, 58171, 60926, 62682, 63786, 64463, 64878, 65126, 65276, 65365, 65419, 65450, 65469, 65480, 65487, 65491, 65493};
constexpr uint16_t WIDE2[22] = {0, 19578, 36160, 48417, 56323, 60899, 63265, 64435, 64971, 65232, 65351, 65416, 65447, 65466, 65476, 65482, 65485, 65488, 65490, 65491, 65492, 65493};
/** Межі, між якими параметр Райса лишається той самий. */
constexpr uint32_t floorOf(uint32_t k, uint32_t unit) { return k ? unit << k : 0; }
/** Знак навпаки: +1 відʼємному. `bent` — у версій до 3.95 нуль теж дає −1. */
template <class T> int turn(T v) { return v ? (int)((v >> 30) & 2) - 1 : 0; }
int bent(int v) { return ((v >> 30) & 2) - 1; }
int unfold(uint32_t v) { return v & 1 ? (int)(v >> 1) + 1 : -(int)(v >> 1); }

/** Арифметичний декодер: 3.90–3.98 — двійковий хвіст за параметром Райса, 3.99 — ділення на середнє. */
struct Coder {
  Coder(const Bytes &data, size_t bit, int version) : p_(data.data()), n_(data.size()), at_((bit + 7) / 8 + 1), version_(version), total_(version >= 3990 ? WIDE2 : WIDE1) {
    low_ = (buffer_ = byte()) >> 1;
  }
  struct State {
    uint32_t k = 10, sum = 16384;
  };
  int64_t value(State &s) {
    int64_t v;
    if (version_ >= 3990) {
      uint32_t pivot = std::max(s.sum / 32, 1u), over = symbol();
      for (int again = 0; over == 63; again++) {
        over = take(16) << 16;
        over |= take(16);
        if (over != 1 || again > 3) break;
        pivot = 32768;
        over = symbol();
      }
      uint32_t base;
      if (pivot >= 65536) {
        const int low = 16 - __builtin_clz(pivot);
        base = share((pivot >> low) + 1) << low;
        base += share(1u << low);
      } else base = share(pivot);
      v = (int64_t)over * pivot + base;
    } else {
      uint32_t over = symbol(), k = s.k ? s.k - 1 : 0;
      if (over == 63) k = take(5), over = 0;
      if (k <= 16 || version_ < 3910) v = take((int)k);
      else {
        v = take(16);
        v |= (int64_t)take((int)k - 16) << 16;
      }
      v += (int64_t)over << k;
    }
    s.sum += (uint32_t)((v + 1) / 2) - ((s.sum + 16) >> 5);
    if (s.sum < floorOf(s.k, 16)) s.k--;
    else if (s.k < 27 && s.sum >= floorOf(s.k + 1, 16)) s.k++;
    return v & 1 ? (v >> 1) + 1 : -(v >> 1);
  }
  /** Де в бітах починається наступний канал (3.90–3.92). */
  size_t end() {
    fill();
    return (at_ - 2) * 8;
  }
  bool bad() const { return bad_ || at_ > n_ + 8; }

private:
  uint32_t byte() { return at_ < n_ ? p_[at_++] : (at_++, 0); }
  void fill() {
    while (range_ <= 1u << 23) {
      buffer_ = buffer_ << 8 | byte();
      low_ = low_ << 8 | (buffer_ >> 1 & 255);
      range_ <<= 8;
      if (!range_) bad_ = true, range_ = 1u << 31;
    }
  }
  uint32_t symbol() {
    fill();
    range_ >>= 16;
    const uint32_t v = low_ / range_;
    if (v >= 65536) {
      bad_ = true;
      return 0;
    }
    uint32_t s = 0;
    if (v >= 65493) s = v - 65493 + 21;
    else while (total_[s + 1] <= v) s++;
    const uint32_t from = s > 21 ? 65493 + s - 21 : total_[s], to = s >= 21 ? from + 1 : total_[s + 1];
    low_ -= range_ * from;
    range_ *= to - from;
    return s;
  }
  uint32_t out() {
    if (!range_) {
      bad_ = true;
      range_ = 1;
      return 0;
    }
    const uint32_t v = low_ / range_;
    low_ -= v * range_;
    return v;
  }
  uint32_t take(int bits) {
    fill();
    range_ >>= bits;
    return out();
  }
  uint32_t share(uint32_t parts) {
    fill();
    range_ /= parts;
    return out();
  }
  const uint8_t *p_;
  size_t n_, at_;
  int version_;
  const uint16_t *total_;
  uint32_t low_, range_ = 128, buffer_;
  bool bad_ = false;
};

/** Пристосовний фільтр: множники самі підлаштовуються за знаком похибки. `T` — тип обчислень, `S` — памʼяті. */
template <class T, class S> class Adaptive {
public:
  Adaptive(int order, int shift, bool old) : n_(order), shift_(shift), old_(old), m_((size_t)order), in_((size_t)order + WINDOW), step_((size_t)order + WINDOW) { reset(); }
  void reset() {
    std::fill(m_.begin(), m_.end(), (S)0);
    std::fill(in_.begin(), in_.end(), (S)0);
    std::fill(step_.begin(), step_.end(), (S)0);
    at_ = n_;
    average_ = 0;
  }
  T run(T x, bool interim) {
    const S *in = &in_[(size_t)(at_ - n_)], *step = &step_[(size_t)(at_ - n_)];
    S *m = m_.data();
    T sum = 0;
    // Добуток навмисно 32-бітний: так рахує кодувальник.
    for (int i = 0; i < n_; i++) sum += (int32_t)in[i] * (int32_t)m[i];
    if (x < 0)
      for (int i = 0; i < n_; i++) m[i] = (S)(m[i] + step[i]);
    else if (x > 0)
      for (int i = 0; i < n_; i++) m[i] = (S)(m[i] - step[i]);
    const T half = (T)1 << (shift_ - 1), y = (T)(x + (interim ? (T)(((int64_t)sum + half) >> shift_) : (T)(sum + half) >> shift_));
    S *s = &step_[(size_t)at_];
    if (old_) {
      s[0] = (S)(y ? ((y >> 28) & 8) - 4 : 0);
      s[-4] >>= 1;
      s[-8] >>= 1;
    } else {
      const T size = y < 0 ? -y : y;
      s[0] = (S)(size > average_ * 3 ? ((y >> 25) & 64) - 32 : size > average_ * 4 / 3 ? ((y >> 26) & 32) - 16 : size > 0 ? ((y >> 27) & 16) - 8 : 0);
      average_ += (size - average_) / 16;
      s[-1] >>= 1;
      s[-2] >>= 1;
      s[-8] >>= 1;
    }
    in_[(size_t)at_] = (S)std::clamp<T>(y, -32768, 32767);
    if (++at_ == n_ + WINDOW) {
      std::copy(in_.end() - n_, in_.end(), in_.begin());
      std::copy(step_.end() - n_, step_.end(), step_.begin());
      at_ = n_;
    }
    return y;
  }

private:
  static constexpr int WINDOW = 2048;
  int n_, shift_, at_ = 0;
  bool old_;
  std::vector<S> m_, in_, step_;
  T average_ = 0;
};

struct Predictor {
  virtual ~Predictor() = default;
  virtual void reset() = 0;
  virtual int run(int64_t x, int64_t other, bool interim) = 0;
};
template <class T, class S> class Predict : public Predictor {
public:
  Predict(int version, int level) : before395_(version < 3950) {
    const bool old = version < 3980;
    // Від найкоротшого до найдовшого — у цьому порядку й застосовуємо.
    if (level == 5000) f_ = {{16, 11, old}, {256, 13, old}, {1280, 15, old}};
    if (level == 4000) f_ = {{32, 10, old}, {256, 13, old}};
    if (level == 3000) f_ = {{64, 11, old}};
    if (level == 2000) f_ = {{16, 11, old}};
    reset();
  }
  void reset() override {
    for (auto &f : f_) f.reset();
    s_ = {};
  }
  int run(int64_t x, int64_t other, bool interim) override {
    T v = (T)x;
    for (auto &f : f_) v = f.run(v, interim);
    if (before395_) {
      int *h = s_.h, *m = s_.w;
      const int in = (int)v, p[4] = {h[0], h[0] - h[1], h[1] - h[2], h[2] - h[3]}, y = in + ((p[0] * m[0] + p[1] * m[1] + p[2] * m[2] + p[3] * m[3]) >> 9), way = (in < 0) - (in > 0);
      for (int i = 0; i < 4; i++) m[i] += bent(p[i]) * way;
      h[3] = h[2], h[2] = h[1], h[1] = h[0], h[0] = y;
      return s_.out = y + ((s_.out * 31) >> 5);
    }
    T *a = s_.a, *b = s_.b;
    a[3] = a[2], a[2] = a[1], a[1] = s_.last - a[0], a[0] = s_.last;
    const T now = (T)(int32_t)other - (((T)s_.other * 31) >> 5);
    s_.other = (int32_t)other;
    b[4] = b[3], b[3] = b[2], b[2] = b[1], b[1] = now - b[0], b[0] = now;
    T y;
    if (interim) {
      int64_t pa = 0, pb = 0;
      for (int i = 0; i < 4; i++) pa += (int64_t)a[i] * s_.ma[i];
      for (int i = 0; i < 5; i++) pb += (int64_t)b[i] * s_.mb[i];
      y = v + (T)((pa + (pb >> 1)) >> 10);
    } else {
      const T pa = a[0] * s_.ma[0] + a[1] * s_.ma[1] + a[2] * s_.ma[2] + a[3] * s_.ma[3], pb = b[0] * s_.mb[0] + b[1] * s_.mb[1] + b[2] * s_.mb[2] + b[3] * s_.mb[3] + b[4] * s_.mb[4];
      y = v + ((pa + (pb >> 1)) >> 10);
    }
    const int way = (v < 0) - (v > 0);
    for (int i = 0; i < 4; i++) s_.ma[i] += turn(a[i]) * way;
    for (int i = 0; i < 5; i++) s_.mb[i] += turn(b[i]) * way;
    s_.last = y;
    return s_.out = (int32_t)(y + (((T)s_.out * 31) >> 5));
  }

private:
  bool before395_;
  std::vector<Adaptive<T, S>> f_;
  struct {
    T a[4] = {}, b[5] = {}, ma[4] = {360, 317, -109, 98}, mb[5] = {}, last = 0;
    int32_t out = 0, other = 0;
    int h[4] = {}, w[4] = {360, 317, -109, 98};
  } s_;
};

/** Передбачення 3.80–3.92: канал — цілим масивом. */
void restoreOld(std::vector<int> &v, int version, int level) {
  const int n = (int)v.size();
  if (level == 1000) {
    if (n < 3) return;
    int m = 375, a = v[1], b = v[0], out = v[1];
    for (int i = 2; i < n; i++) {
      const int x = v[(size_t)i], p = 2 * a - b;
      b = a;
      a = x + ((p * m) >> 9);
      m += (x ^ p) > 0 ? 1 : -1;
      out = v[(size_t)i] = a + out;
    }
    return;
  }
  const bool extra = level == 4000, late = version >= 3830;
  const int first = level == 2000 ? 4 : level == 3000 ? 16 : late ? 256 : 128;
  if (n < (level == 2000 ? 8 : level == 3000 ? 20 : first + 6)) return;
  int m2 = 64, m3 = 115, m4 = 64, m5 = 740, m6 = 0;
  const int *e = &v[(size_t)first];
  int p4 = e[-1], p3 = (e[-1] - e[-2]) * 2, p2 = e[-1] + (e[-3] - e[-2]) * 8, before = e[-2], p7 = 2 * e[-1] - e[-2];
  int m16[16] = {}, in16[16] = {}, m8[9] = {}, in8[9] = {};
  if (level == 3000) std::copy(e - 16, e, in16);
  std::vector<int16_t> m((size_t)first), in, way;
  if (extra) {
    in.resize((size_t)n), way.resize((size_t)n);
    for (int i = 0; i < first; i++) in[(size_t)i] = (int16_t)v[(size_t)i], way[(size_t)i] = (int16_t)bent(v[(size_t)i]);
  }
  int held = e[-1];
  for (int i = 1; i < first; i++) v[(size_t)i] += v[(size_t)i - 1];
  int out = v[(size_t)first - 1];
  for (int i = first; i < n; i++) {
    int x = v[(size_t)i];
    if (level == 3000) {
      int sum = 0;
      const int d = (x > 0) - (x < 0);
      for (int k = 0; k < 16; k++) sum += in16[k] * m16[k], m16[k] += bent(in16[k]) * d;
      x -= sum >> 9;
      std::copy(in16 + 1, in16 + 16, in16);
      in16[15] = x;
    } else if (extra) {
      if (late) {
        int sum = 0;
        const int d = (x > 0) - (x < 0);
        in8[0] = x;
        for (int k = 8; k; k--) sum += in8[k] * m8[k], m8[k] += bent(in8[k]) * d, in8[k] = in8[k - 1];
        x -= sum >> 9;
      }
      const int16_t *h = &in[(size_t)(i - first)], *w = &way[(size_t)(i - first)];
      int sum = 0;
      for (int k = 0; k < first; k++) sum += h[k] * m[(size_t)k];
      if (x > 0)
        for (int k = 0; k < first; k++) m[(size_t)k] = (int16_t)(m[(size_t)k] + w[k]);
      else if (x < 0)
        for (int k = 0; k < first; k++) m[(size_t)k] = (int16_t)(m[(size_t)k] - w[k]);
      x -= sum >> (late ? 12 : 11);
      in[(size_t)i] = (int16_t)x, way[(size_t)i] = (int16_t)bent(x);
    }
    int y = x + ((p2 * m2 + p3 * m3 + p4 * m4) >> 11);
    int d = (x > 0) - (x < 0);
    m2 -= bent(p2) * d, m3 -= bent(p3) * 4 * d, m4 -= bent(p4) * 4 * d;
    p2 = y + (before - p4) * 8, p3 = (y - p4) * 2, before = p4, p4 = y;
    y += (p7 * m5 - held * m6) >> (extra && late ? 11 : 10);
    d = (p4 > 0) - (p4 < 0);
    m5 -= bent(p7) * 2 * d, m6 += bent(held) * d;
    p7 = 2 * y - held, held = y;
    out = v[(size_t)i] = y + ((out * 31) >> 5);
  }
}

class Ape : public PcmSource {
public:
  int open(std::unique_ptr<File> f) {
    file_ = std::move(f);
    int64_t start = 0;
    uint8_t h[80];
    if (!file_->readAt(0, h, 10)) return AK_ERR_FORMAT;
    if (!memcmp(h, "ID3", 3)) {
      start = 10 + ((h[6] & 127) << 21 | (h[7] & 127) << 14 | (h[8] & 127) << 7 | (h[9] & 127)) + (h[5] & 16 ? 10 : 0);
      // Після тегу буває набивка.
      const Bytes pad = file_->part(start, std::min<int64_t>(65536, file_->size() - start), 65536);
      size_t i = 0;
      while (i < pad.size() && !pad[i]) i++;
      start += (int64_t)i;
    }
    if (!file_->readAt(start, h, 32) || memcmp(h, "MAC", 3) || (h[3] != ' ' && h[3] != 'F')) return AK_ERR_FORMAT;
    version_ = le16(h + 4);
    int64_t table, count;
    uint32_t last;
    if (version_ >= 3980) {
      if (!file_->readAt(start, h, 52)) return AK_ERR_FORMAT;
      const int64_t head = start + le32(h + 8);
      table = head + le32(h + 12);
      count = le32(h + 16) / 4;
      if (!file_->readAt(head, h, 24)) return AK_ERR_FORMAT;
      level_ = le16(h), flags_ = le16(h + 2), per_ = le32(h + 4), last = le32(h + 8), frames_ = le32(h + 12);
      info.bits = le16(h + 16), info.channels = le16(h + 18), info.rate = (int)le32(h + 20);
    } else {
      level_ = le16(h + 6), flags_ = le16(h + 8), info.channels = le16(h + 10), info.rate = (int)le32(h + 12), frames_ = le32(h + 24), last = le32(h + 28);
      info.bits = flags_ & 1 ? 8 : flags_ & 8 ? 24 : 16;
      per_ = version_ >= 3950 ? 294912 : version_ >= 3900 || level_ == 4000 ? 73728 : 9216;
      const uint32_t wave = flags_ & 32 ? 0 : le32(h + 16);
      table = start + 32 + (flags_ & 4 ? 4 : 0);
      count = frames_;
      if (flags_ & 16) {
        if (!file_->readAt(table, h, 4)) return AK_ERR_FORMAT;
        count = le32(h);
        table += 4;
      }
      table += wave;
    }
    // Старіші за 3.80 — до 2000 року.
    if (version_ < 3800 || info.rate < 1 || info.channels < 1 || info.channels > 32 || info.bits % 8 || info.bits < 8 || info.bits > 32) return AK_ERR_FORMAT;
    if (level_ < 1000 || level_ > (version_ < 3950 ? 4000 : 5000) || level_ % 1000 || (version_ < 3930 && info.channels > 2)) return AK_ERR_FORMAT;
    if (!frames_ || !per_ || per_ > 10'000'000 || last > per_ || count < 1 || table + count * 4 > file_->size()) return AK_ERR_FORMAT;
    const Bytes t = file_->part(table, count * 4, 64 << 20);
    for (size_t i = 0; i + 4 <= t.size() && at_.size() < frames_; i += 4) {
      int64_t to = start + le32(&t[i]);
      // Таблиця 32-бітна: у файлі за 4 ГБ числа починаються спочатку.
      while (!at_.empty() && to < at_.back()) to += (int64_t)1 << 32;
      at_.push_back(to);
    }
    if (at_.empty() || at_[0] < table) return AK_ERR_FORMAT;
    if (version_ == 3800) bit_ = file_->part(table + count * 4, count, 16 << 20);
    last_ = last;
    strcpy(info.format, "ape");
    info.out_rate = info.rate;
    info.lossless = 1;
    info.subsongs = 1;
    setLength((int64_t)(frames_ - 1) * per_ + last);
    info.bitrate_kbps = info.duration > 0 ? (int)(file_->size() * 8 / info.duration / 1000) : 0;
    if (version_ >= 3930)
      for (int c = 0; c < info.channels; c++) {
        if (info.bits == 32) predict_.push_back(std::make_unique<Predict<int64_t, int32_t>>(version_, level_));
        else predict_.push_back(std::make_unique<Predict<int32_t, int16_t>>(version_, level_));
      }
    return 0;
  }

protected:
  int64_t locate(int64_t frame) override {
    now_ = frame / per_;
    return now_ * per_;
  }
  int pull(std::vector<double> &out) override {
    if (now_ >= (int64_t)at_.size() || now_ >= frames_ || at_[(size_t)now_] >= file_->size()) return AK_EOF;
    const size_t n = now_ + 1 == frames_ ? last_ : per_, ch = (size_t)info.channels;
    const int64_t from = at_[(size_t)now_];
    // Слова по 4 байти, старшим уперед; відлік — від першого кадру.
    const int64_t odd = version_ == 3800 ? 0 : (from - at_[0]) % 4, most = (int64_t)(n * ch * (size_t)(info.bits / 8 + 2)) + 65536;
    Bytes d = file_->part(from - odd, std::min({file_->size() - from, (size_t)now_ + 1 < at_.size() ? at_[(size_t)now_ + 1] - from + 4 : most, most}) + odd, 1 << 30);
    d.resize((d.size() + 3) & ~(size_t)3);
    for (size_t i = 0; i < d.size(); i += 4) std::swap(d[i], d[i + 3]), std::swap(d[i + 1], d[i + 2]);
    const size_t bit = (size_t)odd * 8 + ((size_t)now_ < bit_.size() ? bit_[(size_t)now_] : 0);
    Bytes raw(n * ch * (size_t)info.bits / 8);
    bool ok = decode(d, bit, n, raw);
    // Кілька років (5.01–8.50) 24-бітні файли кодувалися ширшими числами; у заголовку цього не видно.
    if (!ok && !stop && info.bits == 24 && version_ >= 3950) {
      interim_ = !interim_;
      if (!(ok = decode(d, bit, n, raw))) interim_ = !interim_;
    }
    if (stop) return AK_EOF;
    now_++;
    std::vector<double> v(n * ch);
    if (ok) unpack(raw, v);
    mixdown(v.data(), (int)n, (int)ch, wavRoles((int)ch), out);
    return 1;
  }

private:
  bool decode(const Bytes &d, size_t bit, size_t n, Bytes &raw) {
    Bits b(d.data(), d.size());
    b.skip(bit);
    const bool sum = version_ < 3930 && !(flags_ & 2);
    uint32_t want, special = 0;
    if (sum) {
      want = (uint32_t)b.zeros() << 30;
      want |= b.get(30);
      if (!want) special = 3;
    } else {
      want = b.get(32);
      if (version_ > 3820) {
        if (want >> 31) special = b.get(32);
        want &= 0x7FFFFFFF;
      }
    }
    const int ch = info.channels;
    const bool silent = ch == 1 ? special & 1 : ch == 2 && (special & 3) == 3, same = ch == 2 && special & 4;
    uint32_t loud = 0;
    uint8_t *to = raw.data();
    if (version_ < 3930) {
      std::vector<int> x[2];
      for (int c = 0; c < ch; c++) {
        x[c].assign(n, 0);
        if (silent || (c && same)) continue;
        if (!(version_ >= 3900 ? ranged(d, b, x[c]) : version_ >= 3860 ? rice(b, x[c]) : riceOld(b, x[c])) || stop) return false;
        restoreOld(x[c], version_, level_);
      }
      for (size_t i = 0; i < n; i++) {
        int v[2] = {x[0][i], ch > 1 ? x[1][i] : 0};
        join(v, to);
        if (ch > 1) loud += (uint32_t)abs(v[0]) + (uint32_t)abs(v[1]);
        else loud += (uint32_t)abs(v[0]);
      }
    } else {
      Coder c(d, b.at(), version_);
      Coder::State s[32];
      for (auto &p : predict_) p->reset();
      int v[32] = {}, before = 0;
      for (size_t i = 0; i < n; i++) {
        if (!(i & 4095) && (stop || c.bad())) return false;
        if (silent) {
        } else if (ch == 2 && !same && version_ >= 3950) {
          const int64_t y = c.value(s[1]), x = c.value(s[0]);
          v[1] = predict_[1]->run(y, before, interim_);
          before = v[0] = predict_[0]->run(x, v[1], interim_);
        } else
          for (int k = 0; k < (same ? 1 : ch); k++) v[k] = predict_[(size_t)k]->run(c.value(s[k]), 0, interim_);
        int w[32];
        std::copy(v, v + ch, w);
        join(w, to);
      }
      if (c.bad()) return false;
    }
    if (sum) return loud == want;
    const uint32_t crc = (uint32_t)crc32(0, raw.data(), (uInt)raw.size());
    return (version_ > 3820 ? crc >> 1 : crc) == want;
  }

  /** Середнє й різниця → канали; далі байтами, як у WAV. */
  void join(int *v, uint8_t *&to) const {
    const int ch = info.channels, size = info.bits / 8;
    auto pair = [&](int i) {
      v[i] -= v[i + 1] / 2;
      v[i + 1] += v[i];
    };
    if (ch == 2) pair(0);
    else if (ch > 2 && (size == 2 || size == 3) && ch != 3 && ch != 5) {
      pair(0);
      if (ch == 4) pair(2);
      else pair(4);
      if (ch >= 8) pair(6);
    }
    for (int c = 0; c < ch; c++) {
      const uint32_t u = (uint32_t)v[c] + (size == 1 && version_ > 3830 ? 128 : 0);
      for (int k = 0; k < size; k++) *to++ = (uint8_t)(u >> (k * 8));
    }
  }
  void unpack(const Bytes &raw, std::vector<double> &v) const {
    const int size = info.bits / 8;
    const bool real = flags_ & 4096 && size == 4;
    const uint8_t *p = raw.data();
    for (double &x : v) {
      uint32_t u = 0;
      for (int k = 0; k < size; k++) u |= (uint32_t)p[k] << (k * 8);
      p += size;
      if (real) {
        // Числа з комою переставлено так, щоб зростали, як цілі.
        u = (u & 0xC3FFFFFF) | (~(u & 0x3C000000) ^ 0xC3FFFFFF);
        if (u >> 31) u = ~u | 0x80000000;
        float f;
        memcpy(&f, &u, 4);
        x = std::isfinite(f) ? f : 0;
      } else if (size == 1) x = ((int)u - 128) / 128.0;
      else x = (int32_t)(u << (32 - size * 8)) / 2147483648.0;
    }
  }

  bool ranged(const Bytes &d, Bits &b, std::vector<int> &x) {
    Coder c(d, b.at(), version_);
    Coder::State s;
    for (int &v : x) {
      v = (int)c.value(s);
      if (c.bad()) return false;
    }
    b.skip(c.end() - b.at());
    return true;
  }
  bool rice(Bits &b, std::vector<int> &x) {
    uint32_t k = 10, sum = 16384;
    for (int &v : x) {
      uint32_t over = (uint32_t)b.zeros();
      if (version_ > 3880) k += over / 16 * 4, over %= 16;
      if (k > 27 || b.over()) return false;
      const uint32_t u = over << k | b.get((int)k);
      sum += u - ((sum + 8) >> 4);
      if (sum < floorOf(k, 16)) k--;
      else if (k < 27 && sum >= floorOf(k + 1, 16)) k++;
      v = unfold(u);
    }
    return !b.over();
  }
  /** До 3.86: параметр — за сумою останніх 64 чисел. */
  bool riceOld(Bits &b, std::vector<int> &x) {
    auto width = [](uint32_t v) { return v ? 32 - (uint32_t)__builtin_clz(v) : 0; };
    uint32_t k = 10, sum = 0;
    for (size_t i = 0; i < x.size(); i++) {
      const uint32_t u = (uint32_t)b.zeros() << k, v = u | b.get((int)k);
      if (b.over()) return false;
      x[i] = (int)v;
      sum += v;
      if (i < 64) {
        if (i == 4) k = width(sum / 10);
        else if (i > 4) k = width(sum / (uint32_t)(i + 1) / 2);
        if (i == 63) k = width(sum >> 7);
      } else {
        sum -= (uint32_t)x[i - 64];
        while (sum < floorOf(k, 64)) k--;
        while (k < 25 && sum >= floorOf(k + 1, 64)) k++;
      }
      if (k > 25) return false;
    }
    for (int &v : x) v = unfold((uint32_t)v);
    return true;
  }

  std::unique_ptr<File> file_;
  int version_ = 0, level_ = 0;
  uint32_t flags_ = 0, per_ = 1, last_ = 0, frames_ = 0;
  int64_t now_ = 0;
  bool interim_ = false;
  std::vector<int64_t> at_;
  Bytes bit_;
  std::vector<std::unique_ptr<Predictor>> predict_;
};
} // namespace

AkSource *openApe(std::unique_ptr<File> &file, int *error) {
  auto s = std::make_unique<Ape>();
  if (const int e = s->open(std::move(file))) {
    *error = e;
    return nullptr;
  }
  return s.release();
}
