/*
 * xbased — GPU drivers of the user's own (Android): the Vulkan driver
 * packages installed in the app's private storage (android/: XbasedDrivers),
 * and the one a game runs with (gpu.driver=<its folder>, the global setting
 * or the game's), loaded with libadrenotools (third_party/adrenotools) in
 * place of the phone's. Adreno GPUs (Turnip, Qualcomm's own newer ones) and
 * Mali (Arm's from other phones, malisx2): the drivers people make for phones
 * are for those two.
 */
#ifndef NC_GPU_DRIVER_H
#define NC_GPU_DRIVER_H

#ifdef __ANDROID__
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char folder[96];    /* its folder's name: gpu.driver's value */
    char name[128];     /* as its package names it */
    char version[64];   /* the driver's version, or "" */
    char lib[128];      /* the driver's library, in the folder */
} GpuDriver;

/* the phone's GPU takes them: an Adreno (Qualcomm's KGSL device is there) or a Mali (Arm's) */
bool gpu_driver_supported(void);
/* the installed ones, by name (at most max); how many */
int gpu_driver_list(GpuDriver *out, int max);
/* the one installed in folder; false if none is */
bool gpu_driver_get(const char *folder, GpuDriver *d);
/* the label for menus: its name and version */
void gpu_driver_label(const GpuDriver *d, char *out, size_t n);

enum { GPU_INSTALL_OK, GPU_INSTALL_NOT_PACKAGE, GPU_INSTALL_NEEDS_API, GPU_INSTALL_FAILED };
/* the package (.zip) at path installed: GPU_INSTALL_OK and its folder, or why not */
int gpu_driver_install(const char *zip, char *folder, size_t n);
/* an installed one taken away */
bool gpu_driver_remove(const char *folder);

/* This run's driver (gpu.driver's value; NULL, "" or "system": the phone's):
 * Vulkan's entry point comes from it when the game's device is made, the
 * phone's when it can't load or gives no device (hle_vk_init). */
void gpu_driver_use(const char *folder);
#endif

#endif
