/*
 * xbased — GPU drivers of the user's own (Android, gpu_driver.h).
 */
#include "native/app/gpu_driver.h"

#ifdef __ANDROID__
#include "native/app/ui/config.h"
#include "native/compat/android/android_app.h"
#include "native/core/nc.h"
#include "native/hle/hle_native.h"

#ifdef __aarch64__
#include <adrenotools/driver.h>   /* (arm64 only: those phones are; x86-64 is the Android emulator's) */
#endif
#include <dirent.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* the drivers' folder (XbasedDrivers.root), a separator at its end */
static const char *drivers_dir(void)
{
    static char dir[1024];
    if (!dir[0]) {
        nc_android_string("xbasedDriversDir", dir, sizeof(dir));
    }
    return dir;
}

/* a name that stays in its folder: no separator, not starting with a dot */
static bool plain(const char *s)
{
    return s && s[0] && s[0] != '.' && !strchr(s, '/') && !strchr(s, '\\');
}

bool gpu_driver_supported(void)
{
#ifdef __aarch64__
    return access("/dev/kgsl-3d0", F_OK) == 0 || access("/dev/mali0", F_OK) == 0;
#else
    return false;
#endif
}

/* its xbased-driver.txt (key=value lines, XbasedDrivers.install) */
bool gpu_driver_get(const char *folder, GpuDriver *d)
{
    memset(d, 0, sizeof(*d));
    if (!plain(folder) || !drivers_dir()[0]) {
        return false;
    }
    snprintf(d->folder, sizeof(d->folder), "%s", folder);
    char path[1300];
    snprintf(path, sizeof(path), "%s%s/xbased-driver.txt", drivers_dir(), folder);
    FILE *f = fopen(path, "re");
    if (!f) {
        return false;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) {
            continue;
        }
        *eq = 0;
        const char *v = eq + 1;
        if (!strcmp(line, "name")) {
            snprintf(d->name, sizeof(d->name), "%s", v);
        } else if (!strcmp(line, "version")) {
            snprintf(d->version, sizeof(d->version), "%s", v);
        } else if (!strcmp(line, "lib")) {
            snprintf(d->lib, sizeof(d->lib), "%s", v);
        }
    }
    fclose(f);
    if (!plain(d->lib)) {
        return false;
    }
    snprintf(path, sizeof(path), "%s%s/%s", drivers_dir(), folder, d->lib);
    if (access(path, R_OK) != 0) {
        return false;
    }
    if (!d->name[0]) {
        snprintf(d->name, sizeof(d->name), "%s", folder);
    }
    return true;
}

static int by_name(const void *a, const void *b)
{
    return strcasecmp(((const GpuDriver *)a)->name, ((const GpuDriver *)b)->name);
}

int gpu_driver_list(GpuDriver *out, int max)
{
    DIR *dir = drivers_dir()[0] ? opendir(drivers_dir()) : NULL;
    if (!dir) {
        return 0;
    }
    int n = 0;
    struct dirent *e;
    while (n < max && (e = readdir(dir)) != NULL) {
        if (plain(e->d_name) && gpu_driver_get(e->d_name, &out[n])) {
            n++;
        }
    }
    closedir(dir);
    qsort(out, (size_t)n, sizeof(*out), by_name);
    return n;
}

void gpu_driver_label(const GpuDriver *d, char *out, size_t n)
{
    /* (a version the name already has isn't said twice) */
    if (d->version[0] && !strstr(d->name, d->version)) {
        snprintf(out, n, "%s %s", d->name, d->version);
    } else {
        snprintf(out, n, "%s", d->name);
    }
}

int gpu_driver_install(const char *zip, char *folder, size_t n)
{
    folder[0] = 0;
    char r[256];
    if (!nc_android_string_arg("installDriver", zip, r, sizeof(r))) {
        return GPU_INSTALL_FAILED;
    }
    nc_log("xbased-app", "GPU driver from %s: %s", zip, r);
    if (!strncmp(r, "ok ", 3)) {
        snprintf(folder, n, "%s", r + 3);
        return GPU_INSTALL_OK;
    }
    if (!strcmp(r, "err nozip") || !strcmp(r, "err nometa") || !strcmp(r, "err nolib")) {
        return GPU_INSTALL_NOT_PACKAGE;
    }
    if (!strncmp(r, "err api", 7)) {
        return GPU_INSTALL_NEEDS_API;
    }
    return GPU_INSTALL_FAILED;
}

bool gpu_driver_remove(const char *folder)
{
    const bool ok = plain(folder) && nc_android_bool_arg("uninstallDriver", folder);
    nc_log("xbased-app", "GPU driver %s removed: %s", folder ? folder : "", ok ? "yes" : "no");
    return ok;
}

/* the driver this run loads (gpu_driver_use) */
static struct {
    char dir[1200];     /* its folder, a separator at its end */
    char lib[128];
} g_use;

/* hle_vk_init's (nc_hle_set_vk_loader): the phone's Vulkan loader opened
 * again with the hooks that have it load this driver for the phone's */
#ifdef __aarch64__
static void *load(void)
{
    char hooks[1100];
    snprintf(hooks, sizeof(hooks), "%sgpuhooks/", cfg_exe_dir());
    char probe[1200];
    snprintf(probe, sizeof(probe), "%slibmain_hook.so", hooks);
    if (access(probe, R_OK) != 0) {
        nc_log("xbased-app", "GPU driver: no hooks in %s", hooks);
        return NULL;
    }
    void *lib = adrenotools_open_libvulkan(RTLD_NOW | RTLD_LOCAL, ADRENOTOOLS_DRIVER_CUSTOM, NULL, hooks,
                                           g_use.dir, g_use.lib, NULL, NULL);
    if (!lib) {
        const char *why = dlerror();
        nc_log("xbased-app", "GPU driver: %s%s didn't open (%s)", g_use.dir, g_use.lib, why ? why : "the linker's");
        return NULL;
    }
    void *gipa = dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) {
        nc_log("xbased-app", "GPU driver: no vkGetInstanceProcAddr");
    }
    return gipa;
}
#endif

void gpu_driver_use(const char *folder)
{
    if (!folder || !folder[0] || !strcmp(folder, "system")) {
        return;
    }
    GpuDriver d;
    if (!gpu_driver_supported()) {
        nc_log("xbased-app", "GPU driver %s: not an Adreno or Mali GPU, the phone's own", folder);
        return;
    }
    if (!gpu_driver_get(folder, &d)) {
        nc_log("xbased-app", "GPU driver %s: not installed, the phone's own", folder);
        return;
    }
    snprintf(g_use.dir, sizeof(g_use.dir), "%s%s/", drivers_dir(), d.folder);
    snprintf(g_use.lib, sizeof(g_use.lib), "%s", d.lib);
#ifdef __aarch64__
    char label[200];
    gpu_driver_label(&d, label, sizeof(label));
    nc_hle_set_vk_loader(load, label);
#endif
}
#endif
