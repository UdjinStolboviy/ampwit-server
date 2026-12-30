#pragma once
#include <cmath>
#include <complex>
#include <vector>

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
