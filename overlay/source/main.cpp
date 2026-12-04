/*
 * ldn_mitm-lanplay Tesla overlay
 *   - mode: off / same LAN / internet (lan-play)
 *   - lan-play server list (add / edit / delete / switch)
 *   - live status: connection, ping, players online, virtual IP
 *
 * Every change is written to sdmc:/config/ldn_mitm/lanplay.ini and applied
 * immediately through the ldn_mitm config service.
 *
 * SPDX-License-Identifier: GPL-2.0-only
 */
#define TESLA_INIT_IMPL
#include <tesla.hpp>
#include <map>
#include <vector>
#include "../../third_party/stb/stb_image.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <string>
#include <vector>
#include <algorithm>
#include <unordered_map>
#include <sys/stat.h>
#include "ldn.h"

extern "C" {
#include "lanplay/lp_config.h"
#include "lanplay/lp_presets.h"
}

namespace {

    constexpr const char *ConfigPath = "sdmc:" LP_CONFIG_PATH;

    Service              g_ldnSrv;
    LdnMitmConfigService g_ldnConfig;
    bool                 g_serviceOk = false;
    bool                 g_lanplayOk = false;   /* sysmodule supports the lan-play commands */
    char                 g_version[32] = "";
    lp_status_t          g_status;
    lp_config_t          g_cfg;
    std::string          g_toast;
    u64                  g_toastUntil = 0;

    /* Public server pick list probe */
    lp_probe_result_t    g_pubProbe[LP_PROBE_MAX];
    bool                 g_pubProbeValid = false;
    bool                 g_pubProbeRequested = false;

    /* Server probe results, one per saved server */
    lp_probe_result_t    g_probe[LP_PROBE_MAX];
    int                  g_probeCount = 0;
    bool                 g_probeValid = false;
    bool                 g_probeRequested = false;

    /* Room browser */
    lp_room_t            g_rooms[LP_ROOM_MAX];
    u32                  g_roomCount = 0;
    Result               g_roomResult = 0;
    bool                 g_roomScanRequested = false;
    bool                 g_nsOk = false;

    /* Deferred navigation: tsl::goBack() is only called from Gui::update(),
     * never from inside a click handler of the Gui being destroyed. */
    int g_pendingBack = 0;

    u64 NowMs() {
        return armTicksToNs(armGetSystemTick()) / 1000000ULL;
    }

    void Toast(const std::string &s) {
        g_toast = s;
        g_toastUntil = NowMs() + 2500;
    }

    /* ------------------------------------------------------------------ config */

    bool g_cfgLoaded = false;
    u32  g_ipcWorstUs = 0;
    bool g_logging = false;    /* debug log on: also show panel timing */     /* slowest status call in the last second (debug line) */
    void EnsureLdn();
    constexpr const char ConfigTmpPath[] = "sdmc:" LP_CONFIG_PATH ".tmp";

    bool ReadConfigFrom(const char *path, lp_config_t *cfg) {
        FILE *f = fopen(path, "rb");
        if (f == nullptr) {
            return false;
        }
        static char buf[16384];
        size_t n = fread(buf, 1, sizeof(buf), f);
        fclose(f);
        if (n == 0) {
            return false;
        }
        lp_config_parse(cfg, buf, n);
        return true;
    }

    void LoadConfig() {
        if (g_cfgLoaded) {
            return;            /* in game the SD card is busy: never re-read it on navigation */
        }
        g_cfgLoaded = true;
        /* the .tmp copy is the newest one if a save was cut off before the rename */
        if (!ReadConfigFrom(ConfigPath, &g_cfg) && !ReadConfigFrom(ConfigTmpPath, &g_cfg)) {
            lp_config_default(&g_cfg);
        }
    }

    bool SaveConfig() {
        static char buf[16384];
        /* The sysmodule may have changed the virtual IP (conflict on the server): keep its value. */
        EnsureLdn();
        if (g_lanplayOk) {
            lp_status_t st;
            if (R_SUCCEEDED(ldnMitmGetLanPlayStatus(&g_ldnConfig, &st)) && lp_ip_is_valid_virtual(st.virt_ip)) {
                g_cfg.virt_ip = st.virt_ip;
            }
        }
        size_t n = lp_config_format(&g_cfg, buf, sizeof(buf));
        if (n == 0) {
            return false;
        }
        mkdir("sdmc:/config", 0777);
        mkdir("sdmc:/config/ldn_mitm", 0777);
        /* write a temporary file first: a failure half way never loses the old settings */
        FILE *f = fopen(ConfigTmpPath, "wb");
        if (f == nullptr) {
            return false;
        }
        bool ok = fwrite(buf, 1, n, f) == n;
        ok = (fclose(f) == 0) && ok;
        if (!ok) {
            remove(ConfigTmpPath);
            return false;
        }
        remove(ConfigPath);
        return rename(ConfigTmpPath, ConfigPath) == 0;
    }

    void RefreshStatus() {
        EnsureLdn();
        if (!g_lanplayOk) {
            return;
        }
        lp_status_t st;
        const u64 t0 = armGetSystemTick();
        if (R_SUCCEEDED(ldnMitmGetLanPlayStatus(&g_ldnConfig, &st))) {
            g_status = st;
        }
        g_ipcWorstUs = static_cast<u32>(armTicksToNs(armGetSystemTick() - t0) / 1000);
    }

    /* The games' bsd:u mitm is only set up at boot, for mode=internet: switching
     * to or from internet needs a reboot for that part. */
    bool NeedsReboot() {
        return g_lanplayOk && (g_cfg.mode == LP_MODE_INTERNET) != ((g_status.boot_flags & LP_BOOT_BSD_MITM) != 0);
    }

    /* Save + tell the sysmodule to reload (changes take effect immediately). */
    void Apply() {
        EnsureLdn();
        if (!SaveConfig()) {
            Toast("Cannot write the config file");
            return;
        }
        if (g_lanplayOk) {
            if (R_FAILED(ldnMitmReloadLanPlayConfig(&g_ldnConfig))) {
                Toast("ldn_mitm did not apply it");
                return;
            }
        } else if (g_serviceOk) {
            ldnMitmSetEnabled(&g_ldnConfig, g_cfg.mode != LP_MODE_OFF);
        }
        RefreshStatus();
        Toast(NeedsReboot() ? "Saved: reboot needed (bsd:u)" : "Saved and applied");
    }

    /* ------------------------------------------------------------------- text */

    const char *ModeText(u32 mode) {
        switch (mode) {
            case LP_MODE_OFF:      return "Off";
            case LP_MODE_INTERNET: return "Internet";
            default:               return "Same Wi-Fi";
        }
    }

    const char *StateText(u32 state, tsl::Color *color) {
        const tsl::Color ok(0x0, 0xF, 0x8, 0xF), warn(0xF, 0xC, 0x0, 0xF), bad(0xF, 0x5, 0x5, 0xF), dim(0xA, 0xA, 0xA, 0xF);
        switch (state) {
            case LP_STATE_CONNECTED:        *color = ok;   return "Connected";
            case LP_STATE_RESOLVING:        *color = warn; return "Looking up server address…";
            case LP_STATE_CONNECTING:       *color = warn; return "Connecting…";
            case LP_STATE_RESOLVE_FAILED:   *color = bad;  return "Server not found (wrong address or offline)";
            case LP_STATE_NO_RESPONSE:      *color = bad;  return "Server not responding";
            case LP_STATE_AUTH_REQUIRED:    *color = bad;  return "Server needs a username and password";
            case LP_STATE_AUTH_FAILED:      *color = bad;  return "Wrong username or password";
            case LP_STATE_NO_NETWORK:       *color = bad;  return "No network connection";
            case LP_STATE_VERSION_MISMATCH: *color = bad;  return "Atmosphère version mismatch: use the matching build";
            case LP_STATE_NO_SERVER:        *color = warn; return "No server set";
            case LP_STATE_STANDBY:          *color = dim;  return "Standby (connects when a game uses local play)";
            default:                        *color = dim;  return "Not active";
        }
    }

    std::string Ip(u32 ip) {
        char s[16];
        lp_ip_to_str(ip, s);
        return s;
    }

    /* Name, display version and a 48x48 RGBA icon, read once per game from the
     * console's own copy (control data). Missing for games not installed here. */
    constexpr int IconSize = 48;
    constexpr size_t MaxIcons = 16;
    struct GameInfo {
        std::string name;
        std::string version;
        std::vector<u8> icon;      /* IconSize*IconSize*4, empty = none */
    };
    std::map<u64, GameInfo> g_games;
    size_t g_iconCount = 0;

    void DecodeIcon(const u8 *jpg, size_t len, std::vector<u8> &out) {
        int w = 0, h = 0, n = 0;
        u8 *px = stbi_load_from_memory(jpg, static_cast<int>(len), &w, &h, &n, 4);
        if (px == nullptr) return;
        out.resize(IconSize * IconSize * 4);
        for (int y = 0; y < IconSize; y++) {                 /* box filter down to 48x48 */
            const int y0 = y * h / IconSize, y1 = std::max(y0 + 1, (y + 1) * h / IconSize);
            for (int x = 0; x < IconSize; x++) {
                const int x0 = x * w / IconSize, x1 = std::max(x0 + 1, (x + 1) * w / IconSize);
                u32 acc[4] = {}, cnt = 0;
                for (int sy = y0; sy < y1; sy++) for (int sx = x0; sx < x1; sx++, cnt++) {
                    const u8 *p = px + (sy * w + sx) * 4;
                    acc[0] += p[0]; acc[1] += p[1]; acc[2] += p[2]; acc[3] += p[3];
                }
                u8 *d = out.data() + (y * IconSize + x) * 4;
                for (int c = 0; c < 4; c++) d[c] = static_cast<u8>(acc[c] / cnt);
            }
        }
        stbi_image_free(px);
    }

    /* Titles: FW 21+ games may store them DEFLATE-compressed (titles_data_format 1,
     * expanding to 32 entries). nacpGetLanguageEntry only reads the plain layout,
     * which is why installed games showed up as title IDs. Order: American
     * English, British English, then any. */
    std::string BoundedStr(const char *p, size_t cap) {
        const void *end = std::memchr(p, 0, cap);
        return std::string(p, end ? static_cast<const char *>(end) - p : cap);
    }

    std::string PickTitle(const NacpStruct &nacp) {
        static NacpLanguageEntry s_titles[32];
        const NacpLanguageEntry *titles = nacp.lang_data.lang;
        int count = 16;
        if (nacp.titles_data_format == 1) {
            const auto &c = nacp.lang_data.compressed_data;
            const int in = std::min<int>(c.buffer_size, sizeof(c.buffer));
            const int out = stbi_zlib_decode_noheader_buffer(reinterpret_cast<char *>(s_titles), sizeof(s_titles),
                                                             reinterpret_cast<const char *>(c.buffer), in);
            if (out <= 0) return {};
            titles = s_titles;
            count = std::min<int>(32, out / static_cast<int>(sizeof(NacpLanguageEntry)));
        }
        static const int order[] = { 0, 1 };
        for (int li : order) {
            if (li < count && titles[li].name[0]) return BoundedStr(titles[li].name, sizeof(titles[li].name));
        }
        for (int li = 0; li < count; li++) {
            if (titles[li].name[0]) return BoundedStr(titles[li].name, sizeof(titles[li].name));
        }
        return {};
    }

    const GameInfo &Game(u64 id) {
        auto it = g_games.find(id);
        if (it != g_games.end()) {
            return it->second;
        }
        GameInfo gi;
        if (g_nsOk) {
            static NsApplicationControlData *data = new NsApplicationControlData;
            /* Cache first (cheap), then the installed content itself. */
            const NsApplicationControlSource sources[] = { NsApplicationControlSource_CacheOnly, NsApplicationControlSource_Storage, NsApplicationControlSource_StorageOnly };
            for (auto src : sources) {
                u64 size = 0;
                if (R_FAILED(nsGetApplicationControlData(src, id, data, sizeof(*data), &size)) || size < sizeof(data->nacp)) continue;
                gi.name = PickTitle(data->nacp);
                gi.version = data->nacp.display_version;
                if (size > sizeof(data->nacp) && g_iconCount < MaxIcons) {
                    DecodeIcon(data->icon, size - sizeof(data->nacp), gi.icon);
                    if (!gi.icon.empty()) g_iconCount++;
                }
                break;
            }
        }
        if (gi.name.empty()) {
            char buf[48];
            snprintf(buf, sizeof(buf), "Game not installed %016lX", static_cast<unsigned long>(id));
            gi.name = buf;
        }
        return g_games.emplace(id, std::move(gi)).first->second;
    }

    std::string GameName(u64 id) {
        return Game(id).name;
    }

    void DoProbe() {
        EnsureLdn();
        static lp_probe_target_t t[LP_PROBE_MAX];
        int n = 0;
        for (int i = 0; i < g_cfg.count && n < LP_PROBE_MAX; i++, n++) {
            memset(&t[n], 0, sizeof(t[n]));
            snprintf(t[n].host, sizeof(t[n].host), "%s", g_cfg.servers[i].host);
            t[n].port = g_cfg.servers[i].port;
        }
        g_probeCount = n;
        g_probeValid = g_lanplayOk && R_SUCCEEDED(ldnMitmProbeServers(&g_ldnConfig, t, sizeof(t[0]) * n, g_probe, sizeof(g_probe[0]) * n));
    }

    void DoPublicProbe() {
        EnsureLdn();
        static lp_probe_target_t t[LP_PROBE_MAX];
        int n = 0;
        for (int i = 0; i < lp_preset_count && n < LP_PROBE_MAX; i++, n++) {
            memset(&t[n], 0, sizeof(t[n]));
            snprintf(t[n].host, sizeof(t[n].host), "%s", lp_presets[i].host);
            t[n].port = lp_presets[i].port;
        }
        g_pubProbeValid = g_lanplayOk && R_SUCCEEDED(ldnMitmProbeServers(&g_ldnConfig, t, sizeof(t[0]) * n, g_pubProbe, sizeof(g_pubProbe[0]) * n));
    }

    std::string PubProbeText(int p) {
        if (!g_pubProbeValid || p < 0 || p >= lp_preset_count) return "";
        const lp_probe_result_t &r = g_pubProbe[p];
        if (r.status == LP_PROBE_OK) return std::to_string(r.ping_ms) + " ms";
        if (r.status == LP_PROBE_DNS_FAILED) return "Address not found";
        return "No response";
    }

    /* index in g_cfg.servers with the same host:port, or -1 */
    int FindSaved(const char *host, uint16_t port) {
        for (int i = 0; i < g_cfg.count; i++) {
            if (g_cfg.servers[i].port == port && !strcmp(g_cfg.servers[i].host, host)) return i;
        }
        return -1;
    }

    std::string ProbeText(int idx) {
        if (!g_probeValid || idx < 0 || idx >= g_probeCount) return "";
        const lp_probe_result_t &r = g_probe[idx];
        if (r.status == LP_PROBE_OK) return std::to_string(r.ping_ms) + " ms";
        if (r.status == LP_PROBE_DNS_FAILED) return "Address not found";
        return "No response";
    }

    void DoRoomScan() {
        EnsureLdn();
        g_roomCount = 0;
        g_roomResult = ldnMitmScanRooms(&g_ldnConfig, g_rooms, sizeof(g_rooms), &g_roomCount);
        if (g_roomCount > LP_ROOM_MAX) g_roomCount = LP_ROOM_MAX;
    }

    std::string Dots(const std::string &s) {
        std::string r;
        for (size_t i = 0; i < s.size(); i++) {
            r += "●";
        }
        return r;
    }

    bool ProcessPendingNav() {
        if (g_pendingBack > 0) {
            g_pendingBack--;
            tsl::goBack();
            return true;
        }
        return false;
    }

    /* --------------------------------------------------------------- keyboard */

    enum class KbMode { Text, Number, Password };

    class KeyboardGui : public tsl::Gui {
    public:
        KeyboardGui(const std::string &title, std::string *target, size_t maxLen, KbMode mode)
            : m_title(title), m_target(target), m_text(*target), m_maxLen(maxLen), m_mode(mode) {
            if (mode == KbMode::Number) {
                m_rows = { "123", "456", "789", "0" };
            } else {
                m_rows = { "1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm._@" };
            }
        }

        tsl::elm::Element *createUI() override {
            auto frame = new tsl::elm::OverlayFrame(m_title, "Type Delete Shift Done Cancel");
            auto drawer = new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
                this->Draw(r, x, y, w, h);
            });
            frame->setContent(drawer);
            return frame;
        }

        void update() override {
            ProcessPendingNav();
        }

        bool handleInput(u64 down, u64 held, const HidTouchState &, HidAnalogStickState, HidAnalogStickState) override {
            if (g_pendingBack > 0) {
                return true;
            }
            /* d-pad with key repeat */
            const u64 dirs = HidNpadButton_AnyUp | HidNpadButton_AnyDown | HidNpadButton_AnyLeft | HidNpadButton_AnyRight;
            u64 move = down & dirs;
            if (held & dirs) {
                if (++m_repeat > 20 && (m_repeat % 4) == 0) {
                    move = held & dirs;
                }
            } else {
                m_repeat = 0;
            }
            const int rows = static_cast<int>(m_rows.size()) + 1;   /* + special row */
            if (move & HidNpadButton_AnyUp)    m_row = (m_row + rows - 1) % rows;
            if (move & HidNpadButton_AnyDown)  m_row = (m_row + 1) % rows;
            const int cols = RowLen(m_row);
            if (m_col >= cols) m_col = cols - 1;
            if (move & HidNpadButton_AnyLeft)  m_col = (m_col + cols - 1) % cols;
            if (move & HidNpadButton_AnyRight) m_col = (m_col + 1) % cols;

            if (down & HidNpadButton_A)    Press();
            if (down & HidNpadButton_Y)    Backspace();
            if (down & HidNpadButton_X)    Toggle();
            if (down & HidNpadButton_Plus) Done();
            if (down & HidNpadButton_B)    g_pendingBack++;
            /* consume everything so libtesla does not navigate on its own */
            return true;
        }

    private:
        static constexpr int SpecialCount = 4;   /* Shift, Space, Delete, Done */

        int RowLen(int row) const {
            if (row < static_cast<int>(m_rows.size())) {
                return static_cast<int>(m_rows[row].size());
            }
            return SpecialCount;
        }

        void Insert(char c) {
            if (m_text.size() < m_maxLen) {
                m_text.push_back(c);
            }
        }

        void Backspace() {
            if (!m_text.empty()) {
                m_text.pop_back();
            }
        }

        void Toggle() {
            if (m_mode == KbMode::Password) m_show = !m_show; else m_upper = !m_upper;
        }

        void Done() {
            *m_target = m_text;
            g_pendingBack++;
        }

        void Press() {
            if (m_row < static_cast<int>(m_rows.size())) {
                char c = m_rows[m_row][m_col];
                if (m_upper && c >= 'a' && c <= 'z') {
                    c = static_cast<char>(c - 'a' + 'A');
                }
                Insert(c);
                return;
            }
            switch (m_col) {
                case 0: Toggle(); break;
                case 1: if (m_mode != KbMode::Number) Insert(' '); break;
                case 2: Backspace(); break;
                case 3: Done(); break;
            }
        }

        void Draw(tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32 h) {
            (void)h;
            /* text box */
            r->drawRect(x, y + 10, w, 50, r->a(tsl::Color(0x2, 0x2, 0x2, 0xF)));
            std::string shown = (m_mode == KbMode::Password && !m_show) ? Dots(m_text) : m_text;
            shown += "_";
            r->drawString(shown.c_str(), false, x + 10, y + 45, 24, r->a(tsl::style::color::ColorText), w - 20);
            char cnt[24];
            snprintf(cnt, sizeof(cnt), "%u/%u", static_cast<unsigned>(m_text.size()), static_cast<unsigned>(m_maxLen));
            r->drawString(cnt, false, x + w - 70, y + 82, 15, r->a(tsl::style::color::ColorDescription));

            const s32 gap = 4;
            const s32 top = y + 95;
            const s32 kw = (w - gap * 9) / 10;
            const s32 kh = 48;
            const int letterRows = static_cast<int>(m_rows.size());
            for (int row = 0; row < letterRows + 1; row++) {
                const int n = RowLen(row);
                const s32 ky = top + row * (kh + gap);
                for (int col = 0; col < n; col++) {
                    s32 kx, kwid;
                    std::string label;
                    if (row < letterRows) {
                        const s32 rowW = n * kw + (n - 1) * gap;
                        kx = x + (w - rowW) / 2 + col * (kw + gap);
                        kwid = kw;
                        char c = m_rows[row][col];
                        if (m_upper && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                        label = std::string(1, c);
                    } else {
                        kwid = (w - gap * (SpecialCount - 1)) / SpecialCount;
                        kx = x + col * (kwid + gap);
                        static const char *special[SpecialCount] = { "Upper", "Space", "Delete", "Done" };
                        label = special[col];
                        if (col == 0 && m_mode == KbMode::Password) label = m_show ? "Hide" : "Show";
                        else if (col == 0 && m_upper) label = "Lower";
                        else if (col == 0 && m_mode == KbMode::Number) label = "—";
                    }
                    const bool sel = row == m_row && col == m_col;
                    r->drawRect(kx, ky, kwid, kh, r->a(sel ? tsl::Color(0x0, 0x8, 0xC, 0xF) : tsl::Color(0x3, 0x3, 0x3, 0xF)));
                    auto dim = r->drawString(label.c_str(), false, 0, 0, 22, tsl::style::color::ColorTransparent);
                    r->drawString(label.c_str(), false, kx + (kwid - static_cast<s32>(dim.first)) / 2, ky + 33, 22, r->a(tsl::style::color::ColorText));
                }
            }
        }

        std::string m_title;
        std::string *m_target;
        std::string m_text;
        size_t m_maxLen;
        KbMode m_mode;
        std::vector<std::string> m_rows;
        int m_row = 0, m_col = 0;
        bool m_upper = false, m_show = false;
        u32 m_repeat = 0;
    };

    /* ------------------------------------------------------------ server edit */

    class EditServerGui : public tsl::Gui {
    public:
        explicit EditServerGui(int index) : m_index(index) {
            if (index >= 0 && index < g_cfg.count) {
                const lp_server_t &s = g_cfg.servers[index];
                m_name = s.name; m_host = s.host; m_user = s.user; m_pass = s.pass;
                m_port = std::to_string(s.port);
            } else {
                m_port = std::to_string(LP_DEFAULT_PORT);
            }
        }

        tsl::elm::Element *createUI() override {
            auto frame = new tsl::elm::OverlayFrame(m_index < 0 ? "Add server" : "Edit server", "lan-play server");
            auto list = new tsl::elm::List();

            list->addItem(new tsl::elm::CategoryHeader("Server"));
            m_itName = AddField(list, "Name", &m_name, 31, KbMode::Text);
            m_itHost = AddField(list, "Address (domain or IP)", &m_host, 127, KbMode::Text);
            m_itPort = AddField(list, "Port", &m_port, 5, KbMode::Number);
            m_itUser = AddField(list, "Username (optional)", &m_user, 31, KbMode::Text);
            m_itPass = AddField(list, "Password (optional)", &m_pass, 63, KbMode::Password);

            list->addItem(new tsl::elm::CategoryHeader("Actions"));
            auto save = new tsl::elm::ListItem("Save and use this server");
            save->setClickListener([this](u64 keys) {
                if (!(keys & HidNpadButton_A)) return false;
                this->Save();
                return true;
            });
            list->addItem(save);

            if (m_index >= 0) {
                m_itDelete = new tsl::elm::ListItem("Delete this server");
                m_itDelete->setClickListener([this](u64 keys) {
                    if (!(keys & HidNpadButton_A)) return false;
                    if (!m_confirmDelete) {
                        m_confirmDelete = true;
                        m_itDelete->setText("Press  again to delete");
                        return true;
                    }
                    LoadConfig();
                    if (m_index < g_cfg.count) {
                        lp_config_remove_server(&g_cfg, m_index);
                        Apply();
                    }
                    g_pendingBack += 2;   /* back to the main screen */
                    return true;
                });
                list->addItem(m_itDelete);
            }

            frame->setContent(list);
            return frame;
        }

        void update() override {
            if (ProcessPendingNav()) return;
            /* refresh field values (they change after returning from the keyboard) */
            m_itName->setValue(m_name.empty() ? "Not set" : m_name, m_name.empty());
            m_itHost->setValue(m_host.empty() ? "Not set" : m_host, m_host.empty());
            m_itPort->setValue(m_port);
            m_itUser->setValue(m_user.empty() ? "None" : m_user, m_user.empty());
            m_itPass->setValue(m_pass.empty() ? "None" : Dots(m_pass), m_pass.empty());
        }

    private:
        tsl::elm::ListItem *AddField(tsl::elm::List *list, const char *label, std::string *field, size_t maxLen, KbMode mode) {
            auto it = new tsl::elm::ListItem(label);
            std::string title = label;
            it->setClickListener([title, field, maxLen, mode](u64 keys) {
                if (!(keys & HidNpadButton_A)) return false;
                tsl::changeTo<KeyboardGui>(title, field, maxLen, mode);
                return true;
            });
            list->addItem(it);
            return it;
        }

        void Save() {
            if (m_host.empty()) {
                Toast("Enter an address first");
                return;
            }
            const int port = atoi(m_port.c_str());
            if (port <= 0 || port > 65535) {
                Toast("Port must be 1-65535");
                return;
            }
            LoadConfig();
            lp_server_t s;
            memset(&s, 0, sizeof(s));
            snprintf(s.name, sizeof(s.name), "%s", (m_name.empty() ? m_host : m_name).c_str());
            snprintf(s.host, sizeof(s.host), "%s", m_host.c_str());
            snprintf(s.user, sizeof(s.user), "%s", m_user.c_str());
            snprintf(s.pass, sizeof(s.pass), "%s", m_pass.c_str());
            s.port = static_cast<uint16_t>(port);
            if (m_index >= 0 && m_index < g_cfg.count) {
                g_cfg.servers[m_index] = s;
                g_cfg.current = m_index;
            } else {
                const int idx = lp_config_add_server(&g_cfg, &s);
                if (idx < 0) {
                    Toast("At most 16 servers");
                    return;
                }
                g_cfg.current = idx;
            }
            g_cfg.mode = LP_MODE_INTERNET;   /* picking a server means playing online */
            Apply();
            g_pendingBack += 2;              /* edit -> list -> main */
        }

        int m_index;
        std::string m_name, m_host, m_port, m_user, m_pass;
        tsl::elm::ListItem *m_itName = nullptr, *m_itHost = nullptr, *m_itPort = nullptr, *m_itUser = nullptr, *m_itPass = nullptr, *m_itDelete = nullptr;
        bool m_confirmDelete = false;
    };

    /* ------------------------------------------------------ public servers */

    class PublicServerGui : public tsl::Gui {
    public:
        tsl::elm::Element *createUI() override {
            LoadConfig();
            auto frame = new tsl::elm::OverlayFrame("Public servers", "\uE0E0 Add and use");
            auto list = new tsl::elm::List();
            list->addItem(new tsl::elm::CategoryHeader("Public servers (community run, may go offline)"));

            /* responding servers first, by latency; the rest keep list order */
            std::vector<int> order;
            for (int p = 0; p < lp_preset_count; p++) order.push_back(p);
            if (g_pubProbeValid) {
                std::stable_sort(order.begin(), order.end(), [](int a, int b) {
                    const bool oa = g_pubProbe[a].status == LP_PROBE_OK, ob = g_pubProbe[b].status == LP_PROBE_OK;
                    if (oa != ob) return oa;
                    if (oa && ob) return g_pubProbe[a].ping_ms < g_pubProbe[b].ping_ms;
                    return false;
                });
            }
            for (int p : order) {
                const lp_preset_t &ps = lp_presets[p];
                std::string label = std::string(ps.region) + " | " + ps.name;
                std::string v = PubProbeText(p);
                if (FindSaved(ps.host, ps.port) >= 0) v = v.empty() ? "Added" : "Added, " + v;
                auto it = new tsl::elm::ListItem(label, v);
                it->setClickListener([p](u64 keys) {
                    if (!(keys & HidNpadButton_A)) return false;
                    const lp_preset_t &ps = lp_presets[p];
                    LoadConfig();
                    int idx = FindSaved(ps.host, ps.port);
                    if (idx < 0) {
                        lp_server_t s;
                        memset(&s, 0, sizeof(s));
                        snprintf(s.name, sizeof(s.name), "%s | %s", ps.region, ps.name);
                        snprintf(s.host, sizeof(s.host), "%s", ps.host);
                        s.port = ps.port;
                        idx = lp_config_add_server(&g_cfg, &s);
                        if (idx < 0) {
                            Toast("My servers is full (16): delete one first");
                            g_pendingBack += 2;
                            return true;
                        }
                    }
                    g_cfg.current = idx;
                    g_cfg.mode = LP_MODE_INTERNET;
                    Apply();
                    g_pendingBack += 2;   /* public list -> server list -> main */
                    return true;
                });
                list->addItem(it);
            }
            list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                r->drawString("\uE0E0 adds it to My servers and uses it;\nremove it later in My servers with \uE0E3.", false, x + 5, y + 22, 14, r->a(tsl::style::color::ColorDescription));
            }), 55);
            frame->setContent(list);
            return frame;
        }

        void update() override {
            ProcessPendingNav();
        }
    };

    /* ------------------------------------------------------------ server list */

    class ServerListGui : public tsl::Gui {
    public:
        tsl::elm::Element *createUI() override {
            LoadConfig();
            auto frame = new tsl::elm::OverlayFrame("Servers", "\uE0E0 Use   \uE0E3 Edit   \uE0E2 Retest");
            auto list = new tsl::elm::List();

            list->addItem(new tsl::elm::CategoryHeader("My servers"));
            for (int i = 0; i < g_cfg.count; i++) {
                const lp_server_t &s = g_cfg.servers[i];
                const bool inUse = i == g_cfg.current;
                std::string v = ProbeText(i);
                if (inUse) v = v.empty() ? "In use" : "In use, " + v;
                auto it = new tsl::elm::ListItem(s.name, v.empty() ? (std::string(s.host) + ":" + std::to_string(s.port)) : v);
                it->setClickListener([i](u64 keys) {
                    if (keys & HidNpadButton_A) {
                        LoadConfig();
                        if (i < g_cfg.count) {
                            g_cfg.current = i;
                            g_cfg.mode = LP_MODE_INTERNET;
                            Apply();
                        }
                        g_pendingBack++;
                        return true;
                    }
                    if (keys & HidNpadButton_Y) {
                        tsl::changeTo<EditServerGui>(i);
                        return true;
                    }
                    return false;
                });
                list->addItem(it);
            }
            if (g_cfg.count < LP_MAX_SERVERS) {
                auto add = new tsl::elm::ListItem("+ Add server");
                add->setClickListener([](u64 keys) {
                    if (!(keys & HidNpadButton_A)) return false;
                    tsl::changeTo<EditServerGui>(-1);
                    return true;
                });
                list->addItem(add);
            }
            m_itPublic = new tsl::elm::ListItem("+ Pick a public server…");
            m_itPublic->setClickListener([](u64 keys) {
                if (!(keys & HidNpadButton_A)) return false;
                g_pubProbeRequested = true;
                return true;
            });
            list->addItem(m_itPublic);

            if (g_cfg.count > 0) {
                list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                    r->drawString("\"No response\" or \"Address not found\" means the\nserver is down or the address is wrong. Lower ping is better.", false, x + 5, y + 22, 14, r->a(tsl::style::color::ColorDescription));
                }), 55);
            } else {
                list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                    r->drawString("No servers yet. Use \"Add server\" to enter\nyour own or a friend's lan-play server.", false, x + 5, y + 22, 15, r->a(tsl::style::color::ColorDescription));
                }), 55);
            }

            frame->setContent(list);
            return frame;
        }

        void update() override {
            if (ProcessPendingNav()) return;
            if (g_pubProbeRequested) {
                /* show "Testing…" for one frame, then probe (blocks ~3 s) and open the pick list */
                if (!m_busyShown) {
                    m_itPublic->setValue("Testing…");
                    m_busyShown = true;
                    return;
                }
                m_busyShown = false;
                g_pubProbeRequested = false;
                DoPublicProbe();
                m_itPublic->setValue("");
                tsl::changeTo<PublicServerGui>();
            }
        }

        bool handleInput(u64 down, u64, const HidTouchState &, HidAnalogStickState, HidAnalogStickState) override {
            if (down & HidNpadButton_X) {
                g_probeRequested = true;   /* MainGui tests again and re-opens this screen */
                g_pendingBack++;
                return true;
            }
            return false;
        }

    private:
        tsl::elm::ListItem *m_itPublic = nullptr;
        bool m_busyShown = false;
    };

    /* ------------------------------------------------------------ room list */

    class RoomListGui : public tsl::Gui {
    public:
        tsl::elm::Element *createUI() override {
            const lp_server_t *srv = lp_config_current(&g_cfg);
            std::string sub = g_cfg.mode == LP_MODE_INTERNET ? std::string("Server: ") + (srv ? srv->name : "not set") : std::string("Same Wi-Fi");
            sub += "  \uE0E3 Search again";
            auto frame = new tsl::elm::OverlayFrame("Rooms", sub);
            auto list = new tsl::elm::List();

            if (R_FAILED(g_roomResult)) {
                const u32 desc = R_DESCRIPTION(g_roomResult);
                const char *msg = desc == 93 ? "Mode is Off.\nSwitch to Same Wi-Fi or Internet first."
                                : desc == 92 ? "Not connected to the server yet.\nSearch again once it says Connected."
                                : "Search failed. Try again later.";
                list->addItem(new tsl::elm::CustomDrawer([msg](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                    r->drawString(msg, false, x + 5, y + 30, 19, r->a(tsl::style::color::ColorText));
                }), 90);
            } else if (g_roomCount == 0) {
                list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                    r->drawString("No open rooms right now.", false, x + 5, y + 30, 20, r->a(tsl::style::color::ColorText));
                    r->drawString("Only rooms waiting for players are listed;\ngames already in progress are not.\nPress \uE0E3 to search again.", false, x + 5, y + 62, 15, r->a(tsl::style::color::ColorDescription));
                }), 130);
            } else {
                char head[48];
                snprintf(head, sizeof(head), "%u room(s) found", static_cast<unsigned>(g_roomCount));
                list->addItem(new tsl::elm::CategoryHeader(head));
                for (u32 i = 0; i < g_roomCount; i++) {
                    const lp_room_t room = g_rooms[i];
                    char cnt[48];
                    snprintf(cnt, sizeof(cnt), "%u/%u players", room.node_count, room.node_max);
                    auto item = new tsl::elm::ListItem(GameName(room.local_comm_id), cnt);
                    list->addItem(item);

                    std::string host = std::string("Host: ") + (room.players[0][0] ? room.players[0] : "?") + (room.is_own ? " (your room)" : "");
                    std::string members;
                    for (int p = 1; p < LP_ROOM_PLAYERS; p++) {
                        if (!room.players[p][0]) continue;
                        if (!members.empty()) members += ", ";
                        members += room.players[p];
                    }
                    std::string ipline = "IP " + Ip(room.host_ip);
                    const GameInfo &gi = Game(room.local_comm_id);
                    const std::vector<u8> *icon = gi.icon.empty() ? nullptr : &gi.icon;

                    /* Version: the room only carries the host's localCommunicationVersion
                     * (games refuse a different one); ours is known once we hosted/joined. */
                    char verbuf[48];
                    snprintf(verbuf, sizeof(verbuf), "Comm version %d", room.comm_version);
                    std::string verline = verbuf;
                    int verstate = 0;                         /* 0 unknown, 1 same, 2 different */
                    std::string vernote = " (not compared yet)";
                    if (room.own_known) {
                        verstate = room.own_version == room.comm_version ? 1 : 2;
                        if (verstate == 1) {
                            vernote = " same version";
                        } else {
                            snprintf(verbuf, sizeof(verbuf), " different version (yours: %d)", room.own_version);
                            vernote = verbuf;
                        }
                    }
                    if (!gi.version.empty()) vernote += " | yours v" + gi.version;

                    const s32 lines = members.empty() ? 3 : 4;
                    list->addItem(new tsl::elm::CustomDrawer([host, members, ipline, icon, verline, vernote, verstate, lines](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32) {
                        if (icon != nullptr) {
                            r->drawBitmap(x + 12, y + 8, IconSize, IconSize, icon->data());
                        } else {
                            r->drawRect(x + 12, y + 8, IconSize, IconSize, r->a(tsl::Color{0x3, 0x4, 0x4, 0xF}));
                            r->drawString("?", false, x + 12 + 18, y + 8 + 34, 24, r->a(tsl::style::color::ColorDescription));
                        }
                        const s32 tx = x + 12 + IconSize + 12, tw = w - (tx - x) - 10;
                        s32 ty = y + 22;
                        r->drawString(host.c_str(), false, tx, ty, 16, r->a(tsl::style::color::ColorText), tw);
                        if (!members.empty()) {
                            ty += 21;
                            std::string m = "Members: " + members;
                            r->drawString(m.c_str(), false, tx, ty, 15, r->a(tsl::style::color::ColorDescription), tw);
                        }
                        ty += 21;
                        auto vw = r->drawString(verline.c_str(), false, tx, ty, 14, r->a(tsl::style::color::ColorDescription));
                        const tsl::Color vc = verstate == 1 ? tsl::Color{0x0, 0xF, 0x8, 0xF} : verstate == 2 ? tsl::Color{0xF, 0x5, 0x5, 0xF} : tsl::style::color::ColorDescription;
                        r->drawString(vernote.c_str(), false, tx + static_cast<s32>(vw.first), ty, 14, r->a(vc), std::max<s32>(10, tw - static_cast<s32>(vw.first)));
                        ty += 19;
                        r->drawString(ipline.c_str(), false, tx, ty, 12, r->a(tsl::style::color::ColorDescription));
                        (void)lines;
                    }), std::max<s32>(IconSize + 16, 22 + (lines - 1) * 20 + 14));
                }
                list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                    r->drawString("Search from the game's local play screen to join these rooms.", false, x + 5, y + 25, 14, r->a(tsl::style::color::ColorDescription));
                }), 40);
            }

            frame->setContent(list);
            return frame;
        }

        void update() override {
            ProcessPendingNav();
        }

        bool handleInput(u64 down, u64, const HidTouchState &, HidAnalogStickState, HidAnalogStickState) override {
            if (down & HidNpadButton_Y) {
                g_roomScanRequested = true;   /* MainGui scans again and re-opens this screen */
                g_pendingBack++;
                return true;
            }
            return false;
        }
    };

    /* ----------------------------------------------------------------- main */

    /* Mode picker: one press never jumps straight to "off" any more. */
    class ModeGui : public tsl::Gui {
    public:
        tsl::elm::Element *createUI() override {
            auto frame = new tsl::elm::OverlayFrame("Mode", "\uE0E0 Select");
            auto list = new tsl::elm::List();
            Add(list, LP_MODE_INTERNET, "Internet", "Play with friends over the internet (lan-play)");
            Add(list, LP_MODE_LAN, "Same Wi-Fi", "Play with Switches on the same Wi-Fi");
            Add(list, LP_MODE_OFF, "Off", "Games use normal local wireless");
            frame->setContent(list);
            return frame;
        }

        void update() override {
            ProcessPendingNav();
        }

    private:
        static void Add(tsl::elm::List *list, u32 mode, const char *name, const char *desc) {
            if (mode == LP_MODE_INTERNET && !g_lanplayOk) return;
            auto it = new tsl::elm::ListItem(name, g_cfg.mode == mode ? "Current" : "");
            it->setClickListener([mode](u64 keys) {
                if (!(keys & HidNpadButton_A)) return false;
                if (g_cfg.mode != mode) {
                    g_cfg.mode = mode;
                    Apply();
                }
                g_pendingBack++;
                return true;
            });
            list->addItem(it);
            list->addItem(new tsl::elm::CustomDrawer([desc](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                r->drawString(desc, false, x + 20, y + 18, 15, r->a(tsl::style::color::ColorDescription));
            }), 28);
        }
    };

    class MainGui : public tsl::Gui {
    public:
        tsl::elm::Element *createUI() override {
            std::string sub = std::string("ldn_mitm-lanplay ") + g_version;
            auto frame = new tsl::elm::OverlayFrame("LAN Play", sub);
            auto list = new tsl::elm::List();

            if (!g_serviceOk) {
                list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                    r->drawString("ldn_mitm not found.\nCopy all files to the SD card\nand reboot into Atmosphère.", false, x + 5, y + 30, 19, r->a(tsl::style::color::ColorText));
                }), 110);
                frame->setContent(list);
                return frame;
            }
            if (!g_lanplayOk) {
                list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                    r->drawString("The original ldn_mitm is running;\nit has no internet play.\nInstall ldn_mitm-lanplay and reboot.", false, x + 5, y + 30, 19, r->a(tsl::style::color::ColorText));
                }), 110);
            }

            list->addItem(new tsl::elm::CategoryHeader("Status"));
            list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32 w, s32) {
                DrawStatus(r, x, y, w);
            }), 305);

            if (g_lanplayOk) {
                auto rooms = new tsl::elm::ListItem("Rooms", "Who is hosting");
                rooms->setClickListener([](u64 keys) {
                    if (!(keys & HidNpadButton_A)) return false;
                    g_roomScanRequested = true;
                    return true;
                });
                list->addItem(rooms);
            }

            list->addItem(new tsl::elm::CategoryHeader("Settings"));

            m_itMode = new tsl::elm::ListItem("Mode", ModeText(g_cfg.mode));
            m_itMode->setClickListener([](u64 keys) {
                if (!(keys & HidNpadButton_A)) return false;
                tsl::changeTo<ModeGui>();
                return true;
            });
            list->addItem(m_itMode);

            if (g_lanplayOk) {
                m_itServer = new tsl::elm::ListItem("Internet server", "");
                m_itServer->setClickListener([](u64 keys) {
                    if (!(keys & HidNpadButton_A)) return false;
                    g_probeRequested = true;
                    return true;
                });
                list->addItem(m_itServer);

                auto reconnect = new tsl::elm::ListItem("Reconnect");
                reconnect->setClickListener([](u64 keys) {
                    if (!(keys & HidNpadButton_A)) return false;
                    EnsureLdn();
                    if (R_SUCCEEDED(ldnMitmReloadLanPlayConfig(&g_ldnConfig))) Toast("Reconnecting…");
                    return true;
                });
                list->addItem(reconnect);
            }

            u32 logging = 0;
            ldnMitmGetLogging(&g_ldnConfig, &logging);
            g_logging = logging != 0;
            auto log = new tsl::elm::ToggleListItem("Debug log", g_logging, "On", "Off");
            log->setStateChangedListener([](bool on) {
                EnsureLdn();
                g_logging = on && R_SUCCEEDED(ldnMitmSetLogging(&g_ldnConfig, on));
                if (on && !g_logging) Toast("Cannot write to the SD card; log stays off");
            });
            list->addItem(log);

            list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer *r, s32 x, s32 y, s32, s32) {
                r->drawString("After changing mode or server, re-enter the game's\nlocal play screen for it to take effect.\nInternet: everyone picks the same server to meet;\nit stands by while no game uses local play.", false, x + 5, y + 22, 15, r->a(tsl::style::color::ColorDescription));
            }), 95);

            frame->setContent(list);
            return frame;
        }

        void update() override {
            if (ProcessPendingNav()) return;
            if (g_probeRequested) {
                if (!m_scanToastShown) {
                    Toast("Testing servers…");
                    m_scanToastShown = true;
                    return;
                }
                m_scanToastShown = false;
                g_probeRequested = false;
                LoadConfig();
                DoProbe();
                g_toastUntil = 0;
                tsl::changeTo<ServerListGui>();
                return;
            }
            if (g_roomScanRequested) {
                /* draw one frame with the "searching" toast first, then scan (blocks ~1.5 s) */
                if (!m_scanToastShown) {
                    Toast("Searching for rooms…");
                    m_scanToastShown = true;
                    return;
                }
                m_scanToastShown = false;
                g_roomScanRequested = false;
                DoRoomScan();
                g_toastUntil = 0;
                tsl::changeTo<RoomListGui>();
                return;
            }
            if (m_tick++ % 30 == 0) {   /* twice per second */
                RefreshStatus();
                if (m_itMode) m_itMode->setValue(ModeText(g_cfg.mode));
                if (m_itServer) {
                    const lp_server_t *s = lp_config_current(&g_cfg);
                    m_itServer->setValue(s ? s->name : "Not set", s == nullptr);
                }
            }
        }

    private:
        static void DrawStatus(tsl::gfx::Renderer *r, s32 x, s32 y, s32 w) {
            const auto text = r->a(tsl::style::color::ColorText);
            const auto desc = r->a(tsl::style::color::ColorDescription);
            char line[192];
            s32 ly = y + 25;
            const s32 lh = 27;

            snprintf(line, sizeof(line), "Mode: %s", ModeText(g_cfg.mode));
            r->drawString(line, false, x + 5, ly, 19, text);
            ly += lh;

            if (g_cfg.mode != LP_MODE_INTERNET) {
                r->drawString(g_cfg.mode == LP_MODE_LAN ? "Play with Switches on the same Wi-Fi" : "Games use normal local wireless", false, x + 5, ly, 17, desc);
                ly += lh;
            } else {
                tsl::Color c(0xF, 0xF, 0xF, 0xF);
                const char *st = StateText(g_status.state, &c);
                r->drawString("Link:", false, x + 5, ly, 19, text);
                r->drawString(st, false, x + 65, ly, 19, r->a(c), w - 70);
                ly += lh;

                const lp_server_t *s = lp_config_current(&g_cfg);
                snprintf(line, sizeof(line), "Server: %s", s ? s->name : "not set");
                r->drawString(line, false, x + 5, ly, 17, text, w - 10);
                ly += lh - 3;

                char ping[24], online[24];
                if (g_status.ping_ms >= 0) snprintf(ping, sizeof(ping), "%d ms", static_cast<int>(g_status.ping_ms)); else snprintf(ping, sizeof(ping), "—");
                if (g_status.online >= 0) snprintf(online, sizeof(online), "%d", static_cast<int>(g_status.online)); else snprintf(online, sizeof(online), "—");
                snprintf(line, sizeof(line), "Ping: %s     Online: %s", ping, online);
                r->drawString(line, false, x + 5, ly, 17, text);
                ly += lh - 3;

                snprintf(line, sizeof(line), "Virtual IP: %s", Ip(g_status.virt_ip ? g_status.virt_ip : g_cfg.virt_ip).c_str());
                r->drawString(line, false, x + 5, ly, 17, desc);
                ly += lh - 3;

                if (g_status.server_msg[0]) {
                    snprintf(line, sizeof(line), "Server message: %s", g_status.server_msg);
                    r->drawString(line, false, x + 5, ly, 15, desc, w - 10);
                    ly += lh - 5;
                }
            }

            if (g_lanplayOk && g_status.ams_running[0] != 0 && memcmp(g_status.ams_built, g_status.ams_running, sizeof(g_status.ams_built)) != 0) {
                snprintf(line, sizeof(line), "Note: built for AMS %u.%u.%u, console runs %u.%u.%u",
                         g_status.ams_built[0], g_status.ams_built[1], g_status.ams_built[2],
                         g_status.ams_running[0], g_status.ams_running[1], g_status.ams_running[2]);
                r->drawString(line, false, x + 5, ly, 14, r->a(tsl::Color(0xF, 0xC, 0x0, 0xF)), w - 10);
                ly += 20;
            }

            if (NeedsReboot()) {
                r->drawString("Reboot needed: game sockets (bsd:u) are set at boot", false, x + 5, ly, 14, r->a(tsl::Color(0xF, 0xC, 0x0, 0xF)), w - 10);
                ly += 20;
            }

            if (g_cfg.mode == LP_MODE_INTERNET && g_status.relaunch_tid != 0) {
                snprintf(line, sizeof(line), "Close \"%s\" and start it again to play online", GameName(g_status.relaunch_tid).c_str());
                r->drawString(line, false, x + 5, ly, 15, r->a(tsl::Color(0xF, 0xC, 0x0, 0xF)), w - 10);
                ly += 20;
            }

            /* Traffic of the current room: shows at a glance which hop loses the game data. */
            if (g_cfg.mode == LP_MODE_INTERNET &&
                (g_status.game_tx | g_status.game_rx | g_status.game_tx_fail | g_status.game_leaked) != 0) {
                const bool bad = g_status.game_tx_fail || g_status.game_rx_fail || g_status.game_leaked || g_status.up_fail;
                snprintf(line, sizeof(line), "Game data: sent %u / received %u / read %u",
                         g_status.game_tx, g_status.game_rx, g_status.game_delivered);
                r->drawString(line, false, x + 5, ly, 15, r->a(tsl::style::color::ColorText), w - 10);
                ly += 20;
                snprintf(line, sizeof(line), "Server: up %u / down %u  Fail: tx %u, rx %u, leak %u, net %u",
                         static_cast<unsigned>(g_status.up_packets), static_cast<unsigned>(g_status.down_packets),
                         g_status.game_tx_fail, g_status.game_rx_fail, g_status.game_leaked, g_status.up_fail);
                r->drawString(line, false, x + 5, ly, 13, bad ? r->a(tsl::Color(0xF, 0x5, 0x5, 0xF)) : desc, w - 10);
                ly += 18;
                snprintf(line, sizeof(line), "Loss %u%%  Reconnects %u%s", g_status.loss_pct, g_status.rebuilds,
                         g_status.dup_active ? "  Unstable: sending twice" : "");
                r->drawString(line, false, x + 5, ly, 13,
                              g_status.dup_active ? r->a(tsl::Color(0xF, 0xC, 0x0, 0xF)) : desc, w - 10);
                ly += 18;
            }

            if (g_logging) {
                const auto &t = tsl::g_lpTiming;
                snprintf(line, sizeof(line), "Perf: update %.1f ms / draw %.1f ms, worst %.1f ms, IPC %.1f ms",
                         t.update_avg_us / 1000.0, t.draw_avg_us / 1000.0, t.worst_us / 1000.0, g_ipcWorstUs / 1000.0);
                r->drawString(line, false, x + 5, ly, 13, desc, w - 10);
                ly += 18;
            }

            if (!g_toast.empty() && NowMs() < g_toastUntil) {
                r->drawString(g_toast.c_str(), false, x + 5, ly + 5, 16, r->a(tsl::Color(0x0, 0xC, 0xF, 0xF)));
            }
        }

        tsl::elm::ListItem *m_itMode = nullptr;
        tsl::elm::ListItem *m_itServer = nullptr;
        u32 m_tick = 0;
        bool m_scanToastShown = false;
    };

}

/* Only the config sub-session is kept, and only while the overlay is shown; the
 * sysmodule has a small fixed number of IPC sessions that games need too. */
static void ConnectLdn() {
    if (g_serviceOk) return;
    tsl::hlp::doWithSmSession([] {
        if (R_FAILED(smGetService(&g_ldnSrv, "ldn:u"))) return;
        const bool ok = R_SUCCEEDED(ldnMitmGetConfigFromService(&g_ldnSrv, &g_ldnConfig));
        serviceClose(&g_ldnSrv);              /* the config session lives on its own */
        g_serviceOk = ok;
    });
}

namespace { void EnsureLdn() { ConnectLdn(); } }

static void DisconnectLdn() {
    if (!g_serviceOk) return;
    serviceClose(&g_ldnConfig.s);
    g_serviceOk = false;
}

class LanPlayOverlay : public tsl::Overlay {
public:
    void initServices() override {
        fsdevMountSdmc();
        memset(&g_status, 0, sizeof(g_status));
        g_status.ping_ms = -1;
        g_status.online = -1;
        LoadConfig();

        tsl::hlp::doWithSmSession([] {
            g_nsOk = R_SUCCEEDED(nsInitialize());
        });
        ConnectLdn();
        if (g_serviceOk) {
            if (R_FAILED(ldnMitmGetVersion(&g_ldnConfig, g_version))) strcpy(g_version, "?");
            lp_status_t st;
            g_lanplayOk = R_SUCCEEDED(ldnMitmGetLanPlayStatus(&g_ldnConfig, &st));
            if (g_lanplayOk) g_status = st;
        }
    }

    void exitServices() override {
        DisconnectLdn();
        if (g_nsOk) nsExit();
        fsdevUnmountDevice("sdmc");
    }

    void onShow() override {
        ConnectLdn();
        RefreshStatus();
    }

    /* Tesla keeps the overlay loaded while hidden: give the sysmodule its session back. */
    void onHide() override { DisconnectLdn(); }

    std::unique_ptr<tsl::Gui> loadInitialGui() override {
        return initially<MainGui>();
    }
};

int main(int argc, char **argv) {
    return tsl::loop<LanPlayOverlay>(argc, argv);
}
