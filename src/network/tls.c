/*
 * Wrapping elements for TLS encryption of socket connections (OpenSSL).
 *
 * Copyright (C) 2022-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#include "tls.h"
#include "mem.h"

/* Nothing to see here, if OpenSSL is not available */
#ifdef HAVE_OPENSSL_SSL_H

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdatomic.h>
#include <openssl/bio.h>
#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

/* Our context is a simple wrapper of the library context */
struct WXTLS_Context {
    SSL_CTX *sslCtx;
};

/* Similar for connection, with error state information */
struct WXTLS_Connection {
    SSL *ssl;

    /* Underlying socket for the connection and EOF marker */
    WXSocket socketHandle;
    int hitEof;

    /* On fatal error, connection is no longer functional (per library) */
    int failed;

    /* Retain last error message, if applicable */
    char errMsg[256];
};

/*
 * Capture/format an SSL error into the provided buffer.  Needs to happen
 * immediately before any yield (thread-local SSL content).
 */
static void captureError(char *buf, int len, const char *what,
                         const char *file) {
    unsigned long err = ERR_get_error();
    const char *reason = NULL;

    /* File errors appear as system errors */
    if ((err != 0) && (ERR_GET_LIB(err) == ERR_LIB_SYS)) {
        reason = strerror(ERR_GET_REASON(err));
    } else if (err != 0) {
        reason = ERR_reason_error_string(err);
    }
    if (reason == NULL) reason = "unknown error";

    (void) snprintf(buf, len, "%s%s%s: %s", what,
                    ((file != NULL) ? " " : ""),
                    ((file != NULL) ? file : ""), reason);
    ERR_clear_error();
}

/* Define a custom BIO using our socket methods for consistency */
static int sockBioWrite(BIO *bio, const char *buf, int len) {
    WXTLS_Connection *conn = (WXTLS_Connection *) BIO_get_data(bio);
    ssize_t rc;

    BIO_clear_retry_flags(bio);
    rc = WXSocket_Send(conn->socketHandle, buf, len, 0);
    if (rc > 0) return (int) rc;
    if (rc == 0) BIO_set_retry_write(bio);

    return -1;
}
static int sockBioRead(BIO *bio, char *buf, int len) {
    WXTLS_Connection *conn = (WXTLS_Connection *) BIO_get_data(bio);
    ssize_t rc;

    BIO_clear_retry_flags(bio);
    errno = 0;
    rc = WXSocket_Recv(conn->socketHandle, buf, len, 0);
    if (rc > 0) return (int) rc;
    if (rc == 0) {
        BIO_set_retry_read(bio);
    } else if ((rc == WXNRC_DISCONNECT) && (errno == 0)) {
        /* Connection closed, cleanly mark exit condition */
        conn->hitEof = TRUE;
        return 0;
    }

    return -1;
}
static long sockBioCtrl(BIO *bio, int cmd, long num, void *ptr) {
    WXTLS_Connection *conn = (WXTLS_Connection *) BIO_get_data(bio);

    /* Nothing is buffered, so flush always succeeds */
    if (cmd == BIO_CTRL_FLUSH) return 1;
    if (cmd == BIO_CTRL_EOF) return (conn->hitEof) ? 1 : 0;

    /* All others are not supported */
    return 0;
}

/* Only a single (common) method is required, created on first use */
static _Atomic(BIO_METHOD *) sockBioMethod = NULL;
static int initSockBioMethod() {
    BIO_METHOD *method, *unset = NULL;
    int type;

    if (atomic_load(&sockBioMethod) != NULL) return TRUE;

    type = BIO_get_new_index();
    if (type < 0) return FALSE;
    method = BIO_meth_new(type | BIO_TYPE_SOURCE_SINK, "WXSocket");
    if (method == NULL) return FALSE;
    if ((BIO_meth_set_write(method, sockBioWrite) != 1) ||
            (BIO_meth_set_read(method, sockBioRead) != 1) ||
            (BIO_meth_set_ctrl(method, sockBioCtrl) != 1)) {
        BIO_meth_free(method);
        return FALSE;
    }

    /* Can still have race condition, discard if another already defined */
    if (!atomic_compare_exchange_strong(&sockBioMethod, &unset, method)) {
        BIO_meth_free(method);
    }

    return TRUE;
}

/* Setup the base context information based on standard options */
static SSL_CTX *createBaseContext(const SSL_METHOD *method, char *errMsg,
                                  int errMsgLen) {
    SSL_CTX *sslCtx;

    ERR_clear_error();
    if (!initSockBioMethod()) {
        captureError(errMsg, errMsgLen, "Unable to create TLS socket method",
                     NULL);
        return NULL;
    }
    sslCtx = SSL_CTX_new(method);
    if (sslCtx == NULL) {
        captureError(errMsg, errMsgLen, "Unable to allocate TLS context",
                     NULL);
        return NULL;
    }
    if (SSL_CTX_set_min_proto_version(sslCtx, TLS1_2_VERSION) != 1) {
        captureError(errMsg, errMsgLen, "Unable to set TLS minimum protocol",
                     NULL);
        SSL_CTX_free(sslCtx);
        return NULL;
    }

    /* Standard connection options follow */
    (void) SSL_CTX_set_mode(sslCtx, SSL_MODE_ENABLE_PARTIAL_WRITE |
                                    SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
#ifdef SSL_OP_NO_RENEGOTIATION
    (void) SSL_CTX_set_options(sslCtx, SSL_OP_NO_RENEGOTIATION);
#endif
#ifdef SSL_OP_IGNORE_UNEXPECTED_EOF
    (void) SSL_CTX_set_options(sslCtx, SSL_OP_IGNORE_UNEXPECTED_EOF);
#endif

    return sslCtx;
}

/* On context completion, wrap the SSL context in our structure */
static WXTLS_Context *wrapContext(SSL_CTX *sslCtx, char *errMsg,
                                  int errMsgLen) {
    WXTLS_Context *ctx;

    ctx = (WXTLS_Context *) WXMalloc(sizeof(WXTLS_Context));
    if (ctx == NULL) {
        (void) snprintf(errMsg, errMsgLen,
                        "Memory failure allocating TLS context");
        SSL_CTX_free(sslCtx);
        return NULL;
    }
    ctx->sslCtx = sslCtx;

    return ctx;
}

/**
 * Create a TLS context for accepting (server) connections, loading the
 * certificate chain and private key from the provided files.
 *
 * @param certFile Path to the PEM file containing the server certificate,
 *                 followed by any intermediate certificates of the chain.
 * @param keyFile Path to the PEM file containing the matching private key.
 * @param ciphers Optional OpenSSL cipher list (TLS 1.2 and earlier), NULL for
 *                the library defaults.
 * @param errMsg Buffer to return error details on failure.
 * @param errMsgLen Size of the provided error message buffer.
 * @return The allocated context or NULL on error.
 */
WXTLS_Context *WXTLS_CreateServerContext(const char *certFile,
                                         const char *keyFile,
                                         const char *ciphers,
                                         char *errMsg, int errMsgLen) {
    SSL_CTX *sslCtx;

    sslCtx = createBaseContext(TLS_server_method(), errMsg, errMsgLen);
    if (sslCtx == NULL) return NULL;

    if (SSL_CTX_use_certificate_chain_file(sslCtx, certFile) != 1) {
        captureError(errMsg, errMsgLen, "Error loading certificate",
                     certFile);
        SSL_CTX_free(sslCtx);
        return NULL;
    }
    if (SSL_CTX_use_PrivateKey_file(sslCtx, keyFile,
                                    SSL_FILETYPE_PEM) != 1) {
        captureError(errMsg, errMsgLen, "Error loading private key",
                     keyFile);
        SSL_CTX_free(sslCtx);
        return NULL;
    }
    if (SSL_CTX_check_private_key(sslCtx) != 1) {
        captureError(errMsg, errMsgLen,
                     "Private key does not match certificate", keyFile);
        SSL_CTX_free(sslCtx);
        return NULL;
    }
    if ((ciphers != NULL) && (SSL_CTX_set_cipher_list(sslCtx, ciphers) != 1)) {
        captureError(errMsg, errMsgLen, "Invalid cipher list", ciphers);
        SSL_CTX_free(sslCtx);
        return NULL;
    }

    return wrapContext(sslCtx, errMsg, errMsgLen);
}

/* Special marker to indicate non-verification */
char *nonVerifiedCAFile = "_no_verify_";

/**
 * Create a TLS context for initiating (client) connections.
 *
 * @param caFile Path to the PEM file of trusted certificates to verify the
 *               server against, the special file marker to ignore peer
 *               validation or NULL to use the system default store.
 * @param errMsg Buffer to return error details on failure.
 * @param errMsgLen Size of the provided error message buffer.
 * @return The allocated context or NULL on error (see errMsg).
 */
WXTLS_Context *WXTLS_CreateClientContext(const char *caFile, char *errMsg,
                                         int errMsgLen) {
    SSL_CTX *sslCtx;
    int rc;

    sslCtx = createBaseContext(TLS_client_method(), errMsg, errMsgLen);
    if (sslCtx == NULL) return NULL;

    if (caFile == nonVerifiedCAFile) {
        SSL_CTX_set_verify(sslCtx, SSL_VERIFY_NONE, NULL);
    } else {
        SSL_CTX_set_verify(sslCtx, SSL_VERIFY_PEER, NULL);

        if (caFile != NULL) {
            rc = SSL_CTX_load_verify_locations(sslCtx, caFile, NULL);
        } else {
            rc = SSL_CTX_set_default_verify_paths(sslCtx);
        }
        if (rc != 1) {
            captureError(errMsg, errMsgLen, "Error loading trusted certs",
                         caFile);
            SSL_CTX_free(sslCtx);
            return NULL;
        }
    }

    return wrapContext(sslCtx, errMsg, errMsgLen);
}

/**
 * Release a context created by one of the above methods.  The underlying
 * OpenSSL context is reference counted for connection cleanup support.
 *
 * @param ctx The context instance to release.
 */
void WXTLS_ReleaseContext(WXTLS_Context *ctx) {
    if (ctx == NULL) return;
    SSL_CTX_free(ctx->sslCtx);
    WXFree(ctx);
}

/* Common connection allocator, bound to the socket */
static WXTLS_Connection *createConnection(WXTLS_Context *ctx,
                                          WXSocket socketHandle) {
    WXTLS_Connection *conn;
    BIO *bio;

    conn = (WXTLS_Connection *) WXMalloc(sizeof(WXTLS_Connection));
    if (conn == NULL) return NULL;
    conn->socketHandle = socketHandle;
    conn->hitEof = FALSE;
    conn->failed = FALSE;
    conn->errMsg[0] = '\0';

    ERR_clear_error();
    conn->ssl = SSL_new(ctx->sslCtx);
    if (conn->ssl == NULL) {
        ERR_clear_error();
        WXFree(conn);
        return NULL;
    }

    /* Create an instance of our custom BIO for WXSocket send/recv */
    bio = BIO_new(atomic_load(&sockBioMethod));
    if (bio == NULL) {
        ERR_clear_error();
        SSL_free(conn->ssl);
        WXFree(conn);
        return NULL;
    }
    BIO_set_data(bio, conn);
    BIO_set_init(bio, 1);

    /* Ownership of the BIO transfers to the SSL instance */
    SSL_set_bio(conn->ssl, bio, bio);

    return conn;
}

/**
 * Create a server-side TLS connection instance for an accepted socket, TLS
 * handshake needs to be negotiated.  Caller owns and must manage the socket.
 *
 * @param ctx The server context to create the connection from.
 * @param socketHandle The accepted (non-blocking) socket connection.
 * @return The connection instance or NULL on memory/library failure.
 */
WXTLS_Connection *WXTLS_Accept(WXTLS_Context *ctx, WXSocket socketHandle) {
    WXTLS_Connection *conn = createConnection(ctx, socketHandle);

    if (conn == NULL) return NULL;
    SSL_set_accept_state(conn->ssl);

    return conn;
}

/**
 * Create a client-side TLS connection instance for a connected socket, TLS
 * handshake needs to be negotiated.  Caller owns and must manage the socket.
 *
 * @param ctx The client context to create the connection from.
 * @param socketHandle The connected (non-blocking) socket.
 * @param verifyName The target name for the server verification (and SNI).
 * @return The connection instance or NULL on memory/library failure.
 */
WXTLS_Connection *WXTLS_Connect(WXTLS_Context *ctx, WXSocket socketHandle,
                                char *verifyName) {
    WXTLS_Connection *conn = createConnection(ctx, socketHandle);
    X509_VERIFY_PARAM *param;

    if (conn == NULL) return NULL;
    SSL_set_connect_state(conn->ssl);

    if (verifyName != NULL) {
        param = SSL_get0_param(conn->ssl);
        if (X509_VERIFY_PARAM_set1_ip_asc(param, verifyName) != 1) {
            ERR_clear_error();
            if ((SSL_set_tlsext_host_name(conn->ssl, verifyName) != 1) ||
                    (SSL_set1_host(conn->ssl, verifyName) != 1)) {
                ERR_clear_error();
                WXTLS_Close(conn);
                return NULL;
            }
        }
    }

    return conn;
}

/* Translate SSL result/error to the matching WXNRC_ return code */
static int mapResult(WXTLS_Connection *conn, int rc, int sysErr) {
    int sslErr = SSL_get_error(conn->ssl, rc);
    long vfy;

    /* Handle the 'normal' result cases */
    if (sslErr == SSL_ERROR_WANT_READ) return WXNRC_READ_REQUIRED;
    if (sslErr == SSL_ERROR_WANT_WRITE) return WXNRC_WRITE_REQUIRED;

    if (sslErr == SSL_ERROR_ZERO_RETURN) {
        (void) snprintf(conn->errMsg, sizeof(conn->errMsg),
                        "Connection closed by peer");
        ERR_clear_error();
        return WXNRC_DISCONNECT;
    }

    /* Everything else is a fatal connection error */
    conn->failed = TRUE;
    if ((sslErr == SSL_ERROR_SYSCALL) && (ERR_peek_error() == 0)) {
        if (sysErr == 0) {
            /* Disconnects in older SSL versions appear as system errors */
            (void) snprintf(conn->errMsg, sizeof(conn->errMsg),
                            "Connection closed by peer");
            return WXNRC_DISCONNECT;
        }
        (void) snprintf(conn->errMsg, sizeof(conn->errMsg),
                        "Socket error: %s", strerror(sysErr));
        return WXNRC_SYS_ERROR;
    }

    /* A more specific (non-system) SSL error */
    vfy = SSL_get_verify_result(conn->ssl);
    if (vfy != X509_V_OK) {
        (void) snprintf(conn->errMsg, sizeof(conn->errMsg),
                        "Certificate verification failed: %s",
                        X509_verify_cert_error_string(vfy));
        ERR_clear_error();
    } else {
        captureError(conn->errMsg, sizeof(conn->errMsg),
                     "TLS protocol error", NULL);
    }

    return WXNRC_DATA_ERROR;
}

/**
 * Handle TLS handshake negotiation on the connection.
 *
 * @param conn The connection to perform the handshake for.
 * @return WXNRC_OK on completion, one of the other WXNRC_ return codes based
 *         on outcome (note that both read/write are possible).
 */
int WXTLS_Handshake(WXTLS_Connection *conn) {
    int rc, sysErr;

    ERR_clear_error();
    errno = 0;
    rc = SSL_do_handshake(conn->ssl);
    sysErr = errno;
    if (rc == 1) return WXNRC_OK;

    return mapResult(conn, rc, sysErr);
}

/**
 * Read incoming content for the connection, completing handshake if necessary.
 *
 * @param conn The connection to read from.
 * @param buf Reference to block of memory to be read into.
 * @param len Number of bytes to attempt to read.
 * @param countRef Reference through which the number of bytes read is
 *                 returned (only valid for WXNRC_OK_WITH_DATA).
 * @return WXNRC_OK_WITH_DATA if content was read, otherwise one of the
 *         WXNRC_ wait/error conditions based on outcome.
 */
int WXTLS_Recv(WXTLS_Connection *conn, void *buf, size_t len,
               size_t *countRef) {
    size_t cnt = 0;
    int rc, sysErr;

    ERR_clear_error();
    errno = 0;
    rc = SSL_read_ex(conn->ssl, buf, len, &cnt);
    sysErr = errno;
    if (rc == 1) {
        *countRef = cnt;
        return WXNRC_OK_WITH_DATA;
    }

    return mapResult(conn, rc, sysErr);
}

/**
 * Write content to the connection, may not write the full data.  Completes
 * handshake if required.
 *
 * @param conn The connection to write to.
 * @param buf Reference to block of memory to be written.
 * @param len Number of bytes to attempt to write.
 * @param countRef Reference through which the number of bytes written is
 *                 returned (only valid for WXNRC_OK_WITH_DATA).
 * @return WXNRC_OK_WITH_DATA if some content was written, otherwise one of the
 *         WXNRC_ wait/error conditions based on outcome.
 */
int WXTLS_Send(WXTLS_Connection *conn, void *buf, size_t len,
               size_t *countRef) {
    size_t cnt = 0;
    int rc, sysErr;

    ERR_clear_error();
    errno = 0;
    rc = SSL_write_ex(conn->ssl, buf, len, &cnt);
    sysErr = errno;
    if (rc == 1) {
        *countRef = cnt;
        return WXNRC_OK_WITH_DATA;
    }

    return mapResult(conn, rc, sysErr);
}

/**
 * Obtain the description of the last error that occurred on the connection.
 *
 * @param conn The connection to obtain the error for.
 * @return The error description (empty string if no error has occurred).
 */
const char *WXTLS_GetErrorStr(WXTLS_Connection *conn) {
    return conn->errMsg;
}

/**
 * Release the connection instance, issuing the TLS closure notify if the
 * conntection is still valid.  Does not close the underlying socket.
 *
 * @param conn The connection to release.
 */
void WXTLS_Close(WXTLS_Connection *conn) {
    if (conn == NULL) return;

    /* Per docs, don't send shutdown if fatal error has occurred */
    if ((!conn->failed) && (SSL_is_init_finished(conn->ssl))) {
        ERR_clear_error();
        (void) SSL_shutdown(conn->ssl);
        ERR_clear_error();
    }
    SSL_free(conn->ssl);
    WXFree(conn);
}

#endif
