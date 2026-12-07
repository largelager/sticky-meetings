#include <Arduino.h>
#include <ESP_I2S.h>
#include <HTTPClient.h>
#include <SD.h>
#include <SPI.h>
#include <Seeed_GFX.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <bus/Bus_SPI.h>
#include <driver/gpio.h>
#include <esp_system.h>
#include <time.h>

#include "MeetingBrowser.h"

#if __has_include("config.h")
#include "config.h"
#else
#include "config.example.h"
#endif

constexpr int BUTTON = 4;
constexpr int BUTTON_UP = 5;
constexpr int BUTTON_DOWN = 6;
constexpr int BUZZER = 48;
constexpr int MIC_ENABLE = 38;
constexpr uint32_t SAMPLE_RATE = 16000;
constexpr uint32_t MAX_PCM = 4UL * 3600 * SAMPLE_RATE * 2;
constexpr uint32_t RETRY_MS = 15000;
constexpr char QUEUE[] = "/meetings";

Seeed_GFX display(Seeed_Product::reTerminal_Sticky);
SPIClass standaloneSdBus(FSPI);
SPIClass *sdBus = nullptr;
I2SClass mic;
File recording;
String recordingId;
uint32_t pcmBytes = 0;
uint32_t lastFlush = 0;
uint32_t lastAttempt = 0;
bool cardReady = false;
bool displayReady = false;
bool networkConfigured = false;
String wifiSsid, wifiPassword, serverUrl, uploadToken, tlsRootCa, ntpHost;

int libraryRequest(const char *method, const String &path, String &response);
String cardRecording(int &index, int &count);
bool removeCardRecording(const String &name);
MeetingBrowser browser(display, libraryRequest, cardRecording, removeCardRecording);
StickyTouch touch;
StickyTouchBar homeControls;

struct Button {
  const int pin;
  int last = HIGH, stable = HIGH;
  uint32_t changed = 0, pressed = 0;

  // Emit once on release, so holding OK cannot also confirm an action.
  int poll() {
    const uint32_t now = millis();
    const int current = digitalRead(pin);
    if (current != last) {
      last = current;
      changed = now;
    }
    if (now - changed < 35 || current == stable) return 0;
    stable = current;
    if (stable == LOW) {
      pressed = now;
      return 0;
    }
    return now - pressed >= 800 ? 2 : 1;
  }
};

Button okButton{BUTTON}, upButton{BUTTON_UP}, downButton{BUTTON_DOWN};

// ESP32-S3 is little-endian. This layout is the standard 44-byte PCM header.
struct WavHeader {
  char riff[4];
  uint32_t riffSize;
  char waveFmt[8];
  uint32_t formatSize;
  uint16_t encoding;
  uint16_t channels;
  uint32_t sampleRate;
  uint32_t byteRate;
  uint16_t blockAlign;
  uint16_t bitsPerSample;
  char data[4];
  uint32_t dataSize;
};
static_assert(sizeof(WavHeader) == 44, "Unexpected WAV header layout");

bool writeHeader(File &file, uint32_t bytes) {
  const WavHeader header = {
      {'R','I','F','F'}, 36 + bytes, {'W','A','V','E','f','m','t',' '},
      16, 1, 1, SAMPLE_RATE, SAMPLE_RATE * 2, 2, 16, {'d','a','t','a'}, bytes};
  return file.seek(0) && file.write(reinterpret_cast<const uint8_t*>(&header),
                                      sizeof(header)) == sizeof(header);
}

String pathFor(const String &id, const char *extension) {
  return String(QUEUE) + "/" + id + extension;
}

void showStatus(const char *title, const char *detail, bool isRecording = false) {
  if (!displayReady) return;
  const int width = display.width();
  const int height = display.height();
  const uint32_t background = isRecording ? TFT_BLACK : TFT_WHITE;
  const uint32_t foreground = isRecording ? TFT_WHITE : TFT_BLACK;
  display.fillScreen(background);
  display.fillRect(0, 0, width, 82, foreground);
  display.setTextColor(background);
  display.setTextSize(4);
  display.drawString("Sticky Meetings", 36, 24);
  display.drawRoundRect(36, 125, width - 72, height - 175, 20, foreground);
  display.setTextColor(foreground);
  display.setTextSize(6);
  display.drawString(title, 68, 175);
  display.setTextSize(3);
  display.drawString(detail, 68, 278);
  if (isRecording) homeControls.draw(display, "Stop", nullptr, nullptr, nullptr, true);
  else homeControls.draw(display, "Record", "Meetings", "On card", "All tasks");
  display.update();
}

void errorSignal(const char *message) {
  Serial1.println(message);
  tone(BUZZER, 230, 500);
  showStatus("Check recorder", "See USB serial for details.");
}

void initializeDisplayAndStorage() {
  displayReady = display.begin();
  if (displayReady) {
    // Seeed's panel configuration routes the microSD MISO line on this SPI bus.
    auto &sharedBus = static_cast<Bus_SPI&>(display.panel().driver().bus());
    sdBus = sharedBus.spiInstance();
  } else {
    Serial1.printf("Display initialization failed: %s\n", display.lastResult().message);
  }
  if (!sdBus) {
    displayReady = false;
    pinMode(15, OUTPUT);
    digitalWrite(15, HIGH);
    standaloneSdBus.begin(13, 12, 14, 8);
    sdBus = &standaloneSdBus;
  }
  gpio_set_pull_mode(GPIO_NUM_12, GPIO_PULLUP_ONLY);
  gpio_set_pull_mode(GPIO_NUM_13, GPIO_PULLUP_ONLY);
  gpio_set_pull_mode(GPIO_NUM_14, GPIO_PULLUP_ONLY);
  gpio_set_pull_mode(GPIO_NUM_8, GPIO_PULLUP_ONLY);
}

bool mountCard() {
  if (digitalRead(11) == HIGH) return false;
  digitalWrite(10, HIGH);
  delay(100);
  if (!SD.begin(8, *sdBus, 4000000)) {
    SD.end();
    if (!SD.begin(8, *sdBus, 1000000)) return false;
  }
  if (SD.exists(QUEUE) || SD.mkdir(QUEUE)) return true;
  SD.end();
  return false;
}

void configureNetwork() {
  wifiSsid = WIFI_SSID;
  wifiPassword = WIFI_PASSWORD;
  serverUrl = SERVER_URL;
  uploadToken = UPLOAD_TOKEN;
  tlsRootCa = TLS_ROOT_CA;
  ntpHost = NTP_HOST;
  File config = cardReady ? SD.open("/sticky-meetings.conf") : File();
  if (config && config.size() <= 2048) {
    while (config.available()) {
      String line = config.readStringUntil('\n');
      if (line.endsWith("\r")) line.remove(line.length() - 1);
      const int separator = line.indexOf('=');
      if (separator < 0) continue;
      String key = line.substring(0, separator);
      const String value = line.substring(separator + 1);
      key.trim();
      if (key == "WIFI_SSID") wifiSsid = value;
      if (key == "WIFI_PASSWORD") wifiPassword = value;
      if (key == "SERVER_URL") serverUrl = value;
      if (key == "UPLOAD_TOKEN") uploadToken = value;
      if (key == "NTP_HOST") ntpHost = value;
    }
  }
  config.close();
  serverUrl.trim();
  uploadToken.trim();
  while (serverUrl.endsWith("/")) serverUrl.remove(serverUrl.length() - 1);
  if (wifiSsid.isEmpty() || uploadToken.length() < 24 ||
      (!serverUrl.startsWith("http://") && !serverUrl.startsWith("https://"))) {
    Serial1.println("Set Wi-Fi, server URL, and upload token in /sticky-meetings.conf, then restart.");
    return;
  }
  if (serverUrl.startsWith("https://")) {
    File certificate = cardReady ? SD.open("/sticky-root-ca.pem") : File();
    if (certificate && certificate.size() <= 8192) tlsRootCa = certificate.readString();
    certificate.close();
    if (tlsRootCa.isEmpty()) {
      Serial1.println("HTTPS needs /sticky-root-ca.pem on the microSD card.");
      return;
    }
    configTime(0, 0, ntpHost.c_str());
  }
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiSsid.c_str(), wifiPassword.c_str());
  networkConfigured = true;
}

void startRecording() {
  if (!cardReady) cardReady = mountCard();
  if (!cardReady) {
    errorSignal("Insert a FAT32 microSD card.");
    return;
  }
  char id[33];
  snprintf(id, sizeof(id), "%08lx%08lx%08lx%08lx",
           static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()),
           static_cast<unsigned long>(esp_random()), static_cast<unsigned long>(esp_random()));
  recordingId = id;
  recording = SD.open(pathFor(recordingId, ".part"), FILE_WRITE);
  if (!recording || !writeHeader(recording, 0)) {
    recording.close();
    errorSignal("Cannot create recording on microSD.");
    return;
  }

  // E-paper refresh blocks. Complete it before enabling the microphone.
  showStatus("Recording", "Press AI / OK to stop.", true);
  tone(BUZZER, 1550, 130);
  delay(160);
  digitalWrite(MIC_ENABLE, HIGH);
  delay(20);
  mic.setPinsPdmRx(19, 20);
  if (!mic.begin(I2S_MODE_PDM_RX, SAMPLE_RATE, I2S_DATA_BIT_WIDTH_16BIT,
                 I2S_SLOT_MODE_MONO)) {
    recording.close();
    digitalWrite(MIC_ENABLE, LOW);
    SD.remove(pathFor(recordingId, ".part"));
    errorSignal("Microphone initialization failed.");
    return;
  }
  pcmBytes = 0;
  lastFlush = millis();
  Serial1.println("Recording started.");
}

void stopRecording() {
  mic.end();
  digitalWrite(MIC_ENABLE, LOW);
  bool finalized = pcmBytes && writeHeader(recording, pcmBytes);
  recording.flush();
  recording.close();
  const String pending = pathFor(recordingId, ".part");
  if (finalized && SD.rename(pending, pathFor(recordingId, ".wav"))) {
    Serial1.println("Recording saved to microSD.");
    tone(BUZZER, 850, 210);
    showStatus("Saved to card", networkConfigured ? "Uploads when server is reachable."
                                                  : "Add Wi-Fi settings to upload.");
    lastAttempt = millis() - RETRY_MS;
  } else {
    if (!pcmBytes) SD.remove(pending);
    errorSignal("Recording could not be finalized.");
  }
}

bool isRecordingFile(const String &leaf, bool incomplete) {
  const bool wav = leaf.length() == 36 && leaf.endsWith(".wav");
  const bool partial = incomplete && leaf.length() == 37 && leaf.endsWith(".part");
  if (!wav && !partial) return false;
  for (unsigned int i = 0; i < 32; ++i) {
    const char value = leaf[i];
    if ((value < '0' || value > '9') && (value < 'a' || value > 'f')) return false;
  }
  return true;
}

String cardRecording(int &index, int &count) {
  count = 0;
  if (!cardReady) return "";
  File directory = SD.open(QUEUE);
  if (!directory) return "";
  String selected, last;
  for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
    const String name = entry.name();
    const String leaf = name.substring(name.lastIndexOf('/') + 1);
    if (entry.isDirectory() || !isRecordingFile(leaf, true)) continue;
    if (count == index) selected = leaf;
    last = leaf;
    ++count;
  }
  if (selected.isEmpty() && count) {
    index = count - 1;
    selected = last;
  }
  return selected;
}

bool removeCardRecording(const String &name) {
  return cardReady && isRecordingFile(name, true) && SD.remove(String(QUEUE) + "/" + name);
}

int libraryRequest(const char *method, const String &path, String &response) {
  if (WiFi.status() != WL_CONNECTED) return -1;
  response = "";
  WiFiClient plain;
  WiFiClientSecure secure;
  WiFiClient *client = &plain;
  if (serverUrl.startsWith("https://")) {
    if (time(nullptr) < 1700000000) return -1;
    secure.setCACert(tlsRootCa.c_str());
    secure.setHandshakeTimeout(8);
    client = &secure;
  }
  HTTPClient http;
  if (!http.begin(*client, serverUrl + path)) return -1;
  http.setConnectTimeout(3500);
  http.setTimeout(5000);
  http.addHeader("Authorization", String("Bearer ") + uploadToken);
  int status = http.sendRequest(method);
  if (status == 200) {
    const int size = http.getSize();
    if (size < 0 || size > 2048) status = -1;
    else response = http.getString();
  }
  http.end();
  return status;
}

String queuedRecording() {
  File directory = SD.open(QUEUE);
  if (!directory) return "";
  String selected;
  for (File entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
    const String name = entry.name();
    const String leaf = name.substring(name.lastIndexOf('/') + 1);
    if (!entry.isDirectory() && isRecordingFile(leaf, false)) {
      selected = leaf.substring(0, 32);
      break;
    }
  }
  return selected;
}

int upload(WiFiClient &client, const String &url, File &audio) {
  HTTPClient http;
  if (!http.begin(client, url)) return -1;
  http.setConnectTimeout(3500);
  http.setTimeout(5000);
  http.addHeader("Authorization", String("Bearer ") + uploadToken);
  http.addHeader("Content-Type", "audio/wav");
  const int status = http.sendRequest("PUT", &audio, audio.size());
  http.end();
  return status;
}

void uploadNext() {
  if (!cardReady || WiFi.status() != WL_CONNECTED) return;
  const String id = queuedRecording();
  if (!id.length()) return;
  const String path = pathFor(id, ".wav");
  const String url = serverUrl + "/api/recordings/" + id;
  File audio = SD.open(path, FILE_READ);
  if (!audio) return;

  int status;
  if (url.startsWith("https://")) {
    if (time(nullptr) < 1700000000) return;
    WiFiClientSecure client;
    client.setCACert(tlsRootCa.c_str());
    client.setHandshakeTimeout(8);
    status = upload(client, url, audio);
  } else {
    WiFiClient client;
    status = upload(client, url, audio);
  }
  audio.close();
  Serial1.printf("Upload %s returned %d\n", id.c_str(), status);
  if (status == 200 || status == 201 || status == 410) {
    if (!SD.remove(path)) errorSignal("Upload accepted, but local file could not be removed.");
    else {
      tone(BUZZER, 2000, 100);
      if (status == 410) showStatus("Deleted", "Cleared the local copy.");
      else showStatus("Uploaded", "Press AI / OK to record again.");
    }
  }
}

void setup() {
  pinMode(45, OUTPUT);
  digitalWrite(45, HIGH);
  pinMode(46, OUTPUT);
  digitalWrite(46, HIGH);
  pinMode(39, OUTPUT);
  digitalWrite(39, LOW);  // Enable the onboard charger.
  pinMode(MIC_ENABLE, OUTPUT);
  digitalWrite(MIC_ENABLE, LOW);
  pinMode(BUTTON, INPUT_PULLUP);
  pinMode(BUTTON_UP, INPUT_PULLUP);
  pinMode(BUTTON_DOWN, INPUT_PULLUP);
  pinMode(11, INPUT_PULLUP);
  pinMode(10, OUTPUT);
  Serial1.begin(115200, SERIAL_8N1, 44, 43);
  initializeDisplayAndStorage();
  if (displayReady && !touch.begin()) {
    Serial1.println("Touchscreen unavailable. Use the physical buttons.");
  }
  cardReady = mountCard();
  configureNetwork();
  if (cardReady) showStatus("Ready", "Press AI / OK to record.");
  else showStatus("Insert microSD", "Use a FAT32 card.");
  lastAttempt = millis() - RETRY_MS;
  Serial1.println("Sticky Meetings. Press AI / OK to start or stop recording.");
}

void loop() {
  const int ok = okButton.poll();
  const int up = upButton.poll();
  const int down = downButton.poll();
  int tapX, tapY;
  if (ok || up || down) touch.cancelGesture();
  const bool tapped = touch.ready() && touch.poll(display.width(), display.height(), tapX, tapY);
  if (browser.active()) {
    if (ok == 2 || tapped) {
      if (ok == 2) browser.back();
      else browser.tap(tapX, tapY);
      if (!browser.active()) showStatus("Ready", "Press AI / OK to record.");
    } else if (ok == 1) {
      browser.select();
    } else if (up) {
      browser.move(-1);
    } else if (down) {
      browser.move(1);
    }
    delay(5);
    return;
  }
  const int touchButton = tapped ? homeControls.hit(tapX, tapY) : -1;
  if (ok == 1 || touchButton == 0) {
    if (recording) stopRecording();
    else startRecording();
  } else if (displayReady && !recording && (up || down || touchButton > 0)) {
    if ((!up && down == 2) || touchButton == 3) browser.openTasks();
    else browser.open(touchButton == 2 || (!up && down == 1));
    return;
  }

  if (recording) {
    int16_t samples[512];
    size_t count = mic.readBytes(reinterpret_cast<char*>(samples), sizeof(samples));
    count = min(count & ~size_t(1), size_t(MAX_PCM - pcmBytes));
    if (!count || recording.write(reinterpret_cast<const uint8_t*>(samples), count) != count) {
      mic.end();
      digitalWrite(MIC_ENABLE, LOW);
      recording.close();
      errorSignal("Capture failed. An incomplete file was retained on microSD.");
      return;
    }
    pcmBytes += count;
    if (millis() - lastFlush >= 5000) {
      recording.flush();
      lastFlush = millis();
    }
    if (pcmBytes >= MAX_PCM) stopRecording();
    return;
  }

  if (millis() - lastAttempt >= RETRY_MS) {
    lastAttempt = millis();
    uploadNext();
  }
  delay(5);
}
