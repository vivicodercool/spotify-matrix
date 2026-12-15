#include "spotify_client.h"
#include "config.h"
#include "secrets.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

void SpotifyClient::begin(Preferences* prefs) {
  prefs_ = prefs;
  if (prefs_) {
    refreshToken_   = prefs_->getString("refresh_tok", "");
    customClientId_ = prefs_->getString("client_id", "");
    pkceVerifier_   = prefs_->getString("pkce_ver", "");
    expectedState_  = prefs_->getString("oauth_state", "");
  }
  lastActivePlayMs_ = millis();
}

String SpotifyClient::getClientId() const {
  if (customClientId_.length() > 10) {
    return customClientId_;
  }
  return String(SPOTIFY_CLIENT_ID);
}

bool SpotifyClient::isClientIdConfigured() const {
  String cid = getClientId();
  return cid.length() >= 16 && !cid.startsWith("YOUR_");
}

void SpotifyClient::setCustomClientId(const String& clientId) {
  customClientId_ = clientId;
  customClientId_.trim();
  if (prefs_) {
    prefs_->putString("client_id", customClientId_);
  }
}

void SpotifyClient::clearAuth() {
  refreshToken_ = "";
  accessToken_ = "";
  tokenExpiresAtMs_ = 0;
  displayedImageUrl_ = "";
  current_ = NowPlayingInfo{};
  haltedForQuota_ = false;
  haltedFor403_ = false;
  rateLimitRetries_ = 0;
  if (prefs_) {
    prefs_->remove("refresh_tok");
    prefs_->remove("pkce_ver");
    prefs_->remove("oauth_state");
  }
}

void SpotifyClient::resumeHaltedPolling() {
  haltedForQuota_ = false;
  haltedFor403_ = false;
  rateLimitRetries_ = 0;
  lastError_ = "";
  nextPollAtMs_ = 0;
}

String SpotifyClient::generateCodeVerifier() {
  static const char charset[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~";
  constexpr size_t charsetLen = sizeof(charset) - 1;
  char buf[65];
  for (int i = 0; i < 64; ++i) {
    buf[i] = charset[esp_random() % charsetLen];
  }
  buf[64] = '\0';
  return String(buf);
}

String SpotifyClient::computeCodeChallengeS256(const String& verifier) {
  uint8_t hash[32];
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  mbedtls_sha256_update(&ctx, reinterpret_cast<const unsigned char*>(verifier.c_str()), verifier.length());
  mbedtls_sha256_finish(&ctx, hash);
  mbedtls_sha256_free(&ctx);

  unsigned char b64[64];
  size_t outLen = 0;
  mbedtls_base64_encode(b64, sizeof(b64), &outLen, hash, sizeof(hash));
  b64[outLen] = '\0';

  // Convert standard Base64 to Base64URL (RFC 7636)
  String challenge;
  challenge.reserve(44);
  for (size_t i = 0; i < outLen; ++i) {
    char c = static_cast<char>(b64[i]);
    if (c == '+') challenge += '-';
    else if (c == '/') challenge += '_';
    else if (c == '=') continue;
    else challenge += c;
  }
  return challenge;
}

String SpotifyClient::generateHexNonce() {
  char buf[17];
  snprintf(buf, sizeof(buf), "%08lx%08lx",
           static_cast<unsigned long>(esp_random()),
           static_cast<unsigned long>(esp_random()));
  return String(buf);
}

String SpotifyClient::urlEncode(const String& str) {
  String encoded;
  encoded.reserve(str.length() * 2);
  char hex[4];
  for (size_t i = 0; i < str.length(); ++i) {
    unsigned char c = static_cast<unsigned char>(str[i]);
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded += static_cast<char>(c);
    } else {
      snprintf(hex, sizeof(hex), "%%%02X", c);
      encoded += hex;
    }
  }
  return encoded;
}

String SpotifyClient::buildAuthorizeUrl(const String& localIp) {
  pkceVerifier_ = generateCodeVerifier();
  String challenge = computeCodeChallengeS256(pkceVerifier_);
  expectedState_ = localIp + ":" + generateHexNonce();

  if (prefs_) {
    prefs_->putString("pkce_ver", pkceVerifier_);
    prefs_->putString("oauth_state", expectedState_);
  }

  String url = "https://accounts.spotify.com/authorize";
  url += "?response_type=code";
  url += "&client_id=" + urlEncode(getClientId());
  url += "&redirect_uri=" + urlEncode(String(SPOTIFY_REDIRECT_URI));
  url += "&scope=user-read-currently-playing";
  url += "&code_challenge_method=S256";
  url += "&code_challenge=" + urlEncode(challenge);
  url += "&state=" + urlEncode(expectedState_);
  return url;
}

bool SpotifyClient::exchangeAuthCode(const String& code, const String& state, bool requireStateMatch, String& outError) {
  if (!isClientIdConfigured()) {
    outError = "Spotify Client ID is not configured yet.";
    return false;
  }
  if (requireStateMatch && (expectedState_.isEmpty() || state != expectedState_)) {
    outError = "State mismatch (CSRF check). Please tap Connect with Spotify again.";
    return false;
  }
  if (pkceVerifier_.isEmpty()) {
    outError = "Missing PKCE verifier. Please start login from the Matrix setup page.";
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, "https://accounts.spotify.com/api/token")) {
    outError = "Could not connect to accounts.spotify.com.";
    return false;
  }

  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  String body = "client_id=" + urlEncode(getClientId());
  body += "&grant_type=authorization_code";
  body += "&code=" + urlEncode(code);
  body += "&redirect_uri=" + urlEncode(String(SPOTIFY_REDIRECT_URI));
  body += "&code_verifier=" + urlEncode(pkceVerifier_);

  int status = http.POST(body);
  String payload = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, payload);
  if (status != 200 || err) {
    String apiErr = doc["error_description"] | (doc["error"] | "Token exchange failed");
    outError = "HTTP " + String(status) + ": " + apiErr;
    lastError_ = outError;
    return false;
  }

  accessToken_  = doc["access_token"].as<String>();
  refreshToken_ = doc["refresh_token"].as<String>();
  uint32_t expiresIn = doc["expires_in"] | 3600;

  if (accessToken_.isEmpty() || refreshToken_.isEmpty()) {
    outError = "Spotify token response did not include tokens.";
    return false;
  }

  uint32_t validForS = (expiresIn > PollConfig::TOKEN_REFRESH_MARGIN_S)
                         ? (expiresIn - PollConfig::TOKEN_REFRESH_MARGIN_S)
                         : (expiresIn / 2);
  tokenExpiresAtMs_ = millis() + (validForS * 1000UL);

  if (prefs_) {
    prefs_->putString("refresh_tok", refreshToken_);
    prefs_->remove("pkce_ver");
    prefs_->remove("oauth_state");
  }

  pkceVerifier_ = "";
  expectedState_ = "";
  haltedForQuota_ = false;
  haltedFor403_ = false;
  rateLimitRetries_ = 0;
  lastError_ = "";
  displayedImageUrl_ = "";
  lastActivePlayMs_ = millis();
  nextPollAtMs_ = 0;
  return true;
}

bool SpotifyClient::ensureValidAccessToken() {
  if (!isAuthorized()) return false;
  if (!accessToken_.isEmpty() && static_cast<int32_t>(tokenExpiresAtMs_ - millis()) > 0) {
    return true;
  }
  return refreshAccessToken();
}

bool SpotifyClient::refreshAccessToken() {
  if (refreshToken_.isEmpty() || !isClientIdConfigured()) {
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, "https://accounts.spotify.com/api/token")) {
    lastError_ = "Token refresh connection failed.";
    return false;
  }

  http.addHeader("Content-Type", "application/x-www-form-urlencoded");
  String body = "grant_type=refresh_token";
  body += "&refresh_token=" + urlEncode(refreshToken_);
  body += "&client_id=" + urlEncode(getClientId());

  int status = http.POST(body);
  String payload = http.getString();
  http.end();

  JsonDocument doc;
  DeserializationError jsonErr = deserializeJson(doc, payload);

  if (status != 200 || jsonErr) {
    String errCode = doc["error"] | "";
    String errDesc = doc["error_description"] | "Refresh failed";
    lastError_ = "Token refresh HTTP " + String(status) + " (" + errCode + "): " + errDesc;

    // Spotify PKCE refresh tokens expire after 6 months or if user revokes access -> re-prompt QR
    if (status == 400 && errCode == "invalid_grant") {
      clearAuth();
      lastError_ = "Spotify session expired (invalid_grant). Scan the QR code to re-link.";
    }
    return false;
  }

  accessToken_ = doc["access_token"].as<String>();
  uint32_t expiresIn = doc["expires_in"] | 3600;

  // Persist rotated refresh_token whenever Spotify returns a new one
  if (doc["refresh_token"].is<const char*>()) {
    String newRefresh = doc["refresh_token"].as<String>();
    if (newRefresh.length() > 0 && newRefresh != refreshToken_) {
      refreshToken_ = newRefresh;
      if (prefs_) {
        prefs_->putString("refresh_tok", refreshToken_);
      }
    }
  }

  uint32_t validForS = (expiresIn > PollConfig::TOKEN_REFRESH_MARGIN_S)
                         ? (expiresIn - PollConfig::TOKEN_REFRESH_MARGIN_S)
                         : (expiresIn / 2);
  tokenExpiresAtMs_ = millis() + (validForS * 1000UL);
  return !accessToken_.isEmpty();
}

bool SpotifyClient::isDueForPoll() const {
  if (haltedForQuota_ || haltedFor403_ || !isAuthorized()) {
    return false;
  }
  return static_cast<int32_t>(millis() - nextPollAtMs_) >= 0;
}

PollResult SpotifyClient::pollCurrentlyPlaying() {
  if (!isAuthorized()) {
    return PollResult::NEEDS_AUTH;
  }
  if (haltedForQuota_) {
    return PollResult::QUOTA_HALTED_429;
  }
  if (haltedFor403_) {
    return PollResult::FORBIDDEN_403;
  }

  if (!ensureValidAccessToken()) {
    if (!isAuthorized()) {
      return PollResult::NEEDS_AUTH;
    }
    nextPollAtMs_ = millis() + 15000;
    return PollResult::TRANSIENT_ERROR;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  const char* url = "https://api.spotify.com/v1/me/player/currently-playing?additional_types=track,episode";
  if (!http.begin(client, url)) {
    lastError_ = "Failed to connect to api.spotify.com.";
    nextPollAtMs_ = millis() + 15000;
    return PollResult::TRANSIENT_ERROR;
  }

  const char* headerKeys[] = {"Retry-After"};
  http.collectHeaders(headerKeys, 1);
  http.addHeader("Authorization", "Bearer " + accessToken_);

  int status = http.GET();

  // 204 = No active Spotify playback session
  if (status == 204) {
    http.end();
    rateLimitRetries_ = 0;
    current_.isPlaying = false;
    displayedImageUrl_ = "";

    uint32_t idleFor = millis() - lastActivePlayMs_;
    nextPollAtMs_ = millis() + ((idleFor >= PollConfig::SLEEP_AFTER_IDLE_MS)
                                  ? PollConfig::POLL_IDLE_SLEEP_MS
                                  : PollConfig::POLL_PAUSED_RECENT_MS);
    return PollResult::IDLE_PAUSED;
  }

  // 401 = Access token expired early -> invalidate & retry once shortly
  if (status == 401) {
    http.end();
    accessToken_ = "";
    tokenExpiresAtMs_ = 0;
    nextPollAtMs_ = millis() + 2000;
    return PollResult::TRANSIENT_ERROR;
  }

  // 403 = Personal Tier allowlist / App Owner Premium / Scope issue
  if (status == 403) {
    String errPayload = http.getString();
    http.end();
    haltedFor403_ = true;
    lastError_ =
      "403 Forbidden from Spotify. Check: (1) this user's Spotify email is added under "
      "User Management in the Developer Dashboard (up to 5 users on Personal tier), "
      "(2) the App Owner has active Spotify Premium, and (3) scope user-read-currently-playing was granted.";
    (void)errPayload;
    return PollResult::FORBIDDEN_403;
  }

  // 429 = Distinguish QUOTA_EXCEEDED (must stop calling!) vs short-term Retry-After burst
  if (status == 429) {
    String retryHeader = http.header("Retry-After");
    String errBody = http.getString();
    http.end();

    JsonDocument errDoc;
    deserializeJson(errDoc, errBody);
    String reason = errDoc["error"]["reason"] | "";

    if (reason == "QUOTA_EXCEEDED") {
      haltedForQuota_ = true;
      lastError_ =
        "429 QUOTA_EXCEEDED: Daily Personal tier quota reached. Automatic polling stopped "
        "per Spotify guidelines. Press UP on the Matrix or tap Resume tomorrow.";
      return PollResult::QUOTA_HALTED_429;
    }

    rateLimitRetries_++;
    if (rateLimitRetries_ > PollConfig::MAX_RATE_LIMIT_RETRIES) {
      haltedForQuota_ = true;
      lastError_ = "Repeated 429 rate limits reached max retries; polling paused. Press UP or Resume to retry.";
      return PollResult::QUOTA_HALTED_429;
    }

    uint32_t retrySec = retryHeader.toInt();
    if (retrySec < 5) retrySec = 15;
    if (retrySec > 3600) retrySec = 3600;
    lastError_ = "429 Rate limited; waiting Retry-After (" + String(retrySec) + "s).";
    nextPollAtMs_ = millis() + (retrySec * 1000UL);
    return PollResult::RATE_LIMITED_429;
  }

  if (status != 200) {
    http.end();
    lastError_ = "Spotify HTTP " + String(status);
    nextPollAtMs_ = millis() + 15000;
    return PollResult::TRANSIENT_ERROR;
  }

  // Filter large JSON payload down to only the fields we need
  JsonDocument filter;
  filter["is_playing"] = true;
  filter["progress_ms"] = true;
  filter["item"]["id"] = true;
  filter["item"]["name"] = true;
  filter["item"]["duration_ms"] = true;
  filter["item"]["external_urls"]["spotify"] = true;
  filter["item"]["artists"][0]["name"] = true;
  filter["item"]["album"]["images"][0]["url"] = true;
  filter["item"]["album"]["images"][0]["width"] = true;
  filter["item"]["images"][0]["url"] = true;
  filter["item"]["images"][0]["width"] = true;
  filter["item"]["show"]["name"] = true;
  filter["item"]["show"]["images"][0]["url"] = true;
  filter["item"]["show"]["images"][0]["width"] = true;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();

  if (err) {
    lastError_ = String("JSON parse error: ") + err.c_str();
    nextPollAtMs_ = millis() + 10000;
    return PollResult::TRANSIENT_ERROR;
  }

  rateLimitRetries_ = 0;
  lastError_ = "";

  bool isPlaying = doc["is_playing"] | false;
  current_.isPlaying  = isPlaying;
  current_.progressMs = doc["progress_ms"] | 0;

  JsonVariantConst item = doc["item"];
  if (item.isNull()) {
    uint32_t idleFor = millis() - lastActivePlayMs_;
    nextPollAtMs_ = millis() + ((idleFor >= PollConfig::SLEEP_AFTER_IDLE_MS)
                                  ? PollConfig::POLL_IDLE_SLEEP_MS
                                  : PollConfig::POLL_PAUSED_RECENT_MS);
    return PollResult::IDLE_PAUSED;
  }

  current_.trackId    = item["id"] | "";
  current_.trackName  = item["name"] | "Unknown Title";
  current_.durationMs = item["duration_ms"] | 0;
  current_.spotifyUrl = item["external_urls"]["spotify"] | "https://open.spotify.com";

  if (item["artists"][0]["name"].is<const char*>()) {
    current_.artistName = item["artists"][0]["name"].as<String>();
  } else if (item["show"]["name"].is<const char*>()) {
    current_.artistName = item["show"]["name"].as<String>();
  } else {
    current_.artistName = "";
  }

  // Pick the 64x64 image URL (or smallest image >= 64px for tracks & podcast episodes)
  JsonArrayConst images = item["album"]["images"].as<JsonArrayConst>();
  if (images.isNull() || images.size() == 0) {
    images = item["images"].as<JsonArrayConst>();
  }
  if (images.isNull() || images.size() == 0) {
    images = item["show"]["images"].as<JsonArrayConst>();
  }

  String chosenUrl;
  int bestWidth = 99999;
  String fallbackUrl;

  for (JsonObjectConst img : images) {
    const char* u = img["url"] | "";
    int w = img["width"] | 0;
    if (!u || strlen(u) == 0) continue;
    if (fallbackUrl.isEmpty()) fallbackUrl = u;
    if (w == 64) {
      chosenUrl = u;
      break;
    }
    if (w >= 64 && w < bestWidth) {
      bestWidth = w;
      chosenUrl = u;
    }
  }
  if (chosenUrl.isEmpty()) chosenUrl = fallbackUrl;
  current_.imageUrl64 = chosenUrl;

  // Schedule adaptive next poll to protect Personal tier shared account quota
  if (isPlaying) {
    lastActivePlayMs_ = millis();
    uint32_t remainingMs = (current_.durationMs > current_.progressMs)
                             ? (current_.durationMs - current_.progressMs)
                             : 30000;
    nextPollAtMs_ = millis() + ((remainingMs <= 10500)
                                  ? PollConfig::POLL_NEAR_TRACK_END_MS
                                  : PollConfig::POLL_ACTIVE_PLAYING_MS);
  } else {
    uint32_t idleFor = millis() - lastActivePlayMs_;
    nextPollAtMs_ = millis() + ((idleFor >= PollConfig::SLEEP_AFTER_IDLE_MS)
                                  ? PollConfig::POLL_IDLE_SLEEP_MS
                                  : PollConfig::POLL_PAUSED_RECENT_MS);
    if (idleFor >= PollConfig::SLEEP_AFTER_IDLE_MS) {
      displayedImageUrl_ = "";
      return PollResult::IDLE_PAUSED;
    }
  }

  if (!chosenUrl.isEmpty() && chosenUrl != displayedImageUrl_) {
    displayedImageUrl_ = chosenUrl;
    return PollResult::NEW_COVER_READY;
  }

  return isPlaying ? PollResult::NO_CHANGE : PollResult::IDLE_PAUSED;
}

bool SpotifyClient::downloadImage(const String& url, uint8_t** outBuf, size_t* outLen) {
  if (!outBuf || !outLen || url.isEmpty()) return false;
  *outBuf = nullptr;
  *outLen = 0;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  if (!http.begin(client, url)) {
    return false;
  }

  int status = http.GET();
  if (status != 200) {
    http.end();
    return false;
  }

  int contentLen = http.getSize();
  constexpr size_t MAX_IMG_BYTES = 131072; // 128 KB max (64x64 JPEGs are ~2.5-5 KB)
  if (contentLen > static_cast<int>(MAX_IMG_BYTES)) {
    http.end();
    return false;
  }

  size_t allocSize = (contentLen > 0) ? static_cast<size_t>(contentLen) : 32768;
  uint8_t* buf = static_cast<uint8_t*>(psramFound() ? ps_malloc(allocSize) : malloc(allocSize));
  if (!buf) {
    buf = static_cast<uint8_t*>(malloc(allocSize));
  }
  if (!buf) {
    http.end();
    return false;
  }

  WiFiClient* stream = http.getStreamPtr();
  size_t totalRead = 0;
  uint32_t startMs = millis();

  while (http.connected() && (contentLen <= 0 || totalRead < static_cast<size_t>(contentLen))) {
    size_t avail = stream->available();
    if (avail > 0) {
      size_t space = allocSize - totalRead;
      if (space == 0) break;
      size_t toRead = (avail < space) ? avail : space;
      int r = stream->readBytes(buf + totalRead, toRead);
      if (r > 0) {
        totalRead += static_cast<size_t>(r);
      }
    } else {
      if (contentLen <= 0 && totalRead > 0 && !stream->connected()) break;
      if (millis() - startMs > 8000) break;
      delay(5);
    }
  }

  http.end();

  if (totalRead < 64) {
    free(buf);
    return false;
  }

  *outBuf = buf;
  *outLen = totalRead;
  return true;
}
