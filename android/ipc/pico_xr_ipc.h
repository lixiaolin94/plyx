#ifndef PICO_XR_IPC_H
#define PICO_XR_IPC_H

#include "pico_xr_protocol.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Monotonic clock in nanoseconds */
int64_t pico_now_ns(void);

/* Cross-platform futex wait/wake (real Linux SYS_futex on Linux/Android,
 * short polling fallback on macOS host unit tests) */
int pico_futex_wait_u32(volatile uint32_t *addr, uint32_t expected, int64_t timeout_ns);
int pico_futex_wake_u32(volatile uint32_t *addr, int count);

/* Atomic load/store helpers with acquire/release semantics */
uint32_t pico_atomic_load_u32(const volatile uint32_t *addr);
void     pico_atomic_store_u32(volatile uint32_t *addr, uint32_t val);
uint64_t pico_atomic_load_u64(const volatile uint64_t *addr);
void     pico_atomic_store_u64(volatile uint64_t *addr, uint64_t val);

/* Shared memory creation/mapping (uses memfd_create on Linux/Android with
 * file-backed fallback if memfd is unavailable) */
int  pico_shm_create(const char *fallback_path, size_t size, int *out_fd, void **out_ptr);
int  pico_shm_map_fd(int fd, size_t size, void **out_ptr);
void pico_shm_unmap(void *ptr, size_t size);

/* AF_UNIX SOCK_SEQPACKET server/client & SCM_RIGHTS fd passing */
int pico_ipc_listen(const char *socket_path);
int pico_ipc_accept(int listen_fd, int timeout_ms);
int pico_ipc_connect(const char *socket_path, int timeout_ms);

int pico_ipc_send_msg(int sock_fd, const pico_ipc_ctrl_msg_t *msg,
                      const int *fds, int num_fds);
int pico_ipc_recv_msg(int sock_fd, pico_ipc_ctrl_msg_t *msg,
                      int *out_fds, int max_fds, int *out_num_fds,
                      int nonblocking);

/* Lock-free SPSC audio ring helpers (Guest writes, Host AAudio reads) */
uint32_t pico_audio_ring_write(pico_audio_ring_t *ring, const float *interleaved_lr,
                               uint32_t frame_count);
uint32_t pico_audio_ring_read(pico_audio_ring_t *ring, float *out_interleaved_lr,
                              uint32_t frame_count);

#ifdef __cplusplus
}
#endif

#endif /* PICO_XR_IPC_H */
