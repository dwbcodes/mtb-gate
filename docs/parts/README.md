# Hardware parts

## Banner QS18VN6LP timing sensor

The QS18VN6LP is a polarized retroreflective sensor. Mount a compatible reflector opposite each sensor at the timing line. Banner rates the sensor for up to 3.5 m. [Banner product page](https://www.bannerengineering.com/us/en/products/part.61627.html)

| Wire | Connection |
| --- | --- |
| Brown | Positive terminal of a 10–30 V DC sensor supply |
| Blue | Sensor supply return and reference for the sensor side of the interface |
| White | Dark-operate NPN sinking output. It conducts when the beam is blocked. Feed it into an interface rated for the sensor supply and an NPN sinking output. |
| Black | Light-operate output. Insulate this unused wire. |

Use a 3.3 V logic interface, such as an isolated NPN sensor input with an open-drain output on the ESP32 side. On that side, reference the interface output to ESP32 ground and connect it to GPIO4 with a pull-up to 3.3 V. The interface must pull GPIO4 LOW when the white output conducts and let it return HIGH when the beam clears. Keep the 10–30 V sensor supply off the ESP32 GPIO pins. [Banner wiring diagrams](https://info.bannerengineering.com/cs/groups/public/documents/literature/197052.pdf#page=18)

With the gate connected over USB, run `sensor` in the serial console. Check for HIGH with the beam clear, LOW while blocked, and HIGH after clearing it.

## NFC reader

[PN532 datasheet](PN532_C1.pdf)
