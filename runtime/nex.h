// Online play's game server, inside this process (runtime/nex.c): what the game's NEX library expects of
// Nintendo's server, reached through services/nexnet.c (names, ssl) and services/bsd.c (sockets to 127.0.0.1).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The local port (host order) for the game's connection to host:port (starts the server); 0 = nothing there.
uint16_t nex_local_port(const char *host, uint16_t port);
// Which host:port a local port stands for (the game's view of its peer).
bool nex_local_owner(uint16_t local_port, char *host, size_t n, uint16_t *port);

// ldn.c: a message from another player's game server (called with ldn's lock held: only queue it)
void nex_on_peer(uint64_t from, const uint8_t *p, size_t n);

// services/nexnet.c
#include "net_compat.h"
hsock_t bsd_host_socket(int fd);  // (services/bsd.c) a game socket's host socket, HSOCK_BAD if none
bool nexnet_redirect(uint32_t dst_be, uint16_t port_be, uint16_t *local_port_be);
uint32_t nexnet_own_ip(void);  // network order
bool nexnet_unredirect(uint16_t local_port_be, uint32_t *dst_be, uint16_t *port_be);
