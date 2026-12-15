#include "portal_server.h"
#include "config.h"

#include <ArduinoJson.h>
#include <WiFiUdp.h>
#include <lwip/sockets.h>
#include <ESPmDNS.h>
#include <WiFi.h>
#include <esp_netif.h>
#include <esp_wifi.h>
#include <dhcpserver/dhcpserver.h>
#include <algorithm>
#include <vector>

namespace {
  // Updated from the Wi-Fi event task. Reason 8 (ASSOC_LEAVE) is our own disconnect() call, so it is ignored.
  volatile uint8_t g_lastDisconnectReason = 0;
  volatile uint8_t g_disconnectCount = 0;

  constexpr uint32_t kJoinAttemptTimeoutMs  = 18000; // Give up on one join test after this long
  constexpr uint32_t kSuccessLingerMs       = 6000;  // Keep the hotspot up so the phone can see "Connected!"
  constexpr uint32_t kSavedRetryIntervalMs  = 45000; // Retry saved Wi-Fi this often while the portal is idle
  constexpr uint32_t kOopsDisplayMs         = 3000;
  // WebServer serves one connection at a time and waits up to 5 s (HTTP_MAX_DATA_WAIT, not
  // overridable) for it to send a request. Phones open idle connections when they join, which
  // stalled iOS's captive check until it gave up. Real requests arrive within milliseconds.
  constexpr uint32_t kIdleConnDropMs        = 800;

  enum class FailKind : uint8_t { PASSWORD, NOT_FOUND, WEAK_SIGNAL, REJECTED, OTHER };

  // ESP-IDF 4.4 wifi_err_reason_t. Auto-reconnect is off during setup, so the reason seen is
  // the one from our own attempt rather than a later automatic retry.
  FailKind classifyDisconnect(uint8_t reason) {
    switch (reason) {
      case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:  // 15: router never accepted the key
      case WIFI_REASON_HANDSHAKE_TIMEOUT:       // 204
      case WIFI_REASON_AUTH_FAIL:               // 202: also how WPA3 (SAE) reports a wrong password
        return FailKind::PASSWORD;
      case WIFI_REASON_NO_AP_FOUND:             // 201
        return FailKind::NOT_FOUND;
      case WIFI_REASON_AUTH_EXPIRE:             // 2: router stopped answering mid sign-in
      case WIFI_REASON_BEACON_TIMEOUT:          // 200
        return FailKind::WEAK_SIGNAL;
      case WIFI_REASON_ASSOC_FAIL:              // 203
      case WIFI_REASON_NOT_AUTHED:              // 6
      case WIFI_REASON_NOT_ASSOCED:             // 7
        return FailKind::REJECTED;
      default:
        return FailKind::OTHER;
    }
  }

  const char* disconnectReasonToText(uint8_t reason) {
    switch (classifyDisconnect(reason)) {
      case FailKind::PASSWORD:
        return "The Wi-Fi password looks wrong. Check it and try again (it's case-sensitive).";
      case FailKind::NOT_FOUND:
        return "Network not found on 2.4 GHz. Check the name, or whether your router only broadcasts 5 GHz.";
      case FailKind::WEAK_SIGNAL:
        return "The router stopped responding. Try moving the frame closer to it.";
      case FailKind::REJECTED:
        return "The router refused the connection. It may block new devices or need a work/school login.";
      default:
        return "Couldn't connect in time. Check the password and that the network is 2.4 GHz.";
    }
  }

  const char* disconnectReasonShort(uint8_t reason) {
    switch (classifyDisconnect(reason)) {
      case FailKind::PASSWORD:    return "Check pass";
      case FailKind::NOT_FOUND:   return "5GHz only?";
      case FailKind::WEAK_SIGNAL: return "Too far?";
      case FailKind::REJECTED:    return "Blocked";
      default:                    return "No luck";
    }
  }

  struct ScannedNet {
    String ssid;
    int32_t rssi;
    bool open;
  };

  // Answers A queries for phones' captive-portal check hosts and the frame's own names with the
  // frame's IP, so the check lands on the setup page. Every other name gets an empty reply: answering
  // those too made each background app on the phone (iCloud, push, maps...) open connections to the
  // frame, and the extra replies overflowed the Wi-Fi driver's 8 transmit buffers (send error 12),
  // so DHCP/DNS/HTTP replies to the phone were dropped and the popup and setup page failed.
  // Replaces Arduino's DNSServer, which ignores any query with an additional record (ARCount != 0).
  // Current iOS and Android always add an EDNS0 OPT record, so DNSServer sent them an empty reply,
  // the phone couldn't resolve captive.apple.com, and the setup popup never appeared.
  class CaptiveDns {
  public:
    bool begin(const IPAddress& ip) {
      ip_ = ip;
      return udp_.begin(53) == 1;
    }
    void stop() { udp_.stop(); }

    // Answers one query; returns false when none was waiting
    bool process() {
      if (udp_.parsePacket() <= 0) return false;
      int n = udp_.read(buf_, sizeof(buf_));
      if (n < 12) return true;

      bool isResponse = buf_[2] & 0x80;
      uint8_t opcode = (buf_[2] >> 3) & 0x0F;
      uint16_t qdCount = (buf_[4] << 8) | buf_[5];
      if (isResponse || opcode != 0 || qdCount < 1) return true;

      // First question's name; any OPT/additional records after it are ignored
      int p = 12;
      String name;
      while (p < n && buf_[p] != 0) {
        uint8_t len = buf_[p];
        if ((len & 0xC0) || p + 1 + len > n) return true; // no compression in questions; bounds check
        if (name.length()) name += '.';
        for (int i = 0; i < len; ++i) name += static_cast<char>(buf_[p + 1 + i]);
        p += 1 + len;
      }
      if (p + 5 > n) return true;
      uint16_t qtype = (buf_[p + 1] << 8) | buf_[p + 2];
      int questionEnd = p + 5;

      // A/ANY for portal names get our address; anything else gets an empty NOERROR
      bool answer = (qtype == 1 || qtype == 255) && isPortalName(name);
      uint8_t out[sizeof(buf_) + 16];
      memcpy(out, buf_, questionEnd);
      out[2] = 0x84 | (buf_[2] & 0x01); // response, authoritative, keep RD
      out[3] = 0x00;                    // NOERROR
      out[4] = 0; out[5] = 1;           // 1 question
      out[6] = 0; out[7] = answer ? 1 : 0;
      out[8] = out[9] = out[10] = out[11] = 0; // no authority/additional (drop the OPT record)
      int o = questionEnd;
      if (answer) {
        const uint8_t rr[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4}; // ->name, A, IN, TTL 60s, 4 bytes
        memcpy(out + o, rr, sizeof(rr));
        o += sizeof(rr);
        for (int i = 0; i < 4; ++i) out[o++] = ip_[i];
      }
      // A full transmit queue fails the send instead of waiting; give it a moment and retry
      bool sent = false;
      for (int attempt = 0; attempt < 4 && !sent; ++attempt) {
        if (attempt) { delay(10); ++retried_; }
        udp_.beginPacket(udp_.remoteIP(), udp_.remotePort());
        udp_.write(out, o);
        sent = udp_.endPacket() == 1;
      }
      if (sent) ++ok_; else ++lost_;

      if (answer && name != lastLogged_) {
        lastLogged_ = name;
        Serial.printf("[DNS] %s -> %s\n", name.c_str(), ip_.toString().c_str());
      }
      return true;
    }

    // Prints reply counts when they change, at most every 10 s
    void logStats() {
      if (millis() - lastStatsMs_ < 10000 || ok_ + retried_ + lost_ == lastTotal_) return;
      lastStatsMs_ = millis();
      lastTotal_ = ok_ + retried_ + lost_;
      Serial.printf("[DNS] replies sent=%u retries=%u lost=%u\n", ok_, retried_, lost_);
    }

  private:
    static bool isPortalName(String name) {
      name.toLowerCase();
      if (name.indexOf('.') < 0 || name.startsWith("spotifymatrix")) return true;
      static const char* const kProbeHosts[] = {
        "captive.apple.com", "www.apple.com", "apple.com", "www.appleiphonecell.com",
        "www.itools.info", "www.ibook.info", "www.airport.us", "www.thinkdifferent.us",
        "connectivitycheck.gstatic.com", "connectivitycheck.android.com", "clients1.google.com",
        "clients3.google.com", "www.google.com", "www.gstatic.com", "play.googleapis.com",
        "www.msftconnecttest.com", "www.msftncsi.com", "detectportal.firefox.com",
        "nmcheck.gnome.org", "neverssl.com",
      };
      for (const char* h : kProbeHosts) {
        if (name == h) return true;
      }
      return false;
    }

    WiFiUDP udp_;
    IPAddress ip_;
    uint8_t buf_[512];
    String lastLogged_;
    uint32_t ok_ = 0, retried_ = 0, lost_ = 0, lastTotal_ = 0, lastStatsMs_ = 0;
  };

  // Make the hotspot's DHCP server hand out the frame itself as the DNS server. Without this,
  // in AP+STA mode phones get no usable DNS, so iOS/Android can't run their captive-portal
  // check over Wi-Fi and the setup page never pops up (typing 192.168.4.1 still works).
  void offerHotspotAsDns(const IPAddress& apIp) {
    esp_netif_t* ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (!ap) {
      Serial.println("[Portal] No AP netif; can't set DHCP DNS");
      return;
    }
    esp_netif_dhcps_stop(ap);
    esp_netif_dns_info_t dns = {};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = static_cast<uint32_t>(apIp);
    esp_err_t e1 = esp_netif_set_dns_info(ap, ESP_NETIF_DNS_MAIN, &dns);
    dhcps_offer_t offer = OFFER_DNS;
    esp_err_t e2 = esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer, sizeof(offer));
    esp_err_t e3 = esp_netif_dhcps_start(ap);
    Serial.printf("[Portal] DHCP now offers DNS %s (set=%d offer=%d start=%d)\n",
                  apIp.toString().c_str(), e1, e2, e3);
  }

  std::vector<ScannedNet> scanNearby24Ghz(bool switchToSta) {
    if (switchToSta) {
      WiFi.persistent(false);
      WiFi.mode(WIFI_STA);
      WiFi.disconnect(false, false); // Keep STA radio powered ON for scanning!
      delay(150);
    }

    int n = WiFi.scanNetworks(false, false);
    if (n <= 0) {
      delay(250);
      n = WiFi.scanNetworks(false, false);
    }
    Serial.printf("[Portal] 2.4GHz scan found %d raw APs\n", n);
    std::vector<ScannedNet> nets;
    if (n > 0) {
      for (int i = 0; i < n; ++i) {
        String s = WiFi.SSID(i);
        String visible = s;
        visible.trim();
        if (visible.isEmpty()) continue; // hidden network; can still be typed in by hand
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

  // Shared cozy gift CSS theme for both Captive Wi-Fi Setup and Local Companion UI
  const char* kCozyThemeCss =
    "*{box-sizing:border-box;-webkit-tap-highlight-color:transparent;}"
    "body{margin:0;min-height:100vh;padding:22px 16px;background-color:#0e1015;"
    "background-image:radial-gradient(circle at 15% 10%,rgba(30,215,96,.18),transparent 45%),"
    "radial-gradient(circle at 85% 15%,rgba(255,115,155,.14),transparent 45%);"
    "color:#f7f5f0;font-family:-apple-system,BlinkMacSystemFont,'SF Pro Rounded','Segoe UI',Roboto,sans-serif;"
    "display:flex;align-items:center;justify-content:center;}"
    ".card{width:100%;max-width:420px;background:rgba(24,27,34,.92);backdrop-filter:blur(16px);"
    "border:1px solid rgba(255,255,255,.09);border-radius:26px;padding:26px 22px;"
    "box-shadow:0 20px 50px rgba(0,0,0,.55),inset 0 1px 0 rgba(255,255,255,.08);}"
    ".pill{display:inline-flex;align-items:center;gap:6px;padding:5px 12px;border-radius:999px;"
    "background:rgba(30,215,96,.14);border:1px solid rgba(30,215,96,.28);color:#5ef092;"
    "font-size:.76rem;font-weight:700;letter-spacing:.03em;}"
    ".hero{text-align:center;margin-bottom:18px;}"
    ".vinyl-wrap{width:64px;height:64px;margin:12px auto 12px;position:relative;display:flex;align-items:center;justify-content:center;}"
    ".vinyl{width:60px;height:60px;border-radius:50%;background:conic-gradient(#1f232e,#353b4d,#1f232e,#383f52,#1f232e);"
    "border:2px solid rgba(255,255,255,.12);display:flex;align-items:center;justify-content:center;"
    "box-shadow:0 8px 20px rgba(0,0,0,.45);animation:spin 7s linear infinite;}"
    ".vlabel{width:22px;height:22px;border-radius:50%;background:linear-gradient(135deg,#ff7597,#ffbe76);"
    "display:flex;align-items:center;justify-content:center;}"
    ".vhole{width:6px;height:6px;border-radius:50%;background:#12141a;}"
    "@keyframes spin{to{transform:rotate(360deg);}}"
    "h1{margin:0 0 6px;font-size:1.38rem;font-weight:800;letter-spacing:-.02em;}"
    ".sub{color:#a9b0bd;font-size:.9rem;line-height:1.45;margin:0;}"
    ".err{background:rgba(255,95,120,.14);border:1px solid rgba(255,95,120,.38);color:#ffb3bf;"
    "border-radius:14px;padding:12px 14px;font-size:.86rem;margin:14px 0;line-height:1.4;}"
    ".netlist{max-height:220px;overflow-y:auto;display:flex;flex-direction:column;gap:7px;margin:16px 0;padding-right:2px;}"
    ".net{display:flex;justify-content:space-between;align-items:center;padding:12px 14px;"
    "border-radius:14px;background:rgba(255,255,255,.04);border:1px solid rgba(255,255,255,.06);"
    "cursor:pointer;transition:all .15s ease;font-size:.94rem;font-weight:600;}"
    ".net.sel{background:rgba(30,215,96,.16);border-color:#1ed760;color:#fff;}"
    ".bars{display:inline-flex;align-items:flex-end;gap:2px;height:13px;margin-left:8px;}"
    ".bars i{display:block;width:3px;border-radius:2px;background:rgba(255,255,255,.22);}"
    ".bars i.on{background:#1ed760;}"
    "label.fl{display:block;font-size:.82rem;color:#c7ccd6;margin:12px 0 6px;font-weight:600;}"
    "input[type=text],input[type=password]{width:100%;padding:12px 14px;border-radius:13px;"
    "border:1px solid rgba(255,255,255,.12);background:rgba(10,12,16,.75);color:#fff;font-size:.96rem;outline:none;}"
    "input[type=text]:focus,input[type=password]:focus{border-color:#1ed760;}"
    ".showpw{display:inline-flex;align-items:center;gap:8px;margin-top:9px;font-size:.83rem;color:#a9b0bd;cursor:pointer;}"
    ".btn{display:flex;align-items:center;justify-content:center;gap:8px;width:100%;padding:14px 18px;"
    "border-radius:999px;background:linear-gradient(135deg,#1ed760,#19b850);color:#07140b;"
    "font-weight:800;font-size:.98rem;text-decoration:none;border:none;cursor:pointer;margin-top:16px;"
    "box-shadow:0 8px 20px rgba(30,215,96,.28);transition:transform .1s ease;}"
    ".btn:active{transform:scale(.98);}"
    ".btn-sec{background:rgba(255,255,255,.07);color:#e6e9ef;box-shadow:none;font-weight:600;margin-top:10px;}"
    ".btn-danger{background:rgba(255,95,120,.14);color:#ff9ead;box-shadow:none;font-weight:600;margin-top:10px;}"
    ".box{background:rgba(255,255,255,.04);border:1px solid rgba(255,255,255,.07);border-radius:18px;padding:16px;margin:14px 0;}"
    ".eq{display:inline-flex;align-items:flex-end;gap:3px;height:14px;margin-right:6px;}"
    ".eq span{width:3px;border-radius:2px;background:#1ed760;animation:eqb .8s ease-in-out infinite alternate;}"
    ".eq span:nth-child(1){height:6px;animation-delay:0s;}"
    ".eq span:nth-child(2){height:13px;animation-delay:.2s;background:#ff7597;}"
    ".eq span:nth-child(3){height:9px;animation-delay:.4s;background:#ffbe76;}"
    "@keyframes eqb{from{height:4px;}to{height:14px;}}"
    "input[type=range]{width:100%;accent-color:#1ed760;margin-top:8px;cursor:pointer;}"
    ".link-muted{display:block;text-align:center;color:#9aa2b1;font-size:.83rem;margin-top:14px;text-decoration:none;}"
    "details{margin-top:14px;color:#9aa2b1;font-size:.84rem;}"
    "summary{cursor:pointer;text-align:center;padding:6px;list-style:none;}"
    ".attr{display:flex;align-items:center;gap:8px;justify-content:center;margin-top:20px;padding-top:14px;"
    "border-top:1px solid rgba(255,255,255,.06);color:#9aa2b1;font-size:.78rem;}";
}

PortalServer::PortalServer(DisplayManager& display, SpotifyClient& spotify, Preferences& prefs)
  : display_(display), spotify_(spotify), prefs_(prefs) {}

void PortalServer::configureStaRadio() {
  WiFi.setHostname(PortalConfig::MDNS_HOSTNAME);
  WiFi.setSleep(false); // Disable ESP32-S3 Wi-Fi modem sleep for instant low-latency HTTPS responses!
  WiFi.setMinSecurity(WIFI_AUTH_OPEN); // Supports Open, WPA, WPA2, and WPA2/WPA3 mixed routers
  // WIFI_ALL_CHANNEL_SCAN ensures multi-AP / mesh networks (UniFi, Eero, Nest, Orbi) pick the strongest node!
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  // 15 dBm avoids ESP32-S3 PA saturation/reflection against the adjacent HUB75 matrix backplane
  WiFi.setTxPower(WIFI_POWER_15dBm);
}

bool PortalServer::tryConnectSta(const String& ssid, const String& pass, uint32_t timeoutMs) {
  if (ssid.isEmpty()) return false;

  g_lastDisconnectReason = 0;
  g_disconnectCount = 0;
  WiFi.persistent(false);

  // Cleanly tear down any prior SoftAP or wedged STA attempt before starting fresh
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    if (WiFi.getMode() & WIFI_AP) {
      WiFi.softAPdisconnect(true);
    }
    WiFi.disconnect(true, false);
    WiFi.mode(WIFI_OFF);
    delay(300);
  }

  WiFi.mode(WIFI_STA);
  delay(80);
  configureStaRadio();
  WiFi.setAutoReconnect(true);

  Serial.printf("[WiFi] Connecting to SSID '%s' (pass len=%u)...\n", ssid.c_str(), pass.length());
  if (pass.isEmpty()) {
    WiFi.begin(ssid.c_str());
  } else {
    WiFi.begin(ssid.c_str(), pass.c_str());
  }
  WiFi.setTxPower(WIFI_POWER_15dBm);

  uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    display_.tick();
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("[WiFi] Connected! IP: %s GW: %s DNS: %s RSSI: %d dBm\n",
                    WiFi.localIP().toString().c_str(),
                    WiFi.gatewayIP().toString().c_str(),
                    WiFi.dnsIP(0).toString().c_str(),
                    WiFi.RSSI());
      return true;
    }
    delay(150);
  }
  Serial.printf("[WiFi] Failed to connect (status=%d, reason=%u)\n",
                static_cast<int>(WiFi.status()),
                static_cast<unsigned>(g_lastDisconnectReason));
  return (WiFi.status() == WL_CONNECTED);
}

bool PortalServer::connectWifi(bool forceCaptivePortal) {
  static bool eventRegistered = false;
  if (!eventRegistered) {
    eventRegistered = true;
    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
      if (event == ARDUINO_EVENT_WIFI_AP_STACONNECTED) {
        Serial.println("[Portal] Phone joined hotspot");
      } else if (event == ARDUINO_EVENT_WIFI_AP_STADISCONNECTED) {
        Serial.println("[Portal] Phone left hotspot");
      } else if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
        Serial.println("[Radio] STA associated");
      } else if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        Serial.printf("[Radio] STA disconnected reason=%u\n", info.wifi_sta_disconnected.reason);
      } else if (event == ARDUINO_EVENT_WIFI_SCAN_DONE) {
        Serial.println("[Radio] scan done");
      } else if (event == ARDUINO_EVENT_WIFI_AP_STAIPASSIGNED) {
        Serial.printf("[Portal] Phone got IP " IPSTR "\n", IP2STR(&info.wifi_ap_staipassigned.ip));
      }
      if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
        uint8_t reason = info.wifi_sta_disconnected.reason;
        if (reason != WIFI_REASON_ASSOC_LEAVE) {
          g_lastDisconnectReason = reason;
          g_disconnectCount = g_disconnectCount + 1;
        }
      }
    });
  }

  String savedSsid = prefs_.getString("wifi_ssid", "");
  String savedPass = prefs_.getString("wifi_pass", "");

  if (!forceCaptivePortal && savedSsid.length() > 0) {
    display_.showStatusMessage("WIFI", "Joining...", savedSsid.c_str(), 0x1DB9);
    if (tryConnectSta(savedSsid, savedPass, 12000) || tryConnectSta(savedSsid, savedPass, 12000)) {
      MDNS.end();
      if (MDNS.begin(PortalConfig::MDNS_HOSTNAME)) {
        MDNS.addService("http", "tcp", 80);
      }
      return true;
    }
  }

  // savedSsid is passed so the portal can keep retrying it (e.g. router still booting after a power cut)
  if (!runCaptiveWifiSetup(savedSsid, savedPass)) {
    return false;
  }

  MDNS.end();
  if (MDNS.begin(PortalConfig::MDNS_HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
  }
  return true;
}

bool PortalServer::runCaptiveWifiSetup(const String& savedSsid, const String& savedPass) {
  display_.showStatusMessage("HELLO!", "Finding", "Wi-Fi...", 0x1DB9);
  std::vector<ScannedNet> networks = scanNearby24Ghz(true);

  // AP+STA: the setup hotspot stays up while the frame tests a password, so the phone
  // never gets kicked off and can be told the result. The STA side is driven manually
  // (auto-reconnect off) so a wrong password fails fast instead of looping.
  IPAddress apIp(192, 168, 4, 1);
  IPAddress subnet(255, 255, 255, 0);

  WiFi.disconnect(false, false);
  WiFi.mode(WIFI_OFF);
  delay(200);
  WiFi.mode(WIFI_AP_STA);
  delay(100);
  configureStaRadio();
  WiFi.setAutoReconnect(false);
  // Open hotspot (no password) so the join QR is small enough to match the Spotify QR's framed
  // look. Trade-off chosen by the builder: the home Wi-Fi password typed during setup crosses
  // this open link unencrypted. Clear any hotspot password left by older firmware.
  if (prefs_.isKey("ap_pass")) prefs_.remove("ap_pass");
  WiFi.softAPConfig(apIp, apIp, subnet);
  bool apStarted = WiFi.softAP(PortalConfig::AP_SSID);
  delay(150);
  offerHotspotAsDns(apIp);
  Serial.printf("[Portal] SoftAP '%s' started=%d IP=%s (%u unique SSIDs)\n",
                PortalConfig::AP_SSID,
                apStarted ? 1 : 0,
                WiFi.softAPIP().toString().c_str(),
                static_cast<unsigned>(networks.size()));

  CaptiveDns dns;
  if (!dns.begin(apIp)) Serial.println("[Portal] DNS responder failed to bind port 53");

  // The matrix shows a scan-to-join Wi-Fi QR code for the (open) hotspot
  display_.showWifiSetupScreen(PortalConfig::AP_SSID);

  WebServer apServer(80);

  enum class JoinState : uint8_t { IDLE, TESTING, OK, FAILED };
  JoinState userState = JoinState::IDLE;
  String userSsid;
  String userPass;
  String statusMsg;
  String errorBanner;

  // One join attempt at a time, either for credentials the user just typed or for the saved network.
  bool attemptActive = false;
  bool attemptIsSaved = false;
  uint32_t attemptStartMs = 0;
  uint8_t attemptRetries = 0;
  uint8_t attemptSeenDisconnects = 0;
  String attemptSsid;
  String attemptPass;

  uint32_t okAtMs = 0;
  uint32_t restoreScreenAtMs = 0;
  uint32_t lastSavedTryMs = millis();
  bool savedJoined = false;

  auto beginJoin = [&]() -> bool {
    WiFi.disconnect(false, false);
    delay(50);
    g_lastDisconnectReason = 0;
    g_disconnectCount = 0;
    attemptSeenDisconnects = 0;
    wl_status_t r = attemptPass.isEmpty() ? WiFi.begin(attemptSsid.c_str())
                                          : WiFi.begin(attemptSsid.c_str(), attemptPass.c_str());
    WiFi.setTxPower(WIFI_POWER_15dBm);
    return r != WL_CONNECT_FAILED; // begin() rejects bad SSID/password lengths up front
  };

  auto startAttempt = [&](const String& ssid, const String& pass, bool isSaved) -> bool {
    attemptSsid = ssid;
    attemptPass = pass;
    attemptIsSaved = isSaved;
    attemptRetries = 0;
    attemptStartMs = millis();
    attemptActive = beginJoin();
    Serial.printf("[Portal] Testing %s SSID '%s' (pass len=%u) begin=%d\n",
                  isSaved ? "saved" : "submitted", ssid.c_str(), pass.length(), attemptActive ? 1 : 0);
    return attemptActive;
  };

  auto abortAttempt = [&]() {
    attemptActive = false;
    WiFi.disconnect(false, false);
  };

  // Returns 1 when connected, -1 when the attempt failed, 0 while still trying.
  auto pumpAttempt = [&]() -> int {
    if (WiFi.status() == WL_CONNECTED) return 1;

    uint8_t seen = g_disconnectCount;
    if (seen != attemptSeenDisconnects) {
      attemptSeenDisconnects = seen;
      // One automatic retry covers a transient handshake timeout; a second failure is the answer.
      if (attemptRetries < 1) {
        attemptRetries++;
        Serial.printf("[Portal] Join failed (reason=%u), retrying once\n", static_cast<unsigned>(g_lastDisconnectReason));
        uint8_t keepReason = g_lastDisconnectReason;
        if (!beginJoin()) return -1;
        g_lastDisconnectReason = keepReason;
        return 0;
      }
      return -1;
    }

    if (millis() - attemptStartMs >= kJoinAttemptTimeoutMs) return -1;
    return 0;
  };

  auto sendSetupPage = [&]() {
    Serial.printf("[Portal] HTTP %s %s%s\n", apServer.method() == HTTP_POST ? "POST" : "GET",
                  apServer.hostHeader().c_str(), apServer.uri().c_str());
    String page;
    page.reserve(5800);
    page += "<!DOCTYPE html><html lang='en'><head><meta charset='UTF-8'/>"
            "<meta name='viewport' content='width=device-width,initial-scale=1,maximum-scale=1'/>"
            "<title>Connect Wi-Fi</title><style>";
    page += kCozyThemeCss;
    page += "</style></head><body><div class='card'><div class='hero'>"
            "<div class='vinyl-wrap'><div class='vinyl'><div class='vlabel'><div class='vhole'></div></div></div></div>"
            "<h1>Connect Wi-Fi</h1>"
            "</div>";

    if (!errorBanner.isEmpty()) {
      page += "<div class='err'>" + htmlEscape(errorBanner) + "</div>";
    }

    if (!networks.empty()) {
      page += "<div class='netlist'>";
      for (size_t i = 0; i < networks.size(); ++i) {
        String escaped = htmlEscape(networks[i].ssid);
        int rssi = networks[i].rssi;
        int bars = (rssi >= -58) ? 4 : (rssi >= -68) ? 3 : (rssi >= -78) ? 2 : 1;

        page += "<div class='net' data-ssid=\"" + escaped + "\" onclick='pickNet(this)'>"
                "<span>" + escaped + "</span>"
                "<span style='display:inline-flex;align-items:center;gap:6px;color:#9aa2b1;font-size:.78rem;'>"
                + String(networks[i].open ? "Open" : "&#128274;") +
                "<span class='bars'>"
                "<i style='height:4px' class='" + String(bars >= 1 ? "on" : "") + "'></i>"
                "<i style='height:7px' class='" + String(bars >= 2 ? "on" : "") + "'></i>"
                "<i style='height:10px' class='" + String(bars >= 3 ? "on" : "") + "'></i>"
                "<i style='height:13px' class='" + String(bars >= 4 ? "on" : "") + "'></i>"
                "</span></span></div>";
      }
      page += "</div>";
    } else {
      page += "<div class='err' style='color:#ffd699;border-color:rgba(255,190,118,.35);background:rgba(255,190,118,.1);'>"
              "No 2.4 GHz networks found.</div>";
    }

    // After a failed attempt, keep the network name filled in so only the password needs retyping
    String prefill = (userState == JoinState::FAILED) ? htmlEscape(userSsid) : String();

    page += "<form method='POST' action='http://192.168.4.1/save' onsubmit=\"var b=document.getElementById('sbtn');b.textContent='Connecting...';b.style.opacity='.75';\">"
            "<input id='ssid' name='ssid' type='text' placeholder='Wi-Fi network name (2.4 GHz)' required maxlength='32' autocapitalize='none' autocorrect='off' style='margin-bottom:10px;' value=\"" + prefill + "\"/>"
            "<input id='pass' name='pass' type='password' placeholder='Password (leave blank if none)' maxlength='63' pattern='.{8,63}' title='Wi-Fi passwords are 8 to 63 characters' autocapitalize='none' autocorrect='off'/>"
            "<label class='showpw'><input type='checkbox' onchange=\"document.getElementById('pass').type=this.checked?'text':'password'\"/> Show password</label>"
            "<button id='sbtn' class='btn' type='submit'>Connect</button>"
            "</form>"
            "<a class='link-muted' href='http://192.168.4.1/rescan'>&#8635; Refresh</a>"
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
  apServer.on("/hotspot-detect.html", HTTP_GET, sendSetupPage);
  apServer.on("/library/test/success.html", HTTP_GET, sendSetupPage);
  apServer.on("/generate_204", HTTP_GET, sendSetupPage);
  apServer.on("/gen_204", HTTP_GET, sendSetupPage);
  apServer.on("/ncsi.txt", HTTP_GET, sendSetupPage);
  apServer.on("/connecttest.txt", HTTP_GET, sendSetupPage);

  // Scans in AP+STA mode, so the phone stays on the setup hotspot.
  apServer.on("/rescan", HTTP_GET, [&]() {
    if (!(attemptActive && !attemptIsSaved) && userState != JoinState::OK) {
      if (attemptActive) abortAttempt(); // background retry of saved Wi-Fi can wait
      networks = scanNearby24Ghz(false);
    }
    apServer.sendHeader("Cache-Control", "no-store");
    apServer.sendHeader("Location", "http://192.168.4.1/");
    apServer.send(302, "text/plain", "");
  });

  apServer.on("/save", HTTP_POST, [&]() {
    String ssid = apServer.arg("ssid");
    String pass = apServer.arg("pass");
    // Trim stray spaces from a typed name, unless the exact name (spaces and all) is a nearby network
    bool exactMatch = false;
    for (const auto& net : networks) {
      if (net.ssid == ssid) { exactMatch = true; break; }
    }
    if (!exactMatch) ssid.trim();

    if (ssid.isEmpty() || userState == JoinState::OK) {
      apServer.sendHeader("Location", "http://192.168.4.1/");
      apServer.send(302, "text/plain", "");
      return;
    }

    if (attemptActive) abortAttempt();
    userSsid = ssid;
    userPass = pass;
    errorBanner = "";
    statusMsg = "";
    restoreScreenAtMs = 0;

    if (startAttempt(userSsid, userPass, false)) {
      userState = JoinState::TESTING;
      display_.showStatusMessage("WIFI", "Joining...", userSsid.c_str(), 0x1DB9);
    } else {
      userState = JoinState::FAILED;
      statusMsg = "That network name or password isn't a valid length (passwords are 8-63 characters).";
      errorBanner = "Couldn't join \"" + userSsid + "\": " + statusMsg;
    }

    String page =
      "<!DOCTYPE html><html><head><meta charset='UTF-8'/><meta name='viewport' content='width=device-width,initial-scale=1'/><style>";
    page += kCozyThemeCss;
    page += "</style></head><body><div class='card'><div class='hero' style='margin-bottom:4px;'>"
            "<div class='vinyl-wrap'><div class='vinyl' id='v'><div class='vlabel'><div class='vhole'></div></div></div></div>"
            "<h1 id='t'>Joining " + htmlEscape(userSsid) + "&hellip;</h1>"
            "<p class='sub' id='m'>This can take up to 20 seconds. Keep this page open.</p>"
            "</div>"
            "<a id='r' class='btn' href='http://192.168.4.1/' style='display:none'>Try again</a>"
            "</div><script>"
            "var t=document.getElementById('t'),m=document.getElementById('m'),r=document.getElementById('r'),v=document.getElementById('v'),f=0;"
            "function poll(){fetch('/status',{cache:'no-store'}).then(function(x){return x.json();}).then(function(s){f=0;"
            "if(s.state=='ok'){t.textContent='Connected!';m.textContent=s.msg;v.style.animation='none';return;}"
            "if(s.state=='fail'){t.textContent='Couldn\\'t connect';m.textContent=s.msg;r.style.display='flex';v.style.animation='none';return;}"
            "setTimeout(poll,1000);}).catch(function(){f++;"
            "if(f>10){t.textContent='Almost there';m.textContent='Your phone left the setup network. If a QR code is on the frame, you\\'re connected: put your phone back on your home Wi-Fi and scan it. If not, rejoin SpotifyMatrix-Setup and try again.';return;}"
            "setTimeout(poll,1500);});}"
            "setTimeout(poll,800);"
            "</script></body></html>";
    apServer.sendHeader("Cache-Control", "no-store");
    apServer.send(200, "text/html; charset=utf-8", page);
  });

  apServer.on("/status", HTTP_GET, [&]() {
    JsonDocument doc;
    switch (userState) {
      case JoinState::IDLE:    doc["state"] = "idle"; break;
      case JoinState::TESTING: doc["state"] = "testing"; break;
      case JoinState::OK:      doc["state"] = "ok"; break;
      case JoinState::FAILED:  doc["state"] = "fail"; break;
    }
    doc["msg"] = statusMsg;
    String out;
    serializeJson(doc, out);
    apServer.sendHeader("Cache-Control", "no-store");
    apServer.send(200, "application/json", out);
  });

  apServer.onNotFound([&]() {
    // Ignore favicon requests; serve setup page directly so iOS/Android CNA always pops open
    if (apServer.uri().endsWith(".ico")) {
      apServer.send(204, "text/plain", "");
      return;
    }
    sendSetupPage();
  });

  apServer.begin();


  int idleFd = -1;
  uint32_t idleFdSinceMs = 0;

  while (true) {
    // Clear the DNS backlog: a phone fires dozens of lookups the moment it joins
    for (int i = 0; i < 16 && dns.process(); ++i) {}
    dns.logStats();

    // Close a connection that has sent nothing for kIdleConnDropMs so the next one
    // (often iOS's captive check) is served at once. shutdown() rather than stop():
    // client() returns a copy that shares the socket, so stop() wouldn't close it.
    {
      WiFiClient c = apServer.client();
      int fd = c.fd();
      if (fd < 0) {
        idleFd = -1;
      } else if (fd != idleFd) {
        idleFd = fd;
        idleFdSinceMs = millis();
      } else if (c.available() == 0 && millis() - idleFdSinceMs >= kIdleConnDropMs) {
        shutdown(fd, SHUT_RDWR);
        idleFd = -1;
        Serial.println("[Portal] Dropped idle HTTP connection");
      }
    }

    apServer.handleClient();
    display_.tick(); // Keep cute pulsing pixel Wi-Fi arcs animating smoothly!

    delay(5);

    uint32_t now = millis();


    if (attemptActive) {
      int res = pumpAttempt();
      if (res == 1) {
        attemptActive = false;
        Serial.printf("[Portal] Joined '%s' IP=%s\n", attemptSsid.c_str(), WiFi.localIP().toString().c_str());
        if (attemptIsSaved) {
          savedJoined = true;
          break; // Nobody is on the hotspot; nothing to report back
        }
        prefs_.putString("wifi_ssid", userSsid);
        prefs_.putString("wifi_pass", userPass);
        userState = JoinState::OK;
        statusMsg = "Make sure your phone is back on \"" + userSsid + "\", then scan the QR code on the frame.";
        okAtMs = now;
        display_.showStatusMessage("YAY!", "Wi-Fi", "connected", 0x1DB9);
      } else if (res == -1) {
        uint8_t reason = g_lastDisconnectReason;
        abortAttempt();
        if (attemptIsSaved) {
          Serial.printf("[Portal] Saved Wi-Fi still unavailable (reason=%u)\n", static_cast<unsigned>(reason));
          lastSavedTryMs = now;
        } else {
          userState = JoinState::FAILED;
          statusMsg = disconnectReasonToText(reason);
          errorBanner = "Couldn't join \"" + userSsid + "\": " + statusMsg;
          display_.showStatusMessage("OOPS!", disconnectReasonShort(reason), "Try again", 0xF800);
          restoreScreenAtMs = now + kOopsDisplayMs;
          if (restoreScreenAtMs == 0) restoreScreenAtMs = 1; // 0 means "nothing pending"

        }
      }
    }

    if (userState == JoinState::OK && now - okAtMs >= kSuccessLingerMs) {
      break;
    }

    if (restoreScreenAtMs != 0 && static_cast<int32_t>(now - restoreScreenAtMs) >= 0) {
      restoreScreenAtMs = 0;
      display_.showWifiSetupScreen(PortalConfig::AP_SSID);
    }

    // Saved network exists but wasn't reachable at boot (often the router is still starting
    // after a power cut). Keep retrying it, but only while nobody is using the hotspot,
    // since a join attempt can briefly move the AP's channel.
    if (!savedSsid.isEmpty() && !attemptActive &&
        userState != JoinState::TESTING && userState != JoinState::OK &&
        WiFi.softAPgetStationNum() == 0 &&
        now - lastSavedTryMs >= kSavedRetryIntervalMs) {
      if (!startAttempt(savedSsid, savedPass, true)) {
        lastSavedTryMs = now;
      }
    }
  }

  apServer.stop();
  dns.stop();
  // Drops only the AP; the STA link that just connected stays up.
  WiFi.softAPdisconnect(true);
  WiFi.setAutoReconnect(true);
  delay(200);
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[Portal] STA dropped while closing hotspot; reconnecting");
    WiFi.reconnect();
  }
  Serial.printf("[Portal] Leaving setup (%s)\n", savedJoined ? "saved network came back" : "new network");
  return true;
}

bool PortalServer::recoverLostWifi() {
  Serial.println("[WiFi] Offline too long; reopening setup hotspot while retrying saved network");
  server_.stop(); // The setup portal needs port 80
  MDNS.end();

  String savedSsid = prefs_.getString("wifi_ssid", "");
  String savedPass = prefs_.getString("wifi_pass", "");
  bool ok = runCaptiveWifiSetup(savedSsid, savedPass);

  if (MDNS.begin(PortalConfig::MDNS_HOSTNAME)) {
    MDNS.addService("http", "tcp", 80);
  }
  server_.begin();
  return ok;
}

namespace {
  // "http://Host:80/path" -> "host"
  String hostPart(String v) {
    int scheme = v.indexOf("://");
    if (scheme >= 0) v = v.substring(scheme + 3);
    int slash = v.indexOf('/');
    if (slash >= 0) v = v.substring(0, slash);
    int colon = v.indexOf(':');
    if (colon >= 0) v = v.substring(0, colon);
    v.toLowerCase();
    return v;
  }
}

bool PortalServer::isLocalHost(const String& host) const {
  if (host.isEmpty()) return false;
  if (host == localIpString()) return true;
  // Names the router's DNS may give the frame (from its DHCP hostname). A fixed list, not a
  // "spotifymatrix.*" wildcard, so a rebinding domain like spotifymatrix.evil.com is refused.
  static const char* kSuffixes[] = {"", ".local", ".lan", ".home", ".localdomain", ".home.arpa", ".internal"};
  String mdns = String(PortalConfig::MDNS_HOSTNAME);
  for (const char* suffix : kSuffixes) {
    if (host == mdns + suffix) return true;
  }
  return false;
}

// Rejects state-changing requests that a web page on another site could send to the frame
// (cross-site form posts) and requests that reach it through a hostile DNS name (rebinding).
bool PortalServer::isTrustedRequest() {
  if (!isLocalHost(hostPart(server_.hostHeader()))) return false;

  String origin = server_.header("Origin");
  if (origin.length() > 0) {
    return origin != "null" && isLocalHost(hostPart(origin));
  }
  String referer = server_.header("Referer");
  if (referer.length() > 0) {
    return isLocalHost(hostPart(referer));
  }
  return true; // Non-browser clients send neither header and can't be driven cross-site
}

bool PortalServer::rejectIfUntrusted() {
  if (isTrustedRequest()) return false;
  Serial.printf("[HTTP] Blocked %s (Host=%s Origin=%s)\n", server_.uri().c_str(),
                server_.hostHeader().c_str(), server_.header("Origin").c_str());
  server_.send(403, "text/plain", "Forbidden");
  return true;
}

String PortalServer::localIpString() const {
  return WiFi.localIP().toString();
}

// Setup QR target: goes straight to Spotify sign-in, skipping the "Connect Spotify" tap
String PortalServer::localLoginUrl() const {
  return "http://" + localIpString() + "/login";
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
  markSkipSplashOnNextBoot();
  ESP.restart();
}

void PortalServer::beginHttpServer(std::function<void()> onAuthSuccess) {
  onAuthSuccess_ = onAuthSuccess;

  server_.on("/", HTTP_GET, [this]() { handleRoot(); });
  server_.on("/login", HTTP_GET, [this]() { handleLogin(); });
  server_.on("/callback", HTTP_GET, [this]() { handleCallback(); });
  server_.on("/manual-code", HTTP_POST, [this]() { if (!rejectIfUntrusted()) handleManualCode(); });
  server_.on("/client-id", HTTP_POST, [this]() { if (!rejectIfUntrusted()) handleSetClientId(); });
  server_.on("/brightness", HTTP_POST, [this]() { if (!rejectIfUntrusted()) handleBrightness(); });
  server_.on("/resume", HTTP_POST, [this]() { if (!rejectIfUntrusted()) handleResume(); });
  server_.on("/logout", HTTP_POST, [this]() { if (!rejectIfUntrusted()) handleLogout(); });
  server_.on("/reset-wifi", HTTP_POST, [this]() { if (!rejectIfUntrusted()) handleResetWifi(); });

  static const char* kHeaders[] = {"Origin", "Referer"};
  server_.collectHeaders(kHeaders, 2);
  server_.begin();
}

void PortalServer::handleClient() {
  server_.handleClient();

  if (spotify_.isAuthExchangePending() && (millis() - authQueuedAtMs_ >= 120)) {
    String err;
    if (spotify_.processPendingAuthExchange(err)) {
      if (onAuthSuccess_) onAuthSuccess_();
    } else {
      display_.showQrSetupScreen(localLoginUrl(), localIpString(), false);
    }
  }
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
  html.reserve(4800);

  const char* frameTitle =
    (DisplayConfig::GIFT_PROFILE == DisplayConfig::GiftProfile::RYAN_CAT)
      ? "Ryan's Spotify Frame"
      : "Phoebe's Spotify Frame";

  html += "<!DOCTYPE html><html lang='en'><head><meta charset='UTF-8'/>"
          "<meta name='viewport' content='width=device-width,initial-scale=1,maximum-scale=1'/>"
          "<title>";
  html += htmlEscape(frameTitle);
  html += "</title><style>";
  html += kCozyThemeCss;
  html += "</style></head><body><div class='card'><div class='hero' style='margin-bottom:14px;'>"
          "<div class='vinyl-wrap' style='margin-top:2px;'><div class='vinyl'><div class='vlabel'><div class='vhole'></div></div></div></div>"
          "<h1 style='margin-bottom:0;'>";
  html += htmlEscape(frameTitle);
  html += "</h1></div>";

  if (!spotify_.lastError().isEmpty()) {
    html += "<div class='err'>" + htmlEscape(spotify_.lastError()) + "</div>";
  }

  if (spotify_.isQuotaHalted() || spotify_.isForbiddenHalted()) {
    html += "<form method='POST' action='/resume'><button class='btn' type='submit'>Resume</button></form>";
  }

  if (!spotify_.isClientIdConfigured()) {
    html += "<div class='box'><strong>Spotify Client ID</strong>"
            "<form method='POST' action='/client-id' style='margin-top:8px;'>"
            "<input type='text' name='cid' placeholder='Client ID' required/>"
            "<button class='btn' type='submit'>Save</button></form></div>";
  } else if (spotify_.isAuthExchangePending()) {
    html += "<div class='box' style='text-align:center;color:#5ef092;font-weight:700;'>Linking Spotify…</div>"
            "<script>setTimeout(function(){location.reload();},1800);</script>";
  } else if (!spotify_.isAuthorized()) {
    html += "<a class='btn' href='/login'>Connect Spotify</a>";
  } else {
    const NowPlayingInfo& np = spotify_.nowPlaying();
    html += "<div class='box'>";
    if (np.trackName.length() > 0) {
      html += "<div style='display:flex;align-items:center;font-size:.74rem;color:#5ef092;font-weight:800;text-transform:uppercase;letter-spacing:.06em;'>";
      if (np.isPlaying) {
        html += "<span class='eq'><span></span><span></span><span></span></span>Now Playing";
      } else {
        html += "Paused";
      }
      html += "</div>";
      html += "<div style='font-size:1.08rem;font-weight:800;margin-top:6px;'>" + htmlEscape(np.trackName) + "</div>";
      if (np.artistName.length() > 0) {
        html += "<div style='color:#b8bfcc;font-size:.9rem;margin-top:2px;'>" + htmlEscape(np.artistName) + "</div>";
      }
      if (np.spotifyUrl.length() > 0) {
        html += "<a href='" + htmlEscape(np.spotifyUrl) + "' target='_blank' rel='noopener' "
                "style='display:inline-block;margin-top:10px;color:#5ef092;font-size:.84rem;font-weight:700;text-decoration:none;'>"
                "Open in Spotify &nearr;</a>";
      }
    } else {
      html += "<div style='text-align:center;padding:2px 0;'>"
              "<div style='font-weight:800;color:#5ef092;'>All set!</div>"
              "<div style='color:#b8bfcc;font-size:.88rem;margin-top:4px;'>Play something on Spotify and it'll show up on the frame.</div>"
              "</div>";
    }
    html += "</div>";
  }

  // Smooth live AJAX brightness slider
  int pct = map(display_.getBrightness(), DisplayConfig::MIN_BRIGHTNESS, DisplayConfig::MAX_BRIGHTNESS, 10, 100);
  html += "<div class='box'>"
          "<div style='display:flex;justify-content:space-between;align-items:center;font-size:.88rem;font-weight:700;'>"
          "<span>Brightness</span>"
          "<span id='bpct' style='color:#5ef092;'>" + String(pct) + "%</span></div>"
          "<input id='bslider' type='range' min='" + String(DisplayConfig::MIN_BRIGHTNESS) + "' max='" + String(DisplayConfig::MAX_BRIGHTNESS) + "' value='" + String(display_.getBrightness()) + "' "
          "oninput=\"var p=Math.round((this.value-20)*90/220+10);document.getElementById('bpct').textContent=p+'%';\" "
          "onchange=\"fetch('/brightness',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'val='+this.value});\"/>"
          "</div>";

  html += "<details><summary>Settings</summary>";
  if (spotify_.isAuthorized()) {
    html += "<form method='POST' action='/logout'><button class='btn btn-sec' type='submit'>Disconnect Spotify</button></form>";
  } else if (spotify_.isClientIdConfigured()) {
    html += "<form method='POST' action='/manual-code' style='margin-top:8px;'>"
            "<input type='text' name='code' placeholder='Paste callback URL or code' required/>"
            "<button class='btn btn-sec' type='submit'>Link with Code</button></form>";
  }
  html += "<form method='POST' action='/reset-wifi' onsubmit=\"return confirm('Forget current Wi-Fi network?');\">"
          "<button class='btn btn-danger' type='submit'>Change Wi-Fi</button></form>"
          "</details>";

  // Official Spotify Design Guidelines Attribution
  html += "<div class='attr' style='margin-top:16px;padding-top:12px;'>"
          "<svg width='16' height='16' viewBox='0 0 168 168' fill='#1ED760' aria-hidden='true'>"
          "<path d='M83.996.277C37.747.277.253 37.77.253 84.019c0 46.251 37.494 83.741 83.743 83.741 46.254 0 83.744-37.49 83.744-83.741 0-46.246-37.49-83.738-83.745-83.738l.001-.004zm38.404 120.78a5.217 5.217 0 01-7.18 1.73c-19.662-12.01-44.414-14.73-73.564-8.07a5.222 5.222 0 01-6.249-3.93 5.213 5.213 0 013.926-6.25c31.9-7.291 59.263-4.15 81.337 9.34 2.46 1.51 3.24 4.72 1.73 7.18zm10.25-22.805c-1.89 3.075-5.91 4.045-8.98 2.155-22.51-13.839-56.823-17.846-83.448-9.764-3.453 1.043-7.1-.903-8.148-4.35a6.538 6.538 0 014.354-8.143c30.413-9.228 68.222-4.758 94.072 11.127 3.07 1.89 4.04 5.91 2.15 8.976v-.001zm.88-23.744c-26.99-16.031-71.52-17.505-97.289-9.684-4.138 1.255-8.514-1.081-9.768-5.219a7.835 7.835 0 015.221-9.771c29.581-8.98 78.756-7.245 109.83 11.202a7.823 7.823 0 012.74 10.733c-2.2 3.722-7.02 4.949-10.73 2.739z'/>"
          "</svg>"
          "<span>Spotify</span>"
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

  if (spotify_.queueAuthExchange(code, state, true, err)) {
    if (!spotify_.isAuthorized()) {
      authQueuedAtMs_ = millis();
      display_.showStatusMessage("YAY!", "Linking", "Spotify...", 0x1DB9);
    }
  } else if (!spotify_.isAuthorized()) {
    display_.showQrSetupScreen(localLoginUrl(), localIpString(), false);
  }

  server_.sendHeader("Cache-Control", "no-store");
  server_.sendHeader("Connection", "close");
  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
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
  if (!input.isEmpty() && spotify_.queueAuthExchange(input, "", false, err)) {
    if (!spotify_.isAuthorized()) {
      authQueuedAtMs_ = millis();
      display_.showStatusMessage("YAY!", "Linking", "Spotify...", 0x1DB9);
    }
  }
  server_.sendHeader("Cache-Control", "no-store");
  server_.sendHeader("Connection", "close");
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

  server_.send(200, "application/json", "{\"ok\":true}");
}

void PortalServer::handleResume() {
  spotify_.resumeHaltedPolling();
  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
}

void PortalServer::handleLogout() {
  spotify_.clearAuth();
  display_.clearCoverCache();
  display_.showQrSetupScreen(localLoginUrl(), localIpString(), false);

  server_.sendHeader("Location", "/");
  server_.send(302, "text/plain", "");
}

void PortalServer::handleResetWifi() {
  server_.send(200, "text/plain", "Resetting Wi-Fi and reopening SpotifyMatrix-Setup hotspot...");
  delay(400);
  wipeWifiAndReboot();
}
