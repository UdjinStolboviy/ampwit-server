/** Спільне для чиптюнів: зведення тактів мікросхеми у звук 48 кГц. */
#pragma once
#include "../source.h"
#include "cpu.h"
#include <algorithm>
#include <cmath>
#include <functional>

struct ChipAbout {
  std::string title, author, game;
  /** Секунди; 0 — у файлі не сказано; згасання < 0 — запис має власний кінець. */
  double length = 0, fade = 0;
};
class Chip {
public:
  virtual ~Chip() = default;
  virtual int count() const { return 1; }
  virtual ChipAbout about(int track) const = 0;
  virtual bool start(int track) = 0;
  /** Частота звуку, який віддає `render`. */
  virtual int rate() const { return 48000; }
  virtual void render(double *stereo, int frames) = 0;
  /** Програма сама закінчила грати. */
  virtual bool over() const { return false; }
};
/** Усереднює рівні за 1/192000 с, далі фільтр і кожен четвертий відлік. */
class Mix {
public:
  explicit Mix(double clock = 192000) { clocked(clock); }
  void clocked(double clock) { period_ = left_ = clock / 192000; }
  void add(double l, double r, double cycles) {
    while (cycles > 0) {
      const double take = cycles < left_ ? cycles : left_;
      l_ += l * take, r_ += r * take;
      cycles -= take;
      if ((left_ -= take) > 1e-9) return;
      push(l_ / period_, r_ / period_);
      l_ = r_ = 0;
      left_ = period_;
    }
  }
  void push(double l, double r);
  size_t ready() const { return (out_.size() - at_) / 2; }
  void take(double *to, int frames) {
    memcpy(to, &out_[at_], (size_t)frames * 16);
    at_ += (size_t)frames * 2;
    if (at_ > 8192) out_.erase(out_.begin(), out_.begin() + (long)at_), at_ = 0;
  }
  void clear() { *this = Mix(period_ * 192000); }

private:
  static constexpr int TAPS = 96;
  double period_, left_, l_ = 0, r_ = 0, ring_[2][TAPS * 2] = {}, dc_[2] = {}, was_[2] = {};
  int pos_ = 0, phase_ = 0;
  std::vector<double> out_;
  size_t at_ = 0;
};
/** Мікросхема зі своєю частотою: тримає рівень і віддає середнє за крок 1/192000 с. */
struct Lane {
  double rate = 0, left = 0, l = 0, r = 0;
  std::function<void(double &, double &)> next;
  void add(double &toL, double &toR) {
    for (double need = 1; need > 0;) {
      if (left <= 0) next(l, r), left += 192000 / rate;
      const double take = need < left ? need : left;
      toL += l * take, toR += r * take;
      need -= take, left -= take;
      if (need < 1e-12) break;
    }
  }
};
/** Програма на процесорі: `step` виконує команду й додає звук. */
class Clocked : public Chip {
public:
  void render(double *out, int frames) override {
    while (frames > 0) {
      while (!mix.ready()) step();
      const int n = (int)std::min<size_t>(mix.ready(), frames);
      mix.take(out, n);
      out += n * 2, frames -= n;
    }
  }

protected:
  virtual void step() = 0;
  Mix mix;
};

/** AY-3-8910 / YM2149. */
struct Ay {
  uint8_t r[16] = {};
  int tone[3] = {}, out[3] = {}, noise = 0, noiseHalf = 0, env = 0, step = 0, hold = 0;
  uint32_t lfsr = 1;
  void write(int k, uint8_t v) {
    r[k &= 15] = v;
    if (k == 13) env = step = hold = 0;
  }
  /** Вісім тактів мікросхеми; рівні трьох каналів. */
  void clock(double *v);
};
/** SN76489 і варіант Sega. */
struct Sn76489 {
  int reg[8] = {0, 15, 0, 15, 0, 15, 0, 15}, now = 0, count[4] = {}, out[4] = {1, 1, 1, 1};
  uint32_t lfsr = 0x8000;
  uint8_t stereo = 0xFF;
  /** Відводи й довжина регістра шуму; `keepZero` — нульовий період читається як 1. */
  uint32_t taps = 9, width = 16;
  bool keepZero = true;
  void write(uint8_t v);
  /** Шістнадцять тактів. */
  void clock(double &l, double &r);
};
/** Konami SCC. */
struct Scc {
  uint8_t wave[5][32] = {}, volume[5] = {}, on = 0;
  int period[5] = {}, count[5] = {}, pos[5] = {};
  void write(int at, uint8_t v);
  double clock(int cycles);
};
/** Звук Game Boy; адреси $10–$3F. */
struct GbApu {
  uint8_t r[0x30] = {};
  struct Voice {
    bool on = false;
    int length = 0, volume = 0, tick = 0, period = 0, count = 0, pos = 0;
  } v[4];
  int seq = 0, shadow = 0, sweepTick = 0, frame = 0;
  bool sweepOn = false, power = true;
  uint16_t lfsr = 0x7FFF;
  uint8_t read(int at) const;
  void write(int at, uint8_t v);
  /** Рівні, що стоять незмінно наступні `n` відрізків по чотири такти (4,19 МГц); `n` — не більше заданого. */
  void run(int &n, double &l, double &r);

private:
  int freq(int k) const { return r[k * 5 + 3] | (r[k * 5 + 4] & 7) << 8; }
  bool dac(int k) const { return k == 2 ? r[10] & 0x80 : r[k * 5 + 2] & 0xF8; }
  int sweep(bool store);
  void trigger(int k);
  void tick();
};
/** NES: два прямокутники, трикутник, шум, DMC. */
struct NesApu {
  std::function<uint8_t(uint16_t)> fetch;
  bool pal = false;
  struct Pulse {
    uint8_t r[4] = {};
    int count = 0, pos = 0, length = 0, env = 0, envTick = 0, sweep = 0;
    bool start = false, reload = false, on = false;
    int period() const { return r[2] | (r[3] & 7) << 8; }
    int target(bool one) const { const int p = period(), d = p >> (r[1] & 7); return r[1] & 8 ? p - d - one : p + d; }
    int level(bool one) const;
  } pulse[2];
  uint8_t tri[4] = {}, noi[4] = {}, dmc[4] = {};
  int triCount = 0, triPos = 0, triLength = 0, linear = 0;
  bool triReload = false, triOn = false, noiOn = false, noiStart = false;
  int noiCount = 0, noiLength = 0, noiEnv = 0, noiTick = 0;
  uint16_t lfsr = 1;
  int dmcCount = 0, dmcOut = 0, dmcLeft = 0, dmcBits = 0;
  uint16_t dmcAt = 0;
  uint8_t dmcShift = 0;
  bool five = false;
  int cycle = 0;
  void write(uint16_t at, uint8_t v);
  uint8_t status() const { return (uint8_t)((pulse[0].length > 0) | (pulse[1].length > 0) << 1 | (triLength > 0) << 2 | (noiLength > 0) << 3 | (dmcLeft > 0) << 4); }
  /** Рівень, що стоїть незмінно наступні `n` тактів; `n` — не більше заданого. */
  double run(int &n);
  void quarter();
  void half();
};
/** Hudson HuC6280: шість каналів хвильової таблиці. */
struct HucPsg {
  struct Voice {
    uint8_t wave[32] = {}, control = 0, pan = 0xFF, noise = 0;
    int period = 0, count = 0, pos = 0, noiseCount = 0;
    uint32_t lfsr = 1;
    double dda = 0;
  } v[6];
  int select = 0;
  uint8_t main = 0xFF, lfo = 0, lfoRate = 0;
  void write(int at, uint8_t d);
  void clock(int cycles, double &l, double &r);
};
/** Atari POKEY. */
struct Pokey {
  uint8_t f[4] = {}, c[4] = {}, ctl = 0;
  int count[4] = {}, out[4] = {}, slow = 0, high[2] = {};
  uint32_t p4 = 0, p5 = 0, p9 = 0, p17 = 0;
  std::vector<uint8_t> t4, t5, t9, t17;
  Pokey();
  void write(int at, uint8_t v);
  uint8_t random() const { return (uint8_t)(p17 * 73 >> 3); }
  /** Як у `NesApu`. */
  double run(int &n);
};

std::unique_ptr<Chip> openNsf(Bytes d);
std::unique_ptr<Chip> openGbs(Bytes d);
std::unique_ptr<Chip> openSpc(Bytes d);
std::unique_ptr<Chip> openVgm(Bytes d);
std::unique_ptr<Chip> openHes(Bytes d);
std::unique_ptr<Chip> openAy(Bytes d);
std::unique_ptr<Chip> openKss(Bytes d);
std::unique_ptr<Chip> openSap(Bytes d);
/** Текст фіксованої довжини з файлу. */
inline std::string fixed(const uint8_t *p, size_t n) {
  std::string s((const char *)p, strnlen((const char *)p, n));
  while (!s.empty() && (uint8_t)s.back() <= ' ') s.pop_back();
  return s == "<?>" || s == "?" ? "" : s;
}
