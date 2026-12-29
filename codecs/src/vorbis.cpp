/** Vorbis I: власний декодер за відкритою специфікацією Xiph.Org. Усі межі перевіряються: файл може бути зіпсований. */
#include "source.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <complex>

namespace {
/** Біти від молодшого. */
class LowBits {
public:
  LowBits(const uint8_t *p, size_t n) : p_(p), end_(n * 8) {}
  uint32_t get(int n) {
    uint32_t v = 0;
    for (int done = 0; done < n;) {
      if (at_ >= end_) return over_ = true, v;
      const int have = std::min<int>(8 - (int)(at_ & 7), n - done);
      v |= (uint32_t)(p_[at_ >> 3] >> (at_ & 7) & ((1 << have) - 1)) << done;
      at_ += have;
      done += have;
    }
    return v;
  }
  bool over() const { return over_; }

private:
  const uint8_t *p_;
  size_t at_ = 0, end_;
  bool over_ = false;
};
int ilog(uint32_t v) { return v ? 32 - __builtin_clz(v) : 0; }

struct Book {
  int dims = 0, entries = 0;
  /** Дерево: пара дітей; відʼємне — запис −1−n, нуль — порожньо. */
  std::vector<std::array<int32_t, 2>> tree;
  std::vector<bool> full;
  std::vector<float> values;
  bool vectors = false;

  bool insert(int node, int left, int entry) {
    for (int side = 0; side < 2; side++) {
      const int32_t child = tree[node][side];
      if (left == 1) {
        if (child) continue;
        tree[node][side] = -1 - entry;
      } else {
        if (child < 0 || (child > 0 && full[child])) continue;
        int next = child;
        if (!next) {
          next = (int)tree.size();
          tree.push_back({0, 0});
          full.push_back(false);
          tree[node][side] = next;
        }
        if (!insert(next, left - 1, entry)) continue;
      }
      const auto &t = tree[node];
      full[node] = t[0] && t[1] && (t[0] < 0 || full[t[0]]) && (t[1] < 0 || full[t[1]]);
      return true;
    }
    return false;
  }
  bool parse(LowBits &b, size_t budget) {
    if (b.get(24) != 0x564342) return false;
    dims = b.get(16);
    entries = b.get(24);
    if (!entries || (size_t)entries > budget * 8 + 64) return false;
    tree.assign(1, {0, 0});
    full.assign(1, false);
    std::vector<uint8_t> len(entries);
    if (b.get(1)) {
      int l = b.get(5) + 1;
      for (int i = 0; i < entries; l++) {
        const int n = b.get(ilog(entries - i));
        if (l > 32 || n > entries - i || b.over()) return false;
        std::fill_n(len.begin() + i, n, (uint8_t)l);
        i += n;
      }
    } else {
      const bool sparse = b.get(1);
      for (auto &l : len) l = !sparse || b.get(1) ? (uint8_t)(b.get(5) + 1) : 0;
    }
    if (b.over()) return false;
    int used = 0, only = 0;
    for (int i = 0; i < entries; i++)
      if (len[i]) used++, only = i;
    // Книга з одним записом: будь-який біт означає його.
    if (used == 1) tree[0] = {-1 - only, -1 - only};
    else
      for (int i = 0; i < entries; i++)
        if (len[i] && !insert(0, len[i], i)) return false;
    const int type = b.get(4);
    if (type > 2) return false;
    if (!type) return !b.over();
    auto unpack = [&] {
      const uint32_t v = b.get(32);
      return (float)ldexp((v & 0x80000000u ? -1.0 : 1.0) * (v & 0x1FFFFF), (int)(v >> 21 & 1023) - 788);
    };
    const float low = unpack(), step = unpack();
    const int bits = b.get(4) + 1;
    const bool sequence = b.get(1);
    if (!dims) return false;
    int64_t count = (int64_t)entries * dims;
    if (type == 1) {
      count = (int64_t)floor(pow(entries, 1.0 / dims));
      while (pow(count + 1.0, dims) <= entries) count++;
      while (count > 1 && pow((double)count, dims) > entries) count--;
    }
    if (count < 1 || count > (int64_t)budget * 8 || (int64_t)entries * dims > 1 << 22) return false;
    std::vector<uint32_t> m((size_t)count);
    for (auto &x : m) x = b.get(bits);
    values.resize((size_t)entries * dims);
    for (int i = 0; i < entries; i++) {
      float last = 0;
      int64_t div = 1;
      for (int k = 0; k < dims; k++) {
        const uint32_t q = type == 1 ? m[(size_t)(i / div % count)] : m[(size_t)i * dims + k];
        const float v = (float)q * step + low + last;
        values[(size_t)i * dims + k] = v;
        if (sequence) last = v;
        if (div <= entries) div *= count;
      }
    }
    vectors = true;
    return !b.over();
  }
  int next(LowBits &b) const {
    int node = 0;
    while (!b.over()) {
      const int32_t c = tree[node][b.get(1)];
      if (c < 0) return -1 - c;
      if (!c) return -1;
      node = c;
    }
    return -1;
  }
};
struct Floor {
  int type = 1;
  // Тип 1.
  std::vector<int> parts, x, order;
  struct Class {
    int dims = 0, sub = 0, book = -1, books[8];
  };
  std::vector<Class> classes;
  int mult = 1;
  std::vector<std::pair<int, int>> near;
  // Тип 0.
  int lsp = 0, rate = 0, bark = 0, ampBits = 0, ampOffset = 0;
  std::vector<int> books;
};
struct Residue {
  int type = 0, begin = 0, end = 0, size = 1, classes = 1, book = 0;
  std::vector<std::array<int, 8>> books;
};
struct Mapping {
  int submaps = 1;
  std::vector<std::pair<int, int>> coupling;
  std::vector<int> mux, floor, residue;
};
struct Setup {
  int channels = 0, rate = 0, small = 0, large = 0;
  std::vector<Book> books;
  std::vector<Floor> floors;
  std::vector<Residue> residues;
  std::vector<Mapping> maps;
  std::vector<std::pair<bool, int>> modes;

  bool parse(const Bytes &c) {
    size_t at = 0;
    std::pair<const uint8_t *, size_t> part[3];
    for (auto &p : part) {
      if (at + 4 > c.size()) return false;
      const uint32_t n = le32(&c[at]);
      at += 4;
      if (n > c.size() - at) return false;
      p = {c.data() + at, n};
      at += n;
    }
    if (part[0].second < 30 || memcmp(part[0].first, "\x01vorbis", 7) || part[2].second < 8 || memcmp(part[2].first, "\x05vorbis", 7)) return false;
    const uint8_t *id = part[0].first;
    channels = id[11];
    rate = (int)le32(id + 12);
    small = 1 << (id[28] & 15);
    large = 1 << (id[28] >> 4);
    if (!channels || rate < 1 || small < 64 || large > 8192 || small > large) return false;
    const size_t budget = part[2].second;
    LowBits b(part[2].first + 7, budget - 7);
    books.resize(b.get(8) + 1);
    for (auto &k : books)
      if (!k.parse(b, budget)) return false;
    for (int n = b.get(6) + 1; n; n--)
      if (b.get(16)) return false;
    auto book = [&](int n) { return n >= 0 && n < (int)books.size(); };
    floors.resize(b.get(6) + 1);
    for (auto &f : floors) {
      f.type = b.get(16);
      if (f.type == 0) {
        f.lsp = b.get(8);
        f.rate = b.get(16);
        f.bark = b.get(16);
        f.ampBits = b.get(6);
        f.ampOffset = b.get(8);
        f.books.resize(b.get(4) + 1);
        for (int &x : f.books)
          if (!book(x = b.get(8)) || !books[x].vectors) return false;
        if (!f.lsp || !f.rate || !f.bark || f.ampBits > 32) return false;
        continue;
      }
      if (f.type != 1) return false;
      f.parts.resize(b.get(5));
      int most = -1;
      for (int &x : f.parts) most = std::max(most, x = b.get(4));
      f.classes.resize(most + 1);
      for (auto &k : f.classes) {
        k.dims = b.get(3) + 1;
        k.sub = b.get(2);
        if (k.sub && !book(k.book = b.get(8))) return false;
        for (int i = 0; i < 1 << k.sub; i++)
          if ((k.books[i] = (int)b.get(8) - 1) >= (int)books.size()) return false;
      }
      f.mult = b.get(2) + 1;
      const int bits = b.get(4);
      f.x = {0, 1 << bits};
      for (int p : f.parts)
        for (int i = 0; i < f.classes[p].dims; i++) f.x.push_back(b.get(bits));
      if (f.x.size() > 65 || b.over()) return false;
      for (size_t i = 0; i < f.x.size(); i++) f.order.push_back((int)i);
      std::sort(f.order.begin(), f.order.end(), [&](int p, int q) { return f.x[p] < f.x[q]; });
      for (size_t i = 1; i < f.x.size(); i++)
        if (f.x[f.order[i]] == f.x[f.order[i - 1]]) return false;
      for (size_t i = 2; i < f.x.size(); i++) {
        int lo = 0, hi = 1;
        for (int k = 0; k < (int)i; k++) {
          if (f.x[k] < f.x[i] && f.x[k] > f.x[lo]) lo = k;
          if (f.x[k] > f.x[i] && f.x[k] < f.x[hi]) hi = k;
        }
        f.near.push_back({lo, hi});
      }
    }
    residues.resize(b.get(6) + 1);
    for (auto &r : residues) {
      r.type = b.get(16);
      r.begin = b.get(24);
      r.end = b.get(24);
      r.size = b.get(24) + 1;
      r.classes = b.get(6) + 1;
      r.book = b.get(8);
      if (r.type > 2 || !book(r.book) || !books[r.book].dims || r.begin > r.end) return false;
      std::vector<int> cascade(r.classes);
      for (int &x : cascade) {
        x = b.get(3);
        if (b.get(1)) x |= b.get(5) << 3;
      }
      r.books.resize(r.classes);
      for (int i = 0; i < r.classes; i++)
        for (int k = 0; k < 8; k++) {
          r.books[i][k] = cascade[i] >> k & 1 ? (int)b.get(8) : -1;
          if (r.books[i][k] >= 0 && (!book(r.books[i][k]) || !books[r.books[i][k]].vectors)) return false;
        }
    }
    maps.resize(b.get(6) + 1);
    for (auto &m : maps) {
      if (b.get(16)) return false;
      m.submaps = b.get(1) ? b.get(4) + 1 : 1;
      if (b.get(1))
        for (int n = b.get(8) + 1; n; n--) {
          const int bits = ilog(channels - 1), p = b.get(bits), q = b.get(bits);
          if (p == q || p >= channels || q >= channels) return false;
          m.coupling.push_back({p, q});
        }
      if (b.get(2)) return false;
      m.mux.assign(channels, 0);
      if (m.submaps > 1)
        for (int &x : m.mux)
          if ((x = b.get(4)) >= m.submaps) return false;
      for (int i = 0; i < m.submaps; i++) {
        b.get(8);
        m.floor.push_back(b.get(8));
        m.residue.push_back(b.get(8));
        if (m.floor[i] >= (int)floors.size() || m.residue[i] >= (int)residues.size()) return false;
      }
    }
    modes.resize(b.get(6) + 1);
    for (auto &m : modes) {
      m.first = b.get(1);
      if (b.get(16) || b.get(16)) return false;
      if ((m.second = b.get(8)) >= (int)maps.size()) return false;
    }
    return b.get(1) && !b.over();
  }
};

/** Обернене MDCT через DCT-IV і комплексне ШПФ на чверть розміру. */
class Mdct {
public:
  void init(int n) {
    m_ = n / 2;
    const int k = m_ / 2;
    turn_.resize(k);
    root_.resize(k / 2);
    z_.resize(k);
    for (int i = 0; i < k; i++) turn_[i] = std::polar(1.0, -M_PI * (8 * i + 1) / (8.0 * m_));
    for (int i = 0; i < k / 2; i++) root_[i] = std::polar(1.0, -2 * M_PI * i / k);
  }
  /** `x` — n/2 коефіцієнтів, `y` — n відліків. */
  void run(const float *x, float *y) {
    const int k = m_ / 2;
    int bits = 0;
    while (1 << bits < k) bits++;
    for (int i = 0; i < k; i++) {
      int r = 0;
      for (int b = 0; b < bits; b++) r |= (i >> b & 1) << (bits - 1 - b);
      z_[r] = mul({x[2 * i], x[m_ - 1 - 2 * i]}, turn_[i]);
    }
    for (int half = 1; half < k; half *= 2) {
      const int step = k / (half * 2);
      for (int a = 0; a < k; a += half * 2)
        for (int j = 0; j < half; j++) {
          const auto t = mul(z_[a + j + half], root_[j * step]);
          z_[a + j + half] = z_[a + j] - t;
          z_[a + j] += t;
        }
    }
    std::vector<float> &v = v_;
    v.resize(m_);
    for (int i = 0; i < k; i++) {
      const auto c = mul(z_[i], turn_[i]);
      v[2 * i] = (float)c.real();
      v[m_ - 1 - 2 * i] = (float)-c.imag();
    }
    const int h = m_ / 2;
    for (int i = 0; i < h; i++) y[i] = v[i + h];
    for (int i = h; i < 3 * h; i++) y[i] = -v[3 * h - 1 - i];
    for (int i = 3 * h; i < 4 * h; i++) y[i] = -v[i - 3 * h];
  }

private:
  using C = std::complex<double>;
  static C mul(C a, C b) { return {a.real() * b.real() - a.imag() * b.imag(), a.real() * b.imag() + a.imag() * b.real()}; }
  int m_ = 0;
  std::vector<C> turn_, root_, z_;
  std::vector<float> v_;
};

class Vorbis : public Decoder {
public:
  bool open(const Bytes &headers) {
    if (!s_.parse(headers)) return false;
    rate = s_.rate;
    channels = s_.channels;
    roles = vorbisRoles(channels);
    preroll = s_.large;
    mdct_[0].init(s_.small);
    mdct_[1].init(s_.large);
    for (int w : {s_.small / 2, s_.large / 2}) {
      auto &v = window_[w == s_.small / 2 ? 0 : 1];
      for (int i = 0; i < w; i++) v.push_back((float)sin(M_PI_2 * pow(sin((i + 0.5) / (2 * w) * M_PI), 2)));
    }
    if (window_[1].empty()) window_[1] = window_[0];
    for (int i = 0; i < 256; i++) db_[i] = (float)pow(10, -(255 - i) * 0.546875 / 20);
    spec_.assign(channels, std::vector<float>(s_.large / 2));
    time_.assign(channels, std::vector<float>(s_.large));
    prev_.assign(channels, std::vector<float>(s_.large / 2));
    return true;
  }
  void flush() override { last_ = 0; }
  bool decode(const uint8_t *p, size_t size, std::vector<double> &out) override {
    LowBits b(p, size);
    if (!size || b.get(1)) return size == 0;
    const uint32_t mode = b.get(ilog((uint32_t)s_.modes.size() - 1));
    if (mode >= s_.modes.size()) return false;
    const bool big = s_.modes[mode].first;
    const Mapping &m = s_.maps[s_.modes[mode].second];
    const int n = big ? s_.large : s_.small, half = n / 2;
    if (big) b.get(2);
    std::vector<char> on(channels);
    std::vector<std::vector<float>> curve(channels);
    for (int c = 0; c < channels; c++) {
      curve[c].assign(half, 0);
      on[c] = floor(b, s_.floors[m.floor[m.mux[c]]], half, curve[c]);
      std::fill_n(spec_[c].begin(), half, 0.f);
    }
    std::vector<char> need = on;
    for (auto &[a, z] : m.coupling)
      if (need[a] || need[z]) need[a] = need[z] = 1;
    for (int i = 0; i < m.submaps; i++) {
      std::vector<int> group;
      for (int c = 0; c < channels; c++)
        if (m.mux[c] == i) group.push_back(c);
      residue(b, s_.residues[m.residue[i]], group, need, half);
    }
    for (size_t k = m.coupling.size(); k--;) {
      float *a = spec_[m.coupling[k].first].data(), *z = spec_[m.coupling[k].second].data();
      for (int i = 0; i < half; i++) {
        const float x = a[i], y = z[i];
        if (x > 0) {
          if (y > 0) z[i] = x - y;
          else z[i] = x, a[i] = x + y;
        } else if (y > 0) z[i] = x + y;
        else z[i] = x, a[i] = x - y;
      }
    }
    const int was = last_, count = was ? (was + n) / 4 : 0;
    const size_t base = out.size();
    out.resize(base + (size_t)count * channels);
    const int w = std::min(was, n) / 2;
    const auto &win = window_[w == s_.small / 2 ? 0 : 1];
    for (int c = 0; c < channels; c++) {
      auto &y = time_[c];
      if (on[c]) {
        for (int i = 0; i < half; i++) spec_[c][i] *= curve[c][i];
        mdct_[big].run(spec_[c].data(), y.data());
      } else std::fill_n(y.begin(), n, 0.f);
      double *o = count ? &out[base + c] : nullptr;
      const int lap = was / 4 - w / 2, shift = n / 4 - was / 4;
      for (int t = 0; t < count; t++, o += channels) {
        const int u = t - lap;
        *o = u < 0 ? prev_[c][t] : u >= w ? y[t + shift] : prev_[c][t] * win[w - 1 - u] + y[t + shift] * win[u];
      }
      std::copy_n(y.begin() + half, half, prev_[c].begin());
    }
    last_ = n;
    return true;
  }

private:
  bool floor(LowBits &b, const Floor &f, int n, std::vector<float> &out) {
    if (f.type == 0) {
      const uint32_t amp = b.get(f.ampBits);
      if (!amp || b.over()) return false;
      const uint32_t which = b.get(ilog((uint32_t)f.books.size()));
      if (which >= f.books.size()) return false;
      const Book &k = s_.books[f.books[which]];
      std::vector<double> lsp;
      double last = 0;
      while ((int)lsp.size() < f.lsp) {
        const int e = k.next(b);
        if (e < 0) return false;
        for (int i = 0; i < k.dims; i++) lsp.push_back(k.values[(size_t)e * k.dims + i] + last);
        last = lsp.back();
      }
      auto bark = [](double x) { return 13.1 * atan(.00074 * x) + 2.24 * atan(.0000000185 * x * x) + .0001 * x; };
      for (int i = 0; i < n;) {
        auto at = [&](int i) { return std::min(f.bark - 1, (int)std::floor(bark(f.rate * (double)i / (2 * n)) * f.bark / bark(.5 * f.rate))); };
        const int step = at(i);
        const double w = M_PI * step / f.bark, c = 2 * cos(w);
        double p, q;
        if (f.lsp & 1) {
          p = 1 - c * c / 4, q = 0.25;
          for (int j = 1; j < f.lsp - 1; j += 2) p *= pow(2 * cos(lsp[j]) - c, 2);
          for (int j = 0; j < f.lsp; j += 2) q *= pow(2 * cos(lsp[j]) - c, 2);
        } else {
          p = (1 - c / 2) / 2, q = (1 + c / 2) / 2;
          for (int j = 1; j < f.lsp; j += 2) p *= pow(2 * cos(lsp[j]) - c, 2);
          for (int j = 0; j < f.lsp; j += 2) q *= pow(2 * cos(lsp[j]) - c, 2);
        }
        const float v = (float)exp(.11512925 * (amp * (double)f.ampOffset / ((double)((1ull << f.ampBits) - 1) * sqrt(p + q)) - f.ampOffset));
        do out[i++] = v;
        while (i < n && at(i) == step);
      }
      return true;
    }
    if (!b.get(1)) return false;
    static const int RANGE[] = {256, 128, 86, 64};
    const int range = RANGE[f.mult - 1], bits = ilog(range - 1);
    std::vector<int> y = {(int)b.get(bits), (int)b.get(bits)};
    for (int p : f.parts) {
      const auto &k = f.classes[p];
      int c = 0;
      if (k.sub && (c = s_.books[k.book].next(b)) < 0) return false;
      for (int i = 0; i < k.dims; i++, c >>= k.sub) {
        const int book = k.books[c & ((1 << k.sub) - 1)];
        int v = 0;
        if (book >= 0 && (v = s_.books[book].next(b)) < 0) return false;
        y.push_back(v);
      }
    }
    if (b.over()) return false;
    std::vector<char> used(y.size(), 0);
    used[0] = used[1] = 1;
    for (size_t i = 2; i < y.size(); i++) {
      const auto [lo, hi] = f.near[i - 2];
      const int dy = y[hi] - y[lo], dx = f.x[hi] - f.x[lo], off = abs(dy) * (f.x[i] - f.x[lo]) / dx;
      const int guess = dy < 0 ? y[lo] - off : y[lo] + off, v = y[i], high = range - guess, room = std::min(high, guess) * 2;
      if (!v) {
        y[i] = guess;
        continue;
      }
      used[lo] = used[hi] = used[i] = 1;
      if (v >= room) y[i] = high > guess ? v : range - 1 - v;
      else y[i] = v & 1 ? guess - (v + 1) / 2 : guess + v / 2;
      y[i] = std::max(0, std::min(range - 1, y[i]));
    }
    int lx = 0, ly = std::min(255, y[0] * f.mult);
    for (size_t k = 1; k < f.order.size() && lx < n; k++) {
      const int i = f.order[k];
      if (!used[i]) continue;
      const int hx = f.x[i], hy = std::min(255, y[i] * f.mult), dy = hy - ly, dx = hx - lx;
      const int step = dy / dx, more = abs(dy) - abs(step * dx), sign = dy < 0 ? step - 1 : step + 1;
      for (int x = lx, v = ly, err = 0; x < hx && x < n; x++) {
        out[x] = db_[std::max(0, std::min(255, v))];
        err += more;
        if (err >= dx) err -= dx, v += sign;
        else v += step;
      }
      lx = hx;
      ly = hy;
    }
    for (; lx < n; lx++) out[lx] = db_[ly];
    return true;
  }
  void residue(LowBits &b, const Residue &r, const std::vector<int> &group, const std::vector<char> &need, int half) {
    std::vector<int> who;
    for (int c : group)
      if (need[c]) who.push_back(c);
    if (who.empty()) return;
    // Тип 2: усі канали групи — один почерговий вектор.
    const int inter = r.type == 2 ? (int)group.size() : 1, tracks = r.type == 2 ? 1 : (int)who.size();
    const int size = half * inter, begin = std::min(r.begin, size), end = std::min(r.end, size);
    const int parts = (end - begin) / r.size;
    const Book &cb = s_.books[r.book];
    if (parts < 1) return;
    std::vector<std::vector<uint8_t>> cls(tracks, std::vector<uint8_t>((size_t)parts + cb.dims));
    std::vector<float> flat;
    if (r.type == 2) flat.assign(size, 0);
    for (int pass = 0; pass < 8; pass++)
      for (int p = 0; p < parts;) {
        if (!pass)
          for (int t = 0; t < tracks; t++) {
            int v = cb.next(b);
            if (v < 0) return finish(r, flat, group, half);
            for (int i = cb.dims - 1; i >= 0; i--) cls[t][p + i] = (uint8_t)(v % r.classes), v /= r.classes;
          }
        for (int i = 0; i < cb.dims && p < parts; i++, p++)
          for (int t = 0; t < tracks; t++) {
            const int book = r.books[cls[t][p]][pass];
            if (book < 0) continue;
            const Book &k = s_.books[book];
            float *v = (r.type == 2 ? flat.data() : spec_[who[t]].data()) + begin + p * r.size;
            if (r.type == 0) {
              const int step = r.size / k.dims;
              for (int a = 0; a < step; a++) {
                const int e = k.next(b);
                if (e < 0) return finish(r, flat, group, half);
                for (int d = 0; d < k.dims; d++) v[a + d * step] += k.values[(size_t)e * k.dims + d];
              }
            } else
              for (int a = 0; a < r.size;) {
                const int e = k.next(b);
                if (e < 0) return finish(r, flat, group, half);
                for (int d = 0; d < k.dims && a < r.size; d++) v[a++] += k.values[(size_t)e * k.dims + d];
              }
          }
      }
    finish(r, flat, group, half);
  }
  void finish(const Residue &r, const std::vector<float> &flat, const std::vector<int> &group, int half) {
    if (r.type != 2) return;
    const size_t g = group.size();
    for (size_t c = 0; c < g; c++)
      for (int i = 0; i < half; i++) spec_[group[c]][i] = flat[i * g + c];
  }
  Setup s_;
  Mdct mdct_[2];
  std::vector<float> window_[2];
  float db_[256];
  std::vector<std::vector<float>> spec_, time_, prev_;
  int last_ = 0;
};
} // namespace

bool VorbisSizes::parse(const Bytes &headers) {
  Setup s;
  if (!s.parse(headers)) return false;
  small = s.small;
  large = s.large;
  modeBits = ilog((uint32_t)s.modes.size() - 1);
  for (auto &m : s.modes) isLarge.push_back(m.first);
  return true;
}
int VorbisSizes::frames(const uint8_t *p, size_t n) {
  if (!n || p[0] & 1) return 0;
  const size_t mode = p[0] >> 1 & ((1 << modeBits) - 1);
  if (mode >= isLarge.size()) return 0;
  const int now = isLarge[mode] ? large : small, was = last;
  last = now;
  return was ? (was + now) / 4 : 0;
}
std::unique_ptr<Decoder> vorbisDecoder(const Bytes &headers) {
  auto v = std::make_unique<Vorbis>();
  return v->open(headers) ? std::move(v) : nullptr;
}
