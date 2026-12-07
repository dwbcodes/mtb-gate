# Config Backup & Restore

The **Reset** page in the device UI has a **Backup & Restore** section. Use it to export configuration as JSON, then restore it after a factory reset or when replacing a gate with new hardware.

## What is in the backup

`GET /api/config` (the export source) returns:

| Field | Restored? | Notes |
|---|---|---|
| `gateNumber` | Yes | Determines role (1=Start, 12=Finish, 2–11=Intermediate) |
| `deviceLabel` | No | Derived from gateNumber on every boot; exported for reference only |
| `peerMac` | Yes | Start gate's peer MAC; finish gate auto-discovers so this may be empty |
| `staSsid` | Yes | Station Wi-Fi network name |
| `apPassword` | USB backup | The web export masks this field |
| `staPassword` | USB backup | The web export masks this field |
| `wifiChannel` | Yes | ESP-Now + AP channel (1–13) |
| `triggerDelta` | Yes | Legacy pressure sensor setting retained for older backups |
| `countdownSeconds` | Yes | Countdown duration before GO (3–30, default 10) |
| `retentionDays` | Yes | Automatic archive cleanup interval in days (0 disables it) |
| `deviceId` | — | Derived from gateNumber + MAC; not restored (MAC is hardware-specific) |
| `role` | — | Derived from gateNumber; not a separate field |
| `startThreshold` / `finishThreshold` / `line2Threshold` | — | Legacy fields; not in the active trigger path |

**Riders are not included.** They are stored separately in NVS. After restore, riders must be re-registered via NFC tap or re-imported via the peer sync tool on the Peer Tools page.

**Session/event data is not included.** Historical runs live on LittleFS and can be downloaded individually via the Files page before a reset.

To include passwords in a private backup, run `api config` over USB and save the JSON response. The restore screen accepts this file and older backups that contain actual passwords.

## Restore flow — same hardware, factory reset

1. On the Reset page, click **Download Config (JSON)** and save the file.
2. Click **Factory Reset** and confirm. The device reboots with default settings.
3. Reconnect to the gate AP (`Gate-<#>-<mac>`, default password `changeme123`).
4. On the Reset page, click **Restore Config (JSON)** and select the saved file. The device applies the settings and reboots.
5. Reconnect and enter any missing passwords on **Configuration → Network**. Register riders via NFC or use **Peer Tools → Sync Riders** from the Start Gate if it still has the roster.

## Restore flow — new hardware (board replacement)

When the physical board is replaced the eFuse MAC changes, so `deviceId` and the AP SSID will differ. The config backup still restores everything useful:

**Start gate replaced:**
1. Flash new board with the current firmware.
2. Connect to the new AP (SSID will reflect the new MAC).
3. On the Reset page, click **Restore Config (JSON)** and select the start gate backup. Enter any missing passwords on **Configuration → Network**.
4. Unpaired gates can discover the replacement Start Gate over ESP-NOW. For a previously paired gate, remove its old Wi-Fi pairing over USB with `ota leave`, set its Start Gate peer, and pair it with the replacement.

**Finish gate replaced:**
1. Flash new board with current firmware.
2. Connect to the new AP and restore the Finish Gate backup. Enter any missing passwords on **Configuration → Network**.
3. The start gate must be updated with the new finish gate MAC via **Gate Config → Peer MAC**, or left blank so it auto-discovers on next ping.

**Intermediate gate replaced:**
1. Flash and restore the intermediate gate backup. Enter any missing passwords on **Configuration → Network**.
2. No peer MAC changes needed (intermediate gates use broadcast pings).

## Known limitations

- **Riders must be re-registered** after factory reset. If the peer gate still has the roster, use Peer Tools → Sync Riders to push it to the restored gate.
- **Session history is not portable.** LittleFS data cannot be transferred between boards; download individual session files via the Files page before resetting if you need them.
- **`deviceId` changes on new hardware.** AP SSID, DHCP hostname, and `eventId` prefixes all change with the MAC. Existing cloud-uploaded run records are unaffected.
