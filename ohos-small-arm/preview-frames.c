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
    g_anim = 0; /* settled frame, as the QEMU screenshots are */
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
        g_shift = (c >= 'A' && c <= 'Z');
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

/* press on a rect, drag to a target pixel, release: the same sequence QMP sends */
static void DragTo(int x0, int y0, int x1, int y1)
{
    int i;
    g_ptrX = x0;
    g_ptrY = y0;
    HitTest(x0, y0);
    printf("  press %d,%d hit kind=%d\n", x0, y0, g_hitKind);
    g_btnDown = 1;
    g_clicks++;
    HandleClick(x0, y0);
    for (i = 1; i <= 8; i++) {
        g_ptrX = x0 + (x1 - x0) * i / 8;
        g_ptrY = y0 + (y1 - y0) * i / 8;
        DragUpdate();
    }
    g_btnDown = 0;
    EndDrag();
    printf("  window now %d,%d screen %d\n", g_winX, g_winY, g_screen);
}

static void OpenFromMenu(int index)
{
    TapPx(StartRect().x + StartRect().w / 2, StartRect().y + StartRect().h / 2);
    TapPx(MenuItemRect(index).x + MenuItemRect(index).w / 2,
          MenuItemRect(index).y + MenuItemRect(index).h / 2);
}

static void Check(int cond, const char *what)
{
    printf("  check %s: %s\n", what, cond ? "ok" : "FAIL");
    if (!cond) {
        exit(1);
    }
}

static long NearBlackPixels(void)
{
    long n = 0;
    int i;
    for (i = 0; i < WIDTH * HEIGHT; i++) {
        uint32_t v = g_back[i];
        int r = (int)(v & 0xFFu);
        int g = (int)((v >> 8) & 0xFFu);
        int b = (int)((v >> 16) & 0xFFu);
        if (r < 16 && g < 24 && b < 32) {
            n++;
        }
    }
    return n;
}

static void CloseByX(void)
{
    TapPx(CloseRect().x + CloseRect().w / 2, CloseRect().y + CloseRect().h / 2);
}

static void ClickSetting(int index)
{
    struct Rect r = SettingButtonRect(index);
    TapPx(r.x + r.w / 2, r.y + r.h / 2);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 2 ? argv[2] : "/tmp/ui/frames";
    RtcOpen();
    LoadNotes();
    LoadSettings();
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

    /* drag the window by its title bar, then prove the clamp stops it at the edge */
    {
        struct Rect t = TitleRect();
        DragTo(t.x + 300, t.y + 16, t.x + 360, t.y + 56);
    }
    Shot(dir, "04-window-dragged");
    {
        struct Rect t = TitleRect();
        DragTo(t.x + 300, t.y + 16, 940, 470);
    }
    printf("  clamp check: window %d,%d (max %d,%d)\n", g_winX, g_winY, WIDTH - WIN_W,
           TASKBAR_Y - WIN_H);
    CloseByX();
    printf("  screen after close: %d\n", g_screen);
    Shot(dir, "05-desktop-closed");

    OpenFromMenu(1);
    Shot(dir, "06-calculator");
    {
        struct Rect k;
        k = CalcKeyRect(2, 2);
        TapPx(k.x + k.w / 2, k.y + k.h / 2);
        k = CalcKeyRect(3, 3);
        TapPx(k.x + k.w / 2, k.y + k.h / 2);
        k = CalcKeyRect(1, 0);
        TapPx(k.x + k.w / 2, k.y + k.h / 2);
        k = CalcKeyRect(3, 2);
        TapPx(k.x + k.w / 2, k.y + k.h / 2);
    }
    printf("  calculator display: %s\n", g_calcDisplay);
    Shot(dir, "07-calculator-result");
    CloseByX();

    OpenFromMenu(2);
    Shot(dir, "08-files");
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
    Shot(dir, "09-files-preview");
    TapPx(ListButtonRect().x + ListButtonRect().w / 2, ListButtonRect().y + ListButtonRect().h / 2);
    Shot(dir, "10-files-list");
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
            Shot(dir, "11-files-dir");
            TapPx(FileRowRect(0).x + 100, FileRowRect(0).y + 14);
        }
    }
    CloseByX();

    OpenFromMenu(3);
    Shot(dir, "12-clock");
    CloseByX();

    OpenFromMenu(4);
    Shot(dir, "13-system");
    CloseByX();

    OpenFromMenu(5);
    Shot(dir, "14-settings");
    ClickSetting(1); /* amber */
    ClickSetting(4); /* 12 hour */
    ClickSetting(6); /* hide the desktop cards */
    Shot(dir, "15-settings-changed");
    CloseByX();
    printf("  accent=%d clock24=%d cards=%d\n", g_accentSel, g_clock24, g_showCards);
    Shot(dir, "16-desktop-amber");

    /* what a reboot does: the file on the storage partition is read back */
    LoadSettings();
    printf("  after reload accent=%d clock24=%d cards=%d\n", g_accentSel, g_clock24, g_showCards);
    Shot(dir, "17-reboot-desktop");

    /* V12 window manager: minimise to the dock, restore, maximise, exit */
    OpenFromMenu(0);
    TapPx(MinimizeRect().x + MinimizeRect().w / 2, MinimizeRect().y + MinimizeRect().h / 2);
    printf("  after minimize screen=%d minimized=%d\n", g_screen, g_minimized[0]);
    Shot(dir, "18-minimized");
    TapPx(DockRect(0).x + DockRect(0).w / 2, DockRect(0).y + DockRect(0).h / 2);
    printf("  after dock restore screen=%d\n", g_screen);
    TapPx(MaximizeRect().x + MaximizeRect().w / 2, MaximizeRect().y + MaximizeRect().h / 2);
    printf("  after maximize win=%d,%d %dx%d max=%d\n", g_winX, g_winY, g_winW, g_winH, g_winMax);
    Check(g_winX == 12 && g_winW == 936 && g_winH == 384, "maximise fills the desktop");
    Shot(dir, "19-maximized");
    TapPx(MaximizeRect().x + MaximizeRect().w / 2, MaximizeRect().y + MaximizeRect().h / 2);
    printf("  after restore win=%d,%d %dx%d max=%d\n", g_winX, g_winY, g_winW, g_winH, g_winMax);
    TapPx(ExitRect().x + ExitRect().w / 2, ExitRect().y + ExitRect().h / 2);
    printf("  after exit screen=%d running=%d\n", g_screen, g_running[0]);
    Shot(dir, "20-after-exit");
    /* V13 multitasking: two windows open together, focus by clicking the
     * exposed part of the lower one, drag it over the other, minimise and
     * restore, resize by the corner grip, switch with F3, search in START */
    TapPx(DockRect(0).x + DockRect(0).w / 2, DockRect(0).y + DockRect(0).h / 2);
    TapPx(DockRect(1).x + DockRect(1).w / 2, DockRect(1).y + DockRect(1).h / 2);
    printf("  multi: z=%d focus=%d running=%d%d\n", g_zCount, g_focus, g_running[0],
           g_running[1]);
    Check(g_zCount == 2 && g_focus == 1, "two windows open, calculator focused");
    Shot(dir, "22-multi-window");
    {
        long black = NearBlackPixels();
        printf("  near-black pixels: %ld of %d\n", black, WIDTH * HEIGHT);
        Check(black < WIDTH * HEIGHT / 10, "no black gaps in multi-window frame");
    }
    TapPx(120, 70); /* exposed NOTES title bar, left of the calculator */
    printf("  after clicking lower window focus=%d\n", g_focus);
    Check(g_focus == 0, "click raises and focuses the lower window");
    {
        struct Rect t = TitleRect();
        DragTo(t.x + 200, t.y + 16, t.x + 240, t.y + 36);
    }
    Shot(dir, "23-drag-over");
    Check(g_appX[0] == 120 && g_appY[0] == 76, "dragged window moved over the other");
    Check(g_running[1] && !g_minimized[1], "window underneath still running");
    TapPx(MinimizeRect().x + MinimizeRect().w / 2, MinimizeRect().y + MinimizeRect().h / 2);
    printf("  after minimize notes focus=%d minimized=%d\n", g_focus, g_minimized[0]);
    Check(g_focus == 1 && g_minimized[0], "minimise reveals and focuses calculator");
    TapPx(DockRect(0).x + DockRect(0).w / 2, DockRect(0).y + DockRect(0).h / 2);
    Check(g_focus == 0 && !g_minimized[0], "dock restores notes on top");
    /* resize the calculator by its corner grip */
    TapPx(DockRect(1).x + DockRect(1).w / 2, DockRect(1).y + DockRect(1).h / 2);
    {
        struct Rect grip = ResizeRect();
        int x0 = grip.x + grip.w / 2;
        int y0 = grip.y + grip.h / 2;
        int i;
        g_ptrX = x0;
        g_ptrY = y0;
        HitTest(x0, y0);
        Check(g_hitKind == HIT_RESIZE && g_hitApp == 1, "resize grip hit");
        g_btnDown = 1;
        HandleClick(x0, y0);
        for (i = 1; i <= 6; i++) {
            g_ptrX = x0 - 60 * i / 6;
            g_ptrY = y0 - 12 * i / 6;
            ResizeUpdate();
        }
        g_btnDown = 0;
        EndResize();
    }
    printf("  calc resized to %dx%d\n", g_appW[1], g_appH[1]);
    Check(g_appW[1] == 560 && g_appH[1] == 308, "resize grip shrinks the window");
    Shot(dir, "24-resized");
    /* calculator decimal point */
    {
        struct Rect d = CalcDotRect();
        TapPx(CalcKeyRect(0, 0).x + 20, CalcKeyRect(0, 0).y + 16);
        TapPx(d.x + d.w / 2, d.y + d.h / 2);
        TapPx(CalcKeyRect(0, 1).x + 20, CalcKeyRect(0, 1).y + 16);
    }
    printf("  calculator decimal display: %s\n", g_calcDisplay);
    Check(strcmp(g_calcDisplay, "7.8") == 0, "decimal point entry");
    /* F3 task switcher */
    Press(61);
    Shot(dir, "25-switcher");
    Check(g_switcher == 1, "switcher opens");
    Press(28);
    printf("  after switcher commit focus=%d\n", g_focus);
    Check(g_focus == 0, "switcher focuses the other window");
    /* START search */
    TapPx(StartRect().x + StartRect().w / 2, StartRect().y + StartRect().h / 2);
    Type("clo");
    Shot(dir, "26-start-search");
    Press(28);
    printf("  after search focus=%d running clock=%d\n", g_focus, g_running[3]);
    Check(g_focus == 3 && g_running[3], "search opens clock");
    Shot(dir, "27-search-clock");
    /* idle: a settled frame must not repaint at all */
    g_fb = g_back;
    g_fullDirty = 0;
    g_dirtyCount = 0;
    g_toastTicks = 0;
    {
        unsigned long fullBefore = g_statFull;
        unsigned long partialBefore = g_statPartial;
        RenderFrame();
        RenderFrame();
        Check(g_statFull == fullBefore && g_statPartial == partialBefore,
              "idle frame repaints nothing");
    }
    CloseByX(); /* clock */
    TapPx(DockRect(1).x + DockRect(1).w / 2, DockRect(1).y + DockRect(1).h / 2);
    CloseByX(); /* calculator */
    TapPx(DockRect(0).x + DockRect(0).w / 2, DockRect(0).y + DockRect(0).h / 2);
    TapPx(ExitRect().x + ExitRect().w / 2, ExitRect().y + ExitRect().h / 2);
    printf("  after closing all z=%d focus=%d\n", g_zCount, g_focus);
    Check(g_zCount == 0 && g_focus == -1, "all windows closed, desktop focused");
    Shot(dir, "28-desktop-clean");
    TapPx(SurpriseBadgeRect().x + SurpriseBadgeRect().w / 2,
          SurpriseBadgeRect().y + SurpriseBadgeRect().h / 2);
    Shot(dir, "29-surprise");
    return 0;
}
