import ipaddress
import json
import tempfile
import unittest
from pathlib import Path
from unittest.mock import AsyncMock

from aiohttp import web
from aiohttp.test_utils import make_mocked_request

from .server import Store, allowed, application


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
                         {"threshold": .035, "revision": 1})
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
        self.assertEqual(json.loads(r.body), {"threshold": .02, "revision": 2})
        self.assertEqual(self.store.applied, 1)
