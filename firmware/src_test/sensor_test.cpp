#include <Arduino.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include "../include/config.h"
#include "../src/DebugManager.h"
#include "../src/PIRManager.h"
#include "../src/SensorManager.h"
#include "../src/LEDManager.h"

PIRManager pirMgr;
SensorManager sensorMgr;
LEDManager ledMgr;

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);
  DebugManager::begin(115200);
  DebugManager::log("BOOT", "Standalone Sensor + LED Diagnostic (BH1750=IO13/14, DHT11=IO15, PIR=IO2, LED=IO4)");
  ledMgr.begin();
  pirMgr.begin();
  sensorMgr.begin();
}

void loop() {
  const uint32_t now = millis();
  pirMgr.update(now);
  sensorMgr.update(now);
  ledMgr.update(now, sensorMgr, pirMgr);
  vTaskDelay(1);
}
