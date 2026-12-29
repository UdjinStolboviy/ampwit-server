/** FLAC, ALAC, TTA, PCM і ADPCM: власні декодери за відкритими описами форматів. */
#include "source.h"
#include <algorithm>
#include <cmath>

// ── FLAC (RFC 9639) ─────────────────────────────────────────────────────────

static uint8_t crc8(const uint8_t *p, size_t n) {
  uint8_t c = 0;
  while (n--) {
    c ^= *p++;
    for (int i = 0; i < 8; i++) c = (uint8_t)(c & 0x80 ? c << 1 ^ 0x07 : c << 1);
  }
  return c;
}
static uint16_t crc16(const uint8_t *p, size_t n) {
  static const std::vector<uint16_t> table = [] {
    std::vector<uint16_t> t(256);
    for (int i = 0; i < 256; i++) {
      uint16_t c = (uint16_t)(i << 8);
      for (int k = 0; k < 8; k++) c = (uint16_t)(c & 0x8000 ? c << 1 ^ 0x8005 : c << 1);
      t[i] = c;
    }
    return t;
  }();
  uint16_t c = 0;
  while (n--) c = (uint16_t)(c << 8 ^ table[c >> 8 ^ *p++]);
  return c;
}
struct FlacHeader {
  int size = 0, bytes = 0, rate = 0, mode = 0, bits = 0;
  bool variable = false;
  int64_t number = 0;
};
static bool readHeader(const uint8_t *p, size_t n, FlacHeader &h) {
  if (n < 6 || p[0] != 0xFF || (p[1] & 0xFE) != 0xF8 || (p[3] & 1)) return false;
  h.variable = p[1] & 1;
  const int bs = p[2] >> 4, sr = p[2] & 15, bp = p[3] >> 1 & 7;
  h.mode = p[3] >> 4;
  if (!bs || sr == 15 || h.mode > 10 || bp == 3) return false;
  static const int BITS[] = {0, 8, 12, 0, 16, 20, 24, 32};
  static const int RATES[] = {0, 88200, 176400, 192000, 8000, 16000, 22050, 24000, 32000, 44100, 48000, 96000};
  h.bits = BITS[bp];
  size_t at = 4;
  int more = p[at] < 0x80 ? 0 : p[at] < 0xC0 ? -1 : p[at] < 0xE0 ? 1 : p[at] < 0xF0 ? 2 : p[at] < 0xF8 ? 3 : p[at] < 0xFC ? 4 : p[at] < 0xFE ? 5 : p[at] == 0xFE ? 6 : -1;
  if (more < 0) return false;
  h.number = more ? p[at] & (0x3F >> more) : p[at];
  for (at++; more; more--, at++) {
    if (at >= n || (p[at] & 0xC0) != 0x80) return false;
    h.number = h.number << 6 | (p[at] & 0x3F);
  }
  if (at + 5 > n) return false;
  h.size = bs == 1 ? 192 : bs <= 5 ? 576 << (bs - 2) : bs >= 8 ? 256 << (bs - 8) : 0;
  if (bs == 6) h.size = p[at++] + 1;
  if (bs == 7) h.size = be16(p + at) + 1, at += 2;
  h.rate = sr < 12 ? RATES[sr] : 0;
  if (sr == 12) h.rate = p[at++] * 1000;
  if (sr == 13 || sr == 14) h.rate = be16(p + at) * (sr == 14 ? 10 : 1), at += 2;
  if (at >= n || crc8(p, at) != p[at]) return false;
  h.bytes = (int)at + 1;
  return true;
}
int flacFrame(const uint8_t *p, size_t n, int *bytes, int64_t *number, bool *variable) {
  FlacHeader h;
  if (!readHeader(p, n, h)) return 0;
  if (bytes) *bytes = h.bytes;
  if (number) *number = h.number;
  if (variable) *variable = h.variable;
  return h.size;
}

class Flac : public Decoder {
public:
  explicit Flac(const Bytes &info) {
    lossless = true;
    if (info.size() < 18) return;
    rate = (int)(be24(&info[10]) >> 4);
    channels = (info[12] >> 1 & 7) + 1;
    bits = ((info[12] & 1) << 4 | info[13] >> 4) + 1;
  }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    FlacHeader h;
    if (!readHeader(p, n, h)) return false;
    const int ch = h.mode < 8 ? h.mode + 1 : 2;
    if (!channels) channels = ch, rate = h.rate;
    if (ch != channels) return false;
    const int depth = h.bits ? h.bits : bits;
    if (depth < 4) return false;
    if (!bits) bits = depth;
    Bits b(p + h.bytes, n - h.bytes);
    for (int c = 0; c < ch; c++) {
      data_[c].resize(h.size);
      const bool side = (h.mode == 8 && c == 1) || (h.mode == 9 && c == 0) || (h.mode == 10 && c == 1);
      if (!subframe(b, data_[c].data(), h.size, depth + side)) return false;
    }
    b.align();
    const size_t bytes = h.bytes + b.at() / 8;
    if (b.over() || bytes + 2 > n || crc16(p, bytes) != be16(p + bytes)) return false;
    int64_t *l = data_[0].data(), *r = data_[1].data();
    if (h.mode == 8) for (int i = 0; i < h.size; i++) r[i] = l[i] - r[i];
    if (h.mode == 9) for (int i = 0; i < h.size; i++) l[i] += r[i];
    if (h.mode == 10)
      for (int i = 0; i < h.size; i++) {
        const int64_t m = l[i] * 2 | (r[i] & 1), s = r[i];
        l[i] = (m + s) >> 1;
        r[i] = (m - s) >> 1;
      }
    const double k = 1.0 / (double)(1ll << (depth - 1));
    const size_t base = out.size();
    out.resize(base + (size_t)h.size * ch);
    for (int c = 0; c < ch; c++) {
      double *w = &out[base + c];
      for (int i = 0; i < h.size; i++, w += ch) *w = data_[c][i] * k;
    }
    return true;
  }

private:
  static int64_t signedBits(Bits &b, int n) { return n > 32 ? (int64_t)b.gets(n - 32) * 4294967296ll + b.get(32) : b.gets(n); }
  bool residual(Bits &b, int64_t *d, int n, int order) {
    const int method = b.get(2);
    if (method > 1) return false;
    const int width = method ? 5 : 4, parts = 1 << b.get(4);
    if (n % parts || n / parts < order) return false;
    int64_t *w = d + order;
    for (int k = 0; k < parts; k++) {
      const int count = n / parts - (k ? 0 : order);
      const int rice = b.get(width);
      if (rice == (1 << width) - 1) {
        const int raw = b.get(5);
        for (int i = 0; i < count; i++) *w++ = b.gets(raw);
      } else
        for (int i = 0; i < count; i++) {
          const uint64_t q = b.zeros();
          const uint64_t v = q << rice | b.get(rice);
          *w++ = (int64_t)(v >> 1) ^ -(int64_t)(v & 1);
        }
      if (b.over()) return false;
    }
    return true;
  }
  bool subframe(Bits &b, int64_t *d, int n, int depth) {
    if (b.bit()) return false;
    const int type = b.get(6);
    int waste = 0;
    if (b.bit()) waste = b.zeros() + 1;
    depth -= waste;
    if (depth < 1) return false;
    if (type == 0) std::fill(d, d + n, signedBits(b, depth));
    else if (type == 1) for (int i = 0; i < n; i++) d[i] = signedBits(b, depth);
    else if (type >= 8 && type <= 12) {
      const int order = type - 8;
      if (order > n) return false;
      for (int i = 0; i < order; i++) d[i] = signedBits(b, depth);
      if (!residual(b, d, n, order)) return false;
      if (order == 1) for (int i = 1; i < n; i++) d[i] += d[i - 1];
      if (order == 2) for (int i = 2; i < n; i++) d[i] += 2 * d[i - 1] - d[i - 2];
      if (order == 3) for (int i = 3; i < n; i++) d[i] += 3 * (d[i - 1] - d[i - 2]) + d[i - 3];
      if (order == 4) for (int i = 4; i < n; i++) d[i] += 4 * (d[i - 1] + d[i - 3]) - 6 * d[i - 2] - d[i - 4];
    } else if (type >= 32) {
      const int order = type - 31;
      if (order > n) return false;
      for (int i = 0; i < order; i++) d[i] = signedBits(b, depth);
      const int precision = b.get(4) + 1, shift = b.gets(5);
      if (precision == 16 || shift < 0) return false;
      int32_t c[32];
      for (int i = 0; i < order; i++) c[i] = b.gets(precision);
      if (!residual(b, d, n, order)) return false;
      for (int i = order; i < n; i++) {
        uint64_t s = 0;
        for (int k = 0; k < order; k++) s += (uint64_t)((int64_t)c[k] * d[i - 1 - k]);
        d[i] = (int64_t)((uint64_t)d[i] + (uint64_t)((int64_t)s >> shift));
      }
    } else return false;
    if (waste) for (int i = 0; i < n; i++) d[i] = (int64_t)((uint64_t)d[i] << waste);
    return !b.over();
  }
  std::vector<int64_t> data_[8];
};
std::unique_ptr<Decoder> flacDecoder(const Bytes &info) { return std::make_unique<Flac>(info); }

// ── ALAC ────────────────────────────────────────────────────────────────────

class Alac : public Decoder {
public:
  explicit Alac(const Bytes &c) {
    lossless = true;
    // Буває з обгортками `frma` й `alac` попереду.
    size_t at = 0;
    if (c.size() >= 12 && is(&c[4], "frma")) at = 12;
    if (c.size() >= at + 12 && is(&c[at + 4], "alac")) at += 12;
    if (c.size() < at + 24) return;
    const uint8_t *p = &c[at];
    size_ = (int)be32(p);
    bits = p[5];
    pb_ = p[6];
    mb_ = p[7];
    kb_ = p[8];
    channels = p[9];
    rate = (int)be32(p + 20);
    roles = aacRoles(channels);
    good_ = size_ > 0 && size_ <= 1 << 16 && channels >= 1 && channels <= 8 && (bits == 16 || bits == 20 || bits == 24 || bits == 32) && kb_ < 32;
  }
  bool good() const { return good_; }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    Bits b(p, n);
    const size_t base = out.size();
    int frames = 0;
    const double k = 1.0 / (double)(1ll << (bits - 1));
    for (int c = 0; c < channels && b.left() >= 3;) {
      const int tag = b.get(3);
      if (tag == 7) break;
      if (tag == 6) {
        int skip = b.get(4);
        if (skip == 15) skip += b.get(8) - 1;
        b.skip((size_t)skip * 8);
        continue;
      }
      if (tag == 4) {
        b.get(4);
        const bool align = b.bit();
        int skip = b.get(8);
        if (skip == 255) skip += b.get(8);
        if (align) b.align();
        b.skip((size_t)skip * 8);
        continue;
      }
      if (tag != 0 && tag != 1 && tag != 3) return out.resize(base), false;
      const int pair = tag == 1 ? 2 : 1;
      if (c + pair > channels) return out.resize(base), false;
      const int got = element(b, pair);
      if (!got || (frames && got != frames)) return out.resize(base), false;
      if (!frames) out.resize(base + (size_t)got * channels);
      frames = got;
      for (int x = 0; x < pair; x++) {
        double *w = &out[base + c + x];
        for (int i = 0; i < got; i++, w += channels) *w = data_[x][i] * k;
      }
      c += pair;
    }
    return frames > 0;
  }

private:
  static int32_t cut(int64_t v, int n) { return (int32_t)((uint32_t)v << (32 - n)) >> (32 - n); }
  static uint32_t code(Bits &b, int k, uint32_t m, int raw) {
    uint32_t pre = 0;
    while (pre < 9 && b.bit()) pre++;
    if (pre >= 9) return b.get(raw);
    if (k == 1) return pre;
    const uint32_t v = b.peek(k);
    b.skip(k - 1);
    uint32_t r = pre * m;
    if (v >= 2) b.skip(1), r += v - 1;
    return r;
  }
  bool rice(Bits &b, int32_t *d, int n, uint32_t pb, int depth) {
    uint32_t mb = mb_;
    int zero = 0;
    for (int i = 0; i < n;) {
      if (b.over()) return false;
      int k = std::min(31 - __builtin_clz((mb >> 9) + 3), kb_);
      const uint32_t v = code(b, k, (1u << k) - 1, depth);
      const uint32_t w = v + zero;
      d[i++] = w & 1 ? -(int32_t)((w + 1) >> 1) : (int32_t)(w >> 1);
      mb = v > 0xFFFF ? 0xFFFF : pb * w + mb - (pb * mb >> 9);
      zero = 0;
      if (mb < 128 && i < n) {
        zero = 1;
        k = (mb ? __builtin_clz(mb) : 32) - 24 + (int)((mb + 16) >> 6);
        const uint32_t run = code(b, k, ((1u << k) - 1) & ((1u << kb_) - 1), 16);
        if (run > (uint32_t)(n - i)) return false;
        std::fill(d + i, d + i + run, 0);
        i += (int)run;
        if (run >= 65535) zero = 0;
        mb = 0;
      }
    }
    return true;
  }
  static void restore(int32_t *d, int n, int16_t *c, int order, int depth, int shift) {
    if (!order) return;
    if (order == 31) {
      for (int i = 1; i < n; i++) d[i] = cut((int64_t)d[i] + d[i - 1], depth);
      return;
    }
    for (int i = 1; i <= order && i < n; i++) d[i] = cut((int64_t)d[i] + d[i - 1], depth);
    const int64_t half = shift ? 1ll << (shift - 1) : 0;
    for (int i = order + 1; i < n; i++) {
      const int64_t top = d[i - order - 1];
      int64_t sum = 0;
      for (int k = 0; k < order; k++) sum += c[k] * (d[i - 1 - k] - top);
      int64_t e = d[i];
      const int sign = e > 0 ? 1 : e < 0 ? -1 : 0;
      d[i] = cut(e + top + ((sum + half) >> shift), depth);
      for (int k = order - 1; k >= 0 && sign && e * sign > 0; k--) {
        const int64_t dd = top - d[i - 1 - k];
        const int s = (dd > 0 ? 1 : dd < 0 ? -1 : 0) * sign;
        c[k] = (int16_t)(c[k] - s);
        e -= (order - k) * ((s * dd) >> shift);
      }
    }
  }
  int element(Bits &b, int pair) {
    b.get(4);
    b.get(12);
    const bool partial = b.bit();
    const int extra = b.get(2) * 8;
    const bool raw = b.bit();
    int n = size_;
    if (partial) n = (int)b.get(32);
    if (n < 1 || n > size_ || extra >= bits) return 0;
    for (int c = 0; c < pair; c++) data_[c].resize(n);
    if (raw) {
      for (int i = 0; i < n; i++)
        for (int c = 0; c < pair; c++) data_[c][i] = b.gets(bits);
      return b.over() ? 0 : n;
    }
    const int depth = bits - extra + (pair == 2);
    if (depth > 32) return 0;
    const int mixBits = b.get(8), mixRes = b.gets(8);
    int mode[2], shift[2], factor[2], order[2];
    int16_t coef[2][32];
    for (int c = 0; c < pair; c++) {
      mode[c] = b.get(4);
      shift[c] = b.get(4);
      factor[c] = b.get(3);
      order[c] = b.get(5);
      for (int i = 0; i < order[c]; i++) coef[c][i] = (int16_t)b.gets(16);
    }
    Bits low = b;
    if (extra) b.skip((size_t)extra * pair * n);
    for (int c = 0; c < pair; c++) {
      if (!rice(b, data_[c].data(), n, pb_ * factor[c] / 4, depth)) return 0;
      if (mode[c]) restore(data_[c].data(), n, coef[c], 31, depth, 0);
      restore(data_[c].data(), n, coef[c], order[c], depth, shift[c]);
    }
    if (pair == 2 && mixRes && mixBits < 32)
      for (int i = 0; i < n; i++) {
        const int64_t u = data_[0][i], v = data_[1][i], l = u + v - (mixRes * v >> mixBits);
        data_[0][i] = (int32_t)l;
        data_[1][i] = (int32_t)(l - v);
      }
    if (extra)
      for (int i = 0; i < n; i++)
        for (int c = 0; c < pair; c++) data_[c][i] = (int32_t)((uint32_t)data_[c][i] << extra | low.get(extra));
    return b.over() ? 0 : n;
  }
  int size_ = 0, kb_ = 0;
  uint32_t pb_ = 0, mb_ = 0;
  bool good_ = false;
  std::vector<int32_t> data_[2];
};
std::unique_ptr<Decoder> alacDecoder(const Bytes &cookie) {
  auto a = std::make_unique<Alac>(cookie);
  return a->good() ? std::move(a) : nullptr;
}

// ── PCM ─────────────────────────────────────────────────────────────────────

class Pcm : public Decoder {
public:
  Pcm(const Demux &d) : big_(d.big), real_(d.real), plain_(d.plain), size_(d.block / std::max(1, d.channels)) {
    rate = d.rate;
    channels = d.channels;
    bits = d.bits;
    lossless = true;
  }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    const size_t count = n / size_;
    const size_t base = out.size();
    out.resize(base + count);
    double *w = &out[base];
    for (size_t i = 0; i < count; i++, p += size_) {
      uint64_t v = 0;
      for (int k = 0; k < size_; k++) v = v << 8 | p[big_ ? k : size_ - 1 - k];
      if (real_) {
        if (size_ == 4) {
          const uint32_t u = (uint32_t)v;
          float f;
          memcpy(&f, &u, 4);
          *w++ = std::isfinite(f) ? f : 0;
        } else {
          double f;
          memcpy(&f, &v, 8);
          *w++ = std::isfinite(f) ? f : 0;
        }
      } else {
        const int shift = 64 - size_ * 8;
        if (plain_) v ^= 1ull << (size_ * 8 - 1);
        *w++ = (double)((int64_t)(v << shift) >> shift) / (double)(1ull << (size_ * 8 - 1));
      }
    }
    return true;
  }

private:
  bool big_, real_, plain_;
  int size_;
};
std::unique_ptr<Decoder> pcmDecoder(const Demux &d) {
  const int size = d.channels ? d.block / d.channels : 0;
  if (size < 1 || size > 8 || (d.real && size != 4 && size != 8)) return nullptr;
  return std::make_unique<Pcm>(d);
}

// ── ADPCM, A-law, µ-law ─────────────────────────────────────────────────────

static const int STEPS[89] = {7,    8,    9,    10,   11,   12,   13,   14,   16,   17,   19,   21,   23,   25,   28,   31,   34,   37,   41,   45,   50,   55,   60,    66,    73,    80,    88,    97,    107,   118,
                              130,  143,  157,  173,  190,  209,  230,  253,  279,  307,  337,  371,  408,  449,  494,  544,  598,  658,  724,  796,  876,  963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
                              2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
struct Ima {
  int value = 0, index = 0;
  double next(int n) {
    static const int MOVE[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    const int step = STEPS[index];
    int d = step >> 3;
    if (n & 4) d += step;
    if (n & 2) d += step >> 1;
    if (n & 1) d += step >> 2;
    value = std::max(-32768, std::min(32767, n & 8 ? value - d : value + d));
    index = std::max(0, std::min(88, index + MOVE[n & 7]));
    return value / 32768.0;
  }
};
class Adpcm : public Decoder {
public:
  Adpcm(const Demux &d) : kind_(d.codec) {
    rate = d.rate;
    channels = d.channels;
  }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    const int ch = channels;
    const size_t base = out.size();
    if (kind_ == "alaw" || kind_ == "mulaw") {
      for (size_t i = 0; i < n; i++) out.push_back(kind_ == "alaw" ? alaw(p[i]) : mulaw(p[i]));
      return true;
    }
    if (kind_ == "ima") {
      if (n < (size_t)ch * 4) return false;
      std::vector<Ima> s(ch);
      const size_t frames = (n - ch * 4) / (ch * 4) * 8 + 1;
      out.resize(base + frames * ch);
      for (int c = 0; c < ch; c++) {
        s[c].value = (int16_t)le16(p + c * 4);
        s[c].index = std::min<int>(88, p[c * 4 + 2]);
        out[base + c] = s[c].value / 32768.0;
      }
      p += ch * 4;
      for (size_t f = 1; f + 8 <= frames; f += 8)
        for (int c = 0; c < ch; c++, p += 4)
          for (int k = 0; k < 8; k++) out[base + (f + k) * ch + c] = s[c].next(p[k >> 1] >> (k & 1 ? 4 : 0) & 15);
      return true;
    }
    if (kind_ == "imaqt") {
      if (n < (size_t)ch * 34) return false;
      const size_t blocks = n / (ch * 34);
      out.resize(base + blocks * 64 * ch);
      for (size_t b = 0; b < blocks; b++)
        for (int c = 0; c < ch; c++, p += 34) {
          Ima s;
          s.value = (int16_t)(be16(p) & 0xFF80);
          s.index = std::min(88, p[1] & 0x7F);
          for (int k = 0; k < 64; k++) out[base + (b * 64 + k) * ch + c] = s.next(p[2 + (k >> 1)] >> (k & 1 ? 4 : 0) & 15);
        }
      return true;
    }
    // Microsoft ADPCM.
    if (n < (size_t)ch * 7 || ch > 2) return false;
    static const int C1[7] = {256, 512, 0, 192, 240, 460, 392}, C2[7] = {0, -256, 0, 64, 0, -208, -232};
    static const int MOVE[16] = {230, 230, 230, 230, 307, 409, 512, 614, 768, 614, 512, 409, 307, 230, 230, 230};
    int a[2], b[2], c1[2], c2[2], delta[2];
    for (int c = 0; c < ch; c++) {
      const int k = std::min<int>(6, p[c]);
      c1[c] = C1[k];
      c2[c] = C2[k];
      delta[c] = (int16_t)le16(p + ch + c * 2);
      a[c] = (int16_t)le16(p + ch * 3 + c * 2);
      b[c] = (int16_t)le16(p + ch * 5 + c * 2);
    }
    for (int c = 0; c < ch; c++) out.push_back(b[c] / 32768.0);
    for (int c = 0; c < ch; c++) out.push_back(a[c] / 32768.0);
    for (size_t i = (size_t)ch * 7 * 2; i < n * 2; i++) {
      const int c = (int)(i % ch), v = p[i >> 1] >> (i & 1 ? 0 : 4) & 15;
      const int s = std::max(-32768, std::min(32767, ((a[c] * c1[c] + b[c] * c2[c]) >> 8) + (v & 8 ? v - 16 : v) * delta[c]));
      b[c] = a[c];
      a[c] = s;
      delta[c] = std::max(16, std::min(1 << 20, MOVE[v] * delta[c] >> 8));
      out.push_back(s / 32768.0);
    }
    return true;
  }

private:
  static double alaw(uint8_t v) {
    v ^= 0x55;
    int t = (v & 15) << 4 | 8;
    const int seg = v >> 4 & 7;
    if (seg) t = (t + 0x100) << (seg - 1);
    return (v & 0x80 ? t : -t) / 32768.0;
  }
  static double mulaw(uint8_t v) {
    v = ~v;
    const int t = (((v & 15) << 3) + 0x84) << (v >> 4 & 7);
    return (v & 0x80 ? 0x84 - t : t - 0x84) / 32768.0;
  }
  std::string kind_;
};
std::unique_ptr<Decoder> adpcmDecoder(const Demux &d) {
  const bool known = d.codec == "alaw" || d.codec == "mulaw" || d.codec == "ima" || d.codec == "imaqt" || d.codec == "ms";
  return known && d.channels > 0 && d.block > 0 ? std::make_unique<Adpcm>(d) : nullptr;
}

// ── TTA1 ────────────────────────────────────────────────────────────────────

class Tta : public PcmSource {
public:
  int open(std::unique_ptr<File> f) {
    file_ = std::move(f);
    int64_t at = afterId3(*file_);
    uint8_t h[22];
    if (!file_->readAt(at, h, 22)) return AK_ERR_FORMAT;
    const int format = le16(h + 4), ch = le16(h + 6), bits = le16(h + 8);
    const uint32_t rate = le32(h + 10), total = le32(h + 14);
    // 2 — зашифровані паролем.
    if (format != 1 || ch < 1 || ch > 8 || bits < 8 || bits > 24 || !rate || rate > 1 << 20) return AK_ERR_FORMAT;
    bytes_ = (bits + 7) / 8;
    size_ = (int)(256ull * rate / 245);
    const uint32_t count = total / size_ + (total % size_ ? 1 : 0);
    if (!count || count > (file_->size() - at) / 4) return AK_ERR_FORMAT;
    Bytes table = file_->part(at + 22, (int64_t)count * 4);
    if (table.empty()) return AK_ERR_FORMAT;
    int64_t pos = at + 22 + (int64_t)count * 4 + 4;
    for (uint32_t i = 0; i < count; i++) {
      frames_.push_back(pos);
      pos += le32(&table[i * 4]);
    }
    frames_.push_back(pos);
    strcpy(info.format, "tta");
    info.rate = info.out_rate = (int)rate;
    info.channels = ch;
    info.bits = bits;
    info.lossless = 1;
    info.subsongs = 1;
    setLength(total);
    info.bitrate_kbps = total ? (int)((pos - at) * 8.0 * rate / total / 1000 + 0.5) : 0;
    return 0;
  }

protected:
  int64_t locate(int64_t frame) override {
    next_ = (size_t)std::min<int64_t>(frame / size_, (int64_t)frames_.size() - 1);
    return (int64_t)next_ * size_;
  }
  int pull(std::vector<double> &out) override {
    if (next_ + 1 >= frames_.size()) return AK_EOF;
    const size_t k = next_++;
    const int ch = info.channels;
    const int n = (int)std::min<int64_t>(size_, limit_ - (int64_t)k * size_);
    std::vector<double> d((size_t)n * ch);
    const Bytes b = file_->part(frames_[k], frames_[k + 1] - frames_[k], 64 << 20);
    if (!b.empty()) frame(b, n, d);
    mixdown(d.data(), n, ch, wavRoles(ch), out);
    return 1;
  }

private:
  struct Rice {
    int k = 10;
    uint32_t sum = 1u << 14;
    void add(uint32_t v) {
      sum += v - (sum >> 4);
      if (k > 0 && sum < 1u << (k + 4)) k--;
      else if (k < 27 && sum > 1u << (k + 5)) k++;
    }
  };
  struct Channel {
    int32_t w[8] = {}, dx[8] = {}, dl[8] = {}, error = 0, last = 0;
    Rice low, high;
  };
  void frame(const Bytes &b, int n, std::vector<double> &d) {
    const int ch = info.channels, shift = bytes_ == 2 ? 9 : 10;
    std::vector<Channel> s(ch);
    std::vector<int32_t> cur(ch);
    // Тут біти — від молодшого.
    size_t at = 0;
    const size_t end = b.size() * 8;
    auto bit = [&]() -> int {
      const int v = at < end ? b[at >> 3] >> (at & 7) & 1 : 0;
      at++;
      return v;
    };
    const double scale = 1.0 / (double)(1 << (bytes_ * 8 - 1));
    for (int i = 0; i < n && at < end; i++) {
      for (int c = 0; c < ch; c++) {
        Channel &x = s[c];
        uint32_t ones = 0;
        while (at < end && bit()) ones++;
        const bool deep = ones > 0;
        if (deep) ones--;
        const int k = deep ? x.high.k : x.low.k;
        uint32_t v = 0;
        for (int j = 0; j < k; j++) v |= (uint32_t)bit() << j;
        v += ones << k;
        if (deep) {
          x.high.add(v);
          v += 1u << x.low.k;
        }
        x.low.add(v);
        int32_t e = v & 1 ? (int32_t)((v + 1) >> 1) : -(int32_t)(v >> 1);
        // Адаптивний фільтр на вісім відводів.
        uint32_t sum = 1u << (shift - 1);
        for (int j = 0; j < 8; j++) {
          if (x.error < 0) x.w[j] -= x.dx[j];
          else if (x.error > 0) x.w[j] += x.dx[j];
          sum += (uint32_t)x.dl[j] * (uint32_t)x.w[j];
        }
        for (int j = 0; j < 4; j++) x.dx[j] = x.dx[j + 1], x.dl[j] = x.dl[j + 1];
        x.dx[4] = x.dl[4] >> 30 | 1;
        x.dx[5] = (x.dl[5] >> 30 | 2) & ~1;
        x.dx[6] = (x.dl[6] >> 30 | 2) & ~1;
        x.dx[7] = (x.dl[7] >> 30 | 4) & ~3;
        x.error = e;
        e = (int32_t)((uint32_t)e + (uint32_t)((int32_t)sum >> shift));
        x.dl[4] = (int32_t)(0u - (uint32_t)x.dl[5]);
        x.dl[5] = (int32_t)(0u - (uint32_t)x.dl[6]);
        x.dl[6] = (int32_t)((uint32_t)e - (uint32_t)x.dl[7]);
        x.dl[7] = e;
        x.dl[5] = (int32_t)((uint32_t)x.dl[5] + (uint32_t)x.dl[6]);
        x.dl[4] = (int32_t)((uint32_t)x.dl[4] + (uint32_t)x.dl[5]);
        // Передбачення першого порядку.
        const int64_t p = x.last;
        e = (int32_t)(e + (bytes_ == 1 ? (p * 15) >> 4 : (p * 31) >> 5));
        cur[c] = x.last = e;
      }
      if (at > end) return;
      if (ch > 1) {
        cur[ch - 1] = (int32_t)((uint32_t)cur[ch - 1] + (uint32_t)(cur[ch - 2] / 2));
        for (int c = ch - 2; c >= 0; c--) cur[c] = (int32_t)((uint32_t)cur[c + 1] - (uint32_t)cur[c]);
      }
      for (int c = 0; c < ch; c++) d[(size_t)i * ch + c] = cur[c] * scale;
    }
  }
  std::unique_ptr<File> file_;
  std::vector<int64_t> frames_;
  size_t next_ = 0;
  int size_ = 0, bytes_ = 2;
};
AkSource *openTta(std::unique_ptr<File> &file, int *error) {
  auto s = std::make_unique<Tta>();
  *error = s->open(std::move(file));
  return *error ? nullptr : s.release();
}
