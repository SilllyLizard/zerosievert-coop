/*
 * zsc_recv_spike.dll — Phase-0 receive-path spike for the ZERO Sievert co-op mod.
 *
 * Purpose: prove that a Steam Workshop / Catspeak mod can achieve full-duplex UDP by
 * loading a small native DLL via GameMaker's external_define and POLLING it each frame —
 * the receive path that pure Catspeak cannot do (no async-networking event is reachable
 * from a mod; see Docs/04-Phase0-Findings.md).
 *
 * ABI: all exports are cdecl, take/return `double` only (GameMaker external_call supports
 * ty_real/ty_string; doubles are the safe choice). No exceptions, no throws; every failure
 * path returns a negative error code so a bug degrades to a logged number instead of
 * crashing the game process. UDP on 127.0.0.1 only — nothing leaves the machine.
 *
 * Build (x64): see build.ps1 (invokes MSVC cl /LD, links ws2_32).
 */

#include <winsock2.h>
#include <ws2tcpip.h>
#include <string.h>

#pragma comment(lib, "ws2_32.lib")

#define ZSC_MAGIC_OK (-0.0)  /* unused sentinel placeholder */

static int    g_wsa_ready = 0;
static SOCKET g_recv = INVALID_SOCKET;   /* persistent listen socket for the polled model */

static void ensure_wsa(void)
{
    if (!g_wsa_ready)
    {
        WSADATA w;
        if (WSAStartup(MAKEWORD(2, 2), &w) == 0)
            g_wsa_ready = 1;
    }
}

static void fill_loopback(struct sockaddr_in *a, unsigned short port)
{
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a->sin_port = htons(port);
}

/* Sanity: confirms external_define/external_call reach this DLL at all. Returns 1.0. */
__declspec(dllexport) double zsc_version(void)
{
    return 1.0;
}

/*
 * Self-contained loopback proof, fully synchronous from GML's point of view:
 * bind a non-blocking recv socket on 127.0.0.1:port, send `magic` (as a double payload)
 * to it, then poll recvfrom until it arrives. Returns the received value (== magic on
 * success) or a negative error code.
 */
__declspec(dllexport) double zsc_selftest(double port_d, double magic_d)
{
    struct sockaddr_in addr;
    SOCKET rs, ss;
    u_long nb = 1;
    double payload = magic_d;
    double got = 0.0;
    int received = 0;
    long i;

    ensure_wsa();
    if (!g_wsa_ready) return -10.0;

    rs = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (rs == INVALID_SOCKET) return -1.0;
    fill_loopback(&addr, (unsigned short)port_d);
    if (bind(rs, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR) { closesocket(rs); return -2.0; }
    ioctlsocket(rs, FIONBIO, &nb);

    ss = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (ss == INVALID_SOCKET) { closesocket(rs); return -3.0; }

    if (sendto(ss, (const char *)&payload, (int)sizeof(payload), 0,
               (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR)
    {
        closesocket(rs); closesocket(ss); return -4.0;
    }

    /* loopback delivery is near-instant; bounded busy-poll, break on first datagram.
       200k non-blocking recvfroms is milliseconds — cap keeps the failure path from
       stalling the game's boot thread noticeably (see spike review). */
    for (i = 0; i < 200000L; i++)
    {
        char buf[64];
        int n = recvfrom(rs, buf, (int)sizeof(buf), 0, NULL, NULL);
        if (n == (int)sizeof(double)) { memcpy(&got, buf, sizeof(double)); received = 1; break; }
    }

    closesocket(rs);
    closesocket(ss);
    return received ? got : -5.0;
}

/* Polled model, primitive 1: (re)bind a persistent non-blocking listen socket. Returns 1.0 or negative. */
__declspec(dllexport) double zsc_listen(double port_d)
{
    struct sockaddr_in a;
    u_long nb = 1;
    SOCKET s;

    ensure_wsa();
    if (!g_wsa_ready) return -10.0;

    if (g_recv != INVALID_SOCKET) { closesocket(g_recv); g_recv = INVALID_SOCKET; }
    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1.0;
    fill_loopback(&a, (unsigned short)port_d);
    if (bind(s, (struct sockaddr *)&a, sizeof(a)) == SOCKET_ERROR) { closesocket(s); return -2.0; }
    ioctlsocket(s, FIONBIO, &nb);
    g_recv = s;
    return 1.0;
}

/* Polled model, primitive 2: send a double payload to 127.0.0.1:port. Returns 1.0 or negative. */
__declspec(dllexport) double zsc_send(double port_d, double value)
{
    struct sockaddr_in a;
    SOCKET s;
    double p = value;
    int r;

    ensure_wsa();
    if (!g_wsa_ready) return -10.0;

    s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return -1.0;
    fill_loopback(&a, (unsigned short)port_d);
    r = sendto(s, (const char *)&p, (int)sizeof(p), 0, (struct sockaddr *)&a, sizeof(a));
    closesocket(s);
    return (r == SOCKET_ERROR) ? -2.0 : 1.0;
}

/*
 * Polled model, primitive 3: non-blocking poll of the listen socket — this is what a mod
 * would call every step_normal_event. Returns the received double, or the sentinel
 * -1000000.0 when nothing is queued, or -999999.0 if not listening.
 */
__declspec(dllexport) double zsc_poll(void)
{
    char buf[64];
    int n;
    double v;

    if (g_recv == INVALID_SOCKET) return -999999.0;
    n = recvfrom(g_recv, buf, (int)sizeof(buf), 0, NULL, NULL);
    if (n == (int)sizeof(double)) { memcpy(&v, buf, sizeof(double)); return v; }
    return -1000000.0;
}

/* Close the persistent socket. Returns 1.0. */
__declspec(dllexport) double zsc_stop(void)
{
    if (g_recv != INVALID_SOCKET) { closesocket(g_recv); g_recv = INVALID_SOCKET; }
    return 1.0;
}
