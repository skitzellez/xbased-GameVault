/*
 * xbased front end — a game's desktop shortcut (shortcut.h).
 *
 * The command it runs is the one front ends and Steam's non-Steam games
 * take too: xbased "<disc image>" boots the game without the dashboard.
 */
#include "native/app/ui/shortcut.h"

#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void sc_file_name(const char *title, const char *none, char *out, size_t n)
{
    size_t o = 0;
    for (const char *s = title; *s && o + 2 < n; s++) {
        const char c = *s;
        if (c == ':' && s[1] == ' ') {
            out[o++] = ' ';
            out[o++] = '-';
        } else {
            out[o++] = strchr("<>:\"/\\|?*", c) || (unsigned char)c < 32 ? ' ' : c;
        }
    }
    while (o && (out[o - 1] == ' ' || out[o - 1] == '.')) {
        o--;
    }
    out[o] = 0;
    if (!o) {
        snprintf(out, n, "%s", none);
    }
}

#if defined(XBASED_UWP)
/* the Xbox: no desktop to put one on (Settings hides the action) */
bool sc_make(const char *name, const char *game, const char *icon_png, const char *icon_ico, char *where,
             size_t n)
{
    (void)name;
    (void)game;
    (void)icon_png;
    (void)icon_ico;
    if (where && n) {
        where[0] = 0;
    }
    return false;
}

void sc_repair(void) {}

#elif defined(_WIN32)
#define COBJMACROS
#include <windows.h>
#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include "native/core/nc.h"

/* System.AppUserModel.PreventPinning on a game's shortcut. The shell takes
 * a shortcut to xbased.exe on the desktop for xbased itself: its name and
 * icon became every xbased window's on a taskbar that combines its buttons
 * (Windows 10's, StartAllBack's, Windows 11's set to), the last game's whose
 * shortcut was made (#600). A shortcut that can't be pinned is never taken
 * for the program it starts. */
static const PROPERTYKEY k_prevent_pinning = {
    {0x9F4C2855, 0x9F79, 0x4B39, {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}}, 9};
static const IID k_iid_store = {0x886d8eeb, 0x8cf2, 0x4446, {0x8d, 0x02, 0xcd, 0xba, 0x1d, 0xbd, 0xcf, 0x99}};

/* the mark set on the link (not saved yet); true if it was set now */
static bool prevent_pinning(IShellLinkW *sl)
{
    IPropertyStore *ps = NULL;
    if (FAILED(IShellLinkW_QueryInterface(sl, &k_iid_store, (void **)&ps))) {
        return false;
    }
    PROPVARIANT pv;
    PropVariantInit(&pv);
    const bool had = SUCCEEDED(IPropertyStore_GetValue(ps, &k_prevent_pinning, &pv)) && pv.vt == VT_BOOL &&
                     pv.boolVal;
    PropVariantClear(&pv);
    bool set = false;
    if (!had) {
        pv.vt = VT_BOOL;
        pv.boolVal = VARIANT_TRUE;
        set = SUCCEEDED(IPropertyStore_SetValue(ps, &k_prevent_pinning, &pv)) && SUCCEEDED(IPropertyStore_Commit(ps));
    }
    IPropertyStore_Release(ps);
    return set;
}

/* UTF-8 to UTF-16, with Windows' own path separators */
static void wide(const char *s, wchar_t *out, int n)
{
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n)) {
        out[0] = 0;
    }
    for (wchar_t *c = out; *c; c++) {
        *c = *c == L'/' ? L'\\' : *c;
    }
}

bool sc_make(const char *name, const char *game, const char *icon_png, const char *icon_ico, char *where,
             size_t n)
{
    (void)icon_png;
    wchar_t exe[MAX_PATH], dir[MAX_PATH], args[2100], gw[2048], icon[MAX_PATH], lnk[MAX_PATH + 300];
    if (!GetModuleFileNameW(NULL, exe, MAX_PATH)) {
        return false;
    }
    wcscpy(dir, exe);
    wchar_t *slash = wcsrchr(dir, L'\\');
    if (slash) {
        *slash = 0;
    }
    wide(game, gw, 2048);
    _snwprintf(args, 2100, L"\"%ls\"", gw);
    args[2099] = 0;
    PWSTR desk = NULL;
    if (FAILED(SHGetKnownFolderPath(&FOLDERID_Desktop, 0, NULL, &desk))) {
        return false;
    }
    char fname[300];
    sc_file_name(name, "xbased game", fname, sizeof(fname));
    wchar_t wname[300];
    wide(fname, wname, 300);
    _snwprintf(lnk, MAX_PATH + 300, L"%ls\\%ls.lnk", desk, wname);
    lnk[MAX_PATH + 299] = 0;
    CoTaskMemFree(desk);
    const HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IShellLinkW *sl = NULL;
    bool ok = SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl));
    if (ok) {
        IShellLinkW_SetPath(sl, exe);
        IShellLinkW_SetArguments(sl, args);
        IShellLinkW_SetWorkingDirectory(sl, dir);
        wchar_t desc[300];
        wide(name, desc, 300);
        IShellLinkW_SetDescription(sl, desc);
        if (icon_ico) {
            wide(icon_ico, icon, MAX_PATH);
            IShellLinkW_SetIconLocation(sl, icon, 0);
        } else {
            IShellLinkW_SetIconLocation(sl, exe, 0);
        }
        prevent_pinning(sl);
        IPersistFile *pf = NULL;
        ok = SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf));
        if (ok) {
            ok = SUCCEEDED(IPersistFile_Save(pf, lnk, TRUE));
            IPersistFile_Release(pf);
        }
        IShellLinkW_Release(sl);
    }
    if (SUCCEEDED(init)) {
        CoUninitialize();
    }
    if (ok && where) {
        WideCharToMultiByte(CP_UTF8, 0, lnk, -1, where, (int)n, NULL, NULL);
    }
    return ok;
}

static DWORD WINAPI repair_thread(void *arg)
{
    (void)arg;
    const HRESULT init = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    wchar_t exe[MAX_PATH], pat[MAX_PATH + 300], lnk[MAX_PATH + 300], target[MAX_PATH], args[2100];
    PWSTR desk = NULL;
    int marked = 0;
    if (GetModuleFileNameW(NULL, exe, MAX_PATH) && SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Desktop, 0, NULL, &desk))) {
        _snwprintf(pat, MAX_PATH + 300, L"%ls\\*.lnk", desk);
        pat[MAX_PATH + 299] = 0;
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW(pat, &fd);
        for (bool more = f != INVALID_HANDLE_VALUE; more; more = FindNextFileW(f, &fd)) {
            _snwprintf(lnk, MAX_PATH + 300, L"%ls\\%ls", desk, fd.cFileName);
            lnk[MAX_PATH + 299] = 0;
            IShellLinkW *sl = NULL;
            IPersistFile *pf = NULL;
            if (FAILED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl))) {
                break;
            }
            /* this xbased.exe with a quoted game's file: one sc_make made */
            if (SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf)) &&
                SUCCEEDED(IPersistFile_Load(pf, lnk, STGM_READWRITE)) &&
                SUCCEEDED(IShellLinkW_GetPath(sl, target, MAX_PATH, NULL, SLGP_RAWPATH)) && !_wcsicmp(target, exe) &&
                SUCCEEDED(IShellLinkW_GetArguments(sl, args, 2100)) && args[0] == L'"' && prevent_pinning(sl) &&
                SUCCEEDED(IPersistFile_Save(pf, lnk, TRUE))) {
                marked++;
            }
            if (pf) {
                IPersistFile_Release(pf);
            }
            IShellLinkW_Release(sl);
        }
        if (f != INVALID_HANDLE_VALUE) {
            FindClose(f);
        }
    }
    CoTaskMemFree(desk);
    if (SUCCEEDED(init)) {
        CoUninitialize();
    }
    if (marked) {
        nc_log("xbased-app", "%d game shortcut(s) on the desktop marked as no longer xbased's own (#600)", marked);
    }
    return 0;
}

void sc_repair(void)
{
    HANDLE t = CreateThread(NULL, 0, repair_thread, NULL, 0, NULL);
    if (t) {
        CloseHandle(t);
    }
}

#else
#include <sys/stat.h>
#include <unistd.h>

/* a desktop entry's Exec argument, quoted: ", `, $ and \ escaped */
static void exec_arg(const char *s, char *out, size_t n)
{
    size_t o = 0;
    out[o++] = '"';
    for (; *s && o + 4 < n; s++) {
        if (strchr("\"`$\\", *s)) {
            out[o++] = '\\';
        }
        out[o++] = *s;
    }
    out[o++] = '"';
    out[o] = 0;
}

static bool write_entry(const char *path, const char *name, const char *exe, const char *game, const char *icon)
{
    char qe[1200], qg[2200];
    exec_arg(exe, qe, sizeof(qe));
    exec_arg(game, qg, sizeof(qg));
    FILE *f = fopen(path, "w");
    if (!f) {
        return false;
    }
    fprintf(f, "[Desktop Entry]\nType=Application\nName=%s\nComment=Play it in xbased\nExec=%s %s\nIcon=%s\n"
               "Terminal=false\nCategories=Game;Emulator;\n",
            name, qe, qg, icon && *icon ? icon : "xbased");
    fclose(f);
    chmod(path, 0755);
    return true;
}

bool sc_make(const char *name, const char *game, const char *icon_png, const char *icon_ico, char *where,
             size_t n)
{
    (void)icon_ico;
    char exe[1024];
    const char *ai = getenv("APPIMAGE");     /* the AppImage, not its mounted copy */
    if (ai && *ai) {
        snprintf(exe, sizeof(exe), "%s", ai);
    } else {
        const ssize_t k = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (k <= 0) {
            return false;
        }
        exe[k] = 0;
    }
    const char *home = getenv("HOME");
    if (!home) {
        return false;
    }
    char desk[1024] = "";
    FILE *p = popen("xdg-user-dir DESKTOP 2>/dev/null", "r");
    if (p) {
        if (fgets(desk, sizeof(desk), p)) {
            desk[strcspn(desk, "\r\n")] = 0;
        }
        pclose(p);
    }
    if (!desk[0]) {
        snprintf(desk, sizeof(desk), "%s/Desktop", home);
    }
    char fname[300], path[1400], apps[1400];
    sc_file_name(name, "xbased game", fname, sizeof(fname));
    snprintf(path, sizeof(path), "%s/%s.desktop", desk, fname);
    mkdir(desk, 0755);
    const bool ok = write_entry(path, name, exe, game, icon_png);
    /* and in the applications menu */
    snprintf(apps, sizeof(apps), "%s/.local/share/applications", home);
    mkdir(apps, 0755);
    char made[1400];
    snprintf(made, sizeof(made), "%s/xbased-%s.desktop", apps, fname);
    for (char *c = made + strlen(apps) + 1; *c; c++) {
        *c = *c == ' ' ? '-' : *c;
    }
    write_entry(made, name, exe, game, icon_png);
    if (ok && where) {
        snprintf(where, n, "%s", path);
    }
    return ok;
}

void sc_repair(void) {}
#endif
