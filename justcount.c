/* JustCount - tells you the tempo of a WAV click track.
 *
 * Usage: justcount <file.wav | directory>
 *
 * Built twice: justcount.exe is a console program that prints the results,
 * and justcountw.exe (JUSTCOUNT_GUI) opens no console, shows the results in a
 * window and copies the tempo to the clipboard. Use it from Explorer's
 * "Open with" or by dropping a file onto it.
 */
#include <windows.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include "res/resource.h"

#define JUSTCOUNT_VERSION L"1.1.0"

#ifdef JUSTCOUNT_GUI
#define JUSTCOUNT_NAME L"justcountw"
#else
#define JUSTCOUNT_NAME L"justcount"
#endif

/* Click detection. A click starts where the signal first rises above
 * ONSET_LEVEL of the loudest point in the file. The next click can only start
 * once the signal has stayed below QUIET_LEVEL for QUIET_MS, so a ringing click
 * isn't counted twice. Together these cap the tempo at about 2000 BPM. */
#define ONSET_LEVEL 0.25
#define QUIET_LEVEL 0.10
#define QUIET_MS    10.0

/* Tempo sections. A gap belongs to the current section if it is within
 * SAME_TEMPO beats of a whole number of the section's beats (more than one
 * beat means missing clicks, up to MAX_MISSING + 1 beats). Otherwise the
 * tempo has changed and a new section starts. */
#define SAME_TEMPO  0.04
#define MAX_MISSING 3

/* Confidence. Clicks that wander off the steady grid by an average (RMS) of
 * JITTER_ZERO of a beat score 0%. Sections shorter than FULL_BEATS beats
 * score proportionally less: there's little evidence. */
#define JITTER_ZERO 0.025
#define FULL_BEATS  8

/* Downbeats. Accented clicks are louder or higher-pitched. A split between
 * quiet and loud clicks must be at least this big to count as accents. */
#define ACCENT_LEVEL 1.20
#define ACCENT_PITCH 1.15
#define ACCENT_MS    15.0       /* how much of each click to measure */
#define DEFAULT_PER_MEASURE 4

typedef struct {
    double bpm;
    double beats;               /* beats in the section, including missing clicks */
    double confidence;          /* 0..1 */
    int per_measure;            /* beats per measure */
    int measure_found;          /* 0: per_measure is DEFAULT_PER_MEASURE */
} Section;

typedef struct {
    wchar_t name[MAX_PATH];     /* file name, for folder listings */
    wchar_t error[256];         /* empty if the file was measured */
    Section *sections;
    size_t count;
    size_t main;                /* the section that lasts longest */
} Result;

typedef struct {
    double time;                /* in sample frames */
    double level;               /* peak loudness */
    double pitch;               /* zero crossings per frame */
} Click;

static Result *results;
static size_t result_count, result_cap;

/* ---- Reading WAV files ------------------------------------------------- */

/* Read a whole file into memory. */
static unsigned char *load_file(const wchar_t *path, size_t *len)
{
    HANDLE h;
    LARGE_INTEGER size;
    unsigned char *buf = NULL;
    DWORD total = 0, got;

    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                    FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return NULL;

    if (GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart < 0x7fffffff)
        buf = malloc((size_t)size.QuadPart);

    while (buf && total < (DWORD)size.QuadPart) {
        if (!ReadFile(h, buf + total, (DWORD)size.QuadPart - total, &got, NULL) || got == 0) {
            free(buf);
            buf = NULL;
        }
        total += got;
    }
    CloseHandle(h);
    *len = total;
    return buf;
}

static uint16_t rd16(const unsigned char *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* Decode one sample to the range -1..1. */
static double sample_value(const unsigned char *p, int is_float, int bits)
{
    if (is_float) {
        if (bits == 64) {
            double d;
            memcpy(&d, p, sizeof d);
            return d;
        } else {
            float f;
            memcpy(&f, p, sizeof f);
            return f;
        }
    }
    switch (bits) {
    case 8:  return (p[0] - 128) / 128.0;
    case 16: return (int16_t)rd16(p) / 32768.0;
    case 24: return (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24)
                    / 2147483648.0;
    default: return (int32_t)rd32(p) / 2147483648.0;
    }
}

/* Parse a WAV file into two signals: env (the loudest channel at each frame,
 * for finding clicks) and mono (the channels summed, for their pitch).
 * Returns 0 with *why set if the file can't be used. */
static int decode_wav(const unsigned char *data, size_t len, float **env, float **mono,
                      size_t *frames, unsigned *rate, const wchar_t **why)
{
    const unsigned char *fmt = NULL, *pcm = NULL;
    size_t pos = 12, pcm_len = 0, i;
    unsigned tag, channels, bits, align, c;
    int is_float;

    if (len < 12 || memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVE", 4)) {
        *why = L"not a WAV file";
        return 0;
    }
    while (pos + 8 <= len) {
        uint32_t size = rd32(data + pos + 4);
        size_t avail = len - pos - 8;
        if (size > avail)       /* truncated file or streaming size: use what's there */
            size = (uint32_t)avail;
        if (!memcmp(data + pos, "fmt ", 4) && size >= 16)
            fmt = data + pos + 8;
        else if (!memcmp(data + pos, "data", 4) && !pcm) {
            pcm = data + pos + 8;
            pcm_len = size;
        }
        pos += 8 + (size_t)size + (size & 1);
    }
    if (!fmt || !pcm) {
        *why = L"not a WAV file (missing format or data)";
        return 0;
    }

    tag = rd16(fmt);
    channels = rd16(fmt + 2);
    *rate = rd32(fmt + 4);
    align = rd16(fmt + 12);
    bits = rd16(fmt + 14);
    if (tag == 0xFFFE && rd32(fmt - 4) >= 26)   /* WAVE_FORMAT_EXTENSIBLE: real tag in SubFormat */
        tag = rd16(fmt + 24);
    is_float = tag == 3;

    if (!(tag == 1 && (bits == 8 || bits == 16 || bits == 24 || bits == 32)) &&
        !(tag == 3 && (bits == 32 || bits == 64))) {
        *why = L"unsupported WAV encoding (needs 8/16/24/32-bit PCM or 32/64-bit float)";
        return 0;
    }
    if (channels == 0 || *rate == 0 || align < channels * (bits / 8)) {
        *why = L"damaged WAV header";
        return 0;
    }

    *frames = pcm_len / align;
    *env = malloc((*frames + 1) * sizeof **env);
    *mono = malloc((*frames + 1) * sizeof **mono);
    if (!*env || !*mono) {
        free(*env);
        free(*mono);
        *why = L"out of memory";
        return 0;
    }
    for (i = 0; i < *frames; i++) {
        double loudest = 0, sum = 0;
        for (c = 0; c < channels; c++) {
            double v = sample_value(pcm + i * align + c * (bits / 8), is_float, bits);
            sum += v;
            if (fabs(v) > loudest)
                loudest = fabs(v);
        }
        (*env)[i] = (float)loudest;
        (*mono)[i] = (float)sum;
    }
    return 1;
}

/* ---- Finding clicks ---------------------------------------------------- */

/* Find the clicks and measure how loud and how high each one is. */
static size_t find_clicks(const float *env, const float *mono, size_t frames, unsigned rate,
                          Click **out)
{
    double peak = 0;
    size_t i, j, n = 0, quiet_run = 0, quiet_need = (size_t)(rate * QUIET_MS / 1000.0);
    size_t span = (size_t)(rate * ACCENT_MS / 1000.0) + 1;
    int armed = 1;
    Click *clicks;

    for (i = 0; i < frames; i++)
        if (env[i] > peak)
            peak = env[i];
    *out = NULL;
    if (peak <= 0)
        return 0;

    clicks = malloc((frames / (quiet_need ? quiet_need : 1) + 1) * sizeof *clicks);
    if (!clicks)
        return 0;

    for (i = 0; i < frames; i++) {
        if (armed && env[i] >= ONSET_LEVEL * peak) {
            /* Interpolate where the rising edge crossed the onset level. */
            double t = (double)i;
            if (i > 0 && env[i] > env[i - 1])
                t = i - 1 + (ONSET_LEVEL * peak - env[i - 1]) / (env[i] - env[i - 1]);
            clicks[n].time = t;
            clicks[n].level = 0;
            clicks[n].pitch = 0;
            n++;
            armed = 0;
            quiet_run = 0;
        } else if (!armed) {
            quiet_run = env[i] < QUIET_LEVEL * peak ? quiet_run + 1 : 0;
            if (quiet_run >= quiet_need)
                armed = 1;
        }
    }

    /* Measure the start of each click, stopping short of the next one. */
    for (i = 0; i < n; i++) {
        size_t from = (size_t)ceil(clicks[i].time), to = from + span, crossings = 0;
        if (i + 1 < n && to > (size_t)clicks[i + 1].time)
            to = (size_t)clicks[i + 1].time;
        if (to > frames)
            to = frames;
        for (j = from; j < to; j++) {
            if (env[j] > clicks[i].level)
                clicks[i].level = env[j];
            if (j > from && (mono[j] < 0) != (mono[j - 1] < 0))
                crossings++;
        }
        clicks[i].pitch = to > from + 1 ? (double)crossings / (to - from) : 0;
    }

    *out = clicks;
    return n;
}

/* ---- Tempo sections ---------------------------------------------------- */

/* Least-squares line through (beat number, click time). The slope is the
 * beat length in frames. Returns the RMS distance of the clicks from it. */
static double fit_line(const Click *c, const double *beat_no, size_t n, double *slope)
{
    double sk = 0, st = 0, skk = 0, skt = 0, icept, err = 0;
    size_t i;

    for (i = 0; i < n; i++) {
        sk += beat_no[i];
        st += c[i].time;
        skk += beat_no[i] * beat_no[i];
        skt += beat_no[i] * c[i].time;
    }
    *slope = (n * skt - sk * st) / (n * skk - sk * sk);
    icept = (st - *slope * sk) / n;
    for (i = 0; i < n; i++) {
        double d = c[i].time - (icept + *slope * beat_no[i]);
        err += d * d;
    }
    return sqrt(err / n);
}

/* Look for a repeating accent in one feature (level or pitch) of the clicks.
 * Returns the beats per measure, or 0 if there's no clear pattern. */
static int accent_period(const Click *c, const double *beat_no, size_t n, int pitch,
                         double min_ratio)
{
    double *v = malloc(n * sizeof *v), best = 1, split = 0;
    size_t i;
    int high, period = 0;

    for (i = 0; i < n; i++)
        v[i] = pitch ? c[i].pitch : c[i].level;
    for (i = 0; i < n; i++) {           /* insertion sort: n is small */
        double x = v[i];
        size_t j = i;
        for (; j > 0 && v[j - 1] > x; j--)
            v[j] = v[j - 1];
        v[j] = x;
    }
    /* The biggest jump between neighbouring values splits accents from the rest. */
    for (i = 1; i < n; i++)
        if (v[i - 1] > 0 && v[i] / v[i - 1] > best) {
            best = v[i] / v[i - 1];
            split = sqrt(v[i] * v[i - 1]);
        }
    free(v);
    if (best < min_ratio)
        return 0;

    /* Downbeats are usually the louder (higher) group; try that first. */
    for (high = 1; high >= 0 && !period; high--) {
        int counts[17] = { 0 }, gaps = 0, g;
        double last = -1;
        for (i = 0; i < n; i++) {
            double x = pitch ? c[i].pitch : c[i].level;
            if ((x >= split) != high)
                continue;
            if (last >= 0) {
                int gap = (int)(beat_no[i] - last + 0.5);
                if (gap >= 1 && gap <= 16)
                    counts[gap]++;
                gaps++;
            }
            last = beat_no[i];
        }
        for (g = 2; g <= 16; g++)
            if (gaps > 0 && counts[g] * 4 >= gaps * 3)
                period = g;
    }
    return period;
}

/* Fill in one section from clicks c[0..n-1], numbered by beat_no. beats is
 * how many beats the section lasts. */
static void measure_section(Section *s, const Click *c, const double *beat_no, size_t n,
                            double beats, unsigned rate)
{
    double slope, jitter = fit_line(c, beat_no, n, &slope), steady, support;
    size_t counted = n;

    s->bpm = 60.0 * rate / slope;
    s->beats = beats;

    steady = n > 2 ? 1 - jitter / (JITTER_ZERO * slope) : 1;
    support = beats >= FULL_BEATS ? 1 : beats / FULL_BEATS;
    s->confidence = (steady < 0 ? 0 : steady) * support;

    /* The section's last click may be the first of the next section. */
    if (beat_no[n - 1] >= beats)
        counted--;
    s->per_measure = accent_period(c, beat_no, counted, 0, ACCENT_LEVEL);
    if (!s->per_measure)
        s->per_measure = accent_period(c, beat_no, counted, 1, ACCENT_PITCH);
    s->measure_found = s->per_measure != 0;
    if (!s->per_measure)
        s->per_measure = DEFAULT_PER_MEASURE;
}

/* Split the clicks into sections of steady tempo. */
static size_t find_sections(const Click *c, size_t n, unsigned rate, Section **out)
{
    double *beat_no = malloc(n * sizeof *beat_no);
    Section *s = malloc(n * sizeof *s);
    size_t start = 0, count = 0, i;

    beat_no[0] = 0;
    for (i = 1; i < n; i++) {
        double gap = c[i].time - c[i - 1].time, step = 1;
        if (i - 1 > start) {
            double beat = (c[i - 1].time - c[start].time) / beat_no[i - 1];
            double r = gap / beat;
            step = floor(r + 0.5);
            if (step < 1 || step > MAX_MISSING + 1 || fabs(r - step) > SAME_TEMPO) {
                /* Tempo change: the section ends at click i-1, which also
                 * starts the next one. */
                measure_section(&s[count++], c + start, beat_no + start, i - start,
                                beat_no[i - 1], rate);
                start = i - 1;
                beat_no[start] = 0;
                step = 1;
            }
        }
        beat_no[i] = beat_no[i - 1] + step;
    }
    /* The last click's beat lasts to the end of the file. */
    measure_section(&s[count++], c + start, beat_no + start, n - start,
                    beat_no[n - 1] + 1, rate);

    free(beat_no);
    *out = s;
    return count;
}

/* ---- Measuring files --------------------------------------------------- */

static Result *new_result(const wchar_t *name)
{
    Result *r;

    if (result_count == result_cap) {
        result_cap = result_cap ? result_cap * 2 : 16;
        results = realloc(results, result_cap * sizeof *results);
    }
    r = &results[result_count++];
    memset(r, 0, sizeof *r);
    wcsncpy(r->name, name, MAX_PATH - 1);
    return r;
}

static int measure_file(const wchar_t *path, const wchar_t *name)
{
    Result *r = new_result(name);
    unsigned char *data;
    size_t len, frames, n, i;
    unsigned rate;
    const wchar_t *why = NULL;
    float *env, *mono;
    Click *clicks;

    data = load_file(path, &len);
    if (!data) {
        swprintf(r->error, 256, L"cannot read the file");
        return 0;
    }
    if (!decode_wav(data, len, &env, &mono, &frames, &rate, &why)) {
        free(data);
        swprintf(r->error, 256, L"%ls", why);
        return 0;
    }
    free(data);
    n = find_clicks(env, mono, frames, rate, &clicks);
    free(env);
    free(mono);
    if (n < 2) {
        swprintf(r->error, 256, L"%ls", n ? L"only one click found" : L"no clicks found");
        free(clicks);
        return 0;
    }

    r->count = find_sections(clicks, n, rate, &r->sections);
    free(clicks);
    for (i = 1; i < r->count; i++)
        if (r->sections[i].beats / r->sections[i].bpm >
            r->sections[r->main].beats / r->sections[r->main].bpm)
            r->main = i;
    return 1;
}

static int compare_names(const void *a, const void *b)
{
    return StrCmpLogicalW(*(const wchar_t *const *)a, *(const wchar_t *const *)b);
}

/* Measure every .wav in a folder. Returns 0 if there were none. */
static int measure_directory(const wchar_t *dir)
{
    wchar_t pattern[MAX_PATH];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    wchar_t **names = NULL;
    size_t count = 0, cap = 0, i;

    swprintf(pattern, MAX_PATH, L"%ls\\*.wav", dir);
    h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return 0;

    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 32;
            names = realloc(names, cap * sizeof *names);
        }
        names[count++] = _wcsdup(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    qsort(names, count, sizeof *names, compare_names);

    for (i = 0; i < count; i++) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%ls\\%ls", dir, names[i]);
        measure_file(path, names[i]);
        free(names[i]);
    }
    free(names);
    return count > 0;
}

/* ---- Showing results --------------------------------------------------- */

/* Format a number with up to two decimals: 120, 117.5, 93.33. */
static const wchar_t *num(wchar_t *buf, double x)
{
    wchar_t *end;

    swprintf(buf, 32, L"%.2f", x);
    end = buf + wcslen(buf) - 1;
    while (*end == L'0')
        *end-- = 0;
    if (*end == L'.')
        *end = 0;
    return buf;
}

/* The text for each column of a section's row. */
static void section_cells(const Section *s, wchar_t bpm[32], wchar_t measures[32],
                          wchar_t per[32], wchar_t conf[32])
{
    num(bpm, s->bpm);
    num(measures, s->beats / s->per_measure);
    swprintf(per, 32, L"%d%ls", s->per_measure, s->measure_found ? L"" : L" (assumed)");
    swprintf(conf, 32, L"%.0f%%", s->confidence * 100);
}

/* One-line summary: "120 BPM", or "2 tempos, mostly 130 BPM". */
static void headline(const Result *r, wchar_t *buf, size_t size)
{
    wchar_t bpm[32];

    num(bpm, r->sections[r->main].bpm);
    if (r->count == 1)
        swprintf(buf, size, L"%ls BPM", bpm);
    else
        swprintf(buf, size, L"%zu tempos, mostly %ls BPM", r->count, bpm);
}

static void print_help(void)
{
    static const wchar_t fmt[] =
        L"JustCount %ls - click track tempo detector\n"
        L"\n"
        L"Usage: %ls <file.wav | directory>\n"
        L"  file.wav   show the tempo of the click track in BPM\n"
        L"  directory  show the tempo of every .wav file in it\n"
        L"\n"
        L"For each tempo in the file it shows the BPM, how many measures\n"
        L"are played at that tempo, and how confident it is (how steady\n"
        L"the clicks are).%ls\n"
        L"\n"
        L"Paths longer than 260 characters are not supported.\n";
#ifdef JUSTCOUNT_GUI
    wchar_t text[1024];
    swprintf(text, 1024, fmt, JUSTCOUNT_VERSION, JUSTCOUNT_NAME,
             L" The main tempo is copied to the clipboard.");
    MessageBoxW(NULL, text, L"JustCount", MB_ICONINFORMATION);
#else
    wprintf(fmt, JUSTCOUNT_VERSION, JUSTCOUNT_NAME, L"");
#endif
}

#ifndef JUSTCOUNT_GUI

static void print_table(const Result *r, const wchar_t *indent)
{
    size_t i;

    wprintf(L"%ls%-9ls %-9ls %-14ls %ls\n", indent, L"BPM", L"Measures", L"Beats/measure",
            L"Confidence");
    for (i = 0; i < r->count; i++) {
        wchar_t bpm[32], measures[32], per[32], conf[32];
        section_cells(&r->sections[i], bpm, measures, per, conf);
        wprintf(L"%ls%-9ls %-9ls %-14ls %ls\n", indent, bpm, measures, per, conf);
    }
}

static void show_results(int folder, const wchar_t *path)
{
    size_t i;

    for (i = 0; i < result_count; i++) {
        const Result *r = &results[i];
        wchar_t head[128];

        if (r->error[0]) {
            fwprintf(stderr, L"Error: %ls%ls%ls: %ls\n", folder ? path : L"",
                     folder ? L"\\" : L"", folder ? r->name : path, r->error);
            fflush(stderr);
            continue;
        }
        headline(r, head, 128);
        if (folder) {
            wprintf(L"%ls: %ls\n", r->name, head);
            print_table(r, L"  ");
            if (i + 1 < result_count)
                wprintf(L"\n");
        } else {
            wprintf(L"%ls\n\n", head);
            print_table(r, L"");
        }
        fflush(stdout);
    }
}

#else /* JUSTCOUNT_GUI */

static int folder_mode;
static HFONT headline_font;

/* Put text on the clipboard. */
static void copy_text(HWND owner, const wchar_t *text)
{
    size_t bytes = (wcslen(text) + 1) * sizeof *text;
    HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, bytes);

    if (!h)
        return;
    memcpy(GlobalLock(h), text, bytes);
    GlobalUnlock(h);
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        if (!SetClipboardData(CF_UNICODETEXT, h))
            GlobalFree(h);
        CloseClipboard();
    } else {
        GlobalFree(h);
    }
}

static void add_column(HWND table, int index, const wchar_t *title, int right)
{
    LVCOLUMNW col = { 0 };

    col.mask = LVCF_TEXT | LVCF_FMT | LVCF_WIDTH;
    col.fmt = right ? LVCFMT_RIGHT : LVCFMT_LEFT;
    col.pszText = (wchar_t *)title;
    col.cx = 60;
    SendMessageW(table, LVM_INSERTCOLUMNW, index, (LPARAM)&col);
}

static void set_cell(HWND table, int row, int column, const wchar_t *text)
{
    LVITEMW item = { 0 };

    item.mask = LVIF_TEXT;
    item.iItem = row;
    item.iSubItem = column;
    item.pszText = (wchar_t *)text;
    if (column == 0)
        SendMessageW(table, LVM_INSERTITEMW, 0, (LPARAM)&item);
    else
        SendMessageW(table, LVM_SETITEMTEXTW, row, (LPARAM)&item);
}

static void fill_dialog(HWND dlg)
{
    HWND table = GetDlgItem(dlg, IDC_TABLE);
    static const wchar_t *titles[] = { L"BPM", L"Measures", L"Beats/measure", L"Confidence" };
    wchar_t head[256], note[512], clip[8192] = L"", bpm[32];
    int first = 1, row = 0, c, measured = 0, columns = 5;
    size_t i, j;

    SendMessageW(table, LVM_SETEXTENDEDLISTVIEWSTYLE, 0,
                 LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    /* Column 0 of a list view is always left-aligned, so for a single file it
     * is an empty, hidden column and the numbers start in column 1. */
    add_column(table, 0, folder_mode ? L"File" : L"", 0);
    for (c = 0; c < 4; c++)
        add_column(table, first + c, titles[c], c != 2);
    for (i = 0; i < result_count; i++)
        if (results[i].error[0] && columns == 5)
            add_column(table, columns++, L"Problem", 0);

    for (i = 0; i < result_count; i++) {
        const Result *r = &results[i];
        if (r->error[0]) {
            set_cell(table, row, 0, r->name);
            set_cell(table, row++, 5, r->error);
            continue;
        }
        measured++;
        for (j = 0; j < r->count; j++) {
            wchar_t cells[4][32];
            section_cells(&r->sections[j], cells[0], cells[1], cells[2], cells[3]);
            set_cell(table, row, 0, folder_mode && j == 0 ? r->name : L"");
            for (c = 0; c < 4; c++)
                set_cell(table, row, first + c, cells[c]);
            row++;
        }
        /* Clipboard: the main tempo as a plain number (with the file name
         * when there are several files). */
        num(bpm, r->sections[r->main].bpm);
        if (folder_mode) {
            size_t used = wcslen(clip);
            swprintf(clip + used, 8192 - used, L"%ls\t%ls\r\n", r->name, bpm);
        } else {
            wcscpy(clip, bpm);
        }
    }
    /* An empty last column takes up the spare width, so the real ones fit
     * their contents. */
    add_column(table, columns, L"", 0);
    for (c = 0; c < columns; c++)
        SendMessageW(table, LVM_SETCOLUMNWIDTH, c,
                     c == 0 && !folder_mode ? 0 : LVSCW_AUTOSIZE_USEHEADER);
    SendMessageW(table, LVM_SETCOLUMNWIDTH, columns, LVSCW_AUTOSIZE_USEHEADER);

    if (folder_mode) {
        swprintf(head, 256, L"%d of %zu files measured", measured, result_count);
        swprintf(note, 512, L"Copied each file's main tempo to the clipboard.\n"
                            L"Confidence is how steady the clicks are.");
    } else {
        headline(&results[0], head, 256);
        swprintf(note, 512, L"Copied %ls to the clipboard.\n"
                            L"Confidence is how steady the clicks are.", clip);
    }
    if (measured)
        copy_text(dlg, clip);
    else
        wcscpy(note, L"Nothing was copied to the clipboard.");
    SetDlgItemTextW(dlg, IDC_HEADLINE, head);
    SetDlgItemTextW(dlg, IDC_NOTE, note);
}

static INT_PTR CALLBACK results_proc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)lp;
    switch (msg) {
    case WM_INITDIALOG: {
        HICON icon = LoadIconW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDI_APP));
        LOGFONTW lf;
        SendMessageW(dlg, WM_SETICON, ICON_BIG, (LPARAM)icon);
        SendMessageW(dlg, WM_SETICON, ICON_SMALL, (LPARAM)icon);
        GetObjectW((HFONT)SendMessageW(dlg, WM_GETFONT, 0, 0), sizeof lf, &lf);
        lf.lfHeight = lf.lfHeight * 8 / 5;
        lf.lfWeight = FW_SEMIBOLD;
        headline_font = CreateFontIndirectW(&lf);
        SendDlgItemMessageW(dlg, IDC_HEADLINE, WM_SETFONT, (WPARAM)headline_font, FALSE);
        fill_dialog(dlg);
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL) {
            EndDialog(dlg, 0);
            return TRUE;
        }
        break;
    }
    return FALSE;
}

static void show_results(int folder, const wchar_t *path)
{
    INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_LISTVIEW_CLASSES };

    /* A single file that couldn't be measured: just say why. */
    if (!folder && results[0].error[0]) {
        wchar_t text[MAX_PATH + 300];
        swprintf(text, MAX_PATH + 300, L"%ls\n\n%ls", path, results[0].error);
        MessageBoxW(NULL, text, L"JustCount", MB_ICONERROR);
        return;
    }
    folder_mode = folder;
    InitCommonControlsEx(&icc);
    DialogBoxParamW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDD_RESULTS), NULL,
                    results_proc, 0);
    DeleteObject(headline_font);
}

#endif /* JUSTCOUNT_GUI */

static void fail(const wchar_t *fmt, const wchar_t *path)
{
#ifdef JUSTCOUNT_GUI
    wchar_t text[MAX_PATH + 100];
    swprintf(text, MAX_PATH + 100, fmt, path);
    MessageBoxW(NULL, text, L"JustCount", MB_ICONERROR);
#else
    fwprintf(stderr, fmt, path);
    fputwc(L'\n', stderr);
#endif
}

int wmain(int argc, wchar_t **argv)
{
    DWORD attr;
    int folder;
    size_t i;

    if (argc != 2) {
        print_help();
        return argc == 1 ? 0 : 1;
    }

    attr = GetFileAttributesW(argv[1]);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        fail(L"Error: %ls not found", argv[1]);
        return 1;
    }
    folder = (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (folder) {
        if (!measure_directory(argv[1])) {
            fail(L"No .wav files found in %ls", argv[1]);
            return 1;
        }
    } else {
        measure_file(argv[1], PathFindFileNameW(argv[1]));
    }

    show_results(folder, argv[1]);

    for (i = 0; i < result_count; i++)
        if (results[i].error[0])
            return 1;
    return 0;
}
