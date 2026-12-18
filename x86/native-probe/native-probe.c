// SPDX-License-Identifier: GPL-3.0-or-later
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <setjmp.h>
#include <stdarg.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <sys/uio.h>
#include <pthread.h>
#include <linux/futex.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#ifndef SECCOMP_RET_TRAP
#define SECCOMP_RET_TRAP 0x00030000U
#endif
#ifndef SECCOMP_RET_ALLOW
#define SECCOMP_RET_ALLOW 0x7fff0000U
#endif

#define PAGE 4096ULL
#define ROUNDUP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define ROUNDDOWN(x, a) ((x) & ~((a) - 1))

/* Darwin x86_64 Mach-O constants (format observed with llvm-objdump). */
#define MH_MAGIC_64 0xfeedfacfU
#define CPU_TYPE_X86_64 0x01000007U
#define LC_SEGMENT_64 0x19U
#define LC_UNIXTHREAD 0x5U
#define LC_DYLD_INFO 0x22U
#define LC_DYLD_INFO_ONLY 0x80000022U
#define LC_DYLD_CHAINED_FIXUPS 0x80000034U

#define MAX_SEGS 24
#define MAX_RANGES 256
#define MAXLOG 4096

struct seg {
    char name[17];
    uint64_t vmaddr, vmsize, fileoff, filesize;
    uint32_t maxprot, initprot;
};

struct image {
    struct seg segs[MAX_SEGS];
    int nsegs;
    uint64_t entry;
    int has_chained, has_dyld_info;
    uint32_t chained_off, chained_size;
    uint32_t filetype, ncmds;
    uint64_t filesize;
};

struct range {
    uint64_t start, end;
    int prot;
    char name[32];
};
static struct range ranges[MAX_RANGES];
static int nranges;

static void add_range(const char *name, uint64_t s, uint64_t e, int prot) {
    if (nranges < MAX_RANGES) {
        struct range *r = &ranges[nranges++];
        snprintf(r->name, sizeof(r->name), "%s", name);
        r->start = s; r->end = e; r->prot = prot;
    }
}

static const struct range *find_range(uint64_t addr) {
    for (int i = 0; i < nranges; i++)
        if (addr >= ranges[i].start && addr < ranges[i].end) return &ranges[i];
    return NULL;
}

static void remove_range(uint64_t s, uint64_t e) {
    for (int i = 0; i < nranges; ) {
        struct range *r = &ranges[i];
        if (r->end <= s || r->start >= e) { i++; continue; }
        if (s <= r->start && e >= r->end) {
            ranges[i] = ranges[--nranges];
            continue;
        }
        if (s <= r->start) r->start = e;
        else if (e >= r->end) r->end = s;
        else {
            if (nranges < MAX_RANGES) {
                ranges[nranges] = *r;
                ranges[nranges].start = e;
                nranges++;
            }
            r->end = s;
        }
        i++;
    }
}

static uint32_t rd32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t rd64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static int linux_prot(uint32_t mp) {
    int p = 0;
    if (mp & 1) p |= PROT_READ;
    if (mp & 2) p |= PROT_WRITE;
    if (mp & 4) p |= PROT_EXEC;
    return p;
}

static void *xmmap(void *addr, size_t len, int prot, int flags, int fd, off_t off,
                   const char *what) {
    void *r = mmap(addr, len, prot, flags, fd, off);
    if (r == MAP_FAILED) {
        fprintf(stderr, "mmap %s addr=%p len=0x%zx prot=%d flags=0x%x off=0x%llx failed: %s (errno=%d)\n",
                what, addr, len, prot, flags, (unsigned long long)off, strerror(errno), errno);
        return MAP_FAILED;
    }
    if (r != addr) {
        fprintf(stderr, "mmap %s requested %p got %p\n", what, addr, r);
        munmap(r, len);
        return MAP_FAILED;
    }
    return r;
}

static int parse_macho(const char *path, uint8_t **out_buf, size_t *out_len, struct image *img,
                       int print) {
    memset(img, 0, sizeof(*img));
    int fd = open(path, O_RDONLY);
    if (fd < 0) { fprintf(stderr, "open %s: %s\n", path, strerror(errno)); return -1; }
    struct stat st;
    if (fstat(fd, &st) != 0) { fprintf(stderr, "fstat %s: %s\n", path, strerror(errno)); close(fd); return -1; }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = malloc(len);
    if (!buf) { close(fd); return -1; }
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n <= 0) { fprintf(stderr, "read %s failed at %zu: %s\n", path, got, strerror(errno)); free(buf); close(fd); return -1; }
        got += (size_t)n;
    }
    close(fd);
    img->filesize = len;
    if (len < 32) { fprintf(stderr, "%s too small\n", path); free(buf); return -1; }
    uint32_t magic = rd32(buf);
    if (magic != MH_MAGIC_64) {
        fprintf(stderr, "%s: bad magic 0x%x (want MH_MAGIC_64 0xfeedfacf)\n", path, magic);
        free(buf); return -1;
    }
    uint32_t cputype = rd32(buf + 4);
    img->filetype = rd32(buf + 12);
    img->ncmds = rd32(buf + 16);
    uint32_t sizeofcmds = rd32(buf + 20);
    uint32_t flags = rd32(buf + 24);
    if (cputype != CPU_TYPE_X86_64) fprintf(stderr, "%s: cputype=0x%x not x86_64\n", path, cputype);
    if (print) {
        printf("[A] %s: size=%zu magic=0x%08x cputype=0x%x filetype=%u ncmds=%u sizeofcmds=%u flags=0x%x\n",
               path, len, magic, cputype, img->filetype, img->ncmds, sizeofcmds, flags);
    }
    uint64_t off = 32;
    uint64_t endcmds = 32 + sizeofcmds;
    if (endcmds > len) { fprintf(stderr, "load commands exceed file\n"); free(buf); return -1; }
    for (uint32_t i = 0; i < img->ncmds && off + 8 <= endcmds; i++) {
        uint32_t cmd = rd32(buf + off);
        uint32_t cmdsize = rd32(buf + off + 4);
        if (cmdsize < 8 || off + cmdsize > endcmds) {
            fprintf(stderr, "bad load command %u cmd=0x%x size=%u at 0x%llx\n", i, cmd, cmdsize, (unsigned long long)off);
            free(buf); return -1;
        }
        if (cmd == LC_SEGMENT_64 && cmdsize >= 72) {
            struct seg *s = &img->segs[img->nsegs];
            memcpy(s->name, buf + off + 8, 16); s->name[16] = 0;
            s->vmaddr = rd64(buf + off + 24);
            s->vmsize = rd64(buf + off + 32);
            s->fileoff = rd64(buf + off + 40);
            s->filesize = rd64(buf + off + 48);
            s->maxprot = rd32(buf + off + 56);
            s->initprot = rd32(buf + off + 60);
            img->nsegs++;
            if (print)
                printf("[A]   LC_SEGMENT_64 %-16s vmaddr=0x%llx vmsize=0x%llx fileoff=0x%llx filesize=0x%llx maxprot=0x%x initprot=0x%x\n",
                       s->name, (unsigned long long)s->vmaddr, (unsigned long long)s->vmsize,
                       (unsigned long long)s->fileoff, (unsigned long long)s->filesize,
                       s->maxprot, s->initprot);
        } else if (cmd == LC_UNIXTHREAD && cmdsize >= 16) {
            uint32_t flavor = rd32(buf + off + 8);
            uint32_t count = rd32(buf + off + 12);
            if (flavor == 4 && count >= 42 && cmdsize >= 16 + 21 * 8) {
                img->entry = rd64(buf + off + 16 + 16 * 8); /* rip is register 16 */
                if (print)
                    printf("[A]   LC_UNIXTHREAD flavor=%u count=%u rip=0x%llx\n", flavor, count,
                           (unsigned long long)img->entry);
            } else if (print) {
                printf("[A]   LC_UNIXTHREAD flavor=%u count=%u (not x86_THREAD_STATE64)\n", flavor, count);
            }
        } else if (cmd == LC_DYLD_CHAINED_FIXUPS && cmdsize >= 16) {
            img->has_chained = 1;
            img->chained_off = rd32(buf + off + 8);
            img->chained_size = rd32(buf + off + 12);
            if (print)
                printf("[A]   LC_DYLD_CHAINED_FIXUPS dataoff=%u datasize=%u\n", img->chained_off, img->chained_size);
        } else if ((cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) && cmdsize >= 48) {
            img->has_dyld_info = 1;
            if (print) printf("[A]   LC_DYLD_INFO(_ONLY) present cmd=0x%x\n", cmd);
        } else if (print) {
            printf("[A]   load command 0x%x cmdsize=%u\n", cmd, cmdsize);
        }
        off += cmdsize;
    }
    *out_buf = buf; *out_len = len;
    return 0;
}

static int map_image_segments(const struct image *img, const uint8_t *buf, uint64_t slide,
                              int fd_for_file, const char *path, const char *tag, int print) {
    char rname[48];
    for (int i = 0; i < img->nsegs; i++) {
        const struct seg *s = &img->segs[i];
        if (s->vmsize == 0) continue;
        if (s->maxprot == 0 && s->initprot == 0 && s->filesize == 0) {
            if (print) printf("[A]   skip %s %s (vmaddr=0x%llx vmsize=0x%llx, no-access zero page)\n",
                              tag, s->name, (unsigned long long)s->vmaddr, (unsigned long long)s->vmsize);
            continue;
        }
        int prot = linux_prot(s->initprot);
        uint64_t va = slide + s->vmaddr;
        if (s->filesize > 0) {
            if (s->vmaddr % PAGE != 0 || s->fileoff % PAGE != 0) {
                fprintf(stderr, "unhandled unaligned segment %s vmaddr=0x%llx fileoff=0x%llx\n",
                        s->name, (unsigned long long)s->vmaddr, (unsigned long long)s->fileoff);
                return -1;
            }
            size_t mlen = ROUNDUP(s->filesize, PAGE);
            if (xmmap((void *)va, mlen, prot, MAP_PRIVATE | MAP_FIXED_NOREPLACE, fd_for_file,
                      (off_t)s->fileoff, tag) == MAP_FAILED)
                return -1;
            if (print)
                printf("[A]   mapped %s %s file-backed at 0x%llx len=0x%zx prot=%d (initprot=0x%x)\n",
                       tag, s->name, (unsigned long long)va, mlen, prot, s->initprot);
            snprintf(rname, sizeof(rname), "%s:%s", tag, s->name);
            add_range(rname, va, va + mlen, prot);
        }
        uint64_t tail_start = ROUNDUP(s->vmaddr + s->filesize, PAGE);
        uint64_t seg_end = ROUNDUP(s->vmaddr + s->vmsize, PAGE);
        if (tail_start < seg_end) {
            uint64_t tva = slide + tail_start;
            size_t tlen = (size_t)(seg_end - tail_start);
            if (xmmap((void *)tva, tlen, prot,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0, tag) == MAP_FAILED)
                return -1;
            if (print)
                printf("[A]   mapped %s %s zero-fill at 0x%llx len=0x%zx prot=%d\n",
                       tag, s->name, (unsigned long long)tva, tlen, prot);
            snprintf(rname, sizeof(rname), "%s:%s(zero)", tag, s->name);
            add_range(rname, tva, tva + tlen, prot);
        }
    }
    (void)buf; (void)path;
    return 0;
}

struct fixup_stats { uint64_t ptrs, binds, chains; int formats; };

/* Global buffer of the dyld file for fixups parsing (kept simple). */
static uint8_t *g_dyld_buf;
static size_t g_dyld_len;

static int apply_chained_fixups_buf(const struct image *img, uint64_t slide,
                                    struct fixup_stats *st) {
    memset(st, 0, sizeof(*st));
    if (!img->has_chained) return 0;
    if ((uint64_t)img->chained_off + img->chained_size > g_dyld_len) {
        fprintf(stderr, "chained fixups range out of file\n");
        return -1;
    }
    const uint8_t *b = g_dyld_buf + img->chained_off;
    size_t bsz = img->chained_size;
    if (bsz < 28) { fprintf(stderr, "chained fixups blob too small\n"); return -1; }
    uint32_t ver = rd32(b + 0);
    uint32_t starts_off = rd32(b + 4);
    uint32_t imports_off = rd32(b + 8);
    uint32_t symbols_off = rd32(b + 12);
    uint32_t imports_count = rd32(b + 16);
    uint32_t imports_format = rd32(b + 20);
    uint32_t symbols_format = rd32(b + 24);
    printf("[A] chained fixups header: version=%u starts_offset=%u imports_offset=%u symbols_offset=%u imports_count=%u imports_format=%u symbols_format=%u\n",
           ver, starts_off, imports_off, symbols_off, imports_count, imports_format, symbols_format);
    if (imports_count != 0) {
        fprintf(stderr, "chained fixups has %u imports; bind resolution not implemented\n", imports_count);
        return -1;
    }
    if (starts_off + 4 > bsz) { fprintf(stderr, "starts_offset bad\n"); return -1; }
    const uint8_t *si = b + starts_off;
    uint32_t seg_count = rd32(si);
    if (seg_count > 64 || starts_off + 4 + seg_count * 4 > bsz) {
        fprintf(stderr, "seg_count bad: %u\n", seg_count); return -1;
    }
    for (uint32_t s = 0; s < seg_count; s++) {
        uint32_t info_off = rd32(si + 4 + s * 4);
        if (info_off == 0) continue;
        if (starts_off + info_off + 22 > bsz) { fprintf(stderr, "seg info offset bad\n"); return -1; }
        const uint8_t *info = si + info_off;
        uint32_t isize = rd32(info);
        uint16_t page_size = (uint16_t)rd32(info + 4) & 0xffff; /* actually uint16 */
        /* explicit uint16 reads */
        memcpy(&page_size, info + 4, 2);
        uint16_t pointer_format; memcpy(&pointer_format, info + 6, 2);
        uint64_t segment_offset = rd64(info + 8);
        uint32_t max_valid_pointer = rd32(info + 16);
        uint16_t page_count; memcpy(&page_count, info + 20, 2);
        (void)isize; (void)max_valid_pointer;
        printf("[A]   fixups seg %u: size=%u page_size=%u pointer_format=%u segment_offset=0x%llx page_count=%u\n",
               s, isize, page_size, pointer_format, (unsigned long long)segment_offset, page_count);
        if (pointer_format != 6 && pointer_format != 2) {
            fprintf(stderr, "unsupported chained pointer_format=%u\n", pointer_format);
            return -1;
        }
        st->formats |= (1 << pointer_format);
        if (page_size != 4096) {
            fprintf(stderr, "unexpected page_size=%u\n", page_size);
            return -1;
        }
        for (uint16_t pg = 0; pg < page_count; pg++) {
            uint16_t ps;
            memcpy(&ps, info + 22 + pg * 2, 2);
            if (ps == 0xFFFF) continue;
            if (ps & 0x8000) {
                fprintf(stderr, "multi-leader chained page %u not implemented (0x%x)\n", pg, ps);
                return -1;
            }
            uint64_t va = segment_offset + (uint64_t)pg * page_size + ps;
            int steps = 0;
            for (;;) {
                if (++steps > 100000) { fprintf(stderr, "chain loop at 0x%llx\n", (unsigned long long)va); return -1; }
                uint64_t *cell = (uint64_t *)(uintptr_t)(slide + va);
                uint64_t raw = *cell;
                uint64_t target = raw & 0xFFFFFFFFFULL;
                uint64_t high8 = (raw >> 36) & 0xFF;
                uint64_t next = (raw >> 51) & 0xFFF;
                int bind = (int)((raw >> 63) & 1);
                st->ptrs++;
                if (bind) {
                    st->binds++;
                    fprintf(stderr, "unexpected bind pointer at 0x%llx raw=0x%llx\n",
                            (unsigned long long)va, (unsigned long long)raw);
                } else {
                    uint64_t slid = slide + target;
                    if (high8) slid |= (high8 << 56);
                    *cell = slid;
                }
                if (next == 0) break;
                va += next * 4;
            }
            st->chains++;
        }
    }
    return 0;
}

/* ------------------------- signal / seccomp plumbing ------------------------- */

struct trap_rec {
    uint32_t cls, num;
    uint64_t arg[6];
    uint64_t rip;
    uint64_t saved_rax;
    int32_t syscall_nr;
    uint32_t arch_val;
};
static struct trap_rec logs[MAXLOG];
static volatile sig_atomic_t nlogs;
static volatile sig_atomic_t limit_n = 400;
static volatile sig_atomic_t selftest_mode;
static sigjmp_buf stop_jmp;
static volatile sig_atomic_t stop_reason; /* 1 limit, 2 exit, 3 signal */
static volatile sig_atomic_t stop_sig;
static volatile uint64_t exit_status;
static volatile uint64_t fault_addr, fault_rip, fault_bytes;
static volatile sig_atomic_t have_bytes;
static char fault_map[64];
static volatile uint64_t fault_off;
static volatile uint64_t fault_r15, fault_ptr, fault_bytes16[2];
static volatile int have_r15;
static char fault_r15_map[64];
static volatile uint64_t fault_r15_off;
static volatile uint64_t fault_regs[10];
static volatile uint64_t fault_stack[8];
static volatile int have_fault_stack;

static volatile uint64_t st_si_syscall, st_uc_rax, st_uc_rip, st_uc_efl, st_uc_rdi, st_uc_rsi, st_uc_rdx, st_uc_r10, st_uc_r8, st_uc_r9;
static volatile uint64_t st_si_arch, st_nsys;
static volatile uint64_t stub_addr;

static long linux_arch_prctl(long code, long addr) {
    long ret;
    asm volatile("syscall" : "=a"(ret) : "a"(158L), "D"(code), "S"(addr)
                 : "rcx", "r11", "memory");
    return ret;
}

static int safe_string(uint64_t ptr, char *out, size_t outsz);
static int g_shared_mapped;
static uint64_t g_shared_base;
static __thread uint64_t g_gs_base;
static __thread uint64_t g_guest_tid = 0x1234;
static __thread uint32_t g_thread_port = 0x403;
static volatile uint32_t g_next_port = 0x403;
static volatile uint64_t g_thread_start, g_wq_thread_start;
static volatile uint32_t g_next_tid = 0x1234;
static __thread int g_is_guest_thread;

static int g_logfd = 2;
static int g_reporting = 1; /* 0 in forked guest children (they exit silently) */
static char g_root[1024];
static int g_root_len;
static char g_dyld_path_buf[1024];
static uint64_t g_dyld_slide = 0x7ff600000000ULL;
static int g_apply_rebase = 0;
static int g_limit_value = 400;
static char g_exec_arg_store[64][4096];
static char g_exec_env_store[64][4096];
static char g_exec_envopt[64][8208];
static char g_exec_opt[8][96];

/* Guest pid namespace: the main guest program is pid 1 (launchd checks
   getpid()==1), and forked children get consecutive guest pids 2,3,...
   The table maps guest pids to host pids so fork/wait4/kill/getppid stay
   consistent.  It is copied by host fork and passed through execve via
   internal --guest-pid=/--guest-ppid= options. */
#define MAX_GPIDS 256
struct gpid_entry { int32_t gpid; pid_t hpid; };
static struct gpid_entry g_gpids[MAX_GPIDS];
static int g_ngpids;
static int32_t g_self_gpid = 0; /* 0: host pid, except launchd gets 1 */
static int32_t g_next_gpid = 2;
static int32_t g_parent_gpid = 0;
static void gpid_add(int32_t gp, pid_t hp) {
    if (gp <= 0 || hp <= 0) return;
    for (int i = 0; i < g_ngpids; i++)
        if (g_gpids[i].gpid == gp) { g_gpids[i].hpid = hp; return; }
    if (g_ngpids < MAX_GPIDS) {
        g_gpids[g_ngpids].gpid = gp;
        g_gpids[g_ngpids].hpid = hp;
        g_ngpids++;
    }
}
static int32_t gpid_from_host(pid_t hp) {
    for (int i = 0; i < g_ngpids; i++)
        if (g_gpids[i].hpid == hp) return g_gpids[i].gpid;
    return 0;
}
static pid_t host_from_gpid(int32_t gp) {
    for (int i = 0; i < g_ngpids; i++)
        if (g_gpids[i].gpid == gp) return g_gpids[i].hpid;
    return -1;
}

static void glog(const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    if (n > 0 && g_logfd >= 0) {
        size_t len = (size_t)n;
        if (len >= sizeof(b)) len = sizeof(b) - 1;
        syscall(SYS_write, g_logfd, b, len);
    }
}

/* Map Linux errno to Darwin errno where the numeric values differ. */
static int darwin_errno(int e) {
    switch (e) {
        case 11: return 35;   /* EAGAIN */
        case 35: return 11;   /* EDEADLK */
        case 36: return 63;   /* ENAMETOOLONG */
        case 37: return 77;   /* ENOLCK */
        case 38: return 78;   /* ENOSYS */
        case 39: return 66;   /* ENOTEMPTY */
        case 40: return 62;   /* ELOOP */
        case 42: return 91;   /* ENOMSG */
        case 43: return 90;   /* EIDRM */
        case 60: return 99;   /* ENOSTR */
        case 61: return 96;   /* ENODATA */
        case 62: return 101;  /* ETIME */
        case 63: return 98;   /* ENOSR */
        case 67: return 97;   /* ENOLINK */
        case 71: return 100;  /* EPROTO */
        case 72: return 95;   /* EMULTIHOP */
        case 74: return 94;   /* EBADMSG */
        case 75: return 84;   /* EOVERFLOW */
        case 84: return 92;   /* EILSEQ */
        case 94: return 44;   /* ESOCKTNOSUPPORT */
        case 95: return 45;   /* EOPNOTSUPP */
        case 96: return 46;   /* EPFNOSUPPORT */
        case 97: return 47;   /* EAFNOSUPPORT */
        case 98: return 48;   /* EADDRINUSE */
        case 99: return 49;   /* EADDRNOTAVAIL */
        case 100: return 50;  /* ENETDOWN */
        case 101: return 51;  /* ENETUNREACH */
        case 102: return 52;  /* ENETRESET */
        case 103: return 53;  /* ECONNABORTED */
        case 104: return 54;  /* ECONNRESET */
        case 105: return 55;  /* ENOBUFS */
        case 106: return 56;  /* EISCONN */
        case 107: return 57;  /* ENOTCONN */
        case 108: return 58;  /* ESHUTDOWN */
        case 109: return 59;  /* ETOOMANYREFS */
        case 110: return 60;  /* ETIMEDOUT */
        case 111: return 61;  /* ECONNREFUSED */
        case 112: return 64;  /* EHOSTDOWN */
        case 113: return 65;  /* EHOSTUNREACH */
        case 116: return 70;  /* ESTALE */
        case 122: return 69;  /* EDQUOT */
        case 125: return 89;  /* ECANCELED */
        case 130: return 105; /* EOWNERDEAD */
        case 131: return 104; /* ENOTRECOVERABLE */
        default: return e;
    }
}

/* Resolve a guest path inside ROOT; returns 0 ok, -2 escape, -1 invalid. */
static int resolve_guest_path(const char *path, char *out, size_t outsz) {
    if (!g_root_len || !path || !path[0]) return -1;
    size_t rl = strlen(g_root);
    while (rl > 1 && g_root[rl - 1] == '/') rl--;
    if (rl + 2 >= outsz) return -1;
    memcpy(out, g_root, rl);
    size_t len = rl;
    out[len] = 0;
    size_t pos[256];
    int depth = 0;
    const char *p = path;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        const char *q = p;
        while (*q && *q != '/') q++;
        size_t cl = (size_t)(q - p);
        if (cl == 1 && p[0] == '.') { p = q; continue; }
        if (cl == 2 && p[0] == '.' && p[1] == '.') {
            if (depth == 0) return -2;
            len = pos[--depth];
            out[len] = 0;
            p = q;
            continue;
        }
        if (cl > 255 || depth >= 256) return -1;
        if (len + 1 + cl + 1 > outsz) return -1;
        size_t before = len;
        if (len == 0 || out[len - 1] != '/') { out[len++] = '/'; }
        memcpy(out + len, p, cl);
        len += cl;
        out[len] = 0;
        pos[depth++] = before;
        p = q;
    }
    if (len == 0) { out[0] = '/'; out[1] = 0; }
    return 0;
}

static int resolve_guest_at(int dirfd, const char *path, char *out, size_t outsz) {
    if (!path || !path[0]) return -1;
    if (path[0] == '/' || dirfd < 0) {
        /* Darwin AT_FDCWD is -2; relative with no valid dir resolves at ROOT. */
        return resolve_guest_path(path, out, outsz);
    }
    char lnk[64], host[1024];
    snprintf(lnk, sizeof(lnk), "/proc/self/fd/%d", dirfd);
    long r = syscall(SYS_readlinkat, AT_FDCWD, lnk, host, sizeof(host) - 1);
    if (r < 0) return -1;
    host[r] = 0;
    if (!g_root_len) return -2;
    size_t gl = strlen(g_root);
    while (gl > 1 && g_root[gl - 1] == '/') gl--;
    if (strncmp(host, g_root, gl) || !(host[gl] == 0 || host[gl] == '/')) return -2;
    const char *gdir = host + gl;
    if (!*gdir) gdir = "/";
    char comb[1280];
    if (snprintf(comb, sizeof(comb), "%s/%s", gdir, path) >= (int)sizeof(comb)) return -1;
    return resolve_guest_path(comb, out, outsz);
}

static int open_flags_to_linux(uint64_t f) {
    int l = (int)(f & 3); /* O_RDONLY/O_WRONLY/O_RDWR match */
    if (f & 0x4) l |= O_NONBLOCK;
    if (f & 0x8) l |= O_APPEND;
    if (f & 0x100) l |= O_NOFOLLOW;
    if (f & 0x200) l |= O_CREAT;
    if (f & 0x400) l |= O_TRUNC;
    if (f & 0x800) l |= O_EXCL;
    if (f & 0x20000) l |= O_NOCTTY;
    if (f & 0x100000) l |= O_DIRECTORY;
    if (f & 0x1000000) l |= O_CLOEXEC;
    return l;
}

static void fill_darwin_stat(void *dst, const struct stat *st) {
    uint8_t *d = (uint8_t *)dst;
    memset(d, 0, 144);
    uint32_t u32; uint64_t u64; uint16_t u16; int64_t s64; int32_t s32;
    u32 = (uint32_t)st->st_dev; memcpy(d + 0, &u32, 4);
    u16 = (uint16_t)st->st_mode; memcpy(d + 4, &u16, 2);
    u16 = (uint16_t)st->st_nlink; memcpy(d + 6, &u16, 2);
    u64 = (uint64_t)st->st_ino; memcpy(d + 8, &u64, 8);
    u32 = (uint32_t)st->st_uid; memcpy(d + 16, &u32, 4);
    u32 = (uint32_t)st->st_gid; memcpy(d + 20, &u32, 4);
    u32 = (uint32_t)st->st_rdev; memcpy(d + 24, &u32, 4);
    s64 = (int64_t)st->st_atim.tv_sec; memcpy(d + 32, &s64, 8);
    s64 = (int64_t)st->st_atim.tv_nsec; memcpy(d + 40, &s64, 8);
    s64 = (int64_t)st->st_mtim.tv_sec; memcpy(d + 48, &s64, 8);
    s64 = (int64_t)st->st_mtim.tv_nsec; memcpy(d + 56, &s64, 8);
    s64 = (int64_t)st->st_ctim.tv_sec; memcpy(d + 64, &s64, 8);
    s64 = (int64_t)st->st_ctim.tv_nsec; memcpy(d + 72, &s64, 8);
    s64 = (int64_t)st->st_ctim.tv_sec; memcpy(d + 80, &s64, 8);
    s64 = (int64_t)st->st_ctim.tv_nsec; memcpy(d + 88, &s64, 8);
    s64 = (int64_t)st->st_size; memcpy(d + 96, &s64, 8);
    s64 = (int64_t)st->st_blocks; memcpy(d + 104, &s64, 8);
    s32 = (int32_t)st->st_blksize; memcpy(d + 112, &s32, 4);
}

extern void guest_thread_enter(uint64_t entry, uint64_t sp, uint64_t thr, uint64_t flags);
__asm__(
".text\n"
".globl guest_thread_enter\n"
"guest_thread_enter:\n"
"  mov %rdi, %r11\n"
"  mov %rsi, %r12\n"
"  mov %rdx, %rdi\n"
"  mov %rcx, %r9\n"
"  xor %eax, %eax\n"
"  xor %ebx, %ebx\n"
"  xor %ecx, %ecx\n"
"  xor %edx, %edx\n"
"  xor %esi, %esi\n"
"  xor %ebp, %ebp\n"
"  xor %r8d, %r8d\n"
"  xor %r10d, %r10d\n"
"  xor %r13d, %r13d\n"
"  xor %r14d, %r14d\n"
"  xor %r15d, %r15d\n"
"  mov %r12, %rsp\n"
"  xor %r12d, %r12d\n"
"  jmp *%r11\n"
);

struct new_thread_args {
    uint64_t entry, stack, thread_ptr, flags, arg, routine;
    uint32_t port;
};
static void *guest_thread_trampoline(void *vp) {
    struct new_thread_args *t = (struct new_thread_args *)vp;
    g_is_guest_thread = 1;
    g_guest_tid = (uint64_t)__sync_add_and_fetch(&g_next_tid, 1);
    g_thread_port = t->port;
    void *alt = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (alt != MAP_FAILED) {
        stack_t ss; memset(&ss, 0, sizeof(ss));
        ss.ss_sp = alt; ss.ss_size = 65536; ss.ss_flags = 0;
        sigaltstack(&ss, NULL);
    }
    uint64_t zero = 0;
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &zero, NULL, 8);
    g_gs_base = t->thread_ptr + 0xe0;
    linux_arch_prctl(0x1001 /* ARCH_SET_GS */, (long)g_gs_base);
    glog("[T] guest thread tid=0x%llx start entry=0x%llx thread_ptr=0x%llx rsp=0x%llx flags=0x%llx arg=0x%llx routine=0x%llx gs=0x%llx\n",
         (unsigned long long)g_guest_tid, (unsigned long long)t->entry,
         (unsigned long long)t->thread_ptr, (unsigned long long)t->stack,
         (unsigned long long)t->flags, (unsigned long long)t->arg,
         (unsigned long long)t->routine, (unsigned long long)g_gs_base);
    uint64_t entry = t->entry, sp = t->stack, thr = t->thread_ptr, fl = t->flags;
    free(t);
    guest_thread_enter(entry, sp, thr, fl);
    __builtin_unreachable();
}

static void ret_ok(greg_t *g, uint64_t v) {
    g[REG_RAX] = (greg_t)v;
    g[REG_EFL] = (greg_t)((uint64_t)g[REG_EFL] & ~1ULL);
}
static void ret_err(greg_t *g, int le) {
    g[REG_RAX] = (greg_t)darwin_errno(le);
    g[REG_EFL] = (greg_t)((uint64_t)g[REG_EFL] | 1ULL);
}
static void ret_err_darwin(greg_t *g, int de) {
    g[REG_RAX] = (greg_t)de;
    g[REG_EFL] = (greg_t)((uint64_t)g[REG_EFL] | 1ULL);
}

/* Darwin errno values used directly by the ulock calls (public Darwin ABI:
   EINTR=4, ENOENT=2, EFAULT=14, EINVAL=22, ETIMEDOUT=60). */
#define D_EINTR 4
#define D_ENOENT 2
#define D_EFAULT 14
#define D_EINVAL 22
#define D_ETIMEDOUT 60
/* ULF_NO_ERRNO: the syscall returns -errno in rax with carry clear instead of
   the Darwin carry-flag error convention (observed in libsystem_platform:
   __os_unfair_lock_lock_slow 0x178a, __pthread_join 0x75c9, cond wait 0x62d7). */
#define ULF_NO_ERRNO 0x01000000u
#define ULF_WAKE_ALL 0x100u

/* Per-address waiter count for type 2 (UNFAIR_LOCK), as XNU returns the number
   of waiters remaining after a waiter leaves in the value returned by wait. */
struct ulock_waiter_slot { uint64_t addr; int32_t n; };
#define MAX_ULOCK_WAITERS 512
static struct ulock_waiter_slot g_ulock_waiters[MAX_ULOCK_WAITERS];
static volatile int g_ulock_waiters_lock;
static volatile int g_ulock_log;

static void ulock_waiters_lock(void) {
    while (__sync_lock_test_and_set(&g_ulock_waiters_lock, 1))
        syscall(SYS_sched_yield);
}
static void ulock_waiters_unlock(void) {
    __sync_lock_release(&g_ulock_waiters_lock);
}
static void ulock_waiter_enter(uint64_t addr) {
    ulock_waiters_lock();
    int free_slot = -1;
    for (int i = 0; i < MAX_ULOCK_WAITERS; i++) {
        if (g_ulock_waiters[i].n > 0 && g_ulock_waiters[i].addr == addr) {
            g_ulock_waiters[i].n++;
            ulock_waiters_unlock();
            return;
        }
        if (free_slot < 0 && g_ulock_waiters[i].n == 0) free_slot = i;
    }
    if (free_slot >= 0) {
        g_ulock_waiters[free_slot].addr = addr;
        g_ulock_waiters[free_slot].n = 1;
    }
    ulock_waiters_unlock();
}
static int32_t ulock_waiter_leave(uint64_t addr) {
    ulock_waiters_lock();
    int32_t left = 0;
    for (int i = 0; i < MAX_ULOCK_WAITERS; i++) {
        if (g_ulock_waiters[i].n > 0 && g_ulock_waiters[i].addr == addr) {
            g_ulock_waiters[i].n--;
            left = g_ulock_waiters[i].n;
            break;
        }
    }
    ulock_waiters_unlock();
    return left;
}

static void ulock_reply(greg_t *g, uint32_t op, int derr, uint64_t val) {
    if (!derr) {
        ret_ok(g, val);
    } else if (op & ULF_NO_ERRNO) {
        ret_ok(g, (uint64_t)(-(int64_t)derr));
    } else {
        ret_err_darwin(g, derr);
    }
}

/* Types: 1 compare-and-wait (private), 2 unfair lock (private, 32-bit),
   3 compare-and-wait shared. 64-bit types 4/5/6 are not implemented (EINVAL). */
static int ulock_wait_op(uint32_t op, uint64_t addr, uint64_t value,
                         uint64_t timeout_ns, uint64_t *out) {
    uint32_t type = op & 0xffu;
    *out = 0;
    if (type != 1 && type != 2 && type != 3) return D_EINVAL;
    int shared = (type == 3);
    int unfair = (type == 2);
    if (unfair) ulock_waiter_enter(addr);
    struct timespec ts, *tp = NULL;
    if (timeout_ns) {
        ts.tv_sec = (time_t)(timeout_ns / 1000000000ULL);
        ts.tv_nsec = (long)(timeout_ns % 1000000000ULL);
        tp = &ts;
    }
    long r = syscall(SYS_futex, (void *)(uintptr_t)addr,
                     shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE,
                     (uint32_t)value, tp, NULL, 0);
    int le = (r < 0) ? errno : 0;
    if (unfair) *out = (uint64_t)(uint32_t)ulock_waiter_leave(addr);
    if (le == EAGAIN) return 0;          /* value changed: Darwin reports success */
    if (le == EINTR) return D_EINTR;
    if (le == ETIMEDOUT) return D_ETIMEDOUT;
    if (le == EFAULT) return D_EFAULT;
    if (le == EINVAL) return D_EINVAL;
    if (le) return darwin_errno(le);
    return 0;
}

static int ulock_wake_op(uint32_t op, uint64_t addr) {
    uint32_t type = op & 0xffu;
    if (type != 1 && type != 2 && type != 3) return D_EINVAL;
    int shared = (type == 3);
    int all = (op & ULF_WAKE_ALL) != 0;
    long r = syscall(SYS_futex, (void *)(uintptr_t)addr,
                     shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE,
                     all ? 0x7fffffff : 1, NULL, NULL, 0);
    if (r < 0) {
        int le = errno;
        if (le == EFAULT) return D_EFAULT;
        if (le == EINVAL) return D_EINVAL;
        return darwin_errno(le);
    }
    if (r == 0) return D_ENOENT;
    return 0;
}

/* ------------------------- Darwin guest signals ------------------------- */
static void fatal_handler(int sig, siginfo_t *si, void *uctx);

/* Darwin x86_64 signal numbers (1..31) mapped to host Linux carriers.  Host
   SIGSYS is reserved for the probe's seccomp trampoline and host SIGALRM for
   the probe's own watchdog, so Darwin EMT/SYS/INFO/ALRM use RT carriers. */
static int d2l_sig(int ds) {
    switch (ds) {
        case 1: return 1;    /* HUP */
        case 2: return 2;    /* INT */
        case 3: return 3;    /* QUIT */
        case 4: return 4;    /* ILL */
        case 5: return 5;    /* TRAP */
        case 6: return 6;    /* ABRT */
        case 7: return 34;   /* EMT (RT carrier) */
        case 8: return 8;    /* FPE */
        case 9: return 9;    /* KILL */
        case 10: return 7;   /* BUS */
        case 11: return 11;  /* SEGV */
        case 12: return 36;  /* SYS (RT carrier, avoid host SIGSYS) */
        case 13: return 13;  /* PIPE */
        case 14: return 35;  /* ALRM (RT carrier, avoid host watchdog ALRM) */
        case 15: return 15;  /* TERM */
        case 16: return 23;  /* URG */
        case 17: return 19;  /* STOP */
        case 18: return 20;  /* TSTP */
        case 19: return 18;  /* CONT */
        case 20: return 17;  /* CHLD */
        case 21: return 21;  /* TTIN */
        case 22: return 22;  /* TTOU */
        case 23: return 29;  /* IO */
        case 24: return 24;  /* XCPU */
        case 25: return 25;  /* XFSZ */
        case 26: return 26;  /* VTALRM */
        case 27: return 27;  /* PROF */
        case 28: return 28;  /* WINCH */
        case 29: return 37;  /* INFO (RT carrier) */
        case 30: return 10;  /* USR1 */
        case 31: return 12;  /* USR2 */
        default: return -1;
    }
}
static int l2d_sig(int ls) {
    switch (ls) {
        case 10: return 30;  /* USR1 */
        case 12: return 31;  /* USR2 */
        case 7: return 10;   /* BUS */
        case 17: return 20;  /* CHLD */
        case 18: return 19;  /* CONT */
        case 19: return 17;  /* STOP */
        case 20: return 18;  /* TSTP */
        case 23: return 16;  /* URG */
        case 29: return 23;  /* IO */
        case 34: return 7;   /* EMT */
        case 35: return 14;  /* ALRM */
        case 36: return 12;  /* SYS */
        case 37: return 29;  /* INFO */
        default:
            if (ls >= 1 && ls <= 31 && ls != 14 && ls != 31) return ls;
            return 0;
    }
}

#define D_SA_ONSTACK   0x0001
#define D_SA_RESTART   0x0002
#define D_SA_RESETHAND 0x0004
#define D_SA_NOCLDSTOP 0x0008
#define D_SA_NODEFER   0x0010
#define D_SA_NOCLDWAIT 0x0020
#define D_SA_SIGINFO   0x0040
#define D_SS_ONSTACK   0x0001
#define D_SS_DISABLE   0x0004
#define D_UNCATCHABLE  ((1u << (9 - 1)) | (1u << (17 - 1)))

struct d_sigaction {
    uint64_t handler;   /* 0 SIG_DFL, 1 SIG_IGN */
    uint64_t tramp;
    uint32_t mask;
    uint32_t flags;
};
static struct d_sigaction g_actions[32];
static uint32_t g_sigmask;
static volatile uint32_t g_pending_bits;
struct d_siginfo {
    int32_t signo;
    int32_t err;
    int32_t code;
    int32_t pid;
    uint32_t uid;
    int32_t status;
    uint64_t addr;
    uint64_t value;
    int64_t band;
    uint64_t pad[7];
};
static struct d_siginfo g_pend_si[32];
static uint64_t g_alt_sp, g_alt_size;
static int32_t g_alt_flags = D_SS_DISABLE;

struct d_stack {
    uint64_t ss_sp;
    uint64_t ss_size;
    int32_t ss_flags;
    int32_t pad;
};
struct d_ucontext {
    int32_t uc_onstack;
    uint32_t uc_sigmask;
    struct d_stack uc_stack;
    uint64_t uc_link;
    uint64_t uc_mcsize;
    uint64_t uc_mcontext;
};
struct d_thread_state64 {
    uint64_t rax, rbx, rcx, rdx, rdi, rsi, rbp, rsp;
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15;
    uint64_t rip, rflags, cs, fs, gs;
};
struct d_mcontext64 {
    uint8_t es[0x10];
    struct d_thread_state64 ss;
    uint8_t fs[0x210];
};
struct d_sigframe {
    struct d_siginfo si;          /* 0x000 */
    uint8_t pad0[8];              /* 0x068 -> uc at 0x070 */
    struct d_ucontext uc;         /* 0x070, size 0x38 */
    struct d_mcontext64 mc;       /* 0x0a8 == uc + 0x38 */
};
_Static_assert(sizeof(struct d_siginfo) == 104, "siginfo size");
_Static_assert(sizeof(struct d_ucontext) == 56, "ucontext size");
_Static_assert(sizeof(struct d_mcontext64) == 0x2c8, "mcontext size");
_Static_assert(__builtin_offsetof(struct d_sigframe, uc) == 0x70, "frame uc off");
_Static_assert(__builtin_offsetof(struct d_sigframe, mc) == 0xa8, "frame mc off");
_Static_assert(sizeof(struct d_sigframe) == 0x370, "frame size");

static int range_ok(uint64_t addr, size_t len, int prot) {
    if (!addr || len == 0 || addr + len < addr) return 0;
    const struct range *r = find_range(addr);
    if (!r || !(r->prot & prot) || addr + len > r->end) return 0;
    return 1;
}
static int guest_rd(uint64_t addr, void *out, size_t len) {
    if (!range_ok(addr, len, PROT_READ)) return 0;
    memcpy(out, (const void *)(uintptr_t)addr, len);
    return 1;
}
static int guest_wr(uint64_t addr, const void *in, size_t len) {
    if (!range_ok(addr, len, PROT_WRITE)) return 0;
    memcpy((void *)(uintptr_t)addr, in, len);
    return 1;
}
static int guest_on_altstack(uint64_t sp) {
    if (g_alt_flags & D_SS_DISABLE) return 0;
    if (!g_alt_sp || !g_alt_size) return 0;
    return sp >= g_alt_sp && sp < g_alt_sp + g_alt_size;
}
static void dmask_to_sigset(uint32_t dm, sigset_t *set) {
    sigemptyset(set);
    for (int ds = 1; ds <= 31; ds++) {
        if (!(dm & (1u << (ds - 1)))) continue;
        int ls = d2l_sig(ds);
        if (ls > 0) sigaddset(set, ls);
    }
}
static void uc_set_mask(ucontext_t *uc) {
    sigset_t set;
    dmask_to_sigset(g_sigmask, &set);
    uc->uc_sigmask = set;
}
static void host_apply_mask_now(uint32_t dm) {
    sigset_t set;
    dmask_to_sigset(dm, &set);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &set, NULL, (size_t)8);
}
static void host_sig_to_dsi(int dsig, const siginfo_t *si, struct d_siginfo *out) {
    memset(out, 0, sizeof(*out));
    out->signo = dsig;
    if (si) {
        out->err = si->si_errno ? darwin_errno(si->si_errno) : 0;
        out->code = si->si_code;
        out->pid = si->si_pid;
        out->uid = si->si_uid;
        out->status = si->si_status;
        out->addr = (uint64_t)(uintptr_t)si->si_addr;
    }
}
static void apply_guest_disposition(int dsig, const struct d_sigaction *act);
static int deliver_guest_frame(ucontext_t *uc, greg_t *g, int dsig,
                               const struct d_siginfo *si_in) {
    struct d_sigaction act = g_actions[dsig];
    if (act.handler <= 1 || !act.tramp) return 0;
    if (act.flags & D_SA_RESETHAND) {
        struct d_sigaction reset;
        memset(&reset, 0, sizeof(reset));
        g_actions[dsig] = reset;
        apply_guest_disposition(dsig, &reset);
    }
    if (!range_ok(act.tramp, 1, PROT_READ)) {
        glog("[S] signal %d trampoline 0x%llx not in guest range\n", dsig,
             (unsigned long long)act.tramp);
        return 0;
    }
    uint64_t orig_rsp = (uint64_t)g[REG_RSP];
    uint64_t orig_rip = (uint64_t)g[REG_RIP];
    int on_alt = guest_on_altstack(orig_rsp);
    int use_alt = (act.flags & D_SA_ONSTACK) && !(g_alt_flags & D_SS_DISABLE) &&
                  g_alt_sp && g_alt_size >= sizeof(struct d_sigframe) + 128 && !on_alt;
    uint64_t frame_addr;
    if (use_alt) {
        frame_addr = (g_alt_sp + g_alt_size - sizeof(struct d_sigframe)) & ~15ULL;
    } else {
        if (orig_rsp < sizeof(struct d_sigframe) + 128) return 0;
        frame_addr = (orig_rsp - 128 - sizeof(struct d_sigframe)) & ~15ULL;
    }
    if (!range_ok(frame_addr, sizeof(struct d_sigframe), PROT_READ | PROT_WRITE)) {
        glog("[S] signal %d frame 0x%llx not writable guest memory\n", dsig,
             (unsigned long long)frame_addr);
        return 0;
    }
    uint64_t new_rsp = frame_addr - 8;
    struct d_sigframe frame;
    memset(&frame, 0, sizeof(frame));
    if (si_in) frame.si = *si_in;
    frame.si.signo = dsig;
    uint32_t old_mask = g_sigmask;
    frame.uc.uc_onstack = on_alt ? 1 : 0;
    frame.uc.uc_sigmask = old_mask;
    frame.uc.uc_stack.ss_sp = g_alt_sp;
    frame.uc.uc_stack.ss_size = g_alt_size;
    frame.uc.uc_stack.ss_flags = g_alt_flags | (on_alt ? D_SS_ONSTACK : 0);
    frame.uc.uc_link = 0;
    frame.uc.uc_mcsize = sizeof(struct d_mcontext64);
    frame.uc.uc_mcontext = frame_addr + __builtin_offsetof(struct d_sigframe, mc);
    struct d_thread_state64 *ts = &frame.mc.ss;
    ts->rax = (uint64_t)g[REG_RAX]; ts->rbx = (uint64_t)g[REG_RBX];
    ts->rcx = (uint64_t)g[REG_RCX]; ts->rdx = (uint64_t)g[REG_RDX];
    ts->rdi = (uint64_t)g[REG_RDI]; ts->rsi = (uint64_t)g[REG_RSI];
    ts->rbp = (uint64_t)g[REG_RBP]; ts->rsp = (uint64_t)g[REG_RSP];
    ts->r8 = (uint64_t)g[REG_R8];   ts->r9 = (uint64_t)g[REG_R9];
    ts->r10 = (uint64_t)g[REG_R10]; ts->r11 = (uint64_t)g[REG_R11];
    ts->r12 = (uint64_t)g[REG_R12]; ts->r13 = (uint64_t)g[REG_R13];
    ts->r14 = (uint64_t)g[REG_R14]; ts->r15 = (uint64_t)g[REG_R15];
    ts->rip = orig_rip; ts->rflags = (uint64_t)g[REG_EFL];
    ts->cs = 0x33; ts->fs = 0; ts->gs = 0;
    if (si_in) memcpy(frame.mc.es + 0x08, &si_in->addr, 8);
    const uint8_t *fp = (const uint8_t *)uc->uc_mcontext.fpregs;
    if (fp) {
        memcpy(frame.mc.fs + 0x08, fp + 0, 2);          /* fcw */
        memcpy(frame.mc.fs + 0x0a, fp + 2, 2);          /* fsw */
        frame.mc.fs[0x0c] = fp[4];                      /* ftw */
        frame.mc.fs[0x0d] = fp[6];                      /* fop */
        memcpy(frame.mc.fs + 0x20, fp + 24, 4);         /* mxcsr */
        memcpy(frame.mc.fs + 0x24, fp + 28, 4);         /* mxcsr_mask */
        memcpy(frame.mc.fs + 0x28, fp + 160, 256);      /* xmm0..15 */
    }
    if (!guest_wr(frame_addr, &frame, sizeof(frame))) return 0;
    uint32_t new_mask = old_mask | act.mask;
    if (!(act.flags & D_SA_NODEFER)) new_mask |= 1u << (dsig - 1);
    new_mask &= ~D_UNCATCHABLE;
    g_sigmask = new_mask;
    uc_set_mask(uc);
    uint64_t si_gaddr = frame_addr + __builtin_offsetof(struct d_sigframe, si);
    uint64_t uc_addr = frame_addr + __builtin_offsetof(struct d_sigframe, uc);
    g[REG_RDI] = (greg_t)act.handler;
    g[REG_RSI] = (greg_t)((act.flags & D_SA_SIGINFO) ? 30 : 1);
    g[REG_RDX] = (greg_t)dsig;
    g[REG_RCX] = (greg_t)si_gaddr;
    g[REG_R8] = (greg_t)uc_addr;
    g[REG_R9] = 0;
    g[REG_RSP] = (greg_t)new_rsp;
    g[REG_RIP] = (greg_t)act.tramp;
    g[REG_EFL] = (greg_t)((uint64_t)g[REG_EFL] & ~(1ULL << 10));
    glog("[S] deliver dsig=%d handler=0x%llx tramp=0x%llx si=0x%llx uc=0x%llx alt=%d oldmask=0x%x newmask=0x%x from_rip=0x%llx from_rsp=0x%llx new_rsp=0x%llx\n",
         dsig, (unsigned long long)act.handler, (unsigned long long)act.tramp,
         (unsigned long long)si_gaddr, (unsigned long long)uc_addr, use_alt,
         old_mask, new_mask, (unsigned long long)orig_rip,
         (unsigned long long)orig_rsp, (unsigned long long)new_rsp);
    return 1;
}
static void queue_signal(int dsig, const struct d_siginfo *si) {
    if (dsig < 1 || dsig > 31) return;
    if (si) g_pend_si[dsig] = *si;
    __atomic_fetch_or(&g_pending_bits, 1u << (dsig - 1), __ATOMIC_RELEASE);
}
static void queue_self_signal(int dsig, int code) {
    struct d_siginfo dsi;
    memset(&dsi, 0, sizeof(dsi));
    dsi.signo = dsig;
    dsi.code = code;
    dsi.pid = g_self_gpid;
    dsi.uid = (uint32_t)syscall(SYS_getuid);
    queue_signal(dsig, &dsi);
}
/* Forward declaration for the synchronous-fault replacement path. */
static void reset_host_disposition(int lsig);
static void guest_host_signal_handler(int sig, siginfo_t *si, void *v) {
    ucontext_t *uc = (ucontext_t *)v;
    greg_t *g = uc->uc_mcontext.gregs;
    int dsig = l2d_sig(sig);
    if (dsig <= 0) return;
    int sync = (sig == SIGSEGV || sig == SIGILL || sig == SIGBUS ||
                sig == SIGFPE || sig == SIGTRAP);
    if (sync) {
        struct d_sigaction act = g_actions[dsig];
        if (act.handler > 1 && act.tramp) {
            struct d_siginfo dsi;
            host_sig_to_dsi(dsig, si, &dsi);
            if (deliver_guest_frame(uc, g, dsig, &dsi)) return;
        }
        glog("[S] synchronous host signal %d (dsig %d) with no usable guest handler\n",
             sig, dsig);
        _exit(128 + (sig & 0x7f));
    }
    struct d_siginfo dsi;
    host_sig_to_dsi(dsig, si, &dsi);
    g_pend_si[dsig] = dsi;
    __atomic_fetch_or(&g_pending_bits, 1u << (dsig - 1), __ATOMIC_RELEASE);
}
static void reset_host_disposition(int lsig) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    if (lsig == SIGSEGV || lsig == SIGILL || lsig == SIGBUS || lsig == SIGFPE) {
        sa.sa_sigaction = fatal_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    } else {
        sa.sa_handler = SIG_DFL;
    }
    sigaction(lsig, &sa, NULL);
}
static void install_guest_host_handler(int lsig, const struct d_sigaction *act) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = guest_host_signal_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (act->flags & D_SA_NODEFER) sa.sa_flags |= SA_NODEFER;
    if (lsig == SIGCHLD && (act->flags & D_SA_NOCLDSTOP)) sa.sa_flags |= SA_NOCLDSTOP;
    if (sigaction(lsig, &sa, NULL) != 0)
        glog("[S] host sigaction %d failed: %d\n", lsig, errno);
}
static void apply_guest_disposition(int dsig, const struct d_sigaction *act) {
    int ls = d2l_sig(dsig);
    if (ls <= 0) return;
    int caught = (act->handler > 1 && act->tramp && range_ok(act->tramp, 1, PROT_READ));
    if (dsig == 20) {
        /* keep host SIGCHLD at SIG_DFL when not caught so Linux does not auto-reap */
        if (caught) install_guest_host_handler(ls, act);
        else reset_host_disposition(ls);
        return;
    }
    if (caught) { install_guest_host_handler(ls, act); return; }
    if (act->handler == 1 && ls != SIGKILL && ls != SIGSTOP) {
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        sigaction(ls, &sa, NULL);
    } else {
        reset_host_disposition(ls);
    }
}
static int try_deliver_pending(greg_t *g, ucontext_t *uc, int restart_ok,
                               uint64_t orig_rip, uint64_t orig_rax) {
    for (int n = 0; n < 32; n++) {
        uint32_t bits = __atomic_load_n(&g_pending_bits, __ATOMIC_ACQUIRE);
        uint32_t avail = bits & ~g_sigmask;
        if (!avail) return 0;
        int dsig = __builtin_ctz(avail) + 1;
        struct d_sigaction act = g_actions[dsig];
        if (act.handler <= 1) {
            __atomic_fetch_and(&g_pending_bits, ~(1u << (dsig - 1)), __ATOMIC_ACQ_REL);
            if (act.handler == 0 && dsig != 20 && dsig != 23 && dsig != 28 && dsig != 16 && dsig != 19) {
                glog("[S] pending dsig=%d default action (no termination implemented)\n", dsig);
            }
            continue;
        }
        struct d_siginfo dsi = g_pend_si[dsig];
        if (restart_ok && (act.flags & D_SA_RESTART) && orig_rip >= 2 &&
            range_ok(orig_rip - 2, 2, PROT_READ)) {
            const uint8_t *ip = (const uint8_t *)(uintptr_t)(orig_rip - 2);
            if (ip[0] == 0x0f && ip[1] == 0x05) {
                g[REG_RIP] = (greg_t)(orig_rip - 2);
                g[REG_RAX] = (greg_t)orig_rax;
                g[REG_EFL] = (greg_t)((uint64_t)g[REG_EFL] & ~1ULL);
                glog("[S] SA_RESTART: will restart syscall at rip=0x%llx rax=0x%llx\n",
                     (unsigned long long)(orig_rip - 2), (unsigned long long)orig_rax);
            }
        }
        if (!deliver_guest_frame(uc, g, dsig, &dsi)) return 0;
        __atomic_fetch_and(&g_pending_bits, ~(1u << (dsig - 1)), __ATOMIC_ACQ_REL);
        return 1;
    }
    return 0;
}
static void do_guest_sigaction(greg_t *g, uint64_t dsig_w, uint64_t nsap, uint64_t osap) {
    int dsig = (int)dsig_w;
    if (dsig < 1 || dsig > 31) { ret_err(g, EINVAL); return; }
    if (nsap && (dsig == 9 || dsig == 17)) { ret_err(g, EINVAL); return; }
    if (osap && !range_ok(osap, 16, PROT_WRITE)) { ret_err(g, EFAULT); return; }
    if (nsap && !range_ok(nsap, 24, PROT_READ)) { ret_err(g, EFAULT); return; }
    struct d_sigaction newa;
    memset(&newa, 0, sizeof(newa));
    int has_new = 0;
    if (nsap) {
        uint8_t raw[24];
        if (!guest_rd(nsap, raw, sizeof(raw))) { ret_err(g, EFAULT); return; }
        memcpy(&newa.handler, raw + 0, 8);
        memcpy(&newa.tramp, raw + 8, 8);
        memcpy(&newa.mask, raw + 16, 4);
        memcpy(&newa.flags, raw + 20, 4);
        newa.mask &= ~D_UNCATCHABLE;
        has_new = 1;
    }
    struct d_sigaction old = g_actions[dsig];
    if (has_new) {
        g_actions[dsig] = newa;
        apply_guest_disposition(dsig, &newa);
    }
    if (osap) {
        uint8_t raw[16];
        memset(raw, 0, sizeof(raw));
        memcpy(raw + 0, &old.handler, 8);
        memcpy(raw + 8, &old.mask, 4);
        memcpy(raw + 12, &old.flags, 4);
        if (!guest_wr(osap, raw, sizeof(raw))) { ret_err(g, EFAULT); return; }
    }
    glog("[S] sigaction dsig=%d set=%d handler=0x%llx tramp=0x%llx mask=0x%x flags=0x%x old_handler=0x%llx\n",
         dsig, has_new, (unsigned long long)(has_new ? newa.handler : old.handler),
         (unsigned long long)(has_new ? newa.tramp : old.tramp),
         has_new ? newa.mask : old.mask, has_new ? newa.flags : old.flags,
         (unsigned long long)old.handler);
    ret_ok(g, 0);
}
static void do_guest_sigprocmask(greg_t *g, ucontext_t *uc, uint64_t how,
                                 uint64_t setp, uint64_t osetp) {
    int h = (int)how;
    if (h != 1 && h != 2 && h != 3) { ret_err(g, EINVAL); return; }
    if (osetp && !range_ok(osetp, 4, PROT_WRITE)) { ret_err(g, EFAULT); return; }
    if (setp && !range_ok(setp, 4, PROT_READ)) { ret_err(g, EFAULT); return; }
    uint32_t old = g_sigmask;
    if (osetp) { uint32_t tmp = old; if (!guest_wr(osetp, &tmp, 4)) { ret_err(g, EFAULT); return; } }
    if (setp) {
        uint32_t dm = 0;
        if (!guest_rd(setp, &dm, 4)) { ret_err(g, EFAULT); return; }
        dm &= ~D_UNCATCHABLE;
        uint32_t next = old;
        if (h == 1) next = old | dm;
        else if (h == 2) next = old & ~dm;
        else next = dm;
        g_sigmask = next & ~D_UNCATCHABLE;
        glog("[S] sigprocmask how=%d set=0x%x old=0x%x new=0x%x\n", h, dm, old, g_sigmask);
    }
    uc_set_mask(uc);
    ret_ok(g, 0);
}
static void do_guest_sigaltstack(greg_t *g, uint64_t nssp, uint64_t ossp) {
    uint64_t cur_rsp = (uint64_t)g[REG_RSP];
    int on_alt = guest_on_altstack(cur_rsp);
    if (ossp && !range_ok(ossp, 24, PROT_WRITE)) { ret_err(g, EFAULT); return; }
    if (nssp && !range_ok(nssp, 24, PROT_READ)) { ret_err(g, EFAULT); return; }
    if (ossp) {
        struct d_stack old;
        memset(&old, 0, sizeof(old));
        old.ss_sp = g_alt_sp;
        old.ss_size = g_alt_size;
        old.ss_flags = g_alt_flags | (on_alt ? D_SS_ONSTACK : 0);
        if (!guest_wr(ossp, &old, sizeof(old))) { ret_err(g, EFAULT); return; }
    }
    if (nssp) {
        struct d_stack ns;
        if (!guest_rd(nssp, &ns, sizeof(ns))) { ret_err(g, EFAULT); return; }
        if (ns.ss_flags & ~D_SS_DISABLE) { ret_err(g, EINVAL); return; }
        if (on_alt) { ret_err(g, EPERM); return; }
        if (ns.ss_flags & D_SS_DISABLE) {
            g_alt_sp = 0; g_alt_size = 0; g_alt_flags = D_SS_DISABLE;
        } else {
            if (ns.ss_size < 32768) { ret_err(g, ENOMEM); return; }
            if (!range_ok(ns.ss_sp, 1, PROT_READ | PROT_WRITE)) { ret_err(g, EFAULT); return; }
            g_alt_sp = ns.ss_sp;
            g_alt_size = ns.ss_size;
            g_alt_flags = 0;
        }
        glog("[S] sigaltstack set sp=0x%llx size=%llu flags=0x%x\n",
             (unsigned long long)g_alt_sp, (unsigned long long)g_alt_size, g_alt_flags);
    }
    ret_ok(g, 0);
}
static int do_guest_sigreturn(greg_t *g, ucontext_t *uc, uint64_t uctx_addr,
                              uint64_t infostyle, uint64_t a2) {
    struct d_ucontext duc;
    if (!uctx_addr || !guest_rd(uctx_addr, &duc, sizeof(duc))) {
        glog("[S] sigreturn uctx=0x%llx unreadable style=%llu\n",
             (unsigned long long)uctx_addr, (unsigned long long)infostyle);
        ret_err(g, EFAULT);
        return 0;
    }
    if (!duc.uc_mcontext || !range_ok(duc.uc_mcontext, sizeof(struct d_mcontext64), PROT_READ)) {
        glog("[S] sigreturn uctx=0x%llx mcontext=0x%llx invalid\n",
             (unsigned long long)uctx_addr, (unsigned long long)duc.uc_mcontext);
        ret_err(g, EINVAL);
        return 0;
    }
    struct d_mcontext64 mc;
    if (!guest_rd(duc.uc_mcontext, &mc, sizeof(mc))) { ret_err(g, EFAULT); return 0; }
    const struct d_thread_state64 *ts = &mc.ss;
    g[REG_RAX] = (greg_t)ts->rax; g[REG_RBX] = (greg_t)ts->rbx;
    g[REG_RCX] = (greg_t)ts->rcx; g[REG_RDX] = (greg_t)ts->rdx;
    g[REG_RDI] = (greg_t)ts->rdi; g[REG_RSI] = (greg_t)ts->rsi;
    g[REG_RBP] = (greg_t)ts->rbp; g[REG_RSP] = (greg_t)ts->rsp;
    g[REG_R8] = (greg_t)ts->r8;   g[REG_R9] = (greg_t)ts->r9;
    g[REG_R10] = (greg_t)ts->r10; g[REG_R11] = (greg_t)ts->r11;
    g[REG_R12] = (greg_t)ts->r12; g[REG_R13] = (greg_t)ts->r13;
    g[REG_R14] = (greg_t)ts->r14; g[REG_R15] = (greg_t)ts->r15;
    g[REG_RIP] = (greg_t)ts->rip; g[REG_EFL] = (greg_t)ts->rflags;
    g_sigmask = duc.uc_sigmask & ~D_UNCATCHABLE;
    uc_set_mask(uc);
    uint8_t *fp = (uint8_t *)uc->uc_mcontext.fpregs;
    if (fp) {
        memcpy(fp + 24, mc.fs + 0x20, 4);
        memcpy(fp + 160, mc.fs + 0x28, 256);
    }
    glog("[S] sigreturn uctx=0x%llx mctx=0x%llx style=%llu a2=0x%llx rc=0x%llx rip=0x%llx rsp=0x%llx rax=0x%llx mask=0x%x\n",
         (unsigned long long)uctx_addr, (unsigned long long)duc.uc_mcontext,
         (unsigned long long)infostyle, (unsigned long long)a2,
         (unsigned long long)ts->rcx, (unsigned long long)ts->rip,
         (unsigned long long)ts->rsp, (unsigned long long)ts->rax, g_sigmask);
    return 1;
}
static void do_guest_sigsuspend(greg_t *g, ucontext_t *uc, uint64_t maskval) {
    uint32_t old = g_sigmask;
    uint32_t temp = (uint32_t)maskval & ~D_UNCATCHABLE;
    g_sigmask = temp;
    uc_set_mask(uc);
    host_apply_mask_now(temp);
    while (!(__atomic_load_n(&g_pending_bits, __ATOMIC_ACQUIRE) & ~temp)) {
        sigset_t set;
        dmask_to_sigset(temp, &set);
        syscall(SYS_rt_sigsuspend, &set, (size_t)8);
    }
    g_sigmask = old;
    uc_set_mask(uc);
    host_apply_mask_now(old);
    glog("[S] sigsuspend mask=0x%x pending=0x%x -> EINTR\n", temp,
         __atomic_load_n(&g_pending_bits, __ATOMIC_ACQUIRE));
    ret_err(g, EINTR);
}

static int guest_open_at(greg_t *g, int dirfd, const char *path, uint64_t flags, uint64_t mode) {
    char full[1024];
    if (!strcmp(path, "/dev/null")) {
        int lf0 = open_flags_to_linux(flags);
        long r0 = syscall(SYS_openat, AT_FDCWD, "/dev/null", lf0, (mode_t)mode);
        glog("[G] open path=\"/dev/null\" (host /dev/null) -> %ld\n", r0);
        if (r0 < 0) { ret_err(g, errno); return 0; }
        ret_ok(g, (uint64_t)r0);
        return 1;
    }
    int rr = resolve_guest_at(dirfd, path, full, sizeof(full));
    if (rr == -2) {
        glog("[G] open path=\"%s\" REFUSED (escapes ROOT)\n", path);
        ret_err(g, EACCES);
        return 0;
    }
    if (rr != 0) {
        glog("[G] open path=\"%s\" REFUSED (invalid path)\n", path);
        ret_err(g, ENOENT);
        return 0;
    }
    glog("[G] open%s path=\"%s\" resolved=\"%s\" flags=0x%llx mode=0x%llx\n",
         dirfd >= 0 ? "at" : "", path, full, (unsigned long long)flags, (unsigned long long)mode);
    int lf = open_flags_to_linux(flags);
    long r = syscall(SYS_openat, AT_FDCWD, full, lf, (mode_t)mode);
    if (r < 0) { ret_err(g, errno); return 0; }
    ret_ok(g, (uint64_t)r);
    return 1;
}

static int guest_stat_path(greg_t *g, const char *path, void *out, int is_lstat) {
    char full[1024];
    int rr = resolve_guest_path(path, full, sizeof(full));
    if (rr == -2) {
        glog("[G] stat path=\"%s\" REFUSED (escapes ROOT)\n", path);
        ret_err(g, EACCES);
        return 0;
    }
    if (rr != 0) {
        glog("[G] stat path=\"%s\" REFUSED (invalid path)\n", path);
        ret_err(g, ENOENT);
        return 0;
    }
    glog("[G] stat path=\"%s\" resolved=\"%s\"\n", path, full);
    struct stat st;
    long r = syscall(SYS_newfstatat, AT_FDCWD, full, &st, is_lstat ? AT_SYMLINK_NOFOLLOW : 0);
    if (r < 0) { ret_err(g, errno); return 0; }
    fill_darwin_stat(out, &st);
    ret_ok(g, 0);
    return 1;
}

/* Minimal sysctl: name2oid translation plus a small set of names dyld asks for. */
struct sysctl_entry {
    char name[96];
    int type; /* 0 str, 1 i32, 2 i64 */
    int64_t ival;
    char sval[128];
};
static struct sysctl_entry g_sysctl[64];
static int g_nsysctl;

static int sysctl_find_or_add(const char *nm, size_t nl) {
    if (nl >= sizeof(g_sysctl[0].name)) return -1;
    for (int i = 0; i < g_nsysctl; i++)
        if (strlen(g_sysctl[i].name) == nl && !memcmp(g_sysctl[i].name, nm, nl)) return i;
    if (g_nsysctl >= 64) return -1;
    int i = g_nsysctl++;
    struct sysctl_entry *e = &g_sysctl[i];
    memset(e, 0, sizeof(*e));
    memcpy(e->name, nm, nl);
    e->name[nl] = 0;
    e->type = 0;
    if (!strcmp(e->name, "kern.bootargs")) { e->type = 0; strcpy(e->sval, ""); }
    else if (!strcmp(e->name, "kern.ostype")) { e->type = 0; strcpy(e->sval, "Darwin"); }
    else if (!strcmp(e->name, "kern.osversion")) { e->type = 0; strcpy(e->sval, "26G0"); }
    else if (!strcmp(e->name, "kern.osproductversion")) { e->type = 0; strcpy(e->sval, "26.6.2"); }
    else if (!strcmp(e->name, "kern.osreleasetype")) { e->type = 0; strcpy(e->sval, "User"); }
    else if (!strcmp(e->name, "kern.osbuildconfig")) { e->type = 0; strcpy(e->sval, "user"); }
    else if (!strcmp(e->name, "kern.osrelease")) { e->type = 0; strcpy(e->sval, "27.2.0"); }
    else if (!strcmp(e->name, "kern.osrevision")) { e->type = 1; e->ival = 0; }
    else if (!strcmp(e->name, "kern.version")) { e->type = 0; strcpy(e->sval, "Darwin Kernel Version 27.2.0: iDroid native probe"); }
    else if (!strcmp(e->name, "kern.hostname")) { e->type = 0; strcpy(e->sval, "idroid"); }
    else if (!strcmp(e->name, "kern.maxproc")) { e->type = 1; e->ival = 266; }
    else if (!strcmp(e->name, "kern.maxfiles")) { e->type = 1; e->ival = 1024; }
    else if (!strcmp(e->name, "kern.argmax")) { e->type = 1; e->ival = 1024 * 1024; }
    else if (!strcmp(e->name, "kern.hostid")) { e->type = 1; e->ival = 0; }
    else if (!strcmp(e->name, "hw.machine")) { e->type = 0; strcpy(e->sval, "x86_64"); }
    else if (!strcmp(e->name, "hw.model")) { e->type = 0; strcpy(e->sval, "iDroid"); }
    else if (!strcmp(e->name, "hw.byteorder")) { e->type = 1; e->ival = 1234; }
    else if (!strcmp(e->name, "security.mac.lockdown_mode_state") ||
             !strcmp(e->name, "security.mac.lockdown_mode_state_public")) { e->type = 1; e->ival = 0; }
    else if (!strcmp(e->name, "hw.ncpu") || !strcmp(e->name, "hw.availcpu") ||
             !strcmp(e->name, "hw.activecpu") || !strcmp(e->name, "hw.physicalcpu") ||
             !strcmp(e->name, "hw.logicalcpu")) { e->type = 1; e->ival = 2; }
    else if (!strcmp(e->name, "hw.pagesize") || !strcmp(e->name, "hw.pagesize32")) { e->type = 2; e->ival = 4096; }
    else if (!strcmp(e->name, "hw.memsize") || !strcmp(e->name, "hw.physmem") ||
             !strcmp(e->name, "hw.usermem")) { e->type = 2; e->ival = (int64_t)1024 * 1024 * 1024; }
    else if (!strcmp(e->name, "hw.cputype")) { e->type = 1; e->ival = 0x01000007; }
    else if (!strcmp(e->name, "hw.cpusubtype")) { e->type = 1; e->ival = 3; }
    else if (!strcmp(e->name, "hw.cpu64bit_capable") ||
             !strcmp(e->name, "hw.optional.floatingpoint")) { e->type = 1; e->ival = 1; }
    else if (!strcmp(e->name, "kern.hv_vmm_present")) { e->type = 1; e->ival = 1; }
    else if (!strcmp(e->name, "kern.development") || !strcmp(e->name, "kern.minimalboot")) { e->type = 1; e->ival = 0; }
    else if (!strcmp(e->name, "hw.cachelinesize")) { e->type = 2; e->ival = 64; }
    else if (!strcmp(e->name, "kern.secure_kernel")) { e->type = 1; e->ival = 1; }
    else { e->type = 1; e->ival = 0; } /* unknown: keep value 0, logged below */
    return i;
}

static void do_sysctl(greg_t *g, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                      uint64_t a4, uint64_t a5) {
    if (!a0 || a1 < 1 || a1 > 8) { ret_err(g, EINVAL); return; }
    int name[8];
    for (uint64_t i = 0; i < a1; i++) name[i] = ((const int *)(uintptr_t)a0)[i];
    if (a1 >= 2 && name[0] == 0 && name[1] == 3) {
        /* name2oid: newp = name string, oldp = int[] OID, oldlenp = capacity */
        const char *nm = (const char *)(uintptr_t)a4;
        size_t nl = (size_t)a5;
        if (!nm) { ret_err(g, EFAULT); return; }
        while (nl && nm[nl - 1] == 0) nl--;
        if (nl > 80) { ret_err(g, ENOENT); return; }
        char nb[96]; memcpy(nb, nm, nl); nb[nl] = 0;
        int idx = sysctl_find_or_add(nb, nl);
        if (idx < 0) { ret_err(g, ENOENT); return; }
        int oid = 0x1000 + idx;
        uint64_t len = 4;
        if (!a3) { ret_ok(g, 0); return; }
        uint64_t cap = 0;
        memcpy(&cap, (const void *)(uintptr_t)a3, 8);
        memcpy((void *)(uintptr_t)a3, &len, 8);
        if (a2 && cap < 4) { ret_err(g, ENOMEM); return; }
        if (a2) memcpy((void *)(uintptr_t)a2, &oid, 4);
        glog("[G] sysctl name2oid \"%s\" -> oid %d\n", nb, oid);
        ret_ok(g, 0);
        return;
    }
    if (a1 >= 2 && name[0] == 0 && name[1] == 4) { /* oidfmt */
        ret_err(g, ENOENT); return;
    }
    if (a1 >= 2 && name[0] == 0 && name[1] == 1) { /* name */
        ret_err(g, ENOENT); return;
    }
    /* Fixed numeric MIBs used by libc uname/gethostname (public BSD sysctl ABI). */
    if (a1 == 2 && name[0] == 1) {
        const char *nm = NULL;
        switch (name[1]) {
        case 1: nm = "kern.ostype"; break;
        case 2: nm = "kern.osrelease"; break;
        case 3: nm = "kern.osrevision"; break;
        case 4: nm = "kern.version"; break;
        case 6: nm = "kern.maxproc"; break;
        case 7: nm = "kern.maxfiles"; break;
        case 8: nm = "kern.argmax"; break;
        case 10: nm = "kern.hostname"; break;
        case 11: nm = "kern.hostid"; break;
        case 27: nm = "kern.osversion"; break;
        default: break;
        }
        if (nm) {
            int idx = sysctl_find_or_add(nm, strlen(nm));
            if (idx >= 0) { a1 = 1; name[0] = 0x1000 + idx; }
        }
    } else if (a1 == 2 && name[0] == 6) {
        const char *nm = NULL;
        switch (name[1]) {
        case 1: nm = "hw.machine"; break;
        case 2: nm = "hw.model"; break;
        case 3: nm = "hw.ncpu"; break;
        case 4: nm = "hw.byteorder"; break;
        case 5: nm = "hw.memsize"; break;
        case 6: nm = "hw.usermem"; break;
        case 7: nm = "hw.pagesize"; break;
        default: break;
        }
        if (nm) {
            int idx = sysctl_find_or_add(nm, strlen(nm));
            if (idx >= 0) { a1 = 1; name[0] = 0x1000 + idx; }
        }
    }
    if (a1 == 2 && name[0] == 1 && name[1] == 59) { /* kern.usrstack64 */
        uint64_t val = 0;
        for (int ri = 0; ri < nranges; ri++)
            if (!strcmp(ranges[ri].name, "stack")) val = ranges[ri].end;
        if (!val) val = 0x170000000ULL;
        if (!a3) { ret_ok(g, 0); return; }
        uint64_t cap = 0; memcpy(&cap, (const void *)(uintptr_t)a3, 8);
        if (a2 && cap < sizeof(val)) {
            uint64_t n = cap; memcpy((void *)(uintptr_t)a3, &n, 8);
            ret_err(g, ENOMEM); return;
        }
        if (a2 && cap) memcpy((void *)(uintptr_t)a2, &val, sizeof(val));
        uint64_t l = sizeof(val); memcpy((void *)(uintptr_t)a3, &l, 8);
        glog("[G] sysctl kern.usrstack64 -> 0x%llx\n", (unsigned long long)val);
        ret_ok(g, 0);
        return;
    }
    if (a1 == 1 && name[0] >= 0x1000 && name[0] < 0x1000 + g_nsysctl) {
        struct sysctl_entry *e = &g_sysctl[name[0] - 0x1000];
        if (a4) { ret_ok(g, 0); return; }
        const void *src; size_t len;
        int32_t i32v = (int32_t)e->ival;
        if (e->type == 0) { src = e->sval; len = strlen(e->sval) + 1; }
        else if (e->type == 1) { src = &i32v; len = 4; }
        else { src = &e->ival; len = 8; }
        if (!a3) { ret_ok(g, 0); return; }
        uint64_t cap = 0; memcpy(&cap, (const void *)(uintptr_t)a3, 8);
        if (a2 && cap < len) {
            uint64_t n = cap;
            if (e->type == 0) { memcpy((void *)(uintptr_t)a2, src, (size_t)n); }
            memcpy((void *)(uintptr_t)a3, &n, 8);
            glog("[G] sysctl \"%s\" cap=%llu < len=%zu -> ENOMEM\n", e->name,
                 (unsigned long long)cap, len);
            ret_err(g, ENOMEM);
            return;
        }
        if (a2 && cap) memcpy((void *)(uintptr_t)a2, src, len);
        uint64_t l = len; memcpy((void *)(uintptr_t)a3, &l, 8);
        glog("[G] sysctl \"%s\" -> len=%zu val=%lld\n", e->name, len,
             (long long)(e->type == 1 ? (int64_t)i32v : e->ival));
        ret_ok(g, 0);
        return;
    }
    glog("[G] sysctl unknown oid %d.%d namelen=%llu -> ENOENT\n",
         name[0], a1 > 1 ? name[1] : -1, (unsigned long long)a1);
    ret_err(g, ENOENT);
}


/* Apply x86_64 dyld-cache slide-info version 2 chains to a mapped mapping.
 * Observed layout: header 0x28 bytes; u16 page_starts entries are in 4-byte units;
 * pointer raw value has target offset in low 40 bits, chain delta (in 4-byte units)
 * in delta_mask, and value_add added; a zero delta ends the page chain. */
static int apply_cache_slide(uint64_t saddr, uint64_t ssize, uint64_t map_addr,
                             uint64_t map_size, uint64_t slide,
                             uint32_t *out_pages, uint64_t *out_ptrs) {
    if (!saddr || ssize < 0x28) return -1;
    const uint8_t *si = (const uint8_t *)(uintptr_t)saddr;
    uint32_t version = rd32(si + 0);
    uint32_t page_size = rd32(si + 4);
    uint32_t starts_off = rd32(si + 8);
    uint32_t starts_cnt = rd32(si + 0xc);
    uint32_t extras_off = rd32(si + 0x10);
    uint32_t extras_cnt = rd32(si + 0x14);
    uint64_t delta_mask = rd64(si + 0x18);
    uint64_t value_add = rd64(si + 0x20);
    if (version != 2 || page_size != PAGE || extras_cnt != 0) {
        glog("[G]  slide_info version=%u page_size=0x%x extras=%u unsupported\n",
             version, page_size, extras_cnt);
        return -1;
    }
    if ((uint64_t)starts_off + (uint64_t)starts_cnt * 2 > ssize) return -1;
    uint32_t shift = 0;
    while (shift < 64 && !((delta_mask >> shift) & 1)) shift++;
    if (shift >= 64) return -1;
    const uint8_t *starts = si + starts_off;
    uint32_t pages_done = 0;
    uint64_t nptrs = 0;
    for (uint32_t p = 0; p < starts_cnt; p++) {
        uint16_t start;
        memcpy(&start, starts + (uint64_t)p * 2, 2);
        if (start == 0x4000 || start == 0xffff) continue;
        uint64_t page_va = map_addr + (uint64_t)p * page_size;
        if ((uint64_t)p * page_size + page_size > map_size) break;
        uint8_t *page = (uint8_t *)(uintptr_t)page_va;
        uint64_t off = (uint64_t)start * 4;
        pages_done++;
        uint32_t steps = 0;
        while (off + 8 <= page_size && steps++ < page_size / 4) {
            uint64_t raw = rd64(page + off);
            uint64_t field = (raw & delta_mask) >> shift;
            uint64_t target = value_add + (raw & 0x000000ffffffffffULL) + slide;
            memcpy(page + off, &target, 8);
            nptrs++;
            if (field == 0) break;
            uint64_t step = field * 4;
            if (!step || off + step + 8 > page_size) {
                glog("[G]  slide_info page %u chain leaves page at off 0x%llx step 0x%llx\n",
                     p, (unsigned long long)off, (unsigned long long)step);
                break;
            }
            off += step;
        }
    }
    if (out_pages) *out_pages = pages_done;
    if (out_ptrs) *out_ptrs = nptrs;
    (void)extras_off;
    return 0;
}

static int guest_read_mem(uint64_t addr, void *out, size_t len) {
    if (!addr || !len) return 0;
    const struct range *r = find_range(addr);
    if (!r || !(r->prot & PROT_READ) || addr + len > r->end) return 0;
    struct iovec li = { out, len }, ri = { (void *)(uintptr_t)addr, len };
    ssize_t got = syscall(SYS_process_vm_readv, (long)syscall(SYS_getpid), &li, 1, &ri, 1, 0);
    return got == (ssize_t)len;
}

static int guest_read_cstr(uint64_t addr, char *out, size_t cap) {
    if (!addr || cap < 2) return 0;
    const struct range *r = find_range(addr);
    if (!r || !(r->prot & PROT_READ)) return 0;
    size_t maxlen = (size_t)(r->end - addr);
    if (maxlen > cap - 1) maxlen = cap - 1;
    if (!maxlen) return 0;
    struct iovec li = { out, maxlen }, ri = { (void *)(uintptr_t)addr, maxlen };
    ssize_t got = syscall(SYS_process_vm_readv, (long)syscall(SYS_getpid), &li, 1, &ri, 1, 0);
    if (got <= 0) return 0;
    for (ssize_t i = 0; i < got; i++) if (out[i] == 0) return 1;
    out[got < (ssize_t)cap ? got : (ssize_t)cap - 1] = 0;
    return 0;
}

static void sys_handler(int sig, siginfo_t *si, void *uctx) {
    (void)sig;
    ucontext_t *uc = (ucontext_t *)uctx;
    greg_t *g = uc->uc_mcontext.gregs;
    uint64_t rax = (uint64_t)g[REG_RAX];
    uint64_t orig_rip = (uint64_t)g[REG_RIP];
    uint64_t orig_rax_saved = rax;
    int restart_ok = 0;
    uint32_t r32 = (uint32_t)rax;
    uint32_t cls = r32 >> 24;
    uint32_t num = r32 & 0xFFFFFFU;
    int idx = nlogs;
    if (idx < MAXLOG) {
        struct trap_rec *r = &logs[idx];
        r->cls = cls; r->num = num;
        r->arg[0] = (uint64_t)g[REG_RDI];
        r->arg[1] = (uint64_t)g[REG_RSI];
        r->arg[2] = (uint64_t)g[REG_RDX];
        r->arg[3] = (uint64_t)g[REG_R10];
        r->arg[4] = (uint64_t)g[REG_R8];
        r->arg[5] = (uint64_t)g[REG_R9];
        r->rip = (uint64_t)g[REG_RIP];
        r->saved_rax = rax;
#ifdef si_syscall
        r->syscall_nr = (int32_t)si->si_syscall;
        r->arch_val = (uint32_t)si->si_arch;
#else
        r->syscall_nr = -999; r->arch_val = 0;
#endif
    }
    nlogs = idx + 1;
    if (selftest_mode) {
        st_si_syscall = (uint64_t)(int64_t)si->si_syscall;
        st_si_arch = (uint32_t)si->si_arch;
        st_uc_rax = rax; st_uc_rip = (uint64_t)g[REG_RIP];
        st_uc_efl = (uint64_t)g[REG_EFL];
        st_uc_rdi = (uint64_t)g[REG_RDI]; st_uc_rsi = (uint64_t)g[REG_RSI];
        st_uc_rdx = (uint64_t)g[REG_RDX]; st_uc_r10 = (uint64_t)g[REG_R10];
        st_uc_r8 = (uint64_t)g[REG_R8]; st_uc_r9 = (uint64_t)g[REG_R9];
        st_nsys = (uint64_t)nlogs;
    }

    if (g_gs_base) {
        static uint64_t last_slot = 0;
        uint64_t cur = rd64((const uint8_t *)(uintptr_t)(g_gs_base + 0x18));
        if (cur != last_slot) {
            glog("[G] gs:0x18 changed 0x%llx -> 0x%llx at trap #%d cls=0x%x num=0x%x rax=0x%llx\n",
                 (unsigned long long)last_slot, (unsigned long long)cur, idx, cls, num, (unsigned long long)rax);
            last_slot = cur;
        }
    }
    uint64_t a0 = (uint64_t)g[REG_RDI], a1 = (uint64_t)g[REG_RSI], a2 = (uint64_t)g[REG_RDX];
    uint64_t a3 = (uint64_t)g[REG_R10], a4 = (uint64_t)g[REG_R8], a5 = (uint64_t)g[REG_R9];

    if (cls == 3 && num == 3) { /* machine call: set gs base from rdi */
        g_gs_base = a0;
        glog("[G] set_gs base=0x%llx qwords: 0x%llx 0x%llx 0x%llx 0x%llx\n",
             (unsigned long long)a0,
             (unsigned long long)rd64((const uint8_t *)(uintptr_t)a0),
             (unsigned long long)rd64((const uint8_t *)(uintptr_t)a0 + 8),
             (unsigned long long)rd64((const uint8_t *)(uintptr_t)a0 + 16),
             (unsigned long long)rd64((const uint8_t *)(uintptr_t)a0 + 24));
        long r = linux_arch_prctl(0x1001 /* ARCH_SET_GS */, (long)a0);
        if (r == 0) ret_ok(g, 0); else ret_err(g, EBADF);
    } else if (cls == 1) {
        /* Mach traps */
        if (num == 0x1c) { ret_ok(g, 0x103); }          /* task_self_trap */
        else if (num == 0x1d) { ret_ok(g, 0x303); }     /* host_self_trap */
        else if (num == 0x1a) { ret_ok(g, 0x203); }     /* mach_reply_port */
        else if (num == 0x1b) { ret_ok(g, g_thread_port); } /* thread_self_trap */
        else if (num == 0x18) {                         /* mach_port_construct_trap */
            /* (task, options*, context, name*) */
            static uint32_t next_port = 0x500;
            if (a3) *(uint32_t *)(uintptr_t)a3 = next_port++;
            ret_ok(g, 0);
        }
        else if (num == 0x46) { /* host_create_mach_voucher_trap(host, recipes, size, voucher*) */
            if (a2 > 5120) ret_ok(g, 4);
            else {
                if (a3) *(uint32_t *)(uintptr_t)a3 = 0x700;
                glog("[G] host_create_mach_voucher host=0x%llx recipes=0x%llx size=%llu -> voucher=0x700\n",
                     (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2);
                ret_ok(g, 0);
            }
        }
        else if (num == 0x12 || num == 0x13 || num == 0x19) {
            /* port deallocate / mod_refs / destruct: succeed for synthetic rights */
            ret_ok(g, 0);
        }
        else if (num == 0x0e) {                         /* mach_vm_protect_trap */
            /* args: task, addr, size, set_max, new_prot */
            int prot = 0;
            if (a4 & 1) prot |= PROT_READ;
            if (a4 & 2) prot |= PROT_WRITE;
            if (a4 & 4) prot |= PROT_EXEC;
            uint64_t start = a1 & ~(PAGE - 1);
            uint64_t end = ROUNDUP(a1 + a2, PAGE);
            long r = syscall(SYS_mprotect, (void *)(uintptr_t)start, (size_t)(end - start), prot);
            (void)a3;
            glog("[G] mach_vm_protect addr=0x%llx size=0x%llx prot=%u -> %ld\n",
                 (unsigned long long)a1, (unsigned long long)a2, (unsigned)a4, r);
            ret_ok(g, r == 0 ? 0 : 5 /* KERN_FAILURE */);
        } else if (num == 0x0c) {                       /* mach_vm_deallocate_trap */
            glog("[G] mach_vm_deallocate addr=0x%llx size=0x%llx\n",
                 (unsigned long long)a1, (unsigned long long)a2);
            long r = syscall(SYS_munmap, (void *)(uintptr_t)a1, (size_t)a2);
            if (r == 0) remove_range(a1, a1 + a2);
            ret_ok(g, r == 0 ? 0 : 5 /* KERN_FAILURE */);
        } else if (num == 0x0a || num == 0x0f) {
            /* mach_vm_allocate_trap(task, *addr, size, flags)
               mach_vm_map_trap(task, *addr, size, mask, flags, ...) */
            uint64_t flags = (num == 0x0a) ? a3 : a4;
            uint64_t mask = (num == 0x0f) ? a3 : 0;
            uint64_t hint = a1 ? *(uint64_t *)(uintptr_t)a1 : 0;
            uint64_t len = ROUNDUP(a2 ? a2 : 1, PAGE);
            glog("[G] mach_vm_%s *addr_in=0x%llx size=0x%llx mask=0x%llx flags=0x%llx\n",
                 (num == 0x0a) ? "allocate" : "map", (unsigned long long)hint,
                 (unsigned long long)a2, (unsigned long long)mask, (unsigned long long)flags);
            uint64_t want = (flags & 1) ? 0 : hint;
            long r;
            if (want || !mask) {
                int lf = MAP_PRIVATE | MAP_ANONYMOUS;
                if (want) lf |= MAP_FIXED_NOREPLACE;
                r = syscall(SYS_mmap, (void *)(uintptr_t)want, (size_t)len,
                            PROT_READ | PROT_WRITE, lf, -1, 0);
            } else {
                /* VM_FLAGS_ANYWHERE with mask: aligned to (mask+1) like XNU */
                size_t total = (size_t)len + (size_t)mask + PAGE;
                long raw = syscall(SYS_mmap, NULL, total, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (raw == -1) { r = -1; }
                else {
                    uint64_t aligned = ((uint64_t)raw + mask) & ~mask;
                    uint64_t head = aligned - (uint64_t)raw;
                    uint64_t tail = ((uint64_t)raw + total) - (aligned + len);
                    if (head) syscall(SYS_munmap, (void *)(uintptr_t)raw, (size_t)head);
                    if (tail) syscall(SYS_munmap, (void *)(uintptr_t)(aligned + len), (size_t)tail);
                    r = (long)aligned;
                }
            }
            if (r == -1) {
                ret_ok(g, 3 /* KERN_NO_SPACE */);
            } else {
                *(uint64_t *)(uintptr_t)a1 = (uint64_t)r;
                if (nranges < MAX_RANGES)
                    add_range("guest:vm", (uint64_t)r, (uint64_t)r + len, PROT_READ | PROT_WRITE);
                ret_ok(g, 0);
            }
        } else if (num == 0x2f) { /* mach_msg2_trap */
            const struct range *mr = find_range(a0);
            uint32_t msg_id = 0, flavor = 0, count = 0;
            uint64_t msgbits = 0, msgsize = 0;
            if (mr && (mr->prot & PROT_READ) && a0 + 40 <= mr->end) {
                msgbits = rd64((const uint8_t *)(uintptr_t)a0);
                msgsize = rd64((const uint8_t *)(uintptr_t)a0 + 8);
                msg_id = (uint32_t)(rd64((const uint8_t *)(uintptr_t)a0 + 16) >> 32);
                flavor = (uint32_t)rd64((const uint8_t *)(uintptr_t)a0 + 32);
                count = (uint32_t)(rd64((const uint8_t *)(uintptr_t)a0 + 32) >> 32);
            }
            {
                uint64_t rsp = (uint64_t)g[REG_RSP], ret = 0;
                const struct range *rr = find_range(rsp);
                if (rr && (rr->prot & PROT_READ) && rsp + 8 <= rr->end)
                    ret = rd64((const uint8_t *)(uintptr_t)rsp);
                glog("[G] mach_msg2 rip=0x%llx msg=0x%llx ret=0x%llx bits=0x%x size=0x%x id=0x%x flavor=0x%x count=%u\n",
                     (unsigned long long)g[REG_RIP], (unsigned long long)a0,
                     (unsigned long long)ret,
                     (unsigned)msgbits, (unsigned)msgsize, msg_id, flavor, count);
                if (mr && (mr->prot & PROT_READ) && a0 + 64 <= mr->end) {
                    char hx[3*64+1]; const uint8_t *b = (const uint8_t *)(uintptr_t)a0;
                    for (int bi = 0; bi < 64; bi++) snprintf(hx + bi*3, 4, "%02x ", b[bi]);
                    hx[64*3] = 0;
                    glog("[G]  msghex: %s\n", hx);
                } else glog("[G]  msghex: unreadable\n");
                if (rr && (rr->prot & PROT_READ) && rsp + 0x40 <= rr->end) {
                    uint64_t sq[6];
                    for (int si = 0; si < 6; si++) sq[si] = rd64((const uint8_t *)(uintptr_t)(rsp + 8*si));
                    glog("[G]  stack: 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx 0x%llx\n",
                         (unsigned long long)sq[0], (unsigned long long)sq[1],
                         (unsigned long long)sq[2], (unsigned long long)sq[3],
                         (unsigned long long)sq[4], (unsigned long long)sq[5]);
                }
                {
                    uint64_t rbp = (uint64_t)g[REG_RBP];
                    const struct range *br = find_range(rbp);
                    if (br && (br->prot & PROT_READ) && rbp >= 8 && rbp + 0x18 <= br->end) {
                        uint64_t fp0 = rd64((const uint8_t *)(uintptr_t)(rbp));
                        uint64_t fp1 = rd64((const uint8_t *)(uintptr_t)(rbp + 8));
                        uint64_t fp2 = rd64((const uint8_t *)(uintptr_t)(rbp + 16));
                        glog("[G]  rbp=0x%llx [rbp]=0x%llx [rbp+8]=0x%llx [rbp+16]=0x%llx\n",
                             (unsigned long long)rbp, (unsigned long long)fp0,
                             (unsigned long long)fp1, (unsigned long long)fp2);
                    } else glog("[G]  rbp=0x%llx unreadable\n", (unsigned long long)rbp);
                }
            }
            int msghandled = 0;
            if (msg_id == 0xc8 && mr && (mr->prot & PROT_WRITE) && count <= 0x40) {
                size_t rsize = 0x28 + (size_t)count * 4;
                if (a0 + rsize <= mr->end) {
                    uint8_t *rp = (uint8_t *)(uintptr_t)a0;
                    memset(rp, 0, rsize);
                    uint32_t zero = 0, rbits = 0, rsize32 = (uint32_t)rsize;
                    uint32_t rid = 0x12c;
                    memcpy(rp + 0, &rbits, 4);
                    memcpy(rp + 4, &rsize32, 4);
                    memcpy(rp + 8, &zero, 4);
                    memcpy(rp + 12, &zero, 4);
                    memcpy(rp + 16, &zero, 4);
                    memcpy(rp + 20, &rid, 4);
                    memcpy(rp + 36, &count, 4);
                    uint8_t *data = rp + 0x28;
                    if (flavor == 1 && count >= 10) {
                        uint32_t vals[10] = {2, 2, 0x40000000u, 0x01000007u, 3, 0, 2, 2, 2, 0};
                        memcpy(data, vals, sizeof(vals));
                        uint64_t maxmem = 0x40000000ULL;
                        memcpy(data + 40, &maxmem, 8);
                    }
                    glog("[G]  mach_msg2 host_info id=0xc8 flavor=%u count=%u -> reply id=0x%x size=0x%zx\n",
                         flavor, count, rid, rsize);
                    ret_ok(g, 0);
                    msghandled = 1;
                }
            }
            if (!msghandled && (msg_id == 0xce || msg_id == 0xd5a || msg_id == 0xd51) && mr && (mr->prot & PROT_WRITE) && a0 + 0x28 <= mr->end) {
                /* host_get_clock_service / semaphore_create: complex reply carrying one port descriptor */
                static uint32_t next_synth_port = 0x600;
                uint8_t *rp = (uint8_t *)(uintptr_t)a0;
                memset(rp, 0, 0x28);
                uint32_t bits = 0x80000000u, rsize32 = 0x28, zero = 0, rid = msg_id + 100;
                uint32_t ndesc = 1, port = next_synth_port++, type_disp = 0x00110000u;
                memcpy(rp + 0, &bits, 4);
                memcpy(rp + 4, &rsize32, 4);
                memcpy(rp + 8, &zero, 4);
                memcpy(rp + 12, &zero, 4);
                memcpy(rp + 16, &zero, 4);
                memcpy(rp + 20, &rid, 4);
                memcpy(rp + 24, &ndesc, 4);
                memcpy(rp + 28, &port, 4);
                memcpy(rp + 32, &zero, 4);
                memcpy(rp + 36, &type_disp, 4);
                glog("[G]  mach_msg2 id=0x%x port-reply id=0x%x port=0x%x\n", msg_id, rid, port);
                ret_ok(g, 0);
                msghandled = 1;
            }
            if (!msghandled && (msg_id == 0x1f40 || msg_id == 0x1f41 || msg_id == 0xd52) && mr && (mr->prot & PROT_WRITE) && a0 + 0x24 <= mr->end) {
                /* simple MIG replies: stubs at cache+0x739d59 (0x1fa4), 0x73bf3f (0x1fa5) and
                   cache+0x73ab1c (0xdb6, task_set_special_port_from_user) expect id=req+100,
                   size 0x24, non-negative bits, remote_port 0, result dword 0 at +0x20 */
                uint8_t *rp = (uint8_t *)(uintptr_t)a0;
                memset(rp, 0, 0x24);
                uint32_t zero = 0, rsize32 = 0x24, rid = msg_id + 100;
                memcpy(rp + 4, &rsize32, 4);
                memcpy(rp + 20, &rid, 4);
                memcpy(rp + 32, &zero, 4);
                glog("[G]  mach_msg2 id=0x%x simple-reply id=0x%x\n", msg_id, rid);
                ret_ok(g, 0);
                msghandled = 1;
            }
            if (!msghandled && msg_id == 0xd4d && mr && (mr->prot & PROT_WRITE) && a0 + 0x24 <= mr->end) {
                /* task_info_from_user: stub at cache+0x73a15f expects reply id 0xdb1 (0xd4d+100):
                   simple reply; on success size = 0x28 + 4*count, RetCode 0 at +0x20,
                   count at +0x24, array at +0x28 (cache+0x73a185-0x73a298).  Flavor 0xf at
                   +0x20 is task audit token: cache+0x4384c9 checks word at +0x14 equals getpid()
                   and word at +0x1c (pidversion) is nonzero. */
                uint8_t *rp = (uint8_t *)(uintptr_t)a0;
                uint32_t rid = msg_id + 100;
                if (flavor == 0xf && count >= 8 && a0 + 0x48 <= mr->end) {
                    memset(rp, 0, 0x48);
                    uint32_t rsize32 = 0x48, zero = 0, rcount = 8;
                    memcpy(rp + 4, &rsize32, 4);
                    memcpy(rp + 20, &rid, 4);
                    memcpy(rp + 32, &zero, 4);
                    memcpy(rp + 36, &rcount, 4);
                    uint32_t tok[8];
                    tok[0] = (uint32_t)syscall(SYS_getuid);   /* auid */
                    tok[1] = (uint32_t)syscall(SYS_geteuid);  /* euid */
                    tok[2] = (uint32_t)syscall(SYS_getgid);   /* egid */
                    tok[3] = (uint32_t)syscall(SYS_getuid);   /* ruid */
                    tok[4] = (uint32_t)syscall(SYS_getgid);   /* rgid */
                    tok[5] = (uint32_t)g_self_gpid;           /* pid in guest namespace */
                    tok[6] = 1;                               /* asid (synthetic) */
                    tok[7] = 1;                               /* pidversion */
                    memcpy(rp + 40, tok, sizeof(tok));
                    glog("[G]  mach_msg2 id=0xd4d audit-token reply id=0x%x pid=%u count=%u\n",
                         rid, tok[5], rcount);
                } else {
                    memset(rp, 0, 0x24);
                    uint32_t rsize32 = 0x24, rret = 4 /* KERN_INVALID_ARGUMENT */;
                    memcpy(rp + 4, &rsize32, 4);
                    memcpy(rp + 20, &rid, 4);
                    memcpy(rp + 32, &rret, 4);
                    glog("[G]  mach_msg2 id=0xd4d unsupported flavor=0x%x count=%u reply id=0x%x ret=4\n",
                         flavor, count, rid);
                }
                ret_ok(g, 0);
                msghandled = 1;
            }
            if (!msghandled) ret_err(g, ENOSYS);
        } else {
            ret_err(g, ENOSYS);
        }
    } else if (cls == 2) {
        switch (num) {
        case 0x25: { /* kill(pid, sig, posix) */
            int32_t pid = (int32_t)a0;
            int dsig = (int)a1;
            if (dsig < 0 || dsig > 31) { ret_err(g, EINVAL); break; }
            if (dsig == 0) {
                if (pid == g_self_gpid) { ret_ok(g, 0); break; }
                pid_t hp = pid > 0 ? host_from_gpid(pid) : (pid_t)pid;
                if (pid > 0 && hp < 0) { ret_err(g, ESRCH); break; }
                long r = syscall(SYS_kill, hp, 0);
                if (r < 0) ret_err(g, errno); else ret_ok(g, 0);
                break;
            }
            int ls = d2l_sig(dsig);
            if (ls <= 0) { ret_err(g, ENOSYS); break; }
            if (pid == g_self_gpid || (pid > 0 && host_from_gpid(pid) == syscall(SYS_getpid))) {
                queue_self_signal(dsig, 0);
                glog("[S] kill self dsig=%d pid=%d -> queued\n", dsig, pid);
                ret_ok(g, 0);
            } else if (pid > 0) {
                pid_t hp = host_from_gpid(pid);
                if (hp < 0) { glog("[S] kill guest pid=%d unknown -> ESRCH\n", pid); ret_err(g, ESRCH); break; }
                long r = syscall(SYS_kill, hp, ls);
                glog("[S] kill pid=%d (host %d) dsig=%d lsig=%d -> %ld\n", pid, (int)hp, dsig, ls, r);
                if (r < 0) ret_err(g, errno); else ret_ok(g, 0);
            } else {
                glog("[S] kill pid=%d dsig=%d (non-positive pid) -> ENOSYS\n", pid, dsig);
                ret_err(g, ENOSYS);
            }
            break;
        }
        case 0x2e: /* sigaction(sig, __sigaction *nsa, sigaction *osa) */
            do_guest_sigaction(g, a0, a1, a2);
            break;
        case 0x30: /* sigprocmask(how, set*, oset*) */
            do_guest_sigprocmask(g, uc, a0, a1, a2);
            break;
        case 0x34: { /* sigpending(set*) */
            if (!range_ok(a0, 4, PROT_WRITE)) { ret_err(g, EFAULT); break; }
            uint32_t pend = __atomic_load_n(&g_pending_bits, __ATOMIC_ACQUIRE) & g_sigmask;
            if (!guest_wr(a0, &pend, 4)) { ret_err(g, EFAULT); break; }
            ret_ok(g, 0);
            break;
        }
        case 0x35: /* sigaltstack(nss, oss) */
            do_guest_sigaltstack(g, a0, a1);
            break;
        case 0x6f: case 0x19a: /* sigsuspend / sigsuspend_nocancel(mask value) */
            do_guest_sigsuspend(g, uc, a0);
            break;
        case 0xb8: { /* sigreturn(uctx*, infostyle, a2) */
            int ok = do_guest_sigreturn(g, uc, a0, a1, a2);
            if (!ok) { /* ret_err already set by helper */ }
            break;
        }
        case 0x148: { /* __pthread_kill(thread, sig): single-threaded probe = main thread */
            int dsig = (int)a1;
            if (dsig < 0 || dsig > 31) { ret_err(g, EINVAL); break; }
            if (dsig == 0) { ret_ok(g, 0); break; }
            int ls = d2l_sig(dsig);
            if (ls <= 0) { ret_err(g, ENOSYS); break; }
            queue_self_signal(dsig, 0);
            glog("[S] pthread_kill thread=0x%llx dsig=%d (main thread only) -> queued\n",
                 (unsigned long long)a0, dsig);
            ret_ok(g, 0);
            break;
        }
        case 0x149: /* __pthread_sigmask(how, set*, oset*) */
            do_guest_sigprocmask(g, uc, a0, a1, a2);
            break;
        case 0x3b: { /* execve(path, argv, envp): re-exec the probe on the new guest program */
            char pbuf[256], full[1024];
            if (!safe_string(a0, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            int rr = resolve_guest_path(pbuf, full, sizeof(full));
            if (rr == -2) { glog("[G] execve path=\"%s\" REFUSED (escapes ROOT)\n", pbuf); ret_err(g, EACCES); break; }
            if (rr != 0) { glog("[G] execve path=\"%s\" REFUSED (invalid path)\n", pbuf); ret_err(g, ENOENT); break; }
            long ax = syscall(SYS_faccessat, AT_FDCWD, full, X_OK, 0);
            if (ax < 0) { glog("[G] execve path=\"%s\" resolved=\"%s\" -> %s\n", pbuf, full, strerror(errno)); ret_err(g, errno); break; }
            struct stat est;
            if (syscall(SYS_newfstatat, AT_FDCWD, full, &est, 0) != 0 ||
                !S_ISREG(est.st_mode)) { ret_err(g, EACCES); break; }
            if (!a1) { ret_err(g, EFAULT); break; }
            int argc_g = 0;
            for (; argc_g < 63; argc_g++) {
                uint64_t sp = 0;
                if (!guest_read_mem(a1 + (uint64_t)argc_g * 8, &sp, 8)) { ret_err(g, EFAULT); argc_g = -1; break; }
                if (!sp) break;
                if (!guest_read_cstr(sp, g_exec_arg_store[argc_g], sizeof(g_exec_arg_store[0]))) {
                    ret_err(g, EFAULT); argc_g = -1; break;
                }
            }
            if (argc_g < 0) break;
            if (argc_g == 0) { ret_err(g, EFAULT); break; }
            int envc_g = 0;
            if (a2) {
                for (; envc_g < 63; envc_g++) {
                    uint64_t sp = 0;
                    if (!guest_read_mem(a2 + (uint64_t)envc_g * 8, &sp, 8)) { ret_err(g, EFAULT); envc_g = -1; break; }
                    if (!sp) break;
                    if (!guest_read_cstr(sp, g_exec_env_store[envc_g], sizeof(g_exec_env_store[0]))) {
                        ret_err(g, EFAULT); envc_g = -1; break;
                    }
                }
            }
            if (envc_g < 0) break;
            static char *na[300];
            int n = 0;
            na[n++] = "/proc/self/exe";
            na[n++] = g_dyld_path_buf;
            na[n++] = full;
            snprintf(g_exec_opt[0], sizeof(g_exec_opt[0]), "--slide=0x%llx",
                     (unsigned long long)g_dyld_slide);
            na[n++] = g_exec_opt[0];
            if (g_apply_rebase) na[n++] = "--rebase";
            snprintf(g_exec_opt[1], sizeof(g_exec_opt[1]), "--limit=%d", g_limit_value);
            na[n++] = g_exec_opt[1];
            if (g_self_gpid != 1) {
                snprintf(g_exec_opt[2], sizeof(g_exec_opt[2]), "--guest-pid=%d", g_self_gpid);
                na[n++] = g_exec_opt[2];
            }
            if (g_parent_gpid > 0) {
                snprintf(g_exec_opt[3], sizeof(g_exec_opt[3]), "--guest-ppid=%d", g_parent_gpid);
                na[n++] = g_exec_opt[3];
            }
            if (!g_reporting) na[n++] = "--no-report";
            na[n++] = "--no-default-env";
            na[n++] = "--full-argv";
            for (int i = 0; i < envc_g; i++) {
                char *dst = g_exec_envopt[i];
                memcpy(dst, "--env=", 6);
                size_t l = strlen(g_exec_env_store[i]);
                static const char hx[] = "0123456789abcdef";
                for (size_t j = 0; j < l; j++) {
                    unsigned char c = (unsigned char)g_exec_env_store[i][j];
                    dst[6 + 2*j] = hx[c >> 4];
                    dst[6 + 2*j + 1] = hx[c & 15];
                }
                dst[6 + 2*l] = 0;
                na[n++] = dst;
            }
            na[n++] = "--";
            for (int i = 0; i < argc_g; i++) na[n++] = g_exec_arg_store[i];
            na[n] = NULL;
            glog("[G] execve path=\"%s\" resolved=\"%s\" argv0=\"%s\" argc=%d envc=%d -> re-exec probe\n",
                 pbuf, full, g_exec_arg_store[0], argc_g, envc_g);
            static char *host_env[] = { "PATH=/usr/bin:/bin", NULL };
            /* We are inside the SIGSYS handler; execve preserves the signal mask,
               so clear it or the new image starts with SIGSYS blocked. */
            uint64_t zero_mask = 0;
            syscall(SYS_rt_sigprocmask, SIG_SETMASK, &zero_mask, NULL, 8);
            syscall(SYS_execve, "/proc/self/exe", na, host_env);
            glog("[G] execve self re-exec failed: %s\n", strerror(errno));
            ret_err(g, errno);
            break;
        }
        case 1: /* exit (and _exit, same BSD syscall) */
            /* exit() from any guest thread terminates the whole process, not
               just that thread: use exit_group so host threads end too. */
            if (g_is_guest_thread)
                syscall(SYS_exit_group, (int)(a0 & 0xff));
            exit_status = a0;
            stop_reason = 2;
            siglongjmp(stop_jmp, 2);
            break;
        case 2: { /* fork: parent gets child pid + rdx=0; child gets parent pid + rdx=1 */
            int32_t parent_gp = g_self_gpid;
            int32_t child_gp = __sync_fetch_and_add(&g_next_gpid, 1);
            long cr = syscall(SYS_fork);
            if (cr < 0) { ret_err(g, errno); break; }
            if (cr == 0) {
                g_self_gpid = child_gp;
                g_parent_gpid = parent_gp;
                gpid_add(child_gp, (pid_t)syscall(SYS_getpid));
                g_reporting = 0;
                g_logfd = -1;
                nlogs = 0;
                g_pending_bits = 0;
                memset(g_pend_si, 0, sizeof(g_pend_si));
                syscall(SYS_alarm, 4);
                g[REG_RAX] = (greg_t)parent_gp;
                g[REG_RDX] = 1;
                g[REG_EFL] = (greg_t)((uint64_t)g[REG_EFL] & ~1ULL);
            } else {
                gpid_add(child_gp, (pid_t)cr);
                glog("[G] fork -> guest child pid %d (host %ld)\n", child_gp, cr);
                g[REG_RAX] = (greg_t)child_gp;
                g[REG_RDX] = 0;
                g[REG_EFL] = (greg_t)((uint64_t)g[REG_EFL] & ~1ULL);
            }
            break;
        }
        case 7: { /* wait4(pid, status*, options, rusage*) */
            int wstatus = 0;
            int32_t wpid = (int32_t)a0;
            pid_t hpid = wpid > 0 ? host_from_gpid(wpid) : (pid_t)wpid;
            if (wpid > 0 && hpid < 0) { ret_err(g, ECHILD); break; }
            long r = syscall(SYS_wait4, hpid, &wstatus, (int)a2, NULL);
            if (r < 0) { if (errno == EINTR) restart_ok = 1; ret_err(g, errno); break; }
            int32_t rgp = gpid_from_host((pid_t)r);
            if (rgp > 0) r = rgp;
            int dwstatus = wstatus;
            if ((wstatus & 0x7f) != 0 && (wstatus & 0x7f) != 0x7f) {
                int ds = l2d_sig(wstatus & 0x7f);
                if (ds > 0) dwstatus = (wstatus & ~0x7f) | (ds & 0x7f);
            } else if ((wstatus & 0xff) == 0x7f) {
                int ds = l2d_sig((wstatus >> 8) & 0xff);
                if (ds > 0) dwstatus = (wstatus & ~0xff00) | ((ds & 0xff) << 8);
            }
            if (a1) *(int32_t *)(uintptr_t)a1 = (int32_t)dwstatus;
            if (a3) memset((void *)(uintptr_t)a3, 0, 144); /* Darwin rusage is 144 bytes */
            glog("[G] wait4 pid=%d opts=0x%llx -> %ld status=0x%x\n", (int)a0,
                 (unsigned long long)a2, r, (unsigned)wstatus);
            ret_ok(g, (uint64_t)r);
            break;
        }
        case 3: case 0x18c: { /* read / read_nocancel */
            long r = syscall(SYS_read, (int)a0, (void *)(uintptr_t)a1, (size_t)a2);
            if (r < 0) { if (errno == EINTR) restart_ok = 1; ret_err(g, errno); }
            else ret_ok(g, (uint64_t)r);
            break;
        }
        case 120: case 0x19b: { /* readv / readv_nocancel */
            long r = syscall(SYS_readv, (int)a0, (const void *)(uintptr_t)a1, (int)a2);
            if (r < 0) { if (errno == EINTR) restart_ok = 1; ret_err(g, errno); }
            else ret_ok(g, (uint64_t)r);
            break;
        }
        case 121: case 0x19c: { /* writev / writev_nocancel */
            long r = syscall(SYS_writev, (int)a0, (const void *)(uintptr_t)a1, (int)a2);
            if (r < 0) { if (errno == EINTR) restart_ok = 1; ret_err(g, errno); }
            else ret_ok(g, (uint64_t)r);
            break;
        }
        case 4: case 0x18d: { /* write / write_nocancel */
            long r = syscall(SYS_write, (int)a0, (const void *)(uintptr_t)a1, (size_t)a2);
            if (r < 0) { if (errno == EINTR) restart_ok = 1; ret_err(g, errno); }
            else ret_ok(g, (uint64_t)r);
            break;
        }
        case 5: case 0x18e: { /* open / open_nocancel */
            char pbuf[256];
            if (!safe_string(a0, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            guest_open_at(g, -2, pbuf, a1, a2);
            break;
        }
        case 0x126: { /* __shared_region_check_np(uint64_t *base) */
            if (!g_shared_mapped) { ret_err(g, ENOENT); break; }
            if (a0 == ~(uint64_t)0) {
                /* disablePageInLinking() passes the -1 sentinel; do not write through it */
                glog("[G] shared_region_check_np(-1) -> 0\n");
                ret_ok(g, 0);
                break;
            }
            if (a0) *(uint64_t *)(uintptr_t)a0 = g_shared_base;
            glog("[G] shared_region_check_np -> base=0x%llx\n", (unsigned long long)g_shared_base);
            ret_ok(g, 0);
            break;
        }
        case 0x1cf: { /* openat */
            char pbuf[256];
            if (!safe_string(a1, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            guest_open_at(g, (int)a0, pbuf, a2, a3);
            break;
        }
        case 0x3a: case 0x1d9: { /* readlink / readlinkat(dirfd, path, buf, bufsiz) */
            char pbuf[256], full[1024], tgt[4096];
            uint64_t pathp = (num == 0x3a) ? a0 : a1;
            uint64_t bufp = (num == 0x3a) ? a1 : a2;
            uint64_t bufsz = (num == 0x3a) ? a2 : a3;
            int dirfd = (num == 0x3a) ? -2 : (int)a0;
            if (!safe_string(pathp, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            int rr = resolve_guest_at(dirfd, pbuf, full, sizeof(full));
            if (rr == -2) { glog("[G] readlink path=\"%s\" REFUSED (escapes ROOT)\n", pbuf); ret_err(g, EACCES); break; }
            if (rr != 0) { glog("[G] readlink path=\"%s\" REFUSED (invalid path)\n", pbuf); ret_err(g, ENOENT); break; }
            long r = syscall(SYS_readlinkat, AT_FDCWD, full, tgt, sizeof(tgt) - 1);
            if (r < 0) {
                glog("[G] readlink path=\"%s\" resolved=\"%s\" -> %s\n", pbuf, full, strerror(errno));
                ret_err(g, errno);
                break;
            }
            if (bufsz > (uint64_t)r) bufsz = (uint64_t)r;
            if (bufsz && bufp) memcpy((void *)(uintptr_t)bufp, tgt, (size_t)bufsz);
            tgt[r] = 0;
            glog("[G] readlink path=\"%s\" resolved=\"%s\" -> \"%s\" (%ld of %llu)\n",
                 pbuf, full, tgt, r, (unsigned long long)bufsz);
            ret_ok(g, (uint64_t)r);
            break;
        }
        case 6: case 0x18f: { /* close / close_nocancel */
            long r = syscall(SYS_close, (int)a0);
            if (r < 0) ret_err(g, errno); else ret_ok(g, 0);
            break;
        }
        case 0xd: { /* fchdir */
            long r = syscall(SYS_fchdir, (int)a0);
            if (r < 0) ret_err(g, errno); else ret_ok(g, 0);
            break;
        }
        case 0x36: { /* ioctl: probe has no terminal; report ENOTTY for unknown requests */
            glog("[G] ioctl fd=%d req=0x%llx -> ENOTTY (no tty in probe)\n", (int)a0,
                 (unsigned long long)a1);
            ret_err(g, ENOTTY);
            break;
        }
        case 0x159: { /* statfs64(path, struct statfs64*) */
            char pbuf[256];
            if (!safe_string(a0, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            char full[1024];
            int rr = resolve_guest_path(pbuf, full, sizeof(full));
            if (rr == -2) { glog("[G] statfs64 path=\"%s\" REFUSED (escapes ROOT)\n", pbuf); ret_err(g, EACCES); break; }
            if (rr != 0) { ret_err(g, ENOENT); break; }
            struct statfs hst;
            if (syscall(SYS_statfs, full, &hst) != 0) { ret_err(g, errno); break; }
            glog("[G] statfs64 path=\"%s\" resolved=\"%s\" host f_type=0x%llx bsize=%ld\n",
                 pbuf, full, (unsigned long long)hst.f_type, (long)hst.f_bsize);
            uint8_t *d = (uint8_t *)(uintptr_t)a1;
            if (!d) { ret_err(g, EFAULT); break; }
            memset(d, 0, 2168);
            uint32_t bsize = 4096, ftype = 0, flags = 0;
            memcpy(d + 0, &bsize, 4);
            memcpy(d + 4, &bsize, 4);
            memcpy(d + 60, &ftype, 4);
            memcpy(d + 64, &flags, 4);
            memcpy(d + 72, "apfs", 5);
            memcpy(d + 88, "/", 2);
            memcpy(d + 1112, "/dev/disk", 10);
            ret_ok(g, 0);
            break;
        }
        case 0x15a: { /* fstatfs64(fd, struct statfs64*) */
            uint8_t *d = (uint8_t *)(uintptr_t)a1;
            if (!d) { ret_err(g, EFAULT); break; }
            memset(d, 0, 2168);
            uint32_t bsize = 4096, ftype = 0, flags = 0;
            memcpy(d + 0, &bsize, 4);
            memcpy(d + 4, &bsize, 4);
            memcpy(d + 60, &ftype, 4);
            memcpy(d + 64, &flags, 4);
            memcpy(d + 72, "apfs", 5);
            memcpy(d + 88, "/", 2);
            memcpy(d + 1112, "/dev/disk", 10);
            ret_ok(g, 0);
            break;
        }
        case 0x158: { /* getdirentries64(fd, buf, nbytes, basep*) */
            if (a2 > 32768) a2 = 32768;
            if (a2 < 32) { ret_err(g, EINVAL); break; }
            uint8_t *lbuf = malloc((size_t)a2);
            if (!lbuf) { ret_err(g, ENOMEM); break; }
            long n = syscall(SYS_getdents64, (int)a0, lbuf, (size_t)a2);
            if (n < 0) { int e = errno; free(lbuf); ret_err(g, e); break; }
            uint8_t *out = (uint8_t *)(uintptr_t)a1;
            long pos = 0, opos = 0;
            while (pos < n) {
                struct linux_dirent64_hdr {
                    uint64_t d_ino; int64_t d_off; uint16_t d_reclen; uint8_t d_type;
                } __attribute__((packed));
                const struct linux_dirent64_hdr *ld = (const struct linux_dirent64_hdr *)(lbuf + pos);
                if (ld->d_reclen < 19) break;
                const char *nm = (const char *)(lbuf + pos + 19);
                size_t namlen = strnlen(nm, ld->d_reclen - 19);
                size_t reclen = (21 + namlen + 1 + 7) & ~(size_t)7;
                if (reclen > 0xffff) break;
                if (opos + (long)reclen > (long)a2) break;
                uint8_t *d = out + opos;
                memset(d, 0, reclen);
                uint64_t ino = ld->d_ino, off = (uint64_t)ld->d_off;
                uint16_t rl = (uint16_t)reclen, nl = (uint16_t)namlen;
                memcpy(d + 0, &ino, 8);
                memcpy(d + 8, &off, 8);
                memcpy(d + 16, &rl, 2);
                memcpy(d + 18, &nl, 2);
                d[20] = ld->d_type;
                memcpy(d + 21, nm, namlen);
                opos += reclen;
                pos += ld->d_reclen;
            }
            free(lbuf);
            if (a3) *(uint64_t *)(uintptr_t)a3 = 0;
            glog("[G] getdirentries64 fd=%d count=%llu -> %ld bytes\n", (int)a0,
                 (unsigned long long)a2, opos);
            ret_ok(g, (uint64_t)opos);
            break;
        }
        case 0x14: { /* getpid: guest pid namespace, main program is pid 1 */
            ret_ok(g, (uint64_t)(uint32_t)g_self_gpid);
            break;
        }
        case 0x27: { /* getppid: map host parent back to guest pid; pid 1 has ppid 0 */
            pid_t hpp = (pid_t)syscall(SYS_getppid);
            int32_t gp = gpid_from_host(hpp);
            if (gp > 0) ret_ok(g, (uint64_t)(uint32_t)gp);
            else if (g_self_gpid == 1) ret_ok(g, 0);
            else ret_ok(g, (uint64_t)(uint32_t)hpp);
            break;
        }
        case 0x2b: { /* getegid */
            long r = syscall(SYS_getegid);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x2f: { /* getgid */
            long r = syscall(SYS_getgid);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x51: { /* getpgrp */
            long r = syscall(SYS_getpgrp);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x18: { /* getuid */
            long r = syscall(SYS_getuid);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x19: { /* geteuid */
            long r = syscall(SYS_geteuid);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x29: { /* dup */
            long r = syscall(SYS_dup, (int)a0);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x2a: { /* pipe: kernel returns two fds in rax/rdx, libc wrapper stores them */
            int p[2];
            long r = syscall(SYS_pipe, p);
            if (r < 0) { ret_err(g, errno); break; }
            glog("[G] pipe -> %d %d\n", p[0], p[1]);
            ret_ok(g, (uint64_t)p[0]);
            g[REG_RDX] = (greg_t)p[1];
            break;
        }
        case 0x5a: { /* dup2(from, to) */
            long r = syscall(SYS_dup2, (int)a0, (int)a1);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x218: { /* shared_region_map_and_slide_2_np */
            struct reqmap { uint64_t addr, size, off, slide_size, slide_addr;
                            uint32_t maxp, initp; int fd; uint64_t len; };
            struct reqmap rq[32];
            uint32_t nreq = 0;
            uint64_t nfiles = a0, nmaps = a2;
            int failed = 0;
            for (uint64_t fi = 0; fi < nfiles && fi < 16; fi++) {
                const uint32_t *fe = (const uint32_t *)(uintptr_t)(a1 + fi * 12);
                int fd = (int)fe[0];
                uint32_t cnt = fe[1];
                glog("[G] shared_region file[%llu] fd=%d mappings=%u\n",
                     (unsigned long long)fi, fd, cnt);
                for (uint32_t j = 0; j < cnt && nreq < 32; j++) {
                    const uint64_t *m = (const uint64_t *)(uintptr_t)(a3 + (uint64_t)nreq * 48);
                    struct reqmap *r = &rq[nreq];
                    r->addr = m[0]; r->size = m[1]; r->off = m[2];
                    r->slide_size = m[3]; r->slide_addr = m[4];
                    r->maxp = (uint32_t)(m[5] & 7);
                    r->initp = (uint32_t)((m[5] >> 32) & 7);
                    r->fd = fd;
                    r->len = ROUNDUP(r->size, PAGE);
                    glog("[G]  rawmap[%u] addr=0x%llx size=0x%llx off=0x%llx slide_size=0x%llx slide_addr=0x%llx maxp=%u initp=%u fd=%d\n",
                         nreq, (unsigned long long)r->addr, (unsigned long long)r->size,
                         (unsigned long long)r->off, (unsigned long long)r->slide_size,
                         (unsigned long long)r->slide_addr, r->maxp, r->initp, fd);
                    nreq++;
                }
            }
            if (nreq != nmaps) {
                glog("[G] shared_region request mismatch: files say %u maps, arg says %llu\n",
                     nreq, (unsigned long long)nmaps);
                failed = EINVAL;
            }
            for (uint32_t i = 0; i < nreq && !failed; i++) {
                struct reqmap *r = &rq[i];
                int prot = linux_prot(r->maxp);
                int lf = MAP_PRIVATE | MAP_FIXED_NOREPLACE;
                int use_fd = r->fd;
                if (use_fd < 0) { lf |= MAP_ANONYMOUS; use_fd = -1; prot = PROT_READ | PROT_WRITE; }
                else if (r->slide_size) prot |= PROT_READ | PROT_WRITE;
                long ret = syscall(SYS_mmap, (void *)(uintptr_t)r->addr, (size_t)r->len,
                                   prot, lf, use_fd, (off_t)(use_fd < 0 ? 0 : r->off));
                glog("[G]  map[%u] addr=0x%llx size=0x%llx off=0x%llx fd=%d prot=%d -> %s\n",
                     i, (unsigned long long)r->addr, (unsigned long long)r->size,
                     (unsigned long long)r->off, use_fd, prot,
                     ret == -1 ? strerror(errno) : "ok");
                if (ret == -1) { failed = errno; break; }
                if (nranges < MAX_RANGES)
                    add_range("sharedcache", r->addr, r->addr + r->len, prot);
            }
            for (uint32_t i = 0; i < nreq && !failed; i++) {
                if (rq[i].fd < 0 && rq[i].off) {
                    const struct range *sr = find_range(rq[i].off);
                    if (sr && (sr->prot & PROT_READ)) {
                        size_t cp = (size_t)rq[i].size;
                        if (rq[i].off + cp > sr->end) cp = (size_t)(sr->end - rq[i].off);
                        if (cp > rq[i].len) cp = (size_t)rq[i].len;
                        memcpy((void *)(uintptr_t)rq[i].addr,
                               (const void *)(uintptr_t)rq[i].off, cp);
                        glog("[G]  anon map[%u] copied 0x%zx bytes from src=0x%llx\n",
                             i, cp, (unsigned long long)rq[i].off);
                    } else {
                        glog("[G]  anon map[%u] src=0x%llx not readable/known -> left zeroed\n",
                             i, (unsigned long long)rq[i].off);
                    }
                }
            }
            for (uint32_t i = 0; i < nreq && !failed; i++) {
                struct reqmap *r = &rq[i];
                if (r->slide_size && r->slide_addr) {
                    uint32_t pages = 0; uint64_t ptrs = 0;
                    int sr = apply_cache_slide(r->slide_addr, r->slide_size, r->addr,
                                               r->size, 0, &pages, &ptrs);
                    glog("[G]  slide[%u] si=0x%llx size=0x%llx -> %s pages=%u pointers=%llu\n",
                         i, (unsigned long long)r->slide_addr,
                         (unsigned long long)r->slide_size,
                         sr == 0 ? "applied" : "FAILED", pages, (unsigned long long)ptrs);
                    if (sr != 0) failed = EINVAL;
                }
            }
            for (uint32_t i = 0; i < nreq && !failed; i++) {
                struct reqmap *r = &rq[i];
                if (r->fd >= 0) {
                    int finalp = linux_prot(r->initp);
                    long pr = syscall(SYS_mprotect, (void *)(uintptr_t)r->addr,
                                      (size_t)r->len, finalp);
                    if (pr != 0) {
                        glog("[G]  mprotect map[%u] prot=%d -> %s\n", i, finalp, strerror(errno));
                        failed = errno; break;
                    }
                    for (int k = 0; k < nranges; k++)
                        if (ranges[k].start == r->addr) ranges[k].prot = finalp;
                }
            }
            if (failed) ret_err(g, failed);
            else {
                g_shared_mapped = 1;
                g_shared_base = nreq ? rq[0].addr : 0;
                ret_ok(g, 0);
            }
            break;
        }
        case 0xc2: { /* getrlimit(which | 0x1000, rlimit*) */
            uint32_t which = (uint32_t)a0 & 0xfff;
            uint64_t cur = 10240, max = 10240;
            if (which == 9 /* RLIMIT_NPROC? */) { cur = max = 266; }
            if (a1) {
                memcpy((void *)(uintptr_t)a1, &cur, 8);
                memcpy((void *)(uintptr_t)(a1 + 8), &max, 8);
            }
            glog("[G] getrlimit which=%u arg=0x%llx -> cur=%llu max=%llu\n", which,
                 (unsigned long long)a0, (unsigned long long)cur, (unsigned long long)max);
            ret_ok(g, 0);
            break;
        }
        case 0xc3: { /* setrlimit */
            glog("[G] setrlimit arg=0x%llx rlp=0x%llx\n", (unsigned long long)a0,
                 (unsigned long long)a1);
            ret_ok(g, 0);
            break;
        }
        case 0xca: { /* sysctl */
            do_sysctl(g, a0, a1, a2, a3, a4, a5);
            break;
        }
        case 0x5c: case 0x196: { /* fcntl / fcntl_nocancel */
            int fd = (int)a0, cmd = (int)a1;
            if (cmd == 50) { /* F_GETPATH */
                char lnk[64], target[1024];
                snprintf(lnk, sizeof(lnk), "/proc/self/fd/%d", fd);
                long r = syscall(SYS_readlinkat, AT_FDCWD, lnk, target, sizeof(target) - 1);
                if (r < 0) { ret_err(g, errno); break; }
                target[r] = 0;
                const char *outp = target;
                if (g_root_len) {
                    size_t gl = strlen(g_root);
                    if (!strncmp(target, g_root, gl) && target[gl] == '/') outp = target + gl;
                }
                if (a2) {
                    size_t l = strlen(outp);
                    if (l > 1023) l = 1023;
                    memcpy((void *)(uintptr_t)a2, outp, l + 1);
                }
                glog("[G] fcntl F_GETPATH fd=%d -> \"%s\"\n", fd, outp);
                ret_ok(g, 0);
                break;
            }
            if (cmd == 0x61 || cmd == 0x62 || cmd == 0x64 || cmd == 0x65) {
                /* F_ADDFILESIGS: accept and report whole file covered via fs_file_start */
                int64_t sz = -1;
                if (cmd == 0x61 && a2) {
                    struct stat st;
                    if (syscall(SYS_fstat, fd, &st) == 0) sz = (int64_t)st.st_size;
                    if (sz >= 0) *(uint64_t *)(uintptr_t)a2 = (uint64_t)sz;
                }
                glog("[G] fcntl cmd=0x%x fd=%d accepted (fs_file_start=%lld)\n", cmd, fd,
                     (long long)sz);
                ret_ok(g, 0);
                break;
            }
            if (cmd == 45 || cmd == 48) { ret_ok(g, 0); break; } /* F_RDAHEAD/F_NOCACHE */
            if (cmd >= 1 && cmd <= 4) {
                long r = syscall(SYS_fcntl, fd, cmd, a2);
                if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
                break;
            }
            glog("[G] fcntl cmd=0x%x fd=%d -> ENOSYS\n", cmd, fd);
            ret_err(g, ENOSYS);
            break;
        }
        case 0x49: { /* munmap */
            long r = syscall(SYS_munmap, (void *)(uintptr_t)a0, (size_t)a1);
            if (r < 0) ret_err(g, errno);
            else { remove_range(a0, a0 + a1); ret_ok(g, 0); }
            break;
        }
        case 0x4a: { /* mprotect */
            int prot = 0;
            if (a2 & 1) prot |= PROT_READ;
            if (a2 & 2) prot |= PROT_WRITE;
            if (a2 & 4) prot |= PROT_EXEC;
            long r = syscall(SYS_mprotect, (void *)(uintptr_t)a0, (size_t)a1, prot);
            if (r < 0) ret_err(g, errno); else ret_ok(g, 0);
            break;
        }
        case 0x99: { /* pread */
            long r = syscall(SYS_pread64, (int)a0, (void *)(uintptr_t)a1, (size_t)a2, (off_t)a3);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x9a: { /* pwrite */
            long r = syscall(SYS_pwrite64, (int)a0, (const void *)(uintptr_t)a1, (size_t)a2, (off_t)a3);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0xbc: { /* stat */
            char pbuf[256];
            if (!safe_string(a0, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            guest_stat_path(g, pbuf, (void *)(uintptr_t)a1, 0);
            break;
        }
        case 0xbd: { /* fstat */
            struct stat st;
            long r = syscall(SYS_fstat, (int)a0, &st);
            if (r < 0) ret_err(g, errno);
            else { fill_darwin_stat((void *)(uintptr_t)a1, &st); ret_ok(g, 0); }
            break;
        }
        case 0x152: case 0x153: case 0x154: { /* stat64 / fstat64 / lstat64 */
            if (num == 0x152 || num == 0x154) {
                char pbuf[256];
                if (!safe_string(a0, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
                guest_stat_path(g, pbuf, (void *)(uintptr_t)a1, num == 0x154);
            } else {
                struct stat st;
                long r = syscall(SYS_fstat, (int)a0, &st);
                if (r < 0) ret_err(g, errno);
                else { fill_darwin_stat((void *)(uintptr_t)a1, &st); ret_ok(g, 0); }
            }
            break;
        }
        case 0x1d5: case 0x1d6: { /* fstatat / fstatat64 */
            char pbuf[256];
            if (!safe_string(a1, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            struct stat st;
            char full[1024];
            int rr = resolve_guest_at((int)a0, pbuf, full, sizeof(full));
            if (rr == -2) { glog("[G] fstatat path=\"%s\" REFUSED (escapes ROOT)\n", pbuf); ret_err(g, EACCES); break; }
            if (rr != 0) { glog("[G] fstatat path=\"%s\" REFUSED (invalid path)\n", pbuf); ret_err(g, ENOENT); break; }
            glog("[G] fstatat path=\"%s\" resolved=\"%s\" flags=0x%llx\n", pbuf, full, (unsigned long long)a3);
            int lflags = ((a3 & 0x20) ? AT_SYMLINK_NOFOLLOW : 0);
            long r = syscall(SYS_newfstatat, (int)a0, full, &st, lflags);
            if (r < 0) ret_err(g, errno);
            else { fill_darwin_stat((void *)(uintptr_t)a2, &st); ret_ok(g, 0); }
            break;
        }
        case 0xc5: { /* mmap */
            int lf = 0;
            if (a3 & 0x1) lf |= MAP_SHARED;
            if (a3 & 0x2) lf |= MAP_PRIVATE;
            if (a3 & 0x10) lf |= MAP_FIXED;
            if (a3 & 0x40) lf |= MAP_NORESERVE;
            if (a3 & 0x1000) lf |= MAP_ANONYMOUS;
            int prot = 0;
            if (a2 & 1) prot |= PROT_READ;
            if (a2 & 2) prot |= PROT_WRITE;
            if (a2 & 4) prot |= PROT_EXEC;
            int fd = (lf & MAP_ANONYMOUS) ? -1 : (int)a4;
            glog("[G] mmap addr=0x%llx len=0x%llx prot=0x%llx flags=0x%llx fd=%d off=0x%llx\n",
                 (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2,
                 (unsigned long long)a3, fd, (unsigned long long)a5);
            long r = syscall(SYS_mmap, (void *)(uintptr_t)a0, (size_t)a1, prot, lf, fd, (off_t)a5);
            if (r == -1) { ret_err(g, errno); break; }
            if (a1 && nranges < MAX_RANGES)
                add_range("guest:mmap", (uint64_t)r, (uint64_t)r + ROUNDUP(a1, PAGE), prot);
            ret_ok(g, (uint64_t)r);
            break;
        }
        case 0xc7: { /* lseek */
            long r = syscall(SYS_lseek, (int)a0, (off_t)a1, (int)a2);
            if (r < 0) ret_err(g, errno); else ret_ok(g, (uint64_t)r);
            break;
        }
        case 0x147: { /* issetugid */
            ret_ok(g, 0);
            break;
        }
        case 0x16e: { /* bsdthread_register(thread_start, wqthread_start, stacksize, ...) */
            g_thread_start = a0; g_wq_thread_start = a1;
            /* libsystem_pthread __pthread_bsdthread_init stores the return in its
               supported-features word only if it is > 0 and has bits 0x4000001e set,
               and later aborts with "libpthread has not been initialized" if the word
               stayed 0.  Return the feature mask the fork's own ikernel bsd.cpp returns
               for the same libpthread code (FINEPRIO|BSDTHREADCTL|SETSELF|QOS_MAINTENANCE|
               DISPATCHFUNC|KEVENT|QOS_DEFAULT, no WORKLOOP). */
            glog("[T] bsdthread_register thread_start=0x%llx wqthread_start=0x%llx a2=0x%llx a3=0x%llx a4=0x%llx a5=0x%llx -> 0x400000df\n",
                 (unsigned long long)a0, (unsigned long long)a1,
                 (unsigned long long)a2, (unsigned long long)a3,
                 (unsigned long long)a4, (unsigned long long)a5);
            ret_ok(g, 0x400000df);
            break;
        }
        case 0x168: { /* bsdthread_create(func, arg, stack, thread_addr, flags) */
            glog("[T] bsdthread_create routine=0x%llx arg=0x%llx stack=0x%llx thread_ptr=0x%llx flags=0x%llx (thread_start=0x%llx)\n",
                 (unsigned long long)a0, (unsigned long long)a1, (unsigned long long)a2,
                 (unsigned long long)a3, (unsigned long long)a4, (unsigned long long)g_thread_start);
            struct new_thread_args *t = malloc(sizeof(*t));
            if (!t || !g_thread_start) { if (t) free(t); ret_err(g, ENOMEM); break; }
            t->entry = g_thread_start; t->stack = a2; t->thread_ptr = a3;
            t->flags = a4 | 0x10000000ULL; t->arg = a1; t->routine = a0;
            t->port = __sync_add_and_fetch(&g_next_port, 4); /* guest masks gs:0x18 with ~3 as owner id; ports must stay distinct modulo 4 */
            if (a3) { uint32_t p = t->port; memcpy((void *)(uintptr_t)(a3 + 0xf8), &p, 4); }
            pthread_t th;
            int pr = pthread_create(&th, NULL, guest_thread_trampoline, t);
            if (pr != 0) {
                free(t);
                glog("[T] bsdthread_create host pthread_create failed %d\n", pr);
                ret_err(g, pr);
                break;
            }
            pthread_detach(th);
            glog("[T] bsdthread_create -> host thread created, returning 0\n");
            ret_ok(g, 0);
            break;
        }
        case 0x169: { /* bsdthread_terminate */
            glog("[T] bsdthread_terminate args=[0x%llx,0x%llx,0x%llx,0x%llx] guest_thread=%d tid=0x%llx\n",
                 (unsigned long long)a0, (unsigned long long)a1,
                 (unsigned long long)a2, (unsigned long long)a3, g_is_guest_thread,
                 (unsigned long long)g_guest_tid);
            syscall(SYS_exit, 0);
            __builtin_unreachable();
        }
        case 0x16f: { /* workq_open() */
            glog("[T] workq_open args=[0x%llx,0x%llx,0x%llx,0x%llx] -> ENOSYS\n",
                 (unsigned long long)a0, (unsigned long long)a1,
                 (unsigned long long)a2, (unsigned long long)a3);
            ret_err(g, ENOSYS);
            break;
        }
        case 0x170: { /* workq_kernreturn(options, item, affinity, ...) */
            /* libsystem_pthread's workqueue setup calls this with options 0x400
               during libdispatch root queue init and treats a non-(-1) return as
               success.  The probe has no workqueue thread pool yet: return 0 for
               this non-blocking queue-request form and log every call (no work is
               actually queued; workqueue delivery itself is unimplemented). */
            glog("[T] workq_kernreturn options=0x%llx item=0x%llx a2=0x%llx a3=0x%llx -> 0 (no worker created)\n",
                 (unsigned long long)a0, (unsigned long long)a1,
                 (unsigned long long)a2, (unsigned long long)a3);
            ret_ok(g, 0);
            break;
        }
        case 0x176: { /* kevent_qos(kq, changelist, nchanges, ...) */
            uint8_t *cl = (uint8_t *)(uintptr_t)a1;
            char hx[400]; int ho = 0;
            if (cl && a2 > 0) {
                const struct range *rr = find_range(a1);
                if (rr && rr->prot & PROT_READ) {
                    for (int i = 0; i < 64 && a1 + (uint64_t)i < rr->end; i++)
                        ho += snprintf(hx + ho, sizeof(hx) - (size_t)ho, "%02x ", cl[i]);
                }
            }
            glog("[G] kevent_qos kq=%d changelist=0x%llx nchanges=%lld bytes[%d]: %s\n",
                 (int)a0, (unsigned long long)a1, (long long)a2, ho,
                 ho ? hx : "(none)");
            ret_err(g, ENOSYS);
            break;
        }
        case 0x174: { /* __thread_selfid */
            ret_ok(g, g_guest_tid);
            break;
        }
        case 515: { /* __ulock_wait(op, addr, val, timeout_us) */
            uint32_t op = (uint32_t)a0;
            uint64_t to_ns = (a3 > (UINT64_MAX / 1000ULL)) ? UINT64_MAX : (a3 * 1000ULL);
            uint64_t ov = 0;
            int de = ulock_wait_op(op, a1, a2, to_ns, &ov);
            int lc = __sync_fetch_and_add(&g_ulock_log, 1);
            if (lc < 80)
                glog("[T] ulock_wait op=0x%x type=%u addr=0x%llx val=0x%x to_us=%llu -> derr=%d val=%llu\n",
                     op, op & 0xffu, (unsigned long long)a1, (uint32_t)a2,
                     (unsigned long long)a3, de, (unsigned long long)ov);
            ulock_reply(g, op, de, ov);
            break;
        }
        case 516: { /* __ulock_wake(op, addr) */
            uint32_t op = (uint32_t)a0;
            int de = ulock_wake_op(op, a1);
            int lc = __sync_fetch_and_add(&g_ulock_log, 1);
            if (lc < 80)
                glog("[T] ulock_wake op=0x%x type=%u addr=0x%llx -> derr=%d\n",
                     op, op & 0xffu, (unsigned long long)a1, de);
            ulock_reply(g, op, de, 0);
            break;
        }
        case 544: { /* __ulock_wait2(op, addr, val, timeout_ns) */
            uint32_t op = (uint32_t)a0;
            uint64_t ov = 0;
            int de = ulock_wait_op(op, a1, a2, a3, &ov);
            int lc = __sync_fetch_and_add(&g_ulock_log, 1);
            if (lc < 80)
                glog("[T] ulock_wait2 op=0x%x type=%u addr=0x%llx val=0x%x to_ns=%llu -> derr=%d val=%llu\n",
                     op, op & 0xffu, (unsigned long long)a1, (uint32_t)a2,
                     (unsigned long long)a3, de, (unsigned long long)ov);
            ulock_reply(g, op, de, ov);
            break;
        }
        case 0x74: { /* gettimeofday */
            struct timespec ts;
            if (syscall(SYS_clock_gettime, CLOCK_REALTIME, &ts) != 0) {
                ret_err(g, errno); break;
            }
            if (a0) {
                int64_t sec = (int64_t)ts.tv_sec;
                int64_t usec = (int64_t)(ts.tv_nsec / 1000);
                memcpy((void *)(uintptr_t)a0, &sec, 8);
                memcpy((void *)(uintptr_t)(a0 + 8), &usec, 8);
            }
            if (a1) {
                int32_t tz[2] = { 0, 0 };
                memcpy((void *)(uintptr_t)a1, tz, sizeof(tz));
            }
            ret_ok(g, 0);
            break;
        }
        case 0xf2: { /* fsctl(path, request, data, options) */
            char pbuf[256];
            if (!safe_string(a0, pbuf, sizeof(pbuf))) { ret_err(g, EFAULT); break; }
            /* The probe root is a host directory, not an APFS block device.
               No fsctl request is implemented by this filesystem emulation;
               ENOTTY is the honest answer and dyld's configuration_init
               explicitly treats ENOTTY as "root device status unavailable". */
            char full[1024];
            int rr = resolve_guest_path(pbuf, full, sizeof(full));
            glog("[G] fsctl path=\"%s\" resolved=\"%s\" (rr=%d) request=0x%llx data=0x%llx options=0x%llx -> ENOTTY\n",
                 pbuf, rr == 0 ? full : "?", rr, (unsigned long long)a1,
                 (unsigned long long)a2, (unsigned long long)a3);
            ret_err(g, ENOTTY);
            break;
        }
        case 0x1f4: { /* getentropy */
            if (a1 > 256) { ret_err(g, EINVAL); break; }
            uint8_t *bp = (uint8_t *)(uintptr_t)a0;
            size_t left = (size_t)a1, got = 0;
            int fail = 0;
            while (left > 0) {
                long r = syscall(SYS_getrandom, bp + got, left, 0);
                if (r < 0) { fail = errno; break; }
                got += (size_t)r; left -= (size_t)r;
            }
            if (fail) ret_err(g, fail); else ret_ok(g, 0);
            break;
        }
        case 0x1cd: { /* getattrlistbulk(fd, alist, buf, size, options) */
            const uint32_t *al = (const uint32_t *)(uintptr_t)a1;
            uint32_t common = al ? al[1] : 0, file = al ? al[4] : 0;
            glog("[G] getattrlistbulk fd=%d alist=%08x %08x %08x %08x %08x %08x opts=0x%llx\n",
                 (int)a0, al ? al[0] : 0, al ? al[1] : 0, al ? al[2] : 0,
                 al ? al[3] : 0, al ? al[4] : 0, al ? al[5] : 0,
                 (unsigned long long)a4);
            char lnk[64], dirhost[1024];
            snprintf(lnk, sizeof(lnk), "/proc/self/fd/%d", (int)a0);
            long dl = syscall(SYS_readlinkat, AT_FDCWD, lnk, dirhost, sizeof(dirhost) - 1);
            if (dl <= 0) { ret_err(g, EBADF); break; }
            dirhost[dl] = 0;
            static const uint8_t kCmnSize[32] = {8,4,8,4,4,8,8,8,4,16,16,16,16,16,32,4,
                                                 4,4,4,4,4,4,8,16,16,8,8,8,16,4,4,20};
            static const uint8_t kFileSize[14] = {4,8,8,4,4,4,4,4,8,8,8,0,8,8};
            uint32_t maxbuf = (uint32_t)a3;
            uint64_t used = 0, count = 0;
            uint8_t *lbuf = malloc(32768);
            if (!lbuf) { ret_err(g, ENOMEM); break; }
            int done = 0;
            while (!done) {
                long nb = syscall(SYS_getdents64, (int)a0, lbuf, 32768);
                if (nb <= 0) break;
                for (long pos = 0; pos < nb && !done;) {
                    struct linux_dirent64_hdr2 {
                        uint64_t d_ino; int64_t d_off; uint16_t d_reclen; uint8_t d_type;
                    } __attribute__((packed));
                    const struct linux_dirent64_hdr2 *ld = (const struct linux_dirent64_hdr2 *)(lbuf + pos);
                    if (ld->d_reclen < 19) break;
                    const char *nm = (const char *)(lbuf + pos + 19);
                    size_t nml = strnlen(nm, ld->d_reclen - 19);
                    pos += ld->d_reclen;
                    if (!strcmp(nm, ".") || !strcmp(nm, "..")) continue;
                    char child[2048];
                    snprintf(child, sizeof(child), "%s/%.*s", dirhost, (int)nml, nm);
                    struct stat st;
                    if (syscall(SYS_newfstatat, AT_FDCWD, child, &st, AT_SYMLINK_NOFOLLOW) != 0)
                        continue;
                    int isdir = S_ISDIR(st.st_mode);
                    uint32_t rf = isdir ? 0 : (file & 0x37ff & ~0x800u);
                    uint32_t fixed = 4 + ((common & 0x80000000u) ? 20 : 0);
                    for (int b = 0; b < 31; b++)
                        if ((common & 0x7fffffffu) & (1u << b)) fixed += (kCmnSize[b] + 3) & ~3u;
                    for (int b = 0; b < 14; b++)
                        if (rf & (1u << b)) fixed += kFileSize[b];
                    uint32_t var = fixed;
                    uint8_t rec[4096];
                    if (fixed + nml + 1 > sizeof(rec)) continue;
                    memset(rec, 0, sizeof(rec));
                    uint32_t fpos = 4;
                    if (common & 0x80000000u) {
                        uint32_t sets[5] = {(common & 0x7fffffffu) | 0x80000000u, 0, 0, rf, 0};
                        memcpy(rec + fpos, sets, 20); fpos += 20;
                    }
                    for (int b = 0; b < 31; b++) {
                        if (!((common & 0x7fffffffu) & (1u << b))) continue;
                        uint32_t sz = (kCmnSize[b] + 3) & ~3u;
                        switch (1u << b) {
                        case 0x1: { /* ATTR_CMN_NAME: attrreference at this field */
                            int32_t off = (int32_t)(var - fpos);
                            uint32_t len = (uint32_t)nml + 1;
                            uint32_t pair[2]; memcpy(&pair[0], &off, 4); memcpy(&pair[1], &len, 4);
                            memcpy(rec + fpos, pair, 8);
                            break;
                        }
                        case 0x2: { uint32_t v = 0x1000001; memcpy(rec + fpos, &v, 4); break; }
                        case 0x8: { /* OBJTYPE */
                            uint32_t vt = isdir ? 2 : S_ISREG(st.st_mode) ? 1 : S_ISLNK(st.st_mode) ? 5 :
                                          S_ISFIFO(st.st_mode) ? 7 : S_ISSOCK(st.st_mode) ? 6 : 0;
                            memcpy(rec + fpos, &vt, 4); break;
                        }
                        case 0x2000000: { uint64_t ino = st.st_ino; memcpy(rec + fpos, &ino, 8); break; }
                        case 0x8000: { uint32_t uid = st.st_uid; memcpy(rec + fpos, &uid, 4); break; }
                        case 0x10000: { uint32_t gid = st.st_gid; memcpy(rec + fpos, &gid, 4); break; }
                        case 0x20000: { uint32_t mode = st.st_mode & 0177777; memcpy(rec + fpos, &mode, 4); break; }
                        default: break;
                        }
                        fpos += sz;
                    }
                    for (int b = 0; b < 14; b++) {
                        if (!(rf & (1u << b))) continue;
                        uint32_t sz = kFileSize[b];
                        if ((1u << b) == 0x1) { uint32_t nl = (uint32_t)st.st_nlink; memcpy(rec + fpos, &nl, 4); }
                        else if ((1u << b) == 0x2 || (1u << b) == 0x200) { uint64_t v = st.st_size; memcpy(rec + fpos, &v, 8); }
                        else if ((1u << b) == 0x4 || (1u << b) == 0x400) { uint64_t v = (uint64_t)st.st_blocks * 512; memcpy(rec + fpos, &v, 8); }
                        fpos += sz;
                    }
                    memcpy(rec + var, nm, nml + 1);
                    var += (uint32_t)(nml + 1);
                    uint32_t adv = (var + 7) & ~7u;
                    if (used + adv > maxbuf) { done = 1; break; }
                    memset(rec + var, 0, adv - var);
                    memcpy(rec, &adv, 4);
                    memcpy((uint8_t *)(uintptr_t)a2 + used, rec, adv);
                    used += adv; count++;
                }
            }
            free(lbuf);
            ret_ok(g, count);
            break;
        }
        default:
            glog("[U] unhandled BSD nr=%u (0x%x) args=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]\n",
                 num, num, (unsigned long long)a0, (unsigned long long)a1,
                 (unsigned long long)a2, (unsigned long long)a3,
                 (unsigned long long)a4, (unsigned long long)a5);
            ret_err(g, ENOSYS);
            break;
        }
    } else {
        glog("[U] unhandled class=%u nr=%u (0x%x) args=[0x%llx,0x%llx,0x%llx]\n",
             cls, num, num, (unsigned long long)a0, (unsigned long long)a1,
             (unsigned long long)a2);
        ret_err(g, ENOSYS);
    }

    if (!selftest_mode) {
        uc_set_mask(uc);
        (void)try_deliver_pending(g, uc, restart_ok, orig_rip, orig_rax_saved);
    }
    if (!selftest_mode && idx + 1 >= limit_n) {
        stop_reason = 1;
        siglongjmp(stop_jmp, 1);
    }
}

static void fatal_handler(int sig, siginfo_t *si, void *uctx) {
    ucontext_t *uc = (ucontext_t *)uctx;
    uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
    stop_sig = sig;
    fault_addr = (uint64_t)(uintptr_t)si->si_addr;
    fault_rip = rip;
    fault_r15 = (uint64_t)uc->uc_mcontext.gregs[REG_R15];
    fault_regs[0] = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
    fault_regs[1] = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
    fault_regs[2] = (uint64_t)uc->uc_mcontext.gregs[REG_RDI];
    fault_regs[3] = (uint64_t)uc->uc_mcontext.gregs[REG_RSI];
    fault_regs[4] = (uint64_t)uc->uc_mcontext.gregs[REG_RAX];
    fault_regs[5] = (uint64_t)uc->uc_mcontext.gregs[REG_RBX];
    fault_regs[6] = (uint64_t)uc->uc_mcontext.gregs[REG_R12];
    fault_regs[7] = (uint64_t)uc->uc_mcontext.gregs[REG_R13];
    fault_regs[8] = (uint64_t)uc->uc_mcontext.gregs[REG_R14];
    fault_regs[9] = (uint64_t)uc->uc_mcontext.gregs[REG_RCX];
    have_fault_stack = 0;
    {
        const struct range *rs = find_range(fault_regs[0]);
        if (rs && (rs->prot & PROT_READ) && fault_regs[0] + sizeof(fault_stack) <= rs->end) {
            memcpy((void *)fault_stack, (const void *)(uintptr_t)fault_regs[0], sizeof(fault_stack));
            have_fault_stack = 1;
        }
    }
    fault_ptr = 0; have_r15 = 0;
    const struct range *rr15 = find_range(fault_r15);
    if (rr15) {
        snprintf(fault_r15_map, sizeof(fault_r15_map), "%s", rr15->name);
        fault_r15_off = fault_r15 - rr15->start;
        if ((rr15->prot & PROT_READ) && fault_r15 + 16 <= rr15->end) {
            memcpy((void *)fault_bytes16, (const void *)(uintptr_t)fault_r15, 16);
            memcpy((void *)&fault_ptr, (const void *)(uintptr_t)fault_r15, 8);
            have_r15 = 1;
        }
    } else {
        snprintf(fault_r15_map, sizeof(fault_r15_map), "<unmapped>");
        fault_r15_off = 0;
    }
    const struct range *r = find_range(rip);
    if (r) {
        snprintf(fault_map, sizeof(fault_map), "%s", r->name);
        fault_off = rip - r->start;
        if ((r->prot & PROT_READ) && rip + 8 <= r->end) {
            uint64_t v;
            memcpy(&v, (const void *)(uintptr_t)rip, 8);
            fault_bytes = v;
            have_bytes = 1;
        }
    } else {
        snprintf(fault_map, sizeof(fault_map), "<unmapped>");
        fault_off = 0;
    }
    if (stop_reason != 0) _exit(128 + sig);
    if (g_gs_base) {
        const uint8_t *gb = (const uint8_t *)(uintptr_t)g_gs_base;
        glog("[F] gs_base=0x%llx gs[0..0x20]=0x%llx 0x%llx 0x%llx 0x%llx\n",
             (unsigned long long)g_gs_base,
             (unsigned long long)rd64(gb), (unsigned long long)rd64(gb + 8),
             (unsigned long long)rd64(gb + 16), (unsigned long long)rd64(gb + 24));
    }
    glog("[F] sig=%d rip=0x%llx addr=0x%llx map=%s+0x%llx rsp=0x%llx rdi=0x%llx rax=0x%llx\n",
         sig, (unsigned long long)fault_rip, (unsigned long long)fault_addr,
         fault_map, (unsigned long long)fault_off,
         (unsigned long long)fault_regs[0], (unsigned long long)fault_regs[2],
         (unsigned long long)fault_regs[4]);
    if (g_is_guest_thread) syscall(SYS_exit, 1);
    stop_reason = 3;
    siglongjmp(stop_jmp, 3);
}

static void alarm_handler(int sig) {
    (void)sig;
    stop_reason = 4;
    siglongjmp(stop_jmp, 4);
}

static char altstack[65536] __attribute__((aligned(16)));

static void install_handlers(void) {
    stack_t ss;
    memset(&ss, 0, sizeof(ss));
    ss.ss_sp = altstack; ss.ss_size = sizeof(altstack); ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0) {
        fprintf(stderr, "sigaltstack: %s\n", strerror(errno)); exit(1);
    }
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sys_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSYS, &sa, NULL) != 0) {
        fprintf(stderr, "sigaction SIGSYS: %s\n", strerror(errno)); exit(1);
    }
    struct sigaction fa;
    memset(&fa, 0, sizeof(fa));
    fa.sa_sigaction = fatal_handler;
    sigemptyset(&fa.sa_mask);
    fa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    if (sigaction(SIGSEGV, &fa, NULL) != 0 ||
        sigaction(SIGILL, &fa, NULL) != 0 ||
        sigaction(SIGBUS, &fa, NULL) != 0 ||
        sigaction(SIGFPE, &fa, NULL) != 0) {
        fprintf(stderr, "sigaction fatal: %s\n", strerror(errno)); exit(1);
    }
    struct sigaction aa;
    memset(&aa, 0, sizeof(aa));
    aa.sa_handler = alarm_handler;
    sigemptyset(&aa.sa_mask);
    aa.sa_flags = SA_ONSTACK;
    sigaction(SIGALRM, &aa, NULL);
    /* proc execve from inside a trapped-syscall handler can inherit a blocked
       SIGSYS; clear the signal mask so trapped guest syscalls are delivered. */
    uint64_t zero_mask = 0;
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &zero_mask, NULL, 8);
}

extern char __executable_start[];
extern char etext[];

static int install_seccomp(uint64_t range_start, uint64_t range_end) {
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        fprintf(stderr, "prctl(PR_SET_NO_NEW_PRIVS): %s\n", strerror(errno)); return -1;
    }
    uint32_t lo_start = (uint32_t)range_start;
    uint32_t lo_end = (uint32_t)range_end;
    struct sock_filter f[] = {
        { BPF_LD | BPF_W | BPF_ABS, 0, 0, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) + 4 },
        { BPF_JMP | BPF_JEQ | BPF_K, 0, 4, 0 }, /* ip high != 0 -> trap(6) */
        { BPF_LD | BPF_W | BPF_ABS, 0, 0, (uint32_t)offsetof(struct seccomp_data, instruction_pointer) },
        { BPF_JMP | BPF_JGE | BPF_K, 0, 2, lo_start }, /* ip < start -> trap(6) */
        { BPF_JMP | BPF_JGE | BPF_K, 1, 0, lo_end },   /* ip >= end -> trap(6) */
        { BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW },
        { BPF_RET | BPF_K, 0, 0, SECCOMP_RET_TRAP },
    };
    struct sock_fprog prog = { .len = (unsigned short)(sizeof(f) / sizeof(f[0])), .filter = f };
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
        fprintf(stderr, "prctl(PR_SET_SECCOMP): %s\n", strerror(errno)); return -1;
    }
    printf("[B] seccomp installed: ALLOW ip in [0x%llx,0x%llx), TRAP otherwise; filter len=%u\n",
           (unsigned long long)range_start, (unsigned long long)range_end, prog.len);
    return 0;
}

/* --------------------------- guest entry / helpers --------------------------- */

volatile uint64_t g_guest_entry, g_guest_sp;

__attribute__((noreturn)) static void enter_guest(void) {
    asm volatile(
        "mov g_guest_sp(%%rip), %%rsp\n\t"
        "xor %%rax, %%rax\n\t"
        "xor %%rbx, %%rbx\n\t"
        "xor %%rcx, %%rcx\n\t"
        "xor %%rdx, %%rdx\n\t"
        "xor %%rsi, %%rsi\n\t"
        "xor %%rdi, %%rdi\n\t"
        "xor %%rbp, %%rbp\n\t"
        "xor %%r8, %%r8\n\t"
        "xor %%r9, %%r9\n\t"
        "xor %%r10, %%r10\n\t"
        "xor %%r12, %%r12\n\t"
        "xor %%r13, %%r13\n\t"
        "xor %%r14, %%r14\n\t"
        "xor %%r15, %%r15\n\t"
        "mov g_guest_entry(%%rip), %%r11\n\t"
        "jmp *%%r11\n\t"
        ::: "memory");
    __builtin_unreachable();
}


static int safe_string(uint64_t ptr, char *out, size_t outsz) {
    if (ptr == 0) return 0;
    const struct range *r = find_range(ptr);
    if (!r || !(r->prot & PROT_READ)) return 0;
    size_t maxlen = (size_t)(r->end - ptr);
    if (maxlen > 200) maxlen = 200;
    if (maxlen > outsz - 1) maxlen = outsz - 1;
    if (maxlen == 0) return 0;
    char tmp[256];
    struct iovec li = { tmp, maxlen }, ri = { (void *)(uintptr_t)ptr, maxlen };
    ssize_t got = syscall(SYS_process_vm_readv, (long)syscall(SYS_getpid), &li, 1, &ri, 1, 0);
    if (got <= 0) return 0;
    size_t i;
    for (i = 0; i < (size_t)got; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == 0) break;
        if (c < 0x20 || c > 0x7e) return 0;
        out[i] = (char)c;
    }
    if (i == 0 || i == (size_t)got) return 0;
    out[i] = 0;
    return 1;
}

static int make_stack(uint64_t main_header, char **argv, int argc, char **envp, int nenv,
                      char **apple, int napple, uint64_t *out_sp) {
    size_t stacksz = 1 << 20;
    uint8_t *stack = mmap(NULL, stacksz, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack == MAP_FAILED) {
        fprintf(stderr, "mmap stack: %s\n", strerror(errno)); return -1;
    }
    add_range("stack", (uint64_t)(uintptr_t)stack, (uint64_t)(uintptr_t)(stack + stacksz),
              PROT_READ | PROT_WRITE);
    uint64_t top = (uint64_t)(uintptr_t)(stack + stacksz);
    uint64_t cur = top;
    uint64_t a_ptrs[64], e_ptrs[64], ap_ptrs[64];
    if (argc > 64) argc = 64;
    if (nenv > 64) nenv = 64;
    if (napple > 64) napple = 64;
    for (int i = napple - 1; i >= 0; i--) {
        size_t l = strlen(apple[i]) + 1;
        cur -= l; memcpy((void *)(uintptr_t)cur, apple[i], l); ap_ptrs[i] = cur;
    }
    for (int i = nenv - 1; i >= 0; i--) {
        size_t l = strlen(envp[i]) + 1;
        cur -= l; memcpy((void *)(uintptr_t)cur, envp[i], l); e_ptrs[i] = cur;
    }
    for (int i = argc - 1; i >= 0; i--) {
        size_t l = strlen(argv[i]) + 1;
        cur -= l; memcpy((void *)(uintptr_t)cur, argv[i], l); a_ptrs[i] = cur;
    }
    uint64_t nwords = 1 + 1 + (uint64_t)argc + 1 + (uint64_t)nenv + 1 + (uint64_t)napple + 1;
    uint64_t sp = ROUNDDOWN(cur - 64 - nwords * 8, 16);
    uint64_t *w = (uint64_t *)(uintptr_t)sp;
    int k = 0;
    w[k++] = main_header;
    w[k++] = (uint64_t)argc;
    for (int i = 0; i < argc; i++) w[k++] = a_ptrs[i];
    w[k++] = 0;
    for (int i = 0; i < nenv; i++) w[k++] = e_ptrs[i];
    w[k++] = 0;
    for (int i = 0; i < napple; i++) w[k++] = ap_ptrs[i];
    w[k++] = 0;
    *out_sp = sp;
    printf("[B] stack: rsp=0x%llx mach_header=0x%llx argc=%d argv0=%s envp_n=%d apple0=%s (sp+%d words, strings at 0x%llx)\n",
           (unsigned long long)sp, (unsigned long long)main_header, argc, argv[0], nenv,
           napple ? apple[0] : "(none)", k, (unsigned long long)cur);
    return 0;
}

static void print_results(void) {
    /* The guest shares fd 1 and may have closed it (e.g. cat closes stdout on error). */
    if (g_logfd >= 0) dup2(g_logfd, 1);
    printf("\n==== STAGE C RESULTS ====\n");
    printf("trapped calls recorded: %d\n", (int)nlogs);
    if (stop_reason == 1) {
        printf("STOP REASON: limit (%d trapped system calls reached)\n", (int)limit_n);
    } else if (stop_reason == 2) {
        printf("STOP REASON: guest exit through BSD syscall 1 (exit), status=%llu\n",
               (unsigned long long)exit_status);
    } else if (stop_reason == 4) {
        printf("STOP REASON: timeout alarm (guest did not stop)\n");
    } else if (stop_reason == 3) {
        const char *sn = stop_sig == SIGSEGV ? "SIGSEGV" : stop_sig == SIGILL ? "SIGILL" :
                         stop_sig == SIGBUS ? "SIGBUS" : stop_sig == SIGFPE ? "SIGFPE" : "?";
        printf("STOP REASON: fatal signal %d (%s) si_addr=0x%llx rip=0x%llx mapping=%s+0x%llx\n",
               (int)stop_sig, sn, (unsigned long long)fault_addr, (unsigned long long)fault_rip,
               fault_map, (unsigned long long)fault_off);
        if (have_bytes)
            printf("bytes at rip (8): %02x %02x %02x %02x %02x %02x %02x %02x\n",
                   (unsigned)(fault_bytes & 0xff), (unsigned)((fault_bytes >> 8) & 0xff),
                   (unsigned)((fault_bytes >> 16) & 0xff), (unsigned)((fault_bytes >> 24) & 0xff),
                   (unsigned)((fault_bytes >> 32) & 0xff), (unsigned)((fault_bytes >> 40) & 0xff),
                   (unsigned)((fault_bytes >> 48) & 0xff), (unsigned)((fault_bytes >> 56) & 0xff));
        else
            printf("bytes at rip: not read (rip outside readable mapped range)\n");
        printf("r15=0x%llx mapping=%s+0x%llx *(r15)=0x%llx\n",
               (unsigned long long)fault_r15, fault_r15_map,
               (unsigned long long)fault_r15_off, (unsigned long long)fault_ptr);
        if (have_r15) {
            const uint8_t *b = (const uint8_t *)fault_bytes16;
            printf("bytes at r15 (16): %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
                   b[0],b[1],b[2],b[3],b[4],b[5],b[6],b[7],
                   b[8],b[9],b[10],b[11],b[12],b[13],b[14],b[15]);
        } else printf("bytes at r15: not read\n");
        printf("regs rsp=0x%llx rbp=0x%llx rdi=0x%llx rsi=0x%llx rax=0x%llx rbx=0x%llx r12=0x%llx r13=0x%llx r14=0x%llx rcx=0x%llx\n",
               (unsigned long long)fault_regs[0], (unsigned long long)fault_regs[1],
               (unsigned long long)fault_regs[2], (unsigned long long)fault_regs[3],
               (unsigned long long)fault_regs[4], (unsigned long long)fault_regs[5],
               (unsigned long long)fault_regs[6], (unsigned long long)fault_regs[7],
               (unsigned long long)fault_regs[8], (unsigned long long)fault_regs[9]);
        if (have_fault_stack) {
            printf("stack qwords:");
            for (int si = 0; si < 8; si++) printf(" 0x%llx", (unsigned long long)fault_stack[si]);
            printf("\n");
        }
    } else {
        printf("STOP REASON: none\n");
    }

    /* Distinct (class, number, count) in first-appearance order. */
    struct { uint32_t cls, num; uint64_t count; } dist[512];
    int ndist = 0;
    int n = nlogs < MAXLOG ? nlogs : MAXLOG;
    for (int i = 0; i < n; i++) {
        int found = -1;
        for (int j = 0; j < ndist; j++)
            if (dist[j].cls == logs[i].cls && dist[j].num == logs[i].num) { found = j; break; }
        if (found < 0) {
            if (ndist < 512) {
                dist[ndist].cls = logs[i].cls; dist[ndist].num = logs[i].num; dist[ndist].count = 1;
                ndist++;
            }
        } else dist[found].count++;
    }
    printf("\nDistinct (class, number, count) in order of first appearance:\n");
    for (int j = 0; j < ndist; j++) {
        printf("  class=0x%02x number=0x%x (%u) count=%llu\n", dist[j].cls, dist[j].num,
               dist[j].num, (unsigned long long)dist[j].count);
    }

    printf("\nFirst 100 calls in order (class number args[0..5], guest strings at pointer args):\n");
    for (int i = 0; i < n; i++) {
        struct trap_rec *r = &logs[i];
        printf("#%02d class=0x%02x number=0x%x args=[0x%llx,0x%llx,0x%llx,0x%llx,0x%llx,0x%llx]",
               i, r->cls, r->num,
               (unsigned long long)r->arg[0], (unsigned long long)r->arg[1],
               (unsigned long long)r->arg[2], (unsigned long long)r->arg[3],
               (unsigned long long)r->arg[4], (unsigned long long)r->arg[5]);
        for (int a = 0; a < 6; a++) {
            char sbuf[256];
            if (safe_string(r->arg[a], sbuf, sizeof(sbuf)))
                printf(" arg%d=\"%s\"", a, sbuf);
        }
        if (i == 0)
            printf(" [saved_rax=0x%llx si_syscall=0x%x rip=0x%llx]",
                   (unsigned long long)r->saved_rax, (unsigned)r->syscall_nr,
                   (unsigned long long)r->rip);
        printf("\n");
    }
}

static int selftest(void) {
    selftest_mode = 1;
    install_handlers();
    uint64_t probe_lo = (uint64_t)(uintptr_t)__executable_start;
    uint64_t probe_hi = (uint64_t)(uintptr_t)etext;
    if (install_seccomp(probe_lo, probe_hi) != 0) return 1;
    uint8_t *stub = mmap(NULL, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stub == MAP_FAILED) { fprintf(stderr, "mmap stub: %s\n", strerror(errno)); return 1; }
    stub_addr = (uint64_t)(uintptr_t)stub;
    /* mov eax,0x2000003; mov edi,..; mov esi,..; mov edx,..; mov r10d,..; mov r8d,..; mov r9d,..; syscall; ret */
    static const uint8_t code[] = {
        0xb8, 0x03, 0x00, 0x00, 0x02,
        0xbf, 0x44, 0x33, 0x22, 0x11,
        0xbe, 0x88, 0x77, 0x66, 0x55,
        0xba, 0xcc, 0xbb, 0xaa, 0x99,
        0x41, 0xba, 0x00, 0xff, 0xee, 0xdd,
        0x41, 0xb8, 0x78, 0x56, 0x34, 0x12,
        0x41, 0xb9, 0xf0, 0xde, 0xbc, 0x9a,
        0x0f, 0x05,
        0xc3
    };
    memcpy(stub, code, sizeof(code));
    uint64_t ret_rax = 0, ret_flags = 0;
    /* call via r12; save rax and flags */
    asm volatile(
        "mov %[fp], %%r12\n\t"
        "call *%%r12\n\t"
        "mov %%rax, %[ra]\n\t"
        "pushfq\n\t"
        "pop %%rax\n\t"
        "mov %%rax, %[fl]\n\t"
        : [ra] "=m"(ret_rax), [fl] "=m"(ret_flags)
        : [fp] "r"(stub_addr)
        : "rax", "rbx", "rcx", "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "r12", "memory");
    printf("[B-selftest] stub at 0x%llx (outside probe [0x%llx,0x%llx)); code bytes: b8 03 00 00 02 ... 0f 05 c3\n",
           (unsigned long long)stub_addr, (unsigned long long)probe_lo, (unsigned long long)probe_hi);
    printf("[B-selftest] SIGSYS handler invocations=%llu\n", (unsigned long long)st_nsys);
    if (st_nsys) {
        printf("[B-selftest] si_syscall=0x%llx si_arch=0x%llx\n",
               (unsigned long long)st_si_syscall, (unsigned long long)st_si_arch);
        printf("[B-selftest] ucontext: rip=0x%llx (stub+0x%llx) rax=0x%llx efl=0x%llx\n",
               (unsigned long long)st_uc_rip,
               (unsigned long long)(st_uc_rip - stub_addr),
               (unsigned long long)st_uc_rax, (unsigned long long)st_uc_efl);
        printf("[B-selftest] ucontext args: rdi=0x%llx rsi=0x%llx rdx=0x%llx r10=0x%llx r8=0x%llx r9=0x%llx\n",
               (unsigned long long)st_uc_rdi, (unsigned long long)st_uc_rsi,
               (unsigned long long)st_uc_rdx, (unsigned long long)st_uc_r10,
               (unsigned long long)st_uc_r8, (unsigned long long)st_uc_r9);
    }
    printf("[B-selftest] returned to probe: rax=0x%llx CF=%llu\n",
           (unsigned long long)ret_rax, (unsigned long long)(ret_flags & 1));
    return 0;
}

static volatile int g_exit_test_word;
static void *exit_test_thread(void *vp) {
    (void)vp;
    for (;;) {
        syscall(SYS_futex, (void *)&g_exit_test_word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    }
    return NULL;
}
static int selftest_exit_group(void) {
    pthread_t th;
    int pr = pthread_create(&th, NULL, exit_test_thread, NULL);
    if (pr != 0) { printf("[B-selftest-exit] pthread_create failed %d\n", pr); return 2; }
    pthread_detach(th);
    struct timespec ts = { 0, 50000000 };
    nanosleep(&ts, NULL);
    printf("[B-selftest-exit] live host thread spawned; exiting via SYS_exit_group(7)\n");
    fflush(stdout);
    syscall(SYS_exit_group, 7);
    __builtin_unreachable();
}

int main(int argc, char **argv) {
    uint64_t dyld_slide = 0x7ff600000000ULL;
    int apply_rebase = 0;
    const char *dyld_path = NULL, *echo_path = NULL;
    char **guest_args = NULL;
    int n_guest_args = 0;
    int guest_arg_cap = 0;
    int full_argv = 0, no_default_env = 0;
    static char init_env_store[64][4096];
    int n_init_env = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--")) {
            n_guest_args = argc - i - 1;
            guest_arg_cap = n_guest_args;
            guest_args = argv + i + 1;
            break;
        }
        if (!strcmp(argv[i], "--selftest")) return selftest();
        else if (!strcmp(argv[i], "--selftest-exit-group")) return selftest_exit_group();
        else if (!strncmp(argv[i], "--slide=", 8)) dyld_slide = strtoull(argv[i] + 8, NULL, 0);
        else if (!strcmp(argv[i], "--no-rebase")) apply_rebase = 0;
        else if (!strcmp(argv[i], "--rebase")) apply_rebase = 1;
        else if (!strncmp(argv[i], "--limit=", 8)) limit_n = (int)strtol(argv[i] + 8, NULL, 0);
        else if (!strncmp(argv[i], "--guest-pid=", 12)) {
            g_self_gpid = (int32_t)strtol(argv[i] + 12, NULL, 0);
            if (g_self_gpid <= 0) g_self_gpid = 1;
            if (g_next_gpid <= g_self_gpid) g_next_gpid = g_self_gpid + 1;
        }
        else if (!strncmp(argv[i], "--guest-ppid=", 13)) g_parent_gpid = (int32_t)strtol(argv[i] + 13, NULL, 0);
        else if (!strcmp(argv[i], "--full-argv")) full_argv = 1;
        else if (!strcmp(argv[i], "--no-default-env")) no_default_env = 1;
        else if (!strcmp(argv[i], "--no-report")) g_reporting = 0;
        else if (!strncmp(argv[i], "--env=", 6)) {
            if (n_init_env >= 64) { fprintf(stderr, "too many --env options\n"); return 2; }
            const char *h = argv[i] + 6;
            size_t hl = strlen(h), o = 0;
            if (hl & 1) { fprintf(stderr, "odd-length --env hex\n"); return 2; }
            for (size_t k = 0; k < hl && o < sizeof(init_env_store[0]) - 1; k += 2) {
                int hi = (h[k] >= '0' && h[k] <= '9') ? h[k] - '0' :
                         (h[k] >= 'a' && h[k] <= 'f') ? h[k] - 'a' + 10 :
                         (h[k] >= 'A' && h[k] <= 'F') ? h[k] - 'A' + 10 : -1;
                int lo = (h[k+1] >= '0' && h[k+1] <= '9') ? h[k+1] - '0' :
                         (h[k+1] >= 'a' && h[k+1] <= 'f') ? h[k+1] - 'a' + 10 :
                         (h[k+1] >= 'A' && h[k+1] <= 'F') ? h[k+1] - 'A' + 10 : -1;
                if (hi < 0 || lo < 0) { fprintf(stderr, "bad --env hex\n"); return 2; }
                init_env_store[n_init_env][o++] = (char)((hi << 4) | lo);
            }
            init_env_store[n_init_env][o] = 0;
            n_init_env++;
        }
        else if (!dyld_path) dyld_path = argv[i];
        else if (!echo_path) echo_path = argv[i];
    }
    (void)guest_arg_cap;
    if (!dyld_path || !echo_path) {
        fprintf(stderr, "usage: %s <ROOT/usr/lib/dyld> <ROOT/program> [--slide=0x...] [--no-rebase] [--limit=N] [-- guest-arg ...]\n", argv[0]);
        fprintf(stderr, "       %s --selftest\n", argv[0]);
        return 2;
    }
    gpid_add(g_self_gpid, (pid_t)syscall(SYS_getpid));
    if (g_parent_gpid > 0) gpid_add(g_parent_gpid, (pid_t)syscall(SYS_getppid));
    int saved_stdout = -1;
    if (!g_reporting) {
        /* Child processes created by guest fork/exec must keep their stdout clean
           for the guest, without probe banners.  Redirect probe setup output to
           /dev/null and restore the real fd 1 just before entering the guest. */
        saved_stdout = fcntl(1, F_DUPFD_CLOEXEC, 200);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) {
            if (dup2(dn, 1) < 0) { /* keep going; only suppresses probe banners */ }
            close(dn);
        }
        g_logfd = -1;
    }
    g_dyld_slide = dyld_slide;
    g_apply_rebase = apply_rebase;
    g_limit_value = (int)limit_n;
    {
        const char *suf = "/usr/lib/dyld";
        size_t dl = strlen(dyld_path), sl = strlen(suf);
        if (dl > sl && !strcmp(dyld_path + dl - sl, suf)) {
            size_t rl = dl - sl;
            if (rl >= sizeof(g_root)) rl = sizeof(g_root) - 1;
            memcpy(g_root, dyld_path, rl);
            g_root[rl] = 0;
            g_root_len = (int)strlen(g_root);
        } else {
            fprintf(stderr, "cannot derive ROOT from dyld path (expected .../usr/lib/dyld)\n");
            return 2;
        }
        size_t dpl = strlen(dyld_path);
        if (dpl >= sizeof(g_dyld_path_buf)) dpl = sizeof(g_dyld_path_buf) - 1;
        memcpy(g_dyld_path_buf, dyld_path, dpl);
        g_dyld_path_buf[dpl] = 0;
        if (g_reporting) {
            int lfd = fcntl(2, F_DUPFD, 100);
            if (lfd >= 0) {
                g_logfd = lfd;
                fcntl(lfd, F_SETFD, FD_CLOEXEC);
            }
        }
        printf("[G] ROOT=%s (guest path resolution base)\n", g_root);
    }
    uint8_t *dbuf = NULL; size_t dlen = 0;
    struct image dyld, echo;
    if (parse_macho(dyld_path, &dbuf, &dlen, &dyld, 1) != 0) return 1;
    g_dyld_buf = dbuf; g_dyld_len = dlen;
    printf("[A] slide base=0x%llx entry=0x%llx\n",
           (unsigned long long)dyld_slide, (unsigned long long)(dyld_slide + dyld.entry));
    if (!dyld.has_chained)
        printf("[A] no LC_DYLD_CHAINED_FIXUPS; has LC_DYLD_INFO=%d\n", dyld.has_dyld_info);
    int dfd = open(dyld_path, O_RDONLY);
    if (dfd < 0) { fprintf(stderr, "open dyld for mmap: %s\n", strerror(errno)); return 1; }
    if (map_image_segments(&dyld, dbuf, dyld_slide, dfd, dyld_path, "dyld", 1) != 0) return 1;
    close(dfd);
    if (dyld.has_chained) {
        if (apply_rebase) {
            struct fixup_stats st;
            if (apply_chained_fixups_buf(&dyld, dyld_slide, &st) != 0) {
                fprintf(stderr, "[A] chained fixup application FAILED\n");
                return 1;
            }
            printf("[A] APPLIED chained fixups: pointers=%llu binds=%llu chains=%llu formats_mask=0x%x\n",
                   (unsigned long long)st.ptrs, (unsigned long long)st.binds,
                   (unsigned long long)st.chains, st.formats);
        } else {
            printf("[A] SKIPPED loader fixup application (--no-rebase); LC_DYLD_CHAINED_FIXUPS left for dyld\n");
        }
    } else {
        printf("[A] no fixups present\n");
    }
    free(dbuf); g_dyld_buf = NULL; dbuf = NULL;

    /* Map main executable at 0x100000000 (+ slide 0); kernel maps segments only,
       dyld performs the executable's own fixups/binds. */
    uint8_t *ebuf = NULL; size_t elen = 0;
    if (parse_macho(echo_path, &ebuf, &elen, &echo, 1) != 0) return 1;
    uint64_t echo_base = 0x100000000ULL;
    int efd = open(echo_path, O_RDONLY);
    if (efd < 0) { fprintf(stderr, "open echo for mmap: %s\n", strerror(errno)); return 1; }
    printf("[B] mapping main executable %s at 0x%llx (preferred vmaddr 0x100000000, slide 0)\n",
           echo_path, (unsigned long long)echo_base);
    if (map_image_segments(&echo, ebuf, 0, efd, echo_path, "echo", 1) != 0) return 1;
    close(efd);
    free(ebuf);

    /* Commpage: zero-filled anonymous page at 0x7fffffe00000. */
    void *cp = xmmap((void *)0x7fffffe00000ULL, PAGE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0, "commpage");
    if (cp == MAP_FAILED) return 1;
    add_range("commpage", 0x7fffffe00000ULL, 0x7fffffe00000ULL + PAGE, PROT_READ | PROT_WRITE);
    /* Justified by dyld _mach_absolute_time (0x2803-0x284b): it spins while
       *(uint32*)(0x7fffffe00050+0x18)==0, then uses +0 (u64), +8 (u32 mult),
       +0xc (u32 shift), +0x10 (u64 addend).  Set generation=1, mult=1, shift=0. */
    uint8_t *cpb = (uint8_t *)cp;
    *(uint64_t *)(cpb + 0x50) = 0;
    *(uint32_t *)(cpb + 0x58) = 1;
    *(uint32_t *)(cpb + 0x5c) = 0;
    *(uint64_t *)(cpb + 0x60) = 0;
    *(uint32_t *)(cpb + 0x68) = 1;
    /* Guest reads commpage+0x35 as a divisor for byte at +0x36 (sharedcache+0x57f734-0x57f768:
       quotient must be 1, 2 or 4 with remainder 0) and stores +0x37 too.  Use 1/1/1 (one logical
       per physical thread, remainder 0). */
    cpb[0x35] = 1;
    cpb[0x36] = 1;
    cpb[0x37] = 1;
    /* sharedcache+0x57bae2-0x57baf2 requires u16 at +0x1e > 8 ("comm page version mismatch" abort otherwise). */
    *(uint16_t *)(cpb + 0x1e) = 9;
    /* sharedcache+0x57bb53 reads u64 at +0x38 (compared with malloc_medium_activation_threshold, shifted >>10). */
    *(uint64_t *)(cpb + 0x38) = 0x40000000ULL;
    printf("[B] commpage mapped at 0x7fffffe00000 len=0x1000 rw: timebase+0x50, version=9@+0x1e, bytes +0x35..0x37=1, +0x38=1GiB\n");

    char *guest_prog = NULL;
    {
        size_t gl = strlen(g_root);
        size_t el = strlen(echo_path);
        if (el > gl && !strncmp(echo_path, g_root, gl) && echo_path[gl] == '/')
            guest_prog = (char *)(echo_path + gl);
        else {
            fprintf(stderr, "program path must lie inside ROOT (%s)\n", g_root);
            return 2;
        }
    }
    if (g_self_gpid == 0) {
        /* launchd expects to be pid 1 (it checks getpid()==1); dyld/libSystem
           take their early-boot path when pid==1, so other probe programs keep
           the host pid and their old syscall trace/limits. */
        const char *base = strrchr(guest_prog, '/');
        base = base ? base + 1 : guest_prog;
        g_self_gpid = strcmp(base, "launchd") == 0 ? 1 : (int32_t)syscall(SYS_getpid);
        if (g_next_gpid <= g_self_gpid) g_next_gpid = g_self_gpid + 1;
    }
    char *gargv_store[64];
    int g_argc = 0;
    if (full_argv) {
        if (n_guest_args < 1) { fprintf(stderr, "--full-argv needs argv[0] after --\n"); return 2; }
        g_argc = n_guest_args > 64 ? 64 : n_guest_args;
        for (int i = 0; i < g_argc; i++) gargv_store[i] = guest_args[i];
    } else {
        for (int i = 0; i < n_guest_args && i < 63; i++) gargv_store[i + 1] = guest_args[i];
        if (n_guest_args == 0 && !strcmp(guest_prog, "/bin/echo"))
            gargv_store[1] = "hello";
        if (n_guest_args == 0 && strcmp(guest_prog, "/bin/echo"))
            n_guest_args = 0;
        g_argc = 1 + (n_guest_args > 0 ? n_guest_args :
                      (!strcmp(guest_prog, "/bin/echo") ? 1 : 0));
        if (g_argc > 64) g_argc = 64;
        gargv_store[0] = guest_prog;
    }
    char *gargv[64];
    for (int i = 0; i < g_argc; i++) gargv[i] = gargv_store[i];
    char *genvp[64];
    int n_genv = 0;
    if (n_init_env > 0) {
        n_genv = n_init_env;
        for (int i = 0; i < n_genv; i++) genvp[i] = init_env_store[i];
    } else if (!no_default_env) {
        genvp[0] = "PATH=/usr/bin:/bin";
        genvp[1] = "HOME=/";
        n_genv = 2;
    }
    uint64_t munge = 0;
    if (syscall(SYS_getrandom, &munge, sizeof(munge), 0) != (long)sizeof(munge) || !munge)
        munge = 0x9e3779b97f4a7c15ULL;
    char apple_munge[64];
    snprintf(apple_munge, sizeof(apple_munge), "ptr_munge=0x%llx", (unsigned long long)munge);
    char apple_exec[512];
    snprintf(apple_exec, sizeof(apple_exec), "executable_path=%s", guest_prog);
    char *gapple[] = { apple_exec, apple_munge };
    uint64_t sp = 0;
    if (make_stack(echo_base, gargv, g_argc, genvp, n_genv, gapple, 2, &sp) != 0) return 1;

    add_range("probe.text", (uint64_t)(uintptr_t)__executable_start,
              (uint64_t)(uintptr_t)etext, PROT_READ | PROT_EXEC);

    install_handlers();
    printf("[B] handlers installed: SIGSYS + SIGSEGV/SIGILL/SIGBUS on sigaltstack (SA_SIGINFO|SA_ONSTACK)\n");
    if (install_seccomp((uint64_t)(uintptr_t)__executable_start,
                        (uint64_t)(uintptr_t)etext) != 0) return 1;

    g_guest_sp = sp;
    g_guest_entry = dyld_slide + dyld.entry;
    printf("[C] jumping to dyld entry 0x%llx (slide 0x%llx + 0x%llx), rsp=0x%llx\n",
           (unsigned long long)g_guest_entry, (unsigned long long)dyld_slide,
           (unsigned long long)dyld.entry, (unsigned long long)sp);
    fflush(stdout);
    if (!g_reporting && saved_stdout >= 0) {
        if (dup2(saved_stdout, 1) < 0) { /* restore guest fd 1 */ }
        close(saved_stdout);
    }
    alarm(4);
    if (sigsetjmp(stop_jmp, 1) == 0) {
        enter_guest();
    }
    alarm(0);
    if (!g_reporting) {
        fflush(stdout);
        if (stop_reason == 2) syscall(SYS_exit_group, (int)(exit_status & 0xff));
        if (stop_reason == 3) syscall(SYS_exit_group, 128 + (int)(stop_sig & 0x7f));
        if (stop_reason == 4) syscall(SYS_exit_group, 124);
        syscall(SYS_exit_group, 125);
        __builtin_unreachable();
    }
    print_results();
    fflush(stdout);
    /* Leave through exit_group even if guest threads still exist: an exit in
       the main thread owns the whole guest process, like Darwin's exit(). */
    if (stop_reason == 2) syscall(SYS_exit_group, (int)(exit_status & 0xff));
    syscall(SYS_exit_group, 0);
    __builtin_unreachable();
}
