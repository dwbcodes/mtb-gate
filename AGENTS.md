# AGENTS.md

This file provides guidance to Claude Code (claude.ai/code) and other AI agents when working with code in this repository. It is imported by `CLAUDE.md`, so its content is always in agent context — treat it as the canonical statement of how the system works. When a code change invalidates anything here, update this file in the same change.

## Required Context — Ground Truths

These facts are frequently gotten wrong by stale docs and training priors. Trust these (and the code) over any other document:

- **Unified firmware, runtime configuration.** One PlatformIO environment (`gate`) is flashed identically to every device. There are NO `make build-start`/`build-finish` targets and no compile-time role or peer MAC. Role is derived from the **gate number** (1 = start, 12 = finish, anything else = intermediate), set via the web UI / `PUT /api/config/mac`, persisted to NVS; changing it reboots the device.
- **Identity**: deviceId = `Gate-<#>-<mac>` from gate number + eFuse MAC (gate 1 renders as `Gate-Start-<mac>`, gate 12 as `Gate-Finish-<mac>`). The AP SSID **always equals deviceId** (never `MTBGate-*`) and the AP IP is `192.168.4.<gateNumber>`. Default AP password: `changeme123`.
- **Pins (ESP32-C3 DevKit M1)**: QS18VN6LP beam input = **GPIO4** through a 3.3 V interface, buzzer (LEDC PWM) = **GPIO5**, and PN532 NFC I2C = **SDA GPIO8 / SCL GPIO10** (IRQ 6 and RESET 7 are unused by the polling driver). GPIO11 is VDD_SPI and must stay reserved.
- **Trigger logic**: GPIO4 falls when the beam is blocked. An interrupt captures the event timestamp. The beam must be clear for at least 3 ms between events.
- **Serial console** mirrors the API: `api status | api config | api config/wifi <json> | api config/mac <json> | api config/time <json> | api riders | api riders/add <json> | api riders/delete <json> | api runs | api storage | api ping`, plus `status | wifi | sensor | reboot | scan=<tagId>`. The `sensor` command reports the current beam state.
- **NFC**: the start gate polls the reader while idle. If the PN532 is absent, setup releases the I2C bus.

## Documentation Map

**All documentation lives in `docs/`** — do not create new top-level `*.md` files (the only root docs are `README.md`, `AGENTS.md`, and `CLAUDE.md`). When behavior changes, update the matching doc in the same change.

- `docs/README.md` — documentation index
- `docs/API.md` — REST API reference with the complete route table; per-endpoint detail in `docs/API_*.md`; `docs/CURL_EXAMPLES.md` for recipes
- `docs/openapi.yaml` — OpenAPI spec. `docs/openapi.json` is **generated from it**; edit the YAML, then regenerate: `python3 -c "import yaml, json; json.dump(yaml.safe_load(open('docs/openapi.yaml')), open('docs/openapi.json','w'), indent=2)"`
- `docs/FIRMWARE_UPDATE.md` — OTA layout migration, signing, peer networking, and update rollout
- The Start Gate owns archive retention and sends it over ESP-NOW. Each peer applies it locally after receiving the policy. OTA erases the previous app slot after a healthy boot and, on the Start Gate, after saving the verified package metadata.
- `docs/USER_GUIDE.md` — end-user guide rendered on the device UI's Monitor → User Guide page; `docs/RIDER_REGISTRATION.md`, `docs/NFC_TROUBLESHOOTING.md`, `docs/BUZZER.md` — user/hardware guides; `docs/parts/` — datasheets
- **Embedded docs**: `docs/API*.md`, `docs/CURL_EXAMPLES.md`, `docs/USER_GUIDE.md`, and `docs/openapi.json` are gzipped into the firmware image by `scripts/embed-device-ui.mjs` (run automatically by `make build`/`make upload`) and served by the gate under `/docs/...` — keep them lean; a doc edit only reaches devices after re-embed + flash
- `tests/device-ui-static.test.ts` asserts which doc paths the device UI links to — update it if embedded doc filenames change

## Project Overview

MTB Gate is a monorepo for an MTB standing-start timing system with:
- A minimum of two ESP32 gates (start and finish) that communicate via **ESP-Now** for low-latency direct device-to-device messaging
  - Currently testing with ESP32-C3 DevKit M1; will switch to ESP32 WROOM when available
- NFC rider identification via NFC module
- Local device dashboard on start gate

The project unifies firmware across both gates. Role and peer MAC are configured at runtime via the device web UI and stored in NVS. Each device runs its own Wi-Fi AP for configuration and can connect to a station network; ESP-Now operates independently of router-backed Wi-Fi networking.

### Product Intent

The system exists so a team can practice MTB standing starts cheaply and robustly:
- A rider identifies themselves at the start gate by swiping an NFC tag (or card) to the start gate.
- The start gate counts down from a user defined number (default 10) to GO via a voice prompt and a visual countdown on the start gate's display.
- The rider breaks an optical beam at the start and another at the finish gate.
- The finish gate reports the finish event back to the start gate, which displays timing metrics for the run, this needs to be transactional and reliable even if the finish gate is out of range or loses power.
- Multiple riders may have overlapping attempts, and each rider may make multiple attempts.
- Results should remain usable offline and uploaded when network access is available.

Implementation should use professional software design principles. Future cloud/backend work is expected to use AWS APIs, DynamoDB single-table design, and microservice/DDD patterns where appropriate.

### Product Setup / Initialization.

The system is designed to be easy to set up and use by non-technical users. The following steps are expected to be performed by the end user:

1. It is expected that the user will recieve the two gates pre-flashed.
2. The user will power on the gates and add the Mac address of the finish gate to the start gate via the captive portal.
3. The Start gate will be then be used as the controller for the system, and the user will be able to configure the countdown, Wi-Fi settings, and other parameters via the captive portal.  There should be no need for the user to connect to the finish gate directly, as it will be automatically detected by the start gate via ESP-Now.
4. The Finish gate should use the same network configuration as the start gate, if the start gate is not connected to an AP, then the Finish gate should connect to the start gate's AP and configure the Finish gate with the IP + 1 of the start gate's IP.  If the start gate is connected to an AP, then the Finish gate should connect to the same AP and configure itself with a static IP that is one greater than the start gate's IP.  The user should be able to connect to the Start gates AP and connect to either device.

## Workspaces

The monorepo uses npm workspaces in `/packages`, `/services`, and `/apps`:

- **packages/contracts**: TypeScript wire protocol types and domain helpers shared across device and API layers
- **packages/simulator**: CLI practice-session simulator for testing overlapping runs offline
- **services/api**: Node-based dev server for testing cloud sync endpoint; runs on port 8787 in dev
- **services/infra**: AWS CDK entrypoint scaffold (dependency-free design placeholder for the API + DynamoDB single-table stack)
- **apps/device-ui**: Captive portal static UI embedded into and served by the gate firmware (configuration, live countdown, results display)
- **apps/cloud-results**: Static cloud day-results UI (queries the `services/api` results endpoint)
- **firmware/**: PlatformIO-managed ESP32-C3 firmware; uses shared embedded code in `firmware/shared/`

## Building and Testing

### TypeScript (Node.js)

```sh
npm test                    # Run all Node tests in tests/**/*.test.ts
npm run simulate            # Run local simulator CLI
npm run api:dev             # Start local API server on :8787
```

TypeScript runs natively via Node.js with `--experimental-strip-types`, no build step.

### Firmware (C++)

```sh
make build                   # Build unified gate firmware
make upload                  # Flash every detected native Espressif USB device
make upload PORT=/dev/ttyACM0  # Flash a single device
make upload-monitor          # Flash, then open serial monitor
make monitor BAUD=115200    # Open serial monitor only
make clean                  # Remove .pio build outputs
make size                   # Print memory usage
make check                  # Run tests + firmware build (quick CI check)
```

After flashing, connect to the device's AP and visit `http://192.168.4.1/` to set the role (start/finish) and peer MAC.

**PlatformIO Core**: Repo maintains its own core in `firmware/.platformio-core/` to avoid global installation.
- **Board**: esp32-c3-devkitm-1 (currently testing with C3; will switch to esp32dev for WROOM)
- **Framework**: Arduino
- **Monitor**: 115200 baud (USB CDC on C3)
- **Build flags**: C++17, USB CDC enabled (C3 native USB)

**Firmware structure**:
- `firmware/gate/src/main.cpp`: Entry point
- `firmware/shared/include/`: Headers for shared logic (gate types, config, run queue, sensors, riders, NFC)
- `firmware/shared/src/`: Implementation (gate config, run queue, rider store, NFC reader)

### USB on Ubuntu

Connect the ESP32 directly over USB and use `make devices` or inspect `/dev/serial/by-id/`. Upload discovers native Espressif USB devices by ID. Set `PORT` for a single device or a USB-to-serial adapter. If access is denied, add your Ubuntu user to `dialout` and sign out and back in.

## Architecture

### Data Flow

1. **Device Role Assignment**: Both gates run identical firmware. Role (start/finish/intermediate) and peer MAC are set at runtime via the web UI and persisted to NVS. No per-gate build step is required.
2. **Run Management**: The start gate tracks one active run through `RunQueue`
3. **NFC Rider Identification**: Riders registered on-device via NFC tap, stored in `rider_store.h` (32-entry NVS-backed)
4. **Countdown & Timing**: The start gate times two metrics on its own clock:
   - Reaction: GO → Line 1 sensor
   - Course: start beam break → finish beam break, translated to the start gate clock
5. **ESP-Now Inter-Gate Communication**: The finish gate queues crossings in NVS and retries over ESP-Now. The start gate acknowledges a matching crossing after saving the result. Both gates must use the same firmware timing protocol. ESP-Now also carries discovery, channel adoption, clock sync, and rider-roster sync
6. **Sensor Detection**: QS18VN6LP beam interruption captured by a GPIO4 interrupt. Use the serial `sensor` command to verify beam alignment and polarity.
7. **Offline Ingest**: Runs captured locally; payloads idempotent and uploadable to AWS when network available
8. **Wi-Fi** (Configuration & Cloud Sync): Each device:
   - AP SSID always equals the deviceId (`Gate-<#>-<mac>`); not user-configurable
   - AP IP is `192.168.4.<gateNumber>` (e.g. gate 1 → 192.168.4.1, gate 12 → 192.168.4.12)
   - DHCP client hostname set to deviceId so the device is identifiable on router DHCP tables
   - Optionally joins a station network (both configured via device UI)
   - Uses Wi-Fi only for admin/configuration and cloud uploads; timing operates independently via ESP-Now

### Firmware Abstractions

- **gate_config.h/cpp**: Persistent NVS storage for AP/station password, legacy pressure sensor values, `countdownSeconds` (3–30, default 10), Wi-Fi channel, gate number, and peer MAC. Gate number is the source of truth: role, deviceId (`Gate-<#>-<mac>`), and label are derived from it on every load; AP SSID always equals deviceId
- **run_queue.h/cpp**: Fixed 8-slot queue abstraction; `updateStatus()` stamps the timestamp matching each status transition
- **rider_store.h/cpp**: Persistent NVS rider registration (32-entry max), keyed by tagId; synced start→peers via ESP-Now broadcasts
- **nfc_reader.h/cpp**: PN532 I2C reader with NACK-probe before init (fails fast without hardware) and listen-window polling
- **event_store.h/cpp**: Offline-first LittleFS persistence — per-boot session directories with `events.jsonl`/`runs.jsonl`/`manifest.json`/`sync.json`, crash-safe NVS-backed event sequence, auto-pruning at 80% full and optional age-based archive cleanup
- **gate_log.h/cpp**: Serial logging prefixed with deviceId + serial console input

### Hardware Parts

See `docs/parts/` for datasheets.

| Part | Role | Notes |
|---|---|---|
| ESP32-C3 DevKit M1 | MCU (testing) | Will switch to ESP32 WROOM when available |
| QS18VN6LP | Optical beam sensor | Polarized retroreflective sensor with a separate reflector and 10–30 V DC sensor power. See [the wiring guide](docs/parts/README.md). |
| PN532 | NFC reader | I2C on SDA=GPIO8, SCL=GPIO10. IRQ=GPIO6, RESET=GPIO7. Deferred init (2s after boot). I2C bus released if the reader is absent. |
| Buzzer | Audio feedback | GPIO5 via LEDC PWM. Countdown beeps, start tune, finish tone. |

### Cloud Sync Pattern

**Device → Cloud**: One-time HTTP POST of offline-captured runs to AWS Lambda endpoint when network available.
- Payload includes idempotent `runId` for deduplication
- No retry/broker infrastructure needed; simple REST with automatic retry on failure
- Device does not track or process data after upload

**Scope boundary**: All processing (storage, analytics, aggregation, results UI generation) happens in AWS after upload and is **out of scope for this device-side plan**.

### Device UI

- **Device UI** (`apps/device-ui/`): Captive portal static SPA served by the gate at its AP IP
  - Desktop sidebar and mobile Menu with three sections: Monitor (Results, Riders, Files, User Guide), Configuration (Network, Gate Config, Storage, Firmware, Reset) and Developer (API Docs, Peer Tools)
  - Hash-based client-side routing (`#results`, `#riders`, `#files`, `#guide`, `#config-network`, `#config-gate`, `#config-storage`, `#config-firmware`, `#config-reset`, `#docs`, `#peer-tools`)
  - **Results** (home): Recent attempts with timing metrics, peer latency on the Start Gate, Wi-Fi channel, and connected-gate details on non-start gates
  - **User Guide**: End-user setup/session guide rendered from embedded `docs/USER_GUIDE.md`
  - **Riders**: NFC registration panel (15s listen window, prompt for display name), registered riders list
  - **Network**: AP SSID (read-only, always = deviceId), AP password, station SSID/password, Wi-Fi channel
  - **Gate Config**: Gate number dropdown (1=Start, 2–11=Intermediate, 12=Finish), peer MAC and countdown
  - **Storage**: Configure age-based cleanup for dated archived sessions. The gate takes its time from NTP or the connected portal. Files supports browsing, filtering, sorting, preview, download, and archive deletion.
  - **Firmware**: The Start Gate boots the signed image before distributing it. Peers paired over USB join its hotspot using their gate number as the host ID and authenticate downloads with a per-gate key. Unpaired peers use ESP-NOW chunks. ESP-NOW coordinates all rollouts and verifies the running SHA-256 reported by peers. See `docs/FIRMWARE_UPDATE.md`.
  - **Reset**: Reboot, factory reset, clear riders, download config JSON
  - **API Docs**: Documentation links, quick API test buttons
  - **Peer Tools**: Send ESP-NOW diagnostics through the Start Gate. **Get Firmware** reads the Start Gate’s latest peer firmware reports.
  - Built via `npm run embed:device-ui` → `firmware/shared/include/device_ui.h`; `make build` and `make upload` run this automatically

### Testing

- Node tests use Node's `--test` runner with TypeScript strip-types
- Simulator (`packages/simulator/cli.ts`) generates deterministic overlapping runs for vertical-slice testing
- Firmware compiles as a single environment (`gate`); role and peer MAC are configured at runtime via the web UI

## Development Workflows

### Running a Local Vertical Slice

```sh
npm run simulate                # Generate practice runs with line2 triggers
npm run api:dev                 # Start API in another terminal
# Manual testing via curl or browser
```

### Firmware + Serial Debugging

```sh
make upload-monitor         # Flash and watch serial output
# In another terminal:
make devices                    # List serial ports
```

Serial commands (type in monitor):
- `status`: Print device identity and current config
- `wifi`: Show Wi-Fi status
- `scan=<tagId>`: Inject a tag (for testing listen mode or starting a run)
- `sensor` / `reboot`: show beam state or restart
- `api <route> [<json>]`: full serial mirror of the REST API (see Ground Truths)

### Device Configuration

After flashing:
1. Connect phone/laptop to the gate's AP (SSID = `Gate-<#>-<mac>`, default password `changeme123`)
2. Open `http://192.168.4.<gateNumber>/` (default: `http://192.168.4.1/`)
3. Use **Gate Config** to set gate number and peer MAC; **Network** to set AP password and station credentials
4. Changes persist to NVS

## Key Technical Details

- **Unified Firmware**: Single PlatformIO app flashed identically to both devices; role and peer MAC configured at runtime via web UI and persisted to NVS
- **Timing**: GO is stamped at buzzer activation. The start beam must clear within 15 seconds of scanning and break within 15 seconds of GO, or the run times out. An active run can accept a delayed finish report for up to five minutes after the start crossing.
- **ESP-Now Messaging**: Gates communicate finish events peer-to-peer; operates independently from router-backed Wi-Fi networking; peer MAC set via web UI
- **NFC Registration**: Riders stored on-device with deterministic riderId generation (`rider-<tagId>`); 32-entry max capacity
- **Idempotent Cloud Sync**: Offline runs captured with `runId`; HTTP POST to Lambda uses `runId` for deduplication on device side; cloud handles final idempotency
- **REST over MQTT**: Simple HTTP POST chosen over MQTT because: (1) one-shot, unidirectional data flow (device → cloud only), (2) no multi-subscriber pattern, (3) avoids broker infrastructure
- **TypeScript Configuration**: ES2022 target, NodeNext modules, strict mode; no emit (type-checking only)
- **Node Execution**: Uses `--experimental-strip-types` to run `.ts` files directly; no tsc build step needed

## Debugging Tips

- **Firmware build failures**: Check `make clean` first; verify PlatformIO core with `make pio-info`
- **USB device missing on Ubuntu**: Check the USB data cable and `/dev/serial/by-id/` or run `make devices`.
- **Serial monitor showing garbage**: Verify baud rate is 115200 and device is in CDC mode
- **Tests failing**: Ensure all workspaces are installed (`npm install` at root) and TypeScript strict mode is satisfied
- **Line2 not triggering in simulator**: Verify triggerLine2() calls are present in cli.ts between triggerStart() and triggerFinish()
