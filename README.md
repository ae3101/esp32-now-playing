# ESP32 Apple Music Now-Playing Display

**Apple Music → ESP32 → any display.**

Display what's playing in **Apple Music** on **any screen or display** using an **ESP32**. The board pairs with an iPhone over BLE as a tiny HID media device named **“Keychain”**, connects to Apple's Media Service (AMS) for Apple Music, and mirrors the current track's title, artist, album, artwork, progress, and playback state in near real time.

The included UI is built for a 128×160 ST7735 TFT, but the ESP32 side only produces drawing calls — swap or adapt the display driver layer to drive any screen (larger TFT, OLED, e-ink, LED matrix, HDMI display, etc.).

Album art is fetched over validated HTTPS from the iTunes Search API, decoded on-device, and used to generate a matching colour theme for the whole screen. The project is built on the **Arduino IDE for simplicity and robustness**, and the UI stays responsive while artwork loads in the background.

## Features

- **Live Apple Music now-playing data from iPhone** via Apple Media Service (AMS) over BLE
- **Any display via ESP32** — reference rendering for a 128×160 ST7735 TFT, with a clear display layer to adapt for any other screen
- **128×160 ST7735 TFT** UI with clock, track counter, progress bar, elapsed/remaining time, and play/pause state
- **Background artwork pipeline** — network fetch, streaming JPEG decode, and theme extraction run in a dedicated FreeRTOS task, so the 40 ms scroll/progress updates never stall
- **Album artwork** fetched from iTunes Search API over TLS and decoded on the ESP32 straight from the network stream, with no full-image buffer to allocate
- **Validated HTTPS** for both the iTunes lookup and the artwork download using the ESP32 built-in CA certificate bundle
- **Adaptive colour theme** derived from the dominant colour of the cover art, with automatic contrast handling
- **Smart text layout** — short lines are centred, long lines scroll as a marquee; artist line is faux-bolded
- **Onboard BOOT button controls** — short press toggles play/pause, long press skips to the next track via AMS Remote Command
- **Debounced metadata updates** and **album-level cover caching** (same album → no re-fetch/re-theme)
- **Stale-result protection** — skipping tracks quickly cancels outdated artwork work so a previous cover never appears on a new song
- **WiFi auto-reconnect and NTP resync**
- **Thread-safe shared state** between the NimBLE callback task, cover task, command task, and main loop

## Hardware

| Part | Notes |
|---|---|
| ESP32 Dev Module | Any standard ESP32 board with BLE + WiFi |
| ST7735 1.8" TFT | 160×128, green tab (`INITR_GREENTAB`) |
| Jumper wires | — |
| Onboard BOOT button | GPIO 0, no extra wiring needed |

### Wiring

The sketch uses the ESP32's default hardware SPI pins (the `Adafruit_ST7735` constructor only specifies CS, DC, and RST):

| TFT pin | ESP32 GPIO |
|---|---|
| CS | 5 |
| DC | 16 |
| RST | 17 |
| SCLK / SCK | 18 |
| MOSI / SDA | 23 |
| VCC | 3V3 |
| GND | GND |
| LED / BL | 3V3 (or via a transistor/backlight driver) |

> The sketch constructs `Adafruit_ST7735 tft(5, 16, 17);` and applies `ST77XX_MADCTL = 0xA0` after `setRotation(1)` to correct the red/blue channel order for that rotation.

## Software Setup (Arduino IDE)

1. Install the **ESP32 board package** (Espressif).
2. Select:
   - **Board:** ESP32 Dev Module
   - **Partition Scheme:** Huge APP (recommended — BLE + TLS + JSON + JPEG decoder is a sizable sketch)
3. Install these libraries from the Library Manager:
   - **NimBLE-Arduino** (2.x API — uses `NimBLEConnInfo`, `getClient(handle)`, etc.)
   - **ArduinoJson** (7.x — uses `JsonDocument`)
   - **TJpg_Decoder**
   - **Adafruit ST7735 and ST7789 Library**
   - **Adafruit GFX Library**
4. Edit the configuration constants at the top of `esp32_now_playing.ino`:

   ```cpp
   const char* WIFI_NAME = "YOUR_WIFI_NAME";
   const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
   const char* TIME_ZONE = "<+04>-4";
   ```

   `TIME_ZONE` is a POSIX TZ string used with `configTzTime()` and `pool.ntp.org`.
5. Flash the sketch.

## Usage

1. Power the board. The screen shows **“Pair: Keychain”**.
2. On the iPhone, open **Settings → Bluetooth** and pair with **Keychain** (accept the pairing request).
3. Once connected, the sketch waits for encryption, subscribes to AMS, and requests player/queue/track attributes.
4. Start playing music on the iPhone. The screen shows the track details, then fetches and displays the cover art and applies its colour theme.
5. Use the onboard **BOOT** button:
   - **Short press:** toggle play/pause
   - **Long press (~0.6 s):** next track
6. If the connection drops, the board clears the screen, returns to pairing mode, and advertises again automatically.

> If pairing gets stuck, choose “Forget This Device” on the iPhone and reset the ESP32. BLE bonds are stored in NVS.

## How It Works

### BLE HID + Apple Media Service

`startBluetooth()` initialises NimBLE with the device name `Keychain`, enables bonding with LE Secure Connections (`setSecurityAuth(true, false, true)`) and `NoInputNoOutput` I/O capability, and creates:

- A **HID-over-GATT** device with a minimal consumer-control report map (Play/Pause usage) so iOS lists and bonds the device
- Advertisement data containing:
  - Flags `0x06`
  - 128-bit **AMS service solicitation** UUID `89D3502B-0F36-433A-8EF4-C502AD55F8DC` (little-endian reversed in the AD structure)
  - 16-bit **HID service** UUID `0x1812`
- A scan response with the name `Keychain`

On connection, security is started immediately; `secured` becomes true only when the link is encrypted. After a 1-second settle delay, `startMusic()` finds the AMS service, subscribes to the Entity Update characteristic (`2F7CABCE-808D-411F-9A0C-BB92BA96C102`), and locates the Remote Command characteristic (`9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2`). It then writes three requests:

| Request | Bytes | Meaning |
|---|---|---|
| Player | `{0, 1}` | Entity 0 (Player), attribute 1 (PlaybackInfo) |
| Queue | `{1, 0, 1}` | Entity 1 (Queue), attributes 0 (index) and 1 (count) |
| Track | `{2, 0, 1, 2, 3}` | Entity 2 (Track), attributes 0–3 (artist, album, title, duration) |

The BOOT button sends AMS Remote Command IDs `2` (TogglePlayPause) and `3` (NextTrack) through a small command queue and task, keeping BLE write waits off the display loop.

### Notification Parsing (`onUpdate`)

Notifications arrive on the NimBLE task. The first bytes identify the entity/attribute; byte 2 holds flags and the payload starts at byte 3. Shared values are updated under a mutex:

| Entity | Attribute | Data | Result |
|---|---|---|---|
| 0 (Player) | 1 (PlaybackInfo) | `state,rate,elapsed` | `rate` is forced to 0 when `state == 0` (paused); elapsed position is recorded with a `millis()` timestamp |
| 1 (Queue) | 0 | index | `track = value + 1` |
| 1 (Queue) | 1 | count | `total = value` |
| 2 (Track) | 0 / 1 / 2 / 3 | artist / album / title / duration | Stored; metadata changes are flagged with a 250 ms debounce |

### Rendering Pipeline (`loop`)

- **Debounce:** metadata changes are only processed after 250 ms of quiet, coalescing the burst of AMS updates per track change.
- **Album cache:** a key of `artist|album` skips re-fetching the cover and re-theming when consecutive tracks share an album.
- **Two-pass draw:** text and status render immediately; the cover request is handed to the background task, and when the result arrives the screen is repainted with the new theme and artwork.
- **Background cover task:** a dedicated FreeRTOS task pinned to core 0 performs the HTTPS lookup, streams the artwork directly into the JPEG decoder and 66×66 canvas, and extracts the theme. The display loop never waits on the network or decoder, and no full-size JPEG buffer is allocated in RAM.
- **Latest request wins:** each cover request carries an epoch; if the song changes before an old fetch finishes, the stale result is discarded and only the newest album is rendered.
- **Refresh cadence (unchanged, never blocked by artwork):**
  - Every 40 ms: scrolling text lines and progress bar
  - Every 500 ms: clock, time labels, queue counter, play/pause icon
  - Loop delay: 20 ms

### Album Art & Theme

1. `drawCover()` searches `https://itunes.apple.com/search?media=music&entity=song&limit=1&term=<artist + title>` using `WiFiClientSecure` with the built-in CA certificate bundle (`useBuiltinCACertBundle()`), validating the server certificate and hostname.
2. The first result's `artworkUrl100` is rewritten to `66x66bb` and downloaded over HTTPS from Apple's CDN, again with certificate validation, capped at 20 KB.
3. `TJpg_Decoder` decodes the JPEG straight from the HTTPS stream into the 66×66 `GFXcanvas16` using a stream input callback, so the image is never buffered in full.
4. `computeTheme()` quantises all 4,356 pixels into 4×4×4 RGB buckets, finds the most common bucket, averages its colour, and computes luminance:
   - Dark backgrounds get light text; light backgrounds get dark text
   - Mid-bright backgrounds (luminance 115–160) are darkened to 115
   - The 2 px border is mixed toward black (or white for near-black backgrounds)
5. The cover canvas and the 154×22 `strip` canvas are off-screen `GFXcanvas16` buffers, keeping flicker low while scrolling/redrawing.

### Screen Layout (160×128, rotation 1)

```
┌──────────────────────────────────────────┐ 2 px themed border
│ 12:34                         3/12      │ clock | queue counter
│                    ┌──────────┐          │
│                    │  66×66   │          │ album art at (47, 3)
│                    │  cover   │          │
│                    └──────────┘          │
│  Title (FreeSansBold9pt7b)               │ y = 71
│  Artist (default font, faux bold)        │ y = 88
│  Album (default font)                    │ y = 97
│  ├───────────────────────────────────┤   │ progress bar y = 108
│  1:23        ⏸/▶          -2:41          │ times + state y = 116
└──────────────────────────────────────────┘
```

- Text block: 154 px wide off-screen strip rendered at x = 3; lines wider than 150 px marquee-scroll (1.5 s pause, 1 px per 35 ms, looping with a 30 px gap).
- Progress bar: 148 px inner width; the leading column blends between background and ink based on the sub-pixel fraction for smooth motion.
- Playback indicator: shows a pause icon while playing and a play triangle while paused.
- Cover area errors (No WiFi, HTTP error, no match, bad data, oversized image, decode error) are shown in red inside the cover region and retried on the next metadata update.

### Text Sanitisation

The built-in fonts only support plain ASCII. `clean()` replaces the curly apostrophe (`’`) with `'`, keeps printable ASCII, maps high bytes (`>= 0xC0`) to `?`, and drops continuation bytes — so accented and non-Latin characters degrade gracefully instead of rendering garbage.

### Connectivity Resilience

- WiFi is configured in station mode with auto-reconnect; the loop calls `WiFi.reconnect()` periodically while disconnected without blocking the display.
- On every WiFi (re)connection, `configTzTime()` re-syncs the clock against `pool.ntp.org`.
- All timing comparisons use rollover-safe unsigned `millis()` arithmetic.
- If the BLE link drops, any in-flight cover request is invalidated, the display returns to the pairing screen, and the device advertises again automatically.

## Project Structure

```
.
├── esp32_now_playing.ino   # Complete Arduino sketch
└── README.md
```

## Disclaimer

Personal/educational project. Not affiliated with or endorsed by Apple. Apple Media Service is undocumented and may change without notice.
