# PrintFerry

English | [繁體中文](README.zh-TW.md)

Give a Marlin 3D printer WiFi uploads, printing and remote monitoring with a cheap ESP32.

**Like a ferry, PrintFerry carries the file across to the printer's own SD card. The printer then prints from that card by itself. When the ferry leaves, the print goes on.**

![Print page: tap a part on the bed to stop only that one](docs/images/stop-part.png)

> [!WARNING]
> **This is a development version.** It passes simulated tests on a computer and builds for every listed chip, but it **has not been connected to a real printer yet**.
> Follow the [first hardware test](#first-hardware-test) step by step, stay next to the printer and keep the power switch within reach.

## Contents
- [Why a lost connection doesn't stop the print](#why-a-lost-connection-doesnt-stop-the-print)
- [Two modes](#two-modes)
- [Supported boards](#supported-boards)
- [Wiring](#wiring)
- [Preparing Marlin](#preparing-marlin)
- [Build and flash](#build-and-flash)
- [First setup](#first-setup)
- [Using it](#using-it)
- [First hardware test](#first-hardware-test)
- [Troubleshooting](#troubleshooting)
- [Limits and safety](#limits-and-safety)
- [Development](#development)
- [Licence](#licence)

## Why a lost connection doesn't stop the print

Many WiFi solutions stream G-code while printing, so the print dies when the computer or board drops out. PrintFerry first stores the whole file on the card and checks it, and only then tells the printer to start.

```mermaid
flowchart LR
  O[OrcaSlicer] -->|WiFi| F[ESP32<br>PrintFerry]
  W[Phone or computer] -->|WiFi| F
  H[Home Assistant] <-->|MQTT| F
  F -->|1. Write and check the file| S[(Printer's SD card)]
  F -->|2. Start the print| P[Marlin printer]
  S -->|3. Read and print| P
```

Step 3 does not involve the ESP32 at all. If it crashes, loses power or restarts, the printer keeps printing, and the web page picks the print up again when the board is back.
(If the connection drops during an upload, that upload fails and nothing is printed.)

## Two modes

PrintFerry detects the printer's firmware by itself. There is nothing to configure.

| | Standard mode | Enhanced mode |
|---|---|---|
| Printer firmware | **Regular Marlin** with SD card support | Marlin 2.1.3 with this project's [patch](firmware/) |
| Upload method | Over serial, every line checked | SD card written directly as a USB drive |
| Upload speed (estimate, not measured) | Slow, about 4–8 KB/s at 115200 baud; 3 MB in 6–12 min | Much faster; the web page can measure it |
| Print survives an ESP32 disconnect | ✅ | ✅ |
| Upload and print from OrcaSlicer | ✅ | ✅ |
| Temperatures, progress, layers, time left | ✅ | ✅ |
| Pause, resume, stop, emergency stop | ✅ | ✅ |
| Stop single failed parts | ✅ needs `CANCEL_OBJECTS` | ✅ and confirms the printer really did it |
| Preheat, move, auto levelling, PID | ✅ | ✅ |
| Notifications, Home Assistant | ✅ | ✅ |
| Calibration wizard (input shaping, linear advance) | ✅ if the firmware has them | ✅ |
| Bed height map, custom buttons and materials | ✅ | ✅ |
| Filament spools, print queue, cost, maintenance reminders | ✅ | ✅ |
| Time-lapse (needs a computer or Home Assistant) | ✅ | ✅ |
| Power off after printing | ❌ can't be done safely | ✅ |
| Keeps the old file until a replacement is complete | ❌ | ✅ |
| Guided filament change and runout | Printer's screen | ✅ step by step on the web page |
| Guided nozzle height and bed knob levelling | Printer's screen | ✅ |
| Resume after a power failure from the web page | Printer's screen | ✅ |

### What standard mode needs from Marlin
Made for Marlin 2.x. Version 1.1.x is untested. [Preparing Marlin](#preparing-marlin) shows how to check and change these options.

| Option | Purpose |
|---|---|
| `SDSUPPORT` | **Required.** The card must be in the printer |
| `EMERGENCY_PARSER` | Strongly recommended, so an emergency stop works during heating and moves |
| `CANCEL_OBJECTS` | Stop single parts |
| `INPUT_SHAPING_X`, `INPUT_SHAPING_Y`, `LIN_ADVANCE` | Calibration wizard |
| `AUTO_REPORT_TEMPERATURES`, `AUTO_REPORT_SD_STATUS` | Smoother status updates |
| `HOST_ACTION_COMMANDS` | More reliable pause status |
| `M115_GEOMETRY_REPORT` | Detects the bed size; otherwise enter it on the web page |

**Not supported:** Klipper, RepRapFirmware, Bambu Lab, and printers without an SD card.

## Supported boards

You don't have to use an ESP32-S3, but **only the S2 and S3 can connect to the printer with a USB cable**, and enhanced mode needs that.

| Board | Build name | Connection | Modes | Status |
|---|---|---|---|---|
| **ESP32-S3 N16R8** (recommended) | `n16r8` | USB cable | Standard, enhanced | Simulated tests, builds |
| ESP32-S3 with 4 MB flash or more | `s3` | USB cable | Standard, enhanced | Builds only |
| ESP32-S2 with 4 MB flash or more | `s2` | USB cable | Standard, enhanced | Builds only |
| Classic ESP32 (WROOM, DevKit) | `esp32` | TX, RX, GND wires | Standard | Builds only |
| ESP32-C3 | `c3` | TX, RX, GND wires | Standard | Builds only |

The ESP32-C6 is not done yet, the P4 has no WiFi of its own, and the ESP8266 is not supported.

Supported USB chips on the printer: CH340/CH341, CP210x, FTDI, and native USB (common on STM32 boards).
On boards with a separate USB chip, PrintFerry never touches DTR/RTS when it reconnects, because those lines can reset the printer in the middle of a print. Native USB boards only answer after DTR is set, so PrintFerry sets it for the known ones (USB vendor 0483, 1EAF, 1D50 or 2E8A). There it isn't wired to reset.

## Wiring

### USB (S2, S3)
```
Separate 5V supply (1A or more) → the dev board's UART/COM port
The dev board's USB/OTG port → OTG adapter → USB cable → the printer's USB port
```
- A dev board with **two USB ports** is the easiest: one for power, one for the printer.
- **Don't let the two 5V supplies feed each other.** If your board has a "USB-OTG 5V" solder pad, leave it open at first.
- Some printers power their USB chip from the cable. Only if the printer is on and not detected at all, check your mainboard's schematic before deciding to supply 5V.

### TX/RX (classic ESP32, C3)
| Board | ESP32 TX → printer RX | ESP32 RX ← printer TX | GND |
|---|---|---|---|
| ESP32 | GPIO 17 | GPIO 16 | Must be connected |
| ESP32-C3 | GPIO 4 | GPIO 5 | Must be connected |

- These boards only work with **regular Marlin**. With the enhanced firmware the printer hands its SD card over by USB, so uploads need an S2 or S3.
- Use TX/RX pins of a serial port that is **enabled in Marlin** (often labelled TFT, WIFI, BT or UART).
- The baud rate must match the firmware. The default is 115200 and can be changed on the web page.
- ⚠️ **The ESP32 only accepts 3.3V signals.** On 5V mainboards such as the ATmega2560, the printer's TX needs a level shifter, or it may damage the ESP32.
- Pins can be changed with `idf.py menuconfig` → PrintFerry.

## Preparing Marlin

There are two ways, and most people should start with the first:

- **Standard mode:** turn on a few options in your printer's own Marlin. If they are already on, you don't have to flash anything.
- **Enhanced mode:** apply this project's patch to Marlin 2.1.3. See [Printer firmware for enhanced mode](firmware/README.md).

### 1. Check what your printer already has
Connect PrintFerry, open the Control page, send `M115` and look at the printer messages. The same works from any serial terminal.

| Answer | Meaning |
|---|---|
| `Cap:SDCARD:1` and `Cap:SD_WRITE:1` | Uploads can work. Both are **required** |
| `Cap:EMERGENCY_PARSER:1` | Emergency stop works during heating and moves |
| `Cap:AUTOREPORT_TEMP:1`, `Cap:AUTOREPORT_SD_STATUS:1` | Smooth status updates |
| `Cap:HOST_ACTION_COMMANDS:1` | Reliable pause status |
| A line starting with `area:` | The bed size is detected |

Older versions leave some of these lines out. For the calibration wizard, send `M593` and `M900`: an "Unknown command" answer means that the option is missing.

If everything you want is there, skip to [Build and flash](#build-and-flash).

### 2. Get the right source code
- Use **the source code for your exact printer**, from its manufacturer, or the matching example in [MarlinFirmware/Configurations](https://github.com/MarlinFirmware/Configurations). Use the branch that has the same version as your Marlin.
- Don't start from Marlin's default settings. The wrong pins, temperature sensor or motor directions are dangerous.
- Keep a copy of the original firmware. Send `M503` and save the answer, which includes your steps, PID values and Z offset.

### 3. Turn on the options
In `Configuration.h` and `Configuration_adv.h`, find each option and remove the `//` in front of it. Don't add a second copy.

```cpp
// Configuration.h
#define SDSUPPORT                    // required
#define SERIAL_PORT 0                // the port PrintFerry is wired to, see below
#define BAUDRATE 250000              // must match Settings → Printer in PrintFerry

// Configuration_adv.h
#define EMERGENCY_PARSER             // strongly recommended
#define CANCEL_OBJECTS               // stop single parts
#define AUTO_REPORT_TEMPERATURES
#define AUTO_REPORT_SD_STATUS
#define HOST_ACTION_COMMANDS
#define M115_GEOMETRY_REPORT         // reports the bed size

// Configuration_adv.h, only for the calibration wizard
#define INPUT_SHAPING_X
#define INPUT_SHAPING_Y
#define SHAPING_FREQ_X 0.0           // 0 = off until you have calibrated
#define SHAPING_FREQ_Y 0.0
#define SHAPING_MIN_FREQ 20.0        // needed when the frequencies above are 0
#define LIN_ADVANCE
#define ADVANCE_K 0.0
```

- **Serial port:** PrintFerry on the printer's USB port uses the same port as your computer, so keep the value that already works. With TX/RX wires, enable the port with those pins, often as `SERIAL_PORT_2`.
- **Card slot:** the card must be in a slot that Marlin itself reads. If the slot is on the display, check `SDCARD_CONNECTION`.
- **Input shaping and linear advance** change how the printer moves. That is why the example starts with both off. Linear advance doesn't work well with every extruder driver; TMC2208 in StealthChop mode is a known problem.
- **Not enough memory?** Leave out the calibration options first, then `CANCEL_OBJECTS`. Keep `SDSUPPORT` and `EMERGENCY_PARSER`.
- Never turn off thermal protection (`THERMAL_PROTECTION_HOTENDS`, `THERMAL_PROTECTION_BED`) to save space.

These options were test-built with unmodified Marlin 2.1.3 for its default board, an ATmega2560. That is a compile test, not a hardware test.

### 4. Build and flash the printer
Install [PlatformIO](https://platformio.org/), then build with the environment for your mainboard. It is listed next to the board's name in `Marlin/src/pins/pins.h`, after `env:`.
```bash
pio run -e mega2560        # replace with your board's environment
```
How to flash depends on the mainboard: many 32-bit boards take a `firmware.bin` from the SD card, 8-bit boards are usually flashed over USB. Follow your board's instructions.

### 5. Afterwards
1. Send `M502`, then `M500`, so old stored settings don't get mixed with the new firmware.
2. Compare `M503` with the copy you saved, and enter your own steps, PID values and Z offset again. Save with `M500`.
3. Send `M115` again and check the list from step 1.
4. Before printing, check homing, motor directions and temperatures with your hand on the power switch, then do the [first hardware test](#first-hardware-test).

## Build and flash

You need [ESP-IDF 5.5](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32s3/get-started/) (developed with 5.5.4). There are no prebuilt files yet.

```bash
. ~/esp/esp-idf/export.sh
./build.sh n16r8        # or s3, s2, esp32, c3
```

The first time, connect the board to a computer and flash the `full` file. This erases what was on the board:
```bash
# --chip is esp32s3, esp32s2, esp32 or esp32c3
python -m esptool --chip esp32s3 -b 460800 write_flash 0x0 release/printferry-n16r8-full.bin
```
Later updates need no cable: Settings → Choose update file → `release/printferry-n16r8-update.bin`. If the new version can't start, the old one comes back by itself.

For enhanced mode, also read the [printer firmware notes](firmware/README.md).

## First setup

1. Connect your phone to the WiFi hotspot `PrintFerry-XXXX`. The setup page opens by itself; if not, go to `http://192.168.4.1`.
2. Choose your **2.4 GHz** WiFi and an admin password. The hotspot has no password, so do this at home. It switches off when you are done.
3. Connect your phone to your home WiFi again and open `http://printferry.local`.
4. The page follows your browser's language. You can choose English or Traditional Chinese under Settings → General. Phone notifications and Home Assistant use the same setting.
5. Check the bed size, temperature limits and baud rate under Settings → Printer.
6. In OrcaSlicer, press the WiFi icon next to the printer, choose `OctoPrint` as the type, enter the IP and API key from the Settings page and press Test.

Other slicers that can talk to OctoPrint (PrusaSlicer, Cura with its plugin) should work too, but are untested.

Forgot the password? Hold the BOOT button for 8 seconds while the board is running. This clears its settings and does not affect a print.
If the WiFi is unreachable for more than 3 minutes, the hotspot opens again. The admin password is still required.

## Using it

| Phone | Dark mode |
|---|---|
| <img src="docs/images/phone.png" width="260" alt="Print page on a phone"> | <img src="docs/images/dark.png" width="560" alt="Print page in dark mode"> |

### Stop a failed part
Tap the failed part on the bed picture, then Stop parts. The rest keep printing.
- Before slicing, turn on **Exclude objects** under Others in OrcaSlicer's process settings. Label objects alone is not enough.
- Upload from OrcaSlicer or the PrintFerry page, otherwise there is no part picture.
- Marlin supports up to 32 parts. The 33rd and later can't be stopped one by one.
- In standard mode the printer doesn't report which parts are stopped, so check that it really skips them.
- Files uploaded with 0.5.0 or older must be uploaded again before you can stop single parts.

In standard mode, if the printer is parked and waiting for someone (for example during a filament change), PrintFerry sends Stop but can't tell whether it arrived. When it has stopped, PrintFerry asks before it talks to the printer again. Pressing Continue on the printer may heat, push out filament or carry on printing first, so keep your hands away from the nozzle. If the printer's screen offers Stop print, use that, and check that it really stopped. If it is urgent, use Emergency stop.

If the connection breaks right after a stop command in standard mode, the printer may be holding half of it. Regular Marlin can't be told to forget it, and the next thing sent could stop a different print. PrintFerry then sends nothing until the printer restarts or you choose **Connect to the printer** on the web page. Printing continues in the meantime. The same question can appear after an ordinary Stop if the printer didn't react right away, for example while it was heating. Once it has stopped, just choose **Connect to the printer**.

Regular Marlin has no print IDs either. If PrintFerry hears nothing from the printer for a few seconds, somebody may have started a different print meanwhile. Pause, Resume and Stop stay off until the progress shows that it is still the same print. If the printer is parked and waiting, press Continue on its own screen. Emergency stop always works.

### Calibration
Auto levelling, PID, linear advance and input shaping are on the Calibrate page. They only work if the firmware includes them.

**Calibration wizard:** print a test piece, look for the best section and tap it to save it on the printer. The list is laid out like the printed piece, counted from the bottom.
![Calibration wizard](docs/images/wizard.png)
- The test tower (about 25 min, 10 g) finds the resonance frequencies to reduce ripples next to corners. The test lines (about 5 min) find the linear advance K value for bulging or thin corners.
- The test prints change settings temporarily. They are put back when the print ends or is stopped, or after the board restarts. Nothing is saved unless you choose a section.
- The bed must be at least 90 × 90 mm, with the origin at the front left. If the printer doesn't report its bed size, enter it under Settings → Printer first.
- `PFSHAPER.GCO`, `PFADVANC.GCO` and `PFSDTEST.GCO` on the card are PrintFerry's own test files. They are deleted after use.

**Bed map:** press Show bed map to see how high each measured point is compared with the average, where the highest and lowest points are, and whether the printer uses the data. It works with bilinear and mesh levelling, not with UBL.
<img src="docs/images/mesh.png" width="420" alt="Bed height map">

> [!IMPORTANT]
> Regular Marlin usually turns levelling off when it homes or restarts. In standard mode, add `M420 S1` after `G28` to the start G-code of your slicer. The enhanced firmware turns it on after power-on and keeps it on after homing, as long as `RESTORE_LEVELING_AFTER_G28` is on (it is in the PANDORE example).

Enhanced mode adds guided nozzle height and bed knob levelling:
- **You must be next to the printer.** If the nozzle is about to hit the bed, press Emergency stop or cut the power.
- It saves only when everything succeeded. If it fails, you leave, or somebody uses the printer's screen, the old settings stay.
- After 13 minutes without action it ends by itself without moving the nozzle.

### Custom buttons and materials
Under Settings → Custom, turn up to 12 lines of G-code into a button on the Control page, for example to push the bed forward. You can also change the temperatures of the materials or add your own.
- Each line waits until the printer has accepted the one before it. If a line fails, the rest is not sent. Moves are queued, so add `M400` where a line has to wait for a move to finish.
- After `G91` or `M83`, PrintFerry switches back to absolute positioning. Everything else stays as your lines left it, including heaters.
- Heating commands must look like `M104 S200` and stay within your temperature limits.
- While printing, only buttons work whose commands don't move anything or change the progress, such as `M104` and `M220`, and only with sensible values. Commands that PrintFerry manages itself, such as `M22` and `M112`, can't be used.
- The printer really does what the lines say. Stay next to it the first time.
- **Don't start a print on the printer's screen while a button is running.** The enhanced firmware refuses the remaining lines. Regular Marlin can't rule out that one still gets through. Either way, the printer may stay in relative positioning after `G91`; slicers normally reset this at the start of a file.

### Appearance
Settings → General has light and dark colours, and lets you hide the temperature chart, camera or cost on the Print page. This is saved in each browser. With two boards at home, give each its own address name under Settings → Network.

### Backup and diagnostic report
Settings → System saves settings, buttons, materials and spools to a file and loads them again. The file has no passwords, WiFi or API key, but it does contain your notification topic and the plug and camera URLs, so keep it private. It doesn't contain what is stored in the printer itself, such as the Z offset and PID values. The diagnostic report is meant for asking others for help. It has no passwords or WiFi name, and hides URLs and file names it recognises. Look through it before you share it. The History page can be downloaded as a CSV file.

### Print queue
Line up files and print them one after another.
- Choose Add to queue when you upload a file, or on the Files page.
- **Nothing starts by itself.** The finished part is still on the bed, so somebody has to clear it. Then press Start once the bed is clear on the Print page.
- A file leaves the queue once the printer has started printing it. If you replace or delete a queued file, it is marked and has to be added again.

### Filament spools
Add each spool under History → Filament with its net weight, material, colour and price, and mark the one in use.
- Usage is subtracted from the spool in use. If you change spools during a print, choose the new one there; what was used so far stays on the old one.
- While the printer is disconnected, PrintFerry doesn't know how much has been used, so you can't change spools until it is back.
- You are warned when a print needs more than is left, or when the file was sliced for a different material.
- Amounts come from the slicer's estimate, not a scale.

### Print cost
Enter the price of each spool, and the average power and electricity price under Settings → Printer → Print cost. PrintFerry then shows an estimate before and during a print and keeps the cost of each print in the history.

### Maintenance reminders
Reminders to oil the rods, check the belts and check the nozzle, based on hours of printing. Set the intervals under Settings → Printer → Maintenance reminders and press Done on the History page after each job. They also arrive as phone notifications if those are on.

### Power off after printing
**Enhanced mode only.** Regular Marlin can't guarantee that nobody starts a print on its screen just before the power is cut.

If the printer is on a smart plug, enter the URL that turns it off under Settings → Printer → Power off after printing. Shelly, Tasmota and Home Assistant webhooks work.
- It only happens after a **completed** print, once the nozzle is below 50° and nobody has used the printer for 5 minutes. It never happens after a stopped or failed print.
- The page shows a countdown with a button to keep the power on.
- **The URL must cut the power at once**, without a delay set in the plug. PrintFerry first checks that the plug is reachable. Then the printer itself checks that it is idle and cool, and halts in the same step, so no print can start before the power goes off.
- The request is sent only once. If the plug doesn't cut the power, you get a message after 20 seconds. The printer stays halted and safe; turn it off and on again to use it.
- The cooling fans lose power too, which is why it waits for the nozzle. Watch it the first time.

### Phone notifications
Get a message when the first layer is done, a print finishes or fails, filament runs out or the printer halts. Off by default. You can turn off the messages for finished prints, failed prints and maintenance; the ones that need you always arrive.
1. Install the free [ntfy](https://ntfy.sh) app.
2. Turn on Settings → Alerts and save. This creates a topic name that can't be guessed.
3. Press + in the app, subscribe to that topic, then press Send a test.

Messages go through ntfy.sh, or your own server, and include file names. Anyone who knows the topic can read them, so keep it private.

**Photos:** PrintFerry can attach a camera picture after the first layer and at the end. Enter the snapshot URL of your camera (it must return a JPEG; on an ESP32-CAM usually `http://IP/capture`) and tick the box. The picture goes through the same server and shows whatever the camera sees. ntfy.sh keeps it for about 3 hours. If the photo fails, you still get the text.

### Home Assistant
Install the Mosquitto broker and the MQTT integration in Home Assistant, then enter the address and account under Settings → Network → Home Assistant. Sensors for temperatures and progress, and buttons for pause, resume and stop, appear by themselves.

### Camera
Settings → General → Camera URL accepts the MJPEG or image URL of an ESP32-CAM or network camera. The camera is a separate device; PrintFerry only shows its picture.

### Time-lapse
The board has no room for hundreds of photos, so another device saves them: a computer that stays on, or Home Assistant. Both take one photo per layer and need a camera URL that returns a single picture. If that device stops, only the photos stop; the print goes on. The print head is not parked for the photo, so it shows up in different places.

**On a computer** (Python 3.8 or later; the video needs ffmpeg):
```bash
export PRINTFERRY_KEY=<API key from the Settings page>
python3 tools/timelapse.py http://printferry.local http://192.168.1.60/capture
```
Leave it running. It waits for the next print and makes a video at the end. Photos are deleted only after all of them are in the video. `--every 2` takes a photo every second layer, `--keep` keeps the photos.

**In Home Assistant**, replace the two entity names with yours:
```yaml
automation:
  - alias: PrintFerry time-lapse
    triggers:
      - trigger: state
        entity_id: sensor.printer_layer       # the Layer sensor of PrintFerry
    conditions: "{{ trigger.to_state.state.split('/')[0] | int(0) > 0 }}"
    actions:
      - action: camera.snapshot
        target:
          entity_id: camera.printer
        data:
          filename: "/media/timelapse/{{ now().strftime('%Y%m%d-%H%M%S') }}.jpg"   # allow this folder in allowlist_external_dirs
```

### Filament change and power-loss resume (enhanced mode)
- When you press Change filament or the filament runs out, the page guides you step by step. The nozzle cools down after 45 seconds, so press Heat the nozzle before inserting filament.
- Power-loss resume is off by default. Before resuming, the printer checks the file's size, date and 32 places in its content, not the whole file, so don't change files on the card after a power failure.
- In enhanced mode, PrintFerry uses three names in the card's root folder: `XLBUP.TMP` (the upload in progress), `XLBOLD.BAK` (the old version of a file being replaced) and `XLBOLD.TXT` (which file that was). After an interruption, the next upload restores the old version and clears them. Don't give your own files these names, because they would be deleted.

## First hardware test

Use an unimportant SD card, go in order and **stop at the first step that goes wrong**.

**Both modes**
1. Connect without printing. The page shows temperatures, and Settings → Printer shows the right mode.
2. Set the nozzle to 50° and the bed to 40°. Check that they heat up, then turn the heaters off.
3. With the printer idle, unplug and replug the ESP32 three times. The printer must not restart.
4. In enhanced mode, first run Settings → Printer → SD card transfer test. It writes 4 MB and reads it back. **If the content differs, don't upload over WiFi.** Then, in either mode, upload a small file with Upload only. Put the card in a computer and check that the file is complete.
5. Cut the ESP32's power during an upload. The printer must not start printing. After reconnecting, a new upload must work.
6. **Print a small cube and unplug the ESP32 halfway.** The printer must keep printing, and the page must pick the print up again after you plug it back in.
7. Try pause, resume, stop and emergency stop. Also press stop while paused and make sure it doesn't start printing again.
8. Print three small cubes, stop one and check that the other two are fine.

**Enhanced mode only**

9. During an upload, try to attach the SD card from the printer's screen. The printer must refuse, and the upload must finish with the right content.
10. With a card you can afford to lose, cut the ESP32's power during an upload. Afterwards you must be able to attach the card again from the printer's screen, and there must be no half-written file under the name you uploaded.
11. With the nozzle well above the bed, press Raise 0.05 a few times and check the direction before trying Lower.
12. In the nozzle height calibration, go down 1 mm and stop. Check that the nozzle really moved down 1 mm before going on.
13. Do one complete filament change.
14. If you want power-loss resume, test it with a throwaway cube, and press stop once while it heats up.

**When you need them**

15. Calibration wizard: start the test lines, stop halfway and check that the values under Printer settings are the same as before. Then print the whole test.
16. Power off after printing: check the URL with Turn the plug off now. Then print something small and check that the power only goes off after it has cooled down. (Enhanced mode only.)

17. Photos: with Send a test, check that a photo arrives.
18. Queue: add two small files. After the first one, make sure nothing starts until you press the button.
19. Custom button: before using it, try it once with your hand on the power switch.
20. Levelling: turn the printer off and on, print a first layer and check that the bed map says it is in use.

## Troubleshooting

**The page keeps saying the printer isn't connected**
Check that you used the USB/OTG port and not the power port, that the cable carries data, and that the baud rate matches. With TX/RX wires, try swapping the two.

**Uploads are slow in standard mode**
That is the serial port's limit. Raise the baud rate to 250000 in both the firmware and the web page, or turn on Arc fitting in the slicer (the firmware needs `ARC_SUPPORT`) for smaller files. For a big difference you need enhanced mode.

**A file is refused because of a command that can't be used**
Standard mode refuses files containing `M28`, `M29`, `M112`, `M524` and similar commands, because the printer would run them during the upload. Check the start and end G-code in your slicer. Nothing else may send commands to the printer during the upload; disconnect OctoPrint or a computer first.

**The page says a file is still open on the printer**
The ESP32 restarted and can't tell whether a print is paused. Look at the printer. If a print is paused, resume or stop it on the printer's screen. If not, press Nothing is printing.

**The Files page says a file is unfinished or left over**
In standard mode, PrintFerry doesn't delete files by itself, because regular Marlin would do so even if a print had just been started on its screen. Uploading another file doesn't remove it either. Press Delete to remove it. Until then, don't print that file from the printer's screen.

**Can I connect OctoPrint or a computer at the same time?**
Not recommended. Two hosts sending commands confuse each other. Never do it while PrintFerry is uploading in standard mode: if the other host closes the file, the printer runs the lines that are still arriving, so it can heat up and move right away. Disconnect the other host first.

## Limits and safety

- **Don't expose PrintFerry to the internet with a port forward.** It uses unencrypted HTTP on your local network. Use a VPN or Home Assistant from outside.
- The WiFi password is stored in plain text on the board. Clear the settings before giving it away.
- Remote heating is risky. Make sure thermal runaway protection is on in the printer's firmware, and don't print when nobody is home.
- The emergency stop needs a working connection. In real danger, cut the power.
- In standard mode, every line has Marlin's line number and 8-bit checksum. That catches nearly all transfer errors, but it can't prove that the file on the card is identical. If the line is noisy, PrintFerry doesn't start the print by itself. Check the cable and upload again.
- In standard mode, the old file is deleted before a file with the same name is uploaded. If the upload fails, the old one is gone.

## Development

| Path | Content |
|---|---|
| `core/` | Main logic in plain C++, testable on a computer |
| `main/` | USB, UART, network and MQTT on the ESP32 |
| `web/` | Web page without external dependencies; `en.js` is the English dictionary |
| `sim/` | Simulated printer with regular and enhanced Marlin |
| `tests/` | Core and web page tests |
| `tools/` | Time-lapse script for a computer |
| `firmware/` | Marlin patch for enhanced mode |
| `third_party/usb_host_msc` | Espressif component 1.3.1, changed only to report failed unmounts |

Source comments and the [design notes](docs/開發計畫.md) are in Chinese. `XLB` in the code is the internal name of the protocol.

```bash
tests/run.sh file-with-several-parts.gcode    # core tests, needs clang and Node
node tests/en.mjs                             # finds untranslated text
tests/ui.sh  file-with-several-parts.gcode    # web tests, needs Node 22 and Playwright's Chromium (Apple silicon Macs only for now)
```
Slice your own test file with several parts and Exclude objects turned on.

### Ideas for later
- [ ] Hardware tests and results for different mainboards

## Licence

- `firmware/` is derived from [Marlin](https://github.com/MarlinFirmware/Marlin) and licensed under GPL-3.0.
- `third_party/usb_host_msc` comes from Espressif under Apache-2.0; `sim/cJSON.*` is MIT.
- Everything else is licensed under GPL-3.0 too. See [LICENSE](LICENSE).
