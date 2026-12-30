# Shorten stock XiaoAi confirmations on OH2P

The speaker normally plays the original XiaoAi reply. With the rebuilt client, choose different behavior for individual categories in `config.ini`. Each entry is optional. The example keeps the original lighting and alarm responses, requests a short acknowledgement for volume, and silences known brightness confirmations.

```ini
[native_replies]
color_temp = stock
brightness = mute
lighting = stock
volume = ack
alarm_volume = stock
```

`stock` plays the original reply. `mute` suppresses recognized successes, including a reply that a limit was already reached. `ack` replaces the same successes with a short local clip. Supply your own `/data/xiaoai-plus/ack.pcm`: 640 ms of 24 kHz mono signed 16-bit little-endian PCM (30,720 bytes), owned by the application user, mode 0600. An unavailable clip leaves the original reply audible. `--check-config` reports clip availability when the section has entries. A compatible relay can update these settings while the speaker is idle.

The monitor reads new local log entries, matches the command and response by dialog ID and checks the local playback events. It passes through errors, unrecognized wording and ambiguous matches. A match is evidence of what XiaoAi said, not a query of the appliance. No transcript is sent to the panel.

The mixer is shared: the first syllable can slip through, and other audio can get quieter during the same interval. A separate process restores the previous level after playback, a timeout or owner exit, unless another client changed the volume. A mixer failure or loss of that process can interrupt restoration.

The host tests exercise synthetic log events, a fake mixer and a simulated acknowledgement player. `oh2p_prompt_probe` is an optional target excluded from the normal build. Its device mode changes the real mixer and can play audio. The test fixtures and acknowledgement audio are separate; no voice recording is included.
