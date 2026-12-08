#include "../include/config.h"
#include "../include/secrets.h"
#if ENABLE_CAMERA
#include "CameraManager.h"
#endif
#include "DebugManager.h"
#include "ESPNowMeshManager.h"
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

// Disable brownout detector before RF/PSRAM power-up so cold plug-in boots cleanly
extern "C" __attribute__((constructor(101))) void disableBrownoutEarly() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
}

namespace {

constexpr MeshRole kMeshRole = static_cast<MeshRole>(MESH_ROLE_DEFAULT);

char gNodeId[40] = {};
char serialBuf[192] = {};
size_t serialLen = 0;

WiFiManager wifiMgr;
PIRManager pirMgr;
SensorManager sensorMgr;
LEDManager ledMgr;
#if ENABLE_CAMERA
CameraManager cameraMgr;
#endif
MQTTManager mqttMgr;
ESPNowMeshManager meshMgr;

uint8_t computeLocalLoadPct() {
  const uint32_t totalHeap = ESP.getHeapSize();
  return totalHeap ? static_cast<uint8_t>(((totalHeap - ESP.getFreeHeap()) * 100U) / totalHeap) : 20U;
}

bool isCameraHealthy() {
#if ENABLE_CAMERA
  return (kMeshRole == MeshRole::GATEWAY) ? cameraMgr.isOk() : true;
#else
  return true;
#endif
}

bool onGatewayForwardJson(const char* json) {
  return mqttMgr.publishRawTelemetry(json);
}

bool onMeshLocalControl(const char* json, char* outCmdId, size_t cmdIdCap) {
  return mqttMgr.applyMeshControl(json, outCmdId, cmdIdCap);
}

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
        char url[160] = "OFFLINE_MESH";
        if (kMeshRole == MeshRole::GATEWAY) {
          wifiMgr.getBackendUrlSafe(url, sizeof(url));
        }
        const SensorReadings& r = sensorMgr.readings();
        int camOk = 0;
        int camPid = 0;
#if ENABLE_CAMERA
        if (kMeshRole == MeshRole::GATEWAY) {
          camOk = cameraMgr.isOk() ? 1 : 0;
          camPid = cameraMgr.pid();
        }
#endif
        DebugManager::log(
            "STATUS",
            "NodeID=%s Role=%s MeshCH=%u NextHop=%s(hops=%u) WiFi=%s(%s) MQTT=%d Server=%s "
            "Cam=%d(0x%02X) BH1750=%s(%.1flux) DHT11(IO%d)=%s(%.1fC,%.0f%%) PIR(IO%d)=%d LED(IO%d)=%u%%",
            gNodeId,
            ESPNowMeshManager::roleToStr(kMeshRole),
            meshMgr.currentChannel(),
            meshMgr.nextHopNodeId(),
            meshMgr.hopsToGateway(),
            wifiMgr.isConnected() ? "OK" : "NO",
            WiFi.localIP().toString().c_str(),
            mqttMgr.isConnected() ? 1 : 0,
            url,
            camOk,
            camPid,
            r.lightValid ? "OK" : "NO",
            r.lightValid ? r.lightLux : -1.0f,
            Pins::DHT11_DATA,
            sensorMgr.isDHT11Ok() ? "OK" : "ERR",
            r.tempValid ? r.temperature : -1.0f,
            r.humiValid ? r.humidity : -1.0f,
            Pins::PIR_OUT,
            pirMgr.isMotionDetected() ? 1 : 0,
            Pins::STREET_LED,
            ledMgr.currentLevelPct());
      } else if (strcasecmp(serialBuf, "MESH") == 0 || strcasecmp(serialBuf, "PEERS") == 0) {
        meshMgr.printStatus();
      } else if (strcasecmp(serialBuf, "SENDTEST") == 0) {
        meshMgr.sendLocalTelemetry(sensorMgr, pirMgr, ledMgr, isCameraHealthy(), "hello_multihop");
      } else if (strncasecmp(serialBuf, "SEND ", 5) == 0) {
        meshMgr.sendLocalTelemetry(sensorMgr, pirMgr, ledMgr, isCameraHealthy(), serialBuf + 5);
      } else if (strcasecmp(serialBuf, "SCAN") == 0) {
        sensorMgr.scanBus();
      } else if (strcasecmp(serialBuf, "CAPTURE") == 0) {
#if ENABLE_CAMERA
        if (kMeshRole == MeshRole::GATEWAY) cameraMgr.requestCapture();
#endif
      } else if (strcasecmp(serialBuf, "TELEMETRY") == 0) {
        if (kMeshRole == MeshRole::GATEWAY) {
          mqttMgr.publishTelemetry(sensorMgr, pirMgr);
        } else {
          meshMgr.sendLocalTelemetry(sensorMgr, pirMgr, ledMgr, isCameraHealthy(), nullptr);
        }
      } else if (serialBuf[0] == '{') {
        if (kMeshRole == MeshRole::GATEWAY) {
          mqttMgr.handleControl(serialBuf);
        } else {
          char cid[32] = {};
          mqttMgr.applyMeshControl(serialBuf, cid, sizeof(cid));
        }
      }
      serialLen = 0;
    } else if (serialLen < sizeof(serialBuf) - 1) {
      serialBuf[serialLen++] = c;
    }
  }
}

void handleOtaIfRequested() {
  if (kMeshRole != MeshRole::GATEWAY) return;
  char otaUrl[192];
  if (!mqttMgr.consumeOtaRequest(otaUrl, sizeof(otaUrl)))
    return;

#if ENABLE_CAMERA
  cameraMgr.setOtaInProgress(true);
  cameraMgr.waitForIdle(3000UL);
#endif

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
#if ENABLE_CAMERA
  cameraMgr.setOtaInProgress(false);
#endif
}

}  // namespace

void setup() {
  DebugManager::begin(115200);
  initNodeId();
  randomSeed(static_cast<uint32_t>(ESP.getEfuseMac()) ^ micros());
  DebugManager::log("BOOT", "Viewstreets Firmware | NodeID=%s | Role=%s",
                    gNodeId, ESPNowMeshManager::roleToStr(kMeshRole));

  // Initialize local hardware subsystems (LED, PIR, I2C BH1750 + DHT11)
  ledMgr.begin();
  pirMgr.begin();
  sensorMgr.begin();

  meshMgr.setCallbacks(onGatewayForwardJson, onMeshLocalControl);

  if (kMeshRole == MeshRole::GATEWAY) {
    CameraManager* camPtr = nullptr;
#if ENABLE_CAMERA
    cameraMgr.begin(gNodeId, &wifiMgr);
    camPtr = &cameraMgr;
#endif
    mqttMgr.begin(gNodeId, &wifiMgr, camPtr, &ledMgr);
    mqttMgr.setMeshManager(&meshMgr);
    wifiMgr.begin(gNodeId);
    meshMgr.begin(gNodeId, kMeshRole);
  } else {
    // Offline RELAY or LEAF node: NO Wi-Fi Router / Internet connection; communicates exclusively via ESP-NOW
    mqttMgr.begin(gNodeId, nullptr, nullptr, &ledMgr);
    mqttMgr.setMeshManager(&meshMgr);
    meshMgr.begin(gNodeId, kMeshRole);
  }
}

void loop() {
  const uint32_t now = millis();

  pollSerial();
  const bool pirTriggered = pirMgr.update(now);
  sensorMgr.update(now);
  ledMgr.update(now, sensorMgr, pirMgr);

  if (kMeshRole == MeshRole::GATEWAY) {
    if (pirTriggered) {
      mqttMgr.triggerEventPublish(now);
    }
    if (wifiMgr.update(now)) {
      mqttMgr.forcePublishSoon();
#if ENABLE_CAMERA
      cameraMgr.requestCapture();
#endif
    }
    meshMgr.update(now, wifiMgr.isConnected(), computeLocalLoadPct(), 100U);
    mqttMgr.update(now);
    mqttMgr.publishTelemetryIfDue(now, sensorMgr, pirMgr);
    handleOtaIfRequested();
  } else {
    if (pirTriggered) {
      meshMgr.triggerEventPublish(now);
    }
    meshMgr.update(now, false, computeLocalLoadPct(), 100U);
    meshMgr.publishTelemetryIfDue(now, sensorMgr, pirMgr, ledMgr, isCameraHealthy());
  }

  vTaskDelay(1);  // Yield 1 RTOS tick so Core 1 idle/watchdog runs cool with <1ms latency
}
