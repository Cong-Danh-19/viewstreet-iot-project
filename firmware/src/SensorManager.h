#pragma once
#include <Arduino.h>
#include <Wire.h>
#include <BH1750.h>
#include "../include/config.h"
#include "DebugManager.h"

struct SensorReadings {
  bool tempValid = false;
  float temperature = NAN;
  bool humiValid = false;
  float humidity = NAN;
  bool lightValid = false;
  float lightLux = NAN;
};

class SensorManager {
 public:
  void begin() {
    activeSda_ = Pins::I2C_SDA;
    activeScl_ = Pins::I2C_SCL;
    Wire.begin(activeSda_, activeScl_, Pins::I2C_FREQ_HZ);
    Wire.setTimeOut(25);

    scanBus();
    initBH1750();
    initDHT11();

    lastBhPollAt_ = 0;
    lastDhtPollAt_ = 0;
    lastRescanAt_ = millis();
  }

  void scanBus() {
    if (!scanPair(Pins::I2C_SDA, Pins::I2C_SCL)) {
      if (scanPair(Pins::I2C_SCL, Pins::I2C_SDA)) {
        DebugManager::log("I2C", "BH1750 active on swapped SDA=GPIO%d, SCL=GPIO%d", activeSda_, activeScl_);
      } else {
        activeSda_ = Pins::I2C_SDA;
        activeScl_ = Pins::I2C_SCL;
        Wire.end();
        Wire.begin(activeSda_, activeScl_, Pins::I2C_FREQ_HZ);
        Wire.setTimeOut(25);
        DebugManager::logHardwareError("I2C", "No I2C devices detected (0x01..0x7E) on GPIO%d/GPIO%d",
                                       Pins::I2C_SDA, Pins::I2C_SCL);
      }
    }
  }

  // Non-blocking polling for BH1750 (I2C) and 2-phase non-blocking DHT11 (Single-Wire)
  void update(uint32_t now) {
    if (lastBhPollAt_ == 0 || (now - lastBhPollAt_ >= Defaults::SENSOR_POLL_INTERVAL_MS)) {
      lastBhPollAt_ = now;
      pollBH1750(now);
    }
    if (Defaults::DHT11_ENABLED && Pins::DHT11_DATA >= 0) {
      serviceDHT11(now);
    }
  }

  const SensorReadings& readings() const { return readings_; }
  bool isBH1750Ok() const { return bhReady_ && readings_.lightValid; }
  bool isDHT11Ok() const {
    return (dht11Ok_ || Defaults::DHT11_FALLBACK_FIXED) && readings_.tempValid && readings_.humiValid;
  }

  void formatErrorString(bool cameraOk, char* out, size_t cap) const {
    const bool errDht = Defaults::DHT11_ENABLED ? !isDHT11Ok() : true;
    const bool errBh = !isBH1750Ok();
    const bool errCam = !cameraOk;
    if (!errDht && !errBh && !errCam) {
      snprintf(out, cap, "OK");
      return;
    }
    snprintf(out, cap, "%s%s%s%s%s",
             errDht ? "DHT11" : "",
             (errDht && (errBh || errCam)) ? "," : "",
             errBh ? "BH1750" : "",
             (errBh && errCam) ? "," : "",
             errCam ? "CAMERA" : "");
  }

 private:
  enum class DhtPhase : uint8_t { IDLE, START_LOW };

  static bool probe(uint8_t addr) {
    Wire.beginTransmission(addr);
    return Wire.endTransmission() == 0;
  }

  bool scanPair(int sda, int scl) {
    Wire.end();
    Wire.begin(sda, scl, Pins::I2C_FREQ_HZ);
    Wire.setTimeOut(25);
    bhDetected_ = false;
    int count = 0;

    for (uint8_t addr = 0x01; addr <= 0x7E; ++addr) {
      if (probe(addr)) {
        ++count;
        if (addr == 0x23 || addr == 0x5C) {
          bhDetected_ = true;
          bhAddr_ = addr;
          activeSda_ = sda;
          activeScl_ = scl;
          DebugManager::log("I2C", "BH1750 detected at 0x%02X (SDA=GPIO%d, SCL=GPIO%d)", addr, sda, scl);
        } else {
          DebugManager::log("I2C", "Device detected at 0x%02X", addr);
        }
      }
    }
    return count > 0;
  }

  void initBH1750() {
    if (!bhDetected_) {
      bhReady_ = false;
      readings_.lightValid = false;
      DebugManager::logHardwareError("BH1750", "Not detected at 0x23/0x5C -> disabled");
      return;
    }
    bhReady_ = bh1750_.begin(BH1750::CONTINUOUS_HIGH_RES_MODE, bhAddr_, &Wire);
    if (bhReady_) {
      DebugManager::log("BH1750", "Initialized OK at 0x%02X", bhAddr_);
    } else {
      readings_.lightValid = false;
      DebugManager::logHardwareError("BH1750", "Initialization failed at 0x%02X", bhAddr_);
    }
  }

  void initDHT11() {
    if (Defaults::DHT11_FALLBACK_FIXED) {
      readings_.temperature = Defaults::DHT11_FALLBACK_TEMP_C;
      readings_.humidity = Defaults::DHT11_FALLBACK_HUMI_PCT;
      readings_.tempValid = true;
      readings_.humiValid = true;
    }
    if (Defaults::DHT11_ENABLED && Pins::DHT11_DATA >= 0) {
      pinMode(Pins::DHT11_DATA, INPUT_PULLUP);
      DebugManager::log("DHT11", "Initialized on GPIO%d (non-blocking poll=%lu ms, fallback=%.1fC/%.0f%%)",
                        Pins::DHT11_DATA, static_cast<unsigned long>(Defaults::DHT11_POLL_INTERVAL_MS),
                        Defaults::DHT11_FALLBACK_TEMP_C, Defaults::DHT11_FALLBACK_HUMI_PCT);
    }
  }

  void pollBH1750(uint32_t now) {
    if (bhReady_) {
      if (!probe(bhAddr_)) {
        bhReady_ = false;
        readings_.lightValid = false;
        readings_.lightLux = NAN;
        DebugManager::logHardwareError("BH1750", "Lost communication at 0x%02X", bhAddr_);
      } else {
        const float lv = bh1750_.readLightLevel();
        if (isfinite(lv) && lv >= 0.0f) {
          readings_.lightLux = lv;
          readings_.lightValid = true;
          if (lastLuxLogAt_ == 0 || (now - lastLuxLogAt_ >= Defaults::SENSOR_LOG_INTERVAL_MS)) {
            lastLuxLogAt_ = now;
            DebugManager::log("SENSOR", "Light: %.1f lux", lv);
          }
        } else {
          readings_.lightValid = false;
          readings_.lightLux = NAN;
          bhReady_ = false;
          DebugManager::logHardwareError("BH1750", "Invalid lux read at 0x%02X", bhAddr_);
        }
      }
    } else if (now - lastRescanAt_ >= Defaults::I2C_RESCAN_INTERVAL_MS) {
      lastRescanAt_ = now;
      scanBus();
      if (bhDetected_) initBH1750();
    }
  }

  // Non-blocking 2-phase DHT11 state machine: eliminates 20ms delay() from main loop
  void serviceDHT11(uint32_t now) {
    const int pin = Pins::DHT11_DATA;
    if (dhtPhase_ == DhtPhase::IDLE) {
      if (now < 1500UL) return;  // Power-on stabilization
      if (lastDhtPollAt_ != 0 && (now - lastDhtPollAt_ < Defaults::DHT11_POLL_INTERVAL_MS)) return;

      pinMode(pin, INPUT_PULLUP);
      if (digitalRead(pin) == LOW) {
        lastDhtPollAt_ = now;
        invalidateDHT11("LINE_STUCK_LOW");
        return;
      }
      // Phase 1: Pull DATA LOW and return immediately (0 ms blocking)
      pinMode(pin, OUTPUT);
      digitalWrite(pin, LOW);
      dhtStartAt_ = now;
      dhtPhase_ = DhtPhase::START_LOW;
      return;
    }

    // Phase 2: After >= 20 ms LOW, release line and capture 40 bits (~4 ms)
    if (now - dhtStartAt_ < 20UL) return;
    dhtPhase_ = DhtPhase::IDLE;
    lastDhtPollAt_ = now;

    uint8_t data[5] = {};
    const char* err = "OK";

    digitalWrite(pin, HIGH);
    delayMicroseconds(25);
    pinMode(pin, INPUT_PULLUP);

    portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
    portENTER_CRITICAL(&mux);

    auto waitLevel = [&](int level, uint32_t maxUs) -> int32_t {
      const uint32_t t0 = micros();
      while (digitalRead(pin) != level) {
        if ((micros() - t0) > maxUs) return -1;
      }
      return static_cast<int32_t>(micros() - t0);
    };

    bool ok = true;
    if (waitLevel(LOW, 250) < 0 || waitLevel(HIGH, 200) < 0 || waitLevel(LOW, 200) < 0) {
      ok = false;
      err = "NO_ACK";
    } else {
      for (int i = 0; i < 40; ++i) {
        const int32_t lowUs = waitLevel(HIGH, 160);
        const int32_t highUs = (lowUs >= 0) ? waitLevel(LOW, 160) : -1;
        if (highUs < 0) { ok = false; err = "BIT_TIMEOUT"; break; }
        data[i >> 3] = static_cast<uint8_t>((data[i >> 3] << 1) | (highUs > lowUs ? 1U : 0U));
      }
    }
    portEXIT_CRITICAL(&mux);

    if (!ok) {
      invalidateDHT11(err);
      return;
    }

    const uint8_t sum = static_cast<uint8_t>(data[0] + data[1] + data[2] + data[3]);
    if (sum != data[4]) {
      invalidateDHT11("CHECKSUM");
      return;
    }

    float t = NAN, h = NAN;
    if (data[0] <= 3 && ((static_cast<uint16_t>(data[0]) << 8) | data[1]) > 100) {
      h = ((static_cast<uint16_t>(data[0]) << 8) | data[1]) * 0.1f;
      const int16_t rawT = static_cast<int16_t>(((static_cast<uint16_t>(data[2] & 0x7F) << 8) | data[3]));
      t = (data[2] & 0x80) ? -(rawT * 0.1f) : (rawT * 0.1f);
    } else {
      h = static_cast<float>(data[0]) + static_cast<float>(data[1]) * 0.1f;
      t = static_cast<float>(data[2]) + static_cast<float>(data[3] & 0x7F) * 0.1f;
      if (data[3] & 0x80) t = -t;
    }

    if (isfinite(t) && isfinite(h) && t >= -10.0f && t <= 60.0f && h >= 5.0f && h <= 100.0f) {
      readings_.temperature = t;
      readings_.humidity = h;
      readings_.tempValid = true;
      readings_.humiValid = true;
      dht11Ok_ = true;
      dhtFailStreak_ = 0;
      DebugManager::log("SENSOR", "Temperature: %.1f C | Humidity: %.1f %%", t, h);
    } else {
      invalidateDHT11("OUT_OF_RANGE");
    }
  }

  void invalidateDHT11(const char* reason) {
    if (dhtFailStreak_ < 255) ++dhtFailStreak_;

    // Tolerate up to 2 transient single-wire timing misses (e.g. Wi-Fi RF interrupt during 4ms bit read)
    // once real DHT11 hardware has been verified alive, keeping the last valid temperature/humidity.
    if (dht11Ok_ && dhtFailStreak_ < 3) {
      return;
    }

    dht11Ok_ = false;
    if (Defaults::DHT11_FALLBACK_FIXED) {
      readings_.temperature = Defaults::DHT11_FALLBACK_TEMP_C;
      readings_.humidity = Defaults::DHT11_FALLBACK_HUMI_PCT;
      readings_.tempValid = true;
      readings_.humiValid = true;
      return;
    }
    readings_.tempValid = false;
    readings_.humiValid = false;
    readings_.temperature = NAN;
    readings_.humidity = NAN;
    const uint32_t now = millis();
    if (lastDhtErrLogAt_ == 0 || (now - lastDhtErrLogAt_ >= 10000UL)) {
      lastDhtErrLogAt_ = now;
      DebugManager::logHardwareError("DHT11", "GPIO%d %s (streak=%u)", Pins::DHT11_DATA, reason, dhtFailStreak_);
    }
  }

  BH1750 bh1750_;
  SensorReadings readings_{};

  int activeSda_ = Pins::I2C_SDA;
  int activeScl_ = Pins::I2C_SCL;
  bool bhDetected_ = false;
  bool bhReady_ = false;
  uint8_t bhAddr_ = 0x23;
  bool dht11Ok_ = false;
  uint8_t dhtFailStreak_ = 0;
  DhtPhase dhtPhase_ = DhtPhase::IDLE;

  uint32_t dhtStartAt_ = 0;
  uint32_t lastBhPollAt_ = 0;
  uint32_t lastLuxLogAt_ = 0;
  uint32_t lastDhtPollAt_ = 0;
  uint32_t lastDhtErrLogAt_ = 0;
  uint32_t lastRescanAt_ = 0;
};
