#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>

#include "config.h"
#include "display_manager.h"
#include "portal_server.h"
#include "spotify_client.h"

namespace {
  Preferences g_prefs;
  DisplayManager g_display;
  SpotifyClient g_spotify;
  PortalServer g_portal(g_display, g_spotify, g_prefs);

  bool g_showingQrScreen = false;
  bool g_qrTextFallback  = false;
  bool g_waitingForFirstSong = false;

  uint32_t g_lastBtnCheckMs = 0;
  bool g_prevUpPressed   = false;
  bool g_prevDownPressed = false;
  uint32_t g_lastWifiCheckMs = 0;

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

  void enterQrSetupView() {
    g_showingQrScreen = true;
    g_waitingForFirstSong = false;
    g_display.showQrSetupScreen(g_portal.localSetupUrl(), g_portal.localIpString(), g_qrTextFallback);
  }

  void handleButtons() {
    if (millis() - g_lastBtnCheckMs < 35) return;
    g_lastBtnCheckMs = millis();

    bool upPressed   = (digitalRead(MatrixPins::BTN_UP) == LOW);
    bool downPressed = (digitalRead(MatrixPins::BTN_DOWN) == LOW);

    // Rising edge on button press (active LOW)
    if (upPressed && !g_prevUpPressed) {
      if (g_showingQrScreen) {
        g_qrTextFallback = !g_qrTextFallback;
        enterQrSetupView();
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

    if (downPressed && !g_prevDownPressed) {
      if (g_showingQrScreen) {
        g_qrTextFallback = !g_qrTextFallback;
        enterQrSetupView();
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

void setup() {
  Serial.begin(115200);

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

  g_display.showBootSplash();
  delay(1200);

  // Hold UP + DOWN on boot for 5s to wipe Wi-Fi & Spotify credentials
  checkFactoryResetOnBoot();

  g_spotify.begin(&g_prefs);

  // Connect to saved Wi-Fi or launch "SpotifyMatrix-Setup" captive portal
  if (!g_portal.connectWifi(false)) {
    // Timed out waiting for captive portal (e.g., power outage before router finished booting) -> retry
    g_display.showStatusMessage("WIFI", "Retrying...", nullptr, 0xFD20);
    delay(2000);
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
      WiFi.reconnect();
    }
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
        if (g_display.isSleeping()) {
          g_display.redrawCachedCover();
        }
        break;

      case PollResult::IDLE_PAUSED: {
        uint32_t idleMs = millis() - g_spotify.lastActivePlayMs();
        if (idleMs >= PollConfig::SLEEP_AFTER_IDLE_MS) {
          g_waitingForFirstSong = false;
          g_display.sleepDisplay();
        }
        break;
      }

      case PollResult::NEEDS_AUTH:
        enterQrSetupView();
        break;

      case PollResult::FORBIDDEN_403:
        g_display.showStatusMessage("403 AUTH", "Open IP:", g_portal.localIpString().c_str(), 0xF800);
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
