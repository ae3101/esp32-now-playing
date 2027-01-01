// Apple Music now-playing display via ESP32 (reference build: ST7735 128x160 TFT)
// Board: ESP32 Dev Module, Partition Scheme: Huge APP
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include <NimBLEDevice.h>
#include <NimBLEHIDDevice.h>
#include <ArduinoJson.h>
#include <TJpg_Decoder.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <atomic>
#include <mutex>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

const char* WIFI_NAME = "YOUR_WIFI_NAME";
const char* WIFI_PASS = "YOUR_WIFI_PASSWORD";
const char* TIME_ZONE = "<+04>-4";

const int BUTTON_PIN = 0;                 // onboard BOOT button
const unsigned long LONG_PRESS_MS = 600;

Adafruit_ST7735 tft(5, 16, 17);
const char* AMS_SERVICE = "89D3502B-0F36-433A-8EF4-C502AD55F8DC";
const char* AMS_UPDATE  = "2F7CABCE-808D-411F-9A0C-BB92BA96C102";
const char* AMS_COMMAND = "9B3C81D8-57B1-4A8A-B8DF-0E56F7CA51C2";

std::mutex lock;
String title, artist, album;
float duration = 0, elapsed = 0, rate = 0;
int track = 0, total = 0;
unsigned long elapsedAt = 0;
std::atomic<bool> changed{false}, secured{false};
std::atomic<unsigned long> changedAt{0};
std::atomic<uint16_t> handle{0};
NimBLEServer* server;
std::atomic<NimBLERemoteCharacteristic*> remoteCommand{nullptr};

struct Theme {
  uint16_t bg;
  uint16_t colours[3];
  uint16_t ink;
  uint16_t edge;
};

struct CoverRequest {
  uint32_t epoch;
  String key;
  String query;
};

struct CoverResult {
  uint32_t epoch;
  String key;
  bool ok;
  String error;
  Theme theme;
};

QueueHandle_t coverReqQueue = nullptr;
QueueHandle_t coverResQueue = nullptr;
QueueHandle_t commandQueue = nullptr;

void onUpdate(NimBLERemoteCharacteristic*, uint8_t* d, size_t len, bool) {
  if (len < 3) return;
  String v;
  for (size_t i = 3; i < len; i++) v += (char)d[i];
  std::lock_guard<std::mutex> guard(lock);
  if (d[0] == 0 && d[1] == 1) {              // state,rate,elapsed
    int a = v.indexOf(','), b = v.indexOf(',', a + 1);
    if (a < 0 || b < 0) return;
    rate = v.substring(0, a).toInt() == 0 ? 0 : v.substring(a + 1, b).toFloat();
    elapsed = v.substring(b + 1).toFloat();
    elapsedAt = millis();
  } else if (d[0] == 1) {                    // queue position
    if (d[1] == 0) track = v.toInt() + 1;
    if (d[1] == 1) total = v.toInt();
  } else if (d[0] == 2) {                    // song details
    if (d[1] == 3) { duration = v.toFloat(); return; }
    if (d[1] == 0) artist = v;
    if (d[1] == 1) album = v;
    if (d[1] == 2) title = v;
    changed = true;
    changedAt = millis();
  }
}

class Events : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer*, NimBLEConnInfo& info) override {
    handle = info.getConnHandle();
    NimBLEDevice::startSecurity(handle);
  }
  void onAuthenticationComplete(NimBLEConnInfo& info) override {
    secured = info.isEncrypted();
  }
  void onDisconnect(NimBLEServer*, NimBLEConnInfo&, int) override {
    secured = false;
    remoteCommand = nullptr;
  }
} events;

GFXcanvas16 work(66, 66);      // album cover (filled by the cover task)
GFXcanvas16 strip(154, 22);    // one line of text, drawn off screen
String lines[3];               // title, artist, album
uint16_t bg = 0, colours[3], ink = 0xFFFF, edge = 0;
unsigned long songStart = 0;
bool shown = false;

void applyTheme(const Theme& t) {
  bg = t.bg;
  for (int i = 0; i < 3; i++) colours[i] = t.colours[i];
  ink = t.ink;
  edge = t.edge;
}

void message(const char* text) {
  shown = false;
  tft.fillScreen(ST77XX_BLACK);
  tft.setTextColor(ST77XX_WHITE);
  tft.setCursor(4, 60);
  tft.print(text);
}

struct JpegInput {
  Stream* stream;
  size_t left;
};

size_t jpegRead(JDEC* jd, uint8_t* buf, size_t len) {
  JpegInput* in = (JpegInput*)jd->device;
  if (len > in->left) len = in->left;
  if (len == 0) return 0;
  size_t got = 0;
  if (buf) {
    while (got < len) {
      size_t n = in->stream->readBytes(buf + got, len - got);
      if (n == 0) break;
      got += n;
    }
  } else {
    uint8_t tmp[64];
    while (got < len) {
      size_t want = len - got;
      if (want > sizeof(tmp)) want = sizeof(tmp);
      size_t n = in->stream->readBytes(tmp, want);
      if (n == 0) break;
      got += n;
    }
  }
  in->left -= got;
  return got;
}

int jpegOutput(JDEC*, void* bitmap, JRECT* rect) {
  uint16_t w = rect->right - rect->left + 1;
  uint16_t h = rect->bottom - rect->top + 1;
  work.drawRGBBitmap(rect->left, rect->top, (uint16_t*)bitmap, w, h);
  return 1;
}

// Decode straight from the HTTP stream: no full-image buffer to allocate
JRESULT decodeJpeg(Stream* stream, size_t size) {
  JpegInput in = {stream, size};
  JDEC jdec = {};
  jdec.swap = false;
  JRESULT r = jd_prepare(&jdec, jpegRead, TJpgDec.workspace, sizeof(TJpgDec.workspace), &in);
  if (r == JDR_OK) r = jd_decomp(&jdec, jpegOutput, 0);
  return r;
}

// The screen fonts only have plain English characters
String clean(String s) {
  s.replace("\u2019", "'");
  String out;
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (c >= 32 && c < 127) out += (char)c;
    else if (c >= 0xC0) out += '?';
  }
  return out;
}

inline uint16_t rgb565(int r, int g, int b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

uint16_t mix(int r, int g, int b, int target, int percent) {
  r += (target - r) * percent / 100;
  g += (target - g) * percent / 100;
  b += (target - b) * percent / 100;
  return rgb565(r, g, b);
}

// Background = average cover colour; text = light or dark shade of it
Theme computeTheme(const uint16_t* px) {
  long r = 0, g = 0, b = 0;
  if (px) {
    int count[64] = {0};
    long sum[64][3] = {{0}};
    for (int i = 0; i < 4356; i++) {
      uint16_t p = px[i];
      int k = ((p >> 14) << 4) | (((p >> 9) & 3) << 2) | ((p >> 3) & 3);
      count[k]++;
      sum[k][0] += (p >> 11) << 3;
      sum[k][1] += ((p >> 5) & 63) << 2;
      sum[k][2] += (p & 31) << 3;
    }
    int best = 0;
    for (int k = 1; k < 64; k++) if (count[k] > count[best]) best = k;
    r = sum[best][0] / count[best];
    g = sum[best][1] / count[best];
    b = sum[best][2] / count[best];
  }
  int light = (299 * r + 587 * g + 114 * b) / 1000;
  int target = light > 160 ? 0 : 255;
  if (light > 115 && light <= 160) {         // darken bright mid tones
    r = r * 115 / light; g = g * 115 / light; b = b * 115 / light;
  }
  Theme t;
  t.bg = rgb565(r, g, b);
  t.colours[0] = mix(r, g, b, target, target ? 60 : 45);  // title
  t.ink = t.colours[1] = mix(r, g, b, target, target ? 80 : 65);  // the rest
  // border: darker than the background (lighter if nearly black)
  t.edge = mix(r, g, b, light < 30 ? 255 : 0, 35);
  t.colours[2] = t.ink;                      // album
  return t;
}

// Background with a 2 pixel border
void paint() {
  tft.fillScreen(bg);
  tft.drawRect(0, 0, 160, 128, edge);
  tft.drawRect(1, 1, 158, 126, edge);
}

// Centres short text, scrolls long text
void drawLine(int n) {
  const GFXfont* fonts[] = {&FreeSansBold9pt7b, NULL, NULL};
  const int top[] = {71, 88, 97}, height[] = {17, 9, 9}, base[] = {13, 1, 1};
  strip.fillScreen(bg);
  strip.setTextWrap(false);
  strip.setFont(fonts[n]);
  strip.setTextColor(colours[n]);
  int16_t x1, y1;
  uint16_t w, h;
  strip.getTextBounds(lines[n], 0, base[n], &x1, &y1, &w, &h);
  if (w <= 150) {
    strip.setCursor((154 - w) / 2 - x1, base[n]);
    strip.print(lines[n]);
    if (n == 1) {                      // thicken the artist name
      strip.setCursor((154 - w) / 2 - x1 + 1, base[n]);
      strip.print(lines[n]);
    }
  } else {
    int gap = w + 30;
    long t = (millis() - songStart) % (1500 + gap * 35L);   // pause, then move
    int offset = t < 1500 ? 0 : (t - 1500) / 35;
    for (int x = 2 - offset; x < 154; x += gap) {
      strip.setCursor(x, base[n]);
      strip.print(lines[n]);
      if (n == 1) { strip.setCursor(x + 1, base[n]); strip.print(lines[n]); }
    }
  }
  tft.drawRGBBitmap(3, top[n], strip.getBuffer(), 154, height[n]);
}

String encode(const String& s) {
  String out;
  char hex[4];
  for (size_t i = 0; i < s.length(); i++) {
    uint8_t c = s[i];
    if (isalnum(c)) out += (char)c;
    else { snprintf(hex, sizeof(hex), "%%%02X", c); out += hex; }
  }
  return out;
}

// Runs on the cover task: validated HTTPS only
String drawCover(const String& query) {
  if (WiFi.status() != WL_CONNECTED) return "No WiFi";
  String url;
  {
    WiFiClientSecure net;
    net.useBuiltinCACertBundle();
    net.setHandshakeTimeout(8000);
    HTTPClient http;
    http.useHTTP10(true);
    http.setTimeout(8000);
    http.begin(net, "https://itunes.apple.com/search?media=music&entity=song&limit=1&term="
                    + encode(query));
    int code = http.GET();
    if (code != 200) {
      http.end();
      return "Web " + String(code);
    }
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, *http.getStreamPtr());
    if (err) {
      http.end();
      return "Bad data";
    }
    url = doc["results"][0]["artworkUrl100"] | "";
    http.end();
  }
  if (url.length() == 0) return "No match";
  url.replace("100x100bb", "66x66bb");

  {
    WiFiClientSecure net;
    net.useBuiltinCACertBundle();
    net.setHandshakeTimeout(8000);
    HTTPClient http;
    http.useHTTP10(true);
    http.setTimeout(8000);
    http.begin(net, url);
    int code = http.GET();
    if (code != 200) {
      http.end();
      return "Img " + String(code);
    }
    int size = http.getSize();
    if (size <= 0 || size > 20000) {
      http.end();
      return "Img size";
    }
    String result = "Img data";
    if (decodeJpeg(http.getStreamPtr(), (size_t)size) == JDR_OK) result = "";
    http.end();
    return result;
  }
}

void coverTask(void*) {
  for (;;) {
    CoverRequest* req = nullptr;
    if (xQueueReceive(coverReqQueue, &req, portMAX_DELAY) != pdTRUE) continue;
    CoverResult* res = new CoverResult();
    if (!res) {
      delete req;
      continue;
    }
    res->epoch = req->epoch;
    res->key = req->key;
    work.fillScreen(0);
    res->error = drawCover(req->query);
    res->ok = res->error.length() == 0;
    res->theme = computeTheme(res->ok ? work.getBuffer() : nullptr);
    delete req;
    xQueueSend(coverResQueue, &res, portMAX_DELAY);
  }
}

// UI-side cover request handling: one in flight, newest pending wins
uint32_t coverEpoch = 0;
bool coverBusy = false;
bool coverHasPending = false;
uint32_t coverPendingEpoch = 0;
String coverPendingKey, coverPendingQuery;
String lastAlbum;

void dispatchCover() {
  if (!coverHasPending || coverBusy) return;
  CoverRequest* req = new CoverRequest();
  req->epoch = coverPendingEpoch;
  req->key = coverPendingKey;
  req->query = coverPendingQuery;
  if (xQueueSend(coverReqQueue, &req, 0) == pdTRUE) {
    coverBusy = true;
    coverHasPending = false;
  } else {
    delete req;
  }
}

void requestCover(const String& key, const String& query) {
  coverEpoch++;
  coverPendingEpoch = coverEpoch;
  coverPendingKey = key;
  coverPendingQuery = query;
  coverHasPending = true;
  dispatchCover();
}

void cancelCover() {
  coverEpoch++;
  coverHasPending = false;
  coverPendingKey = "";
  coverPendingQuery = "";
}

String clockText(int s) {
  char b[10];
  snprintf(b, sizeof(b), "%d:%02d", s / 60, s % 60);
  return b;
}

// Moves in tiny steps: the front column fades in before it fills
void drawBar() {
  float part;
  {
    std::lock_guard<std::mutex> guard(lock);
    float pos = elapsed + rate * (millis() - elapsedAt) / 1000.0;
    part = duration > 0 ? constrain(pos / duration, 0.0f, 1.0f) : 0;
  }
  float px = 148 * part;
  int full = (int)px;
  float t = px - full;                      // 0 to 1 of the next pixel
  tft.fillRect(6, 109, full, 4, ink);
  if (full < 148) {
    int r = (bg >> 11) + (int)(((ink >> 11) - (bg >> 11)) * t);
    int g = ((bg >> 5) & 63) + (int)((((ink >> 5) & 63) - ((bg >> 5) & 63)) * t);
    int b = (bg & 31) + (int)(((ink & 31) - (bg & 31)) * t);
    tft.fillRect(6 + full, 109, 1, 4, (r << 11) | (g << 5) | b);
    tft.fillRect(7 + full, 109, 147 - full, 4, bg);
  }
}

void drawStatus() {
  float len, pos, speed;
  int n, of;
  {
    std::lock_guard<std::mutex> guard(lock);
    len = duration; speed = rate; n = track; of = total;
    pos = elapsed + speed * (millis() - elapsedAt) / 1000.0;
  }
  pos = constrain(pos, 0.0f, len);
  tft.setTextColor(ink, bg);

  struct tm now;
  if (getLocalTime(&now, 0)) {
    tft.setCursor(5, 5);
    tft.printf("%02d:%02d", now.tm_hour, now.tm_min);
  }

  tft.drawRect(5, 108, 150, 6, ink);
  drawBar();

  // shows pause while playing, play while paused
  tft.fillRect(75, 116, 11, 8, bg);
  if (speed > 0) {
    tft.fillRect(76, 116, 3, 8, ink);
    tft.fillRect(82, 116, 3, 8, ink);
  } else {
    tft.fillTriangle(77, 116, 77, 123, 84, 119, ink);
  }

  tft.setCursor(5, 116);
  tft.print(clockText(pos) + " ");
  String left = " -" + clockText(len - pos);
  tft.setCursor(155 - left.length() * 6, 116);
  tft.print(left);

  tft.fillRect(114, 5, 42, 8, bg);    // counter, right-aligned
  if (of > 0) {
    String count = String(n) + "/" + String(of);
    tft.setCursor(156 - count.length() * 6, 5);
    tft.print(count);
  }
}

bool startMusic() {
  remoteCommand = nullptr;
  NimBLEClient* client = server->getClient(handle);
  if (!client) return false;
  NimBLERemoteService* svc = client->getService(AMS_SERVICE);
  if (!svc) return false;
  NimBLERemoteCharacteristic* chr = svc->getCharacteristic(AMS_UPDATE);
  if (!chr || !chr->subscribe(true, onUpdate)) return false;
  NimBLERemoteCharacteristic* cmd = svc->getCharacteristic(AMS_COMMAND);
  uint8_t player[] = {0, 1};
  uint8_t queue[]  = {1, 0, 1};
  uint8_t song[]   = {2, 0, 1, 2, 3};
  chr->writeValue(player, sizeof(player), true);
  chr->writeValue(queue, sizeof(queue), true);
  bool ok = chr->writeValue(song, sizeof(song), true);
  if (ok) remoteCommand = cmd;
  return ok;
}

bool sendRemoteCommand(uint8_t cmd) {
  if (!secured || !remoteCommand.load()) return false;
  return xQueueSend(commandQueue, &cmd, 0) == pdTRUE;
}

// BLE writes can wait for a response; keep them off the UI loop
void commandTask(void*) {
  for (;;) {
    uint8_t cmd = 0;
    if (xQueueReceive(commandQueue, &cmd, portMAX_DELAY) != pdTRUE) continue;
    if (!secured) continue;
    NimBLERemoteCharacteristic* c = remoteCommand.load();
    if (c) c->writeValue(&cmd, 1, true);
  }
}

// A tiny media-button device, so iPhone Settings will list the keychain
void startBluetooth() {
  NimBLEDevice::init("Keychain");
  NimBLEDevice::setSecurityAuth(true, false, true);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  server = NimBLEDevice::createServer();
  server->setCallbacks(&events);
  server->advertiseOnDisconnect(true);

  static uint8_t map[] = {0x05,0x0C,0x09,0x01,0xA1,0x01,0x85,0x01,0x15,0x00,0x25,0x01,
                          0x75,0x01,0x95,0x01,0x09,0xCD,0x81,0x02,0x95,0x07,0x81,0x03,0xC0};
  NimBLEHIDDevice* hid = new NimBLEHIDDevice(server);
  hid->setManufacturer("DIY");
  hid->setPnp(0x02, 0xE502, 0xA111, 0x0210);
  hid->setHidInfo(0x00, 0x01);
  hid->setReportMap(map, sizeof(map));
  hid->getInputReport(1);
  hid->startServices();

  const uint8_t ask[] = {17, 0x15, 0xDC,0xF8,0x55,0xAD,0x02,0xC5,0xF4,0x8E,
                         0x3A,0x43,0x36,0x0F,0x2B,0x50,0xD3,0x89};
  const uint8_t kind[] = {3, 0x03, 0x12, 0x18,   3, 0x19, 0xC0, 0x03};
  NimBLEAdvertisementData ad, scan;
  ad.setFlags(0x06);
  ad.addData(ask, sizeof(ask));
  ad.addData(kind, sizeof(kind));
  scan.setName("Keychain");
  NimBLEAdvertising* adv = NimBLEDevice::getAdvertising();
  adv->setAdvertisementData(ad);
  adv->setScanResponseData(scan);
  adv->start();
}

// BOOT button: short press = play/pause, long press = next track
bool buttonDown = false, longFired = false;
unsigned long buttonAt = 0;

void handleButton() {
  bool down = digitalRead(BUTTON_PIN) == LOW;
  unsigned long now = millis();
  if (down && !buttonDown) {
    buttonDown = true;
    longFired = false;
    buttonAt = now;
  } else if (down && buttonDown && !longFired && now - buttonAt >= LONG_PRESS_MS) {
    longFired = true;
    sendRemoteCommand(3);             // next track
  } else if (!down && buttonDown) {
    buttonDown = false;
    if (!longFired && now - buttonAt >= 30) sendRemoteCommand(2);  // toggle play/pause
  }
}

void setup() {
  tft.initR(INITR_GREENTAB);
  tft.setRotation(1);
  uint8_t order = 0xA0;   // swaps red and blue, for rotation 1
  tft.sendCommand(ST77XX_MADCTL, &order, 1);
  applyTheme(computeTheme(nullptr));
  tft.setTextWrap(false);
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  coverReqQueue = xQueueCreate(1, sizeof(CoverRequest*));
  coverResQueue = xQueueCreate(1, sizeof(CoverResult*));
  commandQueue = xQueueCreate(4, sizeof(uint8_t));
  xTaskCreatePinnedToCore(coverTask, "cover", 12288, nullptr, 1, nullptr, 0);
  xTaskCreatePinnedToCore(commandTask, "command", 4096, nullptr, 1, nullptr, 0);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_NAME, WIFI_PASS);
  configTzTime(TIME_ZONE, "pool.ntp.org");
  startBluetooth();
  message("Pair: Keychain");
}

void loop() {
  static bool started = false;
  static unsigned long drawn = 0, scrolled = 0;
  if (!secured) {
    if (started) {
      cancelCover();
      message("Pair: Keychain");
    }
    started = false;
  } else if (!started) {
    delay(1000);
    started = startMusic();
    message(started ? "Play a song" : "Music service not found");
  }

  if (started && changed && millis() - changedAt > 250) {
    String song, by, from;
    {
      std::lock_guard<std::mutex> guard(lock);
      song = title; by = artist; from = album; changed = false;
    }
    lines[0] = clean(song);
    lines[1] = clean(by);
    lines[2] = clean(from);
    String key = by + "|" + from;
    bool same = shown && from.length() && key == lastAlbum;
    if (!shown) paint();
    songStart = millis();

    // Show the words first
    if (!same) tft.fillRect(47, 3, 66, 66, bg);
    for (int n = 0; n < 3; n++) drawLine(n);
    drawStatus();
    shown = true;

    // Fetch the cover in the background, unless the album is unchanged
    if (!same) requestCover(key, by + " " + song);
  }

  CoverResult* res = nullptr;
  if (xQueueReceive(coverResQueue, &res, 0) == pdTRUE) {
    coverBusy = false;
    if (res->epoch == coverEpoch && secured && shown) {
      applyTheme(res->theme);
      paint();
      if (res->ok) {
        lastAlbum = res->key;
        tft.drawRGBBitmap(47, 3, work.getBuffer(), 66, 66);
      } else {
        lastAlbum = "";
        tft.setTextColor(ST77XX_RED);
        tft.setCursor(55, 28);
        tft.print(res->error);
      }
      songStart = millis();
      for (int n = 0; n < 3; n++) drawLine(n);
      drawStatus();
    }
    delete res;
    dispatchCover();
  }

  handleButton();

  static bool wifiUp = false;
  static unsigned long wifiTryAt = 0;
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected != wifiUp) {
    wifiUp = connected;
    if (connected) configTzTime(TIME_ZONE, "pool.ntp.org");
  }
  if (!connected && millis() - wifiTryAt > 10000) {
    wifiTryAt = millis();
    WiFi.reconnect();
  }

  if (shown && millis() - scrolled > 40) {
    scrolled = millis();
    for (int n = 0; n < 3; n++) drawLine(n);
    drawBar();
  }
  if (shown && millis() - drawn > 500) {
    drawn = millis();
    drawStatus();
  }
  delay(20);
}
