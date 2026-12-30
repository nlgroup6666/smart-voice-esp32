#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <WiFiClientSecure.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>

// ================= PHIEN BAN FIRMWARE & GITHUB OTA =================
#define FIRMWARE_VERSION "2.0.0-thin"

// ================= CAU HINH CHAN PHAN CUNG =================
#define I2S_BCLK     16
#define I2S_LRC      15
#define I2S_DOUT     7

#define I2S_MIC_SCK  5
#define I2S_MIC_WS   4
#define I2S_MIC_SD   6

#define BTN_ACTION      0
#define LED_BUILTIN_RGB 48

// ================= BIEN CAU HINH DONG TU SERVER =================
Preferences prefs;
String serverIP         = "192.168.1.168";
String deviceName       = "Loa ESP32";
bool   isMaster         = false;
String wakeWord         = "Chào trợ lý";
String voiceRegion      = "nam";
String voiceStyle       = "haihuoc";
int    spkVolume        = 80;
int    vadThreshold     = 650;
bool   micMuted         = false;
int    currentCfgVer    = 0;
int    wifiChannel      = 6;

bool   shouldSaveConfig = false;
volatile bool slaveOtaTrigger = false;
unsigned long lastPingTime = 0;

// Thong so thu am
#define SAMPLE_RATE         16000
#define MAX_WAKE_SEC        3
#define MAX_RECORD_SEC      8
#define WAKE_SILENCE_MS     650
#define CMD_SILENCE_MS      1200
#define PRE_ROLL_BYTES      12800

// Ma lenh OTA qua ESP-NOW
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

// ================= TRUY XUAT CAU HINH TU UBUNTU SERVER =================
bool syncConfigFromServer(bool isBoot) {
  if (WiFi.status() != WL_CONNECTED) return false;

  HTTPClient http;
  String url = "http://" + serverIP + ":5000/api/esp32/config?mac=" + WiFi.macAddress() + "&ip=" + WiFi.localIP().toString();
  http.begin(url);
  http.setTimeout(3000);

  int code = http.GET();
  if (code == 200) {
    String payload = http.getString();
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, payload);
    if (!err) {
      bool newRole = (doc["role"].as<int>() == 1);
      // Neu dang chay ma Server doi vai tro Master <-> Slave -> Khoi dong lai de doi che do
      if (!isBoot && newRole != isMaster) {
        Serial.println("[SYNC] Doi vai tro Master/Slave -> Khoi dong lai...");
        delay(200);
        ESP.restart();
      }

      deviceName    = doc["name"] | "Loa ESP32";
      isMaster      = newRole;
      wakeWord      = doc["wake"] | "Chào trợ lý";
      voiceRegion   = doc["region"] | "nam";
      voiceStyle    = doc["style"] | "haihuoc";
      spkVolume     = constrain(doc["vol"] | 80, 0, 100);
      vadThreshold  = constrain(doc["vad"] | 650, 100, 4000);
      micMuted      = (doc["mute"].as<int>() == 1);
      currentCfgVer = doc["ver"] | 1;

      Serial.printf("[SYNC] OK (%s | Role:%d | Vol:%d | VAD:%d)\n", deviceName.c_str(), isMaster, spkVolume, vadThreshold);
      http.end();
      return true;
    }
  }
  http.end();
  return false;
}

void checkConfigHotReload() {
  if (WiFi.status() != WL_CONNECTED) return;
  HTTPClient http;
  String url = "http://" + serverIP + ":5000/api/esp32/ping?mac=" + WiFi.macAddress();
  http.begin(url);
  http.setTimeout(1500);
  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      int remoteVer = doc["ver"] | currentCfgVer;
      if (remoteVer != currentCfgVer) {
        http.end();
        syncConfigFromServer(false);
        return;
      }
    }
  }
  http.end();
}

// ================= AM THANH & PHAN CUNG =================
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

void setupI2SSpeaker() {
  i2sSpk.setPins(I2S_BCLK, I2S_LRC, I2S_DOUT, -1);
  i2sSpk.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
}

void setupI2SMic() {
  i2sMic.setPins(I2S_MIC_SCK, I2S_MIC_WS, -1, I2S_MIC_SD);
  i2sMic.begin(I2S_MODE_STD, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO, I2S_STD_SLOT_LEFT);
}

void flushMicAndPreRoll() {
  if (!isMaster) return;
  if (preRollBuffer) {
    memset(preRollBuffer, 0, PRE_ROLL_BYTES);
    preRollIdx = 0;
  }
  uint8_t dummy[240];
  unsigned long t = millis();
  while (millis() - t < 180) {
    i2sMic.readBytes((char*)dummy, 240);
    delay(2);
  }
}

void playBeep() {
  int16_t* beepBuf = (int16_t*)malloc(240);
  if (!beepBuf) return;
  for (int i = 0; i < 120; i++) {
    beepBuf[i] = (int16_t)(sin(2.0 * PI * 880.0 * i / SAMPLE_RATE) * 4000);
  }
  for (int j = 0; j < 15; j++) writeSpeakerWithVolume((uint8_t*)beepBuf, 240);
  memset(beepBuf, 0, 240);
  for (int j = 0; j < 4; j++) i2sSpk.write((uint8_t*)beepBuf, 240);
  free(beepBuf);
  flushMicAndPreRoll();
}

void silenceSpeaker() {
  uint8_t* zeros = (uint8_t*)calloc(240, 1);
  if (!zeros) return;
  for (int i = 0; i < 6; i++) i2sSpk.write(zeros, 240);
  free(zeros);
  flushMicAndPreRoll();
}

// ================= OTA TU GITHUB =================
void checkGithubOTA() {
  if (WiFi.status() != WL_CONNECTED) return;
  String versionUrl = String("https://github.com") + "/nlgroup6666/smart-voice-esp32/releases/latest/download/version.json";
  WiFiClientSecure client;
  client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.begin(client, versionUrl);
  http.setTimeout(5000);

  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      String remoteVer = doc["version"] | "";
      String binUrl    = doc["url"] | "";
      if (remoteVer.length() > 0 && remoteVer != String(FIRMWARE_VERSION) && binUrl.startsWith("https://")) {
        setLedColor(0, 40, 40);
        httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
        httpUpdate.update(client, binUrl);
      }
    }
  }
  http.end();
}

void triggerNetworkWideOTA() {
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

// ================= CONG CAU HINH WI-FI & IP SERVER TOI GIAN =================
void startMinimalPortal(bool forcePortal) {
  setLedColor(0, 0, 40);
  WiFiManager wm;
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setCustomHeadElement("<meta charset=\"UTF-8\">");

  prefs.begin("thin_cfg", true);
  String savedIP = prefs.getString("server_ip", "192.168.1.168");
  prefs.end();

  WiFiManagerParameter custom_ip("server", "IP Ubuntu Server (VD: 192.168.1.168)", savedIP.c_str(), 30);
  wm.addParameter(&custom_ip);

  bool connected = forcePortal ? wm.startConfigPortal("SmartVoice_Setup") : wm.autoConnect("SmartVoice_Setup");
  if (!connected) {
    delay(1500);
    ESP.restart();
  }

  if (shouldSaveConfig) {
    prefs.begin("thin_cfg", false);
    String ip = String(custom_ip.getValue()); ip.trim();
    if (ip.length() > 0) prefs.putString("server_ip", ip);
    prefs.end();
    delay(300);
    ESP.restart();
  }
  setLedColor(0, 0, 0);
}

// ================= HOI THOAI & WAKE WORD =================
bool verifyVietnameseWakeWord(size_t audioBytes) {
  HTTPClient http;
  String url = "http://" + serverIP + ":5000/wake?wake=" + urlEncodeUTF8(wakeWord);
  http.begin(url);
  http.addHeader("Content-Type", "application/octet-stream");
  http.setTimeout(5000);

  bool matched = false;
  if (http.POST(wakeBuffer, audioBytes) == 200) {
    String res = http.getString();
    if (res.indexOf("\"matched\":true") >= 0 || res.indexOf("\"matched\": true") >= 0) matched = true;
  }
  http.end();
  return matched;
}

void listenCommandAndRespond();

void processConversation(size_t audioBytes) {
  setLedColor(40, 30, 0);
  HTTPClient http;
  String url = "http://" + serverIP + ":5678/webhook/esp32-voice";
  http.begin(url);
  http.addHeader("Content-Type", "application/octet-stream");
  http.addHeader("X-Voice-Region", voiceRegion);
  http.addHeader("X-Voice-Style", voiceStyle);
  http.addHeader("X-Device-Name", urlEncodeUTF8(deviceName));

  const char* headerKeys[] = {"X-System-Command"};
  http.collectHeaders(headerKeys, 1);
  http.setTimeout(25000);

  int httpCode = http.POST(recordBuffer, audioBytes);
  bool doOtaAfterSpeech = false;
  bool interruptedByUser = false;

  if (httpCode == 200) {
    if (http.header("X-System-Command") == "OTA_UPDATE") doOtaAfterSpeech = true;

    setLedColor(30, 0, 40);
    WiFiClient* stream = http.getStreamPtr();
    uint8_t* headerSkip = (uint8_t*)malloc(44);

    unsigned long startWait = millis();
    while (stream->available() < 44 && millis() - startWait < 3000) delay(5);
    if (stream->available() >= 44 && headerSkip) stream->readBytes(headerSkip, 44);
    if (headerSkip) free(headerSkip);

    packetSeq = 0;
    while (http.connected() || stream->available() > 0) {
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
  }
  http.end();
  setLedColor(0, 0, 0);

  if (interruptedByUser) {
    listenCommandAndRespond();
    return;
  }
  if (doOtaAfterSpeech) triggerNetworkWideOTA();
}

void listenCommandAndRespond() {
  playBeep();
  setLedColor(0, 40, 0);

  size_t totalBytes = 0;
  unsigned long lastVoiceTime = millis();
  bool hasSpoken = false;

  while (totalBytes + 240 <= MAX_RECORD_BYTES) {
    size_t bytesRead = i2sMic.readBytes((char*)(recordBuffer + totalBytes), 240);
    if (bytesRead == 0) { delay(2); continue; }

    int16_t* samples = (int16_t*)(recordBuffer + totalBytes);
    long sum = 0;
    int sampleCount = bytesRead / 2;
    for (int i = 0; i < sampleCount; i++) sum += abs(samples[i]);
    int avgVolume = (sampleCount > 0) ? (sum / sampleCount) : 0;

    if (avgVolume > vadThreshold) {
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
    flushMicAndPreRoll();
  }
}

// ================= SLAVE ESP-NOW =================
void OnDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  if (!isMaster && len == sizeof(AudioPacket)) {
    AudioPacket *rxPacket = (AudioPacket *)incomingData;
    if (rxPacket->seq == OTA_MAGIC_SEQ && rxPacket->dataLen == OTA_MAGIC_LEN) {
      slaveOtaTrigger = true;
      return;
    }
    if (slaveAudioQueue != nullptr) xQueueSendFromISR(slaveAudioQueue, rxPacket, NULL);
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

  prefs.begin("thin_cfg", true);
  bool hasIP = prefs.isKey("server_ip");
  serverIP = prefs.getString("server_ip", "192.168.1.168");
  prefs.end();

  if (!hasIP || digitalRead(BTN_ACTION) == LOW) {
    startMinimalPortal(true);
  } else {
    startMinimalPortal(false);
  }

  wifiChannel = WiFi.channel();
  if (wifiChannel < 1 || wifiChannel > 13) wifiChannel = 6;

  checkGithubOTA();

  // Lay cau hinh tu Ubuntu Server (thu lai 3 lan neu Server dang khoi dong)
  for (int i = 0; i < 3; i++) {
    if (syncConfigFromServer(true)) break;
    delay(1000);
  }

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
    slaveAudioQueue = xQueueCreate(40, sizeof(AudioPacket));
    xTaskCreatePinnedToCore(slavePlaybackTask, "SlaveAudioTask", 4096, NULL, 2, NULL, 1);

    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_channel(wifiChannel, WIFI_SECOND_CHAN_NONE);
    esp_now_init();
    esp_now_register_recv_cb(OnDataRecv);
  }
}

void loop() {
  // Kiem tra thay doi cau hinh tu Ubuntu Server moi 10 giay
  if (millis() - lastPingTime > 10000) {
    lastPingTime = millis();
    checkConfigHotReload();
  }

  if (!isMaster && slaveOtaTrigger) {
    delay(200);
    ESP.restart();
  }

  if (digitalRead(BTN_ACTION) == LOW) {
    unsigned long pressTime = millis();
    while (digitalRead(BTN_ACTION) == LOW) {
      if (millis() - pressTime > 3000) startMinimalPortal(true);
      delay(20);
    }
    if (isMaster && !micMuted && (millis() - pressTime < 3000)) {
      listenCommandAndRespond();
    }
  }

  if (isMaster && !micMuted) {
    size_t bytesRead = i2sMic.readBytes((char*)loopChunk, 240);
    if (bytesRead == 0) { delay(2); return; }

    for (size_t i = 0; i < bytesRead; i++) {
      preRollBuffer[preRollIdx] = loopChunk[i];
      preRollIdx = (preRollIdx + 1) % PRE_ROLL_BYTES;
    }

    int16_t* samples = (int16_t*)loopChunk;
    long sum = 0;
    int sampleCount = bytesRead / 2;
    for (int i = 0; i < sampleCount; i++) sum += abs(samples[i]);
    int avgVolume = (sampleCount > 0) ? (sum / sampleCount) : 0;

    if (avgVolume > vadThreshold) {
      size_t totalWakeBytes = 0;
      for (size_t i = 0; i < PRE_ROLL_BYTES; i++) {
        wakeBuffer[totalWakeBytes++] = preRollBuffer[(preRollIdx + i) % PRE_ROLL_BYTES];
      }

      unsigned long lastVoice = millis();
      while (totalWakeBytes + 240 <= MAX_WAKE_BYTES) {
        size_t r = i2sMic.readBytes((char*)(wakeBuffer + totalWakeBytes), 240);
        if (r == 0) { delay(2); continue; }
        int16_t* s = (int16_t*)(wakeBuffer + totalWakeBytes);
        long vSum = 0;
        int sCount = r / 2;
        for (int i = 0; i < sCount; i++) vSum += abs(s[i]);
        if (sCount > 0 && (vSum / sCount) > vadThreshold) lastVoice = millis();

        totalWakeBytes += r;
        if (millis() - lastVoice > WAKE_SILENCE_MS) break;
      }

      if (verifyVietnameseWakeWord(totalWakeBytes)) {
        listenCommandAndRespond();
      } else {
        flushMicAndPreRoll();
      }
    }
  } else {
    delay(20);
  }
}
