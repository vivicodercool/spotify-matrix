#include "display_manager.h"
#include "config.h"

#include <JPEGDEC.h>
#include <qrcode.h>
#include <math.h>

namespace {
  // Temporary decode scratch target used by JPEGDEC static C callback
  constexpr int MAX_DECODE_DIM = 160;
  uint16_t* g_decodeCanvas = nullptr;
  int g_decodeWidth = 0;
  int g_decodeHeight = 0;

  int jpegDrawCallback(JPEGDRAW* pDraw) {
    if (!g_decodeCanvas || !pDraw || !pDraw->pPixels) {
      return 0;
    }
    const int dstStride = g_decodeWidth;
    for (int row = 0; row < pDraw->iHeight; ++row) {
      const int y = pDraw->y + row;
      if (y < 0 || y >= g_decodeHeight) continue;
      const uint16_t* srcRow = pDraw->pPixels + (row * pDraw->iWidth);
      for (int col = 0; col < pDraw->iWidth; ++col) {
        const int x = pDraw->x + col;
        if (x < 0 || x >= g_decodeWidth) continue;
        g_decodeCanvas[y * dstStride + x] = srcRow[col];
      }
    }
    return 1;
  }
}

bool DisplayManager::begin(uint8_t initialBrightness) {
  initGammaLut();

  HUB75_I2S_CFG::i2s_pins pins = {
    MatrixPins::PIN_R1,  MatrixPins::PIN_G1, MatrixPins::PIN_B1,
    MatrixPins::PIN_R2,  MatrixPins::PIN_G2, MatrixPins::PIN_B2,
    MatrixPins::PIN_A,   MatrixPins::PIN_B,  MatrixPins::PIN_C,
    MatrixPins::PIN_D,   MatrixPins::PIN_E,
    MatrixPins::PIN_LAT, MatrixPins::PIN_OE, MatrixPins::PIN_CLK
  };

  HUB75_I2S_CFG mxconfig(
    DisplayConfig::PANEL_WIDTH,
    DisplayConfig::PANEL_HEIGHT,
    DisplayConfig::PANEL_CHAIN,
    pins
  );

  mxconfig.clkphase = false;
  mxconfig.latch_blanking = 1;
  mxconfig.i2sspeed = HUB75_I2S_CFG::HZ_10M;

  matrix_ = new MatrixPanel_I2S_DMA(mxconfig);
  if (!matrix_ || !matrix_->begin()) {
    return false;
  }

  brightness_ = initialBrightness;
  matrix_->setBrightness8(brightness_);
  matrix_->setTextWrap(false);
  matrix_->fillScreen(0);
  return true;
}

void DisplayManager::initGammaLut() {
  // Gamma ~2.0 keeps dark album art shadows rich without crushing details
  for (int i = 0; i < 256; ++i) {
    float norm = static_cast<float>(i) / 255.0f;
    int corrected = static_cast<int>(powf(norm, 2.0f) * 255.0f + 0.5f);
    if (i > 6 && corrected == 0) corrected = 1;
    gammaLut_[i] = static_cast<uint8_t>(constrain(corrected, 0, 255));
  }
}

uint16_t DisplayManager::applyGamma565(uint16_t raw565) const {
  uint8_t r = (raw565 >> 11) & 0x1F;
  uint8_t g = (raw565 >> 5) & 0x3F;
  uint8_t b = raw565 & 0x1F;

  r = gammaLut_[(r << 3) | (r >> 2)];
  g = gammaLut_[(g << 2) | (g >> 4)];
  b = gammaLut_[(b << 3) | (b >> 2)];

  return matrix_->color565(r, g, b);
}

void DisplayManager::setBrightness(uint8_t brightness) {
  brightness_ = brightness;
  if (matrix_ && !sleeping_) {
    matrix_->setBrightness8(brightness_);
  }
}

void DisplayManager::showBrightnessOverlay(uint8_t brightness) {
  setBrightness(brightness);
  if (!matrix_) return;

  sleeping_ = false;
  matrix_->setBrightness8(brightness_);

  if (hasCover_) {
    blitCoverBuffer();
  }

  // Draw sleek bottom brightness bar overlay
  const int barX = 6;
  const int barY = 55;
  const int barW = 52;
  const int barH = 5;

  matrix_->fillRect(barX - 2, barY - 2, barW + 4, barH + 4, matrix_->color565(10, 10, 10));
  matrix_->drawRect(barX - 1, barY - 1, barW + 2, barH + 2, matrix_->color565(90, 90, 90));

  int filled = map(brightness_, DisplayConfig::MIN_BRIGHTNESS, DisplayConfig::MAX_BRIGHTNESS, 2, barW);
  filled = constrain(filled, 2, barW);
  matrix_->fillRect(barX, barY, filled, barH, matrix_->color565(29, 185, 84));

  overlayActive_ = true;
  overlayUntilMs_ = millis() + 1200;
}

void DisplayManager::tick() {
  if (overlayActive_ && static_cast<int32_t>(millis() - overlayUntilMs_) >= 0) {
    overlayActive_ = false;
    if (hasCover_ && !sleeping_) {
      blitCoverBuffer();
    }
  }
}

void DisplayManager::drawCenteredText(const char* text, int16_t y, uint16_t color) {
  if (!matrix_ || !text) return;
  int len = strlen(text);
  int x = (64 - (len * 6)) / 2;
  if (x < 1) x = 1;
  matrix_->setCursor(x, y);
  matrix_->setTextColor(color);
  matrix_->print(text);
}

void DisplayManager::showBootSplash() {
  if (!matrix_) return;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  // Corner registration dots confirm full 64x64 addressing (including Address E)
  uint16_t green = matrix_->color565(29, 185, 84);
  uint16_t white = matrix_->color565(180, 180, 180);
  matrix_->fillRect(0, 0, 3, 3, green);
  matrix_->fillRect(61, 0, 3, 3, green);
  matrix_->fillRect(0, 61, 3, 3, green);
  matrix_->fillRect(61, 61, 3, 3, green);

  drawCenteredText("SPOTIFY", 20, green);
  drawCenteredText("MATRIX", 32, white);
}

void DisplayManager::showWifiSetupScreen(const char* apSsid) {
  if (!matrix_) return;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t green = matrix_->color565(29, 185, 84);
  uint16_t white = matrix_->color565(190, 190, 190);
  uint16_t gray  = matrix_->color565(110, 110, 110);

  drawCenteredText("WIFI SETUP", 4, green);
  matrix_->drawFastHLine(4, 14, 56, gray);
  drawCenteredText("Join WiFi:", 18, gray);
  drawCenteredText("Spotify", 29, white);
  drawCenteredText("Matrix", 39, white);
  drawCenteredText("192.168.4.1", 52, green);
  (void)apSsid;
}

void DisplayManager::showQrSetupScreen(const String& setupUrl, const String& ipText, bool showTextFallback) {
  if (!matrix_) return;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  if (showTextFallback) {
    uint16_t green = matrix_->color565(29, 185, 84);
    uint16_t white = matrix_->color565(190, 190, 190);
    uint16_t gray  = matrix_->color565(110, 110, 110);

    drawCenteredText("LINK ACCT", 6, green);
    drawCenteredText("Open URL:", 20, gray);

    // Split IP neatly across two lines if longer than 10 chars
    int secondDot = ipText.indexOf('.', ipText.indexOf('.') + 1);
    if (ipText.length() > 10 && secondDot > 0) {
      String part1 = ipText.substring(0, secondDot + 1);
      String part2 = ipText.substring(secondDot + 1);
      drawCenteredText(part1.c_str(), 33, white);
      drawCenteredText(part2.c_str(), 44, white);
    } else {
      drawCenteredText(ipText.c_str(), 36, white);
    }
    return;
  }

  // Version 3 QR code is 29x29 modules -> 58x58 px at 2x scale + 3px quiet zone = 64x64!
  QRCode qrcode;
  uint8_t qrcodeBytes[qrcode_getBufferSize(3)];
  qrcode_initText(&qrcode, qrcodeBytes, 3, ECC_LOW, setupUrl.c_str());

  // Soft white prevents phone camera LED glare/bloom so QR scans instantly
  uint16_t qrWhite = matrix_->color565(145, 145, 145);
  uint16_t qrBlack = 0;

  matrix_->fillScreen(qrWhite);
  const int scale = 2;
  const int offset = (64 - (qrcode.size * scale)) / 2;

  for (uint8_t y = 0; y < qrcode.size; ++y) {
    for (uint8_t x = 0; x < qrcode.size; ++x) {
      if (qrcode_getModule(&qrcode, x, y)) {
        matrix_->fillRect(offset + x * scale, offset + y * scale, scale, scale, qrBlack);
      }
    }
  }
}

void DisplayManager::showStatusMessage(const char* title, const char* line1, const char* line2, uint16_t titleColor) {
  if (!matrix_) return;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t white = matrix_->color565(185, 185, 185);
  drawCenteredText(title, 12, titleColor);
  if (line1) drawCenteredText(line1, 28, white);
  if (line2) drawCenteredText(line2, 40, white);
}

bool DisplayManager::renderJpegCover(const uint8_t* jpegData, size_t jpegLen) {
  if (!matrix_ || !jpegData || jpegLen == 0) return false;

  JPEGDEC* jpeg = new JPEGDEC();
  if (!jpeg) return false;

  if (!jpeg->openRAM(const_cast<uint8_t*>(jpegData), static_cast<int>(jpegLen), jpegDrawCallback)) {
    delete jpeg;
    return false;
  }

  const int srcW = jpeg->getWidth();
  const int srcH = jpeg->getHeight();

  int scaleOption = 0;
  int scaledW = srcW;
  int scaledH = srcH;

  if (srcW >= 500 || srcH >= 500) {
    scaleOption = JPEG_SCALE_EIGHTH; // e.g. 640x640 -> 80x80
    scaledW = (srcW + 7) / 8;
    scaledH = (srcH + 7) / 8;
  } else if (srcW >= 240 || srcH >= 240) {
    scaleOption = JPEG_SCALE_QUARTER; // e.g. 300x300 -> 75x75
    scaledW = (srcW + 3) / 4;
    scaledH = (srcH + 3) / 4;
  } else if (srcW > MAX_DECODE_DIM || srcH > MAX_DECODE_DIM) {
    scaleOption = JPEG_SCALE_HALF;
    scaledW = (srcW + 1) / 2;
    scaledH = (srcH + 1) / 2;
  }

  if (scaledW <= 0 || scaledH <= 0 || scaledW > MAX_DECODE_DIM || scaledH > MAX_DECODE_DIM) {
    jpeg->close();
    delete jpeg;
    return false;
  }

  size_t canvasBytes = static_cast<size_t>(scaledW * scaledH) * sizeof(uint16_t);
  g_decodeCanvas = static_cast<uint16_t*>(psramFound() ? ps_malloc(canvasBytes) : malloc(canvasBytes));
  if (!g_decodeCanvas) {
    g_decodeCanvas = static_cast<uint16_t*>(malloc(canvasBytes));
  }
  if (!g_decodeCanvas) {
    jpeg->close();
    delete jpeg;
    return false;
  }

  memset(g_decodeCanvas, 0, canvasBytes);
  g_decodeWidth = scaledW;
  g_decodeHeight = scaledH;

  jpeg->setPixelType(RGB565_LITTLE_ENDIAN);
  bool ok = (jpeg->decode(0, 0, scaleOption) == 1);
  jpeg->close();
  delete jpeg;

  if (!ok) {
    free(g_decodeCanvas);
    g_decodeCanvas = nullptr;
    return false;
  }

  // Resample decoded image (fast 1:1 when 64x64, center-cropped mapping otherwise) into 64x64 backbuffer
  for (int y = 0; y < 64; ++y) {
    int sy = (scaledH == 64) ? y : (y * scaledH) / 64;
    if (sy >= scaledH) sy = scaledH - 1;
    for (int x = 0; x < 64; ++x) {
      int sx = (scaledW == 64) ? x : (x * scaledW) / 64;
      if (sx >= scaledW) sx = scaledW - 1;
      uint16_t raw = g_decodeCanvas[sy * scaledW + sx];
      coverBuffer_[y * 64 + x] = applyGamma565(raw);
    }
  }

  free(g_decodeCanvas);
  g_decodeCanvas = nullptr;

  hasCover_ = true;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  blitCoverBuffer();
  return true;
}

void DisplayManager::blitCoverBuffer() {
  if (!matrix_ || !hasCover_) return;
  for (int y = 0; y < 64; ++y) {
    const int rowOffset = y * 64;
    for (int x = 0; x < 64; ++x) {
      matrix_->drawPixel(x, y, coverBuffer_[rowOffset + x]);
    }
  }
}

void DisplayManager::redrawCachedCover() {
  if (!matrix_ || !hasCover_) return;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  blitCoverBuffer();
}

void DisplayManager::clearCoverCache() {
  hasCover_ = false;
  memset(coverBuffer_, 0, sizeof(coverBuffer_));
}

void DisplayManager::sleepDisplay() {
  if (!matrix_ || sleeping_) return;
  sleeping_ = true;
  clearCoverCache(); // Clear cached Spotify artwork when sleeping per Terms minimal caching
  matrix_->fillScreen(0);
  matrix_->setBrightness8(0);
}
