SHELL := /bin/bash

ENV ?= gate
GATE_PORTS ?= $(wildcard /dev/serial/by-id/usb-Espressif_*)
ifeq ($(origin PORT),undefined)
FLASH_PORTS := $(GATE_PORTS)
PORT := $(firstword $(GATE_PORTS))
else
FLASH_PORTS := $(PORT)
endif
BAUD ?= 115200
PIO_PROJECT_DIR := firmware
PLATFORMIO_CORE_DIR ?= $(CURDIR)/firmware/.platformio-core
PIO := PLATFORMIO_CORE_DIR=$(PLATFORMIO_CORE_DIR) pio

.PHONY: help pio-info embed-ui build upload monitor upload-monitor clean size devices check test test-device test-device-destructive erase-flash migrate-ota

help:
	@echo "MTB Gate - Unified firmware (role and peer MAC configurable via web UI)"
	@echo ""
	@echo "  make build           Build unified gate firmware"
	@echo "  make upload          Flash connected Espressif USB devices, or one with PORT=..."
	@echo "  make migrate-ota     Repartition one backed-up gate for OTA (requires PORT=...)"
	@echo "  make upload-monitor  Flash, then open serial monitor"
	@echo "  make monitor         Open serial monitor on PORT=$(PORT)"
	@echo "  make erase-flash     Erase all flash, including saved configuration"
	@echo "  make clean           Remove PlatformIO build output"
	@echo "  make size            Print firmware memory usage"
	@echo "  make devices         List connected serial devices"
	@echo "  make pio-info        Show PlatformIO system info"
	@echo "  make check           Run repo tests and firmware build"
	@echo "  make test            Run Node-based tests"
	@echo "  make test-device     Run serial console API tests on configured devices"
	@echo "  make test-device-destructive Run opt-in destructive topology tests"
	@echo ""
	@echo "After flashing both devices:"
	@echo "  1. Connect to each device's AP (Gate-<#>-<mac>, password changeme123)"
	@echo "  2. Visit http://192.168.4.<gateNumber>/"
	@echo "  3. Set gate number on Gate Config page (1=Start, 12=Finish)"
	@echo "  4. Set peer MAC (or leave empty for auto-discovery)"
	@echo ""
	@echo "Usage: make build && make upload"
	@echo "       (or) make upload PORT=/dev/ttyACM0  # single device"

erase-flash:
	@test -n "$(FLASH_PORTS)" || { echo "No Espressif USB serial devices found. Connect a gate or pass PORT=..."; exit 1; }
	@set -e; for port in $(FLASH_PORTS); do \
		echo "Erasing flash on $$port..."; \
		$(PIO) run --project-dir $(PIO_PROJECT_DIR) --environment $(ENV) --target erase --upload-port "$$port"; \
	done

pio-info:
	@$(PIO) system info

embed-ui:
	@npm run embed:device-ui

build: embed-ui
	@$(PIO) run --project-dir $(PIO_PROJECT_DIR) --environment $(ENV)

migrate-ota:
	@test "$(origin PORT)" = "command line" && test -n "$(PORT)" || { echo "Pass PORT=<serial path> for the gate you backed up."; exit 1; }
	@MTB_GATE_MIGRATE_OTA=1 $(MAKE) upload PORT="$(PORT)"

upload: embed-ui
	@test -n "$(FLASH_PORTS)" || { echo "No Espressif USB serial devices found. Connect a gate or pass PORT=..."; exit 1; }
	@set -e; for port in $(FLASH_PORTS); do \
		echo "Uploading to $$port..."; \
		$(PIO) run --project-dir $(PIO_PROJECT_DIR) --environment $(ENV) --target upload --upload-port "$$port"; \
	done

monitor:
	@test -n "$(PORT)" || { echo "No Espressif USB serial device found. Connect a gate or pass PORT=..."; exit 1; }
	@$(PIO) device monitor --project-dir $(PIO_PROJECT_DIR) --environment $(ENV) --port "$(PORT)" --baud $(BAUD)

upload-monitor: embed-ui
	@test -n "$(PORT)" || { echo "No Espressif USB serial device found. Connect a gate or pass PORT=..."; exit 1; }
	@$(PIO) run --project-dir $(PIO_PROJECT_DIR) --environment $(ENV) --target upload --upload-port "$(PORT)"
	@$(PIO) device monitor --project-dir $(PIO_PROJECT_DIR) --environment $(ENV) --port "$(PORT)" --baud $(BAUD)

clean:
	@$(PIO) run --project-dir $(PIO_PROJECT_DIR) --environment $(ENV) --target clean

size:
	@$(PIO) run --project-dir $(PIO_PROJECT_DIR) --environment $(ENV) --target size

devices:
	@$(PIO) device list

test:
	@npm test

test-device:
	@npm run test:device

test-device-destructive:
	@npm run test:device:destructive

check: test
	@$(MAKE) build
