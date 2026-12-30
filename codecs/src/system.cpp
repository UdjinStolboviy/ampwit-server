/** AAC, HE-AAC, AC-3 — декодером самого телефона: він там є завжди, а в застосунок не йде жоден рядок чужого коду. */
#include "source.h"
#include <algorithm>
#include <cmath>

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>

/** Дескриптор ES навколо AudioSpecificConfig — такого «печива» чекає AudioToolbox. */
static Bytes cookieOf(const Bytes &asc) {
  Bytes b = {3, 0, 0, 0, 0, 4, 0, 0x40, 0x15, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5, (uint8_t)asc.size()};
  b.insert(b.end(), asc.begin(), asc.end());
  const uint8_t tail[] = {6, 1, 2};
  b.insert(b.end(), tail, tail + 3);
  b[1] = (uint8_t)(b.size() - 2);
  b[6] = (uint8_t)(asc.size() + 15);
  return b;
}
class System : public Decoder {
public:
  ~System() override {
    if (c_) AudioConverterDispose(c_);
  }
  bool open(const Demux &d) {
    AudioStreamBasicDescription in{}, out{};
    in.mSampleRate = d.rate;
    in.mChannelsPerFrame = d.channels;
    Bytes cookie;
    if (d.codec == "aac") {
      if (d.config.size() < 2 || d.config.size() > 100) return false;
      Bytes asc = d.config;
      const int core = (asc[0] & 7) << 1 | asc[1] >> 7, ch = asc[1] >> 3 & 15;
      // Низька частота без позначки — майже завжди HE-AAC (позначка ховається в самому потоці). Кажемо декодерові про SBR прямо:
      // без нього в потоці той просто перерахує вдвічі. Моно — ще й PS.
      if (asc.size() < 4 && asc[0] >> 3 == 2 && core >= 6 && core <= 11 && ch) {
        const uint64_t v = (uint64_t)(ch == 1 ? 29 : 5) << 25 | (uint64_t)core << 21 | (uint64_t)ch << 17 | (uint64_t)(core - 3) << 13 | 2 << 8;
        asc = {(uint8_t)(v >> 22), (uint8_t)(v >> 14), (uint8_t)(v >> 6), (uint8_t)(v << 2)};
      }
      cookie = cookieOf(asc);
      AudioFormatInfo info{};
      info.mASBD.mFormatID = kAudioFormatMPEG4AAC;
      info.mMagicCookie = cookie.data();
      info.mMagicCookieSize = (UInt32)cookie.size();
      AudioFormatListItem list[8];
      UInt32 size = sizeof list;
      if (!AudioFormatGetProperty(kAudioFormatProperty_FormatList, sizeof info, &info, &size, list) && size >= sizeof list[0]) in = list[0].mASBD;
      else in.mFormatID = kAudioFormatMPEG4AAC, in.mFramesPerPacket = 1024;
      roles = aacRoles((int)in.mChannelsPerFrame);
    } else {
      in.mFormatID = d.codec == "ac3" ? kAudioFormatAC3 : kAudioFormatEnhancedAC3;
      in.mFramesPerPacket = 1536;
    }
    if (in.mSampleRate < 1 || !in.mChannelsPerFrame || in.mChannelsPerFrame > 8) return false;
    out.mFormatID = kAudioFormatLinearPCM;
    out.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    out.mSampleRate = in.mSampleRate;
    // Зведення AC-3 у стерео робить сам декодер — за коефіцієнтами запису.
    out.mChannelsPerFrame = d.codec == "aac" ? in.mChannelsPerFrame : std::min<UInt32>(2, in.mChannelsPerFrame);
    out.mBitsPerChannel = 32;
    out.mBytesPerFrame = out.mBytesPerPacket = 4 * out.mChannelsPerFrame;
    out.mFramesPerPacket = 1;
    if (AudioConverterNew(&in, &out, &c_)) return c_ = nullptr, false;
    if (!cookie.empty()) AudioConverterSetProperty(c_, kAudioConverterDecompressionMagicCookie, (UInt32)cookie.size(), cookie.data());
    UInt32 prime = kConverterPrimeMethod_None;
    AudioConverterSetProperty(c_, kAudioConverterPrimeMethod, sizeof prime, &prime);
    rate = (int)lround(out.mSampleRate);
    channels = (int)out.mChannelsPerFrame;
    inChannels_ = in.mChannelsPerFrame;
    preroll = (int)in.mFramesPerPacket * 4;
    return true;
  }
  void flush() override { AudioConverterReset(c_); }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    data_ = p;
    size_ = (UInt32)n;
    float pcm[4096 * 8];
    for (;;) {
      AudioBufferList list{1, {{(UInt32)channels, (UInt32)sizeof pcm, pcm}}};
      UInt32 frames = (UInt32)(sizeof pcm / 4 / channels);
      const OSStatus e = AudioConverterFillComplexBuffer(c_, feed, this, &frames, &list, nullptr);
      out.insert(out.end(), pcm, pcm + (size_t)frames * channels);
      if (e == EMPTY) return true;
      if (e || !frames) return data_ = nullptr, false;
    }
  }

private:
  static constexpr OSStatus EMPTY = 'more';
  static OSStatus feed(AudioConverterRef, UInt32 *packets, AudioBufferList *data, AudioStreamPacketDescription **about, void *self) {
    auto *s = (System *)self;
    if (!s->data_) return *packets = 0, EMPTY;
    data->mBuffers[0] = {s->inChannels_, s->size_, (void *)s->data_};
    s->desc_ = {0, 0, s->size_};
    if (about) *about = &s->desc_;
    *packets = 1;
    s->data_ = nullptr;
    return noErr;
  }
  AudioConverterRef c_ = nullptr;
  const uint8_t *data_ = nullptr;
  UInt32 size_ = 0, inChannels_ = 2;
  AudioStreamPacketDescription desc_{};
};
std::unique_ptr<Decoder> systemDecoder(const Demux &d) {
  auto s = std::make_unique<System>();
  return s->open(d) ? std::move(s) : nullptr;
}

#elif defined(__ANDROID__)
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

class System : public Decoder {
public:
  ~System() override {
    if (!c_) return;
    AMediaCodec_stop(c_);
    AMediaCodec_delete(c_);
  }
  bool open(const Demux &d) {
    probe = true;
    preroll = d.codec == "aac" ? 4096 : 3072;
    const char *mime = d.codec == "aac" ? "audio/mp4a-latm" : d.codec == "ac3" ? "audio/ac3" : "audio/eac3";
    c_ = AMediaCodec_createDecoderByType(mime);
    if (!c_) return false;
    AMediaFormat *f = AMediaFormat_new();
    AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, d.rate);
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, std::max(1, d.channels));
    AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 1 << 16);
    // Дробовий вихід, якщо декодер уміє; інакше 16 біт.
    AMediaFormat_setInt32(f, "pcm-encoding", 4);
    if (d.codec == "aac") AMediaFormat_setBuffer(f, "csd-0", (void *)d.config.data(), d.config.size());
    bool ok = AMediaCodec_configure(c_, f, nullptr, nullptr, 0) == AMEDIA_OK && AMediaCodec_start(c_) == AMEDIA_OK;
    AMediaFormat_delete(f);
    return ok;
  }
  void flush() override {
    AMediaCodec_flush(c_);
    time_ = 0;
  }
  bool decode(const uint8_t *p, size_t n, std::vector<double> &out) override {
    for (int tries = 0; tries < 200; tries++) {
      const ssize_t i = AMediaCodec_dequeueInputBuffer(c_, 5000);
      if (i >= 0) {
        size_t room = 0;
        uint8_t *to = AMediaCodec_getInputBuffer(c_, (size_t)i, &room);
        const bool fits = to && n <= room;
        if (fits) memcpy(to, p, n);
        const bool ok = AMediaCodec_queueInputBuffer(c_, (size_t)i, 0, fits ? n : 0, (uint64_t)time_, 0) == AMEDIA_OK;
        time_ += 20000;
        take(out, 0);
        return ok && fits;
      }
      if (i != AMEDIACODEC_INFO_TRY_AGAIN_LATER) return false;
      if (!take(out, 2000)) return false;
    }
    return false;
  }
  void drain(std::vector<double> &out) override {
    const ssize_t i = AMediaCodec_dequeueInputBuffer(c_, 100000);
    if (i < 0 || AMediaCodec_queueInputBuffer(c_, (size_t)i, 0, 0, (uint64_t)time_, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != AMEDIA_OK) return;
    ended_ = false;
    for (int k = 0; k < 100 && !ended_; k++)
      if (!take(out, 10000)) return;
  }

private:
  /** Забрати все готове. false — декодер зламався. */
  bool take(std::vector<double> &out, int64_t wait) {
    for (;;) {
      AMediaCodecBufferInfo info;
      const ssize_t i = AMediaCodec_dequeueOutputBuffer(c_, &info, wait);
      wait = 0;
      if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
        AMediaFormat *f = AMediaCodec_getOutputFormat(c_);
        int32_t hz = 0, ch = 0, enc = 2;
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &hz);
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &ch);
        AMediaFormat_getInt32(f, "pcm-encoding", &enc);
        AMediaFormat_delete(f);
        real_ = enc == 4;
        now_ = ch;
        if (!channels) rate = hz, channels = ch;
        continue;
      }
      if (i == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
      if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER) return true;
      if (i < 0) return false;
      size_t size = 0;
      const uint8_t *b = AMediaCodec_getOutputBuffer(c_, (size_t)i, &size);
      if (b && now_ > 0 && channels > 0) {
        const uint8_t *p = b + info.offset;
        const size_t width = real_ ? 4 : 2, frames = (size_t)info.size / width / now_;
        for (size_t k = 0; k < frames; k++)
          for (int c = 0; c < channels; c++) {
            const uint8_t *q = p + (k * now_ + std::min(c, now_ - 1)) * width;
            float f;
            if (real_) memcpy(&f, q, 4);
            out.push_back(real_ ? f : (int16_t)le16(q) / 32768.0);
          }
      }
      if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) ended_ = true;
      AMediaCodec_releaseOutputBuffer(c_, (size_t)i, false);
    }
  }
  AMediaCodec *c_ = nullptr;
  int64_t time_ = 0;
  int now_ = 0;
  bool real_ = false, ended_ = false;
};
std::unique_ptr<Decoder> systemDecoder(const Demux &d) {
  auto s = std::make_unique<System>();
  return s->open(d) ? std::move(s) : nullptr;
}
#elif defined(__wasi__)
/** Ampwit Server: AAC, AC-3 і E-AC-3 навмисно не декодуємо (патенти), але частоту, канали й довжину знаємо з контейнера. */
struct Silent : Decoder {
  Silent() { refuses = true; }
  bool decode(const uint8_t *, size_t, std::vector<double> &) override { return false; }
};
std::unique_ptr<Decoder> systemDecoder(const Demux &d) {
  auto s = std::make_unique<Silent>();
  s->rate = d.rate, s->channels = d.channels;
  return s;
}
#else
std::unique_ptr<Decoder> systemDecoder(const Demux &) { return nullptr; }
#endif
