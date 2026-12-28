/*
 * Methods for handling various data encodings (typically language specific).
 *
 * Copyright (C) 1997-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include "encoding.h"

/**
 * Generate an indent of the number of spaces onto the provided buffer.  Not
 * worth another file...
 *
 * @param buffer Buffer to append the requested indent onto.
 * @param indent Number of spaces to indent by.
 * @return Pointer to the buffer contents or NULL on memory error.
 */
uint8_t *WXIndent(WXBuffer *buffer, unsigned int indent) {
    static char *spaces = "                                        "
                          "                                        "
                          "                                        "
                          "                                        ";
    unsigned int len;

    while (indent > 0) {
        len = (indent < sizeof(spaces) - 1) ? indent : sizeof(spaces) - 1;
        if (WXBuffer_Append(buffer, spaces, len, TRUE) == NULL) return NULL;
        indent -= len;
    }

    return buffer->buffer;
}

/**
 * Escape unsafe JSON character sequences in the provided string.
 *
 * @param buffer Buffer to escape the provided text onto the end of.
 * @param str Text to be escaped.
 * @param len Length of text to escape, -1 for string length.
 * @return Pointer to the buffer contents or NULL on memory error.
 */
uint8_t *WXJSON_EscapeString(WXBuffer *buffer, char *str, int len) {
    char  escBuff[16], *blk = str;
    uint32_t uniChar;
    unsigned char ch;
    int l;

    if (len < 0) len = strlen(str);
    escBuff[0] = '\\';
    while (len > 0) {
        ch = (unsigned char) *(str++);
        len--;

        if ((ch & 0x80) != 0) {
            if ((l = (str - blk) - 1) > 0) {
                if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
            }
            /* Wonky/stray continuation bytes are invalid */
            if ((ch < 0xC0) || (len < 1) || ((*str & 0xC0) != 0x80)) {
                (void) strcpy(escBuff, "\\u001A");
            } else {
                if ((ch & 0xE0) == 0xE0) {
                    if ((len < 2) || ((*(str + 1) & 0xC0) != 0x80)) {
                        (void) strcpy(escBuff, "\\u001A");
                    } else {
                        if ((ch & 0xF0) == 0xF0) {
                            /* Four-byte blk, encode as surrogate pair */
                            if ((len < 3) || ((*(str + 2) & 0xC0) != 0x80)) {
                                (void) strcpy(escBuff, "\\u001A");
                            } else {
                                uniChar = (((uint32_t) ch) & 0x07) << 18;
                                uniChar |= (((uint32_t) *(str++)) & 0x3F) << 12;
                                uniChar |= (((uint32_t) *(str++)) & 0x3F) << 6;
                                uniChar |= *(str++) & 0x3F;
                                if ((ch > 0xF4) || (uniChar < 0x10000) ||
                                        (uniChar > 0x10FFFF)) {
                                    /* Overlong or not in valid range */
                                    (void) strcpy(escBuff, "\\u001A");
                                } else {
                                    uniChar -= 0x10000;
                                    (void) sprintf(escBuff, "\\u%04X\\u%04X",
                                                   0xD800 | (uniChar >> 10),
                                                   0xDC00 | (uniChar & 0x3FF));
                                }
                                len -= 3;
                            }
                        } else {
                            /* Three-byte blk */
                            uniChar = (((uint32_t) ch) & 0x0F) << 12;
                            uniChar |= (((uint32_t) *(str++)) & 0x3F) << 6;
                            uniChar |= *(str++) & 0x3F;
                            if ((uniChar < 0x800) ||
                                    ((uniChar >= 0xD800) &&
                                     (uniChar <= 0xDFFF))) {
                                /* Overlong or surrogate (not valid in UTF-8) */
                                (void) strcpy(escBuff, "\\u001A");
                            } else {
                                (void) sprintf(escBuff, "\\u%04X", uniChar);
                            }
                            len -= 2;
                        }
                    }
                } else {
                    /* Two-byte blk */
                    uniChar = (((uint32_t) ch) & 0x1F) << 6;
                    uniChar |= *(str++) & 0x3F;
                    if (uniChar < 0x80) {
                        /* Overlong UTF-8 character */
                        (void) strcpy(escBuff, "\\u001A");
                    } else {
                        (void) sprintf(escBuff, "\\u%04X", uniChar);
                    }
                    len--;
                }
            }
            if (WXBuffer_Append(buffer, escBuff, strlen(escBuff),
                                TRUE) == NULL) return NULL;
            blk = str;
        } else if ((ch == '"') || (ch == '\\') || (ch == '/')) {
            if ((l = (str - blk) - 1) > 0) {
                if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
            }
            escBuff[1] = ch;
            if (WXBuffer_Append(buffer, escBuff, 2, TRUE) == NULL) return NULL;
            blk = str;
        } else if (ch < 0x20) {
            if ((l = (str - blk) - 1) > 0) {
                if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
            }
            switch (ch) {
                case '\b':
                case '\f':
                case '\n':
                case '\r':
                case '\t':
                    if (ch == '\b') ch = 'b';
                    else if (ch == '\f') ch = 'f';
                    else if (ch == '\n') ch = 'n';
                    else if (ch == '\r') ch = 'r';
                    else if (ch == '\t') ch = 't';
                    escBuff[1] = ch;
                    if (WXBuffer_Append(buffer, escBuff, 2,
                                        TRUE) == NULL) return NULL;
                    break;
                default:
                    (void) sprintf(escBuff, "\\u00%02X", ch);
                    if (WXBuffer_Append(buffer, escBuff, 6,
                                        TRUE) == NULL) return NULL;
                    break;
            }
            blk = str;
        } else {
            /* Just a regular character, track as a block */
        }
    }
    if ((l = (str - blk)) > 0) {
        if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
    }

    return buffer->buffer;
}

/* For performance/simplicity, use a character mapping table and fn */
#define ESCAPE_ATTR 1
#define ESCAPE_CANONICAL_ATTR 2
#define ESCAPE_CONTENT 4
#define ESCAPE_CANONICAL_CONTENT 8

/* Follow best practice, always escape <&>, escape '" in attributes */
static uint8_t xmlEscFlags[] = {
    0,  0,  0,  0,  0,  0,  0,  0,  0,  2,  2,  0,  0, 10,  0,  0, /* \t\n\r */
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  3,  0,  0,  0, 15,  1,  0,  0,  0,  0,  0,  0,  0,  0, /* "&' */
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0, 15,  0, 13,  0, /* <> */
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,
    0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0,  0
};

static uint8_t *xmlEnc(WXBuffer *buffer, unsigned char ch) {
    switch (ch) {
        case '&':
            return WXBuffer_Append(buffer, "&amp;", 5, TRUE);
        case '<':
            return WXBuffer_Append(buffer, "&lt;", 4, TRUE);
        case '>':
            return WXBuffer_Append(buffer, "&gt;", 4, TRUE);
        case '"':
            return WXBuffer_Append(buffer, "&quot;", 6, TRUE);
        case '\'':
            return WXBuffer_Append(buffer, "&apos;", 6, TRUE);
        case '\t':
            return WXBuffer_Append(buffer, "&#x9;", 5, TRUE);
        case '\n':
            return WXBuffer_Append(buffer, "&#xA;", 5, TRUE);
        case '\r':
            return WXBuffer_Append(buffer, "&#xD;", 5, TRUE);
    }

    return buffer->buffer;
}

/**
 * Escape unsafe character sequences for XML attribute value inclusion.
 *
 * @param buffer Buffer to escape the provided text onto the end of.
 * @param str Text to be escaped.
 * @param len Length of text to escape, -1 for string length.
 * @param isCanonical If TRUE (non-zero), follow canonical rules for attribute
 *                    encoding, if FALSE, more generic.
 * @return Pointer to the buffer contents or NULL on memory error.
 */
uint8_t *WXML_EscapeAttribute(WXBuffer *buffer, char *str, int len,
                              int isCanonical) {
    uint8_t flag = (isCanonical) ? ESCAPE_CANONICAL_ATTR : ESCAPE_ATTR;
    unsigned char ch;
    char *blk = str;
    int l;

    if (len < 0) len = strlen(str);
    while (len > 0) {
        ch = (unsigned char) *(str++);
        len--;

        if (xmlEscFlags[ch] & flag) {
            if ((l = (str - blk) - 1) > 0) {
                if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
            }
            if (xmlEnc(buffer, ch) == NULL) return NULL;
            blk = str;
        } else {
            /* Just a regular character, track as a block */
        }
    }
    if ((l = (str - blk)) > 0) {
        if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
    }

    return buffer->buffer;
}

/**
 * Escape unsafe character sequences for XML content inclusion.
 *
 * @param buffer Buffer to escape the provided text onto the end of.
 * @param str Text to be escaped.
 * @param len Length of text to escape, -1 for string length.
 * @param isCanonical If TRUE (non-zero), follow canonical rules for content
 *                    encoding, if FALSE, more generic.
 * @return Pointer to the buffer contents or NULL on memory error.
 */
uint8_t *WXML_EscapeContent(WXBuffer *buffer, char *str, int len,
                            int isCanonical) {
    uint8_t flag = (isCanonical) ? ESCAPE_CANONICAL_CONTENT : ESCAPE_CONTENT;
    unsigned char ch;
    char *blk = str;
    int l;

    if (len < 0) len = strlen(str);
    while (len > 0) {
        ch = (unsigned char) *(str++);
        len--;

        if (xmlEscFlags[ch] & flag) {
            if ((l = (str - blk) - 1) > 0) {
                if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
            }
            if (xmlEnc(buffer, ch) == NULL) return NULL;
            blk = str;
        } else {
            /* Just a regular character, track as a block */
        }
    }
    if ((l = (str - blk)) > 0) {
        if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
    }

    return buffer->buffer;
}

/* Another couple of tables for encoding speed */
static uint8_t uriEscFlag[] = {
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1,
    1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 0,
    1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 0, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1
};

static char uriHex[] = { '0', '1', '2', '3', '4', '5', '6', '7',
                         '8', '9', 'A', 'B', 'C', 'D', 'E', 'F' };

/**
 * Escape unsafe characters in an open URI specification.
 *
 * @param buffer Buffer to escape the provided URI onto.
 * @param str URI to be escaped.
 * @param len Length of text to escape, -1 for string length.
 * @return Pointer to the buffer contents or NULL on memory error.
 */
uint8_t *WXURL_EscapeURI(WXBuffer *buffer, char *str, int len) {
    unsigned char ch;
    char *blk = str;
    int l;

    if (len < 0) len = strlen(str);
    while (len > 0) {
        ch = (unsigned char) *(str++);
        len--;

        if (uriEscFlag[ch]) {
            if ((l = (str - blk) - 1) > 0) {
                if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
            }
            if (WXBuffer_EnsureCapacity(buffer, 3, TRUE) == NULL) return NULL;
            buffer->buffer[buffer->length++] = '%';
            buffer->buffer[buffer->length++] = uriHex[(ch >> 4) & 0x0F];
            buffer->buffer[buffer->length++] = uriHex[ch & 0x0F];
            blk = str;
        } else {
            /* Just a regular character, track as a block */
        }
    }
    if ((l = (str - blk)) > 0) {
        if (WXBuffer_Append(buffer, blk, l, TRUE) == NULL) return NULL;
    }

    return buffer->buffer;
}

/* Utility method for hex convert, thought about buffer unpack but validate! */
static int uriHexNybble(unsigned char ch) {
    if ((ch >= '0') && (ch <= '9')) return ch - '0';
    if ((ch >= 'A') && (ch <= 'F')) return ch - 'A' + 10;
    if ((ch >= 'a') && (ch <= 'f')) return ch - 'a' + 10;
    return -1;
}

/**
 * Reverse of above, unescape %HH sequences back to literal values.
 *
 * @param str URI to be unescaped.
 * @param len Length of text to unescape, -1 for string length.
 * @return Allocated unescaped string (caller must free) or NULL on memfail.
 */
char *WXURL_UnescapeURI(char *str, int len) {
    char *rval, *out;
    unsigned char ch;
    int hi, lo;

    if (len < 0) len = strlen(str);
    rval = (char *) WXMalloc(len + 1);
    if (rval == NULL) return NULL;
    out = rval;

    while (len > 0) {
        ch = (unsigned char) *(str++);
        len--;

        if ((ch == '%') && (len >= 2) &&
                ((hi = uriHexNybble((unsigned char) *str)) >= 0) &&
                ((lo = uriHexNybble((unsigned char) *(str + 1))) >= 0)) {
            *(out++) = (char) ((hi << 4) | lo);
            str += 2;
            len -= 2;
        } else {
            *(out++) = (char) ch;
        }
    }
    *out = '\0';

    return rval;
}
