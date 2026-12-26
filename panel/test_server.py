import ipaddress
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import AsyncMock

from aiohttp import web
from aiohttp.test_utils import make_mocked_request

from .server import NATIVE_BITS, Store, allowed, application

QUIET = dict.fromkeys(("color_temp", "brightness", "lighting", "volume", "alarm_volume"), False)
ACK = dict.fromkeys(QUIET, "ack")
STOCK_FALLBACK = dict.fromkeys(QUIET, True)


class PanelTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.device = "e"*64
        (self.root/"device").write_text(self.device)
        self.settings = {"keys": {"doubao": "a"*24, "gemini": "b"*25, "search": "c"*23},
                         "revision": 1, "provider": "doubao", "search": True,
                         "search_type": "default", "sensitivity": "high"}
        (self.root/"settings.json").write_text(json.dumps(self.settings))
        self.store = Store(self.root)
        self.settings.update(gemini_model="gemini-live-1", gemini_voice="default", doubao_voice="default")
        self.settings["native_prompts"] = QUIET.copy()
        self.settings["native_reply_modes"] = ACK.copy()
        self.addCleanup(self.store.db.close)
        self.ip = "192.168.1.6"
        self.net = ipaddress.ip_network("192.168.1.0/24")

    def test_access(self):
        host = self.ip + ":18761"
        self.assertTrue(allowed(self.ip, self.net, host, host))
        for ip in ("10.0.0.1", "192.168.2.6", "100.88.0.9", "127.0.0.1", "1.1.1.1", "::1", None):
            self.assertFalse(allowed(ip, self.net, host, host))
        self.assertFalse(allowed(self.ip, self.net, host, "example.org"))
        self.assertFalse(allowed(self.ip, self.net, host, host, "https://untrusted.test", True))
        self.assertFalse(allowed(self.ip, self.net, host, host, None, True))

    def test_write_only_atomic(self):
        self.store.update({"revision": 1, "provider": "gemini", "keys": {"gemini": "q"*33}})
        state = self.store.state()
        self.assertEqual(state["provider"], "gemini")
        self.assertEqual(state["keys"], dict.fromkeys(["doubao", "gemini", "search"], True))
        self.assertFalse(any(s in json.dumps(state) for s in [self.device, "q"*33, *self.settings["keys"].values()]))
        with self.assertRaises(FileExistsError):
            self.store.update({"revision": 1, "provider": "doubao"})
        changed = json.loads((self.root/"settings.json").read_text())
        self.assertEqual(changed["keys"]["doubao"], "a"*24)
        self.assertEqual(changed["keys"]["gemini"], "q"*33)
        self.assertEqual(changed["revision"], 2)

    def test_model_voice_routes(self):
        from . import doubao, gemini
        self.store.update({"revision": 1, "gemini_model": "gemini-4-live",
                           "gemini_voice": "Kore", "doubao_voice": "yunzhou"})
        state = self.store.state()
        request = gemini._setup({}, True, True, state["gemini_model"], state["gemini_voice"])
        self.assertEqual(request["model"], "models/gemini-4-live")
        self.assertIn("Kore", json.dumps(request["generationConfig"]))
        pkt = {"type": "session.create", "session": {"audio": {"output": {"voice": "original"}}}}
        sent = doubao._create(pkt, False, "", "default", state["doubao_voice"])
        self.assertEqual(sent["session"]["audio"]["output"]["voice"], "zh_male_yunzhou_jupiter_bigtts")
        self.assertEqual(pkt["session"]["audio"]["output"]["voice"], "original")
        for k in ("gemini_model", "gemini_voice", "doubao_voice"):
            with self.assertRaises(ValueError):
                self.store.update({"revision": 2, k: "arbitrary"})

    def test_bad_input(self):
        for changes in ({"keys": {"gemini": "bad\n"*10}}, {"keys": {"other": "z"*20}},
                        {"search": 1}, {"search_type": "bad"}, {"sensitivity": "loud"},
                        {"provider": "external"}, {"doubao_model": "arbitrary"},
                        {"url": "https://example.com"}, {"sensitivity": []}):
            with self.assertRaises(ValueError):
                self.store.update(dict(revision=1, **changes))
            self.assertEqual(self.store.settings, self.settings)

    def test_heartbeat_and_counters(self):
        self.assertFalse(self.store.state()["online"])
        self.assertEqual(self.store.heartbeat({"active": False, "applied_revision": 1}),
                         {"threshold": .035, "revision": 1, "native_prompts": STOCK_FALLBACK,
                          "native_reply_modes": ACK})
        self.assertTrue(self.store.state()["online"])
        self.store.record("doubao", {"seconds": 12, "tokens": 4, "cost_cny": .012})
        self.store.record("doubao", {"sessions": 1})
        self.store.record("gemini", {"input_audio": 9, "output_text": 12, "cost_usd": .003})
        rows = self.store.state()["usage"]
        self.assertEqual([r["tokens"] for r in rows], [4, 21])
        self.assertEqual([r["cost"] for r in rows], [.012, .003])
        self.assertEqual(rows[0]["sessions"], 1)

    async def post(self, device, path, origin, data, token=""):
        app = application(self.store, self.ip, self.net, device)
        app.freeze()
        headers = {"Host": self.ip + (":18762" if device else ":18761"),
                   "Origin": origin, "Content-Type": "application/json", "Authorization": "Bearer " + token}
        req = make_mocked_request("POST", path, headers=headers, app=app).clone(remote=self.ip)
        req.json = AsyncMock(return_value=data)
        return await app._handle(req)

    async def test_http(self):
        with self.assertRaises(web.HTTPForbidden):
            await self.post(False, "/api/settings", "http://foreign", {"revision": 1})
        with self.assertRaises(web.HTTPForbidden):
            await self.post(True, "/device/settings", "", {})
        r = await self.post(False, "/api/settings", "http://" + self.ip + ":18761",
                            {"revision": 1, "sensitivity": "max"})
        self.assertEqual(r.status, 200)
        self.assertEqual(r.headers["Cache-Control"], "no-store")
        r = await self.post(True, "/device/settings", "", {"active": False, "applied_revision": 1}, self.device)
        self.assertEqual(json.loads(r.body), {"threshold": .02, "revision": 2,
                                              "native_prompts": STOCK_FALLBACK, "native_reply_modes": ACK})
        self.assertEqual(self.store.applied, 1)

    def test_old_settings_defaults_partial_edits_and_reload(self):
        self.assertEqual(self.store.state()["native_prompts"], QUIET)
        self.assertNotIn("native_prompts", json.loads((self.root/"settings.json").read_text()))
        self.store.update({"revision": 1, "native_prompts": {"brightness": True, "volume": True}})
        self.store.update({"revision": 2, "native_prompts": {"brightness": False}})
        self.store.update({"revision": 3, "sensitivity": "max"})
        with self.assertRaises(FileExistsError):
            self.store.update({"revision": 3, "native_prompts": {"volume": False}})
        state = self.store.state()
        self.assertEqual(state["native_prompts"], {**QUIET, "volume": True})
        self.assertEqual(state["native_reply_modes"], {**ACK, "brightness": "mute", "volume": "stock"})
        self.assertEqual(self.store.settings["keys"], self.settings["keys"])
        self.assertEqual(state["provider"], self.settings["provider"])
        self.store.heartbeat({"active": False, "applied_revision": 4,
                              "native_filter": 31, "native_suppressed": 45})
        loaded = Store(self.root)
        self.addCleanup(loaded.db.close)
        self.assertEqual(loaded.state()["native_prompts"], state["native_prompts"])
        for name in ("native_filter", "native_suppressed"):
            self.assertEqual(loaded.state()[name], 0)
            self.assertNotIn(name, loaded.settings)

    def test_native_mask_expires_and_legacy_heartbeat_disables_controls(self):
        self.assertEqual(NATIVE_BITS, {"color_temp": 1, "brightness": 2, "lighting": 4,
                                       "volume": 8, "alarm_volume": 16})
        for mask in (1, 2, 4, 8, 16, 7, 24, 31):
            self.store.heartbeat({"active": False, "applied_revision": 1,
                                  "native_filter": mask, "native_suppressed": 9})
            self.assertEqual(self.store.state()["native_filter"], mask)
            self.assertEqual(self.store.state()["native_suppressed"], 9)
        self.store.native_seen -= 60
        self.store.live = True
        self.assertEqual(self.store.state()["native_filter"], 0)
        self.store.heartbeat({"active": True, "applied_revision": 1})
        self.assertEqual(self.store.state()["native_filter"], 0)
        self.assertEqual(self.store.state()["native_suppressed"], 0)

    async def test_native_only_authenticated_independent_lease(self):
        report = {"native_only": True, "native_filter": 7, "native_suppressed": 9,
                  "applied_revision": 0}
        with self.assertRaises(web.HTTPForbidden):
            await self.post(True, "/device/settings", "", report)
        result = await self.post(True, "/device/settings", "", report, self.device)
        self.assertEqual(json.loads(result.body),
                         {"revision": 1, "threshold": .035, "native_prompts": STOCK_FALLBACK,
                          "native_reply_modes": ACK})
        state = self.store.state()
        self.assertFalse(state["online"] or state["active"])
        self.assertIsNone(state["last_seen"])
        self.assertEqual(state["native_filter"], 7)
        self.store.heartbeat({"active": True, "applied_revision": 1})
        self.assertEqual(self.store.state()["applied_revision"], 0)
        self.assertEqual(self.store.applied, 1)
        self.store.last_seen -= 10
        before = self.store.state()
        self.store.heartbeat({**report, "applied_revision": 1})
        after = self.store.state()
        self.assertEqual(after["applied_revision"], 1)
        for field in ("online", "active", "last_seen", "usage", "revision", "provider"):
            self.assertEqual(after[field], before[field])
        self.store.heartbeat({"active": False, "applied_revision": 0})
        self.assertEqual(self.store.state()["applied_revision"], 0)
        self.assertEqual(self.store.state()["native_suppressed"], 9)
        self.store.native_seen -= 54
        stamp = self.store.native_seen
        self.store.heartbeat({"active": False, "applied_revision": 1})
        self.assertEqual(self.store.native_seen, stamp)
        self.store.native_seen -= 2
        self.assertEqual(self.store.state()["native_filter"], 0)
        self.assertEqual(self.store.state()["native_suppressed"], 0)
        self.assertEqual(self.store.state()["applied_revision"], 1)

    def test_full_client_supersedes_sidecar_and_old_heartbeats_do_not_block_it(self):
        self.store.heartbeat({"active": True, "applied_revision": 1})
        report = {"native_only": True, "native_filter": 7, "native_suppressed": 9,
                  "applied_revision": 0}
        self.store.heartbeat(report)
        self.assertEqual(self.store.state()["native_filter"], 7)
        self.store.heartbeat({"active": True, "applied_revision": 1,
                              "native_filter": 31, "native_suppressed": 1})
        self.store.heartbeat(report)
        state = self.store.state()
        self.assertEqual((state["native_filter"], state["native_suppressed"],
                          state["applied_revision"]), (31, 1, 1))
        self.store.native_seen -= 56
        self.store.heartbeat(report)
        self.assertEqual(self.store.state()["native_filter"], 7)
        self.assertEqual(self.store.state()["applied_revision"], 0)

    def test_invalid_sidecar_does_not_change_either_heartbeat(self):
        report = {"native_only": True, "native_filter": 7, "native_suppressed": 2,
                  "applied_revision": 0}
        before = self.store.state()
        for data in [{**report, "active": True}, {**report, "native_only": 1},
                     {**report, "applied_revision": 2}, {**report, "native_suppressed": False},
                     *[{k: v for k, v in report.items() if k != missing} for missing in report]]:
            with self.assertRaises(ValueError):
                self.store.heartbeat(data)
        self.assertEqual(self.store.state(), before)
        self.assertIsNone(self.store.native_seen)

    async def test_native_settings_device_exchange_and_conflict(self):
        origin = "http://" + self.ip + ":18761"
        edit = {"revision": 1, "native_prompts": {"alarm_volume": True}}
        saved = await self.post(False, "/api/settings", origin, edit)
        self.assertEqual(saved.status, 200)
        state = json.loads(saved.body)
        self.assertEqual(state["native_filter"], 0)
        self.assertEqual(state["native_prompts"], {**QUIET, "alarm_volume": True})
        self.assertEqual((await self.post(False, "/api/settings", origin, edit)).status, 409)
        heartbeat = {"active": False, "applied_revision": 1, "native_filter": 16, "native_suppressed": 7}
        response = await self.post(True, "/device/settings", "", heartbeat, self.device)
        self.assertEqual(json.loads(response.body), {"revision": 2, "threshold": .035,
                                                    "native_reply_modes": {**ACK, "alarm_volume": "stock"},
                                                    "native_prompts": STOCK_FALLBACK})
        app = application(self.store, self.ip, self.net)
        app.freeze()
        request = make_mocked_request("GET", "/api/state", headers={"Host": self.ip + ":18761"},
                                      app=app).clone(remote=self.ip)
        public = json.loads((await app._handle(request)).body)
        self.assertEqual(public["native_filter"], 16)
        self.assertEqual(public["native_suppressed"], 7)
        self.assertEqual(public["applied_revision"], 1)
        self.assertEqual(public["native_prompts"], state["native_prompts"])

    def test_legacy_false_migrates_to_ack_true_to_stock_and_new_mode_takes_priority(self):
        old = json.loads((self.root/"settings.json").read_text())
        old["native_prompts"] = {"color_temp": False, "brightness": True, "volume": False}
        old["native_reply_modes"] = {"volume": "mute"}
        (self.root/"settings.json").write_text(json.dumps(old))
        store = Store(self.root)
        self.addCleanup(store.db.close)
        self.assertEqual(store.state()["native_reply_modes"], {**ACK, "brightness": "stock", "volume": "mute"})
        self.assertEqual(json.loads((self.root/"settings.json").read_text()), old)
        store.update({"revision": 1, "native_reply_modes": {"lighting": "mute"}})
        new = json.loads((self.root/"settings.json").read_text())
        self.assertEqual(new["native_reply_modes"],
                         {**ACK, "brightness": "stock", "volume": "mute", "lighting": "mute"})
        self.assertEqual(new["keys"], old["keys"])
        self.assertEqual(new["provider"], old["provider"])

    async def test_presets_and_native_legacy_fallback(self):
        edit = {"revision": 1, "native_reply_modes": {"volume": "stock", "alarm_volume": "mute"}}
        update = await self.post(False, "/api/settings", "http://" + self.ip + ":18761", edit)
        self.assertEqual(update.status, 200)
        modes = {**ACK, "volume": "stock", "alarm_volume": "mute"}
        self.assertEqual(json.loads(update.body)["native_reply_modes"], modes)
        original = {"active": False, "applied_revision": 2}
        self.store.heartbeat(original)
        report = {"native_only": True, "native_filter": 31, "native_suppressed": 8, "applied_revision": 2}
        for extra in ({}, {"native_ack": False}, {"native_ack": True, "native_acknowledged": 6}):
            response = await self.post(True, "/device/settings", "", {**report, **extra}, self.device)
            self.assertEqual(response.status, 200)
            packet = json.loads(response.body)
            self.assertEqual(packet["native_reply_modes"], modes)
            fallback = not extra.get("native_ack", False)
            self.assertEqual(packet["native_prompts"],
                             {**dict.fromkeys(ACK, fallback), "volume": True, "alarm_volume": False})
            legacy = self.store.heartbeat(original)
            self.assertEqual(legacy["native_prompts"], {**STOCK_FALLBACK, "alarm_volume": False})
            state = self.store.state()
            self.assertEqual(state["native_ack"], not fallback)
            self.assertEqual(state["native_acknowledged"], extra.get("native_acknowledged", 0))
        self.store.native_seen -= 56
        self.assertFalse(self.store.state()["native_ack"])
        self.assertEqual(self.store.state()["native_acknowledged"], 0)
        self.store.heartbeat({**original, "native_filter": 8, "native_ack": True, "native_acknowledged": 2})
        self.assertTrue(self.store.state()["native_ack"])
        self.assertEqual(self.store.state()["native_acknowledged"], 2)
        self.assertNotIn("native_acknowledged", json.loads((self.root/"settings.json").read_text()))

    def test_invalid_modes_and_telemetry_are_rejected(self):
        for modes in (1, None, [], {"bogus": "ack"}, {"volume": "yes"}, {"color_temp": False}):
            with self.assertRaises(ValueError):
                self.store.update({"revision": 1, "native_reply_modes": modes})
        with self.assertRaises(ValueError):
            self.store.update({"revision": 1, "native_reply_modes": ACK, "native_prompts": QUIET})
        for extra in ({"native_ack": 1}, {"native_ack": "true"}, {"native_acknowledged": -1},
                      {"native_acknowledged": True}, {"native_acknowledged": "abc"}):
            with self.assertRaises(ValueError):
                self.store.heartbeat({"active": False, "applied_revision": 1, "native_filter": 7, **extra})
        self.assertIsNone(self.store.last_seen)
        self.assertEqual(self.settings, self.store.settings)

    async def test_reject_bad_prompts_or_heartbeat_text_before_any_mutation(self):
        origin = "http://" + self.ip + ":18761"
        for entry in (1, [], None, {"unknown": False}, {"volume": 1}, {"lighting": "false"}):
            change = {"revision": 1, "native_prompts": entry}
            self.assertEqual((await self.post(False, "/api/settings", origin, change)).status, 400)
        for extra in ({"native_filter": -1}, {"native_filter": 32}, {"native_filter": True},
                      {"native_suppressed": -1}, {"native_suppressed": "1"}, {"text": "private"}):
            data = {"active": False, "applied_revision": 1, **extra}
            self.assertEqual((await self.post(True, "/device/settings", "", data, self.device)).status, 400)
        self.assertIsNone(self.store.last_seen)
        self.assertEqual(self.store.settings, self.settings)
