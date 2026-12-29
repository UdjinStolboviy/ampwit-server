/** Процесори старих приставок і компʼютерів — рівно стільки, скільки треба програмам-програвачам: команди цілком, час — у тактах команди. */
#pragma once
#include <cstdint>

struct Bus {
  virtual ~Bus() = default;
  virtual uint8_t read(uint16_t at) = 0;
  virtual void write(uint16_t at, uint8_t v) = 0;
  virtual uint8_t in(uint16_t) { return 0xFF; }
  virtual void out(uint16_t, uint8_t) {}
};

/** 6502 (NES, Atari) і HuC6280 (PC Engine). `step` повертає такти. */
class Cpu6502 {
public:
  uint16_t pc = 0;
  uint8_t a = 0, x = 0, y = 0, s = 0xFF, p = 4;
  bool jammed = false;
  /** HuC6280: сторінки памʼяті, нульова сторінка на $2000, додаткові команди. */
  bool huc = false, fast = true;
  uint8_t page[8] = {};
  virtual ~Cpu6502() = default;
  explicit Cpu6502(Bus &b) : bus_(b) {}
  void push(uint8_t v) { wr((uint16_t)(stack() + s--), v); }
  uint8_t pop() { return rd((uint16_t)(stack() + ++s)); }
  void interrupt(uint16_t vector) {
    push((uint8_t)(pc >> 8));
    push((uint8_t)pc);
    push((uint8_t)((p & ~0x10) | 0x20));
    p = (uint8_t)((p | 4) & ~8);
    pc = word(vector);
  }
  int step();

protected:
  /** Команди ST0–ST2 відеочипа PC Engine. */
  virtual void video(int, uint8_t) {}

private:
  Bus &bus_;
  int extra_ = 0;
  enum { C = 1, Z = 2, I = 4, D = 8, B = 16, V = 64, N = 128 };
  uint16_t zero() const { return huc ? 0x2000 : 0; }
  uint16_t stack() const { return huc ? 0x2100 : 0x100; }
  uint8_t rd(uint16_t q) { return bus_.read(q); }
  void wr(uint16_t q, uint8_t v) { bus_.write(q, v); }
  uint8_t next() { return rd(pc++); }
  uint16_t word(uint16_t q) { const uint8_t l = rd(q); return (uint16_t)(l | rd((uint16_t)(q + 1)) << 8); }
  uint16_t next16() { const uint8_t l = next(); return (uint16_t)(l | next() << 8); }
  uint16_t zword(uint8_t q) { const uint8_t l = rd((uint16_t)(zero() + q)); return (uint16_t)(l | rd((uint16_t)(zero() + (uint8_t)(q + 1))) << 8); }
  void nz(uint8_t v) { p = (uint8_t)((p & ~(N | Z)) | (v & N) | (v ? 0 : Z)); }
  void flag(int f, bool on) { p = (uint8_t)(on ? p | f : p & ~f); }
  uint16_t cross(uint16_t base, uint8_t i) {
    const uint16_t q = (uint16_t)(base + i);
    if ((q ^ base) & 0xFF00) extra_ = 1;
    return q;
  }
  void adc(uint8_t v) {
    if ((p & D) && huc) {
      int l = (a & 15) + (v & 15) + (p & C), h = (a >> 4) + (v >> 4);
      if (l > 9) l += 6, h++;
      if (h > 9) h += 6;
      flag(C, h > 15);
      nz(a = (uint8_t)(h << 4 | (l & 15)));
      return;
    }
    const int r = a + v + (p & C);
    flag(V, ~(a ^ v) & (a ^ r) & 0x80);
    flag(C, r > 255);
    nz(a = (uint8_t)r);
  }
  void sbc(uint8_t v) {
    if ((p & D) && huc) {
      int l = (a & 15) - (v & 15) - !(p & C), h = (a >> 4) - (v >> 4);
      if (l < 0) l += 10, h--;
      if (h < 0) h += 10, flag(C, false);
      else flag(C, true);
      nz(a = (uint8_t)(h << 4 | (l & 15)));
      return;
    }
    adc((uint8_t)~v);
  }
  void cmp(uint8_t r, uint8_t v) {
    flag(C, r >= v);
    nz((uint8_t)(r - v));
  }
  void alu(int op, uint16_t q, uint8_t v) {
    switch (op) {
    case 0: nz(a |= v); break;
    case 1: nz(a &= v); break;
    case 2: nz(a ^= v); break;
    case 3: adc(v); break;
    case 4: wr(q, a); break;
    case 5: nz(a = v); break;
    case 6: cmp(a, v); break;
    case 7: sbc(v); break;
    }
  }
  uint8_t shift(int op, uint8_t v) {
    const int c = p & C;
    switch (op) {
    case 0: flag(C, v & 0x80); v = (uint8_t)(v << 1); break;
    case 1: flag(C, v & 0x80); v = (uint8_t)(v << 1 | c); break;
    case 2: flag(C, v & 1); v >>= 1; break;
    case 3: flag(C, v & 1); v = (uint8_t)(v >> 1 | c << 7); break;
    case 6: v--; break;
    case 7: v++; break;
    }
    nz(v);
    return v;
  }
  int branch(bool take) {
    const int8_t d = (int8_t)next();
    if (!take) return 2;
    const uint16_t q = (uint16_t)(pc + d);
    const int n = 3 + (!huc && ((q ^ pc) & 0xFF00) != 0) + huc;
    pc = q;
    return n;
  }
  int more(uint8_t op);
};

class Z80 {
public:
  uint8_t a = 0, f = 0, b = 0, c = 0, d = 0, e = 0, h = 0, l = 0;
  uint8_t a2 = 0, f2 = 0, b2 = 0, c2 = 0, d2 = 0, e2 = 0, h2 = 0, l2 = 0, i = 0, r = 0;
  uint16_t pc = 0, sp = 0, ix = 0, iy = 0;
  bool iff = false, halted = false;
  int mode = 1;
  explicit Z80(Bus &bus) : bus_(bus) {}
  int step();
  int interrupt() {
    if (!iff) return 0;
    halted = iff = false;
    push(pc);
    pc = mode == 2 ? word((uint16_t)(i << 8 | 0xFF)) : 0x38;
    return mode == 2 ? 19 : 13;
  }
  void push(uint16_t v) { wr(--sp, (uint8_t)(v >> 8)), wr(--sp, (uint8_t)v); }

private:
  Bus &bus_;
  enum { C = 1, N = 2, P = 4, X = 8, H = 16, Y = 32, Z = 64, S = 128 };
  uint8_t rd(uint16_t q) { return bus_.read(q); }
  void wr(uint16_t q, uint8_t v) { bus_.write(q, v); }
  uint8_t next() { return rd(pc++); }
  uint16_t word(uint16_t q) { const uint8_t l = rd(q); return (uint16_t)(l | rd((uint16_t)(q + 1)) << 8); }
  void word(uint16_t q, uint16_t v) { wr(q, (uint8_t)v), wr((uint16_t)(q + 1), (uint8_t)(v >> 8)); }
  uint16_t next16() { const uint16_t v = word(pc); pc += 2; return v; }
  uint16_t pop() { const uint16_t v = word(sp); sp += 2; return v; }
  static uint8_t sz(uint8_t v) { return (uint8_t)((v & (S | X | Y)) | (v ? 0 : Z)); }
  static uint8_t par(uint8_t v) { return (uint8_t)(sz(v) | (__builtin_parity(v) ? 0 : P)); }
  uint16_t *index_ = nullptr;
  uint16_t hl() const { return index_ ? *index_ : (uint16_t)(h << 8 | l); }
  void hl(uint16_t v) { if (index_) *index_ = v; else h = (uint8_t)(v >> 8), l = (uint8_t)v; }
  uint16_t pair(int k) const { return k == 0 ? (uint16_t)(b << 8 | c) : k == 1 ? (uint16_t)(d << 8 | e) : k == 2 ? hl() : sp; }
  void pair(int k, uint16_t v) {
    if (k == 0) b = (uint8_t)(v >> 8), c = (uint8_t)v;
    else if (k == 1) d = (uint8_t)(v >> 8), e = (uint8_t)v;
    else if (k == 2) hl(v);
    else sp = v;
  }
  /** Адреса (HL) чи (IX+d); після зчитування зсуву памʼятаємо її. */
  int32_t place_ = -1;
  int late_ = 0;
  uint16_t place() {
    if (!index_) return hl();
    if (place_ < 0) place_ = (uint16_t)(*index_ + (int8_t)next()), late_ += 8;
    return (uint16_t)place_;
  }
  uint8_t reg(int k, bool plain = false) {
    switch (k) {
    case 0: return b;
    case 1: return c;
    case 2: return d;
    case 3: return e;
    case 4: return index_ && !plain ? (uint8_t)(*index_ >> 8) : h;
    case 5: return index_ && !plain ? (uint8_t)*index_ : l;
    case 6: return rd(place());
    default: return a;
    }
  }
  void reg(int k, uint8_t v, bool plain = false) {
    switch (k) {
    case 0: b = v; break;
    case 1: c = v; break;
    case 2: d = v; break;
    case 3: e = v; break;
    case 4: if (index_ && !plain) *index_ = (uint16_t)((*index_ & 0xFF) | v << 8); else h = v; break;
    case 5: if (index_ && !plain) *index_ = (uint16_t)((*index_ & 0xFF00) | v); else l = v; break;
    case 6: wr(place(), v); break;
    default: a = v;
    }
  }
  bool cond(int k) const {
    const bool on = f & (k < 2 ? Z : k < 4 ? C : k < 6 ? P : S);
    return on == (k & 1);
  }
  void alu(int op, uint8_t v) {
    if (op == 0 || op == 1) {
      const int cy = op == 1 ? f & C : 0, r = a + v + cy;
      f = (uint8_t)(sz((uint8_t)r) | ((a ^ v ^ r) & H) | (~(a ^ v) & (a ^ r) & 0x80 ? P : 0) | (r > 255 ? C : 0));
      a = (uint8_t)r;
    } else if (op == 2 || op == 3 || op == 7) {
      const int cy = op == 3 ? f & C : 0, r = a - v - cy;
      f = (uint8_t)(sz((uint8_t)r) | N | ((a ^ v ^ r) & H) | ((a ^ v) & (a ^ r) & 0x80 ? P : 0) | (r < 0 ? C : 0));
      if (op != 7) a = (uint8_t)r;
    } else if (op == 4) f = (uint8_t)(par(a &= v) | H);
    else if (op == 5) f = par(a ^= v);
    else f = par(a |= v);
  }
  uint8_t shift(int op, uint8_t v) {
    int cy = 0;
    switch (op) {
    case 0: cy = v >> 7; v = (uint8_t)(v << 1 | cy); break;
    case 1: cy = v & 1; v = (uint8_t)(v >> 1 | cy << 7); break;
    case 2: cy = v >> 7; v = (uint8_t)(v << 1 | (f & C)); break;
    case 3: cy = v & 1; v = (uint8_t)(v >> 1 | (f & C) << 7); break;
    case 4: cy = v >> 7; v = (uint8_t)(v << 1); break;
    case 5: cy = v & 1; v = (uint8_t)((int8_t)v >> 1); break;
    case 6: cy = v >> 7; v = (uint8_t)(v << 1 | 1); break;
    case 7: cy = v & 1; v >>= 1; break;
    }
    f = (uint8_t)(par(v) | cy);
    return v;
  }
  int bits();
  int extended();
};

/** Процесор Game Boy. */
class Sm83 {
public:
  uint8_t a = 0, f = 0, b = 0, c = 0, d = 0, e = 0, h = 0, l = 0;
  uint16_t pc = 0, sp = 0xFFFE;
  bool halted = false;
  explicit Sm83(Bus &bus) : bus_(bus) {}
  int step();
  void push(uint16_t v) { wr(--sp, (uint8_t)(v >> 8)), wr(--sp, (uint8_t)v); }

private:
  Bus &bus_;
  enum { C = 16, H = 32, N = 64, Z = 128 };
  uint8_t rd(uint16_t q) { return bus_.read(q); }
  void wr(uint16_t q, uint8_t v) { bus_.write(q, v); }
  uint8_t next() { return rd(pc++); }
  uint16_t next16() { const uint8_t l = next(); return (uint16_t)(l | next() << 8); }
  uint16_t pop() { const uint8_t l = rd(sp++); return (uint16_t)(l | rd(sp++) << 8); }
  uint16_t hl() const { return (uint16_t)(h << 8 | l); }
  void hl(uint16_t v) { h = (uint8_t)(v >> 8), l = (uint8_t)v; }
  uint16_t pair(int k) const { return k == 0 ? (uint16_t)(b << 8 | c) : k == 1 ? (uint16_t)(d << 8 | e) : k == 2 ? hl() : sp; }
  void pair(int k, uint16_t v) {
    if (k == 0) b = (uint8_t)(v >> 8), c = (uint8_t)v;
    else if (k == 1) d = (uint8_t)(v >> 8), e = (uint8_t)v;
    else if (k == 2) hl(v);
    else sp = v;
  }
  uint8_t reg(int k) {
    uint8_t *r[8] = {&b, &c, &d, &e, &h, &l, nullptr, &a};
    return r[k] ? *r[k] : rd(hl());
  }
  void reg(int k, uint8_t v) {
    uint8_t *r[8] = {&b, &c, &d, &e, &h, &l, nullptr, &a};
    if (r[k]) *r[k] = v;
    else wr(hl(), v);
  }
  bool cond(int k) const { return ((f & (k < 2 ? Z : C)) != 0) == (k & 1); }
  void alu(int op, uint8_t v);
};

/** Процесор звукового блоку SNES. */
class Spc700 {
public:
  uint8_t a = 0, x = 0, y = 0, sp = 0xEF, p = 0;
  uint16_t pc = 0;
  bool stopped = false;
  explicit Spc700(Bus &bus) : bus_(bus) {}
  int step();

private:
  Bus &bus_;
  enum { C = 1, Z = 2, I = 4, H = 8, B = 16, P = 32, V = 64, N = 128 };
  uint8_t rd(uint16_t q) { return bus_.read(q); }
  void wr(uint16_t q, uint8_t v) { bus_.write(q, v); }
  uint8_t next() { return rd(pc++); }
  uint16_t next16() { const uint8_t l = next(); return (uint16_t)(l | next() << 8); }
  uint16_t dp(uint8_t q) const { return (uint16_t)(q | (p & P ? 0x100 : 0)); }
  uint16_t dword(uint8_t q) { const uint8_t l = rd(dp(q)); return (uint16_t)(l | rd(dp((uint8_t)(q + 1))) << 8); }
  void push(uint8_t v) { wr((uint16_t)(0x100 | sp--), v); }
  uint8_t pop() { return rd((uint16_t)(0x100 | ++sp)); }
  void flag(int k, bool on) { p = (uint8_t)(on ? p | k : p & ~k); }
  uint8_t nz(uint8_t v) { return p = (uint8_t)((p & ~(N | Z)) | (v & N) | (v ? 0 : Z)), v; }
  uint8_t alu(int op, uint8_t u, uint8_t v);
  uint8_t shift(int op, uint8_t v);
  int branch(bool take, int n) {
    const int8_t d = (int8_t)next();
    if (take) pc = (uint16_t)(pc + d), n += 2;
    return n;
  }
};
