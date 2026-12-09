#pragma once
#include <Arduino.h>
#include <WiFiClient.h>
#include <PubSubClient.h>
#include "../include/secrets.h"
#include "../include/config.h"
#include "DebugManager.h"
#include "WiFiManager.h"
#include "SensorManager.h"
#include "PIRManager.h"
#include "CameraManager.h"
#include "LEDManager.h"
#include "ESPNowMeshManager.h"

class MQTTManager {
 public:
  MQTTManager() : mqtt_(mqttNet_) {}

  void setMeshManager(ESPNowMeshManager* mesh) { mesh_ = mesh; }

  void begin(const char* nodeId, WiFiManager* wifi, CameraManager* cam, LEDManager* led) {
    instance_ = this;
    WiFiManager::copySafe(nodeId_, sizeof(nodeId_), nodeId);
    wifi_ = wifi;
    cam_ = cam;
    led_ = led;

    if (WiFiManager::isConfigured(AIO_USERNAME)) {
      snprintf(topicTelemetry_, sizeof(topicTelemetry_), "%s/feeds/viewstreet.telemetry", AIO_USERNAME);
      snprintf(topicControl_, sizeof(topicControl_), "%s/feeds/viewstreet.control", AIO_USERNAME);
    } else {
      WiFiManager::copySafe(topicTelemetry_, sizeof(topicTelemetry_), "viewstreet/telemetry");
      WiFiManager::copySafe(topicControl_, sizeof(topicControl_), "viewstreet/control");
    }

    mqtt_.setServer(Defaults::MQTT_HOST, Defaults::MQTT_PORT);
    mqtt_.setCallback(staticCallback);
    mqtt_.setSocketTimeout(2);
    mqtt_.setBufferSize(1024);
  }

  void update(uint32_t now) {
    if (!wifi_ || !wifi_->isConnected()) return;

    if (!mqtt_.connected() && WiFiManager::isConfigured(AIO_USERNAME) && WiFiManager::isConfigured(AIO_KEY) &&
        (lastRetryAt_ == 0 || (now - lastRetryAt_ >= Defaults::MQTT_RETRY_INTERVAL_MS))) {
      lastRetryAt_ = now;
      char cid[64];
      snprintf(cid, sizeof(cid), "vs-%s-%04x", nodeId_, static_cast<unsigned>(random(0xFFFF)));
      if (mqtt_.connect(cid, AIO_USERNAME, AIO_KEY)) {
        mqtt_.subscribe(topicControl_);
        lastTelemetryAt_ = 0;
        DebugManager::log("MQTT", "Connected to Adafruit IO -> %s", topicControl_);
      } else {
        DebugManager::logNetworkError("MQTT", "Connect retry (rc=%d)", mqtt_.state());
      }
    }

    if (mqtt_.connected()) {
      mqtt_.loop();
    }
  }

  void publishTelemetryIfDue(uint32_t now, const SensorManager& sensors, const PIRManager& pir) {
    if (!mqtt_.connected()) return;
    if (lastTelemetryAt_ != 0 && (now - lastTelemetryAt_ < Defaults::TELEMETRY_PUBLISH_INTERVAL_MS)) return;
    if (lastAnyPublishAt_ != 0 && (now - lastAnyPublishAt_ < 1200UL)) return;

    if (publishTelemetry(sensors, pir)) {
      lastTelemetryAt_ = now;
    } else {
      lastTelemetryAt_ = (now > 2000UL) ? (now - Defaults::TELEMETRY_PUBLISH_INTERVAL_MS + 2000UL) : 1UL;
    }
  }

  bool publishTelemetry(const SensorManager& sensors, const PIRManager& pir) {
    const SensorReadings& r = sensors.readings();
    char sensorFields[128] = {};
    size_t off = 0;

    if (r.tempValid) {
      off += snprintf(sensorFields + off, sizeof(sensorFields) - off, ",\"temp\":%.1f", r.temperature);
    }
    if (r.humiValid) {
      off += snprintf(sensorFields + off, sizeof(sensorFields) - off, ",\"humi\":%.1f", r.humidity);
    }
    if (r.lightValid) {
      off += snprintf(sensorFields + off, sizeof(sensorFields) - off, ",\"light\":%.1f", r.lightLux);
    }

    char errStr[48];
    sensors.formatErrorString(cam_ ? cam_->isOk() : true, errStr, sizeof(errStr));

    const uint32_t totalHeap = ESP.getHeapSize();
    const uint8_t loadPct = totalHeap ? static_cast<uint8_t>(((totalHeap - ESP.getFreeHeap()) * 100U) / totalHeap) : 20;
    const int rssi = wifi_ ? wifi_->rssi() : -85;
    const uint8_t motion = pir.isMotionDetected() ? 1U : 0U;
    const LightMode mode = led_ ? led_->mode() : LightMode::AUTO;
    const uint8_t ledPct = led_ ? led_->currentLevelPct() : 0U;

    char json[320];
    snprintf(json, sizeof(json),
             "{\"nodeId\":\"%s\"%s,\"motion\":%u,\"bat\":100,\"rssi\":%d,"
             "\"load\":%u,\"mode\":\"%s\",\"ledLevel\":%u,\"error\":\"%s\"}",
             nodeId_, sensorFields, motion, rssi, loadPct, LEDManager::modeToStr(mode), ledPct, errStr);

    if (!mqtt_.connected()) {
      DebugManager::log("MQTT", "(offline) %s", json);
      return false;
    }
    const bool ok = mqtt_.publish(topicTelemetry_, json);
    if (ok) {
      lastAnyPublishAt_ = millis();
      DebugManager::log("MQTT", "Telemetry published | %s", json);
    } else {
      DebugManager::logNetworkError("MQTT", "Publish failed | %s", json);
    }
    return ok;
  }

  // Publish pre-formatted JSON telemetry or ACK forwarded from remote ESP-NOW mesh nodes
  bool publishRawTelemetry(const char* json) {
    if (!json || json[0] == '\0') return false;
    if (!mqtt_.connected()) {
      return false;
    }
    const uint32_t now = millis();
    if (lastAnyPublishAt_ != 0 && (now - lastAnyPublishAt_ < 1200UL)) {
      return false;  // Keep queued in mesh outbox until >= 1.2s pacing gap elapses
    }
    const bool ok = mqtt_.publish(topicTelemetry_, json);
    if (ok) {
      lastAnyPublishAt_ = now;
      DebugManager::log("MESH->MQTT", "Forwarded remote packet | %s", json);
    } else {
      DebugManager::logNetworkError("MESH->MQTT", "Forward publish failed | %s", json);
    }
    return ok;
  }

  // Apply control JSON received over ESP-NOW multi-hop on offline RELAY / LEAF nodes
  bool applyMeshControl(const char* msg, char* outCmdId, size_t cmdIdCap) {
    if (outCmdId && cmdIdCap > 0) outCmdId[0] = '\0';
    if (!msg || *msg != '{') return false;

    char type[16] = {}, cmd[32] = {};
    if (jsonStr(msg, "type", type, sizeof(type)) && strcmp(type, "ack") == 0) return false;
    if (strcmp(type, "sync") == 0) {
      applyConfigJson(msg);
      return true;
    }

    if (outCmdId && cmdIdCap > 0) {
      jsonStr(msg, "cmdId", outCmdId, cmdIdCap);
    }
    jsonStr(msg, "command", cmd, sizeof(cmd));

    if (strcmp(cmd, "set_mode") == 0 || strcmp(cmd, "set_led") == 0 || strcmp(cmd, "set_threshold") == 0) {
      applyConfigJson(msg);
      return true;
    }
    if (strcmp(cmd, "set_camera") == 0) {
      applyConfigJson(msg);
      if (cam_ && cam_->mode() != CamMode::OFF) cam_->requestCapture();
      return true;
    }
    if (strcmp(cmd, "capture") == 0) {
      if (cam_) cam_->requestCapture();
      return cam_ != nullptr;
    }
    return false;
  }

  void handleControl(const char* msg) {
    while (*msg == ' ') ++msg;
    if (*msg == '\0') return;

    if (*msg != '{') {
      if ((strcasecmp(msg, "capture") == 0 || strcasecmp(msg, "snap") == 0) && cam_) {
        cam_->requestCapture();
      }
      return;
    }

    char type[16] = {}, target[40] = {}, cmdId[40] = {}, cmd[32] = {};
    if (jsonStr(msg, "type", type, sizeof(type)) && strcmp(type, "ack") == 0) return;
    if (jsonStr(msg, "nodeId", target, sizeof(target)) && target[0] && strcmp(target, nodeId_) != 0) {
      // On GATEWAY, forward downlink commands addressed to remote offline nodes into the ESP-NOW mesh
      if (mesh_ && mesh_->role() == MeshRole::GATEWAY) {
        mesh_->sendControlToMesh(target, msg);
      }
      return;
    }

    if (strcmp(type, "sync") == 0) {
      applyConfigJson(msg);
      return;
    }

    jsonStr(msg, "cmdId", cmdId, sizeof(cmdId));
    jsonStr(msg, "command", cmd, sizeof(cmd));
    bool ok = true;

    if (strcmp(cmd, "set_mode") == 0 || strcmp(cmd, "set_led") == 0 || strcmp(cmd, "set_threshold") == 0) {
      applyConfigJson(msg);
      lastTelemetryAt_ = 0;
    } else if (strcmp(cmd, "set_camera") == 0) {
      applyConfigJson(msg);
      if (cam_ && cam_->mode() != CamMode::OFF) cam_->requestCapture();
      DebugManager::log("MQTT", "Applied set_camera command");
    } else if (strcmp(cmd, "ota_update") == 0) {
      ok = jsonStr(msg, "url", otaUrl_, sizeof(otaUrl_)) &&
           (strncmp(otaUrl_, "http://", 7) == 0 || strncmp(otaUrl_, "https://", 8) == 0);
      if (ok) otaRequested_ = true;
    } else if (strcmp(cmd, "capture") == 0) {
      if (cam_) cam_->requestCapture();
    } else {
      ok = false;
    }

    if (cmdId[0] && mqtt_.connected()) {
      char ack[160];
      snprintf(ack, sizeof(ack), "{\"type\":\"ack\",\"nodeId\":\"%s\",\"cmdId\":\"%s\",\"ok\":%s}",
               nodeId_, cmdId, ok ? "true" : "false");
      mqtt_.publish(topicTelemetry_, ack);
    }
  }

  bool isConnected() { return mqtt_.connected(); }
  void forcePublishSoon() { lastTelemetryAt_ = 0; }

  // Rate-limited urgent publish (min 2.2s gap to respect Adafruit IO 30 msg/min limit)
  void triggerEventPublish(uint32_t now) {
    if (lastTelemetryAt_ == 0) return;
    const uint32_t elapsed = now - lastTelemetryAt_;
    if (elapsed >= 2200UL) {
      lastTelemetryAt_ = 0;
    } else if (Defaults::TELEMETRY_PUBLISH_INTERVAL_MS > 2200UL) {
      lastTelemetryAt_ = now - (Defaults::TELEMETRY_PUBLISH_INTERVAL_MS - (2200UL - elapsed));
    }
  }
  bool consumeOtaRequest(char* outUrl, size_t cap) {
    if (!otaRequested_) return false;
    otaRequested_ = false;
    WiFiManager::copySafe(outUrl, cap, otaUrl_);
    return outUrl[0] != '\0';
  }

 private:
  static bool jsonStr(const char* json, const char* key, char* out, size_t cap) {
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(json, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    const char* q1 = strchr(p + 1, '"');
    if (!q1) return false;
    const char* q2 = strchr(q1 + 1, '"');
    if (!q2) return false;
    const size_t n = static_cast<size_t>(q2 - (q1 + 1));
    const size_t len = (n < cap - 1) ? n : (cap - 1);
    memcpy(out, q1 + 1, len);
    out[len] = '\0';
    return true;
  }

  static bool jsonNum(const char* json, const char* key, float& outVal) {
    char pat[40];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char* p = strstr(json, pat);
    if (!p) return false;
    p = strchr(p + strlen(pat), ':');
    if (!p) return false;
    while (*++p == ' ' || *p == '\t') {}
    if ((*p < '0' || *p > '9') && *p != '-' && *p != '+') return false;
    outVal = strtof(p, nullptr);
    return true;
  }

  void applyConfigJson(const char* json) {
    char buf[128];
    if (led_ && jsonStr(json, "mode", buf, sizeof(buf))) {
      if (strcmp(buf, "MANUAL") == 0)         led_->setMode(LightMode::MANUAL);
      else if (strcmp(buf, "ECO") == 0)       led_->setMode(LightMode::ECO);
      else if (strcmp(buf, "EMERGENCY") == 0) led_->setMode(LightMode::EMERGENCY);
      else if (strcmp(buf, "AUTO") == 0)      led_->setMode(LightMode::AUTO);
    }
    if (cam_ && jsonStr(json, "cameraMode", buf, sizeof(buf))) {
      if (strcmp(buf, "CONTINUOUS") == 0)    cam_->setMode(CamMode::CONTINUOUS);
      else if (strcmp(buf, "OFF") == 0)      cam_->setMode(CamMode::OFF);
      else if (strcmp(buf, "PERIODIC") == 0) cam_->setMode(CamMode::PERIODIC);
    }
    if (wifi_ && jsonStr(json, "backendUrl", buf, sizeof(buf)) && strncmp(buf, "http", 4) == 0) {
      wifi_->setBackendUrlSafe(buf);
      wifi_->markBackendVerified();
    }
    float v = 0.0f;
    if (led_ && jsonNum(json, "ledLevel", v)) {
      led_->setManualLevel(static_cast<uint8_t>(constrain(v, 0.0f, 100.0f)));
    }
    if (led_ && jsonNum(json, "lightThreshold", v)) {
      led_->setLightThreshold(v);
    }
    if (led_ && jsonNum(json, "motionHoldSec", v)) {
      led_->setMotionHoldSec(static_cast<uint32_t>(v));
    }
    if (cam_ && jsonNum(json, "intervalSec", v)) {
      cam_->setIntervalMs(static_cast<uint32_t>(constrain(v, 0.2f, 3600.0f) * 1000.0f));
    }
  }

  static void staticCallback(char* topic, uint8_t* payload, unsigned int len) {
    if (!instance_ || strcmp(topic, instance_->topicControl_) != 0) return;
    char buf[384];
    const size_t n = (len < sizeof(buf) - 1) ? len : (sizeof(buf) - 1);
    memcpy(buf, payload, n);
    buf[n] = '\0';
    instance_->handleControl(buf);
  }

  inline static MQTTManager* instance_ = nullptr;

  WiFiClient mqttNet_;
  PubSubClient mqtt_;
  WiFiManager* wifi_ = nullptr;
  CameraManager* cam_ = nullptr;
  LEDManager* led_ = nullptr;
  ESPNowMeshManager* mesh_ = nullptr;

  char nodeId_[40] = {};
  char topicTelemetry_[96] = {};
  char topicControl_[96] = {};
  char otaUrl_[192] = {};

  uint32_t lastRetryAt_ = 0;
  uint32_t lastTelemetryAt_ = 0;
  uint32_t lastAnyPublishAt_ = 0;
  bool otaRequested_ = false;
};
