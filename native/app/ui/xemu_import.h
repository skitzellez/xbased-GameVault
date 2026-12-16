/*
 * xbased front end — xemu's saves brought in (xemu_import.c): the games'
 * saves (E:\UDATA, E:\TDATA) copied out of xemu's hard disk image into the
 * console's hard disk folder, and re-signed for xbased with the keys of the
 * user's own xemu files (its BIOS, MCPX boot ROM and EEPROM, as xemu.toml
 * names them). Copied without that, a game finds the saves damaged: xemu's
 * console signs them with its keys, xbased's kernel with its own.
 */
#ifndef NATIVE_APP_UI_XEMU_IMPORT_H
#define NATIVE_APP_UI_XEMU_IMPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct XiReport {
    bool ok;
    char error[512];        /* !ok: why */
    int titles, files;      /* copied */
    int resigned;           /* signatures replaced */
    int unsigned_files;     /* files whose signature wasn't found (left as they were) */
    int no_key;             /* titles whose game isn't in the library (left as they were) */
    bool no_cert;           /* no BIOS key: only the console-locked part could change */
    char key_why[400];      /* no_cert: why (its boot ROM or BIOS) */
    bool folder;            /* from a folder (xi_start_folder), not xemu's disk */
    bool content;           /* downloads and title updates (xi_start_content) */
    bool mu, mu_out;        /* a memory unit's image brought in (xi_start_mu_import), made (_export) */
    bool no_keys;           /* no xemu settings or EEPROM: the signatures left as they were */
    bool erased;            /* an image never formatted brought in: the unit erased, the image made of it */
    char path[1100];        /* the image made */
} XiReport;

/* xemu's settings file where xemu keeps it, into out; false: not there. */
bool xi_find_toml(char *out, size_t n);

/* The import, on a thread of its own: from the xemu.toml at toml into the
 * hard disk folder hdd (its Partition1 the E: drive). */
void xi_start(const char *toml, const char *hdd);
bool xi_running(void);
/* xbased for Game Vault: xi_start for one title only (title_id), its key taken from the disc being started
 * (disc, which needn't be in the library) */
void xi_start_title(const char *toml, const char *hdd, uint32_t title_id, const char *disc);
/* the same for several titles: a disc's games (xi_disc_titles: every XBE's on it, a 2-in-1 disc's games beside its
 * menu; up to max, the count) */
void xi_start_titles(const char *toml, const char *hdd, const uint32_t *ids, int n, const char *disc);
int xi_disc_titles(const char *disc, uint32_t *ids, int max);
/* Saves copied from an Xbox or xemu into a folder (its UDATA / TDATA, or
 * title folders), copied in and re-signed with the keys of xemu's files
 * (toml) and, for saves locked to another console, that console's
 * eeprom.bin in the folder. The outcome as xi_take_report's. */
void xi_start_folder(const char *folder, const char *toml, const char *hdd);
/* Downloads and title updates from a folder (E:\TDATA, a title's folder in
 * it or its $c / $u, one download's folder) copied into hdd's
 * Partition1/TDATA and signed for this console; the outcome as
 * xi_take_report's (content set). */
void xi_start_content(const char *folder, const char *hdd);
/* A memory unit's image (#533): img (xemu's xmu.img: 8 MB of FATX, raw or
 * qcow2) brought into the memory unit's folder, hdd's ../mu, what it held
 * replaced; or that folder made into one at img. The saves re-signed with
 * the keys of the xemu.toml at toml when it names them (into this
 * console's on the way in, into xemu's on the way out). The outcome as
 * xi_take_report's (mu set; files: the blocks used of an image made). */
void xi_start_mu_import(const char *img, const char *toml, const char *hdd);
void xi_start_mu_export(const char *img, const char *toml, const char *hdd);
/* The image so brought in or made stays the unit's (#583): its path into
 * img when there is one. */
bool xi_mu_linked(const char *hdd, char *img, size_t n);
void xi_mu_unlink(const char *hdd);
/* The linked image and the unit made the same again, at once: the unit's
 * changes written to the image, or the image's brought in (the newer when
 * both changed). True when either was copied (its outcome in out). Not
 * while a game runs. */
bool xi_mu_sync(const char *toml, const char *hdd, XiReport *out);
/* The last import's outcome, once (true when there was one to take). */
bool xi_take_report(XiReport *out);

/* Downloaded content and title updates copied in by hand for a title (any
 * ContentMeta.xbx under hdd's Partition1/TDATA/<title id>, its $c and $u
 * folders) signed for this console, as a game started from the dashboard
 * would find them: signed for another console (or by a tool with another
 * key), a game called them damaged. Returns how many were re-signed. */
int xi_resign_downloads(const char *hdd, uint32_t title_id);

/* xbased for Game Vault: the console made xemu's console (its EEPROM, its Xbox Live accounts, retail title keys) and
 * this disc's games' saves made here before moved to those keys, as Game Vault starts a game (xemu_import.c).
 * toml: Game Vault's xbased-xemu.toml (NULL / "": the retail title keys alone). */
void xi_gv_prepare(const char *toml, const char *hdd, const uint32_t *ids, int n, const char *disc);
/* the Xbox Live network for this run (Game Vault's xnet=): 1 Insignia, 2 XB Online; its accounts put on the disk.
 * False (why says it): left as it is */
bool xi_gv_xnet(const char *toml, const char *hdd, int want, const char **why);
/* the hard disk folder's console signs as a retail one (xi_gv_prepare ran on it) */
bool xi_gv_keys_on(const char *hdd);
/* the retail certificate key, from the OXOS BIOS in the package */
bool xi_gv_cert_key(uint8_t key[16]);

#endif
