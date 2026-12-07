# MTB Gate

MTB Gate is a monorepo for an MTB standing-start timing system: two or more ESP32 gates (start and finish) communicating over ESP-Now, NFC rider identification, and offline-first attempt capture. A separate simulator, development API, and cloud results UI support cloud integration work.

A rider taps an NFC tag at the start gate, hears a buzzer countdown, and breaks optical beams at the start and finish lines. The start gate displays reaction time from GO to the start beam and course time from the start beam to the finish beam.

**Full architecture, build commands, and agent instructions live in [AGENTS.md](AGENTS.md). All other documentation lives in [docs/](docs/README.md).**

## Workspaces

- `firmware/` — PlatformIO ESP32-C3 firmware; a single unified `gate` binary for every device
- `packages/contracts` — shared wire contracts and domain helpers
- `packages/simulator` — local practice-session simulator for overlapping runs
- `services/api` — local dev server + Lambda-oriented handlers for cloud sync
- `services/infra` — AWS CDK entrypoint scaffold (design placeholder, no CDK deps yet)
- `apps/device-ui` — captive-portal SPA embedded into and served by the firmware
- `apps/cloud-results` — static cloud day-results UI

## Quick Start

```sh
npm install
npm test                 # Node tests (TypeScript via --experimental-strip-types)
npm run simulate         # deterministic overlapping-run simulation
npm run api:dev          # local sync API on :8787

make build               # build unified gate firmware (runs embed:device-ui first)
make upload              # flash all detected native Espressif USB devices
make upload-monitor      # flash one device, then open serial monitor
make check               # tests + firmware build
```

On native Ubuntu, install PlatformIO Core and put `pio` on your PATH. Connect the ESP32 gates by USB and run `make devices`. If access is denied, run `sudo usermod -aG dialout "$USER"`, then sign out and back in. Use `make upload PORT=/dev/ttyACM1` to flash one selected device or pass its stable path from `/dev/serial/by-id/`.

Hardware-in-the-loop tests use the detected Espressif USB devices by default. Set `MTB_GATE_SERIAL_PORTS` in `.env` to override them.

```sh
make test-device               # serial console API tests on both devices
make test-device-destructive   # opt-in multi-gate topology tests (MTB_GATE_DESTRUCTIVE=1)
```

## Firmware updates

The Start Gate can distribute one signed firmware package to all its registered peers. Existing single-slot gates require a one-time USB partition migration. See the [firmware update guide](docs/FIRMWARE_UPDATE.md) for backup, provisioning, and rollout.

## Device Setup

Both gates run **identical firmware**. Role, gate number, and peer MAC are runtime configuration (web UI or API), persisted to NVS — there is no per-role build.

1. Wire each QS18VN6LP and align its reflector. See the [sensor wiring guide](docs/parts/README.md). Flash both gates with the same firmware using `make upload` so they use the same timing protocol.
2. Join a gate's Wi-Fi AP — SSID is the device ID (`Gate-<#>-<mac>`, e.g. `Gate-Start-a1b2c3d4e5f6`), default password `changeme123`
3. Open `http://192.168.4.<gateNumber>/` (a fresh device is gate 1 → `http://192.168.4.1/`)
4. On the **Gate Config** page set the gate number (1 = start, 2–11 = intermediate, 12 = finish); the device derives its role/ID/label and reboots
5. Set the Finish Gate MAC on the Start Gate if discovery does not find it. Follow the firmware update guide to pair peers over USB for hotspot access and faster updates.

Timing runs over ESP-NOW without a router. Paired peers use the Start Gate hotspot for signed firmware downloads and console access. Download local session files from **Monitor → Files**. See the [change log](docs/CHANGELOG.md) for the release history.

## API-first development

All product behavior is designed API-first: anything a web page shows or changes must go through an explicit API endpoint.

- Device UI features call the firmware's `/api/...` routes; cloud UI features call the service API
- Request/response shapes that cross package, firmware, simulator, or service boundaries belong in `packages/contracts`
- A UI control is not complete until its API route, validation, response shape, and tests are in place
- Full REST API reference: [docs/API.md](docs/API.md) (also served by the gate itself under `/docs/`)
