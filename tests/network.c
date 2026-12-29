/*
 * Test interface for the networking elements.
 *
 * Copyright (C) 1997-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include "stdconfig.h"
#include "stream.h"
#include "socket.h"
#include "mem.h"

#include <sys/types.h>
#ifndef WIN32
#include <sys/socket.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <errno.h>
#include <grp.h>
#include <sys/un.h>
#else
#include <mstcpip.h>
#endif
#include <openssl/ssl.h>
#include <openssl/bio.h>

/* For the test program the SSL details can be static */
SSL_CTX *sslCtx;
SSL *sslHandle;

/* Raw encoding handlers for the streams */
/* Note that in this case the read/write flows are very linear */
static int sslReadEncoder(WXSocketStream *strm) {
    WXBuffer *rd = &(strm->readBuffer);
    int l, sslError;

    /* Very similar to the one in stream, except for the reader */
    l = SSL_read(sslHandle, rd->buffer + rd->length,
                 rd->allocLength - rd->length);
    if (l > 0) {
        rd->length += l;
        return WXNRC_OK_WITH_DATA;
    }

    /* Fallthrough is error conditons */
    sslError = SSL_get_error(sslHandle, l);
    if (sslError == SSL_ERROR_WANT_READ) {
        return WXNRC_READ_REQUIRED;
    } else if (sslError == SSL_ERROR_WANT_WRITE) {
        return WXNRC_WRITE_REQUIRED;
    }

    /* Perhaps translate sslError or even system errnum for details */
    return WXNRC_SYS_ERROR;
}

static int sslWriteEncoder(WXSocketStream *strm) {
    WXBuffer *wr = &(strm->writeBuffer);
    int l, sslError;

    l = SSL_write(sslHandle, wr->buffer + wr->offset,
                  wr->length - wr->offset);
    if (l > 0) {
        wr->offset += l;
        return WXNRC_OK;
    }

    /* Fallthrough is error conditons */
    sslError = SSL_get_error(sslHandle, l);
    if (sslError == SSL_ERROR_WANT_READ) {
        return WXNRC_READ_REQUIRED;
    } else if (sslError == SSL_ERROR_WANT_WRITE) {
        return WXNRC_WRITE_REQUIRED;
    }

    /* Perhaps translate sslError or even system errnum for details */
    return WXNRC_SYS_ERROR;
}

#ifndef WIN32
/* Open a server address, must fail with the indicated error */
static void checkServerFail(const char *desc, const char *addr,
                            const char *group, int expRc, int expErr) {
    WXSocket hndl = 0;
    int rc, errnum;

    rc = WXSocket_OpenServer(addr, "0", group, NULL, &hndl);
    errnum = WXSocket_GetLastErrNo();
    if ((rc != expRc) || (hndl != INVALID_SOCKET_FD) ||
            ((expErr != 0) && (errnum != expErr))) {
        (void) fprintf(stderr, "Unexpected result for %s: %d (%s)\n",
                       desc, rc, WXSocket_GetErrorStr(errnum));
        exit(1);
    }
    (void) fprintf(stdout, "%s: %s\n", desc, WXSocket_GetErrorStr(errnum));
}

/* Exercise the generic server open, for Unix and TCP addresses */
static void testOpenServer() {
    char dir[64], path[128], addr[160], longAddr[256], origin[256], buf[8];
    struct sockaddr_un sockAddr;
    struct group *grp;
    WXSocket svr, acc;
    struct stat info;
    int fd, shared;
    FILE *fp;

    (void) strcpy(dir, "/tmp/wxnetXXXXXX");
    if (mkdtemp(dir) == NULL) {
        (void) fprintf(stderr, "Failed to create socket directory\n");
        exit(1);
    }
    (void) sprintf(path, "%s/test.sock", dir);
    (void) sprintf(addr, "unix:%s", path);

    /* Test the assorted failure conditions */
    checkServerFail("Relative path", "unix:test.sock", NULL,
                    WXNRC_DATA_ERROR, 0);
    checkServerFail("Empty path", "unix:", NULL, WXNRC_DATA_ERROR, 0);
    (void) memset(longAddr, 'x', sizeof(longAddr));
    (void) memcpy(longAddr, "unix:/", 6);
    longAddr[sizeof(longAddr) - 1] = '\0';
    checkServerFail("Long path", longAddr, NULL, WXNRC_DATA_ERROR,
                    ENAMETOOLONG);
    checkServerFail("Bad group", addr, "not-a-group-eh", WXNRC_DATA_ERROR, 0);
    checkServerFail("Missing directory", "unix:/not/a/dir/test.sock", NULL,
                    WXNRC_SYS_ERROR, ENOENT);
    fp = fopen(path, "w");
    if (fp == NULL) {
        (void) fprintf(stderr, "Failed to create regular file\n");
        exit(1);
    }
    (void) fclose(fp);
    checkServerFail("Regular file", addr, NULL, WXNRC_DATA_ERROR, ENOTSOCK);
    if (unlink(path) != 0) {
        (void) fprintf(stderr, "Regular file was not preserved\n");
        exit(1);
    }

    /* Open a proper socket and verify chmod levels */
    grp = getgrgid(getgid());
    if ((WXSocket_OpenServer(addr, NULL, ((grp != NULL) ? grp->gr_name : NULL),
                             &shared, &svr) != WXNRC_OK) || (shared)) {
        (void) fprintf(stderr, "Failed to open Unix server: %s\n",
                       WXSocket_GetErrorStr(WXSocket_GetLastErrNo()));
        exit(1);
    }
    if ((stat(path, &info) != 0) || ((info.st_mode & 0777) != 0660) ||
            (info.st_gid != getgid())) {
        (void) fprintf(stderr, "Incorrect access on Unix socket\n");
        exit(1);
    }

    /* Client connect to server and verify data exchange */
    (void) memset(&sockAddr, 0, sizeof(sockAddr));
    sockAddr.sun_family = AF_UNIX;
    (void) strcpy(sockAddr.sun_path, path);
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if ((fd < 0) || (connect(fd, (struct sockaddr *) &sockAddr,
                             sizeof(sockAddr)) != 0) ||
            (WXSocket_Accept(svr, &acc, origin,
                             sizeof(origin)) != WXNRC_OK) ||
            (WXSocket_Send((WXSocket) fd, "eh?", 3, 0) != 3) ||
            (WXSocket_Recv(acc, buf, sizeof(buf), 0) != 3) ||
            (memcmp(buf, "eh?", 3) != 0)) {
        (void) fprintf(stderr, "Failed to exchange data on Unix socket\n");
        exit(1);
    }
    (void) fprintf(stdout, "Unix connection from '%s'\n", origin);
    WXSocket_Close((WXSocket) fd);
    WXSocket_Close(acc);
    /* Leave the server socket open for overlap tests *

    /* Reopen for same socket location would fail */
    checkServerFail("Active listener", addr, NULL, WXNRC_SYS_ERROR,
                    EADDRINUSE);

    /* Close the socket (leave stale), new open should clean up/replace */
    WXSocket_Close(svr);
    if ((chmod(dir, 0770) != 0) ||
            (WXSocket_OpenServer(addr, NULL, NULL, &shared,
                                 &svr) != WXNRC_OK) || (!shared)) {
        (void) fprintf(stderr, "Failed to reopen stale Unix server\n");
        exit(1);
    }
    WXSocket_Close(svr);
    (void) unlink(path);
    (void) rmdir(dir);

    /* For giggles, check the non-socket path (TCP) */
    if ((WXSocket_OpenServer("127.0.0.1", "0", NULL, &shared,
                             &svr) != WXNRC_OK) || (shared)) {
        (void) fprintf(stderr, "Failed to open TCP server\n");
        exit(1);
    }
    WXSocket_Close(svr);
}
#endif

/**
 * Main testing entry point.  Just a bunch of manipulations of networking
 * bits, at Google's expense...
 */
int main(int argc, char **argv) {
    struct addrinfo hints, *addrInfo = NULL;
    char *svc, *req, *ptr;
    WXSocketStream strm;
    int rc, idx, idy;
    WXSocket hndl;

    /* At some point, put the MTraq testcase identifiers in here */

#ifndef WIN32
    /* Local server tests first, no external dependencies */
    testOpenServer();
#endif

    /* Setup for the SSL support */
    sslCtx = SSL_CTX_new(TLS_method());
    if (sslCtx == NULL) {
        (void) fprintf(stderr, "Unable to initialize SSL context instance\n");
        exit(1);
    }

    /* Play with the validator */
    if (WXSocket_ValidateHostIpAddr("not.a.host.eh") != WXNRC_DATA_ERROR) {
        (void) fprintf(stderr, "Unexpected result for bad host validate\n");
        exit(1);
    }
    if (WXSocket_ValidateHostIpAddr("www.google.ca") != WXNRC_OK) {
        (void) fprintf(stderr, "Unexpected result for google validate\n");
        exit(1);
    }

    /* Stream some hand-coded HTTP requests to exercise the socket/streams */
    for (idx = 0; idx < 2; idx++) {
        /* Outer loop, HTTP versus HTTPS */
        svc = (idx == 0) ? "80" : "443";

        for (idy = 0; idy < 2; idy++) {
            /* Inner loop, repeat for synchronous and asynchronous */
            (void) fprintf(stdout, "Issuing %s %s request\n",
                           ((idy == 0) ? "synchronous" : "asynchronous"),
                           ((idx == 0) ? "HTTP" : "HTTPS"));
            if (idy == 0) {
                if (WXSocket_OpenTCPClient("www.google.ca", svc, &hndl,
                                           NULL) != WXNRC_OK) {
                    (void) fprintf(stderr, "Failed to open connection\n");
                    exit(1);
                }
            } else {
                /* Stolen from the socket code, maybe make global? */
                (void) memset(&hints, 0, sizeof(struct addrinfo));
                /* Only checking hostname, TCP/UDP targets are irrelevant */
                hints.ai_family = AF_UNSPEC;
                hints.ai_flags = AI_ADDRCONFIG;
                if (getaddrinfo("www.google.ca", svc, &hints, &addrInfo) != 0) {
                    (void) fprintf(stderr, "Failed to resolve google host\n");
                    exit(1);
                }

                /* Async open, wait for writability */
                rc = WXSocket_OpenTCPClientByAddrAsync(addrInfo, &hndl);
                if (rc != WXNRC_OK) {
                    (void) fprintf(stderr, "Failed to create connection\n");
                    exit(1);
                }
                rc = WXSocket_Wait(hndl, WXNRC_WRITE_REQUIRED, NULL);
                if ((rc & WXNRC_WRITE_REQUIRED) == 0) {
                    (void) fprintf(stderr, "Failed to establish connection\n");
                    exit(1);
                }
            }
            (void) fprintf(stderr, "Connection established\n");

            /* Setup SSL */
            if (idx != 0) {
                sslHandle = SSL_new(sslCtx);
                if (sslHandle == NULL) {
                    (void) fprintf(stderr, "Unable to allocate SSL handle\n");
                    exit(1);
                }
                SSL_set_fd(sslHandle, hndl);
                SSL_set_connect_state(sslHandle);
                SSL_set_tlsext_host_name(sslHandle, "www.google.ca");
            }

            /* Create the streaming instance */
            if (WXSockStream_Init(&strm, hndl, -1) != WXNRC_OK) {
                (void) fprintf(stderr, "Failed to initialize stream\n");
                exit(1);
            }
            if (idx != 0) {
                strm.rawReader = sslReadEncoder;
                strm.rawWriter = sslWriteEncoder;
            }

            (void) fprintf(stderr, "SSL/stream initialized\n");

            /* Stage a big GET request */
            req = "GET /\n"
                  "\n";
            if (WXBuffer_Append(&(strm.writeBuffer), req,
                                strlen(req) - 1, TRUE) == NULL) {
                (void) fprintf(stderr, "Failed to stage outgoing request\n");
                exit(1);
            }

            /* Flush it */
            if (WXSockStream_Flush(&strm) != WXNRC_OK) {
                (void) fprintf(stderr, "Failed to send request\n");
                exit(1);
            }
            (void) fprintf(stderr, "Write issued\n");

            /* Read something */
            while (strm.readBuffer.length == 0) {
                rc = WXSockStream_Read(&strm, 0);
                if (rc < 0) {
                    (void) fprintf(stderr, "Failed on read response %d\n", rc);
                    exit(1);
                }
                if (rc != WXNRC_OK_WITH_DATA) {
                    rc = WXSocket_Wait(strm.socketHandle, rc, NULL);
                    if (rc < 0) {
                        (void) fprintf(stderr, "Failed on read wait\n");
                        exit(1);
                    }
                }
            }

            (void) fprintf(stdout, "Read %d bytes of response\n",
                           (int) strm.readBuffer.length);
            ptr = strchr(strm.readBuffer.buffer, '\n');
            if (ptr != NULL) {
                (void) fprintf(stdout, "-> %.*s\n",
                               (int) (ptr - (char *) strm.readBuffer.buffer) +1,
                               strm.readBuffer.buffer);
            }

            /* Cleanup */
            WXSockStream_Destroy(&strm);
        }
    }

    (void) fprintf(stdout, "All tests passed\n");
    exit(0);
}
