// XIAO ESP32S3 Sense 첫 점검용 스케치 (납땜 없이 USB만으로 테스트)
//
// 보드가 직접 작은 웹페이지를 띄운다. 같은 Wi-Fi(핫스팟)에 붙은 노트북 브라우저에서
// 시리얼에 찍힌 IP 또는 http://x1.local 로 접속하면:
//   - 카메라 사진 찍기 (해상도 비교)
//   - 마이크 3초 녹음 → 브라우저에서 바로 재생
//   - 메모리/PSRAM/Wi-Fi 상태
//   - 배터리 사용시간 테스트 (전류측정기 없이 "몇 분 버티는지" 기록)
//
// Arduino IDE 설정: 보드 "XIAO_ESP32S3", PSRAM "OPI PSRAM" (꼭 켜야 함)
// esp32 보드 패키지 3.x 기준 (3.3.12에서 확인)
//
// 웹서버는 Arduino WebServer 대신 esp_http_server 사용:
// WebServer는 연결을 하나씩만 처리해서, 브라우저가 열어둔 연결 뒤에 요청이 줄 서며
// 사진 요청이 수 초씩 들쭉날쭉 지연됐음.

#include "esp_camera.h"
#include "esp_http_server.h"
#include <WiFi.h>
#include <ESPmDNS.h>
#include <ESP_I2S.h>
#include <Preferences.h>
#include "secrets.h"

// XIAO ESP32S3 Sense 카메라 핀 (esp32 코어 CameraWebServer 예제의 camera_pins.h와 동일)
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

// 내장 PDM 마이크
#define MIC_CLK 42
#define MIC_DATA 41
#define MIC_RATE 16000

#define LED_PIN LED_BUILTIN  // GPIO21 주황 LED, LOW=켜짐

httpd_handle_t httpd = NULL;
I2SClass mic;
Preferences prefs;
SemaphoreHandle_t camLock;  // 웹 요청(httpd 태스크)과 부하 테스트(loop)가 카메라를 동시에 쓰지 않게

bool cameraOk = false;
bool micOk = false;

// 배터리 테스트 상태
volatile bool testing = false;
String testMode = "idle";  // idle: Wi-Fi만 켜고 대기 / load: 10초마다 사진 찍기
uint32_t testStartMs = 0;
uint32_t lastSaveMs = 0;
uint32_t lastLoadMs = 0;
long lastResultMin = -1;  // 지난 테스트에서 버틴 시간(분)
String lastResultMode = "";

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
  // 버퍼는 처음 frame_size 기준으로 잡히므로 가장 큰 크기로 초기화한 뒤 VGA로 내린다
  // (작게 초기화하고 나중에 키우면 큰 사진이 버퍼에 안 들어가 깨짐)
  c.frame_size = psramFound() ? FRAMESIZE_UXGA : FRAMESIZE_VGA;
  c.jpeg_quality = 12;
  c.fb_count = psramFound() ? 2 : 1;
  c.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  esp_err_t err = esp_camera_init(&c);
  if (err != ESP_OK) {
    Serial.printf("[camera] init failed 0x%x — 카메라 모듈이 커넥터에 끝까지 끼워졌는지 확인\n", err);
    return false;
  }
  sensor_t *s = esp_camera_sensor_get();
  s->set_framesize(s, FRAMESIZE_VGA);  // 기본은 640x480 (기존 ESP32-CAM과 같은 크기)
  Serial.printf("[camera] OK (sensor PID 0x%x)\n", s->id.PID);
  return true;
}

// 해상도 비교용
struct ResOpt { const char *name; framesize_t size; };
const ResOpt RES_OPTS[] = {
  {"VGA", FRAMESIZE_VGA},    // 640x480
  {"SVGA", FRAMESIZE_SVGA},  // 800x600
  {"XGA", FRAMESIZE_XGA},    // 1024x768
  {"SXGA", FRAMESIZE_SXGA},  // 1280x1024
  {"UXGA", FRAMESIZE_UXGA},  // 1600x1200
};
String currentRes = "VGA";

// camLock을 잡은 상태에서 호출
camera_fb_t *grabFresh() {
  camera_fb_t *old = esp_camera_fb_get();  // 버퍼에 남은 예전 프레임 버리기
  if (old) esp_camera_fb_return(old);
  return esp_camera_fb_get();
}

// ---------- 마이크 ----------
bool initMic() {
  mic.setPinsPdmRx(MIC_CLK, MIC_DATA);
  if (!mic.begin(I2S_MODE_PDM_RX, MIC_RATE, I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO)) {
    Serial.println("[mic] init failed");
    return false;
  }
  Serial.println("[mic] OK");
  return true;
}

// ---------- Wi-Fi ----------
// 주변 2.4GHz 네트워크 목록 (보드가 핫스팟을 실제로 보는지 확인용)
void scanNetworks() {
  int found = WiFi.scanNetworks();
  Serial.printf("[wifi] scan: %d networks\n", found);
  for (int i = 0; i < found; i++)
    Serial.printf("  %-32s ch%-3d rssi%d%s\n", WiFi.SSID(i).c_str(), WiFi.channel(i), WiFi.RSSI(i),
                  WiFi.SSID(i) == WIFI_SSID ? "   <== 찾음" : "");
  WiFi.scanDelete();
}

void connectWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  scanNetworks();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("[wifi] connecting to %s", WIFI_SSID);
  uint32_t t = millis();
  while (WiFi.status() != WL_CONNECTED) {
    digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    Serial.print(".");
    delay(300);
    if (millis() - t > 15000) {
      Serial.printf("\n[wifi] status=%d, retrying\n", WiFi.status());
      WiFi.disconnect();
      scanNetworks();
      WiFi.begin(WIFI_SSID, WIFI_PASS);
      t = millis();
    }
  }
  digitalWrite(LED_PIN, HIGH);
  Serial.printf("\n[wifi] OK  ->  http://%s  (또는 http://x1.local)\n", WiFi.localIP().toString().c_str());
}

// ---------- 배터리 사용시간 테스트 ----------
// 테스트 중에는 1분마다 경과 시간을 플래시에 저장한다.
// 배터리가 다 닳아 꺼진 뒤 USB를 꽂으면, 부팅할 때 마지막 저장값 = 버틴 시간.
void loadTestResult() {
  prefs.begin("x1test", false);
  if (prefs.getBool("testing", false)) {
    lastResultMin = prefs.getLong("min", 0);
    lastResultMode = prefs.getString("mode", "idle");
    prefs.putLong("lastMin", lastResultMin);
    prefs.putString("lastMode", lastResultMode);
    prefs.putBool("testing", false);
    Serial.printf("\n==============================\n");
    Serial.printf(" 배터리 테스트 결과: %ld분 버팀 (모드: %s)\n", lastResultMin, lastResultMode.c_str());
    Serial.printf("==============================\n\n");
  } else {
    lastResultMin = prefs.getLong("lastMin", -1);
    lastResultMode = prefs.getString("lastMode", "");
  }
}

void startTest(const String &mode) {
  testMode = mode;
  testStartMs = millis();
  lastSaveMs = millis();
  prefs.putBool("testing", true);
  prefs.putString("mode", mode);
  prefs.putLong("min", 0);
  testing = true;
  Serial.printf("[test] 배터리 테스트 시작 (모드: %s). 이제 USB를 뽑으세요.\n", mode.c_str());
}

void stopTest() {
  testing = false;
  prefs.putBool("testing", false);
  Serial.println("[test] 테스트 취소");
}

void tickTest() {
  if (!testing) return;
  uint32_t now = millis();
  if (now - lastSaveMs >= 60000) {
    lastSaveMs = now;
    long mins = (now - testStartMs) / 60000;
    prefs.putLong("min", mins);
    Serial.printf("[test] %ld분 경과\n", mins);
  }
  // 부하 모드: 실제 사용처럼 10초마다 사진 한 장 (버림)
  if (testMode == "load" && cameraOk && now - lastLoadMs >= 10000) {
    lastLoadMs = now;
    if (xSemaphoreTake(camLock, pdMS_TO_TICKS(5000))) {
      camera_fb_t *fb = grabFresh();
      if (fb) esp_camera_fb_return(fb);
      xSemaphoreGive(camLock);
    }
  }
}

// ---------- 웹 페이지 ----------
const char PAGE[] = R"HTML(<!doctype html>
<html lang="ko"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>x1 bring-up</title>
<style>
body{font-family:system-ui,sans-serif;max-width:680px;margin:20px auto;padding:0 14px;color:#222}
h1{font-size:20px}h2{font-size:16px;margin-top:28px;border-top:1px solid #ddd;padding-top:16px}
button{font-size:15px;padding:8px 14px;margin:4px 6px 4px 0;cursor:pointer}
img{max-width:100%;background:#eee;min-height:60px;display:block;margin-top:8px}
pre{background:#f4f4f4;padding:10px;font-size:13px;white-space:pre-wrap}
.ok{color:#080}.bad{color:#c00}.note{color:#666;font-size:13px}
</style></head><body>
<h1>x1 · XIAO ESP32S3 Sense 점검</h1>
<pre id="stats">불러오는 중…</pre>

<h2>1. 카메라</h2>
<div>해상도:
<button onclick="res('VGA')">640×480</button><button onclick="res('SVGA')">800×600</button><button onclick="res('XGA')">1024×768</button><button onclick="res('SXGA')">1280×1024</button><button onclick="res('UXGA')">1600×1200</button>
</div>
<button onclick="snap()">사진 찍기</button>
<div id="info" class="note"></div>
<img id="img" alt="">

<h2>2. 마이크</h2>
<button id="rec" onclick="rec()">3초 녹음</button>
<audio id="aud" controls style="width:100%;margin-top:8px"></audio>
<div class="note">버튼 누르고 바로 말하세요. 녹음이 끝나면 자동 재생됩니다.</div>

<h2>3. 배터리 사용시간 테스트</h2>
<div id="test"></div>
<button onclick="go('/test/start?mode=idle')">시작: 대기 모드</button>
<button onclick="go('/test/start?mode=load')">시작: 부하 모드 (10초마다 촬영)</button>
<button onclick="go('/test/stop')">취소</button>
<div class="note">배터리 완충 → 시작 버튼 → USB 뽑기 → 꺼질 때까지 방치 → USB 다시 꽂고 이 페이지(또는 시리얼)에서 결과 확인</div>

<script>
async function stats(){
  const s=await (await fetch('/stats')).json();
  const f=b=>b?'<span class=ok>OK</span>':'<span class=bad>실패</span>';
  document.getElementById('stats').innerHTML=
    'camera: '+f(s.camera)+'   mic: '+f(s.mic)+'   PSRAM: '+(s.psram?'<span class=ok>'+(s.psram/1048576).toFixed(1)+' MB</span>':'<span class=bad>없음 — Arduino IDE에서 OPI PSRAM 켜기</span>')+
    '\nheap free: '+(s.heap/1024).toFixed(0)+' KB   uptime: '+Math.floor(s.uptime/60)+'분 '+(s.uptime%60)+'초   wifi rssi: '+s.rssi+' dBm';
  document.getElementById('test').innerHTML= s.testing
    ? '<b>테스트 진행 중</b> ('+s.testMode+') · '+s.testMin+'분 경과 — 이제 USB를 뽑아도 됩니다'
    : (s.lastMin>=0 ? '지난 결과: <b>'+s.lastMin+'분</b> ('+s.lastMode+')' : '아직 결과 없음');
}
async function snap(){
  const info=document.getElementById('info');info.textContent='찍는 중…';
  const t=performance.now();
  const r=await fetch('/jpg?t='+Date.now());
  const blob=await r.blob();
  const ms=performance.now()-t;
  const cap=r.headers.get('X-Capture-Ms');
  const img=document.getElementById('img');img.src=URL.createObjectURL(blob);
  img.onload=()=>{info.textContent=img.naturalWidth+'×'+img.naturalHeight+' · '+(blob.size/1024).toFixed(0)+' KB · 카메라 '+(cap/1000).toFixed(2)+'초 / 전체 '+(ms/1000).toFixed(2)+'초'};
}
async function res(r){
  document.getElementById('info').textContent='해상도 바꾸는 중…';
  await fetch('/res?size='+r);snap();
}
async function rec(){
  const b=document.getElementById('rec');b.disabled=true;b.textContent='녹음 중…';
  const blob=await (await fetch('/wav')).blob();
  const a=document.getElementById('aud');a.src=URL.createObjectURL(blob);a.play();
  b.disabled=false;b.textContent='3초 녹음';
}
async function go(u){await fetch(u);stats()}
stats();setInterval(stats,5000);
</script></body></html>)HTML";

// ---------- 웹 핸들러 (esp_http_server) ----------
String queryArg(httpd_req_t *req, const char *key) {
  char q[64], v[32];
  if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return "";
  if (httpd_query_key_value(q, key, v, sizeof(v)) != ESP_OK) return "";
  return String(v);
}

esp_err_t sendText(httpd_req_t *req, const char *status, const char *text) {
  httpd_resp_set_status(req, status);
  httpd_resp_set_type(req, "text/plain");
  return httpd_resp_send(req, text, HTTPD_RESP_USE_STRLEN);
}

esp_err_t handleRoot(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/html; charset=utf-8");
  return httpd_resp_send(req, PAGE, HTTPD_RESP_USE_STRLEN);
}

esp_err_t handleJpg(httpd_req_t *req) {
  if (!cameraOk) return sendText(req, "500 Internal Server Error", "camera not ready");
  if (!xSemaphoreTake(camLock, pdMS_TO_TICKS(5000))) return sendText(req, "503 Service Unavailable", "camera busy");
  digitalWrite(LED_PIN, LOW);
  uint32_t t0 = millis();
  camera_fb_t *fb = grabFresh();
  uint32_t capMs = millis() - t0;
  if (!fb) {
    digitalWrite(LED_PIN, HIGH);
    xSemaphoreGive(camLock);
    return sendText(req, "500 Internal Server Error", "capture failed");
  }
  char capHdr[12];
  snprintf(capHdr, sizeof(capHdr), "%lu", (unsigned long)capMs);
  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_hdr(req, "X-Capture-Ms", capHdr);
  httpd_resp_set_hdr(req, "Access-Control-Expose-Headers", "X-Capture-Ms");
  uint32_t t1 = millis();
  esp_err_t r = httpd_resp_send(req, (const char *)fb->buf, fb->len);
  Serial.printf("[camera] %s %u bytes, capture %lums, send %lums\n", currentRes.c_str(), (unsigned)fb->len,
                (unsigned long)capMs, (unsigned long)(millis() - t1));
  esp_camera_fb_return(fb);
  digitalWrite(LED_PIN, HIGH);
  xSemaphoreGive(camLock);
  return r;
}

// Wi-Fi 진단용: 카메라/PSRAM과 무관하게 내부 RAM에 있는 60KB 더미 데이터 전송
// /jpg 와 번갈아 재서, 둘 다 흔들리면 Wi-Fi 링크 문제, /blob만 고르면 카메라·PSRAM 병목
static uint8_t blobBuf[60 * 1024];
esp_err_t handleBlob(httpd_req_t *req) {
  httpd_resp_set_type(req, "application/octet-stream");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, (const char *)blobBuf, sizeof(blobBuf));
}

esp_err_t handleRes(httpd_req_t *req) {
  if (!cameraOk) return sendText(req, "500 Internal Server Error", "camera not ready");
  String want = queryArg(req, "size");
  for (const ResOpt &o : RES_OPTS) {
    if (want == o.name) {
      if (!xSemaphoreTake(camLock, pdMS_TO_TICKS(5000))) return sendText(req, "503 Service Unavailable", "camera busy");
      sensor_t *s = esp_camera_sensor_get();
      s->set_framesize(s, o.size);
      currentRes = o.name;
      // 크기 바꾼 직후 프레임은 깨질 수 있어서 몇 장 버림
      for (int i = 0; i < 3; i++) {
        camera_fb_t *fb = esp_camera_fb_get();
        if (fb) esp_camera_fb_return(fb);
      }
      xSemaphoreGive(camLock);
      Serial.printf("[camera] resolution -> %s\n", o.name);
      return sendText(req, "200 OK", o.name);
    }
  }
  return sendText(req, "400 Bad Request", "unknown size");
}

esp_err_t handleWav(httpd_req_t *req) {
  if (!micOk) return sendText(req, "500 Internal Server Error", "mic not ready");
  digitalWrite(LED_PIN, LOW);
  size_t len = 0;
  uint8_t *wav = mic.recordWAV(3, &len);  // 16kHz 16bit mono, 헤더 포함
  digitalWrite(LED_PIN, HIGH);
  if (!wav) return sendText(req, "500 Internal Server Error", "record failed");
  // 소리 크기 대충 확인용 (헤더 44바이트 이후가 샘플)
  int16_t *s = (int16_t *)(wav + 44);
  size_t n = (len - 44) / 2;
  int32_t peak = 0;
  for (size_t i = 0; i < n; i++) peak = max(peak, (int32_t)abs(s[i]));
  Serial.printf("[mic] %u bytes, peak %ld / 32767\n", (unsigned)len, (long)peak);
  httpd_resp_set_type(req, "audio/wav");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t r = httpd_resp_send(req, (const char *)wav, len);
  free(wav);
  return r;
}

esp_err_t handleStats(httpd_req_t *req) {
  String j = "{";
  j += "\"camera\":" + String(cameraOk ? "true" : "false");
  j += ",\"mic\":" + String(micOk ? "true" : "false");
  j += ",\"psram\":" + String(ESP.getPsramSize());
  j += ",\"heap\":" + String(ESP.getFreeHeap());
  j += ",\"uptime\":" + String(millis() / 1000);
  j += ",\"rssi\":" + String(WiFi.RSSI());
  j += ",\"res\":\"" + currentRes + "\"";
  j += ",\"testing\":" + String(testing ? "true" : "false");
  j += ",\"testMode\":\"" + testMode + "\"";
  j += ",\"testMin\":" + String(testing ? (long)((millis() - testStartMs) / 60000) : 0L);
  j += ",\"lastMin\":" + String(lastResultMin);
  j += ",\"lastMode\":\"" + lastResultMode + "\"";
  j += "}";
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, j.c_str(), j.length());
}

esp_err_t handleTestStart(httpd_req_t *req) {
  startTest(queryArg(req, "mode") == "load" ? "load" : "idle");
  return sendText(req, "200 OK", "started");
}

esp_err_t handleTestStop(httpd_req_t *req) {
  stopTest();
  return sendText(req, "200 OK", "stopped");
}

void startWebServer() {
  httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
  cfg.server_port = 80;
  cfg.max_uri_handlers = 10;
  cfg.lru_purge_enable = true;  // 브라우저가 열어둔 연결이 쌓여도 오래된 것부터 정리
  cfg.stack_size = 8192;
  if (httpd_start(&httpd, &cfg) != ESP_OK) {
    Serial.println("[http] start failed");
    return;
  }
  const struct { const char *uri; esp_err_t (*fn)(httpd_req_t *); } routes[] = {
    {"/", handleRoot}, {"/jpg", handleJpg}, {"/res", handleRes}, {"/wav", handleWav}, {"/blob", handleBlob},
    {"/stats", handleStats}, {"/test/start", handleTestStart}, {"/test/stop", handleTestStop},
  };
  for (auto &r : routes) {
    httpd_uri_t u = {};
    u.uri = r.uri;
    u.method = HTTP_GET;
    u.handler = r.fn;
    httpd_register_uri_handler(httpd, &u);
  }
  Serial.println("[http] OK");
}

// ---------- 메인 ----------
void setup() {
  Serial.begin(115200);
  // USB 시리얼을 아무도 안 읽고 있을 때 로그 출력이 버퍼 빌 때까지 멈추지 않게 (안 하면 요청마다 ~2초 지연)
  Serial.setTxTimeoutMs(0);
  delay(1500);  // USB 시리얼 모니터가 붙을 시간
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);
  camLock = xSemaphoreCreateMutex();
  Serial.println("\n=== x1 XIAO ESP32S3 Sense bring-up ===");
  Serial.printf("[chip] %s rev%d, flash %u MB, PSRAM %u bytes\n", ESP.getChipModel(), ESP.getChipRevision(),
                (unsigned)(ESP.getFlashChipSize() / 1048576), (unsigned)ESP.getPsramSize());
  if (!psramFound()) Serial.println("[chip] PSRAM 없음! Tools > PSRAM > OPI PSRAM 으로 바꾸고 다시 업로드");

  loadTestResult();
  cameraOk = initCamera();
  micOk = initMic();
  connectWiFi();
  if (MDNS.begin("x1")) Serial.println("[mdns] http://x1.local");
  startWebServer();
  Serial.println("READY");
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) connectWiFi();
  tickTest();
  delay(20);
}
