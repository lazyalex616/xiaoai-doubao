# Switch between Doubao and Gemini Live on a LAN

This optional gateway serves one speaker. The speaker still handles wake detection and playback. It sends a v3 WebSocket stream to the gateway, which opens one connection to the selected provider for that conversation. Switching models takes effect on the next call. The existing direct connection works without this directory.

## Run the gateway

The console listens on `http://<LAN_IP>:18761` on a trusted `192.168.x.0/24` network. It has no login. Anyone on that subnet can change settings and the browser sends edits over HTTP. The device endpoint uses TLS on port 18762 and a separate device token. The console returns only the presence of provider keys. You can also provision them in `settings.json` before startup.

Use a private deployment directory separate from the checkout. Copy `compose.yaml` there and put `server.py`, `doubao.py`, `gemini.py`, `index.html`, `panel.css` and `panel.js` in `app/`. Put the NAS IPv4 address in `.env` as `LAN_IP=...`. Supply `aiohttp==3.14.5` and its dependencies in `pylib/` for Python 3.12 on the container architecture. For example, from the deployment directory:

```sh
docker run --rm -v "$PWD/pylib:/pylib" python:3.12-slim python -m pip install --target /pylib aiohttp==3.14.5
```

The container runs as UID 10001. Give it a private `state/` directory (0700) with these files, owned by that UID:

- `device`: 64 random lowercase hexadecimal characters, also provisioned on the speaker. An optional final newline is accepted.
- `relay.crt` and `relay.key`: a dedicated TLS certificate and its private key. Use the LAN IPv4 address as the common name and as both an IP and a DNS subject alternative name for the two embedded TLS clients. Only the public certificate goes to the speaker.
- `settings.json`: the initial contents below. Keep the token, private key and settings at mode 0600. The Doubao search key is separate from the voice key.

```json
{
  "revision": 1,
  "provider": "doubao",
  "search": false,
  "search_type": "default",
  "sensitivity": "high",
  "keys": {"doubao": "", "gemini": "", "search": ""},
  "native_reply_modes": {"color_temp": "stock", "brightness": "stock", "lighting": "stock", "volume": "stock", "alarm_volume": "stock"}
}
```

Run `docker compose up -d` and open the console at the literal LAN address. Select the provider, supply its key and save. A second editor using an old revision gets a conflict and can reload. A compatible speaker reports its applied revision and capabilities; pending wake sensitivity changes wait until the speaker is idle.

## Speaker protocol

The matching OH2P relay client uses `POST /device/settings` (Bearer device token) and `wss://<LAN_IP>:18762/device/live` (`X-Api-Key` device token). An unmodified direct client does not contact the gateway. The first WebSocket frame is `session.create`. The speaker advertises local actions with `session.local_volume` and requests conversation continuity with `session.resume`. The gateway translates Gemini Live audio and events into the same v3 messages consumed by the client. Device actions use `local.volume.request` and `local.volume.result` with matching call IDs. An accepted light request confirms submission only.

Doubao uses Seeduplex `1.2.6.1`. Gemini uses `gemini-live-1` or `gemini-4-live` when available to the configured project. A Gemini resumption handle stays in memory for at most an hour and is scoped to the speaker, setup and key. The gateway keeps daily usage totals in `usage.sqlite`. Cost estimates exclude credits and search fees; incomplete usage is marked in the console. It stores neither audio nor transcripts. A provider failure ends the call without switching providers.

## Offline tests

From the repository root, with Python 3.12 and aiohttp installed:

```sh
python -m unittest panel.test_server panel.test_doubao panel.test_gemini
node --check panel/panel.js
```

The tests use temporary state, local requests and simulated provider messages. They do not require a speaker or a cloud account.
