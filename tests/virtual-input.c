#include <sndfile.h>
#include <stdio.h>
#include <string.h>
static const unsigned char wav[] = {
    'R', 'I', 'F', 'F', 40,  0,   0,   0,   'W', 'A', 'V', 'E', 'f', 'm', 't', ' ',
    16,  0,   0,   0,   1,   0,   1,   0,   64,  31,  0,   0,   128, 62,  0,   0,
    2,   0,   16,  0,   'd', 'a', 't', 'a', 4,   0,   0,   0,   0,   0,   255, 127};

typedef struct {
  sf_count_t size, pos;
  int lengths, seeks, reads, tells;
} Source;

static sf_count_t length(void *p) {
  Source *s = p;
  s->lengths++;
  return s->size;
}

static sf_count_t tell(void *p) {
  Source *s = p;
  s->tells++;
  return s->pos;
}

static sf_count_t seek(sf_count_t delta, int whence, void *p) {
  Source *s = p;
  s->seeks++;
  sf_count_t base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? s->pos : s->size;
  if (delta < -base || delta > s->size - base) {
    return -1;
  }
  s->pos = base + delta;
  return s->pos;
}

static sf_count_t read_bytes(void *dst, sf_count_t n, void *p) {
  Source *s = p;
  s->reads++;
  if (n > s->size - s->pos) {
    n = s->size - s->pos;
  }
  memcpy(dst, wav + s->pos, n);
  s->pos += n;
  return n;
}

int main(void) {
  SF_VIRTUAL_IO io = {length, seek, read_bytes, NULL, tell};
  for (int i = 0; i < 3; i++) {
    Source s = {i == 1 ? 12 : sizeof wav, 0, 0, 0, 0, 0};
    SF_INFO info = {0};
    SNDFILE *f = sf_open_virtual(&io, SFM_READ, &info, &s);
    printf("open %d callbacks %d %d %d %d\n", f != NULL, s.lengths, s.seeks, s.reads,
           s.tells);
    if (!s.lengths || !s.reads) {
      return 1;
    }
    if (i == 1) {
      if (f) {
        return 2;
      }
      continue;
    }
    if (!f || sf_close(f)) {
      return 3;
    }
    printf("%lld %d %d %d %d %d\n", (long long)info.frames, info.samplerate,
           info.channels, info.format, info.sections, info.seekable);
    if (!s.seeks || !s.tells || info.frames != 2 || info.samplerate != 8000 ||
        info.channels != 1 || info.frames == SF_COUNT_MAX) {
      return 4;
    }
  }
  return 0;
}
