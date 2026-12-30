# Connect an OH2P speaker to a local voice gateway

Use a rebuilt speaker client and a compatible gateway on the same private network. The gateway translates the speaker's v3 messages to Gemini Live or Doubao. The speaker keeps local wake detection, audio playback and device controls. An installation without a binding or `relay_origin` uses the original provider connection.

## Existing v3 installation

For an existing full-duplex `config.ini` with memory and `ordinary_barge_in` off, put two files beside it, owned by the user running the speaker application:

- `relay.device`: the device token shared with the gateway, 64 lowercase hexadecimal characters, optional final newline, mode 0600.
- `relay.crt`: the gateway's public certificate. Its common name, IP SAN and DNS SAN all identify the same `192.168.x.x` address. The private key stays on the gateway.

The binding overrides the API credential in memory, chooses the certificate's address on port 18762 and enables subband echo cancellation. Existing cue, light and wake preferences are retained at startup. Removing `relay.device` and restarting restores the original direct configuration if it still has valid credentials.

## Explicit gateway address

Alternatively, omit `relay.device`, install `relay.crt` beside the config, and set the following options in their existing sections. Use your gateway's literal address and device token. The `api_key` value here is a placeholder. Store provider keys on the gateway.

```ini
[realtime]
protocol = v3
relay_origin = https://192.168.1.2:18762
api_key = REPLACE_WITH_DEVICE_TOKEN
resume_dialog = off

[conversation]
duplex_mode = full
echo_canceller = subband
smart_turn = off
ordinary_barge_in = off

[memory]
enabled = off
```

Run `./xiaoai_plus_speaker --check-config -c config.ini` in the application directory. The device polls `POST /device/settings` with a bearer token and uses `X-Api-Key` for `wss://<address>:18762/device/live`. Wake sensitivity changes apply while idle. Adjusting the repeated wake phrase on older keyword lists also needs the configurable threshold fix. Set `resume_dialog = on` to request continuity; persistent Doubao IDs require the session resumption feature. Gemini handles are held by the gateway. The two providers do not share a conversation.

## Local actions

Only the relay connection can request a local action. `local.volume.request` and `local.volume.result` carry the same `call_id`. The client handles volume with readback, media controls, single alarms and timers. Night mode and voice settings are read-only. Lights go through fixed room and action templates; an accepted request confirms submission to XiaoAi, not the physical lamp state. If native reply settings are available, the idle heartbeat also exchanges supported categories, counters and preferences.

`native_controls_offline_test` uses a fake device. `config_auth_test` uses a disposable certificate and checks both ways of configuring the gateway. Both targets are in `xiaoai-plus/tests/host-client`.
