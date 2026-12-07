#pragma once
#include <Arduino.h>
#include <stdarg.h>

class DebugManager {
 public:
  static void begin(uint32_t baud = 115200) {
    Serial.begin(baud);
    delay(150);
  }

  static bool isConfigured(const char* s) {
    return s && s[0] != '\0' && strncasecmp(s, "replace", 7) != 0 && strncasecmp(s, "your_", 5) != 0;
  }

  static void copySafe(char* dst, size_t cap, const char* src) {
    if (!cap) return;
    if (!src) { dst[0] = '\0'; return; }
    strncpy(dst, src, cap - 1);
    dst[cap - 1] = '\0';
  }

  static void log(const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    emit(tag, nullptr, fmt, args);
    va_end(args);
  }

  static void logHardwareError(const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    emit(tag, "HW-ERR", fmt, args);
    va_end(args);
  }

  static void logNetworkError(const char* tag, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    emit(tag, "NET-ERR", fmt, args);
    va_end(args);
  }

 private:
  static void emit(const char* tag, const char* kind, const char* fmt, va_list args) {
    char line[288];
    int prefix = kind ? snprintf(line, sizeof(line), "[%s][%s] ", tag, kind)
                      : snprintf(line, sizeof(line), "[%s] ", tag);
    if (prefix < 0) return;
    const size_t off = (static_cast<size_t>(prefix) < sizeof(line) - 2) ? static_cast<size_t>(prefix) : (sizeof(line) - 2);
    const int body = vsnprintf(line + off, sizeof(line) - off - 1, fmt, args);
    size_t total = off + ((body > 0) ? static_cast<size_t>(body) : 0);
    if (total >= sizeof(line) - 1) total = sizeof(line) - 2;
    line[total++] = '\n';

    // HardwareSerial::write() uses an internal FreeRTOS UART mutex -> atomic across Core 0 & Core 1
    Serial.write(reinterpret_cast<const uint8_t*>(line), total);
  }
};
