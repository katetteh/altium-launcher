/* flush_unload_probe [seconds per case] [folder for reports]
 *
 * A Mac program, without Wine, for the freeze of 31 Dec: under Rosetta one thread asks for
 * the registers of every thread (what Wine's NtFlushProcessWriteBuffers does, which the .NET
 * garbage collector calls) while another one unloads a library. Runs each case in a process
 * of its own and watches it from outside, since a freeze can stop the whole process.
 *
 *   work of the busy threads            what the "walker" thread does in a loop
 *   libs    dlopen + dlclose            none     nothing (a control)
 *   code    makes, runs and frees a     regs     thread_get_register_pointer_values, as Wine
 *           little machine code         patch    the same, with the counters of patches 54 and
 *   idle    sleeps                               59: the work waits for a walk that has begun,
 *                                                a walk gives way to the work
 *                                       turns    the same, under one lock
 *                                       suspend  thread_suspend + thread_resume, a stand-in
 *
 * Prints one line per case. A frozen case is sampled and ended.
 * Needs libprobe0.dylib ... libprobe3.dylib beside it (see run.sh).
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <mach-o/dyld.h>

extern char **environ;

#define WORKERS 4
#define IDLERS 20
#define QUIET_LIMIT 10

struct shared { _Atomic long work, walks, skipped, wrong; _Atomic int error; char text[200]; };
static struct shared *sh;
static char folder[1024], self[1024];
static enum { NONE, REGS, TURNS, SUSPEND, PATCH } walk;
static enum { LIBS, CODE, IDLE } work;
static pthread_mutex_t turn;
static _Atomic int fork_count, flush_count;   /* as in patch 54 */
static kern_return_t (*get_regs)(thread_t, uintptr_t *, size_t *, uintptr_t *);

static void fail(const char *what, const char *why)
{
    if (!atomic_exchange(&sh->error, 1)) snprintf(sh->text, sizeof(sh->text), "%s: %s", what, why ? why : "?");
    _exit(3);
}

static void *worker(void *arg)
{
    int n = (int)(intptr_t)arg;
    char path[1200];
    void *code = NULL;
    (void)code;
    snprintf(path, sizeof(path), "%s/libprobe%d.dylib", folder, n);
    for (unsigned i = 0;; i++)
    {
        (void)i;
        if (walk == TURNS) pthread_mutex_lock(&turn);
        if (walk == PATCH) { atomic_fetch_add(&fork_count, 1); while (atomic_load(&flush_count)) sched_yield(); }
        if (work == LIBS)
        {
            void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
            int (*f)(int);
            if (!lib) fail("dlopen", dlerror());
            if (!(f = (int (*)(int))dlsym(lib, "probe_function")) || f(1) != 2) fail("library", "wrong answer");
            if (dlclose(lib)) fail("dlclose", dlerror());
            /* only worth anything if it really goes each time */
            if (!i && dlopen(path, RTLD_NOW | RTLD_NOLOAD)) fail("dlclose", "the library stayed loaded");
        }
#ifdef __x86_64__
        else if (work == CODE)
        {
            /* each thread keeps to its own address and puts new memory there every time */
            size_t size = getpagesize();
            unsigned char *p = mmap(code, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | (code ? MAP_FIXED : 0), -1, 0);
            if (p == MAP_FAILED) fail("mmap", strerror(errno));
            code = p;
            p[0] = 0xb8; memcpy(p + 1, &i, 4); p[5] = 0xc3;   /* mov eax, i; ret */
            if (mprotect(p, size, PROT_READ | PROT_EXEC)) fail("mprotect", strerror(errno));
            if (((unsigned (*)(void))p)() != i) atomic_fetch_add(&sh->wrong, 1);
        }
#endif
        if (walk == PATCH) atomic_fetch_sub(&fork_count, 1);
        if (walk == TURNS) pthread_mutex_unlock(&turn);
        atomic_fetch_add(&sh->work, 1);
        /* gaps, in every case alike: without them some thread is always at it, and with the
         * patch's counters no walk would ever get its turn */
        if (work == LIBS) usleep(arc4random_uniform(20000));
    }
    return NULL;
}

static void *idler(void *arg) { for (;;) usleep(50000); return NULL; }

static void *walker(void *arg)
{
    thread_t me = mach_thread_self();
    for (;;)
    {
        thread_act_array_t threads;
        mach_msg_type_number_t count, i;
        if (walk == TURNS) pthread_mutex_lock(&turn);
        if (walk == PATCH)
        {
            int tries;
            for (tries = 0; tries < 80; tries++)   /* 20 ms at most */
            {
                atomic_fetch_add(&flush_count, 1);
                if (!atomic_load(&fork_count)) break;
                atomic_fetch_sub(&flush_count, 1);
                usleep(250);
            }
            /* given up: the patch returns without a walk */
            if (tries == 80) { atomic_fetch_add(&sh->skipped, 1); atomic_fetch_add(&sh->walks, 1); continue; }
        }
        if (task_threads(mach_task_self(), &threads, &count)) fail("task_threads", "error");
        for (i = 0; i < count; i++)
        {
            if (walk == SUSPEND)
            {
                /* nothing but kernel calls between the two: the thread may hold any lock */
                if (threads[i] != me && !thread_suspend(threads[i])) thread_resume(threads[i]);
            }
            else
            {
                uintptr_t regs[128], sp;
                size_t n = 128;
                get_regs(threads[i], &sp, &n, regs);
            }
            mach_port_deallocate(mach_task_self(), threads[i]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)threads, count * sizeof(threads[0]));
        if (walk == PATCH) atomic_fetch_sub(&flush_count, 1);
        if (walk == TURNS) pthread_mutex_unlock(&turn);
        atomic_fetch_add(&sh->walks, 1);
        usleep(100);
    }
    return NULL;
}

static void start(void *(*f)(void *), int n)
{
    pthread_t t;
    if (pthread_create(&t, NULL, f, (void *)(intptr_t)n)) fail("pthread_create", "error");
}

static struct shared *map_counters(const char *path, int create)
{
    void *p;
    int fd = open(path, O_RDWR | (create ? O_CREAT | O_TRUNC : 0), 0600);
    if (fd < 0 || (create && ftruncate(fd, sizeof(struct shared)))) return NULL;
    p = mmap(NULL, sizeof(struct shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    return p == MAP_FAILED ? NULL : p;
}

static int child(char **argv)   /* child <counters> <work> <walk> */
{
    pthread_mutexattr_t attr;
    int i;
    if (!(sh = map_counters(argv[2], 0))) return 3;
    work = atoi(argv[3]); walk = atoi(argv[4]);
    if (!(get_regs = dlsym(RTLD_DEFAULT, "thread_get_register_pointer_values"))) fail("dlsym", "no thread_get_register_pointer_values");
    /* strictly in turn, or the walker hardly ever gets the lock */
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_setpolicy_np(&attr, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    pthread_mutex_init(&turn, &attr);
    for (i = 0; i < IDLERS; i++) start(idler, 0);
    if (work != IDLE) for (i = 0; i < WORKERS; i++) start(worker, i);
    if (walk != NONE) start(walker, 0);
    for (;;) pause();
}

static void run_sample(pid_t pid, const char *reports, const char *name)
{
    char file[1400], number[16], *args[] = { "/usr/bin/sample", number, "3", "-file", file, NULL };
    posix_spawn_file_actions_t quiet;
    pid_t p;
    snprintf(file, sizeof(file), "%s/sample-%s.txt", reports, name);
    snprintf(number, sizeof(number), "%d", pid);
    mkdir(reports, 0755);
    posix_spawn_file_actions_init(&quiet);
    posix_spawn_file_actions_addopen(&quiet, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&quiet, 2, "/dev/null", O_WRONLY, 0);
    if (!posix_spawn(&p, args[0], &quiet, NULL, args, environ)) waitpid(p, NULL, 0);
    printf("         %s %s\n", access(file, R_OK) ? "no sample at" : "sample:", file);
}

/* 0 went on, 1 froze, 2 failed otherwise */
static int run_case(const char *name, int w, int k, int seconds, const char *reports)
{
    char counters[1200], a[8], b[8], *args[] = { self, "child", counters, a, b, NULL };
    long last_work = -1, last_walks = -1;
    int t, quiet_work = 0, quiet_walks = 0, status, result = 0;
    pid_t pid;

    snprintf(counters, sizeof(counters), "%s/counters", folder);
    snprintf(a, sizeof(a), "%d", w); snprintf(b, sizeof(b), "%d", k);
    if (!(sh = map_counters(counters, 1))) { printf("FAILED   %s: no counters\n", name); return 2; }
    if (posix_spawn(&pid, self, NULL, NULL, args, environ)) { printf("FAILED   %s: did not start\n", name); return 2; }
    for (t = 1; t <= seconds + QUIET_LIMIT; t++)
    {
        long now_work, now_walks;
        sleep(1);
        if (waitpid(pid, &status, WNOHANG) == pid)
        {
            printf("FAILED   %-14s ended by itself after %d s: %s\n", name, t,
                   atomic_load(&sh->error) ? sh->text : WIFSIGNALED(status) ? strsignal(WTERMSIG(status)) : "no reason given");
            munmap(sh, sizeof(*sh));
            return 2;
        }
        now_work = atomic_load(&sh->work); now_walks = atomic_load(&sh->walks);
        quiet_work = (w != IDLE && now_work == last_work) ? quiet_work + 1 : 0;
        quiet_walks = (k != NONE && now_walks == last_walks) ? quiet_walks + 1 : 0;
        last_work = now_work; last_walks = now_walks;
        if (quiet_work >= QUIET_LIMIT || quiet_walks >= QUIET_LIMIT)
        {
            printf("FROZEN   %-14s in second %d, after %ld rounds of work and %ld walks\n", name, t - QUIET_LIMIT, now_work, now_walks);
            run_sample(pid, reports, name);
            result = 1;
            break;
        }
        /* the time is up, and nothing is standing still at the moment */
        if (t >= seconds && !quiet_work && !quiet_walks) break;
    }
    if (!result) printf("went on  %-14s %ld rounds of work and %ld walks in %d s\n", name, last_work, last_walks, t);
    if (k == PATCH) printf("         %ld of the walks were given up after 20 ms\n", atomic_load(&sh->skipped));
    if (atomic_load(&sh->wrong)) printf("         new code gave an old answer %ld times\n", atomic_load(&sh->wrong));
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    munmap(sh, sizeof(*sh));
    return result;
}

int main(int argc, char **argv)
{
    static const struct { const char *name; int work, walk; } cases[] =
    {
        { "libs-alone",   LIBS, NONE },      /* controls */
        { "regs-alone",   IDLE, REGS },
        { "libs-regs",    LIBS, REGS },      /* the freeze */
        { "libs-patch",   LIBS, PATCH },     /* patch 59 */
#ifdef __x86_64__
        { "code-alone",   CODE, NONE },      /* does other Rosetta work clash as well? */
        { "code-regs",    CODE, REGS },
#endif
    };
    int translated = 0, seconds, only_suspect = 0;
    size_t i;
    uint32_t size = sizeof(self);
    char reports[1100], *slash;

    if (_NSGetExecutablePath(self, &size)) return 2;
    snprintf(folder, sizeof(folder), "%s", self);
    if ((slash = strrchr(folder, '/'))) *slash = 0;
    if (argc == 5 && !strcmp(argv[1], "child")) return child(argv);

    setvbuf(stdout, NULL, _IONBF, 0);
    seconds = argc > 1 ? atoi(argv[1]) : 40;
    if (seconds < 5) seconds = 5;
    snprintf(reports, sizeof(reports), "%s", argc > 2 ? argv[2] : folder);
    size_t len = sizeof(translated);
    sysctlbyname("sysctl.proc_translated", &translated, &len, NULL, 0);
#ifdef __x86_64__
    printf("Intel program, %s, up to %d s per case\n", translated ? "under Rosetta" : "NOT under Rosetta", seconds);
#else
    printf("Apple Silicon program (no Rosetta), up to %d s per case\n", seconds);
    only_suspect = 1;
#endif
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
    {
        if (only_suspect && strcmp(cases[i].name, "libs-regs")) continue;
        run_case(cases[i].name, cases[i].work, cases[i].walk, seconds, reports);
    }
    return 0;
}
