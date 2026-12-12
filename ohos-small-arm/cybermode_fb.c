/*
 * Cybermode framebuffer UI for OpenHarmony LiteOS-A on QEMU ARM (board arm_virt).
 *
 * No OpenHarmony graphics framework, no service manager, no window manager:
 * this opens /dev/fb0 (registered by device/qemu/drivers/virtio/virtgpu.c via
 * fb_register), maps the virtio-gpu scanout with mmap, and writes pixels. The
 * driver refreshes the host every GPU_DFT_RATE ms with a timer, so a plain
 * memory write is enough to change what QEMU shows.
 *
 * Pixel format is the virtio-gpu B8G8R8X8 little-endian word, so the uint32 we
 * store as 0x00RRGGBB lands in memory as B,G,R,0.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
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
#define C_EDGE 0x001E3A4Au
#define C_ACCENT 0x0019D2C8u
#define C_DIM 0x002A4553u
#define C_TEXT 0x00CFE9E6u
#define C_MUTED 0x006C8B96u

static uint32_t *g_fb = NULL;

static void FillRect(int x, int y, int w, int h, uint32_t color)
{
    int i;
    int j;
    for (j = y; j < y + h; j++) {
        if (j < 0 || j >= HEIGHT) {
            continue;
        }
        uint32_t *row = g_fb + j * WIDTH;
        for (i = x; i < x + w; i++) {
            if (i < 0 || i >= WIDTH) {
                continue;
            }
            /* the scanout is R,G,B,X in memory: swap the red and blue bytes */
            row[i] = ((color & 0xFFu) << 16) | (color & 0xFF00u) | ((color >> 16) & 0xFFu);
        }
    }
}

/* 5x7 block font, low 5 bits per row, bit 4 leftmost */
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
    {'%', {0x18, 0x19, 0x02, 0x04, 0x08, 0x13, 0x03}},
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
    return kGlyphs[36].rows; /* space */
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
    for (const char *p = s; *p != '\0'; p++) {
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

static void Tile(int x, int y, int w, int h, const char *label, const char *value)
{
    FillRect(x, y, w, h, C_PANEL);
    FillRect(x, y, 3, h, C_ACCENT);
    FillRect(x + w - 1, y, 1, h, C_EDGE);
    FillRect(x, y + h - 1, w, 1, C_EDGE);
    DrawText(label, x + 16, y + 16, 2, 3, C_MUTED);
    DrawText(value, x + 16, y + 52, 3, 4, C_TEXT);
}

static void DrawFrame(int tick)
{
    int i;
    /* background and top rule */
    FillRect(0, 0, WIDTH, HEIGHT, C_BG);
    FillRect(24, 34, WIDTH - 48, 2, C_DIM);

    /* wordmark */
    {
        const char *name = "CYBERMODE";
        int wmW = TextWidth(name, 6, 8);
        int x = (WIDTH - wmW) / 2;
        DrawText(name, x, 62, 6, 8, C_ACCENT);
        FillRect(x, 62 + 7 * 6 + 10, wmW, 2, C_ACCENT);
        DrawText("LITEOS-A DIRECT FRAMEBUFFER", (WIDTH - TextWidth("LITEOS-A DIRECT FRAMEBUFFER", 2, 3)) / 2,
                 62 + 7 * 6 + 26, 2, 3, C_MUTED);
    }

    /* four tiles */
    {
        const int tileW = 210;
        const int tileH = 140;
        const int gapX = 18;
        const int y = 180;
        int x0 = (WIDTH - (4 * tileW + 3 * gapX)) / 2;
        Tile(x0 + 0 * (tileW + gapX), y, tileW, tileH, "DISPLAY", "960X480");
        Tile(x0 + 1 * (tileW + gapX), y, tileW, tileH, "KERNEL", "LITEOS-A");
        char frameVal[8];
        int fv = tick % 1000;
        int fd2 = 0;
        char fdg[4];
        if (fv == 0) {
            fdg[fd2++] = '0';
        }
        while (fv > 0) {
            fdg[fd2++] = (char)('0' + fv % 10);
            fv /= 10;
        }
        int k = 0;
        while (fd2 > 0) {
            frameVal[k++] = fdg[--fd2];
        }
        frameVal[k] = '\0';
        Tile(x0 + 2 * (tileW + gapX), y, tileW, tileH, "FRAME", frameVal);
        Tile(x0 + 3 * (tileW + gapX), y, tileW, tileH, "INPUT", "NONE");
    }

    /* footer with a live counter and the scanner */
    FillRect(24, 404, WIDTH - 48, 1, C_DIM);
    {
        char buf[64];
        int n = 0;
        const char *prefix = "FRAME ";
        while (prefix[n] != '\0') {
            buf[n] = prefix[n];
            n++;
        }
        int v = tick;
        char digits[12];
        int d = 0;
        if (v == 0) {
            digits[d++] = '0';
        }
        while (v > 0) {
            digits[d++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (d > 0) {
            buf[n++] = digits[--d];
        }
        buf[n] = '\0';
        DrawText(buf, 24, 420, 2, 3, C_MUTED);
    }
    {
        int x = 24 + ((tick * 7) % (WIDTH - 60));
        FillRect(x, 452, 12, 6, C_ACCENT);
        FillRect(24, 452, WIDTH - 48, 1, C_EDGE);
        for (i = 0; i < 4; i++) {
            FillRect(24 + i * ((WIDTH - 48) / 4), 458, 2, 2, C_DIM);
        }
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
    printf("cybermode: /dev/fb0 mapped at %p, %dx%d, %d bpp\n", map, WIDTH, HEIGHT, BPP * 8);

    int tick = 0;
    for (;;) {
        DrawFrame(tick++);
        if ((tick % 20) == 0) {
            printf("cybermode: frame %d\n", tick);
        }
        usleep(120 * 1000);
    }
    return 0;
}
