#include "sf2.h"
#include <algorithm>
#include <cmath>

// Номери генераторів, §8.1.2 специфікації.
enum {
  START, END, LOOP_START, LOOP_END, START_BIG, MOD_LFO_PITCH, VIB_LFO_PITCH, MOD_ENV_PITCH, CUTOFF, Q, MOD_LFO_CUTOFF, MOD_ENV_CUTOFF, END_BIG, MOD_LFO_VOLUME,
  CHORUS = 15, REVERB, PAN,
  MOD_LFO_DELAY = 21, MOD_LFO_RATE, VIB_LFO_DELAY, VIB_LFO_RATE, MOD_ENV = 25, VOL_ENV = 33,
  INSTRUMENT = 41, KEYS = 43, VELS, LOOP_START_BIG, KEY, VELOCITY, ATTENUATION, LOOP_END_BIG = 50, COARSE, FINE, SAMPLE, MODES, SCALE = 56, GROUP, ROOT, PITCH,
};
// Обвідна: шість генераторів поспіль, далі залежність утримання й спаду від клавіші.
enum { DELAY, ATTACK, HOLD, DECAY, SUSTAIN, RELEASE, KEY_HOLD, KEY_DECAY };
enum { DONE = 6 };

static const std::vector<SoundFont::Mod> DEFAULTS = {
    {0x0502, ATTENUATION, 960, 0, 0}, {0x000D, VIB_LFO_PITCH, 50, 0, 0}, {0x0081, VIB_LFO_PITCH, 50, 0, 0}, {0x0587, ATTENUATION, 960, 0, 0}, {0x028A, PAN, 500, 0, 0},
    {0x058B, ATTENUATION, 960, 0, 0}, {0x00DB, REVERB, 200, 0, 0},       {0x00DD, CHORUS, 200, 0, 0},       {0x020E, PITCH, 12700, 0x0010, 0},
};
static double seconds(double cents) { return cents <= -12000 ? 0 : exp2(std::min(cents, 8000.) / 1200); }
static double hertz(double cents) { return 8.175798915643707 * exp2(cents / 1200); }

// ── Файл ────────────────────────────────────────────────────────────────────

bool SoundFont::load(Bytes file) {
  file_ = std::move(file);
  const uint8_t *d = file_.data();
  const size_t size = file_.size();
  if (size < 12 || !is(d, "RIFF") || !is(d + 8, "sfbk")) return false;
  struct Part {
    const uint8_t *p = nullptr;
    size_t n = 0;
  };
  std::map<std::string, Part> parts;
  for (size_t at = 12; at + 12 <= size;) {
    const size_t n = std::min<size_t>(le32(d + at + 4), size - at - 8);
    if (is(d + at, "LIST"))
      for (size_t i = at + 12, end = at + 8 + n; i + 8 <= end;) {
        const size_t m = std::min<size_t>(le32(d + i + 4), end - i - 8);
        parts[std::string((const char *)d + i, 4)] = {d + i + 8, m};
        i += 8 + m + (m & 1);
      }
    at += 8 + n + (n & 1);
  }
  if (auto s = parts.find("smpl"); s != parts.end()) {
    pcm_ = (size_t)(s->second.p - d);
    bytes_ = s->second.n;
    count_ = bytes_ / 2;
    if (auto l = parts.find("sm24"); l != parts.end() && l->second.n >= count_) low_ = (size_t)(l->second.p - d);
  }
  for (auto &h = parts["shdr"]; h.n >= 46 && samples.size() + 1 < h.n / 46;) {
    const uint8_t *p = h.p + samples.size() * 46;
    samples.push_back({le32(p + 20), le32(p + 24), le32(p + 28), le32(p + 32), le32(p + 36), p[40], (int8_t)p[41], le16(p + 44), {}, false});
  }
  // Зони інструментів і пресетів влаштовано однаково.
  auto zones = [&](const char *bags, const char *gens, const char *mods, size_t from, size_t to, int linkGen, size_t links) {
    std::vector<Zone> out;
    const Part &b = parts[bags], &g = parts[gens], &m = parts[mods];
    for (size_t i = from; i < to && (i + 2) * 4 <= b.n; i++) {
      Zone z;
      for (size_t k = le16(b.p + i * 4), end = le16(b.p + i * 4 + 4); k < end && (k + 1) * 4 <= g.n; k++) {
        const uint8_t *p = g.p + k * 4;
        const int op = le16(p);
        if (op == KEYS) z.keys[0] = p[2], z.keys[1] = p[3];
        else if (op == VELS) z.vels[0] = p[2], z.vels[1] = p[3];
        else if (op == linkGen) z.link = le16(p + 2) < links ? le16(p + 2) : -2;
        else if (op < PITCH) z.gen[(size_t)op] = (int16_t)le16(p + 2), z.set |= 1ull << op;
      }
      for (size_t k = le16(b.p + i * 4 + 2), end = le16(b.p + i * 4 + 6); k < end && (k + 1) * 10 <= m.n; k++) {
        const uint8_t *p = m.p + k * 10;
        // Висоту в файлі змінюють через точне підстроювання; ланцюжків модуляторів не буває й у жодному відомому синтезаторі.
        if (const uint16_t to = le16(p + 2); to < PITCH && (le16(p) & 0xFF) != 127) z.mods.push_back({le16(p), to, (int16_t)le16(p + 4), le16(p + 6), le16(p + 8)});
      }
      // Без посилання має право бути лише перша зона — спільна для решти.
      if (z.link >= 0 || (z.link == -1 && i == from)) out.push_back(std::move(z));
    }
    return out;
  };
  const Part inst = parts["inst"], head = parts["phdr"];
  for (size_t i = 0; (i + 2) * 22 <= inst.n; i++) instruments.push_back(zones("ibag", "igen", "imod", le16(inst.p + i * 22 + 20), le16(inst.p + i * 22 + 42), SAMPLE, samples.size()));
  for (size_t i = 0; (i + 2) * 38 <= head.n; i++) {
    const uint8_t *p = head.p + i * 38;
    presets_.emplace(le16(p + 22) << 7 | (le16(p + 20) & 127), Preset{zones("pbag", "pgen", "pmod", le16(p + 24), le16(p + 62), INSTRUMENT, instruments.size())});
  }
  return !presets_.empty() && count_;
}

const SoundFont::Preset *SoundFont::find(int bank, int program) const {
  for (auto [b, p] : {std::pair{bank, program}, {bank == 128 ? 128 : 0, program}, {bank == 128 ? 128 : 0, 0}})
    if (auto i = presets_.find(b << 7 | p); i != presets_.end()) return &i->second;
  // Банк без ударних: краще тиша, ніж бій барабанів на роялі.
  return bank == 128 ? nullptr : &presets_.begin()->second;
}

bool SoundFont::ready(Sample &s) {
  if (!(s.type & 0x10)) return s.end > s.start && s.start < count_ && s.rate >= 400;
  if (s.tried) return !s.own.empty();
  s.tried = true;
  if (s.end <= s.start || s.end > bytes_) return false;
  // Ogg: пакети одного потоку; перші три — заголовки.
  const uint8_t *d = file_.data() + pcm_ + s.start;
  const size_t n = s.end - s.start;
  Bytes packet, head;
  std::unique_ptr<Decoder> v;
  std::vector<double> pcm;
  int heads = 0;
  int64_t last = -1;
  for (size_t at = 0; at + 27 <= n && is(d + at, "OggS");) {
    const size_t laces = d[at + 26];
    size_t body = at + 27 + laces;
    if (body > n) break;
    if (const int64_t g = (int64_t)le64(d + at + 6); g >= 0) last = g;
    for (size_t i = 0; i < laces; i++) {
      const size_t m = d[at + 27 + i];
      if (body + m > n) return false;
      packet.insert(packet.end(), d + body, d + body + m);
      body += m;
      if (m == 255) continue;
      if (heads < 3) {
        for (int k = 0; k < 4; k++) head.push_back((uint8_t)(packet.size() >> (k * 8)));
        head.insert(head.end(), packet.begin(), packet.end());
        if (++heads == 3 && !((v = vorbisDecoder(head)) && v->channels >= 1)) return false;
      } else if (!v->decode(packet.data(), packet.size(), pcm) || pcm.size() > 64u << 20) return false;
      packet.clear();
    }
    at = body;
  }
  if (!v) return false;
  size_t frames = pcm.size() / (size_t)v->channels;
  if (last >= 0) frames = std::min<size_t>(frames, (size_t)last);
  s.own.resize(frames);
  for (size_t i = 0; i < frames; i++) s.own[i] = (int16_t)lrint(std::clamp(pcm[i * (size_t)v->channels], -1., 32767 / 32768.) * 32768);
  return !s.own.empty();
}

// ── Простір ─────────────────────────────────────────────────────────────────

Reverb::Reverb(int rate) {
  static const double MS[8] = {29.9, 33.4, 38.9, 42.8, 46.9, 50.0, 54.5, 58.3}, SPREAD[4] = {4.8, 3.6, 12.7, 9.3};
  for (int i = 0; i < 8; i++) {
    line_[i].assign((size_t)(MS[i] * rate / 1000) | 1, 0.f);
    gain_[i] = (float)pow(10, -3. * line_[i].size() / rate / 1.9);
  }
  for (int i = 0; i < 4; i++) spread_[i].assign((size_t)(SPREAD[i] * rate / 1000) | 1, 0.f);
  pre_.assign((size_t)rate / 60, 0.f);
  damp_ = (float)exp(-2 * M_PI * 5200 / rate);
}
void Reverb::clear() {
  for (auto &l : line_) std::fill(l.begin(), l.end(), 0.f);
  for (auto &l : spread_) std::fill(l.begin(), l.end(), 0.f);
  std::fill(pre_.begin(), pre_.end(), 0.f);
  std::fill(low_, low_ + 8, 0.f);
}
void Reverb::run(const float *in, double *out, int n) {
  for (int k = 0; k < n; k++) {
    float x = pre_[preAt_];
    // Крихта сталого: без неї затухання заходить у денормальні числа й гальмує процесор.
    pre_[preAt_] = in[k] + 1e-18f;
    if (++preAt_ == pre_.size()) preAt_ = 0;
    for (int i = 0; i < 4; i++) {
      float &m = spread_[i][spreadAt_[i]];
      const float y = m - 0.65f * x;
      m = x + 0.65f * y;
      x = y;
      if (++spreadAt_[i] == spread_[i].size()) spreadAt_[i] = 0;
    }
    float o[8], sum = 0;
    for (int i = 0; i < 8; i++) {
      low_[i] = line_[i][at_[i]] * gain_[i] * (1 - damp_) + low_[i] * damp_;
      sum += o[i] = low_[i];
    }
    for (int i = 0; i < 8; i++) {
      line_[i][at_[i]] = o[i] - sum * 0.25f + (i & 1 ? -x : x) * 0.35f;
      if (++at_[i] == line_[i].size()) at_[i] = 0;
    }
    out[k * 2] += o[0] + o[2] - o[4] + o[6];
    out[k * 2 + 1] += o[1] - o[3] + o[5] + o[7];
  }
}
void Chorus::run(const float *in, double *out, int n) {
  for (int k = 0; k < n; k++) {
    line_[at_] = in[k] + 1e-18f;
    for (int i = 0; i < 3; i++) {
      const double back = rate_ * (0.013 + 0.0022 * sin(2 * M_PI * (phase_ + i / 3.)));
      double from = at_ - back;
      if (from < 0) from += (double)line_.size();
      const size_t a = (size_t)from % line_.size(), b = a + 1 == line_.size() ? 0 : a + 1;
      const double y = (line_[a] + (line_[b] - line_[a]) * (from - floor(from))) * 0.6;
      out[k * 2] += i == 0 ? y : i == 1 ? y * 0.6 : 0;
      out[k * 2 + 1] += i == 2 ? y : i == 1 ? y * 0.6 : 0;
    }
    if (++at_ == line_.size()) at_ = 0;
    if ((phase_ += 0.35 / rate_) >= 1) phase_ -= 1;
  }
}

// ── Канали ──────────────────────────────────────────────────────────────────

Synth::Synth(std::unique_ptr<SoundFont> font, int rate) : rate_(rate), font_(std::move(font)), voices_(256), reverb_(rate), chorus_(rate) { reset(); }

void Synth::channelReset(Channel &c, bool all) {
  // «Скинути регулятори» (RP-015) не чіпає гучності, панорами, банку й посилів у простір.
  const auto was = c.cc;
  c.stamp++;
  c.cc.fill(0);
  c.cc[11] = 127;
  c.keys.fill(0);
  c.pressure = 0;
  c.bend = 8192;
  c.rpn = -1;
  if (!all) {
    for (int i : {0, 7, 10, 32, 91, 93}) c.cc[(size_t)i] = was[(size_t)i];
    return;
  }
  c.cc[7] = 100;
  c.cc[10] = 64;
  c.cc[91] = 40;
  c.program = c.bank = c.bendCents = c.fine = c.coarse = 0;
  c.bendRange = 2;
}
void Synth::silence() {
  for (auto &v : voices_) v.on = false;
  reverb_.clear();
  chorus_.clear();
}
void Synth::reset() {
  silence();
  for (int i = 0; i < 16; i++) {
    channelReset(ch_[i], true);
    ch_[i].drums = i == 9;
  }
  master_ = 1;
  xg_ = false;
}
void Synth::program(int ch, int p) {
  Channel &c = ch_[ch];
  const int high = c.cc[0], low = c.cc[32];
  c.program = p;
  if (xg_) c.drums = high >= 126 || (ch == 9 && high != 64 && !low);
  else if (high == 120) c.drums = true;
  // GS і більшість банків нумерують варіації старшим байтом, XG й GM2 — молодшим.
  c.bank = xg_ || high == 121 ? low : high;
}
void Synth::release(Voice &v) {
  v.held = false;
  if (v.released) return;
  v.released = true;
  v.vol.stage = v.mod.stage = 5;
}
void Synth::noteOff(int ch, int key) {
  const bool pedal = ch_[ch].cc[64] >= 64;
  for (auto &v : voices_)
    if (v.on && !v.released && v.ch == ch && v.key == key) {
      if (pedal || v.kept) v.held = true;
      else release(v);
    }
}
void Synth::control(int ch, int cc, int value) {
  Channel &c = ch_[ch];
  auto each = [&](auto f) {
    for (auto &v : voices_)
      if (v.on && v.ch == ch) f(v);
  };
  switch (cc) {
  case 120: return each([](Voice &v) { v.on = false; });
  case 121:
    channelReset(c, false);
    return each([&](Voice &v) { v.kept = false; if (v.held) release(v); });
  case 123: case 124: case 125: case 126: case 127:
    return each([&](Voice &v) { if (c.cc[64] >= 64) v.held = true; else release(v); });
  }
  c.cc[(size_t)cc] = (uint8_t)value;
  c.stamp++;
  switch (cc) {
  case 64:
    if (value < 64) each([&](Voice &v) { if (v.held && !v.kept) release(v); });
    break;
  case 66:
    // Состенуто тримає лише ті ноти, що вже натиснуто.
    each([&](Voice &v) {
      if (value >= 64) v.kept = !v.released && !v.held;
      else if (v.kept) {
        v.kept = false;
        if (v.held && c.cc[64] < 64) release(v);
      }
    });
    break;
  case 98: case 99: c.rpn = -1; break;
  case 100: case 101: c.rpn = c.cc[101] << 7 | c.cc[100]; break;
  case 6:
    if (c.rpn == 0) c.bendRange = std::min(value, 96);
    else if (c.rpn == 1) c.fine = (value << 7 | c.cc[38]) - 8192;
    else if (c.rpn == 2) c.coarse = value - 64;
    break;
  case 38:
    if (c.rpn == 0) c.bendCents = std::min(value, 99);
    else if (c.rpn == 1) c.fine = (c.cc[6] << 7 | value) - 8192;
    break;
  }
}
void Synth::sysex(const uint8_t *p, size_t n) {
  if (n < 4) return;
  const bool gm = p[0] == 0x7E && p[2] == 9, gs = n >= 9 && p[0] == 0x41 && p[2] == 0x42 && p[3] == 0x12 && p[4] == 0x40, xg = n >= 7 && p[0] == 0x43 && p[2] == 0x4C && !p[3] && !p[4] && p[5] == 0x7E;
  if (gm || xg || (gs && !p[5] && p[6] == 0x7F)) {
    reset();
    xg_ = xg;
  } else if (gs && p[5] >> 4 == 1 && p[6] == 0x15) {
    const int part = p[5] & 15;
    ch_[!part ? 9 : part < 10 ? part - 1 : part].drums = p[7] != 0;
  } else if (n >= 6 && p[0] == 0x7F && p[2] == 4 && p[3] == 1) master_ = pow((p[4] | p[5] << 7) / 16383., 2);
}

// ── Голоси ──────────────────────────────────────────────────────────────────

double Synth::source(const Voice &v, uint16_t op) const {
  const int i = op & 127;
  if (!(op & 0xFF)) return 1;
  const Channel &c = ch_[v.ch];
  double x;
  double half = 128, top = 127;
  if (op & 128) x = c.cc[(size_t)i];
  else switch (i) {
    case 2: x = v.vel; break;
    case 3: x = v.key; break;
    case 10: x = c.keys[(size_t)v.key]; break;
    case 13: x = c.pressure; break;
    case 14: x = c.bend, half = 16384, top = 16383; break;
    case 16: x = c.bendRange + c.bendCents / 100.; break;
    default: return 0;
    }
  const bool both = op & 0x200, down = op & 0x100;
  // Двополярне: середина регулятора — рівно нуль.
  double y = both ? 2 * x / half - 1 : x / top;
  if (down) y = both ? -y : 1 - y;
  const double a = std::min(1., fabs(y));
  double z = a;
  switch (op >> 10) {
  case 1: z = a >= 1 ? 1 : std::min(1., -5 / 12. * log10(1 - a)); break;
  case 2: z = a <= 0 ? 0 : std::max(0., 1 + 5 / 12. * log10(a)); break;
  case 3: z = both ? 1 : y >= 0.5; break;
  }
  return y < 0 ? -z : z;
}

Synth::Voice &Synth::slot() {
  Voice *best = nullptr;
  auto worth = [](const Voice &v) { return (v.released ? 0. : 1.) + std::min(0.99, (double)v.gl + v.gr); };
  for (auto &v : voices_) {
    if (!v.on) return v;
    if (v.age != age_ && (!best || worth(v) < worth(*best))) best = &v;
  }
  return best ? *best : voices_[0];
}

void Synth::start(int ch, int key, int vel, const SoundFont::Zone &p, const SoundFont::Zone &i, const SoundFont::Zone *pg, const SoundFont::Zone *ig) {
  SoundFont::Sample &s = font_->samples[(size_t)i.link];
  if (!font_->ready(s)) return;
  std::array<double, SoundFont::GENS> g{};
  for (int k : std::initializer_list<int>{MOD_LFO_DELAY, VIB_LFO_DELAY, MOD_ENV + DELAY, MOD_ENV + ATTACK, MOD_ENV + HOLD, MOD_ENV + DECAY, MOD_ENV + RELEASE, VOL_ENV + DELAY, VOL_ENV + ATTACK, VOL_ENV + HOLD, VOL_ENV + DECAY, VOL_ENV + RELEASE}) g[(size_t)k] = -12000;
  g[CUTOFF] = 13500;
  g[SCALE] = 100;
  g[KEY] = g[VELOCITY] = g[ROOT] = -1;
  for (auto z : {ig, &i})
    for (int k = 0; z && k < PITCH; k++)
      if (z->has(k)) g[(size_t)k] = z->gen[(size_t)k];
  // Пресет додає своє; адреси семплів, клавіша, група й режим — лише справа інструмента.
  for (int k = 0; k < PITCH; k++) {
    if (k <= START_BIG || k == END_BIG || (k >= LOOP_START_BIG && k <= VELOCITY) || k == LOOP_END_BIG || k == MODES || k == GROUP || k == ROOT) continue;
    if (p.has(k)) g[(size_t)k] += p.gen[(size_t)k];
    else if (pg && pg->has(k)) g[(size_t)k] += pg->gen[(size_t)k];
  }
  auto same = [](const SoundFont::Mod &a, const SoundFont::Mod &b) { return a.src == b.src && a.dst == b.dst && a.by == b.by && a.how == b.how; };
  auto put = [&](std::vector<SoundFont::Mod> &to, const std::vector<SoundFont::Mod> &from) {
    for (auto &m : from)
      if (auto o = std::find_if(to.begin(), to.end(), [&](auto &x) { return same(x, m); }); o != to.end()) o->amount = m.amount;
      else to.push_back(m);
  };
  std::vector<SoundFont::Mod> mods = DEFAULTS, extra;
  if (ig) put(mods, ig->mods);
  put(mods, i.mods);
  if (pg) put(extra, pg->mods);
  put(extra, p.mods);
  mods.insert(mods.end(), extra.begin(), extra.end());
  mods.erase(std::remove_if(mods.begin(), mods.end(), [](auto &m) { return !m.amount; }), mods.end());

  if (const int group = (int)g[GROUP])
    for (auto &v : voices_)
      if (v.on && v.ch == ch && v.group == group && v.age != age_) {
        v.gen[VOL_ENV + RELEASE] = -5000;
        v.released = false;
        release(v);
      }
  Voice &v = slot();
  v = Voice{};
  v.on = true;
  v.ch = ch;
  v.key = key;
  v.vel = g[VELOCITY] >= 0 ? std::min(127, (int)g[VELOCITY]) : vel;
  v.age = age_;
  v.group = (int)g[GROUP];
  v.mods = std::move(mods);
  v.s = &s;
  // Готові банки розраховано на синтезатор E-mu, а він чує лише 0,4 записаного послаблення; так роблять усі.
  g[ATTENUATION] *= 0.4;
  const double played = g[KEY] >= 0 ? g[KEY] : key;
  const double root = g[ROOT] >= 0 && g[ROOT] < 128 ? g[ROOT] : s.key < 128 ? s.key : 60;
  g[PITCH] = (played - root) * g[SCALE] + g[COARSE] * 100 + g[FINE] + s.cents;
  for (int e : {MOD_ENV, VOL_ENV})
    for (int k : {0, 1}) {
      double &t = g[(size_t)(e + HOLD + k)];
      if (t > -12000) t += (60 - played) * g[(size_t)(e + KEY_HOLD + k)];
    }
  v.gen = g;
  const bool own = !s.own.empty();
  const int64_t base = own ? 0 : s.start, size = own ? (int64_t)s.own.size() : (int64_t)s.end - s.start;
  auto place = [&](double at) { return (uint32_t)std::clamp<int64_t>((int64_t)at, 0, size); };
  v.pos = place(g[START] + g[START_BIG] * 32768);
  v.end = place(size + g[END] + g[END_BIG] * 32768);
  v.from = place((double)s.loop - base + g[LOOP_START] + g[LOOP_START_BIG] * 32768);
  v.to = place((double)s.loopEnd - base + g[LOOP_END] + g[LOOP_END_BIG] * 32768);
  v.loop = (int)g[MODES] & 3;
  if (v.loop == 2 || v.to < v.from + 2) v.loop = 0;
}
void Synth::noteOn(int ch, int key, int vel) {
  if (!vel) return noteOff(ch, key);
  const Channel &c = ch_[ch];
  for (auto &v : voices_)
    if (v.on && v.ch == ch && v.key == key) release(v);
  const SoundFont::Preset *preset = font_->find(c.drums ? 128 : c.bank, c.program);
  if (!preset) return;
  age_++;
  auto fits = [&](const SoundFont::Zone &z) { return z.link >= 0 && key >= z.keys[0] && key <= z.keys[1] && vel >= z.vels[0] && vel <= z.vels[1]; };
  auto shared = [](const std::vector<SoundFont::Zone> &l) { return !l.empty() && l[0].link < 0 ? &l[0] : nullptr; };
  for (auto &p : preset->zones) {
    if (!fits(p)) continue;
    auto &zones = font_->instruments[(size_t)p.link];
    for (auto &i : zones)
      if (fits(i)) start(ch, key, vel, p, i, shared(preset->zones), shared(zones));
  }
}

double Synth::level(Env &e, const double *g, int first, bool volume, int n) {
  double dt = (double)n / rate_;
  g += first;
  for (;;) switch (e.stage) {
    case 0: case 2: {
      const double t = seconds(g[e.stage ? HOLD : DELAY]);
      if (e.left + dt < t) return e.left += dt, e.level;
      dt -= t - e.left;
      e.left = 0;
      e.stage++;
      break;
    }
    case 1: {
      const double t = seconds(g[ATTACK]);
      e.left += dt;
      if (e.left < t) return e.level = volume ? e.left / t : std::max(0., 1 + 5 / 12. * log10(e.left / t));
      dt = e.left - t;
      e.left = 0;
      e.level = 1;
      e.stage = 2;
      break;
    }
    case 3: {
      const double t = std::max(0.001, seconds(g[DECAY])), to = volume ? pow(10, -std::clamp(g[SUSTAIN], 0., 1440.) / 200) : 1 - std::clamp(g[SUSTAIN], 0., 1000.) / 1000;
      e.level = volume ? e.level * pow(10, -5 * dt / t) : e.level - dt / t;
      if (e.level > to) return e.level;
      e.level = to;
      e.stage = 4;
      break;
    }
    case 4: return e.level;
    case 5: {
      // Коротше за 10 мс — клацання.
      const double t = std::max(volume ? 0.01 : 0.001, seconds(g[RELEASE]));
      e.level = volume ? e.level * pow(10, -5 * dt / t) : e.level - dt / t;
      if (e.level > (volume ? 1e-5 : 0)) return e.level;
      e.stage = DONE;
      break;
    }
    default: return e.level = 0;
    }
}

/** Регулятори, обвідні й LFO — раз на блок; гучність між блоками ведемо плавно. */
bool Synth::advance(Voice &v, int n) {
  const Channel &c = ch_[v.ch];
  auto &g = v.now;
  if (v.stamp != c.stamp) {
    v.stamp = c.stamp;
    g = v.gen;
    for (auto &m : v.mods) {
      const double x = source(v, m.src) * source(v, m.by) * m.amount;
      g[m.dst] += m.how == 2 ? fabs(x) : x;
    }
    v.wet = (float)(std::clamp(g[REVERB], 0., 1000.) / 1000);
    v.wide = (float)(std::clamp(g[CHORUS], 0., 1000.) / 1000);
  }
  v.clock += (double)n / rate_;
  auto wave = [&](double &phase, int delay) {
    if (v.clock < seconds(g[(size_t)delay])) return 0.;
    phase += hertz(std::clamp(g[(size_t)delay + 1], -16000., 4500.)) * n / rate_;
    phase -= floor(phase);
    return phase < 0.25 ? phase * 4 : phase < 0.75 ? 2 - phase * 4 : phase * 4 - 4;
  };
  const double lfo = wave(v.lfo, MOD_LFO_DELAY), vib = wave(v.vib, VIB_LFO_DELAY);
  const double vol = level(v.vol, g.data(), VOL_ENV, true, n), mod = level(v.mod, g.data(), MOD_ENV, false, n);
  if (v.vol.stage == DONE) return false;
  // Підстроювання каналу ударних не стосується: там клавіша — інший інструмент.
  const double tune = c.fine / 81.92 + (c.drums ? 0 : c.coarse * 100);
  const double cents = g[PITCH] + tune + vib * g[VIB_LFO_PITCH] + lfo * g[MOD_LFO_PITCH] + mod * g[MOD_ENV_PITCH] + (g[FINE] - v.gen[FINE]) + (g[COARSE] - v.gen[COARSE]) * 100;
  v.step = std::min(64., (double)v.s->rate / rate_ * exp2(std::clamp(cents, -15000., 15000.) / 1200));
  const double loud = std::clamp(g[ATTENUATION], 0., 1440.) - lfo * g[MOD_LFO_VOLUME];
  const double a = vol * pow(10, -loud / 200), pan = (std::clamp(g[PAN], -500., 500.) + 500) / 1000 * M_PI_2;
  v.gl = (float)(a * cos(pan));
  v.gr = (float)(a * sin(pan));

  const double fc = g[CUTOFF] + lfo * g[MOD_LFO_CUTOFF] + mod * g[MOD_ENV_CUTOFF], q = std::clamp(g[Q], 0., 960.) / 10;
  if (fc < 13500 || q > 0) v.filtered = true;
  if (v.filtered) {
    const double w = 2 * M_PI * std::min(hertz(std::clamp(fc, 1500., 13500.)), rate_ * 0.45) / rate_, alpha = sin(w) / (2 * pow(10, (q - 3.01) / 20)), cw = cos(w), a0 = 1 + alpha;
    // Резонанс піднімає й усе довкола: половину повертаємо гучністю, як радить специфікація.
    v.b0 = (1 - cw) / 2 / a0 * pow(10, -q / 40);
    v.b1 = 2 * v.b0;
    v.a1 = -2 * cw / a0;
    v.a2 = (1 - alpha) / a0;
  }
  // Тихіше за −110 дБ і далі лише тихшає — голос вільний.
  return !(v.vol.stage >= 3 && a < 3e-6);
}

namespace {
/** Вісім точок sinc із вікном Блекмана, 256 проміжних положень. */
struct Sinc {
  float t[257][8];
  Sinc() {
    for (int p = 0; p <= 256; p++) {
      double sum = 0, w[8];
      for (int i = 0; i < 8; i++) {
        const double x = i - 3 - p / 256., y = (x + 4) / 8;
        w[i] = (fabs(x) < 1e-9 ? 1 : sin(M_PI * x) / (M_PI * x)) * (0.42 - 0.5 * cos(2 * M_PI * y) + 0.08 * cos(4 * M_PI * y));
        sum += w[i];
      }
      for (int i = 0; i < 8; i++) t[p][i] = (float)(w[i] / sum);
    }
  }
};
} // namespace

void Synth::render(double *out, int n) {
  static const Sinc sinc;
  float wet[BLOCK] = {}, wide[BLOCK] = {};
  std::fill(out, out + n * 2, 0.);
  for (auto &v : voices_) {
    if (!v.on) continue;
    const float l0 = v.gl, r0 = v.gr;
    if (!advance(v, n)) {
      v.on = false;
      continue;
    }
    const float toWet = v.wet, toWide = v.wide;
    size_t reach = 0;
    const uint8_t *raw = font_->plain(*v.s, reach);
    // Перший блок — без наростання від нуля: атаки ударних і так починаються з нуля.
    const float lf = v.fresh ? v.gl : l0, rf = v.fresh ? v.gr : r0, dl = (v.gl - lf) / n, dr = (v.gr - rf) / n;
    v.fresh = false;
    const bool looped = v.loop == 1 || (v.loop == 3 && !v.released);
    const int64_t span = (int64_t)v.to - v.from;
    for (int k = 0; k < n; k++) {
      if (looped) {
        if (v.pos >= v.to) v.pos = v.from + fmod(v.pos - v.from, (double)span), v.wrapped = true;
      } else if (v.pos >= v.end) {
        v.on = false;
        break;
      }
      const int64_t at = (int64_t)v.pos;
      const double part = (v.pos - (double)at) * 256;
      const int phase = (int)part;
      const float mix = (float)(part - phase), *a = sinc.t[phase], *b = sinc.t[phase + 1];
      float x = 0;
      // Майже завжди всі вісім точок лежать поспіль; край і стик петлі — повільніше.
      if (raw && at >= 3 && (size_t)at + 5 <= reach && !(looped && (at + 5 > v.to || (v.wrapped && at - 3 < v.from)))) {
        int16_t p[8];
        memcpy(p, raw + (at - 3) * 2, 16);
        for (int i = 0; i < 8; i++) x += p[i] * (a[i] + (b[i] - a[i]) * mix);
        x /= 32768;
      } else for (int i = 0; i < 8; i++) {
        int64_t j = at + i - 3;
        if (looped && j >= v.to) j = v.from + (j - v.from) % span;
        else if (looped && v.wrapped && j < v.from) j += ((v.from - j - 1) / span + 1) * span;
        if (j < 0) continue;
        x += font_->at(*v.s, (uint32_t)j) * (a[i] + (b[i] - a[i]) * mix);
      }
      v.pos += v.step;
      double y = x;
      if (v.filtered) {
        y = v.b0 * (x + v.x2) + v.b1 * v.x1 - v.a1 * v.y1 - v.a2 * v.y2 + 1e-24;
        v.x2 = v.x1, v.x1 = x, v.y2 = v.y1, v.y1 = y;
      }
      const float l = (float)y * (lf + dl * (float)k), r = (float)y * (rf + dr * (float)k), both = l + r;
      out[k * 2] += l;
      out[k * 2 + 1] += r;
      wet[k] += both * toWet;
      wide[k] += both * toWide;
    }
  }
  reverb_.run(wet, out, n);
  chorus_.run(wide, out, n);
  if (master_ != 1)
    for (int k = 0; k < n * 2; k++) out[k] *= master_;
}
