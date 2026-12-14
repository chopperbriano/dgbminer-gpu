// Minimal TCP / TLS client transport for the stratum connection: Winsock for
// TCP, Schannel (Windows' built-in TLS) for stratum+ssl://. See net.h.

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#define SECURITY_WIN32
#include <security.h>
#include <schannel.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "secur32.lib")

// One TLS record is at most 16 KB of payload plus header/trailer; keep room
// for two so a record that straddles reads always fits.
#define TLS_IN_MAX (2 * (16384 + 512))

struct net_conn {
    SOCKET     s;
    int        tls;
    CredHandle cred;
    CtxtHandle ctx;
    int        have_cred, have_ctx;
    SecPkgContext_StreamSizes sizes;

    // TLS receive state: in[0..in_len) holds bytes from the socket. After a
    // successful DecryptMessage the plaintext lives inside in[] at dec/avail,
    // and in[0..used) is the record it came from (consumed once read).
    char  in[TLS_IN_MAX];
    int   in_len;
    char *dec;
    int   avail;
    int   used;
};

int net_init(void)
{
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0 ? 0 : -1;
}

static int send_all(SOCKET s, const char *p, int len)
{
    while (len > 0) {
        const int n = send(s, p, len, 0);
        if (n <= 0) return -1;
        p += n;
        len -= n;
    }
    return 0;
}

static void set_err(char *err, size_t errlen, const char *what, long code)
{
    if (err && errlen) snprintf(err, errlen, "%s (0x%lx)", what, (unsigned long)code);
}

// ---------------------------------------------------------------------------
// TLS handshake
// ---------------------------------------------------------------------------
static int tls_handshake(net_conn *c, const char *host, char *err, size_t errlen)
{
    SCHANNEL_CRED sc;
    memset(&sc, 0, sizeof(sc));
    sc.dwVersion = SCHANNEL_CRED_VERSION;
    // Pools commonly use self-signed certificates: validate nothing (see net.h).
    sc.dwFlags = SCH_CRED_MANUAL_CRED_VALIDATION | SCH_CRED_NO_DEFAULT_CREDS
               | SCH_USE_STRONG_CRYPTO;
    sc.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;

    SECURITY_STATUS st = AcquireCredentialsHandleA(NULL, (LPSTR)UNISP_NAME_A,
        SECPKG_CRED_OUTBOUND, NULL, &sc, NULL, NULL, &c->cred, NULL);
    if (st != SEC_E_OK) { set_err(err, errlen, "TLS credentials failed", st); return -1; }
    c->have_cred = 1;

    const DWORD want = ISC_REQ_USE_SUPPLIED_CREDS | ISC_REQ_ALLOCATE_MEMORY
                     | ISC_REQ_CONFIDENTIALITY | ISC_REQ_REPLAY_DETECT
                     | ISC_REQ_SEQUENCE_DETECT | ISC_REQ_STREAM;
    int first = 1;
    c->in_len = 0;

    for (;;) {
        SecBuffer inb[2], outb[1];
        SecBufferDesc ind = { SECBUFFER_VERSION, 2, inb };
        SecBufferDesc outd = { SECBUFFER_VERSION, 1, outb };
        DWORD got = 0;

        inb[0].BufferType = SECBUFFER_TOKEN; inb[0].pvBuffer = c->in; inb[0].cbBuffer = c->in_len;
        inb[1].BufferType = SECBUFFER_EMPTY; inb[1].pvBuffer = NULL;  inb[1].cbBuffer = 0;
        outb[0].BufferType = SECBUFFER_TOKEN; outb[0].pvBuffer = NULL; outb[0].cbBuffer = 0;

        st = InitializeSecurityContextA(&c->cred, first ? NULL : &c->ctx,
                first ? (SEC_CHAR *)host : NULL, want, 0, 0,
                first ? NULL : &ind, 0, first ? &c->ctx : NULL, &outd, &got, NULL);
        if (first && (st == SEC_E_OK || st == SEC_I_CONTINUE_NEEDED)) c->have_ctx = 1;
        first = 0;

        // Send whatever token Schannel produced (also on SEC_E_OK).
        if (outb[0].pvBuffer && outb[0].cbBuffer) {
            const int r = send_all(c->s, (const char *)outb[0].pvBuffer, (int)outb[0].cbBuffer);
            FreeContextBuffer(outb[0].pvBuffer);
            if (r) { set_err(err, errlen, "TLS handshake send failed", WSAGetLastError()); return -1; }
        }

        if (st == SEC_E_INCOMPLETE_MESSAGE) {
            // Keep what we have; read more below.
        } else {
            // Unprocessed bytes (next handshake message or early app data)
            // are reported as SECBUFFER_EXTRA at the end of in[].
            if (inb[1].BufferType == SECBUFFER_EXTRA && inb[1].cbBuffer) {
                memmove(c->in, c->in + (c->in_len - inb[1].cbBuffer), inb[1].cbBuffer);
                c->in_len = (int)inb[1].cbBuffer;
            } else
                c->in_len = 0;

            if (st == SEC_E_OK) break;
            if (st != SEC_I_CONTINUE_NEEDED) {
                set_err(err, errlen, "TLS handshake failed", st);
                return -1;
            }
            if (c->in_len > 0) continue;   // more server data already buffered
        }

        if (c->in_len == (int)sizeof(c->in)) {
            set_err(err, errlen, "TLS handshake message too large", 0);
            return -1;
        }
        const int r = recv(c->s, c->in + c->in_len, (int)sizeof(c->in) - c->in_len, 0);
        if (r <= 0) {
            set_err(err, errlen, "TLS handshake: connection closed", WSAGetLastError());
            return -1;
        }
        c->in_len += r;
    }

    st = QueryContextAttributesA(&c->ctx, SECPKG_ATTR_STREAM_SIZES, &c->sizes);
    if (st != SEC_E_OK) { set_err(err, errlen, "TLS stream sizes failed", st); return -1; }
    return 0;
}

// ---------------------------------------------------------------------------
// Connect / close
// ---------------------------------------------------------------------------
net_conn *net_connect(const char *host, int port, int tls, char *err, size_t errlen)
{
    char portstr[16];
    struct addrinfo hints, *res = NULL, *ai;
    snprintf(portstr, sizeof(portstr), "%d", port);
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;

    const int gai = getaddrinfo(host, portstr, &hints, &res);
    if (gai != 0) {
        set_err(err, errlen, "cannot resolve pool host", gai);
        return NULL;
    }

    SOCKET s = INVALID_SOCKET;
    int last = 0;
    for (ai = res; ai; ai = ai->ai_next) {
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET) { last = WSAGetLastError(); continue; }
        if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0) break;
        last = WSAGetLastError();
        closesocket(s);
        s = INVALID_SOCKET;
    }
    freeaddrinfo(res);
    if (s == INVALID_SOCKET) {
        set_err(err, errlen, "cannot connect to pool", last);
        return NULL;
    }

    // Shares are small and latency-sensitive; detect dead links; and never
    // let a stalled peer block a recv() for more than 60 s.
    BOOL on = TRUE;
    DWORD rcv_ms = 60000;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on));
    setsockopt(s, SOL_SOCKET, SO_KEEPALIVE, (const char *)&on, sizeof(on));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcv_ms, sizeof(rcv_ms));

    net_conn *c = (net_conn *)calloc(1, sizeof(*c));
    if (!c) { closesocket(s); set_err(err, errlen, "out of memory", 0); return NULL; }
    c->s = s;
    c->tls = tls;
    if (tls && tls_handshake(c, host, err, errlen) != 0) {
        net_close(c);
        return NULL;
    }
    return c;
}

void net_close(net_conn *c)
{
    if (!c) return;
    if (c->have_ctx) DeleteSecurityContext(&c->ctx);
    if (c->have_cred) FreeCredentialsHandle(&c->cred);
    if (c->s != INVALID_SOCKET) closesocket(c->s);
    free(c);
}

// ---------------------------------------------------------------------------
// Send / receive
// ---------------------------------------------------------------------------
int net_send(net_conn *c, const void *buf, int len)
{
    if (!c) return -1;
    if (!c->tls) return send_all(c->s, (const char *)buf, len);

    const char *p = (const char *)buf;
    const int hdr = (int)c->sizes.cbHeader, trl = (int)c->sizes.cbTrailer;
    const int maxmsg = (int)c->sizes.cbMaximumMessage;
    char *rec = (char *)malloc(hdr + maxmsg + trl);
    if (!rec) return -1;

    int rc = 0;
    while (len > 0 && rc == 0) {
        const int n = len < maxmsg ? len : maxmsg;
        SecBuffer b[4];
        SecBufferDesc d = { SECBUFFER_VERSION, 4, b };
        memcpy(rec + hdr, p, n);
        b[0].BufferType = SECBUFFER_STREAM_HEADER;  b[0].pvBuffer = rec;           b[0].cbBuffer = hdr;
        b[1].BufferType = SECBUFFER_DATA;           b[1].pvBuffer = rec + hdr;     b[1].cbBuffer = n;
        b[2].BufferType = SECBUFFER_STREAM_TRAILER; b[2].pvBuffer = rec + hdr + n; b[2].cbBuffer = trl;
        b[3].BufferType = SECBUFFER_EMPTY;          b[3].pvBuffer = NULL;          b[3].cbBuffer = 0;
        if (EncryptMessage(&c->ctx, 0, &d, 0) != SEC_E_OK)
            rc = -1;
        else
            rc = send_all(c->s, rec, (int)(b[0].cbBuffer + b[1].cbBuffer + b[2].cbBuffer));
        p += n;
        len -= n;
    }
    free(rec);
    return rc;
}

int net_recv(net_conn *c, void *buf, int len)
{
    if (!c) return -1;
    if (!c->tls) {
        const int n = recv(c->s, (char *)buf, len, 0);
        return n > 0 ? n : (n == 0 ? 0 : -1);
    }

    for (;;) {
        // 1. Hand out plaintext from the last decrypted record.
        if (c->avail > 0) {
            const int n = len < c->avail ? len : c->avail;
            memcpy(buf, c->dec, n);
            c->dec += n;
            c->avail -= n;
            if (c->avail == 0) {
                memmove(c->in, c->in + c->used, c->in_len - c->used);
                c->in_len -= c->used;
                c->used = 0;
            }
            return n;
        }

        // 2. Try to decrypt the next record from buffered ciphertext.
        if (c->in_len > 0) {
            SecBuffer b[4];
            SecBufferDesc d = { SECBUFFER_VERSION, 4, b };
            b[0].BufferType = SECBUFFER_DATA; b[0].pvBuffer = c->in; b[0].cbBuffer = c->in_len;
            for (int i = 1; i < 4; i++) { b[i].BufferType = SECBUFFER_EMPTY; b[i].pvBuffer = NULL; b[i].cbBuffer = 0; }

            const SECURITY_STATUS st = DecryptMessage(&c->ctx, &d, 0, NULL);
            if (st == SEC_E_OK) {
                int extra = 0;
                c->dec = NULL;
                c->avail = 0;
                for (int i = 1; i < 4; i++) {
                    if (b[i].BufferType == SECBUFFER_DATA) {
                        c->dec = (char *)b[i].pvBuffer;
                        c->avail = (int)b[i].cbBuffer;
                    } else if (b[i].BufferType == SECBUFFER_EXTRA)
                        extra = (int)b[i].cbBuffer;
                }
                c->used = c->in_len - extra;
                if (c->avail == 0) {        // e.g. a session ticket: no payload
                    memmove(c->in, c->in + c->used, extra);
                    c->in_len = extra;
                    c->used = 0;
                }
                continue;
            }
            if (st == SEC_I_CONTEXT_EXPIRED) return 0;   // close_notify
            if (st != SEC_E_INCOMPLETE_MESSAGE) return -1;
        }

        // 3. Need more ciphertext.
        if (c->in_len == (int)sizeof(c->in)) return -1;
        const int r = recv(c->s, c->in + c->in_len, (int)sizeof(c->in) - c->in_len, 0);
        if (r == 0) return 0;
        if (r < 0) return -1;
        c->in_len += r;
    }
}

int net_readable(net_conn *c, int timeout_s)
{
    if (!c) return 0;
    if (c->tls && (c->avail > 0 || c->in_len > 0)) return 1;
    fd_set rd;
    struct timeval tv;
    FD_ZERO(&rd);
    FD_SET(c->s, &rd);
    tv.tv_sec = timeout_s;
    tv.tv_usec = 0;
    return select(0, &rd, NULL, NULL, &tv) > 0;
}
