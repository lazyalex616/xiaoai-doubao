"""Seeduplex v3 gateway tests against in-memory WebSocket fixtures only."""

import asyncio
import json
import unittest

from aiohttp import WSMsgType

if __package__:
    from . import doubao, gemini
    from .test_gemini import PCM, Http, Socket, frame
else:
    import doubao
    import gemini
    from test_gemini import PCM, Http, Socket, frame


def create(**overrides):
    return {"type": "session.create", "session": {
        "id": "dialog-id", "model": "old-model", "instructions": "用中文。 "
        "Volume requests: say only '好的'; handled locally, never say you cannot.",
        "audio": {"input": {"format": {"type": "pcm", "rate": 16000}},
                  "output": {"format": {"type": "pcm", "rate": 24000}, "voice": "fixture"}},
        "local_volume": True, "resume": True,
        "extension": {"dialog": {"extra": {"volc_websearch_api_key": "device-old-secret",
                                            "strict_audit": True, "enable_volc_websearch": True}}},
        **overrides}}


def call(call_id="abc", **args):
    return {"type": "response.function_call_arguments.done", "items": [
        {"type": "function_call", "name": "speaker_volume", "call_id": call_id,
         "arguments": json.dumps(args)}]}


def done():
    return {"type": "response.done", "event_id": "r1", "response": {"usage": {
        "input_tokens": 6, "output_tokens": 9, "total_tokens": 15, "web_search_count": 1,
        "input_token_details": {"text_tokens": 2, "audio_tokens": 4, "cached_tokens": 1,
                                "cached_text_tokens": 1, "cached_audio_tokens": 0},
        "output_token_details": {"text_tokens": 3, "audio_tokens": 6}}}}


class Protocol(unittest.TestCase):
    def test_official_sibling_extension_instead_of_legacy_nested_field(self):
        for service in ("default", "web_global_api", "web_custom_api"):
            event = doubao._create(create(), True, "fixture-search", service)
            session = event["session"]
            self.assertEqual(session["model"], "1.2.6.1")
            self.assertEqual(session["id"], "dialog-id")
            self.assertEqual(session["audio"], create()["session"]["audio"])
            self.assertIn("用中文", session["instructions"])
            self.assertNotIn("handled locally", session["instructions"])
            for key in ("local_volume", "resume", "extension"):
                self.assertNotIn(key, session)
            extra = event["extension"]["dialog"]["extra"]
            self.assertTrue(extra["strict_audit"])
            self.assertTrue(extra["enable_volc_websearch"])
            self.assertEqual(extra["volc_websearch_api_key"], "fixture-search")
            self.assertEqual(extra["volc_websearch_result_count"], 5)
            self.assertNotIn("device-old-secret", json.dumps(event))
            if service == "default":
                self.assertNotIn("volc_websearch_type", extra)
            else:
                self.assertEqual(extra["volc_websearch_type"], service)
            schema = session["tools"][0]
            self.assertEqual((schema["type"], schema["name"]), ("function", "speaker_volume"))
            self.assertEqual(schema["parameters"]["type"], "object")
            self.assertEqual(schema["parameters"]["properties"]["action"]["enum"], gemini._ACTIONS)
            self.assertEqual(schema["parameters"]["properties"]["room"]["enum"], list(gemini._ROOMS))
            self.assertEqual(gemini._VOLUME["parameters"]["type"], "OBJECT")

    def test_search_off_removes_credentials_and_gemini_id(self):
        for event in (create(id="gm-opaque"), create(resume=False)):
            result = doubao._create(event, False, "fixture-search", "default")
            self.assertNotIn("id", result["session"])
            self.assertFalse(result["extension"]["dialog"]["extra"]["enable_volc_websearch"])
            self.assertNotIn("volc_websearch_api_key", json.dumps(result))
            self.assertNotIn("fixture-search", json.dumps(result))
        self.assertNotIn("tools", doubao._create(create(local_volume=False),
                                                 False, "", "default")["session"])
        for key, mode in (("", "default"), ("example", "bad_type")):
            with self.assertRaises(ValueError):
                doubao._create(create(), True, key, mode)

    def test_cached_billing_and_incomplete_usage(self):
        self.assertEqual(doubao._usage(done()), {"tokens": 15, "cost_cny": .002375,
                                               "searches": 1, "partial": False})
        event = {"usage": {"input_text_tokens": 2, "input_audio_tokens": 4,
                           "output_text_tokens": 3, "output_audio_tokens": 6,
                           "cached_input_tokens": 1}}
        result = doubao._usage(event)
        self.assertEqual(result["cost_cny"], .002305)
        self.assertTrue(result["partial"])
        self.assertEqual(event["usage"]["total_tokens"], 15)
        self.assertTrue(event["usage"]["estimated"])
        for usage in (None, {"total_tokens": -2}, {"total_tokens": True}, {"input_tokens": 2},
                      {"total_tokens": 10, "secret": "hidden"}):
            event = {"usage": usage}
            result = doubao._usage(event)
            self.assertTrue(result["partial"])
            self.assertIs(type(event["usage"]["total_tokens"]), int)
            self.assertNotIn("hidden", str(result))


class Gateway(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.device, self.cloud, self.records = Socket(), Socket(), []
        self.session = doubao._Session(self.device, self.cloud, self.records.append, True,
                                       ("voice-secret", "search-secret"))
        self.session.active = True

    async def test_gateway_audio_billing_and_graceful_shutdown(self):
        http = Http(self.cloud)
        self.device.rx.put_nowait(frame(create()))
        task = asyncio.create_task(doubao.bridge(self.device, http, "voice-secret", doubao.MODEL,
                                                 True, self.records.append, "search-secret", "default"))
        sent = await self.cloud.read("session.create")
        url, options = http.calls[0]
        self.assertEqual(url, "wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue")
        self.assertEqual(options["headers"], {"X-Api-Key": "voice-secret"})
        self.assertNotIn("voice-secret", json.dumps(sent))
        self.cloud.rx.put_nowait(frame({"type": "session.created", "session": {
            "id": "new-dialog", "extension": sent["extension"]}}))
        self.assertEqual((await self.device.read("session.created"))["session"], {"id": "new-dialog"})
        for event in ({"type": "input_audio_buffer.append", "audio": PCM},
                      {"type": "response.cancel"}):
            self.device.rx.put_nowait(frame(event))
            self.assertEqual(await self.cloud.read(), event)
        for event in ({"type": "response.output_audio.delta", "delta": PCM},
                      {"type": "conversation.item.input_audio_transcription.completed",
                       "transcript": "你好"}):
            self.cloud.rx.put_nowait(frame(event))
            self.assertEqual(await self.device.read(), event)
        self.cloud.rx.put_nowait(frame(done()))
        self.assertEqual((await self.device.read("response.done"))["usage"]["total_tokens"], 15)
        self.device.rx.put_nowait(frame({"type": "session.close"}))
        await self.cloud.read("session.close")
        self.cloud.rx.put_nowait(frame({"type": "session.closed"}))
        await self.device.read("session.closed")
        await asyncio.wait_for(task, 1)
        self.assertTrue(self.cloud.closed)
        self.assertEqual(self.records[0]["tokens"], 15)
        self.assertIn("seconds", self.records[1])
        self.assertNotIn("你好", json.dumps(self.records, ensure_ascii=False))

    async def test_local_receipts_use_tool_role_and_matching_provider_call_id(self):
        for i, (args, result) in enumerate((
            ({"action": "set", "value": 30}, {"value": 30}),
            ({"action": "status"}, {"status": 1}),
            ({"action": "night_status"}, {"data": {"sleep_mode": "night", "start": "23:30"}}),
            ({"action": "create_timer", "seconds": 300}, {"data": {"timestamp": 900, "volume": 40}}),
            ({"action": "create_alarm", "hour": 8, "minute": 30}, {"data": {"timestamp": 1000}}),
            ({"action": "color_temp", "room": "书房", "value": 6500},
             {"data": {"submitted": True, "verified": False}}),
        )):
            await self.session.from_cloud(call(str(i), **args))
            req = await self.device.read("local.volume.request")
            local = req.pop("call_id")
            self.assertNotEqual(local, str(i))
            self.assertEqual(req, {"type": "local.volume.request", **args})
            await self.session.from_device({"type": "local.volume.result", "call_id": local,
                                            "ok": True, **result})
            answer = await self.cloud.read("conversation.item.create")
            item = answer["items"][0]
            self.assertEqual((item["call_id"], item["role"]), (str(i), "tool"))
            self.assertEqual(item["content"][0]["type"], "input_text")
            self.assertEqual(json.loads(item["content"][0]["text"]), {"ok": True, **result})
            await self.session.from_cloud(call(str(i), **args))
            self.assertTrue(self.device.tx.empty())

    async def test_whole_home_blocked_without_current_asr(self):
        transcript = "conversation.item.input_audio_transcription.completed"
        await self.session.from_cloud({"type": transcript, "transcript": "把客厅灯关掉"})
        await self.device.read(transcript)
        await self.session.from_cloud(call("denied", action="light_off", room="全屋"))
        result = await self.cloud.read("conversation.item.create")
        self.assertIn("没有确认全屋", json.loads(result["items"][0]["content"][0]["text"])["error"])
        self.assertTrue(self.device.tx.empty())
        await self.session.from_cloud({"type": transcript, "transcript": "打开全屋的灯"})
        await self.device.read(transcript)
        await self.session.from_cloud(done())
        await self.device.read("response.done")
        await self.session.from_cloud(call("late", action="light_on", room="全屋"))
        await self.cloud.read("conversation.item.create")
        self.assertTrue(self.device.tx.empty())
        await self.session.from_cloud({"type": "input_audio_transcription.completed", "text": "关闭全屋的灯"})
        await self.device.read()
        await self.session.from_cloud(call("allowed", action="light_off", room="全屋"))
        self.assertEqual((await self.device.read("local.volume.request"))["room"], "全屋")

    async def test_invalid_calls_do_not_trigger_actions_or_pass_through(self):
        await self.session.from_cloud({"type": "local.volume.request", "action": "up"})
        await self.session.from_device({"type": "local.volume.result", "call_id": "unsolicited"})
        self.assertTrue(self.cloud.tx.empty())
        for i, args in enumerate(({"action": "set", "value": -1}, {"action": "light_on"},
                                  {"action": "create_alarm", "hour": 6},
                                  {"action": "play", "url": "not allowed"})):
            await self.session.from_cloud(call(str(i), **args))
            item = (await self.cloud.read("conversation.item.create"))["items"][0]
            self.assertIn("error", json.loads(item["content"][0]["text"]))
        self.assertTrue(self.device.tx.empty())

    async def test_redaction_idle_and_duplicate_accounting(self):
        event = done()
        event["details"] = {"error": "credentials: voice-secret", "volc_websearch_api_key": "private"}
        event["response"]["usage"]["debug"] = "echo search-secret"
        await self.session.from_cloud(event)
        await self.session.from_cloud(event)
        self.assertEqual(len(self.records), 1)
        msg = await self.device.read("response.done")
        for marker in ("private", "voice-secret", "search-secret"):
            self.assertNotIn(marker, json.dumps(msg))
        self.assertTrue(self.device.tx.empty())
        await self.session.from_cloud({"type": "error", "error": {
            "status_code": "45000003", "message": "never echo search-secret"}})
        reply = await self.device.read("error")
        self.assertEqual(reply["error"]["code"], 45000003)
        self.assertNotIn("search-secret", str(reply))

    async def test_failed_redirect_guard_and_bad_model_send_nothing(self):
        for model, traces in (("other", [gemini.provider_trace()]), (doubao.MODEL, [])):
            http = Http(self.cloud)
            http.trace_configs = traces
            with self.assertRaisesRegex(RuntimeError, "^Seeduplex unavailable$"):
                await doubao.bridge(Socket(frame(create())), http, "voice-secret", model, True,
                                    self.records.append, "search-secret", "default")
            self.assertEqual(http.calls, [])

    async def test_never_replay_after_cancellation_or_timeout(self):
        await self.session.from_cloud(call(action="light_on", room="当前房间"))
        req = await self.device.read()
        call_id, _, action = self.session.pending[req["call_id"]]
        self.session.pending[req["call_id"]] = (call_id, 0, action)
        self.device.rx.put_nowait(frame(1000, WSMsgType.CLOSE))
        await asyncio.wait_for(self.session.run(), 1)
        answer = await self.cloud.read("conversation.item.create")
        self.assertIn("timed out", answer["items"][0]["content"][0]["text"])
        await self.session.from_cloud(call(action="light_on", room="当前房间"))
        self.assertTrue(self.device.tx.empty())


if __name__ == "__main__":
    unittest.main()
