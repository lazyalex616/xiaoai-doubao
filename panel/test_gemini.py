"""In-memory wire tests. No network, credentials, or physical devices."""

import asyncio
import base64
import json
import unittest
from types import SimpleNamespace

from aiohttp import ClientSession, WSMsgType

if __package__:
    from . import gemini
else:
    import gemini


def frame(body, kind=WSMsgType.TEXT):
    if kind in (WSMsgType.TEXT, WSMsgType.BINARY):
        body = json.dumps(body)
        if kind == WSMsgType.BINARY:
            body = body.encode()
    return SimpleNamespace(type=kind, data=body)


class Socket:
    def __init__(self, *messages):
        self.rx = asyncio.Queue()
        self.tx = asyncio.Queue()
        self.closed = False
        for msg in messages:
            self.rx.put_nowait(msg)

    def get(self, name):
        if name == "peer":
            return "192.0.2.1"

    async def receive(self):
        return await self.rx.get()

    async def send_json(self, data):
        await self.tx.put(json.loads(json.dumps(data)))

    async def read(self, kind=None):
        item = await asyncio.wait_for(self.tx.get(), 1)
        if kind and item["type"] != kind:
            raise AssertionError("Unexpected event type " + item["type"])
        return item

    async def close(self):
        self.closed = True


class Http:
    def __init__(self, *sockets):
        self.trace_configs = [gemini.provider_trace()]
        self.sockets = list(sockets)
        self.calls = []

    async def ws_connect(self, url, **kwargs):
        self.calls.append((url, kwargs))
        return self.sockets.pop(0)


PCM = base64.b64encode(bytes(640)).decode()
AUDIO = {"parts": [{"inlineData": {"mimeType": "audio/pcm;rate=24000", "data": PCM}}]}
USAGE = {
    "promptTokenCount": 125,
    "responseTokenCount": 31,
    "totalTokenCount": 156,
    "thoughtsTokenCount": 7,
    "cachedContentTokenCount": 30,
    "cacheTokensDetails": [{"modality": "AUDIO", "tokenCount": 30}],
    "promptTokensDetails": [{"modality": "AUDIO", "tokenCount": 90},
                            {"modality": "TEXT", "tokenCount": 35}],
    "responseTokensDetails": [{"modality": "AUDIO", "tokenCount": 21},
                              {"modality": "TEXT", "tokenCount": 10}],
}


def create(**overrides):
    return frame({"type": "session.create", "session": {
        "instructions": "用中文回答", "id": "private-doubao-id", "model": "ignored",
        "extension": {"dialog": {"extra": {"volc_websearch_api_key": "never-forward"}}},
        **overrides}})


def tool(call_id="id-1", **args):
    return {"toolCall": {"functionCalls": [{"id": call_id, "name": "speaker_volume",
                                            "args": args}]}}


class Adapter(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        gemini._resume = None
        self.device = Socket()
        self.cloud = Socket()
        self.rows = []
        self.wire = gemini._Session(self.device, self.cloud, self.rows.append, True, None)

    def tearDown(self):
        gemini._resume = None

    async def test_full_session(self):
        self.device.rx.put_nowait(create(local_volume=True))
        self.cloud.rx.put_nowait(frame({"setupComplete": {}}, WSMsgType.BINARY))
        http = Http(self.cloud)
        relay = asyncio.create_task(gemini.bridge(self.device, http, "fixture-key", gemini.MODEL,
                                                  True, self.rows.append))
        setup = (await self.cloud.read())["setup"]
        url, kwargs = http.calls[0]
        self.assertNotIn("fixture-key", url)
        self.assertEqual(kwargs["headers"], {"x-goog-api-key": "fixture-key"})
        for marker in ("private-doubao-id", "never-forward", "fixture-key"):
            self.assertNotIn(marker, json.dumps(setup))
        self.assertEqual(setup["model"], "models/gemini-live-1")
        self.assertEqual(setup["tools"][0], {"googleSearch": {}})
        self.assertIn("functionDeclarations", setup["tools"][1])
        created = await self.device.read("session.created")
        self.assertTrue(created["session"]["id"].startswith("gm-"))
        self.device.rx.put_nowait(frame({"type": "input_audio_buffer.append", "audio": PCM}))
        upstream_audio = (await self.cloud.read())["realtimeInput"]["audio"]
        self.assertEqual(upstream_audio, {"mimeType": "audio/pcm;rate=16000", "data": PCM})
        for msg in [
            {"voiceActivity": {"type": "ACTIVITY_START"}},
            {"serverContent": {"inputTranscription": {"text": "天"}}},
            {"serverContent": {"inputTranscription": {"text": "气"}}},
            {"serverContent": {"modelTurn": AUDIO, "outputTranscription": {"text": "晴"}}},
            {"serverContent": {"groundingMetadata": {"webSearchQueries": ["one", "two"]}}},
            {"usageMetadata": {"promptTokenCount": 9}},
            {"serverContent": {"turnComplete": True}, "usageMetadata": USAGE},
        ]:
            self.cloud.rx.put_nowait(frame(msg, WSMsgType.BINARY))
        await self.device.read(gemini._ASR + "started")
        await self.device.read(gemini._ASR + "delta")
        await self.device.read(gemini._ASR + "delta")
        result = await self.device.read(gemini._ASR + "completed")
        self.assertEqual(result["transcript"], "天气")
        start = await self.device.read("response.created")
        await self.device.read("response.output_text.delta")
        chunk = await self.device.read("response.output_audio.delta")
        self.assertEqual(chunk["delta"], PCM)
        self.assertEqual(chunk["response_id"], start["response_id"])
        self.assertEqual((await self.device.read("response.output_text.done"))["text"], "晴")
        await self.device.read("response.output_audio.done")
        self.assertEqual((await self.device.read("response.done"))["usage"], {"total_tokens": 156})
        self.device.rx.put_nowait(frame({"type": "session.close"}))
        await self.device.read("session.closed")
        await asyncio.wait_for(relay, 1)
        self.assertTrue(self.cloud.closed)
        self.assertEqual(len(self.rows), 2)
        self.assertEqual(self.rows[0], {"input_audio": 90, "input_text": 35,
                                        "output_audio": 21, "output_text": 17,
                                        "cached": 30, "searches": 2, "cost_usd": 0.00053925})
        self.assertIn("seconds", self.rows[1])
        self.assertTrue(all(type(n) in (int, float) for row in self.rows for n in row.values()))

    async def test_cloud_interrupt_clears_audio_without_closing_next_user_turn(self):
        await self.wire.from_cloud({"serverContent": {"modelTurn": AUDIO}})
        await self.device.read("response.created")
        await self.device.read("response.output_audio.delta")
        await self.wire.from_cloud({"serverContent": {"interrupted": True}})
        await self.device.read(gemini._ASR + "started")
        await self.wire.from_device({"type": "response.cancel"})
        await self.wire.from_cloud({"serverContent": {"modelTurn": AUDIO, "turnComplete": True}})
        await self.device.read("response.canceled")
        await self.device.read("response.output_audio.done")
        self.assertTrue((await self.device.read("response.done"))["usage"]["estimated"])
        self.assertEqual(self.rows, [])
        await self.wire.from_cloud({"serverContent": {"inputTranscription": {"text": "再见"}}})
        await self.device.read(gemini._ASR + "delta")
        await self.wire.from_cloud({"serverContent": {"modelTurn": AUDIO}})
        self.assertEqual((await self.device.read(gemini._ASR + "completed"))["transcript"], "再见")
        await self.device.read("response.created")
        await self.device.read("response.output_audio.delta")

    async def test_delayed_asr_does_not_interrupt_playback(self):
        await self.wire.from_cloud({"serverContent": {"modelTurn": AUDIO}})
        await self.device.read("response.created")
        await self.device.read("response.output_audio.delta")
        await self.wire.from_cloud({"serverContent": {"inputTranscription": {"text": "今天"}}})
        await self.device.read(gemini._ASR + "delta")
        await self.wire.from_cloud({"serverContent": {"turnComplete": True}})
        await self.device.read(gemini._ASR + "completed")

    async def test_wake_cancels_stale_output_mute_commit_and_greeting(self):
        await self.wire.from_cloud({"serverContent": {"modelTurn": AUDIO}})
        await self.device.read("response.created")
        await self.device.read("response.output_audio.delta")
        await self.wire.from_device({"type": "response.cancel"})
        await self.wire.from_cloud({"serverContent": {"modelTurn": AUDIO}})
        self.assertTrue(self.device.tx.empty())
        await self.wire.from_device({"type": "input_audio_mute.commit"})
        self.assertEqual(await self.cloud.read(), {"realtimeInput": {"audioStreamEnd": True}})
        await self.wire.from_device({"type": "input_audio_buffer.append", "audio": PCM})
        self.assertTrue(self.cloud.tx.empty())
        await self.wire.from_device({"type": "input_audio_unmute.commit"})
        await self.wire.from_device({"type": "input_audio_buffer.commit"})
        self.assertEqual(await self.cloud.read(), {"realtimeInput": {"audioStreamEnd": True}})
        await self.wire.from_device({"type": "speech_text_buffer.commit", "text": "晚安"})
        self.assertIn("晚安", (await self.cloud.read())["realtimeInput"]["text"])

    async def test_volume_requires_exact_call_and_valid_readback(self):
        await self.wire.from_cloud(tool(action="set", value=40))
        request = await self.device.read("local.volume.request")
        self.assertEqual((request["action"], request["value"]), ("set", 40))
        await self.wire.from_cloud(tool(action="set", value=40))
        self.assertTrue(self.device.tx.empty())
        result = {"type": "local.volume.result", "ok": True, "value": 39, "call_id": "invalid"}
        await self.wire.from_device(result)
        self.assertTrue(self.cloud.tx.empty())
        result["call_id"] = request["call_id"]
        await self.wire.from_device(result)
        response = (await self.cloud.read())["toolResponse"]["functionResponses"][0]
        self.assertIn("error", response["response"])
        await self.wire.from_cloud(tool("exact", action="set", value=40))
        exact = await self.device.read("local.volume.request")
        await self.wire.from_device({**result, "call_id": exact["call_id"], "value": 40})
        answer = (await self.cloud.read())["toolResponse"]["functionResponses"][0]
        self.assertEqual(answer["response"], {"ok": True, "value": 40})
        await self.wire.from_device(result)
        self.assertTrue(self.cloud.tx.empty())

    async def test_volume_limits_cannot_report_change(self):
        for action, value in [("up", 100), ("down", 0)]:
            await self.wire.from_cloud(tool(action, action=action))
            req = await self.device.read("local.volume.request")
            await self.wire.from_device({"type": "local.volume.result", "call_id": req["call_id"],
                                         "ok": False, "value": value, "at_limit": True})
            answer = (await self.cloud.read())["toolResponse"]["functionResponses"][0]
            self.assertEqual(answer["response"]["value"], value)
            self.assertIn("no change", answer["response"]["error"])

    async def test_explicit_native_media_and_readback(self):
        config = gemini._setup({}, True, True)
        self.assertIn("explicitly", config["systemInstruction"]["parts"][0]["text"])
        declaration = config["tools"][1]["functionDeclarations"][0]
        for i, action in enumerate(("play", "pause", "prev", "next", "status")):
            self.assertIn(action, declaration["parameters"]["properties"]["action"]["enum"])
            await self.wire.from_cloud(tool(str(i), action=action))
            req = await self.device.read("local.volume.request")
            self.assertEqual(req["action"], action)
            self.assertNotIn("value", req)
            result = {"ok": True}
            if action != "prev":
                result["status"] = 3 if action == "status" else i % 3
            await self.wire.from_device({"type": "local.volume.result", "call_id": req["call_id"],
                                         "extra": "never-forward", **result})
            answer = (await self.cloud.read())["toolResponse"]["functionResponses"][0]
            self.assertEqual(answer["response"], result)
        for i, status in enumerate((None, False, -1, 4, "2")):
            await self.wire.from_cloud(tool("bad-" + str(i), action="status"))
            req = await self.device.read("local.volume.request")
            await self.wire.from_device({"type": "local.volume.result", "call_id": req["call_id"],
                                         "ok": True, "status": status})
            answer = (await self.cloud.read())["toolResponse"]["functionResponses"][0]
            self.assertIn("error", answer["response"])

    async def test_native_status_and_explicit_schedules(self):
        requests = [
            ({"action": "night_status"}, {"sleep_mode": "night", "light": "normal", "volume": "night",
                                          "total": "normal", "start": "20:00", "stop": "07:00"}),
            ({"action": "voice_status"}, {"vendor": "原声", "language": "普通话"}),
            ({"action": "alarms"}, {"count": 0, "alarms": []}),
            ({"action": "timers"}, {"count": 1, "timers": [{"timestamp": 900, "volume": 8}]}),
            ({"action": "create_timer", "seconds": 86400}, {"timestamp": 900, "volume": 8}),
            ({"action": "create_alarm", "hour": 23, "minute": 59}, {"timestamp": 900, "status": 1}),
        ]
        for i, (args, data) in enumerate(requests):
            await self.wire.from_cloud(tool(str(i), **args))
            req = await self.device.read("local.volume.request")
            call_id = req.pop("call_id")
            self.assertEqual(req, {"type": "local.volume.request", **args})
            await self.wire.from_device({"type": "local.volume.result", "call_id": call_id,
                                         "ok": True, "data": {**data, "label": "private"}})
            answer = (await self.cloud.read())["toolResponse"]["functionResponses"][0]
            self.assertEqual(answer["response"], {"ok": True, "data": data})
        rows = [{"timestamp": i, "title": "private"} for i in range(13)]
        data = gemini._speaker_data("alarms", {"count": 13, "alarms": rows})
        self.assertEqual(len(data["alarms"]), 10)
        self.assertNotIn("private", json.dumps(data))

    async def test_no_guessed_or_invalid_schedules(self):
        invalid = [
            {"action": "create_timer"}, {"action": "create_timer", "seconds": 0},
            {"action": "create_timer", "seconds": 86401}, {"action": "create_timer", "seconds": True},
            {"action": "create_alarm", "hour": 7}, {"action": "create_alarm", "hour": 24, "minute": 0},
            {"action": "create_alarm", "hour": 6, "minute": 60},
            {"action": "create_alarm", "hour": 7, "minute": 0, "repeat": True},
            {"action": "alarms", "seconds": None}, {"action": "play", "value": None},
        ]
        for i, args in enumerate(invalid):
            await self.wire.from_cloud(tool(str(i), **args))
            answer = (await self.cloud.read())["toolResponse"]["functionResponses"][0]
            self.assertIn("error", answer["response"])
        self.assertTrue(self.device.tx.empty())

    async def test_lights_are_submissions_not_verified_changes(self):
        for i, args in enumerate(({"action": "light_on", "room": "当前房间"},
                                  {"action": "light_off", "room": "卧室"},
                                  {"action": "brightness", "room": "客厅", "value": 100},
                                  {"action": "color_temp", "room": "书房", "value": 1700})):
            await self.wire.from_cloud(tool(str(i), **args))
            req = await self.device.read("local.volume.request")
            call_id = req.pop("call_id")
            self.assertEqual(req, {"type": "local.volume.request", **args})
            data = {"submitted": True, "verified": False}
            await self.wire.from_device({"type": "local.volume.result", "call_id": call_id,
                                         "ok": True, "data": data})
            response = (await self.cloud.read())["toolResponse"]["functionResponses"][0]["response"]
            self.assertEqual(response["data"], data)
        self.assertFalse(gemini._speaker_data("light_on", {"submitted": True, "verified": True}))
        for bad in ({"action": "light_on"}, {"action": "light_off", "room": "外面"},
                    {"action": "light_on", "room": "全屋", "value": 1},
                    {"action": "brightness", "room": "客厅", "value": 0},
                    {"action": "color_temp", "room": "客厅", "value": 6501}):
            self.assertFalse(gemini._valid_action(bad))

    async def test_whole_home_needs_explicit_current_user_audio(self):
        for utterance in ("关闭全屋灯", "帮我关所有的灯", "Turn off lights in the whole house."):
            self.assertTrue(gemini._explicit_whole_home(utterance))
        for utterance in ("开灯", "不要开全屋灯", "开厨房所有的灯", "这里所有灯", "别开全屋", ""):
            self.assertFalse(gemini._explicit_whole_home(utterance))
        args = {"action": "light_off", "room": "全屋"}
        await self.wire.from_cloud(tool("denied", **args))
        response = (await self.cloud.read())["toolResponse"]["functionResponses"][0]["response"]
        self.assertIn("没有确认全屋", response["error"])
        self.assertTrue(self.device.tx.empty())
        for part in ("关闭全", "屋灯"):
            await self.wire.from_cloud({"serverContent": {"inputTranscription": {"text": part}}})
        await self.device.read(gemini._ASR + "started")
        await self.device.read(gemini._ASR + "delta")
        await self.device.read(gemini._ASR + "delta")
        await self.wire.from_cloud(tool("approved", **args))
        req = await self.device.read("local.volume.request")
        self.assertEqual(req["room"], "全屋")
        await self.wire.from_device({"type": "local.volume.result", "call_id": req["call_id"], "ok": False})
        await self.cloud.read()
        await self.wire.from_cloud(tool("retry", **args))
        self.assertTrue(self.device.tx.empty())

    async def test_canceled_invalid_and_unsupported_tools(self):
        await self.wire.from_cloud(tool(action="up"))
        req = await self.device.read("local.volume.request")
        await self.wire.from_cloud({"toolCallCancellation": {"ids": ["id-1"]}})
        await self.wire.from_device({"type": "local.volume.result", "ok": True,
                                         "value": 40, "call_id": req["call_id"]})
        self.assertTrue(self.cloud.tx.empty())
        for index, value in enumerate([-1, 101, "50", True, 2.2, None]):
            await self.wire.from_cloud(tool(str(index), action="set", value=value))
            self.assertIn("error", (await self.cloud.read())["toolResponse"]["functionResponses"][0]["response"])
        self.wire.volume = False
        await self.wire.from_cloud(tool("off", action="set", value=40))
        self.assertTrue(self.device.tx.empty())
        self.assertEqual(gemini._setup({}, False, False)["tools"], [])

    async def test_audio_formats_fail_closed(self):
        with self.assertRaises(ValueError):
            await self.wire.from_device({"type": "input_audio_buffer.append", "audio": "bad"})
        for mime, raw in (("audio/ogg", b"ok"), ("audio/pcm", b"OggS"),
                          ("audio/pcm", b"x"), ("audio/pcm;rate=8000", b"ok")):
            data = {"mimeType": mime, "data": base64.b64encode(raw).decode()}
            with self.assertRaises(ValueError):
                await self.wire.from_cloud({"serverContent": {"modelTurn": {
                    "parts": [{"inlineData": data}]}}})

    async def test_resume_scoped_to_same_setup_and_credential(self):
        async def once(key, search, resume=True):
            device = Socket(create(resume=resume))
            cloud = Socket(frame({"setupComplete": {}}))
            job = asyncio.create_task(gemini.bridge(device, Http(cloud), key, gemini.MODEL,
                                                    search, self.rows.append))
            setup = (await cloud.read())["setup"]
            await device.read("session.created")
            cloud.rx.put_nowait(frame({"sessionResumptionUpdate": {"resumable": True,
                                                                    "newHandle": "volatile"}}))
            cloud.rx.put_nowait(frame({"serverContent": {"turnComplete": True}}))
            await device.read("response.done")
            device.rx.put_nowait(frame({"type": "session.close"}))
            await asyncio.wait_for(job, 1)
            return setup
        self.assertEqual((await once("first", False))["sessionResumption"], {})
        self.assertEqual((await once("first", False))["sessionResumption"], {"handle": "volatile"})
        self.assertEqual((await once("other", False))["sessionResumption"], {})
        self.assertEqual((await once("other", True))["sessionResumption"], {})
        self.assertNotIn("sessionResumption", await once("other", True, False))

    async def test_never_redirect_provider_key(self):
        async with ClientSession(trace_configs=[gemini.provider_trace()]) as client:
            gemini.require_trace(client)
            with self.assertRaises(ConnectionError):
                await client.trace_configs[0].on_request_redirect.send(client, None, None)
        http = Http()
        with self.assertRaises(ConnectionError):
            await http.trace_configs[0].on_request_redirect[0](None, None, None)
        http.trace_configs.clear()
        with self.assertRaises(ValueError):
            await gemini._connect(http, "fixture-key", {}, None)
        self.assertEqual(http.calls, [])

    async def test_invalid_resume_retries_handshake_only(self):
        self.wire.identity = b"owner"
        await self.wire.from_cloud({"sessionResumptionUpdate": {"resumable": True, "newHandle": "old"}})
        rejected = Socket(frame(1007, WSMsgType.CLOSE))
        fresh = Socket(frame({"setupComplete": {}}))
        http = Http(rejected, fresh)
        self.assertIs(await gemini._connect(http, "key", {}, b"owner"), fresh)
        self.assertTrue(rejected.closed)
        self.assertEqual((await rejected.read())["setup"]["sessionResumption"]["handle"], "old")
        self.assertEqual((await fresh.read())["setup"]["sessionResumption"], {})

    async def test_error_never_includes_provider_payload_or_secret(self):
        for model, key in (("other", "fixture"), (gemini.MODEL, ""), (gemini.MODEL, "fixture")):
            device = Socket(create())
            cloud = Socket(frame({"error": {"message": "private-audio fixture"}}))
            http = Http(cloud)
            with self.assertRaisesRegex(RuntimeError, "^Gemini Live unavailable$"):
                await gemini.bridge(device, http, key, model, False, self.rows.append)
            self.assertEqual(len(http.calls), int(bool(key) and model == gemini.MODEL))
            msg = await device.read("error")
            self.assertNotIn("fixture", json.dumps(msg))
            self.assertNotIn("private-audio", json.dumps(msg))
        self.assertEqual(self.rows, [])


if __name__ == "__main__":
    unittest.main()
