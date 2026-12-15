#include "display_manager.h"
#include "config.h"

#include <JPEGDEC.h>
#include <qrcode.h>
#include <math.h>

namespace {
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

// ============================================================================
// Cute Pixel-Art Sprites
// ============================================================================

void DisplayManager::drawMusicNoteSprite(int16_t x, int16_t y, uint16_t color) {
  if (!matrix_) return;
  // Cute 7x8 beamed eighth-note pair (♫)
  matrix_->drawFastHLine(x + 1, y, 6, color);
  matrix_->drawFastHLine(x + 1, y + 1, 6, color);
  matrix_->drawFastVLine(x + 1, y, 6, color);
  matrix_->drawFastVLine(x + 6, y, 5, color);
  matrix_->fillRect(x, y + 5, 2, 2, color);
  matrix_->fillRect(x + 5, y + 4, 2, 2, color);
}

void DisplayManager::drawHeartSprite(int16_t x, int16_t y, uint16_t color) {
  if (!matrix_) return;
  // Tiny 7x6 pixel heart (used on boot splash)
  matrix_->drawFastHLine(x + 1, y, 2, color);
  matrix_->drawFastHLine(x + 4, y, 2, color);
  matrix_->drawFastHLine(x, y + 1, 7, color);
  matrix_->drawFastHLine(x, y + 2, 7, color);
  matrix_->drawFastHLine(x + 1, y + 3, 5, color);
  matrix_->drawFastHLine(x + 2, y + 4, 3, color);
  matrix_->drawPixel(x + 3, y + 5, color);
}

void DisplayManager::drawLargeHeartSprite(int16_t x, int16_t y, uint16_t color, uint16_t shineColor) {
  if (!matrix_) return;
  // Plump 11x10 pixel-art heart with specular shine
  matrix_->drawFastHLine(x + 1, y,     3, color);
  matrix_->drawFastHLine(x + 7, y,     3, color);
  matrix_->drawFastHLine(x,     y + 1, 5, color);
  matrix_->drawFastHLine(x + 6, y + 1, 5, color);
  matrix_->drawFastHLine(x,     y + 2, 11, color);
  matrix_->drawFastHLine(x,     y + 3, 11, color);
  matrix_->drawFastHLine(x,     y + 4, 11, color);
  matrix_->drawFastHLine(x + 1, y + 5, 9, color);
  matrix_->drawFastHLine(x + 2, y + 6, 7, color);
  matrix_->drawFastHLine(x + 3, y + 7, 5, color);
  matrix_->drawFastHLine(x + 4, y + 8, 3, color);
  matrix_->drawPixel(x + 5,     y + 9, color);

  // Cute top-left pixel highlight
  matrix_->drawPixel(x + 2, y + 2, shineColor);
  matrix_->drawPixel(x + 3, y + 2, shineColor);
  matrix_->drawPixel(x + 2, y + 3, shineColor);
}

void DisplayManager::drawSunSprite(int16_t cx, int16_t cy, uint16_t color) {
  if (!matrix_) return;
  matrix_->fillCircle(cx, cy, 2, color);
  matrix_->drawPixel(cx, cy - 4, color);
  matrix_->drawPixel(cx, cy + 4, color);
  matrix_->drawPixel(cx - 4, cy, color);
  matrix_->drawPixel(cx + 4, cy, color);
  matrix_->drawPixel(cx - 3, cy - 3, color);
  matrix_->drawPixel(cx + 3, cy - 3, color);
  matrix_->drawPixel(cx - 3, cy + 3, color);
  matrix_->drawPixel(cx + 3, cy + 3, color);
}

void DisplayManager::drawVinylSprite(int16_t cx, int16_t cy, uint8_t angleStep) {
  if (!matrix_) return;
  uint16_t discDark   = matrix_->color565(24, 26, 34);
  uint16_t discRim    = matrix_->color565(55, 60, 78);
  uint16_t sheen      = matrix_->color565(95, 105, 135);
  uint16_t labelCoral = matrix_->color565(255, 105, 135);
  uint16_t labelInner = matrix_->color565(255, 190, 120);

  matrix_->fillCircle(cx, cy, 12, discDark);
  matrix_->drawCircle(cx, cy, 12, discRim);
  matrix_->drawCircle(cx, cy, 9, matrix_->color565(36, 40, 52));

  // Rotating vinyl light reflection sheen
  switch (angleStep & 0x03) {
    case 0:
      matrix_->drawLine(cx - 7, cy - 7, cx - 4, cy - 4, sheen);
      matrix_->drawLine(cx + 4, cy + 4, cx + 7, cy + 7, sheen);
      break;
    case 1:
      matrix_->drawFastVLine(cx, cy - 10, 5, sheen);
      matrix_->drawFastVLine(cx, cy + 6, 5, sheen);
      break;
    case 2:
      matrix_->drawLine(cx + 7, cy - 7, cx + 4, cy - 4, sheen);
      matrix_->drawLine(cx - 4, cy + 4, cx - 7, cy + 7, sheen);
      break;
    case 3:
      matrix_->drawFastHLine(cx - 10, cy, 5, sheen);
      matrix_->drawFastHLine(cx + 6, cy, 5, sheen);
      break;
  }

  matrix_->fillCircle(cx, cy, 4, labelCoral);
  matrix_->drawCircle(cx, cy, 2, labelInner);
  matrix_->drawPixel(cx, cy, 0); // Spindle hole
}

void DisplayManager::drawLargeVinylSprite(int16_t cx, int16_t cy, uint8_t angleStep) {
  if (!matrix_) return;
  uint16_t discDark   = matrix_->color565(22, 24, 32);
  uint16_t discRim    = matrix_->color565(60, 66, 86);
  uint16_t grooveCol  = matrix_->color565(35, 39, 52);
  uint16_t sheen      = matrix_->color565(105, 118, 150);
  uint16_t labelCoral = matrix_->color565(255, 105, 135);
  uint16_t labelInner = matrix_->color565(255, 195, 120);

  // 37x37 vinyl disc (r = 18)
  matrix_->fillCircle(cx, cy, 18, discDark);
  matrix_->drawCircle(cx, cy, 18, discRim);
  matrix_->drawCircle(cx, cy, 14, grooveCol);
  matrix_->drawCircle(cx, cy, 10, grooveCol);

  // Smooth 8-angle rotating light sheen across the grooves
  float angle = (static_cast<float>(angleStep & 0x07) * 3.14159265f) / 4.0f;
  float cs = cosf(angle);
  float sn = sinf(angle);
  int16_t x1 = cx + static_cast<int16_t>(roundf(cs * 8.0f));
  int16_t y1 = cy + static_cast<int16_t>(roundf(sn * 8.0f));
  int16_t x2 = cx + static_cast<int16_t>(roundf(cs * 16.0f));
  int16_t y2 = cy + static_cast<int16_t>(roundf(sn * 16.0f));
  int16_t x3 = cx - static_cast<int16_t>(roundf(cs * 8.0f));
  int16_t y3 = cy - static_cast<int16_t>(roundf(sn * 8.0f));
  int16_t x4 = cx - static_cast<int16_t>(roundf(cs * 16.0f));
  int16_t y4 = cy - static_cast<int16_t>(roundf(sn * 16.0f));
  matrix_->drawLine(x1, y1, x2, y2, sheen);
  matrix_->drawLine(x3, y3, x4, y4, sheen);

  // Rich coral/peach center label + spindle hole
  matrix_->fillCircle(cx, cy, 6, labelCoral);
  matrix_->drawCircle(cx, cy, 3, labelInner);
  matrix_->fillCircle(cx, cy, 1, 0);
}

void DisplayManager::showBrightnessOverlay(uint8_t brightness) {
  setBrightness(brightness);
  if (!matrix_) return;

  sleeping_ = false;
  matrix_->setBrightness8(brightness_);

  if (hasCover_) {
    blitCoverBuffer();
  }

  // Cute floating dark pill with golden sun icon + mint progress bar
  matrix_->fillRoundRect(4, 48, 56, 13, 4, matrix_->color565(12, 14, 18));
  matrix_->drawRoundRect(4, 48, 56, 13, 4, matrix_->color565(55, 65, 60));

  drawSunSprite(12, 54, matrix_->color565(255, 200, 65));

  const int barX = 20;
  const int barY = 52;
  const int barW = 35;
  const int barH = 5;
  matrix_->fillRoundRect(barX, barY, barW, barH, 2, matrix_->color565(30, 38, 34));

  int filled = map(brightness_, DisplayConfig::MIN_BRIGHTNESS, DisplayConfig::MAX_BRIGHTNESS, 3, barW);
  filled = constrain(filled, 3, barW);
  matrix_->fillRoundRect(barX, barY, filled, barH, 2, matrix_->color565(30, 215, 96));

  overlayActive_ = true;
  overlayUntilMs_ = millis() + 1200;
}

void DisplayManager::tick() {
  const uint32_t now = millis();

  if (overlayActive_ && static_cast<int32_t>(now - overlayUntilMs_) >= 0) {
    overlayActive_ = false;
    if (hasCover_ && !sleeping_) {
      blitCoverBuffer();
    } else if (animMode_ == AnimMode::WAITING_VINYL) {
      drawWaitingVinylFrame(animStep_);
    }
  }

  if (sleeping_ || overlayActive_) return;

  if (animMode_ == AnimMode::WIFI_PULSE && (now - lastAnimFrameMs_ >= 360)) {
    lastAnimFrameMs_ = now;
    animStep_ = (animStep_ + 1) % 4;
    drawWifiArcsFrame(animStep_);
  } else if (animMode_ == AnimMode::WAITING_VINYL && (now - lastAnimFrameMs_ >= 180)) {
    lastAnimFrameMs_ = now;
    animStep_++;
    drawWaitingVinylFrame(animStep_);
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
  animMode_ = AnimMode::NONE;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t frameCol = matrix_->color565(22, 85, 45);
  uint16_t mint     = matrix_->color565(30, 215, 96);
  uint16_t cream    = matrix_->color565(235, 225, 210);
  uint16_t pink     = matrix_->color565(255, 115, 150);
  uint16_t gold     = matrix_->color565(255, 205, 85);

  matrix_->drawRoundRect(1, 1, 62, 62, 7, frameCol);
  // Subtle corner sparkles (also verifies full 64x64 row addressing)
  matrix_->drawPixel(0, 0, mint);
  matrix_->drawPixel(63, 0, mint);
  matrix_->drawPixel(0, 63, mint);
  matrix_->drawPixel(63, 63, mint);

  drawVinylSprite(29, 24, 0);
  drawMusicNoteSprite(45, 10, gold);
  drawHeartSprite(10, 11, pink);

  drawCenteredText("SPOTIFY", 42, mint);
  drawCenteredText("FRAME", 51, cream);
}

void DisplayManager::drawWifiArcsFrame(uint8_t step) {
  if (!matrix_) return;
  uint16_t onCol  = matrix_->color565(30, 215, 96);
  uint16_t dimCol = matrix_->color565(18, 45, 28);

  // Clear icon box before redrawing pulsing arcs
  matrix_->fillRect(20, 4, 24, 15, 0);

  // Base dot
  matrix_->fillCircle(32, 16, 1, onCol);

  // Inner arc
  uint16_t c1 = (step >= 1) ? onCol : dimCol;
  matrix_->drawFastHLine(29, 12, 7, c1);
  matrix_->drawPixel(28, 13, c1);
  matrix_->drawPixel(36, 13, c1);

  // Middle arc
  uint16_t c2 = (step >= 2) ? onCol : dimCol;
  matrix_->drawFastHLine(27, 9, 11, c2);
  matrix_->drawFastHLine(25, 10, 2, c2);
  matrix_->drawFastHLine(38, 10, 2, c2);
  matrix_->drawPixel(24, 11, c2);
  matrix_->drawPixel(40, 11, c2);

  // Outer arc
  uint16_t c3 = (step >= 3) ? onCol : dimCol;
  matrix_->drawFastHLine(25, 6, 15, c3);
  matrix_->drawFastHLine(23, 7, 2, c3);
  matrix_->drawFastHLine(40, 7, 2, c3);
  matrix_->drawPixel(22, 8, c3);
  matrix_->drawPixel(42, 8, c3);
}

void DisplayManager::showWifiSetupScreen(const char* apSsid) {
  if (!matrix_) return;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t border = matrix_->color565(22, 70, 40);
  uint16_t mint   = matrix_->color565(30, 215, 96);
  uint16_t cream  = matrix_->color565(235, 228, 215);
  uint16_t muted  = matrix_->color565(130, 140, 150);

  matrix_->drawRoundRect(0, 0, 64, 64, 6, border);

  animMode_ = AnimMode::WIFI_PULSE;
  animStep_ = 1;
  lastAnimFrameMs_ = millis();
  drawWifiArcsFrame(animStep_);

  drawCenteredText("Join WiFi", 21, muted);
  drawCenteredText("Spotify", 32, cream);
  drawCenteredText("Matrix", 41, cream);
  drawCenteredText("192.168.4.1", 52, mint);
  (void)apSsid;
}

void DisplayManager::showQrSetupScreen(const String& setupUrl, const String& ipText, bool showTextFallback) {
  if (!matrix_) return;
  sleeping_ = false;
  animMode_ = AnimMode::NONE;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  if (showTextFallback) {
    uint16_t border = matrix_->color565(22, 75, 42);
    uint16_t mint   = matrix_->color565(30, 215, 96);
    uint16_t cream  = matrix_->color565(235, 228, 215);
    uint16_t pink   = matrix_->color565(255, 115, 150);
    uint16_t muted  = matrix_->color565(130, 140, 150);

    matrix_->drawRoundRect(0, 0, 64, 64, 6, border);
    drawHeartSprite(11, 7, pink);
    drawMusicNoteSprite(46, 6, mint);
    drawCenteredText("SCAN/OPEN", 17, mint);
    drawCenteredText("http://", 29, muted);

    int secondDot = ipText.indexOf('.', ipText.indexOf('.') + 1);
    if (ipText.length() > 10 && secondDot > 0) {
      String part1 = ipText.substring(0, secondDot + 1);
      String part2 = ipText.substring(secondDot + 1);
      drawCenteredText(part1.c_str(), 40, cream);
      drawCenteredText(part2.c_str(), 50, cream);
    } else {
      drawCenteredText(ipText.c_str(), 44, cream);
    }
    return;
  }

  // Use compact Version 2 QR (25x25 -> 50x50px) whenever URL <= 31 chars so we can frame it in a cute mint card!
  const uint8_t qrVersion = (setupUrl.length() <= 31) ? 2 : 3;
  QRCode qrcode;
  uint8_t qrcodeBytes[qrcode_getBufferSize(3)];
  qrcode_initText(&qrcode, qrcodeBytes, qrVersion, ECC_LOW, setupUrl.c_str());

  uint16_t qrWhite = matrix_->color565(155, 155, 155); // Soft glare-free white for instant phone scan
  uint16_t mintRim = matrix_->color565(30, 195, 90);
  uint16_t darkBg  = matrix_->color565(10, 28, 16);

  if (qrVersion == 2) {
    // 50x50 QR centered at (7,7), wrapped in a rounded 58x58 white card + glowing mint outer border
    matrix_->fillScreen(darkBg);
    matrix_->drawRoundRect(0, 0, 64, 64, 7, mintRim);
    matrix_->drawRoundRect(1, 1, 62, 62, 6, matrix_->color565(18, 95, 45));
    matrix_->fillRoundRect(3, 3, 58, 58, 4, qrWhite);
  } else {
    matrix_->fillScreen(qrWhite);
  }

  const int scale = 2;
  const int offset = (64 - (qrcode.size * scale)) / 2;

  for (uint8_t y = 0; y < qrcode.size; ++y) {
    for (uint8_t x = 0; x < qrcode.size; ++x) {
      if (qrcode_getModule(&qrcode, x, y)) {
        matrix_->fillRect(offset + x * scale, offset + y * scale, scale, scale, 0);
      }
    }
  }
}

void DisplayManager::drawWaitingVinylFrame(uint8_t step) {
  if (!matrix_) return;

  // Clear interior stage while keeping rounded border intact
  matrix_->fillRect(4, 4, 56, 56, 0);

  // Big 37x37 spinning vinyl record + plump 11x10 jumping heart
  drawLargeVinylSprite(24, 33, step);

  static const int8_t heartBounce[8] = {0, -3, -5, -7, -5, -3, 0, 0};
  int16_t hy = 21 + heartBounce[step & 0x07];
  drawLargeHeartSprite(46, hy,
                       matrix_->color565(255, 105, 145),
                       matrix_->color565(255, 215, 228));
}

void DisplayManager::showWaitingForMusicScreen() {
  if (!matrix_) return;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t border = matrix_->color565(24, 75, 45);
  matrix_->drawRoundRect(0, 0, 64, 64, 7, border);

  animMode_ = AnimMode::WAITING_VINYL;
  animStep_ = 0;
  lastAnimFrameMs_ = millis();
  drawWaitingVinylFrame(0);
}

void DisplayManager::showStatusMessage(const char* title, const char* line1, const char* line2, uint16_t titleColor) {
  if (!matrix_) return;
  sleeping_ = false;
  animMode_ = AnimMode::NONE;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t border = matrix_->color565(32, 38, 48);
  uint16_t cream  = matrix_->color565(225, 220, 212);
  uint16_t muted  = matrix_->color565(155, 165, 175);

  matrix_->drawRoundRect(0, 0, 64, 64, 6, border);
  drawMusicNoteSprite(29, 5, titleColor);

  drawCenteredText(title, 18, titleColor);
  if (line1) drawCenteredText(line1, 33, cream);
  if (line2) drawCenteredText(line2, 45, muted);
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
    scaleOption = JPEG_SCALE_EIGHTH;
    scaledW = (srcW + 7) / 8;
    scaledH = (srcH + 7) / 8;
  } else if (srcW >= 240 || srcH >= 240) {
    scaleOption = JPEG_SCALE_QUARTER;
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

  animMode_ = AnimMode::NONE;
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
  animMode_ = AnimMode::NONE;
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
  animMode_ = AnimMode::NONE;
  clearCoverCache();
  matrix_->fillScreen(0);
  matrix_->setBrightness8(0);
}
