# Update firmware across the gates

The Start Gate accepts one signed firmware package from the browser and boots it first. After confirming the boot, it keeps the signed metadata in NVS and distributes the running image. ESP-NOW carries discovery, update instructions, and checksum reports. Wi-Fi-paired peers download the image over the Start Gate’s local hotspot. Unpaired peers use ESP-NOW chunks.

## One-time USB migration

The old 4 MB layout has one app slot. The current layout has two 1.375 MiB app slots and 1.125 MiB for LittleFS. Export any session files you want to keep and download a configuration backup from each gate before migrating. The web backup masks Wi-Fi passwords. Use USB `api config` for a private backup that includes passwords. The migration preserves settings and riders in NVS and relocates LittleFS.

For each gate, connect one USB data cable, check the port with `make devices`, and run:

```sh
make migrate-ota PORT=/dev/ttyACM0
```

Use the actual port shown for that gate. The migration will erase the new filesystem region if the flash still has an older partition table. Ordinary USB uploads check the installed partition table and stop before changing a legacy layout.

## Sign packages and trust the key

Generate a signing key once and keep it outside the repository. The **private** key stays on the signing computer.

```sh
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out ~/mtb-gate-ota-key.pem
chmod 600 ~/mtb-gate-ota-key.pem
make build
node scripts/package-ota.mjs ~/mtb-gate-ota-key.pem
```

The tool produces `firmware/.pio/build/gate/firmware.mtb` and prints an `ota trust …` command containing only the public key. Open each migrated gate's USB serial console at 115200 baud and paste that command once. Each gate verifies the package signature and the firmware digest before it can activate the image. Firmware installation has no dependency on an internet service.

## Prepare the gates for transfer

Put the gates on the same radio channel and within ESP-NOW range. Install this firmware on both ends before pairing them for Wi-Fi. The Start Gate’s hotspot provides the local network for peer downloads and browser access at the course.

### Pair a peer for Wi-Fi once

1. Set a password on the Start Gate’s hotspot and confirm the peer is visible under **Configuration → Firmware**. Its configured ESP-NOW peer MAC should point to the Start Gate.
2. Over USB on the Start Gate, run `ota pair 12` for the Finish Gate, or substitute the registered peer’s gate number. Copy the generated `ota join …` command privately. It contains the hotspot password and that gate’s unique key.
3. Paste the command into the selected peer’s USB serial console. The peer verifies the profile’s gate number and MAC, stores it in NVS, and joins the Start Gate’s hotspot automatically.
4. Connect your phone or computer to the Start Gate’s hotspot. The header lists the Start flag, then registered intermediate gates by number, and the Finish gate. Each paired gate has a console link. The Firmware table also shows its address.

Paired gates use their gate number as the host ID in the Start Gate’s subnet. On the default `192.168.4.0/24` hotspot, Start is `192.168.4.1` and Finish is `192.168.4.12`. DHCP for phones and computers starts at host 16. A paired peer still has its own fallback hotspot at `192.168.5.<gate-number>` for direct access. A peer with older firmware may briefly show a DHCP address until its update finishes.

The hotspot password admits devices to the network. A paired gate also proves possession of its individual key with a short-lived, single-use challenge before the Start Gate serves firmware. Each gate still verifies the signing key and the SHA-256 of the image. Running `ota pair` again rotates that peer’s key. Use `ota forget <gate-number>` on Start to revoke its firmware access, or `ota leave` on the peer to remove its Wi-Fi profile and restore its original standalone hotspot address. If the Start Gate’s hotspot password changes, pair the peers again.

After a peer has appeared in **Configuration → Firmware** on the Start Gate, it is registered for subsequent campaigns, including when it is offline. Check that the list includes every gate you intend to update. Power on unregistered gates and let them discover the Start Gate before uploading. To remove a retired peer, use `ota forget <gate-number>` on the idle Start Gate’s USB console. Update the configured timing peer as well if you retired the Finish Gate. Keep gates on the same ESP-NOW channel so they can report progress. Configure a protected management network for updates.

## Run an update

1. Build the unified firmware and run the signing tool with the same private key.
2. In **Configuration → Firmware**, select the **Start Gate** row to open the file picker. Choose the signed `.mtb` package and confirm to install it on the Start Gate only. Wait for it to reboot and verify the build. Finish any active run before updating.
3. Select a peer gate’s row and confirm **Update all gates**. The Start Gate checks the SHA-256 of its running app against the saved signed package, then sends those exact bytes to every registered peer. Paired peers use Wi-Fi and unpaired peers use ESP-NOW. Each peer verifies the package, reboots in turn, and reports its matching running checksum before it is marked updated.
4. If a gate goes offline, restore its power or network, then choose **Retry update**. The saved firmware survives a restart. **Pause update** lets you finish the rollout later.
5. If a new application fails the boot checks, the gate attempts to roll back. After a successful boot, each gate erases its previous firmware slot. The Start Gate first saves the verified package metadata so it can continue serving the running build to its peers.

The Firmware table shows each gate's **Running firmware**, **Proposed firmware**, and status. While the Start Gate installs a new build, only its row has a proposed version. After it verifies the image, peer rows show the saved build available for their rollout. Offline gates show their last reported running build when available.

Progress spans the full row that started the action, with the percentage inside the bar. The Start Gate row tracks the upload and reboot. The selected peer row tracks transfer and verification across all registered gates. The page shows completion or error details when the action ends.

A firmware update preserves the dual-slot layout, filesystem, and NVS. Back up before changing the partition layout or factory resetting a gate.

The build backports Espressif's multipart boundary limit to its pinned Arduino WebServer so requests are checked before the upload callback runs. [Espressif multipart advisory](https://github.com/espressif/arduino-esp32/security/advisories/GHSA-8cmm-3887-r32j)

After a USB flash, upload the signed package for that exact image once to make it available for distribution. The Start Gate saves its metadata without a reboot when the signed checksum already matches its running image.

If the Start Gate still uses a peer-first updater, install the current release on the Start Gate over USB first. Then select its row to upload the signed package for the running release and select a peer row to bring the other gates forward.
