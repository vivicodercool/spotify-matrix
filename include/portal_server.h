#pragma once

#include <Arduino.h>
#include <Preferences.h>
#include <WebServer.h>
#include <functional>

#include "display_manager.h"
#include "spotify_client.h"

class PortalServer {
public:
  PortalServer(DisplayManager& display, SpotifyClient& spotify, Preferences& prefs);

  bool connectWifi(bool forceCaptivePortal = false);
  void beginHttpServer(std::function<void()> onAuthSuccess);
  void handleClient();

  String localIpString() const;
  String localSetupUrl() const;   // companion page (long-press QR)
  String localLoginUrl() const;   // setup QR: straight to Spotify sign-in
  void wipeWifiAndReboot();
  // Wi-Fi has been down a long time: reopen the setup hotspot while still retrying the saved network.
  bool recoverLostWifi();

private:
  DisplayManager& display_;
  SpotifyClient& spotify_;
  Preferences& prefs_;
  WebServer server_{80};
  std::function<void()> onAuthSuccess_;
  uint32_t authQueuedAtMs_ = 0;

  bool tryConnectSta(const String& ssid, const String& pass, uint32_t timeoutMs);
  void configureStaRadio();
  String setupHotspotPassword();
  bool isLocalHost(const String& host) const;
  bool isTrustedRequest();
  bool rejectIfUntrusted();
  bool runCaptiveWifiSetup(const String& savedSsid, const String& savedPass);

  void handleRoot();
  void handleLogin();
  void handleCallback();
  void handleManualCode();
  void handleSetClientId();
  void handleBrightness();
  void handleResume();
  void handleLogout();
  void handleResetWifi();

  static String htmlEscape(const String& s);
};
