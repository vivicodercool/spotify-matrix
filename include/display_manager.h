#pragma once

#include <Arduino.h>
#include <ESP32-HUB75-MatrixPanel-I2S-DMA.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

class DisplayManager {
public:
  DisplayManager() = default;

  bool begin(uint8_t initialBrightness);

  void setBrightness(uint8_t brightness);
  uint8_t getBrightness() const { return brightness_; }
  void showBrightnessOverlay(uint8_t brightness);
  void tick(); // Called continuously by background FreeRTOS task so animations never stutter!

  void showBootSplash();
  // showJoinQr=false: password text; true: scan-to-join Wi-Fi QR code
  void showWifiSetupScreen(const char* apSsid);
  void showQrSetupScreen(const String& setupUrl, const String& ipText, bool showTextFallback = false);
  void showWaitingForMusicScreen();
  bool isShowingWaitingScreen() const { return animMode_ == AnimMode::WAITING_VINYL; }
  void showStatusMessage(const char* title, const char* line1, const char* line2 = nullptr, uint16_t titleColor = 0x1DB9);

  bool renderJpegCover(const uint8_t* jpegData, size_t jpegLen);
  void redrawCachedCover();
  void clearCoverCache();

  void sleepDisplay();
  bool isSleeping() const { return sleeping_; }
  bool hasCover() const { return hasCover_; }

private:
  enum class AnimMode {
    NONE,
    BOOT_WAVE,
    WIFI_PULSE,
    WAITING_VINYL
  };

  MatrixPanel_I2S_DMA* matrix_ = nullptr;
  SemaphoreHandle_t mutex_ = nullptr;
  uint8_t brightness_ = 110;
  bool sleeping_ = false;

  volatile AnimMode animMode_ = AnimMode::NONE;
  uint32_t lastAnimFrameMs_ = 0;
  uint8_t animStep_ = 0;

  bool hasCover_ = false;
  uint16_t coverBuffer_[64 * 64] = {0};
  uint16_t animBuffer_[64 * 64]  = {0}; // Offscreen buffer prevents any white-background flicker!
  uint8_t gammaLut_[256] = {0};

  bool overlayActive_ = false;
  uint32_t overlayUntilMs_ = 0;

  void lock() const { if (mutex_) xSemaphoreTakeRecursive(mutex_, portMAX_DELAY); }
  void unlock() const { if (mutex_) xSemaphoreGiveRecursive(mutex_); }

  void initGammaLut();
  uint16_t applyGamma565(uint16_t raw565) const;
  void blitBuffer(const uint16_t* buf);
  void drawCenteredText(const char* text, int16_t y, uint16_t color);
  void drawMicroCenteredText(const char* text, int16_t y, uint16_t color);
  void drawVinylSprite(int16_t cx, int16_t cy, uint8_t angleStep, int16_t radius = 12);
  void drawMusicNoteSprite(int16_t x, int16_t y, uint16_t color);
  void drawHeartSprite(int16_t x, int16_t y, uint16_t color);
  void drawSunSprite(int16_t cx, int16_t cy, uint16_t color);
  void drawBootPetFrame(uint8_t step);
  void drawWifiArcsFrame(uint8_t step);
  void drawWaitingVinylFrame(uint8_t step);
  void drawFramedQr(const char* payload, uint16_t rim, uint16_t innerRim, uint16_t bg);
};
