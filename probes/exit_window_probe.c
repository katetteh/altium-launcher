/* exit_window_probe.exe [seconds] [closers] [movers] [churners] [collectors] [hold]
 *
 * Tries to provoke the freeze seen in Altium Designer on 31 Dec: threads waiting for good for
 * ntdll's loader lock ("loader_section ... wait timed out"), held by a thread that never lets
 * it go. The idea tested here: a thread that exits with a window still open closes it from
 * inside LdrShutdownThread, with the loader lock held, and on the Mac closing a window waits
 * for the main thread of the process. If that in turn waits for a thread that needs the
 * loader lock, nothing moves again.
 *
 *   closers     each starts a thread that opens a window, answers its messages for a moment
 *               and exits without closing it; then the next one
 *   movers      each keeps one window and shows, moves, resizes, paints and hides it, which
 *               keeps the Mac's main thread busy
 *   churners    each starts and ends an empty thread and loads and frees a DLL, over and
 *               over: both need the loader lock
 *   collectors  each suspends the closers' threads for a moment, flushes the write buffers
 *               and lets them go on, as the .NET garbage collector does (default 0)
 *   hold        seconds to stay frozen after saying so, for "sample" (default 0)
 *
 * Prints one line a second and at the end
 *   EXIT WINDOW OK: N windows closed by exiting threads, M thread starts, L DLL loads in S s
 * or, when one kind of work has not moved for 15 s,
 *   EXIT WINDOW FROZEN: <which> after ...
 * with the thread that holds the loader lock and what it was doing. It ends itself either way.
 *
 * "selfcheck" as the first argument blocks the loader lock on purpose, to see that a freeze
 * is noticed.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_EACH 32
#define QUIET_LIMIT 15

static volatile LONG closed, started, loaded, moved, stop, block_lock;

/* What each short-lived thread is doing, to name the one that holds the lock. */
struct slot { volatile LONG tid; const char * volatile doing; HANDLE volatile thread; };
static struct slot closer_slots[MAX_EACH], churner_slots[MAX_EACH], mover_slots[MAX_EACH];
static int nclosers, nmovers, nchurners;
static CRITICAL_SECTION handles;  /* a collector must not use a handle that is being closed */

static LRESULT CALLBACK wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_PAINT)
    {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(hwnd, &ps);
        FillRect(dc, &ps.rcPaint, (HBRUSH)(ULONG_PTR)(COLOR_HIGHLIGHT + 1));
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

static HWND open_window(int x, int y)
{
    /* never takes the keyboard: the windows come and go many times a second */
    return CreateWindowExA(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, "exit_window_probe", "probe",
                           WS_POPUP | WS_BORDER | WS_VISIBLE, x, y, 120, 80, NULL, NULL,
                           GetModuleHandleA(NULL), NULL);
}

static void answer_messages(DWORD ms)
{
    DWORD start = GetTickCount();
    MSG msg;
    do
    {
        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
        MsgWaitForMultipleObjects(0, NULL, FALSE, 1, QS_ALLINPUT);
    } while (GetTickCount() - start < ms);
}

static DWORD WINAPI window_thread(void *arg)
{
    struct slot *slot = arg;
    int n = (int)(slot - closer_slots);
    slot->tid = GetCurrentThreadId();
    slot->doing = "opening its window";
    if (!open_window(40 + (n % 8) * 130, 60 + (n / 8) * 90)) { slot->doing = "no window"; return 1; }
    slot->doing = "answering messages";
    answer_messages(rand() % 12);
    slot->doing = "exiting with its window open";
    return 0;   /* the window is closed by the system, as the thread ends */
}

static DWORD WINAPI closer(void *arg)
{
    struct slot *slot = arg;
    while (!stop)
    {
        DWORD code = 1;
        HANDLE thread;
        slot->doing = "starting";
        thread = CreateThread(NULL, 0, window_thread, slot, 0, NULL);
        if (!thread) { Sleep(10); continue; }
        EnterCriticalSection(&handles); slot->thread = thread; LeaveCriticalSection(&handles);
        WaitForSingleObject(thread, INFINITE);
        GetExitCodeThread(thread, &code);
        EnterCriticalSection(&handles); slot->thread = NULL; LeaveCriticalSection(&handles);
        CloseHandle(thread);
        if (!code) InterlockedIncrement(&closed); else Sleep(10);
    }
    return 0;
}

static DWORD WINAPI mover(void *arg)
{
    struct slot *slot = arg;
    int n = (int)(slot - mover_slots), i = 0;
    HWND hwnd;
    slot->tid = GetCurrentThreadId();
    slot->doing = "moving its window";
    hwnd = open_window(60 + n * 150, 420);
    while (!stop)
    {
        SetWindowPos(hwnd, NULL, 60 + n * 150 + i % 40, 420 + i % 30, 120 + i % 60, 80 + i % 40,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        RedrawWindow(hwnd, NULL, NULL, RDW_INVALIDATE | RDW_UPDATENOW);
        if (i % 10 == 9) ShowWindow(hwnd, SW_HIDE);
        if (i % 10 == 0) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        answer_messages(1);
        i++;
        InterlockedIncrement(&moved);
    }
    DestroyWindow(hwnd);
    return 0;
}

static DWORD WINAPI empty_thread(void *arg)
{
    return 0;
}

static DWORD WINAPI churner(void *arg)
{
    /* small, and not loaded otherwise, so each pair really loads and frees it */
    static const char * const dlls[] = { "msimg32.dll", "avicap32.dll", "wsock32.dll", "lz32.dll" };
    struct slot *slot = arg;
    int i = (int)(slot - churner_slots);
    slot->tid = GetCurrentThreadId();
    while (!stop)
    {
        HMODULE dll;
        HANDLE thread;
        slot->doing = "starting a thread";
        if ((thread = CreateThread(NULL, 0, empty_thread, NULL, 0, NULL)))
        {
            WaitForSingleObject(thread, INFINITE);
            CloseHandle(thread);
            InterlockedIncrement(&started);
        }
        slot->doing = "loading or freeing a DLL";
        if ((dll = LoadLibraryA(dlls[i++ % ARRAYSIZE(dlls)])))
        {
            FreeLibrary(dll);
            InterlockedIncrement(&loaded);
        }
        slot->doing = "between two rounds";
        Sleep(1);
    }
    return 0;
}

static DWORD WINAPI collector(void *arg)
{
    HANDLE held[MAX_EACH];
    int i;
    while (!stop)
    {
        EnterCriticalSection(&handles);
        for (i = 0; i < nclosers; i++)
        {
            held[i] = closer_slots[i].thread;
            if (held[i] && SuspendThread(held[i]) == (DWORD)-1) held[i] = NULL;
        }
        FlushProcessWriteBuffers();
        for (i = 0; i < nclosers; i++) if (held[i]) ResumeThread(held[i]);
        LeaveCriticalSection(&handles);
        Sleep(2);
    }
    return 0;
}

/* selfcheck: a thread that takes the loader lock and keeps it */
static DWORD WINAPI blocker(void *arg)
{
    LONG (WINAPI *lock)(ULONG, ULONG *, ULONG_PTR *) =
        (void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "LdrLockLoaderLock");
    ULONG_PTR cookie;
    struct slot *slot = arg;
    slot->tid = GetCurrentThreadId();
    slot->doing = "holding the lock on purpose (selfcheck)";
    Sleep(2000);
    lock(0, NULL, &cookie);
    Sleep(INFINITE);
    return 0;
}

static const char *what_does(DWORD tid)
{
    int i;
    for (i = 0; i < MAX_EACH; i++)
    {
        if (closer_slots[i].tid == (LONG)tid) return closer_slots[i].doing;
        if (churner_slots[i].tid == (LONG)tid) return churner_slots[i].doing;
        if (mover_slots[i].tid == (LONG)tid) return mover_slots[i].doing;
    }
    return "not one of the threads with a name here (an empty thread, or the system's)";
}

static DWORD lock_owner(void)
{
#ifdef _WIN64
    /* PEB.LoaderLock */
    BYTE *peb = (BYTE *)__readgsqword(0x60);
    CRITICAL_SECTION *cs = *(CRITICAL_SECTION **)(peb + 0x110);
    return cs ? (DWORD)(ULONG_PTR)cs->OwningThread : 0;
#else
#error build this for 64 bits
#endif
}

static int number(int argc, char **argv, int i, int def, int max)
{
    int n = argc > i ? atoi(argv[i]) : def;
    return n < 0 ? 0 : n > max ? max : n;
}

int main(int argc, char **argv)
{
    WNDCLASSA wc = { 0 };
    int seconds, ncollect, hold, t, i, quiet[3] = { 0 };
    LONG last[3] = { -1, -1, -1 };
    static const char * const names[3] = { "windows closed by exiting threads", "thread starts", "DLL loads" };

    if (argc > 1 && !strcmp(argv[1], "selfcheck")) { block_lock = 1; argc--; argv++; }
    seconds = number(argc, argv, 1, 60, 86400);
    nclosers = number(argc, argv, 2, 6, MAX_EACH);
    nmovers = number(argc, argv, 3, 3, MAX_EACH);
    nchurners = number(argc, argv, 4, 4, MAX_EACH - 1);  /* the last slot is selfcheck's */
    ncollect = number(argc, argv, 5, 0, 4);
    hold = number(argc, argv, 6, 0, 600);

    setvbuf(stdout, NULL, _IONBF, 0);
    InitializeCriticalSection(&handles);
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "exit_window_probe";
    if (!RegisterClassA(&wc)) { printf("EXIT WINDOW ERROR: no window class\n"); return 2; }

    for (i = 0; i < nmovers; i++) CloseHandle(CreateThread(NULL, 0, mover, &mover_slots[i], 0, NULL));
    for (i = 0; i < nclosers; i++) CloseHandle(CreateThread(NULL, 0, closer, &closer_slots[i], 0, NULL));
    for (i = 0; i < nchurners; i++) CloseHandle(CreateThread(NULL, 0, churner, &churner_slots[i], 0, NULL));
    for (i = 0; i < ncollect; i++) CloseHandle(CreateThread(NULL, 0, collector, NULL, 0, NULL));
    if (block_lock) CloseHandle(CreateThread(NULL, 0, blocker, &churner_slots[MAX_EACH - 1], 0, NULL));

    for (t = 1; t <= seconds; t++)
    {
        LONG now[3];
        Sleep(1000);
        now[0] = closed; now[1] = started; now[2] = loaded;
        printf("t=%d closed=%ld started=%ld loaded=%ld moved=%ld\n", t, now[0], now[1], now[2], moved);
        for (i = 0; i < 3; i++)
        {
            if ((i ? nchurners : nclosers) && now[i] == last[i]) quiet[i]++; else quiet[i] = 0;
            last[i] = now[i];
        }
        for (i = 0; i < 3; i++) if (quiet[i] >= QUIET_LIMIT)
        {
            DWORD owner = lock_owner();
            printf("EXIT WINDOW FROZEN: no %s for %d s, after %ld windows, %ld thread starts, %ld DLL loads\n",
                   names[i], QUIET_LIMIT, now[0], now[1], now[2]);
            if (owner) printf("loader lock held by thread %04lx: %s\n", owner, what_does(owner));
            else printf("nobody holds the loader lock: a freeze of another kind\n");
            printf("FROZEN REPORT COMPLETE\n");
            Sleep(hold * 1000);
            TerminateProcess(GetCurrentProcess(), 1);
        }
    }
    printf("EXIT WINDOW OK: %ld windows closed by exiting threads, %ld thread starts, %ld DLL loads in %d s\n",
           closed, started, loaded, seconds);
    TerminateProcess(GetCurrentProcess(), closed && started && loaded ? 0 : 2);
    return 0;
}
