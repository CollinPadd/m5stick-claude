# m5stick-claude

A pocket Claude you can talk to. **M5StickC Plus** (ESP32, 240x135 LCD): hold
button A, it records three seconds off the PDM mic over I2S, uploads the WAV to
ElevenLabs `scribe_v1` for transcription, sends the text to the Anthropic
Messages API, and prints the reply on the screen. Button B cycles canned
prompts; hold three seconds for a diagnostics page.

583 lines of C++ in one file. Built with PlatformIO, flashed, and used.

## The interesting part

Two things make it more than a thin API client, and both come from the same
constraint — 300 characters of screen and a few hundred KB of heap.

**It remembers.** The system prompt instructs the model to append a compact DSL
to every reply, which the device parses and persists to SPIFFS:

```
[1|0][key]=[csv];   L=likes, S=style, U=facts, H=history
1 = active, 0 = archive, 120 chars max
```

That memory is fed back on the next request alongside three exchanges of
history. The model maintains its own store in a format designed for a device
with no room for one.

**It knows how it feels.** `deviceStats()` returns `heap:<n>KB, bat:<n>%,
rssi:<n>dBm, reqs:<n>` and that string goes into the system prompt, with the
instruction: *"If device stats suggest a problem, mention it briefly."* The
model can tell you its own battery is dying. That is interoception on a
£25 microcontroller, and it predates the project that eventually argued for it
([sensai](https://github.com/CollinPadd/sensai)) by six months.

## Setup

```sh
cp src/secrets.h.example src/secrets.h   # fill in WiFi + two API keys
pio run -t upload
```

`src/secrets.h` is gitignored. Keys go there and nowhere else — an earlier
revision of this project had them hardcoded in `main.cpp`, which is how they
ended up compiled into `firmware.bin` as well.

- Anthropic key: console.anthropic.com
- ElevenLabs key: elevenlabs.io

Model is `claude-haiku-4-5-20251001` — chosen for latency on a device where the
user is holding a button and waiting.

## Hardware

M5StickC Plus. PDM mic on `MIC_CLK 0` / `MIC_DATA 34`, 16 kHz, 3 s max capture.
Screen dimming and ESP32 deep sleep with wake-on-button. Needs the SiLabs CP210x
USB-serial driver to flash.

---

Built by [Collin Paddock](https://github.com/CollinPadd).
