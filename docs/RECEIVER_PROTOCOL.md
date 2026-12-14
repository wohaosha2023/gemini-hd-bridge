# Receiver protocol

## Observed operating-mode input report

- Device: `045e:028e`, product `Controller`
- Interface: vendor class `ff/5d/01`
- Interrupt IN endpoint: `0x81`, maximum packet size 32 bytes
- Observed state report length: 20 bytes, normally beginning `00 14`

### Confirmed controls

Isolated press/release cycles captured on 2026-08-15 produced this mapping:

| Physical control | Report mapping |
| --- | --- |
| D-pad Up | `report[2] & 0x01` |
| D-pad Down | `report[2] & 0x02` |
| D-pad Left | `report[2] & 0x04` |
| D-pad Right | `report[2] & 0x08` |
| Plus | `report[2] & 0x10` |
| Minus | `report[2] & 0x20` |
| Left stick click (L3) | `report[2] & 0x40` |
| Right stick click (R3) | `report[2] & 0x80` |
| L | `report[3] & 0x01` |
| R | `report[3] & 0x02` |
| Home | `report[3] & 0x04` |
| B | `report[3] & 0x10` |
| A | `report[3] & 0x20` |
| Y | `report[3] & 0x40` |
| X | `report[3] & 0x80` |
| ZL | `report[4]`, released `0x00`, fully pressed `0xff` |
| ZR | `report[5]`, released `0x00`, fully pressed `0xff` |

The Capture/Screenshot button caused no input-report change in operating mode
and is currently classified as not exposed by this receiver interface.

Evidence: `logs/gemini_hd_bridge_flash_monitor_COM3_20260815_060848.log` and
`logs/gemini_hd_bridge_flash_monitor_COM3_20260815_061357.log`.

## Windows XInput cross-check

With the receiver connected directly to Windows, it enumerated as an Xbox 360
controller and was read successfully through `XInputGetState`:

- Left stick X/Y: full signed 16-bit range, `-32768` to `32767`
- Right stick X/Y: full signed 16-bit range, `-32768` to `32767`
- Both sticks returned to their center region after release
- Left and right triggers are exposed as unsigned 8-bit values

Evidence: `logs/xinput_20260815_070547.log`. The reusable Windows reader is
`tools/read_xinput.ps1`; it records only state changes and saves UTF-8 logs.

### Windows rumble validation

`XInputSetState` was tested twice with this sequence: left motor only, right
motor only, then both motors. Each pulse lasted one second and was followed by
an explicit all-zero stop command. The user physically confirmed feeling all
three distinct pulses on the second run. This confirms that the receiver's
Windows driver path supports independently controlled left and right motors.

Reusable test: `tools/test_xinput_rumble.ps1`.

The raw USB OUT report encoding is still unknown and must be obtained from an
actual USB capture; successful XInput calls alone do not reveal the bytes sent
to endpoint `0x01`.

### Captured USB OUT reports

USBPcap capture `logs/xinput_rumble_usbpcap2.pcap` established the exact
endpoint `0x01` sequence:

| Action | Payload |
| --- | --- |
| Initialize before first rumble | `01 03 06` |
| Set motors | `00 08 00 LL RR 00 00 00` |
| Stop both motors | `00 08 00 00 00 00 00 00` |

`LL` is the left/low-frequency motor and `RR` is the right/high-frequency
motor. Captured examples were `a4/00`, `00/a4`, and `8c/8c`, matching XInput
strengths 42000 and 36000 after conversion from unsigned 16-bit to 8-bit.

The same sequence was then implemented on ESP32-S3 and submitted successfully
to the receiver's interrupt OUT endpoint. The self-test completed without USB
transfer errors, and the user physically confirmed all three vibration stages.
The temporary automatic self-test was removed after validation; production
firmware retains only the callable rumble interface. Evidence:
`logs/gemini_hd_bridge_flash_monitor_COM3_20260815_073821.log`.

Byte 6 also oscillated between `0xa0` and `0x40` during the capture. This was
high-frequency analog-axis low-byte activity and did not correlate with the
three A-button cycles, so it must not be treated as a button bit.

## Derivation rule

All input layouts and output/rumble commands must be derived from actual USB
descriptors, input reports, and differential captures. Protocol constants must
not be copied from unrelated Joy-Con receivers.
