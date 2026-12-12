#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include <WiFiManager.h>

// ================= PHIEN BAN FIRMWARE & GITHUB OTA =================
#define FIRMWARE_VERSION "1.0.1"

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
bool   isMaster         = false;
String serverIP         = "192.168.1.100";
String wakeWord         = "Chào trợ lý";
String voiceRegion      = "nam";
String voiceStyle       = "haihuoc";
int    wifiChannel      = 6;
bool   shouldSaveConfig = false;
volatile bool slaveOtaTrigger = false;

// Thong so thu am & VAD
#define SAMPLE_RATE         16000
#define MAX_WAKE_SEC        3
#define MAX_RECORD_SEC      8
#define VAD_THRESHOLD       650
#define WAKE_SILENCE_MS     650
#define CMD_SILENCE_MS      1200
#define PRE_ROLL_BYTES      12800

// Ma lenh dac biet qua ESP-NOW de kich hoat OTA toan bo Slave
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

const size_t MAX_RECORD_BYTES = SAMPLE_RATE * 2 * MAX_RECORD_SEC;
const size_t MAX_WAKE_BYTES   = SAMPLE_RATE * 2 * MAX_WAKE_SEC;
uint8_t* recordBuffer  = nullptr;
uint8_t* wakeBuffer    = nullptr;
uint8_t* preRollBuffer = nullptr;
uint8_t* loopChunk     = nullptr;
size_t   preRollIdx    = 0;

I2SClass i2sSpk;
I2SClass i2sMic;

void setLedColor(uint8_t r, uint8_t g, uint8_t b) {
  neopixelWrite(LED_BUILTIN_RGB, r, g, b);
}

void saveConfigCallback() {
  shouldSaveConfig = true;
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

// ================= TU DONG CAP NHAT OTA TU GITHUB =================
void checkGithubOTA() {
  if (WiFi.status() != WL_CONNECTED) return;
  Serial.println("[OTA] Kiem tra cap nhat tu GitHub...");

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
        Serial.printf("[OTA] Co ban moi %s -> Dang tai ve nap...\n", remoteVer.c_str());
        setLedColor(0, 40, 40);
        httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        httpUpdate.update(client, binUrl);
      }
    }
  }
  http.end();
}

// Kich hoat OTA dong loat cho ca Master va toan bo Slave
void triggerNetworkWideOTA() {
  Serial.println("[OTA] Dang gui lenh cap nhat toi toan bo Slave...");
  AudioPacket otaCmd;
  otaCmd.seq = OTA_MAGIC_SEQ;
  otaCmd.dataLen = OTA_MAGIC_LEN;
  
  // Gui 5 lan de dam bao moi Slave trong nha deu nhan duoc
  for (int i = 0; i < 5; i++) {
    esp_now_send(broadcastAddress, (uint8_t*)&otaCmd, sizeof(AudioPacket));
    delay(40);
  }
  delay(300);
  ESP.restart(); // Khoi dong lai Master de tu dong keo OTA luc boot
}

// ================= KHOI TAO LOA & MICRO I2S =================
void setupI2SSpeaker() {
  i2sSpk.setPins(I2S_BCLK, I2S_LRC, I2S_DOUT, -1);
  if (!i2sSpk.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    Serial.println("Loi khoi tao Loa I2S!");
  }
}

void setupI2SMic() {
  i2sMic.setPins(I2S_MIC_SCK, I2S_MIC_WS, -1, I2S_MIC_SD);
  if (!i2sMic.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT)) {
    Serial.println("Loi khoi tao Micro I2S!");
  }
}

void playBeep() {
  int16_t* beepBuf = (int16_t*)malloc(240);
  if (!beepBuf) return;
  for (int i = 0; i < 120; i++) {
    beepBuf[i] = (int16_t)(sin(2.0 * PI * 880.0 * i / SAMPLE_RATE) * 4000);
  }
  for (int j = 0; j < 15; j++) {
    i2sSpk.write((uint8_t*)beepBuf, 240);
  }
  memset(beepBuf, 0, 240);
  for (int j = 0; j < 4; j++) {
    i2sSpk.write((uint8_t*)beepBuf, 240);
  }
  free(beepBuf);
}

void silenceSpeaker() {
  uint8_t* zeros = (uint8_t*)calloc(240, 1);
  if (!zeros) return;
  for (int i = 0; i < 6; i++) {
    i2sSpk.write(zeros, 240);
  }
  free(zeros);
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
  return matched;
}

void processConversation(size_t audioBytes) {
  setLedColor(40, 30, 0);
  HTTPClient http;
  String url = "http://" + serverIP + ":5678/webhook/esp32-voice";
  http.begin(url);
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("X-Voice-Region", voiceRegion);
  http.addHeader("X-Voice-Style", voiceStyle);
  
  // Dang ky nhan Header lenh he thong tu n8n
  const char* headerKeys[] = {"X-System-Command"};
  http.collectHeaders(headerKeys, 1);
  http.setTimeout(25000);

  int httpCode = http.POST(recordBuffer, audioBytes);
  bool doOtaAfterSpeech = false;

  if (httpCode == 200) {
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
      if (stream->available() > 0) {
        int len = stream->readBytes(txPacket.audio, 240);
        if (len > 0) {
          txPacket.seq = packetSeq++;
          txPacket.dataLen = len;
          esp_now_send(broadcastAddress, (uint8_t*)&txPacket, sizeof(AudioPacket));
          i2sSpk.write(txPacket.audio, len);
        }
      } else {
        delay(1);
      }
    }
    silenceSpeaker();
  }
  http.end();
  setLedColor(0, 0, 0);

  // Neu nguoi dung ra lenh cap nhat -> phat xong cau tra loi thi tien hanh OTA toan nha
  if (doOtaAfterSpeech) {
    triggerNetworkWideOTA();
  }
}

void listenCommandAndRespond() {
  playBeep();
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

    if (avgVolume > VAD_THRESHOLD) {
      lastVoiceTime = millis();
      hasSpoken = true;
    }

    totalBytes += bytesRead;

    if (hasSpoken && (millis() - lastVoiceTime > CMD_SILENCE_MS)) break;
    if (!hasSpoken && (millis() - lastVoiceTime > 4500)) break;
  }

  if (hasSpoken && totalBytes > SAMPLE_RATE) {
    processConversation(totalBytes);
  } else {
    setLedColor(0, 0, 0);
  }
}

void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  if (!isMaster && len == sizeof(AudioPacket)) {
    AudioPacket *rxPacket = (AudioPacket *)incomingData;
    // Kiem tra xem co phai goi lenh kich hoat OTA tu Master khong
    if (rxPacket->seq == OTA_MAGIC_SEQ && rxPacket->dataLen == OTA_MAGIC_LEN) {
      slaveOtaTrigger = true;
      return;
    }
    i2sSpk.write(rxPacket->audio, rxPacket->dataLen);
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

  checkGithubOTA();

  prefs.begin("voice_cfg", true);
  isMaster    = prefs.getBool("is_master", false);
  wifiChannel = prefs.getInt("channel", 6);
  serverIP    = prefs.getString("server_ip", "192.168.1.100");
  wakeWord    = prefs.getString("wake_word", "Chào trợ lý");
  voiceRegion = prefs.getString("region", "nam");
  voiceStyle  = prefs.getString("style", "haihuoc");
  prefs.end();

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

    playBeep();
  } else {
    WiFi.disconnect(false);
    WiFi.mode(WIFI_STA);
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_channel(wifiChannel, WIFI_SECOND_CHAN_NONE);
    esp_now_init();
    esp_now_register_recv_cb(OnDataRecv);
  }
}

void loop() {
  // Neu Slave nhan duoc lenh OTA tu Master -> khoi dong lai de tai ban moi
  if (!isMaster && slaveOtaTrigger) {
    Serial.println("[SLAVE] Nhan lenh OTA tu Master! Dang khoi dong lai...");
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
    if (isMaster && (millis() - pressTime < 3000)) {
      listenCommandAndRespond();
    }
  }

  if (isMaster) {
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

    if (avgVolume > VAD_THRESHOLD) {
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
        if (sCount > 0 && (vSum / sCount) > VAD_THRESHOLD) lastVoice = millis();

        totalWakeBytes += r;
        if (millis() - lastVoice > WAKE_SILENCE_MS) break;
      }

      if (verifyVietnameseWakeWord(totalWakeBytes)) {
        listenCommandAndRespond();
      }
    }
  } else {
    delay(100);
  }
}
