// Bridge: the player UI talks to a WebSocket room. The C++ bot has no WebSocket server, so this file provides a
// WebSocket-compatible object for "/ws?room=…" that speaks plain HTTP (long-lived polling) to /api/rpc and /api/sync.
// The UI code (core.js, app.js, …) stays exactly as in the original player.
(() => {
    const NativeWebSocket = window.WebSocket;
    const POLL_MS = 1500;

    class RoomSocket {
        static CONNECTING = 0;
        static OPEN = 1;
        static CLOSING = 2;
        static CLOSED = 3;

        constructor(url) {
            this.url = url;
            this.readyState = 0;
            this.onopen = this.onmessage = this.onclose = this.onerror = null;
            this.room = decodeURIComponent((String(url).split('room=')[1] || '').split('&')[0]);
            this.initData = '';
            this.revision = 0;
            this.offset = 0;
            this.seenChat = null;
            this.lastInfo = '';
            this.timer = null;
            this.busy = false;
            setTimeout(() => {
                if (this.readyState !== 0) return;
                this.readyState = 1;
                this.onopen?.({});
            }, 0);
        }

        headers() {
            return {'Content-Type': 'application/json', 'X-Telegram-Init-Data': this.initData};
        }

        emit(message) {
            if (this.readyState !== 1) return;
            this.onmessage?.({data: JSON.stringify(message)});
        }

        send(raw) {
            if (this.readyState !== 1) return;
            let msg;
            try { msg = JSON.parse(raw); } catch { return; }
            if (msg.type === 'ping') {
                this.emit({event: 'pong', data: {clientTime: msg.clientTime, serverTime: Date.now() + this.offset}});
                return;
            }
            if (msg.type === 'join') {
                this.initData = msg.initData || this.initData;
                this.seenChat = null;
            }
            this.call(msg);
        }

        async call(msg) {
            try {
                const response = await fetch(`/api/rpc/${encodeURIComponent(this.room)}`, {
                    method: 'POST',
                    headers: this.headers(),
                    body: JSON.stringify({...msg, initData: undefined})
                });
                if (response.status === 401) return this.authFailed(msg);
                if (!response.ok) throw new Error('rpc');
                const data = await response.json();
                for (const event of data.events || []) this.deliver(event);
                if (msg.type === 'join' && !this.timer) {
                    this.timer = setInterval(() => this.poll(), POLL_MS);
                    this.poll();
                }
            } catch {
                if (msg.type === 'join') this.close();
                else this.emit({event: 'error', requestId: msg.requestId, command: msg.type, data: 'The room did not respond. Try again.'});
            }
        }

        deliver(event) {
            if (event.event === 'room_state') {
                event.data.revision = ++this.revision;
            }
            if (event.event === 'chat_history') this.seenChat = new Set((event.data.messages || []).map(m => m.id));
            if (event.event === 'chat_message' && this.seenChat) this.seenChat.add(event.data.id);
            this.emit(event);
        }

        authFailed(msg) {
            this.emit({
                event: 'error', command: 'join', code: 'telegram_authentication_required',
                data: 'Open this player from the Join button in your Telegram group.'
            });
            this.close();
        }

        async poll() {
            if (this.busy || this.readyState !== 1) return;
            this.busy = true;
            try {
                const response = await fetch(`/api/sync/${encodeURIComponent(this.room)}`, {method: 'POST', headers: this.headers(), body: '{}'});
                if (response.status === 401) return this.authFailed();
                if (!response.ok) throw new Error('sync');
                const data = await response.json();
                if (data.serverTime) this.offset = data.serverTime - Date.now();
                for (const event of data.events || []) {
                    if (event.event === 'user_info') {
                        const key = JSON.stringify(event.data);
                        if (key === this.lastInfo) continue;
                        this.lastInfo = key;
                    }
                    this.deliver(event);
                }
                if (this.seenChat) {
                    for (const message of data.chat || []) {
                        if (this.seenChat.has(message.id)) continue;
                        this.deliver({event: 'chat_message', data: message});
                    }
                }
            } catch {
                this.close();
            } finally {
                this.busy = false;
            }
        }

        close() {
            if (this.readyState === 3) return;
            clearInterval(this.timer);
            this.timer = null;
            this.readyState = 3;
            setTimeout(() => this.onclose?.({}), 0);
        }
    }

    window.WebSocket = function (url, protocols) {
        if (String(url).includes('/ws?room=')) return new RoomSocket(url);
        return new NativeWebSocket(url, protocols);
    };
    Object.assign(window.WebSocket, {CONNECTING: 0, OPEN: 1, CLOSING: 2, CLOSED: 3});
})();
