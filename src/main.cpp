#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>

#include "config.h"
#include "display_manager.h"
#include "portal_server.h"
#include "spotify_client.h"

namespace {
  constexpr uint32_t kSkipSplashMagic = 0x534B4950UL; // 'SKIP'
  RTC_NOINIT_ATTR uint32_t g_skipSplashMagic;

  Preferences g_prefs;
  DisplayManager g_display;
  SpotifyClient g_spotify;
  PortalServer g_portal(g_display, g_spotify, g_prefs);

  bool g_showingQrScreen = false;
  bool g_qrTextFallback  = false;
  bool g_waitingForFirstSong = false;

  bool g_tempQrActive = false;
  uint32_t g_tempQrUntilMs = 0;
  uint32_t g_downPressStartMs = 0;
  bool g_downHoldTriggered = false;

  uint32_t g_lastBtnCheckMs = 0;
  bool g_prevUpPressed   = false;
  bool g_prevDownPressed = false;
  uint32_t g_lastWifiCheckMs = 0;
  uint32_t g_wifiLostSinceMs = 0; // 0 while connected

  void checkFactoryResetOnBoot() {
    if (digitalRead(MatrixPins::BTN_UP) == LOW && digitalRead(MatrixPins::BTN_DOWN) == LOW) {
      g_display.showStatusMessage("HOLD 5S", "Factory", "Reset...", 0xFD20);
      uint32_t start = millis();
      while (digitalRead(MatrixPins::BTN_UP) == LOW && digitalRead(MatrixPins::BTN_DOWN) == LOW) {
        if (millis() - start >= PortalConfig::RESET_HOLD_MS) {
          g_display.showStatusMessage("RESETTING", "Wiping WiFi", "& Spotify", 0xF800);
          g_prefs.clear();
          WiFi.disconnect(true, true);
          delay(1200);
          ESP.restart();
        }
        delay(50);
      }
    }
  }

  // The boot splash stays up until Up or Down is genuinely pressed (>=50 ms debounced).
  // Holding both falls through to the factory-reset check, which needs them still held.
  void waitForButtonOnSplash() {
    Serial.println("[Boot] Splash: waiting for debounced Up or Down press");

    // Ignore power-up & HUB75 DMA turn-on pin glitches, and wait for any pre-held single button
    // to release first (unless both are held together for factory reset).
    delay(120);
    while (digitalRead(MatrixPins::BTN_UP) == LOW || digitalRead(MatrixPins::BTN_DOWN) == LOW) {
      if (digitalRead(MatrixPins::BTN_UP) == LOW && digitalRead(MatrixPins::BTN_DOWN) == LOW) {
        return;
      }
      delay(15);
    }

    uint8_t heldSamples = 0;
    while (true) {
      bool up   = (digitalRead(MatrixPins::BTN_UP) == LOW);
      bool down = (digitalRead(MatrixPins::BTN_DOWN) == LOW);
      if (up || down) {
        if (++heldSamples >= 5) { // 5 * 10 ms = 50 ms continuous hold -> real human press
          // Give the other finger up to 250 ms in case this is the two-button factory reset
          uint32_t start = millis();
          while (millis() - start < 250) {
            if (digitalRead(MatrixPins::BTN_UP) == LOW && digitalRead(MatrixPins::BTN_DOWN) == LOW) {
              return;
            }
            if (digitalRead(MatrixPins::BTN_UP) != LOW && digitalRead(MatrixPins::BTN_DOWN) != LOW) {
              break;
            }
            delay(10);
          }
          // Wait for clean 30 ms release so this tap isn't read as a brightness change later
          uint8_t releasedSamples = 0;
          while (releasedSamples < 3) {
            if (digitalRead(MatrixPins::BTN_UP) != LOW && digitalRead(MatrixPins::BTN_DOWN) != LOW) {
              ++releasedSamples;
            } else {
              if (digitalRead(MatrixPins::BTN_UP) == LOW && digitalRead(MatrixPins::BTN_DOWN) == LOW) {
                return;
              }
              releasedSamples = 0;
            }
            delay(10);
          }
          Serial.println("[Boot] Splash dismissed by button press");
          return;
        }
      } else {
        heldSamples = 0;
      }
      delay(10);
    }
  }

  void enterQrSetupView() {
    g_showingQrScreen = true;
    g_waitingForFirstSong = false;
    g_display.showQrSetupScreen(g_portal.localLoginUrl(), g_portal.localIpString(), g_qrTextFallback);
  }

  // Back to whatever the frame should be showing after the Wi-Fi setup portal took over the screen
  void restoreMainView() {
    g_tempQrActive = false;
    if (!g_spotify.isAuthorized() || !g_spotify.isClientIdConfigured()) {
      enterQrSetupView();
    } else {
      g_showingQrScreen = false;
      g_waitingForFirstSong = true;
      g_display.showWaitingForMusicScreen();
      g_spotify.forceImmediatePoll();
    }
  }

  void dismissTempQrView() {
    g_tempQrActive = false;
    if (g_waitingForFirstSong) {
      g_display.showWaitingForMusicScreen();
    } else {
      g_display.redrawCachedCover();
      g_spotify.forceImmediatePoll();
    }
  }

  // Any button wakes a sleeping display; that press does nothing else
  void wakeFromSleep() {
    Serial.println("[Display] Button pressed; waking");
    g_spotify.noteUserActivity();
    if (g_display.hasCover()) {
      g_display.redrawCachedCover();
    } else {
      g_display.showWaitingForMusicScreen();
    }
    g_spotify.forceImmediatePoll();
  }

  void handleButtons() {
    if (millis() - g_lastBtnCheckMs < 35) return;
    g_lastBtnCheckMs = millis();

    bool upPressed   = (digitalRead(MatrixPins::BTN_UP) == LOW);
    bool downPressed = (digitalRead(MatrixPins::BTN_DOWN) == LOW);

    if (g_display.isSleeping() &&
        ((upPressed && !g_prevUpPressed) || (downPressed && !g_prevDownPressed))) {
      wakeFromSleep();
      g_downHoldTriggered = true; // swallow this press's release/long-hold
      g_prevUpPressed   = upPressed;
      g_prevDownPressed = downPressed;
      return;
    }

    // Rising edge on UP press
    if (upPressed && !g_prevUpPressed) {
      if (g_showingQrScreen) {
        g_qrTextFallback = !g_qrTextFallback;
        enterQrSetupView();
      } else if (g_tempQrActive) {
        g_qrTextFallback = !g_qrTextFallback;
        g_tempQrUntilMs = millis() + 10000;
        g_display.showQrSetupScreen(g_portal.localSetupUrl(), g_portal.localIpString(), g_qrTextFallback);
      } else if (g_spotify.isQuotaHalted() || g_spotify.isForbiddenHalted()) {
        g_spotify.resumeHaltedPolling();
        g_display.showStatusMessage("SPOTIFY", "Resuming...", nullptr, 0x1DB9);
      } else {
        int nextB = static_cast<int>(g_display.getBrightness()) + DisplayConfig::BRIGHTNESS_STEP;
        uint8_t clamped = static_cast<uint8_t>(constrain(nextB, DisplayConfig::MIN_BRIGHTNESS, DisplayConfig::MAX_BRIGHTNESS));
        g_prefs.putUChar("brightness", clamped);
        g_display.showBrightnessOverlay(clamped);
      }
    }

    // Track DOWN press start for short-tap (dim) vs 1.5s long-hold (pop up Dashboard QR code!)
    if (downPressed && !g_prevDownPressed) {
      g_downPressStartMs = millis();
      g_downHoldTriggered = false;
    }

    if (downPressed && !upPressed && !g_downHoldTriggered && !g_showingQrScreen && !g_tempQrActive) {
      if (millis() - g_downPressStartMs >= 1500) {
        g_downHoldTriggered = true;
        g_tempQrActive = true;
        g_qrTextFallback = false;
        g_tempQrUntilMs = millis() + 12000;
        g_display.showQrSetupScreen(g_portal.localSetupUrl(), g_portal.localIpString(), false);
      }
    }

    // Falling edge on DOWN release (short tap)
    if (!downPressed && g_prevDownPressed && !g_downHoldTriggered) {
      if (g_showingQrScreen) {
        g_qrTextFallback = !g_qrTextFallback;
        enterQrSetupView();
      } else if (g_tempQrActive) {
        dismissTempQrView();
      } else {
        int nextB = static_cast<int>(g_display.getBrightness()) - DisplayConfig::BRIGHTNESS_STEP;
        uint8_t clamped = static_cast<uint8_t>(constrain(nextB, DisplayConfig::MIN_BRIGHTNESS, DisplayConfig::MAX_BRIGHTNESS));
        g_prefs.putUChar("brightness", clamped);
        g_display.showBrightnessOverlay(clamped);
      }
    }

    g_prevUpPressed   = upPressed;
    g_prevDownPressed = downPressed;
  }
}

void markSkipSplashOnNextBoot() {
  g_skipSplashMagic = kSkipSplashMagic;
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0); // Never block on USB-Serial FIFO when powered from a wall USB brick!

  pinMode(MatrixPins::BTN_UP, INPUT_PULLUP);
  pinMode(MatrixPins::BTN_DOWN, INPUT_PULLUP);
  pinMode(MatrixPins::STATUS_LED, OUTPUT);
  digitalWrite(MatrixPins::STATUS_LED, LOW);

  g_prefs.begin(PortalConfig::NVS_NAMESPACE, false);
  uint8_t savedBrightness = g_prefs.getUChar("brightness", DisplayConfig::DEFAULT_BRIGHTNESS);

  if (!g_display.begin(savedBrightness)) {
    Serial.println("ERROR: Failed to initialize 64x64 HUB75 matrix!");
    while (true) {
      digitalWrite(MatrixPins::STATUS_LED, !digitalRead(MatrixPins::STATUS_LED));
      delay(250);
    }
  }

  checkFactoryResetOnBoot();

  g_display.showBootSplash();
  // Wait for a button on every power-up, USB plug-in, upload, reset tap, or factory wipe.
  // Only skip when the frame explicitly marked an unattended self-restart (or recovered from a crash).
  const esp_reset_reason_t why = esp_reset_reason();
  const bool crashRestart = (why == ESP_RST_PANIC || why == ESP_RST_INT_WDT ||
                             why == ESP_RST_TASK_WDT || why == ESP_RST_WDT);
  const bool skipSplashWait = (g_skipSplashMagic == kSkipSplashMagic) || crashRestart;
  g_skipSplashMagic = 0;
  Serial.printf("[Boot] Reset reason=%d skipSplashWait=%d\n",
                static_cast<int>(why), skipSplashWait ? 1 : 0);
  if (!skipSplashWait) {
    waitForButtonOnSplash();
  } else {
    delay(2350);
  }

  // Hold UP + DOWN on boot for 5s to wipe Wi-Fi & Spotify credentials
  checkFactoryResetOnBoot();

  g_spotify.begin(&g_prefs);

  // Connect to saved Wi-Fi or launch "SpotifyMatrix-Setup" captive portal
  if (!g_portal.connectWifi(false)) {
    // Timed out waiting for captive portal (e.g., power outage before router finished booting) -> retry
    g_display.showStatusMessage("WIFI", "Retrying...", nullptr, 0xFD20);
    delay(2000);
    markSkipSplashOnNextBoot();
    ESP.restart();
  }

  Serial.print("Connected! Local setup & status URL: ");
  Serial.println(g_portal.localSetupUrl());

  g_portal.beginHttpServer([]() {
    g_showingQrScreen = false;
    g_waitingForFirstSong = true;
    g_display.showWaitingForMusicScreen();
    g_spotify.forceImmediatePoll();
  });

  if (!g_spotify.isAuthorized() || !g_spotify.isClientIdConfigured()) {
    enterQrSetupView();
  } else {
    g_waitingForFirstSong = true;
    g_display.showWaitingForMusicScreen();
    g_spotify.forceImmediatePoll();
  }
}

void loop() {
  g_portal.handleClient();
  handleButtons();
  g_display.tick();

  // Background Wi-Fi self-heal if router restarts
  if (millis() - g_lastWifiCheckMs > 15000) {
    g_lastWifiCheckMs = millis();
    if (WiFi.status() != WL_CONNECTED) {
      if (g_wifiLostSinceMs == 0) g_wifiLostSinceMs = millis();
      WiFi.reconnect();
    } else {
      g_wifiLostSinceMs = 0;
    }
  }

  // Still offline after several minutes (router password changed, frame moved, long outage):
  // reopen the setup hotspot so it can be fixed without a factory reset. The portal keeps
  // retrying the saved network, so a router that comes back is picked up automatically.
  if (g_wifiLostSinceMs != 0 && millis() - g_wifiLostSinceMs >= PortalConfig::WIFI_LOST_PORTAL_AFTER_MS) {
    g_wifiLostSinceMs = 0;
    g_portal.recoverLostWifi();
    restoreMainView();
    return;
  }

  if (g_spotify.isAuthExchangePending()) {
    delay(10);
    return;
  }

  if (!g_spotify.isAuthorized() || !g_spotify.isClientIdConfigured()) {
    if (!g_showingQrScreen) {
      enterQrSetupView();
    }
    delay(10);
    return;
  }

  if (g_showingQrScreen) {
    g_showingQrScreen = false;
  }

  // Keep temporary on-demand dashboard QR popup visible for 12s before returning to cover art
  if (g_tempQrActive) {
    if (static_cast<int32_t>(millis() - g_tempQrUntilMs) >= 0) {
      dismissTempQrView();
    } else {
      delay(10);
      return;
    }
  }

  if (g_spotify.isDueForPoll() && WiFi.status() == WL_CONNECTED) {
    uint32_t t0 = millis();
    PollResult res = g_spotify.pollCurrentlyPlaying();
    uint32_t tPoll = millis() - t0;

    switch (res) {
      case PollResult::NEW_COVER_READY: {
        uint8_t* imgBuf = nullptr;
        size_t imgLen = 0;
        const String& coverUrl = g_spotify.nowPlaying().imageUrl64;
        uint32_t tDl0 = millis();
        if (g_spotify.downloadImage(coverUrl, &imgBuf, &imgLen)) {
          uint32_t tDl = millis() - tDl0;
          uint32_t tDec0 = millis();
          if (g_display.renderJpegCover(imgBuf, imgLen)) {
            uint32_t tDec = millis() - tDec0;
            Serial.printf("[Perf] Track switch: poll=%lums, dl=%lums (%u B), decode=%lums\n",
                          static_cast<unsigned long>(tPoll),
                          static_cast<unsigned long>(tDl),
                          static_cast<unsigned>(imgLen),
                          static_cast<unsigned long>(tDec));
            g_spotify.markCoverDisplayed(coverUrl);
            g_waitingForFirstSong = false;
          }
          free(imgBuf);
        } else {
          // Retry immediately on next fast tick if CDN download blipped
          g_spotify.forceImmediatePoll();
        }
        break;
      }

      case PollResult::NO_CHANGE:
        g_waitingForFirstSong = false;
        if (g_display.isSleeping() || g_display.isShowingWaitingScreen()) {
          g_display.redrawCachedCover();
        }
        break;

      case PollResult::IDLE_PAUSED:
        // Paused: keep the last album cover up (or the record spinner if nothing has played yet),
        // then sleep the panel after SLEEP_AFTER_IDLE_MS. A new song or a button press wakes it.
        if (g_display.isSleeping() || g_tempQrActive || g_showingQrScreen) break;
        if (g_spotify.idleForMs() >= PollConfig::SLEEP_AFTER_IDLE_MS) {
          Serial.println("[Display] Paused/idle 3 min; sleeping");
          g_display.sleepDisplay();
        } else if (g_display.hasCover()) {
          g_waitingForFirstSong = false;
          if (g_display.isShowingWaitingScreen()) g_display.redrawCachedCover();
        } else {
          g_waitingForFirstSong = true;
          g_display.showWaitingForMusicScreen();
        }
        break;

      case PollResult::NEEDS_AUTH:
        enterQrSetupView();
        break;

      case PollResult::FORBIDDEN_403:
        // Almost always: this Spotify account isn't on the app's User Management allowlist
        g_display.showStatusMessage("ALMOST!", "Ask", DisplayConfig::BUILDER_NAME, 0xFD20);
        break;

      case PollResult::QUOTA_HALTED_429:
        g_display.showStatusMessage("429 QUOTA", "Paused 24h", "UP=Resume", 0xFD20);
        break;

      case PollResult::RATE_LIMITED_429:
      case PollResult::TRANSIENT_ERROR:
        break;
    }
  }

  delay(10);
}
