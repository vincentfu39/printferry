# Printer firmware for enhanced mode

English | [繁體中文](README.zh-TW.md)

This is a patch for the [Marlin 2.1.3](https://github.com/MarlinFirmware/Marlin/releases/tag/2.1.3) release. **PrintFerry works without it**, just in standard mode.

> [!WARNING]
> It is made for the **MagicMaker PANDORE V1.0 (STM32F407)** and has not been tested on hardware. Two other mainboards have been test-built.
> Other mainboards need porting. The wrong firmware can stop a printer from booting or make it heat incorrectly, so back up the original firmware first.

| File | Content |
|---|---|
| `marlin-2.1.3-printferry.patch` | The patch: PrintFerry features, PANDORE board definition, Traditional Chinese |
| `pandore/Configuration.h`, `Configuration_adv.h`, `config.ini` | Example settings for a Xiaoluban 125 printer (12V, proximity sensor for levelling). Use all three together |
| `pandore/_Bootscreen.h` | Boot screen for that printer |
| `LICENSE` | GPL-3.0 |

## Build (PANDORE)
```bash
git clone --depth 1 -b 2.1.3 https://github.com/MarlinFirmware/Marlin.git
cd Marlin
git apply --whitespace=nowarn ../printferry/firmware/marlin-2.1.3-printferry.patch
cp ../printferry/firmware/pandore/* Marlin/
pio run -e MM_PANDORE_USB_SD
```
Install [PlatformIO](https://platformio.org/) first. During the build, `config.ini` overrides options with the same name in the two `Configuration` files, so look there first when changing settings.

> [!IMPORTANT]
> **Updating clears the settings stored in the printer**, because the PANDORE example now measures 4 × 4 points instead of 3 × 3. Send `M503` first and save the answer. After flashing, enter your steps, PID values and Z offset again, save with `M500`, then calibrate the nozzle height and run automatic levelling before you print. PrintFerry's own backup doesn't include these values.

Before flashing, check that the voltage, travel, motor directions and temperature sensors match your printer.

- `MM_PANDORE_USB_SD`: for enhanced mode, the SD card can be written over USB.
- `MM_PANDORE`: the same settings, but the SD card can't be written over USB.

## What the patch changes

| Area | Change | Main files in `Marlin/src/` |
|---|---|---|
| PrintFerry commands | Adds `M7991`–`M7999`, which check the printer's state before acting: start a file only if its size matches, run a command only for the right print, report status, calibrate the bed, halt safely before a power cut | `feature/xlb_link.*`, `gcode/gcode.*` |
| Sharing the SD card | Only one side can use the card at a time. `M22 H` hands it to the ESP32, `M21 H` takes it back. Refused during a print | `HAL/STM32/sd/msc_sd.*`, `sd/cardreader.*`, `gcode/sd/M21_M22.cpp` |
| Damaged lines | Lines from PrintFerry carry a checksum. When a loose cable joins two half lines, the result is ignored | `feature/xlb_frame.h`, `feature/e_parser.*`, `gcode/queue.cpp` |
| Stop, pause, filament change | A stop or answer can be tied to one print or question, so a late one can't hit the next | `feature/e_parser.*`, `feature/pause.*`, `feature/host_actions.*`, `gcode/sd/M524.cpp`, `gcode/host/M876.cpp` |
| Power-loss resume | Refuses to resume when the file has changed | `feature/powerloss.*`, `sd/SdBaseFile.*` |
| Fixes | Turns bed levelling back on after power-on when there is a stored mesh (bilinear levelling, only with `XLB_LINK`), leaves the active grid alone while checking stored settings. Checks that settings were really stored, `M486` ignores part numbers it can't handle, emergency stop during PID tuning | `module/settings.*`, `gcode/feature/cancel/M486.cpp`, `module/temperature.cpp` |
| Saving settings on STM32 boards that keep them in the chip's flash | If power is lost while saving, the previous settings are used instead of the defaults. Exceptions: about every 32nd save the storage is erased first (about a second), and power lost at that moment clears the settings. Power lost exactly while the last 4 bytes are written can, very rarely, have the same result. Calibrate again in that case | `HAL/STM32/eeprom/eeprom_flash.cpp` |
| PANDORE only | Pins, board variant, build environments | `pins/stm32f4/pins_MM_PANDORE.h`, `ini/stm32f4.ini`, `buildroot/…/MARLIN_MM_PANDORE` |
| Display | Traditional Chinese text and a different order in the main menu. **The menu order changes on every board** | `lcd/` |

The new commands are only compiled in with `XLB_LINK`. The SD card sharing, stop and other fixes are always active. All commands are documented at the top of `feature/xlb_link.h`.

## Porting to other mainboards

### 1. Check whether your board can do it
All of these are needed:
- **Native USB:** the main chip is wired to the USB port itself. Boards with a CH340, CP2102 or FTDI chip can't do it, so use standard mode.
- **The SD slot is on the mainboard** and read directly by the main chip. A slot on the display doesn't work.
- A build environment that shares the SD card over USB. It contains `-DUSBD_USE_CDC_MSC`.
- A bed probe and a display with Marlin's menus.

| Mainboard | Environment in Marlin 2.1.3 | Tried with this patch |
|---|---|---|
| MagicMaker PANDORE V1.0 | `MM_PANDORE_USB_SD` | Builds |
| BTT SKR 2 (STM32F407) | `STM32F407VG_btt_USB` | Builds |
| MKS Robin Nano V3 | `mks_robin_nano_v3_usb_flash_drive_msc` | Builds |
| BTT SKR 2 (STM32F429) | `STM32F429VG_btt_USB` | Not tried |
| BTT Octopus (STM32F446) | `STM32F446ZE_btt_usb_flash_drive` | Not tried |
| MKS Monster8, Eagle | `mks_monster8_usb_flash_drive_msc`, `mks_eagle_usb_flash_drive_msc` | Not tried |

"Builds" means it compiles with the options below. **None of them has run on hardware.** Look up other boards in `ini/stm32f1.ini` and `ini/stm32f4.ini`. STM32F103 boards may not have enough memory.

### 2. Apply the patch
```bash
git clone --depth 1 -b 2.1.3 https://github.com/MarlinFirmware/Marlin.git
cd Marlin
git apply --whitespace=nowarn ../printferry/firmware/marlin-2.1.3-printferry.patch
```
The patch only fits **2.1.3**. Copy your printer's own `Configuration.h` and `Configuration_adv.h` for that version into `Marlin/`. **Don't copy the files from `pandore/`.** They are for a different printer.

### 3. Turn on the options
Remove the `//` in front of each option, and add the `XLB_LINK` line yourself:

```cpp
// Configuration.h
#define SERIAL_PORT -1                 // the mainboard's native USB
#define SDSUPPORT
#define EEPROM_SETTINGS
#define AUTO_BED_LEVELING_BILINEAR     // plus the settings for your bed probe
#define RESTORE_LEVELING_AFTER_G28     // keeps levelling on after homing
#define NOZZLE_PARK_FEATURE

// Configuration_adv.h
#define XLB_LINK                       // new line: turns the PrintFerry commands on
#define SDCARD_CONNECTION ONBOARD      // the card slot on the mainboard
#define EMERGENCY_PARSER
#define HOST_ACTION_COMMANDS
#define HOST_PROMPT_SUPPORT
#define ADVANCED_PAUSE_FEATURE
#define PARK_HEAD_ON_PAUSE
#define CANCEL_OBJECTS
#define POWER_LOSS_RECOVERY
#define AUTO_REPORT_TEMPERATURES
#define AUTO_REPORT_SD_STATUS
#define M115_GEOMETRY_REPORT
```

If one of the required options is missing, the build stops and names it, for example `XLB_LINK requires EMERGENCY_PARSER.` A filament sensor is optional. For the calibration wizard, add the options from [the main README](../README.md#3-turn-on-the-options).

### 4. Build, flash and check
```bash
pio run -e STM32F407VG_btt_USB        # replace with your board's environment
```
1. Follow your board's instructions to flash it, then [reset the stored settings](../README.md#5-afterwards).
2. Connect a computer to the printer's USB port and open a serial terminal. PrintFerry's own Control page blocks these commands. Send `M7999 T1`. An answer starting with `XLB t=1 v=3` means the patch is active. `v=2` means it is the patch from PrintFerry 0.5.0: it still works, but update it when you can, because a loose cable could turn half of a stop command into a stop of the next print. **Update the ESP32 first:** PrintFerry 0.5.0 can't talk to a printer with `v=3`.
3. Send `M22 H`. The SD card should appear as a USB drive. Eject it on the computer, then send `M21 H`. The printer should be able to read the card again.
4. Connect PrintFerry. Settings → Printer should show enhanced mode.
5. Do the whole [first hardware test](../README.md#first-hardware-test), especially the SD card transfer test.

### Using another Marlin version
The patch won't apply cleanly. Try `git apply --reject`, then work through the `.rej` files by hand, starting with the SD card sharing. **Don't skip a part of it to make the build pass:** if Marlin and the ESP32 use the card at the same time, it can be corrupted.
