# MTB Gate Change Log

## Unified OTA and gate hardening

Firmware `cd71fe8c324a0b92` was verified on the Start and Finish gates. The implementation is in commit `59e3174`.

### Timing and hardware

- Replaced pressure-tube timing with QS18VN6LP optical beams on GPIO4. An interrupt captures crossings while the GPIO5 buzzer provides countdown and finish feedback. The device records reaction and course time. Legacy voltage fields remain available for backup compatibility.
- The Finish Gate timestamps crossings on the synchronized Start Gate clock and retries queued reports over ESP-NOW. The Start Gate acknowledges a matching crossing after saving its result.
- Native Ubuntu USB workflows discover Espressif devices by stable serial ID and check the flash layout before upload.

### Firmware and gate consoles

- The Start Gate boots and verifies a signed package before making it available for a separate fleet rollout. Peers install the verified running image using paired Wi-Fi or ESP-NOW, then report the running checksum.
- The Firmware page shows each gate’s running and proposed build with progress across the selected row. Peer Tools can show the latest firmware reports.
- Paired peers use numbered IPv4 addresses on the Start Gate hotspot. The header links to Start, registered intermediate gates, and Finish. Each device erases its previous application slot after the new firmware passes its boot checks.

### Storage, reliability, and security

- The Start Gate shares its archive retention setting over ESP-NOW. Each peer applies it locally after synchronization. Files supports archive browsing, preview, download, and deletion.
- History reads use bounded buffers and cache repeated results requests. Deleting an individual run preserves the existing history if writing or renaming the replacement fails.
- Peer rider updates are validated and queued off the radio callback. A complete replacement is committed as an NVS snapshot.
- HTTP and web backups mask Wi-Fi passwords. Browser requests use the gate’s own origin, and Wi-Fi saves preserve blank password fields for unchanged networks. The build backports Espressif’s multipart boundary validation. Direct LAN clients can administer the devices over HTTP. ESP-NOW peer identity checks use MAC addresses.

### Verification

- The firmware build, all 30 repository tests, and live checks on both gates passed. Live checks covered the OTA rollout, same-origin enforcement, password masking, ESP-NOW rider sync, and shared retention.
- Median warm results requests on the test hotspot dropped from 331 ms to 43 ms on Start and from 308 ms to 19 ms on Finish.
