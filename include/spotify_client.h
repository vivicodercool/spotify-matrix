#pragma once

#include <Arduino.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFiClientSecure.h>

enum class PollResult {
  NO_CHANGE,
  NEW_COVER_READY,
  IDLE_PAUSED,
  NEEDS_AUTH,
  FORBIDDEN_403,
  QUOTA_HALTED_429,
  RATE_LIMITED_429,
  TRANSIENT_ERROR
};

struct NowPlayingInfo {
  bool isPlaying = false;
  String trackId;
  String trackName;
  String artistName;
  String spotifyUrl;
  String imageUrl64;
  uint32_t progressMs = 0;
  uint32_t durationMs = 0;
};

class SpotifyClient {
public:
  SpotifyClient() = default;

  void begin(Preferences* prefs);

  bool isClientIdConfigured() const;
  String getClientId() const;
  void setCustomClientId(const String& clientId);

  bool isAuthorized() const { return refreshToken_.length() > 0; }
  void clearAuth();

  // PKCE Authorization Flow
  String buildAuthorizeUrl(const String& localIp);
  bool queueAuthExchange(const String& code, const String& state, bool requireStateMatch, String& outError);
  bool isAuthExchangePending() const { return authExchangePending_; }
  bool processPendingAuthExchange(String& outError);
  bool exchangeAuthCode(const String& code, const String& state, bool requireStateMatch, String& outError);

  // Fast Persistent-TLS Polling & Image Download
  bool isDueForPoll() const;
  PollResult pollCurrentlyPlaying();
  bool downloadImage(const String& url, uint8_t** outBuf, size_t* outLen);
  void markCoverDisplayed(const String& url) { displayedImageUrl_ = url; }

  // Status & Diagnostics
  const NowPlayingInfo& nowPlaying() const { return current_; }
  const String& lastError() const { return lastError_; }
  bool isQuotaHalted() const { return haltedForQuota_; }
  bool isForbiddenHalted() const { return haltedFor403_; }
  uint32_t lastActivePlayMs() const { return lastActivePlayMs_; }
  void resumeHaltedPolling();
  void forceImmediatePoll() { nextPollAtMs_ = 0; }
  void noteUserActivity() { lastActivePlayMs_ = millis(); } // restarts the idle-sleep timer
  uint32_t idleForMs() const { return millis() - lastActivePlayMs_; }

private:
  Preferences* prefs_ = nullptr;

  // Persistent TLS client for low-latency keep-alive polling (freed before CDN download so
  // two 40KB mbedTLS sessions never compete with HUB75 DMA in internal SRAM!)
  WiFiClientSecure apiClient_;
  HTTPClient apiHttp_;

  String customClientId_;
  String refreshToken_;
  String accessToken_;
  uint32_t tokenExpiresAtMs_ = 0;

  String pkceVerifier_;
  String expectedState_;
  bool authExchangePending_ = false;
  bool pendingRequireState_ = true;
  String pendingAuthCode_;
  String pendingAuthState_;
  String lastHandledAuthCode_;

  NowPlayingInfo current_;
  String displayedImageUrl_;

  uint32_t nextPollAtMs_ = 0;
  uint32_t lastActivePlayMs_ = 0;
  uint8_t rateLimitRetries_ = 0;

  bool haltedForQuota_ = false;
  bool haltedFor403_ = false;
  String lastError_;

  bool ensureValidAccessToken();
  bool refreshAccessToken();
  uint32_t computeIdlePollDelayMs() const;
  void resetApiConnection();

  static String urlEncode(const String& str);
  static String generateCodeVerifier();
  static String computeCodeChallengeS256(const String& verifier);
  static String generateHexNonce();
};
