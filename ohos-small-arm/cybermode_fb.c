/*
 * Cybermode desktop for OpenHarmony LiteOS-A on QEMU ARM (board arm_virt).
 *
 * No OpenHarmony graphics framework and no service manager: the app opens /dev/fb0
 * (registered by device/qemu/drivers/virtio/virtgpu.c through fb_register), maps the
 * virtio-gpu scanout, and draws every frame itself. Input is read from the HDF input
 * event node the virtio-tablet driver creates (/dev/hdf/eventN, with /dev/hdf/
 * hdf_input_eventN as the service name), parsed as evdev-style records, and turned
 * into a pointer, clicks and keys.
 *
 * The scanout is R,G,B,X in memory, so a colour defined as 0x00RRGGBB is stored with
 * its red and blue bytes swapped.
 */
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <mbedtls/platform_time.h>
#include "cybermode_browser.h"
#include "cybermode_https.h"

#define FB_PATH "/dev/fb0"
#define WIDTH 960
#define HEIGHT 480
#define BPP 4
#define STRIDE (WIDTH * BPP)
#define FB_SIZE (STRIDE * HEIGHT)

/* palette, 0x00RRGGBB */
#define C_BG 0x00070B10u
#define C_PANEL 0x00101A24u
#define C_PANEL_HI 0x00182A38u
#define C_EDGE 0x001E3A4Au
#define C_ACCENT 0x0019D2C8u
#define C_DIM 0x002A4553u
#define C_TEXT 0x00CFE9E6u
#define C_MUTED 0x006C8B96u
#define C_WARN 0x00E0A030u

#define TILE_COUNT 6
#define TASKBAR_Y 416
#define TASKBAR_H 64

struct Rect {
    int x;
    int y;
    int w;
    int h;
};

static uint32_t *g_fb = NULL;
static volatile int g_ptrX = WIDTH / 2;
static volatile int g_ptrY = HEIGHT / 2;
static volatile int g_ptrSeen = 0;
static volatile int g_clickX = -1;
static volatile int g_clickY = -1;
static volatile int g_clicks = 0;
static volatile int g_keys = 0;
static volatile int g_lastKey = 0;
static volatile int g_events = 0;
static volatile int g_inputFd = -1;
static char g_inputName[64] = "none";

static const char *kTileNames[TILE_COUNT] = {"NOTES", "CALC", "FILES", "CLOCK", "WEB", "SYSTEM"};
static const char *kTileValues[TILE_COUNT] = {
    "LOCAL TEXT", "BASIC MATH", "DATA FOLDER", "CAIRO TIME", "HTTPS TEXT", "ABOUT"
};

static char g_notes[1024];
static size_t g_notesLen = 0;
static char g_calcDisplay[32] = "0";
static double g_calcAccum = 0.0;
static char g_calcPending = 0;
static int g_calcNewEntry = 1;
static int g_shift = 0;
static char g_fileNames[9][56];
static char g_fileTypes[9];
static int g_fileCount = 0;
static int g_filesAvailable = 1;
static int g_filePreviewOpen = 0;
static char g_filePreviewName[56] = "";
static char g_filePreview[2048];
static size_t g_filePreviewLen = 0;
static int g_filePreviewError = 0;
static volatile int g_netProbeStatus = 0;
static volatile int g_localHttpsStatus = 0;
static volatile int g_webStatus = 0;
static volatile int g_publicRoute = 0;
static char g_webText[256] = "WAITING FOR PUBLIC HTTPS TEST";
static pthread_mutex_t g_webMutex = PTHREAD_MUTEX_INITIALIZER;
#define BROWSER_BODY_CAP 8192
#define BROWSER_TEXT_CAP 6144
static char g_browserAddress[CYBERMODE_BROWSER_MAX_URL] =
    "https://valid.x1.test-certs.letsencrypt.org/";
static char g_browserText[BROWSER_TEXT_CAP] = "CLICK THE ADDRESS BAR, TYPE A HOST, THEN PRESS ENTER";
static char g_browserStatus[64] = "HTTPS ONLY - READY";
static int g_browserLoading = 0;
static int g_browserEditing = 0;
static unsigned int g_browserScroll = 0;
static pthread_mutex_t g_browserMutex = PTHREAD_MUTEX_INITIALIZER;
static void StartBrowserLoad(void);

/* ---------- drawing ---------- */

static uint32_t Swap(uint32_t c)
{
    return ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
}

static void FillRect(int x, int y, int w, int h, uint32_t color)
{
    int i;
    int j;
    uint32_t px = Swap(color);
    for (j = y; j < y + h; j++) {
        if (j < 0 || j >= HEIGHT) {
            continue;
        }
        uint32_t *row = g_fb + j * WIDTH;
        for (i = x; i < x + w; i++) {
            if (i < 0 || i >= WIDTH) {
                continue;
            }
            row[i] = px;
        }
    }
}

static void StrokeRect(int x, int y, int w, int h, uint32_t color)
{
    FillRect(x, y, w, 1, color);
    FillRect(x, y + h - 1, w, 1, color);
    FillRect(x, y, 1, h, color);
    FillRect(x + w - 1, y, 1, h, color);
}

struct Glyph {
    char c;
    uint8_t rows[7];
};

static const struct Glyph kGlyphs[] = {
    {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
    {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
    {'D', {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E}},
    {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
    {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
    {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
    {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
    {'I', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x1F}},
    {'J', {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C}},
    {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
    {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
    {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
    {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
    {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
    {'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D}},
    {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
    {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
    {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
    {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
    {'V', {0x11, 0x11, 0x11, 0x11, 0x0A, 0x0A, 0x04}},
    {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
    {'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11}},
    {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
    {'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F}},
    {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
    {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
    {'2', {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F}},
    {'3', {0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E}},
    {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
    {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
    {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
    {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
    {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
    {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
    {' ', {0, 0, 0, 0, 0, 0, 0}},
    {'-', {0, 0, 0, 0x1F, 0, 0, 0}},
    {'.', {0, 0, 0, 0, 0, 0x0C, 0x0C}},
    {':', {0, 0x0C, 0x0C, 0, 0x0C, 0x0C, 0}},
    {'/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10}},
    {'<', {0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02}},
    {'>', {0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08}},
    {'#', {0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A}},
    {'+', {0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0}},
    {'*', {0, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0}},
    {'=', {0, 0, 0x1F, 0, 0x1F, 0, 0}},
    {'_', {0, 0, 0, 0, 0, 0, 0x1F}},
    {'?', {0x0E, 0x11, 0x01, 0x02, 0x04, 0, 0x04}},
};

static const uint8_t *Glyph(char c)
{
    size_t i;
    if (c >= 'a' && c <= 'z') {
        c = (char)(c - 'a' + 'A');
    }
    for (i = 0; i < sizeof(kGlyphs) / sizeof(kGlyphs[0]); i++) {
        if (kGlyphs[i].c == c) {
            return kGlyphs[i].rows;
        }
    }
    return kGlyphs[36].rows;
}

static int TextWidth(const char *s, int scale, int gap)
{
    int n = 0;
    while (s[n] != '\0') {
        n++;
    }
    return n > 0 ? n * (5 * scale + gap) - gap : 0;
}

static void DrawText(const char *s, int x, int y, int scale, int gap, uint32_t color)
{
    int cx = x;
    const char *p;
    for (p = s; *p != '\0'; p++) {
        const uint8_t *rows = Glyph(*p);
        int r;
        int c;
        for (r = 0; r < 7; r++) {
            for (c = 0; c < 5; c++) {
                if ((rows[r] >> (4 - c)) & 1) {
                    FillRect(cx + c * scale, y + r * scale, scale, scale, color);
                }
            }
        }
        cx += 5 * scale + gap;
    }
}

static void DrawTextRight(const char *s, int right, int y, int scale, int gap, uint32_t color)
{
    DrawText(s, right - TextWidth(s, scale, gap), y, scale, gap, color);
}

static void DrawPointer(int x, int y)
{
    int i;
    for (i = 0; i < 12; i++) {
        FillRect(x, y + i, 1 + i / 2, 1, C_ACCENT);
    }
    for (i = 0; i < 6; i++) {
        FillRect(x + i, y + 11 - i / 2, 1, 1, C_ACCENT);
    }
    FillRect(x, y, 2, 2, C_TEXT);
}

/* ---------- state ---------- */

static int g_screen = 0; /* 0 = desktop, 1..4 = tile screen */
static int g_selected = -1;
static int g_hover = -1;

static struct Rect TileRect(int i)
{
    struct Rect r;
    int tileW = 260;
    int gapX = 20;
    int x0 = (WIDTH - (3 * tileW + 2 * gapX)) / 2;
    r.x = x0 + (i % 3) * (tileW + gapX);
    r.y = 108 + (i / 3) * 134;
    r.w = tileW;
    r.h = 112;
    return r;
}

static int InRect(const struct Rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static struct Rect BackRect(void)
{
    struct Rect r = {24, 70, 110, 34};
    return r;
}

/* QEMU's virt machine maps a PL031 RTC at 0x09010000; its DR register at
 * offset 0 holds seconds since the epoch. The kernel has no RTC driver, so the
 * app reads the register itself through /dev/mem. */
#define RTC_BASE  0x09010000UL
#define RTC_EPOCH_MIN 1600000000UL
#define RTC_EPOCH_MAX 4000000000UL

static volatile uint32_t *g_rtc = NULL;

static int RtcTry(uint32_t off)
{
    int fd = open("/dev/mem", O_RDONLY);
    void *map = NULL;
    uint32_t v;

    if (fd < 0) {
        printf("cybermode: open /dev/mem failed: %d\n", errno);
        return -1;
    }
    map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, (off_t)off);
    close(fd);
    if (map == MAP_FAILED || map == NULL) {
        printf("cybermode: mmap rtc offset 0x%x failed: %d\n", off, errno);
        return -1;
    }
    v = *(volatile uint32_t *)map;
    printf("cybermode: rtc offset 0x%x reads %u\n", off, v);
    if (v < RTC_EPOCH_MIN || v > RTC_EPOCH_MAX) {
        munmap(map, 4096);
        return -1;
    }
    g_rtc = (volatile uint32_t *)map;
    return 0;
}

static void RtcOpen(void)
{
    /* mmap offset is bytes here; try the page number too in case this kernel
     * wants the offset already shifted. The value check tells us which won. */
    if (RtcTry((uint32_t)RTC_BASE) == 0) {
        return;
    }
    if (RtcTry((uint32_t)(RTC_BASE >> 12)) == 0) {
        return;
    }
    printf("cybermode: pl031 rtc not readable, clock falls back\n");
}

static time_t RtcNow(void)
{
    uint32_t v;
    if (g_rtc == NULL) {
        return 0;
    }
    v = g_rtc[0];
    if (v < RTC_EPOCH_MIN || v > RTC_EPOCH_MAX) {
        return 0;
    }
    return (time_t)v;
}

static mbedtls_time_t MbedtlsTimeNow(mbedtls_time_t *out)
{
    mbedtls_time_t now = (mbedtls_time_t)RtcNow();
    if (now == 0) {
        now = (mbedtls_time_t)time(NULL);
    }
    if (out != NULL) {
        *out = now;
    }
    return now;
}

static const char *kWday[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
static const char *kMon[12] = {"JAN", "FEB", "MAR", "APR", "MAY", "JUN",
                               "JUL", "AUG", "SEP", "OCT", "NOV", "DEC"};

/* Africa/Cairo, spelled out because the image carries no timezone database:
 * UTC+2 all year, UTC+3 from 00:00 on the last Friday of April (local) until
 * the end of the last Thursday of October. */
#define CAIRO_STD_OFFSET 7200
#define CAIRO_DST_OFFSET 10800

static long DaysFromCivil(int y, int m, int d)
{
    long era;
    unsigned yoe, doy, doe;

    y -= (m <= 2);
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (unsigned)(y - era * 400);
    doy = (153U * (unsigned)(m + (m > 2 ? -3 : 9)) + 2U) / 5U + (unsigned)d - 1U;
    doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return era * 146097L + (long)doe - 719468L;
}

static void CivilFromDays(long z, int *y, int *m, int *d)
{
    long era;
    unsigned doe, yoe, doy, mp;
    int yy, mm, dd;

    z += 719468L;
    era = (z >= 0 ? z : z - 146096L) / 146097L;
    doe = (unsigned)(z - era * 146097L);
    yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    yy = (int)yoe + (int)era * 400;
    doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    mp = (5U * doy + 2U) / 153U;
    dd = (int)(doy - (153U * mp + 2U) / 5U + 1U);
    mm = (int)(mp + (mp < 10U ? 3U : (unsigned)-9));
    *y = yy + (mm <= 2);
    *m = mm;
    *d = dd;
}

static int WeekdayFromDays(long days)
{
    int wd = (int)((days + 4L) % 7L);
    return wd < 0 ? wd + 7 : wd;
}

/* day number of the last given weekday (0=Sun) in a month */
static long LastWeekdayOfMonth(int year, int month, int weekday)
{
    long first;
    long last;
    int nextYear = year;
    int nextMonth = month + 1;
    int back;

    if (nextMonth > 12) {
        nextMonth = 1;
        nextYear++;
    }
    first = DaysFromCivil(year, month, 1);
    (void)first;
    last = DaysFromCivil(nextYear, nextMonth, 1) - 1;
    back = (WeekdayFromDays(last) - weekday + 7) % 7;
    return last - back;
}

static int CairoOffset(time_t utc)
{
    long days = (long)(utc / 86400);
    int y, m, d;
    long dstStartDay, dstEndDay;
    time_t dstStart, dstEnd;

    CivilFromDays(days, &y, &m, &d);
    dstStartDay = LastWeekdayOfMonth(y, 4, 5);   /* last Friday of April */
    dstEndDay = LastWeekdayOfMonth(y, 10, 4);    /* last Thursday of October */
    dstStart = (time_t)(dstStartDay * 86400L - CAIRO_STD_OFFSET);
    dstEnd = (time_t)((dstEndDay + 1L) * 86400L - CAIRO_DST_OFFSET);
    if (utc >= dstStart && utc < dstEnd) {
        return CAIRO_DST_OFFSET;
    }
    return CAIRO_STD_OFFSET;
}

static void CairoNow(time_t utc, struct tm *out, int *offset)
{
    int off = CairoOffset(utc);
    time_t local = utc + off;
    long days = (long)(local / 86400);
    long secs = (long)(local % 86400);
    int y, m, d;

    CivilFromDays(days, &y, &m, &d);
    out->tm_year = y - 1900;
    out->tm_mon = m - 1;
    out->tm_mday = d;
    out->tm_hour = (int)(secs / 3600);
    out->tm_min = (int)((secs % 3600) / 60);
    out->tm_sec = (int)(secs % 60);
    out->tm_wday = WeekdayFromDays(days);
    out->tm_yday = 0;
    out->tm_isdst = (off == CAIRO_DST_OFFSET) ? 1 : 0;
    if (offset != NULL) {
        *offset = off;
    }
}

static void ClockText(char *buf, size_t len)
{
    time_t now = RtcNow();
    if (now == 0) {
        now = time(NULL);
    }
    if (now > 1600000000) {
        struct tm lt;
        CairoNow(now, &lt, NULL);
        snprintf(buf, len, "%s %02d %s %02d:%02d", kWday[lt.tm_wday % 7], lt.tm_mday,
                 kMon[lt.tm_mon % 12], lt.tm_hour, lt.tm_min);
        return;
    }
    snprintf(buf, len, "T+%05lus", (unsigned long)now);
}

#ifndef NOTES_PATH
#define NOTES_PATH "/storage/data/notes.txt"
#endif

static void LoadNotes(void)
{
    g_notesLen = 0;
    g_notes[0] = '\0';
    FILE *f = fopen(NOTES_PATH, "r");
    if (f == NULL) {
        return;
    }
    g_notesLen = fread(g_notes, 1, sizeof(g_notes) - 1, f);
    g_notes[g_notesLen] = '\0';
    fclose(f);
}

static void SaveNotes(void)
{
    FILE *f = fopen(NOTES_PATH, "w");
    if (f == NULL) {
        printf("cybermode: cannot save %s: %d\n", NOTES_PATH, errno);
        return;
    }
    if (g_notesLen != 0) {
        (void)fwrite(g_notes, 1, g_notesLen, f);
    }
    fclose(f);
    printf("cybermode: notes saved %lu bytes\n", (unsigned long)g_notesLen);
}

static void NoteAdd(char c)
{
    if (g_notesLen + 1 >= sizeof(g_notes)) {
        return;
    }
    g_notes[g_notesLen++] = c;
    g_notes[g_notesLen] = '\0';
    SaveNotes();
}

static void NoteBackspace(void)
{
    if (g_notesLen == 0) {
        return;
    }
    g_notes[--g_notesLen] = '\0';
    SaveNotes();
}

static void CalcSet(double value)
{
    snprintf(g_calcDisplay, sizeof(g_calcDisplay), "%.8g", value);
}

static double CalcApply(double left, double right, char op)
{
    switch (op) {
        case '+': return left + right;
        case '-': return left - right;
        case '*': return left * right;
        case '/': return right == 0.0 ? 0.0 : left / right;
        default: return right;
    }
}

static void CalcClear(void)
{
    snprintf(g_calcDisplay, sizeof(g_calcDisplay), "0");
    g_calcAccum = 0.0;
    g_calcPending = 0;
    g_calcNewEntry = 1;
}

static void CalcDigit(char digit)
{
    size_t n = strlen(g_calcDisplay);
    if (g_calcNewEntry || strcmp(g_calcDisplay, "ERROR") == 0) {
        g_calcDisplay[0] = '\0';
        n = 0;
        g_calcNewEntry = 0;
    }
    if (n < sizeof(g_calcDisplay) - 2) {
        if (n == 1 && g_calcDisplay[0] == '0') {
            n = 0;
        }
        g_calcDisplay[n] = digit;
        g_calcDisplay[n + 1] = '\0';
    }
}

static void CalcOperator(char op)
{
    double value;
    if (strcmp(g_calcDisplay, "ERROR") == 0) {
        CalcClear();
    }
    value = strtod(g_calcDisplay, NULL);
    if (g_calcPending != 0 && !g_calcNewEntry) {
        if (g_calcPending == '/' && value == 0.0) {
            snprintf(g_calcDisplay, sizeof(g_calcDisplay), "ERROR");
            g_calcPending = 0;
            g_calcNewEntry = 1;
            return;
        }
        g_calcAccum = CalcApply(g_calcAccum, value, g_calcPending);
    } else if (g_calcPending == 0) {
        g_calcAccum = value;
    }
    g_calcPending = op;
    CalcSet(g_calcAccum);
    g_calcNewEntry = 1;
}

static void CalcEquals(void)
{
    double value;
    if (g_calcPending == 0 || strcmp(g_calcDisplay, "ERROR") == 0) {
        return;
    }
    value = strtod(g_calcDisplay, NULL);
    if (g_calcPending == '/' && value == 0.0) {
        snprintf(g_calcDisplay, sizeof(g_calcDisplay), "ERROR");
        g_calcPending = 0;
        g_calcNewEntry = 1;
        return;
    }
    g_calcAccum = CalcApply(g_calcAccum, value, g_calcPending);
    g_calcPending = 0;
    CalcSet(g_calcAccum);
    g_calcNewEntry = 1;
    printf("cybermode: calculator result %s\n", g_calcDisplay);
}

static void CalcInput(char c)
{
    if (c >= '0' && c <= '9') {
        CalcDigit(c);
    } else if (c == 'C') {
        CalcClear();
    } else if (c == '=') {
        CalcEquals();
    } else if (c == '+' || c == '-' || c == '*' || c == '/') {
        CalcOperator(c);
    }
}

static char KeyCharacter(int code)
{
    static const char letters[26] = {
        'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P',
        'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L',
        'Z', 'X', 'C', 'V', 'B', 'N', 'M'
    };
    static const int letterCodes[26] = {
        16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
        30, 31, 32, 33, 34, 35, 36, 37, 38,
        44, 45, 46, 47, 48, 49, 50
    };
    static const char digits[10] = "1234567890";
    int i;
    if (code >= 2 && code <= 11) {
        return digits[code - 2];
    }
    if (code == 57) {
        return ' ';
    }
    if (code == 12) {
        return g_shift ? '_' : '-';
    }
    if (code == 39) {
        return g_shift ? ':' : ';';
    }
    if (code == 53) {
        return g_shift ? '?' : '/';
    }
    if (code == 52) {
        return '.';
    }
    for (i = 0; i < 26; i++) {
        if (letterCodes[i] == code) {
            return letters[i];
        }
    }
    return '\0';
}

static void AppKey(int code)
{
    int browser_editing = 0;
    if (g_screen == 1) {
        if (code == 14) {
            NoteBackspace();
        } else if (code == 28) {
            NoteAdd('\n');
        } else {
            char c = KeyCharacter(code);
            if (c != '\0') {
                NoteAdd(c);
            }
        }
    } else if (g_screen == 2) {
        char c = KeyCharacter(code);
        if (c >= '0' && c <= '9') {
            CalcInput(c);
        } else if (code == 13) {
            CalcInput(g_shift ? '+' : '=');
        } else if (code == 78) {
            CalcInput('+');
        } else if (code == 12 || code == 74) {
            CalcInput('-');
        } else if (code == 55) {
            CalcInput('*');
        } else if (code == 53 || code == 98) {
            CalcInput('/');
        } else if (code == 28 || code == 96) {
            CalcInput('=');
        } else if (code == 46) {
            CalcInput('C');
        }
    } else if (g_screen == 5) {
        pthread_mutex_lock(&g_browserMutex);
        browser_editing = g_browserEditing;
        pthread_mutex_unlock(&g_browserMutex);
        if (code == 28 || code == 96) {
            pthread_mutex_lock(&g_browserMutex);
            g_browserEditing = 0;
            pthread_mutex_unlock(&g_browserMutex);
            StartBrowserLoad();
        } else if (browser_editing) {
            pthread_mutex_lock(&g_browserMutex);
            if (code == 14) {
                size_t length = strlen(g_browserAddress);
                if (length > 0) {
                    g_browserAddress[length - 1] = '\0';
                }
            } else {
                char c = KeyCharacter(code);
                size_t length = strlen(g_browserAddress);
                if (!g_shift && c >= 'A' && c <= 'Z') {
                    c = (char)(c - 'A' + 'a');
                }
                if (c != '\0' && length + 1 < sizeof(g_browserAddress) &&
                    ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_' ||
                     c == ':' || c == '/' || c == '?' || c == ';')) {
                    g_browserAddress[length] = c;
                    g_browserAddress[length + 1] = '\0';
                }
            }
            pthread_mutex_unlock(&g_browserMutex);
        } else if (code == 19) {
            StartBrowserLoad();
        } else if (code == 103 || code == 104) {
            pthread_mutex_lock(&g_browserMutex);
            g_browserScroll = g_browserScroll > (code == 104 ? 8U : 1U) ?
                              g_browserScroll - (code == 104 ? 8U : 1U) : 0;
            pthread_mutex_unlock(&g_browserMutex);
        } else if (code == 108 || code == 109) {
            pthread_mutex_lock(&g_browserMutex);
            if (g_browserScroll < 1000U - (code == 109 ? 8U : 1U)) {
                g_browserScroll += code == 109 ? 8U : 1U;
            }
            pthread_mutex_unlock(&g_browserMutex);
        } else if (code == 102) {
            pthread_mutex_lock(&g_browserMutex);
            g_browserScroll = 0;
            pthread_mutex_unlock(&g_browserMutex);
        }
    }
}

static void DrawDesktop(void)
{
    char line[64];
    int i;

    FillRect(0, 0, WIDTH, HEIGHT, C_BG);

    /* desktop header */
    FillRect(0, 0, WIDTH, 64, C_PANEL);
    DrawText("CYBERMODE", 24, 18, 4, 6, C_ACCENT);
    ClockText(line, sizeof(line));
    DrawTextRight(line, WIDTH - 24, 24, 3, 4, C_TEXT);
    FillRect(24, 62, WIDTH - 48, 2, C_ACCENT);
    DrawText("YOUR LIGHT DESKTOP", 24, 78, 2, 3, C_MUTED);

    /* six lightweight apps in a two-row launcher */
    for (i = 0; i < TILE_COUNT; i++) {
        struct Rect r = TileRect(i);
        int active = (i == g_hover);
        FillRect(r.x, r.y, r.w, r.h, active ? C_PANEL_HI : C_PANEL);
        FillRect(r.x, r.y, 3, r.h, (i == g_selected) ? C_ACCENT : C_EDGE);
        StrokeRect(r.x, r.y, r.w, r.h, (i == g_selected) ? C_ACCENT : C_EDGE);
        FillRect(r.x + 18, r.y + 24, 42, 42, C_PANEL_HI);
        DrawText(kTileNames[i], r.x + 76, r.y + 22, 3, 4, C_TEXT);
        DrawText(kTileValues[i], r.x + 76, r.y + 58, 2, 3, C_MUTED);
        snprintf(line, sizeof(line), "#%d", i + 1);
        DrawText(line, r.x + 31, r.y + 38, 2, 3, C_ACCENT);
        DrawTextRight(line, r.x + r.w - 12, r.y + 12, 2, 3, C_DIM);
    }

    DrawText("CLICK AN APP OR PRESS 1 TO 6", 24, 376, 2, 3, C_MUTED);

    /* fixed taskbar */
    FillRect(0, TASKBAR_Y, WIDTH, TASKBAR_H, C_PANEL);
    FillRect(0, TASKBAR_Y, WIDTH, 1, C_EDGE);
    FillRect(16, TASKBAR_Y + 13, 58, 38, C_PANEL_HI);
    StrokeRect(16, TASKBAR_Y + 13, 58, 38, C_EDGE);
    DrawText("CM", 30, TASKBAR_Y + 24, 2, 3, C_ACCENT);
    DrawText("CYBERMODE", 92, TASKBAR_Y + 12, 2, 3, C_TEXT);
    DrawText("LIGHT ARM DESKTOP", 92, TASKBAR_Y + 32, 2, 3, C_MUTED);
    snprintf(line, sizeof(line), "INPUT %.36s  EV %d", g_inputFd >= 0 ? g_inputName : "NONE", g_events);
    DrawText(line, 360, TASKBAR_Y + 12, 2, 3, g_inputFd >= 0 ? C_TEXT : C_WARN);
    snprintf(line, sizeof(line), "X%03d Y%03d  CLICK %d", g_ptrX, g_ptrY, g_clicks);
    DrawText(line, 360, TASKBAR_Y + 32, 2, 3, C_MUTED);
    DrawTextRight("CYBERMODE 0.4", WIDTH - 16, TASKBAR_Y + 24, 2, 3, C_ACCENT);
}

static void DrawAppHeader(int which)
{
    char line[64];
    struct Rect back = BackRect();
    FillRect(0, 0, WIDTH, 56, C_PANEL);
    DrawText("CYBERMODE", 24, 18, 2, 3, C_ACCENT);
    ClockText(line, sizeof(line));
    DrawTextRight(line, WIDTH - 24, 20, 2, 3, C_TEXT);
    FillRect(back.x, back.y, back.w, back.h, C_PANEL);
    StrokeRect(back.x, back.y, back.w, back.h, C_ACCENT);
    DrawText("< BACK", back.x + 14, back.y + 10, 2, 3, C_TEXT);
    DrawText(kTileNames[which], 168, 76, 4, 5, C_ACCENT);
    FillRect(168, 132, WIDTH - 192, 2, C_DIM);
    ClockText(line, sizeof(line));
    DrawTextRight(line, WIDTH - 24, 84, 2, 3, C_TEXT);
}

static void DrawAppFooter(void)
{
    FillRect(0, 444, WIDTH, 36, C_PANEL);
    FillRect(0, 444, WIDTH, 1, C_EDGE);
    DrawText("CYBERMODE", 20, 454, 2, 3, C_ACCENT);
    DrawText("ESC OR BACK RETURNS HOME", 284, 454, 2, 3, C_MUTED);
    DrawTextRight("ARM VIRT", WIDTH - 20, 454, 2, 3, C_TEXT);
}

static void DrawNotesScreen(void)
{
    size_t i = 0;
    int y = 174;
    char line[64];
    int n = 0;
    DrawAppHeader(0);
    FillRect(64, 150, WIDTH - 128, 246, C_PANEL);
    StrokeRect(64, 150, WIDTH - 128, 246, C_EDGE);
    DrawText("SAVED AUTOMATICALLY IN STORAGE DATA", 82, 160, 2, 3, C_ACCENT);
    while (i < g_notesLen && y < 370) {
        char c = g_notes[i++];
        if (c == '\n' || n >= 52) {
            line[n] = '\0';
            DrawText(line, 82, y, 2, 2, C_TEXT);
            n = 0;
            y += 22;
            if (c == '\n') {
                continue;
            }
        }
        line[n++] = c;
    }
    if (n > 0 && y < 370) {
        line[n] = '\0';
        DrawText(line, 82, y, 2, 2, C_TEXT);
    }
    if (g_notesLen == 0) {
        DrawText("START TYPING TO WRITE A NOTE", 82, 202, 2, 3, C_MUTED);
    }
    DrawText("KEYBOARD: TYPE  ENTER: NEW LINE  BACKSPACE: DELETE", 64, 410, 2, 2, C_MUTED);
}

static void DrawCalculatorScreen(void)
{
    static const char *keys[4][4] = {
        {"7", "8", "9", "/"}, {"4", "5", "6", "*"},
        {"1", "2", "3", "-"}, {"C", "0", "=", "+"}
    };
    int row;
    int col;
    DrawAppHeader(1);
    FillRect(192, 148, 576, 58, C_PANEL);
    StrokeRect(192, 148, 576, 58, C_EDGE);
    DrawTextRight(g_calcDisplay, 748, 168, 3, 3, C_TEXT);
    for (row = 0; row < 4; row++) {
        for (col = 0; col < 4; col++) {
            int x = 316 + col * 82;
            int y = 218 + row * 46;
            int w = 70;
            int h = 38;
            int tw = TextWidth(keys[row][col], 3, 3);
            FillRect(x, y, w, h, (col == 3 || row == 3) ? C_PANEL_HI : C_PANEL);
            StrokeRect(x, y, w, h, C_EDGE);
            DrawText(keys[row][col], x + (w - tw) / 2, y + 12, 3, 3,
                     (col == 3 || row == 3) ? C_ACCENT : C_TEXT);
        }
    }
    DrawText("CLICK KEYS OR TYPE NUMBERS AND OPERATORS", 64, 416, 2, 2, C_MUTED);
}

static void LoadFiles(void)
{
    DIR *dir = opendir("/storage/data");
    struct dirent *entry;
    char path[80];
    struct stat st;
    g_fileCount = 0;
    g_filesAvailable = (dir != NULL);
    if (dir == NULL) {
        return;
    }
    while ((entry = readdir(dir)) != NULL && g_fileCount < 9) {
        if (entry->d_name[0] == '.') {
            continue;
        }
        snprintf(g_fileNames[g_fileCount], sizeof(g_fileNames[g_fileCount]), "%.55s", entry->d_name);
        snprintf(path, sizeof(path), "/storage/data/%.55s", g_fileNames[g_fileCount]);
        g_fileTypes[g_fileCount] = (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 'D' : 'F';
        g_fileCount++;
    }
    closedir(dir);
}

static void OpenFilePreview(int index)
{
    char path[80];
    int fd;
    ssize_t n;

    if (index < 0 || index >= g_fileCount) {
        return;
    }
    snprintf(g_filePreviewName, sizeof(g_filePreviewName), "%s", g_fileNames[index]);
    snprintf(path, sizeof(path), "/storage/data/%.55s", g_filePreviewName);
    g_filePreviewError = 0;
    fd = open(path, O_RDONLY, 0);
    if (fd < 0) {
        g_filePreviewError = 1;
        snprintf(g_filePreview, sizeof(g_filePreview), "CANNOT OPEN FILE");
        g_filePreviewLen = strlen(g_filePreview);
    } else {
        n = read(fd, g_filePreview, sizeof(g_filePreview) - 1);
        close(fd);
        if (n < 0) {
            g_filePreviewError = 1;
            snprintf(g_filePreview, sizeof(g_filePreview), "READ ERROR");
            g_filePreviewLen = strlen(g_filePreview);
        } else {
            g_filePreview[n] = '\0';
            g_filePreviewLen = (size_t)n;
        }
    }
    g_filePreviewOpen = 1;
    if (g_filePreviewError) {
        printf("cybermode: files preview %s error\n", g_filePreviewName);
    } else {
        printf("cybermode: files preview %s bytes %lu\n", g_filePreviewName,
               (unsigned long)g_filePreviewLen);
    }
}

static void DrawFilePreviewText(void)
{
    size_t i = 0;
    int y = 212;
    int n = 0;
    char line[56];

    while (i < g_filePreviewLen && y < 394) {
        char c = g_filePreview[i++];
        if (c == '\r') {
            continue;
        }
        if (c == '\n' || n >= 55) {
            line[n] = '\0';
            DrawText(line, 82, y, 2, 2, C_TEXT);
            n = 0;
            y += 18;
            if (c == '\n') {
                continue;
            }
        }
        if ((unsigned char)c < 32 || (unsigned char)c > 126) {
            c = '?';
        }
        line[n++] = c;
    }
    if (n > 0 && y < 394) {
        line[n] = '\0';
        DrawText(line, 82, y, 2, 2, C_TEXT);
    }
    if (i < g_filePreviewLen) {
        DrawText("PREVIEW TRUNCATED AT 2KB", 82, 382, 2, 2, C_MUTED);
    }
    if (g_filePreviewLen == 0) {
        DrawText("FILE IS EMPTY", 82, 212, 2, 3, C_MUTED);
    }
}

static void DrawFilesScreen(void)
{
    int row = 0;
    DrawAppHeader(2);
    FillRect(64, 150, WIDTH - 128, 282, C_PANEL);
    StrokeRect(64, 150, WIDTH - 128, 282, C_EDGE);
    if (g_filePreviewOpen) {
        FillRect(756, 156, 112, 30, C_PANEL_HI);
        StrokeRect(756, 156, 112, 30, C_ACCENT);
        DrawText("LIST", 790, 165, 2, 3, C_TEXT);
        DrawText(g_filePreviewName, 82, 164, 2, 3, C_ACCENT);
        DrawFilePreviewText();
        DrawText("TEXT PREVIEW - MAXIMUM 2KB", 82, 408, 2, 2, C_MUTED);
        return;
    }
    DrawText("/STORAGE/DATA", 82, 164, 2, 3, C_ACCENT);
    if (!g_filesAvailable) {
        DrawText("STORAGE FOLDER IS UNAVAILABLE", 82, 204, 2, 3, C_WARN);
        return;
    }
    while (row < g_fileCount) {
        char line[64];
        size_t n;
        snprintf(line, sizeof(line), "%s  %.52s", g_fileTypes[row] == 'D' ? "DIR" : "FILE",
                 g_fileNames[row]);
        n = strlen(line);
        if (n > 52) {
            line[52] = '\0';
        }
        DrawText(line, 82, 198 + row * 24, 2, 2, C_TEXT);
        row++;
    }
    if (row == 0) {
        DrawText("NO FILES YET  NOTES APP SAVES HERE", 82, 204, 2, 3, C_MUTED);
    }
    DrawText("TAP A FILE TO PREVIEW ITS TEXT", 82, 408, 2, 2, C_MUTED);
}

static void *NetworkProbeThread(void *arg)
{
    static const char request[] = "GET /cybermode-probe HTTP/1.0\r\nHost: cybermode\r\n\r\n";
    int attempt;

    (void)arg;
    for (attempt = 0; attempt < 60; attempt++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in addr;
            struct timeval timeout = {2, 0};
            char response[512];
            size_t sent = 0;
            size_t used = 0;
            ssize_t n;

            memset(&addr, 0, sizeof(addr));
            addr.sin_family = AF_INET;
            addr.sin_port = htons(18080);
            addr.sin_addr.s_addr = inet_addr("10.0.2.2");
            (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
                while (sent < sizeof(request) - 1) {
                    n = send(fd, request + sent, sizeof(request) - 1 - sent, 0);
                    if (n <= 0) {
                        break;
                    }
                    sent += (size_t)n;
                }
                while (sent == sizeof(request) - 1 && used < sizeof(response) - 1) {
                    n = recv(fd, response + used, sizeof(response) - 1 - used, 0);
                    if (n <= 0) {
                        break;
                    }
                    used += (size_t)n;
                    response[used] = '\0';
                    if (strstr(response, "CYBERMODE_NET_OK") != NULL) {
                        close(fd);
                        g_netProbeStatus = 1;
                        printf("cybermode: netprobe passed (QEMU host TCP)\n");
                        return NULL;
                    }
                }
            }
            close(fd);
        }
        sleep(1);
    }
    g_netProbeStatus = -1;
    printf("cybermode: netprobe failed (QEMU host TCP)\n");
    return NULL;
}

static void *HttpsFetchThread(void *arg)
{
    char localFetched[sizeof(g_webText)];
    char publicFetched[sizeof(g_webText)];
    int attempt;
    int wait;
    int localPassed = 0;

    (void)arg;
    for (wait = 0; wait < 65 && g_netProbeStatus == 0; wait++) {
        sleep(1);
    }
    if (g_netProbeStatus <= 0) {
        printf("cybermode: TCP probe did not pass; attempting HTTPS tests independently\n");
    }
    for (attempt = 0; attempt < 3; attempt++) {
        if (CybermodeHttpsFetchText(localFetched, sizeof(localFetched)) == 0) {
            pthread_mutex_lock(&g_webMutex);
            g_localHttpsStatus = 1;
            pthread_mutex_unlock(&g_webMutex);
            printf("cybermode: https fetch passed (CA+hostname+date)\n");
            printf("cybermode: https text %s\n", localFetched);
            localPassed = 1;
            break;
        }
        sleep(1);
    }
    if (!localPassed) {
        pthread_mutex_lock(&g_webMutex);
        g_localHttpsStatus = -1;
        pthread_mutex_unlock(&g_webMutex);
        printf("cybermode: https fetch failed after retries\n");
    }

    for (attempt = 0; attempt < 3; attempt++) {
        int route = 0;
        if (CybermodeHttpsFetchPublicText(publicFetched, sizeof(publicFetched), &route) == 0) {
            pthread_mutex_lock(&g_webMutex);
            snprintf(g_webText, sizeof(g_webText), "%s", publicFetched);
            g_publicRoute = route;
            g_webStatus = 1;
            pthread_mutex_unlock(&g_webMutex);
            printf("cybermode: public HTTPS passed (CA+hostname+date)\n");
            printf("cybermode: public HTTPS route %s\n",
                   route == 1 ? "QEMU DNS" : "runner-resolved IP fallback");
            printf("cybermode: public HTTPS text %s\n", publicFetched);
            return NULL;
        }
        sleep(1);
    }
    pthread_mutex_lock(&g_webMutex);
    g_webStatus = -1;
    pthread_mutex_unlock(&g_webMutex);
    printf("cybermode: public HTTPS failed after retries\n");
    return NULL;
}

static void *BrowserFetchThread(void *arg)
{
    char url[CYBERMODE_BROWSER_MAX_URL];
    char normalized[CYBERMODE_BROWSER_MAX_URL];
    char host[128];
    char path[512];
    uint16_t port = 443;
    char body[BROWSER_BODY_CAP];
    char text[BROWSER_TEXT_CAP];
    size_t text_length = 0;
    int result;

    (void)arg;
    pthread_mutex_lock(&g_browserMutex);
    snprintf(url, sizeof(url), "%s", g_browserAddress);
    pthread_mutex_unlock(&g_browserMutex);

    if (CybermodeBrowserParseUrl(url, host, sizeof(host), &port, path, sizeof(path),
                                 normalized, sizeof(normalized)) != 0) {
        result = -1;
    } else {
        printf("cybermode: browser GET %s\n", normalized);
        result = CybermodeHttpsFetchPage(host, port, path, body, sizeof(body));
        if (result == 0) {
            text_length = CybermodeBrowserHtmlToText(body, strlen(body), text, sizeof(text));
            if (text_length == 0) {
                snprintf(text, sizeof(text), "PAGE LOADED - NO READABLE TEXT");
            }
        }
    }

    pthread_mutex_lock(&g_browserMutex);
    if (result == 0) {
        snprintf(g_browserAddress, sizeof(g_browserAddress), "%s", normalized);
        snprintf(g_browserText, sizeof(g_browserText), "%s", text);
        snprintf(g_browserStatus, sizeof(g_browserStatus), "SECURE HTTPS - ISRG ROOT X1");
        g_browserScroll = 0;
    } else {
        snprintf(g_browserText, sizeof(g_browserText),
                 "PAGE LOAD FAILED. CHECK DNS, NETWORK, URL, OR CERTIFICATE.");
        snprintf(g_browserStatus, sizeof(g_browserStatus), "HTTPS REQUEST FAILED");
    }
    g_browserLoading = 0;
    pthread_mutex_unlock(&g_browserMutex);
    if (result == 0) {
        printf("cybermode: browser page loaded (verified HTTPS)\n");
        printf("cybermode: browser text %.70s\n", text);
    } else {
        printf("cybermode: browser page failed (DNS/TLS/HTTP)\n");
    }
    return NULL;
}

static void StartBrowserLoad(void)
{
    char url[CYBERMODE_BROWSER_MAX_URL];
    char normalized[CYBERMODE_BROWSER_MAX_URL];
    char host[128];
    char path[512];
    uint16_t port = 443;
    pthread_t thread;

    pthread_mutex_lock(&g_browserMutex);
    if (g_browserLoading) {
        pthread_mutex_unlock(&g_browserMutex);
        return;
    }
    snprintf(url, sizeof(url), "%s", g_browserAddress);
    pthread_mutex_unlock(&g_browserMutex);

    if (CybermodeBrowserParseUrl(url, host, sizeof(host), &port, path, sizeof(path),
                                 normalized, sizeof(normalized)) != 0) {
        pthread_mutex_lock(&g_browserMutex);
        snprintf(g_browserStatus, sizeof(g_browserStatus), "INVALID HTTPS ADDRESS");
        snprintf(g_browserText, sizeof(g_browserText),
                 "USE A HOSTNAME OR HTTPS URL. PLAIN HTTP IS DISABLED.");
        pthread_mutex_unlock(&g_browserMutex);
        return;
    }
    pthread_mutex_lock(&g_browserMutex);
    snprintf(g_browserAddress, sizeof(g_browserAddress), "%s", normalized);
    snprintf(g_browserStatus, sizeof(g_browserStatus), "LOADING - VERIFYING HTTPS CERTIFICATE");
    snprintf(g_browserText, sizeof(g_browserText), "CONNECTING TO %s", host);
    g_browserLoading = 1;
    g_browserEditing = 0;
    g_browserScroll = 0;
    pthread_mutex_unlock(&g_browserMutex);
    if (pthread_create(&thread, NULL, BrowserFetchThread, NULL) != 0) {
        pthread_mutex_lock(&g_browserMutex);
        g_browserLoading = 0;
        snprintf(g_browserStatus, sizeof(g_browserStatus), "COULD NOT START REQUEST");
        pthread_mutex_unlock(&g_browserMutex);
        return;
    }
    pthread_detach(thread);
}

static unsigned int BrowserLineCount(const char *text)
{
    unsigned int lines = 0;
    const char *p = text;
    if (*p == '\0') {
        return 1;
    }
    while (*p != '\0') {
        size_t length = 0;
        while (*p != '\0' && *p != '\n') {
            p++;
            length++;
        }
        lines += (unsigned int)((length + 63) / 64);
        if (length == 0) {
            lines++;
        }
        if (*p == '\n') {
            p++;
        }
    }
    return lines;
}

static void DrawWebScreen(void)
{
    char address[CYBERMODE_BROWSER_MAX_URL];
    char addressLine[56];
    char text[BROWSER_TEXT_CAP];
    char status[64];
    unsigned int total;
    unsigned int line_number = 0;
    unsigned int shown = 0;
    unsigned int scroll;
    int editing;
    const char *p;
    pthread_mutex_lock(&g_browserMutex);
    snprintf(address, sizeof(address), "%s", g_browserAddress);
    snprintf(text, sizeof(text), "%s", g_browserText);
    snprintf(status, sizeof(status), "%s", g_browserStatus);
    editing = g_browserEditing;
    scroll = g_browserScroll;
    pthread_mutex_unlock(&g_browserMutex);
    DrawAppHeader(4);
    FillRect(72, 150, WIDTH - 144, 44, C_PANEL);
    StrokeRect(72, 150, WIDTH - 144, 44, C_EDGE);
    DrawText("URL", 84, 166, 2, 3, C_ACCENT);
    snprintf(addressLine, sizeof(addressLine), "%.52s", address);
    DrawText(addressLine, 132, 166, 2, 2, editing ? C_ACCENT : C_TEXT);
    FillRect(810, 150, 78, 44, C_PANEL_HI);
    StrokeRect(810, 150, 78, 44, C_ACCENT);
    DrawText("GO", 834, 166, 2, 3, C_TEXT);
    DrawText(status, 84, 204, 2, 2, C_ACCENT);
    if (editing) {
        DrawText("EDITING ADDRESS - ENTER TO LOAD", 540, 204, 2, 2, C_MUTED);
    }
    FillRect(72, 226, WIDTH - 144, 184, C_PANEL);
    StrokeRect(72, 226, WIDTH - 144, 184, C_EDGE);
    DrawText("PAGE TEXT", 88, 234, 2, 3, C_ACCENT);
    total = BrowserLineCount(text);
    if (scroll > (total > 8 ? total - 8 : 0)) {
        scroll = total > 8 ? total - 8 : 0;
    }
    {
        char count[32];
        unsigned int end = scroll + 8 < total ? scroll + 8 : total;
        snprintf(count, sizeof(count), "LINES %u-%u/%u", scroll + 1, end, total);
        DrawTextRight(count, 872, 234, 2, 2, C_MUTED);
    }
    p = text;
    while (*p != '\0' && shown < 8) {
        char line[65];
        int length = 0;
        while (*p != '\0' && *p != '\n' && length < 64) {
            line[length++] = *p++;
        }
        if (*p == '\n') {
            p++;
        }
        line[length] = '\0';
        if (line_number++ >= scroll) {
            DrawText(line, 90, 252 + (int)shown * 18, 2, 2, C_TEXT);
            shown++;
        }
    }
    if (shown == 0) {
        DrawText("NO PAGE TEXT", 90, 252, 2, 2, C_MUTED);
    }
    DrawText("CLICK URL TO EDIT - ENTER LOADS - UP/DOWN SCROLL - ESC HOME",
             84, 416, 2, 2, C_MUTED);
}

static void DrawClockScreen(void)
{
    time_t utc = RtcNow();
    struct tm lt;
    struct tm gt;
    int off = CAIRO_STD_OFFSET;
    char line[80];
    int i;
    if (utc == 0) {
        utc = time(NULL);
    }
    CairoNow(utc, &lt, &off);
    if (gmtime_r(&utc, &gt) == NULL) {
        gt = lt;
    }
    DrawAppHeader(3);
    FillRect(92, 164, 356, 214, C_PANEL);
    FillRect(468, 164, 400, 214, C_PANEL);
    StrokeRect(92, 164, 356, 214, C_EDGE);
    StrokeRect(468, 164, 400, 214, C_EDGE);
    DrawText("LOCAL CAIRO", 116, 188, 2, 3, C_ACCENT);
    snprintf(line, sizeof(line), "%02d:%02d:%02d", lt.tm_hour, lt.tm_min, lt.tm_sec);
    DrawText(line, 116, 232, 5, 5, C_TEXT);
    snprintf(line, sizeof(line), "%s %02d %s %04d", kWday[lt.tm_wday % 7], lt.tm_mday,
             kMon[lt.tm_mon % 12], lt.tm_year + 1900);
    DrawText(line, 116, 306, 2, 3, C_MUTED);
    snprintf(line, sizeof(line), "UTC+%d%s", off / 3600,
             (off == CAIRO_DST_OFFSET) ? " DST" : "");
    DrawText(line, 116, 342, 2, 3, C_TEXT);
    DrawText("UTC", 492, 188, 2, 3, C_ACCENT);
    snprintf(line, sizeof(line), "%02d:%02d:%02d", gt.tm_hour, gt.tm_min, gt.tm_sec);
    DrawText(line, 492, 232, 5, 5, C_TEXT);
    snprintf(line, sizeof(line), "%s %02d %s %04d", kWday[gt.tm_wday % 7], gt.tm_mday,
             kMon[gt.tm_mon % 12], gt.tm_year + 1900);
    DrawText(line, 492, 306, 2, 3, C_MUTED);
    for (i = 0; i < 2; i++) {
        FillRect(116 + i * 376, 214, 300, 1, C_DIM);
    }
}

static void DrawSystemScreen(void)
{
    static const char *lines[] = {
        "OPENHARMONY 5.0.3 SMALL SYSTEM",
        "LITEOS-A  ARM VIRT  CORTEX-A7",
        "DISPLAY 960X480 VIRTIO-GPU",
        "DIRECT FRAMEBUFFER  NO COMPOSITOR",
        "SIX BUILT-IN LIGHTWEIGHT SCREENS",
        "QEMU TCG VERIFIED BY GITHUB ACTIONS"
    };
    int i;
    DrawAppHeader(5);
    FillRect(96, 158, WIDTH - 192, 244, C_PANEL);
    StrokeRect(96, 158, WIDTH - 192, 244, C_EDGE);
    for (i = 0; i < 6; i++) {
        DrawText(lines[i], 124, 184 + i * 34, 2, 3, i == 0 ? C_ACCENT : C_TEXT);
    }
}

static void DrawTileScreen(int which)
{
    FillRect(0, 0, WIDTH, HEIGHT, C_BG);
    switch (which) {
        case 0: DrawNotesScreen(); break;
        case 1: DrawCalculatorScreen(); break;
        case 2: DrawFilesScreen(); break;
        case 3: DrawClockScreen(); break;
        case 4: DrawWebScreen(); break;
        default: DrawSystemScreen(); break;
    }
    DrawAppFooter();
}

static void DrawFrame(void)
{
    if (g_screen == 0) {
        DrawDesktop();
    } else {
        DrawTileScreen(g_screen - 1);
    }
    DrawPointer(g_ptrX, g_ptrY);
}

/* ---------- input ---------- */

/* evdev-style record as the HDF input driver emits it on 32-bit: two 32-bit time
 * fields, type, code, value. 16 bytes. */
struct InputEventRec {
    int32_t sec;
    int32_t usec;
    uint16_t type;
    uint16_t code;
    int32_t value;
};

#define EV_SYN 0x00
#define EV_KEY 0x01
#define EV_ABS 0x03
#define EV_REL 0x02
#define ABS_X 0x00
#define ABS_Y 0x01
#define REL_X 0x00
#define REL_Y 0x01
#define BTN_LEFT 0x110
#define BTN_TOUCH 0x14a
#define ABS_MT_POSITION_X 0x35
#define ABS_MT_POSITION_Y 0x36

static void HandleEvent(uint16_t type, uint16_t code, int32_t value)
{
    g_events++;
    if (type == EV_ABS) {
        if (code == ABS_X || code == ABS_MT_POSITION_X) {
            g_ptrX = (int)((int64_t)value * WIDTH / 32767);
            if (g_ptrX < 0) {
                g_ptrX = 0;
            }
            if (g_ptrX > WIDTH - 1) {
                g_ptrX = WIDTH - 1;
            }
            g_ptrSeen = 1;
        } else if (code == ABS_Y || code == ABS_MT_POSITION_Y) {
            g_ptrY = (int)((int64_t)value * HEIGHT / 32767);
            if (g_ptrY < 0) {
                g_ptrY = 0;
            }
            if (g_ptrY > HEIGHT - 1) {
                g_ptrY = HEIGHT - 1;
            }
            g_ptrSeen = 1;
        }
    } else if (type == EV_REL) {
        if (code == REL_X) {
            g_ptrX += value;
        } else if (code == REL_Y) {
            g_ptrY += value;
        }
        if (g_ptrX < 0) {
            g_ptrX = 0;
        }
        if (g_ptrX > WIDTH - 1) {
            g_ptrX = WIDTH - 1;
        }
        if (g_ptrY < 0) {
            g_ptrY = 0;
        }
        if (g_ptrY > HEIGHT - 1) {
            g_ptrY = HEIGHT - 1;
        }
        g_ptrSeen = 1;
    } else if (type == EV_KEY) {
        if (code == 42 || code == 54) {
            g_shift = (value != 0);
        } else if ((code == BTN_LEFT || code == BTN_TOUCH) && value == 1) {
            g_clickX = g_ptrX;
            g_clickY = g_ptrY;
            g_clicks++;
        } else if (code < 0x100 && value == 1) {
            g_lastKey = code;
            g_keys++;
        }
    }
}

static void *InputThread(void *arg)
{
    static const char *kPaths[] = {
        "/dev/cyberinput",
        "/dev/hdf/event2", "/dev/hdf/event3", "/dev/hdf/event1", "/dev/hdf/event0",
        "/dev/input/event0", "/dev/input/event1",
    };
    struct InputEventRec evs[16];
    size_t i;

    (void)arg;
    for (i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); i++) {
        int fd = open(kPaths[i], O_RDONLY);
        if (fd < 0) {
            continue;
        }
        snprintf(g_inputName, sizeof(g_inputName), "%s", kPaths[i] + 5);
        g_inputFd = fd;
        printf("cybermode: input %s opened\n", kPaths[i]);
        for (;;) {
            ssize_t n = read(fd, evs, sizeof(evs));
            if (n <= 0) {
                usleep(10 * 1000);
                continue;
            }
            ssize_t cnt = n / (ssize_t)sizeof(struct InputEventRec);
            ssize_t k;
            for (k = 0; k < cnt; k++) {
                if (g_events < 40) {
                    printf("cybermode: ev t=%u c=%u v=%d\n",
                           evs[k].type, evs[k].code, evs[k].value);
                }
                HandleEvent(evs[k].type, evs[k].code, evs[k].value);
            }
        }
    }
    printf("cybermode: no input device node found\n");
    return NULL;
}

/* ---------- click handling ---------- */

static void HandleClick(int x, int y)
{
    int i;
    if (g_screen == 0) {
        for (i = 0; i < TILE_COUNT; i++) {
            struct Rect r = TileRect(i);
            if (InRect(&r, x, y)) {
                g_selected = i;
                g_screen = i + 1;
                if (i == 0) {
                    LoadNotes();
                } else if (i == 2) {
                    LoadNotes();
                    LoadFiles();
                    printf("cybermode: files notes bytes %lu\n", (unsigned long)g_notesLen);
                }
                printf("cybermode: open %s\n", kTileNames[i]);
                return;
            }
        }
    } else if (g_screen == 2 && x >= 316 && x < 316 + 4 * 82 &&
               y >= 218 && y < 218 + 4 * 46) {
        static const char *keys[4][4] = {
            {"7", "8", "9", "/"}, {"4", "5", "6", "*"},
            {"1", "2", "3", "-"}, {"C", "0", "=", "+"}
        };
        int row = (y - 218) / 46;
        int col = (x - 316) / 82;
        int bx = 316 + col * 82;
        int by = 218 + row * 46;
        if (x < bx + 70 && y < by + 38) {
            CalcInput(keys[row][col][0]);
        }
    } else if (g_screen == 3) {
        if (g_filePreviewOpen && x >= 756 && x < 868 && y >= 156 && y < 186) {
            g_filePreviewOpen = 0;
            printf("cybermode: files list\n");
        } else if (!g_filePreviewOpen && g_filesAvailable && x >= 64 && x < 896 &&
                   y >= 188 && y < 188 + g_fileCount * 24) {
            int row = (y - 188) / 24;
            if (g_fileTypes[row] == 'D') {
                printf("cybermode: files directory %s\n", g_fileNames[row]);
            } else {
                OpenFilePreview(row);
            }
        } else {
            struct Rect back = BackRect();
            if (InRect(&back, x, y) || y >= 444) {
                printf("cybermode: back to desktop\n");
                g_screen = 0;
            }
        }
    } else if (g_screen == 5) {
        if (y >= 150 && y < 194 && x >= 810 && x < 888) {
            StartBrowserLoad();
        } else if (y >= 150 && y < 194 && x >= 72 && x < 804) {
            pthread_mutex_lock(&g_browserMutex);
            if (!g_browserLoading) {
                g_browserAddress[0] = '\0';
                g_browserEditing = 1;
                snprintf(g_browserStatus, sizeof(g_browserStatus), "TYPE HTTPS ADDRESS");
                snprintf(g_browserText, sizeof(g_browserText),
                         "ENTER A HOSTNAME OR HTTPS URL, THEN PRESS ENTER");
            }
            pthread_mutex_unlock(&g_browserMutex);
        } else {
            struct Rect back = BackRect();
            if (InRect(&back, x, y) || y >= 444) {
                printf("cybermode: back to desktop\n");
                g_screen = 0;
            }
        }
    } else {
        struct Rect back = BackRect();
        if (InRect(&back, x, y) || y >= 444) {
            printf("cybermode: back to desktop\n");
            g_screen = 0;
        }
    }
}

static void HandleKey(int code)
{
    if (code >= 2 && code < 2 + TILE_COUNT && g_screen == 0) { /* 1..6 */
        g_selected = code - 2;
        g_screen = code - 1;
        if (g_screen == 1) {
            LoadNotes();
        }
        printf("cybermode: key opens %s\n", kTileNames[code - 2]);
    } else if (code == 1 || code == 158) { /* ESC or BACK */
        if (g_screen == 3 && g_filePreviewOpen) {
            g_filePreviewOpen = 0;
            printf("cybermode: files list\n");
        } else {
            g_screen = 0;
            printf("cybermode: key back\n");
        }
    } else {
        AppKey(code);
    }
}

int main(void)
{
    int fd = open(FB_PATH, O_RDWR, 0);
    if (fd < 0) {
        printf("cybermode: open %s failed: %d\n", FB_PATH, errno);
        return 1;
    }
    void *map = mmap(NULL, FB_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED || map == NULL) {
        printf("cybermode: mmap failed: %d\n", errno);
        close(fd);
        return 1;
    }
    g_fb = (uint32_t *)map;
    printf("cybermode: /dev/fb0 mapped at %p, %dx%d\n", map, WIDTH, HEIGHT);

    RtcOpen();
    LoadNotes();

    pthread_t th;
    pthread_t netTh;
    pthread_t httpsTh;
    pthread_create(&th, NULL, InputThread, NULL);
    if (mbedtls_platform_set_time(MbedtlsTimeNow) != 0) {
        printf("cybermode: mbedTLS RTC clock setup failed\n");
    } else {
        printf("cybermode: mbedTLS RTC clock set to %lu\n", (unsigned long)RtcNow());
    }
    if (pthread_create(&netTh, NULL, NetworkProbeThread, NULL) != 0) {
        g_netProbeStatus = -1;
        printf("cybermode: netprobe thread could not start\n");
    }
    if (pthread_create(&httpsTh, NULL, HttpsFetchThread, NULL) != 0) {
        g_webStatus = -1;
        printf("cybermode: https fetch thread could not start\n");
    }

    int tick = 0;
    int lastClicks = 0;
    int lastKeys = 0;
    int lastHover = -2;
    for (;;) {
        int hover = -1;
        int i;
        if (g_screen == 0) {
            for (i = 0; i < TILE_COUNT; i++) {
                struct Rect r = TileRect(i);
                if (InRect(&r, g_ptrX, g_ptrY)) {
                    hover = i;
                }
            }
        }
        if (hover != lastHover) {
            lastHover = hover;
            g_hover = hover;
        }
        if (g_clicks != lastClicks) {
            lastClicks = g_clicks;
            HandleClick(g_clickX, g_clickY);
        }
        if (g_keys != lastKeys) {
            lastKeys = g_keys;
            HandleKey(g_lastKey);
        }
        DrawFrame();
        if ((tick % 20) == 0) {
            printf("cybermode: frame %d ptr %d,%d ev %d clicks %d keys %d screen %d\n",
                   tick, g_ptrX, g_ptrY, g_events, g_clicks, g_keys, g_screen);
        }
        tick++;
        usleep(60 * 1000);
    }
    return 0;
}
