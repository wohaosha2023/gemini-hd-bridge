# Gemini HD bridge

ESP-IDF firmware project for an ESP32-S3 USB Host to BLE HID bridge for the
Gemini second-generation HD controller receiver.

The current firmware is a complete USB Host to BLE HID bridge with input
mapping, rumble forwarding, retained BLE bonding, owner-task isolation,
in-link notification recovery, and watchdog fallback.

## Fixed baseline

- ESP-IDF: v5.5.1
- Target: esp32s3
- Board: HW678 V0.0.0, ESP32-S3 N16R8
- Serial port on another computer may differ; always check Device Manager.

## Build

Run from an ESP-IDF v5.5.1 PowerShell:

```powershell
Set-Location "./firmware"
Copy-Item sdkconfig.release sdkconfig -Force
idf.py set-target esp32s3
idf.py build
```

For a portable binary-only installation, see `PORTABLE_PACKAGE.md`.

## Current behavior

- Starts the ESP32-S3 internal USB Host peripheral.
- Detects receiver attachment and removal.
- Parses the verified Gemini receiver reports and forwards the latest complete
  controller state over BLE HID.
- Maintains one notification in flight and records TX health only after the
  matching Bluedroid completion event.
- Preserves the BLE connection during transient GATT failure or congestion;
  congestion is cleared only by a real controller callback.
- Uses independent USB/BLE/mapper heartbeats and a 2-second task watchdog for
  unrecoverable owner or scheduler stalls.
- Captures Android output reports and forwards bounded rumble commands.

## Documentation

- `docs/HARDWARE.md`: confirmed hardware baseline and pending confirmations
- `docs/TEST_PLAN.md`: stage gates and evidence requirements
- `docs/USB_DESCRIPTORS.md`: actual receiver descriptors (Stage 1)
- `docs/USB_CAPTURE.md`: capture procedure (Stage 4)
- `docs/RECEIVER_PROTOCOL.md`: evidence-backed receiver protocol findings
- `docs/INSTALL_WINDOWS.md`: verified Windows environment
