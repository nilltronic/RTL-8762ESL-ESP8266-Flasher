# ESP8266 Standalone Web Flasher for SoluM RTL8762ESL ESL Tags

A self-contained Wi-Fi web flasher running on an **ESP8266 (Wemos D1 Mini)** to flash [ATC1441's OpenEPaperLink BLE firmware](https://github.com/atc1441/ATC_RTL_BLE_OEPL) onto **SoluM Newton `RTL8762ESL`** e-paper shelf labels (such as the 5.85" `EL058`) without needing a dedicated USB-to-TTL adapter or PC flashing script.

The ESP8266 hosts a local web UI (`http://192.168.4.1`), stores the required firmware binaries in LittleFS, automatically toggles `DL` and `RST` to enter the RTL8762ESL ROM bootloader, streams the 2nd-stage RAM loader over Hardware UART (`115200` baud), and erases, writes, and CRC16-ARC verifies both flash partitions.

---

## 1. Hardware Wiring (`Wemos D1 Mini` → SoluM Gold Pads)

> ⚠️ **Important Before Wiring:**
> * **Remove the battery pack** from the SoluM ESL tag before connecting wires. The D1 Mini powers the tag directly from its `3V3` pin; leaving coin cells installed puts two power sources in parallel.
> * Ensure **no jumper is connected** between `RST` and `GND` on the Wemos D1 Mini.

### SoluM `RTL8762ESL` 6-Pad Debug Header Layout
Looking at the exposed gold test pads on the back of the SoluM PCB (oriented with 3 pads on the top row and 3 pads on the bottom row):

```text
   Top Row:      [  TX  ]    [  DL  ]    [ VCC  ]
                    │           │           │
                 D7 (RX)       D1          3V3

   Bottom Row:   [ RST  ]    [  RX  ]    [ GND  ]
                    │           │           │
                   D2        D8 (TX)        G
```

### Pin-to-Pin Connection Table

| Wemos D1 Mini Pin | ESP8266 GPIO | SoluM Gold Pad | Pad Position | Direction / Function |
| :--- | :--- | :--- | :--- | :--- |
| **`3V3`** | `3.3V` | **`VCC`** | Top-Right | 3.3V power to SoluM ESL |
| **`G`** | `GND` | **`GND`** | Bottom-Right | Common ground |
| **`D7`** | `GPIO 13` *(HW RX)* | **`TX`** | Top-Left | ESP8266 Hardware UART RX ← SoluM TX |
| **`D8`** | `GPIO 15` *(HW TX)* | **`RX`** | Bottom-Middle | ESP8266 Hardware UART TX → SoluM RX |
| **`D1`** | `GPIO 5` | **`DL`** | Top-Middle | Automatic bootloader-enable signal |
| **`D2`** | `GPIO 4` | **`RST`** | Bottom-Left | Automatic hardware reset pulse |

> **Why `D7` / `D8`?** The sketch calls `Serial.swap()` to route the ESP8266's hardware UART to `D7` (RX) and `D8` (TX), avoiding `SoftwareSerial` timing errors at `115200` baud.

---

## 2. Flashing the Programmer Sketch (One-Time Setup)

1. Open `rtl8762_esp8266_flasher_v3.ino` in the **Arduino IDE**.
2. Configure your board settings under **Tools**:
   * **Board:** `LOLIN(WEMOS) D1 R2 & mini` *(or `NodeMCU 1.0 (ESP-12E Module)`)*
   * **Flash Size:** `4MB (FS:2MB OTA:~1019KB)` *(reserves LittleFS space for the `.bin` files)*
3. Connect the Wemos D1 Mini via USB and click **Upload**.

---

## 3. Uploading Firmware & Flashing an ESL Tag

Once uploaded to the ESP8266, the three `.bin` files stay saved in LittleFS across reboots so you can flash multiple tags in a row without re-uploading them.

1. **Connect to the ESP8266 Wi-Fi AP:**
   * Connect your phone or PC to the Wi-Fi network **`RTL8762-Flasher`** (no password).
   * Open **`http://192.168.4.1`** in your browser.
2. **Upload the 3 Firmware Files** *(skip if already listed under `Stored:`)*:
   * **`RTL8762E_FW_B.bin`** — 2nd-stage RAM bootloader helper
   * **`data_0x801000.bin`** — Factory system calibration & MAC blob (flashed to `0x00801000`)
   * **`ATC_OEPL_BLE_8762_EL058.bin`** — OpenEPaperLink BLE firmware with Realtek MP header (flashed to `0x00832000`)
   * Click **Upload Selected Files**.
3. **Flash the Tag:**
   * Hold or clip the 6 wires onto the SoluM gold pads.
   * Click **Flash Full Firmware Now**.
   * The web console will display progress as it syncs with the ROM bootloader, loads `RTL8762E_FW_B.bin` into RAM, erases/writes/verifies every 4 KB sector, and prints `=== ALL DONE! ===`.
   * *(Optional)* Click **Reset Tag & Capture Boot Log** to view live `115200` baud UART startup logs from the tag in the web monitor.

---

## 4. Disconnecting & Pairing over Bluetooth

1. **Disconnect all 6 wires** from the SoluM gold pads, then **re-insert the tag's battery pack**.
2. Wait ~15 seconds for the e-paper screen to refresh and display its status screen:
   * `BLE Name: RTL_XXXXXX` *(e.g., `RTL_63CA00`)*
   * `MAC: A0:D0:32:XX:XX:XX`
   * Battery voltage & firmware version
3. Open [ATC's BLE Image Uploader](https://atc1441.github.io/ATC_BLE_OEPL_Image_Upload.html) in **Google Chrome** or **Microsoft Edge**, click **Connect**, and search/select your tag's **`RTL_XXXXXX`** device name to upload images directly over Web Bluetooth.
   An alternative experimental uploader with image movement and zoom [In this repo](https://nilltronic.github.io/RTL-8762ESL-ESP8266-Flasher/ATC_BLE_OEPL_Image_Upload_with_move_zoom.html)
