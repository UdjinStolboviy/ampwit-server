#include "cpu.h"

// ── 6502 / HuC6280 ──────────────────────────────────────────────────────────

int Cpu6502::more(uint8_t op) {
  auto z = [&] { return (uint16_t)(zero() + next()); };
  if ((op & 15) == 7) {
    const uint16_t q = z();
    const uint8_t bit = (uint8_t)(1 << (op >> 4 & 7)), v = rd(q);
    wr(q, op & 0x80 ? v | bit : v & ~bit);
    return 7;
  }
  if ((op & 15) == 15) {
    const uint8_t v = rd(z());
    return branch(((v >> (op >> 4 & 7)) & 1) == op >> 7) + 4;
  }
  auto test = [&](uint16_t q, bool set) {
    const uint8_t v = rd(q);
    flag(Z, !(v & a));
    flag(N, v & N);
    flag(V, v & V);
    wr(q, set ? v | a : v & ~a);
  };
  auto bit = [&](uint8_t m, uint8_t v) {
    flag(Z, !(v & m));
    flag(N, v & N);
    flag(V, v & V);
  };
  switch (op) {
  case 0x02: { const uint8_t t = x; x = y, y = t; return 3; }
  case 0x22: { const uint8_t t = a; a = x, x = t; return 3; }
  case 0x42: { const uint8_t t = a; a = y, y = t; return 3; }
  case 0x03: video(0, next()); return 5;
  case 0x13: video(1, next()); return 5;
  case 0x23: video(2, next()); return 5;
  case 0x53: { const uint8_t m = next(); for (int k = 0; k < 8; k++) if (m >> k & 1) page[k] = a; return 5; }
  case 0x43: { const uint8_t m = next(); for (int k = 0; k < 8; k++) if (m >> k & 1) a = page[k]; return 4; }
  case 0x54: fast = false; return 3;
  case 0xD4: fast = true; return 3;
  case 0x62: a = 0; return 2;
  case 0x82: x = 0; return 2;
  case 0xC2: y = 0; return 2;
  case 0x44: { const int8_t d = (int8_t)next(); const uint16_t back = (uint16_t)(pc - 1); push((uint8_t)(back >> 8)); push((uint8_t)back); pc = (uint16_t)(pc + d); return 8; }
  case 0x80: return branch(true);
  case 0x64: wr(z(), 0); return 4;
  case 0x74: wr((uint16_t)(zero() + (uint8_t)(next() + x)), 0); return 4;
  case 0x9C: wr(next16(), 0); return 5;
  case 0x9E: wr((uint16_t)(next16() + x), 0); return 5;
  case 0x14: test(z(), false); return 6;
  case 0x1C: test(next16(), false); return 7;
  case 0x04: test(z(), true); return 6;
  case 0x0C: test(next16(), true); return 7;
  case 0x34: bit(a, rd((uint16_t)(zero() + (uint8_t)(next() + x)))); return 4;
  case 0x3C: bit(a, rd((uint16_t)(next16() + x))); return 5;
  case 0x89: bit(a, next()); return 2;
  case 0x83: { const uint8_t m = next(); bit(m, rd(z())); return 7; }
  case 0xA3: { const uint8_t m = next(); bit(m, rd((uint16_t)(zero() + (uint8_t)(next() + x)))); return 7; }
  case 0x93: { const uint8_t m = next(); bit(m, rd(next16())); return 8; }
  case 0xB3: { const uint8_t m = next(); bit(m, rd((uint16_t)(next16() + x))); return 8; }
  case 0x1A: nz(++a); return 2;
  case 0x3A: nz(--a); return 2;
  case 0xDA: push(x); return 3;
  case 0x5A: push(y); return 3;
  case 0xFA: nz(x = pop()); return 4;
  case 0x7A: nz(y = pop()); return 4;
  case 0x7C: pc = word((uint16_t)(next16() + x)); return 7;
  case 0xF4: return 2;
  case 0x73: case 0xC3: case 0xD3: case 0xE3: case 0xF3: {
    uint16_t from = next16(), to = next16(), n = next16();
    const int count = n ? n : 65536;
    for (int k = 0; k < count; k++) {
      wr(to, rd(from));
      if (op == 0x73) from++, to++;
      if (op == 0xC3) from--, to--;
      if (op == 0xD3) from++;
      if (op == 0xE3) from++, to = (uint16_t)(k & 1 ? to - 1 : to + 1);
      if (op == 0xF3) to++, from = (uint16_t)(k & 1 ? from - 1 : from + 1);
    }
    return 17 + 6 * count;
  }
  }
  if ((op & 0x1F) == 0x12) {
    const uint16_t q = zword(next());
    const int k = op >> 5;
    alu(k, q, k == 4 ? 0 : rd(q));
    return 7;
  }
  return 0;
}
int Cpu6502::step() {
  if (jammed) return 2;
  extra_ = 0;
  const uint8_t op = next();
  if (huc)
    if (const int n = more(op)) return n;
  const int cc = op & 3, mode = op >> 2 & 7, row = op >> 5;
  auto zp = [&](uint8_t i) { return (uint16_t)(zero() + (uint8_t)(next() + i)); };
  if (cc == 1 || cc == 3) {
    // Група обчислень; cc = 3 — недокументовані пари «змінити памʼять + обчислити».
    static const uint8_t TIME[8] = {6, 3, 2, 4, 5, 4, 4, 4}, RMW[8] = {8, 5, 2, 6, 8, 6, 7, 7};
    const bool pairOp = cc == 3, load = row == 4 || row == 5;
    uint16_t q = 0;
    uint8_t v = 0;
    switch (mode) {
    case 0: q = zword((uint8_t)(next() + x)); break;
    case 1: q = zp(0); break;
    case 2: v = next(); break;
    case 3: q = next16(); break;
    case 4: q = cross(zword(next()), y); break;
    case 5: q = zp(pairOp && load ? y : x); break;
    case 6: q = cross(next16(), y); break;
    case 7: q = cross(next16(), pairOp && load ? y : x); break;
    }
    if (pairOp) {
      if (mode == 2) {
        if (row <= 1) nz(a &= v), flag(C, a & 0x80);
        else if (row == 2) a = shift(2, a & v);
        else if (row == 3) {
          nz(a = (uint8_t)((a & v) >> 1 | (p & C) << 7));
          flag(C, a & 0x40);
          flag(V, (a >> 6 ^ a >> 5) & 1);
        } else if (row == 5) nz(a = x = v);
        else if (row == 6) {
          const int r = (a & x) - v;
          flag(C, r >= 0);
          nz(x = (uint8_t)r);
        } else if (row == 7) sbc(v);
        return 2;
      }
      if (row == 4) return wr(q, a & x), TIME[mode];
      if (row == 5) return nz(a = x = rd(q)), TIME[mode] + extra_;
      v = shift(row, rd(q));
      wr(q, v);
      alu(row, q, v);
      return RMW[mode];
    }
    if (mode == 2) {
      if (row != 4) alu(row, 0, v);
      return 2;
    }
    if (row == 4) return wr(q, a), TIME[mode] + (mode == 4 || mode == 6 || mode == 7);
    alu(row, q, rd(q));
    return TIME[mode] + extra_;
  }
  if (cc == 2) {
    const bool useY = row == 4 || row == 5;
    if (mode == 0) {
      if (op == 0xA2) return nz(x = next()), 2;
      if (row < 4) return jammed = true, 2;
      return next(), 2;
    }
    if (mode == 2) {
      switch (op) {
      case 0x8A: nz(a = x); break;
      case 0xAA: nz(x = a); break;
      case 0xCA: nz(--x); break;
      case 0xEA: break;
      default: a = shift(row, a);
      }
      return 2;
    }
    if (mode == 4) return jammed = true, 2;
    if (mode == 6) {
      if (op == 0x9A) s = x;
      if (op == 0xBA) nz(x = s);
      return 2;
    }
    uint16_t q;
    if (mode == 1) q = zp(0);
    else if (mode == 3) q = next16();
    else if (mode == 5) q = zp(useY ? y : x);
    else q = cross(next16(), useY ? y : x);
    if (row == 4) return mode == 7 ? 5 : (wr(q, x), mode == 1 ? 3 : 4);
    if (row == 5) return nz(x = rd(q)), (mode == 1 ? 3 : 4) + extra_;
    wr(q, shift(row, rd(q)));
    return mode == 1 ? 5 : mode == 7 ? 7 : 6;
  }
  // cc = 0
  if (mode == 4) {
    static const uint8_t F[4] = {N, V, C, Z};
    return branch(((p & F[op >> 6]) != 0) == (op >> 5 & 1));
  }
  switch (op) {
  case 0x00:
    pc++;
    push((uint8_t)(pc >> 8)), push((uint8_t)pc), push(p | 0x30);
    p |= I;
    pc = word(huc ? 0xFFF6 : 0xFFFE);
    return 7;
  case 0x20: { const uint16_t q = next16(), back = (uint16_t)(pc - 1); push((uint8_t)(back >> 8)), push((uint8_t)back); pc = q; return 6; }
  case 0x40: p = pop() | 0x20; pc = pop(); pc |= (uint16_t)(pop() << 8); return 6;
  case 0x60: pc = pop(); pc |= (uint16_t)(pop() << 8); pc++; return 6;
  case 0x4C: pc = next16(); return 3;
  case 0x6C: { const uint16_t q = next16(); const uint8_t l = rd(q); pc = (uint16_t)(l | rd(huc ? (uint16_t)(q + 1) : (uint16_t)((q & 0xFF00) | ((q + 1) & 0xFF))) << 8); return 5; }
  case 0x08: push(p | 0x30); return 3;
  case 0x28: p = pop(); return 4;
  case 0x48: push(a); return 3;
  case 0x68: nz(a = pop()); return 4;
  case 0x88: nz(--y); return 2;
  case 0xA8: nz(y = a); return 2;
  case 0xC8: nz(++y); return 2;
  case 0xE8: nz(++x); return 2;
  case 0x98: nz(a = y); return 2;
  case 0x18: case 0x38: flag(C, op >> 5 & 1); return 2;
  case 0x58: case 0x78: flag(I, op >> 5 & 1); return 2;
  case 0xB8: flag(V, false); return 2;
  case 0xD8: case 0xF8: flag(D, op >> 5 & 1); return 2;
  case 0xA0: nz(y = next()); return 2;
  case 0xC0: cmp(y, next()); return 2;
  case 0xE0: cmp(x, next()); return 2;
  }
  uint16_t q = 0;
  int n = 4;
  if (mode == 0) return next(), 2;
  if (mode == 1) q = zp(0), n = 3;
  else if (mode == 3) q = next16();
  else if (mode == 5) q = zp(x);
  else if (mode == 7) q = cross(next16(), x);
  else return 2;
  if (row == 1 && (mode == 1 || mode == 3)) {
    const uint8_t v = rd(q);
    flag(Z, !(v & a)), flag(N, v & N), flag(V, v & V);
  } else if (row == 4 && mode != 7) wr(q, y);
  else if (row == 5) nz(y = rd(q));
  else if (row == 6 && mode < 4) cmp(y, rd(q));
  else if (row == 7 && mode < 4) cmp(x, rd(q));
  return n + (row == 5 || (mode == 7 && row != 4) ? extra_ : 0);
}

// ── Z80 ─────────────────────────────────────────────────────────────────────

int Z80::bits() {
  // Для (IX+d) зсув стоїть перед кодом команди.
  const bool ix = index_;
  if (ix) place(), late_ = 4;
  const uint8_t op = next();
  const int k = ix ? 6 : op & 7, n = op >> 3 & 7;
  uint8_t v = reg(k);
  if (op < 0x40) v = shift(n, v);
  else if (op < 0x80) {
    const uint8_t t = v & (1 << n);
    f = (uint8_t)((f & C) | H | (t & S) | (t ? 0 : Z | P));
    return k == 6 ? 12 : 8;
  } else v = (uint8_t)(op < 0xC0 ? v & ~(1 << n) : v | 1 << n);
  reg(k, v);
  if (ix && (op & 7) != 6) reg(op & 7, v, true);
  return k == 6 ? 15 : 8;
}
int Z80::extended() {
  index_ = nullptr;
  const uint8_t op = next();
  const int y = op >> 3 & 7, z = op & 7, q = op >> 4 & 3;
  if (op >= 0x40 && op < 0x80) switch (z) {
      case 0: {
        const uint8_t v = bus_.in((uint16_t)(b << 8 | c));
        if (y != 6) reg(y, v);
        f = (uint8_t)((f & C) | par(v));
        return 12;
      }
      case 1: bus_.out((uint16_t)(b << 8 | c), y == 6 ? 0 : reg(y)); return 12;
      case 2: {
        const int u = hl(), v = pair(q), cy = f & C, res = op & 8 ? u + v + cy : u - v - cy;
        const bool over = op & 8 ? ~(u ^ v) & (u ^ res) & 0x8000 : (u ^ v) & (u ^ res) & 0x8000;
        f = (uint8_t)((res >> 8 & (S | X | Y)) | (res & 0xFFFF ? 0 : Z) | ((u ^ v ^ res) >> 8 & H) | (over ? P : 0) | (op & 8 ? 0 : N) | (res >> 16 & 1));
        hl((uint16_t)res);
        return 15;
      }
      case 3: {
        const uint16_t at = next16();
        if (op & 8) pair(q, word(at));
        else word(at, pair(q));
        return 20;
      }
      case 4: { const uint8_t v = a; a = 0; alu(2, v); return 8; }
      case 5: pc = pop(); return 14;
      case 6: mode = y == 2 || y == 6 ? 1 : y == 3 || y == 7 ? 2 : 0; return 8;
      default:
        if (y == 0) i = a;
        else if (y == 1) r = a;
        else if (y == 2 || y == 3) a = y == 2 ? i : r, f = (uint8_t)((f & C) | sz(a) | (iff ? P : 0));
        else if (y < 6) {
          const uint8_t v = rd(hl());
          if (y == 4) wr(hl(), (uint8_t)(v >> 4 | a << 4)), a = (uint8_t)((a & 0xF0) | (v & 15));
          else wr(hl(), (uint8_t)(v << 4 | (a & 15))), a = (uint8_t)((a & 0xF0) | v >> 4);
          f = (uint8_t)((f & C) | par(a));
          return 18;
        }
        return 9;
      }
  if (op >= 0xA0 && op < 0xC0 && z < 4) {
    const int by = y & 1 ? -1 : 1;
    const bool again = y >= 6;
    bool stop = false;
    if (z == 0) {
      const uint8_t v = rd(hl());
      wr(pair(1), v);
      pair(1, (uint16_t)(pair(1) + by)), hl((uint16_t)(hl() + by)), pair(0, (uint16_t)(pair(0) - 1));
      const uint8_t t = (uint8_t)(v + a);
      f = (uint8_t)((f & (S | Z | C)) | (t & X) | (t << 4 & Y) | (pair(0) ? P : 0));
      stop = !pair(0);
    } else if (z == 1) {
      const uint8_t v = rd(hl()), t = (uint8_t)(a - v);
      hl((uint16_t)(hl() + by)), pair(0, (uint16_t)(pair(0) - 1));
      f = (uint8_t)((f & C) | N | (t & S) | (t ? 0 : Z) | ((a ^ v ^ t) & H) | (pair(0) ? P : 0));
      stop = !pair(0) || !t;
    } else {
      if (z == 2) wr(hl(), bus_.in((uint16_t)(b << 8 | c))), b--;
      else {
        const uint8_t v = rd(hl());
        b--;
        bus_.out((uint16_t)(b << 8 | c), v);
      }
      hl((uint16_t)(hl() + by));
      f = (uint8_t)((f & C) | sz(b) | N);
      stop = !b;
    }
    if (again && !stop) return pc -= 2, 21;
    return 16;
  }
  return 8;
}
int Z80::step() {
  if (halted) return 4;
  index_ = nullptr;
  place_ = -1;
  late_ = 0;
  int before = 0;
  uint8_t op = next();
  r = (uint8_t)((r & 0x80) | ((r + 1) & 0x7F));
  while (op == 0xDD || op == 0xFD) {
    index_ = op == 0xDD ? &ix : &iy;
    before += 4;
    op = next();
    if (before > 64) return before;
  }
  auto done = [&](int n) { return n + before + late_; };
  const int y = op >> 3 & 7, z = op & 7, q = op >> 4 & 3;
  if (op == 0xCB) return done(bits());
  if (op == 0xED) return done(extended());
  if (op >= 0x40 && op < 0x80) {
    if (op == 0x76) return halted = true, 4;
    const bool m = y == 6 || z == 6;
    const uint8_t v = reg(z, m);
    reg(y, v, m);
    return done(m ? 7 : 4);
  }
  if (op >= 0x80 && op < 0xC0) return alu(y, reg(z)), done(z == 6 ? 7 : 4);
  if (op < 0x40) switch (z) {
      case 0:
        if (y == 1) {
          uint8_t t;
          t = a, a = a2, a2 = t;
          t = f, f = f2, f2 = t;
        } else if (y >= 2) {
          const int8_t j = (int8_t)next();
          const bool take = y == 2 ? --b != 0 : y == 3 || cond(y - 4);
          if (take) pc = (uint16_t)(pc + j);
          return done((y == 2 ? 8 : 7) + (take ? 5 : 0));
        }
        return done(4);
      case 1:
        if (op & 8) {
          const int u = hl(), v = pair(q), res = u + v;
          f = (uint8_t)((f & (S | Z | P)) | (res >> 8 & (X | Y)) | ((u ^ v ^ res) >> 8 & H) | (res >> 16));
          hl((uint16_t)res);
          return done(11);
        }
        pair(q, next16());
        return done(10);
      case 2:
        if (q < 2) {
          if (op & 8) a = rd(pair(q));
          else wr(pair(q), a);
          return done(7);
        } else {
          const uint16_t at = next16();
          if (op == 0x22) word(at, hl());
          else if (op == 0x2A) hl(word(at));
          else if (op == 0x32) wr(at, a);
          else a = rd(at);
          return done(q == 2 ? 16 : 13);
        }
      case 3: pair(q, (uint16_t)(pair(q) + (op & 8 ? -1 : 1))); return done(6);
      case 4: {
        const uint8_t v = (uint8_t)(reg(y) + 1);
        reg(y, v);
        f = (uint8_t)((f & C) | sz(v) | (v & 15 ? 0 : H) | (v == 0x80 ? P : 0));
        return done(y == 6 ? 11 : 4);
      }
      case 5: {
        const uint8_t v = (uint8_t)(reg(y) - 1);
        reg(y, v);
        f = (uint8_t)((f & C) | N | sz(v) | ((v & 15) == 15 ? H : 0) | (v == 0x7F ? P : 0));
        return done(y == 6 ? 11 : 4);
      }
      case 6:
        if (y == 6 && index_) place(), late_ = 5;
        reg(y, next());
        return done(y == 6 ? 10 : 7);
      default:
        if (y < 4) {
          const uint8_t keep = f & (S | Z | P);
          a = shift(y, a);
          f = (uint8_t)(keep | (f & C) | (a & (X | Y)));
        } else if (y == 4) {
          int t = a, add = 0;
          uint8_t cy = f & C;
          if ((f & H) || (a & 15) > 9) add = 6;
          if (cy || a > 0x99) add |= 0x60, cy = C;
          t = f & N ? a - add : a + add;
          f = (uint8_t)(par((uint8_t)t) | (f & N) | cy | ((a ^ t) & H));
          a = (uint8_t)t;
        } else if (y == 5) a = (uint8_t)~a, f = (uint8_t)((f & (S | Z | P | C)) | H | N | (a & (X | Y)));
        else if (y == 6) f = (uint8_t)((f & (S | Z | P)) | C | (a & (X | Y)));
        else f = (uint8_t)((f & (S | Z | P)) | (f & C ? H : C) | (a & (X | Y)));
        return done(4);
      }
  switch (z) {
  case 0:
    if (!cond(y)) return done(5);
    pc = pop();
    return done(11);
  case 1:
    if (!(op & 8)) {
      const uint16_t v = pop();
      if (q == 3) a = (uint8_t)(v >> 8), f = (uint8_t)v;
      else pair(q, v);
      return done(10);
    }
    if (q == 0) return pc = pop(), done(10);
    if (q == 1) {
      uint8_t *m[6] = {&b, &c, &d, &e, &h, &l}, *n[6] = {&b2, &c2, &d2, &e2, &h2, &l2};
      for (int k = 0; k < 6; k++) { const uint8_t t = *m[k]; *m[k] = *n[k], *n[k] = t; }
      return done(4);
    }
    if (q == 2) return pc = hl(), done(4);
    return sp = hl(), done(6);
  case 2: { const uint16_t at = next16(); if (cond(y)) pc = at; return done(10); }
  case 3:
    if (y == 0) return pc = next16(), done(10);
    if (y == 2) { const uint8_t n = next(); bus_.out((uint16_t)(a << 8 | n), a); return done(11); }
    if (y == 3) return a = bus_.in((uint16_t)(a << 8 | next())), done(11);
    if (y == 4) { const uint16_t v = word(sp); word(sp, hl()); hl(v); return done(19); }
    if (y == 5) { uint8_t t = d; d = h, h = t; t = e, e = l, l = t; return done(4); }
    iff = y == 7;
    return done(4);
  case 4: { const uint16_t at = next16(); if (!cond(y)) return done(10); push(pc); pc = at; return done(17); }
  case 5:
    if (op & 8) { const uint16_t at = next16(); push(pc); pc = at; return done(17); }
    push(q == 3 ? (uint16_t)(a << 8 | f) : pair(q));
    return done(11);
  case 6: alu(y, next()); return done(7);
  default: push(pc); pc = (uint16_t)(y * 8); return done(11);
  }
}

// ── SM83 ────────────────────────────────────────────────────────────────────

void Sm83::alu(int op, uint8_t v) {
  if (op < 2) {
    const int cy = op && f & C, r = a + v + cy;
    f = (uint8_t)((r & 255 ? 0 : Z) | ((a & 15) + (v & 15) + cy > 15 ? H : 0) | (r > 255 ? C : 0));
    a = (uint8_t)r;
  } else if (op == 2 || op == 3 || op == 7) {
    const int cy = op == 3 && f & C, r = a - v - cy;
    f = (uint8_t)(N | (r & 255 ? 0 : Z) | ((a & 15) - (v & 15) - cy < 0 ? H : 0) | (r < 0 ? C : 0));
    if (op != 7) a = (uint8_t)r;
  } else if (op == 4) a &= v, f = (uint8_t)((a ? 0 : Z) | H);
  else if (op == 5) a ^= v, f = a ? 0 : Z;
  else a |= v, f = a ? 0 : Z;
}
int Sm83::step() {
  if (halted) return 4;
  const uint8_t op = next();
  const int y = op >> 3 & 7, z = op & 7, q = op >> 4 & 3;
  auto shift = [&](int k, uint8_t v) {
    int cy;
    if (k == 0) cy = v >> 7, v = (uint8_t)(v << 1 | cy);
    else if (k == 1) cy = v & 1, v = (uint8_t)(v >> 1 | cy << 7);
    else if (k == 2) cy = v >> 7, v = (uint8_t)(v << 1 | (f & C ? 1 : 0));
    else if (k == 3) cy = v & 1, v = (uint8_t)(v >> 1 | (f & C ? 0x80 : 0));
    else if (k == 4) cy = v >> 7, v = (uint8_t)(v << 1);
    else if (k == 5) cy = v & 1, v = (uint8_t)((int8_t)v >> 1);
    else if (k == 6) cy = 0, v = (uint8_t)(v >> 4 | v << 4);
    else cy = v & 1, v >>= 1;
    f = (uint8_t)((v ? 0 : Z) | (cy ? C : 0));
    return v;
  };
  if (op >= 0x40 && op < 0x80) {
    if (op == 0x76) return halted = true, 4;
    reg(y, reg(z));
    return y == 6 || z == 6 ? 8 : 4;
  }
  if (op >= 0x80 && op < 0xC0) return alu(y, reg(z)), z == 6 ? 8 : 4;
  if (op < 0x40) switch (z) {
      case 0:
        if (y == 0) return 4;
        if (y == 1) { const uint16_t at = next16(); wr(at, (uint8_t)sp), wr((uint16_t)(at + 1), (uint8_t)(sp >> 8)); return 20; }
        if (y == 2) return next(), 4;
        { const int8_t j = (int8_t)next(); if (y != 3 && !cond(y - 4)) return 8; pc = (uint16_t)(pc + j); return 12; }
      case 1:
        if (op & 8) {
          const int u = hl(), v = pair(q), r = u + v;
          f = (uint8_t)((f & Z) | ((u & 0xFFF) + (v & 0xFFF) > 0xFFF ? H : 0) | (r > 0xFFFF ? C : 0));
          hl((uint16_t)r);
          return 8;
        }
        pair(q, next16());
        return 12;
      case 2: {
        const uint16_t at = q < 2 ? pair(q) : hl();
        if (op & 8) a = rd(at);
        else wr(at, a);
        if (q >= 2) hl((uint16_t)(q == 2 ? at + 1 : at - 1));
        return 8;
      }
      case 3: pair(q, (uint16_t)(pair(q) + (op & 8 ? -1 : 1))); return 8;
      case 4: { const uint8_t v = (uint8_t)(reg(y) + 1); reg(y, v); f = (uint8_t)((f & C) | (v ? 0 : Z) | (v & 15 ? 0 : H)); return y == 6 ? 12 : 4; }
      case 5: { const uint8_t v = (uint8_t)(reg(y) - 1); reg(y, v); f = (uint8_t)((f & C) | N | (v ? 0 : Z) | ((v & 15) == 15 ? H : 0)); return y == 6 ? 12 : 4; }
      case 6: reg(y, next()); return y == 6 ? 12 : 8;
      default:
        if (y < 4) a = shift(y, a), f &= C;
        else if (y == 4) {
          int add = 0, cy = f & C;
          if ((f & H) || (!(f & N) && (a & 15) > 9)) add = 6;
          if (cy || (!(f & N) && a > 0x99)) add |= 0x60, cy = C;
          a = (uint8_t)(f & N ? a - add : a + add);
          f = (uint8_t)((f & N) | (a ? 0 : Z) | cy);
        } else if (y == 5) a = (uint8_t)~a, f |= N | H;
        else if (y == 6) f = (uint8_t)((f & Z) | C);
        else f = (uint8_t)((f & Z) | (~f & C));
        return 4;
      }
  switch (op) {
  case 0xE0: wr((uint16_t)(0xFF00 | next()), a); return 12;
  case 0xF0: a = rd((uint16_t)(0xFF00 | next())); return 12;
  case 0xE2: wr((uint16_t)(0xFF00 | c), a); return 8;
  case 0xF2: a = rd((uint16_t)(0xFF00 | c)); return 8;
  case 0xEA: wr(next16(), a); return 16;
  case 0xFA: a = rd(next16()); return 16;
  case 0xE8: case 0xF8: {
    const int8_t j = (int8_t)next();
    const uint16_t v = (uint16_t)(sp + j);
    f = (uint8_t)(((sp & 15) + (j & 15) > 15 ? H : 0) | ((sp & 255) + (j & 255) > 255 ? C : 0));
    if (op == 0xE8) return sp = v, 16;
    hl(v);
    return 12;
  }
  case 0xF3: case 0xFB: return 4;
  case 0xC3: pc = next16(); return 16;
  case 0xC9: case 0xD9: pc = pop(); return 16;
  case 0xE9: pc = hl(); return 4;
  case 0xF9: sp = hl(); return 8;
  case 0xCD: { const uint16_t at = next16(); push(pc); pc = at; return 24; }
  case 0xCB: {
    const uint8_t k = next();
    const int n = k >> 3 & 7;
    uint8_t v = reg(k & 7);
    if (k < 0x40) v = shift(n, v);
    else if (k < 0x80) return f = (uint8_t)((f & C) | H | (v >> n & 1 ? 0 : Z)), (k & 7) == 6 ? 12 : 8;
    else v = (uint8_t)(k < 0xC0 ? v & ~(1 << n) : v | 1 << n);
    reg(k & 7, v);
    return (k & 7) == 6 ? 16 : 8;
  }
  }
  switch (z) {
  case 0: if (y > 3 || !cond(y)) return 8; pc = pop(); return 20;
  case 1: { const uint16_t v = pop(); if (q == 3) a = (uint8_t)(v >> 8), f = v & 0xF0; else pair(q, v); return 12; }
  case 2: { const uint16_t at = next16(); if (y > 3 || !cond(y)) return 12; pc = at; return 16; }
  case 4: { const uint16_t at = next16(); if (y > 3 || !cond(y)) return 12; push(pc); pc = at; return 24; }
  case 5: if (!(op & 8)) push(q == 3 ? (uint16_t)(a << 8 | f) : pair(q)); return 16;
  case 6: alu(y, next()); return 8;
  case 7: push(pc); pc = (uint16_t)(y * 8); return 16;
  }
  return 4;
}

// ── SPC700 ──────────────────────────────────────────────────────────────────

uint8_t Spc700::alu(int op, uint8_t u, uint8_t v) {
  switch (op) {
  case 0: return nz(u | v);
  case 1: return nz(u & v);
  case 2: return nz(u ^ v);
  case 3: flag(C, u >= v); nz((uint8_t)(u - v)); return u;
  case 5: v = (uint8_t)~v; [[fallthrough]];
  default: {
    const int r = u + v + (p & C);
    flag(V, ~(u ^ v) & (u ^ r) & 0x80);
    flag(H, (u ^ v ^ r) & 0x10);
    flag(C, r > 255);
    return nz((uint8_t)r);
  }
  }
}
uint8_t Spc700::shift(int op, uint8_t v) {
  const int cy = p & C;
  if (op == 0) flag(C, v & 0x80), v = (uint8_t)(v << 1);
  else if (op == 1) flag(C, v & 0x80), v = (uint8_t)(v << 1 | cy);
  else if (op == 2) flag(C, v & 1), v >>= 1;
  else flag(C, v & 1), v = (uint8_t)(v >> 1 | cy << 7);
  return nz(v);
}
int Spc700::step() {
  if (stopped) return 2;
  const uint8_t op = next();
  const int low = op & 15, high = op >> 4;
  const bool odd = high & 1;
  const uint16_t ya = (uint16_t)(y << 8 | a);
  auto set = [&](uint16_t v) { a = (uint8_t)v, y = (uint8_t)(v >> 8); };
  if (low == 1) return push((uint8_t)(pc >> 8)), push((uint8_t)pc), pc = (uint16_t)(rd((uint16_t)(0xFFDE - high * 2)) | rd((uint16_t)(0xFFDF - high * 2)) << 8), 8;
  if (low == 2) {
    const uint16_t q = dp(next());
    const uint8_t v = rd(q), m = (uint8_t)(1 << (high >> 1));
    wr(q, odd ? v & ~m : v | m);
    return 4;
  }
  if (low == 3) {
    const uint8_t v = rd(dp(next()));
    return branch(((v >> (high >> 1)) & 1) != odd, 5);
  }
  if (high < 12 && low >= 4 && low <= 7) {
    // A ← A op памʼять
    uint16_t q;
    int n;
    if (low == 4) q = dp((uint8_t)(next() + (odd ? x : 0))), n = odd ? 4 : 3;
    else if (low == 5) q = (uint16_t)(next16() + (odd ? x : 0)), n = odd ? 5 : 4;
    else if (low == 6) q = odd ? (uint16_t)(next16() + y) : dp(x), n = odd ? 5 : 3;
    else {
      const uint8_t k = next();
      q = odd ? (uint16_t)(dword(k) + y) : dword((uint8_t)(k + x)), n = 6;
    }
    a = alu(high >> 1, a, rd(q));
    return n;
  }
  if (high < 12 && (low == 8 || low == 9)) {
    const int k = high >> 1;
    if (low == 8 && !odd) return a = alu(k, a, next()), 2;
    uint8_t v;
    uint16_t q;
    int n;
    if (low == 8) v = next(), q = dp(next()), n = 5;
    else if (!odd) v = rd(dp(next())), q = dp(next()), n = 6;
    else v = rd(dp(y)), q = dp(x), n = 5;
    const uint8_t r = alu(k, rd(q), v);
    if (k != 3) wr(q, r);
    return n;
  }
  if (high < 8 && (low == 11 || low == 12)) {
    const int k = high >> 1;
    if (low == 12 && odd) return a = shift(k, a), 2;
    const uint16_t q = low == 12 ? next16() : dp((uint8_t)(next() + (odd ? x : 0)));
    wr(q, shift(k, rd(q)));
    return low == 12 || odd ? 5 : 4;
  }
  if (low == 0 && odd) {
    static const uint8_t F[4] = {N, V, C, Z};
    return branch(((p & F[high >> 2]) != 0) == (high >> 1 & 1), 2);
  }
  auto mem = [&](uint16_t q) { return rd(q); };
  switch (op) {
  case 0x00: return 2;
  case 0x20: flag(P, false); return 2;
  case 0x40: flag(P, true); return 2;
  case 0x60: flag(C, false); return 2;
  case 0x80: flag(C, true); return 2;
  case 0xA0: flag(I, true); return 3;
  case 0xC0: flag(I, false); return 3;
  case 0xE0: flag(V, false), flag(H, false); return 2;
  case 0xED: p ^= C; return 3;
  case 0x0A: case 0x2A: case 0x4A: case 0x6A: case 0x8A: case 0xAA: case 0xCA: case 0xEA: {
    const uint16_t w = next16(), q = w & 0x1FFF;
    const int k = w >> 13;
    const bool v = rd(q) >> k & 1, cy = p & C;
    if (op == 0x0A) flag(C, cy | v);
    if (op == 0x2A) flag(C, cy | !v);
    if (op == 0x4A) flag(C, cy & v);
    if (op == 0x6A) flag(C, cy & !v);
    if (op == 0x8A) flag(C, cy ^ v);
    if (op == 0xAA) flag(C, v);
    if (op == 0xCA) wr(q, (uint8_t)((rd(q) & ~(1 << k)) | cy << k));
    if (op == 0xEA) wr(q, (uint8_t)(rd(q) ^ 1 << k));
    return op == 0xCA ? 6 : op == 0x4A || op == 0x6A || op == 0xAA ? 4 : 5;
  }
  case 0x1A: case 0x3A: {
    const uint8_t k = next();
    const uint16_t v = (uint16_t)(dword(k) + (op == 0x1A ? -1 : 1));
    wr(dp(k), (uint8_t)v), wr(dp((uint8_t)(k + 1)), (uint8_t)(v >> 8));
    flag(N, v & 0x8000), flag(Z, !v);
    return 6;
  }
  case 0x5A: { const int r = ya - dword(next()); flag(C, r >= 0), flag(N, r & 0x8000), flag(Z, !(r & 0xFFFF)); return 4; }
  case 0x7A: case 0x9A: {
    const uint16_t v = dword(next()), w = op == 0x7A ? v : (uint16_t)~v;
    const int r = ya + w + (op == 0x9A);
    flag(C, r > 0xFFFF), flag(V, ~(ya ^ w) & (ya ^ r) & 0x8000), flag(H, (ya ^ w ^ r) & 0x1000), flag(N, r & 0x8000), flag(Z, !(r & 0xFFFF));
    set((uint16_t)r);
    return 5;
  }
  case 0xBA: { set(dword(next())); flag(N, y & 0x80), flag(Z, !(a | y)); return 5; }
  case 0xDA: { const uint8_t k = next(); wr(dp(k), a), wr(dp((uint8_t)(k + 1)), y); return 5; }
  case 0xFA: { const uint8_t v = mem(dp(next())); wr(dp(next()), v); return 5; }
  case 0x8F: { const uint8_t v = next(); wr(dp(next()), v); return 5; }
  case 0x0D: push(p); return 4;
  case 0x2D: push(a); return 4;
  case 0x4D: push(x); return 4;
  case 0x6D: push(y); return 4;
  case 0x8E: p = pop(); return 4;
  case 0xAE: a = pop(); return 4;
  case 0xCE: x = pop(); return 4;
  case 0xEE: y = pop(); return 4;
  case 0x0E: case 0x4E: { const uint16_t q = next16(); const uint8_t v = rd(q); nz((uint8_t)(a - v)); wr(q, op == 0x0E ? v | a : v & ~a); return 6; }
  case 0x0F: push((uint8_t)(pc >> 8)), push((uint8_t)pc), push(p); flag(B, true), flag(I, false); pc = (uint16_t)(rd(0xFFDE) | rd(0xFFDF) << 8); return 8;
  case 0x1F: { const uint16_t q = (uint16_t)(next16() + x); pc = (uint16_t)(rd(q) | rd((uint16_t)(q + 1)) << 8); return 6; }
  case 0x5F: pc = next16(); return 3;
  case 0x2F: return branch(true, 2);
  case 0x3F: { const uint16_t q = next16(); push((uint8_t)(pc >> 8)), push((uint8_t)pc); pc = q; return 8; }
  case 0x4F: { const uint8_t k = next(); push((uint8_t)(pc >> 8)), push((uint8_t)pc); pc = (uint16_t)(0xFF00 | k); return 6; }
  case 0x6F: pc = pop(); pc |= (uint16_t)(pop() << 8); return 5;
  case 0x7F: p = pop(); pc = pop(); pc |= (uint16_t)(pop() << 8); return 6;
  case 0x2E: { const uint8_t v = mem(dp(next())); return branch(a != v, 5); }
  case 0xDE: { const uint8_t v = mem(dp((uint8_t)(next() + x))); return branch(a != v, 6); }
  case 0x6E: { const uint16_t q = dp(next()); const uint8_t v = (uint8_t)(rd(q) - 1); wr(q, v); return branch(v, 5); }
  case 0xFE: return branch(--y, 4);
  case 0x1D: nz(--x); return 2;
  case 0x3D: nz(++x); return 2;
  case 0xDC: nz(--y); return 2;
  case 0xFC: nz(++y); return 2;
  case 0x9C: nz(--a); return 2;
  case 0xBC: nz(++a); return 2;
  case 0x8B: case 0x9B: case 0xAB: case 0xBB: case 0x8C: case 0xAC: {
    const uint16_t q = low == 12 ? next16() : dp((uint8_t)(next() + (odd ? x : 0)));
    wr(q, nz((uint8_t)(rd(q) + (high >= 10 ? 1 : -1))));
    return low == 12 || odd ? 5 : 4;
  }
  case 0x5D: nz(x = a); return 2;
  case 0x7D: nz(a = x); return 2;
  case 0x9D: nz(x = sp); return 2;
  case 0xBD: sp = x; return 2;
  case 0xDD: nz(a = y); return 2;
  case 0xFD: nz(y = a); return 2;
  case 0x8D: nz(y = next()); return 2;
  case 0xCD: nz(x = next()); return 2;
  case 0xE8: nz(a = next()); return 2;
  case 0xC8: alu(3, x, next()); return 2;
  case 0xAD: alu(3, y, next()); return 2;
  case 0x3E: alu(3, x, mem(dp(next()))); return 3;
  case 0x1E: alu(3, x, mem(next16())); return 4;
  case 0x7E: alu(3, y, mem(dp(next()))); return 3;
  case 0x5E: alu(3, y, mem(next16())); return 4;
  case 0x9F: nz(a = (uint8_t)(a >> 4 | a << 4)); return 5;
  case 0xCF: set((uint16_t)(y * a)); nz(y); return 9;
  case 0x9E: {
    // Ділення: при переповненні — справжня поведінка мікросхеми.
    flag(V, y >= x), flag(H, (y & 15) >= (x & 15));
    if (y < x << 1) a = (uint8_t)(ya / x), y = (uint8_t)(ya % x);
    else {
      const int d = 256 - x, r = ya - (x << 9);
      a = (uint8_t)(255 - r / d), y = (uint8_t)(x + r % d);
    }
    nz(a);
    return 12;
  }
  case 0xDF:
    if ((p & C) || a > 0x99) a = (uint8_t)(a + 0x60), flag(C, true);
    if ((p & H) || (a & 15) > 9) a = (uint8_t)(a + 6);
    nz(a);
    return 3;
  case 0xBE:
    if (!(p & C) || a > 0x99) a = (uint8_t)(a - 0x60), flag(C, false);
    if (!(p & H) || (a & 15) > 9) a = (uint8_t)(a - 6);
    nz(a);
    return 3;
  case 0xC4: wr(dp(next()), a); return 4;
  case 0xD4: wr(dp((uint8_t)(next() + x)), a); return 5;
  case 0xC5: wr(next16(), a); return 5;
  case 0xD5: wr((uint16_t)(next16() + x), a); return 6;
  case 0xD6: wr((uint16_t)(next16() + y), a); return 6;
  case 0xC6: wr(dp(x), a); return 4;
  case 0xAF: wr(dp(x++), a); return 4;
  case 0xBF: nz(a = rd(dp(x++))); return 4;
  case 0xC7: wr(dword((uint8_t)(next() + x)), a); return 7;
  case 0xD7: wr((uint16_t)(dword(next()) + y), a); return 7;
  case 0xD8: wr(dp(next()), x); return 4;
  case 0xD9: wr(dp((uint8_t)(next() + y)), x); return 5;
  case 0xC9: wr(next16(), x); return 5;
  case 0xCB: wr(dp(next()), y); return 4;
  case 0xDB: wr(dp((uint8_t)(next() + x)), y); return 5;
  case 0xCC: wr(next16(), y); return 5;
  case 0xE4: nz(a = rd(dp(next()))); return 3;
  case 0xF4: nz(a = rd(dp((uint8_t)(next() + x)))); return 4;
  case 0xE5: nz(a = rd(next16())); return 4;
  case 0xF5: nz(a = rd((uint16_t)(next16() + x))); return 5;
  case 0xF6: nz(a = rd((uint16_t)(next16() + y))); return 5;
  case 0xE6: nz(a = rd(dp(x))); return 3;
  case 0xE7: nz(a = rd(dword((uint8_t)(next() + x)))); return 6;
  case 0xF7: nz(a = rd((uint16_t)(dword(next()) + y))); return 6;
  case 0xF8: nz(x = rd(dp(next()))); return 3;
  case 0xF9: nz(x = rd(dp((uint8_t)(next() + y)))); return 4;
  case 0xE9: nz(x = rd(next16())); return 4;
  case 0xEB: nz(y = rd(dp(next()))); return 3;
  case 0xFB: nz(y = rd(dp((uint8_t)(next() + x)))); return 4;
  case 0xEC: nz(y = rd(next16())); return 4;
  case 0xEF: case 0xFF: stopped = true; return 3;
  }
  return 2;
}
