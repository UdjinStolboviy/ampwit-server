#pragma once
#include "codecs.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

// ── Байти й біти ────────────────────────────────────────────────────────────

inline uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
inline uint32_t be24(const uint8_t *p) { return (uint32_t)p[0] << 16 | p[1] << 8 | p[2]; }
inline uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
inline uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }
inline uint16_t le16(const uint8_t *p) { return (uint16_t)(p[1] << 8 | p[0]); }
inline uint32_t le32(const uint8_t *p) { return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]; }
inline uint64_t le64(const uint8_t *p) { return (uint64_t)le32(p + 4) << 32 | le32(p); }
inline bool is(const uint8_t *p, const char *four) { return !memcmp(p, four, 4); }
using Bytes = std::vector<uint8_t>;

/** Біти від старшого. За кінцем даних — нулі й `over()`. */
class Bits {
public:
  Bits(const uint8_t *p, size_t n) : p_(p), end_(n * 8) {}
  uint32_t get(int n) {
    if (n <= 0) return 0;
    if (n > 25) {
      const uint32_t high = get(n - 16);
      return high << 16 | get(16);
    }
    const uint32_t v = window() >> (32 - n);
    at_ += n;
    return v;
  }
  int32_t gets(int n) {
    if (n <= 0) return 0;
    const uint32_t v = get(n);
    return n == 32 ? (int32_t)v : (int32_t)(v << (32 - n)) >> (32 - n);
  }
  uint32_t peek(int n) { return n ? window() >> (32 - n) : 0; }
  bool bit() { return get(1); }
  /** Скільки нулів перед одиницею; одиницю зʼїдено. */
  int zeros() {
    int n = 0;
    while (at_ < end_) {
      const uint32_t w = window() & 0xFFFFFF80u;
      if (w) {
        const int z = __builtin_clz(w);
        at_ += z + 1;
        return n + z;
      }
      at_ += 25;
      n += 25;
    }
    return n;
  }
  void skip(size_t n) { at_ += n; }
  void align() { at_ = (at_ + 7) & ~(size_t)7; }
  size_t at() const { return at_; }
  size_t left() const { return at_ < end_ ? end_ - at_ : 0; }
  bool over() const { return at_ > end_; }

private:
  /** Щонайменше 25 справжніх бітів, решта — нулі. */
  uint32_t window() const {
    const size_t b = at_ >> 3, bytes = end_ >> 3;
    uint32_t w;
    if (b + 4 <= bytes) w = be32(p_ + b);
    else {
      w = 0;
      for (size_t i = 0; i < 4; i++) w = w << 8 | (b + i < bytes ? p_[b + i] : 0);
    }
    return w << (at_ & 7);
  }
  const uint8_t *p_;
  size_t at_ = 0, end_;
};

/** Файл за шляхом або дескриптором `fd:N` (дублікат: чужий дескриптор не закриваємо). */
class File {
public:
  static std::unique_ptr<File> open(const char *path, bool write = false);
  ~File();
  int64_t size() const { return size_; }
  /** Кожен далекий стрибок і зайвий мегабайт коштують часу: файл іще в мережі. */
  bool slow() const;
  /** Усе або нічого. */
  bool readAt(int64_t at, void *to, int n);
  /** Скільки є. */
  int readSome(int64_t at, void *to, int n);
  Bytes all(int64_t limit);
  Bytes part(int64_t at, int64_t n, int64_t limit = 256 << 20);
  /** Замінити `old` байтів на місці `at` на `with`; решту файлу зсунути. */
  bool splice(int64_t at, int64_t old, const Bytes &with);
  bool writeAt(int64_t at, const void *from, size_t n);

private:
  int fill(int64_t at, uint8_t *to, int n);
  int fd_ = -1;
  void *remote_ = nullptr;
  int64_t size_ = 0;
  // Послідовне читання — через невелике вікно.
  Bytes window_;
  int64_t windowAt_ = -1;
};

// ── Джерела звуку ───────────────────────────────────────────────────────────

struct AkSource {
  AkInfo info{};
  std::atomic<bool> stop{false};
  double position = 0;
  virtual ~AkSource() = default;
  virtual int read(double *out, int frames) = 0;
  virtual int seek(double seconds) = 0;
};

/** Спільне для записів: рахунок кадрів, точна перемотка, відрізання хвоста. */
class PcmSource : public AkSource {
public:
  int read(double *out, int frames) override;
  int seek(double seconds) override;

protected:
  /** Дописує стерео. 1 — є рух, 0 — кінець, −1 — далі ніяк. */
  virtual int pull(std::vector<double> &out) = 0;
  /** Стати не пізніше кадру `frame`; повертає, з якого кадру піде звук, або INT64_MIN. */
  virtual int64_t locate(int64_t frame) = 0;
  /** Скільки кадрів має запис. */
  int64_t limit_ = INT64_MAX;
  /** Скільки перших кадрів відкинути: розгін кодувальника. */
  int64_t discard_ = 0;
  void setLength(int64_t frames) {
    limit_ = frames;
    info.duration = info.out_rate ? frames / (double)info.out_rate : 0;
  }

private:
  int64_t given_ = 0;
  std::vector<double> ready_;
  size_t at_ = 0;
};

/** Ролі каналів: L R C, E — низькі, l r — бічні чи задні, m — задній посередині. */
const char *wavRoles(int channels);
const char *vorbisRoles(int channels);
const char *aacRoles(int channels);
/** Багатоканальне → стерео; моно й стерео — без множення. */
void mixdown(const double *in, int frames, int channels, const char *roles, std::vector<double> &out);

struct Packet {
  /** Скільки відліків у кінці — доповнення кодувальника. */
  int tail = 0;
  Bytes data;
  /** Перший кадр; −1 — одразу після попереднього. */
  int64_t pts = -1;
  int frames = 0;
};
/** Контейнер: пакети одного запису. Час — у кадрах частоти `rate`, разом із розгоном `skip`. */
struct Demux {
  std::string codec;
  Bytes config;
  int rate = 0, channels = 0, bits = 0, block = 0;
  /** PCM: порядок байтів, дробові, беззнакові. */
  bool big = false, real = false, plain = false;
  /** frames — точна довжина (−1 — невідома), about — приблизна. */
  int64_t frames = -1, about = 0, skip = 0, bytes = 0;
  virtual ~Demux() = default;
  virtual bool next(Packet &p) = 0;
  /** Стати на пакет, що починається не пізніше `frame`; повертає його перший кадр. */
  virtual int64_t seek(int64_t frame) = 0;
};
struct Decoder {
  int rate = 0, channels = 0, bits = 0;
  bool lossless = false;
  const char *roles = nullptr;
  /** Скільки кадрів розгону треба після перемотки. */
  int preroll = 0;
  /** Частоту й канали видно лише після першого пакета. */
  bool probe = false;
  /** Довжину знаємо, а звуку не дамо: такого різновиду не вміємо. */
  bool refuses = false;
  virtual ~Decoder() = default;
  /** Дописує кадри `channels` каналів почергово; false — пакет зіпсовано. */
  virtual bool decode(const uint8_t *p, size_t n, std::vector<double> &out) = 0;
  virtual void drain(std::vector<double> &) {}
  virtual void flush() {}
};
std::unique_ptr<Decoder> flacDecoder(const Bytes &streaminfo);
/** Довжина кадру FLAC у відліках за заголовком; 0 — не заголовок. */
int flacFrame(const uint8_t *p, size_t n, int *headerBytes = nullptr, int64_t *first = nullptr, bool *variable = nullptr);
std::unique_ptr<Decoder> alacDecoder(const Bytes &cookie);
std::unique_ptr<Decoder> pcmDecoder(const Demux &d);
std::unique_ptr<Decoder> adpcmDecoder(const Demux &d);
std::unique_ptr<Decoder> vorbisDecoder(const Bytes &headers);
/** Тривалості пакетів Vorbis — за режимом у першому байті. */
struct VorbisSizes {
  int small = 0, large = 0, modeBits = 0, last = 0;
  std::vector<bool> isLarge;
  bool parse(const Bytes &headers);
  int frames(const uint8_t *p, size_t n);
};
std::unique_ptr<Decoder> opusDecoder(const Bytes &head);
int opusFrames(const uint8_t *p, size_t n);
std::unique_ptr<Decoder> mpegDecoder();
/** Кодеки, які вже є в телефоні: AAC, AC-3. nullptr — телефон такого не вміє. */
std::unique_ptr<Decoder> systemDecoder(const Demux &d);
std::unique_ptr<Decoder> makeDecoder(const Demux &d);

/** Контейнер + декодер. */
class PacketSource : public PcmSource {
public:
  int open(std::unique_ptr<File> file, std::unique_ptr<Demux> demux, const char *format);

protected:
  int pull(std::vector<double> &out) override;
  int64_t locate(int64_t frame) override;

private:
  std::unique_ptr<File> file_;
  std::unique_ptr<Demux> demux_;
  std::unique_ptr<Decoder> decoder_;
  std::vector<double> raw_;
  Packet packet_;
  int ratio_ = 1;
  bool ended_ = false;
};

std::unique_ptr<Demux> wavDemux(File &f);
std::unique_ptr<Demux> aiffDemux(File &f);
std::unique_ptr<Demux> auDemux(File &f);
std::unique_ptr<Demux> cafDemux(File &f);
std::unique_ptr<Demux> flacDemux(File &f);
std::unique_ptr<Demux> oggDemux(File &f);
std::unique_ptr<Demux> matroskaDemux(File &f);
std::unique_ptr<Demux> mpegDemux(File &f);
std::unique_ptr<Demux> adtsDemux(File &f);
std::unique_ptr<Demux> ac3Demux(File &f);
/** `protectedByStore` — музика iTunes із захистом: декодувати її не можна. */
std::unique_ptr<Demux> mp4Demux(File &f, bool *protectedByStore);
/** Перший байт після ID3v2 (їх буває кілька). */
int64_t afterId3(File &f);

struct NamedTrack {
  std::string title, artist;
  double start, duration;
};
std::vector<NamedTrack> mp4Chapters(File &f);
struct MatroskaInfo {
  std::vector<std::pair<std::string, std::string>> tags;
  std::vector<NamedTrack> chapters;
  Bytes cover;
};
MatroskaInfo matroskaInfo(File &f);
std::vector<std::pair<std::string, std::string>> cafInfo(File &f);

AkSource *openTta(std::unique_ptr<File> &file, int *error);
AkSource *openWavpack(std::unique_ptr<File> &file, int *error);
AkSource *openApe(std::unique_ptr<File> &file, int *error);
AkSource *openMusepack(std::unique_ptr<File> &file, int *error);
AkSource *openDsd(std::unique_ptr<File> &file, int dsd, int *error);

/** Потік DSD: байти каналів почергово, старший біт перший. Далі — у PCM або в DoP. */
class DsdSource : public PcmSource {
protected:
  /** Наступні байти; false — кінець. */
  virtual bool bytes(Bytes &out) = 0;
  /** Стати не пізніше байта `at` (на канал); повертає, з якого підуть. */
  virtual int64_t seekBytes(int64_t at) = 0;
  int start(int rate, int channels, int64_t bytesPerChannel, int dsd, const char *format);
  int pull(std::vector<double> &out) override;
  int64_t locate(int64_t frame) override;

private:
  int channels_ = 2;
  bool dop_ = false, marker_ = false, tail_ = false;
  Bytes left_;
  std::vector<double> many_;
  std::vector<Bytes> history_;
};
/** Кадр DST → байти DSD почергово. */
class Dst {
public:
  Dst(int channels, int bytesPerChannel) : channels_(channels), bytes_(bytesPerChannel) {}
  bool decode(const uint8_t *p, size_t n, uint8_t *out);

private:
  int channels_, bytes_;
};

AkSource *openSacd(std::unique_ptr<File> &file, const AkOptions &o, int *error);
bool isSacd(File &file);
std::vector<NamedTrack> sacdTracks(File &file);
AkSource *openMidi(Bytes data, const char *soundfont, int *error);
/** Трекери й чиптюни. nullptr — не наш формат. */
AkSource *openSynth(File &file, const char *name, int subsong);
std::vector<NamedTrack> synthTracks(File &file, const char *name, std::string *title, std::string *artist);
std::string extensionOf(const char *path, const char *name);

/** Контрольна сума сторінки Ogg (саме поле суми — нулі). */
uint32_t oggCrc(const Bytes &page);
