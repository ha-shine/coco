#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

// Built for the Ice Lake benchmark host. Only select this path on a machine
// with AVX-512; the portable build computes the same XXH3-128 digest.
#include <immintrin.h>
#define PULSE_AVX512
#define XXH_INLINE_ALL
#ifdef PULSE_AVX512
#pragma clang attribute push(__attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,avx2"))), apply_to=function)
#define XXH_VECTOR XXH_AVX512
#endif
#include "xxhash.h"

void pp_hash(const void *p, size_t n, uint32_t *out, size_t words) {
    if (words != 4) abort();
    XXH128_hash_t h = XXH3_128bits(p, n);
    memcpy(out, &h, sizeof h);
}
#ifdef PULSE_AVX512
#pragma clang attribute pop
#endif

int pp_binary(const char *path, size_t len, uint32_t *out, size_t words) {
    if (!len || path[0] != '/' || len >= 4096) return -1;
    char name[4096];
    memcpy(name, path, len);
    name[len] = 0;
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) { close(fd); return -1; }
    void *p = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return -1;
    pp_hash(p, st.st_size, out, words);
    return munmap(p, st.st_size);
}

// Linux SOCK_SEQPACKET preserves argv boundaries. Never relay the expanded text:
// the worker writes directly into the pipes sccache supplied to its child.
int pp_send(const void *buf, size_t n) {
    const char *path = getenv("PP_SOCKET");
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (!path || strlen(path) >= sizeof addr.sun_path || n > 131072) return -1;
    strcpy(addr.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int rc = -1;
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) == 0) {
        struct iovec io = {(void *)buf, n};
        int streams[] = {STDOUT_FILENO, STDERR_FILENO};
        char control[CMSG_SPACE(sizeof streams)] = {0};
        struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1,
                             .msg_control = control, .msg_controllen = sizeof control};
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof streams);
        memcpy(CMSG_DATA(c), streams, sizeof streams);
        if (sendmsg(fd, &msg, MSG_NOSIGNAL) == (ssize_t)n) {
            // If the reply and the close arrive while recv is about to sleep, Linux
            // can report the end first. The reply is then in the queue, so look again.
            ssize_t got;
            int ends = 0;
            do { got = recv(fd, &rc, sizeof rc, 0); } while ((got < 0 && errno == EINTR) || (got == 0 && ends++ == 0));
            if (got != sizeof rc || rc < 0 || rc > 255) rc = 70;
        }
    }
    close(fd);
    return rc;
}

int64_t pp_receive(int fd, void *buf, size_t cap, int *streams, size_t count) {
    if (count != 2) return -1;
    char control[CMSG_SPACE(2*sizeof(int))];
    struct iovec io = {buf, cap};
    struct msghdr msg = {.msg_iov = &io, .msg_iovlen = 1,
                         .msg_control = control, .msg_controllen = sizeof control};
    ssize_t n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    if (n <= 0) return n;
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    if ((msg.msg_flags & (MSG_TRUNC|MSG_CTRUNC)) || !c || c->cmsg_level != SOL_SOCKET ||
        c->cmsg_type != SCM_RIGHTS || c->cmsg_len != CMSG_LEN(2*sizeof(int))) return -1;
    memcpy(streams, CMSG_DATA(c), 2*sizeof(int));
    return n;
}

int pp_reply(int fd, int status) {
    return send(fd, &status, sizeof status, MSG_NOSIGNAL);
}

int pp_write(int fd, const char *buf, size_t n) {
    while (n) {
        ssize_t sent = write(fd, buf, n);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return -1;
        buf += sent;
        n -= sent;
    }
    return 0;
}

// Shared tables. Their descriptor is a memfd that all workers of a pool inherit.
// Its pages go away with the last process that holds it. A different size means
// a different layout.
uint64_t pp_map(int fd, size_t n) {
    struct stat st;
    if (fd >= 0 && (fstat(fd, &st) || (st.st_size && (size_t)st.st_size != n) || ftruncate(fd, n))) return 0;
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE,
                   MAP_NORESERVE | (fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED), fd, 0);
    return p == MAP_FAILED ? 0 : (uintptr_t)p;
}

int pp_unmap(uint64_t at, size_t n) { return munmap((void *)(uintptr_t)at, n); }

// A Blood slice or view, as the pointer and length that it consists of.
uint64_t pp_view(uint64_t at, size_t n) {
    static struct { uint64_t at, n, capacity; } view;
    view.at = at;
    view.n = n;
    return (uintptr_t)&view;
}

// The kernel drops the lock of a worker that dies.
int pp_lock(int fd, off_t byte, bool on) {
    struct flock l = {.l_type = on ? F_WRLCK : F_UNLCK, .l_whence = SEEK_SET, .l_start = byte, .l_len = 1};
    int rc = 0;
    while (fd >= 0 && (rc = fcntl(fd, F_SETLKW, &l)) < 0 && errno == EINTR) {}
    return rc;
}
