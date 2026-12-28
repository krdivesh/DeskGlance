#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <WiFi.h>
#include <XPT2046_Touchscreen.h>
#include <math.h>
#include <time.h>

#include "wifi_config.h"

namespace {

constexpr int kLdrPin = 34;
constexpr int kBacklightPin = 21;
constexpr int kSpeakerPin = 26;
constexpr int kTouchIrqPin = 36;
constexpr int kTouchMosiPin = 32;
constexpr int kTouchMisoPin = 39;
constexpr int kTouchClockPin = 25;
constexpr int kTouchCsPin = 33;
constexpr int kScreenWidth = 320;
constexpr int kScreenHeight = 240;
constexpr int kNavTop = 202;
constexpr int kNavWidths[] = {80, 80, 80, 80};
constexpr uint16_t kColorBackground = TFT_BLACK;
constexpr uint16_t kColorSurface = 0x1082;
constexpr uint16_t kColorHeader = 0x0841;
constexpr uint32_t kWeatherRefreshMs = 60UL * 60UL * 1000UL;
constexpr uint32_t kTouchDebounceMs = 250;
constexpr uint32_t kLdrRefreshMs = 500;
constexpr uint32_t kSettingsRefreshMs = 1000;
constexpr uint32_t kClockRefreshMs = 1000;
constexpr uint32_t kFocusRefreshMs = 1000;
constexpr uint32_t kFocusAlertDurationMs = 5000;
constexpr uint32_t kFocusChimeStepMs = 250;
constexpr uint32_t kFocusPresetDurationsMs[] = {
    5UL * 60UL * 1000UL,
    15UL * 60UL * 1000UL,
    30UL * 60UL * 1000UL,
    60UL * 60UL * 1000UL,
};
constexpr const char* kFocusPresetLabels[] = {"5 MIN", "15 MIN", "30 MIN", "1 HOUR"};
constexpr uint16_t kFocusChimeNotes[] = {784, 988, 1175, 988};
constexpr int kFocusPresetCount = 4;

enum class Page : uint8_t {
  Home,
  Weather,
  Focus,
  Settings,
};

constexpr Page kNavigationPages[] = {Page::Home, Page::Weather, Page::Focus, Page::Settings};

struct Weather {
  bool valid = false;
  float temperature = NAN;
  float feelsLike = NAN;
  int humidity = 0;
  float windSpeed = 0;
  int code = -1;
  char updatedAt[24] = "";
  char error[48] = "Waiting for Wi-Fi";
};

TFT_eSPI tft;
SPIClass touchSpi(VSPI);
XPT2046_Touchscreen touch(kTouchCsPin, kTouchIrqPin);
Weather weather;
Page currentPage = Page::Home;

bool autoDimming = true;
bool wifiWasConnected = false;
bool touchWasDown = false;
bool focusActive = false;
bool focusComplete = false;
bool focusAlertPlaying = false;
int ldrValue = 0;
int screenBrightness = 255;
uint8_t focusAlertNote = 0;
uint32_t lastTouchAt = 0;
uint32_t lastLdrAt = 0;
uint32_t lastClockAt = 0;
uint32_t lastSettingsAt = 0;
uint32_t lastFocusDrawAt = 0;
uint32_t lastWifiAttemptAt = 0;
uint32_t lastWeatherAttemptAt = 0;
uint32_t focusStartedAt = 0;
uint32_t focusDurationMs = 0;
uint32_t focusAlertStartedAt = 0;

bool intervalElapsed(uint32_t now, uint32_t& last, uint32_t interval) {
  if (now - last < interval) return false;
  last = now;
  return true;
}

void drawTemperature(char* buffer, size_t bufferSize, float value) {
  snprintf(buffer, bufferSize, "%.1f C", value);
}

bool wifiConfigured() {
  return WIFI_SSID[0] != '\0' && strcmp(WIFI_SSID, "YOUR_WIFI_NAME") != 0;
}

bool locationConfigured() {
  return WEATHER_LATITUDE != 0.0 || WEATHER_LONGITUDE != 0.0;
}

const char* weatherLocationLabel() {
  return strcmp(WEATHER_LOCATION, "Set your location") == 0 ? "LOCAL WEATHER" : WEATHER_LOCATION;
}

void drawHeader() {
  tft.fillRect(0, 0, kScreenWidth, 32, kColorHeader);
  tft.setTextColor(TFT_WHITE, kColorHeader);
  tft.drawString("DeskGlance", 8, 8, 2);

  char status[40];
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(status, sizeof(status), "WiFi %ddBm", WiFi.RSSI());
    tft.setTextColor(TFT_GREEN, kColorHeader);
  } else {
    snprintf(status, sizeof(status), "%s", wifiConfigured() ? "Connecting" : "Set WiFi");
    tft.setTextColor(TFT_YELLOW, kColorHeader);
  }
  tft.drawRightString(status, 312, 9, 2);
  tft.drawFastHLine(0, 31, kScreenWidth, TFT_DARKCYAN);
}

void drawNavigation() {
  const char* labels[] = {"HOME", "WEATHER", "FOCUS", "SETUP"};

  int x = 0;
  tft.fillRect(0, kNavTop, kScreenWidth, kScreenHeight - kNavTop, kColorSurface);
  for (int i = 0; i < 4; ++i) {
    const uint16_t color = currentPage == kNavigationPages[i] ? TFT_CYAN : TFT_DARKGREY;
    tft.fillRect(x + 2, kNavTop + 3, kNavWidths[i] - 4, 32, color);
    tft.setTextColor(color == TFT_CYAN ? TFT_BLACK : TFT_WHITE, color);
    tft.drawCentreString(labels[i], x + kNavWidths[i] / 2, kNavTop + 12, 2);
    x += kNavWidths[i];
  }
}

void drawHomeClock() {
  char timeText[8] = "--:--";
  char dateText[24] = "Waiting for time sync";
  struct tm localTime;
  if (getLocalTime(&localTime, 0)) {
    strftime(timeText, sizeof(timeText), "%H:%M", &localTime);
    strftime(dateText, sizeof(dateText), "%a, %d %b %Y", &localTime);
  }

  tft.fillRoundRect(10, 52, 300, 82, kColorSurface, 8);
  tft.setTextColor(TFT_WHITE, kColorSurface);
  tft.drawCentreString(timeText, kScreenWidth / 2, 60, 6);
  tft.setTextColor(TFT_LIGHTGREY, kColorSurface);
  tft.drawCentreString(dateText, kScreenWidth / 2, 115, 2);
}

const char* weatherDescription(int code) {
  if (code == 0) return "Clear";
  if (code == 1) return "Mostly clear";
  if (code == 2) return "Partly cloudy";
  if (code == 3) return "Overcast";
  if (code == 45 || code == 48) return "Fog";
  if (code >= 51 && code <= 57) return "Drizzle";
  if (code >= 61 && code <= 67) return "Rain";
  if (code >= 71 && code <= 77) return "Snow";
  if (code >= 80 && code <= 82) return "Rain showers";
  if (code >= 95) return "Thunderstorm";
  return "Unknown";
}

void drawHomeWeather() {
  tft.fillRoundRect(12, 137, 296, 54, kColorSurface, 8);
  tft.setTextColor(TFT_CYAN, kColorSurface);
  if (weather.valid) {
    char temperature[20];
    drawTemperature(temperature, sizeof(temperature), weather.temperature);
    tft.drawString(temperature, 28, 145, 4);
    tft.setTextColor(TFT_WHITE, kColorSurface);
    tft.drawString(weatherDescription(weather.code), 175, 147, 2);
    tft.setTextColor(TFT_LIGHTGREY, kColorSurface);
    tft.drawString(weatherLocationLabel(), 175, 170, 1);
  } else if (!locationConfigured()) {
    tft.drawCentreString("Set location in wifi_config.h", 160, 151, 2);
  } else {
    tft.drawCentreString(weather.error, 160, 151, 2);
  }
}

void drawWeatherPage() {
  tft.fillRect(0, 32, kScreenWidth, kNavTop - 32, kColorBackground);
  tft.setTextColor(TFT_CYAN, kColorBackground);
  tft.drawCentreString(weatherLocationLabel(), 160, 40, 2);

  if (!locationConfigured()) {
    tft.setTextColor(TFT_YELLOW, kColorBackground);
    tft.drawCentreString("Set latitude and longitude", 160, 92, 2);
    tft.drawCentreString("in wifi_config.h", 160, 117, 2);
    return;
  }

  if (!weather.valid) {
    tft.setTextColor(TFT_YELLOW, kColorBackground);
    tft.drawCentreString(weather.error, 160, 91, 2);
    tft.setTextColor(TFT_LIGHTGREY, kColorBackground);
    tft.drawCentreString("Open SETUP to retry", 160, 120, 2);
  } else {
    char value[32];
    tft.setTextColor(TFT_WHITE, kColorBackground);
    drawTemperature(value, sizeof(value), weather.temperature);
    tft.drawCentreString(value, 160, 66, 4);
    tft.setTextColor(TFT_CYAN, kColorBackground);
    tft.drawCentreString(weatherDescription(weather.code), 160, 105, 2);

    tft.setTextColor(TFT_WHITE, kColorBackground);
    snprintf(value, sizeof(value), "Feels %.1f C", weather.feelsLike);
    tft.drawString(value, 18, 139, 2);
    snprintf(value, sizeof(value), "Humidity %d%%", weather.humidity);
    tft.drawString(value, 170, 139, 2);
    snprintf(value, sizeof(value), "Wind %.1f km/h", weather.windSpeed);
    tft.drawString(value, 18, 170, 2);
    tft.setTextColor(TFT_LIGHTGREY, kColorBackground);
    snprintf(value, sizeof(value), "Updated %s", weather.updatedAt);
    tft.drawRightString(value, 309, 178, 1);
  }
}

void drawSettingsValues() {
  tft.fillRoundRect(12, 45, 296, 133, kColorSurface, 8);
  tft.setTextColor(TFT_WHITE, kColorSurface);
  tft.drawString("Ambient light sensor", 20, 50, 2);
  char lightText[40];
  snprintf(lightText, sizeof(lightText), "Raw ADC: %d / 4095 (not lux)", ldrValue);
  tft.setTextColor(TFT_CYAN, kColorSurface);
  tft.drawString(lightText, 20, 78, 2);

  char brightnessText[40];
  snprintf(brightnessText, sizeof(brightnessText), "Backlight: %d%%", screenBrightness * 100 / 255);
  tft.setTextColor(TFT_WHITE, kColorSurface);
  tft.drawString(brightnessText, 20, 104, 2);

  tft.fillRoundRect(20, 133, 130, 37, autoDimming ? TFT_DARKGREEN : TFT_DARKGREY, 6);
  tft.setTextColor(TFT_WHITE, autoDimming ? TFT_DARKGREEN : TFT_DARKGREY);
  tft.drawCentreString(autoDimming ? "AUTO DIM: ON" : "AUTO DIM: OFF", 85, 144, 2);

  tft.fillRoundRect(166, 133, 134, 37, TFT_DARKCYAN, 6);
  tft.setTextColor(TFT_WHITE, TFT_DARKCYAN);
  tft.drawCentreString("REFRESH WEATHER", 233, 144, 1);
}

void drawFocusPage() {
  tft.fillRect(0, 32, kScreenWidth, kNavTop - 32, kColorBackground);
  tft.setTextColor(TFT_CYAN, kColorBackground);
  tft.drawCentreString("FOCUS TIMER", 160, 36, 2);

  constexpr int centerX = 160;
  constexpr int centerY = 98;
  constexpr int outerRadius = 54;
  constexpr int innerRadius = 46;
  tft.drawSmoothArc(centerX, centerY, outerRadius, innerRadius, 0, 360,
                    kColorSurface, kColorBackground);

  uint32_t elapsedMs = 0;
  if (focusActive) {
    elapsedMs = millis() - focusStartedAt;
    if (elapsedMs > focusDurationMs) elapsedMs = focusDurationMs;
  } else if (focusComplete) {
    elapsedMs = focusDurationMs;
  }

  if (focusDurationMs > 0) {
    const uint32_t progressDegrees = elapsedMs * 360UL / focusDurationMs;
    if (progressDegrees >= 360) {
      tft.drawSmoothArc(centerX, centerY, outerRadius, innerRadius, 0, 360,
                        TFT_CYAN, kColorSurface);
    } else if (progressDegrees > 0) {
      const uint32_t endAngle = (180UL + progressDegrees) % 360UL;
      tft.drawSmoothArc(centerX, centerY, outerRadius, innerRadius, 180, endAngle,
                        TFT_CYAN, kColorSurface, true);
    }
  }

  char timeText[8] = "--:--";
  if (focusDurationMs > 0) {
    const uint32_t remainingMs = focusDurationMs - elapsedMs;
    const uint32_t remainingSeconds = (remainingMs + 999UL) / 1000UL;
    snprintf(timeText, sizeof(timeText), "%02lu:%02lu",
             static_cast<unsigned long>(remainingSeconds / 60UL),
             static_cast<unsigned long>(remainingSeconds % 60UL));
  }
  tft.setTextColor(TFT_WHITE, kColorBackground);
  tft.drawCentreString(timeText, centerX, 80, 4);

  tft.setTextColor(focusComplete ? TFT_GREEN : TFT_LIGHTGREY, kColorBackground);
  tft.drawCentreString(focusComplete ? "COMPLETE" : (focusActive ? "REMAINING" : "TAP TO START"),
                       centerX, 116, 1);

  for (int i = 0; i < kFocusPresetCount; ++i) {
    const int buttonX = 4 + i * 78;
    const uint16_t buttonColor =
        (focusActive || focusComplete) && focusDurationMs == kFocusPresetDurationsMs[i]
            ? TFT_DARKGREEN
            : TFT_DARKCYAN;
    tft.fillRoundRect(buttonX, 164, 72, 32, buttonColor, 6);
    tft.setTextColor(TFT_WHITE, buttonColor);
    tft.drawCentreString(kFocusPresetLabels[i], buttonX + 36, 172, 2);
  }
}

void drawPage() {
  tft.fillScreen(kColorBackground);
  drawHeader();

  if (currentPage == Page::Home) {
    drawHomeClock();
    drawHomeWeather();
  } else if (currentPage == Page::Weather) {
    drawWeatherPage();
  } else if (currentPage == Page::Focus) {
    drawFocusPage();
  } else {
    drawSettingsValues();
  }
  drawNavigation();
}

void updateFocusTimer() {
  if (!focusActive) return;

  const uint32_t now = millis();
  if (now - focusStartedAt >= focusDurationMs) {
    focusActive = false;
    focusComplete = true;
    focusAlertPlaying = true;
    focusAlertStartedAt = now;
    focusAlertNote = 0;
    tone(kSpeakerPin, kFocusChimeNotes[focusAlertNote], kFocusAlertDurationMs);
    if (currentPage == Page::Focus) drawFocusPage();
    return;
  }

  if (currentPage == Page::Focus && intervalElapsed(now, lastFocusDrawAt, kFocusRefreshMs)) {
    drawFocusPage();
  }
}

void updateFocusAlert() {
  if (!focusAlertPlaying) return;

  const uint32_t now = millis();
  const uint32_t elapsedMs = now - focusAlertStartedAt;
  if (elapsedMs >= kFocusAlertDurationMs) {
    noTone(kSpeakerPin);
    focusAlertPlaying = false;
    return;
  }

  const uint8_t noteIndex =
      static_cast<uint8_t>((elapsedMs / kFocusChimeStepMs) % kFocusPresetCount);
  if (noteIndex == focusAlertNote) return;

  focusAlertNote = noteIndex;
  tone(kSpeakerPin, kFocusChimeNotes[focusAlertNote], kFocusAlertDurationMs - elapsedMs);
}

bool fetchWeather() {
  if (WiFi.status() != WL_CONNECTED) {
    snprintf(weather.error, sizeof(weather.error), "Waiting for Wi-Fi");
    weather.valid = false;
    return false;
  }
  if (!locationConfigured()) {
    snprintf(weather.error, sizeof(weather.error), "Set location in config");
    weather.valid = false;
    return false;
  }

  String url = "http://api.open-meteo.com/v1/forecast?latitude=";
  url += String(WEATHER_LATITUDE, 4);
  url += "&longitude=";
  url += String(WEATHER_LONGITUDE, 4);
  url += "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m&timezone=auto";

  WiFiClient client;
  HTTPClient http;
  http.setTimeout(8000);
  if (!http.begin(client, url)) {
    snprintf(weather.error, sizeof(weather.error), "Could not start weather request");
    weather.valid = false;
    return false;
  }

  const int responseCode = http.GET();
  if (responseCode != HTTP_CODE_OK) {
    snprintf(weather.error, sizeof(weather.error), "Weather HTTP %d", responseCode);
    http.end();
    weather.valid = false;
    return false;
  }

  const String responseBody = http.getString();
  http.end();
  StaticJsonDocument<4096> document;
  const DeserializationError parseError = deserializeJson(document, responseBody);
  if (parseError) {
    Serial.printf("Weather JSON parse failed: %s (%u bytes)\n",
                  parseError.c_str(), static_cast<unsigned>(responseBody.length()));
    snprintf(weather.error, sizeof(weather.error), "JSON: %s", parseError.c_str());
    weather.valid = false;
    return false;
  }

  JsonObject current = document["current"];
  if (current.isNull()) {
    snprintf(weather.error, sizeof(weather.error), "No current weather in reply");
    weather.valid = false;
    return false;
  }

  weather.temperature = current["temperature_2m"] | NAN;
  weather.feelsLike = current["apparent_temperature"] | NAN;
  weather.humidity = current["relative_humidity_2m"] | 0;
  weather.windSpeed = current["wind_speed_10m"] | 0.0f;
  weather.code = current["weather_code"] | -1;
  const char* timestamp = current["time"] | "";
  snprintf(weather.updatedAt, sizeof(weather.updatedAt), "%s", timestamp);
  weather.valid = !isnan(weather.temperature);
  snprintf(weather.error, sizeof(weather.error), "%s", weather.valid ? "" : "Weather values unavailable");
  if (weather.valid) {
    Serial.printf("Weather updated: %.1f C, code %d\n", weather.temperature, weather.code);
  }
  return weather.valid;
}

void startWifi() {
  if (!wifiConfigured()) return;
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  lastWifiAttemptAt = millis();
}

void maintainWifi() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !wifiWasConnected) {
    wifiWasConnected = true;
    Serial.printf("Wi-Fi connected; signal %d dBm\n", WiFi.RSSI());
    configTzTime(TIME_ZONE, "pool.ntp.org", "time.google.com");
    lastWeatherAttemptAt = 0;
    drawPage();
  } else if (!connected && wifiWasConnected) {
    wifiWasConnected = false;
    weather.valid = false;
    snprintf(weather.error, sizeof(weather.error), "Waiting for Wi-Fi");
    drawPage();
  }

  if (!connected && wifiConfigured() && millis() - lastWifiAttemptAt >= 15000) {
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    lastWifiAttemptAt = millis();
  }
}

void updateLightSensor() {
  const uint32_t now = millis();
  if (!intervalElapsed(now, lastLdrAt, kLdrRefreshMs)) return;
  ldrValue = analogRead(kLdrPin);

  if (autoDimming) {
    const int nextBrightness = constrain(map(ldrValue, 0, 4095, 255, 45), 45, 255);
    if (abs(nextBrightness - screenBrightness) >= 4) {
      screenBrightness = nextBrightness;
      analogWrite(kBacklightPin, screenBrightness);
    }
  }

  if (currentPage == Page::Settings &&
      intervalElapsed(now, lastSettingsAt, kSettingsRefreshMs)) {
    drawSettingsValues();
  }
}

void updateWeather() {
  if (WiFi.status() != WL_CONNECTED || !locationConfigured()) return;
  const uint32_t now = millis();
  if (lastWeatherAttemptAt != 0 && now - lastWeatherAttemptAt < kWeatherRefreshMs) return;
  lastWeatherAttemptAt = now;
  fetchWeather();
  drawPage();
}

void handleTouch() {
  const bool down = touch.touched();
  if (!down) {
    touchWasDown = false;
    return;
  }

  const uint32_t now = millis();
  if (touchWasDown || !intervalElapsed(now, lastTouchAt, kTouchDebounceMs)) return;
  touchWasDown = true;

  const TS_Point point = touch.getPoint();
  const int x = constrain(map(point.x, 200, 3800, 0, kScreenWidth - 1), 0, kScreenWidth - 1);
  const int y = constrain(map(point.y, 200, 3800, 0, kScreenHeight - 1), 0, kScreenHeight - 1);
  Serial.printf("Touch raw %d,%d -> screen %d,%d\n", point.x, point.y, x, y);

  if (y >= kNavTop) {
    int boundary = 0;
    for (int i = 0; i < 4; ++i) {
      boundary += kNavWidths[i];
      if (x < boundary) {
        currentPage = kNavigationPages[i];
        break;
      }
    }
    drawPage();
    return;
  }

  if (currentPage == Page::Focus && y >= 164 && y < kNavTop) {
    const int presetIndex = min(x / 80, kFocusPresetCount - 1);
    if (focusAlertPlaying) {
      noTone(kSpeakerPin);
      focusAlertPlaying = false;
    }
    focusDurationMs = kFocusPresetDurationsMs[presetIndex];
    focusStartedAt = now;
    lastFocusDrawAt = now;
    focusActive = true;
    focusComplete = false;
    drawFocusPage();
    return;
  }

  if (currentPage == Page::Settings && y >= 125 && y <= 178) {
    if (x < 160) {
      autoDimming = !autoDimming;
    } else {
      lastWeatherAttemptAt = 0;
      updateWeather();
    }
    drawPage();
  }
}

}  // namespace

void setup() {
  Serial.begin(115200);
  pinMode(kLdrPin, INPUT);
  pinMode(kBacklightPin, OUTPUT);
  pinMode(kSpeakerPin, OUTPUT);
  analogSetAttenuation(ADC_11db);
  analogWrite(kBacklightPin, 255);

  tft.init();
  tft.invertDisplay(true);
  tft.setRotation(1);
  tft.setTextWrap(false);

  touchSpi.begin(kTouchClockPin, kTouchMisoPin, kTouchMosiPin, kTouchCsPin);
  touch.begin(touchSpi);
  touch.setRotation(1);

  startWifi();
  drawPage();
}

void loop() {
  maintainWifi();
  updateLightSensor();
  updateWeather();
  handleTouch();
  updateFocusTimer();
  updateFocusAlert();

  const uint32_t now = millis();
  if (currentPage == Page::Home && intervalElapsed(now, lastClockAt, kClockRefreshMs)) {
    drawHomeClock();
  }
}
