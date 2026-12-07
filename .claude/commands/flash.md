Build the firmware and flash it to the connected gates on native Ubuntu.

1. Run `make devices` to identify the Espressif USB serial devices.
2. Run `make build` and fix any build errors before flashing.
3. Run `make upload` for all detected Espressif devices or `make upload PORT=<serial-path>` to select one.
4. After reboot, use `make monitor PORT=<serial-path>` and the `status` command to identify each gate and verify that the finish gate has discovered the start gate.
5. Report the build size, flash result, and peer status.
