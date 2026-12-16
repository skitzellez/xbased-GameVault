/*
 * xbased native core — the Chihiro games xbased knows (profiles.h).
 *
 * Their numbers, MAME's sets and media boards as MAME's Chihiro driver
 * lists them (the House of the Dead III and Crazy Taxi High Roller on the
 * first media board, Type 1, the rest on Type 3).
 */
#include "native/arcade/profiles.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const NcArcGame k_games[] = {
    {1, "The House of the Dead III", "hotd3", 1, NC_ARC_GUN, false, false},
    {2, "Crazy Taxi High Roller", "crtaxihr", 1, NC_ARC_DRIVE, false, false},
    {3, "Virtua Cop 3", "vcop3", 3, NC_ARC_GUN, false, false},
    {4, "OutRun 2", "outr2", 3, NC_ARC_DRIVE, false, false},
    {5, "Sega Golf Club Network Pro Tour", "sgolcnpt", 3, NC_ARC_GOLF, true, true},
    {6, "Sega Network Taisen Mahjong MJ2", "mj2", 3, NC_ARC_NONE, true, true},
    {7, "Ollie King", "ollie", 3, NC_ARC_BOARD, false, false},
    {8, "Wangan Midnight Maximum Tune", "wangmid", 3, NC_ARC_DRIVE, true, true},
    {9, "Wangan Midnight Maximum Tune", "wangmid", 3, NC_ARC_DRIVE, false, true},
    {10, "Sega Golf Club Network Pro Tour 2005", "scg05nt", 3, NC_ARC_GOLF, true, true},
    {11, "OutRun 2 Special Tours", "outr2st", 3, NC_ARC_DRIVE, true, false},
    {12, "Ghost Squad", "ghostsqu", 3, NC_ARC_GUN, false, true},
    {13, "Gundam Battle Operating Simulator", "gundamos", 3, NC_ARC_TWIN, true, true},
    {14, "OutRun 2 Special Tours", "outr2st", 3, NC_ARC_DRIVE, false, false},
    {15, "Wangan Midnight Maximum Tune 2", "wangmid2", 3, NC_ARC_DRIVE, true, true},
    {16, "Wangan Midnight Maximum Tune 2", "wangmid2", 3, NC_ARC_DRIVE, false, true},
    {17, "Sega Network Taisen Mahjong MJ3", "mj3", 3, NC_ARC_NONE, true, true},
    {18, "Sega Club Golf 2006 Next Tours", "scg06nt", 3, NC_ARC_GOLF, true, true},
    {19, "Sega Network Taisen Mahjong MJ3 Firmware Update", "mj3up", 3, NC_ARC_NONE, true, false},
    {21, "Sega Network Taisen Mahjong MJ3 Evolution", "mj3evo", 3, NC_ARC_NONE, true, true},
    {23, "Sega Network Taisen Mahjong MJ3 Evolution Firmware Update", "mj3evoup", 3, NC_ARC_NONE, true, false},
    {24, "Chihiro Firmware Update for Compact Flash Box", "ccfboxa", 3, NC_ARC_NONE, false, false},
};

/* An extracted game's boot.id names it by its own id, not its number */
static const struct {
    char id[5];
    uint16_t number;
} k_boot_ids[] = {
    {"SBFN", 1}, {"SBFY", 2}, {"SBFZ", 3}, {"SGBZ", 4}, {"GBZ", 4}, {"SBHF", 7}, {"SBHQ", 9},
    {"SBJE", 14}, {"SBHU", 12}, {"SBJK", 13}, {"SBKD", 16}, {"SBLF", 18},
};

uint32_t nc_arc_boot_version(const char *game_id, const char *name)
{
    const char *v = name ? strstr(name, "Ver.") : NULL;
    if (v && v[4] >= 'A' && v[4] <= 'Z' && (!v[5] || v[5] == ' ')) {
        return (uint32_t)(v[4] - 'A' + 1);
    }
    /* the number's ids before this one: its other releases' */
    uint32_t before = 0;
    for (size_t i = 0; game_id && i < sizeof(k_boot_ids) / sizeof(k_boot_ids[0]); i++) {
        if (!strcmp(k_boot_ids[i].id, game_id)) {
            for (size_t j = 0; j < i; j++) {
                before += k_boot_ids[j].number == k_boot_ids[i].number;
            }
            break;
        }
    }
    return before ? 26 + before : 0;
}

const NcArcGame *nc_arc_game_boot(const char *game_id)
{
    for (size_t i = 0; game_id && i < sizeof(k_boot_ids) / sizeof(k_boot_ids[0]); i++) {
        if (!strcmp(k_boot_ids[i].id, game_id)) {
            for (size_t g = 0; g < sizeof(k_games) / sizeof(k_games[0]); g++) {
                if (k_games[g].number == k_boot_ids[i].number) {
                    return &k_games[g];
                }
            }
        }
    }
    return NULL;
}

/* "GDX-0004A": 4 and 'A' */
static bool parse(const char *serial, unsigned *number, char *rev)
{
    if (!serial || strncmp(serial, "GDX-", 4)) {
        return false;
    }
    const char *p = serial + 4;
    unsigned n = 0;
    int digits = 0;
    while (isdigit((unsigned char)*p) && digits < 5) {
        n = n * 10 + (unsigned)(*p++ - '0');
        digits++;
    }
    if (digits < 4 || n > 0xFFFF) {
        return false;
    }
    *rev = isupper((unsigned char)*p) ? *p : 0;
    *number = n;
    return true;
}

const NcArcGame *nc_arc_game(const char *serial)
{
    unsigned n;
    char rev;
    if (!parse(serial, &n, &rev)) {
        return NULL;
    }
    for (size_t i = 0; i < sizeof(k_games) / sizeof(k_games[0]); i++) {
        if (k_games[i].number == n) {
            return &k_games[i];
        }
    }
    return NULL;
}

bool nc_arc_ids(const char *serial, uint32_t *title_id, uint32_t *version)
{
    unsigned n;
    char rev;
    if (!parse(serial, &n, &rev)) {
        return false;
    }
    *title_id = NC_ARC_TITLE_ID(n);
    *version = rev ? (uint32_t)(rev - 'A' + 1) : 0;
    return true;
}

void nc_arc_serial(uint32_t title_id, uint32_t version, char *out, int n)
{
    const char rev[2] = {version >= 1 && version <= 26 ? (char)('A' + version - 1) : 0, 0};
    snprintf(out, (size_t)n, "GDX-%04u%s", (unsigned)(title_id & 0xFFFF), rev);
}
