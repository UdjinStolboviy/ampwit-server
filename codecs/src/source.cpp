#include "source.h"
#include <algorithm>
#include <cmath>

int PcmSource::read(double *out, int frames) {
  if (given_ >= limit_) return AK_EOF;
  frames = (int)std::min<int64_t>(frames, limit_ - given_);
  int done = 0;
  while (done < frames) {
    int64_t left = (int64_t)(ready_.size() - at_) / 2;
    if (left && discard_ > 0) {
      const int64_t n = std::min(left, discard_);
      at_ += (size_t)n * 2;
      discard_ -= n;
      left -= n;
    }
    if (!left) {
      ready_.clear();
      at_ = 0;
      const int r = stop ? 0 : pull(ready_);
      if (r > 0) continue;
      if (!done) return r;
      break;
    }
    const int n = (int)std::min<int64_t>(left, frames - done);
    memcpy(out + (size_t)done * 2, ready_.data() + at_, (size_t)n * 2 * sizeof(double));
    at_ += (size_t)n * 2;
    done += n;
  }
  given_ += done;
  position = given_ / (double)info.out_rate;
  return done;
}
int PcmSource::seek(double seconds) {
  if (info.duration > 0) seconds = std::min(seconds, info.duration);
  const int64_t frame = std::min(limit_, (int64_t)llround(std::max(0.0, seconds) * info.out_rate));
  const int64_t from = locate(frame);
  if (from == INT64_MIN) return -1;
  ready_.clear();
  at_ = 0;
  discard_ = std::max<int64_t>(0, frame - from);
  given_ = std::max(frame, from);
  position = given_ / (double)info.out_rate;
  return 0;
}

// ── Канали ──────────────────────────────────────────────────────────────────

const char *wavRoles(int n) {
  static const char *r[] = {"C", "LR", "LRC", "LRlr", "LRClr", "LRCElr", "LRCEmlr", "LRCElrlr"};
  return n >= 1 && n <= 8 ? r[n - 1] : "LR";
}
const char *vorbisRoles(int n) {
  static const char *r[] = {"C", "LR", "LCR", "LRlr", "LCRlr", "LCRlrE", "LCRlrmE", "LCRlrlrE"};
  return n >= 1 && n <= 8 ? r[n - 1] : "LR";
}
const char *aacRoles(int n) {
  static const char *r[] = {"C", "LR", "CLR", "CLRm", "CLRlr", "CLRlrE", "CLRlrmE", "CLRlrlrE"};
  return n >= 1 && n <= 8 ? r[n - 1] : "LR";
}
void mixdown(const double *in, int frames, int ch, const char *roles, std::vector<double> &out) {
  const size_t base = out.size();
  out.resize(base + (size_t)frames * 2);
  double *w = out.data() + base;
  if (ch == 1) {
    for (int i = 0; i < frames; i++) *w++ = in[i], *w++ = in[i];
    return;
  }
  if (ch == 2) {
    memcpy(w, in, (size_t)frames * 2 * sizeof(double));
    return;
  }
  // ITU-R BS.775: центр і боки — −3 дБ; сума не перевищує одиниці.
  std::vector<double> l(ch), r(ch);
  double sum = 0;
  const size_t known = strlen(roles);
  for (int c = 0; c < ch; c++) {
    const char k = (size_t)c < known ? roles[c] : 'E';
    l[c] = k == 'L' ? 1 : k == 'C' || k == 'l' ? M_SQRT1_2 : k == 'm' ? 0.5 : 0;
    r[c] = k == 'R' ? 1 : k == 'C' || k == 'r' ? M_SQRT1_2 : k == 'm' ? 0.5 : 0;
    sum += l[c];
  }
  if (sum < 1) sum = 1;
  for (int c = 0; c < ch; c++) l[c] /= sum, r[c] /= sum;
  for (int i = 0; i < frames; i++, in += ch) {
    double a = 0, b = 0;
    for (int c = 0; c < ch; c++) a += in[c] * l[c], b += in[c] * r[c];
    *w++ = a;
    *w++ = b;
  }
}

// ── Контейнер + декодер ─────────────────────────────────────────────────────

std::unique_ptr<Decoder> makeDecoder(const Demux &d) {
  if (d.codec == "pcm") return pcmDecoder(d);
  if (d.codec == "flac") return flacDecoder(d.config);
  if (d.codec == "alac") return alacDecoder(d.config);
  if (d.codec == "vorbis") return vorbisDecoder(d.config);
  if (d.codec == "opus") return opusDecoder(d.config);
  if (d.codec == "mpeg") return mpegDecoder();
  if (d.codec == "aac" || d.codec == "ac3" || d.codec == "eac3") return systemDecoder(d);
  return adpcmDecoder(d);
}
int PacketSource::open(std::unique_ptr<File> file, std::unique_ptr<Demux> demux, const char *format) {
  file_ = std::move(file);
  demux_ = std::move(demux);
  if (demux_->channels > 64) return AK_ERR_FORMAT;
  decoder_ = makeDecoder(*demux_);
  if (!decoder_) return AK_ERR_FORMAT;
  if (decoder_->probe) {
    for (int i = 0; i < 12 && raw_.empty() && demux_->next(packet_); i++) decoder_->decode(packet_.data.data(), packet_.data.size(), raw_);
    if (raw_.empty() || demux_->seek(0) < 0) return AK_ERR_FORMAT;
    decoder_->flush();
  }
  if (!decoder_->rate) decoder_->rate = demux_->rate;
  if (!decoder_->channels) decoder_->channels = demux_->channels;
  if (decoder_->rate < 1 || decoder_->rate > 3000000 || decoder_->channels < 1 || demux_->rate < 1) return AK_ERR_FORMAT;
  // HE-AAC: контейнер часом рахує на половинній частоті.
  ratio_ = decoder_->rate == demux_->rate * 2 ? 2 : 1;
  snprintf(info.format, sizeof info.format, "%s", format);
  info.rate = info.out_rate = decoder_->rate;
  info.channels = decoder_->channels;
  info.lossless = decoder_->lossless;
  info.bits = info.lossless ? decoder_->bits ? decoder_->bits : demux_->bits : 0;
  info.subsongs = 1;
  if (demux_->frames >= 0) setLength(demux_->frames * ratio_);
  else info.duration = demux_->about / (double)demux_->rate;
  const int64_t bytes = demux_->bytes > 0 ? std::min(demux_->bytes, file_->size()) : file_->size();
  info.bitrate_kbps = info.duration > 0 ? (int)(bytes * 8 / info.duration / 1000 + 0.5) : 0;
  discard_ = demux_->skip * ratio_;
  return 0;
}
int PacketSource::pull(std::vector<double> &out) {
  raw_.clear();
  const int ch = decoder_->channels;
  for (int bad = 0; !stop;) {
    if (ended_) return AK_EOF;
    if (!demux_->next(packet_)) {
      ended_ = true;
      decoder_->drain(raw_);
    } else if (!decoder_->decode(packet_.data.data(), packet_.data.size(), raw_)) {
      if (decoder_->refuses) return AK_ERR_FORMAT;
      // Зіпсований пакет — тиша тієї самої довжини: час не збивається.
      if (++bad > 500) return AK_ERR;
      raw_.resize((size_t)std::max(0, std::min(packet_.frames * ratio_, 1 << 20)) * ch);
    }
    if (packet_.tail && !ended_) raw_.resize(raw_.size() - std::min(raw_.size(), (size_t)packet_.tail * ch));
    const int frames = (int)(raw_.size() / ch);
    if (!frames) continue;
    mixdown(raw_.data(), frames, ch, decoder_->roles ? decoder_->roles : wavRoles(ch), out);
    return 1;
  }
  return AK_EOF;
}
int64_t PacketSource::locate(int64_t frame) {
  const int64_t want = frame / ratio_ + demux_->skip;
  const int64_t got = demux_->seek(std::max<int64_t>(0, want - decoder_->preroll));
  if (got < 0) return INT64_MIN;
  decoder_->flush();
  ended_ = false;
  return (got - demux_->skip) * ratio_;
}

// ── C-інтерфейс ─────────────────────────────────────────────────────────────

int64_t afterId3(File &f) {
  int64_t at = 0;
  uint8_t h[10];
  while (f.readAt(at, h, 10) && !memcmp(h, "ID3", 3) && h[3] < 0xFF && !((h[6] | h[7] | h[8] | h[9]) & 0x80)) at += 10 + ((int64_t)h[6] << 21 | h[7] << 14 | h[8] << 7 | h[9]) + (h[5] & 0x10 ? 10 : 0);
  return at;
}

static AkSource *openFile(std::unique_ptr<File> &file, const std::string &ext, const AkOptions &o, int *e) {
  const int64_t at = afterId3(*file);
  uint8_t h[16] = {};
  file->readSome(at, h, 16);
  std::unique_ptr<Demux> d;
  const char *format = "";
  if (is(h, "wvpk")) return openWavpack(file, e);
  if (is(h, "MAC ") || is(h, "MACF")) return openApe(file, e);
  if (is(h, "TTA1")) return openTta(file, e);
  if (is(h, "MPCK") || (!memcmp(h, "MP+", 3))) return openMusepack(file, e);
  if (is(h, "DSD ") || is(h, "FRM8")) return openDsd(file, o.dsd, e);
  if (is(h, "fLaC")) d = flacDemux(*file), format = "flac";
  else if (is(h, "RIFF") || is(h, "RF64") || is(h, "BW64") || is(h, "riff")) d = wavDemux(*file), format = "wav";
  else if (is(h, "FORM")) d = aiffDemux(*file), format = "aiff";
  else if (is(h, ".snd")) d = auDemux(*file), format = "au";
  else if (is(h, "caff")) d = cafDemux(*file), format = "caf";
  else if (is(h, "OggS")) d = oggDemux(*file), format = "ogg";
  else if (be32(h) == 0x1A45DFA3) d = matroskaDemux(*file), format = "ogg";
  else if (is(h + 4, "ftyp") || is(h + 4, "moov") || is(h + 4, "mdat") || is(h + 4, "wide") || is(h + 4, "free") || is(h + 4, "skip")) {
    bool drm = false;
    d = mp4Demux(*file, &drm);
    if (drm) return *e = AK_ERR_DRM, nullptr;
    format = "aac";
  } else if (h[0] == 0x0B && h[1] == 0x77) d = ac3Demux(*file), format = "ac3";
  else if (h[0] == 0xFF && (h[1] & 0xF6) == 0xF0) d = adtsDemux(*file), format = "aac";
  // Решта сигнатур — чужі формати: шукати в них кадри MP3 означало б грати шум.
  else if (h[0] == 0xFF || at > 0 || ext == "mp3" || ext == "mp2" || ext == "mp1" || ext == "mpga") d = mpegDemux(*file), format = "mp3";
  if (!d) return *e = AK_ERR_FORMAT, nullptr;
  if (d->codec == "mpeg") format = d->block == 3 ? "mp3" : "mp2";
  else if (d->codec == "vorbis") format = "ogg";
  else if (d->codec == "ac3" || d->codec == "eac3") format = "ac3";
  else if (d->codec == "pcm") format = is(h, "caff") || is(h, "FORM") || is(h, ".snd") ? format : "wav";
  else format = d->codec == "ima" || d->codec == "ms" || d->codec == "imaqt" ? "adpcm" : d->codec == "alaw" || d->codec == "mulaw" ? "wav" : d->codec == "flac" ? "flac" : d->codec == "alac" ? "alac" : d->codec == "opus" ? "opus" : d->codec == "aac" ? "aac" : format;
  auto s = std::make_unique<PacketSource>();
  *e = s->open(std::move(file), std::move(d), format);
  return *e ? nullptr : s.release();
}

AkSource *ak_open(const char *path, const AkOptions *options, int *error) {
  AkOptions o{};
  if (options) o = *options;
  int ignored;
  int &e = error ? *error : ignored;
  e = 0;
  auto file = File::open(path);
  if (!file) return e = AK_ERR_OPEN, nullptr;
  const char *name = o.name && *o.name ? o.name : path;
  if (isSacd(*file)) return openSacd(file, o, &e);
  uint8_t h[12] = {};
  file->readSome(0, h, 12);
  if (is(h, "MThd") || (is(h, "RIFF") && is(h + 8, "RMID"))) return openMidi(file->all(16 << 20), o.soundfont, &e);
  if (AkSource *s = openSynth(*file, name, o.subsong)) return s;
  return openFile(file, extensionOf(path, name), o, &e);
}
void ak_info(const AkSource *s, AkInfo *out) { *out = s->info; }
int ak_read(AkSource *s, double *to, int frames) { return s->read(to, frames); }
int ak_seek(AkSource *s, double seconds) { return s->seek(seconds); }
double ak_position(const AkSource *s) { return s->position; }
void ak_close(AkSource *s) { delete s; }
void ak_interrupt(AkSource *s) { s->stop = true; }
void ak_free(void *p) { free(p); }
