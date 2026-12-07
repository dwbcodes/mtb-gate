# MTB Gate REST API

## Overview

Every gate serves this REST API for configuration, status monitoring, rider management, run results, and peer diagnostics. Most endpoints return JSON. Firmware packages, archives, and file previews use the formats listed below. Core operations are mirrored as serial console commands for offline/debug use.

## Base URL

```
http://192.168.4.<gateNumber>/api
```

Each gate hosts its own Wi-Fi access point. The SSID always equals the device ID (`Gate-<#>-<mac>`, e.g. `Gate-Start-a1b2c3d4e5f6`); the default password is `changeme123`. The standalone AP uses `192.168.4.<gateNumber>`. Paired peers use their gate number as the host ID on the Start Gate subnet and keep a fallback AP at `192.168.5.<gateNumber>`. The API is also available at the gate’s station IP.

## Authentication

The API accepts requests to the gate's direct IPv4 address. Browser requests must use the gate's own origin. Use a trusted local network since direct HTTP clients on that network can use the API.

## Content-Type

Send JSON for configuration and data writes that take a body. Firmware uploads use `multipart/form-data`. Firmware downloads, file previews, and session downloads use their respective binary or text formats.

## Response Envelope

Responses are direct JSON (no wrapper). Errors include an `error` field:

```json
{ "error": "wifiChannel must be 1-13" }
```

## Status Codes

- **200**: Success
- **400**: Bad request (validation error)
- **403**: Request rejected by the gate's address or origin check, or configuration is controlled by the Start Gate
- **404**: Not found
- **405**: Method not allowed
- **409**: Conflict (e.g. start-gate-only command, no active run)
- **503**: Hardware unavailable (e.g. NFC reader not detected)

## Endpoints

### Status & Configuration

| Method | Path | Purpose |
|--------|------|---------|
| `GET` | `/api/status` | Device status, network + ESP-Now state, live run queue ([details](API_STATUS.md)) |
| `GET` | `/api/config` | Full configuration, passwords redacted ([details](API_CONFIG.md)) |
| `PUT` | `/api/config/wifi` | AP password, station credentials, Wi-Fi channel ([details](API_WIFI.md)) |
| `PUT` | `/api/config/mac` | Gate number and peer MAC; reboots the device ([details](API_MAC.md)) |
| `GET / PUT` | `/api/config/storage` | Read retention on any gate or set it on the Start Gate (0–3650, 0 disables age-based cleanup) |
| `PUT` | `/api/config/time` | Countdown and legacy timing fields ([details](API_TIME.md)) |
| `POST` | `/api/reboot` | Reboot the device |
| `POST` | `/api/factory-reset` | Clear settings, firmware trust and pairing, riders, and session files, then reboot |

### Riders

| Method | Path | Purpose |
|--------|------|---------|
| `GET` | `/api/riders` | List registered riders ([details](API_RIDERS.md)) |
| `POST` | `/api/riders` | Register/update a rider (upsert by `tagId`) |
| `DELETE` | `/api/riders` | Remove a rider (`?tagId=` or JSON body) or clear the roster with `{"all":true}` |

### Runs & Results

| Method | Path | Purpose |
|--------|------|---------|
| `GET` | `/api/results?limit=N` | Merged live-queue + persisted runs, newest first (`live` flag per entry) |
| `POST` | `/api/results` | Start a run for a rider (`{"tagId":"..."}`); start gate only |
| `POST` | `/api/results/stop` | Cancel the active run |
| `DELETE` | `/api/results` | Delete a live or persisted run by `{"runId":"..."}` or clear runs with `{"all":true}` |
| `GET` | `/api/runs?limit=N` | Persisted run summaries (newest first, max 50) |
| `GET` | `/api/events?limit=N` | Recent events from the current session, oldest first within the returned entries (max 50) |

### Optical Sensor Diagnostics

On the serial console, `sensor` reports whether the GPIO4 beam input is clear (HIGH) or blocked (LOW).

### Peer (ESP-Now) Tools

Most of these are start-gate only (409 otherwise).

| Method | Path | Purpose |
|--------|------|---------|
| `POST` | `/api/ping` | No-op connectivity check (returns `{"ok":true,"sent":false}`) |
| `POST` | `/api/peer/ping` | Broadcast an ESP-Now discovery ping |
| `POST` | `/api/peer/test` | Sync request + full link report (RTT, reachability, clock state) |
| `POST` | `/api/peer/sync` | Request clock sync with the peer |
| `POST` | `/api/peer/clock` | Request clock sync, return last known sync data |
| `GET` | `/api/peer/clock` | Read clock-sync state without triggering a sync |
| `POST` | `/api/peer/riders/sync` | Re-broadcast the rider roster to peers |

On the Start Gate, `/api/peer/clock` reports `peerClockSynced: true` once the configured peer acknowledges applying an offset within 25 ms of the Start Gate clock. The acknowledgement must be less than 60 seconds old. `peerClockOffset` is the peer's acknowledged offset in milliseconds, or `0` when there is no current confirmation. `/api/peer/test` reports the same state as `clockSynced` and `clockOffsetMs`.

### Firmware Updates

| Method | Path | Purpose |
|---|---|---|
| `GET` | `/api/firmware/status` | Running build ID, update readiness, target build, and registered gate status |
| `POST` | `/api/firmware/update` | Upload a signed `.mtb` as multipart field `package` and update the Start Gate |
| `POST` | `/api/firmware/deploy` | Verify the saved SHA-256 and start Wi-Fi or ESP-NOW updates for registered gates |
| `GET` | `/api/firmware/wifi/challenge?job=<id>&gate=<n>` | Issue a short-lived nonce to the paired gate assigned to download |
| `GET` | `/api/firmware/wifi/package?job=<id>&gate=<n>` | Return the verified package after a valid single-use HMAC in `X-MTB-Proof` |
| `POST` | `/api/firmware/retry` | Resume distribution from verified running firmware |
| `POST` | `/api/firmware/pause` | Pause peer staging and activation |

Firmware updates require the dual-slot layout and a signing public key provisioned over USB. Upload returns HTTP 202 for an image queued to boot or HTTP 200 if the exact image is already running and its signed metadata was saved. The status endpoint reports the installed build, the proposed build for each gate when available, and whether deployment can start. **Peer Commands → Get Firmware** reads this endpoint and shows the latest reports already received over ESP-NOW.

### Storage & Files

| Method | Path | Purpose |
|--------|------|---------|
| `GET` | `/api/storage` | LittleFS usage and current session number |
| `POST` | `/api/storage/prune` | Prune old sessions (keeps latest 5) |
| `GET` | `/api/sessions` | List recorded sessions with manifests and sync status |
| `GET` | `/api/sessions/file?num=N&file=<name>` | Fetch a session file (`events.jsonl`, `runs.jsonl`, `manifest.json`, `sync.json`) |
| `GET` | `/api/files?path=/` | Browse the device filesystem |
| `GET` | `/api/files/view?path=<p>` | View a file (truncated at 24 KB) |
| `GET` | `/api/files/download?path=<p>` | Download the complete file |
| `DELETE` | `/api/files?path=<p>` | Delete an archived session file or its entire folder |
| `PUT` | `/api/storage/clock` | Set the gate clock from `{"unixTime": <seconds>}` when the clock is unset |

File listings include `deletable` and, when known, `modifiedAt` as a Unix timestamp in seconds. File deletion protects the live session and rider roster. Archive cleanup runs while idle and uses the newest file date in each archive. Storage write endpoints accept same-origin browser requests and direct API clients.

### NFC & I2C Diagnostics

| Method | Path | Purpose |
|--------|------|---------|
| `POST` | `/api/nfc/listen` | Open a 15 s NFC listen window (rider registration flow) |
| `GET` | `/api/nfc/tag` | Poll for the tag scanned during the listen window |
| `GET` | `/api/nfc/diagnostics` | NFC reader init state and wiring hints |
| `GET` | `/api/i2c/scan` | Scan the I2C bus for devices |

## Serial Mirror Commands

Type these on the serial monitor (115200 baud):

```
api status | api config | api riders | api runs | api storage | api ping
api config/wifi <json> | api config/time <json> | api config/mac <json>
api riders/add <json>  | api riders/delete <json>
status | wifi | sensor | reboot | scan=<tagId> | role=start | role=finish
```

`scan=<tagId>` simulates an NFC scan (starts a run for a registered rider).

## Examples

```sh
# Device status
curl http://192.168.4.1/api/status | jq .

# Register a rider
curl -X POST http://192.168.4.1/api/riders \
  -H 'Content-Type: application/json' \
  -d '{"tagId":"04AB12CD","displayName":"Dave Wilson"}'

# Start a run for that rider
curl -X POST http://192.168.4.1/api/results \
  -H 'Content-Type: application/json' \
  -d '{"tagId":"04AB12CD"}'

# Recent results
curl 'http://192.168.4.1/api/results?limit=10' | jq .

# Check the ESP-Now link
curl -X POST http://192.168.4.1/api/peer/test | jq .
```

---

Detailed per-endpoint docs: [API_STATUS.md](API_STATUS.md) · [API_CONFIG.md](API_CONFIG.md) · [API_WIFI.md](API_WIFI.md) · [API_MAC.md](API_MAC.md) · [API_TIME.md](API_TIME.md) · [API_RIDERS.md](API_RIDERS.md) · [CURL_EXAMPLES.md](CURL_EXAMPLES.md)
