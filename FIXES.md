# Fixes in this build

| Problem seen | Cause | Fix |
|---|---|---|
| No sound in the mini app | The page had no audio player and the server had no audio endpoint | New `GET /api/stream/<chat>` (HTTP Range support, 2 MB chunks) serves the file of the track now playing; the page plays it in an `<audio>` element kept in sync (track, position, pause/resume, speed). There is no sound button: the song plays by itself. The "Join Room" tap unlocks the player with a silent clip (mobile WebViews only allow sound after a tap), and any later tap retries if the browser still blocked it. |
| `Requested by <a href="tg://user?id=…">…</a>` shown as text | The bot stores a Telegram HTML mention; the page shows text | `plain_name()` strips tags and decodes entities before the JSON is sent (current song and queue) |
| Boxes / missing characters in names | Android font lacks the symbols | Wider font fallback list in `style.css` (cannot cover every Unicode block) |
| Controls visible to everyone, "Admins only" toast | `.controls{display:flex}` overrode the `hidden` attribute; the admin check also failed on a single failed Telegram request | `[hidden]{display:none!important}`; `cached_is_admin()` caches for 30 s and drops an admin only after two failed checks; fewer Telegram calls from the 2 s polling |
| Possible crash when a browser drops an audio request | `send()` raised SIGPIPE | `MSG_NOSIGNAL` and a full send loop |

Limits: sound works only when the track has a local downloaded file (YouTube/search tracks do; m3u8 or direct URL tracks answer 404 and the page says sound is Video Chat only).
Not changed: the control API still trusts the `user_id` sent by the page (no Telegram `initData` signature check). Anyone who knows an admin's id could call `/api/control`. Verifying `initData` with the bot token is the proper fix.
Checked here: JavaScript syntax, `plain_name()` in isolation. The C++ was not built (no toolchain/dependencies in this environment); build it on Heroku or locally and report any compiler message.

## Web player rebuild

- `www/` is now the UI of the Telegram web player (home, search, queue, library, chat, settings). `static/js/bridge.js` makes its WebSocket calls work over HTTP polling against the C++ server (`Bad/net/webapi.cpp`), so the chat system stays.
- `/api/rpc/<chat>`, `/api/sync/<chat>`, `/api/search` verify Telegram `initData` (HMAC-SHA256, 24 h). The old unsigned `user_id` endpoints are still there for compatibility; `/api/control` should be removed once nothing uses it.
- Not available (page shows a message): voice chat in the page, partner invites, named multiple playlists, lyrics, music discovery shelves.
- Dockerfile now copies `www/` (it was missing).
- Not compiled or run here (no toolchain/dependencies): build it and report compiler errors.
