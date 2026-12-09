# Verified Windows environment

Verified on 2026-08-15:

| Item | Verified value |
| --- | --- |
| Windows | Windows 10, build 19045, 64-bit |
| ESP-IDF | v5.5.1 |
| Python | 3.11.15 |
| Git | 2.55.0.windows.2 |
| CMake | 3.30.2 |
| Ninja | 1.12.1 |
| Xtensa GCC | 14.2.0 (`esp-14.2.0_20241119`) |
| esptool | 4.12.0 |
| IDF_PATH | `C:\esp\v5.5.1\esp-idf` |
| IDF_TOOLS_PATH | `C:\Espressif\tools` |

The initial Xtensa toolchain extraction was incomplete and lacked `cc1.exe`.
It was repaired from the already-downloaded official Espressif archive. The
incomplete installation remains recoverable at:

```text
C:\Espressif\tools\xtensa-esp-elf\esp-14.2.0_20241119.incomplete-backup-20260814
```

