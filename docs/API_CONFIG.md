# GET /api/config

Returns the full device configuration. Passwords are redacted as `"***"`.

## Request

```
GET /api/config
```

No body required.

## Response

```json
{
  "deviceId": "Gate-Start-a1b2c3d4e5f6",
  "deviceLabel": "Gate Start",
  "gateNumber": 1,
  "retentionDays": 0,
  "role": "start",
  "apPassword": "***",
  "staSsid": "MyNetwork",
  "staPassword": "***",
  "startThreshold": 2.0,
  "finishThreshold": 2.0,
  "line2Threshold": 2.0,
  "triggerDelta": 0.30,
  "countdownSeconds": 10,
  "wifiChannel": 6,
  "peerMac": "0C:4E:A0:66:A4:14"
}
```

## Field Descriptions

| Field | Type | Description |
|-------|------|-------------|
| `deviceId` | string | `Gate-<#>-<mac>` — derived from `gateNumber` + eFuse MAC, read-only. Also the AP SSID |
| `deviceLabel` | string | Derived from `gateNumber` (`Gate Start` / `Gate Finish` / `Gate <n>`) |
| `gateNumber` | number | 1–254. **Source of truth**: role, deviceId, and label are all derived from it (1 = start, 12 = finish, else intermediate) |
| `role` | string | `start`, `finish`, or `intermediate` (derived, read-only) |
| `apPassword` | string | Always returned as `***` |
| `staSsid` | string | Station network SSID to join (empty = don't connect) |
| `staPassword` | string | Always returned as `***` |
| `startThreshold` / `line2Threshold` / `finishThreshold` | number | Legacy absolute thresholds kept for old backups/test clients; not used by the current trigger logic |
| `triggerDelta` | number | Legacy pressure sensor setting retained for backup compatibility |
| `countdownSeconds` | number | Start Gate countdown in seconds (3–30) |
| `retentionDays` | number | Archive retention in days (0–3650) |
| `wifiChannel` | number | Wi-Fi/ESP-Now channel (1–13) |
| `peerMac` | string | Peer gate MAC (`AA:BB:CC:DD:EE:FF`, empty = auto-discover) |

Note: the AP SSID is not in this payload because it is not independently configurable — it always equals `deviceId` (see `GET /api/status`).

## Security Note

HTTP responses mask both Wi-Fi passwords. To update them, use `PUT /api/config/wifi`. The portal skips masked passwords when restoring a backup.

## Serial Equivalent

```
> api config
```

The directly connected USB console includes the saved passwords for a local backup. Keep that backup private.

## Example

```sh
curl http://192.168.4.1/api/config | jq .
```

## Storage settings

Use `PUT /api/config/storage` on the Start Gate to save `retentionDays`. A value of 0 disables age-based cleanup. The Start Gate sends its policy over ESP-NOW on save and during periodic discovery. Read `GET /api/config/storage` to check the interval, clock readiness, whether the Start Gate manages it, and whether it has synced for this boot. Peers return HTTP 403 for writes.
