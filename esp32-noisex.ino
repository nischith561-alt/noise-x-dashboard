#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <LittleFS.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <TinyGPSPlus.h>

// Install TinyGPSPlus, Adafruit GFX, and Adafruit SSD1306 from Arduino Library Manager.
// Upload data/index.html to the ESP32 LittleFS partition before running the sketch.
const char *WIFI_SSID = "YOUR_WIFI_NAME";
const char *WIFI_PASSWORD = "YOUR_WIFI_PASSWORD";
const char *SERVER_URL = "http://YOUR_PC_IP:8080/api/device/reading";
const char *DEVICE_TOKEN = "PASTE_TOKEN_FROM_.noisex-device-token";
const char *DEVICE_ID = "NoiseX-ESP32";

WebServer dashboard(80);
bool hasLatestReading = false;
String latestReadingTimestamp;
uint32_t latestSampleId = 0;
unsigned long latestSampleUptime = 0;
bool latestGpsAvailable = false;
float latestLatitude = 0;
float latestLongitude = 0;
String latestGpsTimestamp;

const int OLED_SDA_PIN = 21;
const int OLED_SCL_PIN = 22;
// NEO-6M TX -> ESP32 GPIO 16 (RX2); NEO-6M RX -> GPIO 17 (TX2, optional).
const int GPS_RX_PIN = 16;
const int GPS_TX_PIN = 17;
const uint32_t GPS_BAUD_RATE = 9600;
HardwareSerial gpsSerial(2);
TinyGPSPlus gps;

// Change to 0x3D if that is the address printed for your display.
const uint8_t OLED_ADDRESS = 0x3C;
Adafruit_SSD1306 display(128, 64, &Wire, -1);
bool oledReady = false;
String displayStatus = "STARTING";

// Connect MAX4466 OUT to GPIO 34; power from 3.3V and connect common ground.
// Keep the microphone output at or below 3.3V. The result is relative, not SPL.
const int SOUND_PIN = 34;
const int SAMPLE_COUNT = 1024;
const float RMS_NOISE_FLOOR_COUNTS = 8.0f;
const float RMS_FULL_SCALE_COUNTS = 1200.0f;
const unsigned long SEND_INTERVAL_MS = 5000;
unsigned long lastSendAt = 0;
float currentRelativeLoudness = NAN;
float currentRmsCounts = NAN;

void drawLogoSplash() {
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  const int waveX[] = {4, 14, 23, 30, 35, 41, 49, 58, 66, 74, 83, 91, 100, 109, 118, 124};
  const int waveY[] = {15, 15, 15, 8, 21, 10, 15, 15, 15, 20, 9, 15, 12, 15, 15, 15};
  for (size_t i = 1; i < sizeof(waveX) / sizeof(waveX[0]); i++) {
    display.drawLine(waveX[i - 1], waveY[i - 1], waveX[i], waveY[i], SSD1306_WHITE);
  }

  display.setTextSize(2);
  display.setCursor(17, 31);
  display.print("NOISE");
  display.setCursor(91, 31);
  display.print("X");
  display.drawLine(12, 56, 116, 56, SSD1306_WHITE);
  display.display();
}

void updateOled() {
  if (!oledReady) return;

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(0, 0);
  display.print("NOISE X");
  display.setCursor(78, 0);
  display.print(WiFi.status() == WL_CONNECTED ? "WIFI OK" : "WIFI OFF");
  display.drawLine(0, 11, 127, 11, SSD1306_WHITE);

  display.setCursor(0, 15);
  display.print("REL LOUDNESS");
  display.setTextSize(3);
  display.setCursor(0, 27);
  if (isfinite(currentRelativeLoudness)) {
    display.print(currentRelativeLoudness, 1);
  } else {
    display.print("--.-");
  }
  display.setTextSize(1);
  display.setCursor(91, 40);
  display.print("/100");
  display.setCursor(0, 56);
  display.print(displayStatus);
  display.display();
}

void initOled() {
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN);
  oledReady = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS);
  if (!oledReady) {
    Serial.println("SSD1306 OLED not found; continuing without display.");
    return;
  }
  drawLogoSplash();
  delay(1000);
  updateOled();
}

float readRelativeLoudness() {
  double mean = 0;
  double sumSquares = 0;

  for (int i = 0; i < SAMPLE_COUNT; i++) {
    const double sample = analogRead(SOUND_PIN);
    const double delta = sample - mean;
    mean += delta / (i + 1);
    sumSquares += delta * (sample - mean);
    delayMicroseconds(250);
  }

  const double rms = sqrt(sumSquares / SAMPLE_COUNT);
  currentRmsCounts = (float)rms;
  const float signalRms = max(0.0f, (float)rms - RMS_NOISE_FLOOR_COUNTS);
  const float scale = RMS_FULL_SCALE_COUNTS - RMS_NOISE_FLOOR_COUNTS;
  return constrain(signalRms * 100.0f / scale, 0.0f, 100.0f);
}

void initGps() {
  gpsSerial.begin(GPS_BAUD_RATE, SERIAL_8N1, GPS_RX_PIN, GPS_TX_PIN);
  Serial.println("NEO-6M GPS started on UART2 (RX 16, TX 17).");
}

void updateGps() {
  while (gpsSerial.available() > 0) {
    gps.encode(gpsSerial.read());
  }
}

bool readDeviceGps(float &latitude, float &longitude) {
  if (!gps.location.isValid() || gps.location.age() > 10000) return false;
  latitude = (float)gps.location.lat();
  longitude = (float)gps.location.lng();
  return true;
}

String currentUtcTimestamp() {
  const time_t now = time(nullptr);
  if (now < 1700000000) return "";

  struct tm utcTime;
  if (gmtime_r(&now, &utcTime) == nullptr) return "";
  char timestamp[25];
  if (strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utcTime) == 0) return "";
  return String(timestamp);
}

void handleDashboard() {
  File file = LittleFS.open("/index.html", "r");
  if (!file) {
    dashboard.send(500, "text/plain", "Dashboard file missing. Upload data/index.html to LittleFS.");
    return;
  }
  dashboard.streamFile(file, "text/html; charset=utf-8");
  file.close();
}

void handleApiStatus() {
  String json = "{\"deviceSignal\":";
  if (hasLatestReading) {
    json += "{\"relativeLevel\":";
    json += String(currentRelativeLoudness, 1);
    json += ",\"deviceId\":\"";
    json += DEVICE_ID;
    json += "\",\"timestamp\":";
    if (latestReadingTimestamp.length()) {
      json += "\"";
      json += latestReadingTimestamp;
      json += "\"";
    } else {
      json += "null";
    }
    json += "}";
  } else {
    json += "null";
  }

  json += ",\"lastDeviceSeenAt\":";
  if (hasLatestReading && latestReadingTimestamp.length()) {
    json += "\"";
    json += latestReadingTimestamp;
    json += "\"";
  } else {
    json += "null";
  }
  json += ",\"sampleId\":";
  if (hasLatestReading) {
    json += String(latestSampleId);
  } else {
    json += "null";
  }
  json += ",\"sampleAgeMs\":";
  if (hasLatestReading) {
    json += String(millis() - latestSampleUptime);
  } else {
    json += "null";
  }
  json += ",\"deviceGps\":";
  if (latestGpsAvailable) {
    json += "{\"latitude\":";
    json += String(latestLatitude, 6);
    json += ",\"longitude\":";
    json += String(latestLongitude, 6);
    json += ",\"label\":\"";
    json += DEVICE_ID;
    json += " GPS\",\"timestamp\":";
    if (latestGpsTimestamp.length()) {
      json += "\"";
      json += latestGpsTimestamp;
      json += "\"";
    } else {
      json += "null";
    }
    json += "}";
  } else {
    json += "null";
  }
  json += "}";

  dashboard.sendHeader("Cache-Control", "no-store");
  dashboard.send(200, "application/json", json);
}

void startDashboardServer() {
  if (!LittleFS.begin(false)) {
    Serial.println("LittleFS mount failed; upload the dashboard file system image.");
  } else if (!LittleFS.exists("/index.html")) {
    Serial.println("Dashboard file missing from LittleFS; upload data/index.html.");
  }

  dashboard.on("/", HTTP_GET, handleDashboard);
  dashboard.on("/index.html", HTTP_GET, handleDashboard);
  dashboard.on("/api/status", HTTP_GET, handleApiStatus);
  dashboard.onNotFound([]() {
    dashboard.send(404, "text/plain", "Not found");
  });
  dashboard.begin();
  Serial.println("Noise X dashboard server started on port 80.");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Open http://");
    Serial.print(WiFi.localIP());
    Serial.println("/");
  }
}

void forwardReadingToComputer(float relativeLevel, bool hasGpsFix, float latitude, float longitude) {
  if (strcmp(DEVICE_TOKEN, "PASTE_TOKEN_FROM_.noisex-device-token") == 0) {
    Serial.println("Set DEVICE_TOKEN to enable uploads to the PC server.");
    return;
  }

  String body = "{\"deviceId\":\"";
  body += DEVICE_ID;
  body += "\",\"relativeLevel\":";
  body += String(relativeLevel, 1);
  if (hasGpsFix) {
    body += ",\"latitude\":";
    body += String(latitude, 6);
    body += ",\"longitude\":";
    body += String(longitude, 6);
  }
  body += "}";

  HTTPClient http;
  http.setTimeout(3000);
  Serial.print("Posting to PC endpoint: ");
  Serial.println(SERVER_URL);
  if (!http.begin(SERVER_URL)) {
    Serial.println("Could not start the PC server request.");
    return;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("Authorization", String("Bearer ") + DEVICE_TOKEN);
  const int status = http.POST(body);
  if (status > 0) {
    Serial.print("PC server response: HTTP ");
    Serial.println(status);
    if (status >= 400) {
      Serial.print("PC server error: ");
      Serial.println(http.getString());
    }
  } else {
    Serial.print("PC server upload failed: ");
    Serial.println(http.errorToString(status));
  }
  http.end();
}

const char *wifiStatusName(wl_status_t status) {
  switch (status) {
    case WL_CONNECTED: return "connected";
    case WL_NO_SSID_AVAIL: return "SSID not found";
    case WL_CONNECT_FAILED: return "connection failed; check password";
    case WL_CONNECTION_LOST: return "connection lost";
    case WL_DISCONNECTED: return "disconnected";
    default: return "still connecting";
  }
}

void connectWifi() {
  if (strcmp(WIFI_SSID, "YOUR_WIFI_NAME") == 0 ||
      strcmp(WIFI_PASSWORD, "YOUR_WIFI_PASSWORD") == 0) {
    Serial.println("Wi-Fi credentials are placeholders. Set WIFI_SSID and WIFI_PASSWORD in the sketch.");
    displayStatus = "SET WIFI DETAILS";
    updateOled();
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Connecting to Wi-Fi");

  unsigned long startedAt = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - startedAt < 20000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("Wi-Fi connected. ESP32 address: ");
    Serial.println(WiFi.localIP());
    displayStatus = "WIFI CONNECTED";
    configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  } else {
    Serial.print("Wi-Fi connection timed out; status: ");
    Serial.println(wifiStatusName(WiFi.status()));
    Serial.println("Check the Wi-Fi name/password and use a 2.4 GHz network.");
    displayStatus = "WIFI OFFLINE";
  }
  updateOled();
}

void sendReading(float relativeLoudness) {
  currentRelativeLoudness = relativeLoudness;
  latestReadingTimestamp = currentUtcTimestamp();
  hasLatestReading = true;
  latestSampleId++;
  latestSampleUptime = millis();
  float latitude = 0;
  float longitude = 0;
  latestGpsAvailable = readDeviceGps(latitude, longitude) &&
      isfinite(latitude) && latitude >= -90 && latitude <= 90 &&
      isfinite(longitude) && longitude >= -180 && longitude <= 180;
  if (latestGpsAvailable) {
    latestLatitude = latitude;
    latestLongitude = longitude;
    latestGpsTimestamp = latestReadingTimestamp;
    Serial.println("Current ESP32 GPS fix saved with reading.");
  } else {
    latestGpsTimestamp = "";
    Serial.println("NEO-6M has no fresh fix; reading saved without coordinates.");
  }
  displayStatus = latestGpsAvailable ? "LIVE GPS" : "LIVE NO GPS";
  Serial.print("Microphone RMS: ");
  Serial.print(currentRmsCounts, 1);
  Serial.println(" ADC counts");
  Serial.print("Relative loudness index: ");
  Serial.println(relativeLoudness, 1);
  forwardReadingToComputer(relativeLoudness, latestGpsAvailable, latitude, longitude);
  updateOled();
}

void setup() {
  Serial.begin(115200);
  initGps();
  analogReadResolution(12);
  analogSetPinAttenuation(SOUND_PIN, ADC_11db);
  initOled();
  connectWifi();
  startDashboardServer();
}

void loop() {
  dashboard.handleClient();
  updateGps();
  if (millis() - lastSendAt < SEND_INTERVAL_MS) {
    delay(50);
    return;
  }
  lastSendAt = millis();

  if (WiFi.status() != WL_CONNECTED) {
    WiFi.reconnect();
    Serial.println("Reconnecting to Wi-Fi...");
    return;
  }

  currentRelativeLoudness = readRelativeLoudness();
  if (!isfinite(currentRelativeLoudness) || currentRelativeLoudness < 0 || currentRelativeLoudness > 100) {
    Serial.println("No valid relative-loudness sample; sample not sent.");
    displayStatus = "SENSOR ERROR";
    updateOled();
    return;
  }

  sendReading(currentRelativeLoudness);
}
