# 強化模式的印表機韌體

這裡是對 [Marlin 2.1.3](https://github.com/MarlinFirmware/Marlin/releases/tag/2.1.3) 正式版的修改檔。**不裝也能用 PrintFerry**，只是會用標準模式。

> [!WARNING]
> 只編譯過一種主機板：**MagicMaker PANDORE V1.0（STM32F407）**，而且還沒有實機驗證。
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

- `MM_PANDORE_USB_SD`：強化模式用，SD 卡可以經 USB 寫入。
- `MM_PANDORE`：同樣的設定，但 SD 卡不能經 USB 寫入。

## 移植到其他主機板
條件：主機板有**原生 USB**（晶片直接接 USB 孔，不是經過 CH340 之類的轉換晶片），而且主機板的 SD 卡槽由主控晶片直接讀取。
Marlin 本來就有 USB 隨身碟編譯環境（名稱含 `_USB_mass_storage` 或 `USB_SD`）的主機板比較容易。

1. 套用修改檔，用自己的設定檔，並在 `Configuration_adv.h` 加上 `#define XLB_LINK`。
2. 修改檔也改了 USB 隨身碟的 SD 卡借出／歸還流程，請用上面那種編譯環境。
3. 照主 README 的「第一次實機測試」全部做一遍，尤其是 SD 卡傳檔測試。
