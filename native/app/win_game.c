/* Windows takes xbased for a game (win_game.h). */
#include "native/app/win_game.h"

#if !defined(_WIN32) || defined(XBASED_UWP)
void xb_game_register(void) {}
#else
#include "native/core/nc.h"
#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>
#include <wincrypt.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

#define STORE L"System\\GameConfigStore"
#define MARK_KEY L"Software\\xbased"
#define MARK_VALUE L"GamePaths"

/* a REG_MULTI_SZ's strings, read whole (NULL: none, else free()) */
static wchar_t *multi_read(HKEY k, const wchar_t *value, DWORD *bytes)
{
    DWORD n = 0;
    if (RegGetValueW(k, NULL, value, RRF_RT_REG_MULTI_SZ, NULL, NULL, &n) || n < sizeof(wchar_t)) {
        return NULL;
    }
    wchar_t *s = calloc(1, n + 2 * sizeof(wchar_t));
    if (s && RegGetValueW(k, NULL, value, RRF_RT_REG_MULTI_SZ, NULL, s, &n)) {
        free(s);
        return NULL;
    }
    *bytes = n;
    return s;
}

static bool multi_has(const wchar_t *list, const wchar_t *s)
{
    for (const wchar_t *p = list; p && *p; p += wcslen(p) + 1) {
        if (!_wcsicmp(p, s)) {
            return true;
        }
    }
    return false;
}

static bool multi_add(HKEY k, const wchar_t *value, const wchar_t *s)
{
    DWORD had = 0;
    wchar_t *old = multi_read(k, value, &had);
    size_t used = 0;
    for (const wchar_t *p = old; p && *p; p += wcslen(p) + 1) {
        used = (size_t)(p - old) + wcslen(p) + 1;
    }
    const size_t len = wcslen(s) + 1;
    wchar_t *all = calloc(used + len + 1, sizeof(wchar_t));
    if (!all) {
        free(old);
        return false;
    }
    if (used) {
        memcpy(all, old, used * sizeof(wchar_t));
    }
    memcpy(all + used, s, len * sizeof(wchar_t));
    const bool ok = !RegSetValueExW(k, value, 0, REG_MULTI_SZ, (const BYTE *)all,
                                    (DWORD)((used + len + 1) * sizeof(wchar_t)));
    free(all);
    free(old);
    return ok;
}

/* the list has this executable already (Game Bar's choice, Windows' own) */
static bool listed(const wchar_t *exe)
{
    HKEY ch;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, STORE L"\\Children", 0, KEY_READ, &ch)) {
        return false;
    }
    bool found = false;
    wchar_t name[64], path[1024];
    for (DWORD i = 0; !found; i++) {
        DWORD n = 64;
        if (RegEnumKeyExW(ch, i, name, &n, NULL, NULL, NULL, NULL)) {
            break;
        }
        DWORD pn = sizeof(path);
        found = !RegGetValueW(ch, name, L"MatchedExeFullPath", RRF_RT_REG_SZ, NULL, path, &pn) &&
                !_wcsicmp(path, exe);
    }
    RegCloseKey(ch);
    return found;
}

/* the list's group of an executable's name: the SHA-1 of its lower-case
 * name (UTF-16), in hex */
static bool name_hash(const wchar_t *name, wchar_t out[41])
{
    wchar_t low[MAX_PATH];
    const size_t n = wcslen(name);
    if (n >= MAX_PATH) {
        return false;
    }
    wcscpy(low, name);
    CharLowerBuffW(low, (DWORD)n);
    BCRYPT_ALG_HANDLE a;
    if (BCryptOpenAlgorithmProvider(&a, BCRYPT_SHA1_ALGORITHM, NULL, 0)) {
        return false;
    }
    UCHAR md[20];
    const bool ok = !BCryptHash(a, NULL, 0, (PUCHAR)low, (ULONG)(n * sizeof(wchar_t)), md, sizeof(md));
    BCryptCloseAlgorithmProvider(a, 0);
    for (int i = 0; ok && i < 20; i++) {
        swprintf(out + 2 * i, 3, L"%02x", md[i]);
    }
    return ok;
}

/* Game Bar's entry: the executable's path and folder, its name encrypted for
 * this machine (an entry encrypted for the user alone is passed over), and
 * the name's group pointing at it */
static bool list_add(const wchar_t *exe)
{
    const wchar_t *name = wcsrchr(exe, L'\\');
    if (!name || !name[1]) {
        return false;
    }
    name++;
    wchar_t dir[1024], hash[41], id[40], key[160];
    const size_t dn = (size_t)(name - 1 - exe);
    if (dn >= 1024 || !name_hash(name, hash)) {
        return false;
    }
    wmemcpy(dir, exe, dn);
    dir[dn] = 0;
    GUID g;
    if (FAILED(CoCreateGuid(&g))) {
        return false;
    }
    swprintf(id, 40, L"%08lx-%04hx-%04hx-%02x%02x-%02x%02x%02x%02x%02x%02x", g.Data1, g.Data2, g.Data3,
             g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    DATA_BLOB in = {(DWORD)(wcslen(name) * sizeof(wchar_t)), (BYTE *)name}, sealed = {0};
    if (!CryptProtectData(&in, L"", NULL, NULL, NULL, CRYPTPROTECT_LOCAL_MACHINE | CRYPTPROTECT_UI_FORBIDDEN,
                          &sealed)) {
        return false;
    }
    swprintf(key, 160, STORE L"\\Children\\%ls", id);
    HKEY k;
    bool ok = !RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_WRITE, NULL, &k, NULL);
    if (ok) {
        const DWORD type = 1, revision = 1, flags = 17;
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        const ULONGLONG at = ((ULONGLONG)now.dwHighDateTime << 32) | now.dwLowDateTime;
        ok = !RegSetValueExW(k, L"Type", 0, REG_DWORD, (const BYTE *)&type, sizeof(type)) &&
             !RegSetValueExW(k, L"Revision", 0, REG_DWORD, (const BYTE *)&revision, sizeof(revision)) &&
             !RegSetValueExW(k, L"Flags", 0, REG_DWORD, (const BYTE *)&flags, sizeof(flags)) &&
             !RegSetValueExW(k, L"Parent", 0, REG_BINARY, sealed.pbData, sealed.cbData) &&
             !RegSetValueExW(k, L"ExeParentDirectory", 0, REG_SZ, (const BYTE *)dir,
                             (DWORD)((wcslen(dir) + 1) * sizeof(wchar_t))) &&
             !RegSetValueExW(k, L"MatchedExeFullPath", 0, REG_SZ, (const BYTE *)exe,
                             (DWORD)((wcslen(exe) + 1) * sizeof(wchar_t))) &&
             !RegSetValueExW(k, L"LastAccessed", 0, REG_QWORD, (const BYTE *)&at, sizeof(at));
        RegCloseKey(k);
    }
    LocalFree(sealed.pbData);
    swprintf(key, 160, STORE L"\\Parents\\%ls", hash);
    if (ok && !RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &k, NULL)) {
        ok = multi_add(k, L"Children", id);
        RegCloseKey(k);
    } else {
        ok = false;
    }
    if (!ok) {
        swprintf(key, 160, STORE L"\\Children\\%ls", id);
        RegDeleteTreeW(HKEY_CURRENT_USER, key);
    }
    return ok;
}

void xb_game_register(void)
{
    wchar_t exe[1024];
    const DWORD n = GetModuleFileNameW(NULL, exe, 1024);
    if (!n || n >= 1024) {
        return;
    }
    HKEY mark;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, MARK_KEY, 0, NULL, 0, KEY_READ | KEY_WRITE, NULL, &mark, NULL)) {
        return;
    }
    DWORD bytes = 0;
    wchar_t *done = multi_read(mark, MARK_VALUE, &bytes);
    const bool seen = multi_has(done, exe);
    free(done);
    if (!seen) {
        bool ok = listed(exe);
        if (!ok && (ok = list_add(exe))) {
            nc_log("xbased-app", "xbased put in Windows' list of games (its Game Mode)");
        }
        if (ok) {
            multi_add(mark, MARK_VALUE, exe);
        }
    }
    RegCloseKey(mark);
}
#endif
