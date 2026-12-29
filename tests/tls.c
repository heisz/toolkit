/*
 * Test interface for the TLS connection wrapping elements.
 *
 * Copyright (C) 2022-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include "stdconfig.h"
#include "tls.h"
#include "socket.h"
#include "mem.h"
#include <unistd.h>
#include <openssl/evp.h>
#include <openssl/x509v3.h>
#include <openssl/pem.h>

/* Count and size of data packets to send across test connection */
#define PACKET_COUNT 1000
#define PACKET_SIZE 100000

/* Working directory for the generated certificate files */
static char certDir[] = "tlstestXXXXXX";

/* Test failure, everything is cleaned up by the process exit */
static void fail(const char *msg, const char *detail) {
    (void) fprintf(stderr, "%s%s%s\n", msg,
                   ((detail != NULL) ? ": " : ""),
                   ((detail != NULL) ? detail : ""));
    exit(1);
}

/* Build the full filename of a cert file (static reference!) */
static char *certPath(const char *name, const char *ext) {
    static char path[256];

    (void) snprintf(path, sizeof(path), "%s/%s.%s", certDir, name, ext);
    return path;
}

/* Generate a self-signed EC certificate/key pair for the given hostname */
static void makeCert(const char *name, const char *hostName, long serial) {
    EVP_PKEY_CTX *pctx;
    EVP_PKEY *key = NULL;
    X509_EXTENSION *ext;
    X509V3_CTX v3ctx;
    X509_NAME *subj;
    char san[128];
    X509 *crt;
    FILE *fp;

    pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_EC, NULL);
    if ((pctx == NULL) || (EVP_PKEY_keygen_init(pctx) <= 0) ||
            (EVP_PKEY_CTX_set_ec_paramgen_curve_nid(pctx,
                                       NID_X9_62_prime256v1) <= 0) ||
            (EVP_PKEY_keygen(pctx, &key) <= 0)) {
        fail("Unable to generate test key", name);
    }
    EVP_PKEY_CTX_free(pctx);

    crt = X509_new();
    if (crt == NULL) fail("Unable to allocate test certificate", name);
    (void) X509_set_version(crt, 2);
    (void) ASN1_INTEGER_set(X509_get_serialNumber(crt), serial);
    (void) X509_gmtime_adj(X509_getm_notBefore(crt), -60);
    (void) X509_gmtime_adj(X509_getm_notAfter(crt), 3600);
    (void) X509_set_pubkey(crt, key);
    subj = X509_get_subject_name(crt);
    (void) X509_NAME_add_entry_by_txt(subj, "CN", MBSTRING_ASC,
                                      (const unsigned char *) hostName,
                                      -1, -1, 0);
    (void) X509_set_issuer_name(crt, subj);

    /* Hostname verification works from the subject alternative name */
    X509V3_set_ctx(&v3ctx, crt, crt, NULL, NULL, 0);
    (void) snprintf(san, sizeof(san), "DNS:%s", hostName);
    ext = X509V3_EXT_conf_nid(NULL, &v3ctx, NID_subject_alt_name, san);
    if ((ext == NULL) || (X509_add_ext(crt, ext, -1) != 1)) {
        fail("Unable to add test certificate name", name);
    }
    X509_EXTENSION_free(ext);
    if (X509_sign(crt, key, EVP_sha256()) <= 0) {
        fail("Unable to sign test certificate", name);
    }

    fp = fopen(certPath(name, "pem"), "w");
    if ((fp == NULL) || (PEM_write_X509(fp, crt) != 1)) {
        fail("Unable to write test certificate", name);
    }
    (void) fclose(fp);
    fp = fopen(certPath(name, "key"), "w");
    if ((fp == NULL) ||
            (PEM_write_PrivateKey(fp, key, NULL, NULL, 0, NULL, NULL) != 1)) {
        fail("Unable to write test key", name);
    }
    (void) fclose(fp);

    X509_free(crt);
    EVP_PKEY_free(key);
}

/* Cleanup the certificate instances (as best as possible) */
static void cleanCerts() {
    (void) unlink(certPath("server", "pem"));
    (void) unlink(certPath("server", "key"));
    (void) unlink(certPath("other", "pem"));
    (void) unlink(certPath("other", "key"));
    (void) rmdir(certDir);
}

/* Simple test for waiting socket condition */
static int isPending(int rc) {
    return ((rc == WXNRC_READ_REQUIRED) || (rc == WXNRC_WRITE_REQUIRED));
}

/* Establish a connected (non-blocking) socket pair through the listener */
static void openPair(WXSocket listenSock, uint32_t port, WXSocket *clRef,
                     WXSocket *srvRef) {
    char portStr[16], origin[64];

    (void) snprintf(portStr, sizeof(portStr), "%u", port);
    if (WXSocket_OpenTCPClient("127.0.0.1", portStr, clRef,
                               NULL) != WXNRC_OK) {
        fail("Unable to connect test client socket", NULL);
    }
    if (WXSocket_Accept(listenSock, srvRef, origin,
                        sizeof(origin)) != WXNRC_OK) {
        fail("Unable to accept test client socket", NULL);
    }
    if ((WXSocket_SetNonBlockingState(*clRef, TRUE) != WXNRC_OK) ||
            (WXSocket_SetNonBlockingState(*srvRef, TRUE) != WXNRC_OK)) {
        fail("Unable to unblock test sockets", NULL);
    }
}

/* Complete the handshake between client and server */
static void handshakePair(WXTLS_Connection *cl, WXTLS_Connection *srv,
                          int *clRcRef, int *srvRcRef) {
    int clRc = WXNRC_READ_REQUIRED, srvRc = WXNRC_READ_REQUIRED, idx;

    /* Just loop requests until both are no longer pending */
    for (idx = 0; idx < 1000; idx++) {
        if (isPending(clRc)) clRc = WXTLS_Handshake(cl);
        if (isPending(srvRc)) srvRc = WXTLS_Handshake(srv);
        if ((!isPending(clRc)) && (!isPending(srvRc))) break;
        (void) usleep(1000);
    }

    *clRcRef = clRc;
    *srvRcRef = srvRc;
}

/* Transfer the packet set between the targets, verifying transfer */
static void transfer(WXTLS_Connection *from, WXTLS_Connection *to) {
    uint8_t *src = (uint8_t *) WXMalloc(PACKET_SIZE);
    uint8_t *dst = (uint8_t *) WXMalloc(PACKET_SIZE);
    size_t idx, sent = 0, rcvd = 0, cnt;
    int rc, loop;

    if ((src == NULL) || (dst == NULL)) fail("Payload allocation", NULL);
    for (idx = 0; idx < PACKET_SIZE; idx++) {
        src[idx] = (uint8_t) ((idx * 7) + 3);
    }

    for (loop = 0; (loop < PACKET_COUNT) && (rcvd < PACKET_SIZE); loop++) {
        if (sent < PACKET_SIZE) {
            rc = WXTLS_Send(from, src + sent, PACKET_SIZE - sent, &cnt);
            if (rc == WXNRC_OK_WITH_DATA) {
                sent += cnt;
            } else if (!isPending(rc)) {
                fail("Send failure in transfer", WXTLS_GetErrorStr(from));
            }
        }

        rc = WXTLS_Recv(to, dst + rcvd, PACKET_SIZE - rcvd, &cnt);
        if (rc == WXNRC_OK_WITH_DATA) {
            rcvd += cnt;
            continue;
        }
        if (!isPending(rc)) {
            fail("Receive failure in transfer", WXTLS_GetErrorStr(to));
        }
        (void) usleep(1000);
    }

    if (rcvd != PACKET_SIZE) fail("Incomplete payload transfer", NULL);
    if (memcmp(src, dst, PACKET_SIZE) != 0) {
        fail("Payload content mismatch", NULL);
    }

    WXFree(src);
    WXFree(dst);
}

/* Where all the fun happens! */
int main(int argc, char **argv) {
    struct WXTLS_Context *srvCtx, *clCtx, *badCtx, *ctx;
    struct WXTLS_Connection *cl, *srv;
    WXSocket listenSock, clSock, srvSock;
    char errMsg[512], srvCert[256];
    int clRc, srvRc, rc, idx, loop;
    uint8_t buff[64];
    uint32_t port;
    size_t cnt;

    /* Two distinct self-signed certificates for the same name */
    if (mkdtemp(certDir) == NULL) fail("Unable to create cert dir", NULL);
    makeCert("server", "localhost", 1);
    makeCert("other", "localhost", 2);

    /* Certificate/context errors */
    ctx = WXTLS_CreateServerContext("nosuchfile.pem", certPath("server", "key"),
                                    NULL, errMsg, sizeof(errMsg));
    if (ctx != NULL) fail("Context created with missing certificate", NULL);
    (void) fprintf(stderr, "Expected error: %s\n", errMsg);

    ctx = WXTLS_CreateServerContext(certPath("server", "pem"), "nosuch.key",
                                    NULL, errMsg, sizeof(errMsg));
    if (ctx != NULL) fail("Context created with missing key", NULL);
    (void) fprintf(stderr, "Expected error: %s\n", errMsg);

    (void) strcpy(srvCert, certPath("server", "pem"));
    ctx = WXTLS_CreateServerContext(srvCert, certPath("other", "key"),
                                    NULL, errMsg, sizeof(errMsg));
    if (ctx != NULL) fail("Context created with mismatched key", NULL);
    (void) fprintf(stderr, "Expected error: %s\n", errMsg);

    ctx = WXTLS_CreateServerContext(srvCert, certPath("server", "key"),
                                    "NOT-A-CIPHER", errMsg, sizeof(errMsg));
    if (ctx != NULL) fail("Context created with invalid cipher list", NULL);
    (void) fprintf(stderr, "Expected error: %s\n", errMsg);

    /* Create the proper contexts for the data test */
    srvCtx = WXTLS_CreateServerContext(srvCert, certPath("server", "key"),
                                       NULL,
                                       errMsg, sizeof(errMsg));
    if (srvCtx == NULL) fail("Unable to create server context", errMsg);
    clCtx = WXTLS_CreateClientContext(certPath("server", "pem"),
                                       errMsg, sizeof(errMsg));
    if (clCtx == NULL) fail("Unable to create client context", errMsg);
    badCtx = WXTLS_CreateClientContext(certPath("other", "pem"),
                                       errMsg, sizeof(errMsg));
    if (badCtx == NULL) fail("Unable to create other context", errMsg);

    if (WXSocket_OpenEphemeralServer("127.0.0.1", &port,
                                     &listenSock) != WXNRC_OK) {
        fail("Unable to open test listener", NULL);
    }

    /* Valid exchange in both directions */
    ctx = WXTLS_CreateServerContext(srvCert, certPath("server", "key"),
                                    NULL, errMsg, sizeof(errMsg));
    if (ctx == NULL) fail("Unable to create rotation context", errMsg);
    openPair(listenSock, port, &clSock, &srvSock);
    cl = WXTLS_Connect(clCtx, clSock, "localhost");
    srv = WXTLS_Accept(ctx, srvSock);
    WXTLS_ReleaseContext(ctx);
    if ((cl == NULL) || (srv == NULL)) fail("Connection allocation", NULL);
    handshakePair(cl, srv, &clRc, &srvRc);
    if (clRc != WXNRC_OK) fail("Client handshake", WXTLS_GetErrorStr(cl));
    if (srvRc != WXNRC_OK) fail("Server handshake", WXTLS_GetErrorStr(srv));
    transfer(cl, srv);
    transfer(srv, cl);

    WXTLS_Close(cl);
    for (idx = 0; idx < PACKET_COUNT; idx++) {
        rc = WXTLS_Recv(srv, buff, sizeof(buff), &cnt);
        if (!isPending(rc)) break;
        (void) usleep(1000);
    }
    if (rc != WXNRC_DISCONNECT) {
        fail("Closure not seen as disconnect", WXTLS_GetErrorStr(srv));
    }
    WXTLS_Close(srv);
    WXSocket_Close(clSock);
    WXSocket_Close(srvSock);
    (void) fprintf(stderr, "Valid exchange complete\n");

    /* Untrusted server certificate */
    openPair(listenSock, port, &clSock, &srvSock);
    cl = WXTLS_Connect(badCtx, clSock, "localhost");
    srv = WXTLS_Accept(srvCtx, srvSock);
    if ((cl == NULL) || (srv == NULL)) fail("Connection allocation", NULL);
    handshakePair(cl, srv, &clRc, &srvRc);
    if (clRc != WXNRC_DATA_ERROR) fail("Untrusted certificate accepted", NULL);
    if (srvRc == WXNRC_OK) fail("Server completed untrusted handshake", NULL);
    (void) fprintf(stderr, "Expected error: %s\n", WXTLS_GetErrorStr(cl));
    WXTLS_Close(cl);
    WXTLS_Close(srv);
    WXSocket_Close(clSock);
    WXSocket_Close(srvSock);

    /* Trusted certificate, wrong name */
    openPair(listenSock, port, &clSock, &srvSock);
    cl = WXTLS_Connect(clCtx, clSock, "otherhost");
    srv = WXTLS_Accept(srvCtx, srvSock);
    if ((cl == NULL) || (srv == NULL)) fail("Connection allocation", NULL);
    handshakePair(cl, srv, &clRc, &srvRc);
    if (clRc != WXNRC_DATA_ERROR) fail("Mismatched name accepted", NULL);
    (void) fprintf(stderr, "Expected error: %s\n", WXTLS_GetErrorStr(cl));
    WXTLS_Close(cl);
    WXTLS_Close(srv);
    WXSocket_Close(clSock);
    WXSocket_Close(srvSock);

    /* Plain (unencrypted) client talking to a TLS server */
    openPair(listenSock, port, &clSock, &srvSock);
    srv = WXTLS_Accept(srvCtx, srvSock);
    if (srv == NULL) fail("Connection allocation", NULL);
    if (WXSocket_Send(clSock, "GET / HTTP/1.0\r\n\r\n", 18, 0) != 18) {
        fail("Unable to send plain request", NULL);
    }
    for (idx = 0; idx < PACKET_COUNT; idx++) {
        srvRc = WXTLS_Handshake(srv);
        if (!isPending(srvRc)) break;
        (void) usleep(1000);
    }
    if (srvRc != WXNRC_DATA_ERROR) fail("Plain client accepted", NULL);
    (void) fprintf(stderr, "Expected error: %s\n", WXTLS_GetErrorStr(srv));
    WXTLS_Close(srv);
    WXSocket_Close(clSock);
    WXSocket_Close(srvSock);

    /* Check the arbitrary closure/SIGPIPE handling as a return code */
    for (loop = 0; loop < 2; loop++) {
        openPair(listenSock, port, &clSock, &srvSock);
        cl = WXTLS_Connect(clCtx, clSock, "localhost");
        srv = WXTLS_Accept(srvCtx, srvSock);
        if ((cl == NULL) || (srv == NULL)) fail("Connection allocation", NULL);
        handshakePair(cl, srv, &clRc, &srvRc);
        if ((clRc != WXNRC_OK) || (srvRc != WXNRC_OK)) {
            fail("Handshake for closed peer", NULL);
        }
        WXSocket_Close(srvSock);

        /* First send must work, second (closed) must not crash */
        for (idx = 0; idx < ((loop == 0) ? PACKET_COUNT : 1); idx++) {
            rc = WXTLS_Send(cl, "x", 1, &cnt);
            if ((rc != WXNRC_OK_WITH_DATA) && (!isPending(rc))) break;
            (void) usleep(1000);
        }
        if ((loop == 0) && (rc != WXNRC_SYS_ERROR) &&
                (rc != WXNRC_DISCONNECT)) {
            fail("Send to closed peer did not fail", WXTLS_GetErrorStr(cl));
        }
        (void) fprintf(stderr, "Closed peer: %s\n", WXTLS_GetErrorStr(cl));
        WXTLS_Close(cl);
        WXTLS_Close(srv);
        WXSocket_Close(clSock);
    }

    WXTLS_ReleaseContext(badCtx);
    WXTLS_ReleaseContext(clCtx);
    WXTLS_ReleaseContext(srvCtx);
    WXSocket_Close(listenSock);
    cleanCerts();

    (void) fprintf(stderr, "All tests passed\n");
    return 0;
}
