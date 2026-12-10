// SPDX-License-Identifier: GPL-3.0-or-later

// The panel's end of the shared-memory display (PROTOCOL.md): ikernel hands this process
// the memfd it writes the changed tiles into, and a doorbell eventfd it rings per
// generation, as SCM_RIGHTS on a UNIX socket, the same recvmsg pattern as display.c.
// The Java side (PanelShm) maps the memfd, waits on the doorbell, and reads each
// generation out of the mapping. This file only receives and maps: no pixel ever
// passes through here.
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

struct shm_state {
  int memfd;            // the shared frame
  int bell;             // the doorbell eventfd
  void* map;            // the memfd mapped read-only
  size_t size;          // of the mapping
  volatile int closed;  // nativeClose was called: wake the wait and let it out
};

static void state_free(struct shm_state* st) {
  if (st->map != NULL && st->map != MAP_FAILED) munmap(st->map, st->size);
  if (st->memfd >= 0) close(st->memfd);
  if (st->bell >= 0) close(st->bell);
  free(st);
}

// Receives the memfd and the doorbell on the socket at path. The server sends one byte
// with two file descriptors attached; returns the native state, 0 on failure.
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
  char byte;
  struct iovec io = {&byte, 1};
  char control[CMSG_SPACE(2 * sizeof(int))];
  struct msghdr msg;
  memset(&msg, 0, sizeof msg);
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  ssize_t n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  close(sock);
  if (n != 1) return 0;
  int fds[2] = {-1, -1};
  for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
        c->cmsg_len >= CMSG_LEN(2 * sizeof(int)))
      memcpy(fds, CMSG_DATA(c), 2 * sizeof(int));
  }
  if (fds[0] < 0 || fds[1] < 0) {
    if (fds[0] >= 0) close(fds[0]);
    if (fds[1] >= 0) close(fds[1]);
    return 0;
  }
  struct stat sb;
  if (fstat(fds[0], &sb) != 0 || sb.st_size <= 0) {
    close(fds[0]);
    close(fds[1]);
    return 0;
  }
  struct shm_state* st = calloc(1, sizeof *st);
  if (!st) {
    close(fds[0]);
    close(fds[1]);
    return 0;
  }
  st->memfd = fds[0];
  st->bell = fds[1];
  st->size = (size_t)sb.st_size;
  st->map = MAP_FAILED;
  return (jlong)(intptr_t)st;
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

// Blocks until the doorbell rings (a generation was published). False when the state was
// closed: the wait is over and the reader is to stop.
JNIEXPORT jboolean JNICALL Java_dev_idroid_panel_PanelShm_nativeWaitDoorbell(JNIEnv* env, jclass cls,
                                                                            jlong handle) {
  (void)env;
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st || st->closed) return JNI_FALSE;
  uint64_t count;
  ssize_t n;
  do {
    n = read(st->bell, &count, sizeof count);
  } while (n < 0 && errno == EINTR);
  if (n != sizeof count) return JNI_FALSE;
  return st->closed ? JNI_FALSE : JNI_TRUE;
}

// Wakes a wait in progress and marks the state closed; the reader frees it with
// nativeRelease once it is out of the wait. Idempotent.
JNIEXPORT void JNICALL Java_dev_idroid_panel_PanelShm_nativeClose(JNIEnv* env, jclass cls,
                                                                  jlong handle) {
  (void)env;
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st || st->closed) return;
  st->closed = 1;
  uint64_t one = 1;
  ssize_t n;
  do {
    n = write(st->bell, &one, sizeof one);
  } while (n < 0 && errno == EINTR);
}

// Closes the file descriptors, unmaps, and frees the state. Only the reader calls this,
// once it is out of the wait.
JNIEXPORT void JNICALL Java_dev_idroid_panel_PanelShm_nativeRelease(JNIEnv* env, jclass cls,
                                                                    jlong handle) {
  (void)env;
  (void)cls;
  struct shm_state* st = (struct shm_state*)(intptr_t)handle;
  if (!st) return;
  state_free(st);
}
