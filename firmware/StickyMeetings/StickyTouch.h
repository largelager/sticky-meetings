#pragma once

#include <Arduino.h>
#include <Seeed_GFX.h>
#include <Wire.h>

class StickyTouch {
 public:
  bool begin() {
    pinMode(Power, OUTPUT);
    digitalWrite(Power, HIGH);
    delay(250);
    if (!Wire.begin(3, 2, 400000)) return false;
    Wire.setTimeOut(8);
    for (uint8_t candidate : {0x14, 0x5d}) {
      address = candidate;
      reset();
      uint8_t id[3];
      uint8_t size[4];
      if (!read(0x8140, id, sizeof(id)) || memcmp(id, "911", sizeof(id)) != 0 ||
          !read(0x8146, size, sizeof(size))) continue;
      sensorX = wordAt(size);
      sensorY = wordAt(size + 2);
      if (sensorX && sensorY) {
        available = acknowledge();
        if (available) return true;
      }
    }
    digitalWrite(Power, LOW);
    return false;
  }

  bool ready() const { return available; }

  // A release generates one tap. A drag, multitouch, or I2C error cancels it.
  bool poll(int width, int height, int &x, int &y) {
    if (!available || millis() - lastRead < 25) return false;
    lastRead = millis();
    uint8_t status;
    if (!read(0x814e, &status, 1)) {
      tracking = false;
      cancelled = true;
      return false;
    }
    if (!(status & 0x80)) return false;
    const int count = status & 0x0f;
    uint8_t point[4];
    const bool valid = count == 1 && read(0x8150, point, sizeof(point));
    if (!acknowledge()) {
      tracking = false;
      cancelled = true;
      return false;
    }
    if (count == 0) {
      const bool tapped = tracking && !cancelled;
      if (tapped) {
        x = startX;
        y = startY;
      }
      tracking = cancelled = false;
      return tapped;
    }
    if (!valid) {
      cancelled = true;
      return false;
    }
    // Seeed's Sticky reference maps the portrait sensor to the landscape
    // display with both axes inverted after swapping them.
    const int currentX = width - 1 - scale(wordAt(point + 2), sensorY, width);
    const int currentY = height - 1 - scale(wordAt(point), sensorX, height);
    if (!tracking) {
      startX = currentX;
      startY = currentY;
      tracking = true;
    } else if (abs(currentX - startX) > 24 || abs(currentY - startY) > 24) {
      cancelled = true;
    }
    return false;
  }

  void cancelGesture() {
    if (tracking) cancelled = true;
  }

 private:
  static constexpr int Power = 42, Interrupt = 21, Reset = 41;
  uint8_t address = 0;
  uint16_t sensorX = 0, sensorY = 0;
  uint32_t lastRead = 0;
  int startX = 0, startY = 0;
  bool available = false, tracking = false, cancelled = false;

  static uint16_t wordAt(const uint8_t *data) {
    return data[0] | (uint16_t(data[1]) << 8);
  }

  static int scale(uint16_t value, uint16_t sensorSize, int displaySize) {
    return int((uint32_t(min(value, sensorSize)) * (displaySize - 1) + sensorSize / 2) /
               sensorSize);
  }

  void reset() {
    pinMode(Reset, OUTPUT);
    pinMode(Interrupt, OUTPUT);
    digitalWrite(Reset, LOW);
    digitalWrite(Interrupt, address == 0x14 ? HIGH : LOW);
    delay(20);
    digitalWrite(Reset, HIGH);
    delay(10);
    digitalWrite(Interrupt, LOW);
    delay(60);
    pinMode(Interrupt, INPUT);
    delay(50);
  }

  bool read(uint16_t reg, uint8_t *buffer, size_t length) const {
    Wire.beginTransmission(address);
    Wire.write(uint8_t(reg >> 8));
    Wire.write(uint8_t(reg));
    if (Wire.endTransmission(false) != 0 || Wire.requestFrom(address, length) != length) return false;
    return Wire.readBytes(buffer, length) == length;
  }

  bool acknowledge() const {
    Wire.beginTransmission(address);
    Wire.write(0x81);
    Wire.write(0x4e);
    Wire.write(0);
    return Wire.endTransmission() == 0;
  }
};

// Draw and hit-test the same large buttons at the bottom of the screen.
class StickyTouchBar {
 public:
  void draw(Seeed_GFX &display, const char *left, const char *middleLeft,
            const char *middleRight, const char *right, bool dark = false) {
    const char *labels[] = {left, middleLeft, middleRight, right};
    width = display.width();
    top = display.height() - 76;
    const uint32_t ink = dark ? TFT_WHITE : TFT_BLACK;
    display.setTextColor(ink);
    display.setTextSize(2);
    for (int slot = 0; slot < 4; ++slot) {
      enabled[slot] = labels[slot] != nullptr;
      if (!enabled[slot]) continue;
      const int x = start(slot);
      const int buttonWidth = (width - 48) / 4 - 12;
      display.drawRoundRect(x, top, buttonWidth, 58, 8, ink);
      display.drawString(labels[slot], x + (buttonWidth - display.textWidth(labels[slot])) / 2,
                         top + 21);
    }
  }

  int hit(int x, int y) const {
    if (y < top || y >= top + 58) return -1;
    for (int slot = 0; slot < 4; ++slot) {
      if (enabled[slot] && x >= start(slot) && x < start(slot) + (width - 48) / 4 - 12) return slot;
    }
    return -1;
  }

 private:
  int width = 0, top = 0;
  bool enabled[4] = {};
  int start(int slot) const { return 30 + slot * (width - 48) / 4; }
};
