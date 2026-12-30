#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <Update.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include <WiFiManager.h>

// ================= PHIEN BAN FIRMWARE & GITHUB OTA =================
#define FIRMWARE_VERSION "1.3.0"

// ================= CAU HINH CHAN PHAN CUNG =================
#define I2S_BCLK     16
#define I2S_LRC      15
#define I2S_DOUT     7

#define I2S_MIC_SCK  5
#define I2S_MIC_WS   4
#define I2S_MIC_SD   6

#define BTN_ACTION      0
#define LED_BUILTIN_RGB 48

// ================= BIEN CAU HINH LUU FLASH =================
Preferences prefs;
WebServer   webServer(80);

String deviceName       = "Phòng khách";
String mdnsHost         = "smartvoice";
bool   isMaster         = false;
String serverIP         = "192.168.1.168";
String wakeWord         = "Chào trợ lý";
String voiceRegion      = "nam";
String voiceStyle       = "haihuoc";
int    wifiChannel      = 6;

// Thong so dieu khien am thanh & VAD dong
int    spkVolume        = 80;     // 0 - 100%
int    vadThreshold     = 650;    // 100 - 3000
bool   micMuted         = false;
volatile int currentMicLevel = 0;
String systemStatus     = "Sẵn sàng";
String webLogs          = "";

bool   shouldSaveConfig = false;
volatile bool slaveOtaTrigger = false;

// Thong so thu am
#define SAMPLE_RATE         16000
#define MAX_WAKE_SEC        3
#define MAX_RECORD_SEC      8
#define WAKE_SILENCE_MS     650
#define CMD_SILENCE_MS      1200
#define PRE_ROLL_BYTES      12800

// Ma lenh dac biet qua ESP-NOW
#define OTA_MAGIC_SEQ       0xFFFFFFFF
#define OTA_MAGIC_LEN       999

typedef struct __attribute__((packed)) {
  uint32_t seq;
  uint16_t dataLen;
  uint8_t  audio[240];
} AudioPacket;

uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
AudioPacket txPacket;
uint32_t packetSeq = 0;

QueueHandle_t slaveAudioQueue = nullptr;
uint32_t lastPlayedSeq = 0;

const size_t MAX_RECORD_BYTES = SAMPLE_RATE * 2 * MAX_RECORD_SEC;
const size_t MAX_WAKE_BYTES   = SAMPLE_RATE * 2 * MAX_WAKE_SEC;
uint8_t* recordBuffer  = nullptr;
uint8_t* wakeBuffer    = nullptr;
uint8_t* preRollBuffer = nullptr;
uint8_t* loopChunk     = nullptr;
size_t   preRollIdx    = 0;

I2SClass i2sSpk;
I2SClass i2sMic;

void addLog(String msg) {
  unsigned long sec = millis() / 1000;
  String line = "[" + String(sec) + "s] " + msg + "\n";
  Serial.print(line);
  webLogs += line;
  if (webLogs.length() > 1800) {
    webLogs = webLogs.substring(webLogs.length() - 1500);
  }
}

void setLedColor(uint8_t r, uint8_t g, uint8_t b) {
  neopixelWrite(LED_BUILTIN_RGB, r, g, b);
}

void saveConfigCallback() {
  shouldSaveConfig = true;
}

String makeSafeSlug(String text) {
  text.toLowerCase();
  String slug = "";
  for (size_t i = 0; i < text.length(); i++) {
    char c = text.charAt(i);
    if (isalnum((unsigned char)c)) slug += c;
    else if (c == ' ' || c == '-' || c == '_') slug += '-';
  }
  if (slug.length() == 0) slug = isMaster ? "smartvoice-master" : "smartvoice-slave";
  return slug;
}

String urlEncodeUTF8(String str) {
  String encoded = "";
  char c, code0, code1;
  for (size_t i = 0; i < str.length(); i++) {
    c = str.charAt(i);
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded += c;
    } else if (c == ' ') {
      encoded += "%20";
    } else {
      code1 = (c & 0xf) + '0';
      if ((c & 0xf) > 9) code1 = (c & 0xf) - 10 + 'A';
      c = (c >> 4) & 0xf;
      code0 = c + '0';
      if (c > 9) code0 = c - 10 + 'A';
      encoded += '%'; encoded += code0; encoded += code1;
    }
  }
  return encoded;
}

// ================= DIEU CHINH AM LUONG PHAN MEM =================
void writeSpeakerWithVolume(uint8_t* data, size_t len) {
  if (spkVolume <= 0) return;
  if (spkVolume >= 100) {
    i2sSpk.write(data, len);
    return;
  }
  int16_t tempBuf[120];
  size_t samples = len / 2;
  if (samples > 120) samples = 120;
  int16_t* src = (int16_t*)data;
  for (size_t i = 0; i < samples; i++) {
    tempBuf[i] = (int16_t)((src[i] * spkVolume) / 100);
  }
  i2sSpk.write((uint8_t*)tempBuf, samples * 2);
}

// ================= TU DONG CAP NHAT OTA TU GITHUB =================
void checkGithubOTA() {
  if (WiFi.status() != WL_CONNECTED) return;
  addLog("[OTA] Kiem tra cap nhat tu GitHub...");

  String versionUrl = String("https://github.com") + "/nlgroup6666/smart-voice-esp32/releases/latest/download/version.json";
  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(client, versionUrl);
  http.setTimeout(6000);
  int httpCode = http.GET();

  if (httpCode == 200) {
    String payload = http.getString();
    int vIdx = payload.indexOf("\"version\"");
    int uIdx = payload.indexOf("\"url\"");
    if (vIdx >= 0 && uIdx >= 0) {
      String remoteVer = payload.substring(payload.indexOf(":", vIdx) + 1, payload.indexOf(",", vIdx));
      remoteVer.replace("\"", ""); remoteVer.trim();

      String binUrl = payload.substring(payload.indexOf(":", uIdx) + 1, payload.indexOf("}", uIdx));
      binUrl.replace("\"", ""); binUrl.trim();

      if (remoteVer.length() > 0 && remoteVer != String(FIRMWARE_VERSION) && binUrl.startsWith("https://")) {
        addLog("[OTA] Tai ban moi: " + remoteVer);
        setLedColor(0, 40, 40);
        httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        httpUpdate.update(client, binUrl);
      }
    }
  }
  http.end();
}

void triggerNetworkWideOTA() {
  addLog("[OTA] Phat lenh cap nhat toan nha...");
  AudioPacket otaCmd;
  otaCmd.seq = OTA_MAGIC_SEQ;
  otaCmd.dataLen = OTA_MAGIC_LEN;
  
  for (int i = 0; i < 5; i++) {
    esp_now_send(broadcastAddress, (uint8_t*)&otaCmd, sizeof(AudioPacket));
    delay(40);
  }
  delay(300);
  ESP.restart();
}

// ================= KHOI TAO LOA, MICRO & CHONG VANG =================
void setupI2SSpeaker() {
  i2sSpk.setPins(I2S_BCLK, I2S_LRC, I2S_DOUT, -1);
  if (!i2sSpk.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    addLog("Loi khoi tao Loa I2S!");
  }
}

void setupI2SMic() {
  i2sMic.setPins(I2S_MIC_SCK, I2S_MIC_WS, -1, I2S_MIC_SD);
  if (!i2sMic.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    addLog("Loi khoi tao Micro I2S!");
  }
}

void flushMicAndPreRoll() {
  if (!isMaster) return;
  if (preRollBuffer) {
    memset(preRollBuffer, 0, PRE_ROLL_BYTES);
    preRollIdx = 0;
  }
  uint8_t dummy[240];
  unsigned long flushStart = millis();
  while (millis() - flushStart < 180) {
    i2sMic.readBytes((char*)dummy, 240);
    delay(2);
  }
}

void playBeep(bool broadcastToSlaves = false) {
  int16_t* beepBuf = (int16_t*)malloc(240);
  if (!beepBuf) return;
  for (int i = 0; i < 120; i++) {
    beepBuf[i] = (int16_t)(sin(2.0 * PI * 880.0 * i / SAMPLE_RATE) * 4000);
  }
  for (int j = 0; j < 15; j++) {
    if (broadcastToSlaves && isMaster) {
      txPacket.seq = j;
      txPacket.dataLen = 240;
      memcpy(txPacket.audio, beepBuf, 240);
      esp_now_send(broadcastAddress, (uint8_t*)&txPacket, sizeof(AudioPacket));
    }
    writeSpeakerWithVolume((uint8_t*)beepBuf, 240);
  }
  memset(beepBuf, 0, 240);
  for (int j = 0; j < 4; j++) {
    i2sSpk.write((uint8_t*)beepBuf, 240);
  }
  free(beepBuf);
  flushMicAndPreRoll();
}

void silenceSpeaker() {
  uint8_t* zeros = (uint8_t*)calloc(240, 1);
  if (!zeros) return;
  for (int i = 0; i < 6; i++) {
    i2sSpk.write(zeros, 240);
  }
  free(zeros);
  flushMicAndPreRoll();
}

// ================= GIAO DIEN WEB DASHBOARD HOAN CHINH =================
const char DASHBOARD_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="vi">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>Smart Voice Control Center</title>
  <style>
    :root { --bg: #0b1120; --card: #1e293b; --border: #334155; --primary: #38bdf8; --accent: #10b981; --danger: #ef4444; --text: #f8fafc; --muted: #94a3b8; }
    * { box-sizing: border-box; font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, sans-serif; }
    body { background: var(--bg); color: var(--text); margin: 0; padding: 16px; display: flex; justify-content: center; }
    .container { width: 100%; max-width: 680px; display: flex; flex-direction: column; gap: 16px; }
    .card { background: var(--card); border: 1px solid var(--border); border-radius: 16px; padding: 20px; box-shadow: 0 8px 20px rgba(0,0,0,0.35); }
    .header { display: flex; justify-content: space-between; align-items: center; border-bottom: 1px solid var(--border); padding-bottom: 12px; margin-bottom: 14px; }
    .header h1 { margin: 0; font-size: 1.25rem; color: var(--primary); }
    .badge { background: #0284c7; color: #fff; padding: 4px 10px; border-radius: 20px; font-size: 0.75rem; font-weight: 600; }
    .grid-stats { display: grid; grid-template-columns: repeat(2, 1fr); gap: 10px; font-size: 0.85rem; }
    .stat-box { background: #0f172a; padding: 10px 12px; border-radius: 10px; border: 1px solid #1e293b; }
    .stat-label { color: var(--muted); font-size: 0.75rem; display: block; margin-bottom: 2px; }
    .stat-val { font-weight: 600; color: #e2e8f0; }
    .vu-wrap { margin-top: 12px; background: #0f172a; padding: 10px; border-radius: 10px; }
    .vu-bar-bg { width: 100%; height: 10px; background: #334155; border-radius: 6px; overflow: hidden; margin-top: 6px; position: relative; }
    .vu-bar-fill { height: 100%; width: 0%; background: linear-gradient(90deg, #10b981, #f59e0b, #ef4444); transition: width 0.15s; }
    .vu-thresh { position: absolute; top: 0; bottom: 0; width: 2px; background: #fff; }
    label { display: block; font-size: 0.85rem; font-weight: 600; color: #cbd5e1; margin-bottom: 6px; margin-top: 12px; }
    .vu-thresh { position: absolute; top: 0; bottom: 0; width: 2px; background: #fff; }
    label { display: block; font-size: 0.85rem; font-weight: 600; color: #cbd5e1; margin-bottom: 6px; margin-top: 12px; }
    input[type="text"], input[type="file"], select { width: 100%; padding: 10px 12px; border-radius: 8px; border: 1px solid #475569; background: #0f172a; color: #fff; font-size: 0.9rem; }
    input[type="range"] { width: 100%; accent-color: var(--primary); cursor: pointer; }
    .row-2 { display: grid; grid-template-columns: 1fr 1fr; gap: 12px; }
    .btn-group { display: grid; grid-template-columns: repeat(2, 1fr); gap: 10px; margin-top: 14px; }
    button { padding: 11px 14px; border: none; border-radius: 8px; font-size: 0.9rem; font-weight: 600; cursor: pointer; transition: 0.2s; color: #fff; }
    .btn-primary { background: #0ea5e9; } .btn-primary:hover { background: #0284c7; }
    .btn-green { background: #10b981; } .btn-green:hover { background: #059669; }
    .btn-amber { background: #f59e0b; color: #0f172a; } .btn-amber:hover { background: #d97706; }
    .btn-red { background: #ef4444; } .btn-red:hover { background: #dc2626; }
    .console { background: #020617; color: #34d399; font-family: monospace; font-size: 0.8rem; padding: 12px; border-radius: 10px; height: 150px; overflow-y: auto; white-space: pre-wrap; border: 1px solid #1e293b; margin-top: 8px; }
    .toast { position: fixed; bottom: 20px; right: 20px; background: #10b981; color: #fff; padding: 10px 18px; border-radius: 8px; font-weight: 600; display: none; box-shadow: 0 4px 12px rgba(0,0,0,0.4); z-index: 999; }
  </style>
</head>
<body>
  <div class="container">
    <!-- CARD 1: GIAM SAT TRUC TIEP -->
    <div class="card">
      <div class="header">
        <h1 id="uiTitle">Smart Voice</h1>
        <span class="badge" id="uiVer">v1.3.0</span>
      </div>
      <div class="grid-stats">
        <div class="stat-box"><span class="stat-label">Trạng thái</span><span class="stat-val" id="stStatus">Đang tải...</span></div>
        <div class="stat-box"><span class="stat-label">IP & Kênh Wi-Fi</span><span class="stat-val" id="stNet">-</span></div>
        <div class="stat-box"><span class="stat-label">Sóng Wi-Fi / Nhiệt độ</span><span class="stat-val" id="stSig">-</span></div>
        <div class="stat-box"><span class="stat-label">PSRAM Trống / Uptime</span><span class="stat-val" id="stMem">-</span></div>
      </div>

      <div class="vu-wrap" id="vuSection">
        <div style="display:flex; justify-content:space-between; font-size:0.8rem; color:#cbd5e1;">
          <span>Cảm biến Micro (Mức ồn: <b id="micVal">0</b>)</span>
          <span>Ngưỡng VAD: <b id="vadDisp">650</b></span>
        </div>
        <div class="vu-bar-bg">
          <div class="vu-bar-fill" id="vuFill"></div>
          <div class="vu-thresh" id="vuLine" style="left: 21%;"></div>
        </div>
      </div>
    </div>

    <!-- CARD 2: DIEU KHIEN AM THANH & PHAN CUNG -->
    <div class="card">
      <div class="header"><h1>Điều khiển Âm thanh & Phần cứng</h1></div>
      <label>Âm lượng loa: <span id="volDisp">80</span>%</label>
      <input type="range" id="volSlider" min="0" max="100" value="80" oninput="document.getElementById('volDisp').innerText=this.value" onchange="updateLiveAudio()">

      <div id="masterAudioControls">
        <label>Độ nhạy Micro (Ngưỡng VAD - kéo cao hơn nếu phòng ồn): <span id="vadSliderDisp">650</span></label>
        <input type="range" id="vadSlider" min="100" max="3000" step="50" value="650" oninput="document.getElementById('vadSliderDisp').innerText=this.value" onchange="updateLiveAudio()">
      </div>

      <div class="btn-group">
        <button type="button" class="btn-primary" onclick="sendAction('/api/test-audio')">🔊 Phát loa thử nghiệm</button>
        <button type="button" class="btn-amber" id="btnMute" onclick="toggleMute()">🎙️ Khóa Micro: TẮT</button>
      </div>
    </div>

    <!-- CARD 3: CAU HINH VAI TRO & TRO LY AI -->
    <div class="card">
      <div class="header"><h1>Cấu hình Vai trò & Trợ lý AI</h1></div>
      <form action="/save" method="POST">
        <div class="row-2">
          <div>
            <label>Tên phòng / Định danh</label>
            <input type="text" name="dev_name" id="inName" required>
          </div>
          <div>
            <label>Vai trò thiết bị</label>
            <select name="is_master" id="inRole">
              <option value="1">1 - Master (Trung tâm)</option>
              <option value="0">0 - Slave (Loa phụ)</option>
            </select>
          </div>
        </div>

        <div class="row-2">
          <div>
            <label>IP Ubuntu Server</label>
            <input type="text" name="server_ip" id="inIP" required>
          </div>
          <div>
            <label>Câu đánh thức (Wake Word)</label>
            <input type="text" name="wake_word" id="inWake" required>
          </div>
        </div>

        <div class="row-2">
          <div>
            <label>Giọng đọc vùng miền</label>
            <select name="region" id="inRegion">
              <option value="nam">Miền Nam</option>
              <option value="bac">Miền Bắc</option>
              <option value="trung">Miền Trung</option>
            </select>
          </div>
          <div>
            <label>Phong cách trả lời</label>
            <select name="style" id="inStyle">
              <option value="haihuoc">Hài hước, dí dỏm</option>
              <option value="diudang">Dịu dàng, thân thiện</option>
              <option value="nghiemtuc">Nghiêm túc, ngắn gọn</option>
            </select>
          </div>
        </div>

        <button type="submit" class="btn-green" style="width:100%; margin-top:16px;">💾 Lưu cấu hình & Khởi động lại</button>
      </form>
    </div>

    <!-- CARD 4: CAP NHAT FIRMWARE & BAO TRI -->
    <div class="card">
      <div class="header"><h1>Cập nhật Firmware & Bảo trì</h1></div>
      <form action="/update-bin" method="POST" enctype="multipart/form-data">
        <label>Nạp thủ công file Firmware (.bin)</label>
        <div style="display:flex; gap:8px;">
          <input type="file" name="firmware" accept=".bin" required>
          <button type="submit" class="btn-primary" style="white-space:nowrap;">Nạp ngay</button>
        </div>
      </form>

      <div class="btn-group">
        <button type="button" class="btn-green" id="btnOtaAll" onclick="sendAction('/api/ota-all')">🚀 Cập nhật OTA Toàn nhà</button>
        <button type="button" class="btn-primary" onclick="sendAction('/api/ota-self')">🔄 Kiểm tra OTA GitHub</button>
        <button type="button" class="btn-amber" onclick="sendAction('/api/reboot')">⚡ Khởi động lại</button>
        <button type="button" class="btn-red" onclick="if(confirm('Xóa Wi-Fi hiện tại?')) sendAction('/api/reset-wifi')">🗑️ Đặt lại Wi-Fi</button>
      </div>
    </div>

    <!-- CARD 5: NHAT KY HE THONG -->
    <div class="card">
      <div class="header"><h1>Nhật ký hệ thống (Live Console)</h1></div>
      <div class="console" id="logBox">Đang kết nối nhật ký...</div>
    </div>
  </div>

  <div class="toast" id="toast">Đã cập nhật!</div>

  <script>
    let isMuted = false;
    function showToast(msg) {
      const t = document.getElementById('toast');
      t.innerText = msg; t.style.display = 'block';
      setTimeout(() => t.style.display = 'none', 2500);
    }

    function updateLiveAudio() {
      const vol = document.getElementById('volSlider').value;
      const vad = document.getElementById('vadSlider').value;
      document.getElementById('vadDisp').innerText = vad;
      document.getElementById('vuLine').style.left = Math.min(100, (vad / 3000) * 100) + '%';
      fetch(`/api/audio?vol=${vol}&vad=${vad}`).then(() => showToast('Đã lưu thông số âm thanh'));
    }

    function toggleMute() {
      isMuted = !isMuted;
      fetch(`/api/audio?mute=${isMuted ? 1 : 0}`).then(() => {
        updateMuteUI();
        showToast(isMuted ? 'Đã khóa Micro' : 'Đã mở Micro');
      });
    }

    function updateMuteUI() {
      const btn = document.getElementById('btnMute');
      btn.innerText = isMuted ? '🔇 Khóa Micro: ĐANG KHÓA' : '🎙️ Khóa Micro: TẮT';
      btn.className = isMuted ? 'btn-red' : 'btn-amber';
    }

    function sendAction(url) {
      fetch(url, { method: 'POST' }).then(r => r.text()).then(txt => showToast(txt));
    }

    function loadInitialConfig() {
      fetch('/api/config').then(r => r.json()).then(d => {
        document.getElementById('uiTitle').innerText = d.name + (d.is_master ? ' (Master)' : ' (Slave)');
        document.getElementById('uiVer').innerText = 'v' + d.ver;
        document.getElementById('inName').value = d.name;
        document.getElementById('inRole').value = d.is_master ? '1' : '0';
        document.getElementById('inIP').value = d.server_ip;
        document.getElementById('inWake').value = d.wake_word;
        document.getElementById('inRegion').value = d.region;
        document.getElementById('inStyle').value = d.style;
        document.getElementById('volSlider').value = d.vol;
        document.getElementById('volDisp').innerText = d.vol;
        document.getElementById('vadSlider').value = d.vad;
        document.getElementById('vadSliderDisp').innerText = d.vad;
        document.getElementById('vadDisp').innerText = d.vad;
        document.getElementById('vuLine').style.left = Math.min(100, (d.vad / 3000) * 100) + '%';
        isMuted = d.mute;
        updateMuteUI();

        if (!d.is_master) {
          document.getElementById('vuSection').style.display = 'none';
          document.getElementById('masterAudioControls').style.display = 'none';
          document.getElementById('btnMute').style.display = 'none';
          document.getElementById('btnOtaAll').style.display = 'none';
        }
      });
    }

    function pollTelemetry() {
      fetch('/api/status').then(r => r.json()).then(s => {
    }

    function pollTelemetry() {
      fetch('/api/status').then(r => r.json()).then(s => {
        document.getElementById('stStatus').innerText = s.status;
        document.getElementById('stNet').innerText = s.ip + ' (CH ' + s.ch + ')';
        document.getElementById('stSig').innerText = s.rssi + ' dBm | ' + s.temp + '°C';
        document.getElementById('stMem').innerText = s.psram + ' KB | ' + s.uptime + 's';
        document.getElementById('micVal').innerText = s.mic;
        document.getElementById('vuFill').style.width = Math.min(100, (s.mic / 3000) * 100) + '%';
        const logBox = document.getElementById('logBox');
        if (logBox.innerText !== s.logs) {
          logBox.innerText = s.logs;
          logBox.scrollTop = logBox.scrollHeight;
        }
      }).catch(() => {});
    }

    loadInitialConfig();
    setInterval(pollTelemetry, 1000);
  </script>
</body>
</html>
)rawliteral";

// ================= API XU LY DASHBOARD =================
void setupWebDashboard() {
  webServer.on("/", HTTP_GET, []() {
    webServer.send_P(200, "text/html; charset=UTF-8", DASHBOARD_HTML);
  });

  webServer.on("/api/config", HTTP_GET, []() {
    String json = "{";
    json += "\"name\":\"" + deviceName + "\",";
    json += "\"ver\":\"" + String(FIRMWARE_VERSION) + "\",";
    json += "\"is_master\":" + String(isMaster ? "true" : "false") + ",";
    json += "\"server_ip\":\"" + serverIP + "\",";
    json += "\"wake_word\":\"" + wakeWord + "\",";
    json += "\"region\":\"" + voiceRegion + "\",";
    json += "\"style\":\"" + voiceStyle + "\",";
    json += "\"vol\":" + String(spkVolume) + ",";
    json += "\"vad\":" + String(vadThreshold) + ",";
    json += "\"mute\":" + String(micMuted ? "true" : "false");
    json += "}";
    webServer.send(200, "application/json; charset=UTF-8", json);
  });

  webServer.on("/api/status", HTTP_GET, []() {
    String escapedLogs = webLogs;
    escapedLogs.replace("\\", "\\\\");
    escapedLogs.replace("\"", "\\\"");
    escapedLogs.replace("\n", "\\n");

    String json = "{";
    json += "\"status\":\"" + String(micMuted ? "Đã khóa Micro" : systemStatus) + "\",";
    json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
    json += "\"ch\":" + String(wifiChannel) + ",";
    json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
    json += "\"temp\":" + String((int)temperatureRead()) + ",";
    json += "\"psram\":" + String(ESP.getFreePsram() / 1024) + ",";
    json += "\"uptime\":" + String(millis() / 1000) + ",";
    json += "\"mic\":" + String(currentMicLevel) + ",";
    json += "\"logs\":\"" + escapedLogs + "\"";
    json += "}";
    webServer.send(200, "application/json; charset=UTF-8", json);
  });

  webServer.on("/api/audio", HTTP_GET, []() {
    prefs.begin("voice_cfg", false);
    if (webServer.hasArg("vol")) {
      spkVolume = constrain(webServer.arg("vol").toInt(), 0, 100);
      prefs.putInt("vol", spkVolume);
    }
    if (webServer.hasArg("vad")) {
      vadThreshold = constrain(webServer.arg("vad").toInt(), 100, 4000);
      prefs.putInt("vad", vadThreshold);
    }
    if (webServer.hasArg("mute")) {
      micMuted = (webServer.arg("mute").toInt() == 1);
      prefs.putBool("mute", micMuted);
    }
    prefs.end();
    webServer.send(200, "text/plain", "OK");
  });

  webServer.on("/api/test-audio", HTTP_POST, []() {
    addLog("[TEST] Phat am thanh kiem tra loa...");
    playBeep(true);
    webServer.send(200, "text/plain; charset=UTF-8", "Đã phát âm thanh thử!");
  });

  webServer.on("/api/ota-all", HTTP_POST, []() {
    webServer.send(200, "text/plain; charset=UTF-8", "Đang gửi lệnh cập nhật toàn nhà...");
    delay(300);
    triggerNetworkWideOTA();
  });

  webServer.on("/api/ota-self", HTTP_POST, []() {
    webServer.send(200, "text/plain; charset=UTF-8", "Đang khởi động lại để kiểm tra OTA...");
    delay(500);
    ESP.restart();
  });

  webServer.on("/api/reboot", HTTP_POST, []() {
    webServer.send(200, "text/plain; charset=UTF-8", "Thiết bị đang khởi động lại...");
    delay(500);
    ESP.restart();
  });

  webServer.on("/api/reset-wifi", HTTP_POST, []() {
    webServer.send(200, "text/plain; charset=UTF-8", "Đã xóa Wi-Fi! Kết nối SmartVoice_Setup để cài lại.");
    delay(500);
    WiFiManager wm;
    wm.resetSettings();
    ESP.restart();
  });

  webServer.on("/save", HTTP_POST, []() {
    prefs.begin("voice_cfg", false);
    if (webServer.hasArg("dev_name")) {
      String dn = webServer.arg("dev_name"); dn.trim();
      if (dn.length() > 0) prefs.putString("dev_name", dn);
    }
    if (webServer.hasArg("is_master")) {
      prefs.putBool("is_master", webServer.arg("is_master").toInt() == 1);
    }
    if (webServer.hasArg("server_ip")) {
      String ip = webServer.arg("server_ip"); ip.trim();
      if (ip.length() > 0) prefs.putString("server_ip", ip);
    }
    if (webServer.hasArg("wake_word")) {
      String ww = webServer.arg("wake_word"); ww.trim();
      if (ww.length() > 0) prefs.putString("wake_word", ww);
    }
    if (webServer.hasArg("region")) prefs.putString("region", webServer.arg("region"));
    if (webServer.hasArg("style"))  prefs.putString("style", webServer.arg("style"));
    prefs.end();

    webServer.send(200, "text/html; charset=UTF-8", "<html><head><meta charset='UTF-8'><meta http-equiv='refresh' content='5;url=/'></head><body style='background:#0b1120;color:#fff;font-family:sans-serif;text-align:center;padding-top:50px;'><h3>Đã lưu cấu hình! Thiết bị đang khởi động lại...</h3></body></html>");
    delay(800);
    ESP.restart();
  });

  webServer.on("/update-bin", HTTP_POST, []() {
    webServer.send(200, "text/html; charset=UTF-8", "<html><head><meta charset='UTF-8'><meta http-equiv='refresh' content='8;url=/'></head><body style='background:#0b1120;color:#fff;font-family:sans-serif;text-align:center;padding-top:50px;'><h3>" + String(Update.hasError() ? "Nạp Firmware thất bại!" : "Nạp thành công! Đang khởi động lại...") + "</h3></body></html>");
    delay(800);
    ESP.restart();
  }, []() {
    HTTPUpload& upload = webServer.upload();
    if (upload.status == UPLOAD_FILE_START) {
      setLedColor(0, 40, 40);
      addLog("[OTA] Dang nap file: " + upload.filename);
      Update.begin(UPDATE_SIZE_UNKNOWN);
    } else if (upload.status == UPLOAD_FILE_WRITE) {
      Update.write(upload.buf, upload.currentSize);
    } else if (upload.status == UPLOAD_FILE_END) {
      if (Update.end(true)) addLog("[OTA] Nap thanh cong!");
      else addLog("[OTA] Loi nap file!");
    }
  });

  webServer.begin();
  addLog("[WEB] Dashboard san sang: http://" + WiFi.localIP().toString());
}

// ================= CONG CAU HINH SMART PORTAL =================
void startConfigPortal(bool forcePortal) {
  setLedColor(0, 0, 40);
  WiFiManager wm;
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setCustomHeadElement("<meta charset=\"UTF-8\">");

  prefs.begin("voice_cfg", true);
  String savedName   = prefs.getString("dev_name", "Phòng khách");
  String savedIP     = prefs.getString("server_ip", "192.168.1.168");
  String savedRole   = prefs.getBool("is_master", false) ? "1" : "0";
  String savedWW     = prefs.getString("wake_word", "Chào trợ lý");
  String savedRegion = prefs.getString("region", "nam");
  String savedStyle  = prefs.getString("style", "haihuoc");
  prefs.end();

  WiFiManagerParameter custom_name("name", "Tên phòng (VD: Phòng khách, Phòng ngủ)", savedName.c_str(), 40);
  WiFiManagerParameter custom_role("role", "Vai trò (1 = Master trung tâm, 0 = Slave loa phụ)", savedRole.c_str(), 2);
  WiFiManagerParameter custom_ip("server", "IP Ubuntu Server (Chỉ điền cho Master)", savedIP.c_str(), 30);
  WiFiManagerParameter custom_ww("wake", "Câu đánh thức tiếng Việt có dấu", savedWW.c_str(), 60);
  WiFiManagerParameter custom_region("region", "Giọng vùng miền (bac / trung / nam)", savedRegion.c_str(), 12);
  WiFiManagerParameter custom_style("style", "Phong cách (haihuoc / diudang / nghiemtuc)", savedStyle.c_str(), 15);

  wm.addParameter(&custom_name);
  wm.addParameter(&custom_role);
  wm.addParameter(&custom_ip);
  wm.addParameter(&custom_ww);
  wm.addParameter(&custom_region);
  wm.addParameter(&custom_style);

  bool connected = forcePortal ? wm.startConfigPortal("SmartVoice_Setup") : wm.autoConnect("SmartVoice_Setup");
  if (!connected) {
    delay(1500);
    ESP.restart();
  }

  if (shouldSaveConfig) {
    prefs.begin("voice_cfg", false);
    String dn = String(custom_name.getValue()); dn.trim();
    prefs.putString("dev_name", dn.length() > 0 ? dn : "Phòng khách");
    prefs.putBool("is_master", String(custom_role.getValue()).toInt() == 1);
    prefs.putString("server_ip", custom_ip.getValue());

    String newWW = String(custom_ww.getValue()); newWW.trim();
    prefs.putString("wake_word", newWW.length() > 0 ? newWW : "Chào trợ lý");

    String newReg = String(custom_region.getValue()); newReg.trim(); newReg.toLowerCase();
    prefs.putString("region", (newReg == "bac" || newReg == "trung" || newReg == "nam") ? newReg : "nam");

    String newSty = String(custom_style.getValue()); newSty.trim(); newSty.toLowerCase();
    prefs.putString("style", (newSty == "haihuoc" || newSty == "diudang" || newSty == "nghiemtuc") ? newSty : "haihuoc");
    prefs.end();

    delay(500);
    ESP.restart();
  }
  setLedColor(0, 0, 0);
}

// ================= KIEM TRA WAKE WORD & HOI THOAI =================
bool verifyVietnameseWakeWord(size_t audioBytes) {
  HTTPClient http;
  String encodedWake = urlEncodeUTF8(wakeWord);
  String url = "http://" + serverIP + ":5000/wake?wake=" + encodedWake;
  
  http.begin(url);
  http.addHeader("Content-Type", "application/octet-stream");
  http.setTimeout(5000);

  int httpCode = http.POST(wakeBuffer, audioBytes);
  bool matched = false;
  if (httpCode == 200) {
    String res = http.getString();
    if (res.indexOf("\"matched\":true") >= 0 || res.indexOf("\"matched\": true") >= 0) {
      matched = true;
    }
  }
  http.end();
  http.end();
  return matched;
}

void listenCommandAndRespond();

void processConversation(size_t audioBytes) {
  systemStatus = "Đang hỏi AI...";
  setLedColor(40, 30, 0);
  HTTPClient http;
  String url = "http://" + serverIP + ":5678/webhook/esp32-voice";
  http.begin(url);
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("X-Voice-Region", voiceRegion);
  http.addHeader("X-Voice-Style", voiceStyle);
  
  const char* headerKeys[] = {"X-System-Command"};
  http.collectHeaders(headerKeys, 1);
  http.setTimeout(25000);

  int httpCode = http.POST(recordBuffer, audioBytes);
  bool doOtaAfterSpeech = false;
  bool interruptedByUser = false;

  if (httpCode == 200) {
    systemStatus = "Đang trả lời...";
    String sysCmd = http.header("X-System-Command");
    if (sysCmd == "OTA_UPDATE") {
      doOtaAfterSpeech = true;
    }

    setLedColor(30, 0, 40);
    WiFiClient* stream = http.getStreamPtr();
    uint8_t* headerSkip = (uint8_t*)malloc(44);

    unsigned long startWait = millis();
    while (stream->available() < 44 && millis() - startWait < 3000) delay(5);
    if (stream->available() >= 44 && headerSkip) stream->readBytes(headerSkip, 44);
    if (headerSkip) free(headerSkip);

    packetSeq = 0;

    while (http.connected() || stream->available() > 0) {
      webServer.handleClient();
      if (digitalRead(BTN_ACTION) == LOW) {
        delay(30);
        if (digitalRead(BTN_ACTION) == LOW) {
          interruptedByUser = true;
          while (digitalRead(BTN_ACTION) == LOW) delay(10);
          break;
        }
      }

      if (stream->available() > 0) {
        int len = stream->readBytes(txPacket.audio, 240);
        if (len > 0) {
          txPacket.seq = packetSeq++;
          txPacket.dataLen = len;
          esp_now_send(broadcastAddress, (uint8_t*)&txPacket, sizeof(AudioPacket));
          writeSpeakerWithVolume(txPacket.audio, len);
        }
      } else {
        delay(1);
      }
    }
    silenceSpeaker();
  } else {
    addLog("[ERR] Loi server HTTP: " + String(httpCode));
  }
  http.end();
  setLedColor(0, 0, 0);
  systemStatus = "Sẵn sàng";

  if (interruptedByUser) {
    addLog("[BARGE-IN] Ngat loi tro ly -> Nghe lenh moi");
    listenCommandAndRespond();
    return;
  }

  if (doOtaAfterSpeech) {
    triggerNetworkWideOTA();
  }
}

void listenCommandAndRespond() {
  systemStatus = "Đang nghe lệnh...";
  playBeep(false);
  setLedColor(0, 40, 0);

  size_t totalBytes = 0;
  unsigned long lastVoiceTime = millis();
  bool hasSpoken = false;

  while (totalBytes + 240 <= MAX_RECORD_BYTES) {
    size_t bytesRead = i2sMic.readBytes((char*)(recordBuffer + totalBytes), 240);
    if (bytesRead == 0) {
      delay(2);
      continue;
    }

    int16_t* samples = (int16_t*)(recordBuffer + totalBytes);
    long sum = 0;
    int sampleCount = bytesRead / 2;
    for (int i = 0; i < sampleCount; i++) sum += abs(samples[i]);
    int avgVolume = (sampleCount > 0) ? (sum / sampleCount) : 0;
    currentMicLevel = avgVolume;

    if (avgVolume > vadThreshold) {
      lastVoiceTime = millis();
      hasSpoken = true;
    }

    totalBytes += bytesRead;

    if (hasSpoken && (millis() - lastVoiceTime > CMD_SILENCE_MS)) break;
    if (!hasSpoken && (millis() - lastVoiceTime > 4500)) break;
  }

  if (hasSpoken && totalBytes > SAMPLE_RATE) {
    addLog("[VOICE] Da thu " + String(totalBytes / 32000.0, 1) + "s lenh thoai");
    processConversation(totalBytes);
  } else {
    setLedColor(0, 0, 0);
    systemStatus = "Sẵn sàng";
    flushMicAndPreRoll();
  }
}

// ================= XU LY SLAVE =================
void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  if (!isMaster && len == sizeof(AudioPacket)) {
    AudioPacket *rxPacket = (AudioPacket *)incomingData;
    if (rxPacket->seq == OTA_MAGIC_SEQ && rxPacket->dataLen == OTA_MAGIC_LEN) {
      slaveOtaTrigger = true;
      return;
    }
    if (slaveAudioQueue != nullptr) {
      xQueueSendFromISR(slaveAudioQueue, rxPacket, NULL);
    }
  }
}

void slavePlaybackTask(void *pvParameters) {
  AudioPacket pkt;
  while (true) {
    if (xQueueReceive(slaveAudioQueue, &pkt, portMAX_DELAY) == pdTRUE) {
      if (pkt.seq == 0 || pkt.seq > lastPlayedSeq) {
        lastPlayedSeq = pkt.seq;
        writeSpeakerWithVolume(pkt.audio, pkt.dataLen);
      }
    }
  }
}

// ================= SETUP & LOOP =================
void setup() {
  Serial.begin(115200);
  pinMode(BTN_ACTION, INPUT_PULLUP);
  setupI2SSpeaker();

  prefs.begin("voice_cfg", true);
  bool hasConfig = prefs.isKey("is_master");
  prefs.end();

  if (!hasConfig || digitalRead(BTN_ACTION) == LOW) {
    startConfigPortal(true);
  } else {
    startConfigPortal(false);
  }

  wifiChannel = WiFi.channel();
  if (wifiChannel < 1 || wifiChannel > 13) wifiChannel = 6;

  checkGithubOTA();

  prefs.begin("voice_cfg", true);
  deviceName   = prefs.getString("dev_name", "Phòng khách");
  isMaster     = prefs.getBool("is_master", false);
  serverIP     = prefs.getString("server_ip", "192.168.1.168");
  wakeWord     = prefs.getString("wake_word", "Chào trợ lý");
  voiceRegion  = prefs.getString("region", "nam");
  voiceStyle   = prefs.getString("style", "haihuoc");
  spkVolume    = prefs.getInt("vol", 80);
  vadThreshold = prefs.getInt("vad", 650);
  micMuted     = prefs.getBool("mute", false);
  prefs.end();

  mdnsHost = makeSafeSlug(deviceName);
  MDNS.begin(mdnsHost.c_str());
  addLog("[NET] IP: " + WiFi.localIP().toString() + " | mDNS: http://" + mdnsHost + ".local");
  setupWebDashboard();

  if (isMaster) {
    recordBuffer  = (uint8_t*)ps_malloc(MAX_RECORD_BYTES);
    wakeBuffer    = (uint8_t*)ps_malloc(MAX_WAKE_BYTES);
    preRollBuffer = (uint8_t*)ps_malloc(PRE_ROLL_BYTES);
    loopChunk     = (uint8_t*)malloc(240);

    if (!recordBuffer || !wakeBuffer || !preRollBuffer || !loopChunk) {
      while (1) { setLedColor(40, 0, 0); delay(500); }
    }

    setupI2SMic();
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_channel(wifiChannel, WIFI_SECOND_CHAN_NONE);
    esp_now_init();

    esp_now_peer_info_t peerInfo = {};
    memcpy(peerInfo.peer_addr, broadcastAddress, 6);
    peerInfo.channel = wifiChannel;
    peerInfo.encrypt = false;
    esp_now_add_peer(&peerInfo);

    playBeep(false);
  } else {
    slaveAudioQueue = xQueueCreate(40, sizeof(AudioPacket));
    xTaskCreatePinnedToCore(slavePlaybackTask, "SlaveAudioTask", 4096, NULL, 2, NULL, 1);

    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_channel(wifiChannel, WIFI_SECOND_CHAN_NONE);
    esp_now_init();
    esp_now_register_recv_cb(OnDataRecv);
  }
}

void loop() {
  webServer.handleClient();

  if (!isMaster && slaveOtaTrigger) {
    addLog("[SLAVE] Nhan lenh OTA tu Master -> Khoi dong lai...");
    delay(200);
    ESP.restart();
  }

  if (digitalRead(BTN_ACTION) == LOW) {
    unsigned long pressTime = millis();
    while (digitalRead(BTN_ACTION) == LOW) {
      if (millis() - pressTime > 3000) {
        startConfigPortal(true);
      }
      delay(20);
    }
    if (isMaster && !micMuted && (millis() - pressTime < 3000)) {
      listenCommandAndRespond();
    }
  }

  if (isMaster && !micMuted) {
    size_t bytesRead = i2sMic.readBytes((char*)loopChunk, 240);
    if (bytesRead == 0) {
      delay(2);
      return;
    }

    for (size_t i = 0; i < bytesRead; i++) {
      preRollBuffer[preRollIdx] = loopChunk[i];
      preRollIdx = (preRollIdx + 1) % PRE_ROLL_BYTES;
    }

    int16_t* samples = (int16_t*)loopChunk;
    long sum = 0;
    int sampleCount = bytesRead / 2;
    for (int i = 0; i < sampleCount; i++) sum += abs(samples[i]);
    int avgVolume = (sampleCount > 0) ? (sum / sampleCount) : 0;
    currentMicLevel = avgVolume;

    if (avgVolume > vadThreshold) {
      size_t totalWakeBytes = 0;
      for (size_t i = 0; i < PRE_ROLL_BYTES; i++) {
        wakeBuffer[totalWakeBytes++] = preRollBuffer[(preRollIdx + i) % PRE_ROLL_BYTES];
      }

      unsigned long lastVoice = millis();
      while (totalWakeBytes + 240 <= MAX_WAKE_BYTES) {
        size_t r = i2sMic.readBytes((char*)(wakeBuffer + totalWakeBytes), 240);
        if (r == 0) {
          delay(2);
          continue;
        }
        int16_t* s = (int16_t*)(wakeBuffer + totalWakeBytes);
        long vSum = 0;
        int sCount = r / 2;
        for (int i = 0; i < sCount; i++) vSum += abs(s[i]);
        if (sCount > 0 && (vSum / sCount) > vadThreshold) lastVoice = millis();

        totalWakeBytes += r;
        if (millis() - lastVoice > WAKE_SILENCE_MS) break;
      }

      if (verifyVietnameseWakeWord(totalWakeBytes)) {
        addLog("[WAKE] Khop cau danh thuc: " + wakeWord);
        listenCommandAndRespond();
      } else {
        flushMicAndPreRoll();
      }
    }
  } else {
    currentMicLevel = 0;
    delay(5);
  }
}
