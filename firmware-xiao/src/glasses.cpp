// Group 18 integrated recording-glasses firmware (environment: xiao_glasses).
//
// Core 1 (Arduino loop): D2 button, D1 LED, camera, MJPEG .avi recording to microSD.
// Core 0 (network task):  IMU sampling with I2C bus recovery, Wi-Fi, MQTT/TLS telemetry,
//                          and recording events. A slow MQTT/TLS connect never stalls video.
//
// Safety rules kept from button_capture.cpp: the LED turns on before camera init and
// stays on until the camera is off and the file is closed; a fault keeps the LED on and
// locks out restarts; the microphone is never initialized; a button held at boot cannot
// start recording. Recording is refused (camera never starts) without a working microSD.
//
// Wiring: IMU SDA D4 (GPIO5) / SCL D5 (GPIO6); LED D1 (GPIO2); button D2 (GPIO3) to GND.
// microSD (Sense board): SCK GPIO7, MISO GPIO8, MOSI GPIO9, CS GPIO21.
#include <Arduino.h>
#include <FS.h>
#include <SD.h>
#include <SPI.h>
#include <Wire.h>
#include <WiFi.h>
#include <ESPmDNS.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <esp_system.h>
#include <sys/time.h>
#include <time.h>
#include <vector>
#include "esp_camera.h"
#if __has_include("device_secrets.h")
#include "device_secrets.h"
#else
#include "device_secrets.example.h"
#endif

// ---------------------------------------------------------------- configuration
constexpr uint32_t DEBOUNCE_MS = 40;
constexpr uint32_t FRAME_INTERVAL_MS = 100;            // ~10 fps target, not guaranteed
constexpr uint32_t MAX_RECORDING_MS = 10UL * 60 * 1000; // auto-stop after 10 minutes
constexpr uint32_t FLUSH_INTERVAL_MS = 1000;           // limits loss on power failure
constexpr uint64_t MIN_FREE_BYTES = 64ULL * 1024 * 1024;
constexpr uint64_t FREE_RESERVE_BYTES = 16ULL * 1024 * 1024;
constexpr uint32_t SAMPLE_INTERVAL_MS = 1000;
constexpr uint32_t IMU_HEALTH_INTERVAL_MS = 10000;
constexpr uint8_t IMU_FAILURES_BEFORE_RECOVERY = 3;
constexpr int SD_SCK = 7, SD_MISO = 8, SD_MOSI = 9, SD_CS = 21;
const char* DEVICE_ID = "group18-glasses-01";
const char* TELEMETRY_TOPIC = "grp18/devices/group18-glasses-01/telemetry";
const char* EVENTS_TOPIC = "grp18/devices/group18-glasses-01/events";
const char* RECORDING_DIR = "/recordings";

// ---------------------------------------------------------------- shared state
char bootId[32];
volatile bool recordingActive = false;
volatile bool imuHealthy = false;
volatile bool mqttUp = false;
volatile uint32_t pendingUsbEpoch = 0; // set by loop(), applied by the network task
volatile uint32_t droppedEvents = 0;
volatile bool scanRequested = false; // "I2C" serial command

struct EventMessage { char json[384]; };

// Snapshot: one preview JPEG per recording, copied into PSRAM by the camera loop and
// sent by the network task over the existing MQTT/TLS connection. Only the newest
// unsent snapshot is kept; it is a preview, not the recording.
constexpr uint32_t SNAPSHOT_FRAME = 5;              // ~0.5 s in, after auto-exposure settles
constexpr size_t MAX_SNAPSHOT_BYTES = 200 * 1024;   // broker max_packet_size is 256 KB
const char* SNAPSHOT_TOPIC_PREFIX = "grp18/devices/group18-glasses-01/snapshots/";
portMUX_TYPE snapshotLock = portMUX_INITIALIZER_UNLOCKED;
uint8_t* snapshotBuf = nullptr;
size_t snapshotLen = 0;
char snapshotId[16] = "";
char currentRecordingId[16] = "";

void offerSnapshot(const uint8_t* jpeg, size_t len) {
  if (len > MAX_SNAPSHOT_BYTES) return;
  uint8_t* copy = static_cast<uint8_t*>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM));
  if (!copy) return;
  memcpy(copy, jpeg, len);
  portENTER_CRITICAL(&snapshotLock);
  uint8_t* old = snapshotBuf;
  snapshotBuf = copy;
  snapshotLen = len;
  strlcpy(snapshotId, currentRecordingId, sizeof(snapshotId));
  portEXIT_CRITICAL(&snapshotLock);
  free(old);
}
QueueHandle_t eventQueue;

void isoTimestamp(char* out, size_t size) {
  const time_t now = time(nullptr);
  if (now < 1700000000) { snprintf(out, size, "unsynced"); return; }
  struct tm utc;
  gmtime_r(&now, &utc);
  strftime(out, size, "%Y-%m-%dT%H:%M:%SZ", &utc);
}

// Queues an event for MQTT. Events wait in the queue while MQTT is down.
void queueEvent(const char* event, const char* details) {
  EventMessage m;
  char ts[32];
  isoTimestamp(ts, sizeof(ts));
  snprintf(m.json, sizeof(m.json),
      "{\"device_id\":\"%s\",\"device_model\":\"XIAO-ESP32S3-Sense\",\"source\":\"xiao_camera\","
      "\"boot_id\":\"%s\",\"event\":\"%s\",\"timestamp\":\"%s\",\"uptime_s\":%lu%s%s}",
      DEVICE_ID, bootId, event, ts, (unsigned long)(millis() / 1000),
      details[0] ? "," : "", details);
  if (xQueueSend(eventQueue, &m, 0) != pdTRUE) ++droppedEvents;
}

// ================================================================ AVI (MJPEG) writer
// Layout: RIFF 'AVI ' { LIST hdrl {avih, LIST strl {strh, strf}}, LIST movi {00dc...}, idx1 }.
// The 224-byte header is written with placeholders at start and rewritten on finalize.
// Index entries go to a sidecar .idx file during recording, so a recording cut off by
// power loss can be finalized on the next boot.
constexpr uint32_t AVI_HEADER_SIZE = 224;
constexpr uint32_t MOVI_FOURCC_OFFSET = 220; // idx1 offsets are relative to this

void put16(uint8_t* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24); }
void putFcc(uint8_t* p, const char* s) { memcpy(p, s, 4); }

void buildAviHeader(uint8_t* h, uint32_t width, uint32_t height, uint32_t usPerFrame,
                    uint32_t frames, uint32_t maxFrame, uint32_t riffSize, uint32_t moviSize) {
  memset(h, 0, AVI_HEADER_SIZE);
  putFcc(h, "RIFF"); put32(h + 4, riffSize); putFcc(h + 8, "AVI ");
  putFcc(h + 12, "LIST"); put32(h + 16, 192); putFcc(h + 20, "hdrl");
  putFcc(h + 24, "avih"); put32(h + 28, 56);
  uint8_t* a = h + 32;
  put32(a, usPerFrame);
  put32(a + 4, usPerFrame ? uint32_t(uint64_t(maxFrame) * 1000000 / usPerFrame) : 0);
  put32(a + 12, 0x10); // AVIF_HASINDEX
  put32(a + 16, frames);
  put32(a + 24, 1);    // one stream
  put32(a + 28, maxFrame);
  put32(a + 32, width);
  put32(a + 36, height);
  putFcc(h + 88, "LIST"); put32(h + 92, 116); putFcc(h + 96, "strl");
  putFcc(h + 100, "strh"); put32(h + 104, 56);
  uint8_t* s = h + 108;
  putFcc(s, "vids"); putFcc(s + 4, "MJPG");
  put32(s + 20, usPerFrame); put32(s + 24, 1000000); // rate/scale = frames per second
  put32(s + 32, frames);
  put32(s + 36, maxFrame);
  put32(s + 40, 0xFFFFFFFF);
  put16(s + 52, width); put16(s + 54, height);
  putFcc(h + 164, "strf"); put32(h + 168, 40);
  uint8_t* b = h + 172;
  put32(b, 40); put32(b + 4, width); put32(b + 8, height);
  put16(b + 12, 1); put16(b + 14, 24); putFcc(b + 16, "MJPG");
  put32(b + 20, width * height * 3);
  putFcc(h + 212, "LIST"); put32(h + 216, moviSize); putFcc(h + 220, "movi");
}

struct RecordingSummary { uint32_t frames = 0; uint32_t bytes = 0; uint32_t seconds = 0; bool repaired = false; };

// Validates the sidecar index against the data actually on the card, wraps any partial
// trailing frame in a JUNK chunk, appends idx1, and rewrites the header with real counts.
// usPerFrame 0 keeps the value stored in the header. Returns false if no frame survived.
bool finalizeRecording(const String& aviPath, const String& idxPath, uint32_t usPerFrame,
                       RecordingSummary* summary) {
  File avi = SD.open(aviPath, "r+");
  if (!avi) return false;
  const uint32_t fileLen = avi.size();
  uint8_t header[AVI_HEADER_SIZE];
  File idx = SD.open(idxPath, FILE_READ);
  if (fileLen < AVI_HEADER_SIZE || !idx || avi.read(header, AVI_HEADER_SIZE) != AVI_HEADER_SIZE) {
    avi.close(); if (idx) idx.close();
    SD.remove(aviPath); SD.remove(idxPath);
    return false;
  }
  const uint32_t width = get32(header + 64), height = get32(header + 68);
  if (!usPerFrame) usPerFrame = get32(header + 32);
  if (!usPerFrame) usPerFrame = FRAME_INTERVAL_MS * 1000;

  uint32_t valid = 0, validEnd = AVI_HEADER_SIZE, maxFrame = 0;
  uint8_t entry[16];
  const uint32_t entries = idx.size() / 16;
  for (uint32_t i = 0; i < entries && idx.read(entry, 16) == 16; ++i) {
    const uint32_t offset = get32(entry + 8), size = get32(entry + 12);
    const uint64_t end = uint64_t(MOVI_FOURCC_OFFSET) + offset + 8 + size + (size & 1);
    if (memcmp(entry, "00dc", 4) || MOVI_FOURCC_OFFSET + offset != validEnd || end > fileLen) break;
    validEnd = end;
    maxFrame = max(maxFrame, size);
    ++valid;
  }
  if (!valid) {
    avi.close(); idx.close();
    SD.remove(aviPath); SD.remove(idxPath);
    return false;
  }
  uint32_t appendAt = validEnd;
  if (fileLen > validEnd) { // partial frame from an interrupted write
    const uint32_t trailing = fileLen - validEnd;
    const uint32_t junk = trailing < 8 ? 0 : trailing - 8;
    uint8_t j[8];
    putFcc(j, "JUNK"); put32(j + 4, junk);
    avi.seek(validEnd); avi.write(j, 8);
    appendAt = validEnd + 8 + junk;
    if (junk & 1) { avi.seek(appendAt); avi.write(uint8_t(0)); ++appendAt; }
    summary->repaired = true;
  }
  uint8_t chunk[8];
  putFcc(chunk, "idx1"); put32(chunk + 4, valid * 16);
  avi.seek(appendAt);
  avi.write(chunk, 8);
  idx.seek(0);
  uint8_t copy[512];
  for (uint32_t left = valid * 16; left;) {
    const uint32_t n = idx.read(copy, min<uint32_t>(left, sizeof(copy)));
    if (!n) break;
    avi.write(copy, n);
    left -= n;
  }
  const uint32_t total = appendAt + 8 + valid * 16;
  buildAviHeader(header, width, height, usPerFrame, valid, maxFrame, total - 8,
                 validEnd - MOVI_FOURCC_OFFSET);
  avi.seek(0);
  avi.write(header, AVI_HEADER_SIZE);
  avi.close();
  idx.close();
  SD.remove(idxPath);
  summary->frames = valid;
  summary->bytes = total;
  summary->seconds = uint32_t(uint64_t(valid) * usPerFrame / 1000000);
  return true;
}

// ================================================================ microSD
bool sdReady = false;

bool mountSd() {
  if (sdReady) return true;
  SPI.begin(SD_SCK, SD_MISO, SD_MOSI, SD_CS);
  if (!SD.begin(SD_CS, SPI, 20000000) || SD.cardType() == CARD_NONE) {
    SD.end();
    return false;
  }
  if (!SD.exists(RECORDING_DIR)) SD.mkdir(RECORDING_DIR);
  sdReady = true;
  Serial.printf("microSD mounted: %llu MB total, %llu MB used.\n",
                SD.totalBytes() >> 20, SD.usedBytes() >> 20);
  return true;
}

uint32_t nextRecordingNumber() {
  uint32_t highest = 0;
  File dir = SD.open(RECORDING_DIR);
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    unsigned n = 0;
    if (sscanf(f.name(), "REC_%u.", &n) == 1 && n > highest) highest = n;
  }
  return highest + 1;
}

// Finalizes recordings left open by a power loss or reset.
void recoverInterruptedRecordings() {
  std::vector<String> pending;
  File dir = SD.open(RECORDING_DIR);
  for (File f = dir.openNextFile(); f; f = dir.openNextFile()) {
    String name = f.name();
    if (name.endsWith(".idx")) pending.push_back(name.substring(0, name.length() - 4));
  }
  dir.close();
  for (const String& base : pending) {
    const String avi = String(RECORDING_DIR) + "/" + base + ".avi";
    const String idx = String(RECORDING_DIR) + "/" + base + ".idx";
    RecordingSummary s;
    if (finalizeRecording(avi, idx, 0, &s)) {
      Serial.printf("RECOVERED %s: %lu frames kept after an interrupted recording.\n",
                    avi.c_str(), (unsigned long)s.frames);
      char details[160];
      snprintf(details, sizeof(details), "\"recording_id\":\"%s\",\"frames\":%lu,\"bytes\":%lu",
               base.c_str(), (unsigned long)s.frames, (unsigned long)s.bytes);
      queueEvent("recording_recovered", details);
    } else {
      Serial.printf("Interrupted recording %s had no complete frames; removed.\n", base.c_str());
    }
  }
}

void listRecordings() {
  if (!mountSd()) { Serial.println("LS: no microSD card."); return; }
  File dir = SD.open(RECORDING_DIR);
  Serial.println("Recordings on microSD:");
  for (File f = dir.openNextFile(); f; f = dir.openNextFile())
    Serial.printf("  %s/%s  %lu bytes\n", RECORDING_DIR, f.name(), (unsigned long)f.size());
}

// ================================================================ camera + recording
bool capturing = false;
bool fault = false;
bool armed = false;
int rawButton = HIGH, stableButton = HIGH;
uint32_t changedAt = 0, lastFrameAt = 0, lastReportAt = 0, lastFlushAt = 0, recordingStartedAt = 0;
uint32_t frames = 0, failedFrames = 0, frameWidth = 0, frameHeight = 0, aviPos = 0;
uint64_t byteBudget = 0;
File aviFile, idxFile;
String recordingId, aviPath, idxPath;

bool initCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = 15; c.pin_d1 = 17; c.pin_d2 = 18; c.pin_d3 = 16;
  c.pin_d4 = 14; c.pin_d5 = 12; c.pin_d6 = 11; c.pin_d7 = 48;
  c.pin_xclk = 10; c.pin_pclk = 13; c.pin_vsync = 38; c.pin_href = 47;
  c.pin_sccb_sda = 40; c.pin_sccb_scl = 39;
  c.pin_pwdn = -1; c.pin_reset = -1;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  if (psramFound()) {
    c.frame_size = FRAMESIZE_VGA; frameWidth = 640; frameHeight = 480;
    c.jpeg_quality = 12; c.fb_count = 2;
    c.fb_location = CAMERA_FB_IN_PSRAM; c.grab_mode = CAMERA_GRAB_LATEST;
  } else {
    c.frame_size = FRAMESIZE_QVGA; frameWidth = 320; frameHeight = 240;
    c.jpeg_quality = 12; c.fb_count = 1;
    c.fb_location = CAMERA_FB_IN_DRAM; c.grab_mode = CAMERA_GRAB_WHEN_EMPTY;
  }
  const esp_err_t result = esp_camera_init(&c);
  if (result != ESP_OK) {
    Serial.printf("FAULT: camera initialization 0x%x. LED stays ON in case hardware is active; disconnect power.\n", result);
    return false;
  }
  return true;
}

void stopRecording(const char* reason) {
  if (!capturing) return;
  const uint32_t elapsedMs = millis() - recordingStartedAt;
  const esp_err_t result = esp_camera_deinit();
  capturing = false;
  recordingActive = false;
  if (result != ESP_OK) {
    fault = true;
    Serial.printf("FAULT: camera shutdown 0x%x. LED stays ON; disconnect power.\n", result);
  }
  aviFile.close();
  idxFile.close();
  RecordingSummary s;
  const uint32_t usPerFrame = frames ? uint32_t(uint64_t(elapsedMs) * 1000 / frames) : 0;
  const bool saved = finalizeRecording(aviPath, idxPath, usPerFrame, &s);
  if (!fault) digitalWrite(D1, LOW); // only after camera off and file closed
  char details[200];
  if (saved) {
    Serial.printf("STOPPED (%s): camera off, LED %s; saved %s: %lu frames, %lu bytes, %lu s, %lu failed.\n",
                  reason, fault ? "ON (fault)" : "off", aviPath.c_str(), (unsigned long)s.frames,
                  (unsigned long)s.bytes, (unsigned long)(elapsedMs / 1000), (unsigned long)failedFrames);
    snprintf(details, sizeof(details),
             "\"recording_id\":\"%s\",\"reason\":\"%s\",\"frames\":%lu,\"bytes\":%lu,\"duration_s\":%lu,\"failed_frames\":%lu",
             recordingId.c_str(), reason, (unsigned long)s.frames, (unsigned long)s.bytes,
             (unsigned long)(elapsedMs / 1000), (unsigned long)failedFrames);
  } else {
    Serial.printf("STOPPED (%s): camera off, LED %s; no complete frames, nothing saved.\n",
                  reason, fault ? "ON (fault)" : "off");
    snprintf(details, sizeof(details), "\"recording_id\":\"%s\",\"reason\":\"%s\",\"frames\":0",
             recordingId.c_str(), reason);
  }
  queueEvent("recording_stopped", details);
}

void startRecording() {
  if (fault || capturing) return;
  if (!mountSd()) {
    Serial.println("REFUSED: no working microSD card (FAT32). Camera not started.");
    queueEvent("recording_refused", "\"reason\":\"no_sd_card\"");
    return;
  }
  const uint64_t freeBytes = SD.totalBytes() - SD.usedBytes();
  if (freeBytes < MIN_FREE_BYTES) {
    Serial.printf("REFUSED: microSD has only %llu MB free. Camera not started.\n", freeBytes >> 20);
    queueEvent("recording_refused", "\"reason\":\"sd_full\"");
    return;
  }
  char name[16];
  snprintf(name, sizeof(name), "REC_%05lu", (unsigned long)nextRecordingNumber());
  recordingId = name;
  strlcpy(currentRecordingId, name, sizeof(currentRecordingId));
  aviPath = String(RECORDING_DIR) + "/" + name + ".avi";
  idxPath = String(RECORDING_DIR) + "/" + name + ".idx";
  aviFile = SD.open(aviPath, FILE_WRITE);
  idxFile = SD.open(idxPath, FILE_WRITE);
  if (!aviFile || !idxFile) {
    if (aviFile) aviFile.close();
    if (idxFile) idxFile.close();
    SD.remove(aviPath); SD.remove(idxPath);
    sdReady = false; // force a remount next time
    Serial.println("REFUSED: could not create files on microSD. Camera not started.");
    queueEvent("recording_refused", "\"reason\":\"sd_write_error\"");
    return;
  }
  // Camera initialization may begin acquisition immediately, so light comes first.
  digitalWrite(D1, HIGH);
  delay(250);
  if (!initCamera()) {
    fault = true;
    aviFile.close(); idxFile.close();
    SD.remove(aviPath); SD.remove(idxPath);
    queueEvent("recording_fault", "\"reason\":\"camera_init\"");
    return;
  }
  uint8_t header[AVI_HEADER_SIZE];
  buildAviHeader(header, frameWidth, frameHeight, FRAME_INTERVAL_MS * 1000, 0, 0, 0, 0);
  aviFile.write(header, AVI_HEADER_SIZE);
  aviPos = AVI_HEADER_SIZE;
  byteBudget = freeBytes - FREE_RESERVE_BYTES;
  frames = failedFrames = 0;
  recordingStartedAt = lastFrameAt = lastReportAt = lastFlushAt = millis();
  capturing = true;
  recordingActive = true;
  Serial.printf("RECORDING %s (%lux%lu MJPEG): LED on. Press again to stop. Microphone off.\n",
                aviPath.c_str(), (unsigned long)frameWidth, (unsigned long)frameHeight);
  char details[96];
  snprintf(details, sizeof(details), "\"recording_id\":\"%s\",\"width\":%lu,\"height\":%lu",
           name, (unsigned long)frameWidth, (unsigned long)frameHeight);
  queueEvent("recording_started", details);
}

void captureFrame() {
  camera_fb_t* frame = esp_camera_fb_get();
  if (!frame) {
    ++failedFrames;
    Serial.println("Frame acquisition failed; stopping recording.");
    stopRecording("camera_error");
    return;
  }
  const uint32_t len = frame->len;
  uint8_t chunk[8], entry[16];
  putFcc(chunk, "00dc"); put32(chunk + 4, len);
  putFcc(entry, "00dc"); put32(entry + 4, 0x10); put32(entry + 8, aviPos - MOVI_FOURCC_OFFSET); put32(entry + 12, len);
  const uint8_t pad = 0;
  bool ok = aviFile.write(chunk, 8) == 8 && aviFile.write(frame->buf, len) == len;
  if (ok && (len & 1)) ok = aviFile.write(&pad, 1) == 1;
  if (ok && frames == SNAPSHOT_FRAME) offerSnapshot(frame->buf, len);
  esp_camera_fb_return(frame);
  // The index entry is written only after its frame, so recovery never trusts missing data.
  if (ok) ok = idxFile.write(entry, 16) == 16;
  if (!ok) {
    ++failedFrames;
    Serial.println("microSD write failed; stopping recording.");
    sdReady = false;
    stopRecording("sd_write_error");
    return;
  }
  aviPos += 8 + len + (len & 1);
  ++frames;
  if (aviPos >= byteBudget) stopRecording("sd_full");
}

// ================================================================ IMU (core 0)
int sdaPin = 5, sclPin = 6; // D4 / D5
uint8_t imuAddress = 0, imuIdentity = 0;
const char* sensorModel = "unidentified";
uint32_t imuReadErrors = 0, imuRecoveries = 0;
uint8_t consecutiveImuFailures = 0;

bool readRegisters(uint8_t addr, uint8_t reg, uint8_t* data, size_t length) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, length, true) != length) return false;
  for (size_t i = 0; i < length; ++i) data[i] = Wire.read();
  return true;
}

bool writeRegister(uint8_t addr, uint8_t reg, uint8_t value) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.write(value);
  return Wire.endTransmission() == 0;
}

void startBus() {
  Wire.begin(sdaPin, sclPin);
  Wire.setClock(100000);
  Wire.setTimeOut(50);
}

// Frees a sensor stuck mid-byte (holding SDA low) after a loose wire or brown-out:
// clock SCL up to nine times until SDA is released, then issue a STOP condition.
void recoverBus() {
  Wire.end();
  pinMode(sdaPin, INPUT_PULLUP);
  pinMode(sclPin, OUTPUT_OPEN_DRAIN);
  digitalWrite(sclPin, HIGH);
  for (int i = 0; i < 9 && digitalRead(sdaPin) == LOW; ++i) {
    digitalWrite(sclPin, LOW); delayMicroseconds(5);
    digitalWrite(sclPin, HIGH); delayMicroseconds(5);
  }
  pinMode(sdaPin, OUTPUT_OPEN_DRAIN);
  digitalWrite(sdaPin, LOW); delayMicroseconds(5);
  digitalWrite(sclPin, HIGH); delayMicroseconds(5);
  digitalWrite(sdaPin, HIGH); delayMicroseconds(5);
  startBus();
}

bool configureImuAt(uint8_t addr) {
  uint8_t identity = 0;
  if (!readRegisters(addr, 0x75, &identity, 1)) return false;
  const char* model = nullptr;
  if (identity == 0x68) model = "MPU-6050";
  else if (identity == 0x70) model = "MPU-6500";
  else if (identity == 0x71 || identity == 0x73) model = "MPU-925x";
  if (!model) {
    Serial.printf("IMU 0x%02X: unsupported WHO_AM_I 0x%02X; refusing to publish guessed values.\n", addr, identity);
    return false;
  }
  // Shared MPU6xxx/925x register layout: wake, +/-250 deg/s, +/-2 g, DLPF, 100 Hz.
  if (!writeRegister(addr, 0x6B, 0x01)) return false;
  vTaskDelay(pdMS_TO_TICKS(100));
  if (!writeRegister(addr, 0x1B, 0x00) || !writeRegister(addr, 0x1C, 0x00) ||
      !writeRegister(addr, 0x1A, 0x03) || !writeRegister(addr, 0x19, 0x09)) return false;
  uint8_t range[2] = {};
  if (!readRegisters(addr, 0x1B, range, 2) || (range[0] & 0x18) || (range[1] & 0x18)) return false;
  imuAddress = addr;
  imuIdentity = identity;
  sensorModel = model;
  consecutiveImuFailures = 0;
  imuHealthy = true;
  Serial.printf("IMU ready: %s at 0x%02X; SDA=GPIO%d SCL=GPIO%d.\n", model, addr, sdaPin, sclPin);
  return true;
}

bool findImuOnCurrentPins() {
  return configureImuAt(0x68) || configureImuAt(0x69);
}

// Tries the wired orientation, then the reversed D4/D5 orientation (keeps the one that works).
bool probeImu() {
  if (findImuOnCurrentPins()) return true;
  Wire.end();
  std::swap(sdaPin, sclPin);
  startBus();
  if (findImuOnCurrentPins()) return true;
  Wire.end();
  std::swap(sdaPin, sclPin);
  startBus();
  return false;
}

void markImuLost(const char* why) {
  if (imuAddress) Serial.printf("IMU lost (%s); recovering the I2C bus and re-detecting.\n", why);
  imuAddress = 0;
  imuHealthy = false;
  ++imuRecoveries;
  recoverBus();
}

bool readImu(float acceleration[3], float angularVelocity[3]) {
  uint8_t data[14];
  if (!imuAddress) return false;
  bool ok = readRegisters(imuAddress, 0x3B, data, sizeof(data));
  if (ok) { // a disconnected or stuck bus reads as all 0x00 or all 0xFF
    bool allZero = true, allOnes = true;
    for (uint8_t b : data) { allZero &= b == 0x00; allOnes &= b == 0xFF; }
    ok = !allZero && !allOnes;
  }
  if (!ok) {
    ++imuReadErrors;
    if (++consecutiveImuFailures >= IMU_FAILURES_BEFORE_RECOVERY) markImuLost("repeated read failures");
    return false;
  }
  consecutiveImuFailures = 0;
  for (int i = 0; i < 3; ++i) {
    const int16_t rawAccel = int16_t((uint16_t(data[2 * i]) << 8) | data[2 * i + 1]);
    const int16_t rawGyro = int16_t((uint16_t(data[8 + 2 * i]) << 8) | data[9 + 2 * i]);
    acceleration[i] = rawAccel * (9.80665f / 16384.0f); // includes gravity
    angularVelocity[i] = rawGyro / 131.0f;
  }
  return true;
}

// Detects a sensor that reset (back in sleep mode) or changed identity without read errors.
void checkImuHealth() {
  if (!imuAddress) return;
  uint8_t identity = 0, power = 0;
  if (!readRegisters(imuAddress, 0x75, &identity, 1) || identity != imuIdentity) { markImuLost("identity check failed"); return; }
  if (readRegisters(imuAddress, 0x6B, &power, 1) && (power & 0x40)) {
    Serial.println("IMU reset to sleep mode (power glitch?); reconfiguring.");
    if (!configureImuAt(imuAddress)) markImuLost("reconfigure failed");
  }
}

// ================================================================ network (core 0)
WiFiClientSecure tls;
PubSubClient mqtt(tls);
bool networkEnabled = false, wifiReported = false, mdnsStarted = false;
int activeNetwork = -1; // index into WIFI_SSIDS of the network being joined

// Scans, then joins the strongest saved network in range (home Wi-Fi or phone hotspot).
void joinBestNetwork() {
  WiFi.disconnect(false);
  const int found = WiFi.scanNetworks();
  int best = -1;
  long bestRssi = -1000;
  for (int n = 0; n < WIFI_COUNT; ++n) {
    long rssi = -1000;
    for (int i = 0; i < found; ++i)
      if (WiFi.SSID(i) == WIFI_SSIDS[n] && WiFi.RSSI(i) > rssi) rssi = WiFi.RSSI(i);
    if (rssi == -1000) { Serial.printf("Wi-Fi scan: '%s' not in range.\n", WIFI_SSIDS[n]); continue; }
    Serial.printf("Wi-Fi scan: '%s' signal %ld dBm.%s\n", WIFI_SSIDS[n], rssi,
                  rssi < -80 ? " Weak: check the U.FL antenna is attached." : "");
    if (rssi > bestRssi) { bestRssi = rssi; best = n; }
  }
  WiFi.scanDelete();
  if (best < 0) {
    Serial.printf("No saved network in range (%d networks seen); rescanning in 20 s.\n", found);
    return;
  }
  activeNetwork = best;
  Serial.printf("Joining '%s'.\n", WIFI_SSIDS[best]);
  WiFi.begin(WIFI_SSIDS[best], WIFI_PASSWORDS[best]);
}

// TLS to one candidate address, verifying the broker certificate by its fixed name,
// so the laptop's IP can change between networks without a new certificate.
bool connectTo(IPAddress ip, const char* how) {
  if (ip == IPAddress(0, 0, 0, 0)) return false;
  tls.stop();
  if (!tls.connect(ip, 8883, MQTT_CERT_NAME, MQTT_CA, nullptr, nullptr)) {
    Serial.printf("Server not reachable at %s (%s).\n", ip.toString().c_str(), how);
    return false;
  }
  mqtt.setServer(ip, 8883); // PubSubClient reuses the open TLS connection
  if (mqtt.connect(bootId, DEVICE_ID, MQTT_PASSWORD)) {
    Serial.printf("MQTT server %s (%s).\n", ip.toString().c_str(), how);
    return true;
  }
  tls.stop();
  return false;
}

bool connectMqtt() {
  IPAddress ip;
  if (activeNetwork >= 0 && MQTT_HOSTS[activeNetwork][0] && ip.fromString(MQTT_HOSTS[activeNetwork]) &&
      connectTo(ip, "saved address")) return true;
  if (MQTT_SERVER_MDNS_NAME[0] && mdnsStarted) {
    ip = MDNS.queryHost(MQTT_SERVER_MDNS_NAME, 2000);
    if (ip == IPAddress(0, 0, 0, 0)) Serial.printf("Laptop '%s' not found by name on this network.\n", MQTT_SERVER_MDNS_NAME);
    else if (connectTo(ip, "found by name")) return true;
  }
  return false;
}

// Streams the pending snapshot JPEG to MQTT; PubSubClient's small buffer is not used.
void sendPendingSnapshot() {
  if (!mqtt.connected()) return;
  portENTER_CRITICAL(&snapshotLock);
  uint8_t* buf = snapshotBuf;
  const size_t len = snapshotLen;
  char id[16];
  strlcpy(id, snapshotId, sizeof(id));
  snapshotBuf = nullptr;
  portEXIT_CRITICAL(&snapshotLock);
  if (!buf) return;
  char topic[96];
  snprintf(topic, sizeof(topic), "%s%s", SNAPSHOT_TOPIC_PREFIX, id);
  bool ok = mqtt.beginPublish(topic, len, false);
  for (size_t sent = 0; ok && sent < len;) {
    const size_t n = mqtt.write(buf + sent, min<size_t>(len - sent, 4096));
    ok = n > 0;
    sent += n;
  }
  ok = mqtt.endPublish() && ok;
  if (ok) {
    Serial.printf("Snapshot for %s sent (%u bytes).\n", id, (unsigned)len);
    char details[96];
    snprintf(details, sizeof(details), "\"recording_id\":\"%s\",\"bytes\":%u", id, (unsigned)len);
    queueEvent("snapshot_sent", details);
    free(buf);
    return;
  }
  Serial.println("Snapshot send failed; will retry after MQTT reconnects.");
  mqtt.disconnect(); // a partial publish leaves the stream unusable
  portENTER_CRITICAL(&snapshotLock);
  const bool slotFree = snapshotBuf == nullptr;
  if (slotFree) { snapshotBuf = buf; snapshotLen = len; strlcpy(snapshotId, id, sizeof(snapshotId)); }
  portEXIT_CRITICAL(&snapshotLock);
  if (!slotFree) free(buf); // a newer snapshot replaced it
}
uint32_t retryAt = 0, backoffMs = 2000, lastWifiRetry = 0, lastNetStatus = 0, sequenceNumber = 0;

void serviceNetwork() {
  if (pendingUsbEpoch) {
    // Never change the clock under an active TLS connection.
    mqtt.disconnect();
    tls.stop();
    struct timeval utc = {time_t(pendingUsbEpoch), 0};
    if (settimeofday(&utc, nullptr) == 0)
      Serial.println("Clock synchronized from trusted USB laptop; TLS validation remains enabled.");
    pendingUsbEpoch = 0;
    retryAt = 0;
  }
  if (!networkEnabled) return;
  if (WiFi.status() != WL_CONNECTED) {
    mqttUp = false;
    wifiReported = false;
    // Rescan and pick again, so leaving home Wi-Fi switches to the hotspot (and back).
    if (millis() - lastWifiRetry >= 20000) { lastWifiRetry = millis(); joinBestNetwork(); }
    if (millis() - lastNetStatus > 10000) {
      Serial.printf("Wi-Fi pending; status=%d. Recording and IMU sampling continue.\n", WiFi.status());
      lastNetStatus = millis();
    }
    return;
  }
  if (!wifiReported) {
    Serial.printf("Wi-Fi connected to '%s'; XIAO IP: %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    wifiReported = true;
    if (!mdnsStarted) mdnsStarted = MDNS.begin("group18-glasses");
    mqtt.disconnect(); // a new network means a new route to the laptop
    tls.stop();
    retryAt = 0;
  }
  if (time(nullptr) < 1700000000) {
    if (millis() - lastNetStatus > 10000) {
      Serial.println("Waiting for network clock (or USB TIME command) before verified TLS.");
      lastNetStatus = millis();
    }
    return;
  }
  if (!mqtt.connected()) {
    mqttUp = false;
    const uint32_t now = millis();
    if (int32_t(now - retryAt) < 0) return;
    if (!connectMqtt()) {
      Serial.printf("MQTT pending; state=%d; retry after %lu ms.\n", mqtt.state(), (unsigned long)backoffMs);
      retryAt = now + backoffMs;
      backoffMs = min(backoffMs * 2, uint32_t(60000));
      return;
    }
    backoffMs = 2000;
    mqttUp = true;
    Serial.println("MQTT connected with credentials and server certificate validation.");
  }
  mqtt.loop();
  EventMessage m;
  while (mqtt.connected() && xQueuePeek(eventQueue, &m, 0) == pdTRUE) {
    if (!mqtt.publish(EVENTS_TOPIC, m.json, false)) break; // keep it queued, retry later
    xQueueReceive(eventQueue, &m, 0);
  }
  sendPendingSnapshot();
}

void publishSample(const float a[3], const float g[3]) {
  if (!mqtt.connected()) return;
  char ts[32];
  isoTimestamp(ts, sizeof(ts));
  char payload[900];
  snprintf(payload, sizeof(payload),
      "{\"device_id\":\"%s\",\"device_model\":\"XIAO-ESP32S3-Sense\","
      "\"source\":\"xiao_imu\",\"sensor_model\":\"%s\",\"sensor_whoami\":%u,"
      "\"boot_id\":\"%s\",\"sequence\":%lu,\"event\":\"motion_sample\","
      "\"timestamp\":\"%s\",\"uptime_s\":%lu,\"rssi_dbm\":%ld,"
      "\"recording\":%d,\"imu_read_errors\":%lu,\"imu_recoveries\":%lu,\"dropped_events\":%lu,"
      "\"acceleration_m_s2\":[%.5f,%.5f,%.5f],\"angular_velocity_deg_s\":[%.5f,%.5f,%.5f]}",
      DEVICE_ID, sensorModel, imuIdentity, bootId, (unsigned long)sequenceNumber, ts,
      (unsigned long)(millis() / 1000), (long)WiFi.RSSI(), recordingActive ? 1 : 0,
      (unsigned long)imuReadErrors, (unsigned long)imuRecoveries, (unsigned long)droppedEvents,
      a[0], a[1], a[2], g[0], g[1], g[2]);
  if (mqtt.publish(TELEMETRY_TOPIC, payload, false)) ++sequenceNumber;
}

// One-time wiring diagnostic: idle SDA/SCL should both read HIGH; an IMU ACKs at 0x68/0x69.
void scanI2c() {
  Serial.printf("I2C diagnostics: SDA(GPIO%d)=%d SCL(GPIO%d)=%d (idle bus should be 1/1).\n",
                sdaPin, digitalRead(sdaPin), sclPin, digitalRead(sclPin));
  unsigned found = 0;
  for (uint8_t address = 8; address < 120; ++address) {
    Wire.beginTransmission(address);
    if (Wire.endTransmission() == 0) { Serial.printf("I2C ACK at 0x%02X\n", address); ++found; }
  }
  if (!found) Serial.println("No I2C device answered: check IMU power (3V3/GND) and the SDA/SCL wires.");
  // Wire test: with the XIAO pulling the lines DOWN weakly, a line still reads HIGH only
  // if the IMU breakout's own pull-up resistor is connected to it through the jumper.
  Wire.end();
  for (int pin : {sdaPin, sclPin}) pinMode(pin, INPUT_PULLDOWN);
  delay(5);
  for (int pin : {sdaPin, sclPin})
    Serial.printf("Wire test GPIO%d (%s): %s\n", pin, pin == 5 ? "D4" : "D5",
                  digitalRead(pin) ? "HIGH - connected to a pulled-up IMU line"
                                   : "LOW - no IMU pull-up seen: wire not connected (or breakout has no pull-ups)");
  startBus();
}

void networkTask(void*) {
  startBus();
  if (!probeImu()) {
    scanI2c();
    Serial.println("No IMU found in either D4/D5 orientation; retrying every 5 s. No readings fabricated.");
  }
  networkEnabled = WIFI_COUNT > 0 && MQTT_PASSWORD[0] && MQTT_CA[0];
  if (networkEnabled) {
    WiFi.persistent(false);
    WiFi.setHostname("group18-glasses");
    WiFi.onEvent([](WiFiEvent_t event, WiFiEventInfo_t info) {
      // Print each reason once per change: failed logins repeat many times per second.
      // 15/202/204 usually mean a wrong Wi-Fi password; 201 means the SSID was not found.
      static uint8_t lastReason = 0;
      if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED && info.wifi_sta_disconnected.reason != lastReason) {
        lastReason = info.wifi_sta_disconnected.reason;
        Serial.printf("Wi-Fi disconnected: reason %u.\n", lastReason);
      }
    });
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    WiFi.setAutoReconnect(true);
    joinBestNetwork();
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    tls.setCACert(MQTT_CA);
    mqtt.setBufferSize(1536);
    mqtt.setSocketTimeout(3);
  } else {
    Serial.println("Wi-Fi/MQTT not configured (run scripts/prepare_firmware.py --xiao): recording and USB IMU only.");
  }
  uint32_t lastSample = 0, lastProbe = 0, lastHealth = millis(), lastPrint = 0;
  for (;;) {
    serviceNetwork();
    if (scanRequested) { scanRequested = false; if (!imuAddress) probeImu(); scanI2c(); }
    const uint32_t now = millis();
    if (!imuAddress && now - lastProbe >= 5000) { lastProbe = now; probeImu(); }
    if (now - lastHealth >= IMU_HEALTH_INTERVAL_MS) { lastHealth = now; checkImuHealth(); }
    if (now - lastSample >= SAMPLE_INTERVAL_MS) {
      lastSample = now;
      float a[3], g[3];
      if (readImu(a, g)) {
        publishSample(a, g);
        if (!recordingActive || now - lastPrint >= 5000) { // keep serial quiet while recording
          lastPrint = now;
          Serial.printf("REAL IMU %s: accel [%.3f, %.3f, %.3f] m/s^2; gyro [%.3f, %.3f, %.3f] deg/s%s\n",
              sensorModel, a[0], a[1], a[2], g[0], g[1], g[2], mqttUp ? " (sent)" : "");
        }
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ================================================================ USB commands (core 1)
// "TIME <utc epoch>": bench clock sync for TLS (physical USB only).  "LS": list recordings.
// "I2C": print SDA/SCL line levels and every address that answers.
void serviceUsbCommands() {
  static char command[40];
  static size_t used = 0;
  static bool overflow = false;
  while (Serial.available()) {
    const char ch = Serial.read();
    if (ch == '\r') continue;
    if (ch != '\n') {
      if (used < sizeof(command) - 1) command[used++] = ch; else overflow = true;
      continue;
    }
    command[used] = '\0';
    if (!overflow && strncmp(command, "TIME ", 5) == 0) {
      char* end = nullptr;
      const unsigned long long epoch = strtoull(command + 5, &end, 10);
      if (end != command + 5 && *end == '\0' && epoch >= 1700000000ULL && epoch < 4102444800ULL)
        pendingUsbEpoch = uint32_t(epoch);
      else Serial.println("Rejected invalid USB time command.");
    } else if (!overflow && strcmp(command, "I2C") == 0) {
      scanRequested = true;
    } else if (!overflow && strcmp(command, "LS") == 0) {
      if (capturing) Serial.println("LS: unavailable while recording.");
      else listRecordings();
    }
    used = 0;
    overflow = false;
  }
}

// ================================================================ setup / loop
void setup() {
  pinMode(D1, OUTPUT);
  digitalWrite(D1, LOW);
  pinMode(D2, INPUT_PULLUP);
  Serial.begin(115200);
  const uint32_t start = millis();
  while (!Serial && millis() - start < 2500) delay(10);
  snprintf(bootId, sizeof(bootId), "xiao-%08lx-%08lx",
           (unsigned long)esp_random(), (unsigned long)esp_random());
  eventQueue = xQueueCreate(16, sizeof(EventMessage));
  Serial.println("Group18 glasses: button recording to microSD + IMU telemetry. Microphone never initialized.");
  if (mountSd()) recoverInterruptedRecordings();
  else Serial.println("No microSD card detected. Insert a FAT32 card; recording is refused without one.");
  xTaskCreatePinnedToCore(networkTask, "network", 16384, nullptr, 1, nullptr, 0);
  rawButton = stableButton = digitalRead(D2);
  changedAt = millis();
  queueEvent("boot", "");
  Serial.println("READY: camera off. Release button, then press D2 to start recording; press again to stop.");
}

void loop() {
  serviceUsbCommands();
  const uint32_t now = millis();
  const int reading = digitalRead(D2);
  if (reading != rawButton) { rawButton = reading; changedAt = now; }
  if (now - changedAt >= DEBOUNCE_MS) {
    // A button held during reset cannot start capture: require a stable release.
    if (rawButton == HIGH) armed = true;
    if (stableButton != rawButton) {
      stableButton = rawButton;
      if (stableButton == LOW && armed) {
        armed = false;
        if (capturing) stopRecording("button");
        else startRecording();
      }
    }
  }
  if (capturing) {
    const uint32_t t = millis();
    if (t - lastFrameAt >= FRAME_INTERVAL_MS) { lastFrameAt = t; captureFrame(); }
    if (capturing && t - recordingStartedAt >= MAX_RECORDING_MS) stopRecording("max_duration");
    if (capturing && t - lastFlushAt >= FLUSH_INTERVAL_MS) {
      lastFlushAt = t;
      aviFile.flush(); // frames before their index entries
      idxFile.flush();
    }
  }
  if (now - lastReportAt >= 2000) {
    lastReportAt = now;
    Serial.printf("STATE=%s button=%s frames=%lu failed=%lu LED=%s sd=%s imu=%s mqtt=%s%s%s\n",
                  fault ? "FAULT" : capturing ? "RECORDING" : "IDLE",
                  rawButton == LOW ? "PRESSED" : "RELEASED", (unsigned long)frames,
                  (unsigned long)failedFrames, digitalRead(D1) ? "ON" : "OFF",
                  sdReady ? "ok" : "missing", imuHealthy ? "ok" : "missing",
                  mqttUp ? "up" : networkEnabled ? "down" : "off",
                  capturing ? " file=" : "", capturing ? aviPath.c_str() : "");
  }
  delay(2);
}
