#pragma once
#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include "esp_camera.h"
#include "img_converters.h"
#include "../include/config.h"
#include "DebugManager.h"
#include "WiFiManager.h"

enum class CamMode : uint8_t { PERIODIC, CONTINUOUS, OFF };

class CameraManager {
 public:
  bool begin(const char* nodeId, WiFiManager* wifiMgr) {
    WiFiManager::copySafe(nodeId_, sizeof(nodeId_), nodeId);
    wifi_ = wifiMgr;

    // Ensure GPIO0 internal pull-up is active before camera XCLK attaches
    pinMode(0, INPUT_PULLUP);
    cameraOk_ = initHardware();

    if (cameraOk_) {
      DebugManager::log("CAM", "Initialized OK (PID=0x%02X, PSRAM=%s)",
                        cameraPid_, psramFound() ? "YES" : "NO");
      xTaskCreatePinnedToCore(taskEntry, "cam_stream", 12288, this, 1, nullptr, 0);
    } else {
      DebugManager::logHardwareError("CAM", "Camera initialization failed");
    }
    return cameraOk_;
  }

  bool isOk() const { return cameraOk_; }
  uint16_t pid() const { return cameraPid_; }
  void requestCapture() { captureRequested_ = true; }
  void setMode(CamMode m) { camMode_ = m; }
  CamMode mode() const { return camMode_; }
  void setIntervalMs(uint32_t ms) { camIntervalMs_ = ms; }
  void setOtaInProgress(bool active) { otaInProgress_ = active; }

  void waitForIdle(uint32_t timeoutMs = 3000UL) const {
    const uint32_t start = millis();
    while (!taskIdle_ && (millis() - start < timeoutMs)) {
      delay(20);
    }
  }

 private:
  struct JpegFrame {
    uint8_t* data = nullptr;
    size_t len = 0;
    camera_fb_t* fb = nullptr;
    bool allocated = false;
  };

  bool tryInit(pixformat_t fmt, framesize_t sz) {
    camera_config_t c = {};
    c.ledc_channel = LEDC_CHANNEL_0;
    c.ledc_timer = LEDC_TIMER_0;
    c.pin_d0 = 5;  c.pin_d1 = 18; c.pin_d2 = 19; c.pin_d3 = 21;
    c.pin_d4 = 36; c.pin_d5 = 39; c.pin_d6 = 34; c.pin_d7 = 35;
    c.pin_xclk = 0; c.pin_pclk = 22; c.pin_vsync = 25; c.pin_href = 23;
    c.pin_sccb_sda = 26; c.pin_sccb_scl = 27; c.sccb_i2c_port = 1;  // I2C_NUM_1 (isolated from sensors)
    c.pin_pwdn = Pins::CAM_PWDN; c.pin_reset = -1;
    c.xclk_freq_hz = 20000000;
    c.pixel_format = fmt;
    c.frame_size = sz;
    c.jpeg_quality = 16;
    c.fb_count = (psramFound() && fmt == PIXFORMAT_JPEG) ? 2 : 1;
    c.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
    c.grab_mode = CAMERA_GRAB_LATEST;

    if (esp_camera_init(&c) != ESP_OK) {
      esp_camera_deinit();
      return false;
    }
    return true;
  }

  bool initHardware() {
    const framesize_t rawSz = psramFound() ? FRAMESIZE_QVGA : FRAMESIZE_QQVGA;
    const struct { pixformat_t fmt; framesize_t sz; } modes[] = {
        {PIXFORMAT_JPEG, FRAMESIZE_QVGA},
        {PIXFORMAT_RGB565, rawSz},
        {PIXFORMAT_YUV422, rawSz},
        {PIXFORMAT_GRAYSCALE, rawSz},
        {PIXFORMAT_RGB565, FRAMESIZE_QQVGA},
    };

    bool ok = false;
    for (const auto& m : modes) {
      if (tryInit(m.fmt, m.sz)) { ok = true; break; }
    }
    if (!ok) return false;

    sensor_t* s = esp_camera_sensor_get();
    cameraPid_ = s ? s->id.PID : 0;
    for (int i = 0; i < 2; ++i) {
      if (camera_fb_t* fb = esp_camera_fb_get()) esp_camera_fb_return(fb);
      delay(25);
    }
    return true;
  }

  bool acquireJpeg(JpegFrame& out) {
    if (!cameraOk_) return false;
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) return false;

    if (fb->format == PIXFORMAT_JPEG) {
      if (fb->len > 4 && fb->buf[0] == 0xFF && fb->buf[1] == 0xD8) {
        out = {fb->buf, fb->len, fb, false};
        return true;
      }
      esp_camera_fb_return(fb);
      return false;
    }

    uint8_t* buf = nullptr;
    size_t len = 0;
    const bool ok = frame2jpg(fb, 65, &buf, &len);
    esp_camera_fb_return(fb);
    if (!ok || !buf || len < 4) {
      free(buf);
      return false;
    }
    out = {buf, len, nullptr, true};
    return true;
  }

  static void releaseJpeg(JpegFrame& out) {
    if (out.fb) esp_camera_fb_return(out.fb);
    if (out.allocated) free(out.data);
    out = {};
  }

  // Drain response body into stack buffer (zero heap String allocation per frame) to preserve Keep-Alive
  void drainResponse() {
    WiFiClient* stream = http_.getStreamPtr();
    if (!stream) return;
    int rem = http_.getSize();
    uint8_t buf[64];
    const uint32_t t0 = millis();
    while ((rem > 0 || stream->available() > 0) && (millis() - t0 < 250UL)) {
      const int avail = stream->available();
      if (avail <= 0) {
        if (!stream->connected()) break;
        delay(1);
        continue;
      }
      const size_t toRead = (rem > 0 && rem < static_cast<int>(sizeof(buf)))
                                ? static_cast<size_t>(rem)
                                : sizeof(buf);
      const int n = stream->readBytes(buf, min(static_cast<size_t>(avail), toRead));
      if (n <= 0) break;
      if (rem > 0) rem -= n;
    }
  }

  void uploadFrame() {
    captureRequested_ = false;
    if (!cameraOk_ || !wifi_ || !wifi_->isConnected() || otaInProgress_) return;

    static char baseUrl[160];
    wifi_->getBackendUrlSafe(baseUrl, sizeof(baseUrl));
    if (!WiFiManager::isConfigured(baseUrl)) return;

    JpegFrame jpg;
    if (!acquireJpeg(jpg)) {
      ++statErrors_;
      return;
    }

    static char url[256];
    snprintf(url, sizeof(url), "%s/api/camera/upload?nodeId=%s&type=image", baseUrl, nodeId_);

    const bool isHttps = (strncmp(url, "https://", 8) == 0);
    if (strcmp(uploadUrl_, url) != 0) {
      http_.setReuse(false);
      http_.end();
      WiFiManager::copySafe(uploadUrl_, sizeof(uploadUrl_), url);
    }

    http_.setReuse(true);
    http_.setConnectTimeout(1500);
    http_.setTimeout(2500);

    bool begun = false;
    if (isHttps) {
      secNet_.setInsecure();
      secNet_.setNoDelay(true);
      begun = http_.begin(secNet_, url);
    } else {
      net_.setNoDelay(true);
      begun = http_.begin(net_, url);
    }

    if (begun) {
      http_.addHeader("Content-Type", "image/jpeg");
      http_.addHeader("X-Node-Id", nodeId_);
      http_.addHeader("Connection", "keep-alive");
      http_.addHeader("ngrok-skip-browser-warning", "1");

      const int code = http_.POST(jpg.data, jpg.len);
      if (code > 0) {
        drainResponse();  // Zero-alloc body drain so Keep-Alive TCP socket stays reusable
        http_.end();
        wifi_->markBackendVerified();
        pendingWebApproval_ = (code == 202);
        ++statFrames_;
        statBytes_ += jpg.len;
      } else {
        http_.setReuse(false);
        http_.end();
        uploadUrl_[0] = '\0';
        wifi_->markBackendUnverified();
        ++statErrors_;
        DebugManager::logNetworkError("HTTP", "Upload unreachable (%s, err=%d) -> will retry/discover", baseUrl, code);
      }
    } else {
      ++statErrors_;
    }

    releaseJpeg(jpg);
    lastCamAt_ = millis();

    // Report upload throughput every 5 seconds
    const uint32_t now = millis();
    if (statWindowAt_ == 0) statWindowAt_ = now;
    if (now - statWindowAt_ >= 5000UL) {
      const float secs = (now - statWindowAt_) / 1000.0f;
      const float fps = (secs > 0.0f) ? (statFrames_ / secs) : 0.0f;
      const float avgKb = statFrames_ ? (statBytes_ / (1024.0f * statFrames_)) : 0.0f;
      if (statFrames_ > 0) {
        DebugManager::log("HTTP", "Image uploaded successfully | %.1f FPS | avg %.1f KB | ok=%u err=%u -> %s",
                          fps, avgKb, statFrames_, statErrors_, baseUrl);
      }
      statWindowAt_ = now;
      statFrames_ = 0;
      statErrors_ = 0;
      statBytes_ = 0;
    }
  }

  static void taskEntry(void* param) {
    static_cast<CameraManager*>(param)->runTask();
  }

  void runTask() {
    for (;;) {
      const bool wifiOk = wifi_ && wifi_->isConnected();
      if (!wifiOk || camMode_ == CamMode::OFF || otaInProgress_) {
        if (!wifiOk && uploadUrl_[0] != '\0') {
          http_.setReuse(false);
          http_.end();
          uploadUrl_[0] = '\0';
          lastCamAt_ = 0;
        }
        taskIdle_ = true;
        vTaskDelay(pdMS_TO_TICKS(50));
        continue;
      }

      const uint32_t now = millis();
      bool due = captureRequested_;
      if (!due) {
        const uint32_t interval = (camMode_ == CamMode::CONTINUOUS)
                                      ? (pendingWebApproval_ ? 10000UL : Defaults::CONTINUOUS_FRAME_INTERVAL_MS)
                                      : camIntervalMs_;
        due = (lastCamAt_ == 0) || (now - lastCamAt_ >= interval);
      }

      if (due) {
        taskIdle_ = false;
        uploadFrame();
        taskIdle_ = true;
        vTaskDelay(pdMS_TO_TICKS(5));
      } else {
        vTaskDelay(pdMS_TO_TICKS(15));
      }
    }
  }

  char nodeId_[40] = {};
  char uploadUrl_[256] = {};
  WiFiManager* wifi_ = nullptr;
  WiFiClient net_;
  WiFiClientSecure secNet_;
  HTTPClient http_;

  bool cameraOk_ = false;
  uint16_t cameraPid_ = 0;
  volatile CamMode camMode_ = CamMode::CONTINUOUS;
  volatile uint32_t camIntervalMs_ = Defaults::DEFAULT_CAMERA_INTERVAL_SEC * 1000UL;
  volatile bool captureRequested_ = false;
  volatile bool pendingWebApproval_ = false;
  volatile bool otaInProgress_ = false;
  volatile bool taskIdle_ = true;

  uint32_t lastCamAt_ = 0;
  uint32_t statWindowAt_ = 0;
  uint32_t statFrames_ = 0;
  uint32_t statErrors_ = 0;
  uint32_t statBytes_ = 0;
};
