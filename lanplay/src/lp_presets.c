/*
 * Public lan-play servers the overlay offers under "Pick a public server".
 * They are only a pick list: choosing one copies it into the user's own
 * server list. Sources (all unverified, community run, may go offline):
 *   - github.com/GreatWizard/lan-play-status data/servers.json (2026-07)
 *   - nswiki.cn/switch1/tools/lanplay (2026-06)
 *   - carlzeng.com lan-play guide (2024-07)
 * The overlay pings every entry, so dead ones are easy to spot.
 * SPDX-License-Identifier: GPL-2.0-only
 */
#include "lanplay/lp_presets.h"
#include <string.h>

const lp_preset_t lp_presets[] = {
    /* Taiwan */
    { "calvin991",          "Taiwan", "calvin991.ddns.net",          11451, "" },
    { "switchlanplay-tw",   "Taiwan", "switchlanplay-tw.ddns.net",   11451, "" },
    { "cpalm",              "Taiwan", "lanplay.cpalm.org",           11451, "" },
    { "cpalm 1",            "Taiwan", "lp1.cpalm.org",               11451, "" },
    { "cpalm 2",            "Taiwan", "lp2.cpalm.org",               11456, "" },
    /* Hong Kong */
    { "tgceo MH Rise 1",    "Hong Kong", "tgceo.cn",                    11451, "Monster Hunter Rise" },
    { "tgceo MH Rise 2",    "Hong Kong", "tgceo.cn",                    11452, "Monster Hunter Rise" },
    { "tgceo Splatoon 2",   "Hong Kong", "tgceo.cn",                    11458, "Splatoon 2" },
    { "tgceo MK8 Deluxe",   "Hong Kong", "tgceo.cn",                    11460, "Mario Kart 8 Deluxe" },
    { "z5z",                "Hong Kong", "switch.z5z.info",             11451, "" },
    /* Japan */
    { "346lab",             "Japan", "ldn.346lab.org",              11451, "" },
    /* Mainland China (mostly privately hosted) */
    { "f-ever",             "China", "lanplay.f-ever.cn",           11451, "" },
    { "kyle666",            "China", "www.kyle666.top",             11451, "" },
    { "jaxlewis",           "China", "srv.jaxlewis.top",            11451, "" },
    { "wang54188",          "China", "wang54188.iask.in",           11451, "" },
    { "carlzeng",           "China", "switch.carlzeng.com",         11451, "" },
    { "verdandi",           "China", "lanplay.verdandi.icu",        11451, "" },
    { "ix.tc",              "China", "ns.ix.tc",                    11451, "" },
    { "asypost",            "China", "asypost.kmdns.net",           11452, "" },
    { "139.155.72.235",     "China", "139.155.72.235",              11451, "" },
    { "122.112.211.64",     "China", "122.112.211.64",              11451, "" },
    { "175.178.187.22",     "China", "175.178.187.22",              11451, "" },
    { "124.223.87.139",     "China", "124.223.87.139",              11451, "" },
    /* Southeast Asia / Oceania */
    { "joinsg",             "Singapore", "joinsg.net",                11453, "" },
    { "nplay.asia",         "Vietnam", "switch-la.nplay.asia",        11451, "" },
    { "0mn1b0x",            "Australia", "switch.0mn1b0x.com",          11453, "" },
    /* Europe / America */
    { "lan-play.com",       "France", "switch.lan-play.com",         11451, "" },
    { "frog-skins",         "USA", "frog-skins.com",              11451, "" },
    { "teknik",             "USA", "lan.teknik.app",              11451, "" },
};
const int lp_preset_count = (int)(sizeof(lp_presets) / sizeof(lp_presets[0]));

int lp_preset_find(const char *host, uint16_t port) {
    for (int i = 0; i < lp_preset_count; i++) {
        if (lp_presets[i].port == port && !strcmp(lp_presets[i].host, host)) return i;
    }
    return -1;
}
