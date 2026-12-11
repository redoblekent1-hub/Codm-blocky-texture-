// Merged loader for "CODM Blocky Textures" (v0.34, original binary kept untouched in
// orig/libcodm_tex.so) plus a GPU/RAM spoof.
//
// Zygisk loads only one library per module, so this wrapper is that library. For the
// CODM process it (1) loads the original library from a memfd, runs its own
// zygisk_module_entry through a proxy API table and forwards pre/postAppSpecialize
// to it, and (2) optionally installs the spoof hooks (gpuspoof.txt = 1).
#include <android/dlext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "lsplt.hpp"
#include "zygisk.hpp"

#define TAG "codm_merged"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, TAG, __VA_ARGS__)

using zygisk::internal::api_table;
using zygisk::internal::module_abi;

static constexpr const char *kPkg = "com.garena.game.codm";
static constexpr unsigned GL_VENDOR_ = 0x1F00, GL_RENDERER_ = 0x1F01;
static constexpr const char *kRenderer = "Mali-G52";
static constexpr const char *kVendor = "ARM";
static constexpr long kMemKb = 6L * 1024 * 1024;  // 6 GB

// ---------------------------------------------------------------- spoof hooks
static const unsigned char *(*o_glGetString)(unsigned) = nullptr;
static void *(*o_dlsym)(void *, const char *) = nullptr;
static void *(*o_eglGetProcAddress)(const char *) = nullptr;
static FILE *(*o_fopen)(const char *, const char *) = nullptr;
static int (*o_open)(const char *, int, ...) = nullptr;
static int (*o_openat)(int, const char *, int, ...) = nullptr;
static int (*o_open_2)(const char *, int) = nullptr;
static int (*o_openat_2)(int, const char *, int) = nullptr;
static int (*o_sysinfo)(struct sysinfo *) = nullptr;
static long (*o_sysconf)(int) = nullptr;

static const unsigned char *h_glGetString(unsigned name) {
    if (name == GL_RENDERER_) return (const unsigned char *)kRenderer;
    if (name == GL_VENDOR_) return (const unsigned char *)kVendor;
    return o_glGetString ? o_glGetString(name) : nullptr;
}
static void *h_dlsym(void *h, const char *s) {
    if (s && strcmp(s, "glGetString") == 0) {
        void *real = o_dlsym(h, s);
        if (real) { if (!o_glGetString) o_glGetString = (decltype(o_glGetString))real; return (void *)h_glGetString; }
    }
    return o_dlsym(h, s);
}
static void *h_eglGetProcAddress(const char *s) {
    void *real = o_eglGetProcAddress(s);
    if (s && real && strcmp(s, "glGetString") == 0) {
        if (!o_glGetString) o_glGetString = (decltype(o_glGetString))real;
        return (void *)h_glGetString;
    }
    return real;
}

static bool is_meminfo(const char *p) { return p && strcmp(p, "/proc/meminfo") == 0; }

static int fake_meminfo_fd() {
    int real = (int)syscall(SYS_openat, AT_FDCWD, "/proc/meminfo", O_RDONLY | O_CLOEXEC, 0);
    if (real < 0) return -1;
    std::string in;
    char buf[4096];
    ssize_t n;
    while ((n = read(real, buf, sizeof buf)) > 0) in.append(buf, n);
    close(real);
    std::string out;
    size_t pos = 0;
    while (pos < in.size()) {
        size_t e = in.find('\n', pos);
        if (e == std::string::npos) e = in.size() - 1;
        std::string line = in.substr(pos, e - pos + 1);
        if (line.rfind("MemTotal:", 0) == 0) {
            char l[64];
            snprintf(l, sizeof l, "MemTotal:       %8ld kB\n", kMemKb);
            line = l;
        }
        out += line;
        pos = e + 1;
    }
    int fd = (int)syscall(SYS_memfd_create, "meminfo", 0);
    if (fd < 0) return -1;
    if (write(fd, out.data(), out.size()) != (ssize_t)out.size()) { close(fd); return -1; }
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static FILE *h_fopen(const char *path, const char *mode) {
    if (is_meminfo(path)) {
        int fd = fake_meminfo_fd();
        if (fd >= 0) {
            FILE *f = fdopen(fd, "r");
            if (f) return f;
            close(fd);
        }
    }
    return o_fopen(path, mode);
}
static int h_open(const char *path, int flags, ...) {
    mode_t m = 0;
    if (flags & (O_CREAT | O_TMPFILE)) { va_list a; va_start(a, flags); m = va_arg(a, mode_t); va_end(a); }
    if (is_meminfo(path)) { int fd = fake_meminfo_fd(); if (fd >= 0) return fd; }
    return o_open(path, flags, m);
}
static int h_openat(int dirfd, const char *path, int flags, ...) {
    mode_t m = 0;
    if (flags & (O_CREAT | O_TMPFILE)) { va_list a; va_start(a, flags); m = va_arg(a, mode_t); va_end(a); }
    if (is_meminfo(path)) { int fd = fake_meminfo_fd(); if (fd >= 0) return fd; }
    return o_openat(dirfd, path, flags, m);
}
static int h_open_2(const char *path, int flags) {
    if (is_meminfo(path)) { int fd = fake_meminfo_fd(); if (fd >= 0) return fd; }
    return o_open_2(path, flags);
}
static int h_openat_2(int dirfd, const char *path, int flags) {
    if (is_meminfo(path)) { int fd = fake_meminfo_fd(); if (fd >= 0) return fd; }
    return o_openat_2(dirfd, path, flags);
}
static int h_sysinfo(struct sysinfo *si) {
    int r = o_sysinfo(si);
    if (r == 0 && si) {
        unsigned unit = si->mem_unit ? si->mem_unit : 1;
        si->totalram = (unsigned long)(((unsigned long long)kMemKb * 1024ULL) / unit);
    }
    return r;
}
static long h_sysconf(int name) {
    if (name == _SC_PHYS_PAGES) return (long)((kMemKb * 1024L) / o_sysconf(_SC_PAGESIZE));
    return o_sysconf(name);
}

static bool spoof_enabled() {
    char p[256];
    snprintf(p, sizeof p, "/data/data/%s/files/gpuspoof.txt", kPkg);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    int c = fgetc(f);
    fclose(f);
    return c == '1';
}

static void hook_scan(std::set<std::pair<dev_t, ino_t>> &seen) {
    bool any = false;
    for (auto &m : lsplt::MapInfo::Scan()) {
        if (m.path.empty() || m.path[0] != '/' || m.offset != 0 || !(m.perms & PROT_READ)) continue;
        if (m.path.size() < 3 || m.path.compare(m.path.size() - 3, 3, ".so") != 0) continue;
        if (m.path.find("codm_merged") != std::string::npos) continue;
        if (!seen.insert({m.dev, m.inode}).second) continue;
        lsplt::RegisterHook(m.dev, m.inode, "glGetString", (void *)h_glGetString, (void **)&o_glGetString);
        lsplt::RegisterHook(m.dev, m.inode, "dlsym", (void *)h_dlsym, (void **)&o_dlsym);
        lsplt::RegisterHook(m.dev, m.inode, "eglGetProcAddress", (void *)h_eglGetProcAddress, (void **)&o_eglGetProcAddress);
        lsplt::RegisterHook(m.dev, m.inode, "fopen", (void *)h_fopen, (void **)&o_fopen);
        lsplt::RegisterHook(m.dev, m.inode, "open", (void *)h_open, (void **)&o_open);
        lsplt::RegisterHook(m.dev, m.inode, "openat", (void *)h_openat, (void **)&o_openat);
        lsplt::RegisterHook(m.dev, m.inode, "__open_2", (void *)h_open_2, (void **)&o_open_2);
        lsplt::RegisterHook(m.dev, m.inode, "__openat_2", (void *)h_openat_2, (void **)&o_openat_2);
        lsplt::RegisterHook(m.dev, m.inode, "sysinfo", (void *)h_sysinfo, (void **)&o_sysinfo);
        lsplt::RegisterHook(m.dev, m.inode, "sysconf", (void *)h_sysconf, (void **)&o_sysconf);
        any = true;
    }
    if (any) LOGI("spoof hooks committed: %d", (int)lsplt::CommitHook());
}

// The game loads its engine libraries after startup, so keep rescanning for a while.
static void spoof_thread() {
    std::set<std::pair<dev_t, ino_t>> seen;
    for (int i = 0; i < 240; i++) {  // ~2 minutes
        hook_scan(seen);
        usleep(500 * 1000);
    }
}

// ------------------------------------------------- loader for the original library
static api_table *g_real = nullptr;   // table handed to us by Zygisk
static api_table g_proxy;             // table the original library sees
static module_abi *g_old = nullptr;   // abi the original library registered
static bool g_old_tried = false;

static bool capture_register(api_table *, module_abi *abi) { g_old = abi; return true; }

static int memfd_copy_of(int dirfd, const char *rel) {
    int src = openat(dirfd, rel, O_RDONLY | O_CLOEXEC);
    if (src < 0) return -1;
    int fd = (int)syscall(SYS_memfd_create, "libcodm_tex_orig.so", 0);
    if (fd < 0) { close(src); return -1; }
    char buf[65536];
    ssize_t n;
    while ((n = read(src, buf, sizeof buf)) > 0) {
        if (write(fd, buf, n) != n) { close(src); close(fd); return -1; }
    }
    close(src);
    lseek(fd, 0, SEEK_SET);
    return fd;
}

static void load_original(JNIEnv *env) {
    if (g_old_tried) return;
    g_old_tried = true;
    int dirfd = g_real->getModuleDir(g_real->impl);
    if (dirfd < 0) { LOGI("no module dir"); return; }
    int fd = memfd_copy_of(dirfd, "orig/libcodm_tex.so");
    if (fd < 0) { LOGI("cannot read orig/libcodm_tex.so"); return; }
    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD;
    ext.library_fd = fd;
    void *h = android_dlopen_ext("libcodm_tex_orig.so", RTLD_NOW | RTLD_LOCAL, &ext);
    if (!h) { LOGI("dlopen original failed: %s", dlerror()); return; }
    using entry_t = void (*)(api_table *, JNIEnv *);
    auto entry = (entry_t)dlsym(h, "zygisk_module_entry");
    if (!entry) { LOGI("original has no zygisk_module_entry"); return; }
    g_proxy = *g_real;                    // same impl + function pointers
    g_proxy.registerModule = capture_register;
    entry(&g_proxy, env);                 // runs the original's registration + onLoad
    LOGI("original module loaded: %d", g_old != nullptr);
}

static bool is_codm(JNIEnv *env, jstring nice) {
    if (!nice) return false;
    const char *n = env->GetStringUTFChars(nice, nullptr);
    bool ok = n && strncmp(n, kPkg, strlen(kPkg)) == 0;
    if (n) env->ReleaseStringUTFChars(nice, n);
    return ok;
}

class Merged : public zygisk::ModuleBase {
public:
    void onLoad(zygisk::Api *api, JNIEnv *env) override { api_ = api; env_ = env; }

    void preAppSpecialize(zygisk::AppSpecializeArgs *args) override {
        codm_ = is_codm(env_, args->nice_name);
        if (!codm_) { api_->setOption(zygisk::DLCLOSE_MODULE_LIBRARY); return; }
        load_original(env_);
        if (g_old && g_old->preAppSpecialize) g_old->preAppSpecialize(g_old->impl, args);
    }

    void postAppSpecialize(const zygisk::AppSpecializeArgs *args) override {
        if (!codm_) return;
        if (g_old && g_old->postAppSpecialize) g_old->postAppSpecialize(g_old->impl, args);
        if (spoof_enabled()) std::thread(spoof_thread).detach();
    }

private:
    zygisk::Api *api_ = nullptr;
    JNIEnv *env_ = nullptr;
    bool codm_ = false;
};

extern "C" __attribute__((visibility("default")))
void zygisk_module_entry(api_table *table, JNIEnv *env) {
    g_real = table;
    zygisk::internal::entry_impl<Merged>(table, env);
}
