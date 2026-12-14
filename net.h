// Minimal TCP / TLS client transport for the stratum connection.
//
// Plain TCP uses Winsock; stratum+ssl:// uses Windows' own TLS stack
// (Schannel), so the miner needs neither libcurl nor OpenSSL.
#ifndef DGB_NET_H
#define DGB_NET_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct net_conn net_conn;

// Call once at startup (WSAStartup). Returns 0 on success.
int  net_init(void);

// Connect to host:port, with TLS if tls != 0. On failure returns NULL and
// writes a reason to err. Pool certificates are not verified: many mining
// pools use self-signed certificates, so TLS here gives privacy on the wire
// rather than server authentication (the same choice other miners make).
net_conn *net_connect(const char *host, int port, int tls,
                      char *err, size_t errlen);

// Send all len bytes. Returns 0 on success, -1 on error.
int  net_send(net_conn *c, const void *buf, int len);

// Receive up to len bytes. Returns bytes read (> 0), 0 if the peer closed
// the connection, or -1 on error. Blocks until data arrives (the socket has
// a 60 s receive timeout).
int  net_recv(net_conn *c, void *buf, int len);

// 1 if net_recv() has data to return within timeout_s seconds, else 0.
int  net_readable(net_conn *c, int timeout_s);

void net_close(net_conn *c);

#ifdef __cplusplus
}
#endif

#endif
