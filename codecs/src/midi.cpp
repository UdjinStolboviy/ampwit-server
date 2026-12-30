/** Standard MIDI File (і RMID) через власний синтезатор SoundFont. */
#include "sf2.h"
#include <algorithm>
#include <cmath>

static const int RATE = 48000;
namespace {
struct Event {
  uint64_t tick;
  double at;
  uint8_t status, a, b;
  /** Для SysEx — де лежать байти. */
  uint32_t from, size;
};
/** Події всіх доріжок за часом; секунди пораховано. */
bool parse(const Bytes &d, std::vector<Event> &out, double &length) {
  size_t at = 0;
  // RMID: MIDI всередині RIFF.
  while (at + 14 <= d.size() && at < 256 && !is(&d[at], "MThd")) at++;
  if (at + 14 > d.size() || !is(&d[at], "MThd")) return false;
  const size_t head = be32(&d[at + 4]);
  const int type = be16(&d[at + 8]), division = be16(&d[at + 12]);
  if (head < 6 || head > d.size() || !division) return false;
  at += 8 + head;
  struct Tempo {
    uint64_t tick;
    double beat;
  };
  std::vector<Tempo> tempo;
  uint64_t offset = 0, last = 0;
  while (at + 8 <= d.size() && out.size() < 8u << 20) {
    const size_t n = std::min<size_t>(be32(&d[at + 4]), d.size() - at - 8), end = at + 8 + n;
    const bool track = is(&d[at], "MTrk");
    size_t i = at + 8;
    at = end;
    if (!track) continue;
    uint64_t tick = offset;
    uint8_t running = 0;
    auto number = [&] {
      uint32_t v = 0;
      for (int k = 0; k < 4 && i < end; k++) {
        const uint8_t b = d[i++];
        v = v << 7 | (b & 127);
        if (b < 128) break;
      }
      return v;
    };
    while (i < end) {
      tick += number();
      if (i >= end) break;
      uint8_t s = d[i];
      if (s >= 128) i++;
      else if (running) s = running;
      else break;
      if (s == 0xFF) {
        if (i >= end) break;
        const uint8_t kind = d[i++];
        const size_t m = number();
        if (m > end - i) break;
        if (kind == 0x51 && m >= 3 && be24(&d[i])) tempo.push_back({tick, be24(&d[i]) / 1e6});
        i += m;
        if (kind == 0x2F) break;
      } else if (s == 0xF0 || s == 0xF7) {
        const size_t m = number();
        if (m > end - i) break;
        if (s == 0xF0) out.push_back({tick, 0, s, 0, 0, (uint32_t)i, (uint32_t)m});
        i += m;
        running = 0;
      } else if (s > 0xF0) break;
      else {
        running = s;
        const int m = (s & 0xE0) == 0xC0 ? 1 : 2;
        if (i + (size_t)m > end) break;
        out.push_back({tick, 0, s, (uint8_t)(d[i] & 127), (uint8_t)(m > 1 ? d[i + 1] & 127 : 0), 0, 0});
        i += (size_t)m;
      }
    }
    last = std::max(last, tick);
    // Тип 2 — окремі пʼєси одна за одною.
    if (type == 2) offset = tick;
  }
  if (out.empty()) return false;
  std::stable_sort(out.begin(), out.end(), [](auto &a, auto &b) { return a.tick < b.tick; });
  std::stable_sort(tempo.begin(), tempo.end(), [](auto &a, auto &b) { return a.tick < b.tick; });
  // SMPTE: частки секунди, темп ні до чого.
  const bool smpte = division & 0x8000;
  const double fps = smpte ? 256 - (division >> 8) : 0, perTick = smpte ? 1 / ((fps == 29 ? 29.97 : std::max(1., fps)) * std::max(1, division & 255)) : 1. / division;
  uint64_t tick = 0;
  double time = 0, beat = smpte ? 1 : 0.5;
  size_t t = 0;
  auto until = [&](uint64_t to) {
    for (; !smpte && t < tempo.size() && tempo[t].tick <= to; t++) {
      time += (double)(tempo[t].tick - tick) * perTick * beat;
      tick = tempo[t].tick;
      beat = tempo[t].beat;
    }
    time += (double)(to - tick) * perTick * beat;
    tick = to;
    return time;
  };
  for (auto &e : out) e.at = until(e.tick);
  length = until(last);
  // Доба — межа здорового глузду для зіпсованого файлу.
  return length < 86400;
}

struct MidiSource : AkSource {
  Bytes data;
  std::vector<Event> events;
  std::unique_ptr<Synth> synth;
  size_t next = 0;
  int64_t frame = 0, total = 0;
  double block[Synth::BLOCK * 2];
  int ready = 0, given = 0;

  void apply(const Event &e) {
    const int ch = e.status & 15;
    switch (e.status >> 4) {
    case 8: synth->noteOff(ch, e.a); break;
    case 9: synth->noteOn(ch, e.a, e.b); break;
    case 10: synth->keyPressure(ch, e.a, e.b); break;
    case 11: synth->control(ch, e.a, e.b); break;
    case 12: synth->program(ch, e.a); break;
    case 13: synth->pressure(ch, e.a); break;
    case 14: synth->bend(ch, e.a | e.b << 7); break;
    case 15: synth->sysex(&data[e.from], e.size); break;
    }
  }
  int read(double *out, int frames) override {
    int done = 0;
    while (done < frames && frame < total) {
      if (given == ready) {
        // Нота — на свій кадр, а не на край блока.
        for (; next < events.size() && (int64_t)(events[next].at * RATE) <= frame; next++) apply(events[next]);
        const int64_t gap = next < events.size() ? (int64_t)(events[next].at * RATE) - frame : Synth::BLOCK;
        ready = (int)std::min<int64_t>({Synth::BLOCK, gap, total - frame});
        given = 0;
        synth->render(block, ready);
      }
      for (; given < ready && done < frames; given++, done++, frame++) {
        // Останні пів секунди — згасання: хвіст реверберації не обриваємо.
        const double g = 0.7 * std::min(1., (double)(total - frame) / (RATE / 2));
        out[done * 2] = block[given * 2] * g;
        out[done * 2 + 1] = block[given * 2 + 1] * g;
      }
    }
    position = (double)frame / RATE;
    return done;
  }
  int seek(double s) override {
    synth->reset();
    frame = std::clamp<int64_t>((int64_t)(s * RATE), 0, total);
    ready = given = 0;
    // Доходимо до цього місця мовчки: інструменти й регулятори. Ноти, що тут ще тривають, починаємо знову.
    std::map<int, uint8_t> down;
    for (next = 0; next < events.size() && (int64_t)(events[next].at * RATE) < frame; next++) {
      const Event &e = events[next];
      const int kind = e.status >> 4, id = (e.status & 15) << 7 | e.a;
      if (kind == 9 && e.b) down[id] = e.b;
      else if (kind == 8 || kind == 9) down.erase(id);
      else apply(e);
    }
    for (auto [id, vel] : down) synth->noteOn(id >> 7, id & 127, vel);
    position = (double)frame / RATE;
    return 0;
  }
};
} // namespace

AkSource *openMidi(Bytes data, const char *soundfont, int *error) {
  auto s = std::make_unique<MidiSource>();
  s->data = std::move(data);
  double length = 0;
  if (!parse(s->data, s->events, length)) {
    *error = AK_ERR_FORMAT;
    return nullptr;
  }
  auto font = std::make_unique<SoundFont>();
  auto f = soundfont && *soundfont ? File::open(soundfont) : nullptr;
  if (!f || !font->load(f->all(1ll << 30))) {
    *error = AK_ERR_SOUNDFONT;
    return nullptr;
  }
  s->synth = std::make_unique<Synth>(std::move(font), RATE);
  s->total = (int64_t)((length + 2) * RATE);
  s->info.duration = (double)s->total / RATE;
  strcpy(s->info.format, "midi");
  s->info.rate = s->info.out_rate = RATE;
  s->info.channels = 2;
  s->info.lossless = 1;
  s->info.subsongs = 1;
  return s.release();
}
