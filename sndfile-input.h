#ifndef ZIRAN_AUDIO_SNDFILE_INPUT_H
#define ZIRAN_AUDIO_SNDFILE_INPUT_H
#include <stdint.h>
#include <stdlib.h>
#include <ziran_value.h>

typedef int64_t sf_count_t;
#define SF_COUNT_MAX INT64_MAX

enum { SFM_READ = 0x10 };

typedef struct {
  sf_count_t frames;
  int samplerate, channels, format, sections, seekable;
} SF_INFO;

typedef sf_count_t (*sf_vio_get_filelen)(void *);
typedef sf_count_t (*sf_vio_seek)(sf_count_t, int, void *);
typedef sf_count_t (*sf_vio_read)(void *, sf_count_t, void *);
typedef sf_count_t (*sf_vio_write)(const void *, sf_count_t, void *);
typedef sf_count_t (*sf_vio_tell)(void *);

typedef struct SF_VIRTUAL_IO {
  sf_vio_get_filelen get_filelen;
  sf_vio_seek seek;
  sf_vio_read read;
  sf_vio_write write;
  sf_vio_tell tell;
} SF_VIRTUAL_IO;

typedef struct SNDFILE_tag {
  SF_VIRTUAL_IO io;
  void *data;
  double id;
} SNDFILE;

/* The service calls back synchronously during open. Save the outer source
 * across recursive opens. Pointers never cross the service boundary. */
static SNDFILE *zsf_source;

static double zsf_field(zx_value a, int i) {
  return zxv_as_number(zxv_get(a, zxv_number(i)));
}

static zx_value zsf_io(zx_value op, zx_value low, zx_value high, zx_value origin) {
  SNDFILE *s = zsf_source;
  sf_count_t n =
      (sf_count_t)zxv_as_number(high) * 4294967296LL + (uint32_t)zxv_as_number(low);
  sf_count_t result;
  switch ((int)zxv_as_number(op)) {
  case 0:
    result = s->io.get_filelen(s->data);
    break;
  case 1:
    result = s->io.seek(n, (int)zxv_as_number(origin), s->data);
    break;
  case 2:
    result = s->io.tell(s->data);
    break;
  default: {
    if (n <= 0 || n > UINT32_MAX) {
      return zxv_undefined();
    }
    void *buf = malloc((size_t)n);
    if (!buf) {
      return zxv_undefined();
    }
    result = s->io.read(buf, n, s->data);
    zx_value bytes = result >= 0 && result <= n ? zxv_bytes_from(buf, (unsigned)result)
                                                : zxv_undefined();
    free(buf);
    return bytes;
  }
  }
  return zxv_list(zxv_number((uint32_t)result), zxv_number((int32_t)(result >> 32)));
}

static SNDFILE *sf_open_virtual(SF_VIRTUAL_IO *io, int mode, SF_INFO *info,
                                void *data) {
  if (!io || !info || mode != SFM_READ || !io->read || !io->seek || !io->tell ||
      !io->get_filelen) {
    return NULL;
  }
  SNDFILE *s = malloc(sizeof *s);
  if (!s) {
    return NULL;
  }
  s->io = *io;
  s->data = data;
  SNDFILE *outer = zsf_source;
  zsf_source = s;
  zx_value request = zxv_list(__zxv_literal_string("sfOpen"), zxv_callback(zsf_io),
                              zxv_number(info->format), zxv_number(info->samplerate),
                              zxv_number(info->channels));
  zx_value a = zxv_call1(zxv_value_service("audio"), request);
  zsf_source = outer;
  if (!zxv_is_array(a) || zxv_length(a) != 8) {
    free(s);
    return NULL;
  }
  s->id = zsf_field(a, 0);
  info->frames = (sf_count_t)zsf_field(a, 2) * 4294967296LL + (uint32_t)zsf_field(a, 1);
  info->samplerate = (int)zsf_field(a, 3);
  info->channels = (int)zsf_field(a, 4);
  info->format = (int)zsf_field(a, 5);
  info->sections = (int)zsf_field(a, 6);
  info->seekable = (int)zsf_field(a, 7);
  return s;
}

static int sf_close(SNDFILE *s) {
  if (!s) {
    return -1;
  }
  zx_value request = zxv_list(__zxv_literal_string("sfClose"), zxv_number(s->id));
  zx_value result = zxv_call1(zxv_value_service("audio"), request);
  free(s);
  return zxv_is_number(result) ? (int)zxv_as_number(result) : -1;
}
#endif
