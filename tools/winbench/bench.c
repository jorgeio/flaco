/* bench: times FLAC encoders against each other on a folder of lossless music, on Windows.
 *
 *   bench.exe [-max N] [-reps N] [-only TEXT] "D:\Music\Some folder"
 *
 * For every track (.flac or .wav, found in the folder and below it) the source is turned into
 * work\in.wav, every line of encoders.txt is run on it as its own process, and every file an
 * encoder writes is decoded again by flac.exe and compared with the source, sample for sample.
 * Measured per run: processor time of the process (user + kernel), time on the clock, bytes
 * written, bytes of audio frames (the file without its metadata, so padding and seek tables
 * of other encoders do not count), and the processor time flac.exe takes to decode the file.
 *
 * Results go to results\winbench-*.json (rewritten after every track, so a stopped run keeps
 * what it has) and results\summary.txt. No file names and no audio go into the results: tracks
 * are numbered, with rate, bits, channels and length.
 *
 * This is a measuring tool for Windows, not part of the encoder: it uses the Win32 interface
 * and one compiler builtin (to ask the processor for AVX2). The encoder itself is src/flaco.c. */
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef BENCH_COMMIT
#define BENCH_COMMIT "unknown"
#endif
#ifndef BENCH_BUILD
#define BENCH_BUILD "unknown"
#endif

enum { MAXENC = 96, CMDLEN = 1024, LOGLEN = 2400, PATHLEN = 1024 };
enum { ST_NOT_RUN = -1, ST_OK, ST_ENC_FAILED, ST_NO_OUTPUT, ST_DEC_FAILED, ST_MISMATCH, ST_TIMEOUT };
static const char *const st_name[] = { "ok", "encoder failed", "no FLAC file written", "flac.exe cannot decode it", "decodes to other samples", "timed out" };

typedef struct {
    char name[48], tmpl[CMDLEN], prog[80], why[96], log[LOGLEN];
    wchar_t exe[PATHLEN];
    int avx2, active, fails;
} Enc;
typedef struct { int st; int64_t file_bytes, audio_bytes; double cpu_ms, wall_ms, dec_ms; } Cell;
typedef struct {
    wchar_t *path;
    int wav, done, tuned;                   /* tuned: 1 in tuned.txt, 0 not, -1 unknown (WAVE source) */
    unsigned rate, bits, ch;
    uint64_t frames, pcm_bytes;
} Track;

static Enc enc[MAXENC];
static int nenc;
static Track *trk;
static int ntrk;
static Cell *cell;                          /* ntrk * nenc */
static wchar_t flac_exe[PATHLEN];
static uint8_t (*tuned)[24];             /* per track of tuned.txt: 8 bytes of rate, channels, bits, length; 16 of MD5 */
static int ntuned;
static char cpu_name[128] = "unknown", win_build[96] = "unknown", flac_version[96] = "unknown", stamp[32];
static int reps = 1, has_avx2;

/* ---------------------------------------------------------------------------------------- */

static void say_w(const wchar_t *s)
{
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode, n;
    fflush(stdout);
    if (GetConsoleMode(h, &mode)) { WriteConsoleW(h, s, (DWORD)wcslen(s), &n, 0); return; }
    char u[PATHLEN * 3];
    int k = WideCharToMultiByte(CP_UTF8, 0, s, -1, u, sizeof u, 0, 0);
    if (k > 1) WriteFile(h, u, (DWORD)k - 1, &n, 0);
}

static void die(const char *msg) { fflush(stdout); fprintf(stderr, "\n%s\n", msg); exit(1); }

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') s++;
    size_t n = strlen(s);
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
    return s;
}

static int64_t file_size(const wchar_t *p)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p, GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return -1;
    return (int64_t)(((uint64_t)d.nFileSizeHigh << 32) | d.nFileSizeLow);
}

/* a program, looked for by its file name in a folder and below it; where a 32-bit and a 64-bit
 * copy both lie there (the flac download has both), the one whose path says 64 is taken */
static void find_in(const wchar_t *dir, const wchar_t *name, int depth, wchar_t *best, int *best64)
{
    wchar_t p[PATHLEN];
    WIN32_FIND_DATAW fd;
    if (_snwprintf(p, PATHLEN, L"%ls\\*", dir) < 0) return;
    HANDLE h = FindFirstFileW(p, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        if (_snwprintf(p, PATHLEN, L"%ls\\%ls", dir, fd.cFileName) < 0) continue;
        p[PATHLEN - 1] = 0;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (depth < 5) find_in(p, name, depth + 1, best, best64); }
        else if (!_wcsicmp(fd.cFileName, name)) {
            int is64 = wcsstr(p, L"64") != 0;
            if (!best[0] || (is64 && !*best64)) { wcscpy(best, p); *best64 = is64; }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static int find_prog(const char *name, wchar_t *out)
{
    wchar_t w[128];
    int b64 = 0;
    out[0] = 0;
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 128);
    find_in(L"bin", w, 0, out, &b64);
    if (!out[0]) find_in(L"tools", w, 0, out, &b64);
    return out[0] != 0;
}

/* one process, its output to work\log.txt. Returns its exit code, -1 if it cannot start, -2 if
 * it had to be stopped after the time limit. */
static int run(const wchar_t *cmdline, double *cpu_ms, double *wall_ms)
{
    static wchar_t buf[CMDLEN + PATHLEN];
    SECURITY_ATTRIBUTES sa = { sizeof sa, 0, TRUE };
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    LARGE_INTEGER f, t0, t1;
    DWORD code = 0;
    int r;
    wcsncpy(buf, cmdline, CMDLEN + PATHLEN - 1);
    HANDLE log = CreateFileW(L"work\\log.txt", GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, 0);
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul; si.hStdOutput = log; si.hStdError = log;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    if (!CreateProcessW(0, buf, 0, 0, TRUE, 0, 0, 0, &si, &pi)) r = -1;
    else {
        if (WaitForSingleObject(pi.hProcess, 60 * 60 * 1000) != WAIT_OBJECT_0) {
            TerminateProcess(pi.hProcess, 99);
            WaitForSingleObject(pi.hProcess, 10000);
            r = -2;
        } else {
            GetExitCodeProcess(pi.hProcess, &code);
            r = (int)code;
            if (r < 0) r = 0x7fffffff;                       /* a crash: codes such as 0xC000001D */
        }
        QueryPerformanceCounter(&t1);
        FILETIME c, e, k, u;
        if (cpu_ms) {
            *cpu_ms = 0;
            if (GetProcessTimes(pi.hProcess, &c, &e, &k, &u))
                *cpu_ms = ((((uint64_t)k.dwHighDateTime << 32) | k.dwLowDateTime) + (((uint64_t)u.dwHighDateTime << 32) | u.dwLowDateTime)) / 1e4;
        }
        if (wall_ms) *wall_ms = (double)(t1.QuadPart - t0.QuadPart) * 1e3 / (double)f.QuadPart;
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (log != INVALID_HANDLE_VALUE) CloseHandle(log);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    return r;
}

/* what the process printed: all of it if it fits, otherwise its first lines and its last ones
 * (a program that prints its usage text puts the reason at one end or the other) */
static void read_log(char *dst, size_t cap)
{
    static char all[1 << 16];
    FILE *f = _wfopen(L"work\\log.txt", L"rb");
    size_t n = f ? fread(all, 1, sizeof all, f) : 0, head = cap / 4, tail = cap - head - 16;
    if (f) fclose(f);
    if (n < cap) { memcpy(dst, all, n); dst[n] = 0; return; }
    memcpy(dst, all, head);
    memcpy(dst + head, "\n[...]\n", 7);
    memcpy(dst + head + 7, all + n - tail, tail);
    dst[head + 7 + tail] = 0;
}

/* ---------------------------------------------------------------------------------------- */

static uint32_t le(const uint8_t *p, int n) { uint32_t v = 0; for (int i = 0; i < n; i++) v |= (uint32_t)p[i] << (8 * i); return v; }

/* a WAVE file: format, and where its samples lie. 0 when it is plain PCM that can be compared. */
static int wav_open(const wchar_t *path, FILE **fp, unsigned *rate, unsigned *bits, unsigned *ch, uint64_t *bytes)
{
    uint8_t h[12], ck[8], fmt[40];
    unsigned container = 0, got = 0;
    FILE *f = _wfopen(path, L"rb");
    *fp = 0;
    if (!f) return 1;
    if (fread(h, 1, 12, f) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) { fclose(f); return 1; }
    while (fread(ck, 1, 8, f) == 8) {
        uint32_t sz = le(ck + 4, 4);
        if (!memcmp(ck, "fmt ", 4)) {
            if (sz < 16 || sz > 40 || fread(fmt, 1, sz, f) != sz) break;
            unsigned tag = le(fmt, 2);
            *ch = le(fmt + 2, 2); *rate = le(fmt + 4, 4); container = le(fmt + 14, 2); *bits = container;
            if (tag == 0xFFFE && sz >= 26) { tag = le(fmt + 24, 2); if (le(fmt + 18, 2)) *bits = le(fmt + 18, 2); }
            if (tag != 1 || !*ch || !container) break;
            got = 1;
            if (sz & 1) fgetc(f);
        } else if (!memcmp(ck, "data", 4)) {
            if (!got) break;
            int64_t at = _ftelli64(f), end;
            _fseeki64(f, 0, SEEK_END);
            end = _ftelli64(f);
            _fseeki64(f, at, SEEK_SET);
            uint64_t frame = (uint64_t)((container + 7) / 8) * *ch;
            *bytes = sz;
            if ((int64_t)*bytes > end - at) *bytes = (uint64_t)(end - at);
            *bytes -= *bytes % frame;
            *fp = f;
            return 0;
        } else if (_fseeki64(f, (int64_t)sz + (sz & 1), SEEK_CUR)) break;
    }
    fclose(f);
    return 1;
}

static int same_pcm(const wchar_t *a, const wchar_t *b)
{
    static uint8_t ba[1 << 16], bb[1 << 16];
    FILE *fa, *fb;
    unsigned ra, bia, ca, rb, bib, cb;
    uint64_t na, nb;
    int same = 0;
    if (wav_open(a, &fa, &ra, &bia, &ca, &na)) return 0;
    if (wav_open(b, &fb, &rb, &bib, &cb, &nb)) { fclose(fa); return 0; }
    if (ra == rb && bia == bib && ca == cb && na == nb) {
        same = 1;
        while (na) {
            size_t n = na < sizeof ba ? (size_t)na : sizeof ba;
            if (fread(ba, 1, n, fa) != n || fread(bb, 1, n, fb) != n || memcmp(ba, bb, n)) { same = 0; break; }
            na -= n;
        }
    }
    fclose(fa); fclose(fb);
    return same;
}

/* a FLAC file: where its audio frames start (after an ID3v2 tag, if one was put in front, and
 * the metadata blocks), and from STREAMINFO the 8 bytes of rate, channels, bits and length and
 * the 16 of the MD5 of the samples. -1 if not FLAC. */
static int64_t flac_audio_start(const wchar_t *path, uint8_t key[24])
{
    uint8_t h[10], si[34];
    int64_t at = 0;
    FILE *f = _wfopen(path, L"rb");
    if (!f) return -1;
    if (fread(h, 1, 10, f) == 10 && !memcmp(h, "ID3", 3))
        at = 10 + (((int64_t)h[6] & 127) << 21 | (h[7] & 127) << 14 | (h[8] & 127) << 7 | (h[9] & 127));
    _fseeki64(f, at, SEEK_SET);
    if (fread(h, 1, 4, f) != 4 || memcmp(h, "fLaC", 4)) { fclose(f); return -1; }
    at += 4;
    for (int first = 1;; first = 0) {
        if (fread(h, 1, 4, f) != 4) { fclose(f); return -1; }
        uint32_t len = (uint32_t)h[1] << 16 | h[2] << 8 | h[3];
        if (first) {
            if ((h[0] & 127) != 0 || len != 34 || fread(si, 1, 34, f) != 34) { fclose(f); return -1; }
            if (key) memcpy(key, si + 10, 24);
        } else if (_fseeki64(f, len, SEEK_CUR)) { fclose(f); return -1; }
        at += 4 + len;
        if (h[0] & 128) break;
    }
    fclose(f);
    return at;
}

/* ---------------------------------------------------------------------------------------- */

static void load_encoders(const char *only)
{
    char line[CMDLEN + 96];
    FILE *f = fopen("encoders.txt", "r");
    if (!f) die("encoders.txt is missing: it belongs next to bench.exe");
    while (fgets(line, sizeof line, f) && nenc < MAXENC) {
        char *s = trim(line), *eq;
        Enc *e = &enc[nenc];
        if (!*s || *s == '#' || !(eq = strchr(s, '='))) continue;
        *eq = 0;
        char *name = trim(s), *cmd = trim(eq + 1);
        memset(e, 0, sizeof *e);
        if (!strncmp(name, "[avx2]", 6)) { e->avx2 = 1; name = trim(name + 6); }
        if (!*name || !*cmd || strlen(name) >= sizeof e->name || strlen(cmd) >= sizeof e->tmpl) continue;
        if (only && !strstr(name, only)) continue;
        strcpy(e->name, name);
        strcpy(e->tmpl, cmd);
        size_t k = strcspn(cmd, " \t");
        if (k >= sizeof e->prog) k = sizeof e->prog - 1;
        memcpy(e->prog, cmd, k);
        e->active = 1;
        if (!find_prog(e->prog, e->exe)) { e->active = 0; snprintf(e->why, sizeof e->why, "%s is not in bin or tools", e->prog); }
        else if (e->avx2 && !has_avx2) { e->active = 0; snprintf(e->why, sizeof e->why, "this processor has no AVX2"); }
        nenc++;
    }
    fclose(f);
}

/* the command line of an encoder: its program by the path found, {in} and {out} filled in */
static void command(const Enc *e, wchar_t *out)
{
    char a[CMDLEN * 2];
    const char *s = e->tmpl + strlen(e->prog);
    size_t n = 0;
    while (*s && n < sizeof a - 32) {
        if (!strncmp(s, "{in}", 4)) { n += (size_t)sprintf(a + n, "work\\in.wav"); s += 4; }
        else if (!strncmp(s, "{out}", 5)) { n += (size_t)sprintf(a + n, "work\\out.flac"); s += 5; }
        else if (!strncmp(s, "{cpus}", 6)) { SYSTEM_INFO si; GetSystemInfo(&si); n += (size_t)sprintf(a + n, "%u", (unsigned)si.dwNumberOfProcessors); s += 6; }
        else a[n++] = *s++;
    }
    a[n] = 0;
    wchar_t w[CMDLEN * 2];
    MultiByteToWideChar(CP_UTF8, 0, a, -1, w, CMDLEN * 2);
    _snwprintf(out, CMDLEN + PATHLEN, L"\"%ls\"%ls", e->exe, w);
    out[CMDLEN + PATHLEN - 1] = 0;
}

static void load_tuned(void)
{
    char line[256];
    FILE *f = fopen("tuned.txt", "r");
    if (!f) return;
    while (fgets(line, sizeof line, f)) {
        char *s = trim(line);
        uint8_t m[24];
        int ok = strlen(s) >= 48;
        for (int i = 0; ok && i < 24; i++) { unsigned v; ok = sscanf(s + 2 * i, "%2x", &v) == 1; m[i] = (uint8_t)v; }
        if (!ok) continue;
        tuned = realloc(tuned, (size_t)(ntuned + 1) * sizeof *tuned);
        if (!tuned) die("out of memory");
        memcpy(tuned[ntuned++], m, 24);
    }
    fclose(f);
}

/* is this the STREAMINFO of a track the encoder was tuned on? Same rate, channels, bits and
 * length, and the same MD5 of the samples where both files carry one. */
static int is_tuned(const uint8_t *key)
{
    static const uint8_t none[16] = { 0 };
    for (int i = 0; i < ntuned; i++)
        if (!memcmp(tuned[i], key, 8) && (!memcmp(tuned[i] + 8, key + 8, 16) || !memcmp(tuned[i] + 8, none, 16) || !memcmp(key + 8, none, 16))) return 1;
    return 0;
}

static int cmp_path(const void *a, const void *b) { return _wcsicmp(((const Track *)a)->path, ((const Track *)b)->path); }

static void collect(const wchar_t *dir, int depth)
{
    WIN32_FIND_DATAW fd;
    size_t dl = wcslen(dir);
    wchar_t *p = malloc((dl + MAX_PATH + 4) * sizeof *p);
    if (!p) die("out of memory");
    _snwprintf(p, dl + MAX_PATH + 4, L"%ls\\*", dir);
    HANDLE h = FindFirstFileW(p, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            _snwprintf(p, dl + MAX_PATH + 4, L"%ls\\%ls", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { if (depth < 12 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) collect(p, depth + 1); continue; }
            size_t n = wcslen(fd.cFileName);
            int wav = n > 4 && !_wcsicmp(fd.cFileName + n - 4, L".wav");
            if (!wav && !(n > 5 && !_wcsicmp(fd.cFileName + n - 5, L".flac"))) continue;
            if ((((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow) < 65536) continue;
            trk = realloc(trk, (size_t)(ntrk + 1) * sizeof *trk);
            if (!trk) die("out of memory");
            memset(&trk[ntrk], 0, sizeof *trk);
            trk[ntrk].path = _wcsdup(p);
            trk[ntrk].wav = wav;
            trk[ntrk].tuned = -1;
            ntrk++;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    free(p);
}

static void reg_text(const wchar_t *key, const wchar_t *value, char *out, size_t cap)
{
    wchar_t w[256];
    DWORD n = sizeof w;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, 0, w, &n) != ERROR_SUCCESS) return;
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, 0, 0);
    out[cap - 1] = 0;
    memmove(out, trim(out), strlen(trim(out)) + 1);
}

/* ---------------------------------------------------------------------------------------- */

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
        else if (c == '\n') fputs("\\n", f);
        else if (c == '\r' || c == '\t') fputc(' ', f);
        else if (c < 32 || c > 126) fputc('?', f);
        else fputc(c, f);
    }
    fputc('"', f);
}

static void json_wstr(FILE *f, const wchar_t *w)
{
    char u[PATHLEN * 3];
    WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof u, 0, 0);
    json_str(f, u);
}

static void write_json(const wchar_t *path, int complete, const char *args)
{
    FILE *f = _wfopen(L"results\\part.tmp", L"w");
    if (!f) return;
    fprintf(f, "{\n \"tool\": \"flaco winbench\",\n \"commit\": \"%s\",\n \"built\": ", BENCH_COMMIT);
    json_str(f, BENCH_BUILD);
    fprintf(f, ",\n \"date\": \"%s\",\n \"complete\": %s,\n \"arguments\": ", stamp, complete ? "true" : "false");
    json_str(f, args);
    fputs(",\n \"cpu\": ", f); json_str(f, cpu_name);
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    fprintf(f, ",\n \"logical_cpus\": %u,\n \"avx2\": %s,\n \"windows\": ", (unsigned)si.dwNumberOfProcessors, has_avx2 ? "true" : "false");
    json_str(f, win_build);
    fputs(",\n \"flac\": ", f); json_str(f, flac_version);
    fputs(",\n \"flac_path\": ", f); json_wstr(f, flac_exe);
    fprintf(f, ",\n \"reps\": %d,\n \"time_note\": \"cpu_ms = user + kernel time of the process, least of the repetitions; wall_ms likewise; dec_ms = cpu time of flac.exe -d on the file\",\n", reps);
    fputs(" \"status_codes\": [", f);
    for (int i = 0; i <= ST_TIMEOUT; i++) fprintf(f, "%s\"%s\"", i ? ", " : "", st_name[i]);
    fputs("],\n \"tracks\": [\n", f);
    for (int t = 0, first = 1; t < ntrk; t++) {
        if (!trk[t].done) continue;
        fprintf(f, "%s  {\"i\": %d, \"source\": \"%s\", \"rate\": %u, \"bits\": %u, \"channels\": %u, \"frames\": %llu, \"pcm_bytes\": %llu, \"tuned\": %s}",
                first ? "" : ",\n", t + 1, trk[t].wav ? "wav" : "flac", trk[t].rate, trk[t].bits, trk[t].ch,
                (unsigned long long)trk[t].frames, (unsigned long long)trk[t].pcm_bytes,
                trk[t].tuned < 0 ? "null" : trk[t].tuned ? "true" : "false");
        first = 0;
    }
    fputs("\n ],\n \"encoders\": [\n", f);
    for (int e = 0; e < nenc; e++) {
        fputs("  {\"name\": ", f); json_str(f, enc[e].name);
        fputs(", \"command\": ", f); json_str(f, enc[e].tmpl);
        fputs(", \"program\": ", f); json_wstr(f, enc[e].exe);
        fprintf(f, ", \"ran\": %s", enc[e].active ? "true" : "false");
        if (!enc[e].active) { fputs(", \"skipped_because\": ", f); json_str(f, enc[e].why); }
        if (enc[e].fails) { fprintf(f, ", \"failures\": %d, \"first_failure_output\": ", enc[e].fails); json_str(f, enc[e].log); }
        fputs(",\n   \"columns\": [\"track\", \"status\", \"file_bytes\", \"audio_bytes\", \"cpu_ms\", \"wall_ms\", \"dec_ms\"], \"rows\": [", f);
        for (int t = 0, first = 1; enc[e].active && t < ntrk; t++) {
            const Cell *c = &cell[(size_t)t * nenc + e];
            if (!trk[t].done || c->st == ST_NOT_RUN) continue;
            fprintf(f, "%s[%d, %d, %lld, %lld, %.1f, %.1f, %.1f]", first ? "" : ", ", t + 1, c->st,
                    (long long)c->file_bytes, (long long)c->audio_bytes, c->cpu_ms, c->wall_ms, c->dec_ms);
            first = 0;
        }
        fprintf(f, "]}%s\n", e + 1 < nenc ? "," : "");
    }
    fputs(" ]\n}\n", f);
    fclose(f);
    MoveFileExW(L"results\\part.tmp", path, MOVEFILE_REPLACE_EXISTING);
}

/* totals of one encoder over the tracks where it and (if given) another one both worked */
typedef struct { int n; double bytes, pcm, cpu, wall, dec, secs; } Sum;
static Sum total(int e, int other)
{
    Sum s = { 0, 0, 0, 0, 0, 0, 0 };
    for (int t = 0; t < ntrk; t++) {
        const Cell *c = &cell[(size_t)t * nenc + e];
        if (!trk[t].done || c->st != ST_OK || (other >= 0 && cell[(size_t)t * nenc + other].st != ST_OK)) continue;
        s.n++; s.bytes += (double)c->audio_bytes; s.pcm += (double)trk[t].pcm_bytes;
        s.cpu += c->cpu_ms; s.wall += c->wall_ms; s.dec += c->dec_ms;
        s.secs += (double)trk[t].frames / trk[t].rate;
    }
    return s;
}

static int by_name(const char *name)
{
    for (int e = 0; e < nenc; e++) if (enc[e].active && !strcmp(enc[e].name, name)) return e;
    return -1;
}

static void summary(FILE *f, int ndone)
{
    fprintf(f, "flaco winbench, commit %s, %s\n%s, Windows %s, %s\n%d tracks, %d repetition%s (the least time counts)\n\n",
            BENCH_COMMIT, stamp, cpu_name, win_build, flac_version, ndone, reps, reps == 1 ? "" : "s");
    fprintf(f, "%-18s %6s %16s %8s %9s %9s %9s %9s\n", "encoder", "tracks", "audio bytes", "% of PCM", "cpu s", "x realtime", "clock s", "decode s");
    for (int e = 0; e < nenc; e++) {
        if (!enc[e].active) continue;
        Sum s = total(e, -1);
        fprintf(f, "%-18s %6d %16.0f %8.3f %9.2f %9.0f %9.2f %9.2f%s\n", enc[e].name, s.n, s.bytes, s.pcm ? 100 * s.bytes / s.pcm : 0,
                s.cpu / 1e3, s.cpu ? s.secs * 1e3 / s.cpu : 0, s.wall / 1e3, s.dec / 1e3, enc[e].fails ? "   (some failed)" : "");
    }
    int head = 0;
    static const char *const fam[] = { "ours", "ours-avx2" };
    for (int k = 0; k < 2; k++)
        for (int l = 0; l <= 10; l++) {
            char a[48], b[48];
            sprintf(a, "%s-%d", fam[k], l);
            sprintf(b, "flac-%d", l > 8 ? 8 : l);
            int ea = by_name(a), eb = by_name(b);
            if (ea < 0 || eb < 0) continue;
            Sum x = total(ea, eb), y = total(eb, ea);
            if (!x.n || !y.bytes || !y.cpu || !y.dec) continue;
            if (!head++) {
                fputs("\nOurs against flac.exe (same tracks on both sides; below 1.00 = ours takes less time)\n", f);
                fprintf(f, "%-18s %-10s %9s %12s %14s %10s\n", "ours", "flac", "size", "encode, cpu", "encode, clock", "decode");
            }
            fprintf(f, "%-18s %-10s %+8.3f%% %12.2f %14.2f %10.2f\n", a, b, 100 * (x.bytes / y.bytes - 1), x.cpu / y.cpu, y.wall ? x.wall / y.wall : 0, x.dec / y.dec);
        }
    /* on several threads: time on the clock is what they are for */
    head = 0;
    static const char *const jt[] = { "j2", "j4", "jmax" };
    for (int k = 0; k < 2; k++)
        for (int t = 0; t < 3; t++)
            for (int l = 0; l <= 10; l++) {
                char a[48], a1[48], b[48], b1[48];
                sprintf(a, "%s-%s-%d", fam[k], jt[t], l); sprintf(a1, "%s-%d", fam[k], l);
                sprintf(b, "flac-%s-%d", jt[t], l > 8 ? 8 : l); sprintf(b1, "flac-%d", l > 8 ? 8 : l);
                const int ea = by_name(a), ea1 = by_name(a1), eb = by_name(b), eb1 = by_name(b1);
                if (ea < 0) continue;
                if (!head++) {
                    SYSTEM_INFO si;
                    GetSystemInfo(&si);
                    fprintf(f, "\nOn several threads (time on the clock; jmax = %u threads here)\n", (unsigned)si.dwNumberOfProcessors);
                    fprintf(f, "%-18s %14s %16s %16s %16s\n", "ours", "time vs flac", "ours: times as", "flac: times as", "same file as");
                    fprintf(f, "%-18s %14s %16s %16s %16s\n", "", "(same threads)", "fast as on 1", "fast as on 1", "on 1 thread");
                }
                char c1[32] = "-", c2[32] = "-", c3[32] = "-";
                const char *same = "-";
                if (eb >= 0) { Sum x = total(ea, eb), y = total(eb, ea); if (x.n && y.wall) sprintf(c1, "%.2f", x.wall / y.wall); }
                if (ea1 >= 0) {
                    Sum x = total(ea, ea1), y = total(ea1, ea);
                    if (x.n && x.wall) sprintf(c2, "%.2f", y.wall / x.wall);
                    same = "yes";
                    for (int tr = 0; tr < ntrk; tr++) {
                        const Cell *p = &cell[(size_t)tr * nenc + ea], *q = &cell[(size_t)tr * nenc + ea1];
                        if (trk[tr].done && p->st == ST_OK && q->st == ST_OK && p->file_bytes != q->file_bytes) same = "NO";
                    }
                }
                if (eb >= 0 && eb1 >= 0) { Sum x = total(eb, eb1), y = total(eb1, eb); if (x.n && x.wall) sprintf(c3, "%.2f", y.wall / x.wall); }
                fprintf(f, "%-18s %14s %16s %16s %16s\n", a, c1, c2, c3, same);
            }
    for (int e = 0; e < nenc; e++)
        if (!enc[e].active) fprintf(f, "\nnot run: %s (%s)", enc[e].name, enc[e].why);
        else if (enc[e].fails) fprintf(f, "\n%s failed on %d track%s; its output: %.2000s", enc[e].name, enc[e].fails, enc[e].fails == 1 ? "" : "s", enc[e].log);
    fputc('\n', f);
}

/* ---------------------------------------------------------------------------------------- */

int wmain(int argc, wchar_t **argv)
{
    int max = 40, a = 1;
    char only_buf[64], *only = 0, args[160];
    wchar_t self[PATHLEN], cmd[CMDLEN + PATHLEN], full[PATHLEN], root[PATHLEN + 8], out_path[PATHLEN];

    setvbuf(stdout, 0, _IONBF, 0);
    GetModuleFileNameW(0, self, PATHLEN);
    wchar_t *slash = wcsrchr(self, L'\\');
    if (slash) { *slash = 0; SetCurrentDirectoryW(self); }

    for (; a < argc && argv[a][0] == L'-'; a++) {
        if (!wcscmp(argv[a], L"-max") && a + 1 < argc) max = _wtoi(argv[++a]);
        else if (!wcscmp(argv[a], L"-reps") && a + 1 < argc) reps = _wtoi(argv[++a]);
        else if (!wcscmp(argv[a], L"-only") && a + 1 < argc) { WideCharToMultiByte(CP_UTF8, 0, argv[++a], -1, only_buf, sizeof only_buf, 0, 0); only_buf[sizeof only_buf - 1] = 0; only = only_buf; }
        else { a = argc; break; }
    }
    if (argc - a != 1) {
        puts("usage: bench.exe [-max N] [-reps N] [-only TEXT] \"folder of lossless music\"\n"
             "  -max N     at most N tracks, spread evenly over the folder (default 40; 0 = all)\n"
             "  -reps N    run every encoder N times per track, the least time counts (default 1)\n"
             "  -only TEXT only the lines of encoders.txt whose name contains TEXT");
        return 2;
    }
    if (reps < 1) reps = 1;
    snprintf(args, sizeof args, "-max %d -reps %d%s%s", max, reps, only ? " -only " : "", only ? only : "");

    has_avx2 = __builtin_cpu_supports("avx2") != 0;
    reg_text(L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString", cpu_name, sizeof cpu_name);
    {
        char b[40] = "", d[40] = "", p[60] = "";
        const wchar_t *k = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
        reg_text(k, L"ProductName", p, sizeof p);
        reg_text(k, L"DisplayVersion", d, sizeof d);
        reg_text(k, L"CurrentBuildNumber", b, sizeof b);
        if (*b) snprintf(win_build, sizeof win_build, "%.20s (%.40s%s%.20s)", b, p, *d ? " " : "", d);
    }
    SYSTEMTIME st;
    GetSystemTime(&st);
    sprintf(stamp, "%04d%02d%02dT%02d%02d%02dZ", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);

    CreateDirectoryW(L"work", 0);
    CreateDirectoryW(L"results", 0);
    {   /* can this folder be written? (a zip opened without unpacking it cannot) */
        FILE *t = _wfopen(L"work\\log.txt", L"wb");
        if (!t) die("Cannot write next to bench.exe. Unpack the zip into a normal folder first.");
        fclose(t);
    }

    if (!find_prog("flac.exe", flac_exe))
        die("flac.exe was not found.\nDownload flac for Windows (1.5.0) from https://xiph.org/flac/download.html\nand unpack it into the tools folder next to bench.exe. Then run this again.");
    _snwprintf(cmd, CMDLEN + PATHLEN, L"\"%ls\" --version", flac_exe);
    if (run(cmd, 0, 0) == 0) { read_log(flac_version, sizeof flac_version); memmove(flac_version, trim(flac_version), strlen(trim(flac_version)) + 1); }

    load_encoders(only);
    load_tuned();
    int nactive = 0;
    for (int e = 0; e < nenc; e++) nactive += enc[e].active;
    printf("%s\nWindows %s, %s, AVX2 %s\n%d of %d encoder lines will run", cpu_name, win_build, flac_version, has_avx2 ? "yes" : "no", nactive, nenc);
    for (int e = 0; e < nenc; e++) if (!enc[e].active) printf("\n  not run: %s (%s)", enc[e].name, enc[e].why);
    puts("");
    if (!nactive) die("No encoder to run: see encoders.txt.");

    if (!GetFullPathNameW(argv[a], PATHLEN, full, 0)) die("Cannot read the folder name.");
    size_t fl = wcslen(full);
    while (fl > 3 && full[fl - 1] == L'\\') full[--fl] = 0;
    if (!wcsncmp(full, L"\\\\?\\", 4)) wcscpy(root, full);
    else if (!wcsncmp(full, L"\\\\", 2)) _snwprintf(root, PATHLEN + 8, L"\\\\?\\UNC\\%ls", full + 2);
    else _snwprintf(root, PATHLEN + 8, L"\\\\?\\%ls", full);
    collect(root, 0);
    if (!ntrk) die("No .flac or .wav files were found in that folder.");
    qsort(trk, (size_t)ntrk, sizeof *trk, cmp_path);
    if (max > 0 && ntrk > max) {
        int all = ntrk;
        for (int i = 0; i < max; i++) trk[i] = trk[(int)((int64_t)i * all / max)];
        ntrk = max;
        printf("%d lossless files found; %d of them, spread evenly, will be used (-max 0 uses all)\n", all, max);
    } else printf("%d lossless files found\n", ntrk);

    cell = malloc((size_t)ntrk * nenc * sizeof *cell);
    if (!cell) die("out of memory");
    for (size_t i = 0; i < (size_t)ntrk * nenc; i++) { memset(&cell[i], 0, sizeof *cell); cell[i].st = ST_NOT_RUN; }
    _snwprintf(out_path, PATHLEN, L"results\\winbench-%hs-%hs.json", BENCH_COMMIT, stamp);

    int ndone = 0;
    for (int t = 0; t < ntrk; t++) {
        Track *k = &trk[t];
        FILE *f;
        double src_ms;
        printf("[%3d/%d] ", t + 1, ntrk);
        DeleteFileW(L"work\\in.wav");
        if (k->wav) {
            if (!CopyFileW(k->path, L"work\\in.wav", FALSE)) { say_w(L"cannot read "); say_w(k->path + 4); say_w(L"\n"); continue; }
        } else {
            uint8_t key[24];
            if (!CopyFileW(k->path, L"work\\src.flac", FALSE)) { say_w(L"cannot read "); say_w(k->path + 4); say_w(L"\n"); continue; }
            if (flac_audio_start(L"work\\src.flac", key) >= 0) k->tuned = is_tuned(key);
            _snwprintf(cmd, CMDLEN + PATHLEN, L"\"%ls\" -d -s -f -o work\\in.wav work\\src.flac", flac_exe);
            if (run(cmd, &src_ms, 0) != 0) { say_w(L"flac.exe cannot decode "); say_w(k->path + 4); say_w(L"\n"); continue; }
        }
        if (wav_open(L"work\\in.wav", &f, &k->rate, &k->bits, &k->ch, &k->pcm_bytes) || !k->pcm_bytes) {
            if (f) fclose(f);
            say_w(L"not plain PCM, left out: "); say_w(k->path + 4); say_w(L"\n");
            continue;
        }
        fclose(f);
        k->frames = k->pcm_bytes / ((uint64_t)((k->bits + 7) / 8) * k->ch);
        unsigned secs = (unsigned)(k->frames / k->rate);
        printf("%u Hz %u-bit %u ch %u:%02u%s ", k->rate, k->bits, k->ch, secs / 60, secs % 60, k->tuned == 1 ? " (tuning set)" : "");
        for (int e = 0; e < nenc; e++) {
            Cell *c = &cell[(size_t)t * nenc + e];
            if (!enc[e].active) continue;
            command(&enc[e], cmd);
            c->st = ST_OK;
            for (int r = 0; r < reps && c->st == ST_OK; r++) {
                double cpu = 0, wall = 0;
                DeleteFileW(L"work\\out.flac");
                int code = run(cmd, &cpu, &wall);
                if (code == -2) c->st = ST_TIMEOUT;
                else if (code != 0) c->st = ST_ENC_FAILED;
                if (c->st != ST_OK) { if (!enc[e].fails) { read_log(enc[e].log, LOGLEN); if (code == -1) snprintf(enc[e].log, LOGLEN, "the program could not be started"); } break; }
                if (!r || cpu < c->cpu_ms) c->cpu_ms = cpu;
                if (!r || wall < c->wall_ms) c->wall_ms = wall;
            }
            if (c->st == ST_OK) {
                int64_t at = flac_audio_start(L"work\\out.flac", 0);
                c->file_bytes = file_size(L"work\\out.flac");
                if (at < 0 || c->file_bytes < at) { c->st = ST_NO_OUTPUT; if (!enc[e].fails) read_log(enc[e].log, LOGLEN); }
                else c->audio_bytes = c->file_bytes - at;
            }
            if (c->st == ST_OK) {
                wchar_t d[CMDLEN + PATHLEN];
                DeleteFileW(L"work\\dec.wav");
                _snwprintf(d, CMDLEN + PATHLEN, L"\"%ls\" -d -s -f -o work\\dec.wav work\\out.flac", flac_exe);
                if (run(d, &c->dec_ms, 0) != 0) { c->st = ST_DEC_FAILED; if (!enc[e].fails) read_log(enc[e].log, LOGLEN); }
                else if (!same_pcm(L"work\\in.wav", L"work\\dec.wav")) { c->st = ST_MISMATCH; if (!enc[e].fails) snprintf(enc[e].log, LOGLEN, "the file decodes, but not to the samples that went in"); }
            }
            if (c->st != ST_OK) enc[e].fails++;
            putchar(c->st == ST_OK ? '.' : 'x');
        }
        puts("");
        k->done = 1;
        ndone++;
        write_json(out_path, 0, args);
    }
    write_json(out_path, 1, args);
    DeleteFileW(L"work\\in.wav"); DeleteFileW(L"work\\out.flac"); DeleteFileW(L"work\\dec.wav"); DeleteFileW(L"work\\src.flac"); DeleteFileW(L"work\\log.txt");
    RemoveDirectoryW(L"work");

    puts("");
    summary(stdout, ndone);
    FILE *s = _wfopen(L"results\\summary.txt", L"w");
    if (s) { summary(s, ndone); fclose(s); }
    say_w(L"\nResults: "); say_w(self); say_w(L"\\"); say_w(out_path); say_w(L"\n");
    return 0;
}
