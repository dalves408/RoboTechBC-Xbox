/* rbx_log.c - the run log, and what a player's problem report needs, at no cost while the game plays.
 *
 *   writer      stderr goes into a 1 MB pipe; a thread of its own moves it into logs\run_<date>_<time>.log. The game's
 *               threads only copy a line into the pipe: no disk write, no file-system filter (antivirus) and no file
 *               growth ever runs on them. The Windows user name is replaced by %USERPROFILE% / %USERNAME% on the way,
 *               so a log can go on a public issue. Past 64 MB only reports and errors are kept.
 *   flush       a crash (main.c) waits up to 2 s for the pipe to empty before the process dies. Closing the window
 *               (TerminateProcess) calls rbx_log_exit first. Any other exit runs the TLS callback below, which moves
 *               whatever is left in the pipe into the file itself, after Windows has stopped the writer thread.
 *   [FREEZE]    no new frame for 10 s while the game is in front, not paused by the F1 / Esc menu and not minimised:
 *               each thread's instruction pointer and the return addresses on its stack (with symbols when the .pdb
 *               is beside the exe), the guest call chain of the game's own thread, and the settings in use. Again at
 *               30 s, and a line when frames move again. A thread is suspended only to copy its registers and the
 *               top of its stack, and is running again before anything is printed.
 *   [PERF]      a line in a minute that had a frame later than 100 ms: frames, rate, frames over 50 / 100 / 250 ms
 *               and the worst gap. A smooth minute writes nothing. [PERF] session at exit: the same for the whole run.
 *   [LEVEL]     the level file (gcLevel\*.lvl) each time the game loads a different one.
 *
 * The freeze thread wakes once a second and reads two counters. Nothing here runs per frame except the three
 * comparisons in rbx_d3d11.c that count late frames. RECOMP_FREEZE_REPORT=0 turns the freeze thread off. */
#include <windows.h>
#include <dbghelp.h>
#include <io.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tlhelp32.h>
#include "rbx_log.h"

extern uint32_t rbx_gpu_flips(void);                     /* rbx_d3d11.c */
extern int rbx_settings_menu_open(void);                 /* rbx_settings.c */
extern void rbx_settings_log(const char *why);           /* rbx_settings.c */
extern HWND xbox_fb_window(void);
extern ptrdiff_t g_xbox_mem_offset;
extern uint32_t g_xbox_code_lo, g_xbox_code_hi;

#define LOG_CAP (64ull << 20)

static HANDLE s_file = INVALID_HANDLE_VALUE;
static HANDLE s_rd;                         /* the pipe's read end: the writer thread, or the exit drain */
static volatile LONG s_busy, s_done;        /* the writer holds bytes / chunks written so far */
static unsigned long long s_bytes;
static int s_capped;
static char s_profile[MAX_PATH], s_user[128];
static size_t s_profile_len, s_user_len;

/* ---- the writer ------------------------------------------------------------------------------------------------- */

static int important(const char *s, size_t n)
{
    static const char *const keys[] = { "[CRASH]", "[FREEZE]", "[BUILD]", "[VIDEO]", "[PERF]", "ERROR", "[LOG]" };
    size_t i, k, m;
    for (i = 0; i < sizeof keys / sizeof keys[0]; i++)
        for (m = strlen(keys[i]), k = 0; k + m <= n; k++)
            if (!memcmp(s + k, keys[i], m)) return 1;
    return 0;
}

/* %USERPROFILE% for the profile folder, %USERNAME% for the name between path separators. */
static size_t scrub(const char *in, size_t n, char *out, size_t cap)
{
    size_t i = 0, o = 0;
    while (i < n && o + 16 < cap) {
        if (s_profile_len && i + s_profile_len <= n && !_strnicmp(in + i, s_profile, s_profile_len)) {
            memcpy(out + o, "%USERPROFILE%", 13); o += 13; i += s_profile_len; continue;
        }
        if (s_user_len && (in[i] == '\\' || in[i] == '/') && i + 1 + s_user_len < n &&
            !_strnicmp(in + i + 1, s_user, s_user_len) &&
            (in[i + 1 + s_user_len] == '\\' || in[i + 1 + s_user_len] == '/')) {
            out[o++] = in[i];
            memcpy(out + o, "%USERNAME%", 10); o += 10; i += 1 + s_user_len; continue;
        }
        out[o++] = in[i++];
    }
    while (i < n && o < cap) out[o++] = in[i++];      /* out of room: the rest as it is */
    return o;
}

/* One or more whole lines (or what is left at the end): scrubbed, capped, into the file. */
static void emit(const char *buf, size_t n)
{
    static char clean[2 * (8192 + 65536) + 64];
    DWORD w;
    size_t m;
    if (s_file == INVALID_HANDLE_VALUE || !n) return;
    m = scrub(buf, n, clean, sizeof clean);
    if (s_bytes > LOG_CAP && !important(clean, m)) {
        if (!s_capped) {
            static const char note[] = "[LOG] this log reached 64 MB: from here on only reports and errors are kept\r\n";
            s_capped = 1;
            WriteFile(s_file, note, sizeof note - 1, &w, NULL);
        }
        return;
    }
    if (WriteFile(s_file, clean, (DWORD)m, &w, NULL))
        s_bytes += w;
}

/* A line can arrive in several reads (one fprintf per part), and a path cut in two would slip past the scrub: the
 * bytes after the last line end wait for the next read. rbx_log_flush and the exit drain write what still waits. */
static CRITICAL_SECTION s_cs;
static char s_pend[8192], s_join[8192 + 65536];
static size_t s_pend_n;

static void pend_flush(void)
{
    emit(s_pend, s_pend_n);
    s_pend_n = 0;
}

static void take(const char *buf, size_t n)
{
    size_t last = n, tail;
    while (last && buf[last - 1] != '\n') last--;
    if (!last) {                                    /* no line end yet */
        if (s_pend_n + n <= sizeof s_pend) { memcpy(s_pend + s_pend_n, buf, n); s_pend_n += n; return; }
        pend_flush();
        emit(buf, n);
        return;
    }
    if (s_pend_n) {
        memcpy(s_join, s_pend, s_pend_n);
        memcpy(s_join + s_pend_n, buf, last);
        emit(s_join, s_pend_n + last);
        s_pend_n = 0;
    } else {
        emit(buf, last);
    }
    tail = n - last;
    if (tail <= sizeof s_pend) { memcpy(s_pend, buf + last, tail); s_pend_n = tail; }
    else emit(buf + last, tail);
}

static DWORD WINAPI writer_thread(LPVOID unused)
{
    static char buf[65536];
    (void)unused;
    for (;;) {
        DWORD got = 0;
        InterlockedExchange(&s_busy, 0);
        if (!ReadFile(s_rd, buf, sizeof buf, &got, NULL) || !got)
            return 0;
        InterlockedExchange(&s_busy, 1);
        EnterCriticalSection(&s_cs);
        take(buf, got);
        LeaveCriticalSection(&s_cs);
        InterlockedIncrement(&s_done);
    }
}

static DWORD pipe_bytes(void)
{
    DWORD avail = 0;
    return PeekNamedPipe(s_rd, NULL, 0, NULL, &avail, NULL) ? avail : 0;
}

void rbx_log_flush(unsigned ms)
{
    ULONGLONG until = GetTickCount64() + ms;
    if (s_file == INVALID_HANDLE_VALUE) return;
    while (GetTickCount64() < until) {
        LONG done = s_done;
        if (!pipe_bytes() && !s_busy) {
            Sleep(2);                               /* a chunk read just before the look: let it land */
            if (!pipe_bytes() && !s_busy && s_done == done) {
                EnterCriticalSection(&s_cs);
                pend_flush();                       /* a last line with no line end */
                LeaveCriticalSection(&s_cs);
                return;
            }
            continue;
        }
        Sleep(1);
    }
}

static volatile LONG s_session_logged;

/* Closing the game window ends the process with TerminateProcess (the toolkit's fb_present.c, patched in
 * patches/rbx_fbwin.cmake to call this first), which skips the exit drain below: the session line and the pipe's
 * contents go into the file here instead. */
void rbx_log_exit(const char *why)
{
    RbxLateFrames lf;
    if (s_file == INVALID_HANDLE_VALUE || InterlockedExchange(&s_session_logged, 1)) return;
    rbx_gpu_late_frames(&lf);
    if (lf.frames)
        fprintf(stderr, "[PERF] session: %u frames in %u s, %u over 50 ms, %u over 100 ms, %u over 250 ms, worst %u ms\n",
                lf.frames, lf.ms / 1000, lf.over50, lf.over100, lf.over250, lf.worst_ms);
    fprintf(stderr, "[LOG] exit (%s)\n", why ? why : "?");
    rbx_log_flush(1000);
    FlushFileBuffers(s_file);
}

/* Exit: ExitProcess has stopped every other thread, the writer too, and calls this before the process goes. Only
 * WriteFile from here: the C runtime's locks may be held by a thread that no longer exists. */
static void exit_drain(void)
{
    static char buf[65536];
    char line[256];
    RbxLateFrames lf;
    DWORD got;
    if (s_file == INVALID_HANDLE_VALUE) return;
    TryEnterCriticalSection(&s_cs);                 /* the writer is gone; if it held this, nobody will release it */
    while (pipe_bytes() && ReadFile(s_rd, buf, sizeof buf, &got, NULL) && got)
        take(buf, got);
    pend_flush();
    rbx_gpu_late_frames(&lf);
    if (lf.frames && !s_session_logged) {
        int n = wsprintfA(line, "[PERF] session: %lu frames in %lu s, %lu over 50 ms, %lu over 100 ms, %lu over 250 ms, "
                                "worst %lu ms\r\n", (unsigned long)lf.frames, (unsigned long)(lf.ms / 1000),
                          (unsigned long)lf.over50, (unsigned long)lf.over100, (unsigned long)lf.over250,
                          (unsigned long)lf.worst_ms);
        if (n > 0) emit(line, (size_t)n);
    }
    FlushFileBuffers(s_file);
}

static void NTAPI rbx_log_tls(PVOID module, DWORD reason, PVOID reserved)
{
    (void)module; (void)reserved;
    if (reason == DLL_PROCESS_DETACH)
        exit_drain();
}
#pragma comment(linker, "/INCLUDE:_tls_used")
#pragma comment(linker, "/INCLUDE:rbx_log_tls_cb")
#pragma const_seg(".CRT$XLR")
extern const PIMAGE_TLS_CALLBACK rbx_log_tls_cb;
const PIMAGE_TLS_CALLBACK rbx_log_tls_cb = rbx_log_tls;
#pragma const_seg()

int rbx_log_open(const char *path)
{
    HANDLE wr = NULL, t;
    int fd;
    if (!GetEnvironmentVariableA("USERPROFILE", s_profile, sizeof s_profile)) s_profile[0] = 0;
    if (!GetEnvironmentVariableA("USERNAME", s_user, sizeof s_user)) s_user[0] = 0;
    s_profile_len = strlen(s_profile);
    s_user_len = strlen(s_user);
    if (s_profile_len < 4) s_profile_len = 0;      /* never blank out something as short as "C:\" */
    if (s_user_len < 2) s_user_len = 0;

    InitializeCriticalSection(&s_cs);
    s_file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_ALWAYS,
                         FILE_ATTRIBUTE_NORMAL, NULL);
    if (s_file == INVALID_HANDLE_VALUE) return 0;
    if (!CreatePipe(&s_rd, &wr, NULL, 1u << 20)) goto fail;
    t = CreateThread(NULL, 64 * 1024, writer_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!t) goto fail;
    CloseHandle(t);
    /* A GUI program can start with no stream behind stderr: give it one (NUL), then put the pipe under it. */
    if (!freopen("NUL", "w", stderr)) goto fail;
    fd = _open_osfhandle((intptr_t)wr, _O_WRONLY | _O_TEXT);
    if (fd < 0) goto fail;
    wr = NULL;                                      /* fd owns it now */
    if (_dup2(fd, _fileno(stderr)) != 0) { _close(fd); goto fail_late; }
    _close(fd);
    setvbuf(stderr, NULL, _IONBF, 0);
    SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
    return 1;
fail:
    if (wr) CloseHandle(wr);
fail_late:
    /* The pipe did not come up: write the file directly, as before. */
    if (s_rd) { CloseHandle(s_rd); s_rd = NULL; }
    CloseHandle(s_file);
    s_file = INVALID_HANDLE_VALUE;
    if (freopen(path, "w", stderr)) {
        setvbuf(stderr, NULL, _IONBF, 0);
        SetStdHandle(STD_ERROR_HANDLE, (HANDLE)_get_osfhandle(_fileno(stderr)));
        return 1;
    }
    return 0;
}

/* ---- [LEVEL] ---------------------------------------------------------------------------------------------------- */

void rbx_log_file_opened(const wchar_t *path)
{
    static wchar_t last[64];
    const wchar_t *at, *name;
    size_t n;
    if (!path || !(at = wcsstr(path, L"\\gcLevel\\"))) return;
    name = at + 9;
    n = wcslen(name);
    if (n < 5 || n >= 64 || _wcsicmp(name + n - 4, L".lvl") || !wcscmp(last, name)) return;
    wcscpy_s(last, 64, name);
    fprintf(stderr, "[LEVEL] %ls\n", name);
}

/* ---- [FREEZE] and [PERF] ---------------------------------------------------------------------------------------- */

typedef HRESULT (WINAPI *GetThreadDescriptionFn)(HANDLE, PWSTR *);

typedef struct {
    DWORD tid;
    DWORD64 rip;
    uint32_t guest_esp;
    unsigned nret;
    DWORD64 ret[12];
    char name[48];
} ThreadShot;

static DWORD s_guest_tid;
static volatile uint32_t *s_guest_esp;
static uintptr_t s_img_lo, s_img_hi;

static void print_addr(const char *prefix, DWORD64 a)
{
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
    DWORD64 disp = 0;
    memset(buf, 0, sizeof buf);
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    if (a >= s_img_lo && a < s_img_hi && SymFromAddr(GetCurrentProcess(), a, &disp, sym))
        fprintf(stderr, "%s%s+0x%llX\n", prefix, sym->Name, (unsigned long long)disp);
    else if (a >= s_img_lo && a < s_img_hi)
        fprintf(stderr, "%sexe+0x%llX\n", prefix, (unsigned long long)(a - s_img_lo));
    else {
        HMODULE m = NULL;
        char mod[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(uintptr_t)a, &m) && m) {
            char *slash;
            GetModuleFileNameA(m, mod, sizeof mod);
            slash = strrchr(mod, '\\');
            if (slash) memmove(mod, slash + 1, strlen(slash));
        }
        fprintf(stderr, "%s%s+0x%llX\n", prefix, mod, (unsigned long long)(a - (uintptr_t)m));
    }
}

/* Registers and the top of the stack while the thread is stopped; nothing that can take a lock in between. */
static int shoot(DWORD tid, ThreadShot *out)
{
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION, FALSE, tid);
    static uint64_t stack[512];
    CONTEXT ctx;
    MEMORY_BASIC_INFORMATION mbi;
    size_t n = 0, i;
    if (!h) return 0;
    memset(out, 0, sizeof *out);
    out->tid = tid;
    if (SuspendThread(h) == (DWORD)-1) { CloseHandle(h); return 0; }
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (GetThreadContext(h, &ctx)) {
        out->rip = ctx.Rip;
        if (!(ctx.Rsp & 7) && VirtualQuery((LPCVOID)(uintptr_t)ctx.Rsp, &mbi, sizeof mbi) &&
            mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READWRITE | PAGE_READONLY))) {
            uintptr_t end = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            n = (end - (uintptr_t)ctx.Rsp) / 8;
            if (n > 512) n = 512;
            memcpy(stack, (const void *)(uintptr_t)ctx.Rsp, n * 8);
        }
    }
    if (tid == s_guest_tid && s_guest_esp) out->guest_esp = *s_guest_esp;
    ResumeThread(h);
    for (i = 0; i < n && out->nret < 12; i++)
        if (stack[i] >= s_img_lo && stack[i] < s_img_hi)
            out->ret[out->nret++] = stack[i];
    {
        static GetThreadDescriptionFn get_desc;
        static int looked;
        PWSTR desc = NULL;
        if (!looked) {
            looked = 1;
            get_desc = (GetThreadDescriptionFn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"),
                                                                      "GetThreadDescription");
        }
        if (get_desc && SUCCEEDED(get_desc(h, &desc)) && desc) {
            WideCharToMultiByte(CP_UTF8, 0, desc, -1, out->name, sizeof out->name, NULL, NULL);
            LocalFree(desc);
        }
    }
    CloseHandle(h);
    return 1;
}

static void freeze_report(unsigned secs, uint32_t frame)
{
    static DWORD tids[96];
    static ThreadShot shot;
    unsigned n = 0, i, k;
    DWORD self = GetCurrentThreadId(), pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    fprintf(stderr, "[FREEZE] no new frame for %u s (frame %u)\n", secs, (unsigned)frame);
    if (snap != INVALID_HANDLE_VALUE) {
        THREADENTRY32 te;
        te.dwSize = sizeof te;
        if (Thread32First(snap, &te))
            do {
                if (te.th32OwnerProcessID == pid && te.th32ThreadID != self && n < 96) tids[n++] = te.th32ThreadID;
                te.dwSize = sizeof te;
            } while (Thread32Next(snap, &te));
        CloseHandle(snap);
    }
    for (i = 0; i < n; i++) {
        if (!shoot(tids[i], &shot)) continue;
        fprintf(stderr, "[FREEZE] thread %lu%s%s%s\n", (unsigned long)shot.tid, shot.tid == s_guest_tid ? " (game)" : "",
                shot.name[0] ? " " : "", shot.name);
        print_addr("    at ", shot.rip);
        for (k = 0; k < shot.nret; k++)
            print_addr("    ret ", shot.ret[k]);
        if (shot.tid == s_guest_tid && shot.guest_esp && g_xbox_mem_offset) {
            const uint32_t *sp = (const uint32_t *)((uintptr_t)g_xbox_mem_offset + shot.guest_esp);
            unsigned shown = 0, j;
            fprintf(stderr, "    guest esp=0x%08X, return addresses:", shot.guest_esp);
            for (j = 0; j < 256 && shown < 16; j++)
                if (sp[j] > g_xbox_code_lo && sp[j] < g_xbox_code_hi) { fprintf(stderr, " %08X", sp[j]); shown++; }
            fprintf(stderr, "\n");
        }
    }
    rbx_settings_log("freeze");
    rbx_log_flush(1000);
}

static DWORD WINAPI freeze_thread(LPVOID unused)
{
    uint32_t last = rbx_gpu_flips();
    ULONGLONG moved = GetTickCount64(), minute = moved;
    RbxLateFrames was, now;
    int reported = 0;
    (void)unused;
    rbx_gpu_late_frames(&was);
    for (;;) {
        ULONGLONG t;
        uint32_t f;
        HWND w;
        Sleep(1000);
        t = GetTickCount64();
        f = rbx_gpu_flips();
        w = xbox_fb_window();
        if (f != last || !f || rbx_settings_menu_open() || !w || IsIconic(w) || GetForegroundWindow() != w) {
            if (reported)
                fprintf(stderr, "[FREEZE] frames again after %u s\n", (unsigned)((t - moved) / 1000));
            last = f; moved = t; reported = 0;
        } else if ((reported == 0 && t - moved >= 10000) || (reported == 1 && t - moved >= 30000)) {
            freeze_report((unsigned)((t - moved) / 1000), f);
            reported++;
        }
        if (t - minute >= 60000) {
            rbx_gpu_late_frames(&now);
            if (now.over100 != was.over100) {
                unsigned frames = now.frames - was.frames, ms = (unsigned)(t - minute);
                fprintf(stderr, "[PERF] last %u s: %u frames (%.1f FPS), %u over 50 ms, %u over 100 ms, %u over 250 ms, "
                                "worst %u ms\n", ms / 1000, frames, frames * 1000.0 / ms,
                        now.over50 - was.over50, now.over100 - was.over100, now.over250 - was.over250,
                        now.worst_recent_ms);
            }
            rbx_gpu_late_frames_reset_recent();
            rbx_gpu_late_frames(&was);
            minute = t;
        }
    }
}

void rbx_log_watch(volatile uint32_t *guest_esp)
{
    const char *e = getenv("RECOMP_FREEZE_REPORT");
    const unsigned char *image = (const unsigned char *)GetModuleHandleW(NULL);
    const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)(image + ((const IMAGE_DOS_HEADER *)image)->e_lfanew);
    HANDLE t;
    s_img_lo = (uintptr_t)image;
    s_img_hi = s_img_lo + nt->OptionalHeader.SizeOfImage;
    if ((e && e[0] == '0') || IsDebuggerPresent()) return;
    s_guest_tid = GetCurrentThreadId();
    s_guest_esp = guest_esp;
    t = CreateThread(NULL, 256 * 1024, freeze_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (t) {
        typedef HRESULT (WINAPI *SetThreadDescriptionFn)(HANDLE, PCWSTR);
        SetThreadDescriptionFn set_desc = (SetThreadDescriptionFn)(void *)GetProcAddress(
            GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription");
        if (set_desc) set_desc(t, L"rbx freeze watch");
        CloseHandle(t);
    }
}
