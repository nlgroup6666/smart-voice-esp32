#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <driver/i2s.h>
#include <Preferences.h>
#include <WiFiManager.h>

// ================= PHIEN BAN FIRMWARE & GITHUB OTA =================
#define FIRMWARE_VERSION "1.0.0"
const char* GITHUB_VERSION_URL = "https://github.com";

// ================= CAU HINH CHAN PHAN CUNG =================
#define I2S_SPK_PORT I2S_NUM_1
#define I2S_BCLK     16
#define I2S_LRC      15
#define I2S_DOUT     7

#define I2S_MIC_PORT I2S_NUM_0
#define I2S_MIC_SCK  5
#define I2S_MIC_WS   4
#define I2S_MIC_SD   6

#define BTN_ACTION      0   // Bam 1 lan de noi ngay | Giu >3s mo trang cau hinh
#define LED_BUILTIN_RGB 48  // Den LED RGB bao trang thai

// ================= BIEN CAU HINH LUU FLASH =================
Preferences prefs;
bool   isMaster         = false;
char   serverIP[32]     = "192.168.1.100";
char   wakeWord[64]     = "Chào trợ lý";
char   voiceRegion[16]  = "nam";
char   voiceStyle[16]   = "haihuoc";
int    wifiChannel      = 6;
bool   shouldSaveConfig = false;

// Thong so thu am & VAD
#define SAMPLE_RATE         16000
#define MAX_WAKE_SEC        3
#define MAX_RECORD_SEC      8
#define VAD_THRESHOLD       650
#define WAKE_SILENCE_MS     650
#define CMD_SILENCE_MS      1200

typedef struct __attribute__((packed)) {
  uint32_t seq;
  uint16_t dataLen;
  uint8_t  audio[240];
} AudioPacket;

uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
AudioPacket txPacket;
uint32_t packetSeq = 0;

const size_t MAX_RECORD_BYTES = SAMPLE_RATE * 2 * MAX_RECORD_SEC;
const size_t MAX_WAKE_BYTES   = SAMPLE_RATE * 2 * MAX_WAKE_SEC;
uint8_t* recordBuffer = nullptr;
uint8_t* wakeBuffer   = nullptr;

#define PRE_ROLL_BYTES 12800
uint8_t preRollBuffer[PRE_ROLL_BYTES];
size_t  preRollIdx = 0;

void setLedColor(uint8_t r, uint8_t g, uint8_t b) {
  neopixelWrite(LED_BUILTIN_RGB, r, g, b);
}

void saveConfigCallback() {
  shouldSaveConfig = true;
}

String urlEncodeUTF8(const char* str) {
  String encoded = "";
  char c, code0, code1;
  for (size_t i = 0; str[i] != '\0'; i++) {
    c = str[i];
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

// ================= TU DONG CAP NHAT OTA TU GITHUB =================
void checkGithubOTA() {
  if (WiFi.status() != WL_CONNECTED) return;
  Serial.println("[OTA] Kiem tra cap nhat tu GitHub...");

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(client, GITHUB_VERSION_URL);
  http.setTimeout(5000);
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
        Serial.printf("[OTA] Co ban moi %s -> Dang cap nhat...\n", remoteVer.c_str());
        setLedColor(0, 40, 40);
        httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        httpUpdate.update(client, binUrl);
      }
    }
  }
  http.end();
}

// ================= KHOI TAO LOA & MICRO I2S =================
void setupI2SSpeaker() {
  i2s_config_t spk_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 256,
    .use_apll = false,
    .tx_desc_auto_clear = true
  };
  i2s_pin_config_t spk_pins = {
    .bck_io_num = I2S_BCLK,
    .ws_io_num = I2S_LRC,
    .data_out_num = I2S_DOUT,
    .data_in_num = I2S_PIN_NO_CHANGE
  };
  i2s_driver_install(I2S_SPK_PORT, &spk_config, 0, NULL);
  i2s_set_pin(I2S_SPK_PORT, &spk_pins);
}

void setupI2SMic() {
  i2s_config_t mic_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    .sample_rate = SAMPLE_RATE,
    .bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT,
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,
    .communication_format = I2S_COMM_FORMAT_STAND_I2S,
    .intr_alloc_flags = ESP_INTR_FLAG_LEVEL1,
    .dma_buf_count = 8,
    .dma_buf_len = 256,
    .use_apll = false
  };
  i2s_pin_config_t mic_pins = {
    .bck_io_num = I2S_MIC_SCK,
    .ws_io_num = I2S_MIC_WS,
    .data_out_num = I2S_PIN_NO_CHANGE,
    .data_in_num = I2S_MIC_SD
  };
  i2s_driver_install(I2S_MIC_PORT, &mic_config, 0, NULL);
  i2s_set_pin(I2S_MIC_PORT, &mic_pins);
}

void playBeep() {
  int16_t beepBuf[120];
  for (int i = 0; i < 120; i++) {
    beepBuf[i] = (int16_t)(sin(2.0 * PI * 880.0 * i / SAMPLE_RATE) * 4000);
  }
  size_t written;
  for (int j = 0; j < 15; j++) {
    i2s_write(I2S_SPK_PORT, beepBuf, sizeof(beepBuf), &written, portMAX_DELAY);
  }
  i2s_zero_dma_buffer(I2S_SPK_PORT);
}

// ================= CONG CAU HINH SMART PORTAL CHUAN UTF-8 =================
void startConfigPortal(bool forcePortal) {
  setLedColor(0, 0, 40);
  WiFiManager wm;
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setCustomHeadElement("<meta charset=\"UTF-8\">");

  prefs.begin("voice_cfg", true);
  String savedIP     = prefs.getString("server_ip", "192.168.1.100");
  String savedRole   = prefs.getBool("is_master", false) ? "1" : "0";
  String savedChan   = String(prefs.getInt("channel", 6));
  String savedWW     = prefs.getString("wake_word", "Chào trợ lý");
  String savedRegion = prefs.getString("region", "nam");
  String savedStyle  = prefs.getString("style", "haihuoc");
  prefs.end();

  WiFiManagerParameter custom_role("role", "Vai trò (1 = Master trung tâm, 0 = Slave loa phụ)", savedRole.c_str(), 2);
  WiFiManagerParameter custom_ip("server", "IP Ubuntu Server (Chỉ điền cho Master)", savedIP.c_str(), 30);
  WiFiManagerParameter custom_ww("wake", "Câu đánh thức tiếng Việt có dấu (VD: Chào trợ lý)", savedWW.c_str(), 60);
  WiFiManagerParameter custom_region("region", "Giọng vùng miền (bac / trung / nam)", savedRegion.c_str(), 12);
  WiFiManagerParameter custom_style("style", "Phong cách (haihuoc / diudang / nghiemtuc)", savedStyle.c_str(), 15);
  WiFiManagerParameter custom_chan("chan", "Kênh Wi-Fi Router (Mặc định: 6)", savedChan.c_str(), 3);

  wm.addParameter(&custom_role);
  wm.addParameter(&custom_ip);
  wm.addParameter(&custom_ww);
  wm.addParameter(&custom_region);
  wm.addParameter(&custom_style);
  wm.addParameter(&custom_chan);

  bool connected = forcePortal ? wm.startConfigPortal("SmartVoice_Setup") : wm.autoConnect("SmartVoice_Setup");
  if (!connected) {
    delay(1500);
    ESP.restart();
  }

  if (shouldSaveConfig) {
    prefs.begin("voice_cfg", false);
    prefs.putBool("is_master", String(custom_role.getValue()).toInt() == 1);
    prefs.putString("server_ip", custom_ip.getValue());

    String newWW = String(custom_ww.getValue());
    newWW.trim();
    prefs.putString("wake_word", newWW.length() > 0 ? newWW : "Chào trợ lý");

    String newReg = String(custom_region.getValue());
    newReg.trim(); newReg.toLowerCase();
    prefs.putString("region", (newReg == "bac" || newReg == "trung" || newReg == "nam") ? newReg : "nam");

    String newSty = String(custom_style.getValue());
    newSty.trim(); newSty.toLowerCase();
    prefs.putString("style", (newSty == "haihuoc" || newSty == "diudang" || newSty == "nghiemtuc") ? newSty : "haihuoc");

    int ch = String(custom_chan.getValue()).toInt();
    prefs.putInt("channel", (ch >= 1 && ch <= 13) ? ch : 6);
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
  String url = "http://" + String(serverIP) + ":5000/wake?wake=" + encodedWake;
  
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
  return matched;
}

void processConversation(size_t audioBytes) {
  setLedColor(40, 30, 0);
  HTTPClient http;
  String url = "http://" + String(serverIP) + ":5678/webhook/esp32-voice";
  http.begin(url);
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("X-Voice-Region", String(voiceRegion));
  http.addHeader("X-Voice-Style", String(voiceStyle));
  http.setTimeout(25000);

  int httpCode = http.POST(recordBuffer, audioBytes);

  if (httpCode == 200) {
    setLedColor(30, 0, 40);
    WiFiClient* stream = http.getStreamPtr();
    uint8_t headerSkip[44];

    unsigned long startWait = millis();
    while (stream->available() < 44 && millis() - startWait < 3000) delay(5);
    if (stream->available() >= 44) stream->readBytes(headerSkip, 44);

    packetSeq = 0;
