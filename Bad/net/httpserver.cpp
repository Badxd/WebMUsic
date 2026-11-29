#include "httpserver.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <sstream>

#include "../cmd/common.hpp"
#include "../core/calls.hpp"
#include "../core/config.hpp"
#include "../core/log.hpp"
#include "../core/queue.hpp"
#include "../core/types.hpp"
#include "../core/util.hpp"
#include "../db/db.hpp"
#include "roomstate.hpp"
#include "webapi.hpp"

namespace bot::net {
namespace {

using json = nlohmann::json;

// ── tiny HTTP helpers (no server library is linked in this project —
//    raw sockets + minimal HTTP/1.1 parsing is the lowest-risk way to
//    add this without a new heavy dependency) ────────────────────────

std::string url_decode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '%' && i + 2 < s.size()) {
            int v = 0;
            std::istringstream(s.substr(i + 1, 2)) >> std::hex >> v;
            out += static_cast<char>(v);
            i += 2;
        } else if (s[i] == '+') {
            out += ' ';
        } else {
            out += s[i];
        }
    }
    return out;
}

std::map<std::string, std::string> parse_query(const std::string& qs) {
    std::map<std::string, std::string> out;
    std::istringstream ss(qs);
    std::string pair;
    while (std::getline(ss, pair, '&')) {
        auto eq = pair.find('=');
        if (eq == std::string::npos) continue;
        out[url_decode(pair.substr(0, eq))] = url_decode(pair.substr(eq + 1));
    }
    return out;
}

struct Request {
    std::string method, path, query, body, range, init_data;  // range = raw "Range:" header value
    std::map<std::string, std::string> params;  // merged query params
};

struct Response {
    int status = 200;
    std::string content_type = "application/json; charset=utf-8";
    std::string body;
    std::string extra_headers;  // already formatted "Name: value\r\n" lines
};

bool ends_with(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string content_type_for(const std::string& path) {
    if (ends_with(path, ".html")) return "text/html; charset=utf-8";
    if (ends_with(path, ".css")) return "text/css; charset=utf-8";
    if (ends_with(path, ".js")) return "application/javascript; charset=utf-8";
    if (ends_with(path, ".svg")) return "image/svg+xml";
    if (ends_with(path, ".json")) return "application/json; charset=utf-8";
    if (ends_with(path, ".png")) return "image/png";
    if (ends_with(path, ".jpg")) return "image/jpeg";
    return "application/octet-stream";
}

std::string audio_type_for(const std::string& path) {
    std::string ext = util::lower(std::filesystem::path(path).extension().string());
    if (ext == ".mp3") return "audio/mpeg";
    if (ext == ".m4a" || ext == ".mp4" || ext == ".aac") return "audio/mp4";
    if (ext == ".webm") return "audio/webm";
    if (ext == ".ogg" || ext == ".opus" || ext == ".oga") return "audio/ogg";
    if (ext == ".wav") return "audio/wav";
    if (ext == ".flac") return "audio/flac";
    return "application/octet-stream";
}

bool read_file(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// Truncates by UTF-8 *character* count, never mid-sequence. A plain
// substr(0, N) cuts at a raw byte offset — fine for ASCII names, but
// a name packed with emoji/combining marks/small-caps can easily get
// sliced in the middle of a multi-byte sequence, producing invalid
// UTF-8. nlohmann::json validates UTF-8 strictly in dump() and throws
// on anything invalid — that exception is what was turning into the
// 500s on /api/room for stylized Telegram display names.
std::string utf8_truncate(const std::string& s, size_t max_chars) {
    size_t chars = 0, i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = (c < 0x80) ? 1 : (c >> 5 == 0x6) ? 2 : (c >> 4 == 0xE) ? 3 : (c >> 3 == 0x1E) ? 4 : 1;
        if (chars >= max_chars || i + len > s.size()) break;
        i += len;
        chars++;
    }
    return s.substr(0, i);
}

// The bot stores "requested by" as a Telegram HTML mention (<a href="tg://user?id=…">name</a>).
// The page shows it as plain text, so strip tags and decode entities before sending it as JSON.
std::string plain_name(const std::string& s) {
    std::string out;
    bool in_tag = false;
    for (char c : s) {
        if (c == '<') in_tag = true;
        else if (c == '>') in_tag = false;
        else if (!in_tag) out += c;
    }
    const std::pair<const char*, const char*> ents[] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&#39;", "'"}, {"&amp;", "&"}};
    for (const auto& e : ents) {
        const std::string from = e.first, to = e.second;
        for (size_t pos = 0; (pos = out.find(from, pos)) != std::string::npos; pos += to.size()) out.replace(pos, from.size(), to);
    }
    return utf8_truncate(out, 60);
}

// is_admin() asks Telegram on every call and reports "false" when that request fails. The page polls every 2 s per
// listener, so one hiccup made the controls answer "Admins only" for a real admin. Cache the answer for 30 s and only
// drop an admin after two checks in a row say no.
bool cached_is_admin(i64 chat, i64 user) {
    struct Entry { bool value = false; int misses = 0; std::chrono::steady_clock::time_point at{}; };
    static std::mutex m;
    static std::map<std::pair<i64, i64>, Entry> cache;
    const auto now = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> g(m);
        auto it = cache.find({chat, user});
        if (it != cache.end() && now - it->second.at < std::chrono::seconds(30)) return it->second.value;
    }
    const bool fresh = is_admin(chat, user);
    std::lock_guard<std::mutex> g(m);
    Entry& e = cache[{chat, user}];
    if (fresh) { e.value = true; e.misses = 0; }
    else if (e.value && ++e.misses < 2) { /* keep the previous "admin" answer for one more round */ }
    else { e.value = false; e.misses = 0; }
    e.at = now;
    return e.value;
}

Person person_from_params(const std::map<std::string, std::string>& p) {
    Person person;
    auto get = [&](const char* k) { auto it = p.find(k); return it != p.end() ? it->second : std::string(); };
    try { person.user_id = get("user_id").empty() ? 0 : std::stoll(get("user_id")); } catch (...) {}
    person.name = get("name").empty() ? "Guest" : utf8_truncate(get("name"), 40);
    person.username = get("username");
    person.photo_url = get("photo");
    return person;
}

json person_json(const Person& p) {
    return json{{"user_id", p.user_id}, {"name", p.name}, {"username", p.username}, {"photo_url", p.photo_url}};
}

json build_state(i64 chat_id, const Person& viewer) {
    if (viewer.user_id) touch_listener(chat_id, viewer);

    bool live = db().get_call(chat_id);
    TrackPtr cur = queue().get_current(chat_id);

    json song = nullptr;
    if (live && cur) {
        song = json{
            {"title", cur->title},
            {"url", cur->url},
            {"duration_sec", cur->duration_sec},
            {"thumbnail", cur->thumbnail},
            {"requested_by", plain_name(cur->user)},
            {"id", cur->id},
            {"speed", cur->speed},
            {"seek", cur->position()},
            {"playing", cur->paused_at_ms == 0},
        };
    }

    json q = json::array();
    for (auto& t : queue().get_queue(chat_id))
        if (t) q.push_back(json{{"title", t->title}, {"duration", t->duration}, {"requested_by", plain_name(t->user)}});

    json people = json::array();
    for (auto& p : get_listeners(chat_id)) people.push_back(person_json(p));

    json chat = json::array();
    for (auto& m : get_chat_log(chat_id))
        chat.push_back(json{{"person", person_json(m.person)}, {"text", m.text}, {"ts", m.ts_ms}});

    return json{
        {"chat_id", chat_id},
        {"chat_name", get_chat_title(chat_id)},
        {"active", live && cur != nullptr},
        {"song", song},
        {"queue", q},
        {"listeners", listener_count(chat_id)},
        {"listener_people", people},
        {"chat_log", chat},
        {"is_admin", viewer.user_id ? cached_is_admin(chat_id, viewer.user_id) : false},
    };
}

i64 parse_chat_id(const std::string& s) {
    // Clean short links encode a negative group id as "N<abs>"
    // (matches the Python sibling projects' startapp convention).
    try {
        if (!s.empty() && s[0] == 'N') return -std::stoll(s.substr(1));
        return std::stoll(s);
    } catch (...) {
        return 0;
    }
}

Response route(const Request& req) {
    Response res;

    if (req.method == "GET" && (req.path == "/" || req.path == "/index.html")) {
        if (read_file("www/index.html", res.body)) { res.content_type = "text/html; charset=utf-8"; return res; }
        res.status = 500; res.body = "index.html missing"; res.content_type = "text/plain"; return res;
    }
    if (req.method == "GET" && (req.path == "/room" || req.path == "/room/")) {
        if (read_file("www/index.html", res.body)) { res.content_type = "text/html; charset=utf-8"; return res; }
    }
    if (req.method == "GET" && req.path == "/privacy") {
        if (read_file("www/privacy.html", res.body)) { res.content_type = "text/html; charset=utf-8"; return res; }
    }
    if (req.method == "GET" && req.path == "/favicon.ico") { res.status = 204; res.body = ""; return res; }
    if (req.method == "GET" && util::starts_with(req.path, "/static/") && req.path.find("..") == std::string::npos) {
        std::string file = "www" + req.path;
        if (read_file(file, res.body)) { res.content_type = content_type_for(file); return res; }
        res.status = 404; res.body = "not found"; res.content_type = "text/plain"; return res;
    }

    // ── Telegram-style web player API (signed initData required) ──
    if (req.path == "/api/search" || util::starts_with(req.path, "/api/rpc/") || util::starts_with(req.path, "/api/sync/") || req.path == "/api/music-discovery") {
        std::string raw_init = req.init_data;
        if (raw_init.empty()) { auto ii = req.params.find("init_data"); if (ii != req.params.end()) raw_init = ii->second; }
        auto viewer = webapi::verify(raw_init);
        if (!viewer.ok) { res.status = 401; res.body = json{{"error", "unauthorized"}}.dump(); return res; }
        if (req.path == "/api/search") {
            auto it = req.params.find("q");
            std::string q = it == req.params.end() ? "" : util::trim(it->second);
            if (q.empty() || q.size() > 800) { res.status = 400; res.body = json{{"error", "bad_query"}}.dump(); return res; }
            res.body = webapi::search(q).dump(-1, ' ', false, json::error_handler_t::replace);
            return res;
        }
        if (req.path == "/api/music-discovery") {
            json body = json::object();
            try { body = json::parse(req.body); } catch (...) {}
            res.body = webapi::discovery(body).dump(-1, ' ', false, json::error_handler_t::replace);
            return res;
        }
        const bool is_rpc = util::starts_with(req.path, "/api/rpc/");
        i64 chat_id = parse_chat_id(req.path.substr(is_rpc ? 9 : 10));
        if (!chat_id) { res.status = 400; res.body = json{{"error", "bad_room"}}.dump(); return res; }
        json msg = json::object();
        if (is_rpc) { try { msg = json::parse(req.body); } catch (...) {} if (!msg.is_object()) msg = json::object(); }
        res.body = (is_rpc ? webapi::rpc(chat_id, viewer, msg) : webapi::sync(chat_id, viewer)).dump(-1, ' ', false, json::error_handler_t::replace);
        return res;
    }
    if (req.path == "/api/lyrics" || util::starts_with(req.path, "/api/music-") || req.path == "/api/share") {
        res.status = 404; res.body = json{{"error", "Not available in this bot."}, {"results", json::array()}}.dump(); return res;
    }

    if (req.method == "GET" && util::starts_with(req.path, "/api/stream/")) {
        // Streams the audio file of the track that is playing right now (same file the Video Chat uses), with HTTP Range
        // support so the browser can seek. The chat id selects the track; no file path is ever taken from the client.
        res.content_type = "application/json; charset=utf-8";
        i64 chat_id = parse_chat_id(req.path.substr(12));
        TrackPtr cur = queue().get_current(chat_id);
        if (!cur || !db().get_call(chat_id)) { res.status = 404; res.body = json{{"error", "not_playing"}}.dump(); return res; }
        const std::string path = cur->file_path;
        std::error_code ec;
        if (path.empty() || util::starts_with(path, "http") || !std::filesystem::is_regular_file(path, ec)) {
            res.status = 404; res.body = json{{"error", "no_local_audio"}}.dump(); return res;
        }
        const unsigned long long size = std::filesystem::file_size(path, ec);
        unsigned long long start = 0, end = size ? size - 1 : 0;
        bool partial = false;
        if (util::starts_with(req.range, "bytes=")) {
            const std::string spec = req.range.substr(6);
            const auto dash = spec.find('-');
            try {
                if (dash != std::string::npos && dash > 0) {
                    start = std::stoull(spec.substr(0, dash));
                    if (dash + 1 < spec.size()) end = std::stoull(spec.substr(dash + 1));
                    partial = true;
                } else if (dash == 0 && spec.size() > 1) {  // suffix range: last N bytes
                    const unsigned long long n = std::stoull(spec.substr(1));
                    start = n >= size ? 0 : size - n;
                    partial = true;
                }
            } catch (...) { partial = false; start = 0; end = size ? size - 1 : 0; }
        }
        if (size == 0 || start >= size) {
            res.status = 416; res.extra_headers = "Content-Range: bytes */" + std::to_string(size) + "\r\n";
            res.body = ""; return res;
        }
        if (end >= size) end = size - 1;
        constexpr unsigned long long kMaxChunk = 2ull * 1024 * 1024;  // keep each answer small; browsers ask for the next range
        if (end - start + 1 > kMaxChunk) { end = start + kMaxChunk - 1; partial = true; }
        std::ifstream f(path, std::ios::binary);
        if (!f) { res.status = 404; res.body = json{{"error", "no_local_audio"}}.dump(); return res; }
        f.seekg(static_cast<std::streamoff>(start));
        res.body.resize(static_cast<size_t>(end - start + 1));
        f.read(&res.body[0], static_cast<std::streamsize>(res.body.size()));
        res.body.resize(static_cast<size_t>(f.gcount()));
        res.content_type = audio_type_for(path);
        res.extra_headers = "Accept-Ranges: bytes\r\nCache-Control: no-store\r\n";
        if (partial) {
            res.status = 206;
            res.extra_headers += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(start + res.body.size() - 1) + "/" + std::to_string(size) + "\r\n";
        }
        return res;
    }

    if (util::starts_with(req.path, "/api/room/")) {
        i64 chat_id = parse_chat_id(req.path.substr(10));
        Person viewer = person_from_params(req.params);
        // error_handler_t::replace: never throw on invalid UTF-8 (the
        // utf8_truncate fix above prevents the known cause, this is a
        // permanent safety net against any other source of bad bytes
        // ending up in a title/name — replaces them with U+FFFD
        // instead of crashing the request).
        res.body = build_state(chat_id, viewer).dump(-1, ' ', false, json::error_handler_t::replace);
        return res;
    }

    if (req.method == "POST" && util::starts_with(req.path, "/api/control/")) {
        i64 chat_id = parse_chat_id(req.path.substr(14));
        auto it_action = req.params.find("action");
        auto it_uid = req.params.find("user_id");
        if (it_action == req.params.end() || it_uid == req.params.end()) {
            res.status = 400; res.body = json{{"ok", false}, {"error", "missing_params"}}.dump(); return res;
        }
        i64 user_id = 0;
        try { user_id = std::stoll(it_uid->second); } catch (...) {}
        if (!user_id || !cached_is_admin(chat_id, user_id)) {
            res.status = 403; res.body = json{{"ok", false}, {"error", "not_admin"}}.dump(); return res;
        }
        if (!db().get_call(chat_id)) {
            res.status = 400; res.body = json{{"ok", false}, {"error", "not_playing"}}.dump(); return res;
        }
        const std::string& action = it_action->second;
        if (action == "pause") bad().pause(chat_id);
        else if (action == "resume") bad().resume(chat_id);
        else if (action == "skip") bad().play_next(chat_id);
        else if (action == "stop") bad().stop(chat_id);
        else { res.status = 400; res.body = json{{"ok", false}, {"error", "unknown_action"}}.dump(); return res; }
        res.body = json{{"ok", true}}.dump();
        return res;
    }

    if (util::starts_with(req.path, "/api/chat/")) {
        i64 chat_id = parse_chat_id(req.path.substr(10));
        if (req.method == "POST") {
            Person p = person_from_params(req.params);
            std::string text;
            try { text = json::parse(req.body).value("text", ""); } catch (...) {}
            if (text.size() > 300) text = utf8_truncate(text, 300);
            if (!p.user_id || text.empty()) {
                res.status = 400; res.body = json{{"ok", false}}.dump(); return res;
            }
            add_chat_message(chat_id, p, text);
            res.body = json{{"ok", true}}.dump();
            return res;
        }
        json out = json::array();
        for (auto& m : get_chat_log(chat_id))
            out.push_back(json{{"person", person_json(m.person)}, {"text", m.text}, {"ts", m.ts_ms}});
        res.body = out.dump(-1, ' ', false, json::error_handler_t::replace);
        return res;
    }

    res.status = 404;
    res.body = json{{"error", "not_found"}}.dump();
    return res;
}

// ── minimal HTTP/1.1 request read + response write ──────────────────

bool read_request(int fd, Request& req) {
    std::string buf;
    char chunk[4096];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) return false;
        buf.append(chunk, n);
        header_end = buf.find("\r\n\r\n");
        if (buf.size() > 1 << 20) return false;  // 1 MB header guard
    }
    std::string head = buf.substr(0, header_end);
    std::string rest = buf.substr(header_end + 4);

    std::istringstream hs(head);
    std::string line;
    std::getline(hs, line);
    std::istringstream rl(line);
    std::string full_path;
    rl >> req.method >> full_path;  // HTTP version after this isn't needed
    auto qpos = full_path.find('?');
    req.path = qpos == std::string::npos ? full_path : full_path.substr(0, qpos);
    req.query = qpos == std::string::npos ? "" : full_path.substr(qpos + 1);
    req.params = parse_query(req.query);

    size_t content_length = 0;
    while (std::getline(hs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = util::lower(util::trim(line.substr(0, colon)));
        std::string val = util::trim(line.substr(colon + 1));
        if (key == "range") req.range = val;
        if (key == "x-telegram-init-data") req.init_data = val;
        if (key == "content-length") { try { content_length = std::stoul(val); } catch (...) {} }
    }

    while (rest.size() < content_length) {
        ssize_t n = recv(fd, chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        rest.append(chunk, n);
    }
    req.body = rest.substr(0, content_length);
    return true;
}

void write_response(int fd, const Response& res) {
    static const std::map<int, std::string> reasons = {
        {200, "OK"}, {204, "No Content"}, {206, "Partial Content"}, {400, "Bad Request"}, {401, "Unauthorized"}, {416, "Range Not Satisfiable"},
        {403, "Forbidden"}, {404, "Not Found"}, {500, "Internal Server Error"},
    };
    auto it = reasons.find(res.status);
    std::ostringstream out;
    out << "HTTP/1.1 " << res.status << " " << (it != reasons.end() ? it->second : "") << "\r\n"
        << "Content-Type: " << res.content_type << "\r\n"
        << "Content-Length: " << res.body.size() << "\r\n"
        << res.extra_headers
        << "Access-Control-Allow-Origin: *\r\n"
        << "Connection: close\r\n\r\n"
        << res.body;
    std::string s = out.str();
    size_t sent = 0;
    while (sent < s.size()) {  // MSG_NOSIGNAL: a browser that drops an audio request must not kill the bot with SIGPIPE
        ssize_t n = send(fd, s.data() + sent, s.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
}

void handle_connection(int fd) {
    Request req;
    if (read_request(fd, req)) {
        try {
            write_response(fd, route(req));
        } catch (const std::exception& e) {
            Response r; r.status = 500; r.content_type = "application/json";
            r.body = json{{"error", e.what()}}.dump();
            write_response(fd, r);
        }
    }
    close(fd);
}

}  // namespace

void WebServer::start(const std::string& host, int port) {
    listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) { log::warn("webapp: socket() failed"); return; }

    int opt = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = host.empty() || host == "0.0.0.0" ? INADDR_ANY : inet_addr(host.c_str());

    if (bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        log::warn("webapp: bind() failed on port " + std::to_string(port) + " — mini webapp disabled, bot continues without it.");
        close(listen_fd_);
        listen_fd_ = -1;
        return;
    }
    if (listen(listen_fd_, 64) < 0) {
        log::warn("webapp: listen() failed");
        close(listen_fd_);
        listen_fd_ = -1;
        return;
    }

    running_ = true;
    thread_ = std::thread([this] { accept_loop(listen_fd_); });
    log::info("Mini webapp running on :" + std::to_string(port) + " \u2705");
}

void WebServer::accept_loop(int listen_fd) {
    while (running_) {
        sockaddr_in client{};
        socklen_t len = sizeof(client);
        int fd = accept(listen_fd, reinterpret_cast<sockaddr*>(&client), &len);
        if (fd < 0) {
            if (!running_) break;
            continue;
        }
        std::thread(handle_connection, fd).detach();
    }
}

void WebServer::stop() {
    running_ = false;
    if (listen_fd_ >= 0) { shutdown(listen_fd_, SHUT_RDWR); close(listen_fd_); listen_fd_ = -1; }
    if (thread_.joinable()) thread_.join();
}

WebServer::~WebServer() { stop(); }

WebServer& web() { static WebServer w; return w; }

}  // namespace bot::net
