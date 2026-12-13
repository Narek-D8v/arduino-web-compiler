/*
 * OLED Control — firmware for ESP32 + SSD1306 / SH1106.
 *
 * The site builds this sketch with a generated credentials.h.
 * The board has no Wi-Fi login inside the binary. On first boot it starts
 * an open hotspot "OLED-<device id>"; open http://192.168.4.1 there and
 * enter the Wi-Fi name and password. They are stored in the board flash.
 * The device then connects to the MQTT broker and listens for commands on
 * oled/<DEVICE_ID>/cmd .
 *
 * Commands (JSON):
 *   {"t":"text","text":"Hello","size":1,"speed":40,"dir":"left"}
 *       scrolling text, full screen. `speed` is pixels per second.
 *   {"t":"scroll","text":"Hello","x":0,"y":20,"w":128,"h":16,
 *    "size":1,"speed":30,"dir":"left","bg":"<base64 XBM>"}
 *       native scroll: the board keeps the background and moves the text
 *       locally. `speed` is pixels per second.
 *   {"t":"image","w":128,"h":64,"data":"<base64 XBM>"} 1-bit image
 *   {"t":"clear"}                                   blank screen
 *   {"t":"brightness","v":128}                      contrast 0..255
 *   {"t":"wifi","ssid":"..","pass":".."}            save Wi-Fi and reboot
 *   {"t":"ping"}                                    status reply
 *
 * Status topic: oled/<DEVICE_ID>/status  (retained)
 * Last will:    {"online":false}         (retained)
 *
 * Wi-Fi watchdog: while the station is offline, WiFi.reconnect() is tried
 * three times, every 20 s. After that (≈ 80 s without the router) the board
 * opens the "OLED-<id>" hotspot again. The portal keeps retrying the station
 * every 20 s, and closes itself as soon as the router comes back.
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <U8g2lib.h>
#include <Wire.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>

#include "credentials.h"

#ifndef OLED_W
#define OLED_W 128
#endif
#ifndef OLED_H
#define OLED_H 64
#endif
#ifndef OLED_KIND
#define OLED_KIND 0
#endif
#ifndef MQTT_PORT
#define MQTT_PORT 8883
#endif
#ifndef DEVICE_ID
#define DEVICE_ID "unset"
#endif

// Scrolling frames are compared with a shadow copy of the panel and only the
// pages whose pixels changed are written (usually one or two pages instead of
// eight). This keeps a frame near 3 ms instead of 25 ms, so the marquee step is
// steady. The comparison is against what was really written, so a skipped
// write can not leave ghost pixels behind. SH1106 area writes are unreliable;
// those panels always get full frames.
#ifndef USE_PARTIAL_UPDATE
#if OLED_KIND == 1
#define USE_PARTIAL_UPDATE 0    // SH1106 area writes are unreliable
#else
#define USE_PARTIAL_UPDATE 1
#endif
#endif

// The Arduino builder puts generated function prototypes near the top of the
// file, before the struct below, so the name has to be known that early.
struct ScrollLine;

#define FW_VERSION "1.0.5"

#if OLED_KIND == 1
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
#elif OLED_H == 32
U8G2_SSD1306_128X32_UNIVISION_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
#else
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
#endif

WiFiClientSecure secureClient;
WiFiClient plainClient;
PubSubClient mqtt;
Preferences prefs;

char cmdTopic[64];
char statusTopic[64];

enum ScreenMode { MODE_IDLE, MODE_TEXT, MODE_IMAGE, MODE_SCROLL };
ScreenMode mode = MODE_IDLE;

static uint8_t imageBuf[(OLED_W / 8) * OLED_H];
bool imageReady = false;   // internal buffer holds a complete frame

// Shadow copy of the pixels the panel currently shows. Scrolling frames are
// sent page by page, decided by comparing the new frame with this copy.
// Because the comparison is against what was really written, a skipped or
// lost write is repaired by the next frame instead of staying as ghost pixels.
static uint8_t panelBuf[(OLED_W / 8) * OLED_H];
static bool panelSynced = false;

static void flushDisplay() {          // send every page, resync the shadow
  oled.sendBuffer();
  memcpy(panelBuf, oled.getBufferPtr(), sizeof(panelBuf));
  panelSynced = true;
}

static void flushChangedPages() {     // send only the pages that differ
  const uint8_t *src = oled.getBufferPtr();
  const int pageBytes = OLED_W / 8;
  const int pages = OLED_H / 8;
  if (!panelSynced) { flushDisplay(); return; }
  int first = -1, last = -1;
  for (int p = 0; p < pages; p++) {
    if (memcmp(src + p * pageBytes, panelBuf + p * pageBytes, pageBytes)) {
      if (first < 0) first = p;
      last = p;
    }
  }
  if (first < 0) return;
  oled.updateDisplayArea(0, (uint8_t)first, (uint8_t)pageBytes,
                         (uint8_t)(last - first + 1));
  memcpy(panelBuf + first * pageBytes, src + first * pageBytes,
         (size_t)(last - first + 1) * pageBytes);
}

// ── native scroll state (shared by MODE_TEXT and MODE_SCROLL) ─────────────
static uint8_t bgBuf[(OLED_W / 8) * OLED_H];
int8_t scrollDir = -1;          // -1 = left, +1 = right
uint16_t scrollSpeed = 30;      // pixels per second, both modes
unsigned long scrollStartAt = 0;
unsigned long lastScrollAt = 0;

char scrollText[200] = "";
uint8_t scrollFontSize = 1;
int scrollWidth = 0;
int scrollX = 0x7FFFFFFF;       // last painted position, for change detection

// MODE_SCROLL keeps up to four independent marquee lines. The board animates
// all of them locally from one clock, so the site sends only one message and
// the motion stays smooth even while MQTT is busy.
#define MAX_SCROLL_LINES 4
struct ScrollLine {
  char text[120];
  int x, y, w, h;
  int width;                    // text width in pixels
  int xNow;                     // last painted position
  uint16_t speed;               // pixels per second
  int8_t dir;
  uint8_t size;
  bool invert;                  // white box, black glyphs
};
static ScrollLine lines[MAX_SCROLL_LINES];
static uint8_t lineCount = 0;
static char lineSignature[201] = "";

static void lineSigAdd(const char *part) {
  size_t used = strlen(lineSignature);
  size_t room = sizeof(lineSignature) - used - 1;
  if (!room) return;
  strncat(lineSignature, part, room);
}

// ── bookkeeping ───────────────────────────────────────────────────────────
unsigned long lastStatusAt = 0;
unsigned long lastHeartbeatTryAt = 0;
unsigned long lastMqttTry = 0;

// Wi-Fi watchdog.
unsigned long wifiLostAt = 0;
uint8_t wifiRetries = 0;
static const unsigned long WIFI_RETRY_MS = 20000;
static const uint8_t WIFI_RETRY_LIMIT = 3;

// Portal: retry the station periodically so the hotspot closes by itself
// when the router comes back.
static unsigned long lastPortalReconnectAt = 0;
static const unsigned long PORTAL_RECONNECT_MS = 20000;

// Cached MQTT credentials (loaded once; prefs is slow and NVS flashes).
static String mqttUser;
static String mqttPass;
static bool mqttCredsLoaded = false;

// One document for all messages (ArduinoJson reuses capacity between parses).
static JsonDocument doc;

// ── helpers ────────────────────────────────────────────────────────────────

static int b64Value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+' || c == '-') return 62;   // accept URL-safe alphabet too
  if (c == '/' || c == '_') return 63;
  return -1;                              // '=', whitespace, junk are skipped
}

static size_t base64Decode(const char *in, uint8_t *out, size_t maxLen) {
  size_t written = 0;
  int buffer = 0;
  int bits = 0;
  for (const char *p = in; *p; ++p) {
    int value = b64Value(*p);
    if (value < 0) continue;
    buffer = (buffer << 6) | value;
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (written < maxLen) out[written++] = (uint8_t)((buffer >> bits) & 0xFF);
    }
  }
  return written;
}

static void setFont(uint8_t size) {
  oled.setFont(size >= 2 ? u8g2_font_10x20_t_cyrillic : u8g2_font_6x12_t_cyrillic);
}

static void drawIdleScreen(const char *line1, const char *line2) {
  mode = MODE_IDLE;
  imageReady = false;
  oled.clearBuffer();
  setFont(1);
  oled.drawUTF8(0, 14, line1 ? line1 : "OLED Control");
  if (line2 && *line2) oled.drawUTF8(0, 30, line2);
  flushDisplay();
}

// ── MQTT ───────────────────────────────────────────────────────────────────

// Publish a status message. Returns true only if the message actually
// reached the socket. `lastStatusAt` is bumped only on success, so a failed
// publish does not postpone the next heartbeat attempt forever.
static bool publishStatus(const char *event) {
  // Copy `event` first: it may point into the incoming payload buffer, and
  // mqtt.publish() below reuses that same buffer to build the outgoing frame.
  char eventCopy[24];
  size_t tlen = event ? strlen(event) : 0;
  if (tlen >= sizeof(eventCopy)) tlen = sizeof(eventCopy) - 1;
  if (tlen) memcpy(eventCopy, event, tlen);
  eventCopy[tlen] = 0;

  if (!mqtt.connected()) return false;

  char buffer[220];
  snprintf(buffer, sizeof(buffer),
           "{\"online\":true,\"mode\":\"%s\",\"event\":\"%s\",\"ip\":\"%s\",\"w\":%d,\"h\":%d,\"fw\":\"%s\"}",
           mode == MODE_TEXT ? "text" : (mode == MODE_IMAGE ? "image" : (mode == MODE_SCROLL ? "scroll" : "idle")),
           eventCopy, WiFi.localIP().toString().c_str(),
           (int)OLED_W, (int)OLED_H, FW_VERSION);

  if (!mqtt.publish(statusTopic, buffer, true)) return false;
  lastStatusAt = millis();
  return true;
}

// Position of the scrolling line, computed from wall-clock time so a skipped
// loop iteration never slows the animation down. 64-bit multiply avoids
// overflow after ~6 h at 200 px/s.
static int computeLineX(const ScrollLine &ln, unsigned long now) {
  if (ln.width <= 0) return 0;
  long leftEdge = ln.x;
  long rightEdge = ln.x + ln.w;
  long gap = 16;
  long span = (long)ln.w + ln.width + gap;
  if (span <= 0) span = 1;
  uint64_t elapsed = (uint64_t)(now - scrollStartAt);
  long dist = (long)((elapsed * (uint64_t)ln.speed / 1000ULL) % (uint64_t)span);
  if (ln.dir < 0) return (int)(rightEdge - dist);
  return (int)(leftEdge - ln.width + dist);
}

// Position of the full-screen marquee (`text` command): it crosses the whole
// panel, so there is no rectangle and no gap.
static int computeScrollX(unsigned long now) {
  if (scrollWidth <= 0) return 0;
  long span = (long)OLED_W + scrollWidth;
  if (span <= 0) span = 1;
  uint64_t elapsed = (uint64_t)(now - scrollStartAt);
  long dist = (long)((elapsed * (uint64_t)scrollSpeed / 1000ULL) % (uint64_t)span);
  if (scrollDir < 0) {
    return (int)(OLED_W - dist);
  }
  return (int)(-scrollWidth + dist);
}

// Baseline that keeps the glyphs inside the line rectangle.
static int lineBaseline(const ScrollLine &ln) {
  setFont(ln.size);
  int ascent = oled.getAscent();
  int descent = oled.getDescent();
  if (descent < 0) descent = -descent;
  int textHeight = ascent + descent;
  int top = ln.y;
  if (textHeight < ln.h) top += (ln.h - textHeight) / 2;
  return top + ascent;
}

// Full-screen marquee (the `text` command): the line crosses the whole panel,
// so the whole panel is repainted every step.
static void paintText() {
  if (scrollWidth <= 0) return;
  scrollX = computeScrollX(millis());

  setFont(scrollFontSize);
  int ascent = oled.getAscent();
  int descent = oled.getDescent();
  if (descent < 0) descent = -descent;
  int textHeight = ascent + descent;
  int top = (OLED_H - textHeight) / 2;
  if (top < 0) top = 0;

  oled.clearBuffer();
  oled.drawUTF8(scrollX, top + ascent, scrollText);
  flushDisplay();
}

// Draw the background plus every scrolling line. Every frame is built from
// scratch: background first, then the glyphs on top. `full` forces all pages
// out, otherwise only the pages whose pixels changed are written, which keeps
// the frame short enough for a steady marquee.
static void paintScroll(bool full) {
  if (!lineCount) return;
  unsigned long now = millis();

  oled.clearBuffer();
  oled.drawXBM(0, 0, OLED_W, OLED_H, bgBuf);

  for (uint8_t i = 0; i < lineCount; i++) {
    ScrollLine &ln = lines[i];
    if (ln.width <= 0) continue;
    ln.xNow = computeLineX(ln, now);
    int baseline = lineBaseline(ln);
    oled.setClipWindow(ln.x, ln.y, ln.x + ln.w - 1, ln.y + ln.h - 1);
    if (ln.invert) {
      oled.setDrawColor(1);
      oled.drawBox(ln.x, ln.y, ln.w, ln.h);
      oled.setDrawColor(0);
    }
    oled.drawUTF8(ln.xNow, baseline, ln.text);
    oled.setDrawColor(1);
    oled.setMaxClipWindow();
  }

#if USE_PARTIAL_UPDATE
  // Safety net: if a page write was lost on the wire, the shadow no longer
  // matches the panel. A full frame every few seconds repairs that quietly.
  static uint16_t diffFrames = 0;
  if (!full && ++diffFrames < 240) {
    flushChangedPages();
  } else {
    diffFrames = 0;
    flushDisplay();
  }
#else
  (void)full;
  flushDisplay();
#endif
}

static void applyText(JsonDocument &doc) {
  const char *text = doc["text"] | "";
  size_t len = strlen(text);
  if (len >= sizeof(scrollText)) len = sizeof(scrollText) - 1;
  memcpy(scrollText, text, len);
  scrollText[len] = 0;
  if (!len) {
    drawIdleScreen("OLED Control", "Text cleared");
    return;
  }
  scrollFontSize = doc["size"] | 1;
  if (scrollFontSize > 2) scrollFontSize = 2;

  int speed = doc["speed"] | 40;
  if (speed < 5) speed = 5;
  if (speed > 500) speed = 500;

  const char *dir = doc["dir"] | "left";
  scrollDir = (!strcmp(dir, "right")) ? 1 : -1;

  mode = MODE_TEXT;
  imageReady = false;

  setFont(scrollFontSize);
  scrollWidth = oled.getUTF8Width(scrollText);
  // Long messages used to get a 2x speedup; keep that behaviour so their
  // perceived pace stays the same after the px/s unification.
  if (scrollWidth > OLED_W * 2) {
    speed *= 2;
    if (speed > 1000) speed = 1000;
  }
  scrollSpeed = (uint16_t)speed;

  scrollStartAt = millis();
  lastScrollAt = millis();
  paintText();   // immediate first paint
}

// Read one line object (or the legacy top-level fields) into lines[index].
static bool readLine(JsonVariant src, ScrollLine &ln) {
  const char *text = src["text"] | "";
  size_t len = strlen(text);
  if (!len) return false;
  if (len >= sizeof(ln.text)) len = sizeof(ln.text) - 1;
  memcpy(ln.text, text, len);
  ln.text[len] = 0;

  ln.x = src["x"] | 0;
  ln.y = src["y"] | 0;
  ln.w = src["w"] | (int)OLED_W;
  ln.h = src["h"] | (int)OLED_H;
  if (ln.x < 0) ln.x = 0;
  if (ln.y < 0) ln.y = 0;
  if (ln.x >= OLED_W) ln.x = OLED_W - 1;
  if (ln.y >= OLED_H) ln.y = OLED_H - 1;
  if (ln.w < 1) ln.w = 1;
  if (ln.h < 1) ln.h = 1;
  if (ln.x + ln.w > OLED_W) ln.w = OLED_W - ln.x;
  if (ln.y + ln.h > OLED_H) ln.h = OLED_H - ln.y;

  int size = src["size"] | 1;
  ln.size = (size >= 2) ? 2 : 1;

  int speed = src["speed"] | 30;
  if (speed < 5) speed = 5;
  if (speed > 200) speed = 200;
  ln.speed = (uint16_t)speed;

  const char *dir = src["dir"] | "left";
  ln.dir = (!strcmp(dir, "right")) ? 1 : -1;
  ln.invert = src["invert"] | false;
  ln.xNow = 0x7FFFFFFF;
  return true;
}

static void applyScroll(JsonDocument &doc) {
  const char *bg = doc["bg"] | "";
  size_t written = base64Decode(bg, bgBuf, sizeof(bgBuf));
  if (written < sizeof(bgBuf)) {
    publishStatus("bad-bg");
    return;
  }

  uint8_t count = 0;
  JsonArray arr = doc["lines"];
  if (!arr.isNull()) {
    for (JsonObject item : arr) {
      if (count >= MAX_SCROLL_LINES) break;
      if (readLine(item, lines[count])) count++;
    }
  } else if (readLine(doc.as<JsonVariant>(), lines[0])) {
    count = 1;
  }

  if (!count) {
    lineCount = 0;
    lineSignature[0] = 0;
    drawIdleScreen("OLED Control", "Text cleared");
    return;
  }

  // Motion signature: when only the background changed (a clock, an icon, a
  // blinking dot), keep the current scroll phase so the text does not jump
  // back to the start on every update.
  char previous[sizeof(lineSignature)];
  memcpy(previous, lineSignature, sizeof(previous));

  lineSignature[0] = 0;
  char part[52];
  for (uint8_t i = 0; i < count; i++) {
    snprintf(part, sizeof(part), "%u:%d,%d,%d,%d,%u,%d,%d,%.12s;", i,
             lines[i].x, lines[i].y, lines[i].w, lines[i].h,
             (unsigned)lines[i].speed, (int)lines[i].dir, (int)lines[i].invert,
             lines[i].text);
    lineSigAdd(part);
  }
  bool sameRun = (strcmp(previous, lineSignature) == 0);

  mode = MODE_SCROLL;
  imageReady = false;
  lineCount = count;

  for (uint8_t i = 0; i < count; i++) {
    setFont(lines[i].size);
    lines[i].width = oled.getUTF8Width(lines[i].text);
  }

  if (!sameRun) scrollStartAt = millis();
  lastScrollAt = millis();
  paintScroll(true);   // full repaint: background is now authoritative
}

static void applyImage(JsonDocument &doc) {
  const char *data = doc["data"] | "";
  int x = doc["x"] | 0;
  int y = doc["y"] | 0;
  int weight = doc["w"] | OLED_W;
  int height = doc["h"] | OLED_H;
  if (weight <= 0) weight = OLED_W;
  if (height <= 0) height = OLED_H;
  if (x < 0) x = 0;
  if (y < 0) y = 0;
  if (x >= OLED_W || y >= OLED_H) {
    publishStatus("image-out-of-bounds");
    return;
  }
  if (x + weight > OLED_W) weight = OLED_W - x;
  if (y + height > OLED_H) height = OLED_H - y;

  bool full = (x == 0 && y == 0 && weight == OLED_W && height == OLED_H);
  if (!full && !imageReady) {
    publishStatus("need-full-frame");
    return;
  }

  size_t expected = (size_t)((weight + 7) / 8) * (size_t)height;
  if (expected > sizeof(imageBuf)) {
    publishStatus("image-too-big");
    return;
  }
  size_t written = base64Decode(data, imageBuf, sizeof(imageBuf));
  if (written < expected) {
    publishStatus("bad-image");
    return;
  }

  if (full) {
    oled.clearBuffer();
    oled.drawXBM(0, 0, weight, height, imageBuf);
    flushDisplay();
    imageReady = true;
  } else {
    oled.drawXBM(x, y, weight, height, imageBuf);
#if USE_PARTIAL_UPDATE
    uint8_t tx = (uint8_t)(x / 8);
    uint8_t ty = (uint8_t)(y / 8);
    uint8_t tw = (uint8_t)(((x + weight + 7) / 8) - tx);
    uint8_t th = (uint8_t)(((y + height + 7) / 8) - ty);
    oled.updateDisplayArea(tx, ty, tw, th);
    memcpy(panelBuf, oled.getBufferPtr(), sizeof(panelBuf));
#else
    flushDisplay();
#endif
  }
  mode = MODE_IMAGE;
}

static void applyWifi(JsonDocument &doc) {
  const char *ssid = doc["ssid"] | "";
  const char *pass = doc["pass"] | "";
  if (!*ssid) {
    publishStatus("wifi-missing-ssid");
    return;
  }
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();

  publishStatus("wifi-saved");
  drawIdleScreen("Wi-Fi saved", "Rebooting...");
  // Disconnect cleanly and give TLS a moment to flush before the reboot.
  if (mqtt.connected()) mqtt.disconnect();
  delay(800);
  ESP.restart();
}

static void handleCommand(char *topic, byte *payload, unsigned int length) {
  (void)topic;
  DeserializationError error = deserializeJson(doc, payload, length);
  if (error) {
    publishStatus("bad-json");
    return;
  }

  const char *type = doc["t"] | "";
  // `type` may point into `payload`, which mqtt.publish() later reuses as
  // scratch. Compare against it first, then pass the safe copy through
  // publishStatus (which internally copies the event name).
  bool skipStatus = false;

  if (!strcmp(type, "text")) {
    applyText(doc);
  } else if (!strcmp(type, "image")) {
    applyImage(doc);
    skipStatus = true;   // too frequent: heartbeat acknowledges frames
  } else if (!strcmp(type, "scroll")) {
    applyScroll(doc);
  } else if (!strcmp(type, "clear")) {
    drawIdleScreen("OLED Control", DEVICE_ID);
  } else if (!strcmp(type, "brightness")) {
    int level = doc["v"] | 128;
    if (level < 0) level = 0;
    if (level > 255) level = 255;
    oled.setContrast((uint8_t)level);
  } else if (!strcmp(type, "wifi")) {
    applyWifi(doc);
    return;
  } else if (!strcmp(type, "ping")) {
    publishStatus("pong");
    return;
  } else {
    publishStatus("unknown");
    return;
  }

  if (!skipStatus) publishStatus(type);
}

static void loadMqttCredsOnce() {
  if (mqttCredsLoaded) return;
  prefs.begin("mqtt", true);
  mqttUser = prefs.getString("user", "");
  mqttPass = prefs.getString("pass", "");
  prefs.end();
  mqttCredsLoaded = true;
}

static void connectMqtt() {
  if (millis() - lastMqttTry < 3000) return;
  lastMqttTry = millis();

  static bool clientReady = false;
  if (!clientReady) {
    if (MQTT_PORT == 8883) {
#ifdef MQTT_CA_CERT
      // Override MQTT_CA_CERT to pin the broker's root CA.
      secureClient.setCACert(MQTT_CA_CERT);
#else
      // Encrypted, but the server certificate is not checked. A DIY board has
      // no clock and no root bundle, so a full check would need its own CA file.
      secureClient.setInsecure();
#endif
      mqtt.setClient(secureClient);
    } else {
      mqtt.setClient(plainClient);
    }
    mqtt.setServer(MQTT_HOST, MQTT_PORT);
    mqtt.setBufferSize(4096);
    mqtt.setKeepAlive(15);
    mqtt.setCallback(handleCommand);
    clientReady = true;
  }

  loadMqttCredsOnce();

  char clientId[64];
  snprintf(clientId, sizeof(clientId), "oled-%s", DEVICE_ID);
  static const char will[] = "{\"online\":false}";

  bool ok = mqttUser.length()
                ? mqtt.connect(clientId, mqttUser.c_str(), mqttPass.c_str(),
                               statusTopic, 0, true, will)
                : mqtt.connect(clientId, statusTopic, 0, true, will);

  if (ok) {
    mqtt.subscribe(cmdTopic, 1);   // QoS 1: commands must not be lost
    publishStatus("boot");
    drawIdleScreen("OLED Control", WiFi.localIP().toString().c_str());
  }
}

// ── drawing ────────────────────────────────────────────────────────────────

static void drawFrame() {
  if (mode != MODE_TEXT && mode != MODE_SCROLL) return;
  unsigned long now = millis();
  if (now - lastScrollAt < 12) return;   // cap at ~80 fps; page diffs are short

  if (mode == MODE_TEXT) {
    int xPos = computeScrollX(now);
    if (xPos == scrollX) return;         // same pixel, nothing to send
    lastScrollAt = now;
    paintText();
    return;
  }

  bool moved = false;
  for (uint8_t i = 0; i < lineCount; i++) {
    if (lines[i].width <= 0) continue;
    if (computeLineX(lines[i], now) != lines[i].xNow) { moved = true; break; }
  }
  if (!moved) return;
  lastScrollAt = now;
  paintScroll(false);
}

// ── setup / loop ───────────────────────────────────────────────────────────

static bool readWifi(String &ssid, String &pass) {
  prefs.begin("wifi", true);
  ssid = prefs.getString("ssid", "");
  pass = prefs.getString("pass", "");
  prefs.end();
  ssid.trim();
  return ssid.length() > 0;
}

static bool connectWifi() {
  String ssid, pass;
  if (!readWifi(ssid, pass)) return false;

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());

  oled.clearBuffer();
  setFont(1);
  oled.drawUTF8(0, 14, "Wi-Fi: connecting");
  oled.drawUTF8(0, 30, ssid.c_str());
  flushDisplay();

  unsigned long started = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - started < 20000) {
    delay(200);
  }
  return WiFi.status() == WL_CONNECTED;
}

// ── Wi-Fi setup page on the board ─────────────────────────────────────────

WebServer portalServer(80);
DNSServer dnsServer;
bool portalActive = false;

static const char PORTAL_PAGE[] PROGMEM = R"HTML(
<!doctype html><html><head><meta name=viewport content="width=device-width,initial-scale=1">
<title>OLED setup</title><style>body{font-family:Arial,sans-serif;background:#0b1018;color:#e2e8f0;margin:0;padding:22px}
main{max-width:380px;margin:5vh auto}h1{font-size:21px;margin-bottom:6px}p{color:#8b9bb0;font-size:13px;line-height:1.5}
input,button{width:100%;box-sizing:border-box;padding:12px;margin-top:9px;border-radius:8px;border:1px solid #2a3546;background:#141b26;color:#fff;font-size:16px}
button{background:#00e676;color:#03120a;border:none;font-weight:700}</style></head><body><main>
<h1>OLED screen setup</h1><p>Enter the Wi-Fi network for this board. The Wi-Fi password stays on the board and is never sent to the site.</p>
<form method=POST action=/save><input name=ssid placeholder="Wi-Fi name (SSID)" required>
<input name=pass type=password placeholder="Wi-Fi password">
<input name=mqtt_user placeholder="MQTT user (optional)"><input name=mqtt_pass type=password placeholder="MQTT password (optional)">
<button>Save and reboot</button></form></main></body></html>
)HTML";

static void handlePortalRoot() {
  portalServer.send(200, "text/html", PORTAL_PAGE);
}

static void handlePortalSave() {
  String ssid = portalServer.arg("ssid");
  String pass = portalServer.arg("pass");
  ssid.trim();
  if (!ssid.length()) {
    portalServer.send(400, "text/plain", "SSID is required");
    return;
  }

  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();

  prefs.begin("mqtt", false);
  prefs.putString("user", portalServer.arg("mqtt_user"));
  prefs.putString("pass", portalServer.arg("mqtt_pass"));
  prefs.end();

  portalServer.send(200, "text/html",
                    "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
                    "<body style='background:#0b1018;color:#e2e8f0;font-family:Arial;padding:28px'>"
                    "<h2>Saved</h2><p>The board restarts and connects.</p></body>");
  delay(800);
  ESP.restart();
}

static void startPortal() {
  WiFi.mode(WIFI_AP_STA);
  String id = String(DEVICE_ID);
  if (id.length() > 20) id = id.substring(0, 20);
  String apName = "OLED-" + id;

  WiFi.softAP(apName.c_str());
  IPAddress ip = WiFi.softAPIP();

  dnsServer.start(53, "*", ip);
  portalServer.on("/", HTTP_GET, handlePortalRoot);
  portalServer.on("/save", HTTP_POST, handlePortalSave);
  portalServer.onNotFound(handlePortalRoot);
  portalServer.begin();
  portalActive = true;
  lastPortalReconnectAt = millis();

  oled.clearBuffer();
  setFont(1);
  oled.drawUTF8(0, 12, "Wi-Fi setup");
  oled.drawUTF8(0, 26, apName.c_str());
  oled.drawUTF8(0, 42, "Open 192.168.4.1");
  flushDisplay();
  Serial.println("Setup hotspot: " + apName);
}

static void stopPortal() {
  portalActive = false;
  portalServer.stop();
  dnsServer.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  Serial.println("Wi-Fi is back, setup hotspot closed");
  publishStatus("wifi-back");   // silently no-ops if MQTT is not up yet
  drawIdleScreen("OLED Control", WiFi.localIP().toString().c_str());
}

// Called from loop() while the station is offline.
static void checkWifi() {
  unsigned long now = millis();
  if (!wifiLostAt) {
    wifiLostAt = now;
    return;
  }
  if (now - wifiLostAt < WIFI_RETRY_MS) return;
  wifiLostAt = now;

  if (wifiRetries < WIFI_RETRY_LIMIT) {
    wifiRetries++;
    Serial.printf("Wi-Fi retry %u\n", wifiRetries);
    WiFi.disconnect();
    WiFi.reconnect();
    return;
  }

  // The router has been away for about a minute: let the user set a new one.
  wifiRetries = 0;
  wifiLostAt = 0;
  startPortal();
}

void setup() {
  Serial.begin(115200);
  Wire.begin();
  oled.begin();
#if OLED_KIND == 1
  oled.setBusClock(200000);   // SH1106 modules are often unstable at 400 kHz
#else
  oled.setBusClock(400000);
#endif
  oled.setContrast(255);
  oled.setBitmapMode(0);      // solid XBM: 0-bits erase, needed for partial frames

  snprintf(cmdTopic, sizeof(cmdTopic), "oled/%s/cmd", DEVICE_ID);
  snprintf(statusTopic, sizeof(statusTopic), "oled/%s/status", DEVICE_ID);

  // Allow an immediate first MQTT attempt as soon as Wi-Fi is up.
  lastMqttTry = millis() - 3000;

  if (connectWifi()) {
    drawIdleScreen("OLED Control", WiFi.localIP().toString().c_str());
  } else {
    startPortal();
  }
}

void loop() {
  if (portalActive) {
    // The router may come back on its own while the setup page is open.
    if (WiFi.status() == WL_CONNECTED) {
      stopPortal();
    } else {
      // Explicitly retry the station; some ESP-IDF builds do not auto-reconnect
      // from WIFI_AP_STA.
      if (millis() - lastPortalReconnectAt > PORTAL_RECONNECT_MS) {
        lastPortalReconnectAt = millis();
        WiFi.reconnect();
      }
      dnsServer.processNextRequest();
      portalServer.handleClient();
      delay(2);
      return;
    }
  }

  if (WiFi.status() != WL_CONNECTED) {
    checkWifi();
    delay(50);
    return;
  }

  if (wifiLostAt) {
    wifiLostAt = 0;
    wifiRetries = 0;
    Serial.println("Wi-Fi connected again");
  }

  if (!mqtt.connected()) {
    connectMqtt();
  } else {
    mqtt.loop();
    // Heartbeat: throttle retries even if publish() keeps failing so a stuck
    // TLS socket is not hammered from the main loop.
    if (millis() - lastStatusAt > 15000 &&
        millis() - lastHeartbeatTryAt > 5000) {
      lastHeartbeatTryAt = millis();
      publishStatus("heartbeat");
    }
  }

  drawFrame();
  // A frame that only rewrites one page leaves the CPU free; keep the loop
  // quick so the marquee does not stutter, but still yield to Wi-Fi.
  delay(mode == MODE_SCROLL ? 1 : 5);
}