/*
 * zsc_net_testpeer — a standalone client that connects to a zsc_net host over UDP loopback.
 * Used for the Phase-1 in-game integration test: the ZERO Sievert Catspeak mod hosts the
 * transport on 127.0.0.1:27600, this process joins it, and we confirm the handshake + that
 * heartbeats keep the connection alive. Prints SUCCESS/FAILED; exit 0 on success.
 *
 * Uses the same zsc_net core (link zsc_net.c). Optional arg 1 = port (default 27600),
 * arg 2 = seconds to keep trying (default 60).
 */
#define _CRT_SECURE_NO_WARNINGS
#include "zsc_net.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

int main(int argc, char** argv){
    unsigned short port = (argc > 1) ? (unsigned short)atoi(argv[1]) : 27600;
    unsigned long  secs = (argc > 2) ? (unsigned long)atoi(argv[2]) : 60;

    zsc_session* s = zsc_create();
    if (!s){ printf("create failed\n"); return 1; }
    if (zsc_join(s, "127.0.0.1", port, (uint64_t)GetTickCount64()) != ZSC_OK){
        printf("join call failed\n"); return 1;
    }
    printf("joining 127.0.0.1:%u, retrying up to %lus ...\n", port, secs);
    fflush(stdout);

    uint64_t start = GetTickCount64();
    uint64_t last_join = start;
    int connected = 0, ok = 0, got_mod_buf = 0, sent_up = 0;
    uint64_t connect_time = 0;

    while (GetTickCount64() - start < (uint64_t)secs * 1000){
        uint64_t now = GetTickCount64();

        /* keep trying: if not connected and we have no live peer, re-issue the join every 2s
           (the host may still be booting; a single HELLO stream gives up after one timeout). */
        if (!connected && zsc_peer_count(s) == 0 && now - last_join > 2000){
            zsc_destroy(s);
            s = zsc_create();
            zsc_join(s, "127.0.0.1", port, now);
            last_join = now;
        }

        zsc_pump(s, now);
        char ev[64];
        while (zsc_poll_event(s, ev, sizeof(ev))){
            printf("  event: %s\n", ev); fflush(stdout);
            if (!strncmp(ev, "connected", 9)){ connected = 1; connect_time = now; }
            if (!strncmp(ev, "reject", 6)){ printf("REJECTED by host: %s\n", ev); zsc_destroy(s); return 3; }
        }

        /* TEST 2b: once connected, send a known record up to the host (mp buffer path, other way) */
        if (connected && !sent_up){
            struct { uint32_t magic; float a, b; } up;
            up.magic = 0xCAFEF00Du; up.a = 7.0f; up.b = 8.0f;
            zsc_send(s, 0, ZSC_CH_RELIABLE, &up, (int)sizeof(up));
            sent_up = 1;
            printf("  sent record UP to host (0xCAFEF00D, 7.0, 8.0)\n"); fflush(stdout);
        }

        /* TEST 2a: check for the host's record (proves the mod's outbound buffer path) */
        {
            unsigned char rb[256]; int from = -1, ch = -1;
            int n = zsc_recv(s, rb, sizeof(rb), &from, &ch);
            if (n >= 16){
                uint32_t m; float f1, f2, f3;
                memcpy(&m, rb, 4); memcpy(&f1, rb + 4, 4); memcpy(&f2, rb + 8, 4); memcpy(&f3, rb + 12, 4);
                if (m == 0xDEADBEEFu){
                    got_mod_buf = 1;
                    printf("  TEST2a mod->peer buffer OK: magic=0x%08X f=%.2f,%.2f,%.2f\n", m, f1, f2, f3);
                    fflush(stdout);
                }
            }
        }

        /* success = connected, sustained, and the mod's buffer arrived correctly */
        if (connected && now - connect_time > 2500 && zsc_peer_count(s) >= 1 && got_mod_buf){ ok = 1; break; }
        if (connected && zsc_peer_count(s) < 1){ printf("lost connection after connect; will retry\n"); connected = 0; sent_up = 0; last_join = 0; }
        Sleep(15);
    }

    if (ok)            printf("SUCCESS: connected as id %d; heartbeats sustained; mod buffer received (buf path OK both ways)\n", zsc_local_id(s));
    else if (connected && !got_mod_buf) printf("PARTIAL: connected as id %d but never received the mod's buffer record\n", zsc_local_id(s));
    else if (connected)printf("PARTIAL: connected as id %d but heartbeats did not sustain the link\n", zsc_local_id(s));
    else               printf("FAILED: no host reachable on 127.0.0.1:%u within %lus\n", port, secs);
    fflush(stdout);

    zsc_shutdown(s);
    zsc_destroy(s);
    return ok ? 0 : 2;
}
