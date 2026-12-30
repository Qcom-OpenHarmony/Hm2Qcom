#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef AF_VSOCK
#define AF_VSOCK 40
#endif
#ifndef SO_VM_SOCKETS_BUFFER_SIZE
#define SO_VM_SOCKETS_BUFFER_SIZE 0
#endif
#ifndef SO_VM_SOCKETS_BUFFER_MAX_SIZE
#define SO_VM_SOCKETS_BUFFER_MAX_SIZE 2
#endif

// Match guest pty_server's 32 MiB SO_VM_SOCKETS_BUFFER_SIZE so Linux 6.12+
// host virtio_transport_has_space() (which clamps in-flight credit to
// min(peer_buf_alloc, host_buf_alloc)) does not deadlock at 256 KiB against
// Linux 6.6 guest's 32 MiB CREDIT_UPDATE threshold.
static const uint64_t kVsockBufBytes = 32ULL * 1024ULL * 1024ULL;

typedef int (*SocketFn)(int domain, int type, int protocol);
static SocketFn g_orig_socket = NULL;

static int IsInSelf(void *addr) {
    Dl_info dli;
    if (dladdr(addr, &dli) && dli.dli_fname &&
        strstr(dli.dli_fname, "libvsock_buf_compat") != NULL) {
        return 1;
    }
    return 0;
}

static int HookSocketImpl(int domain, int type, int protocol) {
    SocketFn real_socket = g_orig_socket;
    if (!real_socket) {
        real_socket = (SocketFn)dlsym(RTLD_NEXT, "socket");
    }
    if (!real_socket || IsInSelf((void *)real_socket)) {
        return -1;
    }
    int fd = real_socket(domain, type, protocol);
    if (fd >= 0 && domain == AF_VSOCK) {
        uint64_t bsz = kVsockBufBytes;
        (void)setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_MAX_SIZE, &bsz, sizeof(bsz));
        (void)setsockopt(fd, AF_VSOCK, SO_VM_SOCKETS_BUFFER_SIZE, &bsz, sizeof(bsz));
    }
    return fd;
}

__attribute__((visibility("default")))
int socket(int domain, int type, int protocol) {
    return HookSocketImpl(domain, type, protocol);
}

static void PatchGotSlot(void **slot, void *replacement) {
    if (*slot == replacement) {
        return;
    }
    long pg = sysconf(_SC_PAGESIZE);
    if (pg <= 0) {
        pg = 4096;
    }
    uintptr_t addr = (uintptr_t)slot;
    uintptr_t page = addr & ~(uintptr_t)(pg - 1);
    if (mprotect((void *)page, (size_t)pg, PROT_READ | PROT_WRITE) != 0) {
        return;
    }
    if (g_orig_socket == NULL && !IsInSelf(*slot)) {
        g_orig_socket = (SocketFn)*slot;
    }
    *slot = replacement;
    __builtin___clear_cache((char *)slot, (char *)slot + sizeof(void *));
}

static uintptr_t FixDynPtr(Elf64_Addr base, Elf64_Addr ptr) {
    if (!ptr) {
        return 0;
    }
    return (ptr < base) ? (uintptr_t)(base + ptr) : (uintptr_t)ptr;
}

static int PatchUdsChannelGot(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    if (!info->dlpi_name || strstr(info->dlpi_name, "libuds_channel") == NULL) {
        return 0;
    }

    const Elf64_Dyn *dyn = NULL;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const Elf64_Dyn *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) {
        return 0;
    }

    const Elf64_Sym *symtab = NULL;
    const char *strtab = NULL;
    const Elf64_Rela *jmprel = NULL;
    size_t jmprel_sz = 0;
    const Elf64_Rela *rela = NULL;
    size_t rela_sz = 0;

    for (const Elf64_Dyn *d = dyn; d->d_tag != DT_NULL; ++d) {
        switch (d->d_tag) {
            case DT_SYMTAB: symtab = (const Elf64_Sym *)FixDynPtr(info->dlpi_addr, d->d_un.d_ptr); break;
            case DT_STRTAB: strtab = (const char *)FixDynPtr(info->dlpi_addr, d->d_un.d_ptr); break;
            case DT_JMPREL: jmprel = (const Elf64_Rela *)FixDynPtr(info->dlpi_addr, d->d_un.d_ptr); break;
            case DT_PLTRELSZ: jmprel_sz = (size_t)d->d_un.d_val; break;
            case DT_RELA: rela = (const Elf64_Rela *)FixDynPtr(info->dlpi_addr, d->d_un.d_ptr); break;
            case DT_RELASZ: rela_sz = (size_t)d->d_un.d_val; break;
            default: break;
        }
    }
    if (!symtab || !strtab) {
        return 0;
    }

    const Elf64_Rela *tables[2] = {jmprel, rela};
    size_t sizes[2] = {jmprel_sz, rela_sz};
    for (int t = 0; t < 2; ++t) {
        if (!tables[t] || sizes[t] == 0) {
            continue;
        }
        size_t cnt = sizes[t] / sizeof(Elf64_Rela);
        for (size_t i = 0; i < cnt; ++i) {
            uint32_t rtype = ELF64_R_TYPE(tables[t][i].r_info);
            if (rtype != R_AARCH64_JUMP_SLOT && rtype != R_AARCH64_GLOB_DAT) {
                continue;
            }
            uint32_t sym_idx = ELF64_R_SYM(tables[t][i].r_info);
            const char *name = strtab + symtab[sym_idx].st_name;
            if (strcmp(name, "socket") == 0) {
                void **slot = (void **)(info->dlpi_addr + tables[t][i].r_offset);
                PatchGotSlot(slot, (void *)HookSocketImpl);
            }
        }
    }
    return 0;
}

__attribute__((constructor))
static void InitVsockBufCompat(void) {
    dl_iterate_phdr(PatchUdsChannelGot, NULL);
}
