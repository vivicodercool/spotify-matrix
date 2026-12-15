#pragma once

#include <Arduino.h>

// ============================================================================
// Adafruit MatrixPortal S3 Hardware Pinout (64x64 HUB75 RGB Matrix)
// ============================================================================
namespace MatrixPins {
  constexpr int8_t PIN_R1  = 42;
  constexpr int8_t PIN_G1  = 41;
  constexpr int8_t PIN_B1  = 40;
  constexpr int8_t PIN_R2  = 38;
  constexpr int8_t PIN_G2  = 39;
  constexpr int8_t PIN_B2  = 37;
  constexpr int8_t PIN_A   = 45;
  constexpr int8_t PIN_B   = 36;
  constexpr int8_t PIN_C   = 48;
  constexpr int8_t PIN_D   = 35;
  constexpr int8_t PIN_E   = 21; // Required for 64x64 (1/32 scan) panels
  constexpr int8_t PIN_LAT = 47;
  constexpr int8_t PIN_OE  = 14;
  constexpr int8_t PIN_CLK = 2;

  // Built-in edge buttons (active LOW, require INPUT_PULLUP)
  constexpr uint8_t BTN_UP   = 6;
  constexpr uint8_t BTN_DOWN = 7;
  constexpr uint8_t STATUS_LED = 13;
}

// ============================================================================
// Display & Brightness Settings
// ============================================================================
namespace DisplayConfig {
  constexpr uint16_t PANEL_WIDTH  = 64;
  constexpr uint16_t PANEL_HEIGHT = 64;
  constexpr uint16_t PANEL_CHAIN  = 1;

  enum class GiftProfile : uint8_t {
    PHOEBE_DOG = 0, // "PHOEBE'S" + waving white bichon / mini poodle-shih-tzu pup
    RYAN_CAT   = 1  // "RYAN'S"   + waving orange tabby cat
  };

  // Select recipient profile before flashing (PHOEBE_DOG for Board #1, RYAN_CAT for Board #2)
  constexpr GiftProfile GIFT_PROFILE = GiftProfile::PHOEBE_DOG;
  constexpr const char* OWNER_LABEL  = (GIFT_PROFILE == GiftProfile::RYAN_CAT) ? "RYAN'S" : "PHOEBE'S";
  constexpr const char* GREETING_NAME = (GIFT_PROFILE == GiftProfile::RYAN_CAT) ? "Ryan!" : "Phoebe!"; // boot splash

  // Who the recipient should contact if their Spotify account isn't allowlisted (fits 10 chars on the matrix)
  constexpr const char* BUILDER_NAME = "Vivian";

  constexpr uint8_t DEFAULT_BRIGHTNESS = 110; // 0..255
  constexpr uint8_t MIN_BRIGHTNESS     = 20;
  constexpr uint8_t MAX_BRIGHTNESS     = 240;
  constexpr uint8_t BRIGHTNESS_STEP    = 25;
}

// ============================================================================
// Adaptive Polling & Sleep Settings (Personal Tier Quota-Friendly)
// ============================================================================
namespace PollConfig {
  constexpr uint32_t POLL_NEAR_TRACK_END_MS = 800;    // Final 7s of a song -> sub-second transition
  constexpr uint32_t POLL_ACTIVE_PLAYING_MS = 1000;   // Active listening -> ~1s manual skip latency
  constexpr uint32_t POLL_PAUSED_RECENT_MS  = 1800;   // Waiting/recently paused -> quick wake when Play pressed
  constexpr uint32_t POLL_SLEEP_LIGHT_MS    = 10000;  // Asleep 3-30 min
  constexpr uint32_t POLL_IDLE_SLEEP_MS     = 25000;  // Deep idle >30 min (protects 24h Personal quota overnight)
  constexpr uint32_t SLEEP_AFTER_IDLE_MS    = 180000; // Blank LEDs after 3 minutes paused/idle
  constexpr uint32_t DEEP_IDLE_AFTER_MS     = 1800000;// Enter deep idle polling after 30 minutes
  constexpr uint32_t TOKEN_REFRESH_MARGIN_S = 300;    // Refresh 5 min before 1-hour expiry
  constexpr uint8_t  MAX_RATE_LIMIT_RETRIES = 3;      // Max consecutive non-quota 429 retries
}

// ============================================================================
// Wi-Fi Captive Portal & Storage Namespaces
// ============================================================================
namespace PortalConfig {
  constexpr const char* AP_SSID       = "SpotifyMatrix-Setup";
  constexpr const char* MDNS_HOSTNAME = "spotifymatrix";
  constexpr const char* NVS_NAMESPACE = "spmatrix";
  constexpr uint32_t    RESET_HOLD_MS = 5000; // Hold UP + DOWN for 5s on boot to factory reset
  constexpr uint32_t    WIFI_LOST_PORTAL_AFTER_MS = 300000; // Reopen setup hotspot after 5 min offline
}

// Marks an unattended background software reboot so setup() auto-advances past the splash screen
void markSkipSplashOnNextBoot();
