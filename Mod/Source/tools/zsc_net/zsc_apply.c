/* zsc_apply.exe -- the update-apply helper.
 *
 * Spawned by zsc_net.dll the moment a release finishes downloading; waits for
 * the game process to exit, then applies the staged update:
 *   1. data.win  <- ZSCPATCH1 applied to the pristine base (data.win.zscbak,
 *      falling back to the live data.win when IT still hashes as the vanilla
 *      base -- a fresh install -- in which case the .zscbak is created first).
 *      Output is written to a temp file, sha256-verified against the hash
 *      embedded in the patch, and only then moved over data.win. A wrong base
 *      (game updated) aborts cleanly: nothing is touched.
 *   2. zsc_net.dll  <- copied into %LOCALAPPDATA%\ZERO_Sievert (retry loop:
 *      the dying game may hold the file for a moment).
 *   3. *.ui         <- copied into ZS_vanilla\ui, one-time .zscbak backups.
 * Everything is logged to <appdata>\zsc_update_result.txt.
 *
 * Usage: zsc_apply.exe <parent_pid> <staging_dir> <game_dir> <appdata_dir>
 * Compiled standalone (no CRT surprises): cl /O2 zsc_apply.c  (links bcrypt).
 */
#include <windows.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#pragma comment(lib, "bcrypt.lib")

static FILE* g_log = NULL;
static void logf_(const char* fmt, ...){
    va_list ap;
    if (!g_log) return;
    va_start(ap, fmt); vfprintf(g_log, fmt, ap); va_end(ap);
    fputc('\n', g_log); fflush(g_log);
}

static unsigned char* read_all(const char* path, uint64_t* out_len){
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart > 0x40000000LL){ CloseHandle(h); return NULL; }
    unsigned char* buf = (unsigned char*)malloc((size_t)sz.QuadPart);
    if (!buf){ CloseHandle(h); return NULL; }
    DWORD got = 0; uint64_t off = 0;
    while (off < (uint64_t)sz.QuadPart){
        DWORD want = (DWORD)((sz.QuadPart - off > 0x1000000) ? 0x1000000 : (sz.QuadPart - off));
        if (!ReadFile(h, buf + off, want, &got, NULL) || got == 0){ free(buf); CloseHandle(h); return NULL; }
        off += got;
    }
    CloseHandle(h);
    *out_len = (uint64_t)sz.QuadPart;
    return buf;
}

static int write_all(const char* path, const unsigned char* buf, uint64_t len){
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    uint64_t off = 0; DWORD put = 0;
    while (off < len){
        DWORD want = (DWORD)((len - off > 0x1000000) ? 0x1000000 : (len - off));
        if (!WriteFile(h, buf + off, want, &put, NULL)){ CloseHandle(h); return 0; }
        off += put;
    }
    CloseHandle(h);
    return 1;
}

static int sha256(const unsigned char* data, uint64_t len, unsigned char out[32]){
    BCRYPT_ALG_HANDLE alg = NULL; BCRYPT_HASH_HANDLE hh = NULL;
    int ok = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) return 0;
    if (BCryptCreateHash(alg, &hh, NULL, 0, NULL, 0, 0) == 0){
        uint64_t off = 0;
        int fail = 0;
        while (off < len){
            ULONG chunk = (ULONG)((len - off > 0x10000000) ? 0x10000000 : (len - off));
            if (BCryptHashData(hh, (PUCHAR)(data + off), chunk, 0) != 0){ fail = 1; break; }
            off += chunk;
        }
        if (!fail && BCryptFinishHash(hh, out, 32, 0) == 0) ok = 1;
        BCryptDestroyHash(hh);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}

/* ZSCPATCH1: see Mod/Source/tools/zscdiff/zscdiff.py (the generator) */
static int apply_patch(const char* base_path, const char* patch_path, const char* out_path){
    uint64_t vlen = 0, dlen = 0;
    unsigned char *v = read_all(base_path, &vlen);
    unsigned char *d = read_all(patch_path, &dlen);
    unsigned char sha[32];
    int rc = 0;
    if (!v || !d){ logf_("apply: read failed (base=%p patch=%p)", (void*)v, (void*)d); goto done; }
    if (dlen < 86 || memcmp(d, "ZSCPATCH1\x00", 10) != 0){ logf_("apply: bad magic"); goto done; }
    {
        uint32_t nops = *(uint32_t*)(d + 10);
        const unsigned char* vsha = d + 14;
        const unsigned char* psha = d + 46;
        uint64_t psize = *(uint64_t*)(d + 78);
        uint64_t pos = 86;
        uint64_t blob_off = 86 + (uint64_t)nops * 17;
        unsigned char* out;
        uint64_t written = 0;
        uint32_t i;
        if (!sha256(v, vlen, sha)){ logf_("apply: base hash failed"); goto done; }
        if (memcmp(sha, vsha, 32) != 0){ logf_("apply: WRONG BASE (game updated?) -- refusing"); goto done; }
        if (blob_off > dlen || psize > 0x40000000ULL){ logf_("apply: corrupt header"); goto done; }
        out = (unsigned char*)malloc((size_t)psize);
        if (!out){ logf_("apply: oom"); goto done; }
        for (i = 0; i < nops; i++){
            unsigned char kind = d[pos];
            uint64_t a = *(uint64_t*)(d + pos + 1);
            uint64_t ln = *(uint64_t*)(d + pos + 9);
            pos += 17;
            if (written + ln > psize){ logf_("apply: overflow op %u", i); free(out); goto done; }
            if (kind == 0){
                if (a + ln > vlen){ logf_("apply: base overrun op %u", i); free(out); goto done; }
                memcpy(out + written, v + a, (size_t)ln);
            } else {
                if (blob_off + a + ln > dlen){ logf_("apply: blob overrun op %u", i); free(out); goto done; }
                memcpy(out + written, d + blob_off + a, (size_t)ln);
            }
            written += ln;
        }
        if (written != psize){ logf_("apply: size mismatch %llu != %llu", written, psize); free(out); goto done; }
        if (!sha256(out, psize, sha) || memcmp(sha, psha, 32) != 0){ logf_("apply: OUTPUT hash mismatch"); free(out); goto done; }
        if (!write_all(out_path, out, psize)){ logf_("apply: write failed"); free(out); goto done; }
        free(out);
        rc = 1;
    }
done:
    free(v); free(d);
    return rc;
}

/* wait until PATH can be opened exclusively (nobody -- e.g. a freshly
   restarted game instance -- holds it). Review MAJOR: the helper only waited
   on the ORIGINAL pid; a quick restart held data.win/zsc_net.dll and the
   apply half-failed. Bounded: give up after `secs` and report. */
static int acquire_exclusive(const char* path, int secs){
    int i;
    for (i = 0; i < secs; i++){
        HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h != INVALID_HANDLE_VALUE){ CloseHandle(h); return 1; }
        if (GetLastError() == ERROR_FILE_NOT_FOUND) return 1;   /* nothing to collide with */
        Sleep(1000);
    }
    return 0;
}

static int copy_retry(const char* src, const char* dst, int tries){
    int i;
    for (i = 0; i < tries; i++){
        if (CopyFileA(src, dst, FALSE)) return 1;
        Sleep(1000);
    }
    return 0;
}

int main(int argc, char** argv){
    char logp[MAX_PATH], staging[MAX_PATH], game[MAX_PATH], appdata[MAX_PATH];
    char patchp[MAX_PATH], base[MAX_PATH], live[MAX_PATH], tmp[MAX_PATH], src[MAX_PATH], dst[MAX_PATH];
    unsigned long pid;
    WIN32_FIND_DATAA fd;
    HANDLE find;
    int ok_data = 0;
    if (argc < 5) return 2;
    pid = strtoul(argv[1], NULL, 10);
    strncpy(staging, argv[2], MAX_PATH - 1); staging[MAX_PATH-1] = 0;
    strncpy(game, argv[3], MAX_PATH - 1); game[MAX_PATH-1] = 0;
    strncpy(appdata, argv[4], MAX_PATH - 1); appdata[MAX_PATH-1] = 0;

    _snprintf(logp, MAX_PATH - 1, "%s\\zsc_update_result.txt", appdata);
    g_log = fopen(logp, "w");
    logf_("zsc_apply: pid=%lu staging=%s", pid, staging);

    /* single instance (review: two sessions' helpers racing on one staging dir) */
    CreateMutexA(NULL, TRUE, "zsc_apply_single");
    if (GetLastError() == ERROR_ALREADY_EXISTS){ logf_("another zsc_apply is running; exiting"); if (g_log) fclose(g_log); return 3; }

    /* 1. wait for the game to exit (already gone = proceed immediately) */
    if (pid){
        HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
        if (h){ logf_("waiting for game exit..."); WaitForSingleObject(h, INFINITE); CloseHandle(h); Sleep(1500); }
    }

    /* 2. data.win from the patch */
    _snprintf(patchp, MAX_PATH - 1, "%s\\zsc_patch.zscpatch", staging);
    _snprintf(base, MAX_PATH - 1, "%s\\data.win.zscbak", game);
    _snprintf(live, MAX_PATH - 1, "%s\\data.win", game);
    _snprintf(tmp, MAX_PATH - 1, "%s\\data.win.zscnew", game);
    if (GetFileAttributesA(patchp) != INVALID_FILE_ATTRIBUTES){
        /* a quickly-RESTARTED game instance holds data.win open: wait (up to 5 min)
           until we can take it exclusively before touching anything */
        if (!acquire_exclusive(live, 300)){
            logf_("data.win is held by a running game; giving up this round");
        } else if (GetFileAttributesA(base) == INVALID_FILE_ATTRIBUTES){
            /* no backup: if the live file IS vanilla, adopt it as the backup FIRST --
               (review: backing up after the swap meant a failed copy destroyed the
               user's only pristine base). Backup copy failure is FATAL here. */
            logf_("no zscbak; checking whether live data.win is the vanilla base");
            if (!CopyFileA(live, base, FALSE)){
                logf_("backup copy failed (err %lu) -- refusing to touch data.win", GetLastError());
            } else if (apply_patch(base, patchp, tmp)){
                logf_("live file was vanilla: adopted as data.win.zscbak");
                ok_data = 1;
            } else {
                DeleteFileA(base);   /* live was NOT vanilla: don't leave a bogus backup */
            }
        } else if (apply_patch(base, patchp, tmp)){
            ok_data = 1;
        }
        if (ok_data){
            if (MoveFileExA(tmp, live, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)){
                logf_("data.win updated OK");
            } else {
                logf_("data.win move failed (err %lu)", GetLastError());
                ok_data = 0;
            }
        } else {
            DeleteFileA(tmp);
            logf_("data.win NOT updated");
        }
    } else logf_("no data patch staged; skipping data.win");

    /* 3+4 run ONLY when data.win succeeded (review MAJOR: a partial apply left
       a new dll against old GML -- our exports change arg counts between
       versions, so a mixed install is a crash, not a degradation) */
    if (!ok_data){
        logf_("data.win failed -> dll/ui NOT touched (all-or-nothing)");
        if (g_log) fclose(g_log);
        return 1;
    }

    /* 3. the networking DLL (a restarted game may hold it; acquire first) */
    _snprintf(src, MAX_PATH - 1, "%s\\zsc_net.dll", staging);
    if (GetFileAttributesA(src) != INVALID_FILE_ATTRIBUTES){
        _snprintf(dst, MAX_PATH - 1, "%s\\zsc_net.dll", appdata);
        acquire_exclusive(dst, 120);
        logf_(copy_retry(src, dst, 20) ? "zsc_net.dll updated OK" : "zsc_net.dll COPY FAILED");
    }

    /* 4. ui files -> ZS_vanilla\ui with one-time backups */
    _snprintf(src, MAX_PATH - 1, "%s\\*.ui", staging);
    find = FindFirstFileA(src, &fd);
    if (find != INVALID_HANDLE_VALUE){
        do {
            char s2[MAX_PATH], d2[MAX_PATH], b2[MAX_PATH];
            _snprintf(s2, MAX_PATH - 1, "%s\\%s", staging, fd.cFileName);
            _snprintf(d2, MAX_PATH - 1, "%s\\ZS_vanilla\\ui\\%s", game, fd.cFileName);
            _snprintf(b2, MAX_PATH - 1, "%s.zscbak", d2);
            if (GetFileAttributesA(d2) != INVALID_FILE_ATTRIBUTES && GetFileAttributesA(b2) == INVALID_FILE_ATTRIBUTES)
                CopyFileA(d2, b2, FALSE);
            logf_(CopyFileA(s2, d2, FALSE) ? "ui %s OK" : "ui %s FAILED", fd.cFileName);
        } while (FindNextFileA(find, &fd));
        FindClose(find);
    }

    /* 5. purge the staging dir: stale assets from THIS release must not
       satisfy a FUTURE release's presence checks (review MAJOR) */
    _snprintf(src, MAX_PATH - 1, "%s\\*", staging);
    find = FindFirstFileA(src, &fd);
    if (find != INVALID_HANDLE_VALUE){
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)){
                char s3[MAX_PATH];
                _snprintf(s3, MAX_PATH - 1, "%s\\%s", staging, fd.cFileName);
                DeleteFileA(s3);
            }
        } while (FindNextFileA(find, &fd));
        FindClose(find);
    }

    /* install marker for the Catspeak bootstrap: "<tag>|<resulting data.win size>".
       The size is what makes a GAME update detectable -- Steam overwrites data.win,
       the size stops matching, and the bootstrap re-installs on the next launch. */
    if (ok_data){
        char mk[MAX_PATH];
        HANDLE mh;
        LARGE_INTEGER lsz;
        _snprintf(mk, MAX_PATH - 1, "%s\\zsc_installed.txt", appdata);
        mh = CreateFileA(live, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (mh != INVALID_HANDLE_VALUE && GetFileSizeEx(mh, &lsz)){
            FILE* mf = fopen(mk, "w");
            if (mf){
                fprintf(mf, "%s|%lld", (argc > 5 && argv[5]) ? argv[5] : "?", (long long)lsz.QuadPart);
                fclose(mf);
                logf_("install marker written (%s|%lld)", (argc > 5 && argv[5]) ? argv[5] : "?", (long long)lsz.QuadPart);
            }
        }
        if (mh != INVALID_HANDLE_VALUE) CloseHandle(mh);
    }

    logf_("done (data.win %s)", ok_data ? "updated" : "unchanged");
    if (g_log) fclose(g_log);
    return ok_data ? 0 : 1;
}
