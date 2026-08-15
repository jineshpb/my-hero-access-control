#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <Adafruit_NeoPixel.h>
#include <Arduino.h>
#include <Wire.h>
#include <SPI.h>
#include <MFRC522.h>
#include <time.h>
#include <mbedtls/md.h>
#include <SparkFun_MAX1704x_Fuel_Gauge_Arduino_Library.h>
#include "AudioFileSourcePROGMEM.h"
#include "AudioGeneratorWAV.h"
#include "AudioOutputI2S.h"

// -------------------------
// Pin config
// -------------------------
#define LED_PIN         4   // SOS alert NeoPixel strip
#define STATUS_LED_PIN  14  // Separate WS2812B status LED
#define BUTTON_PIN      32
#define NUM_PIXELS      8
#define NUM_STATUS_PIXELS 1
#define SOLENOID_PIN    33

// RC522 RFID pins grouped on the right-side ESP32 DevKit header for a short JST harness.
// GPIO5 is a boot strapping pin; keep RC522 SDA/SS idle-high and do not add a pulldown.
#define RFID_SS_PIN    5   // SDA / SS
#define RFID_SCK_PIN   18
#define RFID_MOSI_PIN  23
#define RFID_MISO_PIN  19
#define RFID_RST_PIN   17  // TX2 / U2TXD label on many ESP32 DevKit boards
#define RFID_IRQ_PIN   16  // Optional; firmware does not depend on IRQ

// I2S audio pins grouped on the left-side ESP32 DevKit header.
#define I2S_BCLK     26
#define I2S_LRC      25
#define I2S_DOUT     27

// Fuel gauge I2C pins grouped near the RFID harness on the right-side header.
#define FUEL_SDA     21
#define FUEL_SCL     22

Adafruit_NeoPixel pixel(NUM_PIXELS, LED_PIN, NEO_GRB + NEO_KHZ800);
Adafruit_NeoPixel statusPixel(NUM_STATUS_PIXELS, STATUS_LED_PIN, NEO_GRB + NEO_KHZ800);
Preferences preferences;
SFE_MAX1704X lipo;
// Port 8080 avoids clashing with WiFiManager captive portal on :80 during boot.
WebServer logServer(8080);
MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);
WiFiManager wm;
WiFiManagerParameter customWebhook("webhook", "SOS API URL", "", 159);
WiFiManagerParameter customHeartbeat("heartbeat", "Status API URL", "", 159);
WiFiManagerParameter customToken("kittoken", "Kit Secret", "", 79);
WiFiManagerParameter customKitId("kitid", "Kit ID", "", 47);
WiFiManagerParameter customDeviceId("deviceid", "Device ID", "", 31);
WiFiManagerParameter customDeviceName("devicename", "Device Name", "", 63);
WiFiManagerParameter customLocation("location", "Location Label", "", 63);
bool logServerStarted = false;
bool mdnsStarted = false;
bool wmParamsAdded = false;
bool configPortalRunning = false;
bool configPortalStayOpen = false;
unsigned long configPortalStartMs = 0;
const unsigned long configPortalTimeoutMs = 180UL * 1000UL;
const unsigned long wifiConnectTimeoutMs = 20000;

bool wifiStaReadyLogged = false;
bool pendingPortalWifiConnect = false;
unsigned long lastWifiReconnectMs = 0;
const unsigned long wifiReconnectInterval = 10000;

// Status LED: red @ power-on → amber after pin checks → green when WiFi-ready.
enum StatusLedMode : uint8_t {
  STATUS_LED_BOOT = 0,
  STATUS_LED_PINS_OK = 1,
  STATUS_LED_READY = 2
};
StatusLedMode statusLedMode = STATUS_LED_BOOT;

void setStatusLedColor(uint8_t r, uint8_t g, uint8_t b);
void setSosLedColor(uint8_t r, uint8_t g, uint8_t b);
void setSosLedRed();
void setSosLedOff();
void showStatusLed();
void setStatusLedMode(StatusLedMode mode);

const int LOG_ENTRY_COUNT = 40;
String logEntries[LOG_ENTRY_COUNT];
int nextLogEntry = 0;
int storedLogEntries = 0;

// -------------------------
// Runtime config buffers
// -------------------------
char webhookUrl[160] = "https://asia-south1-onyx-glazing-469421-u9.cloudfunctions.net/api/v1/sos/trigger";
char heartbeatUrl[160] = "https://asia-south1-onyx-glazing-469421-u9.cloudfunctions.net/api/v1/sos/status";
char kitSecret[80] = "83c39622-21d2-400e-977d-ff0ed2794a07";
char kitId[48] = "0rjDOL4wggyXDdcC8evE";
char deviceId[32] = "esp32-sos-01";
char deviceName[64] = "my-hero-001";
char locationLabel[64] = "my hero location 01";
const char heartbeatHash[] = "8d2702ac8f63b3333cf7c01fe81f57c9c2239d729dc786c13236aab314a7fec0";

// -------------------------
// SOS / button state
// -------------------------
bool sosActive = false;
bool lastButtonState = HIGH;
int stableButtonState = HIGH;
unsigned long lastDebounceTime = 0;
const unsigned long debounceDelay = 50;

// RFID state
bool rfidAvailable = false;
const char AUTHORIZED_UID[] = "D5:70:D0:06";
const char DENIED_TEST_UID[] = "0C:1D:1D:07";
const unsigned long solenoidUnlockMs = 2000;

// LED blink state
unsigned long lastBlinkToggle = 0;
bool ledOn = false;
const unsigned long ledBlinkInterval = 300;

// Webhook retry state
bool webhookSentForCurrentAlert = false;
unsigned long lastWebhookAttemptMs = 0;
const unsigned long webhookRetryInterval = 5000;
const int maxWebhookRetries = 4;
int webhookRetryCount = 0;
bool webhookPermanentlyFailed = false;

// Battery reporting state
bool batteryGaugeAvailable = false;
unsigned long lastBatteryReadMs = 0;
const unsigned long batteryReadInterval = 15000;
float lastBatteryVoltage = -1.0f;
float lastBatteryPercent = -1.0f;

// Heartbeat / status webhook state
unsigned long lastHeartbeatMs = 0;
const unsigned long heartbeatInterval = 60UL * 60UL * 1000UL;
const unsigned long heartbeatRetryInterval = 30UL * 1000UL;
bool firstHeartbeatPending = true;
bool clockConfigured = false;

void addLog(const String& message) {
  String entry = "[" + String(millis() / 1000) + "s] " + message;
  Serial.println(entry);
  logEntries[nextLogEntry] = entry;
  nextLogEntry = (nextLogEntry + 1) % LOG_ENTRY_COUNT;
  if (storedLogEntries < LOG_ENTRY_COUNT) storedLogEntries++;
}

String renderLogsText() {
  String output;
  output.reserve(4096);
  output += "my hero 001 SOS diagnostics\n";
  output += "STA IP: " + WiFi.localIP().toString() + "\n";
  output += "AP IP: " + WiFi.softAPIP().toString() + "\n";
  output += "WiFi RSSI: " + String(WiFi.RSSI()) + " dBm\n";
  output += "SOS active: " + String(sosActive ? "yes" : "no") + "\n";
  output += "RFID: " + String(rfidAvailable ? "ok" : "MISSING") + "\n";
  output += "Battery: " + String(lastBatteryPercent, 1) + "% (" + String(lastBatteryVoltage, 3) + " V)\n";
  output += "Portal: " + String(configPortalRunning ? "yes" : "no") + "\n\n";

  int oldest = (nextLogEntry - storedLogEntries + LOG_ENTRY_COUNT) % LOG_ENTRY_COUNT;
  for (int i = 0; i < storedLogEntries; i++) {
    output += logEntries[(oldest + i) % LOG_ENTRY_COUNT] + "\n";
  }
  return output;
}

String renderLogsPage() {
  // Keep this tiny — it lives in flash and the sketch is near the partition limit.
  return String(F(
    "<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>my hero 001 SOS logs</title>"
    "<style>body{margin:0;background:#111;color:#ddd;font:13px/1.4 monospace}#m{padding:8px;color:#9cf}pre{margin:0;padding:8px;white-space:pre-wrap}</style>"
    "<div id=m>live</div><pre id=l>..</pre>"
    "<script>async function t(){try{const r=await fetch('/logs?'+Date.now());l.textContent=await r.text();m.textContent=new Date().toLocaleTimeString()}catch(e){m.textContent='retry'}}t();setInterval(t,1000)</script>"
  ));
}

bool hasUsableWifi();

void stopLogServer() {
  if (!logServerStarted) {
    return;
  }
  logServer.stop();
  logServerStarted = false;
  if (mdnsStarted) {
    MDNS.end();
    mdnsStarted = false;
  }
}

void startLogServer() {
  if (logServerStarted) {
    return;
  }

  // Available on soft-AP during setup AND on STA after home WiFi connects.
  const bool apUp = (WiFi.getMode() & WIFI_MODE_AP) != 0;
  if (!apUp && !hasUsableWifi()) {
    return;
  }

  logServer.on("/", HTTP_GET, []() {
    logServer.sendHeader("Cache-Control", "no-store");
    logServer.send(200, "text/html; charset=utf-8", renderLogsPage());
  });
  logServer.on("/logs", HTTP_GET, []() {
    logServer.sendHeader("Cache-Control", "no-store");
    logServer.sendHeader("Access-Control-Allow-Origin", "*");
    logServer.send(200, "text/plain; charset=utf-8", renderLogsText());
  });
  logServer.begin();
  logServerStarted = true;

  if (apUp) {
    addLog("my hero 001 Diagnose: http://" + WiFi.softAPIP().toString() + ":8080/");
  }
  if (hasUsableWifi()) {
    if (!mdnsStarted && MDNS.begin("myhero-kiosk-01")) {
      MDNS.addService("http", "tcp", 8080);
      mdnsStarted = true;
    }
    addLog("my hero 001 Diagnose STA: http://" + WiFi.localIP().toString() + ":8080/");
  }
}

void configureClockIfNeeded();

void onWifiBecameReady() {
  if (wifiStaReadyLogged) {
    return;
  }
  wifiStaReadyLogged = true;
  WiFi.setAutoReconnect(true);
  startLogServer();
  configureClockIfNeeded();
  setStatusLedMode(STATUS_LED_READY);
  addLog("my hero 001 WiFi ready, IP: " + WiFi.localIP().toString() + ", RSSI: " + String(WiFi.RSSI()) + " dBm");
}

bool hasUsableWifi() {
  IPAddress ip = WiFi.localIP();
  return WiFi.status() == WL_CONNECTED && !(ip[0] == 0 && ip[1] == 0 && ip[2] == 0 && ip[3] == 0);
}

bool hasSavedWifiCredentials() {
  return wm.getWiFiIsSaved();
}

void maintainWifi() {
  if (configPortalRunning) {
    startLogServer();
    return;
  }

  if (hasUsableWifi()) {
    onWifiBecameReady();
    return;
  }

  wifiStaReadyLogged = false;
  if (statusLedMode == STATUS_LED_READY) {
    setStatusLedMode(STATUS_LED_PINS_OK);
  }

  if (!hasSavedWifiCredentials()) {
    return;
  }

  if (lastWifiReconnectMs == 0 || millis() - lastWifiReconnectMs >= wifiReconnectInterval) {
    lastWifiReconnectMs = millis();
    Serial.println("my hero 001 WiFi down; reconnecting to saved network...");
    WiFi.reconnect();
  }
}

void setupWifiDiagnostics() {
  WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
    if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
      Serial.println("my hero 001 WiFi event: connected to AP");
    } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
      Serial.print("my hero 001 WiFi event: got IP ");
      Serial.println(WiFi.localIP());
    } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
      wifiStaReadyLogged = false;
      Serial.print("my hero 001 WiFi event: disconnected, reason=");
      Serial.println(info.wifi_sta_disconnected.reason);
    }
  });
}

bool connectSavedWifi(unsigned long totalTimeoutMs) {
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.setHostname("myhero-kiosk-01");

  const String ssid = WiFi.SSID();
  Serial.println("my hero 001 Connecting to saved WiFi...");
  Serial.println(String("Saved SSID: ") + (ssid.length() > 0 ? ssid : "<none>"));
  WiFi.begin();

  const unsigned long start = millis();
  while (millis() - start < totalTimeoutMs) {
    if (hasUsableWifi()) {
      Serial.print("my hero 001 Saved WiFi connected, IP: ");
      Serial.println(WiFi.localIP());
      return true;
    }
    delay(250);
  }

  Serial.println("my hero 001 Saved WiFi connect timed out.");
  return false;
}

String uidToHex(const MFRC522::Uid& uid) {
  String uidText;
  uidText.reserve(uid.size * 3);

  for (byte i = 0; i < uid.size; i++) {
    if (i > 0) uidText += ":";
    if (uid.uidByte[i] < 0x10) uidText += "0";
    uidText += String(uid.uidByte[i], HEX);
  }

  uidText.toUpperCase();
  return uidText;
}

void unlockSolenoid() {
  addLog("my hero 001 OUTPUT GPIO" + String(SOLENOID_PIN) + " unlock start; current level=" + String(digitalRead(SOLENOID_PIN)));
  addLog("OUTPUT GPIO" + String(SOLENOID_PIN) + " HIGH for " + String(solenoidUnlockMs) + " ms");
  digitalWrite(SOLENOID_PIN, HIGH);
  delay(20);
  addLog("OUTPUT GPIO" + String(SOLENOID_PIN) + " level after HIGH write=" + String(digitalRead(SOLENOID_PIN)));
  delay(solenoidUnlockMs > 20 ? solenoidUnlockMs - 20 : solenoidUnlockMs);
  addLog("OUTPUT GPIO" + String(SOLENOID_PIN) + " LOW");
  digitalWrite(SOLENOID_PIN, LOW);
  delay(20);
  addLog("OUTPUT GPIO" + String(SOLENOID_PIN) + " level after LOW write=" + String(digitalRead(SOLENOID_PIN)));
}

void logRFIDUidDetails(const MFRC522::Uid& uid) {
  String details = "RFID UID bytes: size=" + String(uid.size) + " sak=0x" + String(uid.sak, HEX) + " raw=";
  for (byte i = 0; i < uid.size; i++) {
    if (i > 0) details += " ";
    if (uid.uidByte[i] < 0x10) details += "0";
    details += String(uid.uidByte[i], HEX);
  }
  details.toUpperCase();
  addLog(details);
}

void logRFIDPinMap() {
  addLog("Pins BTN=" + String(BUTTON_PIN) + " SOSLED=" + String(LED_PIN) + " STATUSLED=" + String(STATUS_LED_PIN) + " SOL=" + String(SOLENOID_PIN));
  addLog("RC522 SS=D5 SCK=D18 MOSI=D23 MISO=D19 RST=TX2 IRQ=RX2 (not I2C SDA)");
}

void logRFIDScanSeen() {
  addLog("RFID card detected; IRQ=" + String(digitalRead(RFID_IRQ_PIN)) + ", reading serial...");
}

bool isAuthorizedUid(const String& uidText) {
  return uidText == AUTHORIZED_UID;
}

bool isDeniedTestUid(const String& uidText) {
  return uidText == DENIED_TEST_UID;
}

void playAccessGrantedSound();
void playAccessDeniedSound();

void setupRFID() {
  pinMode(RFID_IRQ_PIN, INPUT);
  SPI.begin(RFID_SCK_PIN, RFID_MISO_PIN, RFID_MOSI_PIN, RFID_SS_PIN);
  rfid.PCD_Init();
  delay(50);
  logRFIDPinMap();

  byte version = rfid.PCD_ReadRegister(MFRC522::VersionReg);
  if (version == 0x00 || version == 0xFF) {
    rfidAvailable = false;
    addLog("RC522 missing ver=0x" + String(version, HEX) + "; check 3V3/GND SS=D5 SCK=D18 MOSI=D23 MISO=D19 RST=TX2");
    return;
  }

  rfidAvailable = true;
  addLog("RC522 detected. Version register: 0x" + String(version, HEX));
  addLog("RFID authorized UID=" + String(AUTHORIZED_UID) + ", denied-test UID=" + String(DENIED_TEST_UID));
}

void updateRFIDLogging() {
  if (!rfidAvailable) {
    return;
  }

  if (!rfid.PICC_IsNewCardPresent()) {
    return;
  }

  logRFIDScanSeen();

  if (!rfid.PICC_ReadCardSerial()) {
    addLog("RFID card present but serial read failed; check card position, RC522 power, and SPI wiring");
    return;
  }

  String uidText = uidToHex(rfid.uid);
  addLog("RFID UID read: " + uidText);
  logRFIDUidDetails(rfid.uid);

  if (isAuthorizedUid(uidText)) {
    addLog("RFID access GRANTED: " + uidText + " matches " + String(AUTHORIZED_UID));
    playAccessGrantedSound();
    unlockSolenoid();
  } else if (isDeniedTestUid(uidText)) {
    addLog("RFID access DENIED for test card: " + uidText + " matches " + String(DENIED_TEST_UID));
    playAccessDeniedSound();
  } else {
    addLog("RFID access DENIED: " + uidText + " does not match authorized UID " + String(AUTHORIZED_UID));
    playAccessDeniedSound();
  }

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

// -------------------------
// Audio objects
// -------------------------
AudioGeneratorWAV *wav = nullptr;
AudioFileSourcePROGMEM *file = nullptr;
AudioOutputI2S *out = nullptr;

const int SAMPLE_RATE = 16000;
const int DURATION_MS = 2000;
const int NUM_SAMPLES = (SAMPLE_RATE * DURATION_MS) / 1000;
uint8_t *wavData = nullptr;
size_t wavSize = 0;

// -------------------------
// LED helpers
// -------------------------
void setStatusLedColor(uint8_t r, uint8_t g, uint8_t b) {
  for (int i = 0; i < NUM_STATUS_PIXELS; i++) {
    statusPixel.setPixelColor(i, statusPixel.Color(r, g, b));
  }
  statusPixel.show();
}

void setSosLedColor(uint8_t r, uint8_t g, uint8_t b) {
  for (int i = 0; i < NUM_PIXELS; i++) {
    pixel.setPixelColor(i, pixel.Color(r, g, b));
  }
  pixel.show();
}

void setSosLedRed() {
  setSosLedColor(255, 0, 0);
}

void setSosLedOff() {
  setSosLedColor(0, 0, 0);
}

void showStatusLed() {
  if (statusLedMode == STATUS_LED_READY) {
    setStatusLedColor(0, 180, 0);
  } else if (statusLedMode == STATUS_LED_PINS_OK) {
    setStatusLedColor(255, 140, 0);
  } else {
    setStatusLedColor(255, 0, 0);
  }
}

void setStatusLedMode(StatusLedMode mode) {
  statusLedMode = mode;
  showStatusLed();

  if (mode == STATUS_LED_READY) {
    addLog("Status LED GPIO" + String(STATUS_LED_PIN) + ": green (WiFi ready)");
  } else if (mode == STATUS_LED_PINS_OK) {
    addLog("Status LED GPIO" + String(STATUS_LED_PIN) + ": amber (pin checks done)");
  } else {
    addLog("Status LED GPIO" + String(STATUS_LED_PIN) + ": red (boot)");
  }
}

void updateAlertBlink() {
  if (millis() - lastBlinkToggle >= ledBlinkInterval) {
    lastBlinkToggle = millis();
    ledOn = !ledOn;

    if (ledOn) {
      setSosLedRed();
    } else {
      setSosLedOff();
    }
  }
}

// -------------------------
// Battery helpers
// -------------------------
void setupFuelGauge() {
  Wire.begin(FUEL_SDA, FUEL_SCL);

  if (lipo.begin() == false) {
    Serial.println("Fuel gauge not detected on I2C.");
    batteryGaugeAvailable = false;
    return;
  }

  batteryGaugeAvailable = true;
  Serial.println("Fuel gauge initialized successfully.");
}

void updateBatteryReadings() {
  if (!batteryGaugeAvailable) {
    return;
  }

  if (millis() - lastBatteryReadMs >= batteryReadInterval || lastBatteryReadMs == 0) {
    lastBatteryReadMs = millis();
    lastBatteryVoltage = lipo.getVoltage();
    lastBatteryPercent = lipo.getSOC();

    Serial.print("Battery Voltage: ");
    Serial.print(lastBatteryVoltage, 3);
    Serial.println(" V");

    Serial.print("Battery Percent: ");
    Serial.print(lastBatteryPercent, 1);
    Serial.println(" %");
  }
}

// -------------------------
// Config storage
// -------------------------
void loadConfig() {
  preferences.begin("sos-prod", true);
  String storedWebhook = preferences.getString("webhook", webhookUrl);
  String storedHeartbeat = preferences.getString("heartbeat", heartbeatUrl);
  String storedToken = preferences.getString("kitToken", kitSecret);
  String storedKitId = preferences.getString("kitId", kitId);
  String storedDeviceId = preferences.getString("deviceId", deviceId);
  String storedDeviceName = preferences.getString("deviceName", deviceName);
  String storedLocation = preferences.getString("location", locationLabel);
  preferences.end();

  storedWebhook.toCharArray(webhookUrl, sizeof(webhookUrl));
  storedHeartbeat.toCharArray(heartbeatUrl, sizeof(heartbeatUrl));
  storedToken.toCharArray(kitSecret, sizeof(kitSecret));
  storedKitId.toCharArray(kitId, sizeof(kitId));
  storedDeviceId.toCharArray(deviceId, sizeof(deviceId));
  storedDeviceName.toCharArray(deviceName, sizeof(deviceName));
  storedLocation.toCharArray(locationLabel, sizeof(locationLabel));
}

void saveConfig(const char* newWebhook, const char* newHeartbeat, const char* newToken, const char* newKitId, const char* newDeviceId, const char* newDeviceName, const char* newLocation) {
  preferences.begin("sos-prod", false);
  preferences.putString("webhook", newWebhook);
  preferences.putString("heartbeat", newHeartbeat);
  preferences.putString("kitToken", newToken);
  preferences.putString("kitId", newKitId);
  preferences.putString("deviceId", newDeviceId);
  preferences.putString("deviceName", newDeviceName);
  preferences.putString("location", newLocation);
  preferences.end();
}

void saveConfigPortalValues() {
  strncpy(webhookUrl, customWebhook.getValue(), sizeof(webhookUrl) - 1);
  webhookUrl[sizeof(webhookUrl) - 1] = '\0';
  strncpy(heartbeatUrl, customHeartbeat.getValue(), sizeof(heartbeatUrl) - 1);
  heartbeatUrl[sizeof(heartbeatUrl) - 1] = '\0';
  strncpy(kitSecret, customToken.getValue(), sizeof(kitSecret) - 1);
  kitSecret[sizeof(kitSecret) - 1] = '\0';
  strncpy(kitId, customKitId.getValue(), sizeof(kitId) - 1);
  kitId[sizeof(kitId) - 1] = '\0';
  strncpy(deviceId, customDeviceId.getValue(), sizeof(deviceId) - 1);
  deviceId[sizeof(deviceId) - 1] = '\0';
  strncpy(deviceName, customDeviceName.getValue(), sizeof(deviceName) - 1);
  deviceName[sizeof(deviceName) - 1] = '\0';
  strncpy(locationLabel, customLocation.getValue(), sizeof(locationLabel) - 1);
  locationLabel[sizeof(locationLabel) - 1] = '\0';

  saveConfig(webhookUrl, heartbeatUrl, kitSecret, kitId, deviceId, deviceName, locationLabel);
  addLog("Config portal values saved");
  // We own STA join after Save so diagnose/log server can shut down cleanly first.
  pendingPortalWifiConnect = true;
}

void prepareConfigPortalParameters() {
  customWebhook.setValue(webhookUrl, 159);
  customHeartbeat.setValue(heartbeatUrl, 159);
  customToken.setValue(kitSecret, 79);
  customKitId.setValue(kitId, 47);
  customDeviceId.setValue(deviceId, 31);
  customDeviceName.setValue(deviceName, 63);
  customLocation.setValue(locationLabel, 63);

  if (!wmParamsAdded) {
    wm.addParameter(&customWebhook);
    wm.addParameter(&customHeartbeat);
    wm.addParameter(&customToken);
    wm.addParameter(&customKitId);
    wm.addParameter(&customDeviceId);
    wm.addParameter(&customDeviceName);
    wm.addParameter(&customLocation);
    wm.setSaveParamsCallback(saveConfigPortalValues);
    wmParamsAdded = true;
  }
}

bool shouldEnterSetupMode() {
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  stableButtonState = digitalRead(BUTTON_PIN);
  lastButtonState = stableButtonState;

  unsigned long start = millis();

  while (millis() - start < 3000) {
    if (digitalRead(BUTTON_PIN) == HIGH) {
      return false;
    }
    delay(10);
  }

  return true;
}

void startConfigPortal(bool clearSavedCredentials, bool stayOpenUntilConfigured) {
  if (configPortalRunning) {
    return;
  }

  // Save credentials in the portal; we connect afterward via connectSavedWifi().
  wm.setSaveConnect(false);
  wm.setConnectTimeout(20);
  wm.setConfigPortalBlocking(false);
  wm.setCaptivePortalEnable(true);
  prepareConfigPortalParameters();

  if (clearSavedCredentials) {
    wm.resetSettings();
    Serial.println("Starting WiFiManager portal with credentials cleared...");
  } else if (!hasSavedWifiCredentials()) {
    Serial.println("Starting WiFiManager portal (first boot / no saved WiFi)...");
  } else {
    WiFi.disconnect(false, false);
    delay(300);
    Serial.println("Starting WiFiManager portal after WiFi connect failure...");
  }

  wm.startConfigPortal("myhero-kiosk-01");
  configPortalRunning = true;
  configPortalStayOpen = stayOpenUntilConfigured;
  configPortalStartMs = millis();
  Serial.println("Captive portal SSID: myhero-kiosk-01");
  if (configPortalStayOpen) {
    Serial.println("Portal stays open until WiFi is configured.");
  }
  startLogServer();
  Serial.println("Diagnose: http://192.168.4.1:8080/");
}

// -------------------------
// Webhook helpers
// -------------------------
void configureClockIfNeeded() {
  if (clockConfigured || WiFi.status() != WL_CONNECTED) {
    return;
  }

  configTime(19800, 0, "pool.ntp.org", "time.nist.gov");
  clockConfigured = true;
}

void processConfigPortal() {
  if (!configPortalRunning) {
    return;
  }

  wm.process();
  startLogServer();

  if (pendingPortalWifiConnect) {
    pendingPortalWifiConnect = false;
    configPortalRunning = false;
    configPortalStayOpen = false;
    wm.stopConfigPortal();
    stopLogServer();
    addLog("Portal saved; connecting to WiFi...");
    if (connectSavedWifi(wifiConnectTimeoutMs)) {
      onWifiBecameReady();
      addLog("Config portal connected WiFi, IP: " + WiFi.localIP().toString());
    } else {
      addLog("Post-portal WiFi connect failed; reopening portal");
      startConfigPortal(false, true);
    }
    return;
  }

  if (hasUsableWifi()) {
    configPortalRunning = false;
    configPortalStayOpen = false;
    wm.stopConfigPortal();
    stopLogServer();
    WiFi.mode(WIFI_STA);
    startLogServer();
    onWifiBecameReady();
    addLog("Config portal connected WiFi, IP: " + WiFi.localIP().toString());
    return;
  }

  if (!configPortalStayOpen && millis() - configPortalStartMs > configPortalTimeoutMs) {
    configPortalRunning = false;
    wm.stopConfigPortal();
    addLog("Config portal timed out");
  }
}

String buildTimestamp() {
  configureClockIfNeeded();

  time_t now = time(nullptr);
  if (now < 1700000000) {
    Serial.println("Clock not synced yet. Using fallback timestamp.");
    return "1970-01-01T00:00:00";
  }

  struct tm timeInfo;
  localtime_r(&now, &timeInfo);

  char buffer[24];
  strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%S", &timeInfo);
  return String(buffer);
}

String sha256Hex(const String& input) {
  unsigned char hash[32];
  const mbedtls_md_info_t* mdInfo = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (mdInfo == nullptr) {
    Serial.println("Failed to load SHA-256 metadata.");
    return "";
  }

  int result = mbedtls_md(
    mdInfo,
    reinterpret_cast<const unsigned char*>(input.c_str()),
    input.length(),
    hash
  );

  if (result != 0) {
    Serial.print("SHA-256 failed: ");
    Serial.println(result);
    return "";
  }

  char hex[65];
  for (int i = 0; i < 32; i++) {
    sprintf(&hex[i * 2], "%02x", hash[i]);
  }
  hex[64] = '\0';
  return String(hex);
}

String buildHeartbeatPayload() {
  String payload = "{";
  payload += "\"kitId\":\"" + String(kitId) + "\",";
  payload += "\"localTimeStamp\":\"" + buildTimestamp() + "\",";
  payload += "\"hash\":\"" + String(heartbeatHash) + "\"";
  payload += "}";
  return payload;
}

String buildSOSPayload(int attemptNo) {
  String timestamp = buildTimestamp();
  String hashInput = String(kitId) + "-unknown-" + timestamp + "-" + String(attemptNo) + "-" + String(kitSecret);
  String hash = sha256Hex(hashInput);
  if (hash.length() == 0) {
    return "";
  }

  String payload = "{";
  payload += "\"kitId\":\"" + String(kitId) + "\",";
  payload += "\"triggeredBy\":\"unknown\",";
  payload += "\"localTimeStamp\":\"" + timestamp + "\",";
  payload += "\"attemptNo\":" + String(attemptNo) + ",";
  payload += "\"hash\":\"" + hash + "\"";
  payload += "}";
  return payload;
}

bool postJsonToUrl(const char* url, const String& payload, const char* label) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi not connected. Cannot send webhook.");
    return false;
  }

  HTTPClient http;
  http.begin(url);
  http.addHeader("Content-Type", "application/json");

  Serial.print("Sending ");
  Serial.print(label);
  Serial.println(" webhook...");
  Serial.println(payload);

  int httpResponseCode = http.POST(payload);
  String responseBody = http.getString();

  Serial.print("HTTP response code: ");
  Serial.println(httpResponseCode);
  Serial.print("Response body: ");
  Serial.println(responseBody);
  addLog(String(label) + " webhook HTTP " + String(httpResponseCode) + ": " + responseBody.substring(0, 300));

  http.end();
  return (httpResponseCode >= 200 && httpResponseCode < 300);
}

bool sendSOSWebhook() {
  String payload = buildSOSPayload(webhookRetryCount);
  if (payload.length() == 0) {
    return false;
  }
  return postJsonToUrl(webhookUrl, payload, "SOS");
}

bool sendHeartbeatWebhook() {
  String payload = buildHeartbeatPayload();
  return postJsonToUrl(heartbeatUrl, payload, "status");
}

// -------------------------
// Audio helpers
// -------------------------
void buildSirenWav() {
  wavSize = 44 + NUM_SAMPLES * 2;
  wavData = (uint8_t*)malloc(wavSize);

  if (!wavData) {
    Serial.println("Failed to allocate WAV buffer");
    while (1) delay(1000);
  }

  uint32_t dataChunkSize = NUM_SAMPLES * 2;
  uint32_t riffChunkSize = 36 + dataChunkSize;
  uint16_t audioFormat = 1;
  uint16_t numChannels = 1;
  uint16_t bitsPerSample = 16;
  uint32_t byteRate = SAMPLE_RATE * numChannels * bitsPerSample / 8;
  uint16_t blockAlign = numChannels * bitsPerSample / 8;

  memcpy(wavData + 0,  "RIFF", 4);
  memcpy(wavData + 4,  &riffChunkSize, 4);
  memcpy(wavData + 8,  "WAVE", 4);
  memcpy(wavData + 12, "fmt ", 4);

  uint32_t subchunk1Size = 16;
  memcpy(wavData + 16, &subchunk1Size, 4);
  memcpy(wavData + 20, &audioFormat, 2);
  memcpy(wavData + 22, &numChannels, 2);
  memcpy(wavData + 24, &SAMPLE_RATE, 4);
  memcpy(wavData + 28, &byteRate, 4);
  memcpy(wavData + 32, &blockAlign, 2);
  memcpy(wavData + 34, &bitsPerSample, 2);
  memcpy(wavData + 36, "data", 4);
  memcpy(wavData + 40, &dataChunkSize, 4);

  int16_t *samples = (int16_t*)(wavData + 44);
  // Hardware GAIN pin grounded (9 dB) allows restoring prior software loudness.
  const float amplitude = 14000.0f;
  const int fadeSamples = SAMPLE_RATE / 100;  // 10 ms fade at loop seams

  for (int i = 0; i < NUM_SAMPLES; i++) {
    float t = (float)i / SAMPLE_RATE;
    float phasePos = (float)i / NUM_SAMPLES;
    float freq;

    if (phasePos < 0.5f) {
      freq = 600.0f + (800.0f * (phasePos / 0.5f));
    } else {
      freq = 1400.0f - (800.0f * ((phasePos - 0.5f) / 0.5f));
    }

    float envelope = 1.0f;
    if (i < fadeSamples) {
      envelope = (float)i / fadeSamples;
    } else if (i > NUM_SAMPLES - fadeSamples) {
      envelope = (float)(NUM_SAMPLES - i) / fadeSamples;
    }

    float sample = sinf(2.0f * PI * freq * t) * envelope;
    samples[i] = (int16_t)(sample * amplitude);
  }
}

void startPlayback() {
  if (wav) {
    delete wav;
    wav = nullptr;
  }
  if (file) {
    delete file;
    file = nullptr;
  }

  file = new AudioFileSourcePROGMEM(wavData, wavSize);
  wav = new AudioGeneratorWAV();
  wav->begin(file, out);
}

void stopPlayback() {
  if (wav && wav->isRunning()) {
    wav->stop();
  }
}

void playFeedbackTone(float startFreq, float endFreq, int durationMs) {
  if (!out || sosActive) {
    return;
  }

  if (wav) {
    delete wav;
    wav = nullptr;
  }
  if (file) {
    delete file;
    file = nullptr;
  }

  int sampleCount = (SAMPLE_RATE * durationMs) / 1000;
  size_t feedbackSize = 44 + sampleCount * 2;
  uint8_t *feedbackData = (uint8_t*)malloc(feedbackSize);

  if (!feedbackData) {
    addLog("Failed to allocate RFID feedback WAV buffer");
    return;
  }

  uint32_t dataChunkSize = sampleCount * 2;
  uint32_t riffChunkSize = 36 + dataChunkSize;
  uint16_t audioFormat = 1;
  uint16_t numChannels = 1;
  uint16_t bitsPerSample = 16;
  uint32_t byteRate = SAMPLE_RATE * numChannels * bitsPerSample / 8;
  uint16_t blockAlign = numChannels * bitsPerSample / 8;

  memcpy(feedbackData + 0,  "RIFF", 4);
  memcpy(feedbackData + 4,  &riffChunkSize, 4);
  memcpy(feedbackData + 8,  "WAVE", 4);
  memcpy(feedbackData + 12, "fmt ", 4);

  uint32_t subchunk1Size = 16;
  memcpy(feedbackData + 16, &subchunk1Size, 4);
  memcpy(feedbackData + 20, &audioFormat, 2);
  memcpy(feedbackData + 22, &numChannels, 2);
  memcpy(feedbackData + 24, &SAMPLE_RATE, 4);
  memcpy(feedbackData + 28, &byteRate, 4);
  memcpy(feedbackData + 32, &blockAlign, 2);
  memcpy(feedbackData + 34, &bitsPerSample, 2);
  memcpy(feedbackData + 36, "data", 4);
  memcpy(feedbackData + 40, &dataChunkSize, 4);

  int16_t *samples = (int16_t*)(feedbackData + 44);
  float phase = 0.0f;

  for (int i = 0; i < sampleCount; i++) {
    float progress = (float)i / sampleCount;
    float freq = startFreq + ((endFreq - startFreq) * progress);
    float envelope = 1.0f;

    if (progress < 0.08f) {
      envelope = progress / 0.08f;
    } else if (progress > 0.86f) {
      envelope = (1.0f - progress) / 0.14f;
    }

    phase += 2.0f * PI * freq / SAMPLE_RATE;
    samples[i] = (int16_t)(sinf(phase) * 12000.0f * envelope);
  }

  file = new AudioFileSourcePROGMEM(feedbackData, feedbackSize);
  wav = new AudioGeneratorWAV();
  wav->begin(file, out);

  while (wav && wav->isRunning()) {
    if (!wav->loop()) {
      wav->stop();
      break;
    }
    delay(1);
  }

  delete wav;
  wav = nullptr;
  delete file;
  file = nullptr;
  free(feedbackData);
}

void playAccessGrantedSound() {
  addLog("Playing generic RFID success tone");
  playFeedbackTone(740.0f, 980.0f, 180);
}

void playAccessDeniedSound() {
  addLog("Playing generic RFID denied tone");
  playFeedbackTone(420.0f, 180.0f, 260);
}

void updatePlaybackLoop() {
  if (!sosActive) {
    return;
  }

  if (wav && wav->isRunning()) {
    if (!wav->loop()) {
      wav->stop();
    }
  } else {
    startPlayback();
  }
}

// -------------------------
// Setup
// -------------------------
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println("ESP32 SOS final WiFiManager + battery sketch starting...");

  pixel.begin();
  setSosLedOff();
  statusPixel.begin();
  setStatusLedMode(STATUS_LED_BOOT);

  loadConfig();
  setupFuelGauge();
  updateBatteryReadings();

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  stableButtonState = digitalRead(BUTTON_PIN);
  lastButtonState = stableButtonState;
  pinMode(SOLENOID_PIN, OUTPUT);
  digitalWrite(SOLENOID_PIN, LOW);
  Serial.print("Output GPIO");
  Serial.print(SOLENOID_PIN);
  Serial.print(" initialized LOW, level=");
  Serial.println(digitalRead(SOLENOID_PIN));

  setupRFID();

  buildSirenWav();

  out = new AudioOutputI2S();
  out->SetPinout(I2S_BCLK, I2S_LRC, I2S_DOUT);
  out->SetGain(0.28);

  // Button, solenoid, RFID probe, and I2S amp pins are initialized.
  setStatusLedMode(STATUS_LED_PINS_OK);

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  setupWifiDiagnostics();
  WiFi.setAutoReconnect(true);
  WiFi.persistent(true);

  if (shouldEnterSetupMode()) {
    Serial.println("Setup mode requested by button hold.");
    startConfigPortal(true, true);
    addLog("Device started (setup portal)");
  } else if (!hasSavedWifiCredentials()) {
    // First power-on / erased NVS: portal immediately, stay up until configured.
    startConfigPortal(false, true);
    addLog("Device started (first-boot portal)");
  } else if (connectSavedWifi(wifiConnectTimeoutMs)) {
    onWifiBecameReady();
    addLog("Device started");
  } else {
    startConfigPortal(false, false);
    addLog("Device started (portal after WiFi retry)");
  }
}

// -------------------------
// Main loop
// -------------------------
void loop() {
  processConfigPortal();
  if (!configPortalRunning) {
    maintainWifi();
  }
  if (logServerStarted) {
    logServer.handleClient();
  }
  updateBatteryReadings();
  updateRFIDLogging();

  if (!sosActive && WiFi.status() == WL_CONNECTED) {
    unsigned long heartbeatDelay = firstHeartbeatPending ? heartbeatRetryInterval : heartbeatInterval;
    if (lastHeartbeatMs == 0 || millis() - lastHeartbeatMs >= heartbeatDelay) {
      lastHeartbeatMs = millis();
      if (sendHeartbeatWebhook()) {
        firstHeartbeatPending = false;
        Serial.println("Heartbeat webhook sent successfully.");
        addLog("Heartbeat sent successfully");
      } else {
        Serial.println("Heartbeat webhook failed. Will retry later.");
        addLog("Heartbeat failed; retry scheduled");
      }
    }
  }

  int reading = digitalRead(BUTTON_PIN);

  if (reading != lastButtonState) {
    lastDebounceTime = millis();
  }

  if ((millis() - lastDebounceTime) > debounceDelay) {
    if (reading != stableButtonState) {
      stableButtonState = reading;

      sosActive = !sosActive;
      Serial.print("SOS toggled: ");
      Serial.println(sosActive ? "ON" : "OFF");
      addLog(String("SOS toggled: ") + (sosActive ? "ON" : "OFF"));

      if (sosActive) {
        webhookSentForCurrentAlert = false;
        webhookPermanentlyFailed = false;
        webhookRetryCount = 0;
        lastWebhookAttemptMs = 0;
        lastBlinkToggle = 0;
        ledOn = false;
        startPlayback();
      } else {
        stopPlayback();
        setSosLedOff();
        webhookSentForCurrentAlert = false;
        webhookPermanentlyFailed = false;
        webhookRetryCount = 0;
        lastWebhookAttemptMs = 0;
      }
    }
  }

  lastButtonState = reading;

  if (sosActive) {
    updateAlertBlink();
    updatePlaybackLoop();

    if (!webhookSentForCurrentAlert && !webhookPermanentlyFailed) {
      if (lastWebhookAttemptMs == 0 || millis() - lastWebhookAttemptMs >= webhookRetryInterval) {
        lastWebhookAttemptMs = millis();
        webhookRetryCount++;

        Serial.print("Webhook attempt ");
        Serial.print(webhookRetryCount);
        Serial.print(" of ");
        Serial.println(maxWebhookRetries);

        bool success = sendSOSWebhook();
        if (success) {
          webhookSentForCurrentAlert = true;
          Serial.println("SOS webhook sent successfully.");
          addLog("SOS webhook sent successfully");
        } else {
          if (webhookRetryCount >= maxWebhookRetries) {
            webhookPermanentlyFailed = true;
            Serial.println("Webhook failed maximum retry count. Local alert remains active until button press.");
            addLog("SOS webhook exhausted retries");
          } else {
            Serial.println("Webhook send failed. Will retry later.");
            addLog("SOS webhook failed; retry scheduled");
          }
        }
      }
    }
  }
}
