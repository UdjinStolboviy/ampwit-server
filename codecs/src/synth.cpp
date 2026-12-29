/** Трекери (libopenmpt, BSD) і чиптюни (власні мікросхеми, `chip/`). */
#include "chip/chip.h"
#include <algorithm>
#include <libopenmpt/libopenmpt.h>
#include <zlib.h>

static const int SYNTH_RATE = 48000;

static std::vector<uint8_t> gunzip(std::vector<uint8_t> in) {
  if (in.size() < 18 || in[0] != 0x1f || in[1] != 0x8b) return in;
  z_stream z{};
  if (inflateInit2(&z, 31) != Z_OK) return {};
  std::vector<uint8_t> out;
  uint8_t buf[65536];
  z.next_in = in.data();
  z.avail_in = (uInt)in.size();
  int r;
  do {
    z.next_out = buf;
    z.avail_out = sizeof buf;
    r = inflate(&z, Z_NO_FLUSH);
    out.insert(out.end(), buf, buf + (sizeof buf - z.avail_out));
  } while (r == Z_OK && out.size() < (64u << 20));
  inflateEnd(&z);
  return r == Z_STREAM_END ? out : std::vector<uint8_t>{};
}

struct ModSource : AkSource {
  std::vector<uint8_t> data;
  openmpt_module *mod = nullptr;
  std::vector<float> buf;
  ~ModSource() override {
    if (mod) openmpt_module_destroy(mod);
  }
  int read(double *out, int frames) override {
    buf.resize((size_t)frames * 2);
    const size_t n = openmpt_module_read_interleaved_float_stereo(mod, SYNTH_RATE, frames, buf.data());
    for (size_t i = 0; i < n * 2; i++) out[i] = buf[i];
    position += n / (double)SYNTH_RATE;
    return (int)n;
  }
  int seek(double s) override {
    position = openmpt_module_set_position_seconds(mod, s);
    return 0;
  }
};
static void quiet(const char *, void *) {}

/** Чиптюн: довжина з файлу, інакше 2,5 хв — і 8 с згасання. */
struct ChipSource : AkSource {
  std::unique_ptr<Chip> chip;
  int track = 0;
  double fadeAt = 0, fade = 0;
  int read(double *out, int frames) override {
    if (position >= info.duration || chip->over()) return AK_EOF;
    frames = (int)std::min<double>(frames, std::ceil((info.duration - position) * info.rate));
    chip->render(out, frames);
    for (int i = 0; i < frames && fade > 0; i++) {
      const double t = position + i / (double)info.rate;
      if (t <= fadeAt) continue;
      const double g = std::max(0.0, 1 - (t - fadeAt) / fade);
      out[i * 2] *= g * g, out[i * 2 + 1] *= g * g;
    }
    position += frames / (double)info.rate;
    return frames;
  }
  int seek(double s) override {
    s = std::max(0.0, std::min(s, info.duration));
    if (s < position) {
      if (!chip->start(track)) return -1;
      position = 0;
    }
    // Мікросхеми не вміють стрибати: рахуємо звук до потрібного місця.
    std::vector<double> waste(8192);
    for (int64_t left = llround((s - position) * info.rate); left > 0 && !chip->over(); left -= 4096) {
      if (stop) return -1;
      chip->render(waste.data(), (int)std::min<int64_t>(left, 4096));
    }
    position = s;
    return 0;
  }
};
static double chipLength(const ChipAbout &a, double *fadeAt, double *fade) {
  *fadeAt = a.length > 0 && a.length <= 3600 ? a.length : 150;
  *fade = a.fade < 0 && a.length > 0 ? 0 : a.fade > 0 ? a.fade : 8;
  return *fadeAt + *fade;
}
static std::unique_ptr<Chip> openChip(File &file, const uint8_t *head, const std::string &ext, std::string *kind) {
  static const struct {
    const char *magic, *kind;
    std::unique_ptr<Chip> (*open)(Bytes);
  } KNOWN[] = {{"NESM", "nsf", openNsf}, {"NSFE", "nsfe", openNsf}, {"GBS\1", "gbs", openGbs}, {"SNES", "spc", openSpc}, {"Vgm ", "vgm", openVgm}, {"HESM", "hes", openHes}, {"ZXAY", "ay", openAy}, {"KSCC", "kss", openKss}, {"KSSX", "kss", openKss}, {"SAP\r", "sap", openSap}};
  Bytes data;
  uint8_t magic[4];
  memcpy(magic, head, 4);
  if (head[0] == 0x1F && head[1] == 0x8B && (ext == "vgz" || ext == "vgm" || ext.empty())) {
    data = gunzip(file.all(32 << 20));
    if (data.size() < 4) return nullptr;
    memcpy(magic, data.data(), 4);
  }
  for (auto &k : KNOWN)
    if (is(magic, k.magic)) {
      *kind = k.kind;
      return k.open(data.empty() ? file.all(32 << 20) : std::move(data));
    }
  return nullptr;
}

static bool isModule(const std::string &ext) {
  static const char *list[] = {"mod", "xm", "it", "s3m", "mptm", "mtm", "umx", "669", "amf", "ams", "dbm", "dmf", "dsm", "far", "gdm", "imf", "j2b", "mdl", "med", "mt2", "okt", "plm", "psm", "ptm", "stm", "ult", "stk", "nst", "m15", "ice", "itp", "ptm", "sfx", "sfx2", "symmod", "digi", "gmc", "ftm", "fmt", "rtm", "c67", "tcb", "gt2", "gtk", "etx", "xpk", "ppm", "mmcmp"};
  return std::any_of(std::begin(list), std::end(list), [&](const char *e) { return ext == e; });
}

AkSource *openSynth(File &file, const char *name, int subsong) {
  const std::string ext = extensionOf("", name);
  uint8_t head[4096] = {};
  const int n = (int)std::min<int64_t>(sizeof head, file.size());
  if (n < 4 || !file.readAt(0, head, n)) return nullptr;
  std::string kind;
  if (auto chip = openChip(file, head, ext, &kind)) {
    auto s = std::make_unique<ChipSource>();
    const int count = std::max(1, chip->count());
    s->track = std::min(std::max(0, subsong), count - 1);
    s->info.duration = chipLength(chip->about(s->track), &s->fadeAt, &s->fade);
    if (!chip->start(s->track)) return nullptr;
    snprintf(s->info.format, sizeof s->info.format, "%s", kind.c_str());
    s->info.rate = s->info.out_rate = chip->rate();
    s->info.channels = 2;
    s->info.lossless = 1;
    s->info.subsongs = count;
    s->chip = std::move(chip);
    return s.release();
  }
  // Модулі шукаємо за розширенням: частина форматів без сигнатури, і вгадування сплутало б їх із шумом.
  const int probe = openmpt_probe_file_header(OPENMPT_PROBE_FILE_HEADER_FLAGS_DEFAULT, head, n, file.size(), quiet, nullptr, nullptr, nullptr, nullptr, nullptr);
  if (!isModule(ext) && !(ext.empty() && probe == OPENMPT_PROBE_FILE_HEADER_RESULT_SUCCESS)) return nullptr;
  auto s = std::make_unique<ModSource>();
  s->data = file.all(64 << 20);
  if (s->data.empty()) return nullptr;
  s->mod = openmpt_module_create_from_memory2(s->data.data(), s->data.size(), quiet, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr);
  if (!s->mod) return nullptr;
  s->info.subsongs = std::max(1, (int)openmpt_module_get_num_subsongs(s->mod));
  if (subsong > 0 && subsong < s->info.subsongs) openmpt_module_select_subsong(s->mod, subsong);
  s->info.duration = openmpt_module_get_duration_seconds(s->mod);
  const char *type = openmpt_module_get_metadata(s->mod, "type");
  snprintf(s->info.format, sizeof s->info.format, "%s", type ? type : "mod");
  if (type) openmpt_free_string(type);
  s->info.rate = s->info.out_rate = SYNTH_RATE;
  s->info.channels = 2;
  s->info.lossless = 1;
  return s.release();
}

std::vector<NamedTrack> synthTracks(File &file, const char *name, std::string *title, std::string *artist) {
  std::vector<NamedTrack> out;
  std::unique_ptr<AkSource> s(openSynth(file, name, 0));
  if (!s) return out;
  if (auto *c = dynamic_cast<ChipSource *>(s.get())) {
    for (int t = 0; t < s->info.subsongs; t++) {
      const ChipAbout a = c->chip->about(t);
      double at, fade;
      out.push_back({a.title, a.author, 0, chipLength(a, &at, &fade)});
      if (!t) *title = a.game.empty() ? a.title : a.game, *artist = a.author;
    }
  } else if (auto *m = dynamic_cast<ModSource *>(s.get())) {
    const char *t = openmpt_module_get_metadata(m->mod, "title"), *a = openmpt_module_get_metadata(m->mod, "artist");
    *title = t ? t : "";
    *artist = a ? a : "";
    openmpt_free_string(t);
    openmpt_free_string(a);
    for (int k = 0; k < s->info.subsongs && s->info.subsongs > 1; k++) {
      const char *n = openmpt_module_get_subsong_name(m->mod, k);
      openmpt_module_select_subsong(m->mod, k);
      out.push_back({n ? n : "", *artist, 0, openmpt_module_get_duration_seconds(m->mod)});
      openmpt_free_string(n);
    }
  }
  return out;
}

const char *ak_versions(void) {
  static const std::string v = std::string("openmpt ") + openmpt_get_string("library_version") + ", opus 1.5.2, wavpack 5.8.1, mac 13.74, musepack r475, minimp3, ymfm";
  return v.c_str();
}
