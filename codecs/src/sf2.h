#pragma once
#include "source.h"
#include <algorithm>
#include <array>
#include <map>

/**
 * Синтезатор SoundFont 2.04 — власний, за відкритою специфікацією E-mu: обидві обвідні, обидва LFO, резонансний фільтр, усі модулятори
 * (типові й з файлу), стерео, вилучні групи, 24-бітні семпли, реверберація й хорус. Розуміє й SF3: ті самі файли із семплами у Vorbis.
 */
class SoundFont {
public:
  static constexpr int GENS = 61;
  struct Mod {
    uint16_t src, dst;
    int16_t amount;
    uint16_t by, how;
  };
  struct Zone {
    uint8_t keys[2] = {0, 127}, vels[2] = {0, 127};
    std::array<int16_t, GENS> gen{};
    uint64_t set = 0;
    std::vector<Mod> mods;
    int link = -1;
    bool has(int g) const { return set >> g & 1; }
  };
  struct Sample {
    uint32_t start, end, loop, loopEnd, rate;
    uint8_t key;
    int8_t cents;
    uint16_t type;
    /** SF3: семпл розгортаємо, коли він уперше знадобився. */
    std::vector<int16_t> own;
    bool tried = false;
  };
  struct Preset {
    std::vector<Zone> zones;
  };
  bool load(Bytes file);
  /** Інструмент за банком і програмою; немає — найближчий за правилами GM. */
  const Preset *find(int bank, int program) const;
  bool ready(Sample &s);
  float at(const Sample &s, uint32_t i) const {
    if (!s.own.empty()) return i < s.own.size() ? s.own[i] / 32768.f : 0;
    const size_t p = (size_t)s.start + i;
    if (p >= count_) return 0;
    const uint8_t *b = file_.data() + pcm_ + p * 2;
    return low_ ? (float)((int32_t)((uint32_t)b[1] << 24 | (uint32_t)b[0] << 16 | (uint32_t)file_[low_ + p] << 8) / 2147483648.) : (int16_t)le16(b) / 32768.f;
  }
  /** Семпл поспіль у памʼяті, якщо він 16-бітний: для швидкого шляху. `n` — скільки відліків досяжно. */
  const uint8_t *plain(const Sample &s, size_t &n) const {
    if (!s.own.empty()) return n = s.own.size(), (const uint8_t *)s.own.data();
    if (low_ || s.start >= count_) return nullptr;
    return n = count_ - s.start, file_.data() + pcm_ + (size_t)s.start * 2;
  }
  std::vector<std::vector<Zone>> instruments;
  std::vector<Sample> samples;

private:
  Bytes file_;
  size_t pcm_ = 0, count_ = 0, bytes_ = 0, low_ = 0;
  std::map<int, Preset> presets_;
};

/** Реверберація: вісім ліній затримки зі змішуванням без втрат. */
class Reverb {
public:
  explicit Reverb(int rate);
  void run(const float *in, double *out, int n);
  void clear();

private:
  std::vector<float> line_[8], pre_, spread_[4];
  size_t at_[8] = {}, preAt_ = 0, spreadAt_[4] = {};
  float gain_[8], low_[8] = {}, damp_;
};
class Chorus {
public:
  explicit Chorus(int rate) : rate_(rate), line_((size_t)(rate / 20)) {}
  void run(const float *in, double *out, int n);
  void clear() { std::fill(line_.begin(), line_.end(), 0.f); }

private:
  int rate_;
  std::vector<float> line_;
  size_t at_ = 0;
  double phase_ = 0;
};

class Synth {
public:
  static constexpr int BLOCK = 64;
  Synth(std::unique_ptr<SoundFont> font, int rate);
  void reset();
  void noteOn(int ch, int key, int vel);
  void noteOff(int ch, int key);
  void control(int ch, int cc, int v);
  void program(int ch, int p);
  void pressure(int ch, int v) { ch_[ch].pressure = v, ch_[ch].stamp++; }
  void keyPressure(int ch, int key, int v) { ch_[ch].keys[key] = (uint8_t)v, ch_[ch].stamp++; }
  void bend(int ch, int v) { ch_[ch].bend = v, ch_[ch].stamp++; }
  void sysex(const uint8_t *p, size_t n);
  /** `n` ≤ BLOCK кадрів стерео; `out` перезаписується. */
  void render(double *out, int n);
  /** Обірвати все, що звучить. */
  void silence();

private:
  struct Channel {
    int program, bank, pressure, bend;
    bool drums;
    std::array<uint8_t, 128> cc, keys;
    int rpn;
    /** Півтони й центи. */
    int bendRange, bendCents, fine, coarse;
    /** Зростає з кожним рухом регуляторів: доки він той самий, модулятори не перераховуємо. */
    uint64_t stamp = 1;
  };
  struct Env {
    int stage = 0;
    double level = 0, left = 0;
  };
  struct Voice {
    bool on = false, held = false, kept = false, released = false, wrapped = false;
    int ch = 0, key = 0, vel = 0, group = 0, loop = 0;
    uint64_t age = 0;
    std::array<double, SoundFont::GENS> gen{}, now{};
    uint64_t stamp = 0;
    std::vector<SoundFont::Mod> mods;
    SoundFont::Sample *s = nullptr;
    double pos = 0, step = 1;
    uint32_t end = 0, from = 0, to = 0;
    Env vol, mod;
    double vib = 0, lfo = 0, clock = 0;
    float gl = 0, gr = 0, wet = 0, wide = 0;
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    double b0 = 1, b1 = 0, a1 = 0, a2 = 0;
    bool filtered = false, fresh = true;
  };
  void start(int ch, int key, int vel, const SoundFont::Zone &p, const SoundFont::Zone &i, const SoundFont::Zone *pg, const SoundFont::Zone *ig);
  void release(Voice &v);
  void channelReset(Channel &c, bool all);
  bool advance(Voice &v, int n);
  double source(const Voice &v, uint16_t op) const;
  double level(Env &e, const double *g, int first, bool volume, int n);
  Voice &slot();
  int rate_;
  std::unique_ptr<SoundFont> font_;
  Channel ch_[16];
  std::vector<Voice> voices_;
  uint64_t age_ = 0;
  double master_ = 1;
  bool xg_ = false;
  Reverb reverb_;
  Chorus chorus_;
};
