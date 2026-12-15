#pragma once

#include <Arduino.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>

class DisplayManager {
public:
  DisplayManager() = default;

  bool begin(uint8_t initialBrightness);

  void setBrightness(uint8_t brightness);
  uint8_t getBrightness() const { return brightness_; }
  void showBrightnessOverlay(uint8_t brightness);
  void tick(); // Restores album art after temporary brightness overlay expires

  void showBootSplash();
  void showWifiSetupScreen(const char* apSsid);
  void showQrSetupScreen(const String& setupUrl, const String& ipText, bool showTextFallback = false);
  void showStatusMessage(const char* title, const char* line1, const char* line2 = nullptr, uint16_t titleColor = 0x1DB9);

  bool renderJpegCover(const uint8_t* jpegData, size_t jpegLen);
  void redrawCachedCover();
  void clearCoverCache();

  void sleepDisplay();
  bool isSleeping() const { return sleeping_; }

private:
  MatrixPanel_I2S_DMA* matrix_ = nullptr;
  uint8_t brightness_ = 110;
  bool sleeping_ = false;

  bool hasCover_ = false;
  uint16_t coverBuffer_[64 * 64] = {0};
  uint8_t gammaLut_[256] = {0};

  bool overlayActive_ = false;
  uint32_t overlayUntilMs_ = 0;

  void initGammaLut();
  uint16_t applyGamma565(uint16_t raw565) const;
  void blitCoverBuffer();
  void drawCenteredText(const char* text, int16_t y, uint16_t color);
};
