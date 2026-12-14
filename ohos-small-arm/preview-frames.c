/* Host-side preview harness: compiles the exact app source and renders the frames
 * the QEMU run would show, so the UI can be inspected before spending a build. */
#define CYBERMODE_PREVIEW 1
#include "cybermode_fb.c"

static void WritePPM(const char *path)
{
    FILE *f = fopen(path, "wb");
    int y;
    int x;
    if (f == NULL) {
        printf("cannot write %s\n", path);
        exit(1);
    }
    fprintf(f, "P6\n%d %d\n255\n", WIDTH, HEIGHT);
    for (y = 0; y < HEIGHT; y++) {
        for (x = 0; x < WIDTH; x++) {
            uint32_t v = g_back[(size_t)y * WIDTH + x];
            unsigned char px[3];
            px[0] = (unsigned char)(v & 0xFFu);
            px[1] = (unsigned char)((v >> 8) & 0xFFu);
            px[2] = (unsigned char)((v >> 16) & 0xFFu);
            fwrite(px, 1, 3, f);
        }
    }
    fclose(f);
}

static void Compose(void)
{
    ClipAll();
    DrawScene();
    DrawOverlays();
    ClipAll();
}

static void Shot(const char *dir, const char *name)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s.ppm", dir, name);
    Compose();
    WritePPM(path);
    printf("wrote %s\n", path);
}

/* the same integer mapping the app uses for an absolute pointer event */
static int FracToPixelX(double f)
{
    int v = (int)(f * 0x7FFF);
    return v * WIDTH / 32767;
}

static int FracToPixelY(double f)
{
    int v = (int)(f * 0x7FFF);
    return v * HEIGHT / 32767;
}

static void Tap(double fx, double fy)
{
    int x = FracToPixelX(fx);
    int y = FracToPixelY(fy);
    g_ptrX = x;
    g_ptrY = y;
    HitTest(x, y);
    printf("  tap %.3f,%.3f -> px %d,%d -> hit kind=%d index=%d\n", fx, fy, x, y, g_hitKind,
           g_hitIndex);
    HandleClick(x, y);
}

static void TapPx(int x, int y)
{
    Tap((double)x / (double)WIDTH, (double)y / (double)HEIGHT);
}

static void Press(int code)
{
    printf("  key %d\n", code);
    HandleKey(code);
}

static void Type(const char *s)
{
    static const char letters[26] = {'Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P',
                                     'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L',
                                     'Z', 'X', 'C', 'V', 'B', 'N', 'M'};
    static const int letterCodes[26] = {16, 17, 18, 19, 20, 21, 22, 23, 24, 25,
                                        30, 31, 32, 33, 34, 35, 36, 37, 38,
                                        44, 45, 46, 47, 48, 49, 50};
    const char *p;
    for (p = s; *p != '\0'; p++) {
        char c = *p;
        int i;
        if (c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        for (i = 0; i < 26; i++) {
            if (letters[i] == c) {
                Press(letterCodes[i]);
            }
        }
    }
}

int main(int argc, char **argv)
{
    const char *dir = argc > 2 ? argv[2] : "/tmp/ui/frames";
    RtcOpen();
    LoadNotes();
    printf("notes loaded: %lu bytes\n", (unsigned long)g_notesLen);
    LogUiRects();

    if (argc > 1 && strcmp(argv[1], "hit") == 0) {
        int x = atoi(argv[2]);
        int y = atoi(argv[3]);
        HitTest(x, y);
        printf("hit kind=%d index=%d\n", g_hitKind, g_hitIndex);
        return 0;
    }
    if (argc > 1 && strcmp(argv[1], "frac") == 0) {
        double fx = atof(argv[2]);
        double fy = atof(argv[3]);
        printf("px %d,%d\n", FracToPixelX(fx), FracToPixelY(fy));
        return 0;
    }

    /* the CI interaction sequence, against the same code the image runs.
     * Taps are computed from the layout rects, so the harness follows the UI. */
    g_screen = SCREEN_HOME;
    g_ptrX = 480;
    g_ptrY = 300;
    Shot(dir, "01-desktop");

    TapPx(StartRect().x + StartRect().w / 2, StartRect().y + StartRect().h / 2);
    Shot(dir, "02-startmenu");

    TapPx(MenuItemRect(0).x + MenuItemRect(0).w / 2, MenuItemRect(0).y + MenuItemRect(0).h / 2);
    printf("  screen after menu pick: %d\n", g_screen);
    Press(28);
    Type("HELLO");
    {
        int i;
        for (i = 1; i <= 14; i++) {
            char line[16];
            Press(28);
            snprintf(line, sizeof(line), "LINE%02dOK", i);
            Type(line);
        }
    }
    Shot(dir, "03-notes-long");

    TapPx(CloseRect().x + CloseRect().w / 2, CloseRect().y + CloseRect().h / 2);
    printf("  screen after close: %d\n", g_screen);
    Shot(dir, "04-desktop-closed");

    TapPx(StartRect().x + StartRect().w / 2, StartRect().y + StartRect().h / 2);
    TapPx(MenuItemRect(1).x + MenuItemRect(1).w / 2, MenuItemRect(1).y + MenuItemRect(1).h / 2);
    Shot(dir, "05-calculator");
    TapPx(CalcKeyRect(0, 0).x + 100, CalcKeyRect(0, 0).y + 20);
    TapPx(CalcKeyRect(3, 3).x + 100, CalcKeyRect(3, 3).y + 20);
    TapPx(CalcKeyRect(1, 1).x + 100, CalcKeyRect(1, 1).y + 20);
    TapPx(CalcKeyRect(3, 2).x + 100, CalcKeyRect(3, 2).y + 20);
    printf("  calculator display: %s\n", g_calcDisplay);
    Shot(dir, "06-calculator-result");
    TapPx(CloseRect().x + CloseRect().w / 2, CloseRect().y + CloseRect().h / 2);

    TapPx(StartRect().x + StartRect().w / 2, StartRect().y + StartRect().h / 2);
    TapPx(MenuItemRect(2).x + MenuItemRect(2).w / 2, MenuItemRect(2).y + MenuItemRect(2).h / 2);
    Shot(dir, "07-files");
    {
        int row = -1;
        int i;
        for (i = 0; i < g_fileCount; i++) {
            if (strcmp(g_fileNames[i], "notes.txt") == 0) {
                row = i;
            }
        }
        if (row >= 0) {
            TapPx(FileRowRect(row).x + 100, FileRowRect(row).y + 14);
        }
    }
    printf("  preview open=%d name=%s len=%lu\n", g_filePreviewOpen, g_filePreviewName,
           (unsigned long)g_filePreviewLen);
    Shot(dir, "08-files-preview");
    TapPx(ListButtonRect().x + ListButtonRect().w / 2, ListButtonRect().y + ListButtonRect().h / 2);
    Shot(dir, "09-files-list");
    {
        int row = -1;
        int i;
        for (i = 0; i < g_fileCount; i++) {
            if (g_fileTypes[i] == 'D') {
                row = i;
                break;
            }
        }
        if (row >= 0) {
            TapPx(FileRowRect(row).x + 100, FileRowRect(row).y + 14);
            Shot(dir, "10-files-dir");
            TapPx(FileRowRect(0).x + 100, FileRowRect(0).y + 14);
        }
    }
    TapPx(CloseRect().x + CloseRect().w / 2, CloseRect().y + CloseRect().h / 2);

    TapPx(StartRect().x + StartRect().w / 2, StartRect().y + StartRect().h / 2);
    TapPx(MenuItemRect(3).x + MenuItemRect(3).w / 2, MenuItemRect(3).y + MenuItemRect(3).h / 2);
    Shot(dir, "11-clock");
    TapPx(CloseRect().x + CloseRect().w / 2, CloseRect().y + CloseRect().h / 2);

    TapPx(StartRect().x + StartRect().w / 2, StartRect().y + StartRect().h / 2);
    TapPx(MenuItemRect(4).x + MenuItemRect(4).w / 2, MenuItemRect(4).y + MenuItemRect(4).h / 2);
    Shot(dir, "12-system");
    TapPx(CloseRect().x + CloseRect().w / 2, CloseRect().y + CloseRect().h / 2);
    printf("  screen at end: %d\n", g_screen);
    Shot(dir, "13-desktop-end");
    return 0;
}
