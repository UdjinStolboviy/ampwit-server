/** HES (PC Engine), AY (Spectrum, CPC), KSS (MSX, Master System), SAP (Atari). */
#include "chip.h"
#include "ymfm_opl.h"

namespace {
struct Quiet : ymfm::ymfm_interface {};

// ── PC Engine ───────────────────────────────────────────────────────────────

class Hes : public Clocked, Bus {
public:
  bool load(const Bytes &d) {
    if (d.size() <= 0x20 || !is(d.data(), "HESM")) return false;
    memcpy(h_, d.data(), 16);
    rom_.assign(0x100000, 0xFF);
    // Блоків DATA буває кілька; пошкоджена довжина — до кінця файлу.
    for (size_t p = 0x10; p + 16 < d.size() && is(&d[p], "DATA");) {
      const size_t n = std::min<size_t>(le32(&d[p + 4]), d.size() - p - 16), to = le32(&d[p + 8]) & 0xFFFFF;
      std::copy_n(&d[p + 16], std::min(n, rom_.size() - to), rom_.begin() + (long)to);
      p += 16 + n;
    }
    mix.clocked(CLOCK);
    return true;
  }
  int count() const override { return 256; }
  ChipAbout about(int) const override { return {}; }
  bool start(int t) override {
    memset(ram_, 0, sizeof ram_);
    psg_ = HucPsg();
    mix.clear();
    vdc_ = control_ = status_ = 0;
    mask_ = 0;
    timerOn_ = timerDue_ = blank_ = false;
    reload_ = 0;
    timer_ = 1024;
    frame_ = FRAME;
    cpu_.pc = le16(h_ + 6), cpu_.a = (uint8_t)t, cpu_.x = cpu_.y = 0, cpu_.s = 0xFF, cpu_.p = 4;
    cpu_.jammed = false, cpu_.huc = cpu_.fast = true;
    memcpy(cpu_.page, h_ + 8, 8);
    cpu_.push((IDLE - 1) >> 8), cpu_.push((IDLE - 1) & 255);
    return true;
  }

protected:
  static constexpr double CLOCK = 7159090;
  static const int FRAME = 119318;
  static const uint16_t IDLE = 0x1FFF;
  struct Core : Cpu6502 {
    Hes &h;
    explicit Core(Hes &o) : Cpu6502(o), h(o) {}
    void video(int k, uint8_t v) override { h.vdcWrite(k ? k + 1 : 0, v); }
  };
  void step() override {
    if (!(cpu_.p & 4)) {
      if (blank_ && !(mask_ & 2)) blank_ = false, cpu_.interrupt(0xFFF8);
      else if (timerDue_ && !(mask_ & 4)) timerDue_ = false, cpu_.interrupt(0xFFFA);
    }
    const bool idle = cpu_.pc == IDLE || cpu_.jammed;
    int n = idle ? std::max(16, std::min({512, frame_, timerOn_ ? timer_ : 512})) : cpu_.step() * (cpu_.fast ? 1 : 4);
    for (; n > 0; n -= 32) {
      const int t = std::min(n, 32);
      if (timerOn_ && (timer_ -= t) <= 0) timer_ += (reload_ + 1) * 1024, timerDue_ = true;
      if ((frame_ -= t) <= 0) {
        frame_ += FRAME;
        status_ |= 0x20;
        if (control_ & 8) blank_ = true;
      }
      double l, r;
      half_ += t;
      psg_.clock(half_ >> 1, l, r);
      half_ &= 1;
      mix.add(l * 1.5, r * 1.5, t);
    }
  }
  void vdcWrite(int k, uint8_t v) {
    if (k == 0) vdc_ = v & 31;
    else if (k == 2 && vdc_ == 5) control_ = v;
  }
  uint8_t read(uint16_t q) override {
    const int page = cpu_.page[q >> 13], at = q & 0x1FFF;
    if (page < 0x80) return rom_[(size_t)page << 13 | (size_t)at];
    if (page >= 0xF8 && page < 0xFC) return ram_[(page & 3) << 13 | at];
    if (page != 0xFF) return 0xFF;
    if (at < 0x400) {
      if (at & 3) return 0;
      const uint8_t s = status_;
      status_ = 0, blank_ = false;
      return s;
    }
    if ((at & 0x1C00) == 0xC00) return (uint8_t)std::max(0, (timer_ - 1) >> 10);
    if (at == 0x1402) return mask_;
    if (at == 0x1403) return (uint8_t)(timerDue_ << 2 | blank_ << 1);
    return 0xFF;
  }
  void write(uint16_t q, uint8_t v) override {
    const int page = cpu_.page[q >> 13], at = q & 0x1FFF;
    if (page >= 0xF8 && page < 0xFC) return void(ram_[(page & 3) << 13 | at] = v);
    if (page != 0xFF) return;
    if (at < 0x400) vdcWrite(at & 3, v);
    else if ((at & 0x1C00) == 0x800) psg_.write(at, v);
    else if (at == 0xC00) reload_ = v & 127;
    else if (at == 0xC01) {
      if (v & 1 && !timerOn_) timer_ = (reload_ + 1) * 1024;
      timerOn_ = v & 1;
    } else if (at == 0x1402) mask_ = v & 7;
    else if (at == 0x1403) timerDue_ = false;
  }

private:
  Bytes rom_;
  uint8_t h_[16], ram_[0x8000], vdc_ = 0, control_ = 0, status_ = 0, mask_ = 0;
  bool timerOn_ = false, timerDue_ = false, blank_ = false;
  int reload_ = 0, timer_ = 0, frame_ = 0, half_ = 0;
  HucPsg psg_;
  Core cpu_{*this};
};

// ── Spectrum / Amstrad CPC ──────────────────────────────────────────────────

class AyFile : public Clocked, Bus {
public:
  bool load(Bytes d) {
    if (d.size() < 0x18 || memcmp(d.data(), "ZXAYEMUL", 8)) return false;
    d_ = std::move(d);
    return song(0) != 0;
  }
  int count() const override { return d_[0x10] + 1; }
  ChipAbout about(int t) const override {
    ChipAbout a;
    const size_t s = song(t);
    if (!s) return a;
    a.title = text(s), a.author = text(0x0C);
    if (const size_t p = pointer(s + 2); p && p + 14 <= d_.size()) a.length = be16(&d_[p + 4]) / 50.0;
    return a;
  }
  bool start(int t) override {
    const size_t s = song(t), p = s ? pointer(s + 2) : 0;
    if (!p || p + 14 > d_.size()) return false;
    const size_t points = pointer(p + 10);
    size_t block = pointer(p + 12);
    if (!points || points + 6 > d_.size() || !block || block + 6 > d_.size()) return false;
    memset(ram_, 0xC9, 0x100), memset(ram_ + 0x100, 0xFF, 0x3F00), memset(ram_ + 0x4000, 0, 0xC000);
    ram_[0x38] = 0xFB;
    const int stack = be16(&d_[points]), play = be16(&d_[points + 4]);
    int init = be16(&d_[points + 2]);
    if (!init) init = be16(&d_[block]);
    for (; block + 6 <= d_.size() && be16(&d_[block]); block += 6) {
      const size_t to = be16(&d_[block]), from = pointer(block + 4);
      size_t n = be16(&d_[block + 2]);
      if (!from) continue;
      n = std::min({n, 65536 - to, d_.size() - from});
      std::copy_n(&d_[from], n, ram_ + to);
    }
    // Наша підпрограма: викликати початок, далі щокадру чекати переривання.
    Bytes code = {0xF3, 0xCD, (uint8_t)init, (uint8_t)(init >> 8), 0xED, (uint8_t)(play ? 0x56 : 0x5E), 0xFB, 0x76};
    if (play) code.insert(code.end(), {0xCD, (uint8_t)play, (uint8_t)(play >> 8)});
    code.push_back(0x18), code.push_back((uint8_t)(4 - (int)code.size() - 1));
    std::copy(code.begin(), code.end(), ram_);
    cpu_ = Core(*this);
    cpu_.sp = (uint16_t)stack;
    cpu_.a = cpu_.b = cpu_.d = cpu_.h = cpu_.a2 = cpu_.b2 = cpu_.d2 = cpu_.h2 = d_[p + 8];
    cpu_.f = cpu_.c = cpu_.e = cpu_.l = cpu_.f2 = cpu_.c2 = cpu_.e2 = cpu_.l2 = d_[p + 9];
    cpu_.ix = cpu_.iy = be16(&d_[p + 8]);
    cpu_.i = 3;
    cpu_.pc = 0;
    ay_ = Ay();
    cpc_ = false;
    beep_ = data_ = 0;
    select_ = 0;
    part_ = 0;
    clock_ = 3546900;
    frame_ = clock_ / 50;
    mix = Mix(clock_);
    level_ = 0;
    return true;
  }

protected:
  struct Core : Z80 {
    using Z80::Z80;
    Core &operator=(const Core &o) {
      iff = halted = false, mode = o.mode, r = o.r;
      return *this;
    }
  };
  void step() override {
    int n = cpu_.halted ? std::max(4, std::min(512, frame_)) : cpu_.step();
    if ((frame_ -= n) <= 0) frame_ += clock_ / 50, n += cpu_.interrupt();
    // AY рахує вісьмома своїми тактами: на Spectrum це 16 тактів процесора, на CPC — 32.
    for (const int unit = cpc_ ? 32 : 16; n > 0;) {
      const int t = std::min(n, unit - part_);
      mix.add(level_ + beep_, level_ + beep_, t);
      n -= t;
      if ((part_ += t) < unit) continue;
      part_ = 0;
      double v[3];
      ay_.clock(v);
      level_ = (v[0] + v[1] + v[2]) / 2.3;
    }
  }
  uint8_t read(uint16_t q) override { return ram_[q]; }
  void write(uint16_t q, uint8_t v) override { ram_[q] = v; }
  uint8_t in(uint16_t q) override { return (q & 0xC002) == 0xC000 ? ay_.r[select_ & 15] : 0xFF; }
  void out(uint16_t q, uint8_t v) override {
    if ((q & 0xFF) == 0xFE) return void(beep_ = v & 16 ? 0.5 : 0);
    if (!(q & 2) && (q & 0x8000)) {
      if (q & 0x4000) select_ = v;
      else ay_.write(select_, v);
      return;
    }
    // CPC: дані — порт F4xx, керування — F6xx.
    const int port = q >> 8;
    if (port == 0xF4) data_ = v;
    else if (port == 0xF6) {
      if (!cpc_ && v & 0xC0) cpc_ = true, part_ = 0, clock_ = 4000000, mix = Mix(clock_);
      if (v >> 6 == 3) select_ = data_;
      if (v >> 6 == 2) ay_.write(select_, data_);
    }
  }

private:
  /** Вказівники — зі знаком і від свого місця. */
  size_t pointer(size_t at) const {
    if (at + 2 > d_.size()) return 0;
    const int16_t v = (int16_t)be16(&d_[at]);
    const int64_t p = (int64_t)at + v;
    return !v || p < 0 || p >= (int64_t)d_.size() ? 0 : (size_t)p;
  }
  size_t song(int t) const {
    const size_t p = pointer(0x12);
    return p && p + (size_t)t * 4 + 4 <= d_.size() ? p + (size_t)t * 4 : 0;
  }
  std::string text(size_t at) const {
    const size_t p = pointer(at);
    return p ? fixed(&d_[p], std::min<size_t>(255, d_.size() - p)) : "";
  }
  Bytes d_;
  uint8_t ram_[65536], select_ = 0, data_ = 0;
  bool cpc_ = false;
  int clock_ = 3546900, frame_ = 0, part_ = 0;
  double beep_ = 0, level_ = 0;
  Ay ay_;
  Core cpu_{*this};
};

// ── MSX / Master System ─────────────────────────────────────────────────────

class Kss : public Clocked, Bus {
public:
  bool load(const Bytes &d) {
    if (d.size() <= 0x20 || (!is(d.data(), "KSCC") && !is(d.data(), "KSSX"))) return false;
    std::copy_n(d.begin(), 0x20, h_);
    const size_t head = 0x10 + (is(h_, "KSSX") ? (size_t)h_[0x0E] : 0);
    if (head >= d.size()) return false;
    rom_.assign(d.begin() + (long)head, d.end());
    if (is(h_, "KSSX") && h_[0x0E] >= 0x0C && le16(h_ + 0x1A) >= le16(h_ + 0x18)) first_ = le16(h_ + 0x18), count_ = std::min(256, le16(h_ + 0x1A) - first_ + 1);
    sega_ = h_[0x0F] & 2;
    mix.clocked(CLOCK);
    return true;
  }
  int count() const override { return count_; }
  ChipAbout about(int) const override { return {}; }
  bool start(int t) override {
    memset(ram_, 0, sizeof ram_);
    memset(ram_, 0xC9, 0x4000);
    // BIOS MSX: запис (0093) і читання (0096) регістра AY.
    static const uint8_t PSG[] = {0xD3, 0xA0, 0xF5, 0x7B, 0xD3, 0xA1, 0xF1, 0xC9}, GET[] = {0xD3, 0xA0, 0xDB, 0xA2, 0xC9}, JUMP[] = {0xC3, 0x00, 0x02, 0xC3, 0x10, 0x02};
    std::copy(std::begin(PSG), std::end(PSG), ram_ + 0x200);
    std::copy(std::begin(GET), std::end(GET), ram_ + 0x210);
    std::copy(std::begin(JUMP), std::end(JUMP), ram_ + 0x93);
    const size_t to = le16(h_ + 4), n = std::min({(size_t)le16(h_ + 6), rom_.size(), 65536 - to});
    std::copy_n(rom_.begin(), n, ram_ + to);
    banks_ = std::min<size_t>(rom_.size(), le16(h_ + 6));
    page_[0] = page_[1] = -1;
    ay_ = Ay(), scc_ = Scc(), sn_ = Sn76489();
    fm_.reset();
    if (h_[0x0F] & 1) fm_ = std::make_unique<ymfm::ym2413>(host_), fm_->reset();
    mix.clear();
    level_[0] = level_[1] = fmLevel_ = fmDue_ = 0;
    part_ = 0;
    cpu_ = Core(*this);
    cpu_.a = (uint8_t)(first_ + t), cpu_.sp = 0xF380;
    wait_ = 0;
    call(le16(h_ + 8));
    return true;
  }

protected:
  static constexpr double CLOCK = 3579545;
  static const uint16_t IDLE = 0xFFFF;
  struct Core : Z80 {
    using Z80::Z80;
    Core &operator=(const Core &) {
      a = f = b = c = d = e = h = l = 0, ix = iy = 0, iff = halted = false;
      return *this;
    }
  };
  void call(uint16_t q) {
    cpu_.halted = false;
    cpu_.push(IDLE);
    cpu_.pc = q;
  }
  void step() override {
    int n = 16;
    if (cpu_.pc == IDLE || cpu_.halted) {
      if (wait_ <= 0) wait_ += CLOCK / (h_[0x0F] & 64 ? 50 : 60), call(le16(h_ + 10));
      else n = (int)std::max(16.0, std::min(512.0, wait_));
    } else n = cpu_.step();
    wait_ -= n;
    while (n > 0) {
      const int t = std::min(n, 16 - part_);
      mix.add(level_[0], level_[1], t);
      n -= t;
      if ((part_ += t) < 16) continue;
      part_ = 0;
      double l, r;
      if (sega_) sn_.clock(l, r), l *= 2, r *= 2;
      else {
        double v[3];
        ay_.clock(v);
        l = r = (v[0] + v[1] + v[2]) / 1.8 + scc_.clock(16) * 0.9;
      }
      if (fm_) {
        if ((fmDue_ += 16) >= 72) {
          fmDue_ -= 72;
          ymfm::ym2413::output_data o;
          fm_->generate(&o);
          fmLevel_ = (o.data[0] + o.data[1]) / 32768.0 * 0.8;
        }
        l += fmLevel_, r += fmLevel_;
      }
      level_[0] = l, level_[1] = r;
    }
  }
  /** Банки йдуть у файлі слідом за основною частиною. */
  uint8_t read(uint16_t q) override {
    if (q >= 0x8000 && q < 0xC000) {
      const bool small = h_[0x0D] & 128;
      const int k = page_[small ? q >> 13 & 1 : 0];
      if (k >= 0) {
        const size_t size = small ? 0x2000 : 0x4000, at = banks_ + (size_t)k * size + (q & (size - 1));
        return at < rom_.size() ? rom_[at] : 0;
      }
    }
    return ram_[q];
  }
  void select(int k, uint8_t v) {
    const int n = v - h_[0x0C];
    page_[k] = n >= 0 && n < (h_[0x0D] & 127) ? n : -1;
  }
  void write(uint16_t q, uint8_t v) override {
    if (h_[0x0D] & 128) {
      if (q == 0x9000) return select(0, v);
      if (q == 0xB000) return select(1, v);
    }
    if (!sega_ && (q & 0xFF00) == 0x9800) {
      const int at = q & 255;
      if (at < 0x80) scc_.write(at, v);
      else if (at < 0xA0) scc_.write(0x80 | (at & 15), v);
    }
    // $8000–$BFFF під банком — ПЗП.
    if (q < 0x8000 || q >= 0xC000 || page_[h_[0x0D] & 128 ? q >> 13 & 1 : 0] < 0) ram_[q] = v;
  }
  uint8_t in(uint16_t q) override { return (q & 255) == 0xA2 ? ay_.r[select_ & 15] : 0xFF; }
  void out(uint16_t q, uint8_t v) override {
    switch (q & 255) {
    case 0xA0: select_ = v & 15; break;
    case 0xA1: ay_.write(select_, v); break;
    case 0x06: if (sega_) sn_.stereo = v; break;
    case 0x7E: case 0x7F: if (sega_) sn_.write(v); break;
    case 0x7C: case 0xF0: if (fm_) fm_->write(0, v); break;
    case 0x7D: case 0xF1: if (fm_) fm_->write(1, v); break;
    case 0xFE: if (!(h_[0x0D] & 128)) select(0, v); break;
    }
  }

private:
  Bytes rom_;
  uint8_t h_[0x20] = {}, ram_[65536], select_ = 0;
  size_t banks_ = 0;
  int count_ = 256, first_ = 0, page_[2] = {-1, -1}, part_ = 0;
  bool sega_ = false;
  double wait_ = 0, level_[2] = {}, fmLevel_ = 0, fmDue_ = 0;
  Ay ay_;
  Scc scc_;
  Sn76489 sn_;
  Quiet host_;
  std::unique_ptr<ymfm::ym2413> fm_;
  Core cpu_{*this};
};

// ── Atari ───────────────────────────────────────────────────────────────────

class Sap : public Clocked, Bus {
public:
  bool load(const Bytes &d) {
    if (d.size() < 16 || memcmp(d.data(), "SAP\r\n", 5)) return false;
    size_t p = 5;
    while (p < d.size() && d[p] != 0xFF) {
      const size_t from = p;
      while (p < d.size() && d[p] != '\n') p++;
      std::string line((const char *)&d[from], p - from);
      p++;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const size_t gap = line.find(' ');
      const std::string key = line.substr(0, gap), v = gap == std::string::npos ? "" : line.substr(gap + 1);
      auto text = [&] { return v.size() > 1 && v[0] == '"' ? fixed((const uint8_t *)v.data() + 1, v.rfind('"') - 1) : v; };
      auto hex = [&] { return (int)strtol(v.c_str(), nullptr, 16); };
      if (key == "AUTHOR") about_.author = text();
      if (key == "NAME") about_.title = text();
      if (key == "SONGS") songs_ = std::max(1, std::min(256, atoi(v.c_str())));
      if (key == "TYPE" && !v.empty()) type_ = v[0];
      if (key == "INIT") init_ = hex();
      if (key == "PLAYER") player_ = hex();
      if (key == "MUSIC") music_ = hex();
      if (key == "FASTPLAY") lines_ = std::max(1, atoi(v.c_str()));
      if (key == "STEREO") stereo_ = true;
      if (key == "NTSC") ntsc_ = true;
      if (key == "TIME") {
        const size_t c = v.find(':');
        times_.push_back(c == std::string::npos ? atof(v.c_str()) : atoi(v.c_str()) * 60 + atof(v.c_str() + c + 1));
      }
    }
    if (!lines_) lines_ = ntsc_ ? 262 : 312;
    data_.assign(d.begin() + (long)std::min(p, d.size()), d.end());
    mix.clocked(ntsc_ ? 1789773 : 1773447);
    if (type_ == 'R') return data_.size() >= 9;
    return (type_ == 'B' || type_ == 'C' || type_ == 'D') && player_ > 0 && data_.size() > 6;
  }
  int count() const override { return songs_; }
  ChipAbout about(int t) const override {
    ChipAbout a = about_;
    if (t < (int)times_.size()) a.length = times_[t];
    if (type_ == 'R') a.length = data_.size() / 9 * (double)lines_ * 114 / (ntsc_ ? 1789773 : 1773447), a.fade = -1;
    return a;
  }
  bool over() const override { return type_ == 'R' && at_ >= data_.size(); }
  bool start(int t) override {
    memset(ram_, 0, sizeof ram_);
    left_ = Pokey(), right_ = Pokey();
    mix.clear();
    at_ = 0;
    wait_ = total_ = 0;
    busy_ = false;
    if (type_ == 'R') return true;
    for (size_t p = 0; p + 4 <= data_.size();) {
      if (le16(&data_[p]) == 0xFFFF) { p += 2; continue; }
      const size_t from = le16(&data_[p]), to = le16(&data_[p + 2]);
      p += 4;
      if (to < from) break;
      const size_t n = std::min(to - from + 1, data_.size() - p);
      std::copy_n(&data_[p], n, ram_ + from);
      p += n;
    }
    cpu_.a = cpu_.x = cpu_.y = 0, cpu_.s = 0xFF, cpu_.p = 4, cpu_.jammed = false;
    if (type_ == 'C') {
      cpu_.a = 0x70, cpu_.x = (uint8_t)music_, cpu_.y = (uint8_t)(music_ >> 8);
      call(player_ + 3);
      for (int k = 0; k < 2000000 && cpu_.pc != IDLE && !cpu_.jammed; k++) cpu_.step();
      cpu_.a = 0, cpu_.x = (uint8_t)t;
      call(player_ + 3);
    } else {
      cpu_.a = (uint8_t)t;
      if (init_ > 0) call(init_);
      else cpu_.pc = IDLE;
    }
    wait_ = lines_ * 114;
    return true;
  }

protected:
  static const uint16_t IDLE = 0xD7F0, BACK = 0xD7F8;
  void call(int q, uint16_t to = IDLE) {
    cpu_.push((uint8_t)((to - 1) >> 8)), cpu_.push((uint8_t)(to - 1));
    cpu_.pc = (uint16_t)q;
  }
  void step() override {
    if (type_ == 'R') {
      if (wait_ <= 0) {
        wait_ += lines_ * 114;
        for (int k = 0; k < 9 && at_ < data_.size(); k++) left_.write(k, data_[at_++]);
      }
      return tick(std::max(1, std::min(512, wait_)));
    }
    if (busy_ && cpu_.pc == BACK) {
      busy_ = false;
      cpu_.pc = saved_.pc, cpu_.a = saved_.a, cpu_.x = saved_.x, cpu_.y = saved_.y, cpu_.p = saved_.p, cpu_.s = saved_.s;
    }
    // У типі D початкова програма крутиться й далі, а програвач її перериває.
    if (wait_ <= 0 && !busy_ && (cpu_.pc == IDLE || type_ == 'D')) {
      wait_ += lines_ * 114;
      saved_ = {cpu_.pc, cpu_.a, cpu_.x, cpu_.y, cpu_.p, cpu_.s};
      busy_ = true;
      call(type_ == 'C' ? player_ + 6 : player_, BACK);
    }
    tick(cpu_.pc == IDLE || cpu_.jammed ? std::max(16, std::min(512, wait_)) : cpu_.step());
  }
  void tick(int n) {
    wait_ -= n;
    total_ += n;
    while (n > 0) {
      int t = n;
      const double l = left_.run(t);
      double r = stereo_ ? 0 : l;
      for (int rest = stereo_ ? t : 0, k; rest > 0; rest -= k) k = rest, r += right_.run(k) * k / t;
      mix.add(l * 1.8, r * 1.8, t);
      n -= t;
    }
  }
  uint8_t read(uint16_t q) override {
    if ((q & 0xFF00) == 0xD200) return (q & 15) == 10 ? left_.random() : 0xFF;
    if (q == 0xD40B) return (uint8_t)(total_ / 114 % (ntsc_ ? 262 : 312) / 2);
    return ram_[q];
  }
  void write(uint16_t q, uint8_t v) override {
    if ((q & 0xFF00) == 0xD200) (stereo_ && q & 16 ? right_ : left_).write(q & 15, v);
    else if (q == 0xD40A) {
      // WSYNC: чекати кінця рядка.
      const int rest = (int)(114 - total_ % 114);
      tick(rest);
    } else ram_[q] = v;
  }

private:
  Bytes data_;
  ChipAbout about_;
  std::vector<double> times_;
  char type_ = 'B';
  int songs_ = 1, init_ = 0, player_ = 0, music_ = 0, lines_ = 0, wait_ = 0;
  bool stereo_ = false, ntsc_ = false, busy_ = false;
  int64_t total_ = 0;
  size_t at_ = 0;
  struct { uint16_t pc; uint8_t a, x, y, p, s; } saved_ = {};
  uint8_t ram_[65536];
  Pokey left_, right_;
  Cpu6502 cpu_{*this};
};
template <class T> std::unique_ptr<Chip> make(Bytes d) {
  auto c = std::make_unique<T>();
  return c->load(std::move(d)) ? std::move(c) : nullptr;
}
} // namespace
std::unique_ptr<Chip> openHes(Bytes d) { return make<Hes>(std::move(d)); }
std::unique_ptr<Chip> openAy(Bytes d) { return make<AyFile>(std::move(d)); }
std::unique_ptr<Chip> openKss(Bytes d) { return make<Kss>(std::move(d)); }
std::unique_ptr<Chip> openSap(Bytes d) { return make<Sap>(std::move(d)); }
