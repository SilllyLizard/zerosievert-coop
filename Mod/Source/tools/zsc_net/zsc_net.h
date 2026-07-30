/*
 * zsc_net — host-authoritative UDP transport for the ZERO Sievert co-op mod (Phase 1).
 *
 * Two layers:
 *   - Core (this header): session-instance API operating on byte buffers. Backend = UDP now,
 *     designed so a Steam P2P backend can replace the socket calls later. The localhost test
 *     harness drives many sessions in one process through this API.
 *   - DLL exports (in zsc_net.c, external_define'd from Catspeak): thin wrappers over ONE global
 *     session, using the double/string ABI (see Docs/05-Phase1-Networking.md).
 *
 * Model: one process is either a host (id 0, owns id assignment) or a client. 2-8 players.
 * Channels: 0 = reliable-ordered (control + critical state), 1 = unreliable (newest-wins).
 */
#ifndef ZSC_NET_H
#define ZSC_NET_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZSC_MAX_PEERS      8       /* host supports up to 8 clients; ids 0..8 (0 = host) */
#define ZSC_MAX_PAYLOAD    1024    /* max application bytes per packet (fits one UDP datagram) */
#define ZSC_PROTO_VER      1

/* error codes (negative) returned by host/join/send */
enum {
    ZSC_OK              =  0,
    ZSC_ERR_SOCKET      = -1,
    ZSC_ERR_BIND        = -2,
    ZSC_ERR_STATE       = -3,   /* wrong session state for this call */
    ZSC_ERR_FULL        = -4,   /* no free peer slot / session full */
    ZSC_ERR_TOOBIG      = -5,   /* payload > ZSC_MAX_PAYLOAD */
    ZSC_ERR_NOPEER      = -6,
    ZSC_ERR_RESOLVE     = -7
};

enum { ZSC_CH_RELIABLE = 0, ZSC_CH_UNRELIABLE = 1 };

/* zsc_stat() selector codes */
enum {
    ZSC_STAT_PEERS      = 0,   /* connected peer count */
    ZSC_STAT_LOCAL_ID   = 1,
    ZSC_STAT_SENT       = 2,   /* datagrams sent */
    ZSC_STAT_RECV       = 3,   /* datagrams received */
    ZSC_STAT_RESENT     = 4,   /* reliable retransmits */
    ZSC_STAT_DROPPED    = 5,   /* packets dropped (dupes/stale/malformed) */
    ZSC_STAT_DELIVERED  = 6    /* application payloads delivered to recv queue */
};

typedef struct zsc_session zsc_session;

/* lifecycle */
zsc_session* zsc_create(void);
void         zsc_destroy(zsc_session* s);

/* start as host on `port` (0 lets the OS pick — used by tests), max_players 2..8 (incl. host).
   start as client connecting to host_ip:port. `now_ms` seeds the session clock so freshly
   created peers are not immediately timed out on the first pump. Return ZSC_OK or negative. */
int          zsc_host(zsc_session* s, uint16_t port, int max_players, uint64_t now_ms);
int          zsc_join(zsc_session* s, const char* host_ip, uint16_t port, uint64_t now_ms);
int          zsc_host_steam(zsc_session* s, int max_players, uint64_t now_ms);
int          zsc_join_steam(zsc_session* s, const char* host_sid64, uint64_t now_ms);

/* the actual bound port (useful when host(0) let the OS choose); 0 if unbound */
uint16_t     zsc_local_port(zsc_session* s);

/* service the session: read datagrams, run acks/retransmits/timeouts, deliver in-order.
   `now_ms` is a monotonic clock in milliseconds (tests inject a fake clock; the DLL uses
   GetTickCount64). Returns the number of control events queued this call. */
int          zsc_pump(zsc_session* s, uint64_t now_ms);

/* dequeue one control event as a short string ("join 2", "leave 3", "welcome 1",
   "reject <reason>", "connected"). Returns length written (< cap), or 0 if none. */
int          zsc_poll_event(zsc_session* s, char* out, int cap);

/* queue an application packet. peer 0 = broadcast to all connected peers (host);
   a client may only send to peer 0 (the host). Returns ZSC_OK or negative. */
int          zsc_send(zsc_session* s, int peer_id, int channel, const void* data, int size);

/* copy the next in-order-delivered application payload into `out`; returns its length
   (0 = none). *from_id/*channel receive the packet's sender id and channel. */
int          zsc_recv(zsc_session* s, void* out, int cap, int* from_id, int* channel);

int          zsc_local_id(zsc_session* s);
int          zsc_peer_count(zsc_session* s);
double       zsc_stat(zsc_session* s, int code);
void         zsc_shutdown(zsc_session* s);

#ifdef __cplusplus
}
#endif
#endif /* ZSC_NET_H */
