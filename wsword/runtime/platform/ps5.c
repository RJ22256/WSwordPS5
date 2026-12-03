// PS5 host layer (runtime/platform.h), for the jailbroken console's homebrew titles (WSwordPS5: the PS5 payload SDK,
// prospero-clang, RADV on the console's GPU). Modelled on linux.c, with the differences the console makes:
//  - guest memory is direct memory: a title's anonymous mappings are charged to its ~1 GB flexible budget, so the
//    12.5 GB window is a reserved virtual range (ps5platform/shm.h) committed in 64 KiB units, per region
//    (plat_commit from the loader / kernel) and, like Windows, on the first touch of anything outside one
//  - no child processes, no re-exec: the game code is built on the PC (WSword Configuration's PS5 export)
//  - no terminal: stderr goes to WSword.log in the title folder (/app0, as WSword.log next to WSword.exe)
#include <SDL3/SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <time.h>
#include <unistd.h>

#include <ps5platform/exec.h>
#include <ps5platform/shm.h>

#include "../gamelib.h"
#include "../platform.h"
#include <stdbool.h>
const char *ps5_data_dir(void);   // (below: the data folder - the title folder, or /data/WSword from an ffpkg)

// ---- guest address space
// Which 64 KiB units of the window are backed (ps5_vrange_commit): a fault on one that isn't is a first touch, to
// back read/write; a fault on one that is was a protection the runtime set (the data watchpoint, runtime/dispatch.c)
// or a real crash. (ps5_vrange_commit on a backed unit only changes its protection, so it can't tell them apart.)
#define UNIT 0x10000ull
static uint64_t g_lo, g_hi;
static _Atomic uint64_t *g_backed;  // one bit per unit

static bool unit_backed(uint64_t a) {
    uint64_t u = (a - g_lo) / UNIT;
    return atomic_load_explicit(&g_backed[u >> 6], memory_order_acquire) >> (u & 63) & 1;
}

static void mark_backed(uint64_t a, uint64_t e) {
    for (uint64_t u = (a - g_lo) / UNIT, end = (e - g_lo + UNIT - 1) / UNIT; u < end; u++)
        atomic_fetch_or_explicit(&g_backed[u >> 6], 1ull << (u & 63), memory_order_release);
}

static void mark_unbacked(uint64_t a, uint64_t e) {  // (whole units only)
    for (uint64_t u = (a - g_lo + UNIT - 1) / UNIT, end = (e - g_lo) / UNIT; u < end; u++)
        atomic_fetch_and_explicit(&g_backed[u >> 6], ~(1ull << (u & 63)), memory_order_release);
}

static bool in_window(uint64_t a) { return g_backed && a >= g_lo && a < g_hi; }

static bool backing(uint64_t a, uint64_t size, int prot) {
    int r = ps5_vrange_commit((void *)(uintptr_t)a, size, prot);
    if (r) {
        fprintf(stderr, "[plat] guest memory %llx+%llx: no direct memory for it (%x)\n", (unsigned long long)a,
                (unsigned long long)size, r);
        return false;
    }
    mark_backed(a & ~(UNIT - 1), a + size);
    return true;
}

// A first touch outside the committed regions (from the crash handler): the unit read/write, as on Windows.
static bool lazy_commit(uint64_t fa) {
    if (!in_window(fa) || unit_backed(fa)) return false;
    return backing(fa & ~(UNIT - 1), UNIT, PS5_SHM_READ | PS5_SHM_WRITE);
}

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    if (ps5_vrange_reserve_at((void *)(uintptr_t)lo, hi - lo)) return false;
    g_backed = calloc((hi - lo) / UNIT / 64 + 1, sizeof *g_backed);
    if (!g_backed) { ps5_vrange_release((void *)(uintptr_t)lo, hi - lo); return false; }
    g_lo = lo, g_hi = hi;
    return true;
}

long plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, size_t max) { return -1; }  // (not tracked)
int plat_any_written(uint64_t addr, uint64_t size) { return -1; }

// Everything given back: units come back zeroed at their next commit (ps5_vrange_decommit).
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    if (ps5_vrange_decommit((void *)(uintptr_t)lo, hi - lo)) return false;
    mark_unbacked(lo, hi);
    return true;
}

void plat_commit(uint64_t addr, uint64_t size) {
    if (!size || !in_window(addr)) return;
    // only the units not yet backed: committing a backed one would reset a protection the runtime set on it
    uint64_t a = addr & ~(UNIT - 1), e = (addr + size + UNIT - 1) & ~(UNIT - 1);
    while (a < e) {
        if (unit_backed(a)) { a += UNIT; continue; }
        uint64_t run = a;
        while (run < e && !unit_backed(run)) run += UNIT;
        backing(a, run - a, PS5_SHM_READ | PS5_SHM_WRITE);
        a = run;
    }
}

void plat_decommit(uint64_t addr, uint64_t size) {
    if (!in_window(addr)) return;
    uint64_t a = (addr + UNIT - 1) & ~(UNIT - 1), e = (addr + size) & ~(UNIT - 1);  // (whole units inside the range)
    if (e > a && ps5_vrange_decommit((void *)(uintptr_t)a, e - a) == 0) mark_unbacked(a, e);
}

int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? 0 : prot == PLAT_PROT_READ ? PS5_SHM_READ : PS5_SHM_READ | PS5_SHM_WRITE;
    if (in_window(addr)) {  // backed first, whole units read/write (as Windows' commit), then the pages' protection
        plat_commit(addr, size);
        return ps5_vrange_commit((void *)(uintptr_t)addr, size, p) ? -1 : 0;
    }
    return mprotect((void *)(uintptr_t)addr, size, prot == PLAT_PROT_NONE ? PROT_NONE
                                                   : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE);
}

// ---- the game files: the title folder's extracted/, or an external drive's
// In order: the folder game-files.txt in the title folder names (its first line, a full path), the title folder's own
// extracted/, then each USB drive and extended storage drive the console has mounted, at WSword/extracted,
// PPSA99777/extracted or extracted on it. The first with the game's exefs/main is the game files.
static bool has_game(const char *dir) {
    char p[1200];
    struct stat st;
    snprintf(p, sizeof p, "%s/exefs/main", dir);
    return stat(p, &st) == 0;
}

bool ps5_find_game_files(char *out, size_t n) {
    FILE *f = fopen("game-files.txt", "r");
    if (f) {
        char line[1024] = "";
        if (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            size_t k = strlen(line);
            while (k > 1 && line[k - 1] == '/') line[--k] = 0;
            if (line[0] && has_game(line)) {
                snprintf(out, n, "%s", line);
                fprintf(stderr, "[ps5] game files: %s (game-files.txt)\n", out);
                fclose(f);
                return true;
            }
            fprintf(stderr, "[ps5] game-files.txt names %s, which has no exefs/main\n", line);
        }
        fclose(f);
    }
    if (has_game("extracted")) {
        fprintf(stderr, "[ps5] game files: the title folder's extracted\n");
        return false;  // (the default: nothing to change)
    }
    static const char *const drives[] = {"/mnt/usb0", "/mnt/usb1", "/mnt/usb2", "/mnt/usb3", "/mnt/usb4", "/mnt/usb5",
                                         "/mnt/usb6", "/mnt/usb7", "/mnt/ext0", "/mnt/ext1", "/mnt/ext2"};
    static const char *const sub[] = {"WSword/extracted", "PPSA99777/extracted", "extracted"};
    for (size_t d = 0; d < sizeof drives / sizeof *drives; d++) {
        struct stat st;
        if (stat(drives[d], &st) != 0) continue;
        for (size_t i = 0; i < sizeof sub / sizeof *sub; i++) {
            char p[600];
            snprintf(p, sizeof p, "%s/%s", drives[d], sub[i]);
            if (has_game(p)) {
                snprintf(out, n, "%s", p);
                fprintf(stderr, "[ps5] game files: %s (an external drive)\n", out);
                return true;
            }
        }
        fprintf(stderr, "[ps5] %s: no WSword/extracted, PPSA99777/extracted or extracted with the game on it\n", drives[d]);
    }
    fprintf(stderr, "[ps5] game files: none found (the title folder's extracted, or WSword/extracted on a drive)\n");
    return false;
}

// ---- guest thread stacks (runtime/kernel.c thread_start)
// 256 MB each, reserved in direct memory (a title's own thread stacks come from its small flexible budget), the top
// STACK_FIRST backed now and the rest a megabyte at a time as the thread reaches it (the crash handler: each thread
// has its own signal stack, plat_crash_handler_install).
#define STACK_FIRST (8ull << 20)
static struct { uint64_t lo, hi; } g_stacks[256];
static _Atomic int g_nstacks;

bool ps5_guest_stack(size_t size, void **base) {
    void *b = NULL;
    if (ps5_vrange_reserve(size, NULL, 0x10000, &b)) return false;
    if (ps5_vrange_commit((char *)b + size - STACK_FIRST, STACK_FIRST, PS5_SHM_READ | PS5_SHM_WRITE)) {
        ps5_vrange_release(b, size);
        return false;
    }
    int i = atomic_fetch_add(&g_nstacks, 1);
    if (i < 256) g_stacks[i].lo = (uint64_t)(uintptr_t)b, g_stacks[i].hi = (uint64_t)(uintptr_t)b + size;
    *base = b;
    return true;
}

static bool stack_grow(uint64_t fa) {
    int n = atomic_load(&g_nstacks);
    for (int i = 0; i < n && i < 256; i++)
        if (fa >= g_stacks[i].lo + 0x10000 && fa < g_stacks[i].hi) {  // (the lowest 64 KiB stays a guard)
            uint64_t a = fa & ~0xFFFFFull;
            if (a < g_stacks[i].lo + 0x10000) a = g_stacks[i].lo + 0x10000;
            return ps5_vrange_commit((void *)(uintptr_t)a, 0x100000 - (a & 0xFFFFF), PS5_SHM_READ | PS5_SHM_WRITE) == 0;
        }
    return false;
}

// The game code's memory (runtime/elfload.c): direct memory, read, write and execute (ps5platform/exec.h), placed
// anywhere outside the GPU window.
void *plat_exec_alloc(size_t bytes) {
    struct ps5_exec_request rq = {.bytes = bytes};
    struct ps5_exec_region rg;
    int r = ps5_exec_alloc(&rq, &rg);
    if (r) { fprintf(stderr, "[plat] executable memory, %zu MB: %x\n", bytes >> 20, r); return NULL; }
    return rg.base;
}

// ---- time
uint64_t plat_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

void plat_sleep_until_ns(uint64_t t) {
    for (;;) {  // (nanosleep: the kernel's own; relative, so measured again after an interruption)
        uint64_t now = plat_now_ns();
        if (now >= t) return;
        uint64_t d = t - now;
        struct timespec ts = {.tv_sec = (time_t)(d / 1000000000u), .tv_nsec = (long)(d % 1000000000u)};
        nanosleep(&ts, NULL);
    }
}

// ---- CPU placement
// The four guest cores (runtime/kernel.c: a guest thread runs game code only while it holds one) each on a physical
// core of their own - both its hardware threads - and every other thread (the recorder, the main loop, audio, RADV's
// and the shader workers) on the cores left. Left to the scheduler, the recorder or a worker shared a physical core
// with the game's main thread, whose speed sets the frame rate. A file WSword-no-pin beside the log turns it off.
int scePthreadSetaffinity(pthread_t, uint64_t);
int scePthreadGetaffinity(pthread_t, uint64_t *);
static uint64_t g_host_cpus, g_core_cpus[4];
static bool g_pin;

void plat_cpu_placement(void) {
    uint64_t all = 0;
    if (scePthreadGetaffinity(pthread_self(), &all) != 0 || !all) {
        fprintf(stderr, "[cpu] the title's CPUs unknown: the scheduler's placement\n");
        return;
    }
    int ncpu = __builtin_popcountll(all), pairs[8], np = 0;
    for (int c = 0; c < 64 && np < 8; c += 2)
        if ((all >> c & 3) == 3) pairs[np++] = c;  // (a physical core: hardware threads 2n and 2n + 1)
    char off[1100];
    snprintf(off, sizeof off, "%s/WSword-no-pin", ps5_data_dir());
    bool no = access(off, F_OK) == 0;
    if (no || np < 6) {
        fprintf(stderr, "[cpu] %d CPUs (mask %llx), %d whole cores: the scheduler's placement%s\n", ncpu,
                (unsigned long long)all, np, no ? " (WSword-no-pin)" : "");
        return;
    }
    uint64_t guest = 0;
    for (int i = 0; i < 4; i++) g_core_cpus[i] = 3ull << pairs[i], guest |= g_core_cpus[i];
    g_host_cpus = all & ~guest;
    g_pin = true;
    scePthreadSetaffinity(pthread_self(), g_host_cpus);
    fprintf(stderr, "[cpu] %d CPUs (mask %llx): guest cores 0-3 on CPUs %d-%d, %d-%d, %d-%d, %d-%d; every other thread "
            "on mask %llx\n", ncpu, (unsigned long long)all, pairs[0], pairs[0] + 1, pairs[1], pairs[1] + 1, pairs[2],
            pairs[2] + 1, pairs[3], pairs[3] + 1, (unsigned long long)g_host_cpus);
}

// (runtime/kernel.c core_acquire: a guest thread the first time it holds that core)
void ps5_pin_core(int core) {
    if (g_pin && core >= 0 && core < 4) scePthreadSetaffinity(pthread_self(), g_core_cpus[core]);
}

// Every thread the runtime starts begins on the host CPUs, whoever creates it (a guest thread creates the recorder, the
// translator, the present thread...): ps5/wsword/configure.py compiles the runtime with pthread_create named
// wsword_pthread_create, and this calls the real one (the platform layer's wrap: its thread stacks)
#undef pthread_create
int pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
typedef struct { void *(*fn)(void *); void *arg; } HostStart;
static void *host_start(void *p) {
    HostStart s = *(HostStart *)p;
    free(p);
    scePthreadSetaffinity(pthread_self(), g_host_cpus);
    return s.fn(s.arg);
}
int wsword_pthread_create(pthread_t *th, const pthread_attr_t *attr, void *(*fn)(void *), void *arg) {
    HostStart *s = g_pin ? malloc(sizeof *s) : NULL;
    if (!s) return pthread_create(th, attr, fn, arg);
    s->fn = fn, s->arg = arg;
    int r = pthread_create(th, attr, host_start, s);
    if (r) free(s);
    return r;
}

void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    struct sched_param sp = {.sched_priority = 1};
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);  // (refused quietly where a title may not)
}

// ---- process
static char g_log_path[1024];

/* (WSword PS5) The data folder: game files (extracted/), the exported game code (swgame.so), saves, settings, mods,
   amiibo pictures, the shader cache and the log. Installed as a folder (/data/homebrew/PPSA99777), the title folder
   itself, as always. Installed as an ffpkg (a UFS2 image ShadowMountPlus mounts as the title), /app0 is the image:
   read-only, and only WSword's own files - so /data/WSword. SAVAGEWIND_DATA_ROOT overrides both. */
#define PS5_DATA_DIR "/data/WSword"
#define PS5_OLD_DIR "/data/homebrew/PPSA99777"
static bool dir_writable(const char *dir) {
    char t[1100];
    snprintf(t, sizeof t, "%s/.wsword-write-test", dir);
    FILE *f = fopen(t, "wb");
    if (!f) return false;
    fclose(f);
    remove(t);
    return true;
}
static char g_data_dir[1024];
static bool g_from_image;   // the title is an image: data in PS5_DATA_DIR
const char *ps5_data_dir(void) {
    if (g_data_dir[0]) return g_data_dir;
    const char *env = getenv("SAVAGEWIND_DATA_ROOT");
    if (env && *env) snprintf(g_data_dir, sizeof g_data_dir, "%s", env);
    else if (dir_writable("/app0")) snprintf(g_data_dir, sizeof g_data_dir, "/app0");
    else {
        mkdir(PS5_DATA_DIR, 0755);
        snprintf(g_data_dir, sizeof g_data_dir, PS5_DATA_DIR);
        g_from_image = true;
    }
    return g_data_dir;
}

/* The first start from an image moves the player's data out of the old title folder into /data/WSword (renames on the
   same drive: instant, nothing copied): everything there but WSword's own files, which the image now holds. Only
   while /data/WSword has no game files and no game code yet; a name already in /data/WSword stays put. */
static void move_old_title_folder(void) {
    if (!g_from_image || strcmp(g_data_dir, PS5_DATA_DIR)) return;
    struct stat st;
    char p[1200], q[1200];
    if (stat(PS5_DATA_DIR "/extracted", &st) == 0 || stat(PS5_DATA_DIR "/swgame.so", &st) == 0) return;
    DIR *d = opendir(PS5_OLD_DIR);
    if (!d) return;
    static const char *const ours[] = {  // (the release's files: the zip's PPSA99777 folder)
        "eboot.bin", "sce_sys", "sce_module", "WSword.sym", "swgame-id.txt", "icon.png", "launcher-background.png",
        "wsword-emblem.png", "colour-luts", "licenses", "LEGAL.txt", "lsfg-vk-LICENSE.md", "FidelityFX-LICENSE.txt",
        "ChakraPetch-Bold.ttf", "ChakraPetch-OFL.txt", "FiraSans-Medium.ttf", "FiraSans-SemiBold.ttf", "FiraSans-OFL.txt",
        "Inter-Bold.otf", "Inter-Medium.otf", "Inter-OFL.txt", "NotoSansThai-Medium.ttf", "NotoSansThai-OFL.txt",
        "assets", "shaders", "WSword.log", "WSword.prev.log", "lsfg"};
    fprintf(stderr, "[paths] the first start from an image: moving your data from " PS5_OLD_DIR " to " PS5_DATA_DIR "\n");
    int moved = 0, kept = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *n = e->d_name;
        if (!strcmp(n, ".") || !strcmp(n, "..") || !strncmp(n, "app-icon-", 9) || !strcmp(n, ".wsword-write-test")) continue;
        bool skip = false;
        for (size_t i = 0; i < sizeof ours / sizeof *ours; i++) if (!strcmp(n, ours[i])) skip = true;
        if (skip) continue;
        snprintf(p, sizeof p, PS5_OLD_DIR "/%s", n);
        snprintf(q, sizeof q, PS5_DATA_DIR "/%s", n);
        if (stat(q, &st) == 0) { fprintf(stderr, "[paths]   %s: already in " PS5_DATA_DIR ", left where it is\n", n); kept++; continue; }
        if (rename(p, q) == 0) { fprintf(stderr, "[paths]   moved %s\n", n); moved++; }
        else { fprintf(stderr, "[paths]   %s: can't move (%s), left where it is\n", n, strerror(errno)); kept++; }
    }
    closedir(d);
    // your Lossless.dll from the old lsfg folder (its README is WSword's)
    if (stat(PS5_OLD_DIR "/lsfg/Lossless.dll", &st) == 0 && stat(PS5_DATA_DIR "/lsfg/Lossless.dll", &st) != 0) {
        mkdir(PS5_DATA_DIR "/lsfg", 0755);
        if (rename(PS5_OLD_DIR "/lsfg/Lossless.dll", PS5_DATA_DIR "/lsfg/Lossless.dll") == 0) { fprintf(stderr, "[paths]   moved lsfg/Lossless.dll\n"); moved++; }
    }
    fprintf(stderr, "[paths] moved %d, left %d. " PS5_OLD_DIR " now holds only an older WSword's own files: delete it, "
                    "so ShadowMountPlus doesn't also find a PPSA99777 folder\n", moved, kept);
}

static void log_to_title_folder(void) {
    snprintf(g_log_path, sizeof g_log_path, "%s/WSword.log", ps5_data_dir());
    char prev[1100];  // (the last run's log stays as WSword.prev.log)
    snprintf(prev, sizeof prev, "%.*s.prev.log", (int)strlen(g_log_path) - 4, g_log_path);
    rename(g_log_path, prev);
    if (!freopen(g_log_path, "w", stderr)) { g_log_path[0] = 0; return; }
    dup2(STDERR_FILENO, STDOUT_FILENO);
}

static void require_cpu(void) {  // (the console's Zen 2 runs the x86-64-v3 game code: kept for the message)
    const char *need = gamelib_cpu_problem();
    if (!need) return;
    fprintf(stderr, "FATAL: WSword needs %s.\n", need);
    exit(1);
}

void plat_init(void) {
    log_to_title_folder();
    fprintf(stderr, "[paths] WSword runs from %s; its data folder: %s\n", g_from_image ? "an image (ffpkg)" : "a folder", ps5_data_dir());
    move_old_title_folder();
    require_cpu();
}

bool plat_exe_path(char *buf, size_t size) {
    const char *dir = getenv("SAVAGEWIND_DATA_ROOT");
    snprintf(buf, size, "%s/eboot.bin", dir && *dir ? dir : "/app0");
    return true;
}

void plat_exec(char *const argv[]) { (void)argv; }  // (no re-exec on the console: the caller carries on / reports it)

// ---- diagnostics
// A title carries no symbol table to answer dladdr from: WSword.sym beside eboot.bin does (WSwordPS5's build writes it:
// "address kind name" per line, as linked), read once, slid by where the title was loaded (plat_symbol's own address).
static struct { uint64_t addr; char *name; } *g_syms;
static size_t g_nsyms;

static void syms_load(void) {
    static bool tried;
    if (tried) return;
    tried = true;
    char path[1100];
    const char *dir = getenv("SAVAGEWIND_DATA_ROOT");
    snprintf(path, sizeof path, "%s/WSword.sym", dir && *dir ? dir : "/app0");
    FILE *f = fopen(path, "r");
    if (!f) return;
    size_t cap = 0;
    char line[600];
    int64_t slide = 0;
    bool slid = false;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a;
        char kind, name[512];
        if (sscanf(line, "%llx %c %511[^\n]", &a, &kind, name) != 3) continue;
        if (g_nsyms == cap) {
            cap = cap ? cap * 2 : 16384;
            void *n = realloc(g_syms, cap * sizeof *g_syms);
            if (!n) break;
            g_syms = n;
        }
        if (!slid && !strcmp(name, "plat_symbol")) slide = (int64_t)(uintptr_t)plat_symbol - (int64_t)a, slid = true;
        g_syms[g_nsyms].addr = a;
        g_syms[g_nsyms++].name = strdup(name);
    }
    fclose(f);
    for (size_t i = 0; i < g_nsyms; i++) g_syms[i].addr += (uint64_t)slide;  // (sorted by address already: nm -n)
}

const char *plat_symbol(uint64_t pc, uint64_t *offset) {
    syms_load();
    size_t lo = 0, hi = g_nsyms;
    while (lo < hi) {  // the last symbol at or below pc
        size_t mid = (lo + hi) / 2;
        if (g_syms[mid].addr <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || pc - g_syms[lo - 1].addr > 0x100000) return NULL;  // (beyond the image's functions)
    if (offset) *offset = pc - g_syms[lo - 1].addr;
    return g_syms[lo - 1].name;
}

// Fatal error: a message on the console (the SDL subset shows it as a notification); the details are in the log.
void plat_fatal_notice(void) {
    if (!g_log_path[0]) return;
    fflush(stderr);
    char text[1200];
    snprintf(text, sizeof text, "WSword stopped because of an error. Details: %s", g_log_path);
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "WSword", text, NULL);
}

void plat_print_backtrace(void) {
    // Frame pointers: the runtime and the game code keep them (-fno-omit-frame-pointer in the PS5 build).
    uint64_t *fp = __builtin_frame_address(0);
    for (int i = 0; i < 64 && fp && ((uintptr_t)fp & 7) == 0; i++) {
        uint64_t pc = fp[1], off = 0;
        if (!pc) break;
        const char *s = plat_symbol(pc, &off);
        extern const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c
        if (!s) s = rt_host_fn_name(pc, &off);
        fprintf(stderr, "  #%-2d %016llx %s+%llx\n", i, (unsigned long long)pc, s ? s : "?", (unsigned long long)off);
        uint64_t *next = (uint64_t *)(uintptr_t)fp[0];
        if (next <= fp) break;
        fp = next;
    }
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = ctx;
    static volatile int depth;
    if (sig == SIGABRT && depth++ > 0) { signal(SIGABRT, SIG_DFL); abort(); }
    uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    if ((sig == SIGSEGV || sig == SIGBUS) && (lazy_commit(fa) || stack_grow(fa))) return;
    uint64_t pc = (uint64_t)uc->uc_mcontext.mc_rip, sp = (uint64_t)uc->uc_mcontext.mc_rsp, lr = 0;
    if (sig != SIGSEGV || (fa & ~0xFFFull) != (sp & ~0xFFFull)) lr = *(uint64_t *)(uintptr_t)sp;
    g_fault_is_write = (uc->uc_mcontext.mc_err & 2) != 0;  // (x86 page fault error code: bit 1 = write)
    if (rt_fault_watch(fa, pc)) return;
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

void plat_crash_handler_reclaim(void) {}

void plat_crash_handler_install(void) {
    stack_t ss = {.ss_sp = malloc(1 << 20), .ss_size = 1 << 20};
    sigaltstack(&ss, NULL);
    struct sigaction sa = {0};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

// ---- child processes: none on the console (the game code generator and compiler run on the PC)
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    (void)argv, (void)log_path, (void)append_log;
    return 0;
}
void plat_proc_kill(PlatProc p) { (void)p; }
int plat_proc_wait(PlatProc p, bool block) { (void)p, (void)block; return 255; }

// rm -rf (the title's libc has no nftw)
bool plat_remove_tree(const char *dir) {
    struct stat st;
    if (lstat(dir, &st)) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) return remove(dir) == 0;
    DIR *d = opendir(dir);
    if (!d) return false;
    bool ok = true;
    char path[1024];
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        ok &= plat_remove_tree(path);
    }
    closedir(d);
    return rmdir(dir) == 0 && ok;
}

void plat_terminate(void) { _exit(0); }

// ---- (0.3.21) The console's own keyboard: the system IME dialog (ui/osk.mm: the on-screen keyboard asks for it first;
// ours when it can't be had). Its libraries are loaded here at run time rather than linked, so a console without them
// - or that refuses them to this title - still starts WSword; their layout is the PS4's (OpenOrbis' ime_dialog.h), as
// the PS5 keeps it. The text goes both ways as UTF-16.
int sceKernelLoadStartModule(const char *path, size_t argc, const void *argv, uint32_t flags, void *opt, int *res);
int sceKernelDlsym(int handle, const char *symbol, void **addr);
int sceUserServiceGetInitialUser(int32_t *user_id);

typedef struct {
    int32_t user_id;
    int32_t type;                  // 0: any text
    uint64_t languages;            // 0: all the console offers
    int32_t enter_label;           // 0: the console's own
    int32_t input_method;          // 0
    void *filter;
    uint32_t option;
    uint32_t max_length;           // characters
    uint16_t *buffer;              // the text: in at the start, out at the end
    float x, y;                    // the panel's place in 1920 x 1080
    int32_t halign, valign;        // 1, 1: centred on (x, y)
    const uint16_t *placeholder;
    const uint16_t *title;
    int8_t reserved[16];
} ImeDialogParam;
typedef struct { int32_t end; int8_t reserved[12]; } ImeDialogResult;  // end: 0 OK, 1 cancelled, 2 aborted

static struct {
    int tried, ok;
    int (*common_init)(void);
    int (*init)(const void *param, const void *ext);
    int (*status)(void);
    int (*result)(ImeDialogResult *r);
    int (*term)(void);
    int (*abort_)(void);
    bool running;
    uint16_t buf[512], title[128];
    union { ImeDialogParam p; uint8_t pad[512]; } param;  // (room past the PS4's layout, zero)
} g_ime;

static int ime_module(const char *name) {
    static const char *const dirs[] = {"/system/common/lib/", "/system/priv/lib/", ""};
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++) {
        char path[160];
        snprintf(path, sizeof path, "%s%s", dirs[i], name);
        int res = 0, h = sceKernelLoadStartModule(path, 0, NULL, 0, NULL, &res);
        if (h >= 0) return h;
    }
    return -1;
}

static bool ime_load(void) {
    if (g_ime.tried) return g_ime.ok;
    g_ime.tried = 1;
    int hc = ime_module("libSceCommonDialog.sprx"), hi = ime_module("libSceImeDialog.sprx");
    if (hi < 0) {
        fprintf(stderr, "[ime] the console's keyboard (libSceImeDialog) couldn't be loaded: WSword's own keyboard\n");
        return false;
    }
    if (hc >= 0) sceKernelDlsym(hc, "sceCommonDialogInitialize", (void **)&g_ime.common_init);
    sceKernelDlsym(hi, "sceImeDialogInit", (void **)&g_ime.init);
    sceKernelDlsym(hi, "sceImeDialogGetStatus", (void **)&g_ime.status);
    sceKernelDlsym(hi, "sceImeDialogGetResult", (void **)&g_ime.result);
    sceKernelDlsym(hi, "sceImeDialogTerm", (void **)&g_ime.term);
    sceKernelDlsym(hi, "sceImeDialogAbort", (void **)&g_ime.abort_);
    if (!g_ime.init || !g_ime.status || !g_ime.result || !g_ime.term) {
        fprintf(stderr, "[ime] the console's keyboard is missing its functions: WSword's own keyboard\n");
        return false;
    }
    if (g_ime.common_init) {
        int r = g_ime.common_init();
        if (r < 0 && (uint32_t)r != 0x80B80002u)  // (already initialised: fine)
            fprintf(stderr, "[ime] sceCommonDialogInitialize: %#x\n", (unsigned)r);
    }
    return g_ime.ok = 1;
}

// UTF-8 to UTF-16 (the Basic Multilingual Plane; anything past it as '?'), at most n - 1 units, ended with 0
static void utf8_to_16(const char *s, uint16_t *o, size_t n) {
    size_t k = 0;
    const unsigned char *p = (const unsigned char *)s;
    while (*p && k + 1 < n) {
        uint32_t c = *p++;
        if (c >= 0xF0) { while ((*p & 0xC0) == 0x80) p++; c = '?'; }
        else if (c >= 0xE0 && (p[0] & 0xC0) == 0x80 && (p[1] & 0xC0) == 0x80) { c = ((c & 0x0F) << 12) | ((p[0] & 0x3F) << 6) | (p[1] & 0x3F); p += 2; }
        else if (c >= 0xC0 && (p[0] & 0xC0) == 0x80) { c = ((c & 0x1F) << 6) | (p[0] & 0x3F); p++; }
        else if (c >= 0x80) c = '?';
        o[k++] = (uint16_t)c;
    }
    o[k] = 0;
}

bool ps5_ime_open(const char *title, const char *text, int max_chars) {
    if (g_ime.running || !ime_load()) return g_ime.running;
    if (max_chars < 1) max_chars = 1;
    if (max_chars > (int)(sizeof g_ime.buf / 2) - 1) max_chars = (int)(sizeof g_ime.buf / 2) - 1;
    memset(&g_ime.param, 0, sizeof g_ime.param);
    utf8_to_16(text ? text : "", g_ime.buf, (size_t)max_chars + 1);
    utf8_to_16(title ? title : "", g_ime.title, sizeof g_ime.title / 2);
    int32_t user = -1;
    if (sceUserServiceGetInitialUser(&user) < 0) user = -1;
    ImeDialogParam *p = &g_ime.param.p;
    p->user_id = user, p->max_length = (uint32_t)max_chars, p->buffer = g_ime.buf;
    p->x = 960, p->y = 540, p->halign = 1, p->valign = 1;
    p->title = title && *title ? g_ime.title : NULL;
    int r = g_ime.init(p, NULL);
    if (r < 0) {
        static int told;
        if (told++ < 3) fprintf(stderr, "[ime] sceImeDialogInit: %#x - WSword's own keyboard\n", (unsigned)r);
        return false;
    }
    fprintf(stderr, "[ime] the console's keyboard is up\n");
    return g_ime.running = true;
}

// 0 still typing; 1 confirmed (out: the text, UTF-8); -1 cancelled
int ps5_ime_poll(char *out, size_t cap) {
    if (!g_ime.running) return -1;
    int st = g_ime.status();
    if (st == 1) return 0;  // (running)
    ImeDialogResult res = {.end = 1};
    if (st == 2) g_ime.result(&res);  // (finished)
    g_ime.term();
    g_ime.running = false;
    if (res.end != 0) return -1;
    size_t k = 0;
    for (const uint16_t *u = g_ime.buf; *u && k + 1 < cap; u++) {
        uint32_t c = *u;
        if (c < 0x80) out[k++] = (char)c;
        else if (c < 0x800) { if (k + 2 >= cap) break; out[k++] = (char)(0xC0 | c >> 6); out[k++] = (char)(0x80 | (c & 0x3F)); }
        else { if (k + 3 >= cap) break; out[k++] = (char)(0xE0 | c >> 12); out[k++] = (char)(0x80 | ((c >> 6) & 0x3F)); out[k++] = (char)(0x80 | (c & 0x3F)); }
    }
    if (cap) out[k] = 0;
    return 1;
}

void ps5_ime_close(void) {
    if (!g_ime.running) return;
    if (g_ime.abort_) g_ime.abort_();
    g_ime.term();
    g_ime.running = false;
}
