#pragma once

// Copy this file to include/secrets.h and fill in your Spotify App Client ID.
// Because this firmware uses OAuth 2.0 Authorization Code with PKCE (S256),
// NO Client Secret is needed or stored anywhere!

// 1. Your Spotify App Client ID from https://developer.spotify.com/dashboard
#define SPOTIFY_CLIENT_ID "YOUR_SPOTIFY_CLIENT_ID_HERE"

// 2. Exact HTTPS Redirect URI registered in your Spotify App Settings -> Redirect URIs
#define SPOTIFY_REDIRECT_URI "https://vivicodercool.github.io/spotify-matrix/callback.html"
