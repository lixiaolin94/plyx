#define _GNU_SOURCE
#include "pico_xr_ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) || defined(__ANDROID__)
#include <linux/futex.h>
#include <sys/syscall.h>
#endif

#ifndef SOCK_SEQPACKET
#define SOCK_SEQPACKET SOCK_DGRAM
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

int64_t pico_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

uint32_t pico_atomic_load_u32(const volatile uint32_t *addr) {
    return __atomic_load_n(addr, __ATOMIC_ACQUIRE);
}

void pico_atomic_store_u32(volatile uint32_t *addr, uint32_t val) {
    __atomic_store_n(addr, val, __ATOMIC_RELEASE);
}

uint64_t pico_atomic_load_u64(const volatile uint64_t *addr) {
    return __atomic_load_n(addr, __ATOMIC_ACQUIRE);
}

void pico_atomic_store_u64(volatile uint64_t *addr, uint64_t val) {
    __atomic_store_n(addr, val, __ATOMIC_RELEASE);
}

int pico_futex_wait_u32(volatile uint32_t *addr, uint32_t expected, int64_t timeout_ns) {
#if defined(__linux__) || defined(__ANDROID__)
    struct timespec ts;
    struct timespec *tsp = NULL;
    if (timeout_ns >= 0) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000LL);
        ts.tv_nsec = (long)(timeout_ns % 1000000000LL);
        tsp = &ts;
    }
    /* Note: FUTEX_WAIT (NOT FUTEX_WAIT_PRIVATE) is mandatory across processes! */
    long r = syscall(SYS_futex, (uint32_t *)addr, FUTEX_WAIT, expected, tsp, NULL, 0);
    if (r == 0) return 0;
    if (errno == EAGAIN) return 0; /* Value already changed */
    if (errno == ETIMEDOUT) return -ETIMEDOUT;
    if (errno == EINTR) return -EINTR;
    return -errno;
#else
    int64_t deadline = (timeout_ns >= 0) ? (pico_now_ns() + timeout_ns) : INT64_MAX;
    while (pico_atomic_load_u32(addr) == expected) {
        if (pico_now_ns() >= deadline) return -ETIMEDOUT;
        struct timespec req = {0, 100000}; /* 100 us */
        nanosleep(&req, NULL);
    }
    return 0;
#endif
}

int pico_futex_wake_u32(volatile uint32_t *addr, int count) {
#if defined(__linux__) || defined(__ANDROID__)
    long r = syscall(SYS_futex, (uint32_t *)addr, FUTEX_WAKE, count, NULL, NULL, 0);
    return (r < 0) ? -errno : (int)r;
#else
    (void)addr;
    (void)count;
    return 0;
#endif
}

int pico_shm_create(const char *fallback_path, size_t size, int *out_fd, void **out_ptr) {
    if (!out_fd || !out_ptr || size == 0) return -EINVAL;
    int fd = -1;

#if defined(__linux__) && defined(SYS_memfd_create)
    fd = (int)syscall(SYS_memfd_create, "pico_xr_shm", 0x0001u /* MFD_CLOEXEC */);
#endif
    if (fd < 0 && fallback_path && fallback_path[0] != '\0') {
        unlink(fallback_path);
        fd = open(fallback_path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        if (fd >= 0) {
            /* Keep path unlinked or linked? Unlinking keeps inode alive across
             * SCM_RIGHTS fd passing and avoids stale disk clutter. */
            unlink(fallback_path);
        }
    }
    if (fd < 0) return -errno;

    if (ftruncate(fd, (off_t)size) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }

    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) {
        int e = errno;
        close(fd);
        return -e;
    }
    memset(ptr, 0, size);
    *out_fd = fd;
    *out_ptr = ptr;
    return 0;
}

int pico_shm_map_fd(int fd, size_t size, void **out_ptr) {
    if (fd < 0 || !out_ptr || size == 0) return -EINVAL;
    void *ptr = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ptr == MAP_FAILED) return -errno;
    *out_ptr = ptr;
    return 0;
}

void pico_shm_unmap(void *ptr, size_t size) {
    if (ptr && ptr != MAP_FAILED && size > 0) {
        munmap(ptr, size);
    }
}

static int sock_type_preferred(void) {
#if defined(__linux__) || defined(__ANDROID__)
    return SOCK_SEQPACKET;
#else
    /* macOS AF_UNIX does not support SOCK_SEQPACKET; use SOCK_STREAM for host tests */
    return SOCK_STREAM;
#endif
}

int pico_ipc_listen(const char *socket_path) {
    if (!socket_path || strlen(socket_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        return -EINVAL;
    }
    unlink(socket_path);
    int fd = socket(AF_UNIX, sock_type_preferred(), 0);
    if (fd < 0) return -errno;

    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int e = errno;
        close(fd);
        return -e;
    }
    chmod(socket_path, 0660);
    if (listen(fd, 4) != 0) {
        int e = errno;
        close(fd);
        unlink(socket_path);
        return -e;
    }
    return fd;
}

int pico_ipc_accept(int listen_fd, int timeout_ms) {
    if (listen_fd < 0) return -EINVAL;
    if (timeout_ms >= 0) {
        struct pollfd pfd;
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) return -ETIMEDOUT;
        if (pr < 0) return -errno;
    }
    int cfd = accept(listen_fd, NULL, NULL);
    if (cfd < 0) return -errno;
    int flags = fcntl(cfd, F_GETFD, 0);
    if (flags >= 0) fcntl(cfd, F_SETFD, flags | FD_CLOEXEC);
    return cfd;
}

int pico_ipc_connect(const char *socket_path, int timeout_ms) {
    if (!socket_path || strlen(socket_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) {
        return -EINVAL;
    }
    int64_t deadline = (timeout_ms >= 0) ? (pico_now_ns() + (int64_t)timeout_ms * 1000000LL) : INT64_MAX;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, socket_path, sizeof(addr.sun_path) - 1);

    for (;;) {
        int fd = socket(AF_UNIX, sock_type_preferred(), 0);
        if (fd < 0) return -errno;
        int flags = fcntl(fd, F_GETFD, 0);
        if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);

        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            return fd;
        }
        int e = errno;
        close(fd);
        if (pico_now_ns() >= deadline) return -e;
        struct timespec req = {0, 10000000}; /* 10 ms */
        nanosleep(&req, NULL);
    }
}

int pico_ipc_send_msg(int sock_fd, const pico_ipc_ctrl_msg_t *msg,
                      const int *fds, int num_fds) {
    if (sock_fd < 0 || !msg || num_fds < 0 || num_fds > 16) return -EINVAL;

    struct iovec iov;
    iov.iov_base = (void *)msg;
    iov.iov_len = sizeof(*msg);

    struct msghdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;

    char cbuf[CMSG_SPACE(sizeof(int) * 16)];
    if (fds && num_fds > 0) {
        memset(cbuf, 0, sizeof(cbuf));
        hdr.msg_control = cbuf;
        hdr.msg_controllen = (socklen_t)CMSG_SPACE((size_t)num_fds * sizeof(int));
        struct cmsghdr *cmsg = CMSG_FIRSTHDR(&hdr);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type = SCM_RIGHTS;
        cmsg->cmsg_len = (socklen_t)CMSG_LEN((size_t)num_fds * sizeof(int));
        memcpy(CMSG_DATA(cmsg), fds, (size_t)num_fds * sizeof(int));
    }

    ssize_t n;
    do {
        n = sendmsg(sock_fd, &hdr, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    if (n != (ssize_t)sizeof(*msg)) {
        return (n < 0) ? -errno : -EIO;
    }
    return 0;
}

int pico_ipc_recv_msg(int sock_fd, pico_ipc_ctrl_msg_t *msg,
                      int *out_fds, int max_fds, int *out_num_fds,
                      int nonblocking) {
    if (sock_fd < 0 || !msg) return -EINVAL;
    if (out_num_fds) *out_num_fds = 0;

    struct iovec iov;
    iov.iov_base = msg;
    iov.iov_len = sizeof(*msg);

    char cbuf[CMSG_SPACE(sizeof(int) * 16)];
    memset(cbuf, 0, sizeof(cbuf));

    struct msghdr hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    hdr.msg_control = cbuf;
    hdr.msg_controllen = sizeof(cbuf);

    int flags = nonblocking ? MSG_DONTWAIT : 0;
#ifdef MSG_CMSG_CLOEXEC
    flags |= MSG_CMSG_CLOEXEC;
#endif
    ssize_t n;
    do {
        n = recvmsg(sock_fd, &hdr, flags);
    } while (n < 0 && errno == EINTR);

    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return -EAGAIN;
        return -errno;
    }
    if (n == 0) return -EPIPE;
    if (n != (ssize_t)sizeof(*msg)) return -EIO;

    int received_fds = 0;
    for (struct cmsghdr *cmsg = CMSG_FIRSTHDR(&hdr); cmsg != NULL; cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
        if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
            size_t data_bytes = (size_t)cmsg->cmsg_len - (size_t)CMSG_LEN(0);
            int nf = (int)(data_bytes / sizeof(int));
            int *fd_arr = (int *)CMSG_DATA(cmsg);
            for (int i = 0; i < nf; ++i) {
                if (out_fds && received_fds < max_fds) {
                    out_fds[received_fds++] = fd_arr[i];
                } else {
                    close(fd_arr[i]);
                }
            }
        }
    }
    if (out_num_fds) *out_num_fds = received_fds;
    return 0;
}

uint32_t pico_audio_ring_write(pico_audio_ring_t *ring, const float *interleaved_lr,
                               uint32_t frame_count) {
    if (!ring || !interleaved_lr || frame_count == 0) return 0;
    uint32_t w = pico_atomic_load_u32(&ring->write_frame);
    uint32_t r = pico_atomic_load_u32(&ring->read_frame);
    uint32_t used = w - r;
    uint32_t avail = (used < PICO_AUDIO_RING_FRAMES) ? (PICO_AUDIO_RING_FRAMES - used) : 0;
    if (frame_count > avail) {
        ring->overrun_count++;
        frame_count = avail;
    }
    for (uint32_t i = 0; i < frame_count; ++i) {
        uint32_t idx = ((w + i) & PICO_AUDIO_RING_MASK) * PICO_AUDIO_CHANNELS;
        ring->samples[idx + 0] = interleaved_lr[i * 2 + 0];
        ring->samples[idx + 1] = interleaved_lr[i * 2 + 1];
    }
    pico_atomic_store_u32(&ring->write_frame, w + frame_count);
    return frame_count;
}

uint32_t pico_audio_ring_read(pico_audio_ring_t *ring, float *out_interleaved_lr,
                              uint32_t frame_count) {
    if (!ring || !out_interleaved_lr || frame_count == 0) return 0;
    uint32_t w = pico_atomic_load_u32(&ring->write_frame);
    uint32_t r = pico_atomic_load_u32(&ring->read_frame);
    uint32_t avail = w - r;
    uint32_t to_read = (frame_count <= avail) ? frame_count : avail;

    for (uint32_t i = 0; i < to_read; ++i) {
        uint32_t idx = ((r + i) & PICO_AUDIO_RING_MASK) * PICO_AUDIO_CHANNELS;
        out_interleaved_lr[i * 2 + 0] = ring->samples[idx + 0];
        out_interleaved_lr[i * 2 + 1] = ring->samples[idx + 1];
    }
    if (to_read < frame_count) {
        memset(out_interleaved_lr + to_read * 2, 0,
               (size_t)(frame_count - to_read) * 2 * sizeof(float));
        ring->underrun_count++;
    }
    pico_atomic_store_u32(&ring->read_frame, r + to_read);
    return to_read;
}
