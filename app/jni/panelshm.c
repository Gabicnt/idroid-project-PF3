// SPDX-License-Identifier: GPL-3.0-or-later

// The panel's end of the shared-memory display (PROTOCOL.md): ikernel listens
// on a UNIX socket at <home>/.ikernel-shm/panel.sock and, on connect, sends a
// 16-byte hello ('IDPH': tile size, slot bytes, memfd bytes) with the memfd
// attached by SCM_RIGHTS; the frames then arrive as notifications ('IDFM') on
// the same socket, the tiles sitting in the memfd's two slots. This file only
// connects, receives and maps: no pixel ever passes through here. The Java
// side (PanelShm) reads the notifications off the socket and the tiles out of
// the mapping.
#include <errno.h>
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#define HELLO_MAGIC 0x48504449u  // 'IDPH'
#define TILE_SIZE 128u
#define MAX_SLOT_BYTES (64u << 20)

struct shm_state {
  int sock;             // the notification socket (also takes the resync requests)
  int memfd;            // the shared frames
  uint32_t slot_bytes;  // one slot; the memfd holds two
  void* map;            // the memfd mapped read-only
  size_t size;          // of the mapping
  volatile int closed;  // nativeClose was called: wake the read and let it out
};

static void state_free(struct shm_state* st) {
  if (st->map != NULL && st->map != MAP_FAILED) munmap(st->map, st->size);
  if (st->memfd >= 0) close(st->memfd);
  if (st->sock >= 0) close(st->sock);
  free(st);
}

// Receives the hello and the memfd on the socket at path. The server sends the
// 16-byte hello with the memfd attached, in one sendmsg; returns the native
// state, 0 on failure (wrong magic, sizes that do not add up, no fd).
JNIEXPORT jlong JNICALL Java_dev_idroid_panel_PanelShm_nativeConnect(JNIEnv* env, jclass cls,
                                                                     jstring path) {
  (void)cls;
  const char* p = (*env)->GetStringUTFChars(env, path, NULL);
  if (!p) return 0;
  int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof sa);
  sa.sun_family = AF_UNIX;
  strncpy(sa.sun_path, p, sizeof sa.sun_path - 1);
  (*env)->ReleaseStringUTFChars(env, path, p);
  if (sock < 0) return 0;
  if (connect(sock, (struct sockaddr*)&sa, sizeof sa) != 0) {
    close(sock);
    return 0;
  }
  // The hello is 16 bytes; the fd rides with its first byte. One recvmsg gets
  // it whole on a fresh socket; a short read is finished with plain recv (no
  // more control data is coming).
  uint32_t hello[4];
  char control[CMSG_SPACE(sizeof(int))];
  struct msghdr msg;
  memset(&msg, 0, sizeof msg);
  struct iovec io = {hello, sizeof hello};
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  ssize_t n;
  do {
    n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  } while (n < 0 && errno == EINTR);
  if (n <= 0) {
    close(sock);
    return 0;
  }
  size_t have = (size_t)n;
  while (have < sizeof hello) {
    do {
      n = recv(sock, (uint8_t*)hello + have, sizeof hello - have, 0);
    } while (n < 0 && errno == EINTR);
    if (n <= 0) {
      close(sock);
      return 0;
    }
    have += (size_t)n;
  }
  int memfd = -1;
  for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
        c->cmsg_len >= CMSG_LEN(sizeof(int)))
      memcpy(&memfd, CMSG_DATA(c), sizeof memfd);
  }
  if (memfd < 0 || hello[0] != HELLO_MAGIC || hello[1] != TILE_SIZE ||
      hello[2] == 0 || hello[2] > MAX_SLOT_BYTES || hello[3] != 2 * hello[2]) {
    if (memfd >= 0) close(memfd);
    close(sock);
    return 0;
  }
  struct stat sb;
  if (fstat(memfd, &sb) != 0 || sb.st_size != (off_t)hello[3]) {
    close(memfd);
    close(sock);
    return 0;
  }
  struct shm_state* st = calloc(1, sizeof *st);
  if (!st) {
    close(memfd);
    close(sock);
    return 0;
  }
  st->sock = sock;
  st->memfd = memfd;
  st->slot_bytes = hello[2];
  st->size = hello[3];
  st->map = MAP_FAILED;
  return (jlong)(intptr_t)st;
}

/** One slot's bytes, from the hello. */
JNIEXPORT jint JNICALL Java_dev_idroid_panel_PanelShm_nativeSlotBytes(JNIEnv* env, jclass cls,
                                                                     jlong handle) {
  (void)env;
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st) return 0;
  return (jint)st->slot_bytes;
}

JNIEXPORT jobject JNICALL Java_dev_idroid_panel_PanelShm_nativeMap(JNIEnv* env, jclass cls,
                                                                   jlong handle) {
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st) return NULL;
  if (st->map == MAP_FAILED) st->map = mmap(NULL, st->size, PROT_READ, MAP_SHARED, st->memfd, 0);
  if (st->map == MAP_FAILED) return NULL;
  return (*env)->NewDirectByteBuffer(env, st->map, (jlong)st->size);
}

// Reads exactly len bytes off the notification socket into buf[off..off+len).
// False on end of stream, error, or after nativeClose: the read is over and
// the reader is to stop.
JNIEXPORT jboolean JNICALL Java_dev_idroid_panel_PanelShm_nativeReadExact(JNIEnv* env, jclass cls,
                                                                         jlong handle, jbyteArray buf,
                                                                         jint off, jint len) {
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st || st->closed || buf == NULL || off < 0 || len < 0) return JNI_FALSE;
  jbyte* dst = (*env)->GetByteArrayElements(env, buf, NULL);
  if (!dst) return JNI_FALSE;
  jboolean ok = JNI_TRUE;
  size_t have = 0;
  while (have < (size_t)len) {
    ssize_t n = recv(st->sock, dst + off + have, (size_t)len - have, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      ok = JNI_FALSE;
      break;
    }
    have += (size_t)n;
  }
  (*env)->ReleaseByteArrayElements(env, buf, dst, 0);
  return st->closed ? JNI_FALSE : ok;
}

// Sends a whole packet (a 20-byte request: resync, or which pictures this
// client takes) on the notification socket. False on error or after close.
JNIEXPORT jboolean JNICALL Java_dev_idroid_panel_PanelShm_nativeSend(JNIEnv* env, jclass cls,
                                                                     jlong handle, jbyteArray packet) {
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st || st->closed || packet == NULL) return JNI_FALSE;
  jsize len = (*env)->GetArrayLength(env, packet);
  jbyte* src = (*env)->GetByteArrayElements(env, packet, NULL);
  if (!src) return JNI_FALSE;
  jboolean ok = JNI_TRUE;
  size_t sent = 0;
  while (sent < (size_t)len) {
    ssize_t n = send(st->sock, src + sent, (size_t)len - sent, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      ok = JNI_FALSE;
      break;
    }
    sent += (size_t)n;
  }
  (*env)->ReleaseByteArrayElements(env, packet, src, JNI_ABORT);
  return st->closed ? JNI_FALSE : ok;
}

// Wakes a read in progress and marks the state closed; the reader frees it with
// nativeRelease once it is out of the read. Idempotent.
JNIEXPORT void JNICALL Java_dev_idroid_panel_PanelShm_nativeClose(JNIEnv* env, jclass cls,
                                                                  jlong handle) {
  (void)env;
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st || st->closed) return;
  st->closed = 1;
  shutdown(st->sock, SHUT_RDWR);
}

// Closes the file descriptors, unmaps, and frees the state. Only the reader calls this,
// once it is out of the read.
JNIEXPORT void JNICALL Java_dev_idroid_panel_PanelShm_nativeRelease(JNIEnv* env, jclass cls,
                                                                    jlong handle) {
  (void)env;
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st) return;
  state_free(st);
}
