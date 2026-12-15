#include "portal_server.h"
#include "config.h"

#include <ESPmDNS.h>
#include <WiFi.h>
#include <WiFiManager.h>

PortalServer::PortalServer(DisplayManager& display, SpotifyClient& spotify, Preferences& prefs)
  : display_(display), spotify_(spotify), prefs_(prefs) {}

bool PortalServer::connectWifi(bool forceCaptivePortal) {
  WiFi.mode(WIFI_STA);

  WiFiManager wm;
  wm.setDarkMode(true);
  wm.setConfigPortalTimeout(240);
  wm.setAPCallback([this](WiFiManager* mgr) {
    (void)mgr;
    display_.showWifiSetupScreen(PortalConfig::AP_SSID);
  });

  bool connected = false;
  if (forceCaptivePortal) {
    display_.showWifiSetupScreen(PortalConfig::AP_SSID);
    connected = wm.startConfigPortal(PortalConfig::AP_SSID);
  } else {
    display_.showStatusMessage("WIFI", "Connecting...", nullptr, 0x1DB9);
    connected = wm.autoConnect(PortalConfig::AP_SSID);
  }

  if (!connected) {
    return false;
  }

  MDNS.begin(PortalConfig::MDNS_HOSTNAME);
  MDNS.addService("http", "tcp", 80);
  return true;
}

String PortalServer::localIpString() const {
  return WiFi.localIP().toString();
}

String PortalServer::localSetupUrl() const {
  return "http://" + localIpString() + "/";
}

void PortalServer::wipeWifiAndReboot() {
  display_.showStatusMessage("RESET", "Clearing WiFi", "Rebooting...", 0xF800);
  WiFiManager wm;
  wm.resetSettings();
  delay(800);
  ESP.restart();
}

void PortalServer::beginHttpServer(std::function<void()> onAuthSuccess) {
  onAuthSuccess_ = onAuthSuccess;

  server_.on("/", HTTP_GET, [this]() { handleRoot(); });
  server_.on("/login", HTTP_GET, [this]() { handleLogin(); });
  server_.on("/callback", HTTP_GET, [this]() { handleCallback(); });
  server_.on("/manual-code", HTTP_POST, [this]() { handleManualCode(); });
  server_.on("/client-id", HTTP_POST, [this]() { handleSetClientId(); });
  server_.on("/brightness", HTTP_POST, [this]() { handleBrightness(); });
  server_.on("/resume", HTTP_POST, [this]() { handleResume(); });
  server_.on("/logout", HTTP_POST, [this]() { handleLogout(); });
  server_.on("/reset-wifi", HTTP_POST, [this]() { handleResetWifi(); });

  server_.begin();
}

void PortalServer::handleClient() {
  server_.handleClient();
}

String PortalServer::htmlEscape(const String& s) {
  String out;
  out.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); ++i) {
    char c = s[i];
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default: out += c; break;
    }
  }
  return out;
}

void PortalServer::handleRoot() {
  String html;
  html.reserve(4096);

  html += "<!DOCTYPE html><html lang='en'><head><meta charset='UTF-8'/>"
          "<meta name='viewport' content='width=device-width,initial-scale=1'/>"
          "<title>Album Matrix</title><style>"
          "body{margin:0;padding:20px;background:#121212;color:#fff;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;display:flex;justify-content:center;}"
          ".card{width:100%;max-width:440px;background:#181818;border:1px solid #282828;border-radius:16px;padding:24px;box-shadow:0 10px 30px rgba(0,0,0,.45);}"
          "h1{margin:0 0 6px;font-size:1.35rem;}"
          ".sub{color:#b3b3b3;font-size:.9rem;margin-bottom:18px;}"
          ".btn{display:block;width:100%;box-sizing:border-box;text-align:center;padding:13px 18px;border-radius:999px;background:#1DB954;color:#000;font-weight:700;font-size:.98rem;text-decoration:none;border:none;cursor:pointer;margin-top:10px;}"
          ".btn-sec{background:#2a2a2a;color:#fff;font-weight:600;}"
          ".btn-danger{background:#3a161b;color:#ff8a93;font-weight:600;}"
          ".box{background:#101010;border:1px solid #2a2a2a;border-radius:12px;padding:14px;margin:14px 0;}"
          ".err{background:rgba(233,20,41,.14);border:1px solid rgba(233,20,41,.45);color:#ff9ba3;border-radius:10px;padding:12px;font-size:.88rem;margin:12px 0;line-height:1.4;}"
          "input[type=text]{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;border:1px solid #333;background:#0c0c0c;color:#fff;margin-top:6px;}"
          "input[type=range]{width:100%;accent-color:#1DB954;}"
          ".attr{display:flex;align-items:center;gap:8px;justify-content:center;margin-top:20px;color:#b3b3b3;font-size:.8rem;}"
          "svg{flex-shrink:0;}"
          "</style></head><body><div class='card'>";

  html += "<h1>64x64 Album Matrix</h1>";
  html += "<div class='sub'>Connected on Wi-Fi (" + htmlEscape(localIpString()) + ")</div>";

  if (!spotify_.lastError().isEmpty()) {
    html += "<div class='err'>" + htmlEscape(spotify_.lastError()) + "</div>";
  }

  if (spotify_.isQuotaHalted() || spotify_.isForbiddenHalted()) {
    html += "<form method='POST' action='/resume'><button class='btn' type='submit'>Resume Spotify Polling</button></form>";
  }

  if (!spotify_.isClientIdConfigured()) {
    html += "<div class='box'><strong>Setup Required: Spotify Client ID</strong>"
            "<p style='color:#b3b3b3;font-size:.85rem;margin:6px 0;'>Paste your App Client ID from the Spotify Developer Dashboard (no Client Secret needed):</p>"
            "<form method='POST' action='/client-id'>"
            "<input type='text' name='cid' placeholder='e.g. 4f9a8c...' required/>"
            "<button class='btn' type='submit'>Save Client ID</button></form></div>";
  } else if (!spotify_.isAuthorized()) {
    html += "<div class='box'><strong>Link Your Spotify Account</strong>"
            "<p style='color:#b3b3b3;font-size:.88rem;margin:8px 0 14px;'>Tap below to authorize read-only access to your currently playing track so your Matrix displays live album art.</p>"
            "<a class='btn' href='/login'>Connect with Spotify</a></div>";

    html += "<details style='margin-top:14px;color:#b3b3b3;font-size:.85rem;'>"
            "<summary style='cursor:pointer;'>Manual code fallback</summary>"
            "<form method='POST' action='/manual-code' style='margin-top:8px;'>"
            "<input type='text' name='code' placeholder='Paste authorization code or callback URL' required/>"
            "<button class='btn btn-sec' type='submit'>Submit Code</button></form></details>";
  } else {
    const NowPlayingInfo& np = spotify_.nowPlaying();
    html += "<div class='box'>";
    if (np.trackName.length() > 0) {
      html += "<div style='font-size:.78rem;color:#1DB954;font-weight:700;text-transform:uppercase;letter-spacing:.05em;'>"
            + String(np.isPlaying ? "Now Playing" : "Paused") + "</div>";
      html += "<div style='font-size:1.08rem;font-weight:700;margin-top:4px;'>" + htmlEscape(np.trackName) + "</div>";
      if (np.artistName.length() > 0) {
        html += "<div style='color:#b3b3b3;font-size:.92rem;margin-top:2px;'>" + htmlEscape(np.artistName) + "</div>";
      }
      if (np.spotifyUrl.length() > 0) {
        html += "<a href='" + htmlEscape(np.spotifyUrl) + "' target='_blank' rel='noopener' "
                "style='display:inline-block;margin-top:10px;color:#1DB954;font-size:.86rem;font-weight:600;text-decoration:none;'>"
                "Open in Spotify &rarr;</a>";
      }
    } else {
      html += "<div style='color:#b3b3b3;font-size:.92rem;'>Spotify linked! Start playing music on any device to display cover art.</div>";
    }
    html += "</div>";
  }

  // Brightness control
  html += "<div class='box'><form method='POST' action='/brightness'>"
          "<label style='font-size:.88rem;font-weight:600;'>LED Brightness (" + String(display_.getBrightness()) + " / 240)</label>"
          "<input type='range' name='val' min='" + String(DisplayConfig::MIN_BRIGHTNESS) + "' max='" + String(DisplayConfig::MAX_BRIGHTNESS) + "' value='" + String(display_.getBrightness()) + "' onchange='this.form.submit()'/>"
          "<div style='color:#888;font-size:.78rem;margin-top:4px;'>Tip: You can also press the UP / DOWN buttons on the left edge of the MatrixPortal.</div>"
          "</form></div>";

  if (spotify_.isAuthorized()) {
    html += "<form method='POST' action='/logout'><button class='btn btn-sec' type='submit'>Switch / Disconnect Spotify Account</button></form>";
  }
  html += "<form method='POST' action='/reset-wifi' onsubmit=\"return confirm('Forget current Wi-Fi network and reboot into setup hotspot?');\">"
          "<button class='btn btn-danger' type='submit'>Change Wi-Fi Network</button></form>";

  // Spotify Design Guidelines Attribution
  html += "<div class='attr'>"
          "<svg width='20' height='20' viewBox='0 0 168 168' fill='#1DB954' aria-hidden='true'>"
          "<path d='M83.996.277C37.747.277.253 37.77.253 84.019c0 46.251 37.494 83.741 83.743 83.741 46.254 0 83.744-37.49 83.744-83.741 0-46.246-37.49-83.738-83.745-83.738l.001-.004zm38.404 120.78a5.217 5.217 0 01-7.18 1.73c-19.662-12.01-44.414-14.73-73.564-8.07a5.222 5.222 0 01-6.249-3.93 5.213 5.213 0 013.926-6.25c31.9-7.291 59.263-4.15 81.337 9.34 2.46 1.51 3.24 4.72 1.73 7.18zm10.25-22.805c-1.89 3.075-5.91 4.045-8.98 2.155-22.51-13.839-56.823-17.846-83.448-9.764-3.453 1.043-7.1-.903-8.148-4.35a6.538 6.538 0 014.354-8.143c30.413-9.228 68.222-4.758 94.072 11.127 3.07 1.89 4.04 5.91 2.15 8.976v-.001zm.88-23.744c-26.99-16.031-71.52-17.505-97.289-9.684-4.138 1.255-8.514-1.081-9.768-5.219a7.835 7.835 0 015.221-9.771c29.581-8.98 78.756-7.245 109.83 11.202a7.823 7.823 0 012.74 10.733c-2.2 3.722-7.02 4.949-10.73 2.739z'/>"
          "</svg>"
          "<span>Metadata &amp; artwork powered by <strong>Spotify</strong></span>"
          "</div>";

  html += "</div></body></html>";
  server_.send(200, "text/html; charset=utf-8", html);
}

void PortalServer::handleLogin() {
  if (!spotify_.isClientIdConfigured()) {
    server_.sendHeader("Location", "/");
    server_.send(302, "text/plain", "");
    return;
  }
  String authUrl = spotify_.buildAuthorizeUrl(localIpString());
  server_.sendHeader("Location", authUrl);
  server_.send(302, "text/plain", "Redirecting to Spotify...");
}

void PortalServer::handleCallback() {
  String code  = server_.arg("code");
  String state = server_.arg("state");
  String err;

  if (code.isEmpty()) {
    server_.send(400, "text/plain", "Missing authorization code.");
    return;
  }

  display_.showStatusMessage("SPOTIFY", "Linking...", nullptr, 0x1DB9);

  if (spotify_.exchangeAuthCode(code, state, true, err)) {
    if (onAuthSuccess_) onAuthSuccess_();
    server_.sendHeader("Location", "/");
    server_.send(302, "text/plain", "Connected!");
  } else {
    display_.showQrSetupScreen(localSetupUrl(), localIpString(), false);
    server_.sendHeader("Location", "/");
    server_.send(302, "text/plain", err);
  }
}

void PortalServer::handleManualCode() {
  String input = server_.arg("code");
  input.trim();

  // If user pasted the entire callback URL, extract ?code=...
  int codeIdx = input.indexOf("code=");
  if (codeIdx >= 0) {
    input = input.substring(codeIdx + 5);
    int ampIdx = input.indexOf('&');
    if (ampIdx >= 0) {
      input = input.substring(0, ampIdx);
    }
  }

  String err;
  if (!input.isEmpty() && spotify_.exchangeAuthCode(input, "", false, err)) {
    if (onAuthSuccess_) onAuthSuccess_();
  }
  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
}

void PortalServer::handleSetClientId() {
  String cid = server_.arg("cid");
  cid.trim();
  if (cid.length() >= 16) {
    spotify_.setCustomClientId(cid);
  }
  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
}

void PortalServer::handleBrightness() {
  int val = server_.arg("val").toInt();
  uint8_t clamped = static_cast<uint8_t>(constrain(val, DisplayConfig::MIN_BRIGHTNESS, DisplayConfig::MAX_BRIGHTNESS));
  prefs_.putUChar("brightness", clamped);
  display_.showBrightnessOverlay(clamped);

  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
}

void PortalServer::handleResume() {
  spotify_.resumeHaltedPolling();
  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
}

void PortalServer::handleLogout() {
  spotify_.clearAuth();
  display_.clearCoverCache();
  display_.showQrSetupScreen(localSetupUrl(), localIpString(), false);

  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
}

void PortalServer::handleResetWifi() {
  server_.send(200, "text/plain", "Resetting Wi-Fi and rebooting into SpotifyMatrix-Setup hotspot...");
  delay(400);
  wipeWifiAndReboot();
}
