#include "spotify_client.h"
#include "config.h"
#include "secrets.h"

#include <ArduinoJson.h>

namespace {
  constexpr bool cstrStartsWith(const char* s, const char* prefix) {
    return *prefix == '\0' || (*s == *prefix && cstrStartsWith(s + 1, prefix + 1));
  }
  constexpr size_t cstrLen(const char* s) { return *s ? 1 + cstrLen(s + 1) : 0; }
}

// Catch an unconfigured build before it ships in a gift box
static_assert(!cstrStartsWith(SPOTIFY_CLIENT_ID, "YOUR_") && cstrLen(SPOTIFY_CLIENT_ID) >= 16,
              "Set SPOTIFY_CLIENT_ID in include/secrets.h (from the Spotify Developer Dashboard) before flashing.");
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>

namespace {
  constexpr const char* kCurrentlyPlayingUrl =
    "https://api.spotify.com/v1/me/player/currently-playing?additional_types=track,episode";

  // Binary-safe PSRAM Stream adapter for HTTPClient::writeToStream() (handles both Content-Length & chunked!)
  class RamBufferStream : public Stream {
  public:
    RamBufferStream(uint8_t* buf, size_t capacity) : buf_(buf), cap_(capacity) {}

    size_t write(uint8_t b) override {
      if (len_ >= cap_) return 0;
      buf_[len_++] = b;
      return 1;
    }

    size_t write(const uint8_t* data, size_t size) override {
      if (!data || len_ >= cap_) return 0;
      size_t toCopy = (size <= (cap_ - len_)) ? size : (cap_ - len_);
      memcpy(buf_ + len_, data, toCopy);
      len_ += toCopy;
      return toCopy;
    }

    int available() override { return 0; }
    int read() override { return -1; }
    int peek() override { return -1; }
    void flush() override {}

    size_t length() const { return len_; }

  private:
    uint8_t* buf_;
    size_t cap_;
    size_t len_ = 0;
  };
}

void SpotifyClient::begin(Preferences* prefs) {
  prefs_ = prefs;
  if (prefs_) {
    refreshToken_   = prefs_->getString("refresh_tok", "");
    customClientId_ = prefs_->getString("client_id", "");
    pkceVerifier_   = prefs_->getString("pkce_ver", "");
    expectedState_  = prefs_->getString("oauth_state", "");
  }

  apiClient_.setInsecure();
  apiClient_.setTimeout(4);
  apiClient_.setHandshakeTimeout(6);
  apiHttp_.setReuse(true);
  apiHttp_.setConnectTimeout(5000);
  apiHttp_.setTimeout(4000);

  lastActivePlayMs_ = millis();
}

void SpotifyClient::resetApiConnection() {
  apiHttp_.setReuse(false);
  apiHttp_.end();
  apiClient_.stop();
  apiHttp_.setReuse(true);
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
  resetApiConnection();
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

uint32_t SpotifyClient::computeIdlePollDelayMs() const {
  uint32_t idleFor = millis() - lastActivePlayMs_;
  if (idleFor >= PollConfig::DEEP_IDLE_AFTER_MS) {
    return PollConfig::POLL_IDLE_SLEEP_MS;
  }
  if (idleFor >= PollConfig::SLEEP_AFTER_IDLE_MS) {
    return PollConfig::POLL_SLEEP_LIGHT_MS;
  }
  return PollConfig::POLL_PAUSED_RECENT_MS;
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
  authExchangePending_ = false;
  pendingAuthCode_ = "";
  pendingAuthState_ = "";
  lastHandledAuthCode_ = "";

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

bool SpotifyClient::queueAuthExchange(const String& code, const String& state, bool requireStateMatch, String& outError) {
  if (code.isEmpty()) {
    outError = "Missing authorization code.";
    lastError_ = outError;
    return false;
  }
  // Idempotent guard: if callback.html auto-redirect AND a manual button tap both deliver the same code,
  // ignore the duplicate cleanly instead of failing CSRF/PKCE state!
  if (code == lastHandledAuthCode_ && (authExchangePending_ || isAuthorized())) {
    return true;
  }
  if (!isClientIdConfigured()) {
    outError = "Spotify Client ID is not configured.";
    lastError_ = outError;
    return false;
  }
  if (requireStateMatch && (expectedState_.isEmpty() || state != expectedState_)) {
    outError = "Session expired — tap Connect Spotify again.";
    lastError_ = outError;
    return false;
  }
  if (pkceVerifier_.isEmpty()) {
    outError = "Missing PKCE session — tap Connect Spotify again.";
    lastError_ = outError;
    return false;
  }

  pendingAuthCode_     = code;
  pendingAuthState_    = state;
  pendingRequireState_ = requireStateMatch;
  lastHandledAuthCode_ = code;
  authExchangePending_ = true;
  lastError_           = "";
  return true;
}

bool SpotifyClient::processPendingAuthExchange(String& outError) {
  if (!authExchangePending_) return false;
  String code  = pendingAuthCode_;
  String state = pendingAuthState_;
  bool reqState = pendingRequireState_;

  authExchangePending_ = false;
  pendingAuthCode_     = "";
  pendingAuthState_    = "";

  return exchangeAuthCode(code, state, reqState, outError);
}

bool SpotifyClient::exchangeAuthCode(const String& code, const String& state, bool requireStateMatch, String& outError) {
  if (!isClientIdConfigured()) {
    outError = "Spotify Client ID is not configured yet.";
    lastError_ = outError;
    return false;
  }
  if (requireStateMatch && (expectedState_.isEmpty() || state != expectedState_)) {
    outError = "Session expired — tap Connect Spotify again.";
    lastError_ = outError;
    return false;
  }
  if (pkceVerifier_.isEmpty()) {
    outError = "Missing PKCE verifier — tap Connect Spotify again.";
    lastError_ = outError;
    return false;
  }

  // Free persistent API TLS buffers first so only one ~40KB mbedTLS context exists in internal SRAM
  resetApiConnection();

  String body = "client_id=" + urlEncode(getClientId());
  body += "&grant_type=authorization_code";
  body += "&code=" + urlEncode(code);
  body += "&redirect_uri=" + urlEncode(String(SPOTIFY_REDIRECT_URI));
  body += "&code_verifier=" + urlEncode(pkceVerifier_);

  int status = -1;
  String payload;

  for (int attempt = 0; attempt < 3; ++attempt) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(5);
    client.setHandshakeTimeout(5);

    HTTPClient http;
    http.setReuse(false);
    http.setConnectTimeout(3500);
    http.setTimeout(5000);
    if (!http.begin(client, "https://accounts.spotify.com/api/token")) {
      outError = "Could not connect to accounts.spotify.com.";
      lastError_ = outError;
      return false;
    }

    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    Serial.printf("[Diag +%lums] exchangeAuthCode: POST /api/token (try %d)...\n", millis(), attempt + 1);
    uint32_t t0 = millis();
    status = http.POST(body);
    if (status > 0) {
      payload = http.getString();
    }
    http.end();
    client.stop();
    Serial.printf("[Diag +%lums] exchangeAuthCode: status=%d (%lums)\n", millis(), status, millis() - t0);
    if (status > 0) break; // Got an HTTP response (200 or 4xx); only retry on TLS/socket error (status <= 0)
    delay(200);
  }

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

  // Free persistent API TLS buffers first so only one ~40KB mbedTLS context exists in internal SRAM
  resetApiConnection();

  String body = "grant_type=refresh_token";
  body += "&refresh_token=" + urlEncode(refreshToken_);
  body += "&client_id=" + urlEncode(getClientId());

  int status = -1;
  String payload;

  for (int attempt = 0; attempt < 2; ++attempt) {
    WiFiClientSecure client;
    client.setInsecure();
    client.setTimeout(5);
    client.setHandshakeTimeout(5);

    HTTPClient http;
    http.setReuse(false);
    http.setConnectTimeout(3000);
    http.setTimeout(5000);
    if (!http.begin(client, "https://accounts.spotify.com/api/token")) {
      lastError_ = "Token refresh connection failed.";
      return false;
    }
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");

    Serial.printf("[Diag +%lums] refreshAccessToken: POST /api/token (try %d)...\n", millis(), attempt + 1);
    uint32_t tRef0 = millis();
    status = http.POST(body);
    if (status > 0) {
      payload = http.getString();
    }
    http.end();
    client.stop();
    Serial.printf("[Diag +%lums] refreshAccessToken: status=%d (%lums)\n",
                  millis(), status, millis() - tRef0);
    if (status > 0) break;
    delay(150);
  }

  JsonDocument doc;
  DeserializationError jsonErr = deserializeJson(doc, payload);

  if (status != 200 || jsonErr) {
    String errCode = doc["error"] | "";
    String errDesc = doc["error_description"] | "Refresh failed";
    lastError_ = "Token refresh HTTP " + String(status) + " (" + errCode + "): " + errDesc;

    if (status == 400 && errCode == "invalid_grant") {
      clearAuth();
      lastError_ = "Spotify session expired (invalid_grant). Scan the QR code to re-link.";
    }
    return false;
  }

  accessToken_ = doc["access_token"].as<String>();
  uint32_t expiresIn = doc["expires_in"] | 3600;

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
    nextPollAtMs_ = millis() + 600;
    return PollResult::TRANSIENT_ERROR;
  }

  auto prepareApiRequest = [this]() -> bool {
    apiHttp_.setReuse(true);
    apiHttp_.setTimeout(4000);
    if (!apiHttp_.begin(apiClient_, kCurrentlyPlayingUrl)) {
      return false;
    }
    const char* headerKeys[] = {"Retry-After"};
    apiHttp_.collectHeaders(headerKeys, 1);
    apiHttp_.addHeader("Authorization", "Bearer " + accessToken_, false, true);
    return true;
  };

  if (!prepareApiRequest()) {
    resetApiConnection();
    nextPollAtMs_ = millis() + 2000;
    return PollResult::TRANSIENT_ERROR;
  }

  uint32_t tGet0 = millis();
  int status = apiHttp_.GET();
  Serial.printf("[Diag +%lums] poll GET: status=%d (%lums) freeHeap=%u maxAlloc=%u\n",
                millis(), status, millis() - tGet0, ESP.getFreeHeap(), ESP.getMaxAllocHeap());

  // If Spotify closed an idle keep-alive socket, transparently reconnect once immediately
  if (status < 0) {
    resetApiConnection();
    if (prepareApiRequest()) {
      status = apiHttp_.GET();
    }
  }

  if (status < 0) {
    resetApiConnection();
    nextPollAtMs_ = millis() + 2000;
    return PollResult::TRANSIENT_ERROR;
  }

  // 204 = No active playback session
  if (status == 204) {
    apiHttp_.end();
    rateLimitRetries_ = 0;
    current_.isPlaying = false;
    displayedImageUrl_ = "";
    nextPollAtMs_ = millis() + computeIdlePollDelayMs();
    return PollResult::IDLE_PAUSED;
  }

  // 401 = Access token expired -> refresh immediately on next loop
  if (status == 401) {
    (void)apiHttp_.getString();
    apiHttp_.end();
    accessToken_ = "";
    tokenExpiresAtMs_ = 0;
    nextPollAtMs_ = millis() + 300;
    return PollResult::TRANSIENT_ERROR;
  }

  // 403 = Personal Tier allowlist / App Owner Premium / Scope issue
  if (status == 403) {
    (void)apiHttp_.getString();
    apiHttp_.end();
    haltedFor403_ = true;
    // Shown to the recipient on the frame's page; builder-facing details go to the serial log
    Serial.println("[Spotify] 403: check this user's email under User Management in the Developer Dashboard, "
                   "that the app owner has Premium, and that user-read-currently-playing was granted.");
    lastError_ = String("Spotify hasn't let this account use the frame yet. Send ") + DisplayConfig::BUILDER_NAME +
                 " the email address you sign in to Spotify with, then tap Resume once they've added it.";
    return PollResult::FORBIDDEN_403;
  }

  // 429 = Distinguish QUOTA_EXCEEDED (must stop calling!) vs short-term Retry-After burst
  if (status == 429) {
    String retryHeader = apiHttp_.header("Retry-After");
    String errBody = apiHttp_.getString();
    apiHttp_.end();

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
    if (retrySec < 5) retrySec = 10;
    if (retrySec > 3600) retrySec = 3600;
    lastError_ = "429 Rate limited; waiting Retry-After (" + String(retrySec) + "s).";
    nextPollAtMs_ = millis() + (retrySec * 1000UL);
    return PollResult::RATE_LIMITED_429;
  }

  if (status != 200) {
    (void)apiHttp_.getString();
    apiHttp_.end();
    lastError_ = "Spotify HTTP " + String(status);
    nextPollAtMs_ = millis() + 3000;
    return PollResult::TRANSIENT_ERROR;
  }

  // Read framed HTTP body immediately via getString() (avoids Stream keep-alive EOF timeout!)
  String payload = apiHttp_.getString();
  apiHttp_.end(); // With setReuse(true), keeps underlying TLS socket open for next poll!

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
  DeserializationError err = deserializeJson(doc, payload, DeserializationOption::Filter(filter));

  if (err) {
    lastError_ = String("JSON parse error: ") + err.c_str();
    nextPollAtMs_ = millis() + 3000;
    return PollResult::TRANSIENT_ERROR;
  }

  rateLimitRetries_ = 0;
  lastError_ = "";

  bool isPlaying = doc["is_playing"] | false;
  current_.isPlaying  = isPlaying;
  current_.progressMs = doc["progress_ms"] | 0;

  JsonVariantConst item = doc["item"];
  if (item.isNull()) {
    nextPollAtMs_ = millis() + computeIdlePollDelayMs();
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

  if (!isPlaying) {
    nextPollAtMs_ = millis() + computeIdlePollDelayMs();
    return PollResult::IDLE_PAUSED;
  }

  lastActivePlayMs_ = millis();
  uint32_t remainingMs = (current_.durationMs > current_.progressMs)
                           ? (current_.durationMs - current_.progressMs)
                           : 30000;
  nextPollAtMs_ = millis() + ((remainingMs <= 7000)
                                ? PollConfig::POLL_NEAR_TRACK_END_MS
                                : PollConfig::POLL_ACTIVE_PLAYING_MS);

  if (!chosenUrl.isEmpty() && chosenUrl != displayedImageUrl_) {
    // Release API TLS socket before opening CDN TLS socket so two 40KB mbedTLS sessions
    // never collide with HUB75 DMA buffers in ESP32-S3 internal SRAM!
    resetApiConnection();
    return PollResult::NEW_COVER_READY;
  }

  return PollResult::NO_CHANGE;
}

bool SpotifyClient::downloadImage(const String& url, uint8_t** outBuf, size_t* outLen) {
  if (!outBuf || !outLen || url.isEmpty()) return false;
  *outBuf = nullptr;
  *outLen = 0;

  // Ensure API TLS buffers are completely released before allocating CDN TLS session
  resetApiConnection();

  WiFiClientSecure cdnClient;
  cdnClient.setInsecure();
  cdnClient.setTimeout(5);
  cdnClient.setHandshakeTimeout(6);

  HTTPClient cdnHttp;
  cdnHttp.setReuse(false);
  cdnHttp.setConnectTimeout(4000);
  cdnHttp.setTimeout(5000);

  if (!cdnHttp.begin(cdnClient, url)) {
    return false;
  }

  Serial.printf("[Diag +%lums] downloadImage: GET %s (freeHeap=%u maxAlloc=%u)\n",
                millis(), url.c_str(), ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  int status = cdnHttp.GET();
  Serial.printf("[Diag +%lums] downloadImage: status=%d size=%d\n", millis(), status, cdnHttp.getSize());
  if (status != 200) {
    cdnHttp.end();
    cdnClient.stop();
    return false;
  }

  int contentLen = cdnHttp.getSize();
  constexpr size_t MAX_IMG_BYTES = 131072;
  if (contentLen > static_cast<int>(MAX_IMG_BYTES)) {
    cdnHttp.end();
    cdnClient.stop();
    return false;
  }

  size_t allocSize = (contentLen > 0) ? static_cast<size_t>(contentLen) : 65536;
  uint8_t* buf = static_cast<uint8_t*>(psramFound() ? ps_malloc(allocSize) : malloc(allocSize));
  if (!buf) {
    buf = static_cast<uint8_t*>(malloc(allocSize));
  }
  if (!buf) {
    cdnHttp.end();
    cdnClient.stop();
    return false;
  }

  RamBufferStream ramStream(buf, allocSize);
  int written = cdnHttp.writeToStream(&ramStream);
  cdnHttp.end();
  cdnClient.stop();

  if (written < 64 || ramStream.length() < 64) {
    free(buf);
    return false;
  }

  *outBuf = buf;
  *outLen = ramStream.length();
  return true;
}
