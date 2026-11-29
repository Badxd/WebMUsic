#include "webapi.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <set>

#include "roomstate.hpp"
#include "../cmd/common.hpp"
#include "../cmd/webplay.hpp"
#include "../core/calls.hpp"
#include "../core/config.hpp"
#include "../core/queue.hpp"
#include "../core/util.hpp"
#include "../db/db.hpp"
#include "../mtp/crypto.hpp"
#include "../platforms/yt.hpp"
#include "../tg/client.hpp"

namespace bot::net::webapi {
namespace {

using i64 = std::int64_t;

// ── HMAC-SHA256 on top of the project's OpenSSL sha256 ──────────────────
std::vector<std::uint8_t> hmac_sha256(const std::vector<std::uint8_t>& key_in, const std::string& msg) {
    std::vector<std::uint8_t> key = key_in;
    if (key.size() > 64) key = mtp::crypto::sha256(key.data(), key.size());
    key.resize(64, 0);
    std::vector<std::uint8_t> inner(64), outer(64);
    for (int i = 0; i < 64; ++i) { inner[i] = key[i] ^ 0x36; outer[i] = key[i] ^ 0x5c; }
    inner.insert(inner.end(), msg.begin(), msg.end());
    auto ih = mtp::crypto::sha256(inner.data(), inner.size());
    outer.insert(outer.end(), ih.begin(), ih.end());
    return mtp::crypto::sha256(outer.data(), outer.size());
}

std::string hex(const std::vector<std::uint8_t>& b) {
    static const char* d = "0123456789abcdef";
    std::string s;
    for (auto c : b) { s += d[c >> 4]; s += d[c & 15]; }
    return s;
}

std::string pct_decode(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() + 0 && std::isxdigit((unsigned char)s[i + 1]) && std::isxdigit((unsigned char)s[i + 2])) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else if (s[i] == '+') out += ' ';
        else out += s[i];
    }
    return out;
}

std::string plain(const std::string& s, size_t max = 60) {
    std::string out;
    bool tag = false;
    for (char c : s) { if (c == '<') tag = true; else if (c == '>') tag = false; else if (!tag) out += c; }
    const std::pair<const char*, const char*> ents[] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&amp;", "&"}};
    for (const auto& e : ents) {
        std::string from = e.first, to = e.second;
        for (size_t p = 0; (p = out.find(from, p)) != std::string::npos; p += to.size()) out.replace(p, from.size(), to);
    }
    return util::truncate(out, max);
}

i64 now_ms() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

// ── permissions (30 s cache, an admin is dropped only after two failed checks) ─
bool admin_cached(i64 chat, i64 user) {
    struct E { bool v = false; int miss = 0; std::chrono::steady_clock::time_point at{}; };
    static std::mutex m;
    static std::map<std::pair<i64, i64>, E> cache;
    auto now = std::chrono::steady_clock::now();
    { std::lock_guard<std::mutex> g(m); auto it = cache.find({chat, user}); if (it != cache.end() && now - it->second.at < std::chrono::seconds(30)) return it->second.v; }
    bool fresh = false;
    try { fresh = is_admin(chat, user); } catch (...) {}
    std::lock_guard<std::mutex> g(m);
    E& e = cache[{chat, user}];
    if (fresh) { e.v = true; e.miss = 0; } else if (e.v && ++e.miss < 2) {} else { e.v = false; e.miss = 0; }
    e.at = now;
    return e.v;
}

struct Perm { bool admin = false, auth = false, control = false, play = false; };

Perm perms(i64 chat, i64 user) {
    Perm p;
    if (!user) return p;
    p.admin = chat > 0 ? chat == user : admin_cached(chat, user);
    try { p.auth = db().is_auth(chat, user); } catch (...) {}
    const bool sudo = is_sudo(user);
    int mode = 0;
    try { mode = db().get_admin_mode(chat); } catch (...) {}
    p.control = sudo || p.admin || mode == 2 || (mode == 0 && p.auth);
    bool restricted = false;
    try { restricted = db().get_play_mode(chat); } catch (...) {}
    p.play = !restricted || sudo || p.admin || p.auth;
    return p;
}

Person person_of(const Viewer& v) {
    Person p;
    p.user_id = v.id;
    p.name = util::trim(v.first + " " + v.last);
    if (p.name.empty()) p.name = v.username.empty() ? "Guest" : "@" + v.username;
    p.username = v.username;
    p.photo_url = v.photo;
    return p;
}

json event(const std::string& name, json data, const json& msg = json::object()) {
    json e = {{"event", name}, {"data", std::move(data)}};
    if (msg.contains("requestId")) e["requestId"] = msg["requestId"];
    return e;
}
json error(const std::string& text, const json& msg, const std::string& code = "") {
    json e = event("error", text, msg);
    if (msg.contains("type")) e["command"] = msg["type"];
    if (!code.empty()) e["code"] = code;
    return e;
}
json ack(const json& msg) { json e = {{"event", "ack"}}; if (msg.contains("requestId")) e["requestId"] = msg["requestId"]; return e; }

json track_json(const TrackPtr& t, i64 chat, bool current) {
    std::string audio;
    if (current) {
        if (util::starts_with(t->file_path, "http")) audio = t->file_path;
        else if (!t->file_path.empty()) audio = "/api/stream/" + std::to_string(chat) + "?v=" + t->id;
    }
    json j = {{"ready", !current || !audio.empty()}, {"id", t->id}, {"title", t->title}, {"artist", t->channel_name},
              {"duration", t->duration_sec}, {"thumbnail", t->thumbnail}, {"platform", "youtube"},
              {"user", plain(t->user)}, {"url", t->url}};
    if (!audio.empty()) j["audioUrl"] = audio;
    return j;
}

json room_state(i64 chat, const Viewer& v) {
    if (v.id) touch_listener(chat, person_of(v));
    const bool live = db().get_call(chat);
    auto q = queue().get_queue(chat);
    TrackPtr cur = (live && !q.empty()) ? q.front() : nullptr;

    json track = nullptr, waiting = json::array();
    std::string status = "stopped";
    double pos = 0;
    if (cur) {
        track = track_json(cur, chat, true);
        status = cur->paused_at_ms ? "paused" : "playing";
        pos = cur->position();
        for (size_t i = 1; i < q.size(); ++i) if (q[i]) waiting.push_back(track_json(q[i], chat, false));
    }
    json listeners = json::array();
    for (auto& p : get_listeners(chat)) {
        listeners.push_back({{"userId", p.user_id}, {"firstName", p.name}, {"username", p.username}, {"photoUrl", p.photo_url},
                             {"isAdmin", chat > 0 ? chat == p.user_id : admin_cached(chat, p.user_id)}});
    }
    int mode = 0; bool restricted = false, cmddel = false; int clean = 0;
    try { mode = db().get_admin_mode(chat); restricted = db().get_play_mode(chat); cmddel = db().get_cmd_delete(chat); clean = db().get_clean_mode(chat); } catch (...) {}
    json settings = {{"restrictedPlay", restricted}, {"adminMode", mode == 2 ? "everyone" : "admins"}, {"cmdDelete", cmddel},
                     {"autoDelete", clean > 0}, {"autoDeleteMinutes", clean > 0 ? clean : 10}, {"language", db().get_lang(chat)}};
    return {{"revision", 0}, {"roomId", chat}, {"track", track},
            {"playback", {{"status", status}, {"position", pos}, {"serverTime", now_ms()}}},
            {"queue", waiting}, {"listeners", listeners}, {"loop", db().get_loop(chat)}, {"autoplay", db().get_autoplay(chat)},
            {"chatEnabled", true}, {"chatCooldown", 1}, {"chatSettings", settings},
            {"vc", {{"revision", 0}, {"roomId", chat}, {"muteNewParticipants", false}, {"participants", json::array()}}}};
}

json user_info(i64 chat, const Viewer& v) {
    Perm p = perms(chat, v.id);
    return {{"userId", v.id}, {"isAdmin", p.admin}, {"isAuth", p.auth}, {"canControl", p.control}, {"canPlay", p.play},
            {"allowsWriteToPM", true},
            {"limits", {{"maxTrackDuration", config().DURATION_LIMIT}, {"maxSearchLength", 200}, {"maxPlaylistNameLength", 40},
                        {"maxChatMessageLength", 300}, {"maxPasscodeLength", 32}, {"maxPlaylists", 1}}}};
}

json chat_json(const ChatMsg& m, i64 chat) {
    return {{"id", std::to_string(m.ts_ms) + "-" + std::to_string(m.person.user_id)}, {"userId", m.person.user_id},
            {"sender", m.person.name}, {"photoUrl", m.person.photo_url}, {"text", m.text}, {"timestamp", m.ts_ms},
            {"isAdmin", chat > 0 ? chat == m.person.user_id : admin_cached(chat, m.person.user_id)}};
}

json chat_history(i64 chat) {
    json arr = json::array();
    for (auto& m : get_chat_log(chat, 100)) arr.push_back(chat_json(m, chat));
    return {{"messages", arr}};
}

json search_json(const std::string& q) {
    json out = json::array();
    try {
        for (auto& j : yt().search_many(q)) {
            int dur = j.value("duration", 0);
            if (dur > config().DURATION_LIMIT) continue;
            std::string id = j.value("id", "");
            out.push_back({{"id", id}, {"title", j.value("title", "")}, {"artist", j.value("channel", "")}, {"duration", dur},
                           {"thumbnail", "https://i.ytimg.com/vi/" + id + "/hqdefault.jpg"}, {"platform", "youtube"},
                           {"url", "https://www.youtube.com/watch?v=" + id}});
        }
    } catch (...) {}
    return out;
}

json playlist_json(i64 user) {
    json songs = json::array();
    for (auto& it : db().get_playlist(user))
        songs.push_back({{"track_id", it.id}, {"name", it.title}, {"artist", it.channel}, {"duration", it.duration_sec},
                         {"thumbnail", "https://i.ytimg.com/vi/" + it.id + "/hqdefault.jpg"}, {"platform", "youtube"},
                         {"url", "https://www.youtube.com/watch?v=" + it.id}});
    return {{"playlists", json::array({json{{"id", "main"}, {"name", "My playlist"}, {"user_id", user}, {"songs", songs}}})}};
}

std::mutex g_chat_mu;
std::map<std::pair<i64, i64>, i64> g_last_chat;
std::set<std::pair<i64, i64>> g_logged_join;

void log_join(i64 chat, const Viewer& v) {
    {
        std::lock_guard<std::mutex> g(g_chat_mu);
        if (!g_logged_join.insert({chat, v.id}).second) return;
    }
    try {
        if (!config().LOGGER_ID || !db().is_logger() || chat == config().LOGGER_ID) return;
        std::string who = "<a href=\"tg://user?id=" + std::to_string(v.id) + "\">" + util::html_escape(person_of(v).name) + "</a>";
        tg::client().send_message(config().LOGGER_ID, "🌐 <b>Web player</b>\n<b>Chat:</b> <code>" + std::to_string(chat) + "</code> " +
                                  util::html_escape(get_chat_title(chat)) + "\n<b>User:</b> " + who + " (<code>" + std::to_string(v.id) + "</code>)");
    } catch (...) {}
}

User tg_user(const Viewer& v) {
    User u;
    u.id = v.id; u.first_name = person_of(v).name; u.username = v.username;
    return u;
}

}  // namespace

Viewer verify(const std::string& raw) {
    Viewer v;
    if (raw.empty() || raw.size() > 8192) return v;
    std::map<std::string, std::string> kv;
    size_t i = 0;
    while (i <= raw.size()) {
        size_t amp = raw.find('&', i);
        std::string part = raw.substr(i, amp == std::string::npos ? std::string::npos : amp - i);
        size_t eq = part.find('=');
        if (eq != std::string::npos) kv[pct_decode(part.substr(0, eq))] = pct_decode(part.substr(eq + 1));
        if (amp == std::string::npos) break;
        i = amp + 1;
    }
    auto h = kv.find("hash");
    if (h == kv.end()) return v;
    std::string check;
    for (auto& [k, val] : kv) { if (k == "hash") continue; if (!check.empty()) check += '\n'; check += k + "=" + val; }
    const std::string wad = "WebAppData";
    auto secret = hmac_sha256(std::vector<std::uint8_t>(wad.begin(), wad.end()), config().BOT_TOKEN);
    const std::string expect = hex(hmac_sha256(secret, check));
    if (expect.size() != h->second.size()) return v;
    unsigned diff = 0;
    for (size_t k = 0; k < expect.size(); ++k) diff |= static_cast<unsigned char>(expect[k] ^ h->second[k]);
    if (diff) return v;
    try {
        long long age = now_ms() / 1000 - std::stoll(kv["auth_date"]);
        if (age > 86400 || age < -300) return v;
        json u = json::parse(kv["user"]);
        v.id = u.value("id", 0LL);
        v.first = u.value("first_name", ""); v.last = u.value("last_name", "");
        v.username = u.value("username", ""); v.photo = u.value("photo_url", "");
    } catch (...) { return Viewer{}; }
    v.ok = v.id > 0;
    return v;
}

json search(const std::string& q) {
    return {{"results", search_json(q)}, {"maxDuration", config().DURATION_LIMIT}};
}

json discovery(const json& body) {
    static std::mutex mu;
    static std::map<std::string, std::pair<i64, json>> cache;
    std::string artist, title = "Trending now", query = "trending songs";
    if (body.contains("seeds") && body["seeds"].is_array() && !body["seeds"].empty()) {
        artist = util::trim(body["seeds"][0].value("artist", ""));
        if (!artist.empty()) { query = artist + " songs"; title = "More from " + artist; }
    }
    {
        std::lock_guard<std::mutex> g(mu);
        auto it = cache.find(query);
        if (it != cache.end() && now_ms() - it->second.first < 600000) return it->second.second;
    }
    json trending = json::array();
    try {
        for (auto& j : yt().search_many(query)) {
            std::string id = j.value("id", "");
            if (id.empty()) continue;
            trending.push_back({{"id", id}, {"title", j.value("title", "")}, {"channel", j.value("channel", "")},
                                {"thumbnail", "https://i.ytimg.com/vi/" + id + "/hqdefault.jpg"}, {"platform", "youtube"},
                                {"url", "https://www.youtube.com/watch?v=" + id}, {"duration", j.value("duration", 0)}});
            if (trending.size() >= 9) break;
        }
    } catch (...) {}
    json out = {{"home", json::array()}, {"trending", trending}, {"trendingTitle", title}, {"charts", json::array()},
                {"languages", json::array()}, {"artists", json::array()}, {"albums", json::array()},
                {"playlists", json::array()}, {"mixes", json::array()}};
    if (!trending.empty()) { std::lock_guard<std::mutex> g(mu); cache[query] = {now_ms(), out}; }
    return out;
}

json sync(long long chat, const Viewer& v) {
    json ev = json::array();
    ev.push_back(event("room_state", room_state(chat, v)));
    ev.push_back(event("user_info", user_info(chat, v)));
    json msgs = json::array();
    for (auto& m : get_chat_log(chat, 100)) msgs.push_back(chat_json(m, chat));
    return {{"events", ev}, {"chat", msgs}, {"serverTime", now_ms()}};
}

json rpc(long long chat, const Viewer& v, const json& msg) {
    json ev = json::array();
    const std::string type = msg.value("type", "");
    Perm p = perms(chat, v.id);
    auto deny = [&](const char* t) { ev.push_back(error(t, msg)); return json{{"events", ev}}; };
    auto need_control = [&]() { return p.control; };
    try {
        if (type == "join") {
            log_join(chat, v);
            ev.push_back(event("user_info", user_info(chat, v)));
            ev.push_back(event("chat_history", chat_history(chat)));
            ev.push_back(event("room_state", room_state(chat, v)));
        } else if (type == "get_chat_settings") {
            ev.push_back(event("user_info", user_info(chat, v)));
            ev.push_back(event("room_state", room_state(chat, v)));
            ev.push_back(ack(msg));
        } else if (type == "search") {
            ev.push_back(event("search_results", json{{"query", msg.value("query", "")}, {"results", search_json(msg.value("query", ""))}}, msg));
        } else if (type == "mix" || type == "recommendations") {
            json tr = msg.contains("track") && msg["track"].is_object() ? msg["track"] : json::object();
            std::string url = tr.value("url", ""), id = tr.value("id", "");
            // the page matches the answer to its request by this exact query string
            std::string query = (tr.value("platform", "") != "telegram" && !url.empty()) ? url
                                : util::trim(tr.value("title", "") + " " + tr.value("artist", ""));
            if (query.empty()) query = msg.value("query", "");
            if (id.size() != 11) {
                id.clear();
                for (const char* key : {"v=", "youtu.be/"}) {
                    size_t at = url.find(key);
                    if (at != std::string::npos && url.size() >= at + std::string(key).size() + 11) { id = url.substr(at + std::string(key).size(), 11); break; }
                }
            }
            const size_t want = static_cast<size_t>(std::max(1, std::min(20, msg.value("count", 10))));
            json res = json::array();
            auto add = [&](const json& j) {
                std::string rid = j.value("id", "");
                if (rid.empty() || rid == id || res.size() >= want) return;
                for (auto& r : res) if (r["id"] == rid) return;
                res.push_back({{"id", rid}, {"title", j.value("title", "")}, {"artist", j.value("channel", "")}, {"duration", j.value("duration", 0)},
                               {"thumbnail", "https://i.ytimg.com/vi/" + rid + "/hqdefault.jpg"}, {"platform", "youtube"},
                               {"url", "https://www.youtube.com/watch?v=" + rid}});
            };
            try { if (!id.empty()) for (auto& j : yt().related(id, 30)) add(j); } catch (...) {}
            if (res.size() < want && !query.empty()) {
                try { for (auto& j : yt().search_many(query)) add(j); } catch (...) {}
            }
            json data = {{"query", query}, {"results", res}};
            if (res.empty()) data["error"] = "No similar tracks found.";
            ev.push_back(event("recommendations_results", data, msg));
        } else if (type == "play" || type == "enqueue" || type == "play_collection") {
            if (!p.play) return deny("Only admins can add tracks in this group.");
            std::vector<json> tracks;
            if (msg.contains("tracks") && msg["tracks"].is_array()) for (auto& t : msg["tracks"]) tracks.push_back(t);
            else if (msg.contains("track")) tracks.push_back(msg["track"]);
            bool force = (type == "play" || msg.value("force", false)) && p.control;
            int n = 0;
            for (auto& t : tracks) {
                if (++n > config().PLAYLIST_LIMIT) break;
                std::string err = web_play(chat, tg_user(v), t.value("id", ""), t.value("title", ""), force && n == 1);
                if (!err.empty()) { ev.push_back(error(err, msg)); return json{{"events", ev}}; }
            }
            ev.push_back(ack(msg));
        } else if (type == "pause" || type == "resume" || type == "skip" || type == "stop") {
            if (!need_control()) return deny("You don't have permission to control playback.");
            if (!db().get_call(chat)) return deny("Nothing is playing.");
            if (type == "pause") bad().pause(chat); else if (type == "resume") bad().resume(chat);
            else if (type == "skip") bad().play_next(chat); else bad().stop(chat);
            ev.push_back(ack(msg));
        } else if (type == "seek") {
            if (!need_control()) return deny("You don't have permission to control playback.");
            TrackPtr cur = queue().get_current(chat);
            if (!cur || !db().get_call(chat) || cur->duration_sec <= 0) return deny("This track cannot be seeked.");
            int to = std::max(1, std::min(static_cast<int>(msg.value("positionSeconds", 0.0)), cur->duration_sec - 5));
            auto lock = chat_lock(chat);
            std::lock_guard<std::recursive_mutex> g(*lock);
            bad().play_media(chat, cur->message_id, cur, to);
            cur->time = to;
            ev.push_back(ack(msg));
        } else if (type == "loop") {
            if (!need_control()) return deny("You don't have permission to control playback.");
            db().set_loop(chat, std::max(0, std::min(10, msg.value("count", 0))));
            ev.push_back(ack(msg));
        } else if (type == "autoplay") {
            if (!need_control()) return deny("You don't have permission to control playback.");
            db().set_autoplay(chat, msg.contains("autoplay") && msg["autoplay"].is_boolean() ? msg["autoplay"].get<bool>() : !db().get_autoplay(chat));
            ev.push_back(ack(msg));
        } else if (type == "remove" || type == "clear_queue" || type == "shuffle_queue" || type == "play_up_next") {
            if (!need_control()) return deny("You don't have permission to control playback.");
            if (type == "remove") queue().remove_at(chat, static_cast<size_t>(msg.value("index", 0)) + 2);
            else if (type == "clear_queue") queue().clear_pending(chat);
            else if (type == "shuffle_queue") queue().shuffle_pending(chat);
            else {
                auto it = queue().check_item(chat, msg.value("trackId", ""));
                if (it.first > 1) queue().move(chat, static_cast<size_t>(it.first) + 1, 2);
            }
            ev.push_back(ack(msg));
        } else if (type == "get_playlists") {
            ev.push_back(event("user_playlists", playlist_json(v.id), msg));
        } else if (type == "add_to_playlist") {
            PlItem it;
            const json& t = msg.contains("track") ? msg["track"] : msg;
            it.id = t.value("id", ""); it.title = t.value("title", ""); it.channel = t.value("artist", "");
            it.duration_sec = t.value("duration", 0);
            char b[16]; std::snprintf(b, sizeof b, "%d:%02d", it.duration_sec / 60, it.duration_sec % 60); it.duration = b;
            if (it.id.empty()) return deny("Track not found.");
            int r = db().add_playlist(v.id, it);
            if (r < 0) return deny("Your playlist is full.");
            ev.push_back(event("song_added_to_playlist", playlist_json(v.id), msg));
        } else if (type == "remove_from_playlist") {
            auto list = db().get_playlist(v.id);
            std::string id = msg.value("trackId", "");
            for (size_t i = 0; i < list.size(); ++i) if (list[i].id == id) { db().remove_playlist(v.id, i + 1); break; }
            ev.push_back(event("song_removed_from_playlist", playlist_json(v.id), msg));
        } else if (type == "play_playlist" || type == "enqueue_playlist") {
            if (!p.play) return deny("Only admins can add tracks in this group.");
            int n = 0;
            for (auto& it : db().get_playlist(v.id)) {
                if (++n > config().QUEUE_LIMIT) break;
                std::string err = web_play(chat, tg_user(v), it.id, it.title, type == "play_playlist" && n == 1 && p.control);
                if (!err.empty()) { ev.push_back(error(err, msg)); return json{{"events", ev}}; }
            }
            ev.push_back(ack(msg));
        } else if (type == "create_playlist" || type == "rename_playlist" || type == "delete_playlist") {
            return deny("This bot keeps one personal playlist. Use /addplaylist or the + button.");
        } else if (type == "chat_settings") {
            if (!p.admin) return deny("Admin permission required to change chat settings.");
            if (msg.contains("restrictedPlay")) db().set_play_mode(chat, !msg["restrictedPlay"].get<bool>());
            if (msg.contains("adminMode")) db().set_admin_mode(chat, msg["adminMode"] == "everyone" ? 2 : 1);
            if (msg.contains("cmdDelete")) db().set_cmd_delete(chat, msg["cmdDelete"].get<bool>());
            if (msg.contains("autoplay")) db().set_autoplay(chat, msg["autoplay"].get<bool>());
            if (msg.contains("autoDelete") || msg.contains("autoDeleteMinutes")) {
                bool on = msg.value("autoDelete", db().get_clean_mode(chat) > 0);
                db().set_clean_mode(chat, on ? std::max(1, msg.value("autoDeleteMinutes", 10)) : 0);
            }
            ev.push_back({{"event", "chat_settings_saved"}, {"requestId", msg.value("requestId", "")}, {"command", type}});
        } else if (type == "get_chat_history") {
            ev.push_back(event("chat_history", chat_history(chat)));
        } else if (type == "chat_message") {
            std::string text = util::trim(msg.value("text", ""));
            if (text.empty()) return json{{"events", ev}};
            if (text.size() > 300) text = text.substr(0, 300);
            const i64 t = now_ms();
            {
                std::lock_guard<std::mutex> g(g_chat_mu);
                i64& last = g_last_chat[{chat, v.id}];
                if (t - last < 1000) {
                    ev.push_back({{"event", "chat_error"}, {"data", {{"message", "Slow down a little."}, {"remainingSeconds", 1}}}});
                    return json{{"events", ev}};
                }
                last = t;
            }
            add_chat_message(chat, person_of(v), text);
            ev.push_back(ack(msg));
        } else if (type == "vc_join" || type == "vc_offer" || type == "get_vc_state") {
            ev.push_back(error("Voice chat is not available in this web player.", msg));
        } else if (type == "create_partner_invite" || type == "set_partner_password" || type == "set_partner_public_access") {
            ev.push_back(error("Partner invites are not available in this bot.", msg));
        } else {
            ev.push_back(ack(msg));
        }
    } catch (const std::exception& e) {
        ev.push_back(error(std::string("Request failed: ") + e.what(), msg));
    }
    return json{{"events", ev}};
}

}  // namespace bot::net::webapi
