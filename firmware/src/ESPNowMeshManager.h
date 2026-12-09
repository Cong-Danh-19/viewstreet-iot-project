#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <esp_idf_version.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include "../include/config.h"
#include "DebugManager.h"
#include "LEDManager.h"
#include "PIRManager.h"
#include "SensorManager.h"

// ============================================================================
// Viewstreets ESP-NOW Multi-Hop Packet Protocol (<= 240 bytes, max 250 bytes)
// Every multi-hop data packet carries:
//   - Sender identity (`srcNodeId`) preserved end-to-end across all hops
//   - Last forwarder identity (`viaNodeId`), `seqId`, `ttl`, `hopCount`
//   - Sensor/state payload (`temp`, `humi`, `light`, `motion`, `led`, `note`)
// ============================================================================

namespace MeshProto {

constexpr uint8_t MAGIC_0 = 'V';
constexpr uint8_t MAGIC_1 = 'S';
constexpr uint8_t VERSION = 1;

enum PktType : uint8_t {
  PKT_BEACON = 1,     // 1-hop upstream route advertisement (Gateway / synced Relay)
  PKT_TELEMETRY = 2,  // Multi-hop uplink data: srcNodeId + sensor/message payload
  PKT_CONTROL = 3,    // Multi-hop downlink command: Gateway -> targetNodeId
  PKT_ACK = 4,        // Multi-hop uplink command ACK: targetNodeId -> Gateway
  PKT_DISCOVER = 5    // 1-hop channel scan probe from offline Relay/Leaf
};

enum TelemetryFlags : uint8_t {
  FLAG_TEMP_VALID  = 1 << 0,
  FLAG_HUMI_VALID  = 1 << 1,
  FLAG_LIGHT_VALID = 1 << 2,
  FLAG_HAS_NOTE    = 1 << 3
};

struct __attribute__((packed)) MeshHeader {
  uint8_t magic[2];
  uint8_t version;
  uint8_t pktType;
  uint16_t seqId;
  uint8_t ttl;
  uint8_t hopCount;
};

struct __attribute__((packed)) BeaconPkt {
  MeshHeader hdr;
  char srcNodeId[24];
  char rootGwId[24];
  uint8_t role;
  uint8_t hopsToGateway;
  uint8_t wifiChannel;
  uint8_t batPct;
  uint8_t loadPct;
  uint16_t routeCostX100;
};

struct __attribute__((packed)) DiscoverPkt {
  MeshHeader hdr;
  char srcNodeId[24];
  uint8_t role;
  uint8_t scanChannel;
};

struct __attribute__((packed)) TelemetryPkt {
  MeshHeader hdr;
  char srcNodeId[24];   // Original sender identity (immutable across hops)
  char viaNodeId[24];   // Most recent relay identity (updated at each hop)
  uint8_t flags;
  int16_t tempX10;
  uint16_t humiX10;
  int32_t lightLuxX10;
  uint8_t motion;
  uint8_t batPct;
  uint8_t loadPct;
  uint8_t ledPct;
  int8_t lastHopRssi;
  char mode[12];
  char error[24];
  char customNote[48];  // Optional custom message payload between nodes
};

struct __attribute__((packed)) ControlPkt {
  MeshHeader hdr;
  char srcNodeId[24];
  char targetNodeId[24];
  char jsonPayload[194];
};

struct __attribute__((packed)) AckPkt {
  MeshHeader hdr;
  char srcNodeId[24];
  char viaNodeId[24];
  char cmdId[32];
  uint8_t ok;
};

static_assert(sizeof(BeaconPkt) <= ESP_NOW_MAX_DATA_LEN, "BeaconPkt exceeds 250B");
static_assert(sizeof(TelemetryPkt) <= ESP_NOW_MAX_DATA_LEN, "TelemetryPkt exceeds 250B");
static_assert(sizeof(ControlPkt) <= ESP_NOW_MAX_DATA_LEN, "ControlPkt exceeds 250B");
static_assert(sizeof(AckPkt) <= ESP_NOW_MAX_DATA_LEN, "AckPkt exceeds 250B");

}  // namespace MeshProto

class ESPNowMeshManager {
 public:
  // Callback invoked on Core 1 when GATEWAY receives a multi-hop packet destined for MQTT/Web
  using GatewayJsonSinkFn = bool (*)(const char* jsonPayload);
  // Callback invoked on Core 1 when a node receives a multi-hop control JSON addressed to it
  using LocalControlFn = bool (*)(const char* jsonPayload, char* outCmdId, size_t cmdIdCap);

  static const char* roleToStr(MeshRole r) {
    switch (r) {
      case MeshRole::GATEWAY: return "GATEWAY";
      case MeshRole::RELAY:   return "RELAY";
      case MeshRole::LEAF:    return "LEAF";
      default:                return "UNKNOWN";
    }
  }

  bool begin(const char* nodeId, MeshRole role) {
    instance_ = this;
    DebugManager::copySafe(nodeId_, sizeof(nodeId_), nodeId);
    role_ = role;
    seqCounter_ = static_cast<uint16_t>((ESP.getEfuseMac() >> 16) & 0x7FFF);

    if (!Defaults::MESH_ENABLED) return false;

    // Offline RELAY / LEAF nodes do not connect to a Wi-Fi Router; bring up STA radio directly
    if (role_ != MeshRole::GATEWAY) {
      WiFi.persistent(false);
      WiFi.mode(WIFI_STA);
      WiFi.setAutoReconnect(false);
      WiFi.disconnect(false, false);
      WiFi.setSleep(false);
      WiFi.setTxPower(WIFI_POWER_15dBm);
      setRadioChannel(scanChannel_);
    }

    return ensureEspNowInitialized();
  }

  void setCallbacks(GatewayJsonSinkFn gwSink, LocalControlFn localCtrl) {
    gwSinkFn_ = gwSink;
    localCtrlFn_ = localCtrl;
  }

  // Re-ensure ESP-NOW is active (e.g. after WiFi.begin() / reconnect on GATEWAY)
  bool ensureEspNowInitialized() {
    if (initialized_) return true;
    if (WiFi.getMode() == WIFI_OFF) return false;

    const esp_err_t err = esp_now_init();
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
      DebugManager::logNetworkError("MESH", "esp_now_init failed (0x%X)", static_cast<unsigned>(err));
      return false;
    }

    esp_now_register_recv_cb(onDataRecvStatic);
    esp_now_register_send_cb(onDataSentStatic);
    ensurePeer(BROADCAST_MAC);

    initialized_ = true;
    DebugManager::log("MESH", "ESP-NOW ready | NodeID=%s Role=%s MAC=%s",
                      nodeId_, roleToStr(role_), WiFi.macAddress().c_str());
    return true;
  }

  void update(uint32_t now, bool gatewayWifiConnected, uint8_t localLoadPct = 20, uint8_t localBatPct = 100) {
    if (!Defaults::MESH_ENABLED) return;
    if (!initialized_ && !ensureEspNowInitialized()) return;

    localLoadPct_ = localLoadPct;
    localBatPct_ = localBatPct;
    gatewayWifiConnected_ = gatewayWifiConnected;

    // 1. Drain RX ring queue safely on Core 1 (never inside Wi-Fi ISR/task!)
    drainRxQueue(now);

    // 2. Refresh active upstream route (Cost-based Dijkstra neighbor selection)
    refreshBestRoute(now);

    // 3. Channel synchronization for offline RELAY / LEAF nodes
    if (role_ != MeshRole::GATEWAY) {
      if (!hasUpstreamRoute()) {
        if (routeLocked_) {
          routeLocked_ = false;
          DebugManager::logNetworkError("MESH", "Upstream route lost -> scanning CH 1..13");
        }
        if (lastScanStepAt_ == 0 || (now - lastScanStepAt_ >= Defaults::MESH_CHANNEL_SCAN_STEP_MS)) {
          lastScanStepAt_ = now;
          scanChannel_ = (scanChannel_ >= 13) ? 1 : static_cast<uint8_t>(scanChannel_ + 1);
          setRadioChannel(scanChannel_);
          sendDiscoverProbe();
        }
      }
    } else if (gatewayWifiConnected_) {
      activeChannel_ = static_cast<uint8_t>(WiFi.channel());
    }

    // 4. Periodic or immediate route Beacon broadcast (GATEWAY and synced RELAY)
    const bool canAdvertiseRoute =
        (role_ == MeshRole::GATEWAY && gatewayWifiConnected_ && WiFi.channel() > 0) ||
        (role_ == MeshRole::RELAY && hasUpstreamRoute());

    if (canAdvertiseRoute) {
      const bool duePeriodic = (lastBeaconAt_ == 0) || (now - lastBeaconAt_ >= Defaults::MESH_BEACON_INTERVAL_MS);
      const bool dueImmediate = pendingImmediateBeacon_ && (now - lastImmediateBeaconAt_ >= 120UL);
      if (duePeriodic || dueImmediate) {
        lastBeaconAt_ = now;
        if (dueImmediate) {
          lastImmediateBeaconAt_ = now;
          pendingImmediateBeacon_ = false;
        }
        sendBeacon();
      }
    }

    // 5. Flush queued Gateway -> MQTT JSON packets with pacing (>= 1300 ms gap to respect Adafruit IO 30 msg/min)
    flushGatewayOutbox(now);
  }

  // Periodically send this node's own telemetry over ESP-NOW (used on RELAY and LEAF nodes)
  void publishTelemetryIfDue(uint32_t now,
                             const SensorManager& sensors,
                             const PIRManager& pir,
                             const LEDManager& led,
                             bool cameraEnabledAndOk) {
    if (role_ == MeshRole::GATEWAY) return;
    if (lastTelemetryAt_ != 0 && (now - lastTelemetryAt_ < Defaults::TELEMETRY_PUBLISH_INTERVAL_MS)) return;

    if (sendLocalTelemetry(sensors, pir, led, cameraEnabledAndOk, nullptr)) {
      lastTelemetryAt_ = now;
    } else {
      lastTelemetryAt_ = (now > 2000UL) ? (now - Defaults::TELEMETRY_PUBLISH_INTERVAL_MS + 2000UL) : 1UL;
    }
  }

  void triggerEventPublish(uint32_t now) {
    if (lastTelemetryAt_ == 0) return;
    const uint32_t elapsed = now - lastTelemetryAt_;
    if (elapsed >= 1500UL) {
      lastTelemetryAt_ = 0;
    } else if (Defaults::TELEMETRY_PUBLISH_INTERVAL_MS > 1500UL) {
      lastTelemetryAt_ = now - (Defaults::TELEMETRY_PUBLISH_INTERVAL_MS - (1500UL - elapsed));
    }
  }

  // Originate a multi-hop Telemetry packet carrying `srcNodeId` + sensor readings + optional custom message
  bool sendLocalTelemetry(const SensorManager& sensors,
                          const PIRManager& pir,
                          const LEDManager& led,
                          bool cameraEnabledAndOk,
                          const char* customNote = nullptr) {
    if (!initialized_ && !ensureEspNowInitialized()) return false;

    MeshProto::TelemetryPkt pkt{};
    initHeader(pkt.hdr, MeshProto::PKT_TELEMETRY, Defaults::MESH_DEFAULT_TTL);
    DebugManager::copySafe(pkt.srcNodeId, sizeof(pkt.srcNodeId), nodeId_);
    DebugManager::copySafe(pkt.viaNodeId, sizeof(pkt.viaNodeId), nodeId_);

    const SensorReadings& r = sensors.readings();
    uint8_t flags = 0;
    if (r.tempValid && isfinite(r.temperature)) {
      flags |= MeshProto::FLAG_TEMP_VALID;
      pkt.tempX10 = static_cast<int16_t>(roundf(r.temperature * 10.0f));
    }
    if (r.humiValid && isfinite(r.humidity)) {
      flags |= MeshProto::FLAG_HUMI_VALID;
      pkt.humiX10 = static_cast<uint16_t>(roundf(constrain(r.humidity, 0.0f, 100.0f) * 10.0f));
    }
    if (r.lightValid && isfinite(r.lightLux)) {
      flags |= MeshProto::FLAG_LIGHT_VALID;
      pkt.lightLuxX10 = static_cast<int32_t>(roundf(r.lightLux * 10.0f));
    }
    if (customNote && customNote[0] != '\0') {
      flags |= MeshProto::FLAG_HAS_NOTE;
      DebugManager::copySafe(pkt.customNote, sizeof(pkt.customNote), customNote);
    }
    pkt.flags = flags;

    pkt.motion = pir.isMotionDetected() ? 1U : 0U;
    pkt.batPct = localBatPct_;
    pkt.loadPct = localLoadPct_;
    pkt.ledPct = led.currentLevelPct();
    pkt.lastHopRssi = bestRouteIdx_ >= 0 ? neighbors_[bestRouteIdx_].rssi : -75;
    DebugManager::copySafe(pkt.mode, sizeof(pkt.mode), LEDManager::modeToStr(led.mode()));
    sensors.formatErrorString(cameraEnabledAndOk, pkt.error, sizeof(pkt.error));

    // Record own packet in dedup cache so we never re-forward our own echoed frame
    rememberPacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType);

    const bool ok = sendUpstreamFrame(reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt), pkt.srcNodeId, pkt.hdr.seqId);
    if (ok) {
      ++txPackets_;
      DebugManager::log("MESH-TX", "Sent TELEMETRY seq=%u src=%s -> %s (CH=%u, ttl=%u%s%s)",
                        pkt.hdr.seqId,
                        pkt.srcNodeId,
                        bestRouteIdx_ >= 0 ? neighbors_[bestRouteIdx_].nodeId : "BROADCAST",
                        currentChannel(),
                        pkt.hdr.ttl,
                        (flags & MeshProto::FLAG_HAS_NOTE) ? ", note=" : "",
                        (flags & MeshProto::FLAG_HAS_NOTE) ? pkt.customNote : "");
    }
    return ok;
  }

  // Originate a multi-hop Control command from GATEWAY into the ESP-NOW mesh
  bool sendControlToMesh(const char* targetNodeId, const char* jsonPayload) {
    if (!initialized_ && !ensureEspNowInitialized()) return false;
    if (!targetNodeId || !jsonPayload) return false;

    MeshProto::ControlPkt pkt{};
    initHeader(pkt.hdr, MeshProto::PKT_CONTROL, Defaults::MESH_DEFAULT_TTL);
    DebugManager::copySafe(pkt.srcNodeId, sizeof(pkt.srcNodeId), nodeId_);
    DebugManager::copySafe(pkt.targetNodeId, sizeof(pkt.targetNodeId), targetNodeId);
    compactControlJson(pkt.jsonPayload, sizeof(pkt.jsonPayload), jsonPayload);

    rememberPacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType);

    // Always broadcast PKT_CONTROL so both 1-hop neighbors and multi-hop RELAYs receive and route it
    ensurePeer(BROADCAST_MAC);
    const esp_err_t err = esp_now_send(BROADCAST_MAC, reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt));
    if (err == ESP_OK) {
      ++txPackets_;
      DebugManager::log("MESH-TX", "Dispatched CONTROL seq=%u target=%s payload=%s",
                        pkt.hdr.seqId, pkt.targetNodeId, pkt.jsonPayload);
      return true;
    }
    DebugManager::logNetworkError("MESH-TX", "CONTROL send failed (0x%X)", static_cast<unsigned>(err));
    return false;
  }

  MeshRole role() const { return role_; }
  bool hasUpstreamRoute() const { return role_ == MeshRole::GATEWAY || bestRouteIdx_ >= 0; }
  uint8_t currentChannel() const {
    const int32_t ch = WiFi.channel();
    return (ch > 0) ? static_cast<uint8_t>(ch) : activeChannel_;
  }
  uint8_t hopsToGateway() const {
    if (role_ == MeshRole::GATEWAY) return 0;
    return (bestRouteIdx_ >= 0) ? static_cast<uint8_t>(neighbors_[bestRouteIdx_].hopsToGateway + 1U) : 0xFF;
  }
  const char* nextHopNodeId() const {
    if (role_ == MeshRole::GATEWAY) return "SELF(GATEWAY)";
    return (bestRouteIdx_ >= 0) ? neighbors_[bestRouteIdx_].nodeId : "NONE";
  }
  int nextHopRssi() const {
    return (bestRouteIdx_ >= 0) ? neighbors_[bestRouteIdx_].rssi : -95;
  }

  void printStatus() const {
    const uint32_t now = millis();
    size_t activePeers = 0;
    for (size_t i = 0; i < MAX_NEIGHBORS; ++i) {
      if (neighbors_[i].used && (now - neighbors_[i].lastSeenAt <= Defaults::MESH_ROUTE_TIMEOUT_MS)) {
        ++activePeers;
      }
    }

    DebugManager::log("MESH",
                      "Role=%s NodeID=%s CH=%u HopsToGW=%u NextHop=%s Cost=%.2f ActiveNeighbors=%u "
                      "| TX=%lu RX=%lu FWD=%lu DROP_DUP=%lu DROP_TTL=%lu",
                      roleToStr(role_),
                      nodeId_,
                      currentChannel(),
                      hopsToGateway(),
                      nextHopNodeId(),
                      (bestRouteIdx_ >= 0) ? bestRouteCost_ : 0.0f,
                      static_cast<unsigned>(activePeers),
                      static_cast<unsigned long>(txPackets_),
                      static_cast<unsigned long>(rxPackets_),
                      static_cast<unsigned long>(fwdPackets_),
                      static_cast<unsigned long>(dupDropped_),
                      static_cast<unsigned long>(ttlDropped_));

    for (size_t i = 0; i < MAX_NEIGHBORS; ++i) {
      if (!neighbors_[i].used) continue;
      const uint32_t ageMs = now - neighbors_[i].lastSeenAt;
      const bool alive = ageMs <= Defaults::MESH_ROUTE_TIMEOUT_MS;
      DebugManager::log("MESH-NBR",
                        "  [%c] %s (%02X:%02X:%02X:%02X:%02X:%02X) role=%s ch=%u hopsToGW=%u "
                        "rssi=%d dBm bat=%u%% load=%u%% cost=%.2f age=%lus %s",
                        (static_cast<int>(i) == bestRouteIdx_) ? '*' : ' ',
                        neighbors_[i].nodeId,
                        neighbors_[i].mac[0], neighbors_[i].mac[1], neighbors_[i].mac[2],
                        neighbors_[i].mac[3], neighbors_[i].mac[4], neighbors_[i].mac[5],
                        roleToStr(static_cast<MeshRole>(neighbors_[i].role)),
                        neighbors_[i].channel,
                        neighbors_[i].hopsToGateway,
                        neighbors_[i].rssi,
                        neighbors_[i].batPct,
                        neighbors_[i].loadPct,
                        computeNeighborTotalCost(neighbors_[i]),
                        static_cast<unsigned long>(ageMs / 1000UL),
                        alive ? "ONLINE" : "STALE");
    }
  }

 private:
  static constexpr size_t RX_QUEUE_SIZE = 16;
  static constexpr size_t DEDUP_CACHE_SIZE = 48;
  static constexpr size_t MAX_NEIGHBORS = 12;
  static constexpr size_t GW_OUTBOX_SIZE = 8;
  static constexpr uint8_t BROADCAST_MAC[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

  struct RawRxFrame {
    uint8_t srcMac[6];
    int8_t rssi;
    uint8_t len;
    uint8_t data[ESP_NOW_MAX_DATA_LEN];
  };

  struct RawTxStatus {
    uint8_t dstMac[6];
    bool ok;
  };

  struct DedupEntry {
    bool used = false;
    uint32_t srcHash = 0;
    uint16_t seqId = 0;
    uint8_t pktType = 0;
    uint32_t seenAt = 0;
  };

  struct NeighborEntry {
    bool used = false;
    uint8_t mac[6] = {};
    char nodeId[24] = {};
    char rootGwId[24] = {};
    uint8_t role = 0;
    uint8_t hopsToGateway = 0xFF;
    uint8_t channel = 1;
    uint8_t batPct = 100;
    uint8_t loadPct = 20;
    int8_t rssi = -75;
    float upstreamCost = 0.0f;
    uint8_t txFailCount = 0;
    uint32_t lastSeenAt = 0;
  };

  void initHeader(MeshProto::MeshHeader& hdr, uint8_t pktType, uint8_t ttl) {
    hdr.magic[0] = MeshProto::MAGIC_0;
    hdr.magic[1] = MeshProto::MAGIC_1;
    hdr.version = MeshProto::VERSION;
    hdr.pktType = pktType;
    hdr.seqId = ++seqCounter_;
    if (hdr.seqId == 0) hdr.seqId = ++seqCounter_;
    hdr.ttl = ttl;
    hdr.hopCount = 0;
  }

  static uint32_t fnv1a32(const char* s) {
    uint32_t h = 2166136261UL;
    while (s && *s) {
      h ^= static_cast<uint8_t>(*s++);
      h *= 16777619UL;
    }
    return h;
  }

  bool isDuplicatePacket(const char* srcNodeId, uint16_t seqId, uint8_t pktType, uint32_t now) const {
    if (strcmp(srcNodeId, nodeId_) == 0) return true;  // Never accept our own echoed packet
    const uint32_t h = fnv1a32(srcNodeId);
    for (size_t i = 0; i < DEDUP_CACHE_SIZE; ++i) {
      if (dedup_[i].used &&
          dedup_[i].srcHash == h &&
          dedup_[i].seqId == seqId &&
          dedup_[i].pktType == pktType &&
          (now - dedup_[i].seenAt <= 60000UL)) {
        return true;
      }
    }
    return false;
  }

  void rememberPacket(const char* srcNodeId, uint16_t seqId, uint8_t pktType) {
    dedup_[dedupHead_].used = true;
    dedup_[dedupHead_].srcHash = fnv1a32(srcNodeId);
    dedup_[dedupHead_].seqId = seqId;
    dedup_[dedupHead_].pktType = pktType;
    dedup_[dedupHead_].seenAt = millis();
    dedupHead_ = (dedupHead_ + 1) % DEDUP_CACHE_SIZE;
  }

  void setRadioChannel(uint8_t ch) {
    if (ch < 1 || ch > 13) return;
    esp_wifi_set_promiscuous(true);
    esp_wifi_set_channel(ch, WIFI_SECOND_CHAN_NONE);
    esp_wifi_set_promiscuous(false);
    activeChannel_ = ch;
  }

  bool ensurePeer(const uint8_t mac[6]) {
    if (esp_now_is_peer_exist(mac)) return true;

    esp_now_peer_num_t num{};
    if (esp_now_get_peer_num(&num) == ESP_OK && num.total_num >= ESP_NOW_MAX_TOTAL_PEER_NUM - 1) {
      // Evict oldest stale neighbor peer (never evict broadcast or current best next-hop)
      for (size_t i = 0; i < MAX_NEIGHBORS; ++i) {
        if (neighbors_[i].used && static_cast<int>(i) != bestRouteIdx_ && esp_now_is_peer_exist(neighbors_[i].mac)) {
          esp_now_del_peer(neighbors_[i].mac);
          break;
        }
      }
    }

    esp_now_peer_info_t peer{};
    memcpy(peer.peer_addr, mac, 6);
    peer.channel = 0;  // 0 = always follow current active STA channel
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    return esp_now_add_peer(&peer) == ESP_OK;
  }

  // Cost formula synchronized with SYSTEM_DESIGN.md & backend/services/routingService.js:
  //   Cost = upstreamCost + 1.0*Hop + 2.0*(1 - Bat/100) + 1.5*(1 - RssiNorm) + 1.0*(Load/100) + penalty
  static float computeNeighborTotalCost(const NeighborEntry& n) {
    if (n.hopsToGateway >= Defaults::MESH_MAX_HOPS) return 9999.0f;
    const float hopTerm = 1.0f;
    const float batNorm = constrain(static_cast<float>(n.batPct) / 100.0f, 0.0f, 1.0f);
    const float batTerm = 2.0f * (1.0f - batNorm) + ((n.batPct < 20U) ? 3.0f : 0.0f);
    const float rssiNorm = constrain((static_cast<float>(n.rssi) + 95.0f) / 60.0f, 0.0f, 1.0f);
    const float rssiTerm = 1.5f * (1.0f - rssiNorm);
    const float loadTerm = 1.0f * constrain(static_cast<float>(n.loadPct) / 100.0f, 0.0f, 1.0f);
    const float failPenalty = static_cast<float>(n.txFailCount) * 1.25f;
    return n.upstreamCost + hopTerm + batTerm + rssiTerm + loadTerm + failPenalty;
  }

  void refreshBestRoute(uint32_t now) {
    if (role_ == MeshRole::GATEWAY) {
      bestRouteIdx_ = -1;
      bestRouteCost_ = 0.0f;
      return;
    }

    int bestIdx = -1;
    float bestCost = 9999.0f;
    for (size_t i = 0; i < MAX_NEIGHBORS; ++i) {
      if (!neighbors_[i].used) continue;
      if (now - neighbors_[i].lastSeenAt > Defaults::MESH_ROUTE_TIMEOUT_MS) continue;
      if (neighbors_[i].hopsToGateway >= Defaults::MESH_MAX_HOPS) continue;
      if (neighbors_[i].txFailCount >= 5) continue;

      const float c = computeNeighborTotalCost(neighbors_[i]);
      if (c < bestCost) {
        bestCost = c;
        bestIdx = static_cast<int>(i);
      }
    }

    const int prevIdx = bestRouteIdx_;
    bestRouteIdx_ = bestIdx;
    bestRouteCost_ = (bestIdx >= 0) ? bestCost : 9999.0f;

    if (bestIdx >= 0) {
      const NeighborEntry& best = neighbors_[bestIdx];
      if (best.channel >= 1 && best.channel <= 13 && currentChannel() != best.channel) {
        setRadioChannel(best.channel);
      }
      ensurePeer(best.mac);
      if (!routeLocked_ || prevIdx != bestIdx) {
        routeLocked_ = true;
        DebugManager::log("MESH",
                          "Route locked | NextHop=%s (%02X:%02X:%02X:%02X:%02X:%02X) CH=%u HopsToGW=%u RSSI=%d dBm Cost=%.2f",
                          best.nodeId,
                          best.mac[0], best.mac[1], best.mac[2],
                          best.mac[3], best.mac[4], best.mac[5],
                          best.channel,
                          static_cast<unsigned>(best.hopsToGateway + 1U),
                          best.rssi,
                          bestCost);
      }
    }
  }

  NeighborEntry* upsertNeighbor(const uint8_t mac[6], const char* srcNodeId, int8_t rssi, uint32_t now) {
    int freeSlot = -1;
    int oldestSlot = 0;
    uint32_t oldestAge = 0;

    for (size_t i = 0; i < MAX_NEIGHBORS; ++i) {
      if (neighbors_[i].used) {
        if (memcmp(neighbors_[i].mac, mac, 6) == 0 ||
            (srcNodeId[0] != '\0' && strcmp(neighbors_[i].nodeId, srcNodeId) == 0)) {
          memcpy(neighbors_[i].mac, mac, 6);
          if (srcNodeId[0] != '\0') {
            DebugManager::copySafe(neighbors_[i].nodeId, sizeof(neighbors_[i].nodeId), srcNodeId);
          }
          neighbors_[i].rssi = static_cast<int8_t>((neighbors_[i].rssi * 3 + rssi) / 4);
          neighbors_[i].lastSeenAt = now;
          return &neighbors_[i];
        }
        const uint32_t age = now - neighbors_[i].lastSeenAt;
        if (age >= oldestAge) {
          oldestAge = age;
          oldestSlot = static_cast<int>(i);
        }
      } else if (freeSlot < 0) {
        freeSlot = static_cast<int>(i);
      }
    }

    const int slot = (freeSlot >= 0) ? freeSlot : oldestSlot;
    NeighborEntry& n = neighbors_[slot];
    n = NeighborEntry{};
    n.used = true;
    memcpy(n.mac, mac, 6);
    DebugManager::copySafe(n.nodeId, sizeof(n.nodeId), srcNodeId);
    n.rssi = rssi;
    n.channel = currentChannel();
    n.lastSeenAt = now;
    return &n;
  }

  void sendDiscoverProbe() {
    MeshProto::DiscoverPkt pkt{};
    initHeader(pkt.hdr, MeshProto::PKT_DISCOVER, 1);
    DebugManager::copySafe(pkt.srcNodeId, sizeof(pkt.srcNodeId), nodeId_);
    pkt.role = static_cast<uint8_t>(role_);
    pkt.scanChannel = currentChannel();
    esp_now_send(BROADCAST_MAC, reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt));
  }

  void sendBeacon() {
    MeshProto::BeaconPkt pkt{};
    initHeader(pkt.hdr, MeshProto::PKT_BEACON, 1);
    DebugManager::copySafe(pkt.srcNodeId, sizeof(pkt.srcNodeId), nodeId_);
    pkt.role = static_cast<uint8_t>(role_);
    pkt.wifiChannel = currentChannel();
    pkt.batPct = localBatPct_;
    pkt.loadPct = localLoadPct_;

    if (role_ == MeshRole::GATEWAY) {
      DebugManager::copySafe(pkt.rootGwId, sizeof(pkt.rootGwId), nodeId_);
      pkt.hopsToGateway = 0;
      pkt.routeCostX100 = 0;
    } else if (bestRouteIdx_ >= 0) {
      DebugManager::copySafe(pkt.rootGwId, sizeof(pkt.rootGwId), neighbors_[bestRouteIdx_].rootGwId);
      pkt.hopsToGateway = static_cast<uint8_t>(neighbors_[bestRouteIdx_].hopsToGateway + 1U);
      pkt.routeCostX100 = static_cast<uint16_t>(constrain(bestRouteCost_ * 100.0f, 0.0f, 60000.0f));
    } else {
      return;
    }

    esp_now_send(BROADCAST_MAC, reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt));
  }

  bool sendUpstreamFrame(const uint8_t* data, size_t len, const char* srcId, uint16_t seqId) {
    if (bestRouteIdx_ >= 0) {
      NeighborEntry& nh = neighbors_[bestRouteIdx_];
      ensurePeer(nh.mac);
      if (esp_now_send(nh.mac, data, len) == ESP_OK) {
        return true;
      }
      ++nh.txFailCount;
    }
    // Fallback to broadcast so any nearby Relay or Gateway on the active channel can still pick it up
    ensurePeer(BROADCAST_MAC);
    const esp_err_t err = esp_now_send(BROADCAST_MAC, data, len);
    if (err != ESP_OK) {
      DebugManager::logNetworkError("MESH-TX", "Failed sending pkt src=%s seq=%u (0x%X)",
                                    srcId, seqId, static_cast<unsigned>(err));
      return false;
    }
    return true;
  }

  void sendAckUpstream(const char* cmdId, bool ok) {
    if (!cmdId || cmdId[0] == '\0') return;
    MeshProto::AckPkt pkt{};
    initHeader(pkt.hdr, MeshProto::PKT_ACK, Defaults::MESH_DEFAULT_TTL);
    DebugManager::copySafe(pkt.srcNodeId, sizeof(pkt.srcNodeId), nodeId_);
    DebugManager::copySafe(pkt.viaNodeId, sizeof(pkt.viaNodeId), nodeId_);
    DebugManager::copySafe(pkt.cmdId, sizeof(pkt.cmdId), cmdId);
    pkt.ok = ok ? 1U : 0U;

    rememberPacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType);
    if (sendUpstreamFrame(reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt), pkt.srcNodeId, pkt.hdr.seqId)) {
      ++txPackets_;
    }
  }

  void enqueueGatewayJson(const char* json) {
    if (!json || json[0] == '\0') return;
    if (gwOutCount_ >= GW_OUTBOX_SIZE) {
      // Drop oldest to keep freshest telemetry
      gwOutTail_ = (gwOutTail_ + 1) % GW_OUTBOX_SIZE;
      --gwOutCount_;
    }
    DebugManager::copySafe(gwOutbox_[gwOutHead_], sizeof(gwOutbox_[0]), json);
    gwOutHead_ = (gwOutHead_ + 1) % GW_OUTBOX_SIZE;
    ++gwOutCount_;
  }

  void flushGatewayOutbox(uint32_t now) {
    if (role_ != MeshRole::GATEWAY || gwOutCount_ == 0 || !gwSinkFn_) return;
    if (lastGwForwardAt_ != 0 && (now - lastGwForwardAt_ < 1300UL)) return;

    if (gwSinkFn_(gwOutbox_[gwOutTail_])) {
      lastGwForwardAt_ = now;
      gwOutTail_ = (gwOutTail_ + 1) % GW_OUTBOX_SIZE;
      --gwOutCount_;
    }
  }

  // Strip redundant `"ts":1234567890123` field from backend MQTT JSON so payload fits cleanly in 194B
  static void compactControlJson(char* dst, size_t cap, const char* src) {
    const char* tsPos = strstr(src, ",\"ts\":");
    if (!tsPos) {
      DebugManager::copySafe(dst, cap, src);
      return;
    }
    const char* p = tsPos + 6;
    while (*p == ' ' || (*p >= '0' && *p <= '9')) ++p;
    const size_t prefixLen = static_cast<size_t>(tsPos - src);
    if (prefixLen + strlen(p) + 1 <= cap) {
      memcpy(dst, src, prefixLen);
      strcpy(dst + prefixLen, p);
    } else {
      DebugManager::copySafe(dst, cap, src);
    }
  }

  static void sanitizeJsonStr(char* dst, size_t cap, const char* src, size_t maxSrcLen) {
    if (cap == 0) return;
    size_t j = 0;
    for (size_t i = 0; i < maxSrcLen && src[i] != '\0' && j < cap - 1; ++i) {
      const char c = src[i];
      if (c == '"' || c == '\\') {
        dst[j++] = '_';
      } else if (static_cast<unsigned char>(c) >= 32) {
        dst[j++] = c;
      }
    }
    dst[j] = '\0';
  }

  void drainRxQueue(uint32_t now) {
    while (true) {
      RawTxStatus txEv{};
      bool hasTx = false;
      portENTER_CRITICAL(&rxMux_);
      if (txStatCount_ > 0) {
        txEv = txStatQueue_[txStatTail_];
        txStatTail_ = (txStatTail_ + 1) % RX_QUEUE_SIZE;
        --txStatCount_;
        hasTx = true;
      }
      portEXIT_CRITICAL(&rxMux_);
      if (!hasTx) break;
      applyTxStatusOnCore1(txEv.dstMac, txEv.ok);
    }

    RawRxFrame frame{};
    while (true) {
      bool hasFrame = false;
      portENTER_CRITICAL(&rxMux_);
      if (rxCount_ > 0) {
        frame = rxQueue_[rxTail_];
        rxTail_ = (rxTail_ + 1) % RX_QUEUE_SIZE;
        --rxCount_;
        hasFrame = true;
      }
      portEXIT_CRITICAL(&rxMux_);

      if (!hasFrame) break;
      processFrame(frame, now);
    }
  }

  void processFrame(const RawRxFrame& frame, uint32_t now) {
    if (frame.len < sizeof(MeshProto::MeshHeader)) return;

    MeshProto::MeshHeader hdr{};
    memcpy(&hdr, frame.data, sizeof(hdr));
    if (hdr.magic[0] != MeshProto::MAGIC_0 || hdr.magic[1] != MeshProto::MAGIC_1 || hdr.version != MeshProto::VERSION) {
      return;
    }

    ++rxPackets_;

    switch (hdr.pktType) {
      case MeshProto::PKT_DISCOVER:
        handleDiscover(frame, now);
        break;
      case MeshProto::PKT_BEACON:
        handleBeacon(frame, now);
        break;
      case MeshProto::PKT_TELEMETRY:
        handleTelemetry(frame, now);
        break;
      case MeshProto::PKT_CONTROL:
        handleControl(frame, now);
        break;
      case MeshProto::PKT_ACK:
        handleAck(frame, now);
        break;
      default:
        break;
    }
  }

  void handleDiscover(const RawRxFrame& frame, uint32_t now) {
    if (frame.len < sizeof(MeshProto::DiscoverPkt)) return;
    MeshProto::DiscoverPkt pkt{};
    memcpy(&pkt, frame.data, sizeof(pkt));
    pkt.srcNodeId[sizeof(pkt.srcNodeId) - 1] = '\0';
    if (strcmp(pkt.srcNodeId, nodeId_) == 0) return;

    NeighborEntry* n = upsertNeighbor(frame.srcMac, pkt.srcNodeId, frame.rssi, now);
    if (n) n->role = pkt.role;

    // Reply quickly with a Beacon so the scanning node locks onto our channel immediately
    if ((role_ == MeshRole::GATEWAY && gatewayWifiConnected_) ||
        (role_ == MeshRole::RELAY && hasUpstreamRoute())) {
      pendingImmediateBeacon_ = true;
    }
  }

  void handleBeacon(const RawRxFrame& frame, uint32_t now) {
    if (frame.len < sizeof(MeshProto::BeaconPkt)) return;
    MeshProto::BeaconPkt pkt{};
    memcpy(&pkt, frame.data, sizeof(pkt));
    pkt.srcNodeId[sizeof(pkt.srcNodeId) - 1] = '\0';
    pkt.rootGwId[sizeof(pkt.rootGwId) - 1] = '\0';
    if (strcmp(pkt.srcNodeId, nodeId_) == 0) return;
    // Split-horizon loop guard: ignore beacons whose root or upstream is ourselves
    if (strcmp(pkt.rootGwId, nodeId_) == 0) return;

    NeighborEntry* n = upsertNeighbor(frame.srcMac, pkt.srcNodeId, frame.rssi, now);
    if (!n) return;

    n->role = pkt.role;
    n->hopsToGateway = pkt.hopsToGateway;
    n->channel = (pkt.wifiChannel >= 1 && pkt.wifiChannel <= 13) ? pkt.wifiChannel : currentChannel();
    n->batPct = pkt.batPct;
    n->loadPct = pkt.loadPct;
    n->upstreamCost = static_cast<float>(pkt.routeCostX100) / 100.0f;
    n->txFailCount = 0;
    DebugManager::copySafe(n->rootGwId, sizeof(n->rootGwId), pkt.rootGwId);
  }

  void handleTelemetry(const RawRxFrame& frame, uint32_t now) {
    if (frame.len < sizeof(MeshProto::TelemetryPkt)) return;
    MeshProto::TelemetryPkt pkt{};
    memcpy(&pkt, frame.data, sizeof(pkt));
    pkt.srcNodeId[sizeof(pkt.srcNodeId) - 1] = '\0';
    pkt.viaNodeId[sizeof(pkt.viaNodeId) - 1] = '\0';
    pkt.mode[sizeof(pkt.mode) - 1] = '\0';
    pkt.error[sizeof(pkt.error) - 1] = '\0';
    pkt.customNote[sizeof(pkt.customNote) - 1] = '\0';

    // Update 1-hop sender neighbor link RSSI
    upsertNeighbor(frame.srcMac, pkt.viaNodeId[0] ? pkt.viaNodeId : pkt.srcNodeId, frame.rssi, now);

    // 1. Anti-duplication check on (srcNodeId, seqId, PKT_TELEMETRY)
    if (isDuplicatePacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType, now)) {
      ++dupDropped_;
      return;
    }
    rememberPacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType);

    pkt.hdr.hopCount = static_cast<uint8_t>(pkt.hdr.hopCount + 1U);
    pkt.lastHopRssi = frame.rssi;

    // 2. If this node is the GATEWAY -> consume & forward to Adafruit IO MQTT / Web Dashboard
    if (role_ == MeshRole::GATEWAY) {
      char srcId[24], viaId[24], modeStr[16], errStr[28], noteStr[52];
      sanitizeJsonStr(srcId, sizeof(srcId), pkt.srcNodeId, sizeof(pkt.srcNodeId));
      sanitizeJsonStr(viaId, sizeof(viaId), pkt.viaNodeId, sizeof(pkt.viaNodeId));
      sanitizeJsonStr(modeStr, sizeof(modeStr), pkt.mode, sizeof(pkt.mode));
      sanitizeJsonStr(errStr, sizeof(errStr), pkt.error, sizeof(pkt.error));
      sanitizeJsonStr(noteStr, sizeof(noteStr), pkt.customNote, sizeof(pkt.customNote));

      char optionalFields[160] = {};
      size_t off = 0;
      if (pkt.flags & MeshProto::FLAG_TEMP_VALID) {
        off += snprintf(optionalFields + off, sizeof(optionalFields) - off,
                        ",\"temp\":%.1f", static_cast<float>(pkt.tempX10) / 10.0f);
      }
      if (pkt.flags & MeshProto::FLAG_HUMI_VALID) {
        off += snprintf(optionalFields + off, sizeof(optionalFields) - off,
                        ",\"humi\":%.1f", static_cast<float>(pkt.humiX10) / 10.0f);
      }
      if (pkt.flags & MeshProto::FLAG_LIGHT_VALID) {
        off += snprintf(optionalFields + off, sizeof(optionalFields) - off,
                        ",\"light\":%.1f", static_cast<float>(pkt.lightLuxX10) / 10.0f);
      }
      if ((pkt.flags & MeshProto::FLAG_HAS_NOTE) && noteStr[0] != '\0') {
        off += snprintf(optionalFields + off, sizeof(optionalFields) - off,
                        ",\"note\":\"%s\"", noteStr);
      }

      char json[416];
      snprintf(json, sizeof(json),
               "{\"nodeId\":\"%s\"%s,\"motion\":%u,\"bat\":%u,\"rssi\":%d,"
               "\"load\":%u,\"mode\":\"%s\",\"ledLevel\":%u,\"error\":\"%s\","
               "\"via\":\"%s\",\"hops\":%u}",
               srcId,
               optionalFields,
               pkt.motion,
               pkt.batPct,
               static_cast<int>(pkt.lastHopRssi),
               pkt.loadPct,
               modeStr[0] ? modeStr : "AUTO",
               pkt.ledPct,
               errStr[0] ? errStr : "OK",
               viaId[0] ? viaId : srcId,
               pkt.hdr.hopCount);

      DebugManager::log("MESH-GW",
                        "Recv multi-hop TELEMETRY | src=%s via=%s seq=%u hops=%u rssi=%d dBm%s%s",
                        srcId, viaId, pkt.hdr.seqId, pkt.hdr.hopCount, frame.rssi,
                        noteStr[0] ? " note=" : "", noteStr[0] ? noteStr : "");
      enqueueGatewayJson(json);
      return;
    }

    // 3. If this node is a RELAY -> decrement TTL, stamp `viaNodeId = nodeId_`, and forward upstream!
    if (role_ == MeshRole::RELAY) {
      if (pkt.hdr.ttl <= 1) {
        ++ttlDropped_;
        DebugManager::logNetworkError("MESH-FWD", "Dropped TELEMETRY src=%s seq=%u (TTL expired)",
                                      pkt.srcNodeId, pkt.hdr.seqId);
        return;
      }
      pkt.hdr.ttl = static_cast<uint8_t>(pkt.hdr.ttl - 1U);
      DebugManager::copySafe(pkt.viaNodeId, sizeof(pkt.viaNodeId), nodeId_);

      if (sendUpstreamFrame(reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt), pkt.srcNodeId, pkt.hdr.seqId)) {
        ++fwdPackets_;
        DebugManager::log("MESH-FWD",
                          "Forwarded TELEMETRY | src=%s -> next=%s seq=%u hop=%u ttl=%u rssi=%d dBm",
                          pkt.srcNodeId, nextHopNodeId(), pkt.hdr.seqId, pkt.hdr.hopCount, pkt.hdr.ttl, frame.rssi);
      }
    }
  }

  void handleControl(const RawRxFrame& frame, uint32_t now) {
    if (frame.len < sizeof(MeshProto::ControlPkt)) return;
    MeshProto::ControlPkt pkt{};
    memcpy(&pkt, frame.data, sizeof(pkt));
    pkt.srcNodeId[sizeof(pkt.srcNodeId) - 1] = '\0';
    pkt.targetNodeId[sizeof(pkt.targetNodeId) - 1] = '\0';
    pkt.jsonPayload[sizeof(pkt.jsonPayload) - 1] = '\0';

    if (isDuplicatePacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType, now)) {
      ++dupDropped_;
      return;
    }
    rememberPacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType);
    pkt.hdr.hopCount = static_cast<uint8_t>(pkt.hdr.hopCount + 1U);

    const bool isForMe = (strcmp(pkt.targetNodeId, nodeId_) == 0) || (strcmp(pkt.targetNodeId, "*") == 0);
    if (isForMe && role_ != MeshRole::GATEWAY && localCtrlFn_) {
      char cmdId[32] = {};
      const bool ok = localCtrlFn_(pkt.jsonPayload, cmdId, sizeof(cmdId));
      DebugManager::log("MESH-CTRL", "Applied command from %s (hops=%u, ok=%d): %s",
                        pkt.srcNodeId, pkt.hdr.hopCount, ok ? 1 : 0, pkt.jsonPayload);
      if (cmdId[0] != '\0') {
        sendAckUpstream(cmdId, ok);
      }
      if (strcmp(pkt.targetNodeId, nodeId_) == 0) {
        // Schedule updated telemetry 250ms after PKT_ACK so ACK and TELEMETRY frames don't collide
        lastTelemetryAt_ = (now > Defaults::TELEMETRY_PUBLISH_INTERVAL_MS)
                               ? (now - Defaults::TELEMETRY_PUBLISH_INTERVAL_MS + 250UL)
                               : 1UL;
        return;
      }
    }

    // RELAY forwards control packet downstream if not exclusively consumed by itself
    if (role_ == MeshRole::RELAY) {
      if (pkt.hdr.ttl <= 1) {
        ++ttlDropped_;
        return;
      }
      pkt.hdr.ttl = static_cast<uint8_t>(pkt.hdr.ttl - 1U);
      if (esp_now_send(BROADCAST_MAC, reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt)) == ESP_OK) {
        ++fwdPackets_;
        DebugManager::log("MESH-FWD", "Forwarded CONTROL seq=%u target=%s ttl=%u",
                          pkt.hdr.seqId, pkt.targetNodeId, pkt.hdr.ttl);
      }
    }
  }

  void handleAck(const RawRxFrame& frame, uint32_t now) {
    if (frame.len < sizeof(MeshProto::AckPkt)) return;
    MeshProto::AckPkt pkt{};
    memcpy(&pkt, frame.data, sizeof(pkt));
    pkt.srcNodeId[sizeof(pkt.srcNodeId) - 1] = '\0';
    pkt.viaNodeId[sizeof(pkt.viaNodeId) - 1] = '\0';
    pkt.cmdId[sizeof(pkt.cmdId) - 1] = '\0';

    if (isDuplicatePacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType, now)) {
      ++dupDropped_;
      return;
    }
    rememberPacket(pkt.srcNodeId, pkt.hdr.seqId, pkt.hdr.pktType);
    pkt.hdr.hopCount = static_cast<uint8_t>(pkt.hdr.hopCount + 1U);

    if (role_ == MeshRole::GATEWAY) {
      char srcId[24], cmdId[36];
      sanitizeJsonStr(srcId, sizeof(srcId), pkt.srcNodeId, sizeof(pkt.srcNodeId));
      sanitizeJsonStr(cmdId, sizeof(cmdId), pkt.cmdId, sizeof(pkt.cmdId));
      char ackJson[180];
      snprintf(ackJson, sizeof(ackJson),
               "{\"type\":\"ack\",\"nodeId\":\"%s\",\"cmdId\":\"%s\",\"ok\":%s,\"hops\":%u}",
               srcId, cmdId, pkt.ok ? "true" : "false", pkt.hdr.hopCount);
      DebugManager::log("MESH-GW", "Recv multi-hop ACK | src=%s cmdId=%s hops=%u", srcId, cmdId, pkt.hdr.hopCount);
      enqueueGatewayJson(ackJson);
      return;
    }

    if (role_ == MeshRole::RELAY) {
      if (pkt.hdr.ttl <= 1) {
        ++ttlDropped_;
        return;
      }
      pkt.hdr.ttl = static_cast<uint8_t>(pkt.hdr.ttl - 1U);
      DebugManager::copySafe(pkt.viaNodeId, sizeof(pkt.viaNodeId), nodeId_);
      if (sendUpstreamFrame(reinterpret_cast<const uint8_t*>(&pkt), sizeof(pkt), pkt.srcNodeId, pkt.hdr.seqId)) {
        ++fwdPackets_;
      }
    }
  }

  // ---- Wi-Fi Task Callbacks (Core 0): minimal memcpy only, ZERO Serial/MQTT/I2C calls! ----
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 0, 0)
  static void onDataRecvStatic(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    if (!instance_ || !info || !info->src_addr || !data || len <= 0 || len > ESP_NOW_MAX_DATA_LEN) return;
    const int8_t rssi = info->rx_ctrl ? static_cast<int8_t>(info->rx_ctrl->rssi) : -75;
    instance_->enqueueRxFromIsr(info->src_addr, rssi, data, static_cast<uint8_t>(len));
  }

  static void onDataSentStatic(const esp_now_send_info_t* txInfo, esp_now_send_status_t status) {
    if (!instance_ || !txInfo || !txInfo->des_addr) return;
    instance_->recordTxStatus(txInfo->des_addr, status == ESP_NOW_SEND_SUCCESS);
  }
#else
  static void onDataRecvStatic(const uint8_t* mac, const uint8_t* data, int len) {
    if (!instance_ || !mac || !data || len <= 0 || len > ESP_NOW_MAX_DATA_LEN) return;
    instance_->enqueueRxFromIsr(mac, -70, data, static_cast<uint8_t>(len));
  }

  static void onDataSentStatic(const uint8_t* mac, esp_now_send_status_t status) {
    if (!instance_ || !mac) return;
    instance_->recordTxStatus(mac, status == ESP_NOW_SEND_SUCCESS);
  }
#endif

  void enqueueRxFromIsr(const uint8_t srcMac[6], int8_t rssi, const uint8_t* data, uint8_t len) {
    portENTER_CRITICAL(&rxMux_);
    if (rxCount_ < RX_QUEUE_SIZE) {
      RawRxFrame& slot = rxQueue_[rxHead_];
      memcpy(slot.srcMac, srcMac, 6);
      slot.rssi = rssi;
      slot.len = len;
      memcpy(slot.data, data, len);
      rxHead_ = (rxHead_ + 1) % RX_QUEUE_SIZE;
      ++rxCount_;
    }
    portEXIT_CRITICAL(&rxMux_);
  }

  void recordTxStatus(const uint8_t dstMac[6], bool ok) {
    if (memcmp(dstMac, BROADCAST_MAC, 6) == 0) return;
    portENTER_CRITICAL(&rxMux_);
    if (txStatCount_ < RX_QUEUE_SIZE) {
      memcpy(txStatQueue_[txStatHead_].dstMac, dstMac, 6);
      txStatQueue_[txStatHead_].ok = ok;
      txStatHead_ = (txStatHead_ + 1) % RX_QUEUE_SIZE;
      ++txStatCount_;
    }
    portEXIT_CRITICAL(&rxMux_);
  }

  void applyTxStatusOnCore1(const uint8_t dstMac[6], bool ok) {
    for (size_t i = 0; i < MAX_NEIGHBORS; ++i) {
      if (neighbors_[i].used && memcmp(neighbors_[i].mac, dstMac, 6) == 0) {
        if (ok) {
          neighbors_[i].txFailCount = 0;
        } else if (neighbors_[i].txFailCount < 10) {
          ++neighbors_[i].txFailCount;
        }
        break;
      }
    }
  }

  inline static ESPNowMeshManager* instance_ = nullptr;

  char nodeId_[40] = {};
  MeshRole role_ = MeshRole::GATEWAY;
  bool initialized_ = false;
  bool gatewayWifiConnected_ = false;
  bool routeLocked_ = false;
  bool pendingImmediateBeacon_ = false;

  uint8_t activeChannel_ = 1;
  uint8_t scanChannel_ = 1;
  uint8_t localLoadPct_ = 20;
  uint8_t localBatPct_ = 100;
  uint16_t seqCounter_ = 0;

  int bestRouteIdx_ = -1;
  float bestRouteCost_ = 9999.0f;

  uint32_t lastBeaconAt_ = 0;
  uint32_t lastImmediateBeaconAt_ = 0;
  uint32_t lastScanStepAt_ = 0;
  uint32_t lastTelemetryAt_ = 0;
  uint32_t lastGwForwardAt_ = 0;

  uint32_t txPackets_ = 0;
  uint32_t rxPackets_ = 0;
  uint32_t fwdPackets_ = 0;
  uint32_t dupDropped_ = 0;
  uint32_t ttlDropped_ = 0;

  GatewayJsonSinkFn gwSinkFn_ = nullptr;
  LocalControlFn localCtrlFn_ = nullptr;

  portMUX_TYPE rxMux_ = portMUX_INITIALIZER_UNLOCKED;
  RawRxFrame rxQueue_[RX_QUEUE_SIZE] = {};
  size_t rxHead_ = 0;
  size_t rxTail_ = 0;
  size_t rxCount_ = 0;
  RawTxStatus txStatQueue_[RX_QUEUE_SIZE] = {};
  size_t txStatHead_ = 0;
  size_t txStatTail_ = 0;
  size_t txStatCount_ = 0;

  DedupEntry dedup_[DEDUP_CACHE_SIZE] = {};
  size_t dedupHead_ = 0;

  NeighborEntry neighbors_[MAX_NEIGHBORS] = {};

  char gwOutbox_[GW_OUTBOX_SIZE][416] = {};
  size_t gwOutHead_ = 0;
  size_t gwOutTail_ = 0;
  size_t gwOutCount_ = 0;
};
