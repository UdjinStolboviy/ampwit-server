/** Обгортки над еталонними декодерами з дозвільними ліцензіями: Opus, WavPack (BSD) і minimp3 (CC0). */
#include "source.h"
#include <algorithm>
#include <cmath>
#include <opus_multistream.h>
#include <wavpack.h>
#define MINIMP3_IMPLEMENTATION
#define MINIMP3_FLOAT_OUTPUT
#include "minimp3.h"

// ── Opus ────────────────────────────────────────────────────────────────────

int opusFrames(const uint8_t *p, size_t n) { return n ? std::max(0, opus_packet_get_nb_samples(p, (opus_int32)n, 48000)) : 0; }
class Opus : public Decoder {
public:
  ~Opus() override {
    if (d_) opus_multistream_decoder_destroy(d_);
  }
  bool open(const Bytes &h) {
    if (h.size() < 19 || memcmp(h.data(), "OpusHead", 8)) return false;
    channels = h[9];
    int streams = 1, coupled = channels - 1;
    uint8_t map[255] = {0, 1};
    if (h[18]) {
      if (h.size() < 21u + channels) return false;
      streams = h[19];
      coupled = h[20];
      memcpy(map, &h[21], channels);
    } else if (channels > 2) return false;
    rate = 48000;
    preroll = 3840;
    roles = vorbisRoles(channels);
    gain_ = pow(10, (int16_t)le16(&h[16]) / 256.0 / 20);
    int e = 0;
    d_ = channels ? opus_multistream_decoder_create(48000, channels, streams, coupled, map, &e) : nullptr;
    buf_.resize((size_t)5760 * channels);
    return d_ && !e;
  }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    const int got = opus_multistream_decode_float(d_, p, (opus_int32)n, buf_.data(), 5760, 0);
    if (got < 0) return false;
    for (size_t i = 0; i < (size_t)got * channels; i++) out.push_back(buf_[i] * gain_);
    return true;
  }
  void flush() override { opus_multistream_decoder_ctl(d_, OPUS_RESET_STATE); }

private:
  OpusMSDecoder *d_ = nullptr;
  double gain_ = 1;
  std::vector<float> buf_;
};
std::unique_ptr<Decoder> opusDecoder(const Bytes &head) {
  auto o = std::make_unique<Opus>();
  return o->open(head) ? std::move(o) : nullptr;
}

// ── MP1, MP2, MP3 ───────────────────────────────────────────────────────────

class MpegAudio : public Decoder {
public:
  MpegAudio() {
    preroll = 1152 * 10;
    flush();
  }
  // Самий `mp3dec_init` лишає сміття в резервуарі бітів.
  void flush() override { memset(&d_, 0, sizeof d_); }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    if (n < 4) return false;
    float pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
    mp3dec_frame_info_t i{};
    // Пакет — рівно один кадр: заголовок уже перевірено контейнером.
    memcpy(d_.header, p, 4);
    const int got = mp3dec_decode_frame(&d_, p, (int)n, pcm, &i);
    if (got <= 0) return false;
    if (!channels) channels = i.channels, rate = i.hz;
    for (int k = 0; k < got; k++)
      for (int c = 0; c < channels; c++) out.push_back(pcm[k * i.channels + std::min(c, i.channels - 1)]);
    return true;
  }

private:
  mp3dec_t d_;
};
std::unique_ptr<Decoder> mpegDecoder() { return std::make_unique<MpegAudio>(); }

// ── WavPack ─────────────────────────────────────────────────────────────────

class Wavpack : public PcmSource {
public:
  ~Wavpack() override {
    if (w_) WavpackCloseFile(w_);
  }
  int open(std::unique_ptr<File> f) {
    file_ = std::move(f);
    static WavpackStreamReader64 io = {
        [](void *o, void *to, int32_t n) -> int32_t {
          auto *s = (Wavpack *)o;
          uint8_t *p = (uint8_t *)to;
          int got = 0;
          if (n > 0 && s->back_ >= 0) *p++ = (uint8_t)s->back_, s->back_ = -1, n--, got++;
          const int r = s->file_->readSome(s->at_, p, n);
          s->at_ += r;
          return got + r;
        },
        nullptr,
        [](void *o) -> int64_t { return ((Wavpack *)o)->at_ - (((Wavpack *)o)->back_ >= 0); },
        [](void *o, int64_t to) -> int { return ((Wavpack *)o)->back_ = -1, ((Wavpack *)o)->at_ = to, 0; },
        [](void *o, int64_t by, int mode) -> int {
          auto *s = (Wavpack *)o;
          s->at_ = mode == SEEK_SET ? by : mode == SEEK_CUR ? s->at_ - (s->back_ >= 0) + by : s->file_->size() + by;
          s->back_ = -1;
          return s->at_ < 0 ? -1 : 0;
        },
        [](void *o, int c) -> int { return ((Wavpack *)o)->back_ = c; },
        [](void *o) -> int64_t { return ((Wavpack *)o)->file_->size(); },
        [](void *) -> int { return 1; },
        nullptr,
        nullptr,
    };
    char error[128];
    w_ = WavpackOpenFileInputEx64(&io, this, nullptr, error, OPEN_NORMALIZE | OPEN_DSD_AS_PCM, 0);
    if (!w_) return AK_ERR_FORMAT;
    const int mode = WavpackGetMode(w_);
    const bool dsd = WavpackGetQualifyMode(w_) & QMODE_DSD_AUDIO;
    strcpy(info.format, "wv");
    info.out_rate = (int)WavpackGetSampleRate(w_);
    info.rate = dsd ? (int)WavpackGetNativeSampleRate(w_) : info.out_rate;
    info.channels = WavpackGetNumChannels(w_);
    info.dsd = dsd;
    info.lossless = mode & MODE_LOSSLESS ? 1 : 0;
    real_ = mode & MODE_FLOAT;
    info.bits = dsd ? 1 : info.lossless ? real_ ? 32 : WavpackGetBitsPerSample(w_) : 0;
    scale_ = 1.0 / (double)(1ll << (WavpackGetBytesPerSample(w_) * 8 - 1));
    info.subsongs = 1;
    if (info.out_rate < 1 || info.channels < 1 || info.channels > 64) return AK_ERR_FORMAT;
    const int64_t n = WavpackGetNumSamples64(w_);
    if (n >= 0) setLength(n);
    info.bitrate_kbps = (int)(WavpackGetAverageBitrate(w_, 0) / 1000 + 0.5);
    if (!info.bitrate_kbps && info.duration > 0) info.bitrate_kbps = (int)(file_->size() * 8 / info.duration / 1000 + 0.5);
    return 0;
  }

protected:
  int64_t locate(int64_t frame) override {
    if (limit_ != INT64_MAX && frame >= limit_) return frame;
    if (WavpackSeekSample64(w_, frame)) return frame;
    // Після невдалої перемотки бібліотека вимагає відкрити файл знову; граємо з початку файлу.
    return INT64_MIN;
  }
  int pull(std::vector<double> &out) override {
    const int ch = info.channels;
    buf_.resize((size_t)4096 * ch);
    const uint32_t n = WavpackUnpackSamples(w_, buf_.data(), 4096);
    if (!n) return AK_EOF;
    many_.resize((size_t)n * ch);
    for (size_t i = 0; i < many_.size(); i++) {
      if (real_) {
        float v;
        memcpy(&v, &buf_[i], 4);
        many_[i] = std::isfinite(v) ? v : 0;
      } else many_[i] = buf_[i] * scale_;
    }
    mixdown(many_.data(), (int)n, ch, wavRoles(ch), out);
    return 1;
  }

private:
  std::unique_ptr<File> file_;
  WavpackContext *w_ = nullptr;
  int64_t at_ = 0;
  int back_ = -1;
  bool real_ = false;
  double scale_ = 1;
  std::vector<int32_t> buf_;
  std::vector<double> many_;
};
template <class T> static AkSource *make(std::unique_ptr<File> &file, int *error) {
  auto s = std::make_unique<T>();
  *error = s->open(std::move(file));
  return *error ? nullptr : s.release();
}
AkSource *openWavpack(std::unique_ptr<File> &file, int *error) { return make<Wavpack>(file, error); }
