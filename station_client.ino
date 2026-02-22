// Client code for Inkplate 4TEMPERA.

#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFi.h>

#include "esp_wifi.h"
#include "esp_sleep.h"
#include "Inkplate.h"

#include "config.h"

// Hide certain debug printouts unless DEBUG_MSGS is enabled
// #define DEBUG_MSGS

// Buffer sizes - adjust if needed
#define MAX_URL_LEN     255
#define MAX_PATH_LEN    128
#define MIN_FREE_HEAP   8192    // Minimum heap before warning

Inkplate display(INKPLATE_1BIT);
IPAddress ip;

struct TouchRegion {
  int16_t x0, y0, x1, y1;
  char    url[MAX_PATH_LEN];
};

constexpr size_t MAX_AREAS = 12;
TouchRegion regions[MAX_AREAS];
size_t      regionCount = 0;

// Singletons to avoid heap churn
static WiFiClient   wifiClient;
static HTTPClient   http;
static StaticJsonDocument<8192> doc;
static char currentPath[MAX_PATH_LEN] = "/";
static char lastHttpUrl[MAX_URL_LEN] = "";
static bool firstRefresh = true;

constexpr gpio_num_t TOUCH_INT = GPIO_NUM_36;
constexpr uint8_t WAKED_UP_BY_TOUCH = 1;
constexpr uint8_t WAKED_UP_BY_TIMER = 2;

#define DEBUG_MSGS

#ifdef DEBUG_MSGS
  #define PRINT_HEAP_INFO(context) printHeapInfo(context)
  #define DEBUG_PRINTLN(x) Serial.println(x)
  #define DEBUG_PRINTF(x, ...) Serial.printf(x, ##__VA_ARGS__)

  void printHeapInfo(const char* context) {
    uint32_t freeHeap = ESP.getFreeHeap();
    uint32_t minFreeHeap = ESP.getMinFreeHeap();
    uint32_t maxAlloc = ESP.getMaxAllocHeap();

    Serial.printf("[%s] Free: %u, Min: %u, MaxAlloc: %u\n",
                  context, freeHeap, minFreeHeap, maxAlloc);

    if (freeHeap < MIN_FREE_HEAP) {
      Serial.printf("WARNING: Low heap! (%u < %u)\n", freeHeap, MIN_FREE_HEAP);
    }
  }
#else
  #define PRINT_HEAP_INFO(context) ((void)0)
  #define DEBUG_PRINTLN(x) ((void)0)
  #define DEBUG_PRINTF(x, ...) ((void)0)
#endif

bool safeStrCopy(char* dest, const char* src, size_t destSize) {
  if (!dest || !src || destSize == 0) return false;

  size_t len = strlen(src);
  if (len >= destSize) {
    DEBUG_PRINTF("String truncation: %s (len=%u, max=%u)\n", src, len, destSize-1);
    len = destSize - 1;
  }

  strncpy(dest, src, len);
  dest[len] = '\0';
  return true;
}

void wifiStop() {
  DEBUG_PRINTLN("Disconnecting from Wi‑Fi ... ");

  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  esp_wifi_stop();
  esp_wifi_deinit();
}

// ───────────────────────────────────────────
void wifiConnect()
{
  if (WiFi.status() == WL_CONNECTED) return;

  WiFi.persistent(false); // Don't write credentials to NVS flash on every connect
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  DEBUG_PRINTLN("Connecting to Wi‑Fi");

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    DEBUG_PRINTF(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    DEBUG_PRINTF("\nIP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    DEBUG_PRINTLN("\nWiFi connection failed!");
  }
}

// ───────────────────────────────────────────
bool loadPage(const char* path, char* picturePathOut, size_t picturePathSize, uint32_t* refreshIntervalOut)
{
  PRINT_HEAP_INFO("loadPage start");

  // Build URL
  char url[MAX_URL_LEN];
  int written = snprintf(url, sizeof(url), "http://%s:%s%s", ip.toString().c_str(), PORT, path);
  if (written >= sizeof(url)) {
    DEBUG_PRINTLN("URL too long!");
    return false;
  }

  DEBUG_PRINTF("GET %s\n", url);

  // Only reconnect if URL changed significantly (optimization)
  bool needReconnect = (strcmp(lastHttpUrl, url) != 0);

  if (needReconnect) {
    http.end();  // Clean up previous connection
    delay(10);   // Small delay for cleanup

    if (!http.begin(wifiClient, url)) {
      DEBUG_PRINTLN("HTTPClient.begin() failed");
      return false;
    }

    safeStrCopy(lastHttpUrl, url, sizeof(lastHttpUrl));
  }

  // Set timeouts to prevent hanging
  http.setTimeout(10000);  // 10 second timeout

  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  int code = http.GET();

  if (code != HTTP_CODE_OK) {
    DEBUG_PRINTF("HTTP %d while loading %s\n", code, url);
    return false;
  }

  // Check content length before parsing
  int contentLength = http.getSize();
  if (contentLength > 7000) {  // Leave buffer room
    DEBUG_PRINTF("JSON too large: %d bytes (max ~7000)\n", contentLength);
    return false;
  }

  PRINT_HEAP_INFO("before JSON parse");

  doc.clear();
  DeserializationError err = deserializeJson(doc, http.getStream());
  if (err) {
    DEBUG_PRINTF("JSON error: %s\n", err.c_str());
    return false;
  }

  PRINT_HEAP_INFO("after JSON parse");

  // Extract picture path
  if (!doc.containsKey("picture")) {
    DEBUG_PRINTLN("JSON missing 'picture' key");
    return false;
  }

  const char* picPath = doc["picture"];
  if (!picPath || !safeStrCopy(picturePathOut, picPath, picturePathSize)) {
    DEBUG_PRINTLN("Failed to copy picture path");
    return false;
  }

  // Extract refresh interval
  if (doc.containsKey("refresh_every")) {
    *refreshIntervalOut = doc["refresh_every"].as<uint32_t>();
    DEBUG_PRINTF("Refresh interval: %u ms\n", *refreshIntervalOut);
  } else {
    *refreshIntervalOut = 30000; // Default to 30 seconds
    DEBUG_PRINTLN("No refresh_every found, using default 30000ms");
  }

  // Parse touch regions
  regionCount = 0;
  if (doc["touch"].is<JsonArray>()) {
    JsonArray touchArray = doc["touch"];

    for (JsonObject obj : touchArray) {
      if (regionCount >= MAX_AREAS) {
        DEBUG_PRINTLN("Too many touch regions, truncating");
        break;
      }

      JsonArray beginArray = obj["begin"];
      JsonArray endArray = obj["end"];
      const char* regionUrl = obj["url"];

      if (beginArray.size() == 2 && endArray.size() == 2 && regionUrl) {
        regions[regionCount].x0 = beginArray[0].as<int16_t>();
        regions[regionCount].y0 = beginArray[1].as<int16_t>();
        regions[regionCount].x1 = endArray[0].as<int16_t>();
        regions[regionCount].y1 = endArray[1].as<int16_t>();

        if (safeStrCopy(regions[regionCount].url, regionUrl, sizeof(regions[regionCount].url))) {
          DEBUG_PRINTF("  * Region %u: (%d,%d)–(%d,%d) → %s\n", regionCount,
                       regions[regionCount].x0, regions[regionCount].y0,
                       regions[regionCount].x1, regions[regionCount].y1,
                       regions[regionCount].url);
          regionCount++;
        } else {
          DEBUG_PRINTF("Skipping region %u: URL too long\n", regionCount);
        }
      } else {
        DEBUG_PRINTF("Skipping malformed region %u\n", regionCount);
      }
    }
  }

  // PRINT_HEAP_INFO("loadPage end");
  return true;
}

// ───────────────────────────────────────────
void drawPicture(const char* picPath)
{
  PRINT_HEAP_INFO("drawPicture start");

  display.setTextSize(4);
  display.fillRect(175, 275, 250, 50, 0);
  display.setCursor(185, 285);
  display.print("Loading...");
  display.partialUpdate();

  char fullUrl[MAX_URL_LEN];
  int written = snprintf(fullUrl, sizeof(fullUrl), "http://%s:%s%s", ip.toString().c_str(), PORT, picPath);
  if (written >= sizeof(fullUrl)) {
    DEBUG_PRINTLN("Image URL too long!");
    return;
  }

  DEBUG_PRINTF("Drawing %s\n", fullUrl);

  // The drawImage call can use significant heap for image processing
  bool success = display.drawImage(fullUrl, Image::Format::PNG, 0, 0, true, false);
  if (!success) {
    DEBUG_PRINTLN("Failed to draw image");
    return;
  }

  display.wakePeripheral(INKPLATE_FUEL_GAUGE);
  display.setTextSize(2);
  display.setCursor(425, 0);
  display.printf("Battery: %d%% \n", display.battery.soc());
  display.setCursor(425, 15);
  display.printf("Power: %d mAh \n", display.battery.power());
  display.sleepPeripheral(INKPLATE_FUEL_GAUGE);

  if (firstRefresh) {
    display.display();
    firstRefresh = false;
  } else {
    display.partialUpdate(false, true); // Don't wait for completion to save time
  }

  PRINT_HEAP_INFO("drawPicture end");
}

uint8_t sleepFor(uint32_t ms) {
  const uint32_t FRONTLIGHT_TIMEOUT = 10000; // 10 seconds

  esp_sleep_enable_ext0_wakeup(TOUCH_INT, 0);

  if (ms <= FRONTLIGHT_TIMEOUT) {
    // Short sleep - just sleep for the full duration
    esp_sleep_enable_timer_wakeup(ms * 1000);
    esp_light_sleep_start();
  } else {
    // First sleep: up to frontlight timeout
    esp_sleep_enable_timer_wakeup(FRONTLIGHT_TIMEOUT * 1000);
    esp_light_sleep_start();

    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();

    if (cause == ESP_SLEEP_WAKEUP_TIMER) {
      // Timer expired - disable frontlight
      DEBUG_PRINTLN("Disabling frontlight after 10 seconds");
      display.frontlight(false);

      // Sleep for remaining time
      uint32_t remainingTime = ms - FRONTLIGHT_TIMEOUT;
      esp_sleep_enable_timer_wakeup(remainingTime * 1000);
      esp_light_sleep_start();
    }
    // If woken by touch, frontlight stays on
  }

  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0) {
    return WAKED_UP_BY_TOUCH;
  } else {
    return WAKED_UP_BY_TIMER;
  }
}

// ───────────────────────────────────────────
void setup()
{
  #ifdef DEBUG_MSGS
    Serial.begin(115200);
  #endif

  // Reduce CPU frequency for power savings (default is usually 240MHz)
  setCpuFrequencyMhz(240); // This alone can save 30-50% power

  PRINT_HEAP_INFO("setup start");

  display.begin();
  display.tsInit(true);

  display.clearDisplay(); // Clear frame buffer of display
  display.display();      // Put clear image on display

  display.setFullUpdateThreshold(20); // Full eInk update every 20 frames

  wifiConnect();

  if (WiFi.status() != WL_CONNECTED) {
    DEBUG_PRINTLN("Cannot continue without WiFi");
    while(1) delay(1000);  // Halt execution
  }

  if (!MDNS.begin("station_client")) {
    DEBUG_PRINTLN("MDNS initialization failed");
    while(1) delay(1000);
  }

  ip = MDNS.queryHost(HOSTNAME); // Resolve the hostname to an IP address
  DEBUG_PRINTF("Pi resolves to %s\n", ip.toString().c_str());

  // Initialize the fuel gauge
  display.wakePeripheral(INKPLATE_FUEL_GAUGE);

  if (display.battery.begin()) {
    display.battery.setCapacity(1200);  // Set to your battery's mAh rating
  } else {
    DEBUG_PRINTLN("BQ27441 initialization failed! \n");
  }

  display.sleepPeripheral(INKPLATE_FUEL_GAUGE);

  PRINT_HEAP_INFO("setup end");
}

// ───────────────────────────────────────────
void loop()
{
  PRINT_HEAP_INFO("loop start");

  char picturePath[MAX_PATH_LEN];
  uint32_t refreshInterval = 30000; // Default 30 seconds

  wifiConnect();
  display.einkOn();

  if (!loadPage(currentPath, picturePath, sizeof(picturePath), &refreshInterval)) {
    DEBUG_PRINTLN("Failed to load page, retrying in 2 seconds...");
    delay(2000);
    return;
  }

  drawPicture(picturePath);

  wifiStop();
  display.einkOff();

  // Record the time when we loaded the page
  uint32_t pageLoadTime = millis();

  // Wait for touch inside any region or refresh timeout
  DEBUG_PRINTF("Waiting for touch or refresh timeout (%u ms)...\n", refreshInterval);

  while (true) {
    uint32_t currentTime = millis();
    uint32_t elapsedTimeOnCurrentPage = currentTime - pageLoadTime;

    // Calculate remaining time until page refresh
    uint32_t remainingRefreshTime = (elapsedTimeOnCurrentPage >= refreshInterval) ?
                                   0 : (refreshInterval - elapsedTimeOnCurrentPage);

    DEBUG_PRINTF("Page shown for %u ms, refresh in %u ms\n",
                 elapsedTimeOnCurrentPage, remainingRefreshTime);

    if (remainingRefreshTime == 0) {
      DEBUG_PRINTLN("Refresh timeout reached, reloading page...");
      return; // restart loop()
    }

    if (sleepFor(remainingRefreshTime) == WAKED_UP_BY_TIMER) {
      DEBUG_PRINTLN("Woke up by timer. Returning from loop() to reload the current page...");
      return; // restart loop()
    } else {
      DEBUG_PRINTLN("Woke up by touch");

      delay(50);

      uint8_t n, m, o, p, q;
      uint16_t x[2], y[2];
      uint16_t xx[2], yy[2];
      uint16_t xxx[2], yyy[2];
      uint16_t xxxx[2], yyyy[2];
      uint16_t xxxxx[2], yyyyy[2];
      n = display.tsGetData(x, y);
      m = display.tsGetData(xx, yy);
      o = display.tsGetData(xxx, yyy);
      p = display.tsGetData(xxxx, yyyy);
      q = display.tsGetData(xxxxx, yyyyy);

      DEBUG_PRINTF("Touched: [%d] %d %d \n", n, x[0], y[0]);
      DEBUG_PRINTF("Second readout: [%d] %d %d \n", m, xx[0], yy[0]);
      DEBUG_PRINTF("Third readout: [%d] %d %d \n", o, xxx[0], yyy[0]);
      DEBUG_PRINTF("Fourth readout: [%d] %d %d \n", p, xxxx[0], yyyy[0]);
      DEBUG_PRINTF("Fifth readout: [%d] %d %d \n", q, xxxxx[0], yyyyy[0]);

      if (n != 0) {


        display.frontlight(true);
        display.setFrontlight(10);

        uint16_t tx = x[0];
        uint16_t ty = y[0];

        for (size_t i = 0; i < regionCount; ++i) {
          if (tx >= regions[i].x0 && tx <= regions[i].x1 && ty >= regions[i].y0 && ty <= regions[i].y1) {
            DEBUG_PRINTF("Touch (%u,%u) → %s\n", tx, ty, regions[i].url);

            if (safeStrCopy(currentPath, regions[i].url, sizeof(currentPath))) {
              DEBUG_PRINTLN("Found a touch region, returning from loop() to reload the current page...");
            } else {
              DEBUG_PRINTLN("URL too long for currentPath buffer");
            }
          }
        }

        return;
      }
    }

    delay(25); // just to let serial print to finish
  }
}
