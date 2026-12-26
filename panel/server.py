"""Single-speaker LAN console. Audio and transcripts never enter the database."""
import asyncio
import datetime as dt
import hmac
import ipaddress
import json
import logging
import os
import re
import sqlite3
import ssl
import time
from pathlib import Path

import aiohttp
from aiohttp import web

if __package__:
    from . import doubao, gemini
else:
    import doubao
    import gemini

ROOT = Path(__file__).resolve().parent
CST = dt.timezone(dt.timedelta(hours=8))
THRESHOLDS = {"normal": .05, "high": .035, "max": .02}
NATIVE_BITS = {"color_temp": 1, "brightness": 2, "lighting": 4, "volume": 8, "alarm_volume": 16}
MODELS = {"doubao_model": doubao.MODEL}
CHOICES = {"gemini_model": gemini.MODELS, "gemini_voice": gemini.VOICES,
           "doubao_voice": doubao.VOICES, "provider": ("doubao", "gemini"), "sensitivity": THRESHOLDS,
           "search_type": ("default", "web_global_api", "web_custom_api")}
HEADERS = {
    "Cache-Control": "no-store", "X-Content-Type-Options": "nosniff",
    "Referrer-Policy": "no-referrer", "X-Frame-Options": "DENY",
    "Content-Security-Policy": "default-src 'self'; frame-ancestors 'none'; base-uri 'none'; object-src 'none'; form-action 'none'",
}


def today():
    return dt.datetime.now(CST).date()


def reply_modes(values, legacy, current=None):
    """Migrate prior defaults once. An explicit edit in the old UI still means mute."""
    if (not isinstance(legacy, dict) or set(legacy) - NATIVE_BITS.keys()
            or any(type(v) is not bool for v in legacy.values())
            or not isinstance(values, dict) or set(values) - NATIVE_BITS.keys()
            or any(v not in ("ack", "stock", "mute") for v in values.values())):
        raise ValueError
    old = {k: "stock" if v else ("mute" if current is not None else "ack") for k, v in legacy.items()}
    return {**dict.fromkeys(NATIVE_BITS, "ack"), **(current or {}), **old, **values}


def legacy_prompts(modes, ack_ready):
    """An older filter can only pass speech through or mute it completely."""
    return {k: v == "stock" or (v == "ack" and not ack_ready) for k, v in modes.items()}


class Store:
    def __init__(self, directory):
        self.root = Path(directory)
        self.path = self.root / "settings.json"
        self.settings = json.loads(self.path.read_bytes())
        for key, default in (("gemini_model", gemini.MODEL), ("gemini_voice", "default"),
                             ("doubao_voice", "default")):
            self.settings.setdefault(key, default)
        modes = reply_modes(self.settings.get("native_reply_modes", {}), self.settings.get("native_prompts", {}))
        self.settings["native_reply_modes"] = modes
        self.settings["native_prompts"] = legacy_prompts(modes, True)
        self.native_filter = 0
        self.native_suppressed = 0
        self.native_ack = False
        self.native_acknowledged = 0
        self.native_seen = None
        self.native_only_revision = None
        self.secret = (self.root / "device").read_text().strip()
        if not re.fullmatch("[a-f0-9]{64}", self.secret):
            raise ValueError("Invalid device binding")
        self.last_seen = None
        self.applied = 0
        self.busy = False
        self.live = False
        self.db = sqlite3.connect(self.root / "usage.sqlite")
        self.db.row_factory = sqlite3.Row
        self.db.execute("""CREATE TABLE IF NOT EXISTS days(
            date TEXT, provider TEXT, seconds REAL, cost REAL, tokens INTEGER,
            searches INTEGER, sessions INTEGER, partial INTEGER,
            PRIMARY KEY(date,provider))""")

    def record(self, provider, entry):
        tokens = entry.get("tokens", sum(entry.get(k, 0) for k in
                                        ("input_audio", "input_text", "output_audio", "output_text")))
        money = entry.get("cost_usd" if provider == "gemini" else "cost_cny")
        partial = bool(entry.get("partial") or tokens and money is None)
        with self.db:
            self.db.execute("""INSERT INTO days VALUES(?,?,?,?,?,?,?,?)
                ON CONFLICT(date,provider) DO UPDATE SET seconds=seconds+excluded.seconds,
                cost=cost+excluded.cost, tokens=tokens+excluded.tokens,
                searches=searches+excluded.searches, sessions=sessions+excluded.sessions,
                partial=partial OR excluded.partial""",
                (today().isoformat(), provider, entry.get("seconds", 0), money or 0, tokens,
                 entry.get("searches", 0), entry.get("sessions", 0), partial))

    def state(self):
        date = today()
        rows = [dict(row) for row in self.db.execute(
            "SELECT * FROM days WHERE date>=? ORDER BY date,provider",
            ((date-dt.timedelta(days=30)).isoformat(),))]
        online = bool(self.last_seen and time.time()-self.last_seen < 55)
        recent_filter = self.native_seen is not None and time.monotonic() - self.native_seen < 55
        temporary = self.native_only_revision is not None
        applied = min(self.applied, self.native_only_revision) if temporary and recent_filter else self.applied
        s = self.settings
        return {**MODELS, **{k: s[k] for k in (*CHOICES, "search", "revision")},
                "native_prompts": s["native_prompts"].copy(),
                "native_reply_modes": s["native_reply_modes"].copy(),
                "native_ack": recent_filter and self.native_ack,
                "native_acknowledged": self.native_acknowledged if recent_filter else 0,
                "native_filter": self.native_filter if recent_filter else 0,
                "native_suppressed": self.native_suppressed if recent_filter or not temporary else 0,
                "keys": {k: bool(s["keys"].get(k)) for k in ("doubao", "gemini", "search")},
                "online": self.live or online, "active": self.live or (online and self.busy),
                "last_seen": self.last_seen, "applied_revision": applied,
                "usage": rows, "today": date.isoformat(), "month": date.isoformat()[:7]}

    def update(self, patch):
        if not isinstance(patch, dict) or set(patch) - {
                *CHOICES, "keys", "search", "revision", "native_prompts", "native_reply_modes", *MODELS}:
            raise ValueError
        s = self.settings
        if type(patch.get("revision")) is not int or patch["revision"] != s["revision"]:
            raise FileExistsError
        keys = patch.get("keys", {})
        if not isinstance(keys, dict) or set(keys) - {"doubao", "gemini", "search"}:
            raise ValueError
        if any(not isinstance(v, str) or not re.fullmatch(r"[!-~]{12,512}", v) for v in keys.values()):
            raise ValueError
        changed = {**s, **{k: patch.get(k, s[k]) for k in (*CHOICES, "search")}}
        if "native_reply_modes" in patch and "native_prompts" in patch:
            raise ValueError
        modes = reply_modes(patch.get("native_reply_modes", {}), patch.get("native_prompts", {}),
                            s["native_reply_modes"])
        changed["native_reply_modes"] = modes
        changed["native_prompts"] = legacy_prompts(modes, True)
        if type(changed["search"]) is not bool or any(
                not isinstance(changed[k], str) or changed[k] not in v for k, v in CHOICES.items()):
            raise ValueError
        if any(patch.get(k, v) != v for k, v in MODELS.items()):
            raise ValueError
        changed["keys"] = {**s["keys"], **keys}
        if not changed["keys"].get(changed["provider"]) or (
                changed["provider"] == "doubao" and changed["search"] and not changed["keys"].get("search")):
            raise ValueError
        changed["revision"] = s["revision"] + 1
        temp = self.path.with_suffix(".tmp")
        with os.fdopen(os.open(temp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600), "w") as f:
            json.dump(changed, f)
            f.flush()
            os.fsync(f.fileno())
        os.replace(temp, self.path)
        self.settings = changed

    def heartbeat(self, data):
        if not isinstance(data, dict) or set(data) - {
                "active", "applied_revision", "native_filter", "native_suppressed", "native_only",
                "native_ack", "native_acknowledged"}:
            raise ValueError
        temporary = data.get("native_only", False)
        if type(temporary) is not bool:
            raise ValueError
        mask, counter = data.get("native_filter", 0), data.get("native_suppressed", 0)
        ack, acknowledged = data.get("native_ack", False), data.get("native_acknowledged", 0)
        if (type(data.get("applied_revision")) is not int
                or type(mask) is not int or not 0 <= mask <= sum(NATIVE_BITS.values())
                or type(ack) is not bool or type(acknowledged) is not int or not 0 <= acknowledged <= 2**53 - 1
                or type(counter) is not int or not 0 <= counter <= 2**53 - 1):
            raise ValueError
        s = self.settings
        revision = data["applied_revision"]
        now = time.monotonic()
        recent = self.native_seen is not None and now - self.native_seen < 55
        if temporary:
            if ("active" in data or "native_filter" not in data or "native_suppressed" not in data
                    or not 0 <= revision <= s["revision"]):
                raise ValueError
            # A live integrated client takes priority over a late sidecar packet.
            accept_native = not recent or self.native_only_revision is not None
        else:
            if type(data.get("active")) is not bool:
                raise ValueError
            self.last_seen = int(time.time())
            self.busy = data["active"]
            if 0 <= revision <= s["revision"]:
                self.applied = revision
            # Legacy heartbeats must neither erase nor renew the sidecar's lease.
            accept_native = "native_filter" in data or self.native_only_revision is None or not recent
        if accept_native:
            self.native_filter = mask
            self.native_suppressed = counter
            self.native_ack = ack
            self.native_acknowledged = acknowledged
            self.native_seen = now if "native_filter" in data else None
            self.native_only_revision = revision if temporary else None
        return {"threshold": THRESHOLDS[s["sensitivity"]], "revision": s["revision"],
                "native_reply_modes": s["native_reply_modes"].copy(),
                "native_prompts": legacy_prompts(s["native_reply_modes"], ack)}


def allowed(address, net, authority, host, origin=None, writing=False):
    try:
        return (ipaddress.ip_address(address) in net and authority == host and
                (not writing or origin == "http://" + authority))
    except ValueError:
        return False


def application(store, ip, net, device=False):
    authority = f"{ip}:{18762 if device else 18761}"

    @web.middleware
    async def guard(req, handler):
        if not allowed(req.remote, net, authority, req.headers.get("Host"),
                       req.headers.get("Origin"), req.method != "GET" and not device):
            raise web.HTTPForbidden
        if device:
            credential = req.headers.get("Authorization", "")
            if req.path == "/device/live":
                credential = "Bearer " + req.headers.get("X-Api-Key", "")
            if not hmac.compare_digest(credential.encode(), ("Bearer " + store.secret).encode()):
                raise web.HTTPForbidden
        if req.method == "POST" and req.content_type != "application/json":
            raise web.HTTPUnsupportedMediaType
        try:
            result = await handler(req)
        except (ValueError, TypeError, AttributeError):
            return web.json_response({"error": "请检查密钥、所选助手和设置范围。"}, status=400, headers=HEADERS)
        except FileExistsError:
            return web.json_response({"error": "配置已更新，请刷新后重试。"}, status=409, headers=HEADERS)
        if not result.prepared:
            result.headers.update(HEADERS)
        return result

    app = web.Application(middlewares=[guard], client_max_size=8192)

    async def public(req):
        if req.path == "/api/settings":
            store.update(await req.json())
        return web.json_response(store.state())

    async def asset(req):
        return web.FileResponse(ROOT / (req.path[1:] or "index.html"))

    async def heartbeat(req):
        return web.json_response(store.heartbeat(await req.json()))

    async def live(req):
        if store.live:
            raise web.HTTPConflict
        store.live = True
        ws = web.WebSocketResponse(max_msg_size=1024*1024, compress=False, receive_timeout=70)
        ws["peer"] = req.remote
        s = store.settings
        provider = s["provider"]
        started = time.monotonic()
        stats = {"usage": False, "duration": False}

        def record(entry):
            stats["duration"] |= "seconds" in entry
            stats["usage"] |= any(k in entry for k in ("cost_usd", "cost_cny", "tokens", "input_audio"))
            store.record(provider, entry)

        try:
            await ws.prepare(req)
            store.last_seen = int(time.time())
            record({"sessions": 1})
            async with aiohttp.ClientSession(trace_configs=[gemini.provider_trace()],
                    timeout=aiohttp.ClientTimeout(total=None, sock_connect=7, connect=9)) as http:
                args = (ws, http, s["keys"][provider], doubao.MODEL if provider == "doubao" else s["gemini_model"], s["search"], record)
                if provider == "doubao":
                    await doubao.bridge(*args, s["keys"].get("search", ""), s["search_type"], s["doubao_voice"])
                else:
                    await gemini.bridge(*args, voice=s["gemini_voice"])
        except Exception as ex:  # noqa: BLE001 - keep provider errors and headers out of logs
            logging.getLogger(__name__).warning("Voice session ended (%s / %s)", provider, type(ex).__name__)
            if ws.prepared and not ws.closed:
                await ws.send_json({"type": "error", "error": {"code": 50000000, "message": "provider unavailable"}})
        finally:
            store.live = False
            if ws.prepared:
                record({"seconds": 0 if stats["duration"] else time.monotonic()-started,
                        "partial": not stats["usage"]})
                await ws.close()
        return ws

    if device:
        app.router.add_post("/device/settings", heartbeat)
        app.router.add_get("/device/live", live)
    else:
        app.router.add_get("/api/state", public)
        app.router.add_post("/api/settings", public)
        for path in ("/", "/panel.css", "/panel.js"):
            app.router.add_get(path, asset)
    return app


async def main():
    os.umask(0o077)
    store = Store("/state")
    ip = os.environ["LAN_IP"]
    net = ipaddress.ip_network(ip + "/24", strict=False)
    if not net.subnet_of(ipaddress.ip_network("192.168.0.0/16")):
        raise ValueError("Private LAN address required")
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain("/state/relay.crt", "/state/relay.key")
    runners = []
    for device in (True, False):
        runner = web.AppRunner(application(store, ip, net, device), access_log=None)
        runners.append(runner)
        await runner.setup()
        await web.TCPSite(runner, ip, 18762 if device else 18761,
                          ssl_context=tls if device else None).start()
    await asyncio.Event().wait()


if __name__ == "__main__":
    asyncio.run(main())
