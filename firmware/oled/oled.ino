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

// Set to 0 if oled.updateDisplayArea() is unstable on your panel.
#ifndef USE_PARTIAL_UPDATE
#define USE_PARTIAL_UPDATE 1
#endif

#define FW_VERSION "1.0.2"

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

// ── native scroll state (shared by MODE_TEXT and MODE_SCROLL) ─────────────
static uint8_t bgBuf[(OLED_W / 8) * OLED_H];
int scrollRectX = 0, scrollRectY = 0, scrollRectW = OLED_W, scrollRectH = OLED_H;
int8_t scrollDir = -1;          // -1 = left, +1 = right
uint16_t scrollSpeed = 30;      // pixels per second, both modes
unsigned long scrollStartAt = 0;
unsigned long lastScrollAt = 0;

char scrollText[200] = "";
uint8_t scrollFontSize = 1;
int scrollWidth = 0;
int scrollX = 0x7FFFFFFF;       // last painted position, for change detection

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
  oled.sendBuffer();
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
static int computeScrollX(unsigned long now) {
  if (scrollWidth <= 0) return 0;
  long containerW, leftEdge, rightEdge, gap;
  if (mode == MODE_SCROLL) {
    containerW = scrollRectW;
    leftEdge = scrollRectX;
    rightEdge = scrollRectX + scrollRectW;
    gap = 16;
  } else {
    containerW = OLED_W;
    leftEdge = 0;
    rightEdge = OLED_W;
    gap = 0;
  }
  long span = containerW + scrollWidth + gap;
  if (span <= 0) span = 1;
  uint64_t elapsed = (uint64_t)(now - scrollStartAt);
  long dist = (long)((elapsed * (uint64_t)scrollSpeed / 1000ULL) % (uint64_t)span);
  if (scrollDir < 0) {
    return (int)(rightEdge - dist);
  }
  return (int)(leftEdge - scrollWidth + dist);
}

// Draw the scrolling line, either as a full-screen repaint or as a partial
// update of just the text band. `full` is honoured only in MODE_SCROLL;
// MODE_TEXT always repaints the whole panel because the text crosses it.
static void paintScroll(bool full) {
  if (scrollWidth <= 0) return;
  scrollX = computeScrollX(millis());

  setFont(scrollFontSize);
  int ascent = oled.getAscent();
  int descent = oled.getDescent();
  if (descent < 0) descent = -descent;
  int textHeight = ascent + descent;

  if (mode == MODE_TEXT) {
    int top = (OLED_H - textHeight) / 2;
    if (top < 0) top = 0;
    int baseline = top + ascent;
    oled.clearBuffer();
    oled.drawUTF8(scrollX, baseline, scrollText);
    oled.sendBuffer();
    return;
  }

  oled.clearBuffer();
  oled.drawXBM(0, 0, OLED_W, OLED_H, bgBuf);
  int top = scrollRectY;
  if (textHeight < scrollRectH) top += (scrollRectH - textHeight) / 2;
  int baseline = top + ascent;
  oled.setClipWindow(scrollRectX, scrollRectY,
                     scrollRectX + scrollRectW - 1, scrollRectY + scrollRectH - 1);
  oled.drawUTF8(scrollX, baseline, scrollText);
  oled.setMaxClipWindow();

  if (full) {
    oled.sendBuffer();
    return;
  }
#if USE_PARTIAL_UPDATE
  uint8_t tx = (uint8_t)(scrollRectX / 8);
  uint8_t ty = (uint8_t)(scrollRectY / 8);
  uint8_t tw = (uint8_t)(((scrollRectX + scrollRectW + 7) / 8) - tx);
  uint8_t th = (uint8_t)(((scrollRectY + scrollRectH + 7) / 8) - ty);
  oled.updateDisplayArea(tx, ty, tw, th);
#else
  oled.sendBuffer();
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
  paintScroll(true);   // immediate first paint
}

static void applyScroll(JsonDocument &doc) {
  const char *text = doc["text"] | "";
  size_t len = strlen(text);
  if (len >= sizeof(scrollText)) len = sizeof(scrollText) - 1;
  memcpy(scrollText, text, len);
  scrollText[len] = 0;
  if (!len) {
    drawIdleScreen("OLED Control", "Text cleared");
    return;
  }

  const char *bg = doc["bg"] | "";
  size_t written = base64Decode(bg, bgBuf, sizeof(bgBuf));
  if (written < sizeof(bgBuf)) {
    publishStatus("bad-bg");
    return;
  }

  scrollFontSize = doc["size"] | 1;
  if (scrollFontSize > 2) scrollFontSize = 2;

  int speed = doc["speed"] | 30;
  if (speed < 5) speed = 5;
  if (speed > 200) speed = 200;
  scrollSpeed = (uint16_t)speed;

  const char *dir = doc["dir"] | "left";
  scrollDir = (!strcmp(dir, "right")) ? 1 : -1;

  scrollRectX = doc["x"] | 0;
  scrollRectY = doc["y"] | 0;
  scrollRectW = doc["w"] | OLED_W;
  scrollRectH = doc["h"] | OLED_H;
  if (scrollRectX < 0) scrollRectX = 0;
  if (scrollRectY < 0) scrollRectY = 0;
  if (scrollRectX >= OLED_W) scrollRectX = OLED_W - 1;
  if (scrollRectY >= OLED_H) scrollRectY = OLED_H - 1;
  if (scrollRectW < 1) scrollRectW = 1;
  if (scrollRectH < 1) scrollRectH = 1;
  if (scrollRectX + scrollRectW > OLED_W) scrollRectW = OLED_W - scrollRectX;
  if (scrollRectY + scrollRectH > OLED_H) scrollRectH = OLED_H - scrollRectY;

  mode = MODE_SCROLL;
  imageReady = false;

  setFont(scrollFontSize);
  scrollWidth = oled.getUTF8Width(scrollText);
  scrollStartAt = millis();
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
    oled.sendBuffer();
    imageReady = true;
  } else {
    oled.drawXBM(x, y, weight, height, imageBuf);
#if USE_PARTIAL_UPDATE
    uint8_t tx = (uint8_t)(x / 8);
    uint8_t ty = (uint8_t)(y / 8);
    uint8_t tw = (uint8_t)(((x + weight + 7) / 8) - tx);
    uint8_t th = (uint8_t)(((y + height + 7) / 8) - ty);
    oled.updateDisplayArea(tx, ty, tw, th);
#else
    oled.sendBuffer();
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
  if (now - lastScrollAt < 20) return;   // cap at ~50 fps
  int xPos = computeScrollX(now);
  if (xPos == scrollX) return;           // same pixel, nothing to send
  lastScrollAt = now;
  paintScroll(mode == MODE_TEXT);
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
  oled.sendBuffer();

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
  oled.sendBuffer();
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
  delay(5);
}
