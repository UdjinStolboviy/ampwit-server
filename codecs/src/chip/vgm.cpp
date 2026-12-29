/** VGM / VGZ — запис звернень до мікросхем. Yamaha FM рахує ymfm (BSD), решту — власні мікросхеми. */
#include "chip.h"
#include "ymfm_opl.h"
#include "ymfm_opm.h"
#include "ymfm_opn.h"
#include <map>
#include <type_traits>

namespace {
struct Host : ymfm::ymfm_interface {
  Bytes a, b;
  uint8_t ymfm_external_read(ymfm::access_class t, uint32_t at) override {
    const Bytes &m = t == ymfm::ACCESS_ADPCM_A ? a : b;
    return at < m.size() ? m[at] : 0;
  }
  void ymfm_external_write(ymfm::access_class t, uint32_t at, uint8_t v) override {
    if (t != ymfm::ACCESS_ADPCM_B || at >= 1 << 18) return;
    if (b.size() <= at) b.resize(1 << 18);
    b[at] = v;
  }
};
struct Fm {
  Host host;
  double rate = 0;
  virtual ~Fm() = default;
  virtual void write(int port, uint8_t reg, uint8_t v) = 0;
  virtual void sample(double &l, double &r) = 0;
};
enum Shape { STEREO, MONO, SUM, OPN, OPNA };
template <class C, Shape S> struct FmOf : Fm {
  C chip{host};
  explicit FmOf(uint32_t clock) {
    if constexpr (S == OPN || S == OPNA) chip.set_fidelity(ymfm::OPN_FIDELITY_MIN);
    chip.reset();
    rate = chip.sample_rate(clock);
  }
  /** Регістр, що вмикає ноти, і номер ноти; −1 — інший регістр. */
  static int key(int port, uint8_t reg, uint8_t v) {
    if constexpr (S == OPN || S == OPNA || std::is_same_v<C, ymfm::ym2612>) return !port && reg == 0x28 ? v & 7 : -1;
    else if constexpr (std::is_same_v<C, ymfm::ym2151>) return reg == 8 ? v & 7 : -1;
    else if constexpr (S == SUM) return reg == 0x0E ? 9 : reg >= 0x20 && reg < 0x29 ? reg & 15 : -1;
    else return reg == 0xBD ? 9 : reg >= 0xB0 && reg < 0xB9 ? (reg & 15) + port * 16 : -1;
  }
  uint32_t keys = 0;
  void write(int port, uint8_t reg, uint8_t v) override {
    if (const int k = key(port, reg, v); k >= 0) {
      // «Вимкнути» й «увімкнути» в один відлік мікросхема не помітила б: справжній процесор писав повільніше.
      typename C::output_data o;
      if (keys >> k & 1) chip.generate(&o), keys = 0;
      keys |= 1u << k;
    }
    chip.write((uint32_t)port * 2, reg), chip.write((uint32_t)port * 2 + 1, v);
  }
  void sample(double &l, double &r) override {
    keys = 0;
    typename C::output_data o;
    chip.generate(&o);
    const int32_t *d = o.data;
    if constexpr (S == STEREO) l = d[0], r = d[1];
    if constexpr (S == MONO) l = r = d[0];
    if constexpr (S == SUM) l = r = d[0] + d[1];
    if constexpr (S == OPN) l = r = d[0] + (d[1] + d[2] + d[3]) / 3.0;
    if constexpr (S == OPNA) l = d[0] + d[2] * 0.7, r = d[1] + d[2] * 0.7;
    l /= 32768, r /= 32768;
  }
};
/** Скільки байтів після коду команди. */
int operands(uint8_t c, uint32_t version) {
  if (c < 0x30) return 0;
  if (c < 0x40) return 1;
  if (c < 0x4F) return version >= 0x160 ? 2 : 1;
  if (c <= 0x50) return 1;
  if (c < 0x60) return 2;
  if (c == 0x61) return 2;
  if (c == 0x68) return 11;
  if (c < 0x90) return 0;
  if (c < 0xA0) return c == 0x92 ? 5 : c == 0x93 ? 10 : c == 0x94 ? 1 : c <= 0x95 ? 4 : 0;
  if (c < 0xC0) return 2;
  return c < 0xE0 ? 3 : 4;
}

class Vgm : public Chip {
public:
  bool load(Bytes d) {
    if (d.size() < 0x40 || !is(d.data(), "Vgm ")) return false;
    d_ = std::move(d);
    version_ = le32(&d_[8]);
    begin_ = version_ >= 0x150 && le32(&d_[0x34]) ? 0x34 + (size_t)le32(&d_[0x34]) : 0x40;
    if (begin_ < 0x38 || begin_ >= d_.size()) return false;
    const double total = le32(&d_[0x18]) / 44100.0, loop = le32(&d_[0x20]) / 44100.0;
    if (const uint32_t at = le32(&d_[0x1C]); at && loop > 0) loop_ = 0x1C + (size_t)at;
    if (loop_ < begin_ || loop_ >= d_.size()) loop_ = 0;
    about_.length = total + (loop_ ? loop : 0);
    about_.fade = loop_ ? 0 : -1;
    gd3();
    return start(0) && !lanes_.empty();
  }
  ChipAbout about(int) const override { return about_; }
  bool over() const override { return done_ && !mix_.ready(); }
  bool start(int) override {
    lanes_.clear();
    for (auto &x : fm_) x.reset();
    for (auto &b : banks_) b = Bytes();
    blocks_.clear(), streams_.clear(), table_.clear();
    mix_ = Mix();
    at_ = begin_;
    wait_ = 0, seek_ = seen_ = last_ = 0, empty_ = 0, done_ = looped_ = false;
    const uint32_t sn = clock(0x0C);
    psg_[0] = psg_[1] = Sn76489();
    for (int k = 0; k < 2 && (sn & 0x3FFFFFFF); k++) {
      if (k && !(sn >> 30 & 1)) break;
      Sn76489 &c = psg_[k];
      if (version_ >= 0x110 && le16(&d_[0x28])) c.taps = le16(&d_[0x28]);
      if (version_ >= 0x110 && d_[0x2A] >= 8 && d_[0x2A] <= 24) c.width = d_[0x2A];
      if (version_ >= 0x151) c.keepZero = !(d_[0x2B] & 1);
      c.lfsr = 1u << (c.width - 1);
      lane((sn & 0x3FFFFFFF) / 16.0, 0.42, [&c](double &l, double &r) { c.clock(l, r); });
    }
    // До 1.10 усі FM ділили поле YM2413.
    const uint32_t opll = clock(0x10), old = version_ < 0x110 ? opll : 0;
    if (!(old && opll > 5000000)) add<FmOf<ymfm::ym2413, SUM>>(0, opll, 0.9);
    add<FmOf<ymfm::ym2612, STEREO>>(1, version_ < 0x110 ? (opll > 5000000 ? opll : 0) : clock(0x2C), 1);
    add<FmOf<ymfm::ym2151, STEREO>>(2, version_ < 0x110 ? 0 : clock(0x30), 0.8);
    add<FmOf<ymfm::ym2203, OPN>>(3, clock(0x44), 0.8);
    add<FmOf<ymfm::ym2608, OPNA>>(4, clock(0x48), 0.8);
    if (clock(0x4C) >> 31) add<FmOf<ymfm::ym2610b, OPNA>>(5, clock(0x4C) & 0x7FFFFFFF, 0.8);
    else add<FmOf<ymfm::ym2610, OPNA>>(5, clock(0x4C), 0.8);
    add<FmOf<ymfm::ym3812, MONO>>(6, clock(0x50), 0.8);
    add<FmOf<ymfm::ym3526, MONO>>(7, clock(0x54), 0.8);
    add<FmOf<ymfm::y8950, MONO>>(8, clock(0x58), 0.8);
    add<FmOf<ymfm::ymf262, STEREO>>(9, clock(0x5C), 0.8);
    pair(clock(0x74), [&](int k, uint32_t f) {
      ay_[k] = Ay();
      if (d_[0x79] & 16) f /= 2;
      lane(f / 8.0, 1, [this, k](double &l, double &r) {
        double v[3];
        ay_[k].clock(v);
        l = r = (v[0] + v[1] + v[2]) / 4;
      });
    });
    pair(clock(0x80), [&](int k, uint32_t f) {
      gb_[k] = GbApu();
      lane(f / 16.0, 1, [this, k](double &l, double &r) {
        double a, b;
        l = r = 0;
        for (int left = 4, n; left > 0; left -= n) n = left, gb_[k].run(n, a, b), l += a * n / 4, r += b * n / 4;
      });
    });
    pair(clock(0x84), [&](int k, uint32_t f) {
      nes_[k] = NesApu();
      nesRam_[k].assign(65536, 0);
      nes_[k].fetch = [this, k](uint16_t q) { return nesRam_[k][q]; };
      lane((f & 0x7FFFFFFF) / 8.0, 1, [this, k](double &l, double &r) {
        l = 0;
        for (int left = 8, n; left > 0; left -= n) n = left, l += nes_[k].run(n) * n / 8;
        r = l;
      });
    });
    pair(clock(0x9C) & 0x7FFFFFFF, [&](int k, uint32_t f) {
      scc_[k] = Scc();
      lane(f / 8.0, 1, [this, k](double &l, double &r) { l = r = scc_[k].clock(16); });
    });
    pair(clock(0xA4), [&](int k, uint32_t f) {
      huc_[k] = HucPsg();
      lane(f / 16.0, 1, [this, k](double &l, double &r) { huc_[k].clock(16, l, r); });
    });
    pair(clock(0xB0), [&](int k, uint32_t f) {
      pokey_[k] = std::make_unique<Pokey>();
      lane(f / 8.0, 1, [this, k](double &l, double &r) {
        l = 0;
        for (int left = 8, n; left > 0; left -= n) n = left, l += pokey_[k]->run(n) * n / 8;
        r = l;
      });
    });
    // Без FM (Master System, Game Gear) прямокутники — на повну; поруч із FM — як на платі Mega Drive.
    master_ = std::any_of(std::begin(fm_), std::end(fm_), [](auto &x) { return !!x; }) ? 1.5 : clock(0x0C) ? 3.4 : 1.6;
    return true;
  }
  void render(double *out, int frames) override {
    while (frames > 0) {
      while (!mix_.ready()) {
        // Кроки по 1/192000 с; паузи у файлі — у 1/44100 с.
        while (wait_ <= 0 && !done_) command();
        wait_ -= 44100.0 / 192000;
        if (done_) wait_ = 0;
        for (auto &[id, s] : streams_) stream(s);
        double l = 0, r = 0;
        for (auto &x : lanes_) {
          double a = 0, b = 0;
          x.lane.add(a, b);
          l += a * x.gain, r += b * x.gain;
        }
        mix_.push(l * master_, r * master_);
      }
      const int n = (int)std::min<size_t>(mix_.ready(), frames);
      mix_.take(out, n);
      out += n * 2, frames -= n;
    }
  }

private:
  struct Voice { Lane lane; double gain; };
  struct Stream {
    uint8_t chip = 0, port = 0, reg = 0, bank = 0, step = 1, base = 0;
    double rate = 0, due = 0;
    size_t from = 0, at = 0, left = 0, length = 0;
    bool loop = false;
  };
  struct Block { int bank; size_t at, size; };

  uint32_t clock(size_t at) const { return at + 4 <= begin_ && at + 4 <= d_.size() ? le32(&d_[at]) : 0; }
  void lane(double rate, double gain, std::function<void(double &, double &)> f) {
    if (rate < 1000 || rate > 2e7) return;
    lanes_.push_back({{rate, 0, 0, 0, std::move(f)}, gain});
  }
  template <class F> void pair(uint32_t clock, F make) {
    for (int k = 0; k < (clock >> 30 & 1 ? 2 : 1); k++)
      if (clock & 0x3FFFFFFF) make(k, clock & 0x3FFFFFFF);
  }
  template <class T> void add(int id, uint32_t clock, double gain) {
    pair(clock, [&](int k, uint32_t f) {
      if (f < 100000 || f > 40000000) return;
      auto &x = fm_[id * 2 + k];
      x = std::make_unique<T>(f);
      lane(x->rate, gain, [c = x.get()](double &l, double &r) { c->sample(l, r); });
    });
  }
  void fm(int id, int port, uint8_t reg, uint8_t v) {
    if (fm_[id]) fm_[id]->write(port, reg, v);
  }
  /** Команди 5x і їхні двійники Ax для другої мікросхеми. */
  void yamaha(int c, int second, uint8_t reg, uint8_t v) {
    static const int8_t ID[16] = {-1, 0, 1, 1, 2, 3, 4, 4, 5, 5, 6, 7, 8, -1, 9, 9}, PORT[16] = {0, 0, 0, 1, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 1};
    if (ID[c] >= 0) fm(ID[c] * 2 + second, PORT[c], reg, v);
  }
  void stream(Stream &s) {
    if (!s.left || s.rate <= 0) return;
    const Bytes &b = banks_[s.bank];
    for (s.due += s.rate / 192000; s.due >= 1 && s.left; s.due -= 1) {
      if (s.at < b.size()) {
        const int second = s.chip >> 7;
        if ((s.chip & 127) == 2) fm(2 + second, s.port, s.reg, b[s.at]);
        else if ((s.chip & 127) == 0) psg_[second].write(b[s.at]);
      }
      s.at += s.step;
      if (!--s.left && s.loop) s.left = s.length, s.at = s.from;
    }
  }
  void data(uint8_t type, const uint8_t *p, size_t n) {
    if (type < 0x40) {
      blocks_.push_back({type, banks_[type].size(), n});
      if (banks_[type].size() + n <= 64u << 20) banks_[type].insert(banks_[type].end(), p, p + n);
    } else if (type == 0x7F) table_.assign(p, p + n);
    else if (type < 0x7F) {
      // Стиснені відліки: кожен займає менше бітів, ніж після розпакування.
      if (n < 10) return;
      const int kind = p[0], big = p[5], small = p[6], how = p[7], plus = le16(p + 8);
      const size_t size = std::min<size_t>(le32(p + 1), 16u << 20);
      if (big != 8 || small < 1 || small > 8 || (kind != 0 && kind != 1)) return;
      Bits in(p + 10, n - 10);
      Bytes out;
      int now = plus;
      while (out.size() < size && in.left()) {
        const int v = (int)in.get(small), look = 6 + v < (int)table_.size() ? table_[6 + v] : 0;
        if (kind == 1) now = (now + look) & 255, out.push_back((uint8_t)now);
        else out.push_back((uint8_t)(how == 0 ? v + plus : how == 1 ? (v << (big - small)) + plus : look));
      }
      out.resize(size);
      data(type & 0x3F, out.data(), out.size());
    } else if (type < 0xC0) {
      if (n < 8) return;
      const size_t full = le32(p), from = le32(p + 4);
      if (full > 64u << 20 || from > full) return;
      auto put = [&](int id, bool a) {
        for (int k = 0; k < 2; k++) {
          if (!fm_[id * 2 + k]) continue;
          Bytes &m = a ? fm_[id * 2 + k]->host.a : fm_[id * 2 + k]->host.b;
          if (m.size() < full) m.resize(full);
          std::copy_n(p + 8, std::min(n - 8, full - from), m.begin() + (long)from);
        }
      };
      if (type == 0x81) put(4, false);
      if (type == 0x82) put(5, true);
      if (type == 0x83) put(5, false);
      if (type == 0x88) put(8, false);
    } else if (type == 0xC2 && n > 2) {
      const size_t from = le16(p);
      if (!nesRam_[0].empty()) std::copy_n(p + 2, std::min(n - 2, 65536 - from), nesRam_[0].begin() + (long)from);
    }
  }
  void command() {
    if (at_ >= d_.size()) return finish();
    const uint8_t c = d_[at_++];
    if (c == 0x66) return finish();
    if (c == 0x67) {
      if (at_ + 6 > d_.size()) return finish();
      const uint8_t type = d_[at_ + 1];
      const size_t n = le32(&d_[at_ + 2]) & 0x7FFFFFFF;
      at_ += 6;
      if (n > d_.size() - at_) return finish();
      // Після петлі ті самі блоки трапляються знову — другий раз не додаємо.
      if (at_ > seen_ || !looped_) data(type, &d_[at_], n), seen_ = std::max(seen_, at_);
      at_ += n;
      return;
    }
    const int n = operands(c, version_);
    if (at_ + (size_t)n > d_.size()) return finish();
    const uint8_t *p = d_.data() + at_;
    at_ += (size_t)n;
    if (c == 0x61) wait_ += le16(p);
    else if (c == 0x62) wait_ += 735;
    else if (c == 0x63) wait_ += 882;
    else if ((c & 0xF0) == 0x70) wait_ += (c & 15) + 1;
    else if ((c & 0xF0) == 0x80) {
      if (seek_ < banks_[0].size()) fm(2, 0, 0x2A, banks_[0][seek_++]);
      wait_ += c & 15;
    } else if (c == 0x50) psg_[0].write(p[0]);
    else if (c == 0x30) psg_[1].write(p[0]);
    else if (c == 0x4F) psg_[0].stereo = p[0];
    else if (c == 0x3F) psg_[1].stereo = p[0];
    else if (c > 0x50 && c < 0x60) yamaha(c & 15, 0, p[0], p[1]);
    else if (c > 0xA0 && c < 0xB0) yamaha(c & 15, 1, p[0], p[1]);
    else if (c == 0xA0) ay_[p[0] >> 7].write(p[0] & 15, p[1]);
    else if (c == 0xB3) { if ((p[0] & 127) < 0x30) gb_[p[0] >> 7].write(p[0] & 127, p[1]); }
    else if (c == 0xB4) { if ((p[0] & 127) < 0x18) nes_[p[0] >> 7].write((uint16_t)(0x4000 | (p[0] & 127)), p[1]); }
    else if (c == 0xB9) huc_[p[0] >> 7].write(p[0] & 15, p[1]);
    else if (c == 0xBB) { if (auto &x = pokey_[p[0] >> 7]) x->write(p[0] & 15, p[1]); }
    else if (c == 0xD2) {
      static const int BASE[4] = {0, 0x80, 0x8A, 0x8F};
      if ((p[0] & 127) < 4) scc_[p[0] >> 7].write(BASE[p[0] & 3] + (p[1] & 127), p[2]);
    } else if (c == 0xE0) seek_ = le32(p);
    else if (c >= 0x90 && c <= 0x95) {
      Stream &s = streams_[p[0]];
      if (c == 0x90) s.chip = p[1], s.port = p[2] & 1, s.reg = p[3];
      if (c == 0x91) s.bank = p[1] & 63, s.step = std::max<uint8_t>(1, p[2]), s.base = p[3];
      if (c == 0x92) s.rate = std::min(le32(p + 1), 192000u);
      auto play = [&](size_t from, size_t length, bool loop) { s.from = s.at = from + s.base, s.left = s.length = length, s.loop = loop, s.due = 1; };
      if (c == 0x93) {
        const size_t from = le32(p + 1) == 0xFFFFFFFF ? s.at : le32(p + 1), v = le32(p + 6);
        const int how = p[5] & 3;
        const size_t rest = banks_[s.bank].size() > from ? banks_[s.bank].size() - from : 0;
        if (how) play(from, how == 1 ? v : how == 2 ? (size_t)(v / 1000.0 * s.rate) : rest / s.step, p[5] & 128);
      }
      if (c == 0x94) { if (p[0] == 255) for (auto &[id, x] : streams_) x.left = 0; else s.left = 0; }
      if (c == 0x95) {
        int k = le16(p + 1);
        for (auto &b : blocks_)
          if (b.bank == s.bank && !k--) { play(b.at, b.size / s.step, p[3] & 1); break; }
      }
    }
  }
  void finish() {
    if (!loop_ || at_ == loop_) return void(done_ = true);
    // Петля без жодної паузи тримала б нас вічно.
    if (looped_ && at_ == last_ && wait_ <= 0 && ++empty_ > 2) return void(done_ = true);
    last_ = at_;
    looped_ = true;
    at_ = loop_;
  }
  void gd3() {
    size_t p = le32(&d_[0x14]);
    if (!p || (p += 0x14) + 12 > d_.size() || !is(&d_[p], "Gd3 ")) return;
    const size_t end = std::min(d_.size(), p + 12 + (size_t)le32(&d_[p + 8]));
    std::vector<std::string> v;
    std::string s;
    for (p += 12; p + 2 <= end && v.size() < 11; p += 2) {
      uint32_t c = le16(&d_[p]);
      if (!c) { v.push_back(std::move(s)), s.clear(); continue; }
      if (c >= 0xD800 && c < 0xDC00 && p + 4 <= end) c = 0x10000 + ((c & 0x3FF) << 10) + (le16(&d_[p += 2]) & 0x3FF);
      if (c < 0x80) s += (char)c;
      else if (c < 0x800) s += (char)(0xC0 | c >> 6), s += (char)(0x80 | (c & 63));
      else if (c < 0x10000) s += (char)(0xE0 | c >> 12), s += (char)(0x80 | (c >> 6 & 63)), s += (char)(0x80 | (c & 63));
      else s += (char)(0xF0 | c >> 18), s += (char)(0x80 | (c >> 12 & 63)), s += (char)(0x80 | (c >> 6 & 63)), s += (char)(0x80 | (c & 63));
    }
    v.resize(11);
    auto pick = [&](int k) { return v[k].empty() ? v[k + 1] : v[k]; };
    about_.title = pick(0), about_.game = pick(2), about_.author = pick(6);
  }

  Bytes d_, banks_[64], table_, nesRam_[2];
  ChipAbout about_;
  uint32_t version_ = 0;
  size_t begin_ = 0, loop_ = 0, at_ = 0, seek_ = 0, seen_ = 0, last_ = 0;
  double wait_ = 0, master_ = 1;
  int empty_ = 0;
  bool done_ = false, looped_ = false;
  Mix mix_;
  std::vector<Voice> lanes_;
  std::unique_ptr<Fm> fm_[20];
  Sn76489 psg_[2];
  Ay ay_[2];
  GbApu gb_[2];
  NesApu nes_[2];
  Scc scc_[2];
  HucPsg huc_[2];
  std::unique_ptr<Pokey> pokey_[2];
  std::map<int, Stream> streams_;
  std::vector<Block> blocks_;
};
} // namespace
std::unique_ptr<Chip> openVgm(Bytes d) {
  auto c = std::make_unique<Vgm>();
  return c->load(std::move(d)) ? std::move(c) : nullptr;
}
