# 強化模式的印表機韌體

[English](README.md) | 繁體中文

這裡是對 [Marlin 2.1.3](https://github.com/MarlinFirmware/Marlin/releases/tag/2.1.3) 正式版的修改檔。**不裝也能用 PrintFerry**，只是會用標準模式。

> [!WARNING]
> 這是為 **MagicMaker PANDORE V1.0（STM32F407）** 做的，還沒有實機驗證；另外有兩種主機板試編過。
> 其他主機板要自己移植。刷錯韌體可能讓印表機無法開機或加熱異常，請先備份原廠韌體。

| 檔案 | 內容 |
|---|---|
| `marlin-2.1.3-printferry.patch` | 修改檔：PrintFerry 功能、PANDORE 主機板定義、繁體中文 |
| `pandore/Configuration.h`、`Configuration_adv.h`、`config.ini` | 小魯班 125（12V、接近開關調平）的設定範例，三個要一起用 |
| `pandore/_Bootscreen.h` | 這台機器的開機畫面 |
| `LICENSE` | GPL-3.0 |

## 編譯（PANDORE）
```bash
git clone --depth 1 -b 2.1.3 https://github.com/MarlinFirmware/Marlin.git
cd Marlin
git apply --whitespace=nowarn ../printferry/firmware/marlin-2.1.3-printferry.patch
cp ../printferry/firmware/pandore/* Marlin/
pio run -e MM_PANDORE_USB_SD
```
要先安裝 [PlatformIO](https://platformio.org/)。編譯時 `config.ini` 會覆蓋兩個 `Configuration` 檔裡的同名設定，所以改設定時先看 `config.ini`。
刷之前請核對電壓、行程、馬達方向和溫度感測器是不是和你的機器一樣。

> [!IMPORTANT]
> **更新會清掉印表機裡存的設定**，因為 PANDORE 的範例從 3 × 3 點改成量 4 × 4 點。更新前先送出 `M503`，把回答存下來。更新後把步進值、PID 和 Z 偏移填回去，用 `M500` 存檔，再校正噴頭高度並做一次自動調平，才開始列印。PrintFerry 的備份不包含這些數值。

- `MM_PANDORE_USB_SD`：強化模式用，SD 卡可以經 USB 寫入。
- `MM_PANDORE`：同樣的設定，但 SD 卡不能經 USB 寫入。

## 修改檔改了什麼

| 部分 | 修改內容 | 主要檔案（在 `Marlin/src/`） |
|---|---|---|
| PrintFerry 指令 | 新增 `M7991`～`M7999`，會先確認印表機的狀態再動作：檔案大小相同才開始列印、只對指定的那次列印下指令、回報狀態、床面校正、斷電前安全停機 | `feature/xlb_link.*`、`gcode/gcode.*` |
| 共用 SD 卡 | 同一時間只有一邊能用卡片。`M22 H` 借給 ESP32，`M21 H` 收回，列印中會拒絕 | `HAL/STM32/sd/msc_sd.*`、`sd/cardreader.*`、`gcode/sd/M21_M22.cpp` |
| 壞掉的行 | PrintFerry 送的每一行都有檢查碼。線接觸不良、把兩個半行接在一起時，印表機會直接忽略 | `feature/xlb_frame.h`、`feature/e_parser.*`、`gcode/queue.cpp` |
| 停止、暫停、換線 | 停止和回答可以指定是哪一次列印、哪一個問題，晚到的不會影響下一個 | `feature/e_parser.*`、`feature/pause.*`、`feature/host_actions.*`、`gcode/sd/M524.cpp`、`gcode/host/M876.cpp` |
| 斷電續印 | 檔案換過就不接續 | `feature/powerloss.*`、`sd/SdBaseFile.*` |
| 修正 | 有存過調平資料時，開機後自動套用（bilinear 調平，要有 `XLB_LINK`）；檢查存檔時不會動到使用中的網格；確認設定真的有存進去、`M486` 不理會超出範圍的零件編號、PID 校正中也能緊急停止 | `module/settings.*`、`gcode/feature/cancel/M486.cpp`、`module/temperature.cpp` |
| 把設定存在晶片 Flash 的 STM32 主機板 | 存到一半斷電時，沿用上一次的設定，不會變回預設值。例外：大約每存 32 次要先清空一次（約一秒），剛好在這時斷電，設定會消失；剛好在寫最後 4 個位元組時斷電，極少數情況也會。發生時要重新校正 | `HAL/STM32/eeprom/eeprom_flash.cpp` |
| 只給 PANDORE | 腳位、主機板定義、編譯環境 | `pins/stm32f4/pins_MM_PANDORE.h`、`ini/stm32f4.ini`、`buildroot/…/MARLIN_MM_PANDORE` |
| 螢幕 | 繁體中文，以及主選單的順序。**選單順序在每種主機板都會變** | `lcd/` |

新指令要有 `XLB_LINK` 才會編進去；共用 SD 卡、停止和其他修正則一定會生效。所有指令的說明在 `feature/xlb_link.h` 開頭。

## 移植到其他主機板

### 1. 先看主機板能不能用
下面每一項都要有：
- **原生 USB**：主控晶片直接接到 USB 孔。用 CH340、CP2102 或 FTDI 晶片的主機板不行，請用標準模式。
- **SD 卡槽在主機板上**，由主控晶片直接讀取。螢幕上的卡槽不行。
- 有可以把 SD 卡經 USB 分享的編譯環境，內容含有 `-DUSBD_USE_CDC_MSC`。
- 有調平感測器，和使用 Marlin 選單的螢幕。

| 主機板 | Marlin 2.1.3 的編譯環境 | 用這個修改檔試過 |
|---|---|---|
| MagicMaker PANDORE V1.0 | `MM_PANDORE_USB_SD` | 可以編譯 |
| BTT SKR 2（STM32F407） | `STM32F407VG_btt_USB` | 可以編譯 |
| MKS Robin Nano V3 | `mks_robin_nano_v3_usb_flash_drive_msc` | 可以編譯 |
| BTT SKR 2（STM32F429） | `STM32F429VG_btt_USB` | 沒試過 |
| BTT Octopus（STM32F446） | `STM32F446ZE_btt_usb_flash_drive` | 沒試過 |
| MKS Monster8、Eagle | `mks_monster8_usb_flash_drive_msc`、`mks_eagle_usb_flash_drive_msc` | 沒試過 |

「可以編譯」是指打開下面的選項後編得過，**全部都還沒有在實機上跑過**。其他主機板請查 `ini/stm32f1.ini` 和 `ini/stm32f4.ini`。STM32F103 的主機板空間可能不夠。

### 2. 套用修改檔
```bash
git clone --depth 1 -b 2.1.3 https://github.com/MarlinFirmware/Marlin.git
cd Marlin
git apply --whitespace=nowarn ../printferry/firmware/marlin-2.1.3-printferry.patch
```
修改檔只適用 **2.1.3**。把你這台印表機、同一版的 `Configuration.h` 和 `Configuration_adv.h` 放進 `Marlin/`。**不要複製 `pandore/` 裡的檔案**，那是另一台印表機的設定。

### 3. 打開選項
拿掉每個選項前面的 `//`，`XLB_LINK` 那一行要自己加：

```cpp
// Configuration.h
#define SERIAL_PORT -1                 // 主機板的原生 USB
#define SDSUPPORT
#define EEPROM_SETTINGS
#define AUTO_BED_LEVELING_BILINEAR     // 還有你的調平感測器設定
#define RESTORE_LEVELING_AFTER_G28     // 歸零後維持調平
#define NOZZLE_PARK_FEATURE

// Configuration_adv.h
#define XLB_LINK                       // 自己加這一行：打開 PrintFerry 指令
#define SDCARD_CONNECTION ONBOARD      // 主機板上的卡槽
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

必要的選項少了一個，編譯會停下來並說出是哪一個，例如 `XLB_LINK requires EMERGENCY_PARSER.`。斷料感測器可有可無。要用校正精靈的話，再加上[主 README](../README.zh-TW.md#3-打開選項) 裡的選項。

### 4. 編譯、更新、檢查
```bash
pio run -e STM32F407VG_btt_USB        # 換成你的主機板的環境
```
1. 照主機板的說明更新韌體，再[重設存過的設定](../README.zh-TW.md#5-更新之後)。
2. 用電腦接印表機的 USB 孔，開啟序列埠終端機（PrintFerry 的「控制」頁會擋下這些指令）。送出 `M7999 T1`。回答開頭是 `XLB t=1 v=3`，就代表修改有生效。`v=2` 是 PrintFerry 0.5.0 的版本，還能用，但請找時間更新：線接觸不良時，送到一半的停止指令可能會停掉下一次列印。**請先更新 ESP32**：0.5.0 的 PrintFerry 不能和 `v=3` 的印表機連線。
3. 送出 `M22 H`，電腦上應該會出現 SD 卡的隨身碟。在電腦上退出它，再送 `M21 H`，印表機應該又讀得到卡片。
4. 接上 PrintFerry，「設定 → 印表機」應該顯示強化模式。
5. 把[第一次實機測試](../README.zh-TW.md#第一次實機測試)全部做一遍，尤其是 SD 卡傳檔測試。

### 用其他版本的 Marlin
修改檔沒辦法直接套用。可以用 `git apply --reject`，再手動處理 `.rej` 檔，先從共用 SD 卡的部分開始。**不要為了編譯成功就跳過其中一段**：Marlin 和 ESP32 同時使用卡片，可能會弄壞裡面的資料。
