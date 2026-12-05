#pragma once
#include <Arduino.h>

namespace Pins {
// External sensor I2C bus on Wire (I2C_NUM_0); set -1 when GPIO13/14 are used for PIR & DS18B20
constexpr int I2C_SDA = -1;
constexpr int I2C_SCL = -1;

// PIR motion sensor input (HC-SR501 / AM312 active-HIGH on GPIO13)
constexpr int PRESENCE = 13;
constexpr bool PRESENCE_ACTIVE_LOW = false;

// DS18B20 1-Wire temperature sensor DATA pin (GPIO14)
constexpr int DS18B20_PIN = 14;

// Camera power-down pin on AI-Thinker ESP32-CAM
constexpr int CAM_PWDN = 32;

// Onboard ESP32-CAM Flash LED (GPIO4, active-HIGH)
constexpr int STREET_LED = 4;
}  // namespace Pins

namespace Defaults {
constexpr char MQTT_HOST[] = "io.adafruit.com";
constexpr uint16_t MQTT_PORT = 1883;

// Auto-discover server laptop (<BACKEND_MDNS_HOST>.local) if BACKEND_URL IP changes across Wi-Fi/Hotspot
constexpr char BACKEND_MDNS_HOST[] = "ADUY";
constexpr uint16_t BACKEND_PORT = 3000;

constexpr uint32_t SENSOR_READ_INTERVAL_MS = 3000;
constexpr uint32_t TELEMETRY_PUBLISH_INTERVAL_MS = 6000;  // ~10 msg/min (<30 msg/min Adafruit Free limit)
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;       // Full 20s window for WPA2 + DHCP on hotspots
constexpr uint32_t MQTT_RETRY_INTERVAL_MS = 8000;         // Avoid thrashing Wi-Fi when broker is unreachable

constexpr uint32_t DEFAULT_CAMERA_INTERVAL_SEC = 1;       // PERIODIC camera upload interval (1s)
constexpr uint32_t CONTINUOUS_FRAME_INTERVAL_MS = 80;     // CONTINUOUS MJPEG upload pacing (~10-12 FPS)
constexpr float DEFAULT_LIGHT_THRESHOLD_LUX = 150.0f;
constexpr uint32_t DEFAULT_MOTION_HOLD_SEC = 10;
constexpr bool SIMULATE_MISSING_SENSORS = true;           // Auto-simulate temp/humi/light/dust/rain when sensors are unwired
}  // namespace Defaults

#ifndef NODE_ID
#define NODE_ID "AUTO"
#endif
