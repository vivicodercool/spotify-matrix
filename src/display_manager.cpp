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

  void displayAnimTaskFn(void* arg) {
    auto* self = static_cast<DisplayManager*>(arg);
    while (true) {
      self->tick();
      vTaskDelay(pdMS_TO_TICKS(25));
    }
  }

  // Offscreen 64x64 buffer drawing helpers for tear-free / flicker-free light-background animation
  inline void bufPlot(uint16_t* buf, int x, int y, uint16_t col) {
    if (x >= 0 && x < 64 && y >= 0 && y < 64) {
      buf[y * 64 + x] = col;
    }
  }

  void bufHLine(uint16_t* buf, int x, int y, int w, uint16_t col) {
    if (y < 0 || y >= 64 || w <= 0) return;
    int xEnd = x + w;
    if (x < 0) x = 0;
    if (xEnd > 64) xEnd = 64;
    for (int ix = x; ix < xEnd; ++ix) {
      buf[y * 64 + ix] = col;
    }
  }

  void bufLine(uint16_t* buf, int x0, int y0, int x1, int y1, uint16_t col) {
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
    int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    while (true) {
      bufPlot(buf, x0, y0, col);
      if (x0 == x1 && y0 == y1) break;
      int e2 = 2 * err;
      if (e2 >= dy) { err += dy; x0 += sx; }
      if (e2 <= dx) { err += dx; y0 += sy; }
    }
  }

  void bufFillCircle(uint16_t* buf, int cx, int cy, int r, uint16_t col) {
    int r2 = r * r;
    for (int dy = -r; dy <= r; ++dy) {
      for (int dx = -r; dx <= r; ++dx) {
        if (dx * dx + dy * dy <= r2) {
          bufPlot(buf, cx + dx, cy + dy, col);
        }
      }
    }
  }

  void bufRing(uint16_t* buf, int cx, int cy, int r, uint16_t col) {
    int rMin2 = (r - 1) * (r - 1);
    int rMax2 = r * r + r;
    for (int dy = -r; dy <= r; ++dy) {
      for (int dx = -r; dx <= r; ++dx) {
        int d2 = dx * dx + dy * dy;
        if (d2 > rMin2 && d2 <= rMax2) {
          bufPlot(buf, cx + dx, cy + dy, col);
        }
      }
    }
  }

  void bufLargeHeart(uint16_t* buf, int x, int y, uint16_t col, uint16_t shineCol) {
    bufHLine(buf, x + 1, y,     3, col);
    bufHLine(buf, x + 7, y,     3, col);
    bufHLine(buf, x,     y + 1, 5, col);
    bufHLine(buf, x + 6, y + 1, 5, col);
    bufHLine(buf, x,     y + 2, 11, col);
    bufHLine(buf, x,     y + 3, 11, col);
    bufHLine(buf, x,     y + 4, 11, col);
    bufHLine(buf, x + 1, y + 5, 9, col);
    bufHLine(buf, x + 2, y + 6, 7, col);
    bufHLine(buf, x + 3, y + 7, 5, col);
    bufHLine(buf, x + 4, y + 8, 3, col);
    bufPlot(buf,  x + 5, y + 9, col);

    // Specular shine in top-left lobe
    bufPlot(buf, x + 2, y + 2, shineCol);
    bufPlot(buf, x + 3, y + 2, shineCol);
    bufPlot(buf, x + 2, y + 3, shineCol);
  }
}

bool DisplayManager::begin(uint8_t initialBrightness) {
  mutex_ = xSemaphoreCreateRecursiveMutex();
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

  // Dedicated background FreeRTOS task keeps the vinyl spinning & heart jumping smoothly
  // even while Wi-Fi or Spotify HTTPS requests are in flight!
  xTaskCreatePinnedToCore(displayAnimTaskFn, "disp_anim", 4096, this, 1, nullptr, 0);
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
  lock();
  brightness_ = brightness;
  if (matrix_ && !sleeping_) {
    matrix_->setBrightness8(brightness_);
  }
  unlock();
}

void DisplayManager::drawMusicNoteSprite(int16_t x, int16_t y, uint16_t color) {
  if (!matrix_) return;
  matrix_->drawFastHLine(x + 1, y, 6, color);
  matrix_->drawFastHLine(x + 1, y + 1, 6, color);
  matrix_->drawFastVLine(x + 1, y, 6, color);
  matrix_->drawFastVLine(x + 6, y, 5, color);
  matrix_->fillRect(x, y + 5, 2, 2, color);
  matrix_->fillRect(x + 5, y + 4, 2, 2, color);
}

void DisplayManager::drawHeartSprite(int16_t x, int16_t y, uint16_t color) {
  if (!matrix_) return;
  matrix_->drawFastHLine(x + 1, y, 2, color);
  matrix_->drawFastHLine(x + 4, y, 2, color);
  matrix_->drawFastHLine(x, y + 1, 7, color);
  matrix_->drawFastHLine(x, y + 2, 7, color);
  matrix_->drawFastHLine(x + 1, y + 3, 5, color);
  matrix_->drawFastHLine(x + 2, y + 4, 3, color);
  matrix_->drawPixel(x + 3, y + 5, color);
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

void DisplayManager::drawVinylSprite(int16_t cx, int16_t cy, uint8_t angleStep, int16_t radius) {
  if (!matrix_) return;
  uint16_t discDark   = matrix_->color565(24, 26, 34);
  uint16_t discRim    = matrix_->color565(55, 60, 78);
  uint16_t sheen      = matrix_->color565(95, 105, 135);
  uint16_t labelCoral = matrix_->color565(255, 105, 135);
  uint16_t labelInner = matrix_->color565(255, 190, 120);

  matrix_->fillCircle(cx, cy, radius, discDark);
  matrix_->drawCircle(cx, cy, radius, discRim);
  if (radius >= 9) {
    matrix_->drawCircle(cx, cy, radius - 3, matrix_->color565(36, 40, 52));
  }

  int16_t sOut = radius - 4;
  int16_t sIn  = 4;
  switch (angleStep & 0x03) {
    case 0:
      matrix_->drawLine(cx - sOut, cy - sOut, cx - sIn, cy - sIn, sheen);
      matrix_->drawLine(cx + sIn,  cy + sIn,  cx + sOut, cy + sOut, sheen);
      break;
    case 1:
      matrix_->drawFastVLine(cx, cy - radius + 2, radius - 6, sheen);
      matrix_->drawFastVLine(cx, cy + 5, radius - 6, sheen);
      break;
    case 2:
      matrix_->drawLine(cx + sOut, cy - sOut, cx + sIn, cy - sIn, sheen);
      matrix_->drawLine(cx - sIn,  cy + sIn,  cx - sOut, cy + sOut, sheen);
      break;
    case 3:
      matrix_->drawFastHLine(cx - radius + 2, cy, radius - 6, sheen);
      matrix_->drawFastHLine(cx + 5, cy, radius - 6, sheen);
      break;
  }

  matrix_->fillCircle(cx, cy, 4, labelCoral);
  matrix_->drawCircle(cx, cy, 2, labelInner);
  matrix_->drawPixel(cx, cy, 0);
}

void DisplayManager::showBrightnessOverlay(uint8_t brightness) {
  lock();
  setBrightness(brightness);
  if (!matrix_) {
    unlock();
    return;
  }

  sleeping_ = false;
  matrix_->setBrightness8(brightness_);

  if (hasCover_) {
    blitBuffer(coverBuffer_);
  } else if (animMode_ == AnimMode::WAITING_VINYL) {
    drawWaitingVinylFrame(animStep_);
  }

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
  unlock();
}

void DisplayManager::tick() {
  lock();
  const uint32_t now = millis();

  if (overlayActive_ && static_cast<int32_t>(now - overlayUntilMs_) >= 0) {
    overlayActive_ = false;
    if (hasCover_ && !sleeping_ && animMode_ == AnimMode::NONE) {
      blitBuffer(coverBuffer_);
    } else if (animMode_ == AnimMode::WAITING_VINYL) {
      drawWaitingVinylFrame(animStep_);
    }
  }

  if (!sleeping_ && !overlayActive_) {
    if (animMode_ == AnimMode::BOOT_WAVE && (now - lastAnimFrameMs_ >= 230)) {
      lastAnimFrameMs_ = now;
      animStep_ = (animStep_ + 1) % 10;
      drawBootPetFrame(animStep_);
    } else if (animMode_ == AnimMode::WIFI_PULSE && (now - lastAnimFrameMs_ >= 360)) {
      lastAnimFrameMs_ = now;
      animStep_ = (animStep_ + 1) % 4;
      drawWifiArcsFrame(animStep_);
    } else if (animMode_ == AnimMode::WAITING_VINYL && (now - lastAnimFrameMs_ >= 150)) {
      lastAnimFrameMs_ = now;
      animStep_++;
      drawWaitingVinylFrame(animStep_);
    }
  }
  unlock();
}

void DisplayManager::drawCenteredText(const char* text, int16_t y, uint16_t color) {
  if (!matrix_ || !text) return;
  int len = strlen(text);
  int visualW = (len > 0) ? (len * 6 - 1) : 0;
  int x = (64 - visualW) / 2;
  if (x < 1) x = 1;
  matrix_->setCursor(x, y);
  matrix_->setTextColor(color);
  matrix_->print(text);
}

void DisplayManager::drawMicroCenteredText(const char* text, int16_t y, uint16_t color) {
  if (!matrix_ || !text) return;

  struct MicroGlyph {
    char ch;
    uint8_t w;
    uint8_t rows[5];
  };

  // Proportional 5px-tall micro-font (bit 0 = leftmost column)
  static const MicroGlyph kFont[] = {
    {'A', 3, {0x2, 0x5, 0x7, 0x5, 0x5}},
    {'B', 3, {0x3, 0x5, 0x3, 0x5, 0x3}},
    {'C', 3, {0x6, 0x1, 0x1, 0x1, 0x6}},
    {'D', 3, {0x3, 0x5, 0x5, 0x5, 0x3}},
    {'E', 3, {0x7, 0x1, 0x3, 0x1, 0x7}},
    {'F', 3, {0x7, 0x1, 0x3, 0x1, 0x1}},
    {'G', 4, {0x6, 0x1, 0xD, 0x9, 0x6}},
    {'H', 3, {0x5, 0x5, 0x7, 0x5, 0x5}},
    {'I', 3, {0x7, 0x2, 0x2, 0x2, 0x7}},
    {'J', 3, {0x4, 0x4, 0x4, 0x5, 0x2}},
    {'K', 3, {0x5, 0x5, 0x3, 0x5, 0x5}},
    {'L', 3, {0x1, 0x1, 0x1, 0x1, 0x7}},
    {'M', 5, {0x11, 0x1B, 0x15, 0x11, 0x11}},
    {'N', 4, {0x9, 0xB, 0xD, 0x9, 0x9}},
    {'O', 3, {0x7, 0x5, 0x5, 0x5, 0x7}},
    {'P', 3, {0x7, 0x5, 0x7, 0x1, 0x1}},
    {'Q', 3, {0x2, 0x5, 0x5, 0x2, 0x4}},
    {'R', 3, {0x3, 0x5, 0x3, 0x5, 0x5}},
    {'S', 3, {0x7, 0x1, 0x7, 0x4, 0x7}},
    {'T', 3, {0x7, 0x2, 0x2, 0x2, 0x2}},
    {'U', 3, {0x5, 0x5, 0x5, 0x5, 0x7}},
    {'V', 3, {0x5, 0x5, 0x5, 0x5, 0x2}},
    {'W', 5, {0x11, 0x11, 0x15, 0x1B, 0x11}},
    {'X', 3, {0x5, 0x5, 0x2, 0x5, 0x5}},
    {'Y', 3, {0x5, 0x5, 0x2, 0x2, 0x2}},
    {'Z', 3, {0x7, 0x4, 0x2, 0x1, 0x7}},
    {'\'', 1, {0x1, 0x1, 0x0, 0x0, 0x0}},
    {' ', 2, {0x0, 0x0, 0x0, 0x0, 0x0}},
  };

  auto findGlyph = [&](char c) -> const MicroGlyph* {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    for (const auto& g : kFont) {
      if (g.ch == c) return &g;
    }
    return &kFont[sizeof(kFont) / sizeof(kFont[0]) - 1];
  };

  int totalW = 0;
  size_t n = strlen(text);
  for (size_t i = 0; i < n; ++i) {
    totalW += findGlyph(text[i])->w;
    if (i + 1 < n) totalW += 1;
  }

  int x = (64 - totalW) / 2;
  if (x < 1) x = 1;

  for (size_t i = 0; i < n; ++i) {
    const MicroGlyph* g = findGlyph(text[i]);
    for (int row = 0; row < 5; ++row) {
      uint8_t mask = g->rows[row];
      for (int col = 0; col < g->w; ++col) {
        if (mask & (1 << col)) {
          matrix_->drawPixel(x + col, y + row, color);
        }
      }
    }
    x += g->w + 1;
  }
}

void DisplayManager::drawBootPetFrame(uint8_t step) {
  if (!matrix_) return;

  // Map 10-step greeting cycle: sit (0,1) -> wave back-and-forth (2..8) -> sit (9)
  uint8_t pose = 0;
  uint8_t s = step % 10;
  if (s >= 2 && s <= 8) {
    pose = ((s % 2) == 0) ? 1 : 2;
  }

  // Phoebe's fluffy white bichon / mini poodle-shih-tzu pup (16x15)
  static const char* const kDogFrames[3][15] = {
    { // Pose 0: Sitting & smiling (curly puff tail down at hip)
      "......WCCCW.....",
      ".....WCCCCCW....",
      "....SWWWWWWWS...",
      "...SSWKWWWKWSS..",
      "...SSWWCKCWWSS..",
      "...SS.WWPWW.SS..",
      "....S..WWW..S...",
      "......SWWWS.....",
      ".....WWCCCWW....",
      ".....WWWWWWW....",
      ".....WWWWWWW....",
      ".....WWWWWWW.WW.",
      ".....SWWSWWWSWW.",
      ".....WWS..WWS...",
      ".....WW...WW...."
    },
    { // Pose 1: Left paw raised high-in, hip puff tail wags up
      "......WCCCW.....",
      ".....WCCCCCW....",
      "....SWWWWWWWS...",
      "...SSWKWWWKWSS..",
      "...SSWWCKCWWSS..",
      "...SS.WWPWW.SS..",
      ".CC.S..WWW..S...",
      ".CW...SWWWS.....",
      "..WWWWWCCCWW....",
      "...WWWWWWWWW....",
      ".....WWWWWWW.WW.",
      ".....WWWWWWWSWW.",
      ".....SWWSWWWSW..",
      "......WS..WWS...",
      "......W...WW...."
    },
    { // Pose 2: Left paw swings out-left, hip puff tail wags down
      "......WCCCW.....",
      ".....WCCCCCW....",
      "....SWWWWWWWS...",
      "...SSWKWWWKWSS..",
      "...SSWWCKCWWSS..",
      "...SS.WWPWW.SS..",
      "....S..WWW..S...",
      "CC....SWWWS.....",
      "CWWW.WWCCCWW....",
      "..WWWWWWWWWW....",
      ".....WWWWWWW....",
      ".....WWWWWWW..WW",
      ".....SWWSWWWSWWW",
      "......WS..WWS.W.",
      "......W...WW...."
    }
  };

  // Ryan's little orange tabby cat with white mitten paws (16x15)
  static const char* const kCatFrames[3][15] = {
    { // Pose 0: Sitting with upright curved tail
      ".....O.....O....",
      "....OPO...OPO...",
      "....OOOTOTOOO...",
      "....OOKOTOKOO...",
      "...TOOWWPWWOOT..",
      "....TOOWWWOOT...",
      "......TOOOT...W.",
      ".....OOWWWOO..O.",
      ".....OOWWWOO..O.",
      ".....TOOOOOT..O.",
      ".....OOOOOOO.OO.",
      ".....TOOOOOTOO..",
      ".....OOTOOOT....",
      ".....WW...WW....",
      ".....WW...WW...."
    },
    { // Pose 1: White-mitten paw raised high-in, tail curls in
      ".....O.....O....",
      "....OPO...OPO...",
      "....OOOTOTOOO...",
      "....OOKOTOKOO...",
      "...TOOWWPWWOOT..",
      "....TOOWWWOOT...",
      ".WW...TOOOT..W..",
      ".WO..OOWWWOO.O..",
      "..OOOOOWWWOO.O..",
      "...OOTOOOOOT.O..",
      ".....OOOOOOOOO..",
      ".....TOOOOOTO...",
      "......OTOOOT....",
      "......W...WW....",
      "......W...WW...."
    },
    { // Pose 2: White-mitten paw swings out-left, tail flicks right
      ".....O.....O....",
      "....OPO...OPO...",
      "....OOOTOTOOO...",
      "....OOKOTOKOO...",
      "...TOOWWPWWOOT..",
      "....TOOWWWOOT...",
      "......TOOOT....W",
      "WW...OOWWWOO...O",
      "WOOO.OOWWWOO...O",
      "..OOOTOOOOOT..OO",
      ".....OOOOOOO.OO.",
      ".....TOOOOOTOO..",
      "......OTOOOT....",
      "......W...WW....",
      "......W...WW...."
    }
  };

  const uint16_t colC = matrix_->color565(255, 252, 245); // Snow fluff highlight
  const uint16_t colW = matrix_->color565(222, 218, 210); // Warm white fluff / mitten
  const uint16_t colS = matrix_->color565(150, 142, 138); // Curly floppy ear & fluff contour
  const uint16_t colO = matrix_->color565(245, 132, 32);  // Bright ginger cat orange
  const uint16_t colT = matrix_->color565(180, 72, 16);   // Deep marmalade tabby stripe
  const uint16_t colP = matrix_->color565(250, 105, 140); // Rosy pink tongue / nose / inner ear
  const uint16_t colK = matrix_->color565(14, 15, 22);    // Dark button eyes & puppy nose

  const bool isCat = (DisplayConfig::GIFT_PROFILE == DisplayConfig::GiftProfile::RYAN_CAT);
  const char* const* rows = isCat ? kCatFrames[pose] : kDogFrames[pose];

  const int16_t ox = 44;
  const int16_t oy = 44;

  for (int r = 0; r < 15; ++r) {
    const char* line = rows[r];
    for (int c = 0; c < 16 && line[c] != '\0'; ++c) {
      uint16_t pix = 0;
      switch (line[c]) {
        case 'C': pix = colC; break;
        case 'W': pix = colW; break;
        case 'S': pix = colS; break;
        case 'O': pix = colO; break;
        case 'T': pix = colT; break;
        case 'P': pix = colP; break;
        case 'K': pix = colK; break;
        default:  pix = 0;    break;
      }
      matrix_->drawPixel(ox + c, oy + r, pix);
    }
  }
}

void DisplayManager::showBootSplash() {
  lock();
  if (!matrix_) { unlock(); return; }
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t frameCol = matrix_->color565(22, 85, 45);
  uint16_t mint     = matrix_->color565(30, 215, 96);
  uint16_t cream    = matrix_->color565(235, 225, 210);
  uint16_t blush    = matrix_->color565(255, 130, 160);

  matrix_->drawRoundRect(1, 1, 62, 62, 7, frameCol);
  matrix_->drawPixel(0, 0, mint);
  matrix_->drawPixel(63, 0, mint);
  matrix_->drawPixel(0, 63, mint);
  matrix_->drawPixel(63, 63, mint);

  // Personal greeting with bottom-right waving pet companion
  // "Hi," centered as one word; the comma is drawn 2 px lower and 1 px left so it sits below the baseline
  const int16_t hiX = (64 - (3 * 6 - 1)) / 2;
  matrix_->setTextColor(blush);
  matrix_->setCursor(hiX, 13);
  matrix_->print("Hi");
  matrix_->setCursor(hiX + 11, 15);
  matrix_->print(",");
  drawCenteredText(DisplayConfig::GREETING_NAME, 25, mint);

  animMode_ = AnimMode::BOOT_WAVE;
  animStep_ = 0;
  lastAnimFrameMs_ = millis();
  drawBootPetFrame(0);
  unlock();
}

void DisplayManager::drawWifiArcsFrame(uint8_t step) {
  if (!matrix_) return;
  uint16_t onCol  = matrix_->color565(30, 215, 96);
  uint16_t dimCol = matrix_->color565(18, 45, 28);

  matrix_->fillRect(20, 4, 24, 15, 0);
  matrix_->fillCircle(32, 16, 1, onCol);

  uint16_t c1 = (step >= 1) ? onCol : dimCol;
  matrix_->drawFastHLine(29, 12, 7, c1);
  matrix_->drawPixel(28, 13, c1);
  matrix_->drawPixel(36, 13, c1);

  uint16_t c2 = (step >= 2) ? onCol : dimCol;
  matrix_->drawFastHLine(27, 9, 11, c2);
  matrix_->drawFastHLine(25, 10, 2, c2);
  matrix_->drawFastHLine(38, 10, 2, c2);
  matrix_->drawPixel(24, 11, c2);
  matrix_->drawPixel(40, 11, c2);

  uint16_t c3 = (step >= 3) ? onCol : dimCol;
  matrix_->drawFastHLine(25, 6, 15, c3);
  matrix_->drawFastHLine(23, 7, 2, c3);
  matrix_->drawFastHLine(40, 7, 2, c3);
  matrix_->drawPixel(22, 8, c3);
  matrix_->drawPixel(42, 8, c3);
}

// Light squares of the setup QR codes. Kept dim: a full-panel QR in bright white draws enough
// current to starve the Wi-Fi radio (70% packet loss at default brightness on USB power).
// Phone cameras still read dim gray against black.
static constexpr uint8_t kQrLight = 60;

void DisplayManager::showWifiSetupScreen(const char* apSsid) {
  lock();
  if (!matrix_) { unlock(); return; }
  sleeping_ = false;
  animMode_ = AnimMode::NONE;
  matrix_->setBrightness8(brightness_);
  // Standard Wi-Fi QR for an open network: phone cameras offer "Join SpotifyMatrix-Setup".
  // 28 characters, so it fits the same small QR (version 2) as the Spotify setup code.
  String payload = String("WIFI:S:") + apSsid + ";;";
  drawFramedQr(payload.c_str(), matrix_->color565(40, 120, 235),  // blue rim
               matrix_->color565(20, 58, 118), matrix_->color565(8, 16, 34));
  unlock();
}

// Version-2 QR (25 modules, 50 px) inside a double rounded rim on a dark background.
// Shared by the Wi-Fi join QR (blue) and the Spotify setup QR (green) so they look identical.
void DisplayManager::drawFramedQr(const char* payload, uint16_t rim, uint16_t innerRim, uint16_t bg) {
  QRCode qrcode;
  uint8_t qrcodeBytes[qrcode_getBufferSize(2)];
  qrcode_initText(&qrcode, qrcodeBytes, 2, ECC_LOW, payload);

  matrix_->fillScreen(bg);
  matrix_->drawRoundRect(0, 0, 64, 64, 7, rim);
  matrix_->drawRoundRect(1, 1, 62, 62, 6, innerRim);
  matrix_->fillRoundRect(3, 3, 58, 58, 4, matrix_->color565(kQrLight, kQrLight, kQrLight));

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

void DisplayManager::showQrSetupScreen(const String& setupUrl, const String& ipText, bool showTextFallback) {
  lock();
  if (!matrix_) { unlock(); return; }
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
    unlock();
    return;
  }

  if (setupUrl.length() <= 31) {
    drawFramedQr(setupUrl.c_str(), matrix_->color565(30, 195, 90),  // green rim
                 matrix_->color565(18, 95, 45), matrix_->color565(10, 28, 16));
    unlock();
    return;
  }

  // Longer URL needs a version-3 QR, which fills the panel: no room for the frame
  QRCode qrcode;
  uint8_t qrcodeBytes[qrcode_getBufferSize(3)];
  qrcode_initText(&qrcode, qrcodeBytes, 3, ECC_LOW, setupUrl.c_str());
  matrix_->fillScreen(matrix_->color565(kQrLight, kQrLight, kQrLight));
  const int scale = 2;
  const int offset = (64 - (qrcode.size * scale)) / 2;
  for (uint8_t y = 0; y < qrcode.size; ++y) {
    for (uint8_t x = 0; x < qrcode.size; ++x) {
      if (qrcode_getModule(&qrcode, x, y)) {
        matrix_->fillRect(offset + x * scale, offset + y * scale, scale, scale, 0);
      }
    }
  }
  unlock();
}

void DisplayManager::drawWaitingVinylFrame(uint8_t step) {
  if (!matrix_) return;

  // Soft warm slightly-white background (borderless edge-to-edge canvas!)
  // Kept dim: a bright full-panel background starves the Wi-Fi radio (67% packet loss at 92,90,85)
  const uint16_t softWhiteBg = matrix_->color565(58, 56, 53);
  const uint16_t discDark    = matrix_->color565(16, 18, 26);
  const uint16_t discRim     = matrix_->color565(42, 46, 62);
  const uint16_t grooveCol   = matrix_->color565(34, 38, 52);
  const uint16_t sheen       = matrix_->color565(125, 138, 172);
  const uint16_t labelCoral  = matrix_->color565(255, 90, 125);
  const uint16_t labelInner  = matrix_->color565(255, 195, 115);
  const uint16_t heartPink   = matrix_->color565(250, 50, 110);
  const uint16_t heartShine  = matrix_->color565(255, 240, 246);

  // 1. Fill offscreen 64x64 frame with soft slightly-white background (zero flicker!)
  for (int i = 0; i < 64 * 64; ++i) {
    animBuffer_[i] = softWhiteBg;
  }

  // 2. Draw large 37x37 spinning vinyl record centered nicely at (24, 32)
  const int cx = 24;
  const int cy = 32;
  bufFillCircle(animBuffer_, cx, cy, 18, discDark);
  bufRing(animBuffer_, cx, cy, 18, discRim);
  bufRing(animBuffer_, cx, cy, 14, grooveCol);
  bufRing(animBuffer_, cx, cy, 10, grooveCol);

  // Rotating 8-angle specular reflection across vinyl grooves
  float angle = (static_cast<float>(step & 0x07) * 3.14159265f) / 4.0f;
  float cs = cosf(angle);
  float sn = sinf(angle);
  int x1 = cx + static_cast<int>(roundf(cs * 8.0f));
  int y1 = cy + static_cast<int>(roundf(sn * 8.0f));
  int x2 = cx + static_cast<int>(roundf(cs * 16.0f));
  int y2 = cy + static_cast<int>(roundf(sn * 16.0f));
  int x3 = cx - static_cast<int>(roundf(cs * 8.0f));
  int y3 = cy - static_cast<int>(roundf(sn * 8.0f));
  int x4 = cx - static_cast<int>(roundf(cs * 16.0f));
  int y4 = cy - static_cast<int>(roundf(sn * 16.0f));
  bufLine(animBuffer_, x1, y1, x2, y2, sheen);
  bufLine(animBuffer_, x3, y3, x4, y4, sheen);

  // Center vinyl label + dark spindle hole
  bufFillCircle(animBuffer_, cx, cy, 6, labelCoral);
  bufRing(animBuffer_, cx, cy, 3, labelInner);
  bufFillCircle(animBuffer_, cx, cy, 1, discDark);

  // 3. Draw plump 11x10 jumping pink heart on the right
  static const int8_t heartBounce[8] = {0, -3, -5, -7, -5, -3, 0, 0};
  int hy = 22 + heartBounce[step & 0x07];
  bufLargeHeart(animBuffer_, 46, hy, heartPink, heartShine);

  // 4. Blit complete composed frame atomically to HUB75 DMA panel
  blitBuffer(animBuffer_);
}

void DisplayManager::showWaitingForMusicScreen() {
  lock();
  if (!matrix_) { unlock(); return; }
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);

  if (animMode_ != AnimMode::WAITING_VINYL) {
    animMode_ = AnimMode::WAITING_VINYL;
    animStep_ = 0;
    lastAnimFrameMs_ = millis();
    drawWaitingVinylFrame(0);
  }
  unlock();
}

void DisplayManager::showStatusMessage(const char* title, const char* line1, const char* line2, uint16_t titleColor) {
  lock();
  if (!matrix_) { unlock(); return; }
  sleeping_ = false;
  animMode_ = AnimMode::NONE;
  matrix_->setBrightness8(brightness_);
  matrix_->fillScreen(0);

  uint16_t border = matrix_->color565(32, 38, 48);
  uint16_t cream  = matrix_->color565(225, 220, 212);
  uint16_t muted  = matrix_->color565(155, 165, 175);

  matrix_->drawRoundRect(0, 0, 64, 64, 6, border);

  if (title && title[0] != '\0') {
    drawMusicNoteSprite(29, 5, titleColor);
    drawCenteredText(title, 18, titleColor);
    if (line1) drawCenteredText(line1, 33, cream);
    if (line2) drawCenteredText(line2, 45, muted);
  } else {
    drawMusicNoteSprite(29, 8, titleColor);
    if (line1) drawCenteredText(line1, 26, cream);
    if (line2) drawCenteredText(line2, 38, muted);
  }
  unlock();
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

  lock();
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
  blitBuffer(coverBuffer_);
  unlock();
  return true;
}

void DisplayManager::blitBuffer(const uint16_t* buf) {
  if (!matrix_ || !buf) return;
  for (int y = 0; y < 64; ++y) {
    const int rowOffset = y * 64;
    for (int x = 0; x < 64; ++x) {
      matrix_->drawPixel(x, y, buf[rowOffset + x]);
    }
  }
}

void DisplayManager::redrawCachedCover() {
  lock();
  if (!matrix_ || !hasCover_) { unlock(); return; }
  animMode_ = AnimMode::NONE;
  sleeping_ = false;
  matrix_->setBrightness8(brightness_);
  blitBuffer(coverBuffer_);
  unlock();
}

void DisplayManager::clearCoverCache() {
  lock();
  hasCover_ = false;
  memset(coverBuffer_, 0, sizeof(coverBuffer_));
  unlock();
}

void DisplayManager::sleepDisplay() {
  lock();
  if (!matrix_ || sleeping_) { unlock(); return; }
  sleeping_ = true;
  animMode_ = AnimMode::NONE;
  // Cover cache kept so a button press or resumed song can redraw it instantly
  matrix_->fillScreen(0);
  matrix_->setBrightness8(0);
  unlock();
}
