#include "portal_server.h"
#include "config.h"

#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <algorithm>
#include <vector>

namespace {
  struct ScannedNet {
    String ssid;
    int32_t rssi;
    bool open;
  };

  std::vector<ScannedNet> scanNearby24Ghz() {
    WiFi.mode(WIFI_STA);
    WiFi.disconnect(true, true);
    delay(120);

    int n = WiFi.scanNetworks(false, false);
    std::vector<ScannedNet> nets;
    if (n > 0) {
      for (int i = 0; i < n; ++i) {
        String s = WiFi.SSID(i);
        s.trim();
        if (s.isEmpty()) continue;
        int32_t r = WiFi.RSSI(i);
        bool isOpen = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);

        bool exists = false;
        for (auto& item : nets) {
          if (item.ssid == s) {
            if (r > item.rssi) item.rssi = r;
            exists = true;
            break;
          }
        }
        if (!exists) {
          nets.push_back({s, r, isOpen});
        }
      }
      std::sort(nets.begin(), nets.end(), [](const ScannedNet& a, const ScannedNet& b) {
        return a.rssi > b.rssi;
      });
      if (nets.size() > 15) {
        nets.resize(15);
      }
    }
    WiFi.scanDelete();
    return nets;
  }
}

PortalServer::PortalServer(DisplayManager& display, SpotifyClient& spotify, Preferences& prefs)
  : display_(display), spotify_(spotify), prefs_(prefs) {}

bool PortalServer::tryConnectSta(const String& ssid, const String& pass, uint32_t timeoutMs) {
  if (ssid.isEmpty()) return false;

  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid.c_str(), pass.c_str());

  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    if (WiFi.status() == WL_CONNECTED) {
      return true;
    }
    delay(150);
  }
  return (WiFi.status() == WL_CONNECTED);
}

bool PortalServer::connectWifi(bool forceCaptivePortal) {
  String savedSsid = prefs_.getString("wifi_ssid", "");
  String savedPass = prefs_.getString("wifi_pass", "");

  if (!forceCaptivePortal && savedSsid.length() > 0) {
    display_.showStatusMessage("WIFI", "Connecting...", savedSsid.c_str(), 0x1DB9);
    // Try twice (24s total) so a home router rebooting after a power outage reconnects automatically
    if (tryConnectSta(savedSsid, savedPass, 12000) || tryConnectSta(savedSsid, savedPass, 12000)) {
      MDNS.begin(PortalConfig::MDNS_HOSTNAME);
      MDNS.addService("http", "tcp", 80);
      return true;
    }
  }

  if (!runCaptiveWifiSetup()) {
    return false;
  }

  MDNS.begin(PortalConfig::MDNS_HOSTNAME);
  MDNS.addService("http", "tcp", 80);
  return true;
}

bool PortalServer::runCaptiveWifiSetup() {
  String errorBanner;

  while (true) {
    // 1. Pre-scan 2.4 GHz networks BEFORE starting the hotspot so the AP never channel-hops!
    display_.showStatusMessage("WIFI SETUP", "Scanning", "Wi-Fi...", 0x1DB9);
    std::vector<ScannedNet> networks = scanNearby24Ghz();

    // 2. Start rock-solid pure WIFI_AP hotspot on 192.168.4.1
    IPAddress apIp(192, 168, 4, 1);
    IPAddress subnet(255, 255, 255, 0);

    WiFi.mode(WIFI_AP);
    WiFi.softAPConfig(apIp, apIp, subnet);
    WiFi.softAP(PortalConfig::AP_SSID);
    delay(150);

    DNSServer dns;
    dns.setErrorReplyCode(DNSReplyCode::NoError);
    dns.start(53, "*", apIp);

    display_.showWifiSetupScreen(PortalConfig::AP_SSID);

    WebServer apServer(80);
    String submittedSsid;
    String submittedPass;
    bool gotCredentials = false;
    bool requestedRescan = false;

    auto sendSetupPage = [&]() {
      String page;
      page.reserve(4600);
      page += "<!DOCTYPE html><html lang='en'><head><meta charset='UTF-8'/>"
              "<meta name='viewport' content='width=device-width,initial-scale=1'/>"
              "<title>Album Matrix Wi-Fi Setup</title><style>"
              "*{box-sizing:border-box;}"
              "body{margin:0;padding:18px;background:#121212;color:#fff;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Roboto,sans-serif;display:flex;justify-content:center;}"
              ".card{width:100%;max-width:420px;background:#181818;border:1px solid #282828;border-radius:16px;padding:22px;}"
              "h1{margin:0 0 6px;font-size:1.3rem;}"
              ".sub{color:#b3b3b3;font-size:.88rem;margin-bottom:14px;line-height:1.4;}"
              ".err{background:rgba(233,20,41,.16);border:1px solid rgba(233,20,41,.45);color:#ff9ba3;border-radius:10px;padding:11px;font-size:.86rem;margin-bottom:14px;}"
              ".netlist{max-height:210px;overflow-y:auto;border:1px solid #2c2c2c;border-radius:10px;background:#101010;margin-bottom:14px;}"
              ".net{display:flex;justify-content:space-between;align-items:center;padding:11px 13px;border-bottom:1px solid #222;cursor:pointer;font-size:.93rem;}"
              ".net:last-child{border-bottom:none;}"
              ".net:active,.net.sel{background:#1e3a28;color:#1ed760;}"
              ".rssi{color:#888;font-size:.78rem;margin-left:8px;white-space:nowrap;}"
              "label{display:block;font-size:.84rem;color:#ccc;margin:10px 0 5px;font-weight:600;}"
              "input[type=text],input[type=password]{width:100%;padding:11px 12px;border-radius:9px;border:1px solid #383838;background:#0c0c0c;color:#fff;font-size:.96rem;}"
              ".showpw{display:flex;align-items:center;gap:7px;margin-top:8px;font-size:.84rem;color:#b3b3b3;font-weight:400;}"
              ".btn{display:block;width:100%;padding:14px;border-radius:999px;background:#1DB954;color:#000;font-weight:700;font-size:1rem;border:none;cursor:pointer;margin-top:16px;}"
              ".rescan{display:block;text-align:center;color:#b3b3b3;font-size:.84rem;margin-top:14px;text-decoration:underline;}"
              "</style></head><body><div class='card'>"
              "<h1>Connect Album Matrix</h1>"
              "<div class='sub'>Select your <strong>2.4 GHz</strong> home Wi-Fi network below:</div>";

      if (!errorBanner.isEmpty()) {
        page += "<div class='err'>" + htmlEscape(errorBanner) + "</div>";
      }

      if (!networks.empty()) {
        page += "<div class='netlist'>";
        for (size_t i = 0; i < networks.size(); ++i) {
          String escapedAttr = htmlEscape(networks[i].ssid);
          int qual = constrain(2 * (networks[i].rssi + 100), 5, 100);
          page += "<div class='net' data-ssid=\"" + escapedAttr + "\" onclick='pickNet(this)'>"
                  "<span>" + escapedAttr + "</span>"
                  "<span class='rssi'>" + String(qual) + "%" + (networks[i].open ? "" : " &#128274;") + "</span></div>";
        }
        page += "</div>";
      } else {
        page += "<div class='sub' style='color:#ffbe76;'>No 2.4 GHz networks detected—type your Wi-Fi name below or tap Rescan.</div>";
      }

      page += "<form method='POST' action='/save' onsubmit=\"document.getElementById('sbtn').textContent='Connecting...';\">"
              "<label for='ssid'>Wi-Fi Network Name (SSID)</label>"
              "<input id='ssid' name='ssid' type='text' placeholder='Tap a network above or type SSID' required autocapitalize='none' autocorrect='off'/>"
              "<label for='pass'>Wi-Fi Password</label>"
              "<input id='pass' name='pass' type='password' placeholder='Leave blank if open network' autocapitalize='none' autocorrect='off'/>"
              "<label class='showpw'><input type='checkbox' onchange=\"document.getElementById('pass').type=this.checked?'text':'password'\"/> Show password</label>"
              "<button id='sbtn' class='btn' type='submit'>Connect to Wi-Fi</button>"
              "</form>"
              "<a class='rescan' href='/rescan'>Rescan Wi-Fi Networks</a>"
              "<script>"
              "function pickNet(el){"
              "document.querySelectorAll('.net').forEach(function(n){n.classList.remove('sel');});"
              "el.classList.add('sel');"
              "document.getElementById('ssid').value=el.getAttribute('data-ssid');"
              "document.getElementById('pass').focus();"
              "}"
              "</script></div></body></html>";

      apServer.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
      apServer.send(200, "text/html; charset=utf-8", page);
    };

    apServer.on("/", HTTP_GET, sendSetupPage);

    apServer.on("/rescan", HTTP_GET, [&]() {
      apServer.send(200, "text/html; charset=utf-8",
        "<html><body style='background:#121212;color:#fff;font-family:sans-serif;text-align:center;padding:40px;'>"
        "<h2>Scanning Wi-Fi...</h2><p>Reconnect to <strong>SpotifyMatrix-Setup</strong> in 3 seconds if disconnected.</p>"
        "<script>setTimeout(function(){location.href='/';},3500);</script></body></html>");
      delay(250);
      requestedRescan = true;
    });

    apServer.on("/save", HTTP_POST, [&]() {
      submittedSsid = apServer.arg("ssid");
      submittedPass = apServer.arg("pass");
      submittedSsid.trim();

      if (submittedSsid.isEmpty()) {
        apServer.sendHeader("Location", "/");
        apServer.send(302, "text/plain", "");
        return;
      }

      String ok =
        "<!DOCTYPE html><html><head><meta charset='UTF-8'/><meta name='viewport' content='width=device-width,initial-scale=1'/>"
        "<title>Connecting...</title></head><body style='margin:0;padding:28px;background:#121212;color:#fff;font-family:-apple-system,sans-serif;text-align:center;'>"
        "<div style='max-width:380px;margin:30px auto;background:#181818;border-radius:16px;padding:24px;border:1px solid #282828;'>"
        "<h2 style='color:#1DB954;margin-top:0;'>Connecting to " + htmlEscape(submittedSsid) + "…</h2>"
        "<p style='color:#b3b3b3;line-height:1.45;'>Watch your <strong>64x64 Album Matrix</strong> screen! Once connected, a <strong>QR code</strong> will appear on the LEDs to link your Spotify account.</p>"
        "</div></body></html>";
      apServer.send(200, "text/html; charset=utf-8", ok);
      delay(400);
      gotCredentials = true;
    });

    // Redirect all iOS / Android / Windows captive portal probes straight to our single-page form
    apServer.onNotFound([&]() {
      apServer.sendHeader("Location", "http://192.168.4.1/");
      apServer.send(302, "text/plain", "");
    });

    apServer.begin();

    while (!gotCredentials && !requestedRescan) {
      dns.processNextRequest();
      apServer.handleClient();
      delay(5);
    }

    apServer.stop();
    dns.stop();
    WiFi.softAPdisconnect(true);
    delay(150);

    if (requestedRescan) {
      continue;
    }

    display_.showStatusMessage("WIFI", "Joining...", submittedSsid.c_str(), 0x1DB9);
    if (tryConnectSta(submittedSsid, submittedPass, 16000)) {
      prefs_.putString("wifi_ssid", submittedSsid);
      prefs_.putString("wifi_pass", submittedPass);
      return true;
    }

    display_.showStatusMessage("WIFI FAIL", "Check pass", "Retrying...", 0xF800);
    errorBanner = "Could not connect to \"" + submittedSsid + "\". Double-check your password (and make sure it is a 2.4 GHz Wi-Fi network).";
    delay(2000);
  }
}

String PortalServer::localIpString() const {
  return WiFi.localIP().toString();
}

String PortalServer::localSetupUrl() const {
  return "http://" + localIpString() + "/";
}

void PortalServer::wipeWifiAndReboot() {
  display_.showStatusMessage("RESET", "Clearing WiFi", "Rebooting...", 0xF800);
  prefs_.remove("wifi_ssid");
  prefs_.remove("wifi_pass");
  WiFi.disconnect(true, true);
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
