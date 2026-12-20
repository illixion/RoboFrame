#ifndef PSPKIOSK_WS_H
#define PSPKIOSK_WS_H

#include "tls_client.h"

/* Minimal RFC 6455 client over PSP TCP or TLS 1.2 (PspConn). Text frames
 * only (the RoboFrame protocol is all JSON text); control frames are
 * handled internally. Not thread-safe — one owner thread per connection. */

typedef struct {
    PspConn conn;
    int open;
} WsConn;

/* Open TCP (or TLS 1.2 if use_tls != 0) + WebSocket upgrade.
 * If token is non-empty, sends it in X-RoboFrame-Token header (not URL).
 * Returns 0 on success, -1 on failure. */
int wsConnect(WsConn *ws, const char *host, int port, int use_tls,
              const char *path_and_query, const char *token);

/* Send one text message. Returns 0, or -1 on transport failure. */
int wsSendText(WsConn *ws, const char *msg);

/* Wait up to timeout_ms for a complete text message. Returns message
 * length (>0, NUL-terminated into buf), 0 on timeout/no-data, -1 when
 * the connection is dead. Server CLOSE frames set *close_code (0
 * otherwise) and return -1 after echoing the close. */
int wsPoll(WsConn *ws, char *buf, int buflen, int timeout_ms, int *close_code);

void wsClose(WsConn *ws);

#endif
