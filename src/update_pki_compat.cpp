#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <elf.h>
#include <link.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *kPkiDir = "/data/service/el1/public/update/pki";
static const char *kSnPath = "/data/service/el1/public/update/pki/sn";

static const char *kSymFactoryGet =
    "_ZN4OHOS3HDI7Factory4V1_017IFactoryInterface3GetERKNSt3__h12basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEEb";
static const char *kSymOeminfoRead =
    "_ZN4OHOS3HDI7Factory4V1_021FactoryInterfaceProxy12OeminfoRead_EijRNSt3__h12basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEENS_4sptrINS_13IRemoteObjectEEE";
static const char *kSymOeminfoReadReused =
    "_ZN4OHOS3HDI7Factory4V1_021FactoryInterfaceProxy18OeminfoReadReused_EiijRNSt3__h12basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEENS_4sptrINS_13IRemoteObjectEEE";

// Matches OHOS::sptr<T> ABI on aarch64: single pointer + non-trivial dtor so
// Itanium C++ ABI returns it indirectly in x8 and passes by-value via pointer arg.
struct RawSptr {
    void *ptr;
    RawSptr() : ptr(nullptr) {}
    explicit RawSptr(void *p) : ptr(p) {}
    RawSptr(const RawSptr &o) : ptr(o.ptr) {}
    ~RawSptr() {}
};

// Matches libc++ (OHOS std::__h) little-endian ABI v1 long-string layout.
struct LibcxxU16String {
    uint64_t cap_and_flag;
    uint64_t size;
    const char16_t *data;
};

typedef const char *(*RealGetSerialFn)(void);
typedef RawSptr (*RealFactoryGetFn)(const void *, bool);
typedef int32_t (*RealOeminfoReadFn)(int32_t, uint32_t, void *, RawSptr);
typedef int32_t (*RealOeminfoReadReusedFn)(int32_t, int32_t, uint32_t, void *, RawSptr);

static RealGetSerialFn g_orig_get_serial = nullptr;
static RealFactoryGetFn g_orig_factory_get = nullptr;
static RealOeminfoReadFn g_orig_oeminfo_read = nullptr;
static RealOeminfoReadReusedFn g_orig_oeminfo_read_reused = nullptr;
static void *g_sentinel_remote = nullptr;

static void EnsureGotPatched(void);

static bool IsInSelf(void *addr) {
    if (!addr) {
        return false;
    }
    Dl_info dli;
    if (dladdr(addr, &dli) && dli.dli_fname &&
        strstr(dli.dli_fname, "libupdate_pki_compat") != nullptr) {
        return true;
    }
    return false;
}

static size_t ReadFileBytes(const char *path, char *buf, size_t max_len, bool trim_ws) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        return 0;
    }
    size_t n = fread(buf, 1, max_len, fp);
    fclose(fp);
    if (trim_ws) {
        while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' ||
                         buf[n - 1] == ' ' || buf[n - 1] == '\t')) {
            --n;
        }
    }
    return n;
}

static bool FileExistsNonEmpty(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && st.st_size > 0;
}

static const char *HookGetSerialImpl(void) {
    static char cached_sn[128] = {0};
    static int loaded = 0;
    if (!loaded) {
        size_t n = ReadFileBytes(kSnPath, cached_sn, sizeof(cached_sn) - 1, true);
        cached_sn[n] = '\0';
        loaded = 1;
    }
    if (cached_sn[0] != '\0') {
        return cached_sn;
    }
    RealGetSerialFn real_fn = g_orig_get_serial
        ? g_orig_get_serial
        : (RealGetSerialFn)dlsym(RTLD_NEXT, "GetSerial");
    return (real_fn && !IsInSelf((void *)real_fn)) ? real_fn() : "";
}

extern "C" __attribute__((visibility("default")))
const char *GetSerial(void) {
    return HookGetSerialImpl();
}

extern "C" __attribute__((visibility("default")))
const char *OemSerial(void) {
    return HookGetSerialImpl();
}

static RawSptr HookFactoryGetImpl(const void *serviceName, bool isStub) {
    EnsureGotPatched();

    RealFactoryGetFn real_get = g_orig_factory_get
        ? g_orig_factory_get
        : (RealFactoryGetFn)dlsym(RTLD_NEXT, kSymFactoryGet);
    if (real_get && !IsInSelf((void *)real_get)) {
        RawSptr res = real_get(serviceName, isStub);
        if (res.ptr != nullptr) {
            return res;
        }
    }

    char probe[256];
    snprintf(probe, sizeof(probe), "%s/oeminfo_208", kPkiDir);
    if (!FileExistsNonEmpty(probe)) {
        return RawSptr(nullptr);
    }

    typedef void *(*GetRegFn)(void);
    typedef RawSptr (*NewInstFn)(void *, const LibcxxU16String *, const RawSptr *);
    typedef RawSptr (*GetCtxObjFn)(void);

    GetRegFn get_reg = (GetRegFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS18BrokerRegistration3GetEv");
    NewInstFn new_inst = (NewInstFn)dlsym(
        RTLD_DEFAULT,
        "_ZN4OHOS18BrokerRegistration11NewInstanceERKNSt3__h12basic_stringIDsNS1_11char_traitsIDsEENS1_9allocatorIDsEEEERKNS_4sptrINS_13IRemoteObjectEEE");
    GetCtxObjFn get_ctx = (GetCtxObjFn)dlsym(RTLD_DEFAULT, "_ZN4OHOS11IPCSkeleton16GetContextObjectEv");
    if (!get_reg || !new_inst || !get_ctx) {
        return RawSptr(nullptr);
    }

    // Use SAMgr context proxy as a valid IPCObjectProxy sentinel so BrokerRegistration::NewInstance
    // constructs a CFI-valid FactoryInterfaceProxy without requiring Kirin factory_service HDI.
    if (!g_sentinel_remote) {
        RawSptr ctx = get_ctx();
        g_sentinel_remote = ctx.ptr;
    }
    if (!g_sentinel_remote) {
        return RawSptr(nullptr);
    }

    void *reg = get_reg();
    if (!reg) {
        return RawSptr(nullptr);
    }

    static const char16_t kDescU16[] = u"ohos.hdi.factory.v1_0.IFactoryInterface";
    LibcxxU16String desc;
    desc.cap_and_flag = 48ULL | 1ULL;
    desc.size = (sizeof(kDescU16) / sizeof(char16_t)) - 1;
    desc.data = kDescU16;

    RawSptr sentinel(g_sentinel_remote);
    RawSptr broker = new_inst(reg, &desc, &sentinel);
    if (!broker.ptr) {
        return RawSptr(nullptr);
    }

    // FactoryInterfaceProxy layout: +0x00 IProxyBroker, +0x20 IFactoryInterface, +0x60 RefBase.
    return RawSptr((char *)broker.ptr + 0x20);
}

__attribute__((visibility("default")))
RawSptr HookFactoryGet(const void *serviceName, bool isStub)
    asm("_ZN4OHOS3HDI7Factory4V1_017IFactoryInterface3GetERKNSt3__h12basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEEb");

RawSptr HookFactoryGet(const void *serviceName, bool isStub) {
    return HookFactoryGetImpl(serviceName, isStub);
}

static int32_t FillStringFromOeminfo(int32_t id, void *outStr) {
    char path[256];
    snprintf(path, sizeof(path), "%s/oeminfo_%d", kPkiDir, id);
    char buf[16384];
    size_t n = ReadFileBytes(path, buf, sizeof(buf), false);
    if (n > 0) {
        typedef void *(*AssignFn)(void *, const char *, size_t);
        AssignFn assign_fn = (AssignFn)dlsym(
            RTLD_DEFAULT,
            "_ZNSt3__h12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKcm");
        if (assign_fn) {
            assign_fn(outStr, buf, n);
            return 0;
        }
    }
    return -1;
}

static int32_t HookOeminfoReadImpl(int32_t id, uint32_t size, void *outStr, RawSptr remote) {
    if (remote.ptr == nullptr || (g_sentinel_remote != nullptr && remote.ptr == g_sentinel_remote)) {
        return FillStringFromOeminfo(id, outStr);
    }
    RealOeminfoReadFn real_read = g_orig_oeminfo_read
        ? g_orig_oeminfo_read
        : (RealOeminfoReadFn)dlsym(RTLD_NEXT, kSymOeminfoRead);
    return (real_read && !IsInSelf((void *)real_read)) ? real_read(id, size, outStr, remote) : -1;
}

__attribute__((visibility("default")))
int32_t HookOeminfoRead(int32_t id, uint32_t size, void *outStr, RawSptr remote)
    asm("_ZN4OHOS3HDI7Factory4V1_021FactoryInterfaceProxy12OeminfoRead_EijRNSt3__h12basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEENS_4sptrINS_13IRemoteObjectEEE");

int32_t HookOeminfoRead(int32_t id, uint32_t size, void *outStr, RawSptr remote) {
    return HookOeminfoReadImpl(id, size, outStr, remote);
}

static int32_t HookOeminfoReadReusedImpl(int32_t id, int32_t subId, uint32_t size, void *outStr, RawSptr remote) {
    if (remote.ptr == nullptr || (g_sentinel_remote != nullptr && remote.ptr == g_sentinel_remote)) {
        return FillStringFromOeminfo(id, outStr);
    }
    RealOeminfoReadReusedFn real_read = g_orig_oeminfo_read_reused
        ? g_orig_oeminfo_read_reused
        : (RealOeminfoReadReusedFn)dlsym(RTLD_NEXT, kSymOeminfoReadReused);
    return (real_read && !IsInSelf((void *)real_read)) ? real_read(id, subId, size, outStr, remote) : -1;
}

__attribute__((visibility("default")))
int32_t HookOeminfoReadReused(int32_t id, int32_t subId, uint32_t size, void *outStr, RawSptr remote)
    asm("_ZN4OHOS3HDI7Factory4V1_021FactoryInterfaceProxy18OeminfoReadReused_EiijRNSt3__h12basic_stringIcNS4_11char_traitsIcEENS4_9allocatorIcEEEENS_4sptrINS_13IRemoteObjectEEE");

int32_t HookOeminfoReadReused(int32_t id, int32_t subId, uint32_t size, void *outStr, RawSptr remote) {
    return HookOeminfoReadReusedImpl(id, subId, size, outStr, remote);
}

static void PatchGotSlot(void **slot, void *replacement, void **save_orig) {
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
    if (save_orig && *save_orig == nullptr && !IsInSelf(*slot)) {
        *save_orig = *slot;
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

static int PatchDsoGot(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    if (!info->dlpi_name || strstr(info->dlpi_name, "libupdate_pki_compat") != nullptr) {
        return 0;
    }

    const Elf64_Dyn *dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) {
            dyn = (const Elf64_Dyn *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
            break;
        }
    }
    if (!dyn) {
        return 0;
    }

    const Elf64_Sym *symtab = nullptr;
    const char *strtab = nullptr;
    const Elf64_Rela *jmprel = nullptr;
    size_t jmprel_sz = 0;
    const Elf64_Rela *rela = nullptr;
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
            void **slot = (void **)(info->dlpi_addr + tables[t][i].r_offset);

            if (strcmp(name, "GetSerial") == 0 || strcmp(name, "OemSerial") == 0) {
                PatchGotSlot(slot, (void *)&HookGetSerialImpl, (void **)&g_orig_get_serial);
            } else if (strcmp(name, kSymFactoryGet) == 0) {
                PatchGotSlot(slot, (void *)&HookFactoryGetImpl, (void **)&g_orig_factory_get);
            } else if (strcmp(name, kSymOeminfoRead) == 0) {
                PatchGotSlot(slot, (void *)&HookOeminfoReadImpl, (void **)&g_orig_oeminfo_read);
            } else if (strcmp(name, kSymOeminfoReadReused) == 0) {
                PatchGotSlot(slot, (void *)&HookOeminfoReadReusedImpl, (void **)&g_orig_oeminfo_read_reused);
            }
        }
    }
    return 0;
}

static void EnsureGotPatched(void) {
    dl_iterate_phdr(PatchDsoGot, nullptr);
}

__attribute__((constructor))
static void InitPkiCompat(void) {
    EnsureGotPatched();
}
