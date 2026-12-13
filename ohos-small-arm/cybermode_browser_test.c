#include "cybermode_browser.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void TestUrlParsing(void)
{
    char host[128];
    char path[512];
    char normalized[CYBERMODE_BROWSER_MAX_URL];
    uint16_t port = 0;

    assert(CybermodeBrowserParseUrl("example.com/news?q=1", host, sizeof(host), &port,
                                    path, sizeof(path), normalized, sizeof(normalized)) == 0);
    assert(strcmp(host, "example.com") == 0);
    assert(port == 443);
    assert(strcmp(path, "/news?q=1") == 0);
    assert(strcmp(normalized, "https://example.com/news?q=1") == 0);

    assert(CybermodeBrowserParseUrl(" HTTPS://WWW.Example.COM:8443/a/b#top ",
                                    host, sizeof(host), &port, path, sizeof(path),
                                    normalized, sizeof(normalized)) == 0);
    assert(strcmp(host, "www.example.com") == 0);
    assert(port == 8443);
    assert(strcmp(path, "/a/b") == 0);
    assert(strcmp(normalized, "https://www.example.com:8443/a/b") == 0);

    assert(CybermodeBrowserParseUrl("example.com?x=2", host, sizeof(host), &port,
                                    path, sizeof(path), normalized, sizeof(normalized)) == 0);
    assert(strcmp(path, "/?x=2") == 0);
    assert(CybermodeBrowserParseUrl("http://example.com", host, sizeof(host), &port,
                                    path, sizeof(path), normalized, sizeof(normalized)) != 0);
    assert(CybermodeBrowserParseUrl("https://user@example.com/", host, sizeof(host), &port,
                                    path, sizeof(path), normalized, sizeof(normalized)) != 0);
    assert(CybermodeBrowserParseUrl("https://example.com:70000/", host, sizeof(host), &port,
                                    path, sizeof(path), normalized, sizeof(normalized)) != 0);
    assert(CybermodeBrowserParseUrl("https://example.com:999999999999999999999999/",
                                    host, sizeof(host), &port, path, sizeof(path),
                                    normalized, sizeof(normalized)) != 0);
    assert(CybermodeBrowserParseUrl("https://bad..example/", host, sizeof(host), &port,
                                    path, sizeof(path), normalized, sizeof(normalized)) != 0);
}

static void TestHtmlText(void)
{
    static const char page[] =
        "<!doctype html><html><head><title>hidden title</title>"
        "<style>.hidden { color:red }</style></head><body>"
        "<h1>Cybermode &amp; Web</h1><p>Hello <b>small</b> world.</p>"
        "<script>document.write('secret')</script><br>Go&#33;"
        "<!-- comment text --> </body></html>";
    char text[256];
    size_t length = CybermodeBrowserHtmlToText(page, strlen(page), text, sizeof(text));
    assert(length == strlen(text));
    assert(strcmp(text, "Cybermode & Web\nHello small world.\nGo!") == 0);
    assert(strstr(text, "hidden title") == NULL);
    assert(strstr(text, "secret") == NULL);

    assert(CybermodeBrowserHtmlToText("<p>one</p><p>two</p>", 20, text, sizeof(text)) > 0);
    assert(strcmp(text, "one\ntwo") == 0);
}

int main(void)
{
    TestUrlParsing();
    TestHtmlText();
    puts("Cybermode browser parser tests passed");
    return 0;
}
