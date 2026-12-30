/*
 * Кодеки Ampwit: один C-інтерфейс до власних декодерів, контейнерів, тегів і емуляторів звукових мікросхем та до кількох бібліотек
 * з вільними ліцензіями (`LICENSES.md`).
 * Звук завжди виходить стерео у `double` (точно вміщає 32-бітні цілі й кадри DoP).
 * `path` — звичайний шлях або `fd:<номер>` (Android SAF); дескриптор лишається за тим, хто його відкрив.
 */
#pragma once
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define AK_API __attribute__((visibility("default")))

typedef struct AkSource AkSource;
/* Вихід DSD: перерахувати в PCM або загорнути в DoP (частота — DSD/16). */
enum { AK_DSD_PCM = 0, AK_DSD_DOP = 1 };
enum { AK_EOF = 0, AK_ERR = -1 };
enum { AK_ERR_OPEN = -1, AK_ERR_FORMAT = -2, AK_ERR_SOUNDFONT = -3, AK_ERR_DRM = -4, AK_ERR_NETWORK = -5, AK_ERR_REFUSED = -6 };

typedef struct {
  const char *name;      /* імʼя файлу з розширенням — для форматів без сигнатури; можна NULL */
  int dsd;               /* AK_DSD_* */
  int subsong;           /* доріжка SACD чи підпісня чиптюна, з 0 */
  const char *soundfont; /* .sf2 для MIDI */
} AkOptions;

typedef struct {
  char format[16]; /* flac, alac, dsf, mp3… — як у `domain/library` */
  int rate, channels, bits, bitrate_kbps;
  int lossless, dsd;
  int out_rate;    /* частота, яку віддає ak_read: рідна; для DSD → PCM — DSD/8, для DoP — DSD/16 */
  int subsongs;    /* скільки записів у файлі */
  double duration; /* секунд; 0 — невідомо чи нескінченно */
} AkInfo;

/* Файли не з диска: шлях `net:…` читає застосунок. Викликати один раз, до першого відкриття. */
typedef struct {
  /* Стан для читання або NULL; розмір — у `size`. */
  void *(*open)(const char *path, int64_t *size);
  /* Чекає на дані; менше за `n` — обрив чи скасування. З будь-якого потоку. */
  int (*read)(void *handle, int64_t at, void *to, int n);
  /* 1 — весь файл уже на пристрої: читати підряд можна не вагаючись. */
  int (*complete)(void *handle);
  void (*close)(void *handle);
} AkRemote;
AK_API void ak_set_remote(const AkRemote *);

AK_API AkSource *ak_open(const char *path, const AkOptions *options, int *error);
AK_API void ak_info(const AkSource *, AkInfo *out);
/* Повертає кількість кадрів, AK_EOF або AK_ERR (пошкоджений файл — звук іде далі, доки є що грати). */
AK_API int ak_read(AkSource *, double *interleaved, int frames);
/* З точністю до кадру. 0 — вийшло. */
AK_API int ak_seek(AkSource *, double seconds);
AK_API double ak_position(const AkSource *);
AK_API void ak_close(AkSource *);
/* Перервати читання з іншого потоку. */
AK_API void ak_interrupt(AkSource *);

/* Теги: JSON `{"title":"…","year":2020,"cover":"image/jpeg",…}`; рядок звільняє ak_free. NULL — не прочитано. */
AK_API char *ak_tags(const char *path, const char *name);
/* Обкладинка у файл. 1 — є, 0 — немає. */
AK_API int ak_cover(const char *path, const char *name, const char *out);
/* `pairs` — ключ, значення, …, NULL. Порожнє значення прибирає поле. cover: NULL — не чіпати, "" — прибрати, інакше шлях до JPEG/PNG. 0 — записано. */
AK_API int ak_tags_write(const char *path, const char *name, const char *const *pairs, const char *cover);
AK_API void ak_free(void *);

/* Перерахунок частоти (стерео, double). Один на весь плеєр: стик треків однієї частоти лишається без шва. */
typedef struct AkResampler AkResampler;
AK_API AkResampler *ak_resampler_new(int from, int to);
/* in == NULL — віддати хвіст. Повертає кадри. */
AK_API int ak_resampler_process(AkResampler *, const double *in, int in_frames, double *out, int out_frames);
AK_API void ak_resampler_reset(AkResampler *);
AK_API void ak_resampler_free(AkResampler *);

/* Для веб-плеєра: будь-який формат → `flac` (24 біти), `wav` або `opus` (160 кбіт/с); rate 0 — рідна, але не вища за 96 кГц. progress повертає 0, щоб спинити. */
typedef int (*AkProgress)(void *ctx, double done);
AK_API int ak_transcode(const char *path, const AkOptions *options, double start, double end, int rate, const char *out, const char *format, AkProgress progress, void *ctx);
AK_API const char *ak_versions(void);
#ifdef __cplusplus
}
#endif
