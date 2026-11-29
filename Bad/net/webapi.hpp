// JSON API behind the Telegram-style web player (www/). The page speaks the same message protocol as the original
// WebSocket player; www/static/js/bridge.js turns it into plain HTTP calls to the functions below.
#pragma once
#include <string>
#include <nlohmann/json.hpp>

namespace bot::net::webapi {

using json = nlohmann::json;

struct Viewer {
    bool ok = false;
    long long id = 0;
    std::string first, last, username, photo;
};

// Verifies Telegram WebApp initData (HMAC-SHA256 with the bot token, max 24 h old).
Viewer verify(const std::string& init_data);

// {"events":[{event,data,requestId?,command?,code?}, ...]}
json rpc(long long chat, const Viewer& v, const json& msg);    // one command from the page
json sync(long long chat, const Viewer& v);                    // periodic poll: room_state + chat messages
json search(const std::string& query);
json discovery(const json& body);                              // Home shelves: {"trending":[...],...}                         // {"results":[...],"maxDuration":n}

}  // namespace bot::net::webapi
