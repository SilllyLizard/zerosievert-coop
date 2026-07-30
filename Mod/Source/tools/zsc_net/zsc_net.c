/*
 * zsc_net.c — UDP transport core + external_define DLL exports. See zsc_net.h / Docs/05.
 * Plain C, single translation unit. Winsock UDP. Reliable-ordered + unreliable channels.
 */
#include "zsc_net.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>

#pragma comment(lib, "ws2_32.lib")

/* ---- tunables ---- */
#define RTO_MS         120     /* reliable retransmit timeout */
#define HEARTBEAT_MS   200     /* heartbeat/ack cadence */
#define TIMEOUT_MS     15000   /* drop a silent peer after this (generous: game pauses/loads stall the host pump) */
#define PAUSE_FORGIVE_MS 1000  /* a single pump gap longer than this = a local freeze (pause/load/alt-tab),
                                  not a peer going silent -> forgive all peers instead of dropping them */
#define RESEND_CAP     128     /* in-flight reliable packets per peer */
#define RELAYQ_CAP     32      /* per-peer overflow ring for host relays when the window is full */
#define REORDER_CAP    128     /* buffered out-of-order reliable packets per peer */
#define RECVQ_CAP      256     /* delivered application payloads awaiting zsc_recv */
#define EVENTQ_CAP     64

#define MAGIC          0x5A53u
#define HDR_SIZE       14      /* magic2 type1 channel1 seq2 ack2 ackbits4 length2 */

enum { PKT_HELLO = 1, PKT_WELCOME, PKT_REJECT, PKT_HEARTBEAT, PKT_DATA, PKT_DISCONNECT };
enum { PS_FREE = 0, PS_CONNECTING, PS_CONNECTED };

typedef struct {
    int      used;
    uint16_t seq;
    uint64_t send_time;
    int      len;                       /* full datagram length (header+payload) */
    unsigned char data[HDR_SIZE + ZSC_MAX_PAYLOAD];
} sndslot_t;

typedef struct {
    int      used;
    uint16_t seq;
    uint8_t  type;
    int      plen;
    unsigned char payload[ZSC_MAX_PAYLOAD];
} rcvslot_t;

typedef struct {
    int      state;
    struct sockaddr_in addr;
    int      id;
    uint64_t last_recv;

    /* reliable send */
    uint16_t rel_send_seq;
    sndslot_t sndq[RESEND_CAP];

    /* reliable recv (in-order) */
    uint16_t rel_recv_next;             /* next seq to deliver */
    rcvslot_t reorder[REORDER_CAP];
    uint16_t recv_latest;               /* highest reliable seq seen (for acks we send) */
    uint32_t recv_bits;

    /* unreliable */
    uint16_t unrel_send_seq;
    uint16_t unrel_recv_latest;
    int      unrel_seen;

    uint64_t last_heartbeat_sent;
    int      transport_dead;            /* set by the steam status callback: link is gone NOW */

    /* host relay overflow: when a relayed reliable finds this peer's send window full,
       it queues here (order-preserving) and is flushed at the next pump. Bridges the
       raid-start reliable burst; a truly silent peer still times out at TIMEOUT_MS and
       resyncs on rejoin, so on ring overflow we drop the oldest (counted). */
    struct { int len; unsigned char data[ZSC_MAX_PAYLOAD]; } relq[RELAYQ_CAP];
    int relq_head, relq_tail;
} peer_t;

struct zsc_session {
    SOCKET   sock;
    int      transport;                 /* 0 = UDP, 1 = SteamNetworkingSockets P2P */
    uint32_t steam_listen;              /* HSteamListenSocket (host) */
    uint32_t steam_grp;                 /* HSteamNetPollGroup (all conns drain here) */
    int      is_host;
    int      local_id;
    int      max_players;

    peer_t   peers[ZSC_MAX_PEERS];      /* host: clients; client: [0] = host */

    char     events[EVENTQ_CAP][64];
    int      ev_head, ev_tail;

    struct {
        int used, from, ch, len;
        unsigned char data[ZSC_MAX_PAYLOAD];
    } recvq[RECVQ_CAP];
    int      rq_head, rq_tail;

    /* stats */
    double   st_sent, st_recv, st_resent, st_dropped, st_delivered;
    uint64_t now;
    uint64_t last_pump;   /* now_ms of the previous pump; used to detect a local freeze/pause */
};

/* The build identity. Bump this for EVERY release; it must equal the git tag,
   and both ends of a session must match exactly. */
#define ZSC_MOD_VERSION  "0.8.18"

/* ---- little-endian read/write ---- */
static void w16(unsigned char* p, uint16_t v){ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); }
static void w32(unsigned char* p, uint32_t v){ p[0]=(unsigned char)v; p[1]=(unsigned char)(v>>8); p[2]=(unsigned char)(v>>16); p[3]=(unsigned char)(v>>24); }
static uint16_t r16(const unsigned char* p){ return (uint16_t)(p[0] | (p[1]<<8)); }
static uint32_t r32(const unsigned char* p){ return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }

/* ---- build parity ----
   The HELLO/WELCOME carry a numeric build id so two mismatched installs refuse
   each other instead of connecting and then desyncing in confusing ways. The
   number is DERIVED from ZSC_MOD_VERSION by the same parser the updater uses,
   so a release tag and a running build compare identically. */
static long upd_vernum(const char* tag);          /* defined in the updater section */

static uint32_t zsc_ver_u32(void){
    long v = upd_vernum(ZSC_MOD_VERSION);
    return (v < 0) ? 0u : (uint32_t)v;
}

/* 8006 -> "0.8.6"; 0 means a build from before parity existed */
static void zsc_ver_fmt(char* out, int cap, uint32_t v){
    if (!v){ strncpy(out, "an older build", (size_t)cap - 1); out[cap - 1] = 0; return; }
    _snprintf(out, (size_t)cap - 1, "%u.%u.%u", v / 1000000u, (v / 1000u) % 1000u, v % 1000u);
    out[cap - 1] = 0;    /* MSVC _snprintf does not terminate on truncation */
}

/* ---- why the last JOIN attempt failed ----
   A short token that GML expands into prose. FIRST WRITER WINS: the root cause
   (a refusal, a version mismatch) fires before the generic consequences, and the
   generic watchdog must never overwrite the specific reason. */
static char g_join_err[128] = {0};

static void zsc_join_err(const char* fmt, ...){
    va_list ap;
    if (g_join_err[0]) return;                    /* keep the first, truest reason */
    va_start(ap, fmt);
    _vsnprintf(g_join_err, sizeof(g_join_err) - 1, fmt, ap);
    va_end(ap);
    g_join_err[sizeof(g_join_err) - 1] = 0;
}

/* ---- host side: why we last refused somebody (so the HOST can see it too) ---- */
static char   g_last_reject[64] = {0};
static double g_reject_seq = 0;                   /* monotonic; GML edge-detects it */

static void zsc_reject_note(const char* kind, uint32_t theirs){
    char vs[24], line[64];
    const char* k = kind;
    static char     last[64] = {0};
    static uint64_t last_ms = 0;
    uint64_t nowms = (uint64_t)GetTickCount64();
    zsc_ver_fmt(vs, sizeof(vs), theirs);
    /* name the side that is behind: "verold" = the joiner is, "vernew" = we are */
    if (!strcmp(kind, "ver")) k = (theirs < zsc_ver_u32()) ? "verold" : "vernew";
    _snprintf(line, sizeof(line) - 1, "%s %s", k, vs);
    line[sizeof(line) - 1] = 0;
    /* a refused client keeps retransmitting its reliable HELLO, which lands here every
       ~120ms -- without this the host's toast would restart forever */
    if (!strcmp(line, last) && (nowms - last_ms) < 5000) return;
    strncpy(last, line, sizeof(last) - 1); last[sizeof(last) - 1] = 0;
    last_ms = nowms;
    strncpy(g_last_reject, line, sizeof(g_last_reject) - 1);
    g_last_reject[sizeof(g_last_reject) - 1] = 0;
    g_reject_seq += 1;
}

/* app-range connection-close codes: Steam relays these to the other end intact,
   which is far more reliable than parsing the human-readable debug string */
#define ZSC_CLOSE_NOTFRIEND  1001

/* seq_gt: is a strictly newer than b, in 16-bit wraparound space */
static int seq_gt(uint16_t a, uint16_t b){ return a != b && (uint16_t)(a - b) < 0x8000u; }

/* ---- winsock init (ref-counted) ---- */
static int g_wsa = 0;
static void wsa_up(void){ if (!g_wsa){ WSADATA w; if (WSAStartup(MAKEWORD(2,2), &w) == 0) g_wsa = 1; } }

static void addr_make(struct sockaddr_in* a, uint32_t ip_host_order, uint16_t port){
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = htonl(ip_host_order);
    a->sin_port = htons(port);
}
static int addr_eq(const struct sockaddr_in* a, const struct sockaddr_in* b){
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void push_event(zsc_session* s, const char* fmt, ...){
    int next = (s->ev_tail + 1) % EVENTQ_CAP;
    if (next == s->ev_head) return;                 /* full: drop oldest-preserving */
    va_list ap; va_start(ap, fmt);
    vsnprintf(s->events[s->ev_tail], sizeof(s->events[0]), fmt, ap);
    va_end(ap);
    s->ev_tail = next;
}

/* returns 1 if the payload was queued, 0 if the recv queue is full (caller decides what to do) */
/* ---- 3-player relay ----
   Client-originated player-state messages must reach the OTHER clients; the host
   forwards the raw payload. Identity rides IN the payload -- after a hop the
   transport-level last_from is the host. Host-only requests (HIT/CREQ/SLEEP/TRADE/
   VER) and host-originated world sync are never relayed: payload[0] partitions
   the space completely. 35 = PJOIN (peer roster event, host-originated broadcast,
   listed for symmetry; it never arrives inbound at the host). */
static double g_relay_drops = 0;
/* Offset of the SENDER-NETID byte inside each client-originated message, or -1.
   Verified against every zsc_net_send_* packer. The host OVERWRITES this byte with
   the transport-level sender before delivering or relaying: identity used to ride
   in the payload unchecked, so any peer could impersonate any other (security
   audit) -- forging kills onto someone else's save, faking another player's
   position, etc. */
static int zsc_relay_id_ofs(unsigned char t){
    switch (t){
        case 1: case 2: case 9: case 15: case 17:
        case 18: case 22: case 25: case 36: case 37: case 38: case 40:
            return 1;
        /* NOT 26 (DOWN): its byte 2 is the SUBJECT netid -- for a revive that is the
           TARGET being revived, not the sender. Stamping it broke revives outright. */
        case 33: case 34:
            return 2;
        default:
            return -1;
    }
}

static int zsc_relay_ok(unsigned char t){
    switch (t){
        case 1: case 2: case 9: case 10: case 11: case 12: case 13:
        case 15: case 17: case 18: case 22: case 25: case 26: case 29:
        case 33: case 34: case 37: case 38: case 40:
            return 1;
        default:
            return 0;
    }
}

static int deliver_payload(zsc_session* s, int from, int ch, const unsigned char* p, int len){
    int next = (s->rq_tail + 1) % RECVQ_CAP;
    if (next == s->rq_head) return 0;                      /* recv queue full */
    if (len > ZSC_MAX_PAYLOAD) len = ZSC_MAX_PAYLOAD;
    s->recvq[s->rq_tail].from = from;
    s->recvq[s->rq_tail].ch   = ch;
    s->recvq[s->rq_tail].len  = len;
    if (len > 0) memcpy(s->recvq[s->rq_tail].data, p, (size_t)len);
    s->rq_tail = next;
    s->st_delivered++;
    return 1;
}

/* ---- test-only packet loss injection (0 in production) ---- */
static int      g_test_drop_permille = 0;
static uint32_t g_test_rng = 1;
static int test_should_drop(void){
    if (g_test_drop_permille <= 0) return 0;
    g_test_rng = g_test_rng * 1664525u + 1013904223u;
    return (int)((g_test_rng >> 16) % 1000u) < g_test_drop_permille;
}
/* exported for the test harness only; production never calls it */
__declspec(dllexport) void zsc__test_set_drop(int permille, unsigned seed){
    g_test_drop_permille = permille; g_test_rng = seed ? seed : 1;
}
static void steam_send_link(zsc_session* s, const void* buf, int len, const struct sockaddr_in* to);
static void steam_close_peer_conn(zsc_session* s, peer_t* pr, int linger);
static void net_sendto(zsc_session* s, const void* buf, int len, const struct sockaddr_in* to){
    if (s->transport == 1){ steam_send_link(s, buf, len, to); return; }
    if (test_should_drop()) return;                 /* simulate loss */
    sendto(s->sock, (const char*)buf, len, 0, (const struct sockaddr*)to, sizeof(*to));
}

/* The ack we advertise to a peer: cumulative (highest contiguously delivered reliable seq) +
   selective bits for the 32 seqs above the gap that we've buffered out of order. */
static void compute_ack(peer_t* pr, uint16_t* cum, uint32_t* bits){
    int j, f;
    *cum = (uint16_t)(pr->rel_recv_next - 1);
    *bits = 0;
    for (j = 0; j < 32; j++){
        uint16_t want = (uint16_t)(pr->rel_recv_next + 1 + j);
        for (f = 0; f < REORDER_CAP; f++)
            if (pr->reorder[f].used && pr->reorder[f].seq == want){ *bits |= (1u << j); break; }
    }
}

/* ---- low-level send of one datagram to a peer ---- */
static void raw_send(zsc_session* s, peer_t* pr, uint8_t type, uint8_t channel,
                     uint16_t seq, const unsigned char* payload, int plen){
    unsigned char buf[HDR_SIZE + ZSC_MAX_PAYLOAD];
    if (plen < 0) plen = 0;
    if (plen > ZSC_MAX_PAYLOAD) plen = ZSC_MAX_PAYLOAD;
    uint16_t acum; uint32_t abits; compute_ack(pr, &acum, &abits);
    w16(buf, MAGIC);
    buf[2] = type;
    buf[3] = channel;
    w16(buf + 4, seq);
    w16(buf + 6, acum);                 /* piggyback our cumulative ack of the peer's reliable stream */
    w32(buf + 8, abits);
    w16(buf + 12, (uint16_t)plen);
    if (plen > 0) memcpy(buf + HDR_SIZE, payload, (size_t)plen);
    net_sendto(s, buf, HDR_SIZE + plen, &pr->addr);
    s->st_sent++;
}

/* queue a reliable message: assign seq, send, store for retransmit */
static int rel_send(zsc_session* s, peer_t* pr, uint8_t type, uint8_t channel,
                    const unsigned char* payload, int plen){
    int i;
    uint16_t seq;
    if (plen < 0) plen = 0;
    if (plen > ZSC_MAX_PAYLOAD) plen = ZSC_MAX_PAYLOAD;      /* defense-in-depth (mirror raw_send) */
    /* reserve a slot BEFORE consuming a sequence number — a full queue must not burn a seq,
       which would leave a permanent gap that stalls the receiver's in-order stream forever. */
    for (i = 0; i < RESEND_CAP; i++) if (!pr->sndq[i].used) break;
    if (i == RESEND_CAP) return ZSC_ERR_FULL;
    seq = pr->rel_send_seq++;
    /* build the datagram once and keep it for retransmit */
    {
        sndslot_t* sl = &pr->sndq[i];
        uint16_t acum; uint32_t abits; compute_ack(pr, &acum, &abits);
        sl->used = 1; sl->seq = seq; sl->send_time = s->now;
        w16(sl->data, MAGIC);
        sl->data[2] = type; sl->data[3] = channel;
        w16(sl->data + 4, seq);
        w16(sl->data + 6, acum);
        w32(sl->data + 8, abits);
        w16(sl->data + 12, (uint16_t)(plen < 0 ? 0 : plen));
        if (plen > 0) memcpy(sl->data + HDR_SIZE, payload, (size_t)plen);
        sl->len = HDR_SIZE + (plen < 0 ? 0 : plen);
        net_sendto(s, sl->data, sl->len, &pr->addr);
        s->st_sent++;
    }
    return ZSC_OK;
}

/* clear reliable packets the peer has confirmed via its (cumulative, selective-bits) ack.
   cum = highest contiguously-delivered seq; bit d = the seq (cum+2+d) was buffered. */
static void process_ack(peer_t* pr, uint16_t cum, uint32_t bits){
    int i;
    for (i = 0; i < RESEND_CAP; i++){
        if (!pr->sndq[i].used) continue;
        uint16_t sq = pr->sndq[i].seq;
        if (!seq_gt(sq, cum)) { pr->sndq[i].used = 0; continue; }   /* sq <= cum: cumulatively acked */
        uint16_t d = (uint16_t)(sq - (uint16_t)(cum + 2));          /* selectively acked (buffered above gap) */
        if (d < 32 && (bits & (1u << d))) pr->sndq[i].used = 0;
    }
}

static peer_t* find_peer_by_addr(zsc_session* s, const struct sockaddr_in* a){
    int i;
    for (i = 0; i < ZSC_MAX_PEERS; i++)
        if (s->peers[i].state != PS_FREE && addr_eq(&s->peers[i].addr, a)) return &s->peers[i];
    return NULL;
}
static peer_t* find_peer_by_id(zsc_session* s, int id){
    int i;
    for (i = 0; i < ZSC_MAX_PEERS; i++)
        if (s->peers[i].state != PS_FREE && s->peers[i].id == id) return &s->peers[i];
    return NULL;
}

static void peer_init(peer_t* pr, const struct sockaddr_in* a, int id, uint64_t now){
    memset(pr, 0, sizeof(*pr));
    pr->state = PS_CONNECTING;
    pr->addr = *a;
    pr->id = id;
    pr->last_recv = now;
}

/* process one in-order reliable message. Returns 1 if consumed (advance the stream),
   0 if it could not be delivered right now (recv queue full) — the caller must NOT advance
   or ack, so the sender keeps retransmitting until we have room (backpressure). */
static void relq_push(peer_t* pr, const unsigned char* p, int len);
static void relq_flush(zsc_session* s, peer_t* pr);

static int handle_reliable(zsc_session* s, peer_t* pr, uint8_t type,
                           const unsigned char* payload, int plen){
    switch (type){
    case PKT_HELLO:
        /* host side: peer already created on first contact; dupes need nothing here */
        return 1;
    case PKT_WELCOME:
        if (!s->is_host && plen >= 2){
            /* the gate has to be symmetric: an OLD host cannot refuse US (our
               HELLO still looks valid to it), so we refuse it. A 2-byte WELCOME
               means the host predates build parity. */
            uint32_t hv = (plen >= 6) ? r32(payload + 2) : 0u;
            if (hv != zsc_ver_u32()){
                char hs[24];
                zsc_ver_fmt(hs, sizeof(hs), hv);
                zsc_join_err("%s %s", (hv < zsc_ver_u32()) ? "verold" : "vernew", hs);
                push_event(s, "reject ver %s", hs);
                /* tell the old host we are going, THEN close: every other slot-freeing
                   path in this file closes the transport first, and skipping it leaked
                   the connection and left a 15s ghost peer (+ puppet) on their side */
                raw_send(s, pr, PKT_DISCONNECT, ZSC_CH_RELIABLE, pr->rel_send_seq, NULL, 0);
                steam_close_peer_conn(s, pr, 0);
                pr->state = PS_FREE;          /* never promote to CONNECTED */
                return 1;
            }
            s->local_id = payload[0];
            pr->id = 0;                 /* the host is peer id 0 */
            pr->state = PS_CONNECTED;
            push_event(s, "welcome %d", s->local_id);
            push_event(s, "connected");
        }
        return 1;
    case PKT_DATA:
    {
        unsigned char _stbuf[ZSC_MAX_PAYLOAD];
        int _stofs;
        int _drc;
        if (s->is_host && plen >= 1){
            _stofs = zsc_relay_id_ofs(payload[0]);
            if (_stofs >= 0){
                if (plen <= _stofs) return 1;             /* cannot carry its identity byte: malformed, drop */
                if (plen > (int)sizeof(_stbuf)) return 1; /* belt: never memcpy past the scratch buffer */
                if (payload[_stofs] != (unsigned char)pr->id){
                    memcpy(_stbuf, payload, (size_t)plen);
                    _stbuf[_stofs] = (unsigned char)pr->id;   /* the host is the authority on WHO sent this */
                    payload = _stbuf;
                }
            }
        }
        _drc = deliver_payload(s, pr->id, ZSC_CH_RELIABLE, payload, plen);  /* 0 if recvq full */
        /* host relay (reliable): dedup/order already resolved above, and gating on
           _drc means a recvq-full redelivery cannot double-relay. ERR_FULL to a
           destination drops with a counter; player-state reliables re-send on
           change, so a drop self-heals. */
        if (_drc && s->is_host && plen >= 1 && zsc_relay_ok(payload[0])){
            int ri;
            for (ri = 0; ri < ZSC_MAX_PEERS; ri++){
                peer_t* dst = &s->peers[ri];
                if (dst->state != PS_CONNECTED || dst->id == pr->id) continue;
                if (dst->relq_head != dst->relq_tail){
                    relq_push(dst, payload, plen);           /* preserve order behind the backlog */
                } else if (rel_send(s, dst, PKT_DATA, ZSC_CH_RELIABLE, payload, plen) == ZSC_ERR_FULL){
                    relq_push(dst, payload, plen);           /* window full: queue, don't lose it */
                }
            }
        }
        return _drc;
    }
    case PKT_DISCONNECT:
        push_event(s, "leave %d", pr->id);
        steam_close_peer_conn(s, pr, 0);
        pr->state = PS_FREE;
        /* the HOST left a client session: drop our assigned id so the app's is-client checks revert to
           vanilla solo behavior (world sim, weather, restock resume locally). */
        if (!s->is_host && pr->id == 0) s->local_id = -1;
        return 1;
    default:
        return 1;
    }
}

/* buffer an out-of-order (or temporarily undeliverable) reliable message; dedups, drops if full */
static void buffer_reliable(zsc_session* s, peer_t* pr, uint16_t seq, uint8_t type,
                            const unsigned char* payload, int plen){
    int i, slot = -1;
    for (i = 0; i < REORDER_CAP; i++){
        if (pr->reorder[i].used && pr->reorder[i].seq == seq) return;     /* already buffered */
        if (!pr->reorder[i].used && slot < 0) slot = i;
    }
    if (slot < 0){ s->st_dropped++; return; }
    if (plen > ZSC_MAX_PAYLOAD) plen = ZSC_MAX_PAYLOAD;
    pr->reorder[slot].used = 1;
    pr->reorder[slot].seq = seq;
    pr->reorder[slot].type = type;
    pr->reorder[slot].plen = plen;
    if (plen > 0) memcpy(pr->reorder[slot].payload, payload, (size_t)plen);
}

/* deliver as many buffered in-order messages as possible; stops if recvq fills (retry next pump) */
static void drain_reorder(zsc_session* s, peer_t* pr){
    for (;;){
        int i, found = -1;
        for (i = 0; i < REORDER_CAP; i++)
            if (pr->reorder[i].used && pr->reorder[i].seq == pr->rel_recv_next){ found = i; break; }
        if (found < 0) return;
        if (!handle_reliable(s, pr, pr->reorder[found].type, pr->reorder[found].payload, pr->reorder[found].plen))
            return;                         /* recvq full: leave buffered, retry later */
        pr->reorder[found].used = 0;
        pr->rel_recv_next++;
    }
}

/* a reliable message arrived (seq known); deliver in order or buffer it */
static void accept_reliable(zsc_session* s, peer_t* pr, uint16_t seq, uint8_t type,
                            const unsigned char* payload, int plen){
    if (seq == pr->rel_recv_next){
        if (handle_reliable(s, pr, type, payload, plen)){
            pr->rel_recv_next++;
            drain_reorder(s, pr);
        } else {
            /* recvq full: stash it so the per-pump drain retries; do not advance/ack */
            buffer_reliable(s, pr, seq, type, payload, plen);
        }
    } else if (seq_gt(seq, pr->rel_recv_next)){
        buffer_reliable(s, pr, seq, type, payload, plen);
    } else {
        s->st_dropped++;                    /* duplicate/old (still acked cumulatively) */
    }
}

/* ================= public core API ================= */

zsc_session* zsc_create(void){
    wsa_up();
    zsc_session* s = (zsc_session*)calloc(1, sizeof(zsc_session));
    if (!s) return NULL;
    s->sock = INVALID_SOCKET;
    s->local_id = -1;
    return s;
}

void zsc_destroy(zsc_session* s){
    if (!s) return;
    if (s->sock != INVALID_SOCKET) closesocket(s->sock);
    free(s);
}

static int open_socket(zsc_session* s, uint16_t port){
    struct sockaddr_in a; u_long nb = 1;
    s->sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s->sock == INVALID_SOCKET) return ZSC_ERR_SOCKET;
    addr_make(&a, INADDR_ANY, port);
    if (bind(s->sock, (struct sockaddr*)&a, sizeof(a)) == SOCKET_ERROR){
        closesocket(s->sock); s->sock = INVALID_SOCKET; return ZSC_ERR_BIND;
    }
    ioctlsocket(s->sock, FIONBIO, &nb);
    return ZSC_OK;
}

int zsc_host(zsc_session* s, uint16_t port, int max_players, uint64_t now_ms){
    if (!s || s->sock != INVALID_SOCKET) return ZSC_ERR_STATE;
    if (max_players < 1) max_players = 1;
    if (max_players > ZSC_MAX_PEERS) max_players = ZSC_MAX_PEERS;   /* total players incl. host (2..8) */
    int r = open_socket(s, port);
    if (r != ZSC_OK) return r;
    s->now = now_ms;                    /* seed clock so timers are based from now, not 0 */
    s->is_host = 1;
    s->local_id = 0;
    s->max_players = max_players;
    return ZSC_OK;
}

int zsc_join(zsc_session* s, const char* host_ip, uint16_t port, uint64_t now_ms){
    if (!s || s->sock != INVALID_SOCKET) return ZSC_ERR_STATE;
    int r = open_socket(s, 0);
    if (r != ZSC_OK) return r;
    s->now = now_ms;                    /* seed clock BEFORE peer_init so last_recv is based, not 0 */
    s->is_host = 0;
    s->local_id = -1;

    struct in_addr ina;
    if (inet_pton(AF_INET, host_ip, &ina) != 1){ closesocket(s->sock); s->sock = INVALID_SOCKET; return ZSC_ERR_RESOLVE; }
    struct sockaddr_in host; memset(&host, 0, sizeof(host));
    host.sin_family = AF_INET; host.sin_addr = ina; host.sin_port = htons(port);

    peer_init(&s->peers[0], &host, 0, s->now);
    /* HELLO payload: proto_ver(u16) + build_ver(u32) */
    unsigned char pl[6];
    w16(pl, ZSC_PROTO_VER);
    w32(pl + 2, zsc_ver_u32());
    rel_send(s, &s->peers[0], PKT_HELLO, ZSC_CH_RELIABLE, pl, 6);
    return ZSC_OK;
}

uint16_t zsc_local_port(zsc_session* s){
    struct sockaddr_in a; int len = sizeof(a);
    if (!s) return 0;
    if (s->transport == 1) return 1;
    if (s->sock == INVALID_SOCKET) return 0;
    if (getsockname(s->sock, (struct sockaddr*)&a, &len) == 0) return ntohs(a.sin_port);
    return 0;
}

/* send a one-off best-effort REJECT to a stranger without materializing a peer_t */
static void send_reject(zsc_session* s, const struct sockaddr_in* to, const char* why){
    unsigned char buf[HDR_SIZE + 32];
    int plen = (int)strlen(why);
    if (plen > 30) plen = 30;
    w16(buf, MAGIC); buf[2] = PKT_REJECT; buf[3] = ZSC_CH_RELIABLE;
    w16(buf + 4, 0); w16(buf + 6, 0xFFFFu); w32(buf + 8, 0); w16(buf + 12, (uint16_t)plen);
    memcpy(buf + HDR_SIZE, why, (size_t)plen);
    net_sendto(s, buf, HDR_SIZE + plen, to);
    s->st_sent++;
}

static void host_accept_hello(zsc_session* s, const struct sockaddr_in* a,
                              uint16_t seq, const unsigned char* payload, int plen){
    /* proto check */
    if (plen < 6 || r16(payload) != ZSC_PROTO_VER){
        send_reject(s, a, "bad_protocol");
        return;
    }
    /* build parity: mismatched installs used to connect and then desync in ways
       that looked like random bugs. Refuse, and name OUR version -- the client
       knows its own, so it can spell out both sides. */
    {
        uint32_t theirs = r32(payload + 2);
        if (theirs != zsc_ver_u32()){
            char why[32];
            _snprintf(why, sizeof(why) - 1, "ver %s", ZSC_MOD_VERSION);
            why[sizeof(why) - 1] = 0;
            send_reject(s, a, why);
            zsc_reject_note("ver", theirs);
            return;
        }
    }
    /* find or create a peer slot; client ids are 1..(max_players-1), host is 0 */
    int i, id = -1;
    for (i = 1; i < s->max_players; i++)
        if (!find_peer_by_id(s, i)) { id = i; break; }
    if (id < 0){
        send_reject(s, a, "server_full");
        zsc_reject_note("full", 0);
        return;
    }
    int slot; for (slot = 0; slot < ZSC_MAX_PEERS; slot++) if (s->peers[slot].state == PS_FREE) break;
    if (slot == ZSC_MAX_PEERS) return;
    peer_t* pr = &s->peers[slot];
    peer_init(pr, a, id, s->now);
    pr->state = PS_CONNECTED;
    /* the HELLO is the peer's reliable seq `seq` (normally 0) */
    accept_reliable(s, pr, seq, PKT_HELLO, payload, plen);
    /* reply WELCOME reliably: assigned id + max */
    unsigned char wpl[6]; wpl[0] = (unsigned char)id; wpl[1] = (unsigned char)s->max_players;
    w32(wpl + 2, zsc_ver_u32());          /* client checks parity from its side too */
    rel_send(s, pr, PKT_WELCOME, ZSC_CH_RELIABLE, wpl, 6);
    push_event(s, "join %d", id);
}

static void on_datagram(zsc_session* s, const struct sockaddr_in* from,
                        const unsigned char* buf, int n){
    if (n < HDR_SIZE || r16(buf) != MAGIC) { s->st_dropped++; return; }
    uint8_t  type    = buf[2];
    uint8_t  channel = buf[3];
    uint16_t seq     = r16(buf + 4);
    uint16_t ack     = r16(buf + 6);
    uint32_t ackbits = r32(buf + 8);
    uint16_t plen    = r16(buf + 12);
    if ((int)plen > n - HDR_SIZE) plen = (uint16_t)(n - HDR_SIZE);
    if ((int)plen > ZSC_MAX_PAYLOAD) plen = (uint16_t)ZSC_MAX_PAYLOAD;   /* SECURITY: recv buffers admit +64 over the cap */
    const unsigned char* payload = buf + HDR_SIZE;

    peer_t* pr = find_peer_by_addr(s, from);

    if (!pr){
        if (s->is_host && type == PKT_HELLO) host_accept_hello(s, from, seq, payload, plen);
        else s->st_dropped++;
        return;
    }

    pr->last_recv = s->now;
    process_ack(pr, ack, ackbits);

    switch (type){
    case PKT_HEARTBEAT: break;                          /* just refreshed last_recv + acks */
    case PKT_REJECT:
        /* the host told us WHY ("ver 0.8.6", "server_full", "bad_protocol"). Keep it
           for the UI: the event ring can drop, this static cannot. */
        {
            char rr[64];
            int rl = (plen > 63) ? 63 : plen;
            memcpy(rr, payload, (size_t)rl); rr[rl] = 0;
            /* "ver 0.8.5" -> mark WHICH side is behind, so the UI can tell the right
               person to update instead of always blaming the reader */
            if (!strncmp(rr, "ver ", 4)){
                long theirs = upd_vernum(rr + 4);
                zsc_join_err("%s %s", (theirs >= 0 && (uint32_t)theirs < zsc_ver_u32()) ? "verold" : "vernew", rr + 4);
            } else {
                zsc_join_err("%s", rr);
            }
        }
        push_event(s, "reject %.*s", plen, (const char*)payload); steam_close_peer_conn(s, pr, 0); pr->state = PS_FREE; break;
    case PKT_HELLO:     accept_reliable(s, pr, seq, PKT_HELLO, payload, plen); break;
    case PKT_WELCOME:   accept_reliable(s, pr, seq, PKT_WELCOME, payload, plen); break;
    case PKT_DISCONNECT:accept_reliable(s, pr, seq, PKT_DISCONNECT, payload, plen); break;
    case PKT_DATA:
        if (channel == ZSC_CH_RELIABLE){
            accept_reliable(s, pr, seq, PKT_DATA, payload, plen);
        } else {
            /* unreliable: newest-wins (a full recvq simply drops it) */
            if (!pr->unrel_seen || seq_gt(seq, pr->unrel_recv_latest)){
                unsigned char _subuf[ZSC_MAX_PAYLOAD];
                int _suofs;
                pr->unrel_recv_latest = seq; pr->unrel_seen = 1;
                if (s->is_host && plen >= 1){
                    _suofs = zsc_relay_id_ofs(payload[0]);
                    if (_suofs >= 0){
                        if (plen <= _suofs || plen > (int)sizeof(_subuf)) return;   /* malformed / oversized: drop */
                        if (payload[_suofs] != (unsigned char)pr->id){
                            memcpy(_subuf, payload, (size_t)plen);
                            _subuf[_suofs] = (unsigned char)pr->id;
                            payload = _subuf;
                        }
                    }
                }
                if (!deliver_payload(s, pr->id, ZSC_CH_UNRELIABLE, payload, plen)) s->st_dropped++;
                /* host relay (unreliable): forward the accepted-fresh payload raw */
                if (s->is_host && plen >= 1 && zsc_relay_ok(payload[0])){
                    int ri;
                    for (ri = 0; ri < ZSC_MAX_PEERS; ri++){
                        peer_t* dst = &s->peers[ri];
                        if (dst->state != PS_CONNECTED || dst->id == pr->id) continue;
                        raw_send(s, dst, PKT_DATA, ZSC_CH_UNRELIABLE, dst->unrel_send_seq++, payload, plen);
                    }
                }
            } else s->st_dropped++;
        }
        break;
    default: s->st_dropped++; break;
    }
}

/* ==== STEAM TRANSPORT (SteamNetworkingSockets P2P) ==========================
   Replaces ONLY the datagram layer: our headers, reliability windows, relay
   and handshake all ride on Steam UNRELIABLE messages exactly as they rode on
   UDP datagrams (max wire packet HDR_SIZE+1024 = 1038 < Steam's 1200 limit).
   Peers are keyed by an OPAQUE sockaddr_in that encodes the connection handle
   (sin_port = ZSC_STEAM_PORT_TAG, s_addr = HSteamNetConnection), so addr_eq /
   find_peer_by_addr / peer_init / host_accept_hello are untouched.
   Flat API resolved at runtime from the GAME's already-loaded steam_api64.dll
   (GetModuleHandle first; LoadLibrary fallback for the standalone puppetpeer,
   which must call SteamAPI_InitFlat itself + ship steam_appid.txt).
   ABI structs are hand-declared (no SDK): SteamNetworkingIdentity and IPAddr
   are pack(1) in Valve's header; callback structs are pack(8) on Windows. */

#define ZSC_STEAM_PORT_TAG 0xC0DE     /* marks an opaque conn-key "address" */

typedef uint32_t zsc_HSteamNetConnection;
typedef uint32_t zsc_HSteamListenSocket;
typedef uint32_t zsc_HSteamNetPollGroup;

#pragma pack(push, 1)
typedef struct {                       /* SteamNetworkingIdentity: 4+4+128 = 136 */
    int32_t  m_eType;                  /* 16 = k_ESteamNetworkingIdentityType_SteamID */
    int32_t  m_cbSize;                 /* 8 for a steamid */
    union { uint64_t m_steamID64; char m_rawbytes[128]; } u;
} zsc_SteamNetworkingIdentity;
#pragma pack(pop)

#pragma pack(push, 8)
typedef struct {                       /* SteamNetworkingMessage_t: we read 3 fields, Release() frees */
    void*    m_pData;                  /* 0 */
    int32_t  m_cbSize;                 /* 8 */
    zsc_HSteamNetConnection m_conn;    /* 12 */
    zsc_SteamNetworkingIdentity m_identityPeer;  /* 16..151 */
    int64_t  m_nConnUserData;          /* 152 */
    int64_t  m_usecTimeReceived;       /* 160 */
    int64_t  m_nMessageNumber;         /* 168 */
    void*    m_pfnFreeData;            /* 176 */
    void*    m_pfnRelease;             /* 184 */
    int32_t  m_nChannel;               /* 192 */
    int32_t  m_nFlags;                 /* 196 */
    int64_t  m_nUserData;              /* 200 */
    uint16_t m_idxLane;                /* 208 */
    uint16_t m_pad1__;
} zsc_SteamNetworkingMessage_t;

typedef struct {                       /* SteamNetworkingIPAddr is pack(1), 18 bytes */
    unsigned char ip[16];
    uint16_t port;
} zsc_SteamNetworkingIPAddr;

typedef struct {                       /* SteamNetConnectionInfo_t: 696 bytes */
    zsc_SteamNetworkingIdentity m_identityRemote;  /* 0..135 */
    int64_t  m_nUserData;              /* 136 */
    zsc_HSteamListenSocket m_hListenSocket;        /* 144 */
    zsc_SteamNetworkingIPAddr m_addrRemote;        /* 148..165 */
    uint16_t m_pad1__;                 /* 166 */
    uint32_t m_idPOPRemote;            /* 168 */
    uint32_t m_idPOPRelay;             /* 172 */
    int32_t  m_eState;                 /* 176 */
    int32_t  m_eEndReason;             /* 180 */
    char     m_szEndDebug[128];        /* 184 */
    char     m_szConnectionDescription[128];       /* 312 */
    int32_t  m_nFlags;                 /* 440 */
    uint32_t reserved[63];             /* 444..695 */
} zsc_SteamNetConnectionInfo_t;

typedef struct {                       /* SteamNetConnectionStatusChangedCallback_t */
    zsc_HSteamNetConnection m_hConn;   /* 0 */
    /* 4 bytes pad: m_info holds int64 -> 8-aligned under pack(8) */
    zsc_SteamNetConnectionInfo_t m_info;           /* 8 */
    int32_t  m_eOldState;              /* 704 */
} zsc_SteamNetConnectionStatusChanged_t;
#pragma pack(pop)

/* connection states (ESteamNetworkingConnectionState) */
#define ZSC_CONNSTATE_CONNECTING       1
#define ZSC_CONNSTATE_FINDINGROUTE     2
#define ZSC_CONNSTATE_CONNECTED        3
#define ZSC_CONNSTATE_CLOSEDBYPEER     4
#define ZSC_CONNSTATE_PROBLEM          5
#define ZSC_SEND_UNRELIABLE_NONAGLE    1     /* k_nSteamNetworkingSend_UnreliableNoNagle */
#define ZSC_CFG_CB_CONNSTATUS          201   /* k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged */
#define ZSC_CFG_P2P_ICE_ENABLE         104   /* k_ESteamNetworkingConfig_P2P_Transport_ICE_Enable: 0 = force SDR relay */
#define ZSC_IDENTITY_TYPE_STEAMID      16

typedef void* zsc_ISteamNetworkingSockets;
typedef void* zsc_ISteamNetworkingUtils;
typedef void* zsc_ISteamUser;
typedef void* zsc_ISteamFriends;

typedef struct {
    int   loaded;                      /* 0 = not attempted, 1 = ok, -1 = failed */
    HMODULE dll;
    zsc_ISteamNetworkingSockets sockets;
    zsc_ISteamNetworkingUtils   utils;
    zsc_ISteamNetworkingSockets (*GetSockets)(void);
    zsc_ISteamNetworkingUtils   (*GetUtils)(void);
    zsc_ISteamUser              (*GetUser)(void);
    zsc_ISteamFriends           (*GetFriends)(void);
    int  (*SetRichPresence)(zsc_ISteamFriends, const char*, const char*);
    const char* (*GetFriendPersonaName)(zsc_ISteamFriends, uint64_t);
    int  (*HasFriend)(zsc_ISteamFriends, uint64_t, int);
    int  (*GetConnectionInfo)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, zsc_SteamNetConnectionInfo_t*);
    void (*ClearRichPresence)(zsc_ISteamFriends);
    void (*RegisterCallback)(void*, int);
    uint64_t (*User_GetSteamID)(zsc_ISteamUser);
    zsc_HSteamListenSocket (*CreateListenSocketP2P)(zsc_ISteamNetworkingSockets, int, int, const void*);
    zsc_HSteamNetConnection (*ConnectP2P)(zsc_ISteamNetworkingSockets, const zsc_SteamNetworkingIdentity*, int, int, const void*);
    int  (*AcceptConnection)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection);
    int  (*CloseConnection)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, int, const char*, int);
    int  (*CloseListenSocket)(zsc_ISteamNetworkingSockets, zsc_HSteamListenSocket);
    int  (*SendMessageToConnection)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, const void*, uint32_t, int, int64_t*);
    zsc_HSteamNetPollGroup (*CreatePollGroup)(zsc_ISteamNetworkingSockets);
    int  (*DestroyPollGroup)(zsc_ISteamNetworkingSockets, zsc_HSteamNetPollGroup);
    int  (*SetConnectionPollGroup)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, zsc_HSteamNetPollGroup);
    int  (*ReceiveMessagesOnPollGroup)(zsc_ISteamNetworkingSockets, zsc_HSteamNetPollGroup, zsc_SteamNetworkingMessage_t**, int);
    void (*RunCallbacksSockets)(zsc_ISteamNetworkingSockets);
    void (*MsgRelease)(zsc_SteamNetworkingMessage_t*);
    int  (*SetGlobalConfigValuePtr)(zsc_ISteamNetworkingUtils, int, void*);
    int  (*SetGlobalConfigValueInt32)(zsc_ISteamNetworkingUtils, int, int32_t);
    void (*InitRelayNetworkAccess)(zsc_ISteamNetworkingUtils);
} zsc_steam_api;

static zsc_steam_api g_steam = {0};
static int g_relay_forced = -1;        /* -1 unknown, 0 no, 1 forced (zsc_force_relay.txt present) */

/* ---- Steam overlay "Join Game" ----
   The HOST advertises a rich-presence "connect" string ("zsc:<steamid64>"),
   which makes Join Game appear on their name in the friends list. A friend
   clicking it (game running) delivers GameRichPresenceJoinRequested_t
   (k_iCallback 337: [u64 friend][char connect[256]] = 264 bytes) through
   SteamAPI_RunCallbacks -- which the GM runner already calls every frame.
   We register a hand-built C callback object via SteamAPI_RegisterCallback:
   CCallbackBase ABI on x64 MSVC = { vptr @0, u8 flags @8, int icb @12 } with
   a 3-entry vtable. MSVC orders the two overloaded Run()s in REVERSE
   declaration order, so BOTH Run slots point at handlers that only read
   (self, pvParam) -- correct whichever slot Steam dispatches. If the game
   was CLOSED when the friend clicked, Steam passes the connect string on
   the launch command line instead; zsc_steam_load scans for "zsc:". */
static char g_joinreq[24] = {0};       /* pending host SteamID64 (digits), drained by the GML poll */

static void __cdecl zsc_joincb_run(void* self, void* pvParam){
    const char* c;
    int i;
    (void)self;
    if (!pvParam) return;
    c = (const char*)pvParam + 8;      /* m_rgchConnect after the u64 friend id */
    if (strncmp(c, "zsc:", 4) != 0) return;
    c += 4;
    for (i = 0; i < 20 && c[i] >= '0' && c[i] <= '9'; i++) g_joinreq[i] = c[i];
    if (i >= 15) g_joinreq[i] = 0; else g_joinreq[0] = 0;   /* SteamID64s are 17 digits; reject junk */
}
static void __cdecl zsc_joincb_run2(void* self, void* pvParam, int bIOFailure, unsigned long long hCall){
    (void)bIOFailure; (void)hCall;
    zsc_joincb_run(self, pvParam);
}
static int __cdecl zsc_joincb_size(void* self){ (void)self; return 264; }
static void* zsc_joincb_vtbl[3] = { (void*)zsc_joincb_run2, (void*)zsc_joincb_run, (void*)zsc_joincb_size };
#pragma pack(push, 8)
typedef struct { void* vt; unsigned char flags; int icb; } zsc_ccallbackbase;
#pragma pack(pop)
static zsc_ccallbackbase g_join_cb = { zsc_joincb_vtbl, 0, 0 };
static int g_join_cb_registered = 0;
#define ZSC_CB_RICH_PRESENCE_JOIN 337  /* k_iSteamFriendsCallbacks + 37 */

/* TEST AID: a same-LAN pair connects near-directly, which skips the NAT-traversal
   path a remote friend would use. Dropping a zsc_force_relay.txt beside zsc_net.dll
   (or in the CWD) disables direct ICE routes so ALL traffic goes via Valve's relay
   network -- the internet path, even between two PCs on one router. */
static int zsc_steam_relay_forced(void){
    if (g_relay_forced >= 0) return g_relay_forced;
    g_relay_forced = 0;
    if (GetFileAttributesA("zsc_force_relay.txt") != INVALID_FILE_ATTRIBUTES){
        g_relay_forced = 1;
        return 1;
    }
    HMODULE me = NULL;
    char path[MAX_PATH];
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&g_steam, &me)
        && GetModuleFileNameA(me, path, MAX_PATH)){
        char* slash = strrchr(path, 92);           /* '\' */
        if (slash && (slash - path) < MAX_PATH - 24){
            strcpy(slash + 1, "zsc_force_relay.txt");
            if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) g_relay_forced = 1;
        }
    }
    return g_relay_forced;
}
static void zsc_steam_apply_relay_mode(void){
    if (zsc_steam_relay_forced())
        g_steam.SetGlobalConfigValueInt32(g_steam.utils, ZSC_CFG_P2P_ICE_ENABLE, 0);
}
static double g_steam_conn_drops = 0;  /* transport-level disconnect events seen */

static void* zsc_steam_sym(const char* name){
    return (void*)GetProcAddress(g_steam.dll, name);
}

/* Resolve the flat API from the game's already-loaded steam_api64.dll.
   Returns 1 ok, 0 failed (missing dll or export -> caller reports ERR). */
static int zsc_steam_load(void){
    if (g_steam.loaded == 1) return 1;
    if (g_steam.loaded == -1) return 0;
    g_steam.loaded = -1;
    g_steam.dll = GetModuleHandleA("steam_api64.dll");
    if (!g_steam.dll) g_steam.dll = LoadLibraryA("steam_api64.dll");
    if (!g_steam.dll) return 0;
    g_steam.GetSockets = (zsc_ISteamNetworkingSockets (*)(void))zsc_steam_sym("SteamAPI_SteamNetworkingSockets_SteamAPI_v012");
    g_steam.GetUtils   = (zsc_ISteamNetworkingUtils (*)(void))zsc_steam_sym("SteamAPI_SteamNetworkingUtils_SteamAPI_v004");
    g_steam.GetUser    = (zsc_ISteamUser (*)(void))zsc_steam_sym("SteamAPI_SteamUser_v023");
    g_steam.GetFriends = (zsc_ISteamFriends (*)(void))zsc_steam_sym("SteamAPI_SteamFriends_v017");
    g_steam.SetRichPresence = (int (*)(zsc_ISteamFriends, const char*, const char*))zsc_steam_sym("SteamAPI_ISteamFriends_SetRichPresence");
    g_steam.GetFriendPersonaName = (const char* (*)(zsc_ISteamFriends, uint64_t))zsc_steam_sym("SteamAPI_ISteamFriends_GetFriendPersonaName");
    g_steam.HasFriend = (int (*)(zsc_ISteamFriends, uint64_t, int))zsc_steam_sym("SteamAPI_ISteamFriends_HasFriend");
    g_steam.GetConnectionInfo = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, zsc_SteamNetConnectionInfo_t*))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_GetConnectionInfo");
    g_steam.ClearRichPresence = (void (*)(zsc_ISteamFriends))zsc_steam_sym("SteamAPI_ISteamFriends_ClearRichPresence");
    g_steam.RegisterCallback = (void (*)(void*, int))zsc_steam_sym("SteamAPI_RegisterCallback");
    g_steam.User_GetSteamID = (uint64_t (*)(zsc_ISteamUser))zsc_steam_sym("SteamAPI_ISteamUser_GetSteamID");
    g_steam.CreateListenSocketP2P = (zsc_HSteamListenSocket (*)(zsc_ISteamNetworkingSockets, int, int, const void*))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_CreateListenSocketP2P");
    g_steam.ConnectP2P = (zsc_HSteamNetConnection (*)(zsc_ISteamNetworkingSockets, const zsc_SteamNetworkingIdentity*, int, int, const void*))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_ConnectP2P");
    g_steam.AcceptConnection = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_AcceptConnection");
    g_steam.CloseConnection = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, int, const char*, int))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_CloseConnection");
    g_steam.CloseListenSocket = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamListenSocket))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_CloseListenSocket");
    g_steam.SendMessageToConnection = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, const void*, uint32_t, int, int64_t*))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_SendMessageToConnection");
    g_steam.CreatePollGroup = (zsc_HSteamNetPollGroup (*)(zsc_ISteamNetworkingSockets))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_CreatePollGroup");
    g_steam.DestroyPollGroup = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamNetPollGroup))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_DestroyPollGroup");
    g_steam.SetConnectionPollGroup = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamNetConnection, zsc_HSteamNetPollGroup))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_SetConnectionPollGroup");
    g_steam.ReceiveMessagesOnPollGroup = (int (*)(zsc_ISteamNetworkingSockets, zsc_HSteamNetPollGroup, zsc_SteamNetworkingMessage_t**, int))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_ReceiveMessagesOnPollGroup");
    g_steam.RunCallbacksSockets = (void (*)(zsc_ISteamNetworkingSockets))zsc_steam_sym("SteamAPI_ISteamNetworkingSockets_RunCallbacks");
    g_steam.MsgRelease = (void (*)(zsc_SteamNetworkingMessage_t*))zsc_steam_sym("SteamAPI_SteamNetworkingMessage_t_Release");
    g_steam.SetGlobalConfigValuePtr = (int (*)(zsc_ISteamNetworkingUtils, int, void*))zsc_steam_sym("SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValuePtr");
    g_steam.SetGlobalConfigValueInt32 = (int (*)(zsc_ISteamNetworkingUtils, int, int32_t))zsc_steam_sym("SteamAPI_ISteamNetworkingUtils_SetGlobalConfigValueInt32");
    g_steam.InitRelayNetworkAccess = (void (*)(zsc_ISteamNetworkingUtils))zsc_steam_sym("SteamAPI_ISteamNetworkingUtils_InitRelayNetworkAccess");
    if (!g_steam.GetSockets || !g_steam.GetUtils || !g_steam.GetUser || !g_steam.User_GetSteamID
        || !g_steam.CreateListenSocketP2P || !g_steam.ConnectP2P || !g_steam.AcceptConnection
        || !g_steam.CloseConnection || !g_steam.CloseListenSocket || !g_steam.SendMessageToConnection
        || !g_steam.CreatePollGroup || !g_steam.DestroyPollGroup || !g_steam.SetConnectionPollGroup
        || !g_steam.ReceiveMessagesOnPollGroup || !g_steam.RunCallbacksSockets || !g_steam.MsgRelease
        || !g_steam.SetGlobalConfigValuePtr || !g_steam.SetGlobalConfigValueInt32 || !g_steam.InitRelayNetworkAccess
        || !g_steam.GetFriends || !g_steam.SetRichPresence || !g_steam.ClearRichPresence || !g_steam.RegisterCallback
        || !g_steam.GetFriendPersonaName || !g_steam.GetConnectionInfo || !g_steam.HasFriend)
        return 0;
    g_steam.sockets = g_steam.GetSockets();
    g_steam.utils = g_steam.GetUtils();
    if (!g_steam.sockets || !g_steam.utils){ g_steam.loaded = -1; return 0; }
    if (!g_join_cb_registered){
        g_steam.RegisterCallback(&g_join_cb, ZSC_CB_RICH_PRESENCE_JOIN);
        g_join_cb_registered = 1;
        /* friend clicked Join Game while this game was CLOSED: the connect
           string rides the launch command line -- seed the same request */
        {
            const char* cl = GetCommandLineA();
            const char* z = cl ? strstr(cl, "zsc:") : NULL;
            if (z){
                int i;
                z += 4;
                for (i = 0; i < 20 && z[i] >= '0' && z[i] <= '9'; i++) g_joinreq[i] = z[i];
                if (i >= 15) g_joinreq[i] = 0; else g_joinreq[0] = 0;
            }
        }
    }
    g_steam.loaded = 1;
    return 1;
}

/* opaque conn-key <-> sockaddr_in */
static void steam_conn_addr(struct sockaddr_in* a, zsc_HSteamNetConnection conn){
    memset(a, 0, sizeof(*a));
    a->sin_family = AF_INET;
    a->sin_addr.s_addr = (unsigned long)conn;
    a->sin_port = ZSC_STEAM_PORT_TAG;
}
static zsc_HSteamNetConnection steam_addr_conn(const struct sockaddr_in* a){
    return (zsc_HSteamNetConnection)a->sin_addr.s_addr;
}
static int steam_addr_is(const struct sockaddr_in* a){
    return a->sin_port == ZSC_STEAM_PORT_TAG;
}

static void steam_pending_add(zsc_HSteamNetConnection conn, uint64_t now);

#define ZSC_FRIEND_IMMEDIATE 0x04     /* k_EFriendFlagImmediate: a regular friend */
static double g_steam_rejected = 0;   /* inbound connections refused (not friend/allowed) */

/* AUTHORIZATION (security audit): the host used to AcceptConnection on ANY inbound
   Steam connection, and the HELLO that follows checks only a protocol version -- the
   mods_hash it carries is never compared. A SteamID64 is public (it is in every
   profile URL), so anyone who knew the host's account could become a full peer and
   then use every client-originated message. Now: accept Steam FRIENDS only, plus an
   optional explicit allowlist at %LOCALAPPDATA%/ZERO_Sievert/zsc_allow.txt (one
   SteamID64 per line) for alt accounts. */
#define ZSC_ALLOW_CAP 64
static uint64_t g_allow[ZSC_ALLOW_CAP];
static int      g_allow_n = 0;

/* read the allowlist ONCE at host start: the callback runs on the game thread, and
   doing file I/O there let an unauthorised caller force a disk hit per attempt */
static void zsc_steam_allow_load(void){
    char path[MAX_PATH];
    const char* la;
    FILE* f;
    char line[64];
    g_allow_n = 0;
    la = getenv("LOCALAPPDATA");
    if (!la) return;
    _snprintf(path, MAX_PATH - 1, "%s\\ZERO_Sievert\\zsc_allow.txt", la);
    path[MAX_PATH - 1] = 0;
    f = fopen(path, "r");
    if (!f) return;
    while (g_allow_n < ZSC_ALLOW_CAP && fgets(line, sizeof(line), f)){
        unsigned long long v = _strtoui64(line, NULL, 10);
        if (v >= 76561197960265728ULL) g_allow[g_allow_n++] = (uint64_t)v;
    }
    fclose(f);
}

static int zsc_steam_allowed(uint64_t sid){
    zsc_ISteamFriends fr;
    int i;
    if (!sid) return 0;
    fr = g_steam.GetFriends();
    if (fr && g_steam.HasFriend(fr, sid, ZSC_FRIEND_IMMEDIATE)) return 1;
    for (i = 0; i < g_allow_n; i++) if (g_allow[i] == sid) return 1;
    return 0;
}

/* connection status callback: plain C, fires synchronously inside OUR
   RunCallbacksSockets() call in the pump (never the game's callback pump). */
static zsc_session* g_steam_sess = NULL;   /* the one live steam session */

static void __cdecl zsc_steam_status_cb(zsc_SteamNetConnectionStatusChanged_t* cb){
    zsc_session* s = g_steam_sess;
    if (!s || !cb) return;
    int st = cb->m_info.m_eState;
    if (st == ZSC_CONNSTATE_CONNECTING){
        /* host accepts inbound connections; peer slot is created later by the
           HELLO handshake exactly as on UDP (unknown conns that never HELLO
           are closed by the sweep below via last_recv timeout bookkeeping) */
        if (s->is_host && cb->m_info.m_hListenSocket != 0){
            uint64_t rid = (cb->m_info.m_identityRemote.m_eType == ZSC_IDENTITY_TYPE_STEAMID)
                         ? cb->m_info.m_identityRemote.u.m_steamID64 : 0;
            if (!zsc_steam_allowed(rid)){
                /* not a friend and not allowlisted: refuse before any handshake */
                g_steam.CloseConnection(g_steam.sockets, cb->m_hConn,
                                        ZSC_CLOSE_NOTFRIEND, "not authorized", 0);
                g_steam_rejected += 1;
                zsc_reject_note("notfriend", 0);
                return;
            }
            g_steam.AcceptConnection(g_steam.sockets, cb->m_hConn);
            g_steam.SetConnectionPollGroup(g_steam.sockets, cb->m_hConn, s->steam_grp);
            steam_pending_add(cb->m_hConn, s->now);
        }
        return;
    }
    if (st == ZSC_CONNSTATE_CLOSEDBYPEER || st == ZSC_CONNSTATE_PROBLEM){
        /* transport says this link is dead: fold into the existing timeout path
           by zeroing last_recv on the matching peer, and free the OS-side conn */
        struct sockaddr_in key; steam_conn_addr(&key, cb->m_hConn);
        peer_t* pr = find_peer_by_addr(s, &key);
        /* If we never finished a handshake, this close IS the join failure --
           record WHY while we still know, instead of letting the generic
           watchdog guess. The numeric end reason survives the trip; the debug
           string is only a fallback. */
        if (!s->is_host && s->local_id < 0){
            char dbg[129];
            memcpy(dbg, cb->m_info.m_szEndDebug, 128); dbg[128] = 0;
            if (cb->m_info.m_eEndReason == ZSC_CLOSE_NOTFRIEND || strstr(dbg, "not authorized"))
                zsc_join_err("notfriend");
            else if (st == ZSC_CONNSTATE_CLOSEDBYPEER)
                zsc_join_err("closed");
            else
                zsc_join_err("route");
        }
        if (pr && pr->state != PS_FREE){
            pr->transport_dead = 1;        /* immune to froze-forgiveness (review: a load-screen pump gap re-based last_recv) */
            pr->last_recv = 1;             /* ancient-but-nonzero: the sweep's ==0 defense would re-base 0 */
            g_steam_conn_drops += 1;
        }
        g_steam.CloseConnection(g_steam.sockets, cb->m_hConn, 0, "", 0);
        return;
    }
    /* FINDINGROUTE / CONNECTED need no action: our reliable HELLO retransmits
       until datagrams flow, so the handshake self-starts once the route is up */
}

/* host-side accepted-but-not-yet-HELLO connections (review MAJOR: a silent
   ConnectP2P held an accepted conn forever -- the peer sweep only walks peer_t
   slots, which are created by the HELLO). Promoted entries are cleared by the
   drain sweep the moment a peer exists; the rest close after a 10s TTL. */
#define ZSC_PENDING_CAP    16
#define ZSC_PENDING_TTL_MS 10000
static struct { uint32_t conn; uint64_t t; } g_steam_pending[ZSC_PENDING_CAP];

static void steam_pending_add(zsc_HSteamNetConnection conn, uint64_t now){
    int i, oldest = 0;
    for (i = 0; i < ZSC_PENDING_CAP; i++){
        if (g_steam_pending[i].conn == 0){ oldest = i; break; }
        if (g_steam_pending[i].t < g_steam_pending[oldest].t) oldest = i;
    }
    g_steam_pending[oldest].conn = conn;
    g_steam_pending[oldest].t = now;
}
static void steam_pending_sweep(zsc_session* s){
    int i;
    for (i = 0; i < ZSC_PENDING_CAP; i++){
        if (g_steam_pending[i].conn == 0) continue;
        struct sockaddr_in key; steam_conn_addr(&key, g_steam_pending[i].conn);
        if (find_peer_by_addr(s, &key)){ g_steam_pending[i].conn = 0; continue; }   /* promoted by HELLO */
        if (s->now - g_steam_pending[i].t > ZSC_PENDING_TTL_MS){
            /* never sent a HELLO (or was REJECTed: that datagram flushed long ago) */
            g_steam.CloseConnection(g_steam.sockets, g_steam_pending[i].conn, 0, "no hello", 0);
            g_steam_pending[i].conn = 0;
        }
    }
}

/* close the steam conn under a peer slot leaving PS_CONNECTED (review MAJOR:
   timeout/DISCONNECT/REJECT freed the slot but leaked the connection) */
static void steam_close_peer_conn(zsc_session* s, peer_t* pr, int linger){
    if (s->transport == 1 && g_steam.loaded == 1 && steam_addr_is(&pr->addr))
        g_steam.CloseConnection(g_steam.sockets, steam_addr_conn(&pr->addr), 0, "", linger);
}

/* steam-mode datagram send (the net_sendto analog) */
static void steam_send_link(zsc_session* s, const void* buf, int len, const struct sockaddr_in* to){
    (void)s;
    if (test_should_drop()) return;                 /* same loss-sim hook as UDP */
    g_steam.SendMessageToConnection(g_steam.sockets, steam_addr_conn(to), buf,
                                    (uint32_t)len, ZSC_SEND_UNRELIABLE_NONAGLE, NULL);
}

/* steam-mode recv drain: dispatch every pending message through on_datagram */
static void steam_recv_drain(zsc_session* s){
    zsc_SteamNetworkingMessage_t* msgs[64];
    int n, i;
    g_steam.RunCallbacksSockets(g_steam.sockets);   /* fires zsc_steam_status_cb */
    if (s->is_host) steam_pending_sweep(s);
    for (;;){
        n = g_steam.ReceiveMessagesOnPollGroup(g_steam.sockets, s->steam_grp, msgs, 64);
        if (n <= 0) break;
        for (i = 0; i < n; i++){
            struct sockaddr_in from; steam_conn_addr(&from, msgs[i]->m_conn);
            s->st_recv++;
            if (msgs[i]->m_cbSize >= HDR_SIZE && msgs[i]->m_cbSize <= HDR_SIZE + ZSC_MAX_PAYLOAD + 64)
                on_datagram(s, &from, (const unsigned char*)msgs[i]->m_pData, msgs[i]->m_cbSize);
            g_steam.MsgRelease(msgs[i]);
        }
        if (n < 64) break;
    }
}
/* ==== end STEAM TRANSPORT ==================================================== */

int zsc_host_steam(zsc_session* s, int max_players, uint64_t now_ms){
    if (!s || s->transport != 0 || s->sock != INVALID_SOCKET) return ZSC_ERR_STATE;
    if (max_players < 1) max_players = 1;
    if (max_players > ZSC_MAX_PEERS) max_players = ZSC_MAX_PEERS;
    if (!zsc_steam_load()) return ZSC_ERR_SOCKET;
    g_steam_sess = s;
    g_steam.SetGlobalConfigValuePtr(g_steam.utils, ZSC_CFG_CB_CONNSTATUS, (void*)zsc_steam_status_cb);
    g_steam.InitRelayNetworkAccess(g_steam.utils);
    zsc_steam_apply_relay_mode();
    memset(g_steam_pending, 0, sizeof(g_steam_pending));
    zsc_steam_allow_load();
    s->steam_grp = g_steam.CreatePollGroup(g_steam.sockets);
    s->steam_listen = g_steam.CreateListenSocketP2P(g_steam.sockets, 0, 0, NULL);
    if (!s->steam_listen){
        if (s->steam_grp) g_steam.DestroyPollGroup(g_steam.sockets, s->steam_grp);
        s->steam_grp = 0; g_steam_sess = NULL;
        return ZSC_ERR_BIND;
    }
    s->transport = 1;
    s->now = now_ms;                    /* seed clock so timers are based from now, not 0 */
    s->is_host = 1;
    s->local_id = 0;
    s->max_players = max_players;
    {
        /* advertise: friends now see "Join Game" on this player */
        zsc_ISteamUser u = g_steam.GetUser();
        zsc_ISteamFriends fr = g_steam.GetFriends();
        if (u && fr){
            char rp[40];
            _snprintf(rp, sizeof(rp) - 1, "zsc:%llu", (unsigned long long)g_steam.User_GetSteamID(u));
            rp[sizeof(rp) - 1] = 0;
            g_steam.SetRichPresence(fr, "connect", rp);
        }
    }
    return ZSC_OK;
}

int zsc_join_steam(zsc_session* s, const char* host_sid64, uint64_t now_ms){
    if (!s || s->transport != 0 || s->sock != INVALID_SOCKET) return ZSC_ERR_STATE;
    unsigned long long sid = host_sid64 ? _strtoui64(host_sid64, NULL, 10) : 0;
    if (sid < 76561197960265728ULL) return ZSC_ERR_RESOLVE;   /* not a SteamID64 */
    if (!zsc_steam_load()) return ZSC_ERR_SOCKET;
    g_steam_sess = s;
    g_steam.SetGlobalConfigValuePtr(g_steam.utils, ZSC_CFG_CB_CONNSTATUS, (void*)zsc_steam_status_cb);
    g_steam.InitRelayNetworkAccess(g_steam.utils);
    zsc_steam_apply_relay_mode();
    s->steam_grp = g_steam.CreatePollGroup(g_steam.sockets);
    zsc_SteamNetworkingIdentity ident;
    memset(&ident, 0, sizeof(ident));
    ident.m_eType = ZSC_IDENTITY_TYPE_STEAMID;
    ident.m_cbSize = 8;
    ident.u.m_steamID64 = (uint64_t)sid;
    zsc_HSteamNetConnection conn = g_steam.ConnectP2P(g_steam.sockets, &ident, 0, 0, NULL);
    if (!conn){
        if (s->steam_grp) g_steam.DestroyPollGroup(g_steam.sockets, s->steam_grp);
        s->steam_grp = 0; g_steam_sess = NULL;
        return ZSC_ERR_RESOLVE;
    }
    g_steam.SetConnectionPollGroup(g_steam.sockets, conn, s->steam_grp);
    s->transport = 1;
    s->now = now_ms;                    /* seed clock BEFORE peer_init so last_recv is based, not 0 */
    s->is_host = 0;
    s->local_id = -1;
    struct sockaddr_in host; steam_conn_addr(&host, conn);
    peer_init(&s->peers[0], &host, 0, s->now);
    /* HELLO payload: proto_ver(u16) + build_ver(u32). Reliable, so it retransmits
       until Steam finishes routing and the host answers -- no state-wait needed. */
    unsigned char pl[6];
    w16(pl, ZSC_PROTO_VER);
    w32(pl + 2, zsc_ver_u32());
    rel_send(s, &s->peers[0], PKT_HELLO, ZSC_CH_RELIABLE, pl, 6);
    return ZSC_OK;
}



/* ==== AUTO-UPDATER (GitHub Releases) ========================================
   Background thread: GET api.github.com/repos/ZSC_UPDATE_REPO/releases/latest,
   compare tag vs ZSC_MOD_VERSION, download every asset into
   %LOCALAPPDATA%\ZERO_Sievert\zsc_update\, then spawn zsc_apply.exe which
   waits for THIS process to exit and applies (patch data.win from the user's
   pristine .zscbak, swap the DLL, copy ui files). GML polls the state and
   toasts "restart to apply". The version tag is the single source of truth:
   release tags are vX.Y.Z and ZSC_MOD_VERSION must match the shipped build. */
#include <winhttp.h>
#pragma comment(lib, "winhttp.lib")

/* ZSC_MOD_VERSION moved to the top of this file: it is now ON THE WIRE (the
   handshake compares builds), so it must be defined above the handshake code. */
#define ZSC_UPDATE_REPO  "SilllyLizard/zerosievert-coop"

static volatile LONG g_upd_state = 0;   /* 0 idle 1 checking 2 downloading 3 ready(restart) 4 up-to-date 5 error */
static char  g_upd_tag[32] = {0};
static char  g_upd_err[64] = {0};
static HANDLE g_upd_thread = NULL;
static int   g_upd_force = 0;           /* debug: treat any tag as newer */

static wchar_t* upd_widen(const char* a){
    static wchar_t w[512];
    MultiByteToWideChar(CP_UTF8, 0, a, -1, w, 512);
    return w;
}

/* GET https://<host><path> -> malloc'd buffer (caller frees). 64MB cap. */
static unsigned char* upd_http_get(const wchar_t* host, const wchar_t* path, uint64_t* out_len){
    HINTERNET ses = NULL, con = NULL, req = NULL;
    unsigned char* buf = NULL;
    uint64_t cap = 1 << 20, len = 0;
    int ok = 0;
    ses = WinHttpOpen(L"zsc-coop-updater/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) goto done;
    WinHttpSetTimeouts(ses, 15000, 15000, 30000, 60000);   /* review: a trickling proxy wedged the thread forever */
    con = WinHttpConnect(ses, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!con) goto done;
    req = WinHttpOpenRequest(con, L"GET", path, NULL, WINHTTP_NO_REFERER,
                             WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!req) goto done;
    if (!WinHttpSendRequest(req, L"User-Agent: zsc-coop-updater\r\nAccept: application/octet-stream, application/vnd.github+json\r\n",
                            (DWORD)-1, WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) goto done;
    if (!WinHttpReceiveResponse(req, NULL)) goto done;
    {
        DWORD status = 0, ssz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &ssz, WINHTTP_NO_HEADER_INDEX);
        if (status != 200) goto done;
    }
    buf = (unsigned char*)malloc((size_t)cap);
    if (!buf) goto done;
    for (;;){
        DWORD avail = 0, got = 0;
        if (!WinHttpQueryDataAvailable(req, &avail)) goto done;
        if (avail == 0){ ok = 1; break; }
        while (len + avail > cap){
            unsigned char* nb;
            cap *= 2;
            if (cap > (64ULL << 20)) goto done;
            nb = (unsigned char*)realloc(buf, (size_t)cap);
            if (!nb) goto done;
            buf = nb;
        }
        if (!WinHttpReadData(req, buf + len, avail, &got)) goto done;
        len += got;
    }
done:
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    if (!ok || len == 0){ free(buf); *out_len = 0; return NULL; }   /* empty 200 = failure (review: json[len-1] on len 0 was an OOB write) */
    if (len == cap){
        unsigned char* nb = (unsigned char*)realloc(buf, (size_t)cap + 1);
        if (!nb){ free(buf); *out_len = 0; return NULL; }
        buf = nb;
    }
    buf[len] = 0;                                    /* always NUL-terminated for the json scrapers */
    *out_len = len;
    return buf;
}

/* parse "vA.B.C" -> A*1000000 + B*1000 + C; -1 if unparseable */
static long upd_vernum(const char* tag){
    long a = 0, b = 0, c = 0;
    if (*tag == 'v' || *tag == 'V') tag++;
    if (sscanf(tag, "%ld.%ld.%ld", &a, &b, &c) < 2) return -1;
    return a * 1000000 + b * 1000 + c;
}

static void upd_fail(const char* why){
    strncpy(g_upd_err, why, sizeof(g_upd_err) - 1);
    InterlockedExchange(&g_upd_state, 5);
}

static DWORD WINAPI upd_thread(LPVOID arg){
    uint64_t jlen = 0;
    char* json;
    char tag[32] = {0};
    char stage[MAX_PATH], appdata[MAX_PATH];
    const char* la;
    (void)arg;
    InterlockedExchange(&g_upd_state, 1);
    json = (char*)upd_http_get(L"api.github.com", L"/repos/" ZSC_UPDATE_REPO "/releases/latest", &jlen);
    if (!json){ upd_fail("api unreachable"); return 0; }
    {
        const char* t = strstr(json, "\"tag_name\":\"");
        int i;
        if (!t){ free(json); upd_fail("no tag in response"); return 0; }
        t += 12;
        for (i = 0; i < 31 && t[i] && t[i] != '"'; i++) tag[i] = t[i];
        tag[i] = 0;
    }
    strncpy(g_upd_tag, tag, sizeof(g_upd_tag) - 1);
    if (upd_vernum(tag) < 0){ free(json); upd_fail("bad release tag"); return 0; }
    if (!g_upd_force && upd_vernum(tag) <= upd_vernum(ZSC_MOD_VERSION)){
        free(json);
        InterlockedExchange(&g_upd_state, 4);
        return 0;
    }
    InterlockedExchange(&g_upd_state, 2);
    la = getenv("LOCALAPPDATA");
    if (!la){ free(json); upd_fail("no LOCALAPPDATA"); return 0; }
    _snprintf(appdata, MAX_PATH - 1, "%s\\ZERO_Sievert", la);
    _snprintf(stage, MAX_PATH - 1, "%s\\zsc_update", appdata);
    CreateDirectoryA(stage, NULL);
    {
        /* purge stale assets first: a leftover from release N must never satisfy
           release N+1's presence checks (review MAJOR) */
        char glob[MAX_PATH];
        WIN32_FIND_DATAA pfd;
        HANDLE pfind;
        _snprintf(glob, MAX_PATH - 1, "%s\\*", stage);
        pfind = FindFirstFileA(glob, &pfd);
        if (pfind != INVALID_HANDLE_VALUE){
            do {
                if (!(pfd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)){
                    char del[MAX_PATH];
                    _snprintf(del, MAX_PATH - 1, "%s\\%s", stage, pfd.cFileName);
                    del[MAX_PATH - 1] = 0;
                    if (!DeleteFileA(del)){
                        /* A helper left running by a previous cycle holds its own image open:
                           DeleteFile fails, the CREATE_ALWAYS below fails too, and the update is
                           then stuck FOREVER -- every relaunch retries and hits the same lock.
                           A running image cannot be deleted, but it CAN be renamed, which frees
                           the name for a fresh download. */
                        char oldn[MAX_PATH];
                        _snprintf(oldn, MAX_PATH - 1, "%s.old", del);
                        oldn[MAX_PATH - 1] = 0;
                        DeleteFileA(oldn);
                        MoveFileExA(del, oldn, MOVEFILE_REPLACE_EXISTING);
                    }
                }
            } while (FindNextFileA(pfind, &pfd));
            FindClose(pfind);
        }
    }
    {
        /* download every asset: scan browser_download_url entries */
        const char* scan = json;
        int assets = 0;
        int saw_helper = 0, saw_patch = 0;
        while ((scan = strstr(scan, "\"browser_download_url\":\"")) != NULL){
            char url[512] = {0}, fname[128] = {0}, path[MAX_PATH];
            const char* slash;
            unsigned char* data;
            uint64_t dlen = 0;
            int i;
            scan += 24;
            for (i = 0; i < 511 && scan[i] && scan[i] != '"'; i++) url[i] = scan[i];
            url[i] = 0;
            slash = strrchr(url, '/');
            if (!slash){ continue; }
            strncpy(fname, slash + 1, sizeof(fname) - 1);
            fname[sizeof(fname) - 1] = 0;
            {
                /* asset names are attacker-influenced if the release account is ever
                   compromised: allow only plain names (no separators, no traversal,
                   no drive letters) so a crafted name cannot escape the staging dir */
                int fi, bad = 0;
                if (!fname[0] || fname[0] == '.' || strlen(fname) > 64) bad = 1;
                for (fi = 0; fname[fi]; fi++){
                    char fc = fname[fi];
                    int okc = (fc >= 'A' && fc <= 'Z') || (fc >= 'a' && fc <= 'z')
                           || (fc >= '0' && fc <= '9') || fc == '.' || fc == '_' || fc == '-';
                    if (!okc){ bad = 1; break; }
                }
                if (bad) continue;
            }
            /* url = https://github.com/<...>; host fixed, path after the host */
            if (strncmp(url, "https://github.com", 18) != 0){ continue; }
            data = upd_http_get(L"github.com", upd_widen(url + 18), &dlen);
            if (!data || dlen == 0){ free(data); free(json); upd_fail("asset download failed"); return 0; }
            _snprintf(path, MAX_PATH - 1, "%s\\%s", stage, fname);
            path[MAX_PATH - 1] = 0;   /* MSVC _snprintf does not terminate on truncation */
            {
                HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
                DWORD put = 0;
                uint64_t off = 0;
                if (h == INVALID_HANDLE_VALUE){
                    DWORD werr = GetLastError();
                    char oldp[MAX_PATH];
                    _snprintf(oldp, MAX_PATH - 1, "%s.old", path);
                    oldp[MAX_PATH - 1] = 0;
                    DeleteFileA(oldp);
                    if (MoveFileExA(path, oldp, MOVEFILE_REPLACE_EXISTING))
                        h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
                    if (h == INVALID_HANDLE_VALUE){
                        /* name the FILE and the Win32 code: a bare "stage write failed"
                           cost a live debugging session. 32 = sharing violation (something
                           holds it), 5 = access denied (antivirus or permissions). */
                        char why[128];
                        _snprintf(why, sizeof(why) - 1, "stage write failed: %s (err %lu)", fname, (unsigned long)werr);
                        why[sizeof(why) - 1] = 0;
                        free(data); free(json); upd_fail(why); return 0;
                    }
                }
                while (off < dlen){
                    DWORD want = (DWORD)((dlen - off > 0x1000000) ? 0x1000000 : (dlen - off));
                    if (!WriteFile(h, data + off, want, &put, NULL)) break;
                    off += put;
                }
                CloseHandle(h);
            }
            free(data);
            assets++;
            if (strcmp(fname, "zsc_apply.exe") == 0) saw_helper = 1;
            if (strcmp(fname, "zsc_patch.zscpatch") == 0) saw_patch = 1;
        }
        free(json);
        if (assets == 0){ upd_fail("release has no assets"); return 0; }
        if (!saw_helper || !saw_patch){ upd_fail("release missing helper/patch"); return 0; }   /* judged on THIS run's downloads, not disk leftovers */
    }
    {
        /* need the helper + the patch to proceed */
        char helper[MAX_PATH], patchp[MAX_PATH], gamedir[MAX_PATH], cmd[1024];
        char* bs;
        STARTUPINFOA si;
        PROCESS_INFORMATION pi;
        _snprintf(helper, MAX_PATH - 1, "%s\\zsc_apply.exe", stage);
        _snprintf(patchp, MAX_PATH - 1, "%s\\zsc_patch.zscpatch", stage);
        if (GetFileAttributesA(helper) == INVALID_FILE_ATTRIBUTES
            || GetFileAttributesA(patchp) == INVALID_FILE_ATTRIBUTES){
            upd_fail("release missing helper/patch");
            return 0;
        }
        GetModuleFileNameA(NULL, gamedir, MAX_PATH);
        bs = strrchr(gamedir, '\\');
        if (bs) *bs = 0;
        _snprintf(cmd, sizeof(cmd) - 1, "\"%s\" %lu \"%s\" \"%s\" \"%s\" \"%s\"",
                  helper, (unsigned long)GetCurrentProcessId(), stage, gamedir, appdata, g_upd_tag);
        memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
        memset(&pi, 0, sizeof(pi));
        if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)){
            upd_fail("helper spawn failed");
            return 0;
        }
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    InterlockedExchange(&g_upd_state, 3);
    return 0;
}
/* ==== end AUTO-UPDATER ====================================================== */

/* enqueue a relayed reliable payload for a window-full peer; drop-oldest on overflow */
static void relq_push(peer_t* pr, const unsigned char* p, int len){
    int nt = (pr->relq_tail + 1) % RELAYQ_CAP;
    if (nt == pr->relq_head){                 /* ring full: drop oldest to make room */
        pr->relq_head = (pr->relq_head + 1) % RELAYQ_CAP;
        g_relay_drops += 1;
    }
    if (len > ZSC_MAX_PAYLOAD) len = ZSC_MAX_PAYLOAD;
    pr->relq[pr->relq_tail].len = len;
    memcpy(pr->relq[pr->relq_tail].data, p, len);
    pr->relq_tail = nt;
}
/* flush queued relays in order; stop at the first that still can't fit (window full) */
static void relq_flush(zsc_session* s, peer_t* pr){
    while (pr->relq_head != pr->relq_tail){
        int h = pr->relq_head;
        if (rel_send(s, pr, PKT_DATA, ZSC_CH_RELIABLE, pr->relq[h].data, pr->relq[h].len) != ZSC_OK)
            break;                            /* still full: leave the rest for next pump */
        pr->relq_head = (h + 1) % RELAYQ_CAP;
    }
}

int zsc_pump(zsc_session* s, uint64_t now_ms){
    if (!s || (s->transport == 0 && s->sock == INVALID_SOCKET)) return 0;
    uint64_t prev_pump = s->last_pump;
    s->last_pump = now_ms;
    s->now = now_ms;
    /* If our OWN pump hasn't run in a long time, the local process froze (game paused, a room/menu
       transition, alt-tab). That is not the peers going silent, so don't time them out on the frame
       we resume -- forgive them below. Only meaningful after the first pump. */
    int froze = (prev_pump != 0 && now_ms > prev_pump && (now_ms - prev_pump) > PAUSE_FORGIVE_MS);

    /* flush any host relay backlog first, so queued one-shot events (DOWN/DOOR/KILL...)
       go out as soon as a peer's window has room again */
    if (s->is_host){
        int rp;
        for (rp = 0; rp < ZSC_MAX_PEERS; rp++)
            if (s->peers[rp].state == PS_CONNECTED) relq_flush(s, &s->peers[rp]);
    }

    /* 1. drain the transport (bounded, so a flood or repeated errors can't wedge the frame) */
    if (s->transport == 1){
        steam_recv_drain(s);
    } else {
    int guard = 0;
    for (;;){
        unsigned char buf[HDR_SIZE + ZSC_MAX_PAYLOAD + 64];
        struct sockaddr_in from; int flen = sizeof(from);
        int n = recvfrom(s->sock, (char*)buf, sizeof(buf), 0, (struct sockaddr*)&from, &flen);
        if (n == SOCKET_ERROR){
            if (WSAGetLastError() == WSAEWOULDBLOCK) break;   /* socket empty */
            s->st_dropped++;                                  /* oversized/reset/etc: skip, keep draining */
            if (++guard > 8192) break;
            continue;
        }
        if (n == 0){ if (++guard > 8192) break; continue; }   /* zero-length datagram */
        s->st_recv++;
        on_datagram(s, &from, buf, n);
        if (++guard > 8192) break;
    }
    }

    /* 2. per-peer: retry backpressured messages, retransmit unacked reliable, heartbeats, timeouts */
    int i, k;
    for (i = 0; i < ZSC_MAX_PEERS; i++){
        peer_t* pr = &s->peers[i];
        if (pr->state == PS_FREE) continue;
        if (pr->last_recv == 0) pr->last_recv = s->now;       /* defense: never-based sentinel */

        if (froze && !pr->transport_dead){
            /* local freeze/pause: shift this peer's timers forward so the stalled interval doesn't
               drop it or trigger a retransmit storm. Normal enforcement resumes next pump.
               (a transport-dead peer is exempt: its link is GONE, forgiveness would only
               delay the leave by a full TIMEOUT_MS -- review catch) */
            pr->last_recv = s->now;
            pr->last_heartbeat_sent = s->now;
            for (k = 0; k < RESEND_CAP; k++) if (pr->sndq[k].used) pr->sndq[k].send_time = s->now;
            continue;
        }

        drain_reorder(s, pr);                                 /* retry any recvq-full-blocked reliable msgs */

        if (pr->transport_dead || s->now - pr->last_recv > TIMEOUT_MS){
            push_event(s, "leave %d", pr->id);
            steam_close_peer_conn(s, pr, 0);   /* no-op unless steam (cb path already closed; double-close is a safe no-op) */
            pr->state = PS_FREE;
            pr->transport_dead = 0;
            /* host timed out on a client session: revert to solo (see PKT_DISCONNECT note) */
            if (!s->is_host && pr->id == 0) s->local_id = -1;
            continue;
        }
        for (k = 0; k < RESEND_CAP; k++){
            if (pr->sndq[k].used && s->now - pr->sndq[k].send_time >= RTO_MS){
                net_sendto(s, pr->sndq[k].data, pr->sndq[k].len, &pr->addr);
                pr->sndq[k].send_time = s->now;
                s->st_resent++; s->st_sent++;
            }
        }
        if (s->now - pr->last_heartbeat_sent >= HEARTBEAT_MS){
            raw_send(s, pr, PKT_HEARTBEAT, 0, 0, NULL, 0);
            pr->last_heartbeat_sent = s->now;
        }
    }

    { int c = s->ev_tail - s->ev_head; if (c < 0) c += EVENTQ_CAP; return c; }   /* events available to poll */
}

int zsc_poll_event(zsc_session* s, char* out, int cap){
    if (!s || s->ev_head == s->ev_tail) return 0;
    int len = (int)strlen(s->events[s->ev_head]);
    if (len > cap - 1) len = cap - 1;
    memcpy(out, s->events[s->ev_head], (size_t)len);
    out[len] = 0;
    s->ev_head = (s->ev_head + 1) % EVENTQ_CAP;
    return len;
}

int zsc_send(zsc_session* s, int peer_id, int channel, const void* data, int size){
    if (!s || (s->transport == 0 && s->sock == INVALID_SOCKET)) return ZSC_ERR_STATE;   /* review CRITICAL: steam sessions have no UDP socket */
    if (size < 0 || size > ZSC_MAX_PAYLOAD) return ZSC_ERR_TOOBIG;
    const unsigned char* p = (const unsigned char*)data;

    if (s->is_host && peer_id == 0){
        /* Propagate the WORST per-peer result: rel_send returns ZSC_ERR_FULL when a peer's
           128-slot in-flight window is exhausted (the message is NOT queued -- permanent loss for
           that peer). Swallowing it here made a full window silently drop one-shot reliable
           messages (review-confirmed against the Phase-4 chest protocol, whose sends are not
           periodically re-broadcast like enemy ADDs). Callers now see the failure and can retry. */
        int i, any = 0, worst = ZSC_OK;
        for (i = 0; i < ZSC_MAX_PEERS; i++){
            peer_t* pr = &s->peers[i];
            if (pr->state != PS_CONNECTED) continue;
            any = 1;
            if (channel == ZSC_CH_RELIABLE){
                int r = rel_send(s, pr, PKT_DATA, ZSC_CH_RELIABLE, p, size);
                if (r < worst) worst = r;
            }
            else raw_send(s, pr, PKT_DATA, ZSC_CH_UNRELIABLE, pr->unrel_send_seq++, p, size);
        }
        return any ? worst : ZSC_ERR_NOPEER;
    } else {
        peer_t* pr = s->is_host ? find_peer_by_id(s, peer_id) : &s->peers[0];
        if (!pr || pr->state == PS_FREE) return ZSC_ERR_NOPEER;
        if (channel == ZSC_CH_RELIABLE) return rel_send(s, pr, PKT_DATA, ZSC_CH_RELIABLE, p, size);
        raw_send(s, pr, PKT_DATA, ZSC_CH_UNRELIABLE, pr->unrel_send_seq++, p, size);
        return ZSC_OK;
    }
}

int zsc_recv(zsc_session* s, void* out, int cap, int* from_id, int* channel){
    if (!s || s->rq_head == s->rq_tail) return 0;
    int len = s->recvq[s->rq_head].len;
    if (len > cap) len = cap;
    if (len > 0) memcpy(out, s->recvq[s->rq_head].data, (size_t)len);
    if (from_id) *from_id = s->recvq[s->rq_head].from;
    if (channel) *channel = s->recvq[s->rq_head].ch;
    s->rq_head = (s->rq_head + 1) % RECVQ_CAP;
    return len;
}

int zsc_local_id(zsc_session* s){ return s ? s->local_id : -1; }

int zsc_peer_count(zsc_session* s){
    int i, c = 0;
    if (!s) return 0;
    for (i = 0; i < ZSC_MAX_PEERS; i++) if (s->peers[i].state == PS_CONNECTED) c++;
    return c;
}

double zsc_stat(zsc_session* s, int code){
    if (!s) return 0;
    switch (code){
    case ZSC_STAT_PEERS:     return zsc_peer_count(s);
    case ZSC_STAT_LOCAL_ID:  return s->local_id;
    case ZSC_STAT_SENT:      return s->st_sent;
    case ZSC_STAT_RECV:      return s->st_recv;
    case ZSC_STAT_RESENT:    return s->st_resent;
    case ZSC_STAT_DROPPED:   return s->st_dropped;
    case ZSC_STAT_DELIVERED: return s->st_delivered;
    default: return 0;
    }
}

void zsc_shutdown(zsc_session* s){
    int i;
    if (!s) return;
    for (i = 0; i < ZSC_MAX_PEERS; i++){
        peer_t* pr = &s->peers[i];
        if (pr->state == PS_CONNECTED) raw_send(s, pr, PKT_DISCONNECT, ZSC_CH_RELIABLE, pr->rel_send_seq, NULL, 0);
    }
    if (s->sock != INVALID_SOCKET){ closesocket(s->sock); s->sock = INVALID_SOCKET; }
    if (s->transport == 1 && g_steam.loaded == 1){
        for (i = 0; i < ZSC_MAX_PEERS; i++){
            peer_t* pr = &s->peers[i];
            if (pr->state != PS_FREE && steam_addr_is(&pr->addr))
                g_steam.CloseConnection(g_steam.sockets, steam_addr_conn(&pr->addr), 0, "shutdown", 1);   /* linger: flush the queued PKT_DISCONNECT */
        }
        if (s->steam_listen){
            g_steam.CloseListenSocket(g_steam.sockets, s->steam_listen);
            s->steam_listen = 0;
            /* stop advertising Join Game */
            { zsc_ISteamFriends fr = g_steam.GetFriends(); if (fr) g_steam.ClearRichPresence(fr); }
        }
        if (s->steam_grp){ g_steam.DestroyPollGroup(g_steam.sockets, s->steam_grp); s->steam_grp = 0; }
        s->transport = 0;
        if (g_steam_sess == s) g_steam_sess = NULL;
    }
}

/* ================= DLL exports (external_define from Catspeak) ================= */
/* Single global session per game process. Packet bytes cross the boundary via a GM
   buffer address passed as a decimal string (avoids double-precision loss). */

static zsc_session* g_sess = NULL;
static int g_last_from = -1, g_last_ch = -1;

/* stashed fields of the last dequeued MSG_XFORM (scalar recv path, no pointer marshaling) */
static int   g_xf_idx = 0;
static float g_xf_x = 0.0f, g_xf_y = 0.0f, g_xf_dir = 0.0f;
static float g_xf_hp = 0.0f, g_xf_hpmax = 0.0f, g_xf_stam = 0.0f, g_xf_rad = 0.0f, g_xf_bleed = 0.0f;
static float g_xf_face = 1.0f;   /* sender's resolved image_xscale (+1/-1) */

/* stashed fields of the last dequeued MSG_EQUIP (a single delimited string: armor|weapon|backpack|headset) */
static int  g_eq_idx = 0;
static char g_eq_str[256] = {0};

/* stashed fields of the last dequeued MSG_RAID_START (host's raid descriptor) */
#define ZSC_MSG_RAID 3
static double g_raid_seed = 0, g_raid_area = 0, g_raid_from = 0, g_raid_qflags = 0, g_raid_hour = 12;
static double g_raid_stash = -1, g_raid_explorer = -1;  /* gen-parity: host stash amount / explorer extraction bonus (-1 = not sent) */
static double g_raid_dnpc = -1, g_raid_war = -1;
static double g_raid_az = -1;    /* host az_done bitmask; -1 = older host, keep local */         /* gen-parity: dynamic-NPC-group eligibility mask (u32) / war-quest flag */

/* stashed fields of the last dequeued MSG_WORLD (host's ~1 Hz world-state: clock/emission/weather
   scalars) and MSG_WEATHER (the resolved weather-id string, reliable, on change). */
#define ZSC_MSG_WORLD   4
#define ZSC_MSG_WEATHER 5
static double g_world[10] = {0};  /* 0 time(f64) 1 em_flag 2 em_state 3 em_timer 4 w_hour 5 w_phase
                                     6 w_phase_day 7 w_snow 8 w_temp 9 host_area (255 = hub/no raid) */
static char   g_weather_str[64] = "";

/* stashed fields of the last dequeued enemy message (host-authoritative enemy puppets).
   ADD (reliable, idempotent -- host re-sends periodically): net id + object asset name + spawn pos.
   POS (unreliable ~10 Hz): net id + position + aim. Both fill g_en; poll return distinguishes. */
#define ZSC_MSG_EADD 6
#define ZSC_MSG_EPOS 7
#define ZSC_MSG_EREM 8
static double g_en[4] = {0};      /* 0 net_id 1 x 2 y 3 aim (aim only for POS) */
static char   g_en_name[64] = "";

/* MSG_PAREA: a player's current area (255 = hub/menu), reliable, sent on change by BOTH sides.
   Drives puppet visibility (same-area only) and the left-the-area notifications. */
#define ZSC_MSG_PAREA 9
static double g_pa[2] = {0, 255};   /* 0 net_id 1 area */

/* Phase 4 increment 1: shared ground drops (discard chests). All reliable, BOTH directions.
   CSPAWN announces a drop chest (net id, position, item count, sender's map area) and opens a
   content commit; CITEM carries ONE item as SNAP JSON with a u16 length (a fully modded weapon
   serializes to ~750 B -- 11 fixed mod slots -- so one packet suffices; the old 63-char cap on
   other messages was a per-message buffer choice, not a GML limit); CLOCK is the open-lock
   (1 = UI opened, 0 = release); CREM mirrors the empty->delete path. Chest net ids are minted
   parity-split (host even, client odd) so no id round-trip is needed. */
#define ZSC_MSG_CSPAWN 10
#define ZSC_MSG_CITEM  11
#define ZSC_MSG_CLOCK  12
#define ZSC_MSG_CREM   13
/* Increment 2: a HOST-rolled corpse chest (human/mutant death). Same content pipeline as CSPAWN
   (CITEMs follow), but the spawn carries the corpse dressing in ONE packed string
   "n|area|epoch|xscale|tipo|spriteName|npcName" so the 4-args-with-strings GML limit holds. */
#define ZSC_MSG_CCORPSE 14

/* Weapon-fire replication (visual-only): a player fired one shot. UNRELIABLE by design -- a lost
   packet is one missed muzzle flash, and automatic fire (10+ msg/s) must never pressure the
   128-slot reliable window (the Phase-4 chest-review lesson). The receiver replays the shot on
   the puppet via the game's own scr_shoot with damage 0. */
#define ZSC_MSG_SHOT 15
static double g_shot[3] = {0};
static double g_bolt[4] = {0};   /* netid, x, y, dir of a partner's thrown bolt */   /* 0 idx 1 dir 2 prec */

/* Damage authority (Phase 5 core): the CLIENT's bullet hit an enemy puppet -> report the
   client-authoritative damage (raw * shooter skills * glance, PRE-armor) to the HOST, which
   applies it to the real enemy through the game's own defender-side path (armor/blood/aggro/
   death). RELIABLE: a lost kill shot = a bullet-sponge enemy; senders route through the GML
   ordered retry queue, so window-full never silently drops one. */
#define ZSC_MSG_HIT 16
static double g_hit[3] = {0};    /* 0 eid 1 damage 2 pen */
static char   g_hit_weapon[64] = "";

/* Throwables: one thrown grenade, packed "grenade_id|x|y|dir|det|speed" (numbers ride the string
   to respect the 4-args-with-strings GML external limit). Reliable -- a vanished grenade visual
   is worse than a late one, and throws are rare. Receiver spawns the real grenade object with
   its NPC-damage branch neutered (damage authority flows through MSG_HIT). */
#define ZSC_MSG_THROW 17
static int  g_throw_idx = 0;
static char g_throw_str[256] = "";

/* Weapon-detail sync: "weapon|ammo_id|modsJSON" per player, reliable, on-change (~rare). Gives
   the puppet's loadout the sender's REAL ammo + mod container: correct shot sound (silencer),
   pellet count, attachment rendering, and silenced-aggro resolution. JSON can reach ~750 B for
   a fully modded weapon -> u16 length, same envelope as CITEM. */
#define ZSC_MSG_WDATA 18
#define ZSC_WDATA_MAX 1000
static int  g_wd_idx = 0;
static char g_wd_str[ZSC_WDATA_MAX + 8] = "";

/* Enemy -> player damage (host detects, target's machine applies -- defender authority, the
   mirror of MSG_HIT). kind 0 = bullet (pre-armor damage + pen; the client runs its own armor
   math), kind 1 = melee (final damage; pen field carries the RAW melee for durability wear). */
#define ZSC_MSG_PDMG 19
static double g_pdmg[4] = {0};   /* 0 idx 1 kind 2 damage 3 pen/raw */

/* Phase 4 increment 4: placed-container content request (client -> host). Maps are byte-
   identical, so POSITION is identity: the host finds its chest at (x,y) and streams its
   authoritative contents back through the ordinary CSPAWN/CITEM pipeline; the client's apply
   BINDS to its already-existing chest at that spot. Reliable; re-request is idempotent. */
#define ZSC_MSG_CREQ 20
static double g_creq[2] = {0};   /* 0 x 1 y */

/* Ping: a player marks a world position for the partner (middle-click). Reliable -- pings are
   rare and losing one is confusing. Carries the sender's area so a ping from another map is
   ignored. */
#define ZSC_MSG_PING 22
static double g_ping[4] = {0};   /* 0 idx 1 x 2 y 3 area */

/* Sleep consensus: kind 0 = client requests sleep (host gets "partner wants to sleep"),
   kind 1 = host is at the bed (client gets "waiting for host"), kind 2 = host slept N minutes
   (client applies its own restock + rest benefits; the clock itself flows via MSG_WORLD). */
#define ZSC_MSG_SLEEP 23
static double g_sleep[2] = {0};  /* 0 kind 1 minutes */
#define ZSC_MSG_TRADE 24
static double g_trade[2] = {0};  /* 0 kind 1 cid */
#define ZSC_MSG_KILL 25
static double g_kill_idx = 0;    /* killer local idx (0 host, 1 client) */
static char   g_kill_str[256] = {0};  /* "npc_id|object_name|area|contract_quest_id" */
#define ZSC_MSG_DOWN 26
static double g_down_kind = 0;   /* 0 down | 1 revive | 2 bled out | 3 got up */
static double g_down_idx = 0;    /* subject netid: downed player, or revive TARGET */
#define ZSC_MSG_PJOIN 35         /* host->clients roster event: [u8 netid] joined */
static double g_pjoin_idx = 0;
#define ZSC_MSG_USE 40           /* item use animation+sound: [u8 40][u8 netid][chars...] (relayed) */
static double g_use_idx = 0;
static char   g_use_str[96] = {0};
#define ZSC_MSG_EGREN 39         /* host->clients: an NPC threw a grenade [u8 39][chars...] */
static char   g_egren_str[160] = {0};
#define ZSC_MSG_NAME 38          /* chosen character name: [u8 38][u8 netid][chars...] (relayed) */
static double g_name_idx = 0;
static char   g_name_str[32] = {0};
#define ZSC_MSG_BOLT  37         /* bolt throw: [u8 37][u8 netid][f32 x][f32 y][f32 dir]. POLL CODE 41, not 37. */
#define ZSC_MSG_MONEY 36         /* client->host: my roubles [u8 netid][u32 LE] (wealth-scaled stalkers) */
static double g_money_idx = 0;
static double g_money_val = 0;
static double g_money_cls = 0;   /* raid-start max armor class in possession (anti-loophole: frozen per raid) */
#define ZSC_MSG_QSET 27
static double g_qset[2] = {0};        /* 0 count, 1 name-hash */
static char   g_qset_str[512] = {0};  /* "complete bits|active bits", one char per quest */
#define ZSC_MSG_VER 28
static double g_ver_build = 0;        /* partner's injector build stamp */
#define ZSC_MSG_DOOR 29
static double g_door[3] = {0};        /* 0 id_door, 1 x, 2 y */
#define ZSC_MSG_QANO 30
static double g_qano[3] = {0};        /* 0 place_obj id, 1 x, 2 y -- host's quest anomaly field */
#define ZSC_MSG_STK 31                /* stalker squad spawned: no payload, toast on receive */
#define ZSC_MSG_STKID 32              /* net id of an enemy that is a stalker (edge arrows) */
static double g_stkid = 0;
static double g_stkid_col = 0;        /* laser color of that stalker's weapon, 0 = none */
static char   g_stkid_armor[64] = {0}; /* armor item id, so the client puppet dresses right */
#define ZSC_MSG_LASER 33              /* partner toggled their weapon laser: [u8 on][u8 idx] */
static double g_laser_on = 0;
static double g_laser_idx = 0;
#define ZSC_MSG_INVIS 34              /* debug invisibility toggled: [u8 on][u8 idx] */
static double g_invis_on = 0;
static double g_invis_idx = 0;

/* Enemy gunfire visuals (host -> client): one NPC shot, replayed on the enemy puppet via the
   game's own scr_shoot with damage 0 (real damage already flows via MSG_PDMG). UNRELIABLE --
   same rationale as MSG_SHOT: a lost packet is one missed flash, and firefights must never
   pressure the reliable window. Carries the weapon id so the puppet fires (and thereafter
   holds) the enemy's REAL gun. */
#define ZSC_MSG_ESHOT 21
static double g_eshot[3] = {0};  /* 0 eid 1 dir 2 prec */
static char   g_eshot_weapon[64] = "";
#define ZSC_CITEM_MAX  1000   /* JSON payload cap; header is 6 bytes, fits ZSC_MAX_PAYLOAD */
static double g_chf[11] = {0};   /* 0 cid 1 x 2 y 3 nitems 4 area | 5 item_cid 6 item_idx |
                                    7 lock_cid 8 lock | 9 rem_cid | 10 spawn_epoch */
static char   g_chest_str[ZSC_CITEM_MAX + 8] = "";

/* Is a double a plausible Win64 user-mode address? Rejects NaN/inf/negative/0/low pages and
   anything a double can't hold exactly (>= 2^53). Comparisons against NaN are false, so NaN is
   rejected by the first test. Used to make the pointer-taking exports crash-proof. */
static int addr_plausible(double a){
    if (!(a >= 65536.0)) return 0;              /* also rejects NaN, <=0, and null-ish low pages */
    if (a >= 9007199254740992.0) return 0;      /* >= 2^53: not exactly representable as a pointer */
    return 1;
}

static uint64_t now_ms(void){ return (uint64_t)GetTickCount64(); }
static void* ptr_from_str(const char* s){ return (void*)(uintptr_t)_strtoui64(s ? s : "0", NULL, 10); }

__declspec(dllexport) double zsc_net_version(void){ return 1.0; }

__declspec(dllexport) double zsc_net_host(double port, double max_players){
    if (!g_sess) g_sess = zsc_create();
    if (!g_sess) return ZSC_ERR_SOCKET;
    return zsc_host(g_sess, (uint16_t)port, (int)max_players, now_ms());
}
__declspec(dllexport) double zsc_net_host_steam(double max_players){
    if (!g_sess) g_sess = zsc_create();
    if (!g_sess) return ZSC_ERR_STATE;
    return zsc_host_steam(g_sess, (int)max_players, now_ms());
}
__declspec(dllexport) double zsc_net_join_steam(const char* host_sid64){
    g_join_err[0] = 0;                     /* a new attempt starts with no verdict */
    if (!g_sess) g_sess = zsc_create();
    if (!g_sess) return ZSC_ERR_STATE;
    return zsc_join_steam(g_sess, host_sid64, now_ms());
}
__declspec(dllexport) const char* zsc_net_my_steamid(void){
    /* the local user's SteamID64 as a string, for the Host screen ("" if Steam absent) */
    static char b[32];
    b[0] = 0;
    if (zsc_steam_load() && g_steam.GetUser){
        zsc_ISteamUser u = g_steam.GetUser();
        if (u){
            unsigned long long id = (unsigned long long)g_steam.User_GetSteamID(u);
            if (id) _snprintf(b, sizeof(b) - 1, "%llu", id);
        }
    }
    return b;
}
__declspec(dllexport) double zsc_net_transport(void){
    return (g_sess && g_sess->transport == 1) ? 1 : 0;
}
__declspec(dllexport) double zsc_net_steam_drops(void){ return g_steam_conn_drops; }
__declspec(dllexport) const char* zsc_net_join_error(void){ return g_join_err; }
__declspec(dllexport) const char* zsc_net_last_reject(void){ return g_last_reject; }
__declspec(dllexport) double zsc_net_reject_count(void){ return g_reject_seq; }
__declspec(dllexport) double zsc_net_steam_rejected(void){ return g_steam_rejected; }
__declspec(dllexport) double zsc_net_relay_forced(void){ return zsc_steam_relay_forced() ? 1 : 0; }
__declspec(dllexport) double zsc_net_file_size(const char* path){
    /* used by the Catspeak bootstrap to tell "installed" from "the game updated
       and wiped our patch": the install marker records the patched data.win size */
    HANDLE h;
    LARGE_INTEGER sz;
    if (!path) return -1;
    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (!GetFileSizeEx(h, &sz)){ CloseHandle(h); return -1; }
    CloseHandle(h);
    return (double)sz.QuadPart;
}
__declspec(dllexport) double zsc_net_install_needed(const char* datawin, const char* marker){
    /* Bootstrap decision, done in C so the Catspeak script stays tiny (a throw in
       mod init can wedge the loader). Returns 1 when the co-op patch needs
       (re)installing: no marker at all = fresh machine; marker's recorded size !=
       the live data.win size = ZERO SIEVERT updated and overwrote our patch. */
    FILE* f;
    char line[128];
    const char* bar;
    long long recorded = -1;
    HANDLE h;
    LARGE_INTEGER sz;
    if (!datawin || !marker) return 1;
    h = CreateFileA(datawin, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;          /* no data.win?! do nothing */
    if (!GetFileSizeEx(h, &sz)){ CloseHandle(h); return 0; }
    CloseHandle(h);
    f = fopen(marker, "r");
    if (!f) return 1;                                  /* never installed here */
    line[0] = 0;
    if (!fgets(line, sizeof(line), f)){ fclose(f); return 1; }
    fclose(f);
    bar = strchr(line, '|');
    if (!bar) return 1;
    recorded = _atoi64(bar + 1);
    return (recorded == (long long)sz.QuadPart) ? 0 : 1;
}
__declspec(dllexport) double zsc_net_update_check(double force){
    /* kick the background release check; safe to call repeatedly (single thread) */
    if (g_upd_thread){
        DWORD ec = 0;
        if (GetExitCodeThread(g_upd_thread, &ec) && ec == STILL_ACTIVE) return g_upd_state;
        CloseHandle(g_upd_thread);          /* finished: free the handle before respawning */
        g_upd_thread = NULL;
    }
    g_upd_force = (force > 0.5) ? 1 : 0;
    g_upd_thread = CreateThread(NULL, 0, upd_thread, NULL, 0, NULL);
    return g_upd_state;
}
__declspec(dllexport) double zsc_net_update_state(void){ return g_upd_state; }
__declspec(dllexport) const char* zsc_net_update_tag(void){ return g_upd_tag; }
__declspec(dllexport) const char* zsc_net_update_err(void){ return g_upd_err; }
__declspec(dllexport) const char* zsc_net_mod_version(void){ return ZSC_MOD_VERSION; }
static char g_joinreq_last[24] = {0};
__declspec(dllexport) const char* zsc_net_join_request(void){
    /* pending overlay Join Game target (host SteamID64 digits), drained on read */
    static char out[24];
    strcpy(out, g_joinreq);
    if (g_joinreq[0]) strcpy(g_joinreq_last, g_joinreq);
    g_joinreq[0] = 0;
    return out;
}
__declspec(dllexport) const char* zsc_net_peer_name(double peer_id){
    /* the Steam display name behind peer slot N ("" when unknown: UDP mode,
       or a fellow CLIENT we have no direct connection to -- star topology) */
    static char nm[68];
    zsc_SteamNetConnectionInfo_t info;
    peer_t* pr;
    nm[0] = 0;
    if (!g_sess || g_sess->transport != 1 || g_steam.loaded != 1) return nm;
    pr = find_peer_by_id(g_sess, (int)peer_id);
    if (!pr || !steam_addr_is(&pr->addr)) return nm;
    memset(&info, 0, sizeof(info));
    if (!g_steam.GetConnectionInfo(g_steam.sockets, steam_addr_conn(&pr->addr), &info)) return nm;
    if (info.m_identityRemote.m_eType == ZSC_IDENTITY_TYPE_STEAMID && info.m_identityRemote.u.m_steamID64){
        zsc_ISteamFriends fr = g_steam.GetFriends();
        if (fr){
            const char* pn = g_steam.GetFriendPersonaName(fr, info.m_identityRemote.u.m_steamID64);
            if (pn && strcmp(pn, "[unknown]") != 0){ strncpy(nm, pn, sizeof(nm) - 1); nm[sizeof(nm) - 1] = 0; }
        }
    }
    return nm;
}
__declspec(dllexport) const char* zsc_net_join_request_name(void){
    /* the persona name of the last drained target ("" when unresolvable) --
       the target is a friend by construction (Join Game only shows to friends) */
    static char nm[68];
    unsigned long long id;
    nm[0] = 0;
    id = _strtoui64(g_joinreq_last, NULL, 10);
    if (id && g_steam.loaded == 1){
        zsc_ISteamFriends fr = g_steam.GetFriends();
        if (fr){
            const char* p = g_steam.GetFriendPersonaName(fr, (uint64_t)id);
            if (p){ strncpy(nm, p, sizeof(nm) - 1); nm[sizeof(nm) - 1] = 0; }
        }
    }
    return nm;
}
__declspec(dllexport) double zsc_net_join(const char* ip, double port){
    g_join_err[0] = 0;                     /* a new attempt starts with no verdict */
    if (!g_sess) g_sess = zsc_create();
    if (!g_sess) return ZSC_ERR_SOCKET;
    return zsc_join(g_sess, ip, (uint16_t)port, now_ms());
}
__declspec(dllexport) double zsc_net_pump(void){
    if (!g_sess) return 0;
    return zsc_pump(g_sess, now_ms());
}
__declspec(dllexport) const char* zsc_net_poll_event(void){
    static char buf[64];
    if (!g_sess || zsc_poll_event(g_sess, buf, sizeof(buf)) == 0) return "";
    return buf;
}
__declspec(dllexport) double zsc_net_send(double peer, double channel, const char* buf_ptr, double size){
    if (!g_sess) return ZSC_ERR_STATE;
    return zsc_send(g_sess, (int)peer, (int)channel, ptr_from_str(buf_ptr), (int)size);
}
__declspec(dllexport) double zsc_net_recv_into(const char* buf_ptr, double cap){
    if (!g_sess) return 0;
    return zsc_recv(g_sess, ptr_from_str(buf_ptr), (int)cap, &g_last_from, &g_last_ch);
}
/* Pointer-as-double variants for the Catspeak buffer path (Phase 2): buffer_get_address returns a
   Win64 user-mode pointer < 2^48, which a double (ty_real) represents exactly (< 2^53), so no string
   round-trip is needed. The mod passes buffer_get_address(buf) straight through. */
__declspec(dllexport) double zsc_net_send_addr(double peer, double channel, double addr, double size){
    if (!g_sess) return ZSC_ERR_STATE;
    if (!addr_plausible(addr)) return -50;   /* refuse to dereference a bad address (no native AV) */
    return zsc_send(g_sess, (int)peer, (int)channel, (const void*)(uintptr_t)addr, (int)size);
}
__declspec(dllexport) double zsc_net_recv_into_addr(double addr, double cap){
    if (!g_sess) return 0;
    if (!addr_plausible(addr)) return -50;   /* refuse to write to a bad address (no native AV) */
    return zsc_recv(g_sess, (void*)(uintptr_t)addr, (int)cap, &g_last_from, &g_last_ch);
}

/* ---- Phase 2 scalar XFORM API: no pointer crosses the GML<->DLL boundary ----
   Wire (matches zsc_net_puppetpeer.c), 38 bytes LE:
   [u8 type=1][u8 idx][9 f32: x, y, dir, hp, hp_max, stamina, radiation, bleed, face] */
#define ZSC_MSG_XFORM 1
#define ZSC_XFORM_LEN 38

__declspec(dllexport) double zsc_net_send_xform(double peer, double channel,
                                                double idx, double x, double y, double dir,
                                                double hp, double hp_max, double stamina,
                                                double radiation, double bleed, double face){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[ZSC_XFORM_LEN];
    float f[9];
    f[0]=(float)x; f[1]=(float)y; f[2]=(float)dir; f[3]=(float)hp; f[4]=(float)hp_max;
    f[5]=(float)stamina; f[6]=(float)radiation; f[7]=(float)bleed; f[8]=(float)face;
    b[0] = (unsigned char)ZSC_MSG_XFORM;
    b[1] = (unsigned char)(int)idx;
    memcpy(b + 2, f, sizeof(f));
    return zsc_send(g_sess, (int)peer, (int)channel, b, ZSC_XFORM_LEN);
}

/* Dequeue one delivered message. 0 = queue empty; 1 = an XFORM (fields stashed, read via
   zsc_net_xf); 2 = some other/short message (skipped — caller keeps polling). */
__declspec(dllexport) double zsc_net_poll_xform(void){
    if (!g_sess) return 0;
    unsigned char rb[ZSC_MAX_PAYLOAD];
    int from = -1, ch = -1;
    int n = zsc_recv(g_sess, rb, (int)sizeof(rb), &from, &ch);
    if (n <= 0) return 0;
    if (n >= ZSC_XFORM_LEN && rb[0] == ZSC_MSG_XFORM){
        float f[9];
        g_xf_idx = rb[1];
        memcpy(f, rb + 2, sizeof(f));
        g_xf_x=f[0]; g_xf_y=f[1]; g_xf_dir=f[2]; g_xf_hp=f[3]; g_xf_hpmax=f[4];
        g_xf_stam=f[5]; g_xf_rad=f[6]; g_xf_bleed=f[7]; g_xf_face=f[8];
        g_last_from = from; g_last_ch = ch;
        return 1;
    }
    return 2;
}
/* read a field of the last XFORM: 0=idx 1=x 2=y 3=dir 4=hp 5=hp_max 6=stamina 7=radiation 8=bleed 9=face */
__declspec(dllexport) double zsc_net_xf(double field){
    switch ((int)field){
        case 0:  return (double)g_xf_idx;
        case 1:  return (double)g_xf_x;
        case 2:  return (double)g_xf_y;
        case 3:  return (double)g_xf_dir;
        case 4:  return (double)g_xf_hp;
        case 5:  return (double)g_xf_hpmax;
        case 6:  return (double)g_xf_stam;
        case 7:  return (double)g_xf_rad;
        case 8:  return (double)g_xf_bleed;
        case 9:  return (double)g_xf_face;
        default: return 0.0;
    }
}

/* ---- MSG_EQUIP: one delimited equipment string (reliable, on-change) ----
   Wire: [u8 type=2][u8 idx][u8 len][string bytes]. The string is "armor|weapon|backpack|headset"
   (the GML side joins/splits on '|'). One string keeps us within GameMaker's <=4-args-with-strings
   limit while carrying all equipment slots. Always a reliable broadcast (peer 0, channel 0). */
#define ZSC_MSG_EQUIP 2

__declspec(dllexport) double zsc_net_send_equip(double idx, const char* packed){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[ZSC_MAX_PAYLOAD];
    int sl = packed ? (int)strlen(packed) : 0;
    if (sl > 250) sl = 250;
    int p = 0;
    b[p++] = ZSC_MSG_EQUIP;
    b[p++] = (unsigned char)(int)idx;
    b[p++] = (unsigned char)sl; if (sl){ memcpy(b + p, packed, sl); p += sl; }
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, p);
}

/* Unified poll: dequeue one delivered message. 0=none, 1=XFORM (read via zsc_net_xf),
   2=EQUIP (read via zsc_net_equip_*), 3=other/unknown (skipped — keep polling). */
__declspec(dllexport) double zsc_net_poll(void){
    if (!g_sess) return 0;
    unsigned char rb[ZSC_MAX_PAYLOAD];
    int from = -1, ch = -1;
    int n = zsc_recv(g_sess, rb, (int)sizeof(rb), &from, &ch);
    if (n <= 0) return 0;
    g_last_from = from; g_last_ch = ch;
    if (n >= ZSC_XFORM_LEN && rb[0] == ZSC_MSG_XFORM){
        float f[9];
        g_xf_idx = rb[1];
        memcpy(f, rb + 2, sizeof(f));
        g_xf_x=f[0]; g_xf_y=f[1]; g_xf_dir=f[2]; g_xf_hp=f[3]; g_xf_hpmax=f[4];
        g_xf_stam=f[5]; g_xf_rad=f[6]; g_xf_bleed=f[7]; g_xf_face=f[8];
        return 1;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_EQUIP){
        int p = 1, sl;
        g_eq_idx = rb[p++];
        sl = rb[p++];
        if (sl > 250) sl = 250;
        if (p + sl > n) sl = (n - p > 0) ? (n - p) : 0;
        memcpy(g_eq_str, rb + p, sl); g_eq_str[sl] = 0;
        return 2;
    }
    if (n >= 7 && rb[0] == ZSC_MSG_RAID){
        uint32_t s;
        g_raid_area = rb[1]; g_raid_from = rb[2];
        memcpy(&s, rb + 3, 4); g_raid_seed = (double)s;
        /* qflags/hour are optional (older 7-byte descriptors omit them) */
        g_raid_qflags = (n >= 8) ? (double)rb[7] : 0.0;
        g_raid_hour   = (n >= 9) ? (double)rb[8] : 12.0;
        if (n >= 12){ uint16_t st; memcpy(&st, rb + 9, 2); g_raid_stash = (double)st; g_raid_explorer = (double)rb[11]; }
        else { g_raid_stash = -1; g_raid_explorer = -1; }
        if (n >= 17){ uint32_t dm; memcpy(&dm, rb + 12, 4); g_raid_dnpc = (double)dm; g_raid_war = (double)rb[16]; }
        else { g_raid_dnpc = -1; g_raid_war = -1; }
        if (n >= 21){ uint32_t az; memcpy(&az, rb + 17, 4); g_raid_az = (double)az; }
        else { g_raid_az = -1; }   /* older host: no flags, keep local behaviour */
        return 3;
    }
    if (n >= 27 && rb[0] == ZSC_MSG_WORLD){
        /* [u8 4][f64 t][u8 emf][u8 ems][f32 emt][u8 whour][u8 wphase][u16 wpday][f32 wsnow][f32 wtemp] */
        double t; float f; uint16_t u16v;
        memcpy(&t, rb + 1, 8);           g_world[0] = t;
        g_world[1] = rb[9]; g_world[2] = rb[10];
        memcpy(&f, rb + 11, 4);          g_world[3] = (double)f;
        g_world[4] = rb[15]; g_world[5] = rb[16];
        memcpy(&u16v, rb + 17, 2);       g_world[6] = (double)u16v;
        memcpy(&f, rb + 19, 4);          g_world[7] = (double)f;
        memcpy(&f, rb + 23, 4);          g_world[8] = (double)f;
        g_world[9] = (n >= 28) ? (double)rb[27] : 255.0;   /* host_area (255 = hub / older sender) */
        return 5;
    }
    if (n >= 2 && rb[0] == ZSC_MSG_WEATHER){
        int sl = rb[1];
        if (sl > 63) sl = 63;
        if (2 + sl > n) sl = (n - 2 > 0) ? (n - 2) : 0;
        memcpy(g_weather_str, rb + 2, sl); g_weather_str[sl] = 0;
        return 6;
    }
    if (n >= 12 && rb[0] == ZSC_MSG_EADD){
        /* [u8 6][u16 net_id][f32 x][f32 y][u8 namelen][name...] */
        uint16_t id; float f; int sl;
        memcpy(&id, rb + 1, 2); g_en[0] = (double)id;
        memcpy(&f, rb + 3, 4);  g_en[1] = (double)f;
        memcpy(&f, rb + 7, 4);  g_en[2] = (double)f;
        g_en[3] = 0;
        sl = rb[11];
        if (sl > 63) sl = 63;
        if (12 + sl > n) sl = (n - 12 > 0) ? (n - 12) : 0;
        memcpy(g_en_name, rb + 12, sl); g_en_name[sl] = 0;
        return 7;
    }
    if (n >= 15 && rb[0] == ZSC_MSG_EPOS){
        /* [u8 7][u16 net_id][f32 x][f32 y][f32 aim] */
        uint16_t id; float f;
        memcpy(&id, rb + 1, 2); g_en[0] = (double)id;
        memcpy(&f, rb + 3, 4);  g_en[1] = (double)f;
        memcpy(&f, rb + 7, 4);  g_en[2] = (double)f;
        memcpy(&f, rb + 11, 4); g_en[3] = (double)f;
        return 8;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_EREM){
        /* [u8 8][u16 net_id] -- the host enemy genuinely died/despawned (Destroy hook) */
        uint16_t id;
        memcpy(&id, rb + 1, 2); g_en[0] = (double)id;
        return 9;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_PAREA){
        /* [u8 9][u8 net_id][u8 area] */
        g_pa[0] = rb[1]; g_pa[1] = rb[2];
        return 10;
    }
    if (n >= 15 && rb[0] == ZSC_MSG_CSPAWN){
        /* [u8 10][u16 cid][f32 x][f32 y][u8 nitems][u8 area][u16 epoch]
           epoch = the sender's map_seed & 0xFFFF: area alone is NOT map identity (a solo re-raid
           of the same area is a different map) -- review-confirmed. Both coop peers share the
           seed, so equal epoch == same actual map. */
        uint16_t id, ep; float f;
        memcpy(&id, rb + 1, 2); g_chf[0] = (double)id;
        memcpy(&f, rb + 3, 4);  g_chf[1] = (double)f;
        memcpy(&f, rb + 7, 4);  g_chf[2] = (double)f;
        g_chf[3] = rb[11]; g_chf[4] = rb[12];
        memcpy(&ep, rb + 13, 2); g_chf[10] = (double)ep;
        return 11;
    }
    if (n >= 6 && rb[0] == ZSC_MSG_CITEM){
        /* [u8 11][u16 cid][u8 idx][u16 len][json bytes] */
        uint16_t id, sl;
        memcpy(&id, rb + 1, 2); g_chf[5] = (double)id;
        g_chf[6] = rb[3];
        memcpy(&sl, rb + 4, 2);
        if (sl > ZSC_CITEM_MAX) sl = ZSC_CITEM_MAX;
        if (6 + sl > n) sl = (uint16_t)((n - 6 > 0) ? (n - 6) : 0);
        memcpy(g_chest_str, rb + 6, sl); g_chest_str[sl] = 0;
        return 12;
    }
    if (n >= 4 && rb[0] == ZSC_MSG_CLOCK){
        /* [u8 12][u16 cid][u8 lock] */
        uint16_t id;
        memcpy(&id, rb + 1, 2); g_chf[7] = (double)id; g_chf[8] = rb[3];
        return 13;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_CREM){
        /* [u8 13][u16 cid] */
        uint16_t id;
        memcpy(&id, rb + 1, 2); g_chf[9] = (double)id;
        return 14;
    }
    if (n >= 14 && rb[0] == ZSC_MSG_BOLT){
        /* [u8 37][u8 netid][f32 x][f32 y][f32 dir] -> poll 41 */
        float f;
        g_bolt[0] = rb[1];
        memcpy(&f, rb + 2,  4); g_bolt[1] = (double)f;
        memcpy(&f, rb + 6,  4); g_bolt[2] = (double)f;
        memcpy(&f, rb + 10, 4); g_bolt[3] = (double)f;
        return 41;
    }
    if (n >= 10 && rb[0] == ZSC_MSG_SHOT){
        /* [u8 15][u8 idx][f32 dir][f32 prec] */
        float f;
        g_shot[0] = rb[1];
        memcpy(&f, rb + 2, 4); g_shot[1] = (double)f;
        memcpy(&f, rb + 6, 4); g_shot[2] = (double)f;
        return 16;
    }
    if (n >= 12 && rb[0] == ZSC_MSG_HIT){
        /* [u8 16][u16 eid][f32 dam][f32 pen][u8 wlen][weapon]; sender id via zsc_net_last_from */
        uint16_t id; float f; int sl;
        memcpy(&id, rb + 1, 2); g_hit[0] = (double)id;
        memcpy(&f, rb + 3, 4);  g_hit[1] = (double)f;
        memcpy(&f, rb + 7, 4);  g_hit[2] = (double)f;
        sl = rb[11];
        if (sl > 63) sl = 63;
        if (12 + sl > n) sl = (n - 12 > 0) ? (n - 12) : 0;
        memcpy(g_hit_weapon, rb + 12, sl); g_hit_weapon[sl] = 0;
        return 17;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_THROW){
        /* [u8 17][u8 idx][u8 len][packed "grenade_id|x|y|dir|det|speed"] */
        int sl = rb[2];
        g_throw_idx = rb[1];
        if (sl > 250) sl = 250;
        if (3 + sl > n) sl = (n - 3 > 0) ? (n - 3) : 0;
        memcpy(g_throw_str, rb + 3, sl); g_throw_str[sl] = 0;
        return 18;
    }
    if (n >= 4 && rb[0] == ZSC_MSG_WDATA){
        /* [u8 18][u8 idx][u16 len][packed "weapon|ammo|modsJSON"] */
        uint16_t sl;
        g_wd_idx = rb[1];
        memcpy(&sl, rb + 2, 2);
        if (sl > ZSC_WDATA_MAX) sl = ZSC_WDATA_MAX;
        if (4 + sl > n) sl = (uint16_t)((n - 4 > 0) ? (n - 4) : 0);
        memcpy(g_wd_str, rb + 4, sl); g_wd_str[sl] = 0;
        return 19;
    }
    if (n >= 11 && rb[0] == ZSC_MSG_PDMG){
        /* [u8 19][u8 idx][u8 kind][f32 dmg][f32 pen] */
        float f;
        g_pdmg[0] = rb[1]; g_pdmg[1] = rb[2];
        memcpy(&f, rb + 3, 4); g_pdmg[2] = (double)f;
        memcpy(&f, rb + 7, 4); g_pdmg[3] = (double)f;
        return 20;
    }
    if (n >= 9 && rb[0] == ZSC_MSG_CREQ){
        /* [u8 20][f32 x][f32 y] */
        float f;
        memcpy(&f, rb + 1, 4); g_creq[0] = (double)f;
        memcpy(&f, rb + 5, 4); g_creq[1] = (double)f;
        return 21;
    }
    if (n >= 4 && rb[0] == ZSC_MSG_SLEEP){
        /* [u8 23][u8 kind][u16 minutes] */
        uint16_t m;
        g_sleep[0] = rb[1];
        memcpy(&m, rb + 2, 2); g_sleep[1] = (double)m;
        return 24;
    }
    if (n >= 4 && rb[0] == ZSC_MSG_TRADE){
        /* [u8 24][u8 kind][u16 cid]  kind: 0 req 1 accept 2 offer-cid 3 confirm 4 cancel */
        uint16_t c;
        g_trade[0] = rb[1];
        memcpy(&c, rb + 2, 2); g_trade[1] = (double)c;
        return 25;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_KILL){
        /* [u8 25][u8 killer][u8 len][payload] */
        int sl = rb[2];
        if (sl > 250) sl = 250;
        if (3 + sl > n) sl = n - 3;
        g_kill_idx = rb[1];
        memcpy(g_kill_str, rb + 3, sl); g_kill_str[sl] = 0;
        return 26;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_DOWN){
        /* [u8 26][u8 kind][u8 idx] -- idx: downed player, or revive TARGET */
        g_down_kind = rb[1];
        g_down_idx = (n >= 3) ? rb[2] : 0;
        return 27;
    }
    if (n >= 2 && rb[0] == ZSC_MSG_PJOIN){
        g_pjoin_idx = rb[1];
        return 36;
    }
    if (n >= 2 && rb[0] == ZSC_MSG_USE){
        int ln = n - 2;
        if (ln > (int)sizeof(g_use_str) - 1) ln = (int)sizeof(g_use_str) - 1;
        g_use_idx = rb[1];
        if (ln > 0) memcpy(g_use_str, rb + 2, (size_t)ln);
        g_use_str[ln > 0 ? ln : 0] = 0;
        return 40;
    }
    if (n >= 2 && rb[0] == ZSC_MSG_EGREN){
        int ln = n - 1;
        if (ln > (int)sizeof(g_egren_str) - 1) ln = (int)sizeof(g_egren_str) - 1;
        memcpy(g_egren_str, rb + 1, (size_t)ln);
        g_egren_str[ln] = 0;
        return 39;
    }
    if (n >= 2 && rb[0] == ZSC_MSG_NAME){
        int ln = n - 2;
        if (ln > (int)sizeof(g_name_str) - 1) ln = (int)sizeof(g_name_str) - 1;
        g_name_idx = rb[1];
        if (ln > 0) memcpy(g_name_str, rb + 2, (size_t)ln);
        g_name_str[ln > 0 ? ln : 0] = 0;
        return 38;
    }
    if (n >= 6 && rb[0] == ZSC_MSG_MONEY){
        g_money_idx = rb[1];
        g_money_val = (double)((uint32_t)rb[2] | ((uint32_t)rb[3] << 8) |
                               ((uint32_t)rb[4] << 16) | ((uint32_t)rb[5] << 24));
        g_money_cls = (n >= 7) ? rb[6] : 0;
        return 37;
    }
    if (n >= 6 && rb[0] == ZSC_MSG_QSET){
        /* [u8 27][u16 count][u16 hash][u8 len][bits] */
        uint16_t c, h;
        int sl;
        memcpy(&c, rb + 1, 2); memcpy(&h, rb + 3, 2);
        sl = rb[5];
        if (sl > 500) sl = 500;
        if (6 + sl > n) sl = n - 6;
        if (sl < 0) sl = 0;
        g_qset[0] = (double)c; g_qset[1] = (double)h;
        memcpy(g_qset_str, rb + 6, sl); g_qset_str[sl] = 0;
        return 28;
    }
    if (n >= 5 && rb[0] == ZSC_MSG_VER){
        /* [u8 28][u32 build stamp] */
        uint32_t b;
        memcpy(&b, rb + 1, 4);
        g_ver_build = (double)b;
        return 29;
    }
    if (n >= 10 && rb[0] == ZSC_MSG_DOOR){
        /* [u8 29][u8 id_door][f32 x][f32 y] -- a keycard door opened for everyone */
        float f;
        g_door[0] = rb[1];
        memcpy(&f, rb + 2, 4); g_door[1] = (double)f;
        memcpy(&f, rb + 6, 4); g_door[2] = (double)f;
        return 30;
    }
    if (n >= 1 && rb[0] == ZSC_MSG_STK){
        return 32;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_STKID){
        uint16_t e; uint32_t c = 0; int al = 0;
        memcpy(&e, rb + 1, 2);
        if (n >= 7) memcpy(&c, rb + 3, 4);
        if (n >= 8){
            al = rb[7];
            if (al > 63) al = 63;
            if (8 + al > n) al = n - 8;
            if (al < 0) al = 0;
            memcpy(g_stkid_armor, rb + 8, al);
        }
        g_stkid_armor[al] = 0;
        g_stkid = (double)e;
        g_stkid_col = (double)c;
        return 33;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_LASER){
        /* [u8 33][u8 on][u8 idx] */
        g_laser_on = rb[1];
        g_laser_idx = (n >= 3) ? rb[2] : 0;
        return 34;
    }
    if (n >= 3 && rb[0] == ZSC_MSG_INVIS){
        /* [u8 34][u8 on][u8 idx] */
        g_invis_on = rb[1];
        g_invis_idx = (n >= 3) ? rb[2] : 0;
        return 35;
    }
    if (n >= 10 && rb[0] == ZSC_MSG_QANO){
        /* [u8 30][u8 ano_id][f32 x][f32 y] -- host-placed quest anomaly field */
        float f;
        g_qano[0] = rb[1];
        memcpy(&f, rb + 2, 4); g_qano[1] = (double)f;
        memcpy(&f, rb + 6, 4); g_qano[2] = (double)f;
        return 31;
    }
    if (n >= 11 && rb[0] == ZSC_MSG_PING){
        /* [u8 22][u8 idx][f32 x][f32 y][u8 area] */
        float f;
        g_ping[0] = rb[1];
        memcpy(&f, rb + 2, 4); g_ping[1] = (double)f;
        memcpy(&f, rb + 6, 4); g_ping[2] = (double)f;
        g_ping[3] = rb[10];
        return 23;
    }
    if (n >= 12 && rb[0] == ZSC_MSG_ESHOT){
        /* [u8 21][u16 eid][f32 dir][f32 prec][u8 wlen][weapon] */
        uint16_t id; float f; int sl;
        memcpy(&id, rb + 1, 2); g_eshot[0] = (double)id;
        memcpy(&f, rb + 3, 4);  g_eshot[1] = (double)f;
        memcpy(&f, rb + 7, 4);  g_eshot[2] = (double)f;
        sl = rb[11];
        if (sl > 63) sl = 63;
        if (12 + sl > n) sl = (n - 12 > 0) ? (n - 12) : 0;
        memcpy(g_eshot_weapon, rb + 12, sl); g_eshot_weapon[sl] = 0;
        return 22;
    }
    if (n >= 12 && rb[0] == ZSC_MSG_CCORPSE){
        /* [u8 14][u16 cid][f32 x][f32 y][u8 len][packed "n|area|epoch|xscale|tipo|sprite|name"]
           cid/x/y share the CSPAWN stash slots; the packed string reuses g_chest_str -- the GML
           reads every field inside the poll branch before the next poll. */
        uint16_t id; float f; int sl;
        memcpy(&id, rb + 1, 2); g_chf[0] = (double)id;
        memcpy(&f, rb + 3, 4);  g_chf[1] = (double)f;
        memcpy(&f, rb + 7, 4);  g_chf[2] = (double)f;
        sl = rb[11];
        if (sl > 250) sl = 250;
        if (12 + sl > n) sl = (n - 12 > 0) ? (n - 12) : 0;
        memcpy(g_chest_str, rb + 12, sl); g_chest_str[sl] = 0;
        return 15;
    }
    return 99;   /* unknown message type (was 4, now claimed by MSG_WORLD's wire id) */
}
__declspec(dllexport) double      zsc_net_equip_idx(void){ return (double)g_eq_idx; }
__declspec(dllexport) const char* zsc_net_equip_str(void){ return g_eq_str; }

/* ---- MSG_RAID_START: the host's raid descriptor (reliable broadcast, once at raid start).
   Wire: [u8 type=3][u8 area][u8 from_area][u32 seed][u8 qflags][u8 hour] = 9 bytes. The client uses
   seed+qflags+hour to build the SAME map (qflags = the generation-affecting quest booleans; hour = the
   host's in-game hour for the swamp night layout). All-real args (no strings) so >4 args is allowed. ---- */
__declspec(dllexport) double zsc_net_send_raid(double seed, double area, double from_area, double qflags, double hour, double stash, double explorer, double dnpc, double war, double azbits){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[21];
    uint32_t s = (uint32_t)seed;
    b[0] = ZSC_MSG_RAID;
    b[1] = (unsigned char)(int)area;
    b[2] = (unsigned char)(int)from_area;
    memcpy(b + 3, &s, 4);
    b[7] = (unsigned char)(int)qflags;
    b[8] = (unsigned char)(int)hour;
    { uint16_t st = (uint16_t)(int)stash; memcpy(b + 9, &st, 2); }
    b[11] = (unsigned char)(int)explorer;
    { uint32_t dm = (uint32_t)dnpc; memcpy(b + 12, &dm, 4); }
    b[16] = (unsigned char)(int)war;
    /* global.az_done as a bitmask: per-save progression flags that GATE WHICH BUILDINGS
       exist. Never networked before, and interiors are packed sequentially into a strip,
       so one differing building shifts every later interior's slot -- a player with
       different progression literally walks into a different instance. */
    { uint32_t az = (uint32_t)azbits; memcpy(b + 17, &az, 4); }
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 21);
}
__declspec(dllexport) double zsc_net_raid_seed(void){ return g_raid_seed; }
__declspec(dllexport) double zsc_net_raid_stash(void){ return g_raid_stash; }
__declspec(dllexport) double zsc_net_raid_explorer(void){ return g_raid_explorer; }
__declspec(dllexport) double zsc_net_raid_dnpc(void){ return g_raid_dnpc; }
__declspec(dllexport) double zsc_net_raid_war(void){ return g_raid_war; }
__declspec(dllexport) double zsc_net_raid_az(void){ return g_raid_az; }
__declspec(dllexport) double zsc_net_raid_area(void){ return g_raid_area; }
__declspec(dllexport) double zsc_net_raid_from(void){ return g_raid_from; }
__declspec(dllexport) double zsc_net_raid_qflags(void){ return g_raid_qflags; }
__declspec(dllexport) double zsc_net_raid_hour(void){ return g_raid_hour; }

/* ---- MSG_WORLD: the host's ~1 Hz world-state (unreliable; loss is fine, next tick corrects).
   Wire (28 bytes): [u8 4][f64 time][u8 em_flag][u8 em_state][f32 em_timer][u8 w_hour][u8 w_phase]
   [u16 w_phase_day][f32 w_snow][f32 w_temp][u8 host_area]. host_area (255 = hub) lets the client skip
   MAP-SCOPED fields (snow/temp/weather string) when host and client are on different maps.
   All-real args (10), so >4 args is allowed. ---- */
__declspec(dllexport) double zsc_net_send_world(double t, double emf, double ems, double emt,
                                                double whour, double wphase, double wpday,
                                                double wsnow, double wtemp, double harea){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[32];
    float f; uint16_t u16v;
    b[0] = ZSC_MSG_WORLD;
    memcpy(b + 1, &t, 8);
    b[9]  = (unsigned char)(int)emf;
    b[10] = (unsigned char)(int)ems;
    f = (float)emt;  memcpy(b + 11, &f, 4);
    b[15] = (unsigned char)(int)whour;
    b[16] = (unsigned char)(int)wphase;
    u16v = (uint16_t)(int)wpday; memcpy(b + 17, &u16v, 2);
    f = (float)wsnow; memcpy(b + 19, &f, 4);
    f = (float)wtemp; memcpy(b + 23, &f, 4);
    b[27] = (unsigned char)(int)harea;
    return zsc_send(g_sess, 0, ZSC_CH_UNRELIABLE, b, 28);
}
__declspec(dllexport) double zsc_net_world(double field){
    int i = (int)field;
    if (i < 0 || i > 9) return 0;
    return g_world[i];
}

/* ---- MSG_WEATHER: the host's RESOLVED weather-id string (reliable, sent on change / on join).
   2 args (one string) to respect the <=4-args-with-strings GML external limit. idx is unused padding
   to mirror send_equip's shape. Wire: [u8 5][u8 len][bytes]. ---- */
__declspec(dllexport) double zsc_net_send_weather(double idx, const char* wstr){
    if (!g_sess) return ZSC_ERR_STATE;
    (void)idx;
    unsigned char b[80];
    int sl = (int)strlen(wstr);
    if (sl > 63) sl = 63;
    b[0] = ZSC_MSG_WEATHER; b[1] = (unsigned char)sl;
    memcpy(b + 2, wstr, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 2 + sl);
}
__declspec(dllexport) const char* zsc_net_weather_str(void){ return g_weather_str; }

/* ---- Enemy puppets: ADD (reliable, idempotent) announces a host enemy by object asset name;
   POS (unreliable, ~10 Hz) streams position + aim. 4 args each (ADD has 1 string arg -> respects the
   <=4-args-with-strings GML external limit). ---- */
__declspec(dllexport) double zsc_net_send_enemy_add(double id, double x, double y, const char* name){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[80];
    uint16_t u = (uint16_t)(int)id; float f;
    int sl = (int)strlen(name);
    if (sl > 63) sl = 63;
    b[0] = ZSC_MSG_EADD;
    memcpy(b + 1, &u, 2);
    f = (float)x; memcpy(b + 3, &f, 4);
    f = (float)y; memcpy(b + 7, &f, 4);
    b[11] = (unsigned char)sl;
    memcpy(b + 12, name, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 12 + sl);
}
__declspec(dllexport) double zsc_net_send_enemy_pos(double id, double x, double y, double aim){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[16];
    uint16_t u = (uint16_t)(int)id; float f;
    b[0] = ZSC_MSG_EPOS;
    memcpy(b + 1, &u, 2);
    f = (float)x;   memcpy(b + 3, &f, 4);
    f = (float)y;   memcpy(b + 7, &f, 4);
    f = (float)aim; memcpy(b + 11, &f, 4);
    return zsc_send(g_sess, 0, ZSC_CH_UNRELIABLE, b, 15);
}
__declspec(dllexport) double zsc_net_send_enemy_rem(double id){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[4];
    uint16_t u = (uint16_t)(int)id;
    b[0] = ZSC_MSG_EREM;
    memcpy(b + 1, &u, 2);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3);
}
__declspec(dllexport) double zsc_net_en(double field){
    int i = (int)field;
    if (i < 0 || i > 3) return 0;
    return g_en[i];
}
__declspec(dllexport) const char* zsc_net_en_name(void){ return g_en_name; }

__declspec(dllexport) double zsc_net_send_parea(double id, double area){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[4];
    b[0] = ZSC_MSG_PAREA;
    b[1] = (unsigned char)(int)id;
    b[2] = (unsigned char)(int)area;
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3);
}
__declspec(dllexport) double zsc_net_pa(double field){
    int i = (int)field;
    if (i < 0 || i > 1) return 0;
    return g_pa[i];
}

/* ---- Phase 4 increment 1: shared ground-drop chests. 4 sends + 2 getters; every send is a
   reliable broadcast (peer 0, channel 0) -- content/lock/remove must never be lost or reordered.
   send_chest_item has 3 args (2 reals + 1 string), respecting the <=4-args-with-strings limit. ---- */
__declspec(dllexport) double zsc_net_send_chest_spawn(double cid, double x, double y, double nitems, double area, double epoch){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[16];
    uint16_t u = (uint16_t)(int)cid; float f;
    b[0] = ZSC_MSG_CSPAWN;
    memcpy(b + 1, &u, 2);
    f = (float)x; memcpy(b + 3, &f, 4);
    f = (float)y; memcpy(b + 7, &f, 4);
    b[11] = (unsigned char)(int)nitems;
    b[12] = (unsigned char)(int)area;
    u = (uint16_t)(int)epoch;
    memcpy(b + 13, &u, 2);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 15);
}
__declspec(dllexport) double zsc_net_send_chest_item(double cid, double idx, const char* json){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[ZSC_MAX_PAYLOAD];
    uint16_t u = (uint16_t)(int)cid, sl;
    int len = json ? (int)strlen(json) : 0;
    if (len > ZSC_CITEM_MAX) return -60;   /* refuse oversize; caller logs (worst-case weapon ~750) */
    sl = (uint16_t)len;
    b[0] = ZSC_MSG_CITEM;
    memcpy(b + 1, &u, 2);
    b[3] = (unsigned char)(int)idx;
    memcpy(b + 4, &sl, 2);
    if (sl) memcpy(b + 6, json, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 6 + sl);
}
__declspec(dllexport) double zsc_net_send_chest_lock(double cid, double lock){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[4];
    uint16_t u = (uint16_t)(int)cid;
    b[0] = ZSC_MSG_CLOCK;
    memcpy(b + 1, &u, 2);
    b[3] = (unsigned char)((int)lock != 0);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 4);
}
__declspec(dllexport) double zsc_net_send_chest_rem(double cid){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[4];
    uint16_t u = (uint16_t)(int)cid;
    b[0] = ZSC_MSG_CREM;
    memcpy(b + 1, &u, 2);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3);
}
__declspec(dllexport) double zsc_net_send_throw(double idx, const char* packed){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[280];
    int sl = packed ? (int)strlen(packed) : 0;
    if (sl > 250) sl = 250;
    b[0] = ZSC_MSG_THROW;
    b[1] = (unsigned char)(int)idx;
    b[2] = (unsigned char)sl;
    if (sl) memcpy(b + 3, packed, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3 + sl);
}
__declspec(dllexport) double      zsc_net_throw_idx(void){ return (double)g_throw_idx; }
__declspec(dllexport) const char* zsc_net_throw_str(void){ return g_throw_str; }

__declspec(dllexport) double zsc_net_send_wdata(double idx, const char* packed){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[ZSC_MAX_PAYLOAD];
    uint16_t sl;
    int len = packed ? (int)strlen(packed) : 0;
    if (len > ZSC_WDATA_MAX) return -60;   /* caller logs; worst-case modded weapon ~800 */
    sl = (uint16_t)len;
    b[0] = ZSC_MSG_WDATA;
    b[1] = (unsigned char)(int)idx;
    memcpy(b + 2, &sl, 2);
    if (sl) memcpy(b + 4, packed, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 4 + sl);
}
__declspec(dllexport) double      zsc_net_wdata_idx(void){ return (double)g_wd_idx; }
__declspec(dllexport) const char* zsc_net_wdata_str(void){ return g_wd_str; }

__declspec(dllexport) double zsc_net_send_sleep(double kind, double minutes){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[4];
    uint16_t m = (uint16_t)(int)minutes;
    b[0] = ZSC_MSG_SLEEP;
    b[1] = (unsigned char)(int)kind;
    memcpy(b + 2, &m, 2);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 4);
}
__declspec(dllexport) double zsc_net_sleep(double field){
    int i = (int)field;
    if (i < 0 || i > 1) return 0;
    return g_sleep[i];
}

__declspec(dllexport) double zsc_net_send_trade(double kind, double cid){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[4];
    uint16_t c = (uint16_t)(int)cid;
    b[0] = ZSC_MSG_TRADE;
    b[1] = (unsigned char)(int)kind;
    memcpy(b + 2, &c, 2);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 4);
}
__declspec(dllexport) double zsc_net_trade(double field){
    int i = (int)field;
    if (i < 0 || i > 1) return 0;
    return g_trade[i];
}

__declspec(dllexport) double zsc_net_send_kill(double killer, const char* payload){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[260];
    int sl = (int)strlen(payload);
    if (sl > 250) sl = 250;
    b[0] = ZSC_MSG_KILL;
    b[1] = (unsigned char)(int)killer;
    b[2] = (unsigned char)sl;
    memcpy(b + 3, payload, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3 + sl);
}
__declspec(dllexport) double      zsc_net_kill_idx(void){ return g_kill_idx; }
__declspec(dllexport) const char* zsc_net_kill_str(void){ return g_kill_str; }

__declspec(dllexport) double zsc_net_send_down(double kind, double idx){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[3];
    b[0] = ZSC_MSG_DOWN;
    b[1] = (unsigned char)(int)kind;
    b[2] = (unsigned char)(int)idx;
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3);
}
__declspec(dllexport) double zsc_net_down_kind(void){ return g_down_kind; }
__declspec(dllexport) double zsc_net_down_idx(void){ return g_down_idx; }
__declspec(dllexport) double zsc_net_send_pjoin(double idx){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[2];
    b[0] = ZSC_MSG_PJOIN;
    b[1] = (unsigned char)(int)idx;
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 2);
}
__declspec(dllexport) double zsc_net_pjoin_idx(void){ return g_pjoin_idx; }
__declspec(dllexport) double zsc_net_relay_drops(void){ return g_relay_drops; }
__declspec(dllexport) double zsc_net_send_money(double idx, double v, double cls){
    if (!g_sess) return ZSC_ERR_STATE;
    if (v < 0) v = 0;
    if (v > 4000000000.0) v = 4000000000.0;
    uint32_t u = (uint32_t)v;
    unsigned char b[7];
    b[0] = ZSC_MSG_MONEY;
    b[1] = (unsigned char)(int)idx;
    b[2] = (unsigned char)(u & 0xFF);
    b[3] = (unsigned char)((u >> 8) & 0xFF);
    b[4] = (unsigned char)((u >> 16) & 0xFF);
    b[5] = (unsigned char)((u >> 24) & 0xFF);
    b[6] = (unsigned char)(int)((cls < 0) ? 0 : ((cls > 9) ? 9 : cls));
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 7);
}
__declspec(dllexport) double zsc_net_money_idx(void){ return g_money_idx; }
__declspec(dllexport) double zsc_net_money_val(void){ return g_money_val; }
__declspec(dllexport) double zsc_net_money_cls(void){ return g_money_cls; }
__declspec(dllexport) double zsc_net_send_name(double idx, const char* nm){
    unsigned char b[2 + 24];
    int ln = 0;
    if (!g_sess) return ZSC_ERR_STATE;
    if (nm){ while (ln < 24 && nm[ln]) ln++; }
    b[0] = ZSC_MSG_NAME;
    b[1] = (unsigned char)(int)idx;
    if (ln > 0) memcpy(b + 2, nm, (size_t)ln);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 2 + ln);
}
__declspec(dllexport) double zsc_net_send_use(double idx, const char* s){
    unsigned char b[2 + 95];
    int ln = 0;
    if (!g_sess) return ZSC_ERR_STATE;
    if (s){ while (ln < 95 && s[ln]) ln++; }
    b[0] = ZSC_MSG_USE;
    b[1] = (unsigned char)(int)idx;
    if (ln > 0) memcpy(b + 2, s, (size_t)ln);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 2 + ln);
}
__declspec(dllexport) double zsc_net_use_idx(void){ return g_use_idx; }
__declspec(dllexport) const char* zsc_net_use_str(void){ return g_use_str; }
__declspec(dllexport) double zsc_net_send_egren(const char* s){
    /* host-only broadcast: an NPC threw a grenade (visual replication for clients,
       whose enemy puppets are inert and never throw locally) */
    unsigned char b[1 + 159];
    int ln = 0;
    if (!g_sess) return ZSC_ERR_STATE;
    if (s){ while (ln < 159 && s[ln]) ln++; }
    b[0] = ZSC_MSG_EGREN;
    if (ln > 0) memcpy(b + 1, s, (size_t)ln);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 1 + ln);
}
__declspec(dllexport) const char* zsc_net_egren_str(void){ return g_egren_str; }
__declspec(dllexport) double zsc_net_name_idx(void){ return g_name_idx; }
__declspec(dllexport) const char* zsc_net_name_str(void){ return g_name_str; }

__declspec(dllexport) double zsc_net_send_qset(double count, double hash, const char* bits){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[512];
    uint16_t c = (uint16_t)(int)count, h = (uint16_t)(int)hash;
    int sl = (int)strlen(bits);
    if (sl > 500) sl = 500;
    b[0] = ZSC_MSG_QSET;
    memcpy(b + 1, &c, 2); memcpy(b + 3, &h, 2);
    b[5] = (unsigned char)sl;
    memcpy(b + 6, bits, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 6 + sl);
}
__declspec(dllexport) double      zsc_net_qset(double f){ int i=(int)f; return (i<0||i>1)?0:g_qset[i]; }
__declspec(dllexport) const char* zsc_net_qset_str(void){ return g_qset_str; }

__declspec(dllexport) double zsc_net_send_ver(double build){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[5];
    uint32_t v = (uint32_t)build;
    b[0] = ZSC_MSG_VER;
    memcpy(b + 1, &v, 4);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 5);
}
__declspec(dllexport) double zsc_net_ver_build(void){ return g_ver_build; }

__declspec(dllexport) double zsc_net_send_door(double id_door, double x, double y){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[10];
    float fx = (float)x, fy = (float)y;
    b[0] = ZSC_MSG_DOOR;
    b[1] = (unsigned char)(int)id_door;
    memcpy(b + 2, &fx, 4); memcpy(b + 6, &fy, 4);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 10);
}
__declspec(dllexport) double zsc_net_door(double f){ int i=(int)f; return (i<0||i>2)?0:g_door[i]; }

__declspec(dllexport) double zsc_net_send_qano(double ano_id, double x, double y){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[10];
    float fx = (float)x, fy = (float)y;
    b[0] = ZSC_MSG_QANO;
    b[1] = (unsigned char)(int)ano_id;
    memcpy(b + 2, &fx, 4); memcpy(b + 6, &fy, 4);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 10);
}
__declspec(dllexport) double zsc_net_qano(double f){ int i=(int)f; return (i<0||i>2)?0:g_qano[i]; }

__declspec(dllexport) double zsc_net_send_stk(void){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[1];
    b[0] = ZSC_MSG_STK;
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 1);
}
__declspec(dllexport) double zsc_net_send_stkid(double eid, double col, const char* armor){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[72];
    uint16_t e = (uint16_t)(int)eid;
    uint32_t c = (uint32_t)col;
    int al = (int)strlen(armor);
    if (al > 63) al = 63;
    b[0] = ZSC_MSG_STKID;
    memcpy(b + 1, &e, 2);
    memcpy(b + 3, &c, 4);
    b[7] = (unsigned char)al;
    memcpy(b + 8, armor, al);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 8 + al);
}
__declspec(dllexport) const char* zsc_net_stkid_armor(void){ return g_stkid_armor; }
__declspec(dllexport) double zsc_net_stkid(void){ return g_stkid; }
__declspec(dllexport) double zsc_net_stkid_col(void){ return g_stkid_col; }
__declspec(dllexport) double zsc_net_send_laser(double on, double idx){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[3];
    b[0] = ZSC_MSG_LASER;
    b[1] = (unsigned char)((on > 0.5) ? 1 : 0);
    b[2] = (unsigned char)(int)idx;
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3);
}
__declspec(dllexport) double zsc_net_laser_on(void){ return g_laser_on; }
__declspec(dllexport) double zsc_net_laser_idx(void){ return g_laser_idx; }
__declspec(dllexport) double zsc_net_send_invis(double on, double idx){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[3];
    b[0] = ZSC_MSG_INVIS;
    b[1] = (unsigned char)((on > 0.5) ? 1 : 0);
    b[2] = (unsigned char)(int)idx;
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 3);
}
__declspec(dllexport) double zsc_net_invis_on(void){ return g_invis_on; }
__declspec(dllexport) double zsc_net_invis_idx(void){ return g_invis_idx; }

__declspec(dllexport) double zsc_net_send_ping(double idx, double x, double y, double area){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[12];
    float f;
    b[0] = ZSC_MSG_PING;
    b[1] = (unsigned char)(int)idx;
    f = (float)x; memcpy(b + 2, &f, 4);
    f = (float)y; memcpy(b + 6, &f, 4);
    b[10] = (unsigned char)(int)area;
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 11);
}
__declspec(dllexport) double zsc_net_ping(double field){
    int i = (int)field;
    if (i < 0 || i > 3) return 0;
    return g_ping[i];
}

__declspec(dllexport) double zsc_net_send_eshot(double eid, double dir, double prec, const char* weapon){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[80];
    uint16_t u = (uint16_t)(int)eid; float f;
    int sl = weapon ? (int)strlen(weapon) : 0;
    if (sl > 63) sl = 63;
    b[0] = ZSC_MSG_ESHOT;
    memcpy(b + 1, &u, 2);
    f = (float)dir;  memcpy(b + 3, &f, 4);
    f = (float)prec; memcpy(b + 7, &f, 4);
    b[11] = (unsigned char)sl;
    if (sl) memcpy(b + 12, weapon, sl);
    return zsc_send(g_sess, 0, ZSC_CH_UNRELIABLE, b, 12 + sl);
}
__declspec(dllexport) double zsc_net_eshot(double field){
    int i = (int)field;
    if (i < 0 || i > 2) return 0;
    return g_eshot[i];
}
__declspec(dllexport) const char* zsc_net_eshot_weapon(void){ return g_eshot_weapon; }

__declspec(dllexport) double zsc_net_send_creq(double x, double y){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[12];
    float f;
    b[0] = ZSC_MSG_CREQ;
    f = (float)x; memcpy(b + 1, &f, 4);
    f = (float)y; memcpy(b + 5, &f, 4);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 9);
}
__declspec(dllexport) double zsc_net_creq(double field){
    int i = (int)field;
    if (i < 0 || i > 1) return 0;
    return g_creq[i];
}

__declspec(dllexport) double zsc_net_send_pdmg(double idx, double kind, double dmg, double pen){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[12];
    float f;
    b[0] = ZSC_MSG_PDMG;
    b[1] = (unsigned char)(int)idx;
    b[2] = (unsigned char)(int)kind;
    f = (float)dmg; memcpy(b + 3, &f, 4);
    f = (float)pen; memcpy(b + 7, &f, 4);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 11);
}
__declspec(dllexport) double zsc_net_pd(double field){
    int i = (int)field;
    if (i < 0 || i > 3) return 0;
    return g_pdmg[i];
}

__declspec(dllexport) double zsc_net_send_hit(double eid, double dam, double pen, const char* weapon){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[80];
    uint16_t u = (uint16_t)(int)eid; float f;
    int sl = weapon ? (int)strlen(weapon) : 0;
    if (sl > 63) sl = 63;
    b[0] = ZSC_MSG_HIT;
    memcpy(b + 1, &u, 2);
    f = (float)dam; memcpy(b + 3, &f, 4);
    f = (float)pen; memcpy(b + 7, &f, 4);
    b[11] = (unsigned char)sl;
    if (sl) memcpy(b + 12, weapon, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 12 + sl);
}
__declspec(dllexport) double zsc_net_hit(double field){
    int i = (int)field;
    if (i < 0 || i > 2) return 0;
    return g_hit[i];
}
__declspec(dllexport) const char* zsc_net_hit_weapon(void){ return g_hit_weapon; }

/* A thrown bolt is a pure physical probe: no damage, no loot, no authority. Anomalies
   are already parity-placed at identical coordinates on both machines, so re-throwing an
   identical local bolt on the far side makes THAT machine's own vanilla collision fire on
   the SAME anomaly instance -- the reaction stays local to each side and needs no
   neutering (unlike MSG_THROW, whose NPC-damage branch had to be cut).
   The DIRECTION matters: a bolt travels before it lands, and the anomaly reacts where it
   LANDS. Sending only the origin would trigger the far side at the thrower's feet.
   Unreliable, like SHOT: a dropped bolt is one missed puff, never a stalled stream. */
__declspec(dllexport) double zsc_net_send_bolt(double idx, double x, double y, double dir){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[16];
    float f;
    b[0] = ZSC_MSG_BOLT;
    b[1] = (unsigned char)(int)idx;
    f = (float)x;   memcpy(b + 2,  &f, 4);
    f = (float)y;   memcpy(b + 6,  &f, 4);
    f = (float)dir; memcpy(b + 10, &f, 4);
    return zsc_send(g_sess, 0, ZSC_CH_UNRELIABLE, b, 14);
}
__declspec(dllexport) double zsc_net_bolt(double field){
    int i = (int)field;
    if (i < 0 || i > 3) return 0;
    return g_bolt[i];
}
__declspec(dllexport) double zsc_net_send_shot(double idx, double dir, double prec){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[12];
    float f;
    b[0] = ZSC_MSG_SHOT;
    b[1] = (unsigned char)(int)idx;
    f = (float)dir;  memcpy(b + 2, &f, 4);
    f = (float)prec; memcpy(b + 6, &f, 4);
    return zsc_send(g_sess, 0, ZSC_CH_UNRELIABLE, b, 10);
}
__declspec(dllexport) double zsc_net_shot(double field){
    int i = (int)field;
    if (i < 0 || i > 2) return 0;
    return g_shot[i];
}
__declspec(dllexport) double zsc_net_send_chest_corpse(double cid, double x, double y, const char* packed){
    if (!g_sess) return ZSC_ERR_STATE;
    unsigned char b[280];
    uint16_t u = (uint16_t)(int)cid; float f;
    int sl = packed ? (int)strlen(packed) : 0;
    if (sl > 250) sl = 250;
    b[0] = ZSC_MSG_CCORPSE;
    memcpy(b + 1, &u, 2);
    f = (float)x; memcpy(b + 3, &f, 4);
    f = (float)y; memcpy(b + 7, &f, 4);
    b[11] = (unsigned char)sl;
    if (sl) memcpy(b + 12, packed, sl);
    return zsc_send(g_sess, 0, ZSC_CH_RELIABLE, b, 12 + sl);
}
/* read a field of the last chest message: 0 cid 1 x 2 y 3 nitems 4 area 10 epoch (CSPAWN) |
   5 cid 6 idx (CITEM, string via zsc_net_chest_str) | 7 cid 8 lock (CLOCK) | 9 cid (CREM) */
__declspec(dllexport) double zsc_net_ch(double field){
    int i = (int)field;
    if (i < 0 || i > 10) return 0;
    return g_chf[i];
}
__declspec(dllexport) const char* zsc_net_chest_str(void){ return g_chest_str; }

/* ---- marshaling diagnostics (characterize buffer_get_address across the boundary) ----
   roundtrip: arg defined ty_real  -> GML passes buffer_get_address as a real; we echo it back
              through the exact double->uintptr_t->double cast send_addr/recv use.
   probe:     arg defined ty_string -> GML passes buffer_get_address as a char* (the raw pointer);
              we return that pointer as a double. Matching, plausible values reveal the correct path. */
__declspec(dllexport) double zsc_net_addr_roundtrip(double addr){
    return (double)(uintptr_t)(const void*)(uintptr_t)addr;
}
__declspec(dllexport) double zsc_net_addr_probe(const char* p){
    return (double)(uintptr_t)p;
}

__declspec(dllexport) double zsc_net_last_from(void){ return g_last_from; }
__declspec(dllexport) double zsc_net_last_channel(void){ return g_last_ch; }
__declspec(dllexport) double zsc_net_local_id(void){ return g_sess ? zsc_local_id(g_sess) : -1; }
__declspec(dllexport) double zsc_net_peer_count(void){ return g_sess ? zsc_peer_count(g_sess) : 0; }
__declspec(dllexport) double zsc_net_stat(double code){ return g_sess ? zsc_stat(g_sess, (int)code) : 0; }
__declspec(dllexport) double zsc_net_shutdown(void){
    if (g_sess){ zsc_shutdown(g_sess); zsc_destroy(g_sess); g_sess = NULL; }
    return 1.0;
}
