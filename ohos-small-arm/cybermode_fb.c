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
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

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

#define TILE_COUNT 4
#define TASKBAR_Y 432
#define TASKBAR_H 48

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

static const char *kTileNames[TILE_COUNT] = {"DISPLAY", "KERNEL", "INPUT", "CLOCK"};
static const char *kTileValues[TILE_COUNT] = {"FB0 960X480", "LITEOS-A", "VIRTIO", "CAIRO"};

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
    int tileW = 200;
    int gap = 20;
    int x0 = (WIDTH - (TILE_COUNT * tileW + (TILE_COUNT - 1) * gap)) / 2;
    r.x = x0 + i * (tileW + gap);
    r.y = 150;
    r.w = tileW;
    r.h = 120;
    return r;
}

static int InRect(const struct Rect *r, int x, int y)
{
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static struct Rect BackRect(void)
{
    struct Rect r = {24, 60, 110, 34};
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

static void DrawDesktop(void)
{
    char line[64];
    int i;

    FillRect(0, 0, WIDTH, HEIGHT, C_BG);

    /* header */
    DrawText("CYBERMODE", 24, 22, 4, 6, C_ACCENT);
    ClockText(line, sizeof(line));
    DrawTextRight(line, WIDTH - 24, 26, 4, 5, C_TEXT);
    FillRect(24, 58, WIDTH - 48, 2, C_DIM);

    /* launcher row */
    for (i = 0; i < TILE_COUNT; i++) {
        struct Rect r = TileRect(i);
        int active = (i == g_hover);
        FillRect(r.x, r.y, r.w, r.h, active ? C_PANEL_HI : C_PANEL);
        FillRect(r.x, r.y, 3, r.h, (i == g_selected) ? C_ACCENT : C_EDGE);
        StrokeRect(r.x, r.y, r.w, r.h, (i == g_selected) ? C_ACCENT : C_EDGE);
        DrawText(kTileNames[i], r.x + 16, r.y + 18, 2, 3, C_MUTED);
        DrawText(kTileValues[i], r.x + 16, r.y + 52, 3, 4, C_TEXT);
        snprintf(line, sizeof(line), "#%d", i + 1);
        DrawTextRight(line, r.x + r.w - 12, r.y + 18, 2, 3, C_DIM);
    }

    DrawText("CLICK A TILE OR PRESS 1-4", 24, 300, 2, 3, C_MUTED);

    /* taskbar */
    FillRect(0, TASKBAR_Y, WIDTH, TASKBAR_H, C_PANEL);
    FillRect(0, TASKBAR_Y, WIDTH, 1, C_EDGE);
    snprintf(line, sizeof(line), "INPUT %s", g_inputFd >= 0 ? g_inputName : "NONE");
    DrawText(line, 16, TASKBAR_Y + 10, 2, 3, g_inputFd >= 0 ? C_TEXT : C_WARN);
    snprintf(line, sizeof(line), "X%03d Y%03d", g_ptrX, g_ptrY);
    DrawText(line, 16, TASKBAR_Y + 28, 2, 3, C_MUTED);
    snprintf(line, sizeof(line), "EV %d  CLICK %d  KEY %d", g_events, g_clicks, g_keys);
    DrawText(line, 300, TASKBAR_Y + 10, 2, 3, C_MUTED);
    snprintf(line, sizeof(line), "SCREEN %s", g_screen == 0 ? "DESKTOP" : kTileNames[g_screen - 1]);
    DrawText(line, 300, TASKBAR_Y + 28, 2, 3, C_MUTED);
    DrawTextRight("CYBERMODE 0.3", WIDTH - 16, TASKBAR_Y + 18, 2, 3, C_DIM);
}

static void DrawTileScreen(int which)
{
    char line[64];
    struct Rect back = BackRect();
    int i;

    FillRect(0, 0, WIDTH, HEIGHT, C_BG);
    FillRect(back.x, back.y, back.w, back.h, C_PANEL);
    StrokeRect(back.x, back.y, back.w, back.h, C_ACCENT);
    DrawText("< BACK", back.x + 14, back.y + 10, 2, 3, C_TEXT);

    DrawText(kTileNames[which], 160, 62, 5, 7, C_ACCENT);
    FillRect(160, 62 + 7 * 5 + 10, TextWidth(kTileNames[which], 5, 7), 2, C_ACCENT);

    for (i = 0; i < 4; i++) {
        int y = 140 + i * 46;
        FillRect(160, y, WIDTH - 320, 1, C_DIM);
        switch (which) {
            case 0:
                snprintf(line, sizeof(line), "%s",
                         i == 0 ? "DEVICE /DEV/FB0 VIA VIRTIO-GPU" :
                         i == 1 ? "MAP 960X480X32 UNCACHED" :
                         i == 2 ? "DRIVER REFRESHES HOST ON A TIMER" :
                                  "NO FRAMEWORK, NO COMPOSITOR");
                break;
            case 1:
                snprintf(line, sizeof(line), "%s",
                         i == 0 ? "KERNEL HUAWEI LITEOS-A" :
                         i == 1 ? "PRODUCT QEMU_SMALL_SYSTEM_DEMO" :
                         i == 2 ? "BOARD ARM_VIRT CORTEX-A7" :
                                  "IMAGE 1.2MB KERNEL + 20MB ROOTFS");
                break;
            case 2:
                snprintf(line, sizeof(line), "%s",
                         i == 0 ? "VIRTIO-TABLET AND VIRTIO-KEYBOARD" :
                         i == 1 ? "READ ON THE /DEV/CYBERINPUT RING" :
                         i == 2 ? "POINTER HIT-TESTS OUR OWN RECTS" :
                                  "NO SERVICE MANAGER IN THE PATH");
                break;
            default: {
                time_t utc = RtcNow();
                struct tm lt;
                struct tm gt;
                int off = CAIRO_STD_OFFSET;

                if (utc == 0) {
                    utc = time(NULL);
                }
                CairoNow(utc, &lt, &off);
                if (gmtime_r(&utc, &gt) == NULL) {
                    gt = lt;
                }
                if (i == 0) {
                    snprintf(line, sizeof(line), "LOCAL AFRICA/CAIRO UTC+%d%s", off / 3600,
                             (off == CAIRO_DST_OFFSET) ? " DST" : "");
                } else if (i == 1) {
                    snprintf(line, sizeof(line), "%s %02d %s %04d  %02d:%02d:%02d",
                             kWday[lt.tm_wday % 7], lt.tm_mday, kMon[lt.tm_mon % 12],
                             lt.tm_year + 1900, lt.tm_hour, lt.tm_min, lt.tm_sec);
                } else if (i == 2) {
                    snprintf(line, sizeof(line), "UTC %s %02d %s %04d  %02d:%02d:%02d",
                             kWday[gt.tm_wday % 7], gt.tm_mday, kMon[gt.tm_mon % 12],
                             gt.tm_year + 1900, gt.tm_hour, gt.tm_min, gt.tm_sec);
                } else {
                    snprintf(line, sizeof(line), "PL031 RTC VIA /DEV/MEM");
                }
                break;
            }
        }
        DrawText(line, 160, y + 14, 2, 3, C_TEXT);
    }
    ClockText(line, sizeof(line));
    DrawTextRight(line, WIDTH - 24, 26, 3, 4, C_TEXT);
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
        if ((code == BTN_LEFT || code == BTN_TOUCH) && value == 1) {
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
                printf("cybermode: open %s\n", kTileNames[i]);
                return;
            }
        }
    } else {
        struct Rect back = BackRect();
        if (InRect(&back, x, y)) {
            printf("cybermode: back to desktop\n");
            g_screen = 0;
        }
    }
}

static void HandleKey(int code)
{
    if (code >= 2 && code <= 5 && g_screen == 0) { /* 1..4 */
        g_selected = code - 2;
        g_screen = code - 1;
        printf("cybermode: key opens %s\n", kTileNames[code - 2]);
    } else if (code == 1 || code == 158) { /* ESC or BACK */
        g_screen = 0;
        printf("cybermode: key back\n");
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

    pthread_t th;
    pthread_create(&th, NULL, InputThread, NULL);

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
