/** DSD: DSF, DFF (і зі стисненням DST), перетворення в PCM і загортання в DoP. */
#include "source.h"
#include <algorithm>
#include <cmath>

static uint8_t flip(uint8_t b) {
  b = (uint8_t)((b & 0xF0) >> 4 | (b & 0x0F) << 4);
  b = (uint8_t)((b & 0xCC) >> 2 | (b & 0x33) << 2);
  return (uint8_t)((b & 0xAA) >> 1 | (b & 0x55) << 1);
}

// ── Фільтр 1 біт → PCM на частоті DSD/8 ─────────────────────────────────────

/** 192 відводи, вікно Кайзера: до ~50 кГц рівно, від 176 кГц — нижче −110 дБ; фаза лінійна. */
static const int SPAN = 24, LEAD = SPAN / 2;
static double bessel(double x) {
  double s = 1, t = 1;
  for (int k = 1; k < 60; k++) t *= x * x / (4.0 * k * k), s += t;
  return s;
}
static const std::vector<double> &filter() {
  static const std::vector<double> table = [] {
    const int n = SPAN * 8;
    std::vector<double> h(n);
    double sum = 0;
    for (int i = 0; i < n; i++) {
      const double t = i - (n - 1) / 2.0, w = 2 * t / n, x = 2 * M_PI * t * 0.0405;
      sum += h[i] = (std::abs(x) < 1e-9 ? 1 : sin(x) / x) * bessel(11 * sqrt(std::max(0.0, 1 - w * w)));
    }
    std::vector<double> t((size_t)SPAN * 256);
    for (int b = 0; b < SPAN; b++)
      for (int v = 0; v < 256; v++) {
        double s = 0;
        for (int k = 0; k < 8; k++) s += (v >> (7 - k) & 1 ? 1 : -1) * h[b * 8 + k];
        t[(size_t)b * 256 + v] = s / sum;
      }
    return t;
  }();
  return table;
}

int DsdSource::start(int rate, int channels, int64_t bytes, int dsd, const char *format) {
  if (rate < 1000000 || rate > 100000000 || rate % 16 || channels < 1 || channels > 8) return AK_ERR_FORMAT;
  channels_ = channels;
  dop_ = dsd == AK_DSD_DOP && channels <= 2;
  snprintf(info.format, sizeof info.format, "%s", format);
  info.rate = rate;
  info.channels = channels;
  info.bits = 1;
  info.dsd = info.lossless = 1;
  info.subsongs = 1;
  info.out_rate = rate / (dop_ ? 16 : 8);
  info.bitrate_kbps = (int)((int64_t)rate * channels / 1000);
  setLength(dop_ ? bytes / 2 : bytes);
  history_.assign(channels, Bytes(LEAD, 0x69));
  return 0;
}
int64_t DsdSource::locate(int64_t frame) {
  left_.clear();
  tail_ = false;
  const int64_t got = seekBytes(dop_ ? frame * 2 : std::max<int64_t>(0, frame - LEAD));
  if (got < 0) return INT64_MIN;
  if (dop_) return got / 2;
  history_.assign(channels_, Bytes(got ? 0 : LEAD, 0x69));
  return got ? got + LEAD : 0;
}
int DsdSource::pull(std::vector<double> &out) {
  const int ch = channels_;
  Bytes in;
  const bool more = bytes(in);
  if (dop_) {
    if (!more) return AK_EOF;
    left_.insert(left_.end(), in.begin(), in.end());
    const size_t frames = left_.size() / (2 * ch), base = out.size();
    out.resize(base + frames * 2);
    for (size_t i = 0; i < frames; i++) {
      const uint32_t mark = marker_ ? 0xFA : 0x05;
      marker_ = !marker_;
      for (int c = 0; c < 2; c++) {
        const int from = std::min(c, ch - 1);
        const uint32_t word = mark << 24 | (uint32_t)left_[(i * 2) * ch + from] << 16 | (uint32_t)left_[(i * 2 + 1) * ch + from] << 8;
        out[base + i * 2 + c] = (int32_t)word / 2147483648.0;
      }
    }
    left_.erase(left_.begin(), left_.begin() + (long)(frames * 2 * ch));
    return 1;
  }
  if (!more) {
    if (tail_) return AK_EOF;
    tail_ = true;
    in.assign((size_t)LEAD * ch, 0x69);
  }
  const size_t per = in.size() / ch;
  const auto &t = filter();
  size_t frames = 0;
  for (int c = 0; c < ch; c++) {
    Bytes &h = history_[c];
    const size_t had = h.size();
    h.resize(had + per);
    for (size_t i = 0; i < per; i++) h[had + i] = in[i * ch + c];
    frames = h.size() >= SPAN ? h.size() - SPAN + 1 : 0;
    if (!c) many_.assign(frames * ch, 0);
    double *w = many_.data() + c;
    for (size_t i = 0; i < frames; i++, w += ch) {
      double s = 0;
      const uint8_t *p = &h[i];
      for (int b = 0; b < SPAN; b++) s += t[(size_t)b * 256 + p[b]];
      *w = s;
    }
    h.erase(h.begin(), h.begin() + (long)frames);
  }
  mixdown(many_.data(), (int)frames, ch, wavRoles(ch), out);
  return 1;
}

// ── DST: стиснення DSD без втрат (ISO/IEC 14496-3, частина 10) ──────────────

namespace {
struct Sets {
  int count = 1, length[12] = {};
  int coef[12][128] = {};
  /** Коефіцієнти: як є або різницею з передбаченням за сусідніми. */
  bool read(Bits &b, int lengthBits, int bits, bool isSigned, int offset, const int (*guess)[3]) {
    for (int i = 0; i < count; i++) {
      length[i] = (int)b.get(lengthBits) + 1;
      auto raw = [&](int n) { for (int j = 0; j < n; j++) coef[i][j] = (isSigned ? b.gets(bits) : (int)b.get(bits)) + offset; };
      if (!b.bit()) {
        raw(length[i]);
        continue;
      }
      const int method = (int)b.get(2), order = method + 1;
      if (method == 3 || order > length[i]) return false;
      raw(order);
      const int low = (int)b.get(3);
      for (int j = order; j < length[i]; j++) {
        int x = 0;
        for (int k = 0; k < order; k++) x += guess[method][k] * coef[i][j - k - 1];
        int v = b.zeros();
        if (v > 1 << 12) return false;
        v = v << low | (int)b.get(low);
        if (v && b.bit()) v = -v;
        v += x >= 0 ? -((x + 4) / 8) : (-x + 3) / 8;
        if (!isSigned && (v < offset || v >= offset + (1 << bits))) return false;
        if (isSigned && (v < -(1 << (bits - 1)) || v >= 1 << (bits - 1))) return false;
        coef[i][j] = v;
      }
    }
    return !b.over();
  }
  bool map(Bits &b, int channels, int *to) {
    count = 1;
    std::fill(to, to + channels, 0);
    if (b.bit()) return true;
    for (int c = 1; c < channels; c++) {
      to[c] = (int)b.get(32 - __builtin_clz((uint32_t)count));
      if (to[c] > count) return false;
      if (to[c] == count && ++count > 12) return false;
    }
    return true;
  }
};
} // namespace

bool Dst::decode(const uint8_t *p, size_t n, uint8_t *out) {
  static const int F[3][3] = {{-8, 0, 0}, {-16, 8, 0}, {-9, -5, 6}}, P[3][3] = {{-8, 0, 0}, {-16, 8, 0}, {-24, 24, -8}};
  const size_t total = (size_t)bytes_ * channels_;
  if (n < 2) return false;
  Bits b(p, n);
  if (!b.bit()) {
    // Кадр не стиснувся — лежить як є.
    if (n < total + 1) return false;
    memcpy(out, p + 1, total);
    return true;
  }
  if (channels_ > 6) return false;
  // Поділ на відтинки: вживаний на дисках варіант — один на весь кадр.
  if (!b.bit() || !b.bit() || !b.bit()) return false;
  auto filters = std::make_unique<Sets>(), odds = std::make_unique<Sets>();
  int toFilter[8] = {}, toOdds[8] = {};
  const bool same = b.bit();
  if (!filters->map(b, channels_, toFilter)) return false;
  if (same) odds->count = filters->count, std::copy(toFilter, toFilter + 8, toOdds);
  else if (!odds->map(b, channels_, toOdds)) return false;
  bool half[8];
  for (int c = 0; c < channels_; c++) half[c] = b.bit();
  if (!filters->read(b, 7, 9, true, 0, F) || !odds->read(b, 6, 7, false, 1, P) || b.bit()) return false;

  std::vector<int16_t> table((size_t)filters->count * 16 * 256);
  for (int i = 0; i < filters->count; i++)
    for (int j = 0; j < 16; j++)
      for (int k = 0; k < 256; k++) {
        int v = 0;
        for (int l = 0; l < std::max(0, std::min(8, filters->length[i] - j * 8)); l++) v += (k >> l & 1 ? 1 : -1) * filters->coef[i][j * 8 + l];
        table[((size_t)i * 16 + j) * 256 + k] = (int16_t)v;
      }
  uint32_t a = 4095, c = b.get(12);
  auto bit = [&](uint32_t odds) {
    const uint32_t q = ((a >> 8) | (a >> 7 & 1)) * odds, rest = a - q;
    const bool one = c < rest;
    if (one) a = rest;
    else a = q, c -= rest;
    if (a < 2048 && a) {
      const int k = __builtin_clz(a) - 20;
      a <<= k;
      c = c << k | b.get(k);
    }
    return (int)one;
  };
  uint32_t first = 0;
  for (int k = 0; k < 7; k++) first |= (filters->coef[0][0] >> k & 1) << (6 - k);
  bit(first + 1);
  struct State { uint64_t lo, hi; } past[8];
  for (auto &s : past) s = {0xAAAAAAAAAAAAAAAAull, 0xAAAAAAAAAAAAAAAAull};
  memset(out, 0, total);
  const int samples = bytes_ * 8;
  for (int i = 0; i < samples; i++) {
    for (int ch = 0; ch < channels_; ch++) {
      const int f = toFilter[ch], o = toOdds[ch];
      const int16_t *t = &table[(size_t)f * 16 * 256];
      State &s = past[ch];
      int16_t guess = 0;
      for (int j = 0; j < 8; j++) guess = (int16_t)(guess + t[j * 256 + (s.lo >> (j * 8) & 255)] + t[(j + 8) * 256 + (s.hi >> (j * 8) & 255)]);
      const uint32_t chance = half[ch] && i < filters->length[f] ? 128 : odds->coef[o][std::min(abs(guess) >> 3, odds->length[o] - 1)];
      const int v = (guess < 0) ^ bit(chance);
      out[(size_t)(i >> 3) * channels_ + ch] |= (uint8_t)(v << (7 - (i & 7)));
      s.hi = s.hi << 1 | s.lo >> 63;
      s.lo = s.lo << 1 | (uint64_t)v;
    }
  }
  return true;
}

// ── DSF і DFF ───────────────────────────────────────────────────────────────

class DsdFile : public DsdSource {
public:
  int open(std::unique_ptr<File> f, int dsd) {
    file_ = std::move(f);
    uint8_t h[80];
    const int64_t at = afterId3(*file_);
    if (!file_->readAt(at, h, 12)) return AK_ERR_FORMAT;
    return is(h, "DSD ") ? dsf(at, dsd) : dff(at, dsd);
  }

protected:
  bool bytes(Bytes &out) override {
    if (!frames_.empty()) {
      if (next_ >= frames_.size()) return false;
      const auto [at, size] = frames_[next_++];
      out.assign((size_t)frame_ * ch_, 0x69);
      const Bytes b = file_->part(at, size, 1 << 20);
      if (!b.empty() && !Dst(ch_, frame_).decode(b.data(), b.size(), out.data())) std::fill(out.begin(), out.end(), 0x69);
      return true;
    }
    if (byte_ >= total_) return false;
    if (block_) {
      // DSF: блоки каналів по 4096 байтів один за одним.
      const Bytes b = file_->part(data_ + byte_ * ch_, (int64_t)block_ * ch_);
      const int n = (int)std::min<int64_t>(block_, total_ - byte_);
      byte_ += block_;
      if (b.empty()) return false;
      out.resize((size_t)n * ch_);
      for (int c = 0; c < ch_; c++)
        for (int i = 0; i < n; i++) out[(size_t)i * ch_ + c] = low_ ? flip(b[(size_t)c * block_ + i]) : b[(size_t)c * block_ + i];
      return true;
    }
    const int64_t n = std::min<int64_t>(4096, total_ - byte_);
    out = file_->part(data_ + byte_ * ch_, n * ch_);
    byte_ += n;
    return !out.empty();
  }
  int64_t seekBytes(int64_t at) override {
    at = std::min(at, total_);
    if (!frames_.empty()) return next_ = (size_t)(at / frame_), at / frame_ * frame_;
    return byte_ = block_ ? at / block_ * block_ : at;
  }

private:
  int dsf(int64_t at, int dsd) {
    uint8_t h[92];
    if (!file_->readAt(at, h, 92) || !is(h + 28, "fmt ") || le32(h + 44)) return AK_ERR_FORMAT;
    const int64_t body = at + 28 + (int64_t)le64(h + 32);
    uint8_t d[12];
    if (!file_->readAt(body, d, 12) || !is(d, "data")) return AK_ERR_FORMAT;
    ch_ = (int)le32(h + 52);
    low_ = le32(h + 60) == 1;
    block_ = (int)le32(h + 72);
    if (ch_ < 1 || ch_ > 8 || block_ < 1 || block_ > 1 << 20) return AK_ERR_FORMAT;
    data_ = body + 12;
    total_ = std::min<int64_t>((int64_t)(le64(h + 64) / 8), (file_->size() - data_) / ch_);
    return start((int)le32(h + 56), ch_, total_, dsd, "dsf");
  }
  int dff(int64_t at, int dsd) {
    uint8_t h[16];
    int rate = 0;
    bool dst = false;
    if (!file_->readAt(at + 12, h, 4) || !is(h, "DSD ")) return AK_ERR_FORMAT;
    for (int64_t a = at + 16; file_->readAt(a, h, 12);) {
      const int64_t size = (int64_t)be64(h + 4), body = a + 12;
      if (size < 0) break;
      if (is(h, "PROP")) {
        const int64_t end = std::min(file_->size(), body + size);
        for (int64_t k = body + 4; k + 12 < end && file_->readAt(k, h, 12);) {
          const int64_t n = (int64_t)be64(h + 4);
          uint8_t v[4];
          if (n < 0 || n > file_->size()) break;
          if (n >= 4 && file_->readAt(k + 12, v, 4)) {
            if (is(h, "FS  ")) rate = (int)be32(v);
            if (is(h, "CMPR")) dst = is(v, "DST ");
          }
          if (is(h, "CHNL") && n >= 2 && file_->readAt(k + 12, v, 2)) ch_ = be16(v);
          k += 12 + n + (n & 1);
        }
      } else if (is(h, "DSD ")) {
        data_ = body;
        total_ = ch_ > 0 ? std::min(size, file_->size() - body) / ch_ : 0;
      } else if (is(h, "DST ")) {
        const int64_t end = std::min(file_->size(), body + size);
        for (int64_t k = body; k + 12 < end && file_->readAt(k, h, 12);) {
          const int64_t n = (int64_t)be64(h + 4);
          if (n < 0 || n > file_->size()) break;
          if (is(h, "DSTF")) frames_.push_back({k + 12, n});
          k += 12 + n + (n & 1);
        }
      }
      if (size > file_->size() - body) break;
      a = body + size + (size & 1);
    }
    if (ch_ < 1 || ch_ > 8 || (dst ? frames_.empty() : !total_)) return AK_ERR_FORMAT;
    frame_ = rate / 600;
    if (dst) total_ = (int64_t)frames_.size() * frame_;
    return start(rate, ch_, total_, dsd, "dff");
  }
  std::unique_ptr<File> file_;
  std::vector<std::pair<int64_t, int64_t>> frames_;
  size_t next_ = 0;
  int64_t data_ = 0, total_ = 0, byte_ = 0;
  int ch_ = 0, block_ = 0, frame_ = 4704;
  bool low_ = false;
};
AkSource *openDsd(std::unique_ptr<File> &file, int dsd, int *error) {
  auto s = std::make_unique<DsdFile>();
  *error = s->open(std::move(file), dsd);
  return *error ? nullptr : s.release();
}
