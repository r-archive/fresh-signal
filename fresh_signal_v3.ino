/*
 * FRESH SIGNAL v3 — 스마트 음식 보관통
 * 알려 주고(Signal), 지키고(Lock), 나눈다(Share)
 *
 * 보드   : ESP32 DevKit V1 (Arduino IDE 보드 이름: "ESP32 Dev Module")
 * 라이브러리 (라이브러리 매니저에서 설치)
 *   - MFRC522            (GithubCommunity / miguelbalboa)
 *   - DHT sensor library (Adafruit)  + Adafruit Unified Sensor
 *   - ESP32Servo         (Kevin Harrington, 3.x 이상)
 * 시리얼 모니터: 115200 baud, 줄 끝 "새 줄(Newline)"
 *
 * ★ 블루투스(BLE)를 쓰므로 업로드 전에 꼭:
 *     툴 → Partition Scheme → "Huge APP (3MB No OTA/1MB SPIFFS)"
 *   (기본 설정이면 "Sketch too big" 오류가 날 수 있어요. BLE를 끄려면 아래 USE_BLE을 0으로)
 *
 * 앱 연동: '@'로 시작하는 줄은 앱이 읽는 상태 보고예요.
 *   USB(bridge.py)와 블루투스(BLE, 이름 FRESH-SIGNAL-01) 양쪽으로 똑같이 보내요.
 *   @T=4.2  @D=3  @LID=OPEN|LOCK  @SHARE=1|0  @HEAT=1|0  @SENSOR=FAIL|OK  @EVENT=DENIED  @HB
 *   앱에서 오는 명령: o (원격 열기 = 등록 카드와 같음), n 1 / n 0 (나눔 켜기/끄기)
 *
 * 규칙표: 동작 규칙표 v3
 *   상태     : 신선(초록, 잎 90°) / 주의(노랑, 잎 55°) / 만료(빨강, 잎 10°)
 *   우선순위 : 만료 > 나눔 > 주의 > 신선  (잎은 항상 신선도 표시)
 *   기간     : min(앱 기간, 보관통 기간)
 */

#include <stdarg.h>
#include <SPI.h>
#include <MFRC522.h>
#include <DHT.h>
#include <ESP32Servo.h>
#include <WiFi.h>
#include <WebServer.h>
#include <LittleFS.h>

// ═════════ 와이파이 앱 (휴대폰 → FRESH_SIGNAL 와이파이 → http://192.168.4.1) ═════════
// 앱 화면 파일은 LittleFS(보관통 저장공간)에 들어 있어요. 앱의 규칙·알림은 휴대폰 브라우저가 처리해요.
const char* AP_SSID = "FRESH_SIGNAL";
#include "secrets.h"
WebServer web(80);

// 시리얼로 나가는 모든 줄을 기억해 두었다가 앱(/dev)에 넘겨 줘요. USB 시리얼은 그대로 나가요.
const int LOG_N = 64;
String   logLines[LOG_N];
uint32_t logSeq = 0;          // 지금까지 끝난 줄 수
char     logCur[200];
int      logCurLen = 0;

class TeeSerial : public Stream {
public:
  void begin(unsigned long baud) { Serial.begin(baud); }
  int available() override { return Serial.available(); }
  int read() override { return Serial.read(); }
  int peek() override { return Serial.peek(); }
  void flush() override { Serial.flush(); }
  size_t write(uint8_t c) override { Serial.write(c); tee(c); return 1; }
  size_t write(const uint8_t* b, size_t n) override { Serial.write(b, n); for (size_t i = 0; i < n; i++) tee(b[i]); return n; }
private:
  void tee(uint8_t c) {
    if (c == '\r') return;
    if (c == '\n') {
      if (logCurLen > 0) { logCur[logCurLen] = 0; logLines[logSeq % LOG_N] = String(logCur); logSeq++; logCurLen = 0; }
      return;
    }
    if (logCurLen < (int)sizeof(logCur) - 1) logCur[logCurLen++] = (char)c;
  }
};
TeeSerial TeeOut;
#ifdef Serial
#undef Serial
#endif
#define Serial TeeOut

#ifndef USE_BLE
#define USE_BLE 0          // 1 = 블루투스 켜기, 0 = USB만 (이 PC는 블루투스가 없어 USB 브리지로 연결)
#endif
#if USE_BLE
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLE2902.h>
#endif

// ───────── 핀 (핀 연결표 v3) ─────────
const int PIN_RC522_SS  = 5;
const int PIN_RC522_RST = 22;   // SCK 18, MISO 19, MOSI 23 은 SPI 기본 핀
const int PIN_DHT       = 4;
const int PIN_LOCK      = 13;
const int PIN_LEAF      = 14;
const int PIN_LED_R     = 27;   // 실제 배선: 빨강 다리가 D27
const int PIN_LED_G     = 26;
const int PIN_LED_B     = 25;   // 실제 배선: 파랑 다리가 D25
const int PIN_BUTTON    = 33;   // INPUT_PULLUP, 누르면 LOW

// ───────── 각도 (실제 보관통에 맞게 조정) ─────────
const int LEAF_FRESH   = 55;    // 사용자 요청: 신선 55도
const int LEAF_WARN    = 90;    // 사용자 요청: 주의·임박 90도
const int LEAF_EXPIRED = 10;
const int LEAF_WIGGLE  = 12;    // 신선일 때 흔드는 폭(°)
const bool LEAF_WIGGLE_ON = false;  // 사용자 요청: 신선일 때 잎 흔들기 끔 (true로 바꾸면 다시 흔들어요)
const int LOCK_CLOSED  = 0;     // ★ 걸쇠가 걸리는 각도로 맞추세요
const int LOCK_OPEN    = 90;    // ★ 걸쇠가 풀리는 각도로 맞추세요

// ───────── 핵심 숫자 (3일, 8°C, 30분, 10초) ─────────
const long          WARN_DAYS      = 2;                 // 1~2일 남음 → 주의
const float         HEAT_LIMIT_C   = 8.0;
const unsigned long HEAT_MS        = 30UL * 60 * 1000;  // 30분
const unsigned long OPEN_MS        = 10UL * 1000;       // 열림 유지 10초
const unsigned long BUTTON_WIN_MS  = 10UL * 1000;       // 카드 후 버튼 대기 10초
const unsigned long SENSOR_FAIL_MS = 60UL * 1000;       // 센서 실패 60초
const unsigned long DAY_MS         = 24UL * 60 * 60 * 1000;
const unsigned long DHT_EVERY_MS   = 2000;              // DHT11 읽기 간격
const unsigned long WIGGLE_EVERY   = 10UL * 1000;       // 10초마다 흔들기
const unsigned long SERVO_REST_MS  = 600;               // 움직인 뒤 서보 쉬기(떨림·전류 줄이기)

// ───────── 등록 카드 (여러 개 가능) ─────────
// 카드를 대면 시리얼에 "UID: XX XX XX XX"가 찍혀요. 그 값을 그대로 복사해 넣으세요.
const char* REGISTERED_UIDS[] = {
  CARD_UID,   // 카드 (내 태그)
};
const int REGISTERED_COUNT = sizeof(REGISTERED_UIDS) / sizeof(REGISTERED_UIDS[0]);

// ───────── 객체 ─────────
MFRC522 rfid(PIN_RC522_SS, PIN_RC522_RST);
DHT dht(PIN_DHT, DHT11);
Servo lockServo;
Servo leafServo;

enum Fresh { FRESH, WARN, EXPIRED };
const char* FRESH_NAME[] = { "신선", "주의", "만료" };

void shareOn();
void shareOff();
void handleCommand(char* line);
void checkWifi();
void resetReports();
void reclaimLedPins();

// ═════════ 블루투스 (Nordic UART Service, 앱과 같은 UUID) ═════════
#if USE_BLE
const char* BLE_NAME = "FRESH-SIGNAL-01";   // 앱은 이름이 FRESH로 시작하는 장치를 찾아요
#define NUS_SERVICE "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_RX      "6e400002-b5a3-f393-e0a9-e50e24dcca9e"   // 앱 → 보관통 (명령)
#define NUS_TX      "6e400003-b5a3-f393-e0a9-e50e24dcca9e"   // 보관통 → 앱 (@상태)

BLECharacteristic* bleTx = nullptr;
volatile bool bleConnected = false;
volatile bool bleJustConnected = false;
volatile bool bleJustDisconnected = false;
portMUX_TYPE bleMux = portMUX_INITIALIZER_UNLOCKED;
char bleIn[128];
volatile int bleInLen = 0;
char bleCmd[32];
int bleCmdLen = 0;

class FreshServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer* s) { bleConnected = true; bleJustConnected = true; }
  void onDisconnect(BLEServer* s) { bleConnected = false; bleJustDisconnected = true; }
};

class FreshRxCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) {        // 블루투스 작업 안에서 불려요: 복사만 하고 처리는 loop()에서
    auto v = c->getValue();
    portENTER_CRITICAL(&bleMux);
    for (size_t i = 0; i < v.length() && bleInLen < (int)sizeof(bleIn); i++) bleIn[bleInLen++] = v[i];
    portEXIT_CRITICAL(&bleMux);
  }
};

void setupBle() {
  BLEDevice::init(BLE_NAME);
  BLEServer* server = BLEDevice::createServer();
  server->setCallbacks(new FreshServerCallbacks());
  BLEService* svc = server->createService(NUS_SERVICE);
  bleTx = svc->createCharacteristic(NUS_TX, BLECharacteristic::PROPERTY_NOTIFY);
  bleTx->addDescriptor(new BLE2902());
  BLECharacteristic* rx = svc->createCharacteristic(NUS_RX, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rx->setCallbacks(new FreshRxCallbacks());
  svc->start();
  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(NUS_SERVICE);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
  Serial.printf("[BLE] \"%s\" 이름으로 연결을 기다려요\n", BLE_NAME);
}

void bleSend(const char* s) {
  if (!bleConnected || !bleTx) return;
  size_t n = strlen(s);
  for (size_t i = 0; i < n; i += 20) {         // 기본 패킷 크기 20바이트씩
    size_t k = (n - i > 20) ? 20 : n - i;
    bleTx->setValue((uint8_t*)(s + i), k);
    bleTx->notify();
    delay(4);
  }
}
#endif

// 앱이 읽는 상태 줄: USB 시리얼과 블루투스에 똑같이 보내요
void appLine(const char* fmt, ...) {
  char buf[48];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Serial.println(buf);
#if USE_BLE
  char line[52];
  snprintf(line, sizeof(line), "%s\n", buf);
  bleSend(line);
#endif
}

// 기간
long          boxDays    = 3;      // 보관통 기간 (d 명령)
unsigned long boxSetAt   = 0;
bool          appActive  = false;  // 앱 기간 (a 명령, 지금은 시리얼로 흉내)
long          appDays    = 0;
unsigned long appSetAt   = 0;

// 온도
bool          tempFixed     = false;   // t 명령
float         tempFixedVal  = 0;
bool          simFail       = false;   // x 명령
float         lastTemp      = NAN;
float         lastHum       = NAN;
unsigned long lastDhtAt     = 0;
unsigned long lastGoodAt    = 0;
bool          sensorFailed  = false;
bool          heatCounting  = false;
unsigned long heatStartAt   = 0;
bool          heatLatched   = false;   // 고온 30분이 한 번이라도 채워졌는지

// 잠금·나눔
bool          isOpen        = false;
bool          sharing       = false;
bool          lockPending   = false;
unsigned long lockStartAt   = 0;
bool          btnWindow     = false;   // 등록 카드 후 10초 버튼 대기
unsigned long btnWindowAt   = 0;

// 서보 관리
int           leafTarget    = -1;
unsigned long leafRestAt    = 0;
bool          leafAttached  = false;
unsigned long lockRestAt    = 0;
bool          lockAttached  = false;
unsigned long lastWiggleAt  = 0;
int           wiggleStep    = 0;
unsigned long wiggleStepAt  = 0;

// 버튼
int           btnLastRead   = HIGH;
int           btnStable     = HIGH;
unsigned long btnChangedAt  = 0;

// 시리얼 입력
char          cmdBuf[32];
int           cmdLen        = 0;

Fresh lastFresh = FRESH;

// 앱 보고 (마지막으로 보낸 값)
long          repDays   = -999;
int           repLid    = -1, repShare = -1, repHeat = -1;
float         repTemp   = NAN;
unsigned long repTempAt = 0, repHbAt = 0;

// ═════════ 기간 / 신선도 ═════════
long daysLeft(long setDays, unsigned long setAt) {
  return setDays - (long)((millis() - setAt) / DAY_MS);
}

long effectiveDays() {
  long d = daysLeft(boxDays, boxSetAt);
  if (appActive) {
    long a = daysLeft(appDays, appSetAt);
    if (a < d) d = a;
  }
  return d;
}

Fresh currentFresh() {
  long d = effectiveDays();
  if (d <= 0) return EXPIRED;
  if (d <= WARN_DAYS) return WARN;
  if (heatLatched && !sensorFailed) return WARN;  // 센서 실패 중에는 기간으로만 판단
  return FRESH;
}

// ═════════ LED ═════════
void setLed(bool r, bool g, bool b) {
  digitalWrite(PIN_LED_R, r ? HIGH : LOW);
  digitalWrite(PIN_LED_G, g ? HIGH : LOW);
  digitalWrite(PIN_LED_B, b ? HIGH : LOW);
}

// 사용자 요청: 나눔을 켜면 파랑은 5초만, 그 뒤에는 상태 색으로 돌아와요 (나눔은 계속 켜진 상태)
const unsigned long SHARE_BLUE_MS = 5UL * 1000;
unsigned long shareBlueAt = 0;

unsigned long ledTestUntil = 0;   // led 명령으로 색 시험 중이면 3초 동안 상태 색을 덮지 않아요

void showStateLed(Fresh f) {
  if (millis() < ledTestUntil) return;
  if (f == EXPIRED)   setLed(1, 0, 0);   // 만료 > 나눔
  else if (sharing && millis() - shareBlueAt < SHARE_BLUE_MS) setLed(0, 0, 1);   // 나눔 켠 뒤 5초만 파랑
  else if (f == WARN) setLed(1, 1, 0);
  else                setLed(0, 1, 0);
}

void blink(bool r, bool g, bool b, int times) {
  for (int i = 0; i < times; i++) {
    setLed(r, g, b); delay(180);
    setLed(0, 0, 0); delay(180);
  }
}

// ═════════ 서보 ═════════
int leafNow = -1;   // 잎에 마지막으로 준 각도

void moveLeaf(int angle) {
  if (!leafAttached) { leafServo.attach(PIN_LEAF, 500, 2400); leafAttached = true; reclaimLedPins(); }
  leafServo.write(angle);
  leafNow = angle;
  leafRestAt = millis();
}

void refreshLeaf() {   // 잎 각도를 같은 값으로 다시 써요 (잠금 서보 붙이기/떼기 뒤)
  if (leafAttached && leafNow >= 0) leafServo.write(leafNow);
}

// 서보를 붙이거나 뗀 뒤 LED 핀을 다시 일반 출력으로 되찾아요.
// (ESP32 코어 4.x에서 서보 PWM이 LED 핀을 잡으면 digitalWrite가 무시돼 파랑이 안 켜졌어요)
void reclaimLedPins() {
  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_LED_G, OUTPUT);
  pinMode(PIN_LED_B, OUTPUT);
}

void moveLock(int angle) {
  if (!lockAttached) { lockServo.attach(PIN_LOCK, 500, 2400); lockAttached = true; reclaimLedPins(); refreshLeaf(); }
  lockServo.write(angle);
  lockRestAt = millis();
}

void restServos() {
  unsigned long now = millis();
  // 잎 서보는 끄지 않아요: 꺼 두면 잎이 힘이 빠져 각도가 틀어져요.
  // 잠금 서보는 움직인 뒤 0.6초에 힘을 빼요: 계속 걸쇠를 누르면 전류가 커서 NFC 리더가 카드를 못 읽어요.
  if (lockAttached && now - lockRestAt >= SERVO_REST_MS) {
    lockServo.detach(); lockAttached = false;
    reclaimLedPins();
    refreshLeaf();   // 잠금 서보를 떼면서 잎 신호가 흔들렸을 수 있어 잎 각도를 다시 줘요
  }
}

void updateLeaf(Fresh f) {
  int target = (f == FRESH) ? LEAF_FRESH : (f == WARN) ? LEAF_WARN : LEAF_EXPIRED;
  unsigned long now = millis();

  if (target != leafTarget) {
    leafTarget = target;
    wiggleStep = 0;
    moveLeaf(target);
    lastWiggleAt = now;
    return;
  }
  if (f != FRESH || !LEAF_WIGGLE_ON) return;

  // 신선: 10초마다 살짝 흔들기 (90 → 78 → 90 → 78 → 90)
  if (wiggleStep == 0 && now - lastWiggleAt >= WIGGLE_EVERY) {
    wiggleStep = 1; wiggleStepAt = now; moveLeaf(LEAF_FRESH - LEAF_WIGGLE);
  } else if (wiggleStep > 0 && now - wiggleStepAt >= 250) {
    wiggleStep++; wiggleStepAt = now;
    if (wiggleStep >= 5) { wiggleStep = 0; lastWiggleAt = now; moveLeaf(LEAF_FRESH); }
    else moveLeaf((wiggleStep % 2 == 1) ? LEAF_FRESH - LEAF_WIGGLE : LEAF_FRESH);
  }
}

// ═════════ 잠금 ═════════
void openBox() {
  if (isOpen) return;          // 이미 열려 있으면 서보를 다시 붙이지 않아요
  Serial.println("[잠금] 열림");
  isOpen = true;
  moveLock(LOCK_OPEN);
}

void closeBox() {
  isOpen = false;
  lockPending = false;
  moveLock(LOCK_CLOSED);
  Serial.println("[잠금] 잠김");
}

void scheduleLock() {           // 10초 뒤 자동 잠김 예약(다시 부르면 10초 새로 셈)
  lockPending = true;
  lockStartAt = millis();
}

void startButtonWindow() {
  btnWindow = true;
  btnWindowAt = millis();
}

// ═════════ 카드 ═════════
bool isRegistered(const char* uid) {
  for (int i = 0; i < REGISTERED_COUNT; i++)
    if (strcmp(uid, REGISTERED_UIDS[i]) == 0) return true;
  return false;
}

// 버튼을 먼저 누르고 10초 안에 카드를 대도 나눔이 바뀌어요 (순서 상관없이)
bool          btnFirst   = false;
unsigned long btnFirstAt = 0;

void toggleShare() {
  if (currentFresh() == EXPIRED) {
    Serial.println("[나눔] 만료 상태에서는 나눔을 켤 수 없음 → 빨강 3번");
    blink(1, 0, 0, 3);
    return;
  }
  if (sharing) shareOff();
  else         shareOn();
}

void onRegisteredCard() {
  Fresh f = currentFresh();
  if (btnFirst && millis() - btnFirstAt < BUTTON_WIN_MS) {   // 버튼 → 카드 순서
    btnFirst = false;
    Serial.println("[카드] 버튼 뒤 등록 카드 → 나눔 바꾸기");
    toggleShare();
    return;
  }
  if (sharing) {
    // 나눔 중: 열린 상태 유지, 10초 안에 버튼 → 나눔 끄기
    Serial.println("[카드] 나눔 중 등록 카드 → 초록 2번, 열린 상태 유지 (10초 안에 버튼 = 나눔 끄기)");
    blink(0, 1, 0, 2);   // 카드를 읽었다는 표시 (나눔 중엔 뚜껑이 이미 열려 있어서 움직임이 없어요)
  } else {
    openBox();
    scheduleLock();
    if (f == EXPIRED) Serial.println("[카드] 만료 상태 → 회수용으로 열림, 10초 뒤 잠김");
    else              Serial.println("[카드] 등록 카드 → 열림, 10초 뒤 잠김 (10초 안에 버튼 = 나눔)");
  }
  startButtonWindow();
}

void onUnknownCard() {
  appLine("@EVENT=DENIED");
  if (sharing) {
    Serial.println("[카드] 미등록 태그 (나눔 중) → 파랑 2번, 열린 상태 유지");
    blink(0, 0, 1, 2);
  } else {
    Serial.println("[카드] 미등록 태그 → 빨강 3번, 상태 변화 없음");
    blink(1, 0, 0, 3);
  }
}

void checkCard() {
  if (!rfid.PICC_IsNewCardPresent()) return;
  if (!rfid.PICC_ReadCardSerial()) return;

  char uid[32] = "";
  for (byte i = 0; i < rfid.uid.size && i < 10; i++) {
    char part[4];
    snprintf(part, sizeof(part), i == 0 ? "%02X" : " %02X", rfid.uid.uidByte[i]);
    strcat(uid, part);
  }
  bool ok = isRegistered(uid);
  Serial.printf("[카드] UID: %s → %s\n", uid, ok ? "등록" : "미등록");

  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();

  if (ok) onRegisteredCard();
  else    onUnknownCard();
}

// ═════════ 버튼 ═════════
void onButton() {
  if (btnWindow && millis() - btnWindowAt < BUTTON_WIN_MS) {   // 카드 → 버튼 순서
    btnWindow = false;
    Serial.println("[버튼] 카드 뒤 버튼 → 나눔 바꾸기");
    toggleShare();
    return;
  }
  btnFirst = true;
  btnFirstAt = millis();
  Serial.println("[버튼] 눌림 → 10초 안에 등록 카드를 대면 나눔이 바뀌어요 (파랑 1번)");
  blink(0, 0, 1, 1);
}

void shareOn() {
  sharing = true;
  shareBlueAt = millis();
  lockPending = false;
  openBox();
  Serial.println("[나눔] 켜짐 → 파랑 5초 뒤 상태 색, 열린 상태 유지");
}

void shareOff() {
  sharing = false;
  scheduleLock();
  showStateLed(currentFresh());   // 끄면 바로 상태 색으로
  Serial.println("[나눔] 꺼짐 → 바로 상태 색, 10초 뒤 잠김");
}

void checkButton() {
  int r = digitalRead(PIN_BUTTON);
  unsigned long now = millis();
  if (r != btnLastRead) { btnLastRead = r; btnChangedAt = now; }
  if (now - btnChangedAt > 40 && r != btnStable) {
    btnStable = r;
    if (btnStable == LOW) onButton();
  }
}

// ═════════ 온도 센서 ═════════
void readSensor() {
  unsigned long now = millis();
  if (now - lastDhtAt < DHT_EVERY_MS) return;
  lastDhtAt = now;

  float t;
  if (simFail)        t = NAN;
  else if (tempFixed) t = tempFixedVal;
  else { t = dht.readTemperature(); lastHum = dht.readHumidity(); }

  if (isnan(t)) {
    if (!sensorFailed && now - lastGoodAt >= SENSOR_FAIL_MS) {
      sensorFailed = true;
      heatCounting = false;
      Serial.println("[알림] 온도 센서 오류 60초 이상 → 기간으로만 판단합니다");
      appLine("@SENSOR=FAIL");
      blink(1, 0, 1, 2);   // 보라 2번
    }
    return;
  }

  lastTemp = t;
  lastGoodAt = now;
  if (sensorFailed) {
    sensorFailed = false;
    heatCounting = false;  // 고온 30분 새로 셈
    Serial.println("[알림] 온도 센서 복구 → 고온 30분을 새로 셉니다");
    appLine("@SENSOR=OK");
    blink(1, 0, 1, 2);
  }

  if (t > HEAT_LIMIT_C) {
    if (!heatCounting) { heatCounting = true; heatStartAt = now; }
    if (!heatLatched && now - heatStartAt >= HEAT_MS) {
      heatLatched = true;
      Serial.println("[온도] 8°C 초과 30분 → 주의");
    }
  } else {
    heatCounting = false;
  }
}

// ═════════ 시리얼 명령 ═════════
void printStatus() {
  Fresh f = currentFresh();
  Serial.println("──────── 현재 상태 ────────");
  Serial.printf("보관통 기간 : %ld일\n", daysLeft(boxDays, boxSetAt));
  if (appActive) Serial.printf("앱 기간     : %ld일\n", daysLeft(appDays, appSetAt));
  else           Serial.println("앱 기간     : 없음");
  Serial.printf("적용 기간   : %ld일 (작은 값)\n", effectiveDays());
  if (sensorFailed)    Serial.println("온도        : 센서 오류 (기간으로만 판단)");
  else if (isnan(lastTemp)) Serial.println("온도        : 아직 읽지 않음");
  else Serial.printf("온도        : %.1f°C%s\n", lastTemp, tempFixed ? " (t 고정)" : "");
  if (heatCounting) Serial.printf("고온 경과   : %lu초 / 1800초\n", (millis() - heatStartAt) / 1000);
  Serial.printf("고온 30분   : %s\n", heatLatched ? "채움 (주의 유지)" : "아니오");
  Serial.printf("신선도      : %s\n", FRESH_NAME[f]);
  Serial.printf("나눔        : %s\n", sharing ? "켜짐" : "꺼짐");
  Serial.printf("잠금        : %s", isOpen ? "열림" : "잠김");
  if (isOpen && lockPending) Serial.printf(" (%lu초 뒤 잠김)", (OPEN_MS - (millis() - lockStartAt)) / 1000);
  Serial.println();
  Serial.println("───────────────────────────");
}

void handleCommand(char* line) {
  char* cmd = strtok(line, " ");
  char* arg = strtok(NULL, " ");
  if (!cmd) return;

  if (strcmp(cmd, "d") == 0 && arg) {
    boxDays = atol(arg); boxSetAt = millis();
    heatLatched = false; heatCounting = false;   // 새 음식으로 보고 고온 기록 초기화
    Serial.printf("[명령] 보관통 기간 = %ld일 (고온 기록 초기화)\n", boxDays);
  } else if (strcmp(cmd, "a") == 0 && arg) {
    if (strcmp(arg, "off") == 0) { appActive = false; Serial.println("[명령] 앱 기간 지움"); }
    else { appActive = true; appDays = atol(arg); appSetAt = millis(); Serial.printf("[명령] 앱 기간 = %ld일\n", appDays); }
  } else if (strcmp(cmd, "t") == 0 && arg) {
    if (strcmp(arg, "off") == 0) { tempFixed = false; Serial.println("[명령] 실제 온도 센서 사용"); }
    else { tempFixed = true; tempFixedVal = atof(arg); Serial.printf("[명령] 온도 %.1f°C로 고정\n", tempFixedVal); }
    lastDhtAt = millis() - DHT_EVERY_MS;   // 바로 반영
  } else if (strcmp(cmd, "h") == 0) {
    heatLatched = true;
    Serial.println("[명령] 고온 30분 지난 것으로 처리 → 주의");
  } else if (strcmp(cmd, "x") == 0) {
    simFail = !(arg && strcmp(arg, "off") == 0);
    Serial.println(simFail ? "[명령] 센서 고장 흉내 (60초 뒤 알림)" : "[명령] 센서 고장 흉내 끔");
    lastDhtAt = millis() - DHT_EVERY_MS;
  } else if (strcmp(cmd, "o") == 0) {           // 앱에서 원격 열기 (등록 카드와 같은 동작)
    Serial.println("[앱] 원격 열기");
    onRegisteredCard();
  } else if (strcmp(cmd, "n") == 0 && arg) {    // 앱에서 나눔 켜기/끄기 (규칙은 버튼과 같음)
    bool on = strcmp(arg, "1") == 0 || strcmp(arg, "on") == 0;
    if (on && currentFresh() == EXPIRED) { Serial.println("[앱] 만료 상태에서는 나눔을 켤 수 없음"); blink(1, 0, 0, 3); }
    else if (on && !sharing) shareOn();
    else if (on && sharing) { shareBlueAt = millis(); Serial.println("[나눔] 이미 켜져 있음 → 파랑 5초 다시"); }
    else if (!on && sharing) shareOff();
    else Serial.println("[나눔] 이미 꺼져 있음");
    resetReports();   // 앱 화면과 나눔 상태를 다시 맞춰요
    btnWindow = false;
  } else if (strcmp(cmd, "c") == 0) {           // 시연: 등록 카드 흉내
    Serial.println("[시뮬] 등록 카드");
    onRegisteredCard();
  } else if (strcmp(cmd, "u") == 0) {           // 시연: 미등록 태그 흉내
    Serial.println("[시뮬] 미등록 태그");
    onUnknownCard();
  } else if (strcmp(cmd, "b") == 0) {           // 시연: 버튼 흉내
    Serial.println("[시뮬] 버튼");
    onButton();
  } else if (strcmp(cmd, "l") == 0 && arg) {   // 시험: 잎 각도 직접 (l off = 상태 각도로 되돌림)
    if (strcmp(arg, "off") == 0) { leafTarget = -1; Serial.println("[시험] 잎 → 상태 각도로 되돌림"); }
    else { int a = constrain(atoi(arg), 0, 180); moveLeaf(a); Serial.printf("[시험] 잎 %d도 (상태가 바뀌거나 l off 하면 되돌아가요)\n", a); }
  } else if (strcmp(cmd, "led") == 0 && arg) {  // 시험: LED 한 색만 3초 (led r / g / b)
    bool r = strcmp(arg, "r") == 0, g = strcmp(arg, "g") == 0, b = strcmp(arg, "b") == 0;
    setLed(r, g, b); ledTestUntil = millis() + 3000;
    Serial.printf("[시험] LED %s 3초 (빨강 D%d, 초록 D%d, 파랑 D%d)\n", r ? "빨강" : g ? "초록" : b ? "파랑" : "끔", PIN_LED_R, PIN_LED_G, PIN_LED_B);
  } else if (strcmp(cmd, "s") == 0) {
    printStatus();
  } else {
    Serial.println("명령: d N | a N | a off | t N | t off | h | x | x off | s | o | n 1 | n 0 | c | u | b | l N | l off | led r/g/b");
  }
}

void readSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (cmdLen > 0) { cmdBuf[cmdLen] = '\0'; handleCommand(cmdBuf); cmdLen = 0; }
    } else if (cmdLen < (int)sizeof(cmdBuf) - 1) {
      cmdBuf[cmdLen++] = c;
    }
  }
}

// ═════════ 상태 갱신 ═════════
void updateState() {
  unsigned long now = millis();
  Fresh f = currentFresh();

  if (f != lastFresh) {
    Serial.printf("[상태] %s → %s\n", FRESH_NAME[lastFresh], FRESH_NAME[f]);
    lastFresh = f;
  }

  // 충돌 결정: 나눔 중 만료 → 나눔 자동 해제, 10초 뒤 잠김
  if (sharing && f == EXPIRED) {
    sharing = false;
    scheduleLock();
    Serial.println("[나눔] 만료되어 자동 해제 → 10초 뒤 잠김");
  }

  if (btnWindow && now - btnWindowAt >= BUTTON_WIN_MS) btnWindow = false;
  if (isOpen && lockPending && !sharing && now - lockStartAt >= OPEN_MS) closeBox();

  showStateLed(f);
  updateLeaf(f);
}

// ═════════ 앱 보고 ═════════
void reportToApp() {
  unsigned long now = millis();
  long d = effectiveDays();
  if (d < 0) d = 0;
  if (d != repDays)                { repDays = d;             appLine("@D=%ld", d); }
  if ((int)isOpen != repLid)       { repLid = isOpen;         appLine(isOpen ? "@LID=OPEN" : "@LID=LOCK"); }
  if ((int)sharing != repShare)    { repShare = sharing;      appLine("@SHARE=%d", sharing ? 1 : 0); }
  int heat = (heatLatched && !sensorFailed) ? 1 : 0;
  if (heat != repHeat)             { repHeat = heat;          appLine("@HEAT=%d", heat); }
  if (!sensorFailed && !isnan(lastTemp) &&
      (isnan(repTemp) || fabs(lastTemp - repTemp) >= 0.2 || now - repTempAt >= 10000)) {
    repTemp = lastTemp; repTempAt = now;
    appLine("@T=%.1f", lastTemp);
  }
  if (now - repHbAt >= 5000) { repHbAt = now; appLine("@HB"); }
}

void resetReports() {          // 새로 연결된 앱에 지금 상태를 모두 다시 보내요
  repDays = -999; repLid = -1; repShare = -1; repHeat = -1; repTemp = NAN;
}

#if USE_BLE
void readBle() {
  if (bleJustConnected) {
    bleJustConnected = false;
    Serial.println("[BLE] 앱 연결됨");
    delay(300);                // 앱이 알림 구독을 마칠 시간
    resetReports();
  }
  if (bleJustDisconnected) {
    bleJustDisconnected = false;
    Serial.println("[BLE] 앱 연결 끊김 → 다시 기다려요");
    delay(200);
    BLEDevice::startAdvertising();
  }
  char tmp[128];
  int n;
  portENTER_CRITICAL(&bleMux);
  n = bleInLen;
  memcpy(tmp, bleIn, n);
  bleInLen = 0;
  portEXIT_CRITICAL(&bleMux);
  for (int i = 0; i < n; i++) {
    char c = tmp[i];
    if (c == '\n' || c == '\r') {
      if (bleCmdLen > 0) { bleCmd[bleCmdLen] = '\0'; Serial.printf("[BLE] 명령: %s\n", bleCmd); handleCommand(bleCmd); bleCmdLen = 0; }
    } else if (bleCmdLen < (int)sizeof(bleCmd) - 1) {
      bleCmd[bleCmdLen++] = c;
    }
  }
}
#endif

// ═════════ 와이파이 웹 ═════════
void webDev() {               // GET /dev?since=N → 그 뒤로 나온 줄들
  long since = web.hasArg("since") ? web.arg("since").toInt() : 0;
  if (since <= 0) { resetReports(); }          // 새로 연 화면: 지금 상태를 모두 다시 보내요
  if (since < 0 || (uint32_t)since > logSeq) since = 0;
  uint32_t from = (uint32_t)since;
  if (logSeq > (uint32_t)LOG_N && from < logSeq - LOG_N) from = logSeq - LOG_N;
  String out = "{\"seq\":" + String(logSeq) + ",\"lines\":[";
  for (uint32_t i = from; i < logSeq; i++) {
    if (i > from) out += ',';
    out += '"';
    const String& s = logLines[i % LOG_N];
    for (size_t k = 0; k < s.length(); k++) {
      char c = s[k];
      if (c == '"' || c == '\\') { out += '\\'; out += c; }
      else if ((uint8_t)c < 0x20) out += ' ';
      else out += c;
    }
    out += '"';
  }
  out += "]}";
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "application/json; charset=utf-8", out);
}

void webCmd() {               // GET /cmd?c=d%203 → 시리얼 명령과 똑같이 처리
  String c = web.arg("c");
  c.trim();
  if (c.length() == 0 || c.length() > 40) { web.send(400, "application/json", "{\"ok\":false}"); return; }
  char buf[48];
  c.toCharArray(buf, sizeof(buf));
  Serial.printf("[앱 명령] %s\n", buf);
  handleCommand(buf);
  web.sendHeader("Cache-Control", "no-store");
  web.send(200, "application/json", "{\"ok\":true}");
}

bool fsOk = false;

String mimeOf(const String& p) {
  if (p.endsWith(".html")) return "text/html; charset=utf-8";
  if (p.endsWith(".js"))   return "text/javascript; charset=utf-8";
  if (p.endsWith(".css"))  return "text/css; charset=utf-8";
  if (p.endsWith(".svg"))  return "image/svg+xml";
  if (p.endsWith(".png"))  return "image/png";
  if (p.endsWith(".json")) return "application/json";
  return "application/octet-stream";
}

bool serveFile(String path) {
  int q = path.indexOf('?');
  if (q >= 0) path = path.substring(0, q);
  if (path == "" || path.endsWith("/")) path += "index.html";
  if (!fsOk || !LittleFS.exists(path)) return false;
  File f = LittleFS.open(path, "r");
  if (!f || f.isDirectory()) { if (f) f.close(); return false; }
  web.sendHeader("Cache-Control", path.endsWith(".html") ? "no-cache" : "max-age=600");
  web.streamFile(f, mimeOf(path));
  f.close();
  return true;
}

void setupWeb() {
  fsOk = LittleFS.begin(false);
  if (!fsOk) Serial.println("[와이파이] 앱 파일 저장공간(LittleFS)을 열 수 없어요");
  else Serial.printf("[와이파이] 앱 파일 저장공간 %u KB 사용 · index.html %s\n", (unsigned)(LittleFS.usedBytes() / 1024), LittleFS.exists("/index.html") ? "있음" : "없음");
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);                       // 와이파이 절전 끔 (연결이 덜 끊겨요)
  WiFi.softAP(AP_SSID, AP_PASS, 6, 0, 4);     // 채널 6, 이름 보이게, 최대 4대
  WiFi.setTxPower(WIFI_POWER_15dBm);          // 송신 세기 조금 낮춤: 서보와 같이 움직일 때 전압 처짐 줄이기
  web.on("/dev", HTTP_GET, webDev);
  web.on("/cmd", HTTP_GET, webCmd);
  web.onNotFound([]() {
    if (web.uri().startsWith("/api/")) {   // 앱 규칙 코드가 아직 안 받아진 화면: 새로 고침 안내
      web.send(503, "application/json; charset=utf-8", "{\"error\":\"화면을 새로 고침해 주세요\"}");
      return;
    }
    if (serveFile(web.uri())) return;
    web.send(404, "text/plain; charset=utf-8", String("없는 파일이에요: ") + web.uri() + (fsOk ? "" : " (저장공간 열기 실패)"));
  });
  web.begin();
  Serial.printf("[와이파이] %s → http://%s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
}

// ═════════ setup / loop ═════════
void setup() {
  Serial.begin(115200);
  delay(300);

  pinMode(PIN_LED_R, OUTPUT);
  pinMode(PIN_LED_G, OUTPUT);
  pinMode(PIN_LED_B, OUTPUT);
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  setLed(0, 0, 0);

  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  lockServo.setPeriodHertz(50);
  leafServo.setPeriodHertz(50);

  SPI.begin();             // SCK 18, MISO 19, MOSI 23
  rfid.PCD_Init();
  dht.begin();
#if USE_BLE
  setupBle();
#endif
  setupWeb();

  unsigned long now = millis();
  boxSetAt = now;
  lastGoodAt = now;

  moveLock(LOCK_CLOSED);   // 시작은 잠김 
  delay(400);              // 두 서보가 동시에 움직이지 않게 (전압 처짐 방지)
  lastFresh = currentFresh();
  updateLeaf(lastFresh);

  Serial.println();
  Serial.println("=== FRESH SIGNAL v3 시작 ===");
  Serial.printf("등록 카드 %d개 | 명령: d N, a N, a off, t N, t off, h, x, x off, s, o, n 1, n 0\n", REGISTERED_COUNT);
  Serial.println("발표 전: t 5 와 d 3 을 넣어 두세요.");
}

void loop() {
  readSerial();
#if USE_BLE
  readBle();
#endif
  checkCard();
  checkButton();
  readSensor();
  updateState();
  restServos();
  reportToApp();
  web.handleClient();
  checkWifi();
}

// 와이파이가 꺼져 있으면 10초마다 다시 켜요
void checkWifi() {
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck < 10000) return;
  lastCheck = millis();
  if (WiFi.getMode() != WIFI_AP || WiFi.softAPIP() == IPAddress(0, 0, 0, 0)) {
    Serial.println("[와이파이] 꺼져 있어서 다시 켜요");
    WiFi.mode(WIFI_AP);
    WiFi.setSleep(false);
    WiFi.softAP(AP_SSID, AP_PASS, 6, 0, 4);
  }
}
