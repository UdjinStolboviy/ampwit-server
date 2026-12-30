/** Перерахунок частоти й кодування у FLAC 24 біти, WAV (веб-плеєр, DLNA) або Opus (компактна копія на телефон). */
#include "source.h"
#include "opus.h"
#include <algorithm>
#include <cmath>
#include <numeric>

// ── Перерахунок частоти ─────────────────────────────────────────────────────

/**
 * Поліфазний фільтр з лінійною фазою: sinc × вікно Кайзера (β 12, ≈ −118 дБ), 160 відводів на фазу.
 * Вхідний відлік 0 збігається з вихідним 0; хвіст віддає `process` без входу.
 */
struct AkResampler {
  int64_t from, to;
  int taps;
  /** Скільки готових фаз; коли дріб нескоротний — проміжні фази лінійно. */
  int phases;
  std::vector<double> h;
  std::vector<double> in; // стерео
  /** Номер вхідного кадру, що лежить у `in[0]`, і місце наступного вихідного: ціле + дріб/to. */
  int64_t base = 0, at = 0, part = 0, fed = 0, made = 0;
  bool ended = false;

  AkResampler(int a, int b) {
    const int g = std::gcd(a, b);
    from = a / g;
    to = b / g;
    const double k = std::min(1.0, to / (double)from) * 0.965;
    taps = (int)std::ceil(160 / std::min(1.0, to / (double)from) / 2) * 2;
    phases = to <= 2048 ? (int)to : 2048;
    h.resize((size_t)(phases + 1) * taps);
    auto bessel = [](double x) {
      double s = 1, t = 1;
      for (int i = 1; i < 80; i++) t *= x * x / (4.0 * i * i), s += t;
      return s;
    };
    const double norm = bessel(12);
    for (int p = 0; p <= phases; p++) {
      double sum = 0;
      double *c = &h[(size_t)p * taps];
      for (int i = 0; i < taps; i++) {
        const double t = i - (taps / 2 - 1) - p / (double)phases, w = 2 * t / taps, x = M_PI * t * k;
        c[i] = (std::abs(x) < 1e-12 ? 1 : sin(x) / x) * (std::abs(w) >= 1 ? 0 : bessel(12 * sqrt(1 - w * w)) / norm);
        sum += c[i];
      }
      for (int i = 0; i < taps; i++) c[i] /= sum;
    }
    reset();
  }
  void reset() {
    in.assign((size_t)(taps / 2 - 1) * 2, 0);
    base = -(taps / 2 - 1);
    at = part = fed = made = 0;
    ended = false;
  }
  int process(const double *x, int n, double *out, int room) {
    if (x && n > 0) {
      in.insert(in.end(), x, x + (size_t)n * 2);
      fed += n;
    } else if (!x && !ended) {
      in.insert(in.end(), (size_t)taps * 2, 0.0);
      ended = true;
    }
    const int64_t have = base + (int64_t)in.size() / 2;
    const int64_t total = ended ? (fed * to + from - 1) / from : INT64_MAX;
    int done = 0;
    while (done < room && made < total && at + taps / 2 < have) {
      const double *s = &in[(size_t)(at - (taps / 2 - 1) - base) * 2];
      double l = 0, r = 0;
      if (phases == to) {
        const double *c = &h[(size_t)part * taps];
        for (int i = 0; i < taps; i++) l += s[i * 2] * c[i], r += s[i * 2 + 1] * c[i];
      } else {
        const double p = part / (double)to * phases;
        const int q = (int)p;
        const double f = p - q, *c = &h[(size_t)q * taps], *d = c + taps;
        for (int i = 0; i < taps; i++) {
          const double w = c[i] + (d[i] - c[i]) * f;
          l += s[i * 2] * w, r += s[i * 2 + 1] * w;
        }
      }
      *out++ = l;
      *out++ = r;
      done++;
      made++;
      part += from;
      at += part / to;
      part %= to;
    }
    const int64_t drop = std::min<int64_t>(at - (taps / 2 - 1) - base, (int64_t)in.size() / 2);
    if (drop > 4096 || (drop > 0 && (int64_t)in.size() / 2 > 4 * taps)) {
      in.erase(in.begin(), in.begin() + (long)(drop * 2));
      base += drop;
    }
    return done;
  }
};
AkResampler *ak_resampler_new(int from, int to) { return from > 0 && to > 0 ? new AkResampler(from, to) : nullptr; }
int ak_resampler_process(AkResampler *r, const double *in, int n, double *out, int room) { return r->process(in, n, out, room); }
void ak_resampler_reset(AkResampler *r) { r->reset(); }
void ak_resampler_free(AkResampler *r) { delete r; }

// ── Запис ───────────────────────────────────────────────────────────────────

namespace {
class Writer {
public:
  virtual ~Writer() = default;
  virtual bool begin(FILE *f, int rate) = 0;
  virtual bool put(const int32_t *stereo, int frames) = 0;
  virtual bool end() = 0;
};

class WavWriter : public Writer {
public:
  bool begin(FILE *f, int rate) override {
    f_ = f;
    rate_ = rate;
    return header();
  }
  bool put(const int32_t *s, int n) override {
    Bytes b((size_t)n * 6);
    for (int i = 0; i < n * 2; i++)
      for (int k = 0; k < 3; k++) b[i * 3 + k] = (uint8_t)(s[i] >> (k * 8));
    size_ += b.size();
    return fwrite(b.data(), 1, b.size(), f_) == b.size();
  }
  bool end() override { return !fseek(f_, 0, SEEK_SET) && header(); }

private:
  bool header() {
    const uint32_t n = (uint32_t)std::min<uint64_t>(size_, 0xFFFFFFFFu - 36);
    Bytes h;
    auto le = [&](uint32_t v, int bytes) { for (int i = 0; i < bytes; i++) h.push_back((uint8_t)(v >> (i * 8))); };
    auto tag = [&](const char *t) { h.insert(h.end(), t, t + 4); };
    tag("RIFF"), le(n + 36, 4), tag("WAVE"), tag("fmt "), le(16, 4), le(1, 2), le(2, 2), le((uint32_t)rate_, 4), le((uint32_t)rate_ * 6, 4), le(6, 2), le(24, 2), tag("data"), le(n, 4);
    return fwrite(h.data(), 1, h.size(), f_) == h.size();
  }
  FILE *f_ = nullptr;
  int rate_ = 0;
  uint64_t size_ = 0;
};

/** Ogg Opus, стерео 48 кГц, 160 кбіт/с VBR: на слух — як оригінал. Перші відліки кодера й добивання кінця записано в заголовку, тож стик треків лишається без паузи. */
class OpusWriter : public Writer {
public:
  ~OpusWriter() override { if (enc_) opus_encoder_destroy(enc_); }
  bool begin(FILE *f, int) override {
    f_ = f;
    int e = 0;
    enc_ = opus_encoder_create(RATE, 2, OPUS_APPLICATION_AUDIO, &e);
    if (!enc_ || e) return false;
    opus_encoder_ctl(enc_, OPUS_SET_BITRATE(160000));
    opus_encoder_ctl(enc_, OPUS_SET_COMPLEXITY(9));
    opus_encoder_ctl(enc_, OPUS_SET_LSB_DEPTH(24));
    opus_int32 skip = 0;
    opus_encoder_ctl(enc_, OPUS_GET_LOOKAHEAD(&skip));
    skip_ = skip;
    Bytes h = text("OpusHead");
    h.insert(h.end(), {1, 2, (uint8_t)skip, (uint8_t)(skip >> 8), (uint8_t)(RATE & 255), (uint8_t)(RATE >> 8 & 255), (uint8_t)(RATE >> 16), 0, 0, 0, 0});
    add(h);
    if (!flush(0, 2)) return false;
    Bytes t = text("OpusTags");
    t.insert(t.end(), {6, 0, 0, 0, 'A', 'm', 'p', 'w', 'i', 't', 0, 0, 0, 0});
    add(t);
    return flush(0, 0);
  }
  bool put(const int32_t *s, int n) override {
    total_ += (uint64_t)n;
    for (int i = 0; i < n * 2; i++) {
      pcm_.push_back((float)(s[i] / 8388608.0));
      if (pcm_.size() == FRAME * 2 && !frame()) return false;
    }
    return true;
  }
  bool end() override {
    // Кодер віддає звук із запізненням: доганяємо тишею, а зайве відріже позиція останньої сторінки.
    const uint64_t last = total_ + (uint64_t)skip_;
    while (done_ + held_ * FRAME < last) {
      pcm_.resize(FRAME * 2, 0.f);
      if (!frame(true)) return false;
    }
    return flush(last, 4);
  }

private:
  static constexpr int RATE = 48000;
  static constexpr size_t FRAME = 960;
  static Bytes text(const char *s) { return Bytes(s, s + strlen(s)); }
  void add(const Bytes &p) {
    for (size_t n = p.size();; n -= 255) {
      lace_.push_back((uint8_t)std::min<size_t>(n, 255));
      if (n < 255) break;
    }
    body_.insert(body_.end(), p.begin(), p.end());
  }
  bool frame(bool ending = false) {
    Bytes p(4000);
    const int n = opus_encode_float(enc_, pcm_.data(), (int)FRAME, p.data(), (int)p.size());
    pcm_.clear();
    if (n < 1) return false;
    p.resize((size_t)n);
    // Секунда на сторінку; останню пише `end` — з позначкою кінця.
    if (held_ == 50 || lace_.size() + p.size() / 255 + 1 > 255) {
      done_ += held_ * FRAME;
      held_ = 0;
      if (!flush(ending ? std::min(done_, total_ + (uint64_t)skip_) : done_, 0)) return false;
    }
    add(p);
    held_++;
    return true;
  }
  bool flush(uint64_t at, uint8_t flags) {
    Bytes h = text("OggS");
    h.push_back(0), h.push_back(flags);
    auto le = [&](uint64_t v, int bytes) { for (int i = 0; i < bytes; i++) h.push_back((uint8_t)(v >> (i * 8))); };
    le(at, 8), le(1, 4), le(page_++, 4), le(0, 4);
    h.push_back((uint8_t)lace_.size());
    h.insert(h.end(), lace_.begin(), lace_.end());
    h.insert(h.end(), body_.begin(), body_.end());
    const uint32_t crc = oggCrc(h);
    for (int k = 0; k < 4; k++) h[22 + (size_t)k] = (uint8_t)(crc >> (k * 8));
    lace_.clear();
    body_.clear();
    return fwrite(h.data(), 1, h.size(), f_) == h.size();
  }
  FILE *f_ = nullptr;
  OpusEncoder *enc_ = nullptr;
  std::vector<float> pcm_;
  Bytes lace_, body_;
  uint64_t total_ = 0, done_ = 0;
  size_t held_ = 0;
  uint32_t page_ = 0;
  int skip_ = 0;
};

class PutBits {
public:
  Bytes b;
  void put(uint32_t v, int n) {
    for (; n > 0;) {
      const int take = std::min(n, 8 - used_);
      cur_ = cur_ << take | ((v >> (n - take)) & ((1u << take) - 1));
      used_ += take;
      n -= take;
      if (used_ == 8) b.push_back((uint8_t)cur_), cur_ = 0, used_ = 0;
    }
  }
  void zeros(uint32_t n) {
    for (; n >= 24; n -= 24) put(0, 24);
    put(0, (int)n);
  }
  void align() {
    if (used_) put(0, 8 - used_);
  }

private:
  uint32_t cur_ = 0;
  int used_ = 0;
};

/** FLAC: блоки по 4096, найкраще з L/R, L/S, M/S, передбачення LPC (до 8 порядку) або сталі, залишки — кодом Райса. */
class FlacWriter : public Writer {
public:
  bool begin(FILE *f, int rate) override {
    f_ = f;
    rate_ = rate;
    for (int i = 0; i < SIZE; i++) {
      const double t = 2.0 * i / (SIZE - 1) - 1;
      window_[i] = 1 - t * t;
    }
    return header();
  }
  bool put(const int32_t *s, int n) override {
    for (int i = 0; i < n; i++) {
      block_[0].push_back(s[i * 2]);
      block_[1].push_back(s[i * 2 + 1]);
      if (block_[0].size() == SIZE && !frame()) return false;
    }
    return true;
  }
  bool end() override { return (block_[0].empty() || frame()) && !fseek(f_, 0, SEEK_SET) && header(); }

private:
  static const int SIZE = 4096;
  struct Plan {
    int order = 0, shift = 0, param = 0, parts = 0; // порядок < 0 — LPC
    int coef[8] = {};
    std::vector<int32_t> rest;
    std::vector<int> rice;
    uint64_t bits = UINT64_MAX;
  };
  bool header() {
    PutBits b;
    b.put(0x664C6143, 32);
    b.put(0x80, 8);
    b.put(34, 24);
    b.put(SIZE, 16);
    b.put(SIZE, 16);
    b.put(0, 24);
    b.put(0, 24);
    b.put((uint32_t)rate_, 20);
    b.put(1, 3);
    b.put(23, 5);
    b.put((uint32_t)(total_ >> 32 & 15), 4);
    b.put((uint32_t)total_, 32);
    for (int i = 0; i < 4; i++) b.put(0, 32); // MD5 не рахуємо: нулі — «невідомо»
    return fwrite(b.b.data(), 1, b.b.size(), f_) == b.b.size();
  }
  static uint32_t fold(int32_t v) { return (uint32_t)v << 1 ^ (uint32_t)(v >> 31); }
  static void price(Plan &p, int n, int order, int depth) {
    // Скільки частин і з яким параметром — найменше бітів.
    p.bits = UINT64_MAX;
    for (int parts = 0; parts <= 5; parts++) {
      if (n % (1 << parts) || n >> parts <= order) break;
      uint64_t sum = 0;
      std::vector<int> rice;
      for (int k = 0, i = 0; k < 1 << parts; k++) {
        const int count = (n >> parts) - (k ? 0 : order);
        uint64_t s = 0;
        for (int j = 0; j < count; j++) s += fold(p.rest[i + j]);
        int r = 0;
        while (r < 29 && (uint64_t)count << (r + 1) < s) r++;
        uint64_t best = UINT64_MAX;
        for (int t = std::max(0, r - 1); t <= std::min(30, r + 1); t++) {
          uint64_t bits = (uint64_t)count * (t + 1);
          for (int j = 0; j < count; j++) bits += fold(p.rest[i + j]) >> t;
          if (bits < best) best = bits, r = t;
        }
        rice.push_back(r);
        sum += best + 5;
        i += count;
      }
      if (sum < p.bits) p.bits = sum, p.parts = parts, p.rice = rice;
    }
    p.bits += (uint64_t)order * depth;
  }
  Plan plan(const std::vector<int32_t> &x, int depth) const {
    const int n = (int)x.size();
    Plan best;
    std::vector<int64_t> d(x.begin(), x.end());
    int order = 0;
    uint64_t least = UINT64_MAX;
    std::vector<std::vector<int64_t>> diff = {d};
    for (int k = 0; k <= 4 && k < n; k++) {
      if (k) {
        for (int i = n - 1; i >= k; i--) d[i] -= d[i - 1];
        diff.push_back(d);
      }
      uint64_t s = 0;
      for (int i = 4; i < n; i++) s += (uint64_t)std::llabs(d[i]);
      if (s < least) least = s, order = k;
    }
    auto fits = [](const std::vector<int64_t> &v, int from) { return std::all_of(v.begin() + from, v.end(), [](int64_t e) { return e > -(1ll << 30) && e < 1ll << 30; }); };
    while (order && !fits(diff[order], order)) order--;
    best.order = order;
    best.rest.assign(diff[order].begin() + order, diff[order].end());
    price(best, n, order, depth);
    if (n < 64) return best;
    // LPC 8-го порядку: автокореляція, Левінсон — Дурбін, 14-бітні коефіцієнти.
    const int m = 8;
    double r[m + 1] = {}, a[m] = {};
    std::vector<double> w(n);
    for (int i = 0; i < n; i++) w[i] = x[i] * window_[(size_t)((int64_t)i * (SIZE - 1) / (n - 1))];
    for (int k = 0; k <= m; k++)
      for (int i = k; i < n; i++) r[k] += w[i] * w[i - k];
    double e = r[0] * (1 + 1e-9);
    if (e <= 0) return best;
    for (int i = 0; i < m; i++) {
      double k = r[i + 1];
      for (int j = 0; j < i; j++) k -= a[j] * r[i - j];
      k /= e;
      double t[m];
      std::copy(a, a + m, t);
      for (int j = 0; j < i; j++) a[j] = t[j] - k * t[i - 1 - j];
      a[i] = k;
      e *= 1 - k * k;
      if (e <= 0) return best;
    }
    double top = 0;
    for (double c : a) top = std::max(top, std::abs(c));
    int shift = 13 - (int)std::ceil(std::log2(top + 1e-12));
    shift = std::max(0, std::min(15, shift));
    if (top * (1 << shift) > 8191) return best;
    Plan lpc;
    lpc.order = -m;
    lpc.shift = shift;
    double carry = 0;
    for (int i = 0; i < m; i++) {
      carry += a[i] * (1 << shift);
      lpc.coef[i] = (int)std::max(-8192.0, std::min(8191.0, std::round(carry)));
      carry -= lpc.coef[i];
    }
    lpc.rest.resize(n - m);
    for (int i = m; i < n; i++) {
      int64_t s = 0;
      for (int k = 0; k < m; k++) s += (int64_t)lpc.coef[k] * x[i - 1 - k];
      const int64_t v = x[i] - (s >> shift);
      if (std::llabs(v) >= 1ll << 30) return best;
      lpc.rest[i - m] = (int32_t)v;
    }
    price(lpc, n, m, depth);
    lpc.bits += 9 + m * 14;
    return lpc.bits < best.bits ? lpc : best;
  }
  static void write(PutBits &b, const std::vector<int32_t> &x, const Plan &p, int depth) {
    const int n = (int)x.size(), order = std::abs(p.order);
    if (std::all_of(x.begin(), x.end(), [&](int32_t v) { return v == x[0]; })) {
      b.put(0, 8);
      b.put((uint32_t)x[0], depth);
      return;
    }
    b.put(p.order < 0 ? (uint32_t)(31 + order) << 1 : (uint32_t)(8 + order) << 1, 8);
    for (int i = 0; i < order; i++) b.put((uint32_t)x[i], depth);
    if (p.order < 0) {
      b.put(13, 4);
      b.put((uint32_t)p.shift, 5);
      for (int i = 0; i < order; i++) b.put((uint32_t)p.coef[i], 14);
    }
    b.put(1, 2);
    b.put((uint32_t)p.parts, 4);
    for (int k = 0, i = 0; k < 1 << p.parts; k++) {
      const int r = p.rice[k];
      b.put((uint32_t)r, 5);
      for (int c = (n >> p.parts) - (k ? 0 : order); c; c--) {
        const uint32_t v = fold(p.rest[i++]);
        b.zeros(v >> r);
        b.put(1, 1);
        b.put(v, r);
      }
    }
  }
  bool frame() {
    auto &l = block_[0], &r = block_[1];
    const int n = (int)l.size();
    std::vector<int32_t> mid(n), side(n);
    for (int i = 0; i < n; i++) mid[i] = (l[i] + r[i]) >> 1, side[i] = l[i] - r[i];
    const Plan pl = plan(l, 24), pr = plan(r, 24), pm = plan(mid, 24), ps = plan(side, 25);
    const uint64_t cost[4] = {pl.bits + pr.bits, pl.bits + ps.bits, ps.bits + pr.bits, pm.bits + ps.bits};
    const int mode = (int)(std::min_element(cost, cost + 4) - cost);
    PutBits b;
    b.put(0xFFF8, 16);
    b.put(n == SIZE ? 12 : 7, 4);
    b.put(0, 4);
    b.put(mode ? 7 + (uint32_t)mode : 1, 4);
    b.put(6 << 1, 4);
    // Номер кадру — кодом на кшталт UTF-8.
    const uint32_t k = number_++;
    if (k < 0x80) b.put(k, 8);
    else {
      int more = k < 0x800 ? 1 : k < 0x10000 ? 2 : k < 0x200000 ? 3 : k < 0x4000000 ? 4 : 5;
      b.put(((0xFF00u >> (more + 1)) & 0xFF) | k >> (6 * more), 8);
      while (more--) b.put(0x80 | (k >> (6 * more) & 63), 8);
    }
    if (n != SIZE) b.put((uint32_t)n - 1, 16);
    uint8_t c8 = 0;
    for (uint8_t v : b.b) {
      c8 ^= v;
      for (int i = 0; i < 8; i++) c8 = (uint8_t)(c8 & 0x80 ? c8 << 1 ^ 7 : c8 << 1);
    }
    b.put(c8, 8);
    if (mode == 0) write(b, l, pl, 24), write(b, r, pr, 24);
    if (mode == 1) write(b, l, pl, 24), write(b, side, ps, 25);
    if (mode == 2) write(b, side, ps, 25), write(b, r, pr, 24);
    if (mode == 3) write(b, mid, pm, 24), write(b, side, ps, 25);
    b.align();
    uint16_t c16 = 0;
    for (uint8_t v : b.b) {
      c16 ^= (uint16_t)(v << 8);
      for (int i = 0; i < 8; i++) c16 = (uint16_t)(c16 & 0x8000 ? c16 << 1 ^ 0x8005 : c16 << 1);
    }
    b.put(c16, 16);
    total_ += n;
    l.clear();
    r.clear();
    return fwrite(b.b.data(), 1, b.b.size(), f_) == b.b.size();
  }
  FILE *f_ = nullptr;
  int rate_ = 0;
  uint64_t total_ = 0;
  uint32_t number_ = 0;
  double window_[SIZE];
  std::vector<int32_t> block_[2];
};
} // namespace

int ak_transcode(const char *path, const AkOptions *options, double start, double end, int rate, const char *out, const char *format, AkProgress progress, void *ctx) {
  int e = 0;
  AkOptions o{};
  if (options) o = *options;
  o.dsd = AK_DSD_PCM;
  std::unique_ptr<AkSource> src(ak_open(path, &o, &e));
  if (!src) return e;
  const int from = src->info.out_rate;
  if (!rate) {
    // Рідна частота, а вищі — кратно вниз: 352,8 → 88,2, 192 → 96.
    rate = from;
    while (rate > 96000) rate /= 2;
  }
  std::unique_ptr<Writer> w;
  if (!strcmp(format, "flac")) w = std::make_unique<FlacWriter>();
  else if (!strcmp(format, "wav")) w = std::make_unique<WavWriter>();
  else if (!strcmp(format, "opus")) w = std::make_unique<OpusWriter>(), rate = 48000;
  else return AK_ERR_FORMAT;
  if (start > 0 && ak_seek(src.get(), start)) return AK_ERR;
  const double total = (end > 0 ? end : src->info.duration) - start;
  int64_t left = end > 0 ? llround((end - start) * from) : INT64_MAX;
  FILE *f = fopen(out, "wb");
  if (!f) return AK_ERR;
  std::unique_ptr<AkResampler> rs(rate != from ? new AkResampler(from, rate) : nullptr);
  std::vector<double> in(8192 * 2), mid;
  std::vector<int32_t> whole;
  auto put = [&](const double *x, int n) {
    whole.resize((size_t)n * 2);
    for (int i = 0; i < n * 2; i++) whole[i] = (int32_t)std::lrint(std::max(-8388608.0, std::min(8388607.0, x[i] * 8388608.0)));
    return w->put(whole.data(), n);
  };
  bool ok = w->begin(f, rate);
  int result = AK_ERR;
  int64_t fed = 0, told = 0;
  while (ok && left > 0) {
    const int n = src->read(in.data(), (int)std::min<int64_t>(8192, left));
    if (n < 0 && !fed) ok = false, result = n;
    if (n <= 0) break;
    left -= n;
    fed += n;
    if (rs) {
      mid.resize(((size_t)n * rate / from + 512) * 2);
      int m = rs->process(in.data(), n, mid.data(), (int)mid.size() / 2);
      ok = put(mid.data(), m);
    } else ok = put(in.data(), n);
    if (ok && progress && fed - told > from / 2) {
      told = fed;
      if (!progress(ctx, total > 0 ? std::min(1.0, fed / (total * from)) : 0)) ok = false, result = AK_EOF;
    }
  }
  if (ok && rs)
    for (int m;;) {
      mid.resize(8192);
      m = rs->process(nullptr, 0, mid.data(), 4096);
      if (m <= 0) break;
      if (!(ok = put(mid.data(), m))) break;
    }
  if (ok && w->end()) result = 1;
  if (fclose(f)) result = std::min(result, (int)AK_ERR);
  if (result != 1) remove(out);
  return result;
}
