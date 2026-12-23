#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <LittleFS.h>

// ── Hardware UART Pin Definitions (Wemos D1 Mini after Serial.swap()) ───────
// D7 (GPIO 13) = Hardware UART RX  <-- Connect to SoluM TX pad
// D8 (GPIO 15) = Hardware UART TX  --> Connect to SoluM RX pad
#define PIN_RTL_DL   D1  // Connects to SoluM DL pad
#define PIN_RTL_RST  D2  // Connects to SoluM RST pad

ESP8266WebServer server(80);

// ── RTL8762ESL Protocol Constants (from rtl8762_loader.py) ──────────────────
const uint32_t FW_DOWNLOAD_ADDR = 0x0252C014;
const uint32_t ADDR_SYS_DATA    = 0x00801000;
const uint32_t ADDR_APP_BIN     = 0x00832000;

const uint16_t OP_GET_VERSION   = 0x1001;
const uint16_t OP_SET_ADDR      = 0xFC17;
const uint16_t OP_DOWNLOAD      = 0xFC20;
const uint16_t OP_LAUNCH        = 0xFC62;

const uint8_t  S2_SYNC          = 0x87;
const uint8_t  S2_CMD_HI        = 0x10;
const uint8_t  S2_CMD_INIT      = 0x10;
const uint8_t  S2_CMD_ERASE     = 0x30;
const uint8_t  S2_CMD_WRITE     = 0x32;
const uint8_t  S2_CMD_REBOOT    = 0x41;
const uint8_t  S2_CMD_VERIFY    = 0x50;

const size_t   PAGE_SIZE        = 256;
const size_t   SECTOR_SIZE      = 4096;
const uint16_t PAGES_PER_SECTOR = 16;

String flashLog = "Ready (Hardware UART D7/D8 active).\n";
File uploadFile;

void logMsg(const String &msg) {
  flashLog += msg + "\n";
  if (flashLog.length() > 7000) {
    flashLog = flashLog.substring(flashLog.length() - 6000);
  }
}

uint16_t crc16arc(const uint8_t *data, size_t len) {
  uint16_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++) {
      crc = (crc & 1) ? ((crc >> 1) ^ 0xA001) : (crc >> 1);
    }
  }
  return crc;
}

void flushRtlInput() {
  while (Serial.available()) {
    Serial.read();
    yield();
  }
}

size_t readExact(uint8_t *buf, size_t len, uint32_t timeoutMs) {
  size_t got = 0;
  uint32_t start = millis();
  while (got < len && (millis() - start) < timeoutMs) {
    if (Serial.available()) {
      buf[got++] = Serial.read();
    } else {
      yield();
    }
  }
  return got;
}

// ── Hardware Bootloader Entry (supports both DL=HIGH and DL=LOW polarity) ───
void enterBootloader(bool dlActiveHigh) {
  pinMode(PIN_RTL_DL, OUTPUT);
  pinMode(PIN_RTL_RST, OUTPUT);

  uint8_t dlActive   = dlActiveHigh ? HIGH : LOW;
  uint8_t dlInactive = dlActiveHigh ? LOW  : HIGH;

  // Match rtl8762_loader.py enter_bootloader() sequence
  digitalWrite(PIN_RTL_DL, dlInactive);
  digitalWrite(PIN_RTL_RST, HIGH);
  delay(80);

  digitalWrite(PIN_RTL_DL, dlActive);
  digitalWrite(PIN_RTL_RST, LOW);
  delay(100);

  digitalWrite(PIN_RTL_RST, HIGH);
  delay(250);

  digitalWrite(PIN_RTL_DL, dlInactive);
  flushRtlInput();
}

void releaseBootloaderPins() {
  pinMode(PIN_RTL_DL, INPUT);
  pinMode(PIN_RTL_RST, INPUT);
}

// ── Stage-1: ROM Bootloader HCI Helpers ─────────────────────────────────────
bool sendHciCmd(uint16_t opcode, const uint8_t *params, uint8_t paramLen, uint8_t *retParams = nullptr, uint8_t *retLen = nullptr) {
  uint8_t hdr[4] = {
    0x01,
    (uint8_t)(opcode & 0xFF),
    (uint8_t)(opcode >> 8),
    paramLen
  };
  Serial.write(hdr, 4);
  if (paramLen > 0 && params != nullptr) {
    Serial.write(params, paramLen);
  }
  Serial.flush();

  // Scan up to 32 bytes for 0x04 HCI event header in case of boot noise
  uint8_t first = 0;
  bool gotHdr = false;
  uint32_t t0 = millis();
  int skipped = 0;
  while (millis() - t0 < 1200 && skipped < 32) {
    if (Serial.available()) {
      first = Serial.read();
      if (first == 0x04) { gotHdr = true; break; }
      skipped++;
    } else {
      yield();
    }
  }
  if (!gotHdr) return false;

  uint8_t evHdr[2];
  if (readExact(evHdr, 2, 1200) < 2) return false;
  if (evHdr[0] != 0x0E) return false;

  uint8_t payloadLen = evHdr[1];
  uint8_t payload[64];
  if (payloadLen > sizeof(payload)) return false;
  if (readExact(payload, payloadLen, 1200) < payloadLen) return false;

  uint16_t evOp = payload[1] | (payload[2] << 8);
  uint8_t status = payload[3];
  if (evOp != opcode || status != 0x00) return false;

  if (retParams && retLen) {
    *retLen = (payloadLen > 4) ? (payloadLen - 4) : 0;
    if (*retLen > 0) memcpy(retParams, &payload[4], *retLen);
  }
  return true;
}

bool loadStage1(const char *fwPath) {
  File f = LittleFS.open(fwPath, "r");
  if (!f) {
    logMsg("ERROR: Missing " + String(fwPath));
    return false;
  }
  size_t fwSize = f.size();
  if (fwSize < 24) {
    f.close();
    logMsg("ERROR: FW_B too small");
    return false;
  }

  uint8_t hdr24[24];
  f.read(hdr24, 24);
  uint32_t thumbPtr = hdr24[15] | (hdr24[16] << 8) | (hdr24[17] << 16) | (hdr24[18] << 24);
  uint32_t execAddr = thumbPtr & ~0x0FUL;
  uint8_t launchParams[9];
  launchParams[0] = execAddr & 0xFF;
  launchParams[1] = (execAddr >> 8) & 0xFF;
  launchParams[2] = (execAddr >> 16) & 0xFF;
  launchParams[3] = (execAddr >> 24) & 0xFF;
  memcpy(&launchParams[4], &hdr24[19], 5);
  f.seek(0);

  // Try syncing: first without reset (in case already in BL), then DL=HIGH, then DL=LOW
  bool synced = false;
  for (int attempt = 1; attempt <= 12; attempt++) {
    if (attempt == 1) {
      logMsg("Checking if ROM bootloader is already active...");
      flushRtlInput();
    } else {
      bool tryHigh = (attempt % 2 == 0);
      logMsg("Resetting with DL=" + String(tryHigh ? "HIGH (3.3V)" : "LOW (GND)") + " (attempt " + String(attempt) + "/12)...");
      enterBootloader(tryHigh);
    }

    uint8_t ret[16], rLen = 0;
    if (sendHciCmd(OP_GET_VERSION, nullptr, 0, ret, &rLen)) {
      uint16_t chipId = (rLen >= 8) ? (ret[6] | (ret[7] << 8)) : 0;
      logMsg("ROM Sync OK! Chip ID: 0x" + String(chipId, HEX));
      synced = true;
      break;
    }
    delay(150);
  }

  if (!synced) {
    f.close();
    logMsg("ERROR: No response from RTL8762ESL. Verify: D7->TX, D8->RX, D1->DL, D2->RST, 3V3->VCC, G->GND.");
    return false;
  }

  uint8_t addrParam[4] = {
    (uint8_t)(FW_DOWNLOAD_ADDR & 0xFF),
    (uint8_t)((FW_DOWNLOAD_ADDR >> 8) & 0xFF),
    (uint8_t)((FW_DOWNLOAD_ADDR >> 16) & 0xFF),
    (uint8_t)((FW_DOWNLOAD_ADDR >> 24) & 0xFF)
  };
  if (!sendHciCmd(OP_SET_ADDR, addrParam, 4)) {
    f.close();
    logMsg("ERROR: OP_SET_ADDR failed");
    return false;
  }
  delay(100);
  flushRtlInput();

  logMsg("Uploading 2nd-stage loader (" + String(fwSize) + " bytes)...");
  uint8_t pktBuf[253];
  uint8_t idx = 0;
  size_t sent = 0;
  while (sent < fwSize) {
    size_t chunkLen = min((size_t)252, fwSize - sent);
    pktBuf[0] = idx;
    f.read(&pktBuf[1], chunkLen);

    uint8_t ret[8], rLen = 0;
    if (!sendHciCmd(OP_DOWNLOAD, pktBuf, chunkLen + 1, ret, &rLen)) {
      f.close();
      logMsg("ERROR: Download failed at chunk " + String(idx));
      return false;
    }
    sent += chunkLen;
    idx++;
    yield();
  }
  f.close();
  logMsg("2nd-stage upload complete. Launching...");

  if (!sendHciCmd(OP_LAUNCH, launchParams, 9)) {
    logMsg("ERROR: OP_LAUNCH failed");
    return false;
  }

  uint8_t syncByte = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < 3000) {
    if (Serial.available()) {
      syncByte = Serial.read();
      if (syncByte == S2_SYNC) break;
    }
    yield();
  }
  if (syncByte != S2_SYNC) {
    logMsg("ERROR: 2nd-stage loader did not send ready packet");
    return false;
  }
  uint8_t readyRest[78];
  readExact(readyRest, 78, 1000);
  logMsg("2nd-stage loader running!");
  return true;
}

// ── Stage-2: Flash Protocol Helpers ─────────────────────────────────────────
bool s2RecvAck(uint8_t expectedCmd, uint32_t timeoutMs) {
  uint32_t t0 = millis();
  uint8_t b = 0;
  bool found = false;
  while (millis() - t0 < timeoutMs) {
    if (Serial.available()) {
      b = Serial.read();
      if (b == S2_SYNC) { found = true; break; }
    } else {
      yield();
    }
  }
  if (!found) return false;

  uint8_t buf[10];
  buf[0] = S2_SYNC;
  if (readExact(&buf[1], 9, timeoutMs) < 9) return false;
  if (buf[1] != expectedCmd) return false;

  uint16_t expCrc = crc16arc(buf, 8);
  uint16_t actCrc = buf[8] | (buf[9] << 8);
  if (expCrc != actCrc) return false;
  if (buf[4] || buf[5] || buf[6] || buf[7]) return false;
  return true;
}

bool s2Connect() {
  uint8_t body[8] = { S2_SYNC, S2_CMD_INIT, S2_CMD_HI, 0x00, 0xC2, 0x01, 0x00, 0xFF };
  uint16_t crc = crc16arc(body, 8);
  Serial.write(body, 8);
  Serial.write((uint8_t)(crc & 0xFF));
  Serial.write((uint8_t)(crc >> 8));
  Serial.flush();
  return s2RecvAck(S2_CMD_INIT, 3000);
}

bool s2WriteBinary(uint32_t startAddr, const char *binPath) {
  File f = LittleFS.open(binPath, "r");
  if (!f) {
    logMsg("ERROR: Missing " + String(binPath));
    return false;
  }
  size_t fileSize = f.size();
  size_t numSectors = (fileSize + SECTOR_SIZE - 1) / SECTOR_SIZE;
  logMsg("Flashing " + String(binPath) + " (" + String(fileSize) + " B, " + String(numSectors) + " sectors) @ 0x" + String(startAddr, HEX));

  static uint8_t sectorBuf[SECTOR_SIZE];

  for (size_t s = 0; s < numSectors; s++) {
    uint32_t addr = startAddr + (s * SECTOR_SIZE);
    uint32_t pageAddr = addr / PAGE_SIZE;

    memset(sectorBuf, 0xFF, SECTOR_SIZE);
    size_t n = f.read(sectorBuf, SECTOR_SIZE);
    (void)n;

    uint8_t eraseHdr[11] = {
      S2_SYNC, S2_CMD_ERASE, S2_CMD_HI, 0x00,
      (uint8_t)(pageAddr & 0xFF), (uint8_t)((pageAddr >> 8) & 0xFF),
      (uint8_t)((pageAddr >> 16) & 0xFF), (uint8_t)((pageAddr >> 24) & 0xFF),
      (uint8_t)(PAGES_PER_SECTOR & 0xFF), (uint8_t)(PAGES_PER_SECTOR >> 8),
      0x00
    };
    uint16_t eCrc = crc16arc(eraseHdr, 11);
    Serial.write(eraseHdr, 11);
    Serial.write((uint8_t)(eCrc & 0xFF));
    Serial.write((uint8_t)(eCrc >> 8));
    Serial.flush();
    if (!s2RecvAck(S2_CMD_ERASE, 5000)) {
      f.close();
      logMsg("ERROR: Erase failed at sector " + String(s));
      return false;
    }

    uint8_t writeHdr[11] = {
      S2_SYNC, S2_CMD_WRITE, S2_CMD_HI, 0x00,
      (uint8_t)(pageAddr & 0xFF), (uint8_t)((pageAddr >> 8) & 0xFF),
      (uint8_t)((pageAddr >> 16) & 0xFF), (uint8_t)((pageAddr >> 24) & 0xFF),
      (uint8_t)(PAGES_PER_SECTOR & 0xFF), (uint8_t)(PAGES_PER_SECTOR >> 8),
      0x00
    };
    uint16_t wCrc = 0;
    for (int i = 0; i < 11; i++) {
      wCrc ^= writeHdr[i];
      for (int b = 0; b < 8; b++) wCrc = (wCrc & 1) ? ((wCrc >> 1) ^ 0xA001) : (wCrc >> 1);
    }
    for (size_t i = 0; i < SECTOR_SIZE; i++) {
      wCrc ^= sectorBuf[i];
      for (int b = 0; b < 8; b++) wCrc = (wCrc & 1) ? ((wCrc >> 1) ^ 0xA001) : (wCrc >> 1);
    }
    Serial.write(writeHdr, 11);
    Serial.write(sectorBuf, SECTOR_SIZE);
    Serial.write((uint8_t)(wCrc & 0xFF));
    Serial.write((uint8_t)(wCrc >> 8));
    Serial.flush();
    if (!s2RecvAck(S2_CMD_WRITE, 10000)) {
      f.close();
      logMsg("ERROR: Write failed at sector " + String(s));
      return false;
    }

    uint16_t dataCrc = crc16arc(sectorBuf, SECTOR_SIZE);
    uint8_t verBody[13] = {
      S2_SYNC, S2_CMD_VERIFY, S2_CMD_HI, 0x00,
      (uint8_t)(pageAddr & 0xFF), (uint8_t)((pageAddr >> 8) & 0xFF),
      (uint8_t)((pageAddr >> 16) & 0xFF), (uint8_t)((pageAddr >> 24) & 0xFF),
      (uint8_t)(PAGES_PER_SECTOR & 0xFF), (uint8_t)(PAGES_PER_SECTOR >> 8),
      0x00,
      (uint8_t)(dataCrc & 0xFF), (uint8_t)(dataCrc >> 8)
    };
    uint16_t vCrc = crc16arc(verBody, 13);
    Serial.write(verBody, 13);
    Serial.write((uint8_t)(vCrc & 0xFF));
    Serial.write((uint8_t)(vCrc >> 8));
    Serial.flush();
    if (!s2RecvAck(S2_CMD_VERIFY, 3000)) {
      f.close();
      logMsg("ERROR: Verify failed at sector " + String(s));
      return false;
    }

    if ((s % 4 == 0) || (s + 1 == numSectors)) {
      logMsg("  Sector " + String(s + 1) + "/" + String(numSectors) + " OK");
    }
    yield();
  }

  f.close();
  return true;
}

void s2RebootNormal() {
  releaseBootloaderPins();
  delay(50);
  uint8_t body[4] = { S2_SYNC, S2_CMD_REBOOT, S2_CMD_HI, 0x00 };
  uint16_t crc = crc16arc(body, 4);
  Serial.write(body, 4);
  Serial.write((uint8_t)(crc & 0xFF));
  Serial.write((uint8_t)(crc >> 8));
  Serial.flush();
  s2RecvAck(S2_CMD_REBOOT, 1500);
  logMsg("Reboot command sent! Check your 5.85\" screen.");
}

// ── Web Interface ───────────────────────────────────────────────────────────
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html>
<head>
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>RTL8762ESL Hardware UART Flasher</title>
  <style>
    body{font-family:sans-serif;background:#111;color:#eee;max-width:600px;margin:20px auto;padding:15px}
    .card{background:#1e1e1e;padding:15px;border-radius:8px;margin-bottom:15px}
    button{background:#2ea043;color:#fff;border:none;padding:12px 18px;border-radius:6px;font-size:16px;cursor:pointer;width:100%}
    button:hover{background:#3fb950}
    pre{background:#000;color:#0f0;padding:10px;border-radius:6px;height:260px;overflow-y:auto;font-size:12px;white-space:pre-wrap}
    input[type=file]{margin:6px 0 12px 0;width:100%}
    .wire{font-size:13px;color:#ccc;line-height:1.5}
  </style>
</head>
<body>
  <h2>RTL8762ESL SoluM Flasher (v2 HW UART)</h2>
  <div class="card wire">
    <b>Wiring (D1 Mini &rarr; SoluM Gold Pads):</b><br>
    <b>D7</b> (HW RX) &rarr; SoluM <b>TX</b> &nbsp;|&nbsp; <b>D8</b> (HW TX) &rarr; SoluM <b>RX</b><br>
    <b>D1</b> &rarr; SoluM <b>DL</b> &nbsp;|&nbsp; <b>D2</b> &rarr; SoluM <b>RST</b> &nbsp;|&nbsp; <b>3V3</b> &rarr; <b>VCC</b> &nbsp;|&nbsp; <b>G</b> &rarr; <b>GND</b>
  </div>

  <div class="card">
    <h3>1. Upload Firmware Files (Already saved if shown below)</h3>
    <form method="POST" action="/upload" enctype="multipart/form-data">
      <label><b>RTL8762E_FW_B.bin</b>:</label>
      <input type="file" name="fw_b" accept=".bin">
      <label><b>data_0x801000.bin</b>:</label>
      <input type="file" name="sys_bin" accept=".bin">
      <label><b>ATC_OEPL_BLE_8762_EL058.bin</b>:</label>
      <input type="file" name="app_bin" accept=".bin">
      <button type="submit">Upload Selected Files</button>
    </form>
  </div>

  <div class="card">
    <h3>2. Flash SoluM ESL Tag</h3>
    <p id="files" style="font-size:13px;color:#aaa">Checking stored files...</p>
    <button onclick="startFlash()">Flash Full Firmware Now</button>
    <pre id="log">Loading...</pre>
  </div>

  <script>
    function refresh(){
      fetch('/status').then(r=>r.json()).then(d=>{
        document.getElementById('files').innerText='Stored: '+d.files;
        let el=document.getElementById('log');
        el.innerText=d.log; el.scrollTop=el.scrollHeight;
      });
    }
    function startFlash(){
      fetch('/flash',{method:'POST'});
    }
    setInterval(refresh,1000); refresh();
  </script>
</body>
</html>
)rawliteral";

void handleUpload() {
  HTTPUpload &up = server.upload();
  if (up.status == UPLOAD_FILE_START) {
    String targetName;
    if (up.name == "fw_b") targetName = "/RTL8762E_FW_B.bin";
    else if (up.name == "sys_bin") targetName = "/data_0x801000.bin";
    else if (up.name == "app_bin") targetName = "/ATC_OEPL_BLE_8762_EL058.bin";
    if (targetName.length() > 0 && up.filename.length() > 0) {
      uploadFile = LittleFS.open(targetName, "w");
      logMsg("Uploading " + targetName + "...");
    }
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (uploadFile) uploadFile.write(up.buf, up.currentSize);
  } else if (up.status == UPLOAD_FILE_END) {
    if (uploadFile) {
      uploadFile.close();
      logMsg("Saved (" + String(up.totalSize) + " bytes)");
    }
  }
}

void setup() {
  releaseBootloaderPins();
  Serial.begin(115200);
  delay(100);
  // Swap hardware UART to D7 (RX) and D8 (TX) for rock-solid 115200 baud
  Serial.swap();

  LittleFS.begin();

  WiFi.mode(WIFI_AP);
  WiFi.softAP("RTL8762-Flasher");

  server.on("/", HTTP_GET, []() {
    server.send_P(200, "text/html", INDEX_HTML);
  });

  server.on("/upload", HTTP_POST, []() {
    server.sendHeader("Location", "/");
    server.send(303);
  }, handleUpload);

  server.on("/status", HTTP_GET, []() {
    String fileList = "";
    Dir dir = LittleFS.openDir("/");
    while (dir.next()) {
      fileList += dir.fileName() + " (" + String(dir.fileSize()) + "B) ";
    }
    if (fileList == "") fileList = "None";
    String escaped = flashLog;
    escaped.replace("\\", "\\\\");
    escaped.replace("\"", "\\\"");
    escaped.replace("\n", "\\n");
    server.send(200, "application/json", "{\"files\":\"" + fileList + "\",\"log\":\"" + escaped + "\"}");
  });

  server.on("/flash", HTTP_POST, []() {
    server.send(200, "text/plain", "Started");
    flashLog = "";
    logMsg("=== Starting Full RTL8762ESL Flash (HW UART) ===");
    if (!loadStage1("/RTL8762E_FW_B.bin")) return;
    if (!s2Connect()) { logMsg("ERROR: Stage-2 flash connect failed"); return; }
    logMsg("Stage-2 flash connected!");
    if (!s2WriteBinary(ADDR_SYS_DATA, "/data_0x801000.bin")) return;
    if (!s2WriteBinary(ADDR_APP_BIN, "/ATC_OEPL_BLE_8762_EL058.bin")) return;
    s2RebootNormal();
    logMsg("=== ALL DONE! ===");
  });

  server.begin();
}

void loop() {
  server.handleClient();
}
