/** NSF / NSFe (NES), GBS (Game Boy), SPC (SNES). */
#include "chip.h"
#include "ymfm_opl.h"

struct FmHost : ymfm::ymfm_interface {};

// ── NES ─────────────────────────────────────────────────────────────────────

namespace {
struct Fds {
  uint8_t wave[64] = {}, table[64] = {}, r[16] = {}, master = 0xE8;
  int volume = 0, volumeTick = 0, gain = 0, gainTick = 0, mod = 0, last = 0;
  uint32_t at = 0, modAt = 0;
  void write(uint16_t q, uint8_t v) {
    if (q >= 0x4040 && q < 0x4080) {
      if (r[9] & 128) wave[q & 63] = v & 63;
      return;
    }
    if (q == 0x408A) master = v;
    if (q < 0x4080 || q > 0x408A) return;
    const int k = q & 15;
    r[k] = v;
    if (k == 0 && v & 128) volume = v & 63;
    if (k == 4 && v & 128) gain = v & 63;
    if (k == 5) mod = (int8_t)(v << 1) >> 1;
    if (k == 7 && v & 128) modAt = modAt & 0x3F0000;
    if (k == 8 && r[7] & 128) {
      const int p = modAt >> 16 & 63;
      table[p] = table[(p + 1) & 63] = v & 7;
      modAt = (modAt + 0x20000) & 0x3FFFFF;
    }
  }
  /** До восьми тактів разом: за цей час таблиці не зсуваються більш як на крок. */
  double run(int n) {
    if (!(r[3] & 64) && master) {
      auto envelope = [&](uint8_t c, int &level, int &tick) {
        if (c & 128 || (tick += n) < 8 * ((c & 63) + 1) * master) return;
        tick = 0;
        if (c & 64) level += level < 32;
        else level -= level > 0;
      };
      if (!(r[3] & 128)) envelope(r[0], volume, volumeTick), envelope(r[4], gain, gainTick);
    }
    const int f = r[6] | (r[7] & 15) << 8;
    if (!(r[7] & 128) && f) {
      const uint32_t was = modAt >> 16;
      modAt = (modAt + (uint32_t)(f * n)) & 0x3FFFFF;
      if (modAt >> 16 != was) {
        static const int8_t STEP[8] = {0, 1, 2, 4, 0, -4, -2, -1};
        const int s = table[modAt >> 16];
        mod = s == 4 ? 0 : mod + STEP[s];
        if (mod > 63) mod -= 128;
        if (mod < -64) mod += 128;
      }
    }
    int pitch = r[2] | (r[3] & 15) << 8;
    if (gain) {
      int t = mod * gain;
      const int rem = t & 15;
      t >>= 4;
      if (rem && !(t & 128)) t += mod < 0 ? -1 : 2;
      if (t >= 192) t -= 256;
      else if (t < -64) t += 256;
      t *= pitch;
      pitch += (t >> 6) + ((t & 63) >= 32);
    }
    if (!(r[3] & 128)) at = (at + (uint32_t)(std::max(0, pitch) * n)) & 0x3FFFFF;
    // Поки таблицю пишуть, звук стоїть.
    if (!(r[9] & 128)) last = wave[at >> 16] * std::min(volume, 32);
    static const double M[4] = {1, 2 / 3.0, 0.5, 0.4};
    return last / (63.0 * 32) * M[r[9] & 3] * 0.36;
  }
};
struct Vrc6 {
  uint8_t r[3][3] = {};
  int count[3] = {}, pos[3] = {}, saw = 0;
  void write(uint16_t q, uint8_t v) {
    const int k = (q >> 12) - 9, i = q & 3;
    if (i > 2) return;
    r[k][i] = v;
    if (i == 2 && !(v & 128)) pos[k] = saw = 0;
  }
  int next() const {
    int n = 1 << 12;
    for (int k = 0; k < 3; k++)
      if (r[k][2] & 128) n = std::min(n, count[k] + 1);
    return std::max(1, n);
  }
  double run(int n) {
    int s = 0;
    for (int k = 0; k < 3; k++) {
      if (!(r[k][2] & 128)) continue;
      if ((count[k] -= n) < 0) {
        count[k] = r[k][1] | (r[k][2] & 15) << 8;
        if (k < 2) pos[k] = (pos[k] + 1) & 15;
        else if (++pos[2] >= 14) pos[2] = saw = 0;
        else if (!(pos[2] & 1)) saw = (saw + (r[2][0] & 63)) & 255;
      }
      if (k == 2) s += saw >> 3;
      else if (r[k][0] & 128 || pos[k] <= (r[k][0] >> 4 & 7)) s += r[k][0] & 15;
    }
    return s * 0.0099;
  }
};
struct N163 {
  uint8_t ram[128] = {}, at = 0;
  int tick = 0, now = 0;
  double level[8] = {}, sum = 0;
  void write(uint8_t v) {
    ram[at & 127] = v;
    if (at & 128) at = (uint8_t)(128 | (at + 1));
  }
  uint8_t read() {
    const uint8_t v = ram[at & 127];
    if (at & 128) at = (uint8_t)(128 | (at + 1));
    return v;
  }
  int next() const { return 15 - tick; }
  double run(int cycles) {
    if ((tick += cycles) < 15) return sum;
    tick = 0;
    const int n = (ram[127] >> 4 & 7) + 1;
    if (++now >= n) now = 0;
    uint8_t *c = ram + 0x78 - now * 8;
    const uint32_t f = c[0] | c[2] << 8 | (uint32_t)(c[4] & 3) << 16, size = (uint32_t)(256 - (c[4] & 0xFC)) << 16;
    uint32_t phase = c[1] | c[3] << 8 | (uint32_t)c[5] << 16;
    phase = (phase + f) % size;
    c[1] = (uint8_t)phase, c[3] = (uint8_t)(phase >> 8), c[5] = (uint8_t)(phase >> 16);
    const uint8_t q = (uint8_t)((phase >> 16) + c[6]);
    level[now] = ((ram[q >> 1 & 127] >> (q & 1 ? 4 : 0) & 15) - 8) * (c[7] & 15);
    sum = 0;
    for (int k = 0; k < n; k++) sum += level[k];
    return sum = sum / n * 0.001;
  }
};

class Nsf : public Clocked, Bus {
public:
  bool load(const Bytes &d) {
    if (d.size() > 128 && is(d.data(), "NESM")) {
      const uint8_t *h = d.data();
      songs_ = h[6];
      place_ = le16(h + 8), init_ = le16(h + 10), play_ = le16(h + 12);
      about_.game = fixed(h + 14, 32), about_.author = fixed(h + 46, 32);
      pal_ = (h[0x7A] & 3) == 1;
      speed_ = le16(h + (pal_ ? 0x78 : 0x6E));
      memcpy(banks_, h + 0x70, 8);
      extra_ = h[0x7B];
      rom_.assign(d.begin() + 128, d.end());
    } else if (d.size() > 12 && is(d.data(), "NSFE")) {
      for (size_t p = 4; p + 8 <= d.size();) {
        const size_t n = le32(&d[p]);
        const uint8_t *id = &d[p + 4], *b = id + 4;
        if (n > d.size() - p - 8) break;
        if (is(id, "INFO") && n >= 9) place_ = le16(b), init_ = le16(b + 2), play_ = le16(b + 4), pal_ = (b[6] & 3) == 1, extra_ = b[7], songs_ = b[8];
        if (is(id, "DATA")) rom_.assign(b, b + n);
        if (is(id, "BANK")) memcpy(banks_, b, std::min<size_t>(8, n));
        if (is(id, "time")) for (size_t i = 0; i + 4 <= n; i += 4) times_.push_back((int32_t)le32(b + i) / 1000.0);
        auto text = [&](std::vector<std::string> &to) { for (size_t i = 0; i < n; i += to.back().size() + 1) to.emplace_back((const char *)b + i, strnlen((const char *)b + i, n - i)); };
        if (is(id, "tlbl")) text(names_);
        if (is(id, "auth")) {
          std::vector<std::string> v;
          text(v);
          if (!v.empty()) about_.game = v[0];
          if (v.size() > 1) about_.author = v[1];
        }
        p += 8 + n;
      }
    }
    if (!songs_ || rom_.empty() || place_ < 0x6000) return false;
    banked_ = std::any_of(banks_, banks_ + 8, [](uint8_t b) { return b; });
    if (banked_) rom_.insert(rom_.begin(), place_ & 0xFFF, 0);
    if (!speed_) speed_ = pal_ ? 20000 : 16639;
    clock_ = pal_ ? 1662607 : 1789773;
    mix.clocked(clock_);
    return true;
  }
  int count() const override { return songs_; }
  ChipAbout about(int t) const override {
    ChipAbout a = about_;
    if (t < (int)names_.size()) a.title = names_[t];
    if (t < (int)times_.size()) a.length = std::max(0.0, times_[t]);
    return a;
  }
  bool start(int t) override {
    memset(ram_, 0, sizeof ram_);
    high_.assign(0xA000, 0);
    if (!banked_) std::copy_n(rom_.begin(), std::min<size_t>(rom_.size(), 0x10000 - place_), high_.begin() + (place_ - 0x6000));
    else {
      if (extra_ & 4) bank(0, banks_[6]), bank(1, banks_[7]);
      for (int k = 0; k < 8; k++) bank(k + 2, banks_[k]);
    }
    apu_ = NesApu();
    apu_.pal = pal_;
    apu_.fetch = [this](uint16_t q) { return read(q); };
    more_ = NesApu();
    more_.fetch = [](uint16_t) { return (uint8_t)0; };
    more_.pulse[0].r[1] = more_.pulse[1].r[1] = 8;
    fds_ = Fds();
    vrc6_ = Vrc6();
    n163_ = N163();
    ay_ = Ay();
    vrc7_ = extra_ & 2 ? std::make_unique<ymfm::ds1001>(host_) : nullptr;
    if (vrc7_) vrc7_->reset();
    mix.clear();
    for (uint16_t q = 0x4000; q < 0x4014; q++) write(q, 0);
    write(0x4015, 15);
    write(0x4017, 0x40);
    cpu_ = Core(*this);
    cpu_.a = (uint8_t)t;
    cpu_.x = pal_;
    wait_ = 0;
    call(init_);
    return true;
  }

protected:
  static const uint16_t IDLE = 0x4FF0;
  void call(uint16_t q) {
    cpu_.push((IDLE - 1) >> 8), cpu_.push((IDLE - 1) & 255);
    cpu_.pc = q;
  }
  void step() override {
    if (cpu_.pc == IDLE || cpu_.jammed) {
      if (wait_ <= 0) {
        wait_ += speed_ * 1e-6 * clock_;
        if (!cpu_.jammed) call(play_);
      }
      tick((int)std::max(1.0, std::min(512.0, std::ceil(wait_))));
    } else tick(cpu_.step());
  }
  void tick(int n) {
    wait_ -= n;
    while (n > 0) {
      int t = n;
      if (extra_ & 1) t = std::min(t, vrc6_.next());
      if (extra_ & 4) t = std::min(t, 8);
      if (extra_ & 16) t = std::min(t, n163_.next());
      if (extra_ & 32) t = std::min(t, 16 - divide_);
      if (extra_ & 2) t = std::min(t, 36 - fmAt_);
      double s = apu_.run(t);
      if (extra_ & 1) s += vrc6_.run(t);
      if (extra_ & 4) s += fds_.run(t);
      if (extra_ & 8)
        for (int left = t; left > 0;) {
          int k = left;
          s += more_.run(k) * k / t;
          left -= k;
        }
      if (extra_ & 16) s += n163_.run(t);
      if (extra_ & 32) {
        if ((divide_ += t) >= 16) {
          double v[3];
          ay_.clock(v);
          divide_ = 0;
          fme_ = (v[0] + v[1] + v[2]) * 0.32;
        }
        s += fme_;
      }
      if (vrc7_) {
        if ((fmAt_ += t) >= 36) {
          fmAt_ = 0;
          ymfm::ds1001::output_data o;
          vrc7_->generate(&o);
          fm_ = (o.data[0] + o.data[1]) / 32768.0 * 1.5;
        }
        s += fm_;
      }
      mix.add(s * 1.6, s * 1.6, t);
      n -= t;
    }
  }
  void bank(int k, int n) {
    // 0–1 — $6000–$7FFF (лише FDS), 2–9 — $8000–$FFFF.
    for (size_t i = 0, from = (size_t)n * 4096; i < 4096; i++) high_[k * 4096 + i] = from + i < rom_.size() ? rom_[from + i] : 0;
  }
  uint8_t read(uint16_t q) override {
    if (q < 0x2000) return ram_[q & 0x7FF];
    if (q >= 0x6000) return high_[q - 0x6000];
    if (q == 0x4015) return apu_.status();
    if (q == 0x4800 && extra_ & 16) return n163_.read();
    if (extra_ & 4) {
      if (q >= 0x4040 && q < 0x4080) return fds_.wave[q & 63] | 64;
      if (q == 0x4090) return (uint8_t)(fds_.volume | 64);
      if (q == 0x4092) return (uint8_t)(fds_.gain | 64);
    }
    if (extra_ & 8) {
      if (q == 0x5205) return (uint8_t)(mul_[0] * mul_[1]);
      if (q == 0x5206) return (uint8_t)(mul_[0] * mul_[1] >> 8);
      if (q >= 0x5C00) return ex_[q - 0x5C00];
    }
    return (uint8_t)(q >> 8);
  }
  void write(uint16_t q, uint8_t v) override {
    if (q < 0x2000) return void(ram_[q & 0x7FF] = v);
    if (q >= 0x4000 && q < 0x4018) return apu_.write(q, v);
    if (q >= 0x5FF6 && q < 0x6000 && banked_ && (q >= 0x5FF8 || extra_ & 4)) return bank(q - 0x5FF6, v);
    if (extra_ & 4) {
      if (q >= 0x4040 && q < 0x40A0) return fds_.write(q, v);
      if (q >= 0x6000 && q < 0xE000) return void(high_[q - 0x6000] = v);
    }
    if (extra_ & 8) {
      if (q >= 0x5000 && q < 0x5008 && (q & 3) != 1) return more_.write((uint16_t)(q - 0x1000), v);
      if (q == 0x5015) return more_.write(0x4015, v & 3);
      if (q == 0x5205 || q == 0x5206) return void(mul_[q & 1 ? 0 : 1] = v);
      if (q >= 0x5C00 && q < 0x5FF6) return void(ex_[q - 0x5C00] = v);
    }
    if (extra_ & 16) {
      if (q == 0x4800) return n163_.write(v);
      if (q >= 0xF800) return void(n163_.at = v);
    }
    if (extra_ & 1 && q >= 0x9000 && q < 0xC000) return vrc6_.write(q, v);
    if (vrc7_ && (q == 0x9010 || q == 0x9030)) return vrc7_->write(q == 0x9030, v);
    if (extra_ & 32) {
      if (q >= 0xC000 && q < 0xE000) return void(select_ = v);
      if (q >= 0xE000) return ay_.write(select_, v);
    }
    if (q >= 0x6000 && q < 0x8000) high_[q - 0x6000] = v;
  }

private:
  Bytes rom_, high_;
  uint8_t ram_[0x800], ex_[0x400] = {}, banks_[8] = {}, mul_[2] = {}, select_ = 0;
  int songs_ = 0, place_ = 0, init_ = 0, play_ = 0, speed_ = 0, extra_ = 0, divide_ = 0, fmAt_ = 0;
  bool pal_ = false, banked_ = false;
  double clock_ = 0, wait_ = 0, fme_ = 0, fm_ = 0;
  ChipAbout about_;
  std::vector<double> times_;
  std::vector<std::string> names_;
  NesApu apu_, more_;
  Fds fds_;
  Vrc6 vrc6_;
  N163 n163_;
  Ay ay_;
  FmHost host_;
  std::unique_ptr<ymfm::ds1001> vrc7_;
  struct Core : Cpu6502 {
    using Cpu6502::Cpu6502;
    Core &operator=(const Core &o) {
      pc = o.pc, a = o.a, x = o.x, y = o.y, s = o.s, p = o.p, jammed = false;
      return *this;
    }
  } cpu_{*this};
};

// ── Game Boy ────────────────────────────────────────────────────────────────

class Gbs : public Clocked, Bus {
public:
  bool load(const Bytes &d) {
    if (d.size() <= 112 || memcmp(d.data(), "GBS", 3)) return false;
    memcpy(h_, d.data(), 112);
    const int at = le16(h_ + 6);
    if (!h_[4] || at < 0x400 || at >= 0x8000) return false;
    rom_.assign(at, 0);
    for (int k = 0; k < 8; k++) {
      // RST n → адреса завантаження + n.
      const int to = at + k * 8;
      rom_[k * 8] = 0xC3, rom_[k * 8 + 1] = (uint8_t)to, rom_[k * 8 + 2] = (uint8_t)(to >> 8);
    }
    rom_.insert(rom_.end(), d.begin() + 112, d.end());
    rom_.resize((rom_.size() + 0x3FFF) & ~(size_t)0x3FFF);
    mix.clocked(4194304);
    return true;
  }
  int count() const override { return h_[4]; }
  ChipAbout about(int) const override { return {"", fixed(h_ + 0x30, 32), fixed(h_ + 0x10, 32)}; }
  bool start(int t) override {
    memset(ram_, 0, sizeof ram_);
    memset(hi_, 0, sizeof hi_);
    apu_ = GbApu();
    mix.clear();
    static const uint8_t WAVE[16] = {0x84, 0x40, 0x43, 0xAA, 0x2D, 0x78, 0x92, 0x3C, 0x60, 0x59, 0x59, 0xB0, 0x34, 0xB8, 0x2E, 0xDA};
    for (int k = 0; k < 16; k++) apu_.write(0x20 + k, WAVE[k]);
    apu_.write(0x14, 0x77), apu_.write(0x15, 0xFF);
    bank_ = 1;
    tma_ = h_[14], tac_ = h_[15];
    cpu_.pc = 0, cpu_.a = (uint8_t)t, cpu_.f = cpu_.b = cpu_.c = cpu_.d = cpu_.e = cpu_.h = cpu_.l = 0;
    cpu_.sp = le16(h_ + 12);
    wait_ = 0;
    call(le16(h_ + 8));
    return true;
  }

protected:
  static const uint16_t IDLE = 0xFEF0;
  void call(uint16_t q) {
    cpu_.halted = false;
    cpu_.push(IDLE);
    cpu_.pc = q;
  }
  double period() const {
    static const int R[4] = {1024, 16, 64, 256};
    return tac_ & 4 ? (double)R[tac_ & 3] * (256 - tma_) / (tac_ & 128 ? 2 : 1) : 70224;
  }
  void step() override {
    int n = 4;
    if (cpu_.pc == IDLE || cpu_.halted) {
      if (wait_ <= 0) wait_ += period(), call(le16(h_ + 10));
      else n = std::max(4, std::min(512, (int)wait_ & ~3));
    } else n = cpu_.step();
    wait_ -= n;
    for (n >>= 2; n > 0;) {
      int t = n;
      double l, r;
      apu_.run(t, l, r);
      mix.add(l, r, t * 4);
      n -= t;
    }
  }
  uint8_t read(uint16_t q) override {
    if (q < 0x4000) return rom_[q];
    if (q < 0x8000) return rom_[(size_t)(bank_ * 0x4000 + (q & 0x3FFF)) % rom_.size()];
    if (q < 0xE000) return ram_[q - 0x8000];
    if (q >= 0xFF10 && q < 0xFF40) return apu_.read(q - 0xFF10);
    if (q == 0xFF04) return (uint8_t)(++div_);
    if (q == 0xFF44) return 0x91;
    return q >= 0xFF00 ? hi_[q & 255] : q < 0xFE00 ? ram_[q - 0xA000] : 0xFF;
  }
  void write(uint16_t q, uint8_t v) override {
    if (q >= 0x2000 && q < 0x4000) bank_ = v ? v : 1;
    else if (q >= 0x8000 && q < 0xE000) ram_[q - 0x8000] = v;
    else if (q >= 0xE000 && q < 0xFE00) ram_[q - 0xA000] = v;
    else if (q >= 0xFF10 && q < 0xFF40) apu_.write(q - 0xFF10, v);
    else if (q >= 0xFF00) {
      hi_[q & 255] = v;
      if (q == 0xFF06) tma_ = v;
      if (q == 0xFF07) tac_ = (tac_ & 0x80) | (v & 7);
    }
  }

private:
  Bytes rom_;
  uint8_t h_[112], ram_[0x6000], hi_[256], div_ = 0;
  int bank_ = 1, tma_ = 0, tac_ = 0;
  double wait_ = 0;
  GbApu apu_;
  Sm83 cpu_{*this};
};

// ── SNES ────────────────────────────────────────────────────────────────────

const int16_t *gaussTable() {
  // Таблицю з мікросхеми відтворює ця формула: дзвін, зважений трьома косинусами; кожна четвірка дає в сумі 2048.
  static const std::vector<int16_t> t = [] {
    std::vector<double> v(512);
    for (int n = 0; n < 512; n++) {
      const double k = 0.5 + n, s = sin(M_PI * k * 1.280 / 1024), a = (cos(M_PI * k * 2 / 1023) - 1) * 0.5, b = (cos(M_PI * k * 4 / 1023) - 1) * 0.08;
      v[511 - n] = s * (a + b + 1) / k;
    }
    for (int p = 0; p < 128; p++) {
      const double sum = v[p] + v[p + 256] + v[511 - p] + v[255 - p], scale = 2048 / sum;
      v[p] *= scale, v[p + 256] *= scale, v[511 - p] *= scale, v[255 - p] *= scale;
    }
    std::vector<int16_t> out;
    for (double x : v) out.push_back((int16_t)std::floor(x + 0.5));
    return out;
  }();
  return t.data();
}
int clip16(int v) { return std::max(-32768, std::min(32767, v)); }

struct Dsp {
  uint8_t r[128] = {}, *ram = nullptr;
  struct Voice {
    int buf[12] = {}, at = 0, pos = 0, env = 0, hidden = 0, mode = 0, delay = 0, brr = 0, off = 0, out = 0;
  } v[8];
  enum { Release, Attack, Decay, Sustain };
  int counter = 0, noise = 0x4000, on = 0, echoAt = 0, echoLength = 0, histAt = 0;
  int hist[8][2] = {};
  bool every = false;

  bool due(int rate) const {
    static const uint16_t P[32] = {0, 2048, 1536, 1280, 1024, 768, 640, 512, 384, 320, 256, 192, 160, 128, 96, 80, 64, 48, 40, 32, 24, 20, 16, 12, 10, 8, 6, 5, 4, 3, 2, 1};
    static const uint16_t O[3] = {536, 0, 1040};
    if (!rate) return false;
    if (rate >= 30) return !(counter % P[rate]);
    return !((counter + O[rate % 3]) % P[rate]);
  }
  void write(int k, uint8_t d) {
    if (k & 128) return;
    r[k] = d;
    if (k == 0x4C) on = d;
    if (k == 0x7C) r[k] = 0;
  }
  void envelope(int k) {
    Voice &x = v[k];
    const uint8_t a1 = r[k * 16 + 5], a2 = r[k * 16 + 6], g = r[k * 16 + 7];
    if (x.mode == Release) return void(x.env = std::max(0, x.env - 8));
    int rate, e = x.env;
    if (a1 & 128) {
      if (x.mode == Attack) rate = (a1 & 15) * 2 + 1, e += rate < 31 ? 32 : 1024;
      else e--, e -= e >> 8, rate = x.mode == Decay ? (a1 >> 3 & 14) + 16 : a2 & 31;
    } else if (!(g & 128)) e = (g & 127) * 16, rate = 31;
    else {
      rate = g & 31;
      const int m = g >> 5 & 3;
      if (m == 0) e -= 32;
      else if (m == 1) e--, e -= e >> 8;
      else e += m == 3 && (unsigned)x.hidden >= 0x600 ? 8 : 32;
    }
    if (x.mode == Decay && (e >> 8) == ((a1 & 128 ? a2 : g) >> 5)) x.mode = Sustain;
    x.hidden = e;
    if (e < 0 || e > 0x7FF) {
      e = e < 0 ? 0 : 0x7FF;
      if (x.mode == Attack) x.mode = Decay;
    }
    if (due(rate)) x.env = e;
  }
  void decode(Voice &x) {
    const uint8_t head = ram[x.brr];
    for (int k = 0; k < 4; k++) {
      const uint8_t b = ram[(x.brr + 1 + x.off * 2 + (k >> 1)) & 0xFFFF];
      int s = (int8_t)(k & 1 ? b << 4 : b & 0xF0) >> 4;
      const int range = head >> 4, f = head >> 2 & 3;
      s = range <= 12 ? (s << range) >> 1 : s < 0 ? -2048 : 0;
      const int p1 = x.buf[(x.at + 11) % 12], p2 = x.buf[(x.at + 10) % 12] >> 1;
      if (f == 1) s += (p1 >> 1) + (-p1 >> 5);
      if (f == 2) s += p1 - p2 + (p2 >> 4) + (p1 * -3 >> 6);
      if (f == 3) s += p1 - p2 + (p1 * -13 >> 7) + (p2 * 3 >> 4);
      x.buf[x.at] = (int16_t)(clip16(s) * 2);
      x.at = (x.at + 1) % 12;
    }
  }
  void clock(int &l, int &rr) {
    const int16_t *g = gaussTable();
    counter = counter ? counter - 1 : 30719;
    const uint8_t flags = r[0x6C];
    if (due(flags & 31)) noise = ((noise << 13 ^ noise << 14) & 0x4000) | noise >> 1;
    every = !every;
    int kon = 0, koff = r[0x5C];
    if (every) kon = on, on = 0;
    int sl = 0, sr = 0, el = 0, er = 0, before = 0;
    for (int k = 0; k < 8; k++) {
      Voice &x = v[k];
      const int bit = 1 << k, dir = r[0x5D] * 256 + r[k * 16 + 4] * 4;
      int pitch = (r[k * 16 + 2] | r[k * 16 + 3] << 8) & 0x3FFF;
      if (k && r[0x2D] & bit) pitch += ((before >> 5) * pitch) >> 10;
      if (kon & bit) x.delay = 5, x.mode = Attack;
      if (x.delay) {
        if (x.delay == 5) x.brr = ram[dir & 0xFFFF] | ram[(dir + 1) & 0xFFFF] << 8, x.off = x.at = 0, std::fill(x.buf, x.buf + 12, 0), r[0x7C] &= (uint8_t)~bit;
        x.env = x.hidden = 0;
        x.delay--;
        x.pos = 0;
        if (x.delay < 3 && x.delay >= 0 && x.off < 3) decode(x), x.off++;
        pitch = 0;
        if (!x.delay) x.pos = 0;
      }
      // Чотири сусідні відліки — і дзвін Гаусса між ними.
      const int f = x.pos >> 4 & 255, p = x.at + (x.pos >> 12);
      int s = g[255 - f] * x.buf[p % 12] >> 11;
      s += g[511 - f] * x.buf[(p + 1) % 12] >> 11;
      s += g[256 + f] * x.buf[(p + 2) % 12] >> 11;
      s = (int16_t)s;
      s += g[f] * x.buf[(p + 3) % 12] >> 11;
      s = clip16(s) & ~1;
      if (r[0x3D] & bit) s = (int16_t)(noise * 2);
      s = (s * x.env >> 11) & ~1;
      x.out = before = s;
      r[k * 16 + 8] = (uint8_t)(x.env >> 4), r[k * 16 + 9] = (uint8_t)(s >> 8);
      if (flags & 128 || ((ram[x.brr] & 3) == 1 && !x.delay)) x.mode = Release, x.env = 0;
      if (every && koff & bit) x.mode = Release;
      if (!x.delay) envelope(k);
      const int a = s * (int8_t)r[k * 16] >> 7, b = s * (int8_t)r[k * 16 + 1] >> 7;
      sl = clip16(sl + a), sr = clip16(sr + b);
      if (r[0x4D] & bit) el = clip16(el + a), er = clip16(er + b);
      x.pos += pitch;
      while (x.pos >= 0x4000) {
        x.pos -= 0x4000;
        if (x.off >= 4) {
          x.off = 0;
          if (ram[x.brr] & 1) x.brr = ram[(dir + 2) & 0xFFFF] | ram[(dir + 3) & 0xFFFF] << 8, r[0x7C] |= (uint8_t)bit;
          else x.brr = (x.brr + 9) & 0xFFFF;
        }
        decode(x);
        x.off++;
      }
    }
    // Луна: вісім відводів по кільцю в памʼяті.
    uint8_t *e = ram + ((r[0x6D] * 256 + echoAt) & 0xFFFF);
    const bool tail = (r[0x6D] * 256 + echoAt) % 65536 > 65532;
    histAt = (histAt + 1) & 7;
    int f[2] = {};
    for (int c = 0; c < 2; c++) {
      hist[histAt][c] = tail ? 0 : (int16_t)le16(e + c * 2) >> 1;
      for (int k = 0; k < 7; k++) f[c] += hist[(histAt + 1 + k) & 7][c] * (int8_t)r[k * 16 + 15] >> 6;
      f[c] = (int16_t)f[c] + (hist[histAt][c] * (int8_t)r[0x7F] >> 6);
      f[c] = clip16(f[c]) & ~1;
    }
    l = clip16((int16_t)(sl * (int8_t)r[0x0C] >> 7) + (int16_t)(f[0] * (int8_t)r[0x2C] >> 7));
    rr = clip16((int16_t)(sr * (int8_t)r[0x1C] >> 7) + (int16_t)(f[1] * (int8_t)r[0x3C] >> 7));
    if (!(flags & 32) && !tail)
      for (int c = 0; c < 2; c++) {
        const int w = clip16((c ? er : el) + (int16_t)(f[c] * (int8_t)r[0x0D] >> 7)) & ~1;
        e[c * 2] = (uint8_t)w, e[c * 2 + 1] = (uint8_t)(w >> 8);
      }
    if (!echoAt) echoLength = (r[0x7D] & 15) * 2048;
    if ((echoAt += 4) >= echoLength) echoAt = 0;
    if (flags & 64) l = rr = 0;
  }
};

class Spc : public Chip, Bus {
public:
  bool load(Bytes d) {
    if (d.size() < 0x10180 || memcmp(d.data(), "SNES-SPC700", 11)) return false;
    d_ = std::move(d);
    const uint8_t *h = d_.data();
    if (h[0x23] == 26) {
      about_.title = fixed(h + 0x2E, 32), about_.game = fixed(h + 0x4E, 32);
      // Довжина — цифрами або двійковим числом: за ознакою автора на зсуві 0xB0 чи 0xB1.
      bool digits = true;
      for (int k = 0; k < 8; k++) digits &= !h[0xA9 + k] || (h[0xA9 + k] >= '0' && h[0xA9 + k] <= '9');
      if (digits && (h[0xA9] || h[0xB0] < ' ')) {
        about_.length = atoi(std::string((const char *)h + 0xA9, 3).c_str());
        about_.fade = atoi(std::string((const char *)h + 0xAC, 5).c_str()) / 1000.0;
        about_.author = fixed(h + 0xB1, 32);
      } else {
        about_.length = le16(h + 0xA9);
        about_.fade = le32(h + 0xAC) / 1000.0;
        about_.author = fixed(h + 0xB0, 32);
      }
      if (about_.length > 3600 || about_.fade > 60) about_.length = about_.fade = 0;
    }
    return true;
  }
  ChipAbout about(int) const override { return about_; }
  int rate() const override { return 32000; }
  bool start(int) override {
    const uint8_t *h = d_.data();
    memcpy(ram_, h + 0x100, 65536);
    dsp_ = Dsp();
    dsp_.ram = ram_;
    memcpy(dsp_.r, h + 0x10100, 128);
    dsp_.on = dsp_.r[0x4C];
    dsp_.r[0x7C] = 0;
    cpu_.pc = le16(h + 0x25), cpu_.a = h[0x27], cpu_.x = h[0x28], cpu_.y = h[0x29], cpu_.p = h[0x2A], cpu_.sp = h[0x2B];
    cpu_.stopped = false;
    control_ = ram_[0xF1];
    select_ = ram_[0xF2];
    for (int k = 0; k < 3; k++) timer_[k] = {0, 0, ram_[0xFD + k] & 15};
    memcpy(ports_, ram_ + 0xF4, 4);
    debt_ = 0;
    return true;
  }
  void render(double *out, int frames) override {
    for (int i = 0; i < frames; i++) {
      for (debt_ += 32; debt_ > 0;) {
        const int n = cpu_.step();
        debt_ -= n;
        time_ += n;
        for (int k = 0; k < 3; k++) {
          Timer &t = timer_[k];
          const int unit = k == 2 ? 16 : 128;
          for (t.part += n; t.part >= unit; t.part -= unit)
            if (control_ >> k & 1 && ++t.count >= (ram_[0xFA + k] ? ram_[0xFA + k] : 256)) t.count = 0, t.out = (t.out + 1) & 15;
        }
      }
      int l, r;
      dsp_.clock(l, r);
      *out++ = l / 32768.0;
      *out++ = r / 32768.0;
    }
  }

protected:
  uint8_t read(uint16_t q) override {
    if (q >= 0xF0 && q < 0x100) {
      if (q == 0xF2) return select_;
      if (q == 0xF3) return dsp_.r[select_ & 127];
      if (q >= 0xF4 && q < 0xF8) return ports_[q - 0xF4];
      if (q >= 0xFD) { const uint8_t v = (uint8_t)timer_[q - 0xFD].out; timer_[q - 0xFD].out = 0; return v; }
      if (q != 0xF8 && q != 0xF9) return 0;
    }
    if (q >= 0xFFC0 && control_ & 128 && d_.size() >= 0x10200) return d_[0x101C0 + (q - 0xFFC0)];
    return ram_[q];
  }
  void write(uint16_t q, uint8_t v) override {
    ram_[q] = v;
    if (q == 0xF1) {
      for (int k = 0; k < 3; k++)
        if (v >> k & 1 && !(control_ >> k & 1)) timer_[k].count = timer_[k].out = 0;
      if (v & 16) ports_[0] = ports_[1] = 0;
      if (v & 32) ports_[2] = ports_[3] = 0;
      control_ = v;
    }
    if (q == 0xF2) select_ = v;
    if (q == 0xF3) dsp_.write(select_, v);
  }

private:
  Bytes d_;
  ChipAbout about_;
  uint8_t ram_[65536], ports_[4] = {}, select_ = 0, control_ = 0;
  struct Timer { int part, count, out; } timer_[3] = {};
  int debt_ = 0;
  int64_t time_ = 0;
  Dsp dsp_;
  Spc700 cpu_{*this};
};
template <class T> std::unique_ptr<Chip> make(Bytes d) {
  auto c = std::make_unique<T>();
  return c->load(std::move(d)) ? std::move(c) : nullptr;
}
} // namespace
std::unique_ptr<Chip> openNsf(Bytes d) { return make<Nsf>(std::move(d)); }
std::unique_ptr<Chip> openGbs(Bytes d) { return make<Gbs>(std::move(d)); }
std::unique_ptr<Chip> openSpc(Bytes d) { return make<Spc>(std::move(d)); }
