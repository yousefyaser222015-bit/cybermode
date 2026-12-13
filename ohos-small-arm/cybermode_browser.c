#include "cybermode_browser.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

static int EqualAsciiIgnoreCase(const char *left, const char *right, size_t length)
{
    size_t i;
    for (i = 0; i < length; i++) {
        if (left[i] == '\0' || right[i] == '\0' ||
            tolower((unsigned char)left[i]) != tolower((unsigned char)right[i])) {
            return 0;
        }
    }
    return 1;
}

static int ValidHostname(const char *host, size_t length)
{
    size_t i;
    size_t label_length = 0;
    if (length == 0 || length > 127 || host[0] == '.' || host[length - 1] == '.') {
        return 0;
    }
    for (i = 0; i < length; i++) {
        unsigned char c = (unsigned char)host[i];
        if (c == '.') {
            if (label_length == 0 || label_length > 63 || host[i - 1] == '-') {
                return 0;
            }
            label_length = 0;
            continue;
        }
        if (!(isalnum(c) || c == '-')) {
            return 0;
        }
        if (label_length == 0 && c == '-') {
            return 0;
        }
        label_length++;
    }
    return label_length > 0 && label_length <= 63 && host[length - 1] != '-';
}

int CybermodeBrowserParseUrl(const char *input,
                             char *host, size_t host_capacity,
                             uint16_t *port,
                             char *path, size_t path_capacity,
                             char *normalized_url, size_t url_capacity)
{
    char source[CYBERMODE_BROWSER_MAX_URL];
    const char *start;
    const char *authority_end;
    const char *cursor;
    const char *host_start;
    const char *path_start;
    size_t input_length;
    size_t host_length;
    size_t path_length;
    size_t source_length;
    unsigned long parsed_port = 443;
    int written;

    if (input == NULL || host == NULL || host_capacity < 2 || port == NULL ||
        path == NULL || path_capacity < 2 || normalized_url == NULL || url_capacity < 10) {
        return -1;
    }
    input_length = strlen(input);
    if (input_length == 0 || input_length >= sizeof(source)) {
        return -1;
    }
    while (input_length > 0 && isspace((unsigned char)input[input_length - 1])) {
        input_length--;
    }
    start = input;
    while (*start != '\0' && isspace((unsigned char)*start)) {
        start++;
    }
    if (input_length == 0 || (size_t)(start - input) >= input_length) {
        return -1;
    }
    source_length = input_length - (size_t)(start - input);
    memcpy(source, start, source_length);
    source[source_length] = '\0';

    if (EqualAsciiIgnoreCase(source, "http://", 7)) {
        return -1;
    }
    if (EqualAsciiIgnoreCase(source, "https://", 8)) {
        cursor = source + 8;
    } else if (strstr(source, "://") != NULL) {
        return -1;
    } else {
        cursor = source;
    }

    host_start = cursor;
    while (*cursor != '\0' && *cursor != '/' && *cursor != '?' && *cursor != '#' &&
           *cursor != ':') {
        cursor++;
    }
    host_length = (size_t)(cursor - host_start);
    if (!ValidHostname(host_start, host_length) || host_length >= host_capacity) {
        return -1;
    }
    memcpy(host, host_start, host_length);
    host[host_length] = '\0';
    {
        size_t i;
        for (i = 0; i < host_length; i++) {
            host[i] = (char)tolower((unsigned char)host[i]);
        }
    }

    if (*cursor == ':') {
        const char *port_start = ++cursor;
        if (!isdigit((unsigned char)*cursor)) {
            return -1;
        }
        parsed_port = 0;
        while (isdigit((unsigned char)*cursor)) {
            unsigned long digit = (unsigned long)(*cursor - '0');
            if (parsed_port > (65535UL - digit) / 10UL) {
                return -1;
            }
            parsed_port = parsed_port * 10UL + digit;
            cursor++;
        }
        if (cursor == port_start || parsed_port == 0) {
            return -1;
        }
    }
    authority_end = cursor;
    path_start = cursor;
    if (*cursor == '\0' || *cursor == '#') {
        path[0] = '/';
        path[1] = '\0';
        path_length = 1;
    } else {
        const char *fragment = strchr(cursor, '#');
        const char *end = fragment != NULL ? fragment : cursor + strlen(cursor);
        size_t raw_length = (size_t)(end - cursor);
        size_t i;
        if (*cursor == '?') {
            if (raw_length + 1 >= path_capacity) {
                return -1;
            }
            path[0] = '/';
            memcpy(path + 1, cursor, raw_length);
            path[raw_length + 1] = '\0';
            path_length = raw_length + 1;
        } else {
            if (raw_length == 0 || raw_length >= path_capacity || *cursor != '/') {
                return -1;
            }
            for (i = 0; i < raw_length; i++) {
                unsigned char c = (unsigned char)cursor[i];
                if (c <= 32 || c == 127 || c == '\\') {
                    return -1;
                }
            }
            memcpy(path, cursor, raw_length);
            path[raw_length] = '\0';
            path_length = raw_length;
        }
    }
    (void)path_start;

    *port = (uint16_t)parsed_port;
    if (parsed_port == 443) {
        written = snprintf(normalized_url, url_capacity, "https://%s", host);
    } else {
        written = snprintf(normalized_url, url_capacity, "https://%s:%lu", host, parsed_port);
    }
    if (written < 0 || (size_t)written + path_length >= url_capacity) {
        return -1;
    }
    memcpy(normalized_url + written, path, path_length + 1);

    /* Authority may end only at the path/query/fragment boundary. */
    if (*authority_end != '\0' && *authority_end != '/' && *authority_end != '?' &&
        *authority_end != '#') {
        return -1;
    }
    return 0;
}

static void AppendNewline(char *text, size_t capacity, size_t *used, int *pending_space)
{
    if (*used > 0 && text[*used - 1] == ' ') {
        text[--(*used)] = '\0';
    }
    if (*used > 0 && text[*used - 1] != '\n' && *used + 1 < capacity) {
        text[(*used)++] = '\n';
        text[*used] = '\0';
    }
    *pending_space = 0;
}

static void AppendCharacter(char value, char *text, size_t capacity,
                            size_t *used, int *pending_space)
{
    if (value == '\n') {
        AppendNewline(text, capacity, used, pending_space);
        return;
    }
    if (value == ' ' || value == '\t' || value == '\r' || value == '\f') {
        *pending_space = (*used > 0 && text[*used - 1] != '\n');
        return;
    }
    if (*pending_space && *used > 0 && text[*used - 1] != '\n' && *used + 1 < capacity) {
        text[(*used)++] = ' ';
        text[*used] = '\0';
    }
    *pending_space = 0;
    if (*used + 1 < capacity) {
        text[(*used)++] = value;
        text[*used] = '\0';
    }
}

static int BlockTag(const char *name, size_t length)
{
    static const char *const tags[] = {
        "address", "article", "blockquote", "br", "dd", "div", "dl", "dt",
        "h1", "h2", "h3", "h4", "h5", "h6", "hr", "li", "ol", "p",
        "pre", "section", "table", "tr", "ul"
    };
    size_t i;
    for (i = 0; i < sizeof(tags) / sizeof(tags[0]); i++) {
        if (strlen(tags[i]) == length && EqualAsciiIgnoreCase(name, tags[i], length)) {
            return 1;
        }
    }
    return 0;
}

static int DecodeEntity(const char *entity, size_t available, char *decoded, size_t *consumed)
{
    size_t i;
    if (available < 3 || entity[0] != '&') {
        return 0;
    }
    for (i = 1; i < available && i <= 12 && entity[i] != ';'; i++) {
        if (entity[i] == '<' || entity[i] == '&' || isspace((unsigned char)entity[i])) {
            return 0;
        }
    }
    if (i >= available || entity[i] != ';') {
        return 0;
    }
    if (EqualAsciiIgnoreCase(entity + 1, "amp;", 4)) {
        *decoded = '&';
    } else if (EqualAsciiIgnoreCase(entity + 1, "lt;", 3)) {
        *decoded = '<';
    } else if (EqualAsciiIgnoreCase(entity + 1, "gt;", 3)) {
        *decoded = '>';
    } else if (EqualAsciiIgnoreCase(entity + 1, "quot;", 5)) {
        *decoded = '"';
    } else if (EqualAsciiIgnoreCase(entity + 1, "apos;", 5) ||
               EqualAsciiIgnoreCase(entity + 1, "#39;", 4)) {
        *decoded = '\'';
    } else if (EqualAsciiIgnoreCase(entity + 1, "nbsp;", 5)) {
        *decoded = ' ';
    } else if (entity[1] == '#') {
        unsigned long code = 0;
        size_t digit = 2;
        int base = 10;
        if (digit < i && (entity[digit] == 'x' || entity[digit] == 'X')) {
            base = 16;
            digit++;
        }
        if (digit == i) {
            return 0;
        }
        for (; digit < i; digit++) {
            int value;
            unsigned char c = (unsigned char)entity[digit];
            if (isdigit(c)) {
                value = c - '0';
            } else if (base == 16 && tolower(c) >= 'a' && tolower(c) <= 'f') {
                value = tolower(c) - 'a' + 10;
            } else {
                return 0;
            }
            code = code * (unsigned long)base + (unsigned long)value;
            if (code > 126) {
                return 0;
            }
        }
        if (code < 32) {
            return 0;
        }
        *decoded = (char)code;
    } else {
        return 0;
    }
    *consumed = i + 1;
    return 1;
}

size_t CybermodeBrowserHtmlToText(const char *html, size_t html_length,
                                  char *text, size_t text_capacity)
{
    size_t i = 0;
    size_t used = 0;
    int pending_space = 0;
    int in_head = 0;
    char hidden_tag[8] = "";

    if (text == NULL || text_capacity == 0) {
        return 0;
    }
    text[0] = '\0';
    if (html == NULL) {
        return 0;
    }
    while (i < html_length && used + 1 < text_capacity) {
        if (i + 4 <= html_length && memcmp(html + i, "<!--", 4) == 0) {
            const char *end = NULL;
            size_t remaining = html_length - i;
            size_t j;
            for (j = i + 4; j + 2 < html_length; j++) {
                if (html[j] == '-' && html[j + 1] == '-' && html[j + 2] == '>') {
                    end = html + j + 3;
                    break;
                }
            }
            i = end != NULL ? (size_t)(end - html) : html_length;
            (void)remaining;
            continue;
        }
        if (html[i] == '<') {
            size_t start = i + 1;
            size_t end = start;
            size_t name_start;
            size_t name_length;
            char tag_name[16];
            int closing = 0;
            int quote = 0;
            while (end < html_length) {
                char c = html[end];
                if (quote != 0) {
                    if (c == quote) {
                        quote = 0;
                    }
                } else if (c == '\'' || c == '"') {
                    quote = c;
                } else if (c == '>') {
                    break;
                }
                end++;
            }
            if (end >= html_length) {
                AppendCharacter('<', text, text_capacity, &used, &pending_space);
                i++;
                continue;
            }
            name_start = start;
            while (name_start < end && isspace((unsigned char)html[name_start])) {
                name_start++;
            }
            if (name_start < end && html[name_start] == '/') {
                closing = 1;
                name_start++;
            }
            while (name_start < end && isspace((unsigned char)html[name_start])) {
                name_start++;
            }
            name_length = 0;
            while (name_start + name_length < end &&
                   (isalnum((unsigned char)html[name_start + name_length]) ||
                    html[name_start + name_length] == '-')) {
                name_length++;
            }
            if (name_length >= sizeof(tag_name)) {
                name_length = sizeof(tag_name) - 1;
            }
            memcpy(tag_name, html + name_start, name_length);
            tag_name[name_length] = '\0';

            if (hidden_tag[0] != '\0') {
                if (closing && EqualAsciiIgnoreCase(tag_name, hidden_tag, strlen(hidden_tag))) {
                    hidden_tag[0] = '\0';
                }
            } else if (EqualAsciiIgnoreCase(tag_name, "head", 4) && name_length == 4) {
                in_head = !closing;
            } else if (!closing && !in_head &&
                       ((name_length == 6 && EqualAsciiIgnoreCase(tag_name, "script", 6)) ||
                        (name_length == 5 && EqualAsciiIgnoreCase(tag_name, "style", 5)))) {
                memcpy(hidden_tag, tag_name, name_length + 1);
            } else if (!in_head && BlockTag(tag_name, name_length)) {
                AppendNewline(text, text_capacity, &used, &pending_space);
            }
            i = end + 1;
            continue;
        }
        if (hidden_tag[0] != '\0' || in_head) {
            i++;
            continue;
        }
        if (html[i] == '&') {
            char decoded;
            size_t consumed = 0;
            if (DecodeEntity(html + i, html_length - i, &decoded, &consumed)) {
                AppendCharacter((unsigned char)decoded >= 32 && (unsigned char)decoded <= 126 ?
                                decoded : '?', text, text_capacity, &used, &pending_space);
                i += consumed;
                continue;
            }
        }
        {
            unsigned char c = (unsigned char)html[i++];
            if (c >= 32 && c <= 126) {
                AppendCharacter((char)c, text, text_capacity, &used, &pending_space);
            } else if (c == '\n' || c == '\r' || c == '\t') {
                AppendCharacter(' ', text, text_capacity, &used, &pending_space);
            } else if (c >= 128) {
                AppendCharacter('?', text, text_capacity, &used, &pending_space);
            }
        }
    }
    while (used > 0 && (text[used - 1] == ' ' || text[used - 1] == '\n')) {
        text[--used] = '\0';
    }
    return used;
}
