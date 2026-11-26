/*
 * Wrapping elements for TLS encryption of socket connections (OpenSSL).
 *
 * Copyright (C) 2022-2026 J.M. Heisz.  All Rights Reserved.
 * See the LICENSE file accompanying the distribution your rights to use
 * this software.
 */
#ifndef WX_TLS_H
#define WX_TLS_H 1

/* Grab the standard definitions */
#include "socket.h"

/* Opaque references for the TLS context and connection instances */
typedef struct WXTLS_Context WXTLS_Context;
typedef struct WXTLS_Connection WXTLS_Connection;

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
                                         char *errMsg, int errMsgLen);

/* Special marker to support unverified peer connections */
extern char *nonVerifiedCAFile;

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
                                         int errMsgLen);

/**
 * Release a context created by one of the above methods.  The underlying
 * OpenSSL context is reference counted for connection cleanup support.
 *
 * @param ctx The context instance to release.
 */
void WXTLS_ReleaseContext(WXTLS_Context *ctx);

/**
 * Create a server-side TLS connection instance for an accepted socket, TLS
 * handshake needs to be negotiated.  Caller owns and must manage the socket.
 *
 * @param ctx The server context to create the connection from.
 * @param socketHandle The accepted (non-blocking) socket connection.
 * @return The connection instance or NULL on memory/library failure.
 */
WXTLS_Connection *WXTLS_Accept(WXTLS_Context *ctx, WXSocket socketHandle);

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
                                char *verifyName);

/**
 * Handle TLS handshake negotiation on the connection.
 *
 * @param conn The connection to perform the handshake for.
 * @return WXNRC_OK on completion, one of the other WXNRC_ return codes based
 *         on outcome (note that both read/write are possible).
 */
int WXTLS_Handshake(WXTLS_Connection *conn);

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
               size_t *countRef);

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
int WXTLS_Send(WXTLS_Connection *conn, void *buf, size_t len, size_t *countRef);

/**
 * Obtain the description of the last error that occurred on the connection.
 *
 * @param conn The connection to obtain the error for.
 * @return The error description (empty string if no error has occurred).
 */
const char *WXTLS_GetErrorStr(WXTLS_Connection *conn);

/**
 * Release the connection instance, issuing the TLS closure notify if the
 * conntection is still valid.  Does not close the underlying socket.
 *
 * @param conn The connection to release.
 */
void WXTLS_Close(WXTLS_Connection *conn);

#endif
