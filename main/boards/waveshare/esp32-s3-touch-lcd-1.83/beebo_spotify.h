// Beebo as a Spotify voice remote: "Hey Beebo, play Christmas music" starts
// it on a speaker, phone or TV in the house. Music never plays on Beebo.
// Needs a Spotify Premium account (Spotify only allows remote control there).
//
// One-time setup (Dad, on a computer on the same Wi-Fi):
//   1. Ask Beebo to "set up Spotify". He shows his address, like 192.168.1.50.
//   2. Open http://<that address>/ and paste the Client ID of a Spotify
//      developer app whose Redirect URI is http://127.0.0.1:8888/callback.
//   3. Approve in Spotify. The browser then lands on a page that won't load;
//      copy that whole address back into Beebo's page. Done.
// Uses PKCE, so no client secret is stored. Tokens live in NVS "spotify".

#ifndef BEEBO_SPOTIFY_H_
#define BEEBO_SPOTIFY_H_

#include <cstring>
#include <string>

#include <cJSON.h>
#include <esp_http_server.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_random.h>
#include <esp_timer.h>

#include "board.h"
#include "mcp_server.h"
#include "settings.h"

namespace beebo {

static const char* const kSpotifyTag = "BeeboSpotify";
constexpr const char* kSpotifyRedirect = "http://127.0.0.1:8888/callback";
constexpr const char* kSpotifyScopes =
    "user-read-playback-state user-modify-playback-state user-read-currently-playing";

// ---- small helpers -------------------------------------------------------

inline std::string UrlEncode(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += (char)c;
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 15];
        }
    }
    return out;
}

inline std::string UrlDecode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '+') {
            out += ' ';
        } else if (in[i] == '%' && i + 2 < in.size()) {
            out += (char)strtol(in.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            out += in[i];
        }
    }
    return out;
}

// Value of key in "a=1&b=2" (also works on a full URL's query part).
inline std::string FormValue(const std::string& body, const std::string& key) {
    size_t pos = 0;
    while (pos < body.size()) {
        size_t amp = body.find_first_of("&?", pos);
        std::string part = body.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
        size_t eq = part.find('=');
        if (eq != std::string::npos && part.substr(0, eq) == key) {
            return UrlDecode(part.substr(eq + 1));
        }
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return "";
}

inline std::string HtmlEscape(const std::string& in) {
    std::string out;
    for (char c : in) {
        if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '&') out += "&amp;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}

// Minimal SHA-256 (for the PKCE code challenge).
inline void Sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
    static const uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                     0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    auto rotr = [](uint32_t x, int n) { return (x >> n) | (x << (32 - n)); };
    std::string msg((const char*)data, len);
    msg += (char)0x80;
    while (msg.size() % 64 != 56) msg += (char)0;
    uint64_t bits = (uint64_t)len * 8;
    for (int i = 7; i >= 0; i--) msg += (char)((bits >> (i * 8)) & 0xff);
    for (size_t off = 0; off < msg.size(); off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            const uint8_t* p = (const uint8_t*)msg.data() + off + i * 4;
            w[i] = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + mj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    for (int i = 0; i < 8; i++) {
        out[i * 4] = h[i] >> 24;
        out[i * 4 + 1] = h[i] >> 16;
        out[i * 4 + 2] = h[i] >> 8;
        out[i * 4 + 3] = h[i];
    }
}

inline std::string Base64Url(const uint8_t* d, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        out += t[(v >> 18) & 63];
        out += t[(v >> 12) & 63];
        if (i + 1 < n) out += t[(v >> 6) & 63];
        if (i + 2 < n) out += t[v & 63];
    }
    return out;
}

// ---- Spotify client ------------------------------------------------------

class Spotify {
public:
    void Register() {
        Load();
        auto& mcp = McpServer::GetInstance();

        mcp.AddTool(
            "self.music.spotify_play",
            "Play music on the family's Spotify (it plays on a speaker, phone or TV in the house, "
            "not on Beebo). query: what to play, e.g. 'Jingle Bell Rock', 'Taylor Swift', "
            "'Christmas hits'. kind: song, artist, playlist or album. Kid-friendly picks only.",
            PropertyList({Property("query", kPropertyTypeString),
                          Property("kind", kPropertyTypeString, std::string("song"))}),
            [this](const PropertyList& props) -> ReturnValue {
                return Play(props["query"].value<std::string>(), props["kind"].value<std::string>());
            });

        mcp.AddTool(
            "self.music.spotify_control",
            "Control the family's Spotify. action: pause, resume, next, previous, volume_up, "
            "volume_down, shuffle_on, shuffle_off, now_playing (say what's playing), speakers "
            "(list devices) or choose_speaker (with name: the only device to play on from now on; "
            "Dad wants Wade's Android tablet).",
            PropertyList({Property("action", kPropertyTypeString),
                          Property("name", kPropertyTypeString, std::string(""))}),
            [this](const PropertyList& props) -> ReturnValue {
                std::string action = props["action"].value<std::string>();
                if (action == "now_playing" || action == "what's playing") return NowPlaying();
                if (action == "speakers" || action == "devices") return Speakers();
                if (action == "choose_speaker") {
                    std::string name = props["name"].value<std::string>();
                    if (name.empty()) return std::string("which device? give part of its name");
                    speaker_ = name;
                    Settings st("spotify", true);
                    st.SetString("speaker", speaker_);
                    return std::string("Beebo will play music only on '") + speaker_ + "' from now on";
                }
                return Control(action);
            });

        mcp.AddTool(
            "self.beebo.setup_page",
            "Only when Dad asks to set up Spotify, messages to Dad, or Beebo's setup page: opens "
            "Beebo's setup page and returns the web address Dad should open on a computer on the "
            "same Wi-Fi.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue { return StartSetup(); });
    }

    bool connected() const { return !refresh_.empty() && !client_id_.empty(); }

private:
    std::string client_id_, refresh_, speaker_, verifier_;
    std::string access_;
    int64_t access_expiry_us_ = 0;
    httpd_handle_t server_ = nullptr;
    int64_t server_started_us_ = 0;
    esp_timer_handle_t stop_timer_ = nullptr;

    void Load() {
        Settings st("spotify", false);
        client_id_ = st.GetString("client_id", "");
        refresh_ = st.GetString("refresh", "");
        speaker_ = st.GetString("speaker", "");
    }

    static constexpr const char* kNotSetUp =
        "Spotify isn't connected yet. Ask Dad to say 'Hey Beebo, set up Spotify'.";

    // One HTTPS request. Returns the status code (or -1) and fills body.
    int Request(const std::string& method, const std::string& url, const std::string& content,
                std::string& body, bool form = false, bool auth = true) {
        auto http = Board::GetInstance().GetNetwork()->CreateHttp(3);
        http->SetTimeout(8000);
        if (auth) http->SetHeader("Authorization", "Bearer " + access_);
        if (method != "GET") {
            http->SetHeader("Content-Type",
                            form ? "application/x-www-form-urlencoded" : "application/json");
            http->SetContent(std::string(content));
        }
        if (auto opened = http->Open(method, url); !opened) {
            ESP_LOGW(kSpotifyTag, "open failed: %s", opened.error().ToString().c_str());
            return -1;
        }
        auto status = http->GetStatusCode();
        int code = status ? *status : -1;
        body = http->ReadAll();
        http->Close();
        if (code >= 300) ESP_LOGW(kSpotifyTag, "%s %s -> %d %.200s", method.c_str(), url.c_str(), code, body.c_str());
        return code;
    }

    bool SaveTokens(const std::string& json, std::string& err) {
        cJSON* root = cJSON_Parse(json.c_str());
        if (root == nullptr) {
            err = "bad answer from Spotify";
            return false;
        }
        cJSON* at = cJSON_GetObjectItem(root, "access_token");
        cJSON* rt = cJSON_GetObjectItem(root, "refresh_token");
        cJSON* ex = cJSON_GetObjectItem(root, "expires_in");
        bool ok = cJSON_IsString(at);
        if (ok) {
            access_ = at->valuestring;
            int secs = cJSON_IsNumber(ex) ? ex->valueint : 3600;
            access_expiry_us_ = esp_timer_get_time() + (int64_t)(secs - 120) * 1000000;
            if (cJSON_IsString(rt)) {  // PKCE refresh tokens rotate: keep the newest
                refresh_ = rt->valuestring;
                Settings st("spotify", true);
                st.SetString("refresh", refresh_);
            }
        } else {
            cJSON* e = cJSON_GetObjectItem(root, "error_description");
            err = cJSON_IsString(e) ? e->valuestring : "Spotify said no";
        }
        cJSON_Delete(root);
        return ok;
    }

    bool EnsureToken(std::string& err) {
        if (!connected()) {
            err = kNotSetUp;
            return false;
        }
        if (!access_.empty() && esp_timer_get_time() < access_expiry_us_) return true;
        std::string body;
        int code = Request("POST", "https://accounts.spotify.com/api/token",
                           "grant_type=refresh_token&refresh_token=" + UrlEncode(refresh_) +
                               "&client_id=" + UrlEncode(client_id_),
                           body, true, false);
        if (code == 200) return SaveTokens(body, err);
        if (code == 400) {
            err = "Spotify needs to be reconnected. Ask Dad to say 'Hey Beebo, set up Spotify'.";
        } else {
            err = "couldn't reach Spotify right now";
        }
        return false;
    }

    // Pick the device to play on: saved favorite, else the active one, else the first.
    bool PickDevice(std::string& id, std::string& name, std::string& err) {
        std::string body;
        int code = Request("GET", "https://api.spotify.com/v1/me/player/devices", "", body);
        if (code != 200) {
            err = "couldn't get the list of Spotify speakers";
            return false;
        }
        cJSON* root = cJSON_Parse(body.c_str());
        cJSON* devices = root ? cJSON_GetObjectItem(root, "devices") : nullptr;
        cJSON *fav = nullptr, *active = nullptr, *first = nullptr, *d = nullptr;
        cJSON_ArrayForEach(d, devices) {
            cJSON* n = cJSON_GetObjectItem(d, "name");
            cJSON* restricted = cJSON_GetObjectItem(d, "is_restricted");
            if (cJSON_IsTrue(restricted) || !cJSON_IsString(n)) continue;
            if (!first) first = d;
            if (cJSON_IsTrue(cJSON_GetObjectItem(d, "is_active")) && !active) active = d;
            if (!speaker_.empty() && !fav && strcasestr(n->valuestring, speaker_.c_str())) fav = d;
        }
        // With a favorite chosen, play only there (never on someone else's phone or speaker).
        if (!speaker_.empty() && !fav) {
            cJSON_Delete(root);
            err = "Wade's " + speaker_ + " isn't showing up in Spotify. Open the Spotify app on it "
                  "(logged in to Dad's account), then ask again";
            return false;
        }
        cJSON* pick = fav ? fav : (active ? active : first);
        if (pick) {
            cJSON* pid = cJSON_GetObjectItem(pick, "id");
            if (cJSON_IsString(pid)) id = pid->valuestring;
            name = cJSON_GetObjectItem(pick, "name")->valuestring;
        }
        cJSON_Delete(root);
        if (!pick) {
            err = "no Spotify speaker is turned on. Open Spotify on a phone, speaker or TV first, "
                  "then ask again";
            return false;
        }
        return true;
    }

    ReturnValue Play(const std::string& query, std::string kind) {
        std::string err;
        if (!EnsureToken(err)) return err;
        if (kind != "artist" && kind != "playlist" && kind != "album") kind = "track";

        std::string body;
        int code = Request("GET",
                           "https://api.spotify.com/v1/search?type=" + kind +
                               "&market=from_token&limit=10&q=" + UrlEncode(query),
                           "", body);
        if (code != 200) return std::string("Spotify search didn't work right now");

        std::string uri, title;
        cJSON* root = cJSON_Parse(body.c_str());
        cJSON* group = root ? cJSON_GetObjectItem(root, (kind + "s").c_str()) : nullptr;
        cJSON* items = group ? cJSON_GetObjectItem(group, "items") : nullptr;
        cJSON* it = nullptr;
        cJSON_ArrayForEach(it, items) {
            if (!cJSON_IsObject(it)) continue;  // playlists can come back as null
            if (cJSON_IsTrue(cJSON_GetObjectItem(it, "explicit"))) continue;  // kid-safe
            cJSON* u = cJSON_GetObjectItem(it, "uri");
            cJSON* n = cJSON_GetObjectItem(it, "name");
            if (!cJSON_IsString(u) || !cJSON_IsString(n)) continue;
            uri = u->valuestring;
            title = n->valuestring;
            cJSON* artists = cJSON_GetObjectItem(it, "artists");
            cJSON* a0 = cJSON_GetArrayItem(artists, 0);
            cJSON* an = a0 ? cJSON_GetObjectItem(a0, "name") : nullptr;
            if (cJSON_IsString(an)) title += std::string(" by ") + an->valuestring;
            break;
        }
        cJSON_Delete(root);
        if (uri.empty()) return std::string("couldn't find a kid-friendly match for '") + query + "'";

        std::string dev_id, dev_name;
        if (!PickDevice(dev_id, dev_name, err)) return err;
        std::string target = dev_id.empty() ? "" : "?device_id=" + dev_id;
        std::string payload = kind == "track" ? "{\"uris\":[\"" + uri + "\"]}"
                                              : "{\"context_uri\":\"" + uri + "\"}";
        code = Request("PUT", "https://api.spotify.com/v1/me/player/play" + target,
                       payload, body);
        if (code == 200 || code == 202 || code == 204) {
            return std::string("now playing ") + title + " on " + dev_name;
        }
        if (code == 403) return std::string("Spotify only allows this with Premium");
        return std::string("Spotify wouldn't start playing on ") + dev_name;
    }

    ReturnValue Control(const std::string& action) {
        std::string err;
        if (!EnsureToken(err)) return err;
        std::string body;
        const std::string base = "https://api.spotify.com/v1/me/player";
        int code = -1;
        if (action == "pause") {
            code = Request("PUT", base + "/pause", "", body);
        } else if (action == "resume" || action == "play") {
            code = Request("PUT", base + "/play", "", body);
        } else if (action == "next" || action == "skip") {
            code = Request("POST", base + "/next", "", body);
        } else if (action == "previous" || action == "back") {
            code = Request("POST", base + "/previous", "", body);
        } else if (action == "shuffle_on" || action == "shuffle_off") {
            code = Request("PUT", base + "/shuffle?state=" +
                                      std::string(action == "shuffle_on" ? "true" : "false"),
                           "", body);
        } else if (action == "volume_up" || action == "volume_down") {
            if (Request("GET", base, "", body) != 200) return std::string("nothing is playing");
            int vol = 50;
            cJSON* root = cJSON_Parse(body.c_str());
            cJSON* dev = root ? cJSON_GetObjectItem(root, "device") : nullptr;
            cJSON* v = dev ? cJSON_GetObjectItem(dev, "volume_percent") : nullptr;
            if (cJSON_IsNumber(v)) vol = v->valueint;
            cJSON_Delete(root);
            vol += action == "volume_up" ? 15 : -15;
            vol = vol < 0 ? 0 : (vol > 100 ? 100 : vol);
            code = Request("PUT", base + "/volume?volume_percent=" + std::to_string(vol), "", body);
            if (code >= 200 && code < 300) return std::string("volume is now ") + std::to_string(vol);
        } else {
            return std::string("unknown action; use pause, resume, next, previous, volume_up, "
                               "volume_down, shuffle_on or shuffle_off");
        }
        if (code >= 200 && code < 300) return std::string("done: ") + action;
        if (code == 404) return std::string("nothing is playing on Spotify right now");
        return std::string("Spotify didn't do that right now");
    }

    ReturnValue NowPlaying() {
        std::string err;
        if (!EnsureToken(err)) return err;
        std::string body;
        int code = Request("GET", "https://api.spotify.com/v1/me/player/currently-playing", "", body);
        if (code == 204) return std::string("nothing is playing right now");
        if (code != 200) return std::string("couldn't check Spotify right now");
        std::string out = "nothing is playing right now";
        cJSON* root = cJSON_Parse(body.c_str());
        cJSON* item = root ? cJSON_GetObjectItem(root, "item") : nullptr;
        cJSON* n = item ? cJSON_GetObjectItem(item, "name") : nullptr;
        if (cJSON_IsString(n)) {
            out = std::string("playing ") + n->valuestring;
            cJSON* a0 = cJSON_GetArrayItem(cJSON_GetObjectItem(item, "artists"), 0);
            cJSON* an = a0 ? cJSON_GetObjectItem(a0, "name") : nullptr;
            if (cJSON_IsString(an)) out += std::string(" by ") + an->valuestring;
            if (cJSON_IsFalse(cJSON_GetObjectItem(root, "is_playing"))) out += " (paused)";
        }
        cJSON_Delete(root);
        return out;
    }

    ReturnValue Speakers() {
        std::string err;
        if (!EnsureToken(err)) return err;
        std::string body;
        if (Request("GET", "https://api.spotify.com/v1/me/player/devices", "", body) != 200) {
            return std::string("couldn't get the speaker list");
        }
        std::string out;
        cJSON* root = cJSON_Parse(body.c_str());
        cJSON* d = nullptr;
        cJSON* list = root ? cJSON_GetObjectItem(root, "devices") : nullptr;
        cJSON_ArrayForEach(d, list) {
            cJSON* n = cJSON_GetObjectItem(d, "name");
            if (!cJSON_IsString(n)) continue;
            out += std::string(out.empty() ? "" : ", ") + n->valuestring;
            if (cJSON_IsTrue(cJSON_GetObjectItem(d, "is_active"))) out += " (playing now)";
        }
        cJSON_Delete(root);
        if (out.empty()) out = "no Spotify speakers are on right now";
        if (!speaker_.empty()) out += "; Beebo's favorite: " + speaker_;
        return out;
    }

    // ---- Setup web page ----

    static std::string LocalIp() {
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        esp_netif_ip_info_t info = {};
        if (netif == nullptr || esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0) {
            return "";
        }
        char buf[20];
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&info.ip));
        return buf;
    }

    ReturnValue StartSetup() {
        std::string ip = LocalIp();
        if (ip.empty()) return std::string("Beebo isn't on Wi-Fi, so setup can't start");
        // httpd default limit is 8 URI handlers; we use 4.
        if (server_ == nullptr) {
            httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
            cfg.stack_size = 10240;
            cfg.lru_purge_enable = true;
            if (httpd_start(&server_, &cfg) != ESP_OK) {
                server_ = nullptr;
                return std::string("couldn't start the setup page");
            }
            httpd_uri_t pages[] = {
                {.uri = "/", .method = HTTP_GET, .handler = &Spotify::PageRoot, .user_ctx = this},
                {.uri = "/start", .method = HTTP_POST, .handler = &Spotify::PageStart, .user_ctx = this},
                {.uri = "/finish", .method = HTTP_POST, .handler = &Spotify::PageFinish, .user_ctx = this},
                {.uri = "/ntfy", .method = HTTP_POST, .handler = &Spotify::PageNtfy, .user_ctx = this},
            };
            for (auto& p : pages) httpd_register_uri_handler(server_, &p);
        }
        // The page closes by itself after 15 minutes.
        if (stop_timer_ == nullptr) {
            esp_timer_create_args_t args = {};
            args.callback = [](void* arg) {
                auto* self = static_cast<Spotify*>(arg);
                if (self->server_) {
                    httpd_stop(self->server_);
                    self->server_ = nullptr;
                }
            };
            args.arg = this;
            args.name = "beebo_setup";
            esp_timer_create(&args, &stop_timer_);
        }
        if (stop_timer_) {
            esp_timer_stop(stop_timer_);
            esp_timer_start_once(stop_timer_, 15LL * 60 * 1000000);
        }
        server_started_us_ = esp_timer_get_time();
        std::string url = "http://" + ip + "/";
        Board::GetInstance().GetDisplay()->ShowNotification(url.c_str(), 60000);
        return std::string("Setup page is open. Tell Dad to open ") + url +
               " on a computer on the same Wi-Fi (it's on my screen too).";
    }

    static std::string ReadBody(httpd_req_t* req) {
        std::string body;
        if (req->content_len > 4096) return body;
        body.resize(req->content_len);
        size_t got = 0;
        while (got < req->content_len) {
            int r = httpd_req_recv(req, &body[got], req->content_len - got);
            if (r <= 0) return "";
            got += r;
        }
        return body;
    }

    static esp_err_t SendPage(httpd_req_t* req, const std::string& inner) {
        std::string html =
            "<!DOCTYPE html><html><head><meta charset=utf-8><meta name=viewport "
            "content='width=device-width,initial-scale=1'><title>Beebo + Spotify</title><style>"
            "body{font:17px system-ui;background:#05070d;color:#eaf6ff;max-width:560px;margin:auto;"
            "padding:24px}input{width:100%;padding:10px;font-size:16px;box-sizing:border-box}"
            "button{margin-top:12px;padding:12px 20px;font-size:17px;background:#38e1ff;border:0;"
            "border-radius:10px}code{color:#38e1ff}</style></head><body><h1>Beebo + Spotify</h1>" +
            inner + "</body></html>";
        httpd_resp_set_type(req, "text/html");
        return httpd_resp_send(req, html.c_str(), html.size());
    }

    static esp_err_t PageRoot(httpd_req_t* req) {
        auto* self = static_cast<Spotify*>(req->user_ctx);
        std::string inner;
        if (self->connected()) inner += "<p><b>Spotify is connected.</b> You can reconnect below.</p>";
        inner +=
            "<h2>Step 1</h2><p>Paste your Spotify app's <b>Client ID</b>. The app's Redirect URI "
            "must be <code>http://127.0.0.1:8888/callback</code>.</p><form method=post "
            "action=/start><input name=client_id id=client_id value=\"" +
            HtmlEscape(self->client_id_) +
            "\"><button id=connect>Connect to Spotify</button></form>"
            "<h2>Step 2</h2><p>After you approve, the browser lands on a page that won't load. "
            "Copy that whole address and paste it here.</p><form method=post action=/finish>"
            "<input name=url id=url placeholder='http://127.0.0.1:8888/callback?code=...'>"
            "<button id=finish>Finish</button></form>";
        {
            Settings st("beebo", false);
            inner += "<h2>Messages from Wade</h2><p>Each person installs the free <b>ntfy</b> app, "
                     "taps +, and subscribes to their own private topic name below. Leave a box "
                     "empty to keep what's saved.</p><form method=post action=/ntfy>";
            static const char* kWho[4][2] = {{"ntfy", "Matt (Dad)"}, {"ntfy_mom", "Alyson (Mom)"},
                                             {"ntfy_cath", "Catherine"}, {"ntfy_ellen", "Ellen"}};
            for (auto& w : kWho) {
                bool has = !st.GetString(w[0], "").empty();
                inner += std::string("<p>") + w[1] + (has ? " <b>(set up)</b>" : "") +
                         "<br><input name=" + w[0] + " id=" + w[0] + " placeholder='private topic name'></p>";
            }
            inner += "<button id=save_topic>Save</button></form>";
        }
        return SendPage(req, inner);
    }

    static esp_err_t PageNtfy(httpd_req_t* req) {
        std::string body = ReadBody(req);
        static const char* kKeys[4] = {"ntfy", "ntfy_mom", "ntfy_cath", "ntfy_ellen"};
        Settings st("beebo", true);
        int saved = 0;
        for (const char* key : kKeys) {
            std::string topic = FormValue(body, key);
            if (topic.empty()) continue;
            bool ok = topic.size() >= 8 && topic.size() <= 64;
            for (char c : topic) {
                if (!isalnum((unsigned char)c) && c != '-' && c != '_') ok = false;
            }
            if (!ok) {
                return SendPage(req, "<p>Topic names need 8 to 64 letters, numbers, dashes or "
                                     "underscores. <a href=/>Back</a></p>");
            }
            st.SetString(key, topic);
            saved++;
        }
        return SendPage(req, "<p id=done><b>Saved " + std::to_string(saved) +
                                 ".</b> Wade can now say \"Hey Beebo, tell Mom ...\". <a href=/>Back</a></p>");
    }

    static esp_err_t PageStart(httpd_req_t* req) {
        auto* self = static_cast<Spotify*>(req->user_ctx);
        std::string id = FormValue(ReadBody(req), "client_id");
        id.erase(0, id.find_first_not_of(" \t\r\n"));
        id.erase(id.find_last_not_of(" \t\r\n") + 1);
        if (id.size() < 16 || id.size() > 64) return SendPage(req, "<p>That Client ID doesn't look right. <a href=/>Back</a></p>");
        self->client_id_ = id;
        {
            Settings st("spotify", true);
            st.SetString("client_id", id);
        }
        static const char* chars =
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
        self->verifier_.clear();
        for (int i = 0; i < 64; i++) self->verifier_ += chars[esp_random() % 66];
        uint8_t digest[32];
        Sha256((const uint8_t*)self->verifier_.data(), self->verifier_.size(), digest);
        std::string url = "https://accounts.spotify.com/authorize?response_type=code&client_id=" +
                          UrlEncode(id) + "&scope=" + UrlEncode(kSpotifyScopes) +
                          "&redirect_uri=" + UrlEncode(kSpotifyRedirect) +
                          "&code_challenge_method=S256&code_challenge=" + Base64Url(digest, 32);
        httpd_resp_set_status(req, "302 Found");
        httpd_resp_set_hdr(req, "Location", url.c_str());
        return httpd_resp_send(req, nullptr, 0);
    }

    static esp_err_t PageFinish(httpd_req_t* req) {
        auto* self = static_cast<Spotify*>(req->user_ctx);
        std::string pasted = FormValue(ReadBody(req), "url");
        std::string code = FormValue(pasted.substr(pasted.find('?') == std::string::npos ? 0 : pasted.find('?') + 1), "code");
        if (code.empty() || self->verifier_.empty()) {
            return SendPage(req, "<p>I couldn't find the code. Start again from Step 1. <a href=/>Back</a></p>");
        }
        std::string body;
        int status = self->Request("POST", "https://accounts.spotify.com/api/token",
                                   "grant_type=authorization_code&code=" + UrlEncode(code) +
                                       "&redirect_uri=" + UrlEncode(kSpotifyRedirect) +
                                       "&client_id=" + UrlEncode(self->client_id_) +
                                       "&code_verifier=" + UrlEncode(self->verifier_),
                                   body, true, false);
        std::string err;
        if (status == 200 && self->SaveTokens(body, err) && !self->refresh_.empty()) {
            self->verifier_.clear();
            return SendPage(req, "<p id=done><b>All set!</b> Say \"Hey Beebo, play some music.\" "
                                 "You can close this page.</p>");
        }
        return SendPage(req, "<p>Spotify didn't accept that (" + HtmlEscape(err.empty() ? std::to_string(status) : err) +
                                 "). Start again from Step 1. <a href=/>Back</a></p>");
    }
};

}  // namespace beebo

#endif  // BEEBO_SPOTIFY_H_
