// x1 원보드 에이전트 (XIAO ESP32S3 Sense)
// ATOM Echo(음성) + ESP32-CAM(사진) 두 보드가 하던 일을 한 보드로.
//
// 버튼 누르고 말하기 -> 음성을 서버 /api/voice 로 실시간 전송
//                     + 누른 순간 사진 한 장 찍어 /api/frame 으로 업로드 (별도 태스크, 음성 전송과 동시)
// 버튼 떼면        -> 서버가 보내는 AI 답변(TTS, 24kHz PCM)을 스피커로 재생
// 서버 코드는 기존 그대로 사용 (voice 라우트가 요청 시작 이후 도착한 사진을 기다림).
//
// 배선 (납땜 후):
//   MAX98357A  BCLK -> D1 (GPIO2)   LRC -> D2 (GPIO3)   DIN -> D3 (GPIO4)
//              VIN  -> BAT+ 패드 (5V 핀은 USB 꽂았을 때만 전원이 나와서 배터리로는 앰프가 꺼짐)   GND -> GND
//   버튼       D0 (GPIO1) <-> GND  (내부 풀업 사용)
// 납땜 전에는 보드의 BOOT 버튼(GPIO0)으로 대신 테스트 가능. 스피커 없으면 소리만 안 남.
//
// LED (주황 LED 하나): 빠른 깜빡=Wi-Fi 연결중, 꺼짐=대기, 켜짐=녹음, 느린 깜빡=생각중, 짧게 2번=에러
//
// Arduino 설정: 보드 "XIAO_ESP32S3", PSRAM "OPI PSRAM"

#include "esp_camera.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <ESP_I2S.h>
#include "secrets.h"

// ---------- 핀 ----------
#define PIN_BTN_BOOT 0  // 보드 BOOT 버튼 (납땜 전 테스트용)
#define PIN_BTN_EXT 1   // D0: 외부 버튼
#define PIN_SPK_BCLK 2  // D1
#define PIN_SPK_LRC 3   // D2
#define PIN_SPK_DIN 4   // D3
#define MIC_CLK 42      // 내장 PDM 마이크
#define MIC_DATA 41
#define LED_PIN LED_BUILTIN  // GPIO21, LOW=켜짐

// 카메라 (XIAO ESP32S3 Sense)
#define PWDN_GPIO_NUM -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM 10
#define SIOD_GPIO_NUM 40
#define SIOC_GPIO_NUM 39
#define Y9_GPIO_NUM 48
#define Y8_GPIO_NUM 11
#define Y7_GPIO_NUM 12
#define Y6_GPIO_NUM 14
#define Y5_GPIO_NUM 16
#define Y4_GPIO_NUM 18
#define Y3_GPIO_NUM 17
#define Y2_GPIO_NUM 15
#define VSYNC_GPIO_NUM 38
#define HREF_GPIO_NUM 47
#define PCLK_GPIO_NUM 13

// ---------- 설정 ----------
#define MIC_RATE 16000
#define SPK_RATE 24000  // OpenAI TTS pcm = 24kHz
#define MAX_RECORD_MS 30000
#define MIC_GAIN 8              // 녹음 볼륨 배율 (작게 들리면 올리기, 찢어지면 내리기). 2는 속삭임이 STT에서 빈칸으로 나옴
#define FRAME_SIZE FRAMESIZE_XGA  // 1024x768
#define FRAME_UPLOAD_DELAY_MS 300 // 서버가 음성 요청을 먼저 받도록 사진 업로드를 살짝 늦춤

I2SClass mic(I2S_NUM_0);  // PDM 수신은 I2S0만 가능
I2SClass spk(I2S_NUM_1);
bool cameraOk = false, micOk = false, spkOk = false;
TaskHandle_t frameTask = NULL;

void ledOn(bool on) { digitalWrite(LED_PIN, on ? LOW : HIGH); }

bool buttonDown() { return digitalRead(PIN_BTN_BOOT) == LOW || digitalRead(PIN_BTN_EXT) == LOW; }

// ---------- 카메라 ----------
bool initCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;
  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;
  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;
  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;
  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM;
  c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM;
  c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM;
  c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM;
  c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = FRAME_SIZE;
  c.jpeg_quality = 12;
  c.fb_count = 2;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  esp_err_t err = esp_camera_init(&c);
  if (err != ESP_OK) {
    Serial.printf("[camera] init failed 0x%x\n", err);
    return false;
  }
  Serial.println("[camera] OK");
  return true;
}

// 버튼 누를 때 깨어나서: 바로 한 장 찍고 -> 잠깐 기다렸다가 -> /api/frame 업로드
// 음성 스트리밍(loop 쪽)과 동시에 돌아야 해서 별도 태스크 (core 0)
void frameTaskFn(void *) {
  String url = String("http://") + SERVER_HOST + ":" + SERVER_PORT + "/api/frame";
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    uint32_t t0 = millis();
    camera_fb_t *old = esp_camera_fb_get();  // 버퍼에 남은 예전 프레임 버리기
    if (old) esp_camera_fb_return(old);
    camera_fb_t *fb = esp_camera_fb_get();
    if (!fb) {
      Serial.println("[frame] capture failed");
      continue;
    }
    uint32_t capMs = millis() - t0;
    int32_t wait = FRAME_UPLOAD_DELAY_MS - (int32_t)(millis() - t0);
    if (wait > 0) vTaskDelay(pdMS_TO_TICKS(wait));
    HTTPClient http;
    http.setTimeout(8000);
    http.begin(url);
    http.addHeader("Content-Type", "image/jpeg");
    uint32_t t1 = millis();
    int code = http.POST(fb->buf, fb->len);
    http.end();
    Serial.printf("[frame] %u bytes, capture %lums, upload %lums -> %d\n", (unsigned)fb->len, (unsigned long)capMs,
                  (unsigned long)(millis() - t1), code);
    esp_camera_fb_return(fb);
  }
}

// ---------- 오디오 ----------
bool initMic() {
  mic.setPinsPdmRx(MIC_CLK, MIC_DATA);
  if (!mic.begin(I2S_MODE_PDM_RX, MIC_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) {
    Serial.println("[mic] init failed");
    return false;
  }
  Serial.println("[mic] OK");
  return true;
}

bool initSpeaker() {
  spk.setPins(PIN_SPK_BCLK, PIN_SPK_LRC, PIN_SPK_DIN);
  // 스테레오로 열고 L=R 같은 샘플을 씀 (MAX98357A는 기본 (L+R)/2 출력)
  if (!spk.begin(I2S_MODE_STD, SPK_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO)) {
    Serial.println("[spk] init failed");
    return false;
  }
  Serial.println("[spk] OK (스피커가 안 달려 있어도 OK로 나옴)");
  return true;
}

// 모노 샘플을 스테레오(L=R)로 써서 재생
void writeMono(const int16_t *mono, size_t n) {
  static int16_t st[1024];
  while (n > 0) {
    size_t k = min(n, (size_t)512);
    for (size_t i = 0; i < k; i++) st[2 * i] = st[2 * i + 1] = mono[i];
    spk.write((const uint8_t *)st, k * 4);
    mono += k;
    n -= k;
  }
}

void writeSilence(int ms) {
  static int16_t z[256] = {0};
  int n = SPK_RATE * ms / 1000;
  for (int i = 0; i < n; i += 256) writeMono(z, 256);
}

void beep(int freq, int ms) {
  if (!spkOk) return;
  int n = SPK_RATE * ms / 1000;
  int16_t s[256];
  for (int i = 0; i < n; i += 256) {
    for (int j = 0; j < 256; j++) s[j] = (int16_t)(2500 * sin(2 * PI * freq * (i + j) / SPK_RATE));
    writeMono(s, 256);
  }
  writeSilence(30);
}

void errorSignal() {
  for (int i = 0; i < 2; i++) {
    ledOn(true);
    delay(120);
    ledOn(false);
    delay(120);
  }
  beep(300, 150);
  delay(80);
  beep(300, 150);
}

// ---------- HTTP helpers ----------
bool readLine(WiFiClient &c, String &out, uint32_t timeoutMs) {
  out = "";
  uint32_t t = millis();
  while (millis() - t < timeoutMs) {
    while (c.available()) {
      char ch = c.read();
      if (ch == '\n') {
        out.trim();
        return true;
      }
      out += ch;
    }
    if (!c.connected() && !c.available()) return out.length() > 0;
    // 서버 대기 중 "생각중" 표시: 느린 깜빡
    ledOn((millis() / 400) % 2);
    delay(2);
  }
  return false;
}

size_t readSome(WiFiClient &c, uint8_t *buf, size_t want, uint32_t timeoutMs) {
  uint32_t t = millis();
  while (!c.available()) {
    if (!c.connected() || millis() - t > timeoutMs) return 0;
    delay(2);
  }
  int n = c.read(buf, min((size_t)c.available(), want));
  return n > 0 ? n : 0;
}

// PCM16 재생 (홀수 바이트 경계 처리)
uint8_t carryByte;
bool hasCarry = false;
void playBytes(const uint8_t *p, size_t n) {
  static uint8_t tmp[1026] __attribute__((aligned(4)));
  size_t k = 0;
  if (hasCarry) {
    tmp[k++] = carryByte;
    hasCarry = false;
  }
  memcpy(tmp + k, p, n);
  k += n;
  if (k & 1) {
    carryByte = tmp[k - 1];
    hasCarry = true;
    k--;
  }
  if (k) writeMono((const int16_t *)tmp, k / 2);
}

void sendChunk(WiFiClient &c, const void *data, size_t len) {
  c.printf("%X\r\n", (unsigned)len);
  c.write((const uint8_t *)data, len);
  c.print("\r\n");
}

// ---------- 메인 동작 ----------
void talk() {
  WiFiClient client;
  client.setNoDelay(true);
  ledOn(true);
  if (!client.connect(SERVER_HOST, SERVER_PORT, 3000)) {
    Serial.println("[talk] server connect failed — 노트북에서 npm run dev 켜져 있는지 확인");
    errorSignal();
    return;
  }
  client.print("POST /api/voice HTTP/1.1\r\n");
  client.printf("Host: %s:%d\r\n", SERVER_HOST, SERVER_PORT);
  client.print("Content-Type: application/octet-stream\r\n");
  client.print("Transfer-Encoding: chunked\r\n");
  client.print("Connection: close\r\n\r\n");

  // 음성 요청을 연 직후 사진 태스크 깨우기 (찍기는 즉시, 업로드는 FRAME_UPLOAD_DELAY_MS 뒤)
  if (cameraOk) xTaskNotifyGive(frameTask);

  static int16_t samples[512];
  mic.readBytes((char *)samples, sizeof(samples));  // PDM 시작 잡음 버리기

  uint32_t start = millis();
  size_t total = 0;
  int32_t peak = 0;
  uint32_t clipped = 0;
  double sumSq = 0;
  while (buttonDown() && millis() - start < MAX_RECORD_MS) {
    size_t r = mic.readBytes((char *)samples, sizeof(samples));
    size_t n = r / 2;
    for (size_t i = 0; i < n; i++) {
      int32_t v = (int32_t)samples[i] * MIC_GAIN;
      if (v > 32767 || v < -32768) clipped++;
      samples[i] = (int16_t)constrain(v, -32768, 32767);
      int32_t a = abs((int32_t)samples[i]);
      if (a > peak) peak = a;
      sumSq += (double)samples[i] * samples[i];
    }
    sendChunk(client, samples, r);
    total += r;
  }
  client.print("0\r\n\r\n");
  ledOn(false);
  size_t nTotal = total / 2;
  // 소리 크기: 말소리 rms가 대략 1000~5000이면 적당, 수백이면 작음, clipped가 많으면 너무 큼
  Serial.printf("[talk] sent %.1fs of audio, peak %ld, rms %.0f, clipped %lu (gain x%d)\n", nTotal / (float)MIC_RATE,
                (long)peak, nTotal ? sqrt(sumSq / nTotal) : 0.0, (unsigned long)clipped, MIC_GAIN);

  // 응답 대기 (readLine 안에서 LED 느린 깜빡)
  String line;
  if (!readLine(client, line, 40000)) {
    Serial.println("[talk] no response");
    errorSignal();
    return;
  }
  Serial.println(line);
  bool ok = line.indexOf(" 200") > 0;
  bool chunked = false;
  while (readLine(client, line, 5000) && line.length() > 0) {
    line.toLowerCase();
    if (line.startsWith("transfer-encoding:") && line.indexOf("chunked") >= 0) chunked = true;
  }
  if (!ok) {
    errorSignal();
    client.stop();
    return;
  }

  // 재생
  ledOn(false);
  hasCarry = false;
  size_t played = 0;
  static uint8_t abuf[1024];
  if (chunked) {
    while (true) {
      if (!readLine(client, line, 15000)) break;
      if (line.length() == 0) continue;
      long n = strtol(line.c_str(), NULL, 16);
      if (n <= 0) break;
      while (n > 0) {
        size_t got = readSome(client, abuf, min((long)sizeof(abuf), n), 15000);
        if (!got) {
          n = -1;
          break;
        }
        playBytes(abuf, got);
        played += got;
        n -= got;
      }
      if (n < 0) break;
      readLine(client, line, 5000);  // chunk 끝 \r\n
    }
  } else {
    size_t got;
    while ((got = readSome(client, abuf, sizeof(abuf), 15000)) > 0) {
      playBytes(abuf, got);
      played += got;
    }
  }
  writeSilence(200);  // 끝부분 잘림/딸깍 방지
  ledOn(false);
  client.stop();
  Serial.printf("[talk] played %.1fs of reply\n", played / 2.0 / SPK_RATE);
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("[wifi] connecting to %s", WIFI_SSID);
  uint32_t t = millis();
  while (WiFi.status() != WL_CONNECTED) {
    ledOn(!digitalRead(LED_PIN));  // 빠른 깜빡
    Serial.print(".");
    delay(150);
    if (millis() - t > 15000) {
      Serial.printf("\n[wifi] status=%d, retrying\n", WiFi.status());
      WiFi.disconnect();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
      t = millis();
    }
  }
  ledOn(false);
  Serial.printf("\n[wifi] OK, IP: %s, server %s:%d\n", WiFi.localIP().toString().c_str(), SERVER_HOST, SERVER_PORT);
}

void setup() {
  Serial.begin(115200);
  Serial.setTxTimeoutMs(0);  // 시리얼 모니터 없을 때 로그 때문에 멈추지 않게 (S3 내장 USB)
  pinMode(LED_PIN, OUTPUT);
  ledOn(false);
  pinMode(PIN_BTN_BOOT, INPUT_PULLUP);
  pinMode(PIN_BTN_EXT, INPUT_PULLUP);
  delay(1000);
  Serial.println("\n=== x1 XIAO agent ===");
  if (!psramFound()) Serial.println("[chip] PSRAM 없음! OPI PSRAM 켜고 다시 업로드");

  cameraOk = initCamera();
  micOk = initMic();  // I2S0 (PDM) 먼저
  spkOk = initSpeaker();
  if (cameraOk) xTaskCreatePinnedToCore(frameTaskFn, "frame", 8192, NULL, 1, &frameTask, 0);

  connectWiFi();
  beep(880, 120);
  delay(60);
  beep(1320, 120);
  Serial.println("READY: 버튼(BOOT 또는 D0) 누른 채로 말하기");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  if (buttonDown() && micOk) {
    talk();
    while (buttonDown()) delay(10);
  }
  delay(10);
}
