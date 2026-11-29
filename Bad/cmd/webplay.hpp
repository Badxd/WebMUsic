// Entry points used by the mini web player (net/webapi.cpp) to start / queue a YouTube track the same way /play does.
#pragma once
#include <string>
#include "../core/types.hpp"

namespace bot {

// Queues (or, with force, plays right now) the YouTube track `video_id` in `chat` on behalf of `user`.
// Returns "" on success, otherwise a short human readable reason for the web page.
std::string web_play(i64 chat, const User& user, const std::string& video_id, const std::string& title, bool force);

}  // namespace bot
