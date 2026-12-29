/** Звукові мікросхеми за їхніми відкритими описами. */
#include "chip.h"

void Mix::push(double l, double r) {
  static const std::vector<double> h = [] {
    // Нижче 20 кГц — рівно, від 28 кГц — нижче −90 дБ (віддзеркалення лишається над 20 кГц).
    auto bessel = [](double x) {
      double s = 1, t = 1;
      for (int k = 1; k < 50; k++) t *= x * x / (4.0 * k * k), s += t;
      return s;
    };
    std::vector<double> v(TAPS);
    double sum = 0;
    for (int i = 0; i < TAPS; i++) {
      const double t = i - (TAPS - 1) / 2.0, w = 2 * t / TAPS, x = 2 * M_PI * t * 24000 / 192000;
      sum += v[i] = sin(x) / x * bessel(9 * sqrt(1 - w * w));
    }
    for (double &x : v) x /= sum;
    return v;
  }();
  const double in[2] = {l, r};
  for (int c = 0; c < 2; c++) ring_[c][pos_] = ring_[c][pos_ + TAPS] = in[c];
  pos_ = (pos_ + 1) % TAPS;
  if (++phase_ < 4) return;
  phase_ = 0;
  for (int c = 0; c < 2; c++) {
    // Чотири суми поруч — щоб компілятор узяв векторні команди.
    const double *x = ring_[c] + pos_, *w = h.data();
    double a[4] = {};
    for (int i = 0; i < TAPS; i += 4)
      for (int k = 0; k < 4; k++) a[k] += x[i + k] * w[i + k];
    const double s = a[0] + a[1] + a[2] + a[3];
    // Сталу складову мікросхем прибираємо, як конденсатор на виході приставки.
    dc_[c] = s - was_[c] + 0.9974 * dc_[c];
    was_[c] = s;
    out_.push_back(dc_[c]);
  }
}

static double db(double v) { return pow(10, v / 20); }

void Ay::clock(double *v) {
  static const std::vector<double> LEVEL = [] {
    std::vector<double> t = {0};
    for (int i = 1; i < 16; i++) t.push_back(db((i - 15) * 3.0));
    return t;
  }();
  for (int k = 0; k < 3; k++)
    if (++tone[k] >= std::max(1, r[k * 2] | (r[k * 2 + 1] & 15) << 8)) tone[k] = 0, out[k] ^= 1;
  if ((noiseHalf ^= 1) == 0) {
    if (++noise >= std::max(1, r[6] & 31)) noise = 0, lfsr = lfsr >> 1 | ((lfsr ^ lfsr >> 3) & 1) << 16;
    if (!hold && ++env >= std::max(1, r[11] | r[12] << 8)) {
      env = 0;
      if (++step >= 16) {
        const int shape = r[13] & 15;
        if (shape < 8 || shape & 1) hold = 1;
        else step = shape & 2 ? 16 + (step & 15) : 0;
        if (step >= 32) step = 0;
      }
    }
  }
  const int shape = r[13] & 15;
  int e;
  const bool up = shape & 4;
  if (hold) e = shape < 8 ? 0 : ((shape >> 2 ^ shape >> 1) & 1) ? 15 : 0;
  else e = (up != (step >= 16)) ? (step & 15) : 15 - (step & 15);
  for (int k = 0; k < 3; k++) {
    const bool on = (out[k] | (r[7] >> k & 1)) & ((lfsr & 1) | (r[7] >> (k + 3) & 1));
    v[k] = on ? LEVEL[r[8 + k] & 16 ? e : r[8 + k] & 15] : 0;
  }
}

void Sn76489::write(uint8_t v) {
  if (v & 0x80) now = v >> 4 & 7;
  if (now & 1 || now == 6) reg[now] = v & 15;
  else if (v & 0x80) reg[now] = (reg[now] & 0x3F0) | (v & 15);
  else reg[now] = (reg[now] & 15) | (v & 0x3F) << 4;
  if (now == 6) lfsr = 1u << (width - 1);
}
void Sn76489::clock(double &l, double &r) {
  l = r = 0;
  for (int k = 0; k < 4; k++) {
    if (--count[k] <= 0) {
      if (k < 3) {
        count[k] = reg[k * 2] ? reg[k * 2] : keepZero ? 1 : 1024;
        out[k] = count[k] <= 1 ? 1 : !out[k];
      } else {
        const int n = reg[6] & 3;
        count[k] = n == 3 ? std::max(1, reg[4]) : 16 << n;
        if ((out[k] ^= 1)) {
          const uint32_t in = reg[6] & 4 ? (uint32_t)__builtin_parity(lfsr & taps) : lfsr & 1;
          lfsr = lfsr >> 1 | in << (width - 1);
        }
      }
    }
    const int a = reg[k * 2 + 1];
    const double v = a == 15 || !(k == 3 ? lfsr & 1 : out[k] > 0) ? 0 : db(-2.0 * a) * 0.25;
    if (stereo >> (k + 4) & 1) l += v;
    if (stereo >> k & 1) r += v;
  }
}

void Scc::write(int at, uint8_t v) {
  if (at < 0x80) {
    wave[at >> 5][at & 31] = v;
    if (at >= 0x60) wave[4][at & 31] = v; // четвертий і пʼятий канали — одна таблиця
  } else if (at < 0x8A) {
    int &p = period[(at - 0x80) >> 1];
    p = at & 1 ? (p & 255) | (v & 15) << 8 : (p & 0xF00) | v;
  } else if (at < 0x8F) volume[at - 0x8A] = v & 15;
  else if (at == 0x8F) on = v;
}
double Scc::clock(int cycles) {
  double s = 0;
  for (int k = 0; k < 5; k++) {
    if (period[k] > 8)
      for (count[k] += cycles; count[k] > period[k]; count[k] -= period[k] + 1) pos[k] = (pos[k] + 1) & 31;
    if (on >> k & 1) s += (int8_t)wave[k][pos[k]] * volume[k];
  }
  return s / (128.0 * 15 * 5);
}

// ── Game Boy ────────────────────────────────────────────────────────────────

uint8_t GbApu::read(int at) const {
  if (at == 0x16) return (uint8_t)((power ? 0x80 : 0) | 0x70 | v[0].on | v[1].on << 1 | v[2].on << 2 | v[3].on << 3);
  return r[at];
}
int GbApu::sweep(bool store) {
  const int d = shadow >> (r[0] & 7), f = r[0] & 8 ? shadow - d : shadow + d;
  if (f > 2047) v[0].on = false;
  else if (store) shadow = f, r[3] = (uint8_t)f, r[4] = (uint8_t)((r[4] & ~7) | f >> 8);
  return f;
}
void GbApu::trigger(int k) {
  Voice &x = v[k];
  x.on = dac(k);
  if (!x.length) x.length = k == 2 ? 256 : 64;
  if (k != 2) x.volume = r[k * 5 + 2] >> 4, x.tick = r[k * 5 + 2] & 7;
  x.count = 0;
  if (k == 2) x.pos = 0;
  if (k == 3) lfsr = 0x7FFF;
  if (k == 0) {
    shadow = freq(0);
    const int t = r[0] >> 4 & 7;
    sweepTick = t ? t : 8;
    sweepOn = t || r[0] & 7;
    if (r[0] & 7) sweep(false);
  }
}
void GbApu::write(int at, uint8_t d) {
  if (at >= 0x20) return void(r[at] = d);
  if (at == 0x16) {
    power = d & 0x80;
    if (!power) {
      std::fill(r, r + 0x16, 0);
      for (auto &x : v) x.on = false;
    }
    return;
  }
  if (!power) return;
  r[at] = d;
  if (at >= 0x14) return;
  const int k = at / 5;
  if (at % 5 == 1) v[k].length = k == 2 ? 256 - d : 64 - (d & 63);
  if ((at % 5 == 2 || at == 10) && !dac(k)) v[k].on = false;
  if (at % 5 == 4 && d & 0x80) trigger(k);
}
void GbApu::tick() {
  if (!(seq & 1))
    for (int k = 0; k < 4; k++)
      if (r[k * 5 + 4] & 0x40 && v[k].length && !--v[k].length) v[k].on = false;
  if ((seq & 3) == 2 && sweepOn && --sweepTick <= 0) {
    const int t = r[0] >> 4 & 7;
    sweepTick = t ? t : 8;
    if (t) {
      if (sweep(false) <= 2047 && r[0] & 7) sweep(true), sweep(false);
    }
  }
  if (seq == 7)
    for (int k : {0, 1, 3}) {
      const int t = r[k * 5 + 2] & 7;
      if (!t || --v[k].tick > 0) continue;
      v[k].tick = t;
      if (r[k * 5 + 2] & 8) v[k].volume += v[k].volume < 15;
      else v[k].volume -= v[k].volume > 0;
    }
  seq = (seq + 1) & 7;
}
void GbApu::run(int &n, double &l, double &r2) {
  static const uint8_t DUTY[4] = {0x01, 0x81, 0x87, 0x7E};
  // До найближчої події: рахівник кадру, межа періоду одного з голосів.
  int t = std::min(n, (8192 - frame) >> 2);
  for (int k = 0; k < 4; k++)
    if (v[k].on && dac(k)) t = std::min(t, k == 2 ? (v[k].count + 1) >> 1 : k == 3 ? (v[k].count + 3) >> 2 : v[k].count);
  n = t = std::max(1, t);
  double s[4] = {};
  for (int k = 0; k < 4; k++) {
    Voice &x = v[k];
    if (!dac(k)) continue;
    int q = 0;
    if (x.on) {
      if (k < 2) q = DUTY[r[k * 5 + 1] >> 6] >> x.pos & 1 ? x.volume : 0;
      else if (k == 2) {
        const int g = r[12] >> 5 & 3;
        q = (x.pos & 1 ? r[0x20 + (x.pos >> 1)] & 15 : r[0x20 + (x.pos >> 1)] >> 4) >> (g ? g - 1 : 4);
      } else q = lfsr & 1 ? 0 : x.volume;
    }
    s[k] = q / 7.5 - 1;
    if (!x.on) continue;
    if (k < 2) {
      if ((x.count -= t) <= 0) x.count = 2048 - freq(k), x.pos = (x.pos + 1) & 7;
    } else if (k == 2) {
      for (x.count -= 2 * t; x.count <= 0; x.count += 2048 - freq(2)) x.pos = (x.pos + 1) & 31;
    } else {
      const int c = r[0x12], shift = c >> 4;
      if ((x.count -= 4 * t) <= 0) {
        x.count += (c & 7 ? (c & 7) * 16 : 8) << shift;
        if (shift < 14) {
          const int in = (lfsr ^ lfsr >> 1) & 1;
          lfsr = (uint16_t)(lfsr >> 1 | in << 14);
          if (c & 8) lfsr = (uint16_t)((lfsr & ~0x40) | in << 6);
        }
      }
    }
  }
  if ((frame += 4 * t) >= 8192) frame = 0, tick();
  l = r2 = 0;
  for (int k = 0; k < 4; k++) {
    if (r[0x15] >> (k + 4) & 1) l += s[k];
    if (r[0x15] >> k & 1) r2 += s[k];
  }
  l *= ((r[0x14] >> 4 & 7) + 1) / 48.0;
  r2 *= ((r[0x14] & 7) + 1) / 48.0;
}

// ── NES ─────────────────────────────────────────────────────────────────────

static const uint8_t LENGTH[32] = {10, 254, 20, 2, 40, 4, 80, 6, 160, 8, 60, 10, 14, 12, 26, 14, 12, 16, 24, 18, 48, 20, 96, 22, 192, 24, 72, 26, 16, 28, 32, 30};
int NesApu::Pulse::level(bool one) const {
  static const uint8_t DUTY[4] = {0x02, 0x06, 0x1E, 0xF9};
  if (!length || period() < 8 || (!(r[1] & 8) && target(one) > 0x7FF) || !(DUTY[r[0] >> 6] >> pos & 1)) return 0;
  return r[0] & 16 ? r[0] & 15 : env;
}
void NesApu::write(uint16_t at, uint8_t v) {
  const int k = at & 31;
  if (k < 8) {
    Pulse &x = pulse[k >> 2];
    x.r[k & 3] = v;
    if ((k & 3) == 1) x.reload = true;
    if ((k & 3) == 3) {
      if (x.on) x.length = LENGTH[v >> 3];
      x.pos = 0;
      x.start = true;
    }
  } else if (k < 12) {
    tri[k & 3] = v;
    if (k == 11) {
      if (triOn) triLength = LENGTH[v >> 3];
      triReload = true;
    }
  } else if (k < 16) {
    noi[k & 3] = v;
    if (k == 15) {
      if (noiOn) noiLength = LENGTH[v >> 3];
      noiStart = true;
    }
  } else if (k < 20) {
    dmc[k & 3] = v;
    if (k == 17) dmcOut = v & 127;
  } else if (k == 21) {
    for (int i = 0; i < 2; i++)
      if (!(pulse[i].on = v >> i & 1)) pulse[i].length = 0;
    if (!(triOn = v & 4)) triLength = 0;
    if (!(noiOn = v & 8)) noiLength = 0;
    if (!(v & 16)) dmcLeft = 0;
    else if (!dmcLeft) dmcAt = (uint16_t)(0xC000 | dmc[2] << 6), dmcLeft = dmc[3] << 4 | 1;
  } else if (k == 23) {
    five = v & 0x80;
    cycle = 0;
    if (five) quarter(), half();
  }
}
void NesApu::quarter() {
  auto envelope = [](bool &start, uint8_t c, int &level, int &tick) {
    if (start) start = false, level = 15, tick = c & 15;
    else if (--tick < 0) {
      tick = c & 15;
      if (level) level--;
      else if (c & 32) level = 15;
    }
  };
  for (auto &x : pulse) envelope(x.start, x.r[0], x.env, x.envTick);
  envelope(noiStart, noi[0], noiEnv, noiTick);
  if (triReload) linear = tri[0] & 127;
  else if (linear) linear--;
  if (!(tri[0] & 128)) triReload = false;
}
void NesApu::half() {
  for (int i = 0; i < 2; i++) {
    Pulse &x = pulse[i];
    if (x.length && !(x.r[0] & 32)) x.length--;
    if (x.sweep == 0 && x.r[1] & 128 && x.r[1] & 7 && x.period() >= 8) {
      const int t = x.target(!i);
      if (t <= 0x7FF) x.r[2] = (uint8_t)t, x.r[3] = (uint8_t)((x.r[3] & ~7) | (t >> 8 & 7));
    }
    if (x.sweep == 0 || x.reload) x.sweep = x.r[1] >> 4 & 7, x.reload = false;
    else x.sweep--;
  }
  if (triLength && !(tri[0] & 128)) triLength--;
  if (noiLength && !(noi[0] & 32)) noiLength--;
}
double NesApu::run(int &n) {
  static const uint16_t NOISE[2][16] = {{4, 8, 16, 32, 64, 96, 128, 160, 202, 254, 380, 508, 762, 1016, 2034, 4068}, {4, 8, 14, 30, 60, 88, 118, 148, 188, 236, 354, 472, 708, 944, 1890, 3778}};
  static const uint16_t DMC[2][16] = {{428, 380, 340, 320, 286, 254, 226, 214, 190, 160, 142, 128, 106, 84, 72, 54}, {398, 354, 316, 298, 276, 236, 210, 198, 176, 148, 132, 118, 98, 78, 66, 50}};
  static const std::vector<double> P = [] { std::vector<double> t(31); for (int i = 1; i < 31; i++) t[i] = 95.88 / (8128.0 / i + 100); return t; }();
  static const std::vector<double> T = [] { std::vector<double> t(16 * 16 * 128); for (int i = 1; i < (int)t.size(); i++) t[i] = 159.79 / (1 / ((i >> 11) / 8227.0 + (i >> 7 & 15) / 12241.0 + (i & 127) / 22638.0) + 100); return t; }();
  const int q = pal ? 8313 : 7457, last = five ? q * 5 : q * 4;
  const int edge = cycle < q ? q : cycle < q * 2 ? q * 2 : cycle < q * 3 ? q * 3 : last;
  // Рахівники — у тактах до події, щонайменше 1.
  int &a = pulse[0].count, &b = pulse[1].count;
  a = std::max(1, a), b = std::max(1, b), triCount = std::max(1, triCount), noiCount = std::max(1, noiCount), dmcCount = std::max(1, dmcCount);
  // Мовчазний канал стоїть: подій від нього немає.
  // Надвисокі тони трикутника на справжній приставці зливаються в сталий рівень — його теж тримаємо.
  const bool triGo = triLength && linear && (tri[2] | (tri[3] & 7) << 8) >= 2, noiGo = noiLength > 0, dmcGo = dmcBits || dmcLeft;
  const bool go[2] = {pulse[0].length && pulse[0].period() >= 8, pulse[1].length && pulse[1].period() >= 8};
  int t = std::min(n, edge - cycle);
  if (go[0]) t = std::min(t, a);
  if (go[1]) t = std::min(t, b);
  if (triGo) t = std::min(t, triCount);
  if (noiGo) t = std::min(t, noiCount);
  if (dmcGo) t = std::min(t, dmcCount);
  n = t = std::max(1, t);
  const int w = triPos < 16 ? 15 - triPos : triPos - 16, z = noiLength && !(lfsr & 1) ? noi[0] & 16 ? noi[0] & 15 : noiEnv : 0;
  const double level = P[pulse[0].level(true) + pulse[1].level(false)] + T[w << 11 | z << 7 | dmcOut];
  for (int k = 0; k < 2; k++)
    if (Pulse &x = pulse[k]; go[k] && !(x.count -= t)) x.count = (x.period() + 1) * 2, x.pos = (x.pos + 1) & 7;
  if (triGo && !(triCount -= t)) {
    triCount = (tri[2] | (tri[3] & 7) << 8) + 1;
    triPos = (triPos + 1) & 31;
  }
  if (noiGo && !(noiCount -= t)) {
    noiCount = NOISE[pal][noi[2] & 15];
    lfsr = (uint16_t)(lfsr >> 1 | ((lfsr ^ lfsr >> (noi[2] & 128 ? 6 : 1)) & 1) << 14);
  }
  if (dmcGo && !(dmcCount -= t)) {
    dmcCount = DMC[pal][dmc[0] & 15];
    if (!dmcBits && dmcLeft) {
      dmcShift = fetch(dmcAt);
      dmcBits = 8;
      dmcAt = (uint16_t)(dmcAt == 0xFFFF ? 0x8000 : dmcAt + 1);
      if (!--dmcLeft && dmc[0] & 64) dmcAt = (uint16_t)(0xC000 | dmc[2] << 6), dmcLeft = dmc[3] << 4 | 1;
    }
    if (dmcBits) {
      const int o = dmcOut + (dmcShift & 1 ? 2 : -2);
      if (o >= 0 && o < 128) dmcOut = o;
      dmcShift >>= 1;
      dmcBits--;
    }
  }
  if ((cycle += t) == edge) {
    quarter();
    if (edge == q * 2 || edge == last) half();
    if (edge == last) cycle = 0;
  }
  return level;
}

// ── HuC6280 ─────────────────────────────────────────────────────────────────

void HucPsg::write(int at, uint8_t d) {
  at &= 15;
  if (at == 0) return void(select = d & 7);
  if (at == 1) return void(main = d);
  if (at == 8) return void(lfoRate = d);
  if (at == 9) return void(lfo = d);
  if (select > 5) return;
  Voice &x = v[select];
  if (at == 2) x.period = (x.period & 0xF00) | d;
  if (at == 3) x.period = (x.period & 255) | (d & 15) << 8;
  if (at == 4) {
    if (d & 64 && !(d & 128)) x.pos = 0;
    x.control = d;
  }
  if (at == 5) x.pan = d;
  if (at == 6) {
    if (x.control & 64) x.dda = (d & 31) - 15.5;
    else x.wave[x.pos] = d & 31, x.pos = (x.pos + 1) & 31;
  }
  if (at == 7) x.noise = d;
}
void HucPsg::clock(int cycles, double &l, double &r) {
  l = r = 0;
  static const std::vector<double> T = [] { std::vector<double> t(92); for (int i = 0; i < 92; i++) t[i] = i >= 62 ? 0 : db(-1.5 * i); return t; }();
  const bool mod = lfo & 3 && !(lfo & 128);
  for (int k = 0; k < 6; k++) {
    Voice &x = v[k];
    if (!(x.control & 128) || (mod && k == 1)) continue;
    double s;
    if (k > 3 && x.noise & 128) {
      const int p = std::max(1, 31 - (x.noise & 31)) * 64;
      for (x.noiseCount += cycles; x.noiseCount >= p; x.noiseCount -= p) x.lfsr = x.lfsr >> 1 | (uint32_t)__builtin_parity(x.lfsr & 0x30803) << 17;
      s = x.lfsr & 1 ? 15.5 : -15.5;
    } else if (x.control & 64) s = x.dda;
    else {
      int p = x.period ? x.period : 4096;
      if (mod && k == 0) {
        // Другий канал коливає висоту першого.
        const int q = std::max(1, (v[1].period ? v[1].period : 4096) * (lfoRate ? lfoRate : 256));
        for (v[1].count += cycles; v[1].count >= q; v[1].count -= q) v[1].pos = (v[1].pos + 1) & 31;
        p += (v[1].wave[v[1].pos] - 16) << ((lfo & 3) - 1) * 2;
        p = std::max(1, p & 0xFFF);
      }
      if (p < 6) continue;
      for (x.count += cycles; x.count >= p; x.count -= p) x.pos = (x.pos + 1) & 31;
      s = x.wave[x.pos] - 15.5;
    }
    const int own = 31 - (x.control & 31);
    l += s * T[own + 2 * (15 - (x.pan >> 4)) + 2 * (15 - (main >> 4))];
    r += s * T[own + 2 * (15 - (x.pan & 15)) + 2 * (15 - (main & 15))];
  }
  l /= 15.5 * 4;
  r /= 15.5 * 4;
}

// ── POKEY ───────────────────────────────────────────────────────────────────

Pokey::Pokey() {
  auto make = [](int bits, int tap, std::vector<uint8_t> &t) {
    uint32_t v = (1u << bits) - 1;
    for (int i = 0; i < (1 << bits) - 1; i++) {
      t.push_back(v & 1);
      v = v >> 1 | ((v ^ v >> tap) & 1) << (bits - 1);
    }
  };
  make(4, 1, t4), make(5, 2, t5), make(9, 4, t9), make(17, 5, t17);
}
void Pokey::write(int at, uint8_t v) {
  at &= 15;
  if (at < 8) (at & 1 ? c : f)[at >> 1] = v;
  else if (at == 8) ctl = v;
}
double Pokey::run(int &n) {
  const int unit = ctl & 1 ? 114 : 28;
  slow = std::min(slow, unit - 1);
  int t = std::min(n, unit - slow);
  for (int k = 0; k < 4; k++) {
    const bool quick = ctl & (k > 1 ? 32 : 64);
    if (quick && !(k & 1)) t = std::min(t, count[k] + 1);
  }
  n = t = std::max(1, t);
  // Фільтр верхніх частот: канали 1 і 2 — проти 3 і 4.
  double s = 0;
  for (int k = 0; k < 4; k++) {
    const int v = c[k] & 15;
    if (c[k] & 16) s += v;
    else s += (k < 2 && ctl & (k ? 2 : 4) ? out[k] ^ out[k + 2] : out[k]) ? v : 0;
  }
  p4 = (p4 + t) % 15, p5 = (p5 + t) % 31, p9 = (p9 + t) % 511, p17 = (p17 + t) % 131071;
  const bool base = (slow += t) >= unit;
  if (base) slow = 0;
  auto fire = [&](int k) {
    const int m = c[k];
    if (!(m & 128) && !t5[p5]) return;
    if (m & 32) out[k] ^= 1;
    else if (m & 64) out[k] = t4[p4];
    else out[k] = ctl & 128 ? t9[p9] : t17[p17];
  };
  for (int pair = 0; pair < 2; pair++) {
    const int lo = pair * 2, hi = lo + 1;
    const bool quick = ctl & (pair ? 32 : 64), joined = ctl & (pair ? 8 : 16);
    if ((quick || base) && (count[lo] -= quick ? t : 1) < 0) {
      count[lo] = f[lo] + (joined ? 256 * f[hi] + (quick ? 6 : 0) : quick ? 3 : 0);
      fire(joined ? hi : lo);
    }
    if (!joined && base && --count[hi] < 0) count[hi] = f[hi], fire(hi);
  }
  return s / 60;
}
