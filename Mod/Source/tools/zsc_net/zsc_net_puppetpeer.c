/*
 * zsc_net_puppetpeer — a standalone Phase-2 test client that impersonates a remote player.
 *
 * The game (host) runs the injected Phase-2 sync GML: it broadcasts its local player's
 * MSG_XFORM (type=1, idx, x, y, dir) each tick and, on receiving a remote MSG_XFORM,
 * spawns/drives an obj_player_puppet via the game's own player_create.
 *
 * This peer joins the host, reads the game player's broadcast to learn where the local
 * player is, and sends back its own MSG_XFORM positioned in a small circle around the
 * player so the spawned puppet is clearly visible and visibly MOVING in-game. That is the
 * visual proof of Phase-2 position replication with one game instance + this peer.
 *
 * Uses the same zsc_net core (link zsc_net.c). Optional arg 1 = port (default 27600),
 * arg 2 = seconds to run (default 120), arg 3 = orbit radius px (default 48).
 */
#define _CRT_SECURE_NO_WARNINGS
#include "zsc_net.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <windows.h>

#define MSG_XFORM   1
#define MSG_EQUIP   2
#define MSG_RAID    3
#define MSG_WORLD   4
#define MSG_WEATHER 5
#define XFORM_LEN 38

/* pack a MSG_WORLD record (28 bytes) -- byte-identical to the DLL's zsc_net_send_world:
   [u8 4][f64 time][u8 em_flag][u8 em_state][f32 em_timer][u8 w_hour][u8 w_phase][u16 w_phase_day]
   [f32 w_snow][f32 w_temp][u8 host_area] */
static int pack_world(unsigned char* b, double t, unsigned char emf, unsigned char ems, float emt,
                      unsigned char whour, unsigned char wphase, unsigned short wpday,
                      float wsnow, float wtemp, unsigned char harea){
    b[0] = MSG_WORLD; memcpy(b + 1, &t, 8);
    b[9] = emf; b[10] = ems; memcpy(b + 11, &emt, 4);
    b[15] = whour; b[16] = wphase; memcpy(b + 17, &wpday, 2);
    memcpy(b + 19, &wsnow, 4); memcpy(b + 23, &wtemp, 4);
    b[27] = harea;
    return 28;
}

/* pack a MSG_WEATHER record: [u8 5][u8 len][string bytes] */
static int pack_weather(unsigned char* b, const char* w){
    int sl = (int)strlen(w); if (sl > 63) sl = 63;
    b[0] = MSG_WEATHER; b[1] = (unsigned char)sl; memcpy(b + 2, w, sl);
    return 2 + sl;
}

#define MSG_EADD 6
#define MSG_EPOS 7
#define MSG_PAREA 9
#define MSG_CSPAWN 10
#define MSG_CITEM  11
#define MSG_CLOCK  12
#define MSG_CREM   13

/* pack MSG_CSPAWN: [u8 10][u16 cid][f32 x][f32 y][u8 nitems][u8 area][u16 epoch]
   epoch = map_seed & 0xFFFF -- the game discards spawns whose epoch mismatches its raid seed */
static int pack_cspawn(unsigned char* b, unsigned short cid, float x, float y, unsigned char n, unsigned char area, unsigned short epoch){
    b[0] = MSG_CSPAWN; memcpy(b + 1, &cid, 2);
    memcpy(b + 3, &x, 4); memcpy(b + 7, &y, 4);
    b[11] = n; b[12] = area;
    memcpy(b + 13, &epoch, 2);
    return 15;
}
/* pack MSG_CITEM: [u8 11][u16 cid][u8 idx][u16 len][json] */
static int pack_citem(unsigned char* b, unsigned short cid, unsigned char idx, const char* json){
    unsigned short sl = (unsigned short)strlen(json);
    if (sl > 1000) sl = 1000;
    b[0] = MSG_CITEM; memcpy(b + 1, &cid, 2);
    b[3] = idx; memcpy(b + 4, &sl, 2);
    memcpy(b + 6, json, sl);
    return 6 + sl;
}
#define MSG_CCORPSE 14
#define MSG_SHOT    15
/* pack MSG_SHOT: [u8 15][u8 idx][f32 dir][f32 prec] */
static int pack_shot(unsigned char* b, unsigned char idx, float dir, float prec){
    b[0] = MSG_SHOT; b[1] = idx;
    memcpy(b + 2, &dir, 4); memcpy(b + 6, &prec, 4);
    return 10;
}
#define MSG_HIT     16
/* pack MSG_HIT: [u8 16][u16 eid][f32 dam][f32 pen][u8 wlen][weapon] */
static int pack_hit(unsigned char* b, unsigned short eid, float dam, float pen, const char* w){
    int sl = (int)strlen(w); if (sl > 63) sl = 63;
    b[0] = MSG_HIT; memcpy(b + 1, &eid, 2);
    memcpy(b + 3, &dam, 4); memcpy(b + 7, &pen, 4);
    b[11] = (unsigned char)sl; memcpy(b + 12, w, sl);
    return 12 + sl;
}
#define MSG_THROW   17
#define MSG_WDATA   18
#define MSG_TRADE   24
/* pack MSG_TRADE: [u8 24][u8 kind][u16 cid]  kind: 0 req 1 accept 2 offer-cid 3 confirm 4 cancel */
static int pack_trade(unsigned char* b, unsigned char kind, unsigned short cid){
    b[0] = MSG_TRADE; b[1] = kind; memcpy(b + 2, &cid, 2);
    return 4;
}
#define MSG_KILL    25
#define MSG_DOWN    26
#define MSG_PDMG    19
/* pack MSG_PDMG: [u8 19][u8 idx][u8 kind][f32 dmg][f32 pen] */
static int pack_pdmg(unsigned char* b, unsigned char idx, unsigned char kind, float dmg, float pen){
    b[0] = MSG_PDMG; b[1] = idx; b[2] = kind;
    memcpy(b + 3, &dmg, 4); memcpy(b + 7, &pen, 4);
    return 11;
}
static int pack_down(unsigned char* b, unsigned char kind){
    b[0] = MSG_DOWN; b[1] = kind;
    return 2;
}
/* pack MSG_KILL: [u8 25][u8 killer][u8 len]["npc_id|objname|area|contract_qid"] */
static int pack_kill(unsigned char* b, unsigned char killer, const char* payload){
    int sl = (int)strlen(payload); if (sl > 250) sl = 250;
    b[0] = MSG_KILL; b[1] = killer; b[2] = (unsigned char)sl;
    memcpy(b + 3, payload, sl);
    return 3 + sl;
}
/* pack MSG_THROW: [u8 17][u8 idx][u8 len][packed "grenade_id|x|y|dir|det|speed"] */
static int pack_throw(unsigned char* b, unsigned char idx, const char* packed){
    int sl = (int)strlen(packed); if (sl > 250) sl = 250;
    b[0] = MSG_THROW; b[1] = idx; b[2] = (unsigned char)sl;
    memcpy(b + 3, packed, sl);
    return 3 + sl;
}
/* pack MSG_WDATA: [u8 18][u8 idx][u16 len][packed "weapon|ammo|modsJSON"] */
static int pack_wdata(unsigned char* b, unsigned char idx, const char* packed){
    unsigned short sl = (unsigned short)strlen(packed);
    if (sl > 1000) sl = 1000;
    b[0] = MSG_WDATA; b[1] = idx; memcpy(b + 2, &sl, 2);
    memcpy(b + 4, packed, sl);
    return 4 + sl;
}
/* pack MSG_CCORPSE: [u8 14][u16 cid][f32 x][f32 y][u8 len][packed "n|area|epoch|xscale|tipo|sprite|name"] */
static int pack_ccorpse(unsigned char* b, unsigned short cid, float x, float y, const char* packed){
    int sl = (int)strlen(packed); if (sl > 250) sl = 250;
    b[0] = MSG_CCORPSE; memcpy(b + 1, &cid, 2);
    memcpy(b + 3, &x, 4); memcpy(b + 7, &y, 4);
    b[11] = (unsigned char)sl; memcpy(b + 12, packed, sl);
    return 12 + sl;
}
/* pack MSG_PAREA: [u8 9][u8 net_id][u8 area] */
static int pack_parea(unsigned char* b, unsigned char id, unsigned char area){
    b[0] = MSG_PAREA; b[1] = id; b[2] = area;
    return 3;
}
/* pack MSG_ENEMY_ADD: [u8 6][u16 id][f32 x][f32 y][u8 namelen][name] */
static int pack_eadd(unsigned char* b, unsigned short id, float x, float y, const char* name){
    int sl = (int)strlen(name); if (sl > 63) sl = 63;
    b[0] = MSG_EADD; memcpy(b + 1, &id, 2);
    memcpy(b + 3, &x, 4); memcpy(b + 7, &y, 4);
    b[11] = (unsigned char)sl; memcpy(b + 12, name, sl);
    return 12 + sl;
}
/* pack MSG_ENEMY_POS: [u8 7][u16 id][f32 x][f32 y][f32 aim] */
static int pack_epos(unsigned char* b, unsigned short id, float x, float y, float aim){
    b[0] = MSG_EPOS; memcpy(b + 1, &id, 2);
    memcpy(b + 3, &x, 4); memcpy(b + 7, &y, 4); memcpy(b + 11, &aim, 4);
    return 15;
}

/* pack a MSG_RAID_START record (9 bytes): u8 type, u8 area, u8 from_area, u32 seed, u8 qflags, u8 hour.
   Byte-for-byte identical to the DLL's zsc_net_send_raid so the game client decodes it. */
static int pack_raid(unsigned char* b, unsigned char area, unsigned char from, unsigned int seed,
                     unsigned char qflags, unsigned char hour){
    unsigned short stash = 35;   /* gen-parity scalars: plausible no-skill host values */
    b[0] = MSG_RAID; b[1] = area; b[2] = from;
    memcpy(b + 3, &seed, 4);
    b[7] = qflags; b[8] = hour;
    memcpy(b + 9, &stash, 2);
    b[11] = 0;                   /* explorer bonus */
    { unsigned int dm = 2047; memcpy(b + 12, &dm, 4); }  /* all 11 dnpc groups eligible */
    b[16] = 0;                   /* war flag */
    return 17;
}

/* pack a MSG_EQUIP record: u8 type, u8 idx, u8 len, string ("armor|weapon|backpack|headset"). */
static int pack_equip(unsigned char* b, unsigned char idx, const char* packed){
    int sl = (int)strlen(packed), p = 0;
    if (sl > 250) sl = 250;
    b[p++] = MSG_EQUIP; b[p++] = idx;
    b[p++] = (unsigned char)sl; memcpy(b + p, packed, sl); p += sl;
    return p;
}

/* pack a MSG_XFORM record (38 bytes): u8 type, u8 idx, then 9 f32:
   x, y, dir, hp, hp_max, stamina, radiation, bleed, face. Returns bytes written. */
static int pack_xform(unsigned char* b, unsigned char idx, float x, float y, float dir,
                      float hp, float hp_max, float stamina, float radiation, float bleed, float face){
    float f[9] = { x, y, dir, hp, hp_max, stamina, radiation, bleed, face };
    b[0] = MSG_XFORM; b[1] = idx;
    memcpy(b + 2, f, sizeof(f));
    return XFORM_LEN;
}

extern __declspec(dllexport) const char* zsc_net_my_steamid(void);
extern __declspec(dllexport) double zsc_net_update_check(double force);
extern __declspec(dllexport) double zsc_net_update_state(void);
extern __declspec(dllexport) const char* zsc_net_update_tag(void);
extern __declspec(dllexport) const char* zsc_net_update_err(void);

/* "updatesmoke": end-to-end auto-update test against the REAL GitHub release.
   force=1 treats the latest tag as newer even when this build matches it, so
   the whole chain runs: check -> download all assets -> spawn zsc_apply.exe ->
   we exit -> the helper waits for our pid, applies the patch to this exe's dir
   (stage a vanilla data.win.zscbak beside the exe first), swaps the dll,
   copies ui files. Verify afterwards: hash data.win vs the shipped build. */
static int update_smoke(void){
    int i;
    zsc_net_update_check(1);
    for (i = 0; i < 1200; i++){
        double st = zsc_net_update_state();
        if (st == 3){ printf("UPDATESMOKE READY tag=%s (helper spawned; exiting so it applies)\n", zsc_net_update_tag()); return 0; }
        if (st == 4){ printf("UPDATESMOKE up-to-date (force ignored?)\n"); return 1; }
        if (st == 5){ printf("UPDATESMOKE ERR %s\n", zsc_net_update_err()); return 1; }
        Sleep(250);
    }
    printf("UPDATESMOKE TIMEOUT\n");
    return 1;
}

/* "steamsmoke": standalone de-risk of the Steam transport plumbing on a real
   machine. Loads the GAME's steam_api64.dll by full path, SteamAPI_InitFlat
   (needs steam_appid.txt beside the exe), prints our SteamID64, opens a P2P
   listen socket via zsc_host_steam and pumps ~5s. Proves loader + flat calls
   + listen/poll-group creation + callback registration without a second peer. */
static int steam_smoke(const char* dllpath){
    HMODULE sm = LoadLibraryA(dllpath && dllpath[0] ? dllpath : "steam_api64.dll");
    printf("SMOKE dll=%p (%s)\n", (void*)sm, dllpath && dllpath[0] ? dllpath : "steam_api64.dll");
    if (!sm){ printf("SMOKE FAIL: steam_api64.dll not loadable\n"); return 1; }
    typedef int (*initflat_t)(char* errmsg);
    initflat_t initf = (initflat_t)GetProcAddress(sm, "SteamAPI_InitFlat");
    if (!initf){ printf("SMOKE FAIL: no SteamAPI_InitFlat export\n"); return 1; }
    char err[1024]; err[0] = 0;
    int ir = initf(err);
    printf("SMOKE init=%d%s%s\n", ir, ir ? " err=" : "", ir ? err : "");
    if (ir != 0) return 1;                          /* 0 = k_ESteamAPIInitResult_OK */
    printf("SMOKE myid=%s\n", zsc_net_my_steamid());
    zsc_session* s = zsc_create();
    int hr = zsc_host_steam(s, 8, (uint64_t)GetTickCount64());
    printf("SMOKE host_steam=%d\n", hr);
    if (hr != 0) return 1;
    int i;
    for (i = 0; i < 300; i++){ zsc_pump(s, (uint64_t)GetTickCount64()); Sleep(16); }
    printf("SMOKE OK: listen socket + poll group alive for 5s, no crash\n");
    return 0;
}

int main(int argc, char** argv){
    if (argc > 1 && strcmp(argv[1], "steamsmoke") == 0)
        return steam_smoke(argc > 2 ? argv[2] : "");
    if (argc > 1 && strcmp(argv[1], "updatesmoke") == 0)
        return update_smoke();

    unsigned short port   = (argc > 1) ? (unsigned short)atoi(argv[1]) : 27600;
    unsigned long  secs   = (argc > 2) ? (unsigned long)atoi(argv[2]) : 120;
    float          radius = (argc > 3) ? (float)atof(argv[3]) : 48.0f;
    /* 4th arg "host": HOST on the port instead of joining, so the GAME can JOIN us and we validate the
       game's client/join path single-machine. In host mode our net id is 0 (the game becomes client 1). */
    int host_mode = (argc > 4 && strcmp(argv[4], "host") == 0);
    /* 4th arg "hitclient": JOIN the game (the GAME runs as host with zsc_config "host") and act as
       a fake co-op partner reporting MSG_HIT damage: capture enemy ids from the host's EADD
       manifest, then every ~1.5s send a 20-damage AK hit against the most recent eid. In-game the
       HOST should see that enemy flash/bleed/lose hp and eventually die -> corpse chest. Proves
       the authoritative apply path solo. */
    int hit_client = (argc > 4 && strstr(argv[4], "hitclient") != NULL);
    unsigned short hc_eid = 0; int hc_have = 0; uint64_t hc_last = 0;
    /* 5th arg (host mode only): a seed. If present, ~3s after the game joins we send ONE
       MSG_RAID_START(area=1, from=0, seed) so we can solo-validate the client raid-redirect path
       (the game should latch it, enter room1 with the forced seed, and log a MAPHASH). */
    int          raid_enabled = (host_mode && argc > 5);
    unsigned int raid_seed    = raid_enabled ? (unsigned int)strtoul(argv[5], NULL, 10) : 0;
    /* 6th arg (host mode only): the raid AREA to send (default 1 = starting map, no unlock gate).
       Use a gated area (2/3/4/6/8/9) to exercise the client gate-bypass patch. */
    unsigned char raid_area   = (host_mode && argc > 6) ? (unsigned char)atoi(argv[6]) : 1;
    /* 7th/8th args (host mode only): qflags bitmask + in-game hour, to exercise quest_flags parity.
       bits: 1 bridge_to_zakov, 2 zakov_outpost_cc, 4 zakov_outpost_ga, 8 kill_orel, 16 clear_swamp,
       32 the_crystal, 64 clear_swamp-active. */
    unsigned char raid_qflags = (host_mode && argc > 7) ? (unsigned char)atoi(argv[7]) : 0;
    unsigned char raid_hour   = (host_mode && argc > 8) ? (unsigned char)atoi(argv[8]) : 12;
    /* 9th arg (host mode only), substring-matched so modes combine ("worldenemy"):
       "world" -- broadcast a dramatic test world-state at ~1 Hz (23:00 night, emission buildup phase 10
                  -- visible flashes, NOT the deadly phase 20 -- heavy rain).
       "enemy" -- conjure a synthetic obj_loner_enemy: reliable ADD every 2s (idempotent) + 10 Hz POS
                  orbiting the game player at 120px, aim pointed at the player. */
    int          world_test   = (host_mode && argc > 9 && strstr(argv[9], "world") != NULL);
    int          enemy_test   = (host_mode && argc > 9 && strstr(argv[9], "enemy") != NULL);
    /* "leave": ~45s after connect, announce PAREA(0, 255) -- the host "extracted". The game client
       should hide the orbiting player puppet and show the departure toast. */
    int          leave_test   = (host_mode && argc > 9 && strstr(argv[9], "leave") != NULL);
    /* "chest" (Phase 4 inc 1): once the game reports (PAREA) it reached the raid area, conjure ONE
       ground-drop chest (cid 2 = host-even) holding 123 roubles at anchor+40px -- a wooden bag should
       appear beside the player, openable, contents takeable, and emptying it must send CREM back.
       Also ECHO: any drop the GAME broadcasts (spawn+items) is logged and re-broadcast as a NEW
       chest (cid+101 -> even namespace, no collision with the game's odd client ids) 32px to the
       right -- a second identical bag materializing in-game proves the serialization round-trips
       through the wire INCLUDING weapon mod containers, with one machine. */
    int          chest_test   = (host_mode && argc > 9 && strstr(argv[9], "chest") != NULL);
    /* "gunfire": the orbiting puppet FIRES ~2 shots/s aimed at the game player once the game is
       in-raid -- muzzle flash + sound + tracer should render on its held weapon (damage 0 by
       receiver design). Game-broadcast shots are logged as SHOT lines (increment proof both ways). */
    int          gunfire_test = (host_mode && argc > 9 && strstr(argv[9], "gunfire") != NULL);
    uint64_t     last_shot    = 0;
    int          sent_leave   = 0;
    char         echo_wdata[1100] = "";   /* game's weapon-detail string, echoed so the puppet
                                             carries the player's REAL ammo/mods (silencer etc.) */
    uint64_t     last_wdata   = 0;
    uint64_t     last_world   = 0, last_eadd = 0, last_epos = 0;
    int          sent_weather = 0;
    int          sent_raid    = 0;
    int          sent_chest   = 0;
    uint64_t     game_in_raid_time = 0;      /* when the game's PAREA first matched raid_area */
    uint64_t     last_anchor_time  = 0;      /* when the last game XFORM updated the anchor */
    uint64_t     last_move_time    = 0;      /* when the player last moved > 8px (train ride, walking) */
    unsigned short echo_src   = 0;           /* game-minted cid currently being collected for echo */
    float          echo_x = 0, echo_y = 0;
    int            echo_n = 0, echo_got = 0;
    static char    echo_items[8][1024];
    /* hub-trade echo: auto-accept a request, conjure a 1-item offer bag (odd cid = client
       namespace), announce it, and mirror the game's confirm. Exercises the FULL handshake
       + escrow + swap solo: the game player ends up looting "our" bag of 250 roubles. */
    uint64_t tr_accept_at = 0;    /* when to send accept (kind 1) */
    uint64_t tr_offer_at  = 0;    /* when to conjure + announce our offer (kind 2) */
    uint64_t tr_conf_at   = 0;    /* when to mirror the confirm (kind 3) */
    uint64_t tr_go_at     = 0;    /* when to send GO (kind 5) -- peer is the coordinator */
    int      tr_offer_sent = 0;
    /* incap downtest (host raid mode): big PDMG at raid+40s downs the game player;
       first down auto-revives after 6s, a second down is left to bleed out (both paths). */
    uint64_t dt_pdmg_at   = 0;    /* armed once game_in_raid_time is known */
    int      dt_pdmg_sent = 0;
    int      down_seen    = 0;
    uint64_t dt_revive_at = 0;
    unsigned short tr_ver_echo = 0;  /* version stamp from the game's confirm, echoed back
                                        (symmetric commit count -> same value both sides) */
    uint64_t     connect_time = 0;

    zsc_session* s = zsc_create();
    if (!s){ printf("create failed\n"); return 1; }
    if (host_mode){
        if (zsc_host(s, port, 8, (uint64_t)GetTickCount64()) != ZSC_OK){ printf("host call failed\n"); return 1; }
        printf("puppetpeer HOSTING on :%u for %lus (orbit r=%.0f) -- point the game at this via zsc_config.txt\n", port, secs, radius);
    } else {
        if (zsc_join(s, "127.0.0.1", port, (uint64_t)GetTickCount64()) != ZSC_OK){ printf("join call failed\n"); return 1; }
        printf("puppetpeer joining 127.0.0.1:%u for %lus (orbit r=%.0f) ...\n", port, secs, radius);
    }
    fflush(stdout);

    uint64_t start = GetTickCount64();
    uint64_t last_join = start, last_send = 0, last_equip = 0;
    int connected = 0, have_anchor = 0, got_game_xform = 0, got_equip = 0;
    float anchor_x = 0.0f, anchor_y = 0.0f;   /* last known game-player position */
    char echo_packed[256] = "no_item|no_weapon|no_item|no_item";   /* echoed back to dress the puppet */
    unsigned long sends = 0;

    while (GetTickCount64() - start < (uint64_t)secs * 1000){
        uint64_t now = GetTickCount64();

        /* client only: re-issue join until the host is up (a host never reconnects) */
        if (!host_mode && !connected && zsc_peer_count(s) == 0 && now - last_join > 2000){
            zsc_destroy(s);
            s = zsc_create();
            zsc_join(s, "127.0.0.1", port, now);
            last_join = now;
        }

        zsc_pump(s, now);
        char ev[64];
        while (zsc_poll_event(s, ev, sizeof(ev))){
            printf("  event: %s\n", ev); fflush(stdout);
            /* client connects via "connected"; host sees the game arrive via "join <id>".
               RESET every per-game-session one-shot here so ONE peer serves REPEATED game
               launches -- an A/B determinism test (same seed, two launches, compare LOOTHASH)
               otherwise silently fails on the 2nd launch: sent_raid was still 1 from the 1st,
               so the game rejoined and was never pulled into a raid. */
            if ((!strncmp(ev, "connected", 9) || !strncmp(ev, "join", 4)) && !connected){
                connected = 1; connect_time = now;
                sent_raid = 0; sent_chest = 0; sent_weather = 0; sent_leave = 0;
                game_in_raid_time = 0; last_move_time = 0; last_anchor_time = 0;
                have_anchor = 0; got_game_xform = 0;
                echo_src = 0; echo_n = 0; echo_got = 0;
                printf("  (new game session -- test one-shots rearmed)\n");
            }
            if (!strncmp(ev, "reject", 6)){ printf("REJECTED: %s\n", ev); zsc_destroy(s); return 3; }
        }

        /* read the game's broadcast to anchor our orbit on the real player position.
           NB: buffer must hold a full MSG_CITEM (up to 1006 bytes) -- a 256-byte buffer silently
           truncated the JSON and corrupted the chest echo (review-confirmed). */
        {
            unsigned char rb[1100]; int from = -1, ch = -1;
            int n = zsc_recv(s, rb, sizeof(rb), &from, &ch);
            while (n > 0){
                if (n >= XFORM_LEN && rb[0] == MSG_XFORM){
                    float gx, gy;
                    memcpy(&gx, rb + 2, 4); memcpy(&gy, rb + 6, 4);
                    /* movement detector: the player rides in on the train (position sweeps) and the
                       game briefly reports (0,0) during the room transition. Track when they last
                       MOVED so the chest test can wait until they've disembarked and stood still. */
                    float _dx = gx - anchor_x, _dy = gy - anchor_y;
                    if (!have_anchor || (_dx * _dx + _dy * _dy) > 64.0f) last_move_time = now;
                    anchor_x = gx; anchor_y = gy; have_anchor = 1; last_anchor_time = now;
                    if (!got_game_xform){
                        got_game_xform = 1;
                        printf("  got game player MSG_XFORM: idx=%u x=%.1f y=%.1f\n", rb[1], gx, gy);
                        fflush(stdout);
                    }
                } else if (n >= 3 && rb[0] == MSG_EQUIP){
                    /* learn the game player's equipment string and echo it so the puppet dresses up */
                    int p = 2, sl = rb[p++]; if (sl > 250) sl = 250; if (p + sl > n) sl = n - p; if (sl < 0) sl = 0;
                    memcpy(echo_packed, rb + p, sl); echo_packed[sl] = 0;
                    if (!got_equip){ got_equip = 1; printf("  got game MSG_EQUIP: \"%s\" (echoing back)\n", echo_packed); fflush(stdout); }
                } else if (n >= 3 && rb[0] == MSG_PAREA){
                    printf("  got game PAREA: net=%u area=%u\n", rb[1], rb[2]); fflush(stdout);
                    if (rb[2] == raid_area && !game_in_raid_time) game_in_raid_time = now;
                } else if (n >= 13 && rb[0] == MSG_CSPAWN){
                    unsigned short cid; float cx, cy;
                    memcpy(&cid, rb + 1, 2); memcpy(&cx, rb + 3, 4); memcpy(&cy, rb + 7, 4);
                    printf("  got game CHEST_SPAWN: cid=%u x=%.1f y=%.1f n=%u area=%u\n", cid, cx, cy, rb[11], rb[12]); fflush(stdout);
                    echo_src = cid; echo_x = cx + 32.0f; echo_y = cy;
                    echo_n = (rb[11] <= 8) ? rb[11] : 8; echo_got = 0;
                } else if (n >= 6 && rb[0] == MSG_CITEM){
                    unsigned short cid, sl;
                    memcpy(&cid, rb + 1, 2); memcpy(&sl, rb + 4, 2);
                    if (sl > 1000) sl = 1000; if (6 + sl > n) sl = (unsigned short)(n - 6);
                    printf("  got game CHEST_ITEM: cid=%u idx=%u len=%u\n", cid, rb[3], sl);
                    if (cid == echo_src && echo_got < echo_n){
                        memcpy(echo_items[echo_got], rb + 6, sl); echo_items[echo_got][sl] = 0;
                        printf("    json: %s\n", echo_items[echo_got]);
                        echo_got++;
                        if (echo_got == echo_n && chest_test){
                            /* full content set collected -> echo it back as a NEW host-minted chest */
                            unsigned char cb[1100];
                            unsigned short ecid = (unsigned short)(echo_src + 101);
                            int cl = pack_cspawn(cb, ecid, echo_x, echo_y, (unsigned char)echo_n, raid_area, (unsigned short)(raid_seed & 0xFFFF));
                            zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
                            for (int ei = 0; ei < echo_n; ei++){
                                cl = pack_citem(cb, ecid, (unsigned char)ei, echo_items[ei]);
                                zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
                            }
                            printf("  >> ECHOED game drop cid=%u as cid=%u at %.1f,%.1f (%d items)\n",
                                   echo_src, ecid, echo_x, echo_y, echo_n);
                            /* On the FIRST real drop, also conjure the test containers clustered
                               around it -- the drop is a deliberate action at the player's exact
                               on-screen position, so they can't miss the result (the stationary
                               timer fired at the train stop and the player walked away). Layout
                               left->right: dead bandit, rouble bag, [their bag], echo bag. */
                            if (!sent_chest){
                                sent_chest = 1;
                                float dx = echo_x - 32.0f;   /* recover the raw drop x */
                                unsigned short ep = (unsigned short)(raid_seed & 0xFFFF);
                                const char* rjson = "{\"item\":\"roubles\",\"quantity\":123,\"x\":0,\"y\":0,"
                                    "\"rotation\":0,\"durability\":100,\"placement\":\"other inventory\","
                                    "\"seen\":true,\"created_from_player\":false}";
                                cl = pack_cspawn(cb, 2, dx - 48.0f, echo_y, 1, raid_area, ep);
                                zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
                                cl = pack_citem(cb, 2, 0, rjson);
                                zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
                                const char* cjson = "{\"item\":\"roubles\",\"quantity\":55,\"x\":0,\"y\":0,"
                                    "\"rotation\":0,\"durability\":100,\"placement\":\"other inventory\","
                                    "\"seen\":true,\"created_from_player\":false}";
                                char pk[256];
                                sprintf(pk, "1|%u|%u|-1|bandit_novice|s_pg1_dead|Test Bandit", raid_area, ep);
                                cl = pack_ccorpse(cb, 4, dx - 96.0f, echo_y, pk);
                                zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
                                cl = pack_citem(cb, 4, 0, cjson);
                                zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
                                printf("  >> conjured TEST rouble-bag cid=2 + dead-bandit cid=4 beside the drop\n");
                            }
                        }
                    }
                    fflush(stdout);
                } else if (n >= 4 && rb[0] == MSG_CLOCK){
                    unsigned short cid; memcpy(&cid, rb + 1, 2);
                    printf("  got game CHEST_LOCK: cid=%u lock=%u\n", cid, rb[3]); fflush(stdout);
                } else if (n >= 2 && rb[0] == MSG_DOWN){
                    printf("  got game DOWN: kind=%u (%s)\n", rb[1],
                        rb[1] == 0 ? "down" : rb[1] == 1 ? "revive" : rb[1] == 2 ? "bled out" : "up");
                    fflush(stdout);
                    if (rb[1] == 0){
                        if (!down_seen){
                            down_seen = 1;
                            dt_revive_at = now + 6000;   /* first down: auto-revive in 6s */
                            printf("  >> DOWNTEST: will revive in 6s\n"); fflush(stdout);
                        } else {
                            printf("  >> DOWNTEST: second down - letting them bleed out\n"); fflush(stdout);
                        }
                    }
                } else if (n >= 3 && rb[0] == MSG_KILL){
                    char kp[256]; int kl2 = rb[2]; if (kl2 > 250) kl2 = 250;
                    memcpy(kp, rb + 3, kl2); kp[kl2] = 0;
                    printf("  got game KILL: killer=%u \"%s\"\n", rb[1], kp); fflush(stdout);
                } else if (n >= 4 && rb[0] == MSG_TRADE){
                    unsigned short tcid; memcpy(&tcid, rb + 2, 2);
                    printf("  got game TRADE: kind=%u cid=%u\n", rb[1], tcid); fflush(stdout);
                    if (rb[1] == 0){            /* request -> accept in 1.5s, offer 2s later */
                        tr_accept_at = now + 1500;
                        tr_offer_at  = now + 3500;
                        tr_offer_sent = 0;
                    } else if (rb[1] == 3){     /* game confirmed -> mirror in 1s (then GO: as the
                                                   network host, this peer is the swap coordinator) */
                        tr_conf_at = now + 1000;
                        tr_ver_echo = tcid;     /* cid field carries the version on kind 3 */
                    } else if (rb[1] == 4){     /* cancelled -> disarm everything */
                        tr_accept_at = 0; tr_offer_at = 0; tr_conf_at = 0; tr_go_at = 0;
                    } else if (rb[1] == 6){     /* game (as client) asks out post-vote -> cancel */
                        unsigned char tb6[8];
                        zsc_send(s, 0, ZSC_CH_RELIABLE, tb6, pack_trade(tb6, 4, 0));
                        tr_accept_at = 0; tr_offer_at = 0; tr_conf_at = 0; tr_go_at = 0;
                        printf("  >> TRADE: unvote request honored, sent CANCEL\n"); fflush(stdout);
                    }
                } else if (n >= 3 && rb[0] == MSG_CREM){
                    unsigned short cid; memcpy(&cid, rb + 1, 2);
                    printf("  got game CHEST_REMOVE: cid=%u (empty->delete mirrored)\n", cid); fflush(stdout);
                } else if (n >= 10 && rb[0] == MSG_SHOT){
                    float sd, sp;
                    memcpy(&sd, rb + 2, 4); memcpy(&sp, rb + 6, 4);
                    printf("  got game SHOT: idx=%u dir=%.1f prec=%.2f\n", rb[1], sd, sp); fflush(stdout);
                } else if (n >= 3 && rb[0] == MSG_THROW){
                    /* log + ECHO the throw shifted +48px so a twin grenade lands beside the real
                       one -- visible round-trip proof (mirrors the chest echo pattern). */
                    int sl = rb[2]; char tp[256];
                    if (sl > 250) sl = 250; if (3 + sl > n) sl = n - 3;
                    memcpy(tp, rb + 3, sl); tp[sl] = 0;
                    printf("  got game THROW: idx=%u \"%s\"\n", rb[1], tp); fflush(stdout);
                    if (chest_test || gunfire_test){
                        /* packed = id|x|y|dir|det|speed -> shift x by +48 */
                        char id2[128]; float tx, ty, td, tdet, tsp;
                        if (sscanf(tp, "%127[^|]|%f|%f|%f|%f|%f", id2, &tx, &ty, &td, &tdet, &tsp) == 6){
                            char tp2[256]; unsigned char tb[280];
                            snprintf(tp2, sizeof(tp2), "%s|%.2f|%.2f|%.2f|%.2f|%.2f", id2, tx + 48.0f, ty, td, tdet, tsp);
                            int tl = pack_throw(tb, (unsigned char)zsc_local_id(s), tp2);
                            zsc_send(s, 0, ZSC_CH_RELIABLE, tb, tl);
                            printf("  >> ECHOED throw as twin at +48px\n"); fflush(stdout);
                        }
                    }
                } else if (n >= 4 && rb[0] == MSG_WDATA){
                    unsigned short sl; memcpy(&sl, rb + 2, 2);
                    if (sl > 1000) sl = 1000; if (4 + sl > n) sl = (unsigned short)(n - 4);
                    memcpy(echo_wdata, rb + 4, sl); echo_wdata[sl] = 0;
                    printf("  got game WDATA: idx=%u len=%u \"%.80s...\"\n", rb[1], sl, echo_wdata); fflush(stdout);
                } else if (n >= 12 && rb[0] == MSG_HIT){
                    unsigned short he; float hd, hp2; int sl = rb[11]; char hw[64];
                    memcpy(&he, rb + 1, 2); memcpy(&hd, rb + 3, 4); memcpy(&hp2, rb + 7, 4);
                    if (sl > 63) sl = 63; if (12 + sl > n) sl = n - 12;
                    memcpy(hw, rb + 12, sl); hw[sl] = 0;
                    printf("  got game HIT: eid=%u dam=%.1f pen=%.1f weapon=%s\n", he, hd, hp2, hw); fflush(stdout);
                } else if (n >= 12 && rb[0] == MSG_EADD && hit_client){
                    /* hit-test client: acquire the enemy NEAREST the game player, then LOCK ON --
                       switching targets on stale staggered re-ADD positions sprayed damage over
                       enemies the player wasn't even looking at (run-1 lesson). The lock breaks
                       only on kill (EREM below) or a much closer candidate (<300px). */
                    unsigned short id2; float ex2, ey2;
                    memcpy(&id2, rb + 1, 2); memcpy(&ex2, rb + 3, 4); memcpy(&ey2, rb + 7, 4);
                    if (have_anchor){
                        float ddx = ex2 - anchor_x, ddy = ey2 - anchor_y;
                        float d2 = ddx * ddx + ddy * ddy;
                        static float hc_best = 1e30f;
                        if (id2 == hc_eid) hc_best = d2;   /* refresh tracked distance */
                        else if (!hc_have || (hc_best > 90000.0f && d2 < hc_best) || d2 < 90000.0f){
                            if (!hc_have || d2 < hc_best){
                                hc_eid = id2; hc_have = 1; hc_best = d2;
                                printf("  hitclient: LOCKED eid=%u (d=%.0fpx from player)\n", hc_eid, (float)sqrt(d2)); fflush(stdout);
                            }
                        }
                    }
                } else if (n >= 3 && rb[0] == 8 && hit_client){   /* MSG_EREM: our target died */
                    unsigned short rid; memcpy(&rid, rb + 1, 2);
                    if (rid == hc_eid){
                        printf("  >> KILL CONFIRMED eid=%u (EREM received) -- reacquiring\n", rid);
                        fflush(stdout);
                        hc_have = 0; hc_eid = 0;
                    }
                } else if (n >= 12 && rb[0] == MSG_CCORPSE){
                    /* the game-as-HOST broadcast a rolled corpse chest (increment-2 host path) */
                    unsigned short cid; float cx, cy; int sl = rb[11];
                    char pk[256];
                    memcpy(&cid, rb + 1, 2); memcpy(&cx, rb + 3, 4); memcpy(&cy, rb + 7, 4);
                    if (sl > 250) sl = 250; if (12 + sl > n) sl = n - 12;
                    memcpy(pk, rb + 12, sl); pk[sl] = 0;
                    printf("  got game CHEST_CORPSE: cid=%u x=%.1f y=%.1f \"%s\"\n", cid, cx, cy, pk);
                    fflush(stdout);
                }
                n = zsc_recv(s, rb, sizeof(rb), &from, &ch);
            }
        }

        /* send our impersonated remote player ~20x/sec, orbiting the anchor so it moves */
        if (connected && now - last_send > 50){
            last_send = now;
            unsigned char sb[64];
            float t   = (float)((now - start) % 4000) / 4000.0f * 6.2831853f;  /* 4s per orbit */
            float ox  = have_anchor ? anchor_x : 0.0f;
            float oy  = have_anchor ? anchor_y : 0.0f;
            float px  = ox + radius * (float)cos(t);
            float py  = oy + radius * (float)sin(t);
            float dir = fmodf(t * 57.29578f + 90.0f, 360.0f);   /* face along the orbit */
            /* fake but plausible vitals so the health bar visibly moves:
               hp sweeps 25..100 every 8s, radiation ramps 0..80, bleed toggles */
            float phase   = (float)((now - start) % 8000) / 8000.0f;          /* 0..1 over 8s */
            float hp      = 25.0f + 75.0f * (0.5f + 0.5f * (float)cos(phase * 6.2831853f));
            float hp_max  = 100.0f;
            float stamina = 50.0f + 50.0f * (float)sin(t);
            float rad     = 80.0f * phase;
            float bleed   = (phase > 0.5f) ? 1.0f : 0.0f;
            /* face the horizontal direction of travel: d/dt(cos t) = -sin t, so moving right when
               sin t < 0 -> face +1, else -1. Makes the orbiting puppet look natural. */
            float face    = (sin(t) < 0.0f) ? 1.0f : -1.0f;
            unsigned char my_idx = (unsigned char)zsc_local_id(s);
            int len = pack_xform(sb, my_idx, px, py, dir, hp, hp_max, stamina, rad, bleed, face);
            zsc_send(s, 0, ZSC_CH_UNRELIABLE, sb, len);
            sends++;
        }

        /* one-shot: ~3s after the game joins, send the host raid descriptor (reliable) so the game
           client latches it and redirects into the seeded raid. Sent once; the game's _ready latch
           defers the actual room change until it's in the hub, so early sends are safe. */
        if (raid_enabled && connected && !sent_raid && connect_time && now - connect_time > 3000){
            sent_raid = 1;
            unsigned char rb2[16];
            int rl = pack_raid(rb2, raid_area, 0, raid_seed, raid_qflags, raid_hour);   /* from 0; area/qflags/hour configurable */
            zsc_send(s, 0, ZSC_CH_RELIABLE, rb2, rl);
            /* announce our presence in the raid area -- with presence-gated puppet visibility, the
               orbiting puppet would otherwise be hidden (defaults to 255 = hub). */
            int pl = pack_parea(rb2, 0, raid_area);
            zsc_send(s, 0, ZSC_CH_RELIABLE, rb2, pl);
            printf("  >> sent MSG_RAID_START area=%u from=0 seed=%u qflags=%u hour=%u (+PAREA) \n", raid_area, raid_seed, raid_qflags, raid_hour);
            fflush(stdout);
        }

        /* incap downtest: knock the game player down 40s into the raid */
        if (raid_enabled && game_in_raid_time && !dt_pdmg_sent && now - game_in_raid_time > 40000){
            dt_pdmg_sent = 1;
            unsigned char db2[16];
            zsc_send(s, 0, ZSC_CH_RELIABLE, db2, pack_pdmg(db2, 1, 0, 500.0f, 100.0f));
            printf("  >> DOWNTEST: sent 500dmg PDMG (game should go DOWN, not die)\n"); fflush(stdout);
        }
        if (dt_revive_at && now >= dt_revive_at){
            dt_revive_at = 0;
            unsigned char db3[4];
            zsc_send(s, 0, ZSC_CH_RELIABLE, db3, pack_down(db3, 1));
            printf("  >> DOWNTEST: sent REVIVE\n"); fflush(stdout);
        }

        /* kill-credit test (host raid mode): ~20s after the game reaches the raid area,
           send ONE synthetic MSG_KILL (killer=0 = "host"). The game (as client) should log
           KILL RECV and bump its loner kill stat / any matching kill-quest counter. */
        static int sent_kill_test = 0;
        if (raid_enabled && game_in_raid_time && !sent_kill_test && now - game_in_raid_time > 20000){
            sent_kill_test = 1;
            unsigned char kb2[280];
            char kpay[128];
            sprintf(kpay, "bandit_rookie|obj_loner_enemy|%u|", raid_area);
            zsc_send(s, 0, ZSC_CH_RELIABLE, kb2, pack_kill(kb2, 0, kpay));
            printf("  >> KILL TEST: sent synthetic kill \"%s\"\n", kpay); fflush(stdout);
        }

        /* hub-trade echo: deferred replies armed by the MSG_TRADE recv handler above */
        if (tr_accept_at && now >= tr_accept_at){
            tr_accept_at = 0;
            unsigned char tb[8];
            zsc_send(s, 0, ZSC_CH_RELIABLE, tb, pack_trade(tb, 1, 0));
            printf("  >> TRADE: sent ACCEPT\n"); fflush(stdout);
        }
        if (tr_offer_at && now >= tr_offer_at && !tr_offer_sent){
            tr_offer_at = 0; tr_offer_sent = 1;
            /* conjure our offer next to the game player: hub CSPAWN (area 255, epoch 0),
               ODD cid = client mint namespace, then announce it as the trade offer */
            unsigned char cb[1100];
            float ox = have_anchor ? anchor_x + 40.0f : 300.0f;
            float oy = have_anchor ? anchor_y : 300.0f;
            const char* tjson = "{\"item\":\"roubles\",\"quantity\":250,\"x\":0,\"y\":0,"
                "\"rotation\":0,\"durability\":100,\"placement\":\"other inventory\","
                "\"seen\":true,\"created_from_player\":false}";
            int cl = pack_cspawn(cb, 901, ox, oy, 1, 255, 0);
            zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
            cl = pack_citem(cb, 901, 0, tjson);
            zsc_send(s, 0, ZSC_CH_RELIABLE, cb, cl);
            unsigned char tb[8];
            zsc_send(s, 0, ZSC_CH_RELIABLE, tb, pack_trade(tb, 2, 901));
            printf("  >> TRADE: conjured offer bag cid=901 (250 roubles) at %.0f,%.0f + announced\n", ox, oy); fflush(stdout);
        }
        if (tr_conf_at && now >= tr_conf_at){
            tr_conf_at = 0;
            tr_go_at = now + 700;
            unsigned char tb[8];
            zsc_send(s, 0, ZSC_CH_RELIABLE, tb, pack_trade(tb, 3, tr_ver_echo));
            printf("  >> TRADE: mirrored CONFIRM ver=%u\n", tr_ver_echo); fflush(stdout);
        }
        if (tr_go_at && now >= tr_go_at){
            tr_go_at = 0;
            unsigned char tb[8];
            zsc_send(s, 0, ZSC_CH_RELIABLE, tb, pack_trade(tb, 5, tr_ver_echo));
            printf("  >> TRADE: sent GO ver=%u (game-side swap executes now)\n", tr_ver_echo); fflush(stdout);
        }

        /* world-state test: ~1 Hz MSG_WORLD (night + emission buildup + weather scalars) and, once,
           the MSG_WEATHER string "rain_3". GM datetime 43101.9583333 = 2018-01-01 23:00. */
        if (world_test && connected && now - last_world > 1000){
            last_world = now;
            unsigned char wb[32];
            int wl = pack_world(wb, 43101.9583333, 1, 10, 100.0f, 23, 0, 0, 0.0f, 10.0f, raid_area);
            zsc_send(s, 0, ZSC_CH_UNRELIABLE, wb, wl);
            if (!sent_weather && connect_time && now - connect_time > 4000){
                sent_weather = 1;
                unsigned char qb[80];
                int ql = pack_weather(qb, "rain_3");
                zsc_send(s, 0, ZSC_CH_RELIABLE, qb, ql);
                printf("  >> sent MSG_WEATHER rain_3 (+ 1 Hz MSG_WORLD: 23:00, emission phase 10)\n");
                fflush(stdout);
            }
        }

        /* enemy test: reliable idempotent ADD every 2s + 10 Hz POS orbiting the game player's anchor.
           Aim points from the enemy toward the player, so the bandit visibly "watches" them. */
        if (enemy_test && connected && have_anchor){
            unsigned char nb[80];
            if (now - last_eadd > 2000){
                last_eadd = now;
                int nl = pack_eadd(nb, 1, anchor_x + 120.0f, anchor_y, "obj_loner_enemy");
                zsc_send(s, 0, ZSC_CH_RELIABLE, nb, nl);
                /* MSG_ESHOT: the bandit fires at the player every 2s -- muzzle flash, sound and
                   a 0-damage tracer should render from the orbiting puppet's own weapon.
                   [u8 21][u16 eid][f32 dir][f32 prec][u8 wlen][weapon] */
                {
                    float et2 = (float)((now - start) % 8000) / 8000.0f * 6.2831853f;
                    float ex2 = anchor_x + 120.0f * (float)cos(et2);
                    float ey2 = anchor_y + 120.0f * (float)sin(et2);
                    float ea2 = (float)(atan2(-(anchor_y - ey2), anchor_x - ex2) * 57.29578);
                    const char* ew = "ak_74u_1";
                    int wl3 = (int)strlen(ew);
                    nb[0] = 21;
                    unsigned short eid2 = 1; memcpy(nb + 1, &eid2, 2);
                    memcpy(nb + 3, &ea2, 4);
                    float ep2 = 2.0f; memcpy(nb + 7, &ep2, 4);
                    nb[11] = (unsigned char)wl3; memcpy(nb + 12, ew, wl3);
                    zsc_send(s, 0, ZSC_CH_UNRELIABLE, nb, 12 + wl3);
                    printf("  >> sent ESHOT eid=1 dir=%.1f (ak_74u_1)\n", ea2); fflush(stdout);
                }
            }
            if (now - last_epos > 100){
                last_epos = now;
                float et  = (float)((now - start) % 8000) / 8000.0f * 6.2831853f;   /* 8s orbit */
                float ex  = anchor_x + 120.0f * (float)cos(et);
                float ey  = anchor_y + 120.0f * (float)sin(et);
                float eax = (float)(atan2(-(anchor_y - ey), anchor_x - ex) * 57.29578);  /* GM angle: y up */
                int nl2 = pack_epos(nb, 1, ex, ey, eax);
                zsc_send(s, 0, ZSC_CH_UNRELIABLE, nb, nl2);
            }
        }

        /* chest test conjure is now triggered by the player's FIRST DROP (see the MSG_CITEM
           echo-complete branch above) -- a deliberate on-screen action, unlike the old
           stationary-timer heuristic that fired at the train stop and left the containers where
           the player had already walked away from. */

        /* hit-test client: every ~1.5s report a 20-damage AK hit against the last EADD'd enemy.
           The game (as HOST) should apply it authoritatively: flash, blood, hp loss, death. */
        if (hit_client && connected && hc_have && now - hc_last > 1000){
            hc_last = now;
            unsigned char hb[80];
            int hl = pack_hit(hb, hc_eid, 35.0f, 30.0f, "ak_74u_1");
            zsc_send(s, 0, ZSC_CH_RELIABLE, hb, hl);
            printf("  >> sent HIT eid=%u dam=35 pen=30 (ak_74u_1)\n", hc_eid); fflush(stdout);
        }

        /* gunfire test: once the game is in-raid with a live anchor, the orbiting puppet fires
           ~2/s aimed from its orbit position toward the player (GM angle: y is down -> negate dy). */
        if (gunfire_test && connected && have_anchor && game_in_raid_time && now - last_shot > 500){
            last_shot = now;
            unsigned char gb[12];
            float t  = (float)((now - start) % 4000) / 4000.0f * 6.2831853f;
            float px = anchor_x + radius * (float)cos(t);
            float py = anchor_y + radius * (float)sin(t);
            float gd = (float)(atan2(-(anchor_y - py), anchor_x - px) * 57.29578);
            int gl = pack_shot(gb, (unsigned char)zsc_local_id(s), gd, 1.5f);
            zsc_send(s, 0, ZSC_CH_UNRELIABLE, gb, gl);
        }

        /* leave test: ~45s after connect the "host" extracts -- PAREA flips to 255 (hub). The game
           should hide the orbiting puppet and toast "The host left the area". */
        if (leave_test && connected && !sent_leave && connect_time && now - connect_time > 45000){
            sent_leave = 1;
            unsigned char lb[4];
            int ll = pack_parea(lb, 0, 255);
            zsc_send(s, 0, ZSC_CH_RELIABLE, lb, ll);
            printf("  >> sent PAREA(0, 255) -- host 'extracted'; puppet should vanish + toast\n");
            fflush(stdout);
        }

        /* echo our (learned) armor/weapon ~once a second on the reliable channel so the game dresses
           the puppet in the same gear as the local player */
        if (connected && now - last_equip > 1000){
            last_equip = now;
            unsigned char eb[300];
            int el = pack_equip(eb, (unsigned char)zsc_local_id(s), echo_packed);
            zsc_send(s, 0, ZSC_CH_RELIABLE, eb, el);
        }
        /* echo weapon-detail (real ammo/mods) ~1/s so the puppet's shots resolve the player's own
           silencer/pellet count -- silence your gun and the orbiting puppet's fire goes quiet too */
        if (connected && echo_wdata[0] && now - last_wdata > 1000){
            last_wdata = now;
            unsigned char wb2[1100];
            int wl2 = pack_wdata(wb2, (unsigned char)zsc_local_id(s), echo_wdata);
            zsc_send(s, 0, ZSC_CH_RELIABLE, wb2, wl2);
        }

        if (connected && zsc_peer_count(s) < 1){
            printf("lost connection; retrying\n");
            connected = 0; have_anchor = 0; last_join = 0;
        }
        Sleep(10);
    }

    printf("done: connected=%d got_game_xform=%d sends=%lu (as idx %d)\n",
           connected, got_game_xform, sends, zsc_local_id(s));
    fflush(stdout);
    zsc_shutdown(s);
    zsc_destroy(s);
    return connected ? 0 : 2;
}
