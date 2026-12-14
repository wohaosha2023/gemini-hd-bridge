# Hardware baseline

## Confirmed by inspection or logs

- Board PCB marking: `HW678 V0.0.0`.
- Module purchase option: ESP32-S3 N16R8.
- Native USB pins: GPIO19 D-, GPIO20 D+.
- USB-to-serial bridge: CH343P.
- Serial device: `USB-Enhanced-SERIAL CH343 (COM3)`.
- Serial USB VID/PID: `1A86:55D3`.
- Chip detected by esptool: ESP32-S3 QFN56, revision v0.2.
- Chip features reported by esptool: Wi-Fi, BLE, embedded 8 MB PSRAM.
- Physical flash detected at boot: 16 MB (MXIC).
- Crystal: 40 MHz.
- MAC observed during Stage 0 is intentionally not recorded here.
- Official ESP-IDF `hello_world` built, flashed, verified, and ran repeatedly.
- `Hello world!` was observed over COM3 using ESP-IDF v5.5.1.
- The board-side `USB-OTG` and `IN-OUT` solder pads were reported as bridged.

## Safety rules

- Use the CH343P/USB-to-serial Type-C connector for power, flashing, and logs.
- Use the native `USB&OTG` Type-C connector only for USB Host.
- Because `IN-OUT` is bridged, keep the adapter's side PD input disconnected.
- During first USB Host tests, connect only the Gemini receiver downstream.
- Disconnect power immediately for abnormal receiver, adapter, or 5 V heating.
- Every disconnect, firmware fault, or reset must converge to stopped rumble.

## User confirmations still required before Stage 1

- [x] Windows detected as Windows 10 build 19045, 64-bit.
- [x] Both bridged solder-pad areas remain cool during powered operation
      (user confirmed 2026-08-15).
- [x] The adapter side PD input is physically disconnected
      (user confirmed 2026-08-15).
- [ ] When connected directly to Windows, the receiver presents both halves as
      one usable controller.
- [ ] Record the controller name shown by Windows (`joy.cpl`).
- [ ] Record whether a known Windows title/test can activate left/right rumble.

## Stage 0 and Stage 1 result

PASS for toolchain, serial connection, flashing, and stable `hello_world`
output. Stage 1 enumeration and disconnect cleanup also passed. The receiver
enumerated directly on the root port; the current adapter did not appear as a
USB Hub.
