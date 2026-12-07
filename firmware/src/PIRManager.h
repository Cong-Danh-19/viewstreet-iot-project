#pragma once
#include <Arduino.h>
#include "../include/config.h"
#include "DebugManager.h"

class PIRManager {
 public:
  void begin() {
    // GPIO4 has an onboard 47k pull-down resistor on AI-Thinker ESP32-CAM.
    // Use plain INPUT (never drive Flash LED / PWM while PIR is connected to GPIO4).
    pinMode(Pins::PIR_OUT, Pins::PIR_ACTIVE_LOW ? INPUT_PULLUP : INPUT);
    rawState_ = readPin();
    stableState_ = rawState_;
    rawChangedAt_ = millis();
    if (stableState_) lastMotionAt_ = rawChangedAt_;
    DebugManager::log("PIR", "GPIO%d initialized | State: %s",
                      Pins::PIR_OUT, stableState_ ? "Motion detected (HIGH)" : "Idle (LOW)");
  }

  // Returns true on rising edge (motion just detected)
  bool update(uint32_t now) {
    bool risingEdge = false;
    const bool raw = readPin();
    if (raw != rawState_) {
      rawState_ = raw;
      rawChangedAt_ = now;
    } else if (raw != stableState_ && (now - rawChangedAt_ >= 100UL)) {
      stableState_ = raw;
      if (stableState_) {
        lastMotionAt_ = now;
        risingEdge = true;
        DebugManager::log("PIR", "Motion detected (GPIO%d=HIGH)", Pins::PIR_OUT);
      } else {
        DebugManager::log("PIR", "Idle (GPIO%d=LOW)", Pins::PIR_OUT);
      }
    } else if (stableState_) {
      lastMotionAt_ = now;
    }
    return risingEdge;
  }

  bool isMotionDetected() const { return stableState_; }

  bool isRecentMotion(uint32_t now, uint32_t holdMs) const {
    return stableState_ || (lastMotionAt_ != 0 && (now - lastMotionAt_ < holdMs));
  }

 private:
  bool readPin() const {
    return digitalRead(Pins::PIR_OUT) == (Pins::PIR_ACTIVE_LOW ? LOW : HIGH);
  }

  bool rawState_ = false;
  bool stableState_ = false;
  uint32_t rawChangedAt_ = 0;
  uint32_t lastMotionAt_ = 0;
};
