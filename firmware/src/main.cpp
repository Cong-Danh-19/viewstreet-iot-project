#include "../include/config.h"
#include "../include/secrets.h"
#include "CameraManager.h"
#include "DebugManager.h"
#include "LEDManager.h"
#include "MQTTManager.h"
#include "PIRManager.h"
#include "SensorManager.h"
#include "WiFiManager.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/soc.h"
#include <Arduino.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>

// Disable brownout detector before RF/PSRAM power-up so cold plug-in boots
// cleanly
extern "C" __attribute__((constructor(101))) void disableBrownoutEarly() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
}

namespace {

char gNodeId[40] = {};
char serialBuf[160] = {};
size_t serialLen = 0;

WiFiManager wifiMgr;
PIRManager pirMgr;
SensorManager sensorMgr;
LEDManager ledMgr;
CameraManager cameraMgr;
MQTTManager mqttMgr;

void initNodeId() {
  if (WiFiManager::isConfigured(NODE_ID) && strcasecmp(NODE_ID, "AUTO") != 0) {
    size_t j = 0;
    for (size_t i = 0; NODE_ID[i] != '\0' && j < sizeof(gNodeId) - 1; ++i) {
      const char c = NODE_ID[i];
      gNodeId[j++] =
          (isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')
              ? c
              : '_';
    }
    gNodeId[j] = '\0';
  }
  if (gNodeId[0] == '\0') {
    const uint64_t mac = ESP.getEfuseMac();
    snprintf(gNodeId, sizeof(gNodeId), "node_%02x%02x%02x",
             static_cast<unsigned>((mac >> 24) & 0xFF),
             static_cast<unsigned>((mac >> 32) & 0xFF),
             static_cast<unsigned>((mac >> 40) & 0xFF));
  }
}

void pollSerial() {
  while (Serial.available() > 0) {
    const char c = static_cast<char>(Serial.read());
    if (c == '\r')
      continue;
    if (c == '\n') {
      serialBuf[serialLen] = '\0';
      if (strcasecmp(serialBuf, "STATUS") == 0) {
        char url[160];
        wifiMgr.getBackendUrlSafe(url, sizeof(url));
        const SensorReadings &r = sensorMgr.readings();
        DebugManager::log(
            "STATUS",
            "NodeID=%s WiFi=%s(%s) MQTT=%d Server=%s Cam=%d(0x%02X) "
            "BH1750=%s(%.1flux) DHT11(IO%d)=%s(%.1fC,%.0f%%) PIR(IO%d)=%d "
            "LED(IO%d)=%u%%",
            gNodeId, wifiMgr.isConnected() ? "OK" : "NO",
            WiFi.localIP().toString().c_str(), mqttMgr.isConnected() ? 1 : 0,
            url, cameraMgr.isOk() ? 1 : 0, cameraMgr.pid(),
            r.lightValid ? "OK" : "NO", r.lightValid ? r.lightLux : -1.0f,
            Pins::DHT11_DATA, sensorMgr.isDHT11Ok() ? "OK" : "ERR",
            r.tempValid ? r.temperature : -1.0f,
            r.humiValid ? r.humidity : -1.0f, Pins::PIR_OUT,
            pirMgr.isMotionDetected() ? 1 : 0, Pins::STREET_LED,
            ledMgr.currentLevelPct());
      } else if (strcasecmp(serialBuf, "SCAN") == 0) {
        sensorMgr.scanBus();
      } else if (strcasecmp(serialBuf, "CAPTURE") == 0) {
        cameraMgr.requestCapture();
      } else if (strcasecmp(serialBuf, "TELEMETRY") == 0) {
        mqttMgr.publishTelemetry(sensorMgr, pirMgr);
      } else {
        mqttMgr.handleControl(serialBuf);
      }
      serialLen = 0;
    } else if (serialLen < sizeof(serialBuf) - 1) {
      serialBuf[serialLen++] = c;
    }
  }
}

void handleOtaIfRequested() {
  char otaUrl[192];
  if (!mqttMgr.consumeOtaRequest(otaUrl, sizeof(otaUrl)))
    return;

  cameraMgr.setOtaInProgress(true);
  cameraMgr.waitForIdle(3000UL);

  if (wifiMgr.isConnected()) {
    DebugManager::log("OTA", "Updating firmware from %s", otaUrl);
    if (strncmp(otaUrl, "https://", 8) == 0) {
      WiFiClientSecure secOta;
      secOta.setInsecure();
      httpUpdate.update(secOta, otaUrl);
    } else {
      WiFiClient otaNet;
      httpUpdate.update(otaNet, otaUrl);
    }
  }
  cameraMgr.setOtaInProgress(false);
}

} // namespace

void setup() {
  DebugManager::begin(115200);
  DebugManager::log("BOOT", "ESP32-CAM initializing...");

  initNodeId();
  randomSeed(static_cast<uint32_t>(ESP.getEfuseMac()) ^ micros());
  DebugManager::log("BOOT", "NodeID=%s", gNodeId);

  // Initialize independent subsystems
  ledMgr.begin();
  pirMgr.begin();
  sensorMgr.begin();
  cameraMgr.begin(gNodeId, &wifiMgr);
  mqttMgr.begin(gNodeId, &wifiMgr, &cameraMgr, &ledMgr);
  wifiMgr.begin(gNodeId);
}

void loop() {
  const uint32_t now = millis();

  pollSerial();
  const bool pirTriggered = pirMgr.update(now);
  sensorMgr.update(now);
  ledMgr.update(now, sensorMgr, pirMgr);
  if (pirTriggered) {
    mqttMgr.triggerEventPublish(now);
  }

  if (wifiMgr.update(now)) {
    mqttMgr.forcePublishSoon();
    cameraMgr.requestCapture();
  }

  mqttMgr.update(now);
  mqttMgr.publishTelemetryIfDue(now, sensorMgr, pirMgr);
  handleOtaIfRequested();
  vTaskDelay(1); // Yield 1 RTOS tick so Core 1 idle/watchdog runs cool with
                 // <1ms latency
}
