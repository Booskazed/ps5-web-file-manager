/* Write and copy benchmark for the PS5 internal storage (/data).
 * Reads the USB source file named on the first line of /data/copybench.txt.
 * Each test writes one temporary file, /data/copybench.tmp, then deletes it.
 * Every timing includes fsync(), so the page cache cannot hide slow writes.
 * Results go to /data/copybench.log. */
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

#define LOG_PATH "/data/copybench.log"
#define CFG_PATH "/data/copybench.txt"
#define TMP_PATH "/data/copybench.tmp"
#define SIZE (6ULL << 30)
#define USB_START (20ULL << 30) /* past the regions the read benchmark used */
#define MIB (1024.0 * 1024.0)
#define MAX_SLOTS 8

static FILE *g_log;

static double
now_s(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static void
fill_random(char *buf, size_t size) {
  uint64_t x = 0x9e3779b97f4a7c15ULL;
  for(size_t i = 0; i + 8 <= size; i += 8) {
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    memcpy(buf + i, &x, 8);
  }
}

static int
write_all(int fd, const char *p, size_t n) {
  while(n) {
    ssize_t w = write(fd, p, n);
    if(w < 0 && errno == EINTR) continue;
    if(w <= 0) return w < 0 ? errno : EIO;
    p += w; n -= (size_t)w;
  }
  return 0;
}

static int
read_full(int fd, char *p, size_t n, uint64_t off) {
  size_t got = 0;
  while(got < n) {
    ssize_t r = pread(fd, p + got, n - got, (off_t)(off + got));
    if(r < 0 && errno == EINTR) continue;
    if(r <= 0) return r < 0 ? errno : EIO;
    got += (size_t)r;
  }
  return 0;
}

static void
report(const char *name, uint64_t bytes, double t_data, double t_total, int err) {
  fprintf(g_log, "  %-34s %5.0f MiB/s  (%.2f GiB in %.1f s, fsync %.1f s)%s%s\n", name,
          t_total > 0 ? (double)bytes / MIB / t_total : 0.0, (double)bytes / (MIB * 1024.0),
          t_total, t_total - t_data, err ? "  error: " : "", err ? strerror(err) : "");
  fflush(g_log);
}

/* Pure write to /data. */
static void
bench_write(const char *name, size_t chunk) {
  char *buf = NULL;
  if(posix_memalign((void **)&buf, 4096, chunk)) { report(name, 0, 0, 0, ENOMEM); return; }
  fill_random(buf, chunk);
  int fd = open(TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if(fd < 0) { report(name, 0, 0, 0, errno); free(buf); return; }
  uint64_t done = 0;
  int err = 0;
  double t0 = now_s();
  while(done < SIZE && !err) {
    size_t n = SIZE - done < chunk ? (size_t)(SIZE - done) : chunk;
    buf[0] = (char)done; /* keep every block different */
    err = write_all(fd, buf, n);
    if(!err) done += n;
  }
  double t1 = now_s();
  if(!err && fsync(fd)) err = errno;
  double t2 = now_s();
  close(fd);
  unlink(TMP_PATH);
  free(buf);
  report(name, done, t1 - t0, t2 - t0, err);
}

/* Parallel writes to /data: `threads` writers, into one file (interleaved
 * chunks with pwrite) or into one file each (sequential). */
typedef struct {
  int fd;
  size_t chunk;
  int index, stride;
  uint64_t first, size;
  uint64_t bytes;
  int error;
  char *buf;
} pjob_t;

static void *
pwriter(void *arg) {
  pjob_t *j = arg;
  uint64_t chunks = (j->size + j->chunk - 1) / j->chunk;
  for(uint64_t c = (uint64_t)j->index; c < chunks && !j->error; c += (uint64_t)j->stride) {
    uint64_t off = c * j->chunk;
    size_t n = j->size - off < j->chunk ? (size_t)(j->size - off) : j->chunk;
    size_t put = 0;
    j->buf[0] = (char)c;
    while(put < n) {
      ssize_t w = pwrite(j->fd, j->buf + put, n - put, (off_t)(j->first + off + put));
      if(w < 0 && errno == EINTR) continue;
      if(w <= 0) { j->error = w < 0 ? errno : EIO; break; }
      put += (size_t)w;
    }
    j->bytes += put;
  }
  return NULL;
}

static void
bench_pwrite(const char *name, size_t chunk, int threads, int separate) {
  pjob_t jobs[MAX_SLOTS];
  pthread_t th[MAX_SLOTS];
  int started[MAX_SLOTS] = {0};
  char path[MAX_SLOTS][64];
  memset(jobs, 0, sizeof(jobs));
  for(int i = 0; i < MAX_SLOTS; i++) jobs[i].fd = -1;
  int shared = -1, err = 0;
  if(!separate && (shared = open(TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644)) < 0) {
    report(name, 0, 0, 0, errno);
    return;
  }
  for(int i = 0; i < threads; i++) {
    snprintf(path[i], sizeof(path[i]), "%s.%d", TMP_PATH, i);
    jobs[i].chunk = chunk;
    if(posix_memalign((void **)&jobs[i].buf, 4096, chunk)) { err = ENOMEM; break; }
    fill_random(jobs[i].buf, chunk);
    if(separate) {
      jobs[i].fd = open(path[i], O_WRONLY | O_CREAT | O_TRUNC, 0644);
      if(jobs[i].fd < 0) { err = errno; break; }
      jobs[i].index = 0; jobs[i].stride = 1; jobs[i].size = SIZE / (uint64_t)threads;
    } else {
      jobs[i].fd = shared;
      jobs[i].index = i; jobs[i].stride = threads; jobs[i].size = SIZE;
    }
  }
  double t0 = now_s(), t1 = t0;
  if(!err) {
    for(int i = 0; i < threads; i++)
      started[i] = pthread_create(&th[i], NULL, pwriter, &jobs[i]) == 0;
  }
  uint64_t done = 0;
  for(int i = 0; i < threads; i++) {
    if(started[i]) pthread_join(th[i], NULL);
    else if(!err) err = EAGAIN;
    done += jobs[i].bytes;
    if(jobs[i].error) err = jobs[i].error;
  }
  t1 = now_s();
  if(separate) {
    for(int i = 0; i < threads; i++) {
      if(jobs[i].fd >= 0) { if(!err && fsync(jobs[i].fd)) err = errno; close(jobs[i].fd); }
      unlink(path[i]);
    }
  } else {
    if(!err && fsync(shared)) err = errno;
    close(shared);
    unlink(TMP_PATH);
  }
  double t2 = now_s();
  for(int i = 0; i < threads; i++) free(jobs[i].buf);
  report(name, done, t1 - t0, t2 - t0, err);
}

/* Pure read from USB, same size as the other tests (reference). */
static void
bench_read(const char *name, const char *src, size_t chunk, uint64_t start) {
  char *buf = NULL;
  if(posix_memalign((void **)&buf, 4096, chunk)) { report(name, 0, 0, 0, ENOMEM); return; }
  int fd = open(src, O_RDONLY);
  if(fd < 0) { report(name, 0, 0, 0, errno); free(buf); return; }
  uint64_t done = 0;
  int err = 0;
  double t0 = now_s();
  while(done < SIZE && !err) {
    size_t n = SIZE - done < chunk ? (size_t)(SIZE - done) : chunk;
    err = read_full(fd, buf, n, start + done);
    if(!err) done += n;
  }
  double t1 = now_s();
  close(fd);
  free(buf);
  report(name, done, t1 - t0, t1 - t0, err);
}

/* Copy USB -> /data: one reader thread fills a ring of slots, this thread writes. */
typedef struct {
  int in;
  uint64_t start;
  size_t chunk;
  int nslots;
  char *slot[MAX_SLOTS];
  size_t len[MAX_SLOTS];
  int ready[MAX_SLOTS];
  int stop, done, error;
  pthread_mutex_t m;
  pthread_cond_t c;
} ring_t;

static void *
ring_reader(void *arg) {
  ring_t *r = arg;
  uint64_t off = 0;
  int tail = 0;
  while(off < SIZE) {
    pthread_mutex_lock(&r->m);
    while(r->ready[tail] && !r->stop) pthread_cond_wait(&r->c, &r->m);
    int stop = r->stop;
    pthread_mutex_unlock(&r->m);
    if(stop) break;
    size_t n = SIZE - off < r->chunk ? (size_t)(SIZE - off) : r->chunk;
    int err = read_full(r->in, r->slot[tail], n, r->start + off);
    pthread_mutex_lock(&r->m);
    if(err) { r->error = err; pthread_cond_broadcast(&r->c); pthread_mutex_unlock(&r->m); break; }
    r->len[tail] = n;
    r->ready[tail] = 1;
    pthread_cond_broadcast(&r->c);
    pthread_mutex_unlock(&r->m);
    off += n;
    tail = (tail + 1) % r->nslots;
  }
  pthread_mutex_lock(&r->m);
  r->done = 1;
  pthread_cond_broadcast(&r->c);
  pthread_mutex_unlock(&r->m);
  return NULL;
}

static void
bench_copy(const char *name, const char *src, size_t chunk, int nslots, uint64_t start) {
  ring_t r;
  memset(&r, 0, sizeof(r));
  r.chunk = chunk; r.nslots = nslots; r.start = start;
  for(int i = 0; i < nslots; i++)
    if(posix_memalign((void **)&r.slot[i], 4096, chunk)) { report(name, 0, 0, 0, ENOMEM); goto out; }
  if((r.in = open(src, O_RDONLY)) < 0) { report(name, 0, 0, 0, errno); goto out; }
  int out = open(TMP_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if(out < 0) { report(name, 0, 0, 0, errno); close(r.in); goto out; }
  pthread_mutex_init(&r.m, NULL);
  pthread_cond_init(&r.c, NULL);
  pthread_t th;
  double t0 = now_s();
  if(pthread_create(&th, NULL, ring_reader, &r)) {
    report(name, 0, 0, 0, EAGAIN);
    close(out); close(r.in); unlink(TMP_PATH);
    goto destroy;
  }
  uint64_t done = 0;
  int err = 0, head = 0;
  while(done < SIZE && !err) {
    pthread_mutex_lock(&r.m);
    while(!r.ready[head] && !r.error && !r.done) pthread_cond_wait(&r.c, &r.m);
    if(!r.ready[head]) { err = r.error ? r.error : EIO; pthread_mutex_unlock(&r.m); break; }
    size_t n = r.len[head];
    pthread_mutex_unlock(&r.m);
    err = write_all(out, r.slot[head], n);
    pthread_mutex_lock(&r.m);
    r.ready[head] = 0;
    pthread_cond_broadcast(&r.c);
    pthread_mutex_unlock(&r.m);
    if(!err) done += n;
    head = (head + 1) % nslots;
  }
  pthread_mutex_lock(&r.m);
  r.stop = 1;
  pthread_cond_broadcast(&r.c);
  pthread_mutex_unlock(&r.m);
  pthread_join(th, NULL);
  double t1 = now_s();
  if(!err && fsync(out)) err = errno;
  double t2 = now_s();
  close(out);
  close(r.in);
  unlink(TMP_PATH);
  report(name, done, t1 - t0, t2 - t0, err);
destroy:
  pthread_cond_destroy(&r.c);
  pthread_mutex_destroy(&r.m);
out:
  for(int i = 0; i < nslots; i++) free(r.slot[i]);
}

int
main(void) {
  char src[1024] = {0};
  if(!(g_log = fopen(LOG_PATH, "a"))) return 1;
  FILE *cfg = fopen(CFG_PATH, "r");
  if(!cfg || !fgets(src, sizeof(src), cfg)) {
    fprintf(g_log, "no source in %s\n", CFG_PATH);
    if(cfg) fclose(cfg);
    fclose(g_log);
    return 1;
  }
  fclose(cfg);
  src[strcspn(src, "\r\n")] = 0;
  struct stat st;
  if(stat(src, &st) || (uint64_t)st.st_size < USB_START + 4 * SIZE) {
    fprintf(g_log, "source missing or too small: %s\n", src);
    fclose(g_log);
    return 1;
  }
  fprintf(g_log, "=== copybench, %llu MiB per test, source %s ===\n",
          (unsigned long long)(SIZE >> 20), src);
  fflush(g_log);
  /* Round 1 (2026-12-06) measured write /data ~200 MiB/s, copy USB->/data
   * ~190-212 MiB/s. Round 2: can several writers beat ~200 MiB/s on /data? */
  bench_write("write /data 8M, 1 writer", 8u << 20);
  bench_pwrite("pwrite /data 8M, 2 threads, 1 file", 8u << 20, 2, 0);
  bench_pwrite("pwrite /data 8M, 4 threads, 1 file", 8u << 20, 4, 0);
  bench_pwrite("write /data 8M, 2 files at once", 8u << 20, 2, 1);
  bench_pwrite("write /data 8M, 4 files at once", 8u << 20, 4, 1);
  (void)bench_read;
  (void)bench_copy;
  fprintf(g_log, "=== done ===\n");
  fclose(g_log);
  return 0;
}
