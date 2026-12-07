#pragma once
#include <Arduino.h>
#include "../include/config.h"
#include "DebugManager.h"
#include "PIRManager.h"
#include "SensorManager.h"

enum class LightMode : uint8_t { AUTO, MANUAL, ECO, EMERGENCY };

class LEDManager {
 public:
  void begin() {
    if (Pins::STREET_LED >= 0) {
      ledcAttachChannel(Pins::STREET_LED, 5000, 8, Pins::STREET_LED_LEDC_CH);
      ledcWriteChannel(Pins::STREET_LED_LEDC_CH, 0);
      DebugManager::log("LED", "GPIO%d PWM initialized (LEDC ch=%u, threshold=%.0f lux, hold=%lus)",
                        Pins::STREET_LED, Pins::STREET_LED_LEDC_CH,
                        lightThresholdLux_, motionHoldMs_ / 1000UL);
    }
  }

  void update(uint32_t now, const SensorManager& sensors, const PIRManager& pir) {
    const SensorReadings& r = sensors.readings();
    const bool recentMotion = pir.isRecentMotion(now, motionHoldMs_);

    // Hysteresis prevents boundary flicker if LED light slightly reflects onto BH1750
    const float offThresh = lightThresholdLux_ * 1.15f;
    if (r.lightValid) {
      if (isDark_) {
        if (r.lightLux >= offThresh) isDark_ = false;
      } else {
        if (r.lightLux < lightThresholdLux_) isDark_ = true;
      }
    } else {
      // If BH1750 is unavailable, keep LED off until valid low-light is measured (unless MANUAL/EMERGENCY)
      isDark_ = false;
    }

    uint8_t nextPct = 0;
    switch (mode_) {
      case LightMode::EMERGENCY:
        nextPct = 100;
        break;
      case LightMode::MANUAL:
        nextPct = manualPct_;
        break;
      case LightMode::ECO:
        if (isDark_) {
          const float darkness = constrain((lightThresholdLux_ - r.lightLux) / max(lightThresholdLux_, 1.0f), 0.0f, 1.0f);
          nextPct = recentMotion ? 70 : static_cast<uint8_t>(lroundf(10.0f + 15.0f * darkness));
        } else {
          nextPct = 0;
        }
        break;
      default:  // LightMode::AUTO
        if (!isDark_) {
          // Trời đủ sáng -> LED tắt hoàn toàn (0%), kể cả khi PIR trigger
          nextPct = 0;
        } else if (recentMotion) {
          // Trời tối + PIR trigger (giữ 10s) -> LED sáng 100%
          nextPct = 100;
        } else {
          // Trời dần tối + PIR chưa trigger -> tăng mượt từ 20% đến 40% theo độ tối BH1750
          const float darkness = constrain((lightThresholdLux_ - r.lightLux) / max(lightThresholdLux_, 1.0f), 0.0f, 1.0f);
          nextPct = static_cast<uint8_t>(lroundf(20.0f + 20.0f * darkness));
        }
        break;
    }

    if (nextPct != currentPct_) {
      currentPct_ = nextPct;
      applyPwm();
      DebugManager::log("LED", "Output -> %u%% (mode=%s, lux=%.1f, dark=%d, pirHold=%d)",
                        currentPct_, modeToStr(mode_),
                        r.lightValid ? r.lightLux : -1.0f,
                        isDark_ ? 1 : 0, recentMotion ? 1 : 0);
    }
  }

  void setMode(LightMode m) { mode_ = m; }
  LightMode mode() const { return mode_; }
  void setManualLevel(uint8_t pct) { manualPct_ = constrain(pct, 0, 100); }
  void setLightThreshold(float lux) { if (lux >= 1.0f && lux <= 5000.0f) lightThresholdLux_ = lux; }
  void setMotionHoldSec(uint32_t sec) { if (sec >= 3 && sec <= 600) motionHoldMs_ = sec * 1000UL; }
  uint8_t currentLevelPct() const { return currentPct_; }

  static const char* modeToStr(LightMode m) {
    switch (m) {
      case LightMode::MANUAL:    return "MANUAL";
      case LightMode::ECO:       return "ECO";
      case LightMode::EMERGENCY: return "EMERGENCY";
      default:                   return "AUTO";
    }
  }

 private:
  void applyPwm() {
    if (Pins::STREET_LED < 0) return;
    const uint32_t duty = (static_cast<uint32_t>(currentPct_) * Pins::STREET_LED_MAX_PWM) / 100U;
    ledcWriteChannel(Pins::STREET_LED_LEDC_CH, duty);
  }

  LightMode mode_ = LightMode::AUTO;
  uint8_t manualPct_ = 80;
  uint8_t currentPct_ = 0;
  bool isDark_ = false;
  float lightThresholdLux_ = Defaults::DEFAULT_LIGHT_THRESHOLD_LUX;
  uint32_t motionHoldMs_ = Defaults::DEFAULT_MOTION_HOLD_SEC * 1000UL;
};
