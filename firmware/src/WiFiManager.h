#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include "../include/secrets.h"
#include "../include/config.h"
#include "DebugManager.h"

class WiFiManager {
 public:
  static bool isConfigured(const char* s) { return DebugManager::isConfigured(s); }
  static void copySafe(char* dst, size_t cap, const char* src) { DebugManager::copySafe(dst, cap, src); }

  void begin(const char* nodeId) {
    copySafe(nodeId_, sizeof(nodeId_), nodeId);
    if (isConfigured(BACKEND_URL)) {
      setBackendUrlSafe(BACKEND_URL);
    }
    startConnect(millis());
  }

  // Non-blocking Wi-Fi monitor & automatic backend discovery.
  // Returns true on the rising edge when Wi-Fi just connected & backend discovery finished.
  bool update(uint32_t now) {
    if (WiFi.status() == WL_CONNECTED) {
      if (!connected_) {
        DebugManager::log("WIFI", "Connected | IP=%s Gateway=%s RSSI=%d dBm",
                          WiFi.localIP().toString().c_str(),
                          WiFi.gatewayIP().toString().c_str(),
                          WiFi.RSSI());
        mdnsReady_ = MDNS.begin(nodeId_);
        discoverBackend(true);
        connected_ = true;  // Enable Core 0 camera streaming only after discovery finishes
        return true;
      }
      if (!backendVerified_) {
        discoverBackend(false);
      }
      return false;
    }

    if (connected_) {
      DebugManager::logNetworkError("WIFI", "Disconnected -> will auto-reconnect");
    }
    connected_ = false;
    backendVerified_ = false;

    if (lastTryAt_ == 0) {
      startConnect(now);
    } else if (now - lastTryAt_ >= Defaults::WIFI_CONNECT_TIMEOUT_MS) {
      WiFi.disconnect(false);
      delay(30);
      startConnect(now);
    }
    return false;
  }

  bool isConnected() const { return connected_ && WiFi.status() == WL_CONNECTED; }
  int rssi() const { return isConnected() ? WiFi.RSSI() : -85; }
  void markBackendUnverified() { backendVerified_ = false; }
  void markBackendVerified() { backendVerified_ = true; }

  void getBackendUrlSafe(char* dst, size_t cap) const {
    portENTER_CRITICAL(&urlMux_);
    copySafe(dst, cap, activeBackendUrl_);
    portEXIT_CRITICAL(&urlMux_);
  }

  void setBackendUrlSafe(const char* src) {
    portENTER_CRITICAL(&urlMux_);
    copySafe(activeBackendUrl_, sizeof(activeBackendUrl_), src);
    size_t n = strlen(activeBackendUrl_);
    while (n > 0 && activeBackendUrl_[n - 1] == '/') activeBackendUrl_[--n] = '\0';
    portEXIT_CRITICAL(&urlMux_);
  }

 private:
  void startConnect(uint32_t now) {
    lastTryAt_ = now;
    if (!isConfigured(WIFI_SSID)) {
      DebugManager::logNetworkError("WIFI", "WIFI_SSID not configured in include/secrets.h");
      return;
    }
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    if (isConfigured(WIFI_PASSWORD) && WIFI_PASSWORD[0] != '\0') {
      WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    } else {
      WiFi.begin(WIFI_SSID);
    }
    WiFi.setSleep(false);
    WiFi.setTxPower(WIFI_POWER_15dBm);  // Limit peak RF current on 5V supplies
    DebugManager::log("WIFI", "Connecting to '%s'...", WIFI_SSID);
  }

  bool checkBackendReachable(const char* baseUrl) {
    if (!isConfigured(baseUrl)) return false;
    char url[224];
    snprintf(url, sizeof(url), "%s/api/health", baseUrl);

    HTTPClient http;
    http.setConnectTimeout(2000);
    http.setTimeout(2500);

    WiFiClient net;
    WiFiClientSecure secNet;
    bool begun = false;
    if (strncmp(url, "https://", 8) == 0) {
      secNet.setInsecure();
      begun = http.begin(secNet, url);
    } else {
      begun = http.begin(net, url);
    }
    if (!begun) return false;

    http.addHeader("ngrok-skip-browser-warning", "1");
    const int code = http.GET();
    http.end();
    return code == 200;
  }

  void discoverBackend(bool force) {
    if (WiFi.status() != WL_CONNECTED) return;

    char currentUrl[160];
    getBackendUrlSafe(currentUrl, sizeof(currentUrl));

    if (strncmp(currentUrl, "https://", 8) == 0) {
      backendVerified_ = checkBackendReachable(currentUrl);
      return;
    }

    const uint32_t now = millis();
    if (!force && backendVerified_) return;
    if (!force && lastDiscoveryAt_ != 0 && (now - lastDiscoveryAt_ < 15000UL)) return;
    lastDiscoveryAt_ = now;

    if (checkBackendReachable(currentUrl)) {
      backendVerified_ = true;
      DebugManager::log("HTTP", "Backend reachable at %s", currentUrl);
      return;
    }

    // 1. Probe Gateway IP (:3000) for Hotspot/Tethering setups
    const IPAddress gw = WiFi.gatewayIP();
    if (gw[0] != 0) {
      char cand[64];
      snprintf(cand, sizeof(cand), "http://%u.%u.%u.%u:%u",
               gw[0], gw[1], gw[2], gw[3], Defaults::BACKEND_PORT);
      if (strcmp(cand, currentUrl) != 0 && checkBackendReachable(cand)) {
        setBackendUrlSafe(cand);
        backendVerified_ = true;
        DebugManager::log("HTTP", "Discovered Backend at Gateway: %s", cand);
        return;
      }
    }

    // 2. Resolve mDNS host (<BACKEND_MDNS_HOST>.local)
    if (!mdnsReady_) mdnsReady_ = MDNS.begin(nodeId_);
    if (mdnsReady_ && Defaults::BACKEND_MDNS_HOST[0] != '\0') {
      const IPAddress ip = MDNS.queryHost(Defaults::BACKEND_MDNS_HOST, 1500);
      if (ip != INADDR_NONE && ip[0] != 0) {
        char cand[64];
        snprintf(cand, sizeof(cand), "http://%u.%u.%u.%u:%u",
                 ip[0], ip[1], ip[2], ip[3], Defaults::BACKEND_PORT);
        setBackendUrlSafe(cand);
        backendVerified_ = checkBackendReachable(cand);
        DebugManager::log("HTTP", "Resolved %s.local -> %s (%s)",
                          Defaults::BACKEND_MDNS_HOST, cand, backendVerified_ ? "OK" : "UNREACHABLE");
      }
    }
  }

  char nodeId_[40] = {};
  char activeBackendUrl_[160] = {};
  mutable portMUX_TYPE urlMux_ = portMUX_INITIALIZER_UNLOCKED;
  volatile bool connected_ = false;
  volatile bool backendVerified_ = false;
  bool mdnsReady_ = false;
  uint32_t lastTryAt_ = 0;
  uint32_t lastDiscoveryAt_ = 0;
};
