/* Read-only USB read benchmark for the PS5.
 * Reads the files listed in /data/usb-readbench.txt (one path per line) with
 * several methods, each on its own 2 GiB region so no test reads cached data.
 * Results go to /data/usb-readbench.log. Nothing else is written. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_PATH "/data/usb-readbench.log"
#define CFG_PATH "/data/usb-readbench.txt"
#define REGION (2ULL << 30)
#define MIB (1024.0 * 1024.0)
#define MAX_THREADS 8

#ifndef O_DIRECT
#define O_DIRECT 0
#endif

static FILE *g_log;

static double
now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

typedef struct {
  int fd;
  uint64_t start, size;
  size_t chunk;
  int index, stride;
  uint64_t bytes;
  int error;
} job_t;

/* Thread `index` reads chunks index, index + stride, ... of the region. */
static void *
reader(void *arg) {
  job_t *j = arg;
  char *buf = NULL;
  if(posix_memalign((void **)&buf, 4096, j->chunk)) { j->error = ENOMEM; return NULL; }
  uint64_t chunks = (j->size + j->chunk - 1) / j->chunk;
  for(uint64_t c = (uint64_t)j->index; c < chunks; c += (uint64_t)j->stride) {
    uint64_t off = c * j->chunk;
    size_t want = j->size - off < j->chunk ? (size_t)(j->size - off) : j->chunk;
    size_t got = 0;
    while(got < want) {
      ssize_t n = pread(j->fd, buf + got, want - got, (off_t)(j->start + off + got));
      if(n < 0 && errno == EINTR) continue;
      if(n <= 0) { j->error = n < 0 ? errno : EIO; free(buf); return NULL; }
      got += (size_t)n;
    }
    j->bytes += got;
  }
  free(buf);
  return NULL;
}

typedef struct {
  const char *name;
  int flags;
  size_t chunk;
  int threads;
  int readahead;
} test_t;

static void
run(const char *path, const test_t *t, uint64_t start) {
  int fd = open(path, O_RDONLY | t->flags);
  if(fd < 0) {
    fprintf(g_log, "  %-26s open failed: %s\n", t->name, strerror(errno));
    fflush(g_log);
    return;
  }
#ifdef F_READAHEAD
  if(t->readahead) (void)fcntl(fd, F_READAHEAD, t->readahead);
#endif
  job_t jobs[MAX_THREADS];
  pthread_t th[MAX_THREADS];
  int started[MAX_THREADS] = {0};
  memset(jobs, 0, sizeof(jobs));
  double t0 = now_s();
  for(int i = 0; i < t->threads; i++) {
    jobs[i].fd = fd; jobs[i].start = start; jobs[i].size = REGION;
    jobs[i].chunk = t->chunk; jobs[i].index = i; jobs[i].stride = t->threads;
    started[i] = pthread_create(&th[i], NULL, reader, &jobs[i]) == 0;
    if(!started[i]) jobs[i].error = EAGAIN;
  }
  uint64_t total = 0;
  int err = 0;
  for(int i = 0; i < t->threads; i++) {
    if(started[i]) pthread_join(th[i], NULL);
    total += jobs[i].bytes;
    if(jobs[i].error) err = jobs[i].error;
  }
  double dt = now_s() - t0;
  close(fd);
  fprintf(g_log, "  %-26s %5.0f MiB/s  (%.2f GiB in %.1f s)%s%s\n", t->name,
          dt > 0 ? (double)total / MIB / dt : 0.0, (double)total / (MIB * 1024.0), dt,
          err ? "  error: " : "", err ? strerror(err) : "");
  fflush(g_log);
}

int
main(void) {
  static const test_t tests[] = {
    {"read 8M, 1 thread",        0,        8u << 20, 1, 0},
    {"read 1M, 1 thread",        0,        1u << 20, 1, 0},
    {"read 32M, 1 thread",       0,       32u << 20, 1, 0},
    {"read 8M, 2 threads",       0,        8u << 20, 2, 0},
    {"read 8M, 4 threads",       0,        8u << 20, 4, 0},
    {"read 1M, 4 threads",       0,        1u << 20, 4, 0},
    {"read 8M, readahead 16M",   0,        8u << 20, 1, 16 << 20},
    {"O_DIRECT 8M, 1 thread",    O_DIRECT, 8u << 20, 1, 0},
    {"O_DIRECT 8M, 4 threads",   O_DIRECT, 8u << 20, 4, 0},
  };
  const int count = (int)(sizeof(tests) / sizeof(tests[0]));
  char line[1024];

  if(!(g_log = fopen(LOG_PATH, "a"))) return 1;
  FILE *cfg = fopen(CFG_PATH, "r");
  if(!cfg) { fprintf(g_log, "no %s\n", CFG_PATH); fclose(g_log); return 1; }
  fprintf(g_log, "=== usb-readbench, region %llu MiB per test, O_DIRECT %s ===\n",
          (unsigned long long)(REGION >> 20), O_DIRECT ? "available" : "missing");
  fflush(g_log);
  while(fgets(line, sizeof(line), cfg)) {
    line[strcspn(line, "\r\n")] = 0;
    if(!line[0] || line[0] == '#') continue;
    struct stat st;
    if(stat(line, &st)) { fprintf(g_log, "%s: %s\n", line, strerror(errno)); fflush(g_log); continue; }
    if((uint64_t)st.st_size < REGION * (uint64_t)count) {
      fprintf(g_log, "%s: too small (%lld bytes)\n", line, (long long)st.st_size);
      fflush(g_log);
      continue;
    }
    fprintf(g_log, "%s (%.1f GiB)\n", line, (double)st.st_size / (MIB * 1024.0));
    fflush(g_log);
    for(int i = 0; i < count; i++) run(line, &tests[i], REGION * (uint64_t)i);
  }
  fclose(cfg);
  fprintf(g_log, "=== done ===\n");
  fclose(g_log);
  return 0;
}
