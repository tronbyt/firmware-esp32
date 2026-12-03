# Firmware pathway testing

This document describes a repeatable process for exercising major firmware code paths: error dot, HTTP 404/400, oversize responses, config portal, WebSocket, Gen2 touch/audio, and optional WireGuard. It is tailored to how this repository branches (`main/main.c` HTTP loop, `main/gfx.c` assets, `main/ap.c` portal, `main/remote.c` HTTP client).

## Goals

- Exercise **user-visible outcomes** (display, sound, portal) and **log signatures** (`idf.py monitor`).
- Cover **mutually exclusive modes** (HTTP vs WebSocket, AP on/off, board-specific features).
- Make runs **repeatable**: erase NVS between scenarios when settings would bleed into the next case.

---

## 1. Test lab setup

| Piece | Purpose |
|--------|---------|
| **Target board(s)** | At least one build you ship (e.g. `make tidbyt-gen2`); optionally one non-Gen2 matrix board. |
| **Serial monitor** | Primary oracle for branch taken (status codes, "displaying 404", WS reconnect, etc.). |
| **Controlled image server** | Small HTTP server for `image_url` (or portal/NVS URL). Return 200 + WebP, 400/404, huge `Content-Length`, bad body, custom headers. |
| **WebSocket server** (optional) | For `ws://` / `wss://` URLs; push WebP frames + JSON control messages. |
| **WiFi you control** | SSID/password you can break on purpose; optional wrong-password AP. |
| **Phone/laptop** | Join `TRONBYT-CONFIG`, open `http://10.10.0.1`, exeyrcise captive-portal probes. |
| **NVS reset ritual** | `idf.py erase-flash` or portal factory flow if available; else flash with known `secrets.json` and document NVS keys (see [README](../README.md) Advanced Settings). |

**Record per run:** board target, firmware git SHA, `secrets.json` / NVS URL mode (HTTP vs WS), AP mode flag, and a one-line expected result.

---

## 2. Build and smoke matrix

Run once per **board profile** you care about:

1. Clean build + flash + boot with valid WiFi + valid `REMOTE_URL` / NVS URL.
2. Confirm boot animation (or skip if `skip_boot_animation` is set).
3. Confirm normal image loop (no red dot at top-left during healthy operation).

Optional extra binaries:

- `CONFIG_ENABLE_WIREGUARD=y` build + `wireguard.conf` or portal paste (see [README](../README.md)).
- Same board with a **WebSocket URL** (`ws://` or `wss://`) instead of HTTP.

---

## 3. Boot and connectivity pathways

| Scenario | How to trigger | Pass criteria |
|----------|----------------|---------------|
| **Happy STA boot** | Valid credentials in NVS/secrets | WiFi connected log; fetches start; no error dot after first good frame. |
| **Bad WiFi / timeout** | Wrong password or AP off | STA fails; if AP enabled → config WebP + portal; if AP disabled → warn logs, stall/reboot path per firmware. |
| **Boot button + AP on** | Hold boot button at power-on | Config WebP; portal up; optional wait until `/save` then reboot. |
| **Boot button + AP off** | Kconfig/NVS `ap_mode=0` + button | Logs "skipping configuration portal"; no long portal wait. |
| **Post-outage wait** | Disconnect WiFi after boot | HTTP: error dot + retries; WS: error dot while disconnected; reconnect clears dot. |
| **IPv6 preference** | NVS `prefer_ipv6=1` | Logs show IPv6 wait branch (success or timeout fallback). |

---

## 4. Config portal (AP mode)

Trigger AP via **failed STA** or **boot button** (with AP enabled).

| Step | Action | Pass criteria |
|------|--------|---------------|
| **Join AP** | Connect to device AP | SSID per firmware; DHCP works. |
| **Captive redirect** | Open arbitrary HTTP URL | Lands on portal (`/`, `generate_204`, `hotspot-detect.html`, etc.). |
| **Scan** | `GET /scan` | Returns nearby SSIDs (smoke only). |
| **Save** | `POST /save` with SSID, password, image URL, advanced fields | Configuration saved; NVS updated; STA connects after reboot if applicable. |
| **Config WebP** | While in AP / failed WiFi | On-screen `config` asset (not only boot animation loop). |
| **Portal OTA** | `POST /update` with valid firmware image | OTA completes or clear error; device boots new firmware (**use a dedicated test device**). |
| **AP shutdown timer** | STA success after portal session | AP winds down after delay (see `main/ap.c` logs). |

Reference: [WiFi config portal how-to](https://www.youtube.com/watch?v=OAWUCG-HRDs) and `http://10.10.0.1` on the config AP.

---

## 5. HTTP image loop pathways

Point NVS `image_url` at your mock server.

| Scenario | Server behavior | Display / logs |
|----------|-----------------|----------------|
| **200 + valid animated WebP** | Normal body | Image plays; `Tronbyt-Brightness` / `Tronbyt-Dwell-Secs` honored; error dot off. |
| **200 + control headers** | `Tronbyt-OTA-URL`, `Tronbyt-Image-URL`, `Tronbyt-Reboot`, `Tronbyt-Sound`, `Tronbyt-Volume` | OTA task, URL persist + reboot, sound on Gen2, volume persist—each as documented in code. |
| **404 or 400** | Matching status | Log "displaying 404"; **`error_404`** asset ~5s; error dot during failure handling. |
| **Other HTTP error** (e.g. 500) | Non-200, not 404/400 | Error dot; no full-screen 404 asset. |
| **Network down / status 0** | Unplug server or block WiFi | "No connection"; error dot; ~1s retry loop. |
| **Oversize (413 path)** | `Content-Length` or body > `CONFIG_HTTP_BUFFER_SIZE_MAX` | **`oversize`** asset; treated as 413; ~5s dwell. |
| **Corrupt / non-WebP body** | 200 with garbage | `draw_webp` fails → error dot on gfx task. |
| **TLS failure** | Bad cert on `https://` | `remote_get` failure → fetch_failed / error dot. |

### Error dot

While the error indicator is on, a **red pixel at (0, 0)** is painted on every frame (`main/display.cpp`). Confirm:

- Appears during HTTP/WS fetch failures and corrupt WebP decode.
- Clears after successful `gfx_update` or WebSocket connect.

Embedded assets used for full-screen errors: `error_404`, `oversize`, `config` (`main/gfx.c`).

---

## 6. WebSocket pathways

Firmware uses WebSocket when `image_url` starts with `ws://` or `wss://`.

| Scenario | Trigger | Pass criteria |
|----------|---------|---------------|
| **Connect + client info** | Valid `wss://` server | "WebSocket connected, sending client info"; error dot off. |
| **Image push** | Binary WebP over WS | First image can interrupt boot animation; animation runs. |
| **JSON controls** | Fields such as `brightness`, `volume`, `skip_boot_animation`, `reboot`, `ota_url` | NVS/logs match; deferred work on PSRAM WebSocket stack builds if applicable. |
| **Disconnect** | Stop server | Error dot; periodic reconnect/restart after long outage. |
| **Oversize WS frame** | Frame > buffer max | Oversize asset path (parallel to HTTP). |
| **Truncated WebP** | Partial binary | Buffer discarded; recover on next good frame. |

---

## 7. Gen2-only pathways

Skip this section if the build is not `CONFIG_BOARD_TIDBYT_GEN2`.

| Scenario | Trigger | Pass criteria |
|----------|---------|---------------|
| **Startup sound** | Cold boot, `start_sound=1` | Jingle once. |
| **Touch tap** | Tap pad | Behavior per `handle_touch_event` in `main/main.c`. |
| **Touch hold** | ~2s hold | Hold action (brightness/power per implementation). |
| **Touch beep** | `touch_beep=1` | Audible feedback on tap/hold. |
| **Touch disabled** | `dis_touch=1` | No touch handling. |
| **HTTP sound header** | `Tronbyt-Sound` with 200 WebP | Sound plays when frame displays. |
| **Brightness while display off** | Hold-to-dim path | Brightness header updates saved value without turning panel on. |

---

## 8. WireGuard (optional build)

Only when built with `CONFIG_ENABLE_WIREGUARD=y`.

| Mode | Setup | Pass criteria |
|------|--------|---------------|
| **off** | Portal/Kconfig | No tunnel; direct fetch only. |
| **auto** | Server only reachable via tunnel | Tunnel up when direct reachability fails; images still fetch. |
| **always** | Any network | Tunnel always up; routing limited to WG subnet (see README). |
| **Portal paste** | `.conf` in config portal | Persists; survives reboot. |

---

## 9. Recommended run workflow

1. **Pin version** — Flash candidate firmware; note git SHA and board target.
2. **Baseline** — Happy path HTTP (or WS) for 5–10 minutes (stable fetch, no leaks in logs).
3. **Failure suite** — In order: 404 → 500 → oversize → corrupt WebP → WiFi flap (confirm dot + asset rules each time).
4. **Portal suite** — Fresh NVS or erase flash; wrong WiFi → portal save → good WiFi → confirm AP tears down.
5. **Regression** — After portal/OTA, one more happy fetch.
6. **Archive logs** — Save serial capture per scenario.

### Mock server endpoints (suggested)

Implement incrementally on a machine on the same LAN:

| Endpoint | Behavior |
|----------|----------|
| `GET /ok` | Valid WebP; optional `Tronbyt-*` headers |
| `GET /404`, `GET /400` | Matching HTTP status |
| `GET /500` | Server error |
| `GET /huge` | `Content-Length` above `CONFIG_HTTP_BUFFER_SIZE_MAX` |
| `GET /garbage` | 200 with non-WebP body |
| WebSocket | Mirror image push + JSON control messages |

---

## 10. Automation vs manual

| Automatable today | Manual / hardware-in-the-loop |
|-------------------|-------------------------------|
| Host test: `python3 test/run_dns_wrapper_test.py` | Pixel checks (404, oversize, config art) |
| Build all board targets in CI | Boot button timing, touch, speaker |
| LAN mock HTTP/WS scripts | Portal OTA (brick risk—dedicated test device) |
| Script serial monitor for expected log substrings | WireGuard on real networks |

**Possible follow-ups:** a minimal Python mock server in `test/`, and a checklist table with exact log strings to grep.

---

## 11. Priority order (limited time)

1. Happy HTTP + error dot on failure + recovery  
2. 404 / 400 full-screen asset  
3. Oversize asset  
4. Config portal save + reboot  
5. WebSocket connect/disconnect + error dot  
6. Invalid WebP → error dot on gfx  
7. Gen2 touch/sound (if you ship Gen2)  
8. WireGuard auto + OTA (last; highest risk)

---

## Quick reference: code locations

| Feature | Primary files |
|---------|----------------|
| HTTP fetch loop, 404/400, error dot | `main/main.c` |
| HTTP client, headers, oversize | `main/remote.c` |
| Assets (`error_404`, `oversize`, `config`), WebP decode errors | `main/gfx.c` |
| Error dot pixel | `main/display.cpp`, `main/gfx.h` |
| Config portal | `main/ap.c` |
| WebSocket events | `main/main.c` |
| NVS settings | `main/nvs_settings.c` |
| WireGuard | `main/wg.c` |
| Gen2 touch | `main/touch_control.c`, `main/main.c` |