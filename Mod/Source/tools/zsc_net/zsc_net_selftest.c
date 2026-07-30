/*
 * zsc_net_selftest — localhost verification of the zsc_net transport core.
 * Stands up a host + N clients in one process (real loopback sockets, injected fake clock)
 * and checks handshake, id assignment, reliable-ordered + unreliable delivery, reliability
 * under simulated packet loss, and timeout/leave. No game, no Steam, no mods.
 * Exit code 0 = all checks pass.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "zsc_net.h"
#include <stdio.h>
#include <string.h>
#include <stdint.h>

extern void zsc__test_set_drop(int permille, unsigned seed);   /* test-only hook in zsc_net.c */

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do{ if(cond){g_pass++;} else {g_fail++; printf("  FAIL: %s\n", (msg));} }while(0)

/* pump every session across [*now, *now+ms) in `step`-ms slices (real loopback moves bytes) */
static void advance(zsc_session** ss, int n, uint64_t* now, uint64_t ms, uint64_t step){
    uint64_t end = *now + ms;
    while (*now < end){
        for (int i = 0; i < n; i++) if (ss[i]) zsc_pump(ss[i], *now);
        *now += step;
    }
}

/* drain all queued events; return how many started with `prefix` (NULL = all) */
static int drain_count(zsc_session* s, const char* prefix){
    char buf[64]; int c = 0;
    while (zsc_poll_event(s, buf, sizeof(buf)))
        if (!prefix || strncmp(buf, prefix, strlen(prefix)) == 0) c++;
    return c;
}

int main(void){
    /* Start the clock at a large value like GetTickCount64 (system uptime). This guards
       against the clock-seeding regression: if host/join failed to base peer timers on the
       real clock, the first pump would time the peer out before the handshake completes. */
    uint64_t now = 12000000;

    /* ---- handshake: host (total 4 players) + 3 clients ---- */
    zsc_session* host = zsc_create();
    CHECK(zsc_host(host, 0, 4, now) == ZSC_OK, "host start");
    uint16_t port = zsc_local_port(host);
    CHECK(port != 0, "host bound a port");

    zsc_session* c[3];
    for (int i = 0; i < 3; i++){
        c[i] = zsc_create();
        CHECK(zsc_join(c[i], "127.0.0.1", port, now) == ZSC_OK, "client join issued");
    }
    zsc_session* all[4] = { host, c[0], c[1], c[2] };
    advance(all, 4, &now, 2000, 15);

    CHECK(zsc_peer_count(host) == 3, "host reports 3 connected peers");
    CHECK(drain_count(host, "join") == 3, "host emitted 3 join events");
    for (int i = 0; i < 3; i++){
        int id = zsc_local_id(c[i]);
        CHECK(id >= 1 && id <= 3, "client received an id in 1..3");
        char buf[64]; int gotw = 0, gotc = 0;
        while (zsc_poll_event(c[i], buf, sizeof(buf))){
            if (!strncmp(buf, "welcome", 7))  gotw = 1;
            if (!strncmp(buf, "connected", 9)) gotc = 1;
        }
        CHECK(gotw && gotc, "client emitted welcome + connected");
    }
    CHECK(zsc_local_id(c[0]) != zsc_local_id(c[1]) &&
          zsc_local_id(c[1]) != zsc_local_id(c[2]) &&
          zsc_local_id(c[0]) != zsc_local_id(c[2]), "client ids are distinct");

    /* ---- reliable broadcast host -> clients ---- */
    const char* msg = "HELLO_RELIABLE";
    zsc_send(host, 0, ZSC_CH_RELIABLE, msg, (int)strlen(msg) + 1);
    advance(all, 4, &now, 400, 15);
    for (int i = 0; i < 3; i++){
        char rb[256]; int from = -9, ch = -9;
        int n = zsc_recv(c[i], rb, sizeof(rb), &from, &ch);
        CHECK(n == (int)strlen(msg) + 1 && strcmp(rb, msg) == 0 && from == 0 && ch == ZSC_CH_RELIABLE,
              "client received reliable broadcast (bytes/from/channel)");
    }

    /* ---- reliable client -> host ---- */
    const char* up = "CLIENT_UPSTREAM";
    zsc_send(c[0], 0, ZSC_CH_RELIABLE, up, (int)strlen(up) + 1);
    advance(all, 4, &now, 400, 15);
    {
        char rb[256]; int from = -9, ch = -9;
        int n = zsc_recv(host, rb, sizeof(rb), &from, &ch);
        CHECK(n > 0 && strcmp(rb, up) == 0 && from == zsc_local_id(c[0]) && ch == ZSC_CH_RELIABLE,
              "host received reliable from client (from-id correct)");
    }

    /* ---- unreliable broadcast ---- */
    const char* um = "UNRELIABLE_TICK";
    zsc_send(host, 0, ZSC_CH_UNRELIABLE, um, (int)strlen(um) + 1);
    advance(all, 4, &now, 400, 15);
    for (int i = 0; i < 3; i++){
        char rb[256]; int from = -9, ch = -9;
        int n = zsc_recv(c[i], rb, sizeof(rb), &from, &ch);
        CHECK(n > 0 && strcmp(rb, um) == 0 && ch == ZSC_CH_UNRELIABLE, "client received unreliable packet");
    }

    /* ---- reliability under 30% packet loss: 50 ordered messages host -> c0 ---- */
    zsc__test_set_drop(300, 777);
    for (int k = 0; k < 50; k++){
        char m[32]; int L = sprintf(m, "R%d", k);
        zsc_send(host, zsc_local_id(c[0]), ZSC_CH_RELIABLE, m, L + 1);
    }
    advance(all, 4, &now, 12000, 10);       /* ample time for retransmits */
    zsc__test_set_drop(0, 1);
    {
        int ok = 1, got = 0; char rb[64]; int from, ch;
        for (int k = 0; k < 50; k++){
            int n = zsc_recv(c[0], rb, sizeof(rb), &from, &ch);
            if (n <= 0){ ok = 0; break; }
            char exp[32]; sprintf(exp, "R%d", k);
            if (strcmp(rb, exp) != 0){ ok = 0; break; }
            got++;
        }
        CHECK(ok && got == 50, "reliable-ordered delivered all 50 in order through 30% loss");
        CHECK(zsc_recv(c[0], rb, sizeof(rb), &from, &ch) == 0, "no extra/duplicate reliable packets");
    }

    /* ---- timeout / leave: freeze c[1], advance host past TIMEOUT_MS ---- */
    /* Pump in small (50ms) slices the whole way: each gap stays under PAUSE_FORGIVE_MS, so the host
       enforces the real per-peer timeout (a silent peer) rather than treating the span as a local
       freeze. Advance past the (raised) TIMEOUT_MS. */
    drain_count(host, NULL);                 /* clear any pending events */
    {
        zsc_session* alive[3] = { host, c[0], c[2] };   /* c[1] not pumped -> silent */
        advance(alive, 3, &now, 20000, 50);      /* > TIMEOUT_MS (15000) */
        CHECK(drain_count(host, "leave") >= 1, "host emitted leave on peer timeout");
        CHECK(zsc_peer_count(host) == 2, "host peer count dropped to 2 after timeout");
    }

    /* ---- pause-forgiveness: a single huge pump gap (process suspended: pause/load/alt-tab) must
       NOT drop peers that are merely on the far side of a local freeze ---- */
    drain_count(host, NULL);
    {
        now += 20000;                      /* > TIMEOUT_MS; nobody pumps -> models a frozen process */
        zsc_pump(host, now);               /* resume with one huge-gap pump: forgive, don't drop */
        CHECK(drain_count(host, "leave") == 0, "no leave after a local freeze (pause-forgiveness)");
        CHECK(zsc_peer_count(host) == 2, "peers retained through a local freeze");
        zsc_session* alive2[3] = { host, c[0], c[2] };
        advance(alive2, 3, &now, 1000, 50);            /* data flow resumes; peers stay connected */
        CHECK(zsc_peer_count(host) == 2, "peers still connected after freeze recovery");
    }

    /* ---- cleanup ---- */
    zsc_shutdown(host);
    for (int i = 0; i < 3; i++){ zsc_shutdown(c[i]); zsc_destroy(c[i]); }
    zsc_destroy(host);

    printf("\nzsc_net selftest: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
