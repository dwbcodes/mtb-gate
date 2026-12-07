# MTB Gate User Guide

Welcome! This guide walks you through setting up your timing gates, registering riders, and running standing-start practice sessions. No technical knowledge required.

## What You Have

- **Start Gate** — the brain of the system. Riders swipe in here, the countdown runs here, and results are shown here.
- **Finish Gate** — detects the finish crossing and reports it back to the Start Gate over ESP-NOW. Range depends on the course and radio conditions..
- **Optical sensors and reflectors** — one pair at the start line and one at the finish. Each gate detects when its beam is interrupted.
- **NFC tags or cards** — one per rider, used to identify who is riding.

Both gates run the same software. A gate's job (start or finish) is set by its **gate number**: gate 1 is the Start Gate, gate 12 is the Finish Gate.

## First-Time Setup

### Align the beams

- Mount each sensor opposite its reflector so the beam spans the timing line.
- Align the sensor and reflector with the lane clear. Keep the start beam clear until the rider launches.
- Open the USB serial console and enter `sensor` to check alignment. It should report `beam clear (HIGH)`, then `beam blocked (LOW)` when you interrupt the beam.

### Connect to the Start Gate

- Power on both gates.
- On your phone or laptop, join the Start Gate's Wi-Fi network. The network name looks like `Gate-Start-a1b2c3d4e5f6`.
- The default password is `changeme123`.
- Open a browser and go to `http://192.168.4.1/`.

The top bar shows the gate name and console links. Check **Configuration → Network** for peer connection status. On phones, tap **Menu** to open navigation. On wider screens, navigation is in the sidebar.

### Link the gates

- Go to **Configuration → Gate Config**.
- Leave **Peer MAC Address** empty — the gates find each other automatically when both are powered on.
- If auto-discovery does not kick in, type the Finish Gate's MAC address (printed on the device or shown on its Network page) and press **Save Gate Settings**.
- On **Configuration → Network**, check **Peer Connected**. For peer console links and faster firmware updates, pair the gates over USB as described in the repository’s firmware update guide.

### Optional: change passwords and Wi-Fi

- Go to **Configuration → Network**.
- Set a new **New Access Point Password** (8–63 bytes) to secure your gate.
- If you want the gate to join a trusted local Wi-Fi network, enter the **Station Network SSID** and password.
- Press **Save Wi-Fi Settings**. Leave password fields blank to keep saved passwords when the network is unchanged. Changing the Start Gate hotspot password requires pairing its peers again.

## Registering Riders

Each rider needs an NFC tag registered once. Up to 32 riders can be stored.

- Go to **Monitor → Riders** (Start Gate only).
- Press **Tap NFC**. The gate listens for 15 seconds.
- Hold the rider's tag or card against the NFC reader on the Start Gate.
- When the card is detected, enter the rider's name and confirm.
- The rider appears in the **Registered Riders** list.

Riders survive power cycles. The Start Gate sends roster changes to peers automatically. Use **Sync Riders** in **Developer → Peer Tools** to resend the roster and check for an acknowledgement.

## Running a Session

- The rider rolls up to the start line and swipes their tag on the Start Gate.
- The gate waits for a clear start beam, then announces a **10-second countdown** by default, with beeps, ending in a GO signal.
- The rider launches on GO, breaking the start beam, and sprints to the finish line.
- The Finish Gate detects the crossing and the result appears on the **Results** page within a couple of seconds.

Only one run is active at a time. Clear the start beam within 15 seconds of scanning, then cross within 15 seconds of GO. If either wait times out, clear the beam and scan again.

### False starts

Breaking the start beam **before GO** is a false start. The run still completes and is timed, but a **5-second penalty** is added and the result is flagged in red.

### Reading the results

| Metric | Meaning |
| --- | --- |
| Gate Time | GO signal to crossing the start line (reaction) |
| Course | Start line to finish line |
| Total | Official time — GO-to-finish, or course-only plus penalty after a false start |
| Potential | Best possible time without the penalty |

The Results page refreshes automatically every 2 seconds. Each attempt shows the rider's name and swipe time. Open **Timing definitions** to look up a timing metric.

### Managing runs

- **Stop** — end a run in progress (for example, the rider pulled out).
- **Remove** — take a queued or live run off the queue.
- **Delete** / **Delete All** — remove saved results. This cannot be undone.

Completed results are saved on the Start Gate. A run still in progress must be restarted if the Start Gate reboots.

## Files and automatic cleanup

On **Monitor → Files**, open the `events` folder to browse session archives. Filter or sort the current folder, click a filename to preview it, or select **Download** to save the complete file. Check one or more archived files or folders and choose **Delete selected**. Deleting a folder also removes its saved results. The current session and rider roster are protected.

On the Start Gate, open **Configuration → Storage**, enter how many days all gates should keep archived sessions, then save. Enter **0** to turn off age-based cleanup. Other gates pick up the setting over ESP-NOW when they reconnect and display it in their Storage page. Each gate checks archive age using its most recent file modification and keeps archives with unknown dates. The existing low-space policy can still prune old sessions when flash storage fills up.

The Start Gate uses network time when available and shares its clock with peers. When working offline, open the Start Gate portal after power-up so it can get the time from your phone or computer. A peer waits for the Start Gate’s policy after boot before pruning by age. Once the clock is set, cleanup runs on the gate while it is idle.

## Firmware updates

On an OTA-enabled Start Gate, open **Configuration → Firmware**. The table lists each gate’s **Running firmware**, **Proposed firmware**, and status. Select the **Start Gate** row to choose and install a signed package on the Start Gate. When it verifies the image, select a peer’s row and confirm **Update all gates**. Progress spans the selected row. A peer’s IP link opens its dashboard. Wi-Fi-paired gates use the Start Gate’s hotspot and unpaired gates receive the image over ESP-NOW. Confirm all gates finish before starting a timing session. After each gate passes its boot checks, it erases its previous firmware slot.

While connected to the Start Gate’s hotspot, use the console links at the top to switch gates. The Start flag opens Gate 1, numbered links open intermediate gates, and **Finish** opens Gate 12 at `192.168.4.12` on the default hotspot.

In **Developer → Peer Tools → Peer Commands**, select **Get Firmware** to read the current firmware report from the Start Gate, including the last build reported by each peer and whether that peer is online.

## Troubleshooting

### Network shows the peer is unreachable

The Start Gate shows its peer as reachable when it has received a clock-sync reply in the last 60 seconds. The portal refreshes while the browser tab is visible.

- Check the Finish Gate is powered on.
- Move the gates closer together and check again with clear line of sight.
- On **Gate Config**, verify the Peer MAC address, or clear it to use auto-discovery.
- Reboot both gates (Configuration → Reset → Reboot Device).

### Runs never finish / no finish time

- Check that the finish sensor is powered and aimed at its reflector across the finish line.
- Check **Peer Connected** in **Configuration → Network** before starting a run. If the link drops, the Finish Gate saves the crossing and retries when the link returns. The Start Gate waits up to five minutes after the start crossing.

### A beam break doesn't trigger

- Enter `sensor` with the beam clear, blocked, and clear again. The console should show HIGH, LOW, then HIGH.
- Check the reflector alignment, the sensor supply, and the 3.3 V interface to GPIO4 if the level stays fixed.

### NFC tag not detected

- Hold the tag flat against the reader, within the 15-second listen window.
- Try slowly moving the tag around the reader area — the sweet spot is small.
- If no tag ever works, see the NFC troubleshooting guide in the project documentation.

### Locked out / forgotten password

Connect by USB and enter `wifi` at 115200 baud to read the hotspot name, IP, and password. Over USB, `api config` prints a private config backup with both Wi-Fi passwords.

## Resetting and Backups

On **Configuration → Reset** you can:

- **Reboot Device** — restart, keeping all settings.
- **Factory Reset** — erase settings, firmware trust and pairing, riders, and session files.
- **Clear All Riders** — delete the rider roster only.
- **Download Config** — save a JSON backup with masked Wi-Fi passwords.
- **Restore Config** — load a previously downloaded backup.

## Good to Know

- The Start Gate timestamps its GO signal and start crossing. The Finish Gate captures its own crossing and translates it to the synchronized Start Gate clock, so a retransmit does not add to the recorded course time.
- Timing and session capture work offline. Wi-Fi provides the browser console and faster paired firmware transfers.
- Default AP password is `changeme123` — change it before taking the system to a shared venue.
