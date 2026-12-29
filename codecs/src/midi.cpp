#include "source.h"
#include <algorithm>
#define TSF_IMPLEMENTATION
#include "tsf/tsf.h"
#define TML_IMPLEMENTATION
#include "tsf/tml.h"

static const int RATE = 48000;
struct MidiSource : AkSource {
  tsf *synth = nullptr;
  tml_message *song = nullptr, *next = nullptr;
  double ms = 0;
  std::vector<float> buf;
  ~MidiSource() override {
    if (synth) tsf_close(synth);
    if (song) tml_free(song);
  }
  void apply(tml_message *m) {
    switch (m->type) {
    case TML_PROGRAM_CHANGE: tsf_channel_set_presetnumber(synth, m->channel, m->program, m->channel == 9); break;
    case TML_NOTE_ON: tsf_channel_note_on(synth, m->channel, m->key, m->velocity / 127.0f); break;
    case TML_NOTE_OFF: tsf_channel_note_off(synth, m->channel, m->key); break;
    case TML_PITCH_BEND: tsf_channel_set_pitchwheel(synth, m->channel, m->pitch_bend); break;
    case TML_CONTROL_CHANGE: tsf_channel_midi_control(synth, m->channel, m->control, m->control_value); break;
    }
  }
  int read(double *out, int frames) override {
    int done = 0;
    while (done < frames) {
      if (ms >= info.duration * 1000) break;
      const int n = std::min(64, frames - done);
      for (; next && ms >= next->time; next = next->next) apply(next);
      buf.assign((size_t)n * 2, 0);
      tsf_render_float(synth, buf.data(), n, 0);
      for (int i = 0; i < n * 2; i++) out[(size_t)done * 2 + i] = buf[i];
      done += n;
      ms += n * 1000.0 / RATE;
    }
    position = ms / 1000;
    return done;
  }
  void restart() {
    tsf_reset(synth);
    tsf_channel_set_bank_preset(synth, 9, 128, 0);
    next = song;
  }
  int seek(double s) override {
    restart();
    // Ноти до цього місця не граємо, лише інструменти й регулятори.
    for (; next && next->time < s * 1000; next = next->next)
      if (next->type != TML_NOTE_ON) apply(next);
    ms = s * 1000;
    position = s;
    return 0;
  }
};

AkSource *openMidi(std::vector<uint8_t> data, const char *soundfont, int *error) {
  auto s = std::make_unique<MidiSource>();
  // RMID: MIDI всередині RIFF.
  size_t at = 0;
  for (size_t i = 0; i + 4 < std::min<size_t>(data.size(), 256); i++)
    if (!memcmp(&data[i], "MThd", 4)) {
      at = i;
      break;
    }
  s->song = data.size() > at ? tml_load_memory(data.data() + at, (int)(data.size() - at)) : nullptr;
  if (!s->song) {
    *error = AK_ERR_FORMAT;
    return nullptr;
  }
  if (soundfont && *soundfont)
    if (auto f = File::open(soundfont)) {
      auto sf = f->all(1ll << 30);
      if (!sf.empty()) s->synth = tsf_load_memory(sf.data(), (int)sf.size());
    }
  unsigned length = 0;
  tml_get_info(s->song, nullptr, nullptr, nullptr, nullptr, &length);
  s->info.duration = length / 1000.0 + 2;
  if (!s->synth) {
    *error = AK_ERR_SOUNDFONT;
    return nullptr;
  }
  tsf_set_output(s->synth, TSF_STEREO_INTERLEAVED, RATE, -6);
  tsf_set_max_voices(s->synth, 256);
  s->restart();
  strcpy(s->info.format, "midi");
  s->info.rate = s->info.out_rate = RATE;
  s->info.channels = 2;
  s->info.lossless = 1;
  s->info.subsongs = 1;
  return s.release();
}
