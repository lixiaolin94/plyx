/*
 * pico_exec.c — Clean-room freestanding AArch64 PIE launcher for glibc ld.so
 * inside Android's seccomp sandbox (PICO Space Pro / SM8850P ARMv9.2 Oryon).
 *
 * Installs a SIGSYS handler (translating accept->accept4 and returning -ENOSYS
 * for other seccomp-trapped syscalls) and manually maps the glibc dynamic
 * linker into the current process so the signal handler survives into the
 * guest process (execve would reset signal dispositions to SIG_DFL).
 *
 * ARMv8.4 SIGILL instruction emulation and AT_HWCAP masking are intentionally
 * omitted: SM8850P (Oryon ARMv9.2) natively executes LSE, FCMA, JSCVT, LRCPC,
 * and FlagM instructions.
 *
 * Necessity-proof toggle:
 *   PICO_EXEC_DISABLE_SIGSYS=1  -> skip installing the SIGSYS handler
 */

#include <stdint.h>
#include <stddef.h>

/* Linux AArch64 syscall numbers */
#define SYS_openat          56
#define SYS_close           57
#define SYS_write           64
#define SYS_pread64         67
#define SYS_exit_group      94
#define SYS_kill            129
#define SYS_rt_sigaction    134
#define SYS_rt_sigprocmask  135
#define SYS_prctl           167
#define SYS_getpid          172
#define SYS_accept          202
#define SYS_mmap            222
#define SYS_mprotect        226
#define SYS_accept4         242

/* Constants */
#define AT_FDCWD            (-100L)
#define O_RDONLY            0
#define O_CLOEXEC           02000000
#define PROT_NONE           0x0
#define PROT_READ           0x1
#define PROT_WRITE          0x2
#define PROT_EXEC           0x4
#define MAP_PRIVATE         0x02
#define MAP_FIXED           0x10
#define MAP_ANONYMOUS       0x20
#define SIGSYS_NUM          31
#define SIG_UNBLOCK         1
#define SA_SIGINFO_FLAG     4
#define SYS_SECCOMP_CODE    1
#define ENOSYS_VAL          38
#define PR_SET_NAME_OP      15

/* ELF64 types & constants */
#define EI_NIDENT           16
#define ET_DYN              3
#define EM_AARCH64          183
#define PT_LOAD             1
#define PF_X                0x1
#define PF_W                0x2
#define PF_R                0x4

/* Auxiliary vector types */
#define AT_NULL             0
#define AT_PHDR             3
#define AT_PHENT            4
#define AT_PHNUM            5
#define AT_PAGESZ           6
#define AT_BASE             7
#define AT_ENTRY            9
#define AT_EXECFN           31

typedef struct {
    uint8_t  e_ident[EI_NIDENT];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint64_t e_entry;
    uint64_t e_phoff;
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} Elf64_Ehdr;

typedef struct {
    uint32_t p_type;
    uint32_t p_flags;
    uint64_t p_offset;
    uint64_t p_vaddr;
    uint64_t p_paddr;
    uint64_t p_filesz;
    uint64_t p_memsz;
    uint64_t p_align;
} Elf64_Phdr;

typedef struct {
    uint64_t a_type;
    uint64_t a_val;
} Elf64_auxv_t;

struct kernel_sigaction {
    void     (*sa_handler_fn)(int, void *, void *);
    uint64_t sa_flags;
    void     (*sa_restorer)(void);
    uint64_t sa_mask;
};

static inline long raw_syscall6(long nr, long a0, long a1, long a2,
                                long a3, long a4, long a5) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    register long x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory", "cc");
    return x0;
}

static inline int is_syscall_err(long r) {
    return (unsigned long)r > (unsigned long)-4096UL;
}

/* Provide freestanding memset/memcpy so compiler-emitted calls resolve internally */
void *memset(void *dst, int c, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)c;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}

static size_t c_strlen(const char *s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}

static int c_streq(const char *a, const char *b) {
    while (*a && *b && *a == *b) { ++a; ++b; }
    return *a == '\0' && *b == '\0';
}

static void write_stderr(const char *s) {
    size_t n = c_strlen(s);
    if (n > 0) {
        (void)raw_syscall6(SYS_write, 2, (long)s, (long)n, 0, 0, 0);
    }
}

static void write_uint(uint64_t v) {
    char buf[24];
    int pos = 23;
    buf[pos] = '\0';
    do {
        buf[--pos] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0 && pos > 0);
    write_stderr(&buf[pos]);
}

static __attribute__((noreturn)) void die(const char *msg, const char *detail) {
    write_stderr("[pico_exec] ");
    write_stderr(msg);
    if (detail) {
        write_stderr(": ");
        write_stderr(detail);
    }
    write_stderr("\n");
    raw_syscall6(SYS_exit_group, 127, 0, 0, 0, 0, 0);
    for (;;) { __asm__ volatile("brk #0"); }
}

/* One-time logging bitmap for syscalls 0..511 */
static volatile uint64_t g_logged_syscalls[8];

static void sigsys_handler(int sig, void *si_ptr, void *uc_ptr) {
    const uint8_t *si = (const uint8_t *)si_ptr;
    uint8_t *uc = (uint8_t *)uc_ptr;

    /* siginfo_t->si_code is int at offset 8 */
    int32_t si_code = *(const int32_t *)(si + 8);
    if (si_code != SYS_SECCOMP_CODE) {
        struct kernel_sigaction dfl;
        memset(&dfl, 0, sizeof(dfl));
        raw_syscall6(SYS_rt_sigaction, sig, (long)&dfl, 0, 8, 0, 0);
        long pid = raw_syscall6(SYS_getpid, 0, 0, 0, 0, 0, 0);
        raw_syscall6(SYS_kill, pid, sig, 0, 0, 0, 0);
        return;
    }

    /*
     * Linux AArch64 ucontext_t layout:
     *   uc_mcontext starts at offset 0xb0 (fault_address at +0xb0)
     *   uc_mcontext.regs[0..30] starts at offset 0xb8
     *   regs[8] (syscall nr) is at 0xb8 + 8*8 = 0xf8
     */
    uint64_t *regs = (uint64_t *)(uc + 0xb8);
    uint64_t nr = regs[8];

    /* Android seccomp blocks accept(202) while allowing accept4(242) */
    if (nr == SYS_accept) {
        long r = raw_syscall6(SYS_accept4,
                              (long)regs[0], (long)regs[1], (long)regs[2],
                              0, 0, 0);
        regs[0] = (uint64_t)r;
        return;
    }

    regs[0] = (uint64_t)(-(long)ENOSYS_VAL);

    if (nr < 512) {
        uint64_t word = nr >> 6;
        uint64_t bit = 1ULL << (nr & 63);
        uint64_t prev = __atomic_fetch_or(&g_logged_syscalls[word], bit, __ATOMIC_RELAXED);
        if ((prev & bit) == 0) {
            write_stderr("[pico_exec] seccomp blocked syscall ");
            write_uint(nr);
            write_stderr("; returning ENOSYS\n");
        }
    }
}

static int env_has_flag(char **envp, const char *kv) {
    for (size_t i = 0; envp[i] != NULL; ++i) {
        if (c_streq(envp[i], kv)) return 1;
    }
    return 0;
}

static int phdr_flags_to_prot(uint32_t pf) {
    int prot = 0;
    if (pf & PF_R) prot |= PROT_READ;
    if (pf & PF_W) prot |= PROT_WRITE;
    if (pf & PF_X) prot |= PROT_EXEC;
    return prot;
}

__attribute__((used, noreturn))
static void pico_exec_main(uint64_t *orig_sp) {
    uint64_t argc = orig_sp[0];
    char **argv = (char **)&orig_sp[1];
    char **envp = argv + argc + 1;

    size_t envc = 0;
    while (envp[envc] != NULL) ++envc;

    Elf64_auxv_t *auxv = (Elf64_auxv_t *)(envp + envc + 1);
    uint64_t pagesz = 4096;
    size_t auxc = 0;
    while (auxv[auxc].a_type != AT_NULL) {
        if (auxv[auxc].a_type == AT_PAGESZ && auxv[auxc].a_val != 0) {
            pagesz = auxv[auxc].a_val;
        }
        ++auxc;
    }

    if (argc < 2) {
        die("usage: libpico_exec.so <glibc loader> [arguments...]", NULL);
    }

    /* Install SIGSYS handler unless disabled for necessity-proof testing */
    if (!env_has_flag(envp, "PICO_EXEC_DISABLE_SIGSYS=1")) {
        struct kernel_sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler_fn = sigsys_handler;
        sa.sa_flags = SA_SIGINFO_FLAG;
        long r = raw_syscall6(SYS_rt_sigaction, SIGSYS_NUM, (long)&sa, 0, 8, 0, 0);
        if (is_syscall_err(r)) {
            die("cannot install SIGSYS handler", NULL);
        }
        uint64_t sigmask = 1ULL << (SIGSYS_NUM - 1);
        (void)raw_syscall6(SYS_rt_sigprocmask, SIG_UNBLOCK, (long)&sigmask, 0, 8, 0, 0);
    } else {
        write_stderr("[pico_exec] SIGSYS handler DISABLED via PICO_EXEC_DISABLE_SIGSYS=1\n");
    }

    const char *loader_path = argv[1];
    long fd = raw_syscall6(SYS_openat, AT_FDCWD, (long)loader_path, O_RDONLY | O_CLOEXEC, 0, 0, 0);
    if (is_syscall_err(fd)) {
        die("cannot open loader", loader_path);
    }

    Elf64_Ehdr ehdr;
    long nread = raw_syscall6(SYS_pread64, fd, (long)&ehdr, sizeof(ehdr), 0, 0, 0);
    if (nread != (long)sizeof(ehdr) ||
        ehdr.e_ident[0] != 0x7f || ehdr.e_ident[1] != 'E' ||
        ehdr.e_ident[2] != 'L'  || ehdr.e_ident[3] != 'F' ||
        ehdr.e_ident[4] != 2    || ehdr.e_type != ET_DYN ||
        ehdr.e_machine != EM_AARCH64 ||
        ehdr.e_phentsize != sizeof(Elf64_Phdr) ||
        ehdr.e_phnum == 0 || ehdr.e_phnum > 32) {
        die("not an AArch64 position-independent ELF", loader_path);
    }

    Elf64_Phdr phdrs[32];
    size_t ph_bytes = (size_t)ehdr.e_phnum * sizeof(Elf64_Phdr);
    nread = raw_syscall6(SYS_pread64, fd, (long)phdrs, (long)ph_bytes, (long)ehdr.e_phoff, 0, 0);
    if (nread != (long)ph_bytes) {
        die("cannot read program headers", loader_path);
    }

    uint64_t page_mask = ~(pagesz - 1);
    uint64_t min_vaddr = ~0ULL;
    uint64_t max_vaddr = 0;
    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;
        uint64_t seg_start = phdrs[i].p_vaddr & page_mask;
        uint64_t seg_end = (phdrs[i].p_vaddr + phdrs[i].p_memsz + pagesz - 1) & page_mask;
        if (seg_start < min_vaddr) min_vaddr = seg_start;
        if (seg_end > max_vaddr) max_vaddr = seg_end;
    }
    if (max_vaddr <= min_vaddr) {
        die("no loadable segments", loader_path);
    }

    uint64_t span = max_vaddr - min_vaddr;
    long base_map = raw_syscall6(SYS_mmap, 0, (long)span, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (is_syscall_err(base_map)) {
        die("cannot reserve address space", loader_path);
    }

    uint64_t load_bias = (uint64_t)base_map - min_vaddr;
    uint64_t phdr_vaddr = 0;

    for (uint16_t i = 0; i < ehdr.e_phnum; ++i) {
        if (phdrs[i].p_type != PT_LOAD) continue;

        int prot = phdr_flags_to_prot(phdrs[i].p_flags);
        uint64_t seg_vstart = phdrs[i].p_vaddr & page_mask;
        uint64_t file_off = phdrs[i].p_offset & page_mask;
        uint64_t file_end = phdrs[i].p_vaddr + phdrs[i].p_filesz;
        uint64_t mem_end = phdrs[i].p_vaddr + phdrs[i].p_memsz;
        uint64_t file_page_end = (file_end + pagesz - 1) & page_mask;
        uint64_t mem_page_end = (mem_end + pagesz - 1) & page_mask;

        if (phdrs[i].p_filesz > 0) {
            long m = raw_syscall6(SYS_mmap,
                                  (long)(load_bias + seg_vstart),
                                  (long)(file_end - seg_vstart),
                                  prot,
                                  MAP_PRIVATE | MAP_FIXED,
                                  fd,
                                  (long)file_off);
            if (is_syscall_err(m)) {
                die("cannot map segment", loader_path);
            }
        }

        /* Zero partial BSS tail on the last file-backed page */
        if (phdrs[i].p_memsz > phdrs[i].p_filesz) {
            if (phdrs[i].p_filesz > 0 && file_end < file_page_end) {
                uint64_t tail_page = load_bias + (file_end & page_mask);
                if ((prot & PROT_WRITE) == 0) {
                    (void)raw_syscall6(SYS_mprotect, (long)tail_page, (long)pagesz,
                                       prot | PROT_WRITE, 0, 0, 0);
                }
                uint8_t *z = (uint8_t *)(load_bias + file_end);
                uint8_t *zend = (uint8_t *)(load_bias + file_page_end);
                while (z < zend) *z++ = 0;
                if ((prot & PROT_WRITE) == 0) {
                    (void)raw_syscall6(SYS_mprotect, (long)tail_page, (long)pagesz,
                                       prot, 0, 0, 0);
                }
            }
            uint64_t anon_start = (phdrs[i].p_filesz > 0) ? file_page_end : seg_vstart;
            if (mem_page_end > anon_start) {
                long zm = raw_syscall6(SYS_mmap,
                                       (long)(load_bias + anon_start),
                                       (long)(mem_page_end - anon_start),
                                       prot,
                                       MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS,
                                       -1, 0);
                if (is_syscall_err(zm)) {
                    die("cannot map zero pages", loader_path);
                }
            }
        }

        if (ehdr.e_phoff >= phdrs[i].p_offset &&
            ehdr.e_phoff + ph_bytes <= phdrs[i].p_offset + phdrs[i].p_filesz) {
            phdr_vaddr = load_bias + phdrs[i].p_vaddr + (ehdr.e_phoff - phdrs[i].p_offset);
        }
    }

    (void)raw_syscall6(SYS_close, fd, 0, 0, 0, 0, 0);

    if (phdr_vaddr == 0) {
        die("program headers are not in a loadable segment", loader_path);
    }

    /* Build a 16-byte aligned initial stack frame for glibc ld.so */
    uint64_t total_words = (argc - 1) + 1 + 1 + envc + 1 + (auxc + 1) * 2;
    if (total_words > 4096) {
        die("environment too large", NULL);
    }

    uint64_t new_stack[4096] __attribute__((aligned(16)));
    size_t idx = 0;
    new_stack[idx++] = argc - 1;
    for (uint64_t i = 1; i < argc; ++i) {
        new_stack[idx++] = (uint64_t)argv[i];
    }
    new_stack[idx++] = 0;
    for (size_t i = 0; i < envc; ++i) {
        new_stack[idx++] = (uint64_t)envp[i];
    }
    new_stack[idx++] = 0;

    uint64_t entry_addr = load_bias + ehdr.e_entry;
    for (size_t i = 0; i <= auxc; ++i) {
        uint64_t t = auxv[i].a_type;
        uint64_t v = auxv[i].a_val;
        if (t == AT_PHDR)        v = phdr_vaddr;
        else if (t == AT_PHENT)  v = sizeof(Elf64_Phdr);
        else if (t == AT_PHNUM)  v = ehdr.e_phnum;
        else if (t == AT_BASE)   v = 0;
        else if (t == AT_ENTRY)  v = entry_addr;
        else if (t == AT_EXECFN) v = (uint64_t)loader_path;
        /* AT_HWCAP is intentionally preserved unmasked on SM8850P ARMv9.2 */
        new_stack[idx++] = t;
        new_stack[idx++] = v;
    }

    /* Set process comm name to basename(loader_path) */
    const char *base = loader_path;
    for (const char *p = loader_path; *p; ++p) {
        if (*p == '/') base = p + 1;
    }
    char comm[16];
    memset(comm, 0, sizeof(comm));
    for (size_t i = 0; i < 15 && base[i]; ++i) comm[i] = base[i];
    (void)raw_syscall6(SYS_prctl, PR_SET_NAME_OP, (long)comm, 0, 0, 0, 0);

    /* Jump into glibc ld.so with sp pointing to new_stack */
    register uint64_t r_sp __asm__("x9") = (uint64_t)new_stack;
    register uint64_t r_entry __asm__("x10") = entry_addr;
    __asm__ volatile(
        "mov sp, %0\n"
        "mov x29, xzr\n"
        "mov x30, xzr\n"
        "mov x0, xzr\n"
        "br %1\n"
        :
        : "r"(r_sp), "r"(r_entry)
        : "memory"
    );
    __builtin_unreachable();
}

__attribute__((naked, used, visibility("default")))
void _start(void) {
    __asm__ volatile(
        "mov x29, xzr\n"
        "mov x30, xzr\n"
        "mov x0, sp\n"
        "bl pico_exec_main\n"
        "brk #0\n"
    );
}
