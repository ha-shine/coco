#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if __has_include(<linux/futex.h>)
#include <linux/futex.h>
#else
// A standalone musl sysroot supplies SYS_futex but no Linux UAPI headers.
enum { FUTEX_WAIT = 0, FUTEX_WAKE = 1 };
#endif

bool pp_supported(void) {
    return __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") && __builtin_cpu_supports("popcnt") &&
           __builtin_cpu_supports("avx2") && __builtin_cpu_supports("avx512f") &&
           __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512dq") &&
           __builtin_cpu_supports("avx512vl");
}

int pp_write(int fd, const char *buf, size_t n);

#include <immintrin.h>
#define XXH_INLINE_ALL
#pragma clang attribute push(__attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,avx2,bmi,bmi2,popcnt"))), apply_to=function)
#define XXH_VECTOR XXH_AVX512
#include "xxhash.h"

void pp_hash(const void *p, size_t n, uint32_t *out, size_t words) {
    if (words != 4) abort();
    XXH128_hash_t h = XXH3_128bits(p, n);
    memcpy(out, &h, sizeof h);
}

// Find where the next line that may be a directive starts. state holds that
// position, its line number and whether there was anything but blanks and
// comments before it. Lines that need the full rules, such as those with a raw
// string, count as well. The caller reads the line and sees what it is.
void pp_skip(const char *s, size_t n, uint64_t *state, size_t cells) {
    if (cells != 3) abort();
    size_t i = state[0], start = i;
    uint64_t line = state[1], start_line = line;
    bool blank = true, solid = state[2];
    while (i < n) {
        // Pass over text without any byte that could matter.
        size_t from = i;
        const char *last = NULL;
        bool found = false;
        while (i < n && !found) {
            __mmask64 in = n - i < 64 ? ~0ull >> (64 - (n - i)) : ~0ull;
            __m512i v = _mm512_maskz_loadu_epi8(in, s + i);
#define IS(c) _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8(c))
            __mmask64 hit = IS('"') | IS('\'') | IS('/') | IS('\\') | IS('#');
            __mmask64 ends = IS('\n') & in;
#undef IS
            __mmask64 space = _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8(' ')) |
                              _mm512_cmple_epu8_mask(_mm512_sub_epi8(v, _mm512_set1_epi8(9)), _mm512_set1_epi8(4));
            if (hit) {
                in &= _blsmsk_u64(hit) >> 1;
                ends &= in;
                found = true;
            }
            solid |= (in & ~space) != 0;
            if (ends) {
                last = s + i + 63 - __builtin_clzll(ends);
                line += __builtin_popcountll(ends);
            }
            i += __builtin_popcountll(in);
        }
        if (last) { start = last + 1 - s; start_line = line; blank = true; from = start; }
        while (blank && from < i && (s[from] == ' ' || (s[from] >= 9 && s[from] <= 13))) from++;
        blank = blank && from == i;
        if (i == n) { start = n; start_line = line; break; }
        char c = s[i], next = i + 1 < n ? s[i + 1] : 0;
        if (c == '#') {
            if (blank) break;
            i++;
        } else if (c == '\\') {
            if (next == '\n') { line++; i += 2; continue; }
            solid = true; blank = false;
            i++;
        } else if (c == '/') {
            if (next == '\\') break;
            if (next == '/') {
                size_t at = i + 2;
                for (;;) {
                    const char *end = memchr(s + at, '\n', n - at);
                    at = end ? (size_t)(end - s) : n;
                    if (!end || s[at - 1] != '\\') break;
                    line++;
                    at++;
                }
                i = at;
            } else if (next == '*') {
                size_t at = i + 2;
                bool spliced = false;
                while (at < n) {
                    __mmask64 in = n - at < 64 ? ~0ull >> (64 - (n - at)) : ~0ull;
                    __m512i v = _mm512_maskz_loadu_epi8(in, s + at);
                    __mmask64 star = _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('*'));
                    __mmask64 ends = _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('\n'));
                    __mmask64 after = _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('/')) | _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('\\'));
                    // The byte after the last star lies in the next block.
                    __mmask64 pair = star & (after >> 1);
                    size_t step = n - at < 64 ? n - at : 63;
                    if (pair) {
                        int k = __builtin_ctzll(pair);
                        spliced = s[at + k + 1] == '\\';
                        line += __builtin_popcountll(ends & ((1ull << k) - 1));
                        at += k + 2;
                        break;
                    }
                    if (step == 63) ends &= ~0ull >> 1;
                    line += __builtin_popcountll(ends);
                    at += step;
                }
                if (spliced) break;
                i = at;
            } else { solid = true; blank = false; i++; }
        } else {
            char before = i ? s[i - 1] : ' ';
            bool word = (before >= '0' && before <= '9') || ((before | 32) >= 'a' && (before | 32) <= 'z') ||
                        before == '_' || before == '.' || before < 0;
            // Encoding prefixes, raw strings and digit separators.
            solid = true; blank = false;
            if (word || (before == '\n' && i != start)) break;
            bool spliced = false;
            for (i++; i < n && s[i] != c && s[i] != '\n'; i++) {
                if (s[i] != '\\' || i + 1 == n) continue;
                if (s[i + 1] == '\n') line++;
                spliced |= s[i + 1] == '\\' && i + 2 < n && s[i + 2] == '\n';
                i++;
            }
            if (spliced) break;
            if (i < n && s[i] == c) i++;
        }
    }
    state[0] = start;
    state[1] = start_line;
    state[2] = solid;
}

// Read a file into the buffer. facts receives its size and whether it is ASCII,
// has a carriage return, or has the start of a clock macro.
#define FILE_LIMIT (1ull << 30)
static char *file;

uint64_t pp_buffer(void) {
    if (!file) {
        file = mmap(NULL, FILE_LIMIT + 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        // Large files fault once for each huge page. Small ones never reach those.
        if (file != MAP_FAILED) madvise(file + (1 << 20), FILE_LIMIT - (1 << 20), MADV_HUGEPAGE);
    }
    return file == MAP_FAILED ? 0 : (uintptr_t)file;
}

uint64_t pp_buffer_size(void) { return FILE_LIMIT; }

int pp_read(const char *path, size_t len, uint64_t *facts, size_t cells) {
    char name[4096];
    if (cells != 4 || !len || len >= sizeof name) return -1;
    memcpy(name, path, len);
    name[len] = 0;
    // Speculative includes can point at a pipe in a branch that never runs.
    int fd = open(name, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return -1; }
    size_t n = 0;
    ssize_t got;
    while ((got = read(fd, file + n, FILE_LIMIT - n)) > 0 || (got < 0 && errno == EINTR)) if (got > 0) n += got;
    close(fd);
    if (got < 0 || n == FILE_LIMIT) return -1;
    // What is left of a longer file must not look like the rest of a character.
    memset(file + n, 0, 64);
    __mmask64 high = 0, cr = 0;
    bool clock = false;
    for (size_t i = 0; i < n; i += 64) {
        __mmask64 in = n - i < 64 ? ~0ull >> (64 - (n - i)) : ~0ull;
        __m512i v = _mm512_maskz_loadu_epi8(in, file + i);
        high |= _mm512_movepi8_mask(v);
        cr |= _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('\r'));
        if (clock) continue;
        // The buffer goes on after the file.
        __mmask64 a = _mm512_cmpeq_epi8_mask(v, _mm512_set1_epi8('_'));
        a &= _mm512_cmpeq_epi8_mask(_mm512_loadu_si512(file + i + 1), _mm512_set1_epi8('_'));
        __m512i third = _mm512_loadu_si512(file + i + 2);
        a &= _mm512_cmpeq_epi8_mask(third, _mm512_set1_epi8('D')) | _mm512_cmpeq_epi8_mask(third, _mm512_set1_epi8('T'));
        for (; a && !clock; a = _blsr_u64(a)) {
            const char *at = file + i + __builtin_ctzll(a);
            size_t left = file + n - at;
            clock = (left >= 8 && (!memcmp(at, "__DATE__", 8) || !memcmp(at, "__TIME__", 8))) ||
                    (left >= 13 && !memcmp(at, "__TIMESTAMP__", 13));
        }
    }
    facts[0] = n;
    facts[1] = !high;
    facts[2] = cr != 0;
    facts[3] = clock;
    return 0;
}

// The first of the (word, value) pairs that does not match the state, or their
// number if all do.
size_t pp_differs(const uint32_t *state, size_t words, const uint32_t *pairs, size_t cells) {
    (void)words;
    const __m512i even = _mm512_set_epi32(30, 28, 26, 24, 22, 20, 18, 16, 14, 12, 10, 8, 6, 4, 2, 0);
    const __m512i odd = _mm512_add_epi32(even, _mm512_set1_epi32(1));
    size_t n = cells / 2, i = 0;
    for (; i + 16 <= n; i += 16) {
        __m512i a = _mm512_loadu_si512(pairs + 2 * i), b = _mm512_loadu_si512(pairs + 2 * i + 16);
        __m512i live = _mm512_i32gather_epi32(_mm512_permutex2var_epi32(a, even, b), state, 4);
        __mmask16 other = _mm512_cmpneq_epi32_mask(live, _mm512_permutex2var_epi32(a, odd, b));
        if (other) return i + __builtin_ctz(other);
    }
    while (i < n && state[pairs[2 * i]] == pairs[2 * i + 1]) i++;
    return i;
}
#pragma clang attribute pop

void pp_assign(uint32_t *state, size_t words, const uint32_t *pairs, size_t cells) {
    (void)words;
    for (size_t i = 0; i < cells; i += 2) state[pairs[i]] = pairs[i + 1];
}

// Append the paths that this request has not met yet to order.
uint64_t pp_gather(uint32_t *met, size_t words, uint32_t request, const uint32_t *paths, size_t n,
                   uint32_t *order, size_t cap, uint64_t count) {
    if (count + n > cap || cap > words) abort();
    for (size_t i = 0; i < n; i++) {
        uint32_t path = paths[i];
        order[count] = path;
        count += met[path] != request;
        met[path] = request;
    }
    return count;
}

// A row of the word table in share.blood.
struct word { uint64_t a, b; uint32_t at, len, hash, spare; };

// Write a dependency file. Like a compiler, replace the contents in place
// without syncing the disk.
__attribute__((target("avx512f,avx512bw")))
int pp_depfile(const char *path, size_t len, const char *target, size_t target_len, const char *text, size_t bytes,
               const struct word *words, size_t count, const uint32_t *order, size_t n) {
    static char *buf;
    static size_t room;
    (void)bytes; (void)count;
    char name[4096];
    if (!len || len >= sizeof name) return -1;
    memcpy(name, path, len);
    name[len] = 0;
    size_t size = target_len + 2;
    for (size_t i = 0; i < n; i++) size += words[order[i]].len + 5;
    if (size > room) {
        free(buf);
        room = size + size / 2;
        if (!(buf = malloc(room))) { room = 0; return -1; }
    }
    char *to = buf;
    memcpy(to, target, target_len);
    to += target_len;
    *to++ = ':';
    for (size_t i = 0; i < n; i++) {
        const struct word *it = words + order[i];
        memcpy(to, " \\\n  ", 5);
        const char *src = text + it->at;
        size_t j = 0;
        for (; j + 64 <= it->len; j += 64) _mm512_storeu_si512(to + 5 + j, _mm512_loadu_si512(src + j));
        __mmask64 tail = (1ull << (it->len - j)) - 1;
        _mm512_mask_storeu_epi8(to + 5 + j, tail, _mm512_maskz_loadu_epi8(tail, src + j));
        to += 5 + it->len;
    }
    *to++ = '\n';
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) return -1;
    int rc = pp_write(fd, buf, to - buf);
    return close(fd) | rc;
}

int pp_memfd(void) { return memfd_create("coco", MFD_CLOEXEC); }

void pp_stop(pid_t pid) {
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
}

// Only the single-threaded launcher forks. The parent does not return a PID
// until the child has mapped the tables and signalled readiness.
int pp_fork(int *ready) {
    int ends[2];
    if (pipe2(ends, O_CLOEXEC)) return -1;
    pid_t parent = getpid(), pid = fork();
    if (!pid) {
        close(ends[0]);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent) _exit(70);
        *ready = ends[1];
        return 0;
    }
    close(ends[1]);
    struct pollfd p = {.fd = ends[0], .events = POLLIN};
    char byte;
    if (pid > 0 && (poll(&p, 1, 10000) <= 0 || read(ends[0], &byte, 1) != 1)) {
        pp_stop(pid);
        pid = -1;
    }
    close(ends[0]);
    return pid;
}

int pp_listen(const char *path, size_t len) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (len >= sizeof addr.sun_path) return -1;
    memcpy(addr.sun_path, path, len);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (bind(fd, (struct sockaddr *)&addr, sizeof addr) || listen(fd, 64)) {
        close(fd);
        return -1;
    }
    return fd;
}

// Linux SOCK_SEQPACKET preserves argv boundaries. Never relay the expanded text:
// the worker writes directly into the pipes sccache supplied to its child.
int pp_send(const char *path, size_t len, const void *buf, size_t n) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (len >= sizeof addr.sun_path || n > 131072) return -1;
    memcpy(addr.sun_path, path, len);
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
int pp_lock(int fd, off_t byte, bool on, bool wait) {
    struct flock l = {.l_type = on ? F_WRLCK : F_UNLCK, .l_whence = SEEK_SET, .l_start = byte, .l_len = 1};
    int rc = 0;
    while (fd >= 0 && (rc = fcntl(fd, wait ? F_SETLKW : F_SETLK, &l)) < 0 && errno == EINTR) {}
    return rc;
}

// What the workers of a pool do together: wait for requests, load files ahead of
// the scans that need them and hash large binaries. This lies in front of the
// shared tables. A worker that has left those keeps to the first part.
//
// One worker at a time accepts. The others watch for a while whether it leaves,
// then sleep until somebody rings. Waking a processor that sleeps takes longer
// than many requests, so a worker that has just finished keeps looking first.
enum { TASKS = 1 << 20, JOBS = 1 << 16, PIECES = 1 << 18, PIECE = 1 << 20 };
enum { WATCH_NS = 200000 };
enum { ACCEPT_NS = 300000 };
enum { HASHERS = 3 };

// One large file. Every inode is hashed once, in pieces that any worker can take.
struct job {
    _Alignas(64) uint64_t dev, ino, size;
    uint32_t first, count, void_, path;
    _Atomic uint32_t ready;
    _Alignas(64) _Atomic uint32_t next;
};
struct piece { uint32_t digest[4]; _Atomic uint32_t state; uint32_t pad[3]; };

// Tasks to load files. Most files below a condition turn out to be unnecessary,
// so they wait in a queue of their own.
struct queue {
    _Alignas(64) _Atomic uint32_t head;
    _Alignas(64) _Atomic uint32_t tail;
    _Atomic uint64_t task[TASKS];
};

struct pool {
    _Alignas(64) _Atomic uint32_t acceptor;
    _Alignas(64) _Atomic uint32_t watching, asleep;
    _Alignas(64) _Atomic uint32_t bell;
    _Alignas(64) _Atomic uint32_t jobs, open, pieces, hashing;
    struct job job[JOBS];
    struct piece piece[PIECES];
    struct queue queue[2];
};
static struct pool *pool;
static bool member;

size_t pp_pool_size(void) { return (sizeof(struct pool) + 4095) / 4096 * 4096; }

// Without a descriptor the worker is alone.
bool pp_pool_open(int fd) {
    pool = mmap(NULL, sizeof *pool, PROT_READ | PROT_WRITE,
                MAP_NORESERVE | (fd < 0 ? MAP_PRIVATE | MAP_ANONYMOUS : MAP_SHARED), fd, 0);
    member = pool != MAP_FAILED;
    return member;
}

void pp_pool_leave(void) { member = false; }

static uint64_t nanos(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static void rest(int n) { while (n--) _mm_pause(); }

// The launcher waits for its workers only at the end. Until then a dead one
// remains as a zombie, which kill(pid, 0) still finds.
static bool dead(pid_t pid) {
    int fd = syscall(SYS_pidfd_open, pid, 0);
    if (fd < 0) return errno == ESRCH;
    struct pollfd p = {.fd = fd, .events = POLLIN};
    bool gone = poll(&p, 1, 0) > 0;
    close(fd);
    return gone;
}

// Wake up to n sleeping workers.
void pp_ring(uint32_t n) {
    uint32_t asleep = atomic_load(&pool->asleep);
    if (!asleep || !n) return;
    atomic_fetch_add(&pool->bell, 1);
    syscall(SYS_futex, &pool->bell, FUTEX_WAKE, n < asleep ? n : asleep, NULL, NULL, 0);
}

void pp_push(uint64_t task, bool late) {
    struct queue *q = &pool->queue[late];
    uint32_t at = atomic_fetch_add(&q->tail, 1);
    if (at < TASKS) atomic_store_explicit(&q->task[at], task, memory_order_release);
    else atomic_store(&q->tail, TASKS);
}

static bool queued(struct queue *q) {
    uint32_t at = atomic_load(&q->head);
    return at < atomic_load(&q->tail) && at < TASKS && atomic_load(&q->task[at]);
}

// Take a task. Only idle workers take the late ones, some of which are large.
uint64_t pp_pop(bool idle) {
    for (int late = 0; member && late <= idle; late++) {
        struct queue *q = &pool->queue[late];
        uint32_t at = atomic_load(&q->head);
        while (at < atomic_load(&q->tail) && at < TASKS) {
            uint64_t task = atomic_load_explicit(&q->task[at], memory_order_acquire);
            if (!task) break;
            if (atomic_compare_exchange_weak(&q->head, &at, at + 1)) return task;
        }
    }
    return 0;
}

// The oldest job with a piece that nobody has taken, plus 1.
static uint32_t open_job(void) {
    uint32_t at = atomic_load(&pool->open), n = atomic_load(&pool->jobs);
    while (at < n && at < JOBS) {
        struct job *job = &pool->job[at];
        if (!atomic_load_explicit(&job->ready, memory_order_acquire)) break;
        if (job->path && atomic_load(&job->next) < job->count) return at + 1;
        if (atomic_compare_exchange_strong(&pool->open, &at, at + 1)) at++;
    }
    return 0;
}

uint32_t pp_open_job(void) { return member ? open_job() : 0; }
uint32_t pp_job_path(uint32_t id) { return pool->job[id - 1].path; }

// What to help with: -2 for a task, -2 minus the number of a job, or 0. The first
// requests need the digest of the compiler as well as their headers, so some
// workers start on that at once.
static int work(void) {
    if (!member) return 0;
    uint32_t job = open_job();
    if (job && atomic_load(&pool->hashing) < HASHERS) return -2 - (int)job;
    if (queued(&pool->queue[0])) return -2;
    if (job) return -2 - (int)job;
    return queued(&pool->queue[1]) ? -2 : 0;
}

// The next thing to do: a connection, -1 if there will be none, -2 to take a
// task, or -2 minus the number of a job to help with.
int pp_next(int listener) {
    pid_t self = getpid();
    static bool ready;
    if (!ready) {
        int flags = fcntl(listener, F_GETFL);
        if (flags < 0 || fcntl(listener, F_SETFL, flags | O_NONBLOCK)) return -1;
        ready = true;
    }
    uint64_t start = nanos();
    bool watching = false;
    for (;;) {
        uint32_t none = 0;
        if (!atomic_load(&pool->acceptor) && atomic_compare_exchange_strong(&pool->acceptor, &none, self)) {
            if (watching) atomic_fetch_sub(&pool->watching, 1);
            start = nanos();
            int fd;
            while ((fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC)) < 0) {
                if (errno != EAGAIN && errno != EINTR && errno != ECONNABORTED) return -1;
                if (nanos() - start < ACCEPT_NS) { rest(4); continue; }
                struct pollfd p = {.fd = listener, .events = POLLIN};
                poll(&p, 1, -1);
            }
            atomic_store(&pool->acceptor, 0);
            if (!atomic_load(&pool->watching)) pp_ring(1);
            return fd;
        }
        int found = work();
        if (found) {
            if (watching) atomic_fetch_sub(&pool->watching, 1);
            return found;
        }
        if (!watching) { atomic_fetch_add(&pool->watching, 1); watching = true; }
        if (nanos() - start < WATCH_NS) { rest(4); continue; }
        // Look once more after announcing the sleep, so that no bell is missed.
        uint32_t bell = atomic_load(&pool->bell);
        atomic_fetch_add(&pool->asleep, 1);
        atomic_fetch_sub(&pool->watching, 1);
        watching = false;
        uint32_t holder = atomic_load(&pool->acceptor);
        if (holder && !work()) {
            struct timespec limit = {.tv_sec = 1};
            long rc = syscall(SYS_futex, &pool->bell, FUTEX_WAIT, bell, &limit, NULL, 0);
            // Take over from a worker that died while it was accepting.
            if (rc < 0 && errno == ETIMEDOUT && dead(holder))
                atomic_compare_exchange_strong(&pool->acceptor, &holder, 0);
        }
        atomic_fetch_sub(&pool->asleep, 1);
        start = nanos();
    }
}

// Pass time until another worker is done. n counts the calls so far. Returns the
// next count, or 0 if that worker takes so long that it may have died.
uint32_t pp_pause(uint32_t n) {
    if (n < 2000) rest(4);
    else {
        struct timespec t = {.tv_nsec = 50000};
        nanosleep(&t, NULL);
    }
    return n < 4000 ? n + 1 : 0;
}

// Find or enter the job for a file. Returns its number plus 1, or 0. Sets fresh
// if no other worker had entered it.
uint32_t pp_job(const char *path, size_t len, uint32_t word, uint32_t *fresh, size_t cells) {
    if (cells != 1) abort();
    if (!len || path[0] != '/' || len >= 4096) return 0;
    char name[4096];
    memcpy(name, path, len);
    name[len] = 0;
    struct stat st;
    if (stat(name, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) return 0;
    uint64_t count = ((uint64_t)st.st_size + PIECE - 1) / PIECE;
    if (count > PIECES) return 0;
    uint32_t at = atomic_fetch_add(&pool->jobs, 1);
    if (at >= JOBS) return 0;
    struct job *job = &pool->job[at];
    job->dev = st.st_dev;
    job->ino = st.st_ino;
    job->size = st.st_size;
    // Of several workers that enter the same file, the first one counts.
    for (uint32_t i = 0; i < at; i++) {
        struct job *other = &pool->job[i];
        // A job that never gets ready has lost its worker. Then the file may be
        // hashed twice.
        uint32_t n = 1;
        while (n && !atomic_load_explicit(&other->ready, memory_order_acquire)) n = pp_pause(n);
        if (n && !other->void_ && other->dev == job->dev && other->ino == job->ino) {
            job->void_ = 1;
            atomic_store_explicit(&job->ready, 1, memory_order_release);
            return i + 1;
        }
    }
    job->first = atomic_fetch_add(&pool->pieces, (uint32_t)count);
    if (job->first + count > PIECES) job->void_ = 1; else job->count = count;
    // Publish the path with the job. A private table's words have no meaning
    // to the rest of the pool, so its owner must hash the file itself.
    job->path = member ? word : 0;
    atomic_store_explicit(&job->ready, 1, memory_order_release);
    if (job->void_) return 0;
    if (member) pp_ring(count);
    *fresh = 1;
    return at + 1;
}

#pragma clang attribute push(__attribute__((target("avx512f,avx512bw,avx512dq,avx512vl,avx2,bmi,bmi2,popcnt"))), apply_to=function)
static void hash_piece(struct job *job, uint32_t k, const char *path, size_t len) {
    static uint64_t dev, ino;
    static int fd = -1;
    struct piece *piece = &pool->piece[job->first + k];
    if (fd < 0 || dev != job->dev || ino != job->ino) {
        char name[4096];
        if (fd >= 0) close(fd);
        memcpy(name, path, len);
        name[len] = 0;
        fd = open(name, O_RDONLY | O_CLOEXEC);
        dev = job->dev;
        ino = job->ino;
    }
    uint64_t at = (uint64_t)k * PIECE;
    size_t n = job->size - at < PIECE ? job->size - at : PIECE;
    void *p = mmap(NULL, n, PROT_READ, MAP_SHARED | MAP_POPULATE, fd, at);
    if (p == MAP_FAILED) { atomic_store(&piece->state, 2); return; }
    pp_hash(p, n, piece->digest, 4);
    munmap(p, n);
    atomic_store_explicit(&piece->state, 1, memory_order_release);
}

// Hash up to n pieces of a file that nobody has taken.
void pp_help(uint32_t id, const char *path, size_t len, uint32_t n) {
    struct job *job = &pool->job[id - 1];
    if (!len || len >= 4096) return;
    atomic_fetch_add(&pool->hashing, 1);
    while (n-- && atomic_load(&job->next) < job->count) {
        uint32_t k = atomic_fetch_add(&job->next, 1);
        if (k < job->count) hash_piece(job, k, path, len);
    }
    atomic_fetch_sub(&pool->hashing, 1);
}

// The digest of a file: the hash of its size and of the digests of its pieces.
int pp_digest(uint32_t id, const char *path, size_t len, uint32_t *out, size_t words) {
    if (words != 4) abort();
    struct job *job = &pool->job[id - 1];
    pp_help(id, path, len, job->count);
    XXH3_state_t state;
    XXH3_128bits_reset(&state);
    XXH3_128bits_update(&state, &job->size, sizeof job->size);
    for (uint32_t k = 0, n = 1; k < job->count; k++) {
        struct piece *piece = &pool->piece[job->first + k];
        while (!atomic_load_explicit(&piece->state, memory_order_acquire))
            if (!(n = pp_pause(n))) { hash_piece(job, k, path, len); n = 1; }
        if (atomic_load(&piece->state) != 1) return -1;
        XXH3_128bits_update(&state, piece->digest, sizeof piece->digest);
    }
    XXH128_hash_t h = XXH3_128bits_digest(&state);
    memcpy(out, &h, sizeof h);
    return 0;
}
#pragma clang attribute pop
