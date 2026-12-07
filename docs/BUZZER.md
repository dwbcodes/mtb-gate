# Buzzer Audio Feedback

## Hardware

- **Component**: Low-current 3.3 V passive buzzer
- **Pin**: GPIO 5 (`BUZZER_PIN` in `firmware/gate/src/main.cpp`)
- **Wiring**: signal wire to GPIO 5, other wire to GND
- **Driver**: use a transistor or suitable amplifier if the buzzer or speaker requires more current than the GPIO can supply.

### Pin Selection

GPIO 5 avoids conflicts with:
- I2C for the NFC reader (GPIO 8 = SDA, GPIO 10 = SCL)
- The optical beam input (GPIO4)

## Sound Patterns

Driven via the ESP32 LEDC PWM peripheral (channel 0), not the Arduino `tone()` API. `buzzerTone(freq, durationMs)` is non-blocking: the main loop switches the duty off when `buzzerStopAtMs` passes. The short tag-scan melody plays synchronously.

| Event | Sound |
|-------|-------|
| Rider scanned | Ascending 8-note arpeggio (200→800 Hz, "coin insert" style) |
| Countdown second 10 | 800 Hz, 500 ms |
| Countdown seconds 5–1 | 1000 Hz, 200 ms each |
| GO | 2000 Hz, 2000 ms |
| Finish received | 1500 Hz, 500 ms |

The buzzer is forced off (`buzzerOff()`) when a run is cancelled or deleted so a GO tone never outlives its run.
