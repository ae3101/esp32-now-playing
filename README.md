# ESP32 Now-Playing Display

An ESP32 + ST7735 desktop now-playing screen for iPhone. The board pairs over BLE as a tiny HID media device named **“Keychain”**, connects to Apple's Media Service (AMS), and mirrors the current track's title, artist, album, artwork, progress, and playback state in near real time.

Album art is fetched from the iTunes Search API, decoded on-device, and used to generate a matching colour theme for the whole screen.

## Features

- **Live iPhone now-playing data** via Apple Media Service (AMS) over BLE
- **128×160 ST7735 TFT** UI with clock, track counter, progress bar, elapsed/remaining time, and play/pause state
- **Album artwork** fetched from iTunes Search API and JPEG-decoded on the ESP32
- **Adaptive colour theme** derived from the dominant colour of the cover art, with automatic contrast handling
- **Smart text layout** — short lines are centred, long lines scroll as a marquee; artist line is faux-bolded
- **Debounced metadata updates** and **album-level cover caching** (same album → no re-fetch/re-theme)
- **Thread-safe shared state** between the NimBLE callback task and the main loop via `std::mutex`

## Hardware

| Part | Notes |
|---|---|
| ESP32 Dev Module | Any standard ESP32 board with BLE + WiFi |
| ST7735 1.8" TFT | 160×128, green tab (`INITR_GREENTAB`) |
| Jumper wires | — |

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
   // Dubai. Melbourne: "AEST-10AEDT,M10.1.0,M4.1.0/3"
   const char* TIME_ZONE = "<+04>-4";
   ```

   `TIME_ZONE` is a POSIX TZ string used with `configTzTime()` and `pool.ntp.org`.
5. Flash the sketch.

## Usage

1. Power the board. The screen shows **“Pair: Keychain”**.
2. On the iPhone, open **Settings → Bluetooth** and pair with **Keychain** (accept the pairing request).
3. Once connected, the sketch waits for encryption, subscribes to AMS, and requests player/queue/track attributes.
4. Start playing music on the iPhone. The screen shows the track details, then fetches and displays the cover art and applies its colour theme.
5. If the connection drops, the board clears the screen, returns to pairing mode, and advertises again automatically.

## How It Works

### BLE HID + Apple Media Service

`startBluetooth()` initialises NimBLE with the device name `Keychain`, enables bonding with LE Secure Connections (`setSecurityAuth(true, false, true)`) and `NoInputNoOutput` I/O capability, and creates:

- A **HID-over-GATT** device with a minimal consumer-control report map (Play/Pause usage) so iOS lists and bonds the device
- Advertisement data containing:
  - Flags `0x06`
  - 128-bit **AMS service solicitation** UUID `89D3502B-0F36-433A-8EF4-C502AD55F8DC` (little-endian reversed in the AD structure)
  - 16-bit **HID service** UUID `0x1812`
- A scan response with the name `Keychain`

On connection, security is started immediately; `secured` becomes true only when the link is encrypted. After a 1-second settle delay, `startMusic()` finds the AMS service and subscribes to the update characteristic (`2F7CABCE-808D-411F-9A0C-BB92BA96C102`). It then writes three requests:

| Request | Bytes | Meaning |
|---|---|---|
| Player | `{0, 1}` | Entity 0 (Player), attribute 1 (PlaybackInfo) |
| Queue | `{1, 0, 1}` | Entity 1 (Queue), attributes 0 (index) and 1 (count) |
| Track | `{2, 0, 1, 2, 3}` | Entity 2 (Track), attributes 0–3 (artist, album, title, duration) |

### Notification Parsing (`onUpdate`)

Notifications arrive on the NimBLE task. The first bytes identify the entity/attribute; the payload starts at byte 3. Shared values are updated under a mutex:

| Entity | Attribute | Data | Result |
|---|---|---|---|
| 0 (Player) | 1 (PlaybackInfo) | `state,rate,elapsed` | `rate` is forced to 0 when `state == 0` (paused); elapsed position is recorded with a `millis()` timestamp |
| 1 (Queue) | 0 | index | `track = value + 1` |
| 1 (Queue) | 1 | count | `total = value` |
| 2 (Track) | 0 / 1 / 2 / 3 | artist / album / title / duration | Stored; metadata changes are flagged with a 250 ms debounce |

### Rendering Pipeline (`loop`)

- **Debounce:** metadata changes are only processed after 250 ms of quiet, coalescing the burst of AMS updates per track change.
- **Album cache:** a key of `artist|album` skips re-fetching the cover and re-theming when consecutive tracks share an album.
- **Two-pass draw:** text and status render immediately; then the cover is fetched, decoded, used to generate a colour theme, and the screen is repainted.
- **Refresh cadence:**
  - Every 40 ms: scrolling text lines and progress bar
  - Every 500 ms: clock, time labels, queue counter, play/pause icon
  - Loop delay: 20 ms

### Album Art & Theme

1. `drawCover()` searches `https://itunes.apple.com/search?media=music&entity=song&limit=1&term=<artist + title>` using a `WiFiClientSecure` client with `setInsecure()` (certificate validation disabled to save flash/RAM and avoid clock/cert issues).
2. The first result's `artworkUrl100` is rewritten to `66x66bb`, switched to plain `http://` for speed, and downloaded (max 20 KB) with HTTP/1.0.
3. `TJpg_Decoder` decodes the JPEG into a 66×66 `GFXcanvas16` through the `drawBlock` callback.
4. `makeTheme()` quantises all 4,356 pixels into 4×4×4 RGB buckets, finds the most common bucket, averages its colour, and computes luminance:
   - Dark backgrounds get light text; light backgrounds get dark text
   - Mid-bright backgrounds (luminance 115–160) are darkened to 115
   - The 2 px border is mixed toward black (or white for near-black backgrounds)
5. `art` (66×66) and `strip` (154×22) are off-screen `GFXcanvas16` buffers, keeping flicker low while scrolling/redrawing.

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
- Cover area errors (No WiFi, HTTP error, no match, bad data, oversized image, decode error, memory error) are shown in red inside the cover region and retried on the next metadata update.

### Text Sanitisation

The built-in fonts only support plain ASCII. `clean()` replaces the curly apostrophe (`’`) with `'`, keeps printable ASCII, maps high bytes (`>= 0xC0`) to `?`, and drops continuation bytes — so accented and non-Latin characters degrade gracefully instead of rendering garbage.

## Project Structure

```
.
├── esp32_now_playing.ino   # Complete Arduino sketch
└── README.md
```

## Limitations & Notes

- **Unencrypted / unverified network paths:** the iTunes search call uses `setInsecure()` (no TLS certificate validation) and the cover image is downloaded over plain HTTP. This is a conscious speed/simplicity trade-off for the ESP32; don't treat the fetched data as trusted.
- **Undocumented Apple protocol:** AMS and the HID/AMS advertisement trick are not a public Apple API and may break with iOS updates. Works with iPhones; Android devices are not supported.
- **Hardcoded credentials/timezone:** edit the three constants before flashing. Don't commit real WiFi credentials.
- **Blocking cover fetch:** network fetch + JPEG decode happen in `loop()`, briefly pausing the UI while a new cover loads.
- **iTunes Search API limits:** matching by `artist + title` picks the first result and may occasionally return the wrong artwork or nothing (rate limits/regional catalogues).
- **Power/reset behaviour:** BLE bonds are stored in NVS. If pairing gets stuck, “Forget This Device” on the iPhone and reset the ESP32.
- **`millis()` rollover:** not specially handled (fine for typical sessions under ~49 days).
- **No physical controls or OTA:** the board is a display/receiver only; the HID report map exists to enable pairing and AMS access.

## Possible Improvements

- Move cover fetching/decoding to a separate task with a queue so the UI never blocks
- Validate TLS certificates and fetch artwork over HTTPS
- Add a real button or capacitive touch for play/pause/skip via AMS remote commands
- Store WiFi credentials in NVS/preferences instead of source
- Cache artwork in flash/SD or a small in-RAM LRU map
- Handle `millis()` rollover and add a WiFi reconnect/NTP state indicator

## Disclaimer

Personal/educational project. Not affiliated with or endorsed by Apple. Apple Media Service is undocumented and may change without notice.
