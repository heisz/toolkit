/*
 * Test interface for the character encoding toolkit.
 *
 * Copyright (C) 1999-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include "encoding.h"
#include "log.h"

/**
 * Main testing entry point.  Just a bunch of test instances.
 */
int main(int argc, char **argv) {
    WXBuffer buffer;
    char *decoded;

    /* At some point, put the MTraq testcase identifiers in here */
    WXBuffer_Init(&buffer, 0);

    /* JSON */
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer, "abc", 3) == NULL) ||
            (buffer.length != 3) ||
            (strncmp((char *) buffer.buffer, "abc", 3) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of standard text\n");
        exit(1);
    }
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer, "\"\\/\b\f\n\r\t", -1) == NULL) ||
            (buffer.length != 16) ||
            (strncmp((char *) buffer.buffer,
                      "\\\"\\\\\\/\\b\\f\\n\\r\\t", 16) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of control text\n");
        exit(1);
    }
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer,
                             "\x07\xD1\xB2\xE4\xB8\x9D", -1) == NULL) ||
            (buffer.length != 18) ||
            (strncmp((char *) buffer.buffer,
                      "\\u0007\\u0472\\u4E1D", 18) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of unicode text\n");
        exit(1);
    }

    /* Non-BMP characters are encoded as surrogate pairs */
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer, "a\xF0\x9F\x98\x80" "b", -1) == NULL) ||
            (buffer.length != 14) ||
            (strncmp((char *) buffer.buffer,
                      "a\\uD83D\\uDE00b", 14) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of surrogates\n");
        exit(1);
    }
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer, "\xF0\x90\x80\x80\xF4\x8F\xBF\xBF",
                             -1) == NULL) ||
            (buffer.length != 24) ||
            (strncmp((char *) buffer.buffer,
                      "\\uD800\\uDC00\\uDBFF\\uDFFF", 24) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of surrogate limits\n");
        exit(1);
    }

    /* Various invalid UTF-8 forms (e.g. overlong) show unknown character */
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer, "\xF0\x9F\x98", -1) == NULL) ||
            (buffer.length != 18) ||
            (strncmp((char *) buffer.buffer,
                      "\\u001A\\u001A\\u001A", 18) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of truncated utf\n");
        exit(1);
    }
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer, "\xF4\x90\x80\x80-\xF0\x80\x80\x80",
                             -1) == NULL) ||
            (buffer.length != 13) ||
            (strncmp((char *) buffer.buffer,
                      "\\u001A-\\u001A", 13) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of invalid utf\n");
        exit(1);
    }
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer,
                             "\xC0\x80-\xC1\xBF-"
                             "\xE0\x80\x80-\xE0\x9F\xBF",
                             -1) == NULL) ||
            (buffer.length != 27) ||
            (strncmp((char *) buffer.buffer,
                      "\\u001A-\\u001A-\\u001A-\\u001A", 27) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of overlong utf\n");
        exit(1);
    }
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer, "\xED\xA0\x80-\xED\xBF\xBF",
                             -1) == NULL) ||
            (buffer.length != 13) ||
            (strncmp((char *) buffer.buffer,
                      "\\u001A-\\u001A", 13) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of utf surrogates\n");
        exit(1);
    }

    /* While the values at the edges of those ranges are still valid */
    buffer.length = 0;
    if ((WXJSON_EscapeString(&buffer,
                             "\xC2\x80\xE0\xA0\x80"
                             "\xED\x9F\xBF\xEE\x80\x80",
                             -1) == NULL) ||
            (buffer.length != 24) ||
            (strncmp((char *) buffer.buffer,
                      "\\u0080\\u0800\\uD7FF\\uE000", 24) != 0)) {
        (void) fprintf(stderr, "Incorrect JSON encoding of utf limits\n");
        exit(1);
    }

    /* XML */
    buffer.length = 0;
    if ((WXML_EscapeAttribute(&buffer, "a<b&c>d'e\"f", -1, FALSE) == NULL) ||
            (buffer.length != 31) ||
            (strncmp((char *) buffer.buffer,
                     "a&lt;b&amp;c&gt;d&apos;e&quot;f", 31) != 0)) {
        (void) fprintf(stderr, "Incorrect XML encoding of attribute text\n");
        exit(1);
    }
    buffer.length = 0;
    if ((WXML_EscapeContent(&buffer, "a<b&c>d'e\"f", -1, FALSE) == NULL) ||
            (buffer.length != 21) ||
            (strncmp((char *) buffer.buffer,
                     "a&lt;b&amp;c&gt;d'e\"f", 21) != 0)) {
        (void) fprintf(stderr, "Incorrect XML encoding of content\n");
        exit(1);
    }

    /* URL */
    buffer.length = 0;
    if ((WXURL_EscapeURI(&buffer, "?a-z%A_Z!0.9 ", -1) == NULL) ||
            (buffer.length != 21) ||
            (strncmp((char *) buffer.buffer,
                     "%3Fa-z%25A_Z%210.9%20", 21) != 0)) {
        (void) fprintf(stderr, "Incorrect URI encoding of special chars\n");
        exit(1);
    }

    decoded = WXURL_UnescapeURI("abc%26%2A%2bdef", -1);
    if ((decoded == NULL) || (strcmp(decoded, "abc&*+def") != 0)) {
        (void) fprintf(stderr, "Incorrect URI decoding result\n");
        exit(1);
    }
    WXFree(decoded);

    (void) fprintf(stdout, "All tests passed\n");
}
