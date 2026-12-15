# Spotify 64x64 Album Art Matrix (Adafruit MatrixPortal S3)

Custom ESP32-S3 firmware for driving a **64x64 HUB75 RGB LED matrix** with an **Adafruit MatrixPortal S3**, built as plug-and-play gifts for multiple Spotify users using **one shared firmware image**.

## Features
- **Zero Backend / No Client Secret:** Uses OAuth 2.0 **Authorization Code with PKCE (`S256`)** directly on the ESP32-S3.
- **Gift-Ready Captive Wi-Fi Portal:** Starts a `SpotifyMatrix-Setup` Wi-Fi hotspot on first boot at any home.
- **On-Matrix Scannable QR Code:** Displays a glare-tuned 29x29 QR code on the 64x64 LEDs so each recipient links their own Spotify account from their phone in seconds.
- **Spotify Personal Tier Compliant:**
  - Uses only `GET /v1/me/player/currently-playing` with least-privilege scope `user-read-currently-playing`.
  - Quota-smart adaptive polling (`3s` near track end, `8s` playing, `15s` paused, `45s` asleep).
  - Halts automatically on `429 QUOTA_EXCEEDED` and respects `Retry-After` on standard burst `429`s.
  - Handles PKCE `refresh_token` rotation and automatic QR re-auth after 6-month expiration (`invalid_grant`).
  - Displays official Spotify attribution on the local companion web page (`http://<matrix-ip>/`).
- **Physical Edge Button Controls:**
  - **UP (`GPIO 6`) / DOWN (`GPIO 7`):** Live LED brightness adjustment with on-screen bar (saved to NVS flash), or toggle QR/IP text during setup.
  - **Hold UP + DOWN for 5s on boot:** Full factory reset (clears saved Wi-Fi & Spotify session).

---

## Builder Checklist (Flashing Both Gifts)

### 1. Spotify Developer Dashboard (`Personal` Tier)
1. Open [Spotify Developer Dashboard](https://developer.spotify.com/dashboard) (logged into your Spotify **Premium** owner account).
2. Create an app (Web API) and add this exact **Redirect URI** under **Settings → Redirect URIs**:
   ```text
   https://vivicodercool.github.io/spotify-matrix/callback.html
   ```
3. Under **Settings → User Management**, add your **sister's** and **brother's** full names and Spotify account emails (Personal tier supports up to 5 allowlisted users; recipients do *not* need Spotify Premium).
4. Copy your **Client ID** into `include/secrets.h` (git-ignored):
   ```cpp
   #define SPOTIFY_CLIENT_ID "paste_your_client_id_here"
   #define SPOTIFY_REDIRECT_URI "https://vivicodercool.github.io/spotify-matrix/callback.html"
   ```

### 2. Hardware Check (64x64 Address `E` Line)
- 64x64 HUB75 panels use 5 row-address pins (`A, B, C, D, E`).
- Check the **Address E** jumper pads on the back of each MatrixPortal S3: most 64x64 panels use **Pin 8** (some third-party panels use **Pin 16**). On boot, the splash screen lights 4 green corner squares—if all 4 corners appear cleanly, your `E` jumper is set properly.

### 3. Build & Flash Both MatrixPortal S3 Boards
Plug in Board #1 via USB-C and run:
```bash
pio run --target upload
```
Unplug Board #1, plug in Board #2, and run the exact same command:
```bash
pio run --target upload
```
*(If a fresh MatrixPortal S3 doesn't auto-enter bootloader mode, hold **BOOT**, tap **RESET**, release **BOOT**, then run `pio run --target upload`.)*

---

## Gift Card Instructions (What to Include in the Box!)

1. **Plug in** the power supply. The screen will say **`WIFI SETUP — Join WiFi: SpotifyMatrix`**.
2. On your phone, join the **`SpotifyMatrix-Setup`** Wi-Fi network and select your home Wi-Fi.
3. Once connected, a **QR code** appears on the LED panel—scan it with your phone camera and tap **Connect with Spotify**!
4. Press the **UP / DOWN** buttons on the left edge anytime to adjust brightness. When you pause music for 3 minutes, the display automatically goes to sleep and wakes up the moment you press Play.
