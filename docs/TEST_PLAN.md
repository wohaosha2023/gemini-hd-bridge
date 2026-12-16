# Staged test plan

Only one independently verifiable problem is addressed per stage.

| Stage | Scope | Completion evidence |
| --- | --- | --- |
| 0 | Environment, hardware baseline, skeleton | v5.5.1 build and stable `hello_world` |
| 1 | USB Host enumeration only | Actual descriptors in `USB_DESCRIPTORS.md` |
| 2 | Raw input reports only | Stable hot-plug and initial report table |
| 3 | Windows receiver rumble | Left/right channel behavior recorded |
| 4 | USB rumble capture | Evidence-backed output transfer format |
| 5 | Fixed ESP32 rumble playback | 20 safe left/right/both/stop cycles |
| 6 | Minimal BLE gamepad | Android sees one controller |
| 7 | BLE output to USB bridge | Android/Moonlight rumble reaches motors |
| 8 | Full mapping and stability | Hot-plug, reconnect, endurance, latency |

## Current implementation status

- Stage 0: passed.
- Stage 1 firmware: passed enumeration, HID Report Descriptor retrieval, and
  disconnect cleanup on real hardware.
- Stage 2: not started.

## Global safety gates

- Never power the adapter PD input while the board supplies its 5 V path.
- Never assume receiver protocol values.
- Default rumble strength and duration must be conservative.
- All rumble paths require a bounded timeout and unified stop operation.
- Do not begin BLE work before fixed USB rumble playback succeeds.
