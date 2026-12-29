/** Обгортки над еталонними декодерами з дозвільними ліцензіями: Opus, WavPack, Monkey's Audio, Musepack (BSD) і minimp3 (CC0). */
#include "source.h"
#include <algorithm>
#include <cmath>
#include <opus_multistream.h>
#include <wavpack.h>
extern "C" {
#include <mpc/mpcdec.h>
}
#include "All.h"
#include "IAPEIO.h"
#include "MACLib.h"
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

// ── Monkey's Audio ──────────────────────────────────────────────────────────

class ApeFile : public APE::IAPEIO {
public:
  explicit ApeFile(File &f) : f_(f) {}
  int Open(const APE::str_utfn *, bool) override { return APE_ERROR_SUCCESS; }
  int Close() override { return APE_ERROR_SUCCESS; }
  int Read(void *to, APE::int64 n, APE::int64 *got) override {
    const int r = f_.readSome(at_, to, (int)std::min<APE::int64>(n, 1 << 30));
    at_ += r;
    if (got) *got = r;
    return APE_ERROR_SUCCESS;
  }
  int Write(const void *, APE::int64, APE::int64 *) override { return APE_ERROR_IO_WRITE; }
  int Seek(APE::int64 by, APE::SeekMethod m) override {
    const int64_t to = m == APE::SeekFileBegin ? by : m == APE::SeekFileCurrent ? at_ + by : f_.size() - std::llabs(by);
    if (to < 0) return APE_ERROR_IO_READ;
    at_ = to;
    return APE_ERROR_SUCCESS;
  }
  int Create(const APE::str_utfn *) override { return APE_ERROR_IO_WRITE; }
  int Delete() override { return APE_ERROR_IO_WRITE; }
  int SetEOF() override { return APE_ERROR_IO_WRITE; }
  unsigned char *GetBuffer(int *) override { return nullptr; }
  APE::int64 GetPosition() override { return at_; }
  APE::int64 GetSize() override { return f_.size(); }

private:
  File &f_;
  int64_t at_ = 0;
};
class Ape : public PcmSource {
public:
  int open(std::unique_ptr<File> f) {
    file_ = std::move(f);
    io_ = std::make_unique<ApeFile>(*file_);
    int e = 0;
    d_.reset(CreateIAPEDecompressEx(io_.get(), &e));
    if (!d_ || e) return AK_ERR_FORMAT;
    auto get = [&](APE::IAPEDecompress::APE_INFO_FIELDS k) { return d_->GetInfo(k); };
    strcpy(info.format, "ape");
    info.rate = info.out_rate = (int)get(APE::IAPEDecompress::APE_INFO_SAMPLE_RATE);
    info.channels = (int)get(APE::IAPEDecompress::APE_INFO_CHANNELS);
    info.bits = (int)get(APE::IAPEDecompress::APE_INFO_BITS_PER_SAMPLE);
    real_ = get(APE::IAPEDecompress::APE_INFO_FORMAT_FLAGS) & APE_FORMAT_FLAG_FLOATING_POINT;
    info.lossless = 1;
    info.subsongs = 1;
    info.bitrate_kbps = (int)get(APE::IAPEDecompress::APE_DECOMPRESS_AVERAGE_BITRATE);
    if (info.rate < 1 || info.channels < 1 || info.channels > 32 || info.bits % 8 || info.bits < 8 || info.bits > 32) return AK_ERR_FORMAT;
    setLength(get(APE::IAPEDecompress::APE_DECOMPRESS_TOTAL_BLOCKS));
    return 0;
  }

protected:
  int64_t locate(int64_t frame) override {
    if (frame >= limit_) return frame;
    return d_->Seek(frame) == APE_ERROR_SUCCESS ? frame : INT64_MIN;
  }
  int pull(std::vector<double> &out) override {
    const int ch = info.channels, size = info.bits / 8;
    Bytes b((size_t)4096 * ch * size);
    APE::int64 n = 0;
    // Зіпсований кадр бібліотека сама заміняє тишею.
    d_->GetData(b.data(), 4096, &n);
    if (n <= 0) return AK_EOF;
    std::vector<double> v((size_t)n * ch);
    const uint8_t *p = b.data();
    for (double &x : v) {
      uint32_t u = 0;
      for (int k = 0; k < size; k++) u |= (uint32_t)p[k] << (k * 8);
      p += size;
      if (real_ && size == 4) {
        float f;
        memcpy(&f, &u, 4);
        x = std::isfinite(f) ? f : 0;
      } else if (size == 1) x = ((int)u - 128) / 128.0;
      else x = (int32_t)(u << (32 - size * 8)) / 2147483648.0;
    }
    mixdown(v.data(), (int)n, ch, wavRoles(ch), out);
    return 1;
  }

private:
  std::unique_ptr<File> file_;
  std::unique_ptr<ApeFile> io_;
  std::unique_ptr<APE::IAPEDecompress> d_;
  bool real_ = false;
};
AkSource *openApe(std::unique_ptr<File> &file, int *error) { return make<Ape>(file, error); }

// ── Musepack ────────────────────────────────────────────────────────────────

class Musepack : public PcmSource {
public:
  ~Musepack() override {
    if (d_) mpc_demux_exit(d_);
  }
  int open(std::unique_ptr<File> f) {
    file_ = std::move(f);
    r_.data = this;
    r_.read = [](mpc_reader *r, void *to, mpc_int32_t n) -> mpc_int32_t {
      auto *s = (Musepack *)r->data;
      const int got = s->file_->readSome(s->at_, to, n);
      s->at_ += got;
      return got;
    };
    r_.seek = [](mpc_reader *r, mpc_int32_t to) -> mpc_bool_t { return ((Musepack *)r->data)->at_ = to, MPC_TRUE; };
    r_.tell = [](mpc_reader *r) -> mpc_int32_t { return (mpc_int32_t)((Musepack *)r->data)->at_; };
    r_.get_size = [](mpc_reader *r) -> mpc_int32_t { return (mpc_int32_t)std::min<int64_t>(INT32_MAX, ((Musepack *)r->data)->file_->size()); };
    r_.canseek = [](mpc_reader *) -> mpc_bool_t { return MPC_TRUE; };
    d_ = mpc_demux_init(&r_);
    if (!d_) return AK_ERR_FORMAT;
    mpc_streaminfo i;
    mpc_demux_get_info(d_, &i);
    strcpy(info.format, "mpc");
    info.rate = info.out_rate = (int)i.sample_freq;
    info.channels = (int)i.channels;
    info.subsongs = 1;
    if (info.rate < 1 || info.channels < 1 || info.channels > 2) return AK_ERR_FORMAT;
    setLength(std::max<int64_t>(0, mpc_streaminfo_get_length_samples(&i)));
    info.bitrate_kbps = info.duration > 0 ? (int)(file_->size() * 8 / info.duration / 1000 + 0.5) : 0;
    return 0;
  }

protected:
  int64_t locate(int64_t frame) override { return mpc_demux_seek_sample(d_, (mpc_uint64_t)frame) == MPC_STATUS_OK ? frame : INT64_MIN; }
  int pull(std::vector<double> &out) override {
    MPC_SAMPLE_FORMAT b[MPC_DECODER_BUFFER_LENGTH];
    mpc_frame_info i;
    i.buffer = b;
    for (;;) {
      if (mpc_demux_decode(d_, &i) != MPC_STATUS_OK || i.bits == -1) return AK_EOF;
      if (i.samples) break;
    }
    std::vector<double> v(b, b + (size_t)i.samples * info.channels);
    mixdown(v.data(), (int)i.samples, info.channels, wavRoles(info.channels), out);
    return 1;
  }

private:
  std::unique_ptr<File> file_;
  mpc_reader r_{};
  mpc_demux *d_ = nullptr;
  int64_t at_ = 0;
};
AkSource *openMusepack(std::unique_ptr<File> &file, int *error) { return make<Musepack>(file, error); }
