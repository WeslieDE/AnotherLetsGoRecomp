// Minimal WebSocket client (RFC 6455) for the WebTorrent trackers used by the online multiplayer. ws:// and wss://
// (TLS: OpenSSL loaded with dlopen on POSIX, SChannel on Windows). A connection belongs to one thread at a time.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct WsConn WsConn;

// ws:// or wss://host[:port][/path]. Resolves with getaddrinfo AF_UNSPEC and tries each address (IPv6 and IPv4). TLS
// verifies the certificate against the system's roots and the host name, with SNI. Blocks up to timeout_ms in total.
// NULL on failure (err filled).
WsConn *ws_connect(const char *url, int timeout_ms, char *err, int errlen);
// One text frame (client-masked); 0 ok, -1 failed/closed.
int ws_send_text(WsConn *c, const char *s, size_t n);
// Waits up to timeout_ms for one complete text (or binary) message. >0: its length, *out = malloc'd, NUL-terminated
// (the caller frees). 0: nothing within the timeout. -1: closed or error. Answers pings itself, reassembles fragments,
// handles close frames.
int ws_recv(WsConn *c, char **out, int timeout_ms);
// Sends a close frame (best effort) and frees.
void ws_close(WsConn *c);

// Sec-WebSocket-Accept for a client's Sec-WebSocket-Key (a server's handshake)
void ws_accept_key(const char *key, char out[32]);

// SHA-1 (the WebSocket handshake's; also runtime/hle/coop.c's message authentication)
#ifdef __cplusplus
extern "C" {
#endif
void ws_sha1(const uint8_t *d, size_t n, uint8_t out[20]);
#ifdef __cplusplus
}
#endif
