# USB receiver descriptors

Captured by the ESP32-S3 Stage 1 USB Host firmware on 2026-08-15. Values below
are observed data, not inferred from another receiver.

## Topology and enumeration result

- The receiver enumerated directly at root-port address 1.
- USB speed: Full Speed.
- The current Type-C to USB-A adapter did **not** enumerate as a USB Hub.
- Active configuration: 1.
- Disconnect was detected, the device handle was closed, and the Host library
  reported all devices freed.

## Device descriptor

| Field | Value |
| --- | --- |
| VID | `0x1A34` |
| PID | `0xF517` |
| USB version | `0x0110` (USB 1.10) |
| Device version | `0x0100` |
| Device class/subclass/protocol | `0x00 / 0x00 / 0x00` |
| EP0 maximum packet size | 64 bytes |
| Configurations | 1 |
| Manufacturer string | none |
| Product string | `Receiver Update` |
| Serial string | none |

Raw descriptor:

```text
12 01 10 01 00 00 00 40 34 1a 17 f5 00 01 00 02 00 01
```

## Configuration 1

| Field | Value |
| --- | --- |
| bConfigurationValue | 1 |
| wTotalLength | 41 bytes |
| Interfaces | 1 |
| bmAttributes | `0x80` (bus powered) |
| Maximum power | 200 mA |

### Interface 0, alternate setting 0

| Field | Value |
| --- | --- |
| Class | `0x03` HID |
| Subclass | `0x00` |
| Protocol | `0x00` |
| Endpoints | 2 |
| HID version | `0x0111` |
| HID country code | 0 |
| HID Report Descriptor length | 29 bytes |

### Endpoints

| Address | Direction | Type | Maximum packet | Interval |
| --- | --- | --- | --- | --- |
| `0x81` | IN | Interrupt | 64 bytes | 1 ms |
| `0x01` | OUT | Interrupt | 64 bytes | 1 ms |

Raw configuration:

```text
09 02 29 00 01 01 00 80 64
09 04 00 00 02 03 00 00 00
09 21 11 01 00 01 22 1d 00
07 05 81 03 40 00 01
07 05 01 03 40 00 01
```

## HID Report Descriptor

```text
06 00 ff 09 01 a1 01 19 01 29 02 15 00 25 01 75
01 96 00 02 81 02 19 01 29 02 91 02 c0
```

Interpretation:

- Vendor-defined usage page `0xFF00`.
- Application collection with no Report ID.
- One 64-byte Input report (`512` one-bit fields).
- One 64-byte Output report (`512` one-bit fields).
- The descriptor does not define standard gamepad usages; report contents must
  be determined experimentally in Stage 2.

## Evidence log

```text
./logs\gemini_hd_bridge_flash_monitor_COM3_20260815_002903.log
```
