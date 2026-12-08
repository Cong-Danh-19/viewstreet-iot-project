#pragma once
#include <Arduino.h>

namespace Pins {
// External sensor I2C bus on Wire (I2C_NUM_0, 100 kHz) for BH1750.
// microSD MUST NOT be initialized while GPIO13/14/15/2 are used for sensors.
// Camera SCCB uses I2C_NUM_1 (GPIO26/27) -> no bus conflict.
constexpr int I2C_SDA = 13;
constexpr int I2C_SCL = 14;
constexpr uint32_t I2C_FREQ_HZ = 100000;

// DHT11 single-wire temperature & humidity sensor DATA pin (GPIO15).
constexpr int DHT11_DATA = 15;

// PIR motion sensor input moved to GPIO2 (active-HIGH) to free GPIO4 for Flash LED.
constexpr int PIR_OUT = 2;
constexpr bool PIR_ACTIVE_LOW = false;

// Onboard ESP32-CAM white Flash LED on GPIO4 (uses LEDC channel 2; channel 0 reserved for Camera XCLK).
constexpr int STREET_LED = 4;
constexpr uint8_t STREET_LED_LEDC_CH = 2;
// Safe maximum PWM duty (out of 255) for the 1W onboard Flash LED on 5V USB power while Wi-Fi + Camera run
constexpr uint8_t STREET_LED_MAX_PWM = 45;

// Camera power-down pin on AI-Thinker ESP32-CAM
constexpr int CAM_PWDN = 32;
}  // namespace Pins

namespace Defaults {
constexpr char MQTT_HOST[] = "io.adafruit.com";
constexpr uint16_t MQTT_PORT = 1883;

// Auto-discover server laptop (<BACKEND_MDNS_HOST>.local) if BACKEND_URL IP changes
constexpr char BACKEND_MDNS_HOST[] = "ADUY";
constexpr uint16_t BACKEND_PORT = 3000;

constexpr uint32_t SENSOR_POLL_INTERVAL_MS = 500;         // Fast 500ms BH1750 polling for smooth LED dimming
constexpr uint32_t SENSOR_LOG_INTERVAL_MS = 2000;         // Print lux log every 2s
constexpr uint32_t DHT11_POLL_INTERVAL_MS = 2500;         // DHT11 requires >= 2.0s sampling period
constexpr uint32_t I2C_RESCAN_INTERVAL_MS = 30000;
constexpr uint32_t TELEMETRY_PUBLISH_INTERVAL_MS = 6000;  // ~10 msg/min (<30 msg/min Adafruit Free limit)
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;
constexpr uint32_t MQTT_RETRY_INTERVAL_MS = 8000;

constexpr uint32_t DEFAULT_CAMERA_INTERVAL_SEC = 1;       // PERIODIC mode interval
constexpr uint32_t CONTINUOUS_FRAME_INTERVAL_MS = 80;     // CONTINUOUS MJPEG pacing (~10-12 FPS)
constexpr float DEFAULT_LIGHT_THRESHOLD_LUX = 80.0f;      // Bright >= 80 lux -> LED OFF; < 80 lux -> 20-40% (100% on PIR)
constexpr uint32_t DEFAULT_MOTION_HOLD_SEC = 10;          // Hold 100% brightness for 10s after PIR goes LOW

constexpr bool DHT11_ENABLED = true;
constexpr bool DHT11_FALLBACK_FIXED = true;               // Use fixed ambient temp/humi when DHT11 hardware is absent/faulty
constexpr float DHT11_FALLBACK_TEMP_C = 28.5f;            // Fixed normal ambient temperature (°C)
constexpr float DHT11_FALLBACK_HUMI_PCT = 65.0f;          // Fixed normal ambient humidity (%)
constexpr bool DHT20_ENABLED = false;

// ESP-NOW Multi-Hop Mesh Parameters
constexpr bool MESH_ENABLED = true;
constexpr uint32_t MESH_BEACON_INTERVAL_MS = 3000;        // Route advertisement beacon period
constexpr uint32_t MESH_ROUTE_TIMEOUT_MS = 12000;         // Expire neighbor route after 4 missed beacons
constexpr uint32_t MESH_CHANNEL_SCAN_STEP_MS = 320;       // Offline node channel scan dwell time (CH 1..13)
constexpr uint8_t MESH_DEFAULT_TTL = 5;                   // Max hop limit to prevent infinite loops
constexpr uint8_t MESH_MAX_HOPS = 5;                      // Max upstream hop count accepted in routing table
}  // namespace Defaults

// Multi-hop Node Roles:
//   0 = GATEWAY (Dual-role: local sensors/camera + Wi-Fi/MQTT + ESP-NOW Root Sink)
//   1 = RELAY   (Offline node: local sensors/LED + forwards other nodes' packets via ESP-NOW)
//   2 = LEAF    (Offline endpoint: local sensors/LED + transmits own packets via ESP-NOW)
enum class MeshRole : uint8_t {
  GATEWAY = 0,
  RELAY = 1,
  LEAF = 2
};

#ifndef MESH_ROLE_DEFAULT
#define MESH_ROLE_DEFAULT 0
#endif

#ifndef ENABLE_CAMERA
#define ENABLE_CAMERA 1
#endif

#ifndef NODE_ID
#define NODE_ID "AUTO"
#endif
