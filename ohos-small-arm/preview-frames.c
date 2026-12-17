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
        int done = 0;
        g_shift = 0;
        if (c >= 'A' && c <= 'Z') g_shift = 1;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        for (i = 0; i < 26 && !done; i++) {
            if (letters[i] == c) { Press(letterCodes[i]); done = 1; }
        }
        if (done) continue;
        if (c >= '1' && c <= '9') { Press(2 + c - '1'); continue; }
        if (c == '0') { Press(11); continue; }
        {
            static const char sym[] = " -=[];'`,./";
            static const int symCode[] = {57,12,13,26,27,39,40,41,51,52,53};
            static const char shifted[] = "_+{}:\"~<>?";
            static const int shiftedCode[] = {12,13,26,27,39,40,41,51,52,53};
            for (i = 0; sym[i] != '\0'; i++) {
                if (sym[i] == *p) { Press(symCode[i]); done = 1; break; }
            }
            if (done) continue;
            for (i = 0; shifted[i] != '\0'; i++) {
                if (shifted[i] == *p) { g_shift = 1; Press(shiftedCode[i]); done = 1; break; }
            }
            if (done) continue;
            if (*p == '!') { g_shift = 1; Press(2); }
            else if (*p == '@') { g_shift = 1; Press(3); }
            else if (*p == '#') { g_shift = 1; Press(4); }
            else if (*p == '$') { g_shift = 1; Press(5); }
            else if (*p == '%') { g_shift = 1; Press(6); }
            else if (*p == '^') { g_shift = 1; Press(7); }
            else if (*p == '&') { g_shift = 1; Press(8); }
            else if (*p == '*') { g_shift = 1; Press(9); }
            else if (*p == '(') { g_shift = 1; Press(10); }
            else if (*p == ')') { g_shift = 1; Press(11); }
            else if (*p == '|') { g_shift = 1; Press(43); }
            else if (*p == '\\') { Press(43); }
        }
    }
    g_shift = 0;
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
    EnsureDemoHap();
    EnsureSystemApps();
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
    DrawBootSplash(62, "settings and apps");
    {
        char path[256];
        snprintf(path, sizeof(path), "%s/00-boot.ppm", dir);
        WritePPM(path);
        printf("wrote %s\n", path);
    }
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
        /* Regression (run 72): system-apps pushed notes.txt to row 5 while
         * only five rows fit, so it was neither visible nor clickable. */
        Check(row >= 0 && row - g_fileScroll < FilesVisibleRows(),
              "notes.txt row is visible in Files");
        if (row >= 0) {
            TapPx(FileRowRect(row - g_fileScroll).x + 100,
                  FileRowRect(row - g_fileScroll).y + 12);
        }
        Check(g_filePreviewOpen && strcmp(g_filePreviewName, "notes.txt") == 0,
              "Files preview opens notes.txt");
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
    /* V15: terminal, su, cypkg, posix and network */
    OpenFromMenu(6);
    Check(g_focus == 6, "terminal opens");
    Type("help"); Press(28);
    Type("echo cybermode-v16"); Press(28);
    Type("ls"); Press(28);
    Type("pwd"); Press(28);
    Shot(dir, "30-terminal");
    Type("su"); Press(28);
    Check(g_termRoot == 1, "su switches prompt");
    Type("whoami"); Press(28);
    Type("cypkg list"); Press(28);
    Type("cypkg install hello-notes"); Press(28);
    Check(PkgInstalled("hello-notes"), "cypkg install registers package");
    Shot(dir, "31-terminal-cypkg");
    Type("cypkg remove hello-notes"); Press(28);
    Check(!PkgInstalled("hello-notes"), "cypkg remove unregisters package");
    Type("mkdir demo-dir"); Press(28);
    Type("touch demo-dir/a.txt"); Press(28);
    Type("cp demo-dir/a.txt demo-dir/b.txt"); Press(28);
    Type("grep cybermode notes.txt"); Press(28);
    Type("wc notes.txt"); Press(28);
    Type("cypkg doctor"); Press(28);
    Type("cypkg fix"); Press(28);
    {
        FILE *f = fopen(STORAGE_DIR "/cypkg-index.txt", "w");
        if (f != NULL) {
            fprintf(f, "remote-notes 2.0 notes from the remote index\n");
            fclose(f);
        }
    }
    Type("cypkg install remote-notes"); Press(28);
    Check(PkgInstalled("remote-notes"), "cypkg installs from remote index");
    Type("ifconfig"); Press(28);
    Type("curl http://example.com/"); Press(28);
    {
        int i;
        for (i = 0; i < 150 && g_netBusy; i++) usleep(100 * 1000);
        PollNetJob();
    }
    Check(g_netOutCount > 0, "curl fetched a real http page");
    Shot(dir, "31b-terminal-network");
    Type("exit"); Press(28);
    Check(g_termRoot == 0, "exit leaves root prompt");
    CloseByX();
    /* V15: browser local + real http */
    OpenFromMenu(7);
    Check(g_focus == 7, "browser opens");
    Shot(dir, "32-browser-home");
    TapPx(BrowserLinkRect(1).x + 40, BrowserLinkRect(1).y + 14);
    Check(strcmp(g_browseUrl, "cybermode://about") == 0, "browser link navigates");
    Shot(dir, "33-browser-about");
    Press(28); /* edit address */
    {
        int i;
        for (i = 0; i < 24; i++) Press(14);
    }
    Type("https://example.com"); Press(28);
    Check(BrowseFind(g_browseUrl) == NULL && g_browseWeb, "https address goes to web fetch");
    {
        int i;
        for (i = 0; i < 100 && g_netBusy; i++) usleep(100 * 1000);
        PollNetJob();
    }
    Check(strstr(g_browseWebTitle, "tls") != NULL, "preview https honestly reports no mbedtls");
    Shot(dir, "34-browser-https");
    CloseByX();
    /* V14: calendar + tasks */
    OpenFromMenu(8);
    Shot(dir, "35-calendar");
    Press(106);
    Check(g_calOffset == 1, "calendar next month");
    CloseByX();
    OpenFromMenu(9);
    Type("ship v16"); Press(28);
    Check(g_taskCount >= 1, "task added");
    Shot(dir, "36-tasks");
    TapPx(TaskRowRect(0).x + 60, TaskRowRect(0).y + 14);
    Check(g_taskDone[0] == 1, "task toggles done");
    CloseByX();
    /* V14: connectivity settings */
    OpenFromMenu(5);
    TapPx(SettingTabRect(1).x + 40, SettingTabRect(1).y + 15);
    Check(g_settingsTab == 1, "connectivity tab opens");
    ClickSetting(8);
    Check(g_wifiPref == 1, "wifi preference saved");
    ClickSetting(10);
    Check(g_btPref == 1, "bluetooth preference saved");
    Shot(dir, "37-connectivity");
    CloseByX();
    LoadSettings();
    Check(g_wifiPref == 1 && g_btPref == 1, "connectivity prefs survive reload");
    /* V16: unix additions + system apps from terminal */
    OpenFromMenu(6);
    Type("ls /system/apps"); Press(28);
    Type("file /system/apps/notes.cmap"); Press(28);
    Type("stat /system/apps/browser.cmap"); Press(28);
    Type("hexdump /system/apps/terminal.cmap"); Press(28);
    Type("du /system/apps"); Press(28);
    Type("find /system/apps"); Press(28);
    Type("apps"); Press(28);
    Shot(dir, "37b-terminal-unix-v16");
    CloseByX();
    /* V16: .cmap in /system/apps via Files, read only */
    OpenFromMenu(2);
    {
        int row = -1;
        int i;
        for (i = 0; i < g_fileCount; i++) {
            if (g_fileTypes[i] == 'S') row = i;
        }
        Check(row >= 0, "system-apps entry in Files");
        if (row >= 0) {
            TapPx(FileRowRect(row).x + 100, FileRowRect(row).y + 14);
        }
        row = -1;
        for (i = 0; i < g_fileCount; i++) {
            if (g_fileTypes[i] == 'C') row = i;
        }
        Check(row >= 0, ".cmap apps listed in /system/apps");
        if (row >= 0) {
            TapPx(FileRowRect(row).x + 100, FileRowRect(row).y + 14);
        }
    }
    Check(g_filePreviewOpen && strstr(g_filePreview, "cmap cybermode app") != NULL &&
          strstr(g_filePreview, "manifest:") != NULL,
          "cmap manifest preview read only");
    Shot(dir, "38b-cmap-info");
    TapPx(ListButtonRect().x + ListButtonRect().w / 2, ListButtonRect().y + ListButtonRect().h / 2);
    TapPx(FileRowRect(0).x + 100, FileRowRect(0).y + 14); /* .. back to storage */
    Check(strcmp(g_dir, STORAGE_DIR) == 0, "up from system apps returns to storage");
    CloseByX();
    /* V16 mouse: move across a window, no trail left on the scanout */
    OpenFromMenu(0);
    {
        static uint32_t fbcopy[WIDTH * HEIGHT];
        int i;
        long diffs = 0;
        g_fb = fbcopy;
        g_ptrX = 150; g_ptrY = 120;
        g_fullDirty = 1;
        RenderFrame();
        for (i = 1; i <= 40; i++) {
            g_ptrX = 150 + i * 15;
            g_ptrY = 120 + i * 4;
            RenderFrame();
        }
        /* reference: clean scene + pointer only at the final position */
        ClipAll(); DrawScene(); DrawClockOverlay(); ClipAll();
        {
            struct Rect pr = PointerRect(g_ptrX, g_ptrY);
            int x, y;
            for (y = 0; y < HEIGHT; y++) {
                for (x = 0; x < WIDTH; x++) {
                    if (x >= pr.x && x < pr.x + pr.w && y >= pr.y && y < pr.y + pr.h) {
                        continue;
                    }
                    if (fbcopy[y * WIDTH + x] != g_back[y * WIDTH + x]) diffs++;
                }
            }
        }
        printf("  mouse trail diffs outside cursor: %ld\n", diffs);
        Check(diffs == 0, "pointer leaves no trail in window");
        g_fb = g_back;
    }
    CloseByX();
    /* tidy terminal test files so the files list matches the hap check */
    unlink(STORAGE_DIR "/cypkg-index.txt");
    unlink(STORAGE_DIR "/pkg-remote-notes.txt");
    unlink(STORAGE_DIR "/demo-dir/a.txt");
    unlink(STORAGE_DIR "/demo-dir/b.txt");
    rmdir(STORAGE_DIR "/demo-dir");
    /* V15: HAP recognition + installer */
    OpenFromMenu(2);
    {
        int row = -1;
        int i;
        for (i = 0; i < g_fileCount; i++) {
            if (g_fileTypes[i] == 'H') row = i;
        }
        Check(row >= 0, "demo.hap recognised in Files");
        if (row >= 0) {
            TapPx(FileRowRect(row).x + 100, FileRowRect(row).y + 14);
        }
    }
    Check(g_filePreviewOpen && strstr(g_filePreview, "hap huawei") != NULL,
          "hap info preview");
    Shot(dir, "38-hap-info");
    TapPx(HapInstallRect().x + HapInstallRect().w / 2,
          HapInstallRect().y + HapInstallRect().h / 2);
    {
        char path[160];
        FILE *f;
        snprintf(path, sizeof(path), "%s/installed-demo.hap", STORAGE_DIR);
        f = fopen(path, "rb");
        Check(f != NULL, "hap installer copies package");
        if (f != NULL) fclose(f);
    }
    Shot(dir, "39-hap-installed");
    CloseByX();
    Check(g_zCount == 0 && g_focus == -1, "v16 apps all closed");
    Shot(dir, "40-desktop-v16");
    TapPx(SurpriseBadgeRect().x + SurpriseBadgeRect().w / 2,
          SurpriseBadgeRect().y + SurpriseBadgeRect().h / 2);
    Shot(dir, "29-surprise");
    return 0;
}
