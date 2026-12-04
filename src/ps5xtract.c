/* ps5xtract: multi-threaded .7z extractor that runs on a jailbroken PS5.
 *
 * A .7z made by 7-Zip with several threads stores its LZMA2 data as
 * independent blocks: each one starts with a dictionary reset. Every block can
 * be decoded on its own thread and written straight to its place in the
 * output file. This handles one archive, one packed stream, one LZMA2 coder
 * and one output file (e.g. a game's .exfat image).
 *
 * The 7z header is read on the computer (ps5xtract.py), which writes a job
 * file with the stream's offset, sizes, LZMA2 property and CRC.
 *
 *   /data/ps5xtract/job.txt     what to do (key=value, see read_job)
 *   /data/ps5xtract/status.txt  progress, rewritten every second
 *   /data/ps5xtract/log.txt     log
 *   /data/ps5xtract/stop        create it to stop
 *
 * Next to the output, while extracting:
 *   <out>.ps5xtract-part      the output being written
 *   <out>.ps5xtract-progress  finished blocks, so a new run can resume
 *
 * Build: make (PS5, needs PS5_PAYLOAD_SDK) or make native (for testing).
 */

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __linux__
#include <sys/vfs.h>
#else
#include <sys/mount.h>
#endif
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "lzma/Lzma2Dec.h"

#define VERSION "1.0.0"
#define MAX_THREADS 16
#define IN_BUF (1 << 20)

#ifdef NATIVE
static char g_base[1024] = "/tmp/ps5xtract";
#else
static char g_base[1024] = "/data/ps5xtract";
#endif

/* ---------------------------------------------------------- utilities -- */

static double now(void) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  return tv.tv_sec + tv.tv_usec / 1e6;
}

static double thread_cpu(void) {
  struct timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void path_in_base(char *out, size_t n, const char *name) {
  snprintf(out, n, "%s/%s", g_base, name);
}

#ifndef NATIVE
typedef struct notify_request {
  char useless1[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);
#endif

static void notify(const char *fmt, ...) {
  char msg[1024];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
#ifdef NATIVE
  printf("[notify] %s\n", msg);
  fflush(stdout);
#else
  notify_request_t req;
  memset(&req, 0, sizeof req);
  snprintf(req.message, sizeof req.message, "%s", msg);
  sceKernelSendNotificationRequest(0, &req, sizeof req, 0);
#endif
}

static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;

static void logf_(const char *fmt, ...) {
  char msg[1024], path[1100];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  time_t t = time(NULL);
  struct tm tm;
  localtime_r(&t, &tm);
  pthread_mutex_lock(&g_log_mu);
  path_in_base(path, sizeof path, "log.txt");
  FILE *f = fopen(path, "a");
  if (f) {
    fprintf(f, "%02d:%02d:%02d %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, msg);
    fclose(f);
  }
#ifdef NATIVE
  printf("%02d:%02d:%02d %s\n", tm.tm_hour, tm.tm_min, tm.tm_sec, msg);
  fflush(stdout);
#endif
  pthread_mutex_unlock(&g_log_mu);
}

static void human(double n, char *out, size_t sz) {
  const char *u[] = {"B", "KB", "MB", "GB", "TB"};
  int i = 0;
  while (n >= 1024 && i < 4) {
    n /= 1024;
    i++;
  }
  snprintf(out, sz, i ? "%.1f %s" : "%.0f %s", n, u[i]);
}

/* -------------------------------------------------------------- crc32 -- */

static uint32_t crc_tab[8][256];

static void crc_init(void) {
  for (uint32_t i = 0; i < 256; i++) {
    uint32_t c = i;
    for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
    crc_tab[0][i] = c;
  }
  for (uint32_t i = 0; i < 256; i++)
    for (int s = 1; s < 8; s++)
      crc_tab[s][i] = (crc_tab[s - 1][i] >> 8) ^ crc_tab[0][crc_tab[s - 1][i] & 0xFF];
}

/* Standard CRC-32 (as in zlib and 7z), slicing-by-8. */
static uint32_t crc_update(uint32_t crc, const uint8_t *p, size_t n) {
  crc = ~crc;
  while (n && ((uintptr_t)p & 7)) {
    crc = crc_tab[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    n--;
  }
  while (n >= 8) {
    uint32_t a, b;
    memcpy(&a, p, 4);
    memcpy(&b, p + 4, 4);
    a ^= crc;
    crc = crc_tab[7][a & 0xFF] ^ crc_tab[6][(a >> 8) & 0xFF] ^ crc_tab[5][(a >> 16) & 0xFF] ^
          crc_tab[4][a >> 24] ^ crc_tab[3][b & 0xFF] ^ crc_tab[2][(b >> 8) & 0xFF] ^
          crc_tab[1][(b >> 16) & 0xFF] ^ crc_tab[0][b >> 24];
    p += 8;
    n -= 8;
  }
  while (n--) crc = crc_tab[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return ~crc;
}

/* crc32(A || B) from crc32(A), crc32(B) and len(B). Same method as zlib. */
static uint32_t gf2_times(const uint32_t *mat, uint32_t vec) {
  uint32_t sum = 0;
  for (; vec; vec >>= 1, mat++)
    if (vec & 1) sum ^= *mat;
  return sum;
}

static void gf2_square(uint32_t *sq, const uint32_t *mat) {
  for (int n = 0; n < 32; n++) sq[n] = gf2_times(mat, mat[n]);
}

static uint32_t crc_combine(uint32_t crc1, uint32_t crc2, uint64_t len2) {
  uint32_t even[32], odd[32];
  if (len2 == 0) return crc1;
  odd[0] = 0xEDB88320u;
  uint32_t row = 1;
  for (int n = 1; n < 32; n++) {
    odd[n] = row;
    row <<= 1;
  }
  gf2_square(even, odd);
  gf2_square(odd, even);
  do {
    gf2_square(even, odd);
    if (len2 & 1) crc1 = gf2_times(even, crc1);
    len2 >>= 1;
    if (!len2) break;
    gf2_square(odd, even);
    if (len2 & 1) crc1 = gf2_times(odd, crc1);
    len2 >>= 1;
  } while (len2);
  return crc1 ^ crc2;
}

/* ---------------------------------------------------------------- job -- */

static struct {
  char mode[16]; /* extract | bench */
  char archive[1024];
  char out[1024];
  uint64_t offset, packed, unpacked;
  int prop;
  int has_crc;
  uint32_t crc;
  int threads;
  char bench_threads[64]; /* e.g. "1,2,3,4" */
  int bench_blocks;       /* blocks decoded per bench round */
  int bench_skip;         /* blocks to skip before benchmarking */
  int write_mb;           /* size of the disk write test */
} J;

static int read_job(char *err, size_t errsz) {
  char path[1100], line[2048];
  path_in_base(path, sizeof path, "job.txt");
  FILE *f = fopen(path, "r");
  if (!f) {
    snprintf(err, errsz, "no job file at %s", path);
    return -1;
  }
  memset(&J, 0, sizeof J);
  snprintf(J.mode, sizeof J.mode, "extract");
  J.threads = 3;
  snprintf(J.bench_threads, sizeof J.bench_threads, "1,2,3,4");
  J.bench_blocks = 8;
  J.bench_skip = 4;
  J.write_mb = 2048;
  J.prop = -1;
  while (fgets(line, sizeof line, f)) {
    line[strcspn(line, "\r\n")] = 0;
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = 0;
    const char *k = line, *v = eq + 1;
    if (!strcmp(k, "mode")) snprintf(J.mode, sizeof J.mode, "%s", v);
    else if (!strcmp(k, "archive")) snprintf(J.archive, sizeof J.archive, "%s", v);
    else if (!strcmp(k, "out")) snprintf(J.out, sizeof J.out, "%s", v);
    else if (!strcmp(k, "offset")) J.offset = strtoull(v, NULL, 10);
    else if (!strcmp(k, "packed")) J.packed = strtoull(v, NULL, 10);
    else if (!strcmp(k, "unpacked")) J.unpacked = strtoull(v, NULL, 10);
    else if (!strcmp(k, "prop")) J.prop = atoi(v);
    else if (!strcmp(k, "crc")) {
      J.crc = (uint32_t)strtoul(v, NULL, 16);
      J.has_crc = 1;
    } else if (!strcmp(k, "threads")) J.threads = atoi(v);
    else if (!strcmp(k, "bench_threads")) snprintf(J.bench_threads, sizeof J.bench_threads, "%s", v);
    else if (!strcmp(k, "bench_blocks")) J.bench_blocks = atoi(v);
    else if (!strcmp(k, "bench_skip")) J.bench_skip = atoi(v);
    else if (!strcmp(k, "write_mb")) J.write_mb = atoi(v);
  }
  fclose(f);
  if (!J.archive[0] || !J.packed || !J.unpacked || J.prop < 0 || J.prop > 40) {
    snprintf(err, errsz, "job file is missing archive/packed/unpacked/prop");
    return -1;
  }
  if (!strcmp(J.mode, "extract") && !J.out[0]) {
    snprintf(err, errsz, "job file is missing out");
    return -1;
  }
  if (J.threads < 1) J.threads = 1;
  if (J.threads > MAX_THREADS) J.threads = MAX_THREADS;
  if (J.bench_blocks < 1) J.bench_blocks = 1;
  if (J.bench_skip < 0) J.bench_skip = 0;
  return 0;
}

/* ------------------------------------------------------------- blocks -- */

/* One independently decodable piece of the LZMA2 stream. */
typedef struct {
  uint64_t pk_start, pk_end; /* absolute file offsets */
  uint64_t un_start, un_size;
  uint32_t crc;
  int done;
} block_t;

/* Blocks finished in an earlier run, indexed by block number. */
typedef struct {
  int have;
  uint32_t crc;
  uint64_t start, size;
} resume_t;

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;

/* All guarded by g_mu. */
static block_t *g_blocks;
static int g_nblocks, g_cap;
static int g_scan_done, g_scan_failed;
static char g_scan_err[256];
static int g_next;            /* next block to hand out */
static int g_last;            /* last block of this run (-1: all) */
static uint64_t g_done_bytes; /* unpacked bytes decoded in this run */
static uint64_t g_resumed_bytes;
static int g_failed;
static char g_fail_msg[256];
static FILE *g_progress;

static resume_t *g_resume;
static int g_resume_n;
static int g_scan_limit; /* scanner stops after this many blocks (0 = all) */
static int g_fd_in = -1, g_fd_out = -1;
static int g_write; /* write the output? (not in bench) */
static volatile int g_stop;

static int add_block(const block_t *b) {
  pthread_mutex_lock(&g_mu);
  if (g_nblocks == g_cap) {
    int cap = g_cap ? g_cap * 2 : 1024;
    block_t *nb = realloc(g_blocks, (size_t)cap * sizeof *nb);
    if (!nb) {
      pthread_mutex_unlock(&g_mu);
      return -1;
    }
    g_blocks = nb;
    g_cap = cap;
  }
  block_t *nb = &g_blocks[g_nblocks];
  *nb = *b;
  const resume_t *r = g_nblocks < g_resume_n ? &g_resume[g_nblocks] : NULL;
  if (r && r->have && r->start == b->un_start && r->size == b->un_size) {
    nb->done = 1;
    nb->crc = r->crc;
    g_resumed_bytes += b->un_size;
  }
  g_nblocks++;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_mu);
  return 0;
}

static void *scan_fail(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  pthread_mutex_lock(&g_mu);
  vsnprintf(g_scan_err, sizeof g_scan_err, fmt, ap);
  g_scan_failed = 1;
  g_scan_done = 1;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_mu);
  va_end(ap);
  return NULL;
}

/* Walks the LZMA2 chunk headers (a few bytes every <= 64 KB of packed data)
 * and cuts the stream wherever the dictionary is reset. */
static void *scan_main(void *arg) {
  (void)arg;
  const uint64_t end = J.offset + J.packed;
  uint64_t pos = J.offset, un = 0;
  block_t cur = {0};
  int have = 0, found = 0;
  uint8_t h[6];
  for (;;) {
    if (g_stop) return NULL;
    if (pos >= end) return scan_fail("packed stream ended without an end marker");
    size_t want = end - pos < 6 ? (size_t)(end - pos) : 6;
    if (pread(g_fd_in, h, want, (off_t)pos) != (ssize_t)want)
      return scan_fail("read error at %llu: %s", (unsigned long long)pos, strerror(errno));
    uint8_t c = h[0];
    int reset;
    uint64_t usize, hdr, psize;
    if (c == 0) { /* end of stream */
      if (have) {
        cur.pk_end = pos + 1;
        cur.un_size = un - cur.un_start;
        if (add_block(&cur)) return scan_fail("out of memory");
      }
      break;
    } else if (c == 1 || c == 2) { /* stored chunk */
      reset = c == 1;
      usize = ((uint64_t)h[1] << 8 | h[2]) + 1;
      hdr = 3;
      psize = usize;
    } else if (c >= 0x80) { /* LZMA chunk */
      int mode = (c >> 5) & 3;
      reset = mode == 3;
      usize = ((uint64_t)(c & 0x1F) << 16 | (uint64_t)h[1] << 8 | h[2]) + 1;
      psize = ((uint64_t)h[3] << 8 | h[4]) + 1;
      hdr = mode >= 2 ? 6 : 5;
    } else {
      return scan_fail("bad LZMA2 chunk header 0x%02x at %llu", c, (unsigned long long)pos);
    }
    if (!have && !reset) return scan_fail("stream doesn't start with a dictionary reset");
    if (reset && have) {
      cur.pk_end = pos;
      cur.un_size = un - cur.un_start;
      if (add_block(&cur)) return scan_fail("out of memory");
      if (g_scan_limit && ++found >= g_scan_limit) break;
    }
    if (reset) {
      memset(&cur, 0, sizeof cur);
      cur.pk_start = pos;
      cur.un_start = un;
      have = 1;
    }
    pos += hdr + psize;
    un += usize;
  }
  if (!g_scan_limit && un != J.unpacked)
    return scan_fail("stream unpacks to %llu bytes, the 7z header says %llu",
                     (unsigned long long)un, (unsigned long long)J.unpacked);
  pthread_mutex_lock(&g_mu);
  g_scan_done = 1;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_mu);
  return NULL;
}

static int start_scan(int limit, pthread_t *th) {
  g_nblocks = 0;
  g_scan_done = g_scan_failed = 0;
  g_scan_limit = limit;
  return pthread_create(th, NULL, scan_main, NULL);
}

/* ------------------------------------------------------------ workers -- */

static void *sz_alloc(ISzAllocPtr p, size_t size) {
  (void)p;
  return malloc(size);
}
static void sz_free(ISzAllocPtr p, void *a) {
  (void)p;
  free(a);
}
static const ISzAlloc g_alloc = {sz_alloc, sz_free};

static void fail(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  pthread_mutex_lock(&g_mu);
  if (!g_failed) vsnprintf(g_fail_msg, sizeof g_fail_msg, fmt, ap);
  g_failed = 1;
  g_stop = 1;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_mu);
  va_end(ap);
}

/* Takes the next block to decode; -1 when there are none left. */
static int take_block(void) {
  pthread_mutex_lock(&g_mu);
  for (;;) {
    if (g_stop || g_failed) break;
    while (g_write && g_next < g_nblocks && g_blocks[g_next].done) g_next++;
    if (g_last >= 0 && g_next > g_last) break;
    if (g_next < g_nblocks) {
      int i = g_next++;
      pthread_mutex_unlock(&g_mu);
      return i;
    }
    if (g_scan_done) break;
    pthread_cond_wait(&g_cv, &g_mu);
  }
  pthread_mutex_unlock(&g_mu);
  return -1;
}

static int write_all(const uint8_t *p, size_t n, uint64_t off) {
  size_t done = 0;
  while (done < n) {
    ssize_t w = pwrite(g_fd_out, p + done, n - done, (off_t)(off + done));
    if (w < 0) {
      if (errno == EINTR) continue;
      fail(errno == ENOSPC ? "the PS5's storage is full" : "write error: %s", strerror(errno));
      return -1;
    }
    done += (size_t)w;
  }
  return 0;
}

static int decode_block(CLzma2Dec *dec, uint8_t *in, block_t *b) {
  Lzma2Dec_Init(dec);
  dec->decoder.dicPos = 0;
  uint64_t inpos = b->pk_start, out = 0;
  size_t inlen = 0, inoff = 0;
  SizeT flushed = 0; /* dictionary bytes already written out */
  uint32_t crc = 0;
  for (;;) {
    if (g_stop) return -1;
    if (inoff == inlen && inpos < b->pk_end) {
      size_t n = b->pk_end - inpos > IN_BUF ? IN_BUF : (size_t)(b->pk_end - inpos);
      ssize_t r = pread(g_fd_in, in, n, (off_t)inpos);
      if (r <= 0) {
        fail("read error in block at %llu: %s", (unsigned long long)inpos,
             r < 0 ? strerror(errno) : "unexpected end of file");
        return -1;
      }
      inlen = (size_t)r;
      inoff = 0;
      inpos += (uint64_t)r;
    }
    if (dec->decoder.dicPos == dec->decoder.dicBufSize) {
      dec->decoder.dicPos = 0;
      flushed = 0;
    }
    SizeT src_len = inlen - inoff;
    ELzmaStatus status;
    SRes res = Lzma2Dec_DecodeToDic(dec, dec->decoder.dicBufSize, in + inoff, &src_len,
                                    LZMA_FINISH_ANY, &status);
    inoff += src_len;
    SizeT produced = dec->decoder.dicPos - flushed;
    if (produced) {
      if (out + produced > b->un_size) {
        fail("block at %llu unpacks to more than expected", (unsigned long long)b->pk_start);
        return -1;
      }
      const uint8_t *p = dec->decoder.dic + flushed;
      crc = crc_update(crc, p, produced);
      if (g_write && write_all(p, produced, b->un_start + out)) return -1;
      out += produced;
      flushed = dec->decoder.dicPos;
      pthread_mutex_lock(&g_mu);
      g_done_bytes += produced;
      pthread_mutex_unlock(&g_mu);
    }
    if (res != SZ_OK) {
      fail("data error in block at %llu (LZMA2 error %d)", (unsigned long long)b->pk_start,
           (int)res);
      return -1;
    }
    if (out == b->un_size) break;
    if (src_len == 0 && !produced && inoff == inlen && inpos >= b->pk_end) {
      fail("block at %llu ended early (%llu of %llu bytes)", (unsigned long long)b->pk_start,
           (unsigned long long)out, (unsigned long long)b->un_size);
      return -1;
    }
  }
  b->crc = crc;
  return 0;
}

static void *worker_main(void *arg) {
  (void)arg;
  CLzma2Dec dec;
  Lzma2Dec_CONSTRUCT(&dec);
  if (Lzma2Dec_Allocate(&dec, (Byte)J.prop, &g_alloc) != SZ_OK) {
    fail("out of memory for the LZMA2 dictionary (try fewer threads)");
    return NULL;
  }
  uint8_t *in = malloc(IN_BUF);
  if (!in) {
    Lzma2Dec_Free(&dec, &g_alloc);
    fail("out of memory");
    return NULL;
  }
  int i;
  while ((i = take_block()) >= 0) {
    pthread_mutex_lock(&g_mu);
    block_t b = g_blocks[i];
    pthread_mutex_unlock(&g_mu);
    double t = now(), c = thread_cpu();
    if (decode_block(&dec, in, &b)) break;
    if (!g_write)
      logf_("block %d: %.1f MB packed, %.1f MB unpacked, %.1f s (cpu %.1f s)", i,
            (b.pk_end - b.pk_start) / 1048576.0, b.un_size / 1048576.0, now() - t,
            thread_cpu() - c);
#ifdef NATIVE
    if (getenv("PS5XTRACT_DELAY_MS")) usleep(atoi(getenv("PS5XTRACT_DELAY_MS")) * 1000);
#endif
    /* On disk before it's recorded, so a resumed run never skips lost data. */
    if (g_write && fsync(g_fd_out) != 0) {
      fail("couldn't flush the output: %s", strerror(errno));
      break;
    }
    pthread_mutex_lock(&g_mu);
    g_blocks[i].crc = b.crc;
    g_blocks[i].done = 1;
    if (g_progress) {
      fprintf(g_progress, "%d %08x %llu %llu\n", i, b.crc, (unsigned long long)b.un_start,
              (unsigned long long)b.un_size);
      fflush(g_progress);
      fsync(fileno(g_progress));
    }
    pthread_mutex_unlock(&g_mu);
  }
  free(in);
  Lzma2Dec_Free(&dec, &g_alloc);
  return NULL;
}

/* ------------------------------------------------------------- status -- */

static uint64_t g_total;
static double g_t0;
static char g_state[32] = "starting";
static char g_msg[512];
static int g_cur_threads;
static volatile int g_status_run;

static int stop_requested(void) {
  char p[1100];
  path_in_base(p, sizeof p, "stop");
  return access(p, F_OK) == 0;
}

static void progress(uint64_t *fresh, uint64_t *done) {
  pthread_mutex_lock(&g_mu);
  *fresh = g_done_bytes;
  *done = g_done_bytes + (g_write ? g_resumed_bytes : 0);
  pthread_mutex_unlock(&g_mu);
}

static void write_status(void) {
  char path[1100], tmp[1100];
  path_in_base(path, sizeof path, "status.txt");
  path_in_base(tmp, sizeof tmp, "status.tmp");
  uint64_t fresh, done;
  progress(&fresh, &done);
  double el = now() - g_t0;
  FILE *f = fopen(tmp, "w");
  if (!f) return;
  fprintf(f,
          "state=%s\ndone=%llu\ntotal=%llu\nspeed=%.0f\nelapsed=%.0f\nthreads=%d\n"
          "msg=%s\nbeat=%ld\nversion=" VERSION "\n",
          g_state, (unsigned long long)done, (unsigned long long)g_total,
          el > 0 ? fresh / el : 0, el, g_cur_threads, g_msg, (long)time(NULL));
  fclose(f);
  rename(tmp, path);
}

static void *status_main(void *arg) {
  (void)arg;
  int last_pct = -1;
  while (g_status_run) {
    if (stop_requested() && !g_stop) {
      pthread_mutex_lock(&g_mu);
      g_stop = 1;
      pthread_cond_broadcast(&g_cv); /* wake workers waiting for the scanner */
      pthread_mutex_unlock(&g_mu);
    }
    write_status();
    if (!strcmp(g_state, "extracting") && g_total) {
      uint64_t fresh, done;
      progress(&fresh, &done);
      int pct = (int)(done * 100 / g_total);
      if (last_pct >= 0 && pct / 10 != last_pct / 10) {
        double el = now() - g_t0, speed = el > 0 ? fresh / el : 0;
        char hs[32];
        human(speed, hs, sizeof hs);
        int eta = speed > 0 ? (int)((g_total - done) / speed) : 0;
        notify("ps5xtract: %d%% (%s/s, %dh%02dm left)", pct, hs, eta / 3600, eta % 3600 / 60);
      }
      last_pct = pct;
    }
    usleep(1000000);
  }
  write_status();
  return NULL;
}

/* ------------------------------------------------------------ running -- */

/* Decodes blocks [first, last] with n threads. Returns seconds taken, < 0 on failure. */
static double run_pool(int n, int first, int last) {
  pthread_t th[MAX_THREADS];
  int started = 0;
  g_next = first;
  g_last = last;
  g_cur_threads = n;
  pthread_mutex_lock(&g_mu);
  g_done_bytes = 0;
  pthread_mutex_unlock(&g_mu);
  double t = now();
  g_t0 = t;
  for (int i = 0; i < n; i++)
    if (pthread_create(&th[i], NULL, worker_main, NULL) == 0) started++;
  if (!started) {
    fail("couldn't start any threads");
    return -1;
  }
  if (started < n) logf_("only %d of %d threads started", started, n);
  for (int i = 0; i < started; i++) pthread_join(th[i], NULL);
  return g_failed || g_stop ? -1 : now() - t;
}

static void append(char *buf, size_t sz, const char *fmt, ...) {
  size_t l = strlen(buf);
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf + l, sz - l, fmt, ap);
  va_end(ap);
}

/* Write speed of the drive the output goes to. */
static void write_test(char *results, size_t rsz) {
  char tpath[1100], hs[32];
  const char *dir = J.out[0] ? J.out : J.archive;
  const char *slash = strrchr(dir, '/');
  snprintf(tpath, sizeof tpath, "%.*s/.ps5xtract-writetest", slash ? (int)(slash - dir) : 1,
           slash ? dir : "/");
  int fd = open(tpath, O_WRONLY | O_CREAT | O_TRUNC, 0666);
  uint8_t *buf = malloc(8 << 20);
  if (fd >= 0 && buf) {
    for (int i = 0; i < (8 << 20); i++) buf[i] = (uint8_t)(i * 2654435761u >> 24);
    snprintf(g_msg, sizeof g_msg, "testing write speed");
    double t = now();
    uint64_t total = (uint64_t)J.write_mb << 20, w = 0;
    while (w < total && !g_stop) {
      ssize_t r = write(fd, buf, 8 << 20);
      if (r <= 0) break;
      w += (uint64_t)r;
    }
    fsync(fd);
    double s = now() - t;
    human(w / s, hs, sizeof hs);
    logf_("bench: disk write %s/s (%llu MB)", hs, (unsigned long long)(w >> 20));
    append(results, rsz, "%swrite:%.0f", results[0] ? "," : "", w / s);
  } else {
    logf_("bench: couldn't run the write test at %s", tpath);
  }
  if (fd >= 0) close(fd);
  unlink(tpath);
  free(buf);
}

/* Decodes the same blocks with different thread counts, without writing. */
static void bench(void) {
  char hs[32], results[400] = "";
  snprintf(g_state, sizeof g_state, "bench");
  pthread_t scan;
  int want = J.bench_skip + J.bench_blocks;
  if (start_scan(want, &scan)) {
    fail("couldn't start the scanner");
    return;
  }
  pthread_join(scan, NULL);
  if (g_scan_failed) {
    fail("%s", g_scan_err);
    return;
  }
  int first = g_nblocks > J.bench_skip ? J.bench_skip : 0;
  int last = g_nblocks - 1;
  uint64_t bytes = 0;
  for (int i = first; i <= last; i++) bytes += g_blocks[i].un_size;
  human((double)bytes, hs, sizeof hs);
  logf_("bench: blocks %d-%d (%s unpacked)", first, last, hs);
  g_write = 0;

  char list[64];
  snprintf(list, sizeof list, "%s", J.bench_threads);
  char *save = NULL;
  for (char *tok = strtok_r(list, ",", &save); tok && !g_stop; tok = strtok_r(NULL, ",", &save)) {
    int n = atoi(tok);
    if (n < 1 || n > MAX_THREADS) continue;
    g_total = bytes;
    snprintf(g_msg, sizeof g_msg, "decoding with %d thread(s)", n);
    double s = run_pool(n, first, last);
    if (s < 0) return;
    human(bytes / s, hs, sizeof hs);
    logf_("bench: decode with %d thread(s): %s/s", n, hs);
    append(results, sizeof results, "%s%d:%.0f", results[0] ? "," : "", n, bytes / s);
  }
  if (J.write_mb > 0 && !g_stop) write_test(results, sizeof results);
  snprintf(g_msg, sizeof g_msg, "%s", results);
  snprintf(g_state, sizeof g_state, g_stop ? "stopped" : "bench_done");
  notify("ps5xtract: benchmark done");
}

/* Reads <out>.ps5xtract-progress if it belongs to the same job. */
static int load_progress(const char *prog, const char *head) {
  char line[256];
  FILE *pf = fopen(prog, "r");
  if (!pf) return 0;
  int ok = fgets(line, sizeof line, pf) && !strcmp(line, head);
  if (ok) {
    int idx;
    unsigned int crc;
    unsigned long long a, b;
    while (fscanf(pf, "%d %x %llu %llu", &idx, &crc, &a, &b) == 4) {
      if (idx < 0 || idx > 10000000) break;
      if (idx >= g_resume_n) {
        int n = idx + 1024;
        resume_t *r = realloc(g_resume, (size_t)n * sizeof *r);
        if (!r) break;
        memset(r + g_resume_n, 0, (size_t)(n - g_resume_n) * sizeof *r);
        g_resume = r;
        g_resume_n = n;
      }
      g_resume[idx] = (resume_t){1, crc, a, b};
    }
  }
  fclose(pf);
  return ok;
}

static int enough_space(const char *part) {
  char dir[1100], hs[32], ht[32];
  struct stat st;
  uint64_t have = stat(part, &st) == 0 ? (uint64_t)st.st_blocks * 512 : 0;
  snprintf(dir, sizeof dir, "%s", J.out);
  char *sl = strrchr(dir, '/');
  if (sl) *(sl == dir ? sl + 1 : sl) = 0;
  struct statfs fs;
  if (statfs(dir, &fs) != 0) return 1;
  uint64_t avail = (uint64_t)fs.f_bavail * fs.f_bsize;
  uint64_t need = J.unpacked > have ? J.unpacked - have : 0;
  human((double)avail, hs, sizeof hs);
  human((double)need, ht, sizeof ht);
  logf_("space: %s free, %s needed", hs, ht);
  if (avail < need + (512ull << 20)) {
    fail("not enough space: needs %s, %s free", ht, hs);
    return 0;
  }
  return 1;
}

static void extract(void) {
  char part[1100], prog[1100], head[256], hs[32], ht[32];
  snprintf(part, sizeof part, "%s.ps5xtract-part", J.out);
  snprintf(prog, sizeof prog, "%s.ps5xtract-progress", J.out);
  snprintf(head, sizeof head, "ps5xtract %llu %llu %llu %08x\n", (unsigned long long)J.offset,
           (unsigned long long)J.packed, (unsigned long long)J.unpacked, J.crc);
  if (access(J.out, F_OK) == 0) {
    fail("%s already exists", J.out);
    return;
  }

  /* Pick up where an earlier run of the same job stopped. */
  int resuming = access(part, F_OK) == 0 && load_progress(prog, head);
  if (!resuming) {
    unlink(part);
    FILE *pf = fopen(prog, "w");
    if (!pf) {
      fail("can't create %s: %s", prog, strerror(errno));
      return;
    }
    fputs(head, pf);
    fclose(pf);
  }
  if (!enough_space(part)) return;
  g_progress = fopen(prog, "a");
  g_fd_out = open(part, O_WRONLY | O_CREAT, 0777);
  if (g_fd_out < 0) {
    fail("can't create %s: %s", part, strerror(errno));
    return;
  }
  if (ftruncate(g_fd_out, (off_t)J.unpacked) != 0)
    logf_("note: couldn't set the output size (%s)", strerror(errno));

  g_write = 1;
  g_total = J.unpacked;
  snprintf(g_state, sizeof g_state, "extracting");
  const char *name = strrchr(J.out, '/') ? strrchr(J.out, '/') + 1 : J.out;
  human((double)J.unpacked, ht, sizeof ht);
  notify("ps5xtract: %s %s (%s) with %d threads", resuming ? "resuming" : "extracting", name,
         ht, J.threads);
  logf_("extract: %s -> %s, %s, %d threads%s", J.archive, part, ht, J.threads,
        resuming ? ", resuming" : "");
  snprintf(g_msg, sizeof g_msg, "%s", name);

  pthread_t scan;
  if (start_scan(0, &scan)) {
    fail("couldn't start the scanner");
    return;
  }
  double s = run_pool(J.threads, 0, -1);
  if (s < 0) g_stop = 1;
  pthread_join(scan, NULL);
  if (g_scan_failed && !g_failed && !g_stop) fail("%s", g_scan_err);
  if (s < 0 || g_failed) return;

  /* Every block decoded: check the combined CRC against the 7z header. */
  uint32_t crc = 0;
  uint64_t sum = 0;
  for (int i = 0; i < g_nblocks; i++) {
    if (!g_blocks[i].done) {
      fail("block %d was not decoded", i);
      return;
    }
    crc = i ? crc_combine(crc, g_blocks[i].crc, g_blocks[i].un_size) : g_blocks[i].crc;
    sum += g_blocks[i].un_size;
  }
  if (sum != J.unpacked) {
    fail("output is %llu bytes, expected %llu", (unsigned long long)sum,
         (unsigned long long)J.unpacked);
    return;
  }
  fsync(g_fd_out);
  close(g_fd_out);
  g_fd_out = -1;
  if (J.has_crc && crc != J.crc) {
    fail("CRC mismatch: got %08x, the archive says %08x. Output kept as %s", crc, J.crc, part);
    return;
  }
  if (rename(part, J.out) != 0) {
    fail("couldn't rename %s: %s", part, strerror(errno));
    return;
  }
  if (g_progress) fclose(g_progress);
  g_progress = NULL;
  unlink(prog);
  human(g_done_bytes / s, hs, sizeof hs);
  logf_("extract: done in %.0f s (%s/s), %d blocks, CRC %08x%s", s, hs, g_nblocks, crc,
        J.has_crc ? " OK" : " (not checked)");
  snprintf(g_msg, sizeof g_msg, "done in %.0f s, %s/s, CRC %s", s, hs,
           J.has_crc ? "OK" : "not checked");
  snprintf(g_state, sizeof g_state, "done");
  notify("ps5xtract: %s done!\n%s in %dh%02dm (%s/s)", name, ht, (int)s / 3600,
         (int)s % 3600 / 60, hs);
}

static int early_fail(const char *err) {
  logf_("error: %s", err);
  snprintf(g_state, sizeof g_state, "failed");
  snprintf(g_msg, sizeof g_msg, "%s", err);
  write_status();
  notify("ps5xtract: %s", err);
  return 1;
}

int main(int argc, char **argv) {
  char err[1200];
  if (argc > 1) snprintf(g_base, sizeof g_base, "%s", argv[1]);
  mkdir(g_base, 0777);
  crc_init();
  char stop[1100];
  path_in_base(stop, sizeof stop, "stop");
  unlink(stop);
  logf_("ps5xtract " VERSION " starting");
  if (read_job(err, sizeof err)) return early_fail(err);
  g_fd_in = open(J.archive, O_RDONLY);
  if (g_fd_in < 0) {
    snprintf(err, sizeof err, "can't open %s: %s", J.archive, strerror(errno));
    return early_fail(err);
  }
  g_t0 = now();
  g_status_run = 1;
  pthread_t st;
  pthread_create(&st, NULL, status_main, NULL);

  if (!strcmp(J.mode, "bench")) bench();
  else extract();

  if (g_failed) {
    logf_("error: %s", g_fail_msg);
    snprintf(g_state, sizeof g_state, "failed");
    snprintf(g_msg, sizeof g_msg, "%s", g_fail_msg);
    notify("ps5xtract: %s", g_fail_msg);
  } else if (g_stop && strcmp(g_state, "done") && strcmp(g_state, "bench_done")) {
    logf_("stopped by request; run extract again to resume");
    snprintf(g_state, sizeof g_state, "stopped");
    snprintf(g_msg, sizeof g_msg, "stopped; run extract again to resume");
    notify("ps5xtract: stopped");
  }
  g_status_run = 0;
  pthread_join(st, NULL);
  if (g_progress) fclose(g_progress);
  if (g_fd_out >= 0) close(g_fd_out);
  close(g_fd_in);
  return g_failed ? 1 : 0;
}
