// SPDX-License-Identifier: GPL-3.0-or-later

// gpu-bench: mede o custo por chamada no caminho ikernel -> gpu-host (socket UNIX),
// por profundidade, para decidir o batching do gargalo #3 (research/gpu-turnip-overhead.md).
//
// Fases (todas ida e volta síncronas, como o guest faz):
//   hello    kHello: só o socket + o serve do host (sem cliente, sem device).
//   features kMethod selector 3 (Features): socket + dispatch, sem tocar o device.
//   alloc    kMethod Alloc (0x101) + Free (0x102) de 16 KiB: o caminho completo,
//            com o grant no anel de controle e a resposta do device.
// A diferença entre as fases decompõe o custo: IPC+serve, dispatch, e anel+device.
// O host já conta o tempo dentro do dispatch por chamada (-v, note_call): a saída
// dele durante o bench é o termo do host, e o resto do round-trip é o socket.
//
// Uso: gpu-bench [SOCKET] [N_HELLO] [N_FEATURES] [N_ALLOC]
//   SOCKET: "@idroid-gpu" por padrão. Também imprime o CPU do gpu-host (jiffies
//   de /proc/<pid>/stat) no início e no fim, para o custo de CPU do host por chamada.
// Os seletores e o protocolo são os de kernel/gpu_link.h (copiados aqui para o
// bench ser standalone, só libc).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAGIC 0x4b4c4749u  // "IGLK"
#define SCALARS 16
#define STRUCT_MAX (64 * 1024)
#define KBATCH 15
#define BATCH_MAX_BYTES (32 * 1024)

enum Op { kHello = 1, kOpen = 2, kAttach = 3, kMethod = 4 };

struct Request {
  uint32_t magic, op;
  uint64_t client, key;
  uint32_t selector, scalars_in, scalars_out, struct_in_size;
  uint64_t struct_out_max;
  uint64_t in[SCALARS];
};

struct Reply {
  int32_t result;
  uint32_t scalars_out, struct_out_size, reserved;
  uint64_t client, key, map_offset, map_size;
  uint64_t out[SCALARS];
};

struct BatchHeader {
  uint32_t magic, op, count, reserved;
};

static int dial(const char* path) {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  struct sockaddr_un addr = {0};
  addr.sun_family = AF_UNIX;
  size_t len = strlen(path);
  memcpy(addr.sun_path, path, len);
  if (path[0] == '@') addr.sun_path[0] = 0;
  if (connect(fd, (struct sockaddr*)&addr, (socklen_t)(__builtin_offsetof(struct sockaddr_un, sun_path) + len)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

// Uma troca: envia o pedido, recebe a resposta (e um fd passado, se houver).
static int exchange(int fd, const struct Request* rq, const void* struct_in, struct Reply* rp,
                    uint8_t* bytes, size_t bytes_cap, int* passed) {
  struct iovec out[2] = {{(void*)rq, sizeof *rq}, {(void*)struct_in, rq->struct_in_size}};
  struct msghdr msg = {0};
  msg.msg_iov = out;
  msg.msg_iovlen = rq->struct_in_size ? 2 : 1;
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  if (n != (ssize_t)(sizeof *rq + rq->struct_in_size)) return -1;
  uint8_t packet[sizeof *rp + STRUCT_MAX];
  struct iovec in = {packet, sizeof packet};
  char control[CMSG_SPACE(sizeof(int))];
  struct msghdr reply = {0};
  reply.msg_iov = &in;
  reply.msg_iovlen = 1;
  reply.msg_control = control;
  reply.msg_controllen = sizeof control;
  do n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC);
  while (n < 0 && errno == EINTR);
  int got = -1;
  for (struct cmsghdr* cm = CMSG_FIRSTHDR(&reply); cm; cm = CMSG_NXTHDR(&reply, cm))
    if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS)
      memcpy(&got, CMSG_DATA(cm), sizeof got);
  if (n < (ssize_t)sizeof *rp) {
    if (got >= 0) close(got);
    return -1;
  }
  memcpy(rp, packet, sizeof *rp);
  if (sizeof *rp + rp->struct_out_size != (size_t)n) {
    if (got >= 0) close(got);
    return -1;
  }
  if (rp->struct_out_size > bytes_cap) {
    if (got >= 0) close(got);
    return -1;
  }
  memcpy(bytes, packet + sizeof *rp, rp->struct_out_size);
  if (passed) *passed = got;
  else if (got >= 0) close(got);
  return 0;
}

static uint64_t now_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static int cmp_u32(const void* a, const void* b) {
  uint32_t x = *(const uint32_t*)a, y = *(const uint32_t*)b;
  return (x > y) - (x < y);
}

// Jiffies (utime+stime) do processo de nome `comm` em /proc; -1 se não achado.
static long host_jiffies(const char* comm, int* pid_out) {
  DIR* d = opendir("/proc");
  if (!d) return -1;
  struct dirent* e;
  long total = -1;
  while ((e = readdir(d))) {
    char* end;
    long pid = strtol(e->d_name, &end, 10);
    if (end == e->d_name || *end) continue;
    char path[64], buf[256];
    snprintf(path, sizeof path, "/proc/%ld/comm", pid);
    FILE* f = fopen(path, "r");
    if (!f) continue;
    int ok = fgets(buf, sizeof buf, f) != NULL && strncmp(buf, comm, strlen(comm)) == 0 &&
             buf[strlen(comm)] == '\n';
    fclose(f);
    if (!ok) continue;
    snprintf(path, sizeof path, "/proc/%ld/stat", pid);
    f = fopen(path, "r");
    if (!f) continue;
    // campo 14 utime, 15 stime; o comm entre parênteses pode ter espaços.
    char* rparen = NULL;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    rparen = strrchr(buf, ')');
    if (!rparen) continue;
    unsigned long utime = 0, stime = 0;
    if (sscanf(rparen + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &utime, &stime) == 2) {
      total = (long)(utime + stime);
      if (pid_out) *pid_out = (int)pid;
    }
    break;
  }
  closedir(d);
  return total;
}

struct Stats {
  uint32_t* ns;  // latências em nanossegundos
  size_t n, cap;
};

static void stats_push(struct Stats* s, uint64_t ns) {
  if (s->n >= s->cap) return;
  s->ns[s->n++] = ns > 0xffffffffu ? 0xffffffffu : (uint32_t)ns;
}

static void stats_print(const char* name, struct Stats* s, uint64_t wall_ns, size_t req_bytes, size_t rep_bytes) {
  if (s->n == 0) {
    printf("%s: no samples\n", name);
    return;
  }
  qsort(s->ns, s->n, sizeof(uint32_t), cmp_u32);
  uint64_t sum = 0;
  for (size_t i = 0; i < s->n; i++) sum += s->ns[i];
  double mean = (double)sum / s->n / 1000.0;
  double wall_s = wall_ns / 1e9;
  printf("%-9s n=%zu mean=%.2f us p50=%.2f us p99=%.2f us max=%.2f us | %.0f ops/s | req=%zu B rep=%zu B\n",
         name, s->n, mean, s->ns[s->n / 2] / 1000.0, s->ns[(s->n * 99) / 100] / 1000.0,
         s->ns[s->n - 1] / 1000.0, s->n / wall_s, req_bytes, rep_bytes);
}

static int method(int fd, uint64_t client, uint64_t key, uint32_t selector, const uint64_t* in, uint32_t n_in,
                  uint64_t* out, uint32_t n_out, const void* struct_in, uint32_t struct_in_size,
                  uint32_t struct_out_max, uint8_t* struct_out, size_t struct_out_cap) {
  struct Request rq = {0};
  rq.magic = MAGIC;
  rq.op = kMethod;
  rq.client = client;
  rq.key = key;
  rq.selector = selector;
  rq.scalars_in = n_in;
  rq.scalars_out = n_out;
  rq.struct_in_size = struct_in_size;
  rq.struct_out_max = struct_out_max;
  for (uint32_t i = 0; i < n_in; i++) rq.in[i] = in[i];
  struct Reply rp;
  uint8_t bytes[STRUCT_MAX];
  if (exchange(fd, &rq, struct_in, &rp, bytes, sizeof bytes, NULL) != 0) return -1;
  if (rp.result != 0) return rp.result;
  for (uint32_t i = 0; i < n_out && i < rp.scalars_out; i++) out[i] = rp.out[i];
  if (struct_out && rp.struct_out_size <= struct_out_cap)
    memcpy(struct_out, bytes, rp.struct_out_size);
  return 0;
}

// Um lote de `count` Features (selector 3) numa só mensagem kBatch; confere cada
// resposta contra `want` (os 3 outs de uma chamada avulsa). Devolve 0 ou -1.
static int batch_features(int fd, uint64_t client, uint64_t key, uint32_t count, const uint64_t* want) {
  static uint8_t packet[BATCH_MAX_BYTES];
  static uint8_t answer[BATCH_MAX_BYTES];
  if (sizeof(struct BatchHeader) + count * sizeof(struct Request) > sizeof packet) return -1;
  struct BatchHeader* bh = (struct BatchHeader*)packet;
  bh->magic = MAGIC;
  bh->op = KBATCH;
  bh->count = count;
  bh->reserved = 0;
  struct Request* rqs = (struct Request*)(packet + sizeof *bh);
  for (uint32_t i = 0; i < count; i++) {
    memset(&rqs[i], 0, sizeof rqs[i]);
    rqs[i].magic = MAGIC;
    rqs[i].op = kMethod;
    rqs[i].client = client;
    rqs[i].key = key;
    rqs[i].selector = 3;
    rqs[i].scalars_in = 0;
    rqs[i].scalars_out = 3;
  }
  size_t len = sizeof *bh + count * sizeof(struct Request);
  ssize_t n;
  do n = send(fd, packet, len, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  if (n != (ssize_t)len) return -1;
  do n = recv(fd, answer, sizeof answer, 0);
  while (n < 0 && errno == EINTR);
  if (n < (ssize_t)(sizeof(struct BatchHeader) + count * sizeof(struct Reply))) return -1;
  struct BatchHeader* rh = (struct BatchHeader*)answer;
  if (rh->magic != MAGIC || rh->op != KBATCH || rh->count != count) return -1;
  struct Reply* rps = (struct Reply*)(answer + sizeof *rh);
  for (uint32_t i = 0; i < count; i++) {
    if (rps[i].result != 0 || rps[i].scalars_out != 3 || rps[i].struct_out_size != 0) return -1;
    for (int k = 0; k < 3; k++)
      if (rps[i].out[k] != want[k]) return -1;
  }
  return 0;
}

int main(int argc, char** argv) {
  const char* socket = argc > 1 ? argv[1] : "@idroid-gpu";
  long n_hello = argc > 2 ? atol(argv[2]) : 50000;
  long n_feat = argc > 3 ? atol(argv[3]) : 50000;
  long n_alloc = argc > 4 ? atol(argv[4]) : 5000;
  int fd = dial(socket);
  if (fd < 0) {
    fprintf(stderr, "gpu-bench: no host at %s (errno %d)\n", socket, errno);
    return 1;
  }
  int host_pid = 0;
  long j0 = host_jiffies("gpu-host", &host_pid);
  uint64_t t_start = now_ns();

  // hello: só socket + serve.
  struct Stats s_hello = {0};
  s_hello.cap = (size_t)n_hello;
  s_hello.ns = malloc(sizeof(uint32_t) * s_hello.cap);
  uint32_t hello_rep = 0;
  uint64_t w0 = now_ns();
  for (long i = 0; i < n_hello; i++) {
    struct Request rq = {0};
    rq.magic = MAGIC;
    rq.op = kHello;
    struct Reply rp;
    uint8_t bytes[STRUCT_MAX];
    uint64_t t0 = now_ns();
    if (exchange(fd, &rq, NULL, &rp, bytes, sizeof bytes, NULL) != 0 || rp.result != 0) {
      fprintf(stderr, "gpu-bench: hello failed at %ld (result %d)\n", i, rp.result);
      return 1;
    }
    if (i == 0) hello_rep = rp.struct_out_size;
    stats_push(&s_hello, now_ns() - t0);
  }
  uint64_t w1 = now_ns();

  // open: o cliente desta conexão.
  struct Request rq = {0};
  rq.magic = MAGIC;
  rq.op = kOpen;
  struct Reply rp;
  uint8_t bytes[STRUCT_MAX];
  int region = -1;
  if (exchange(fd, &rq, NULL, &rp, bytes, sizeof bytes, &region) != 0 || rp.result != 0) {
    fprintf(stderr, "gpu-bench: open failed (result %d)\n", rp.result);
    return 1;
  }
  if (region >= 0) close(region);
  uint64_t client = rp.client, key = rp.key;

  // features: socket + dispatch, sem device.
  struct Stats s_feat = {0};
  s_feat.cap = (size_t)n_feat;
  s_feat.ns = malloc(sizeof(uint32_t) * s_feat.cap);
  uint64_t w2 = now_ns();
  for (long i = 0; i < n_feat; i++) {
    uint64_t out[3];
    uint64_t t0 = now_ns();
    if (method(fd, client, key, 3, NULL, 0, out, 3, NULL, 0, 0, NULL, 0) != 0) {
      fprintf(stderr, "gpu-bench: features failed at %ld\n", i);
      return 1;
    }
    stats_push(&s_feat, now_ns() - t0);
  }
  uint64_t w3 = now_ns();

  // batch: os mesmos Features, em lotes de 100 por mensagem kBatch. A resposta
  // de uma chamada avulsa (guardada acima) é o gabarito de cada resposta do lote.
  uint64_t want[3];
  if (method(fd, client, key, 3, NULL, 0, want, 3, NULL, 0, 0, NULL, 0) != 0) {
    fprintf(stderr, "gpu-bench: features gabarito failed\n");
    return 1;
  }
  struct Stats s_batch = {0};
  s_batch.cap = (size_t)n_feat;
  s_batch.ns = malloc(sizeof(uint32_t) * s_batch.cap);
  uint64_t w_batch0 = now_ns();
  const long chunk = 100;
  for (long base = 0; base < n_feat; base += chunk) {
    long m = n_feat - base < chunk ? n_feat - base : chunk;
    uint64_t t0 = now_ns();
    if (batch_features(fd, client, key, (uint32_t)m, want) != 0) {
      fprintf(stderr, "gpu-bench: batch failed at %ld\n", base);
      return 1;
    }
    uint64_t dt = now_ns() - t0;
    for (long i = 0; i < m; i++) stats_push(&s_batch, dt / (uint64_t)m);
  }
  uint64_t w_batch1 = now_ns();

  // open context (0x100), uma vez, para o alloc poder alocar.
  uint64_t out5[5];
  if (method(fd, client, key, 0x100, NULL, 0, out5, 5, NULL, 0, 0, NULL, 0) != 0) {
    fprintf(stderr, "gpu-bench: open context failed\n");
    return 1;
  }

  // alloc+free: o caminho completo, com o grant no anel e a resposta do device.
  struct Stats s_alloc = {0};
  s_alloc.cap = (size_t)n_alloc;
  s_alloc.ns = malloc(sizeof(uint32_t) * s_alloc.cap);
  uint64_t w4 = now_ns();
  for (long i = 0; i < n_alloc; i++) {
    uint64_t in[2] = {16 * 1024, 4096};
    uint64_t o[1];
    uint64_t t0 = now_ns();
    if (method(fd, client, key, 0x101, in, 2, o, 1, NULL, 0, 0, NULL, 0) != 0) {
      fprintf(stderr, "gpu-bench: alloc failed at %ld\n", i);
      return 1;
    }
    uint64_t in2[1] = {o[0]};
    if (method(fd, client, key, 0x102, in2, 1, NULL, 0, NULL, 0, 0, NULL, 0) != 0) {
      fprintf(stderr, "gpu-bench: free failed at %ld\n", i);
      return 1;
    }
    stats_push(&s_alloc, now_ns() - t0);
  }
  uint64_t w5 = now_ns();
  long j1 = host_jiffies("gpu-host", NULL);
  uint64_t t_end = now_ns();

  printf("gpu-bench socket=%s host_pid=%d host_jiffies=%ld -> %ld (%.2f s wall)\n", socket, host_pid, j0, j1,
         (t_end - t_start) / 1e9);
  stats_print("hello", &s_hello, w1 - w0, sizeof(struct Request), sizeof(struct Reply) + hello_rep);
  stats_print("features", &s_feat, w3 - w2, sizeof(struct Request), sizeof(struct Reply));
  stats_print("batch100", &s_batch, w_batch1 - w_batch0, sizeof(struct Request), sizeof(struct Reply));
  stats_print("alloc+free", &s_alloc, w5 - w4, 2 * sizeof(struct Request), 2 * sizeof(struct Reply));
  if (j0 >= 0 && j1 >= 0) {
    double hz = (double)sysconf(_SC_CLK_TCK);
    double host_s = (j1 - j0) / hz;
    long total_ops = n_hello + 2 * n_feat + 2 * n_alloc;
    printf("host cpu: %.2f s over %.2f s wall = %.1f%% of one CPU; %.2f us of host CPU per call\n", host_s,
           (t_end - t_start) / 1e9, 100.0 * host_s / ((t_end - t_start) / 1e9),
           1e6 * host_s / total_ops);
  } else {
    printf("host cpu: gpu-host not found in /proc (pid %d)\n", host_pid);
  }
  return 0;
}
