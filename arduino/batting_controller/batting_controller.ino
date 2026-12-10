// Linux Batting - 아두이노 컨트롤러 v2
//   조이스틱으로 배트 위치를 옮기고, 버튼으로 타격한다.
//   PC(Linux 서버)가 보낸 판정에 맞춰 LED를 깜빡이고, 4자리 7세그먼트에 점수를 표시한다.
//
// ── 배선 (아두이노 우노, 18개 핀을 모두 사용) ─────────────────────────────
//   7세그먼트(4자리, 공통 캐소드)
//     세그먼트 a b c d e f g : D2 D3 D4 D5 D6 D7 D8  (저항 없이 바로)
//     자리 1 2 3 4         : D9 D10 D11 D12        (각각 저항 거쳐서, DP 점은 연결 안 함)
//   LED (핀 → 220Ω~1kΩ 저항 → 긴 다리, 짧은 다리 → GND)
//     볼(초록) A3   스트라이크(노랑) A4   아웃(빨강) A5   안타·홈런(파랑) D13
//   조이스틱 모듈 : VRx → A0, VRy → A1, +5V → 5V, GND → GND  (SW는 사용 안 함)
//   타격 버튼     : A2 ↔ GND  (내장 풀업 사용, 저항 필요 없음)
//   ※ D0, D1은 USB 통신용이라 비워 둔다.
//
// ── 시리얼 프로토콜 (115200 baud, 한 줄에 하나) ─────────────────────────────
//   아두이노 → PC
//     READY           부팅 완료
//     HIT <millis>    버튼이 눌린 순간
//     JOY <x> <y>     조이스틱 위치 (-100 ~ 100, 위쪽/오른쪽이 +). 움직일 때만 보냄
//   PC → 아두이노
//     P               투구 시작 (판정 LED 모두 끄기)
//     B<n>            볼 n개째 → 초록 LED n번 깜빡 (B4 = 볼넷, 길게 켜짐)
//     S<n>            스트라이크 n개째 → 노랑 LED n번 깜빡
//     O<n>            n아웃 → 빨강 LED n번 깜빡
//     H1 / H4         안타 / 홈런 → 파랑 LED (홈런은 빠르게 여러 번)
//     R<n>            7세그먼트에 점수 n 표시
//
// 필요한 라이브러리: SevSeg (Arduino IDE → 라이브러리 매니저에서 "SevSeg" 설치)

#include <SevSeg.h>

// ---------- 핀 ----------
const int PIN_JOY_X = A0;
const int PIN_JOY_Y = A1;
const int PIN_BUTTON = A2;
const int PIN_LED_BALL = A3;    // 초록
const int PIN_LED_STRIKE = A4;  // 노랑
const int PIN_LED_OUT = A5;     // 빨강
const int PIN_LED_HIT = 13;     // 파랑 (보드에 달린 L LED도 같이 켜짐)

byte digitPins[] = {9, 10, 11, 12};
byte segmentPins[] = {2, 3, 4, 5, 6, 7, 8};  // a~g, DP 없음

SevSeg sevseg;

// ---------- 버튼 디바운싱 ----------
const unsigned long DEBOUNCE_MS = 15;
int stableState = HIGH, lastReading = HIGH;
unsigned long lastChangeMs = 0;

// ---------- 조이스틱 ----------
const int JOY_DEADZONE = 8;           // 가운데 근처의 흔들림은 0으로 본다
const unsigned long JOY_PERIOD_MS = 30; // 최대 초당 33번 전송
const int JOY_MIN_CHANGE = 3;         // 이만큼 이상 움직였을 때만 전송
int joyCenterX = 512, joyCenterY = 512;
int lastSentX = 0, lastSentY = 0;
unsigned long lastJoyMs = 0;

// ---------- LED 깜빡임 (delay 없이 시간으로 관리) ----------
struct Blinker {
  int pin;
  int toggles;               // 남은 켜기/끄기 횟수
  unsigned long period;      // 한 번 켜지거나 꺼져 있는 시간
  unsigned long nextAt;
  bool on;
};
Blinker leds[4] = {
  {PIN_LED_BALL, 0, 0, 0, false},
  {PIN_LED_STRIKE, 0, 0, 0, false},
  {PIN_LED_OUT, 0, 0, 0, false},
  {PIN_LED_HIT, 0, 0, 0, false},
};
enum { L_BALL, L_STRIKE, L_OUT, L_HIT };

void blink(int which, int times, unsigned long period) {
  Blinker &b = leds[which];
  b.toggles = times * 2;
  b.period = period;
  b.nextAt = millis();
  b.on = false;
}

void allLedsOff() {
  for (int i = 0; i < 4; i++) {
    leds[i].toggles = 0;
    leds[i].on = false;
    digitalWrite(leds[i].pin, LOW);
  }
}

void updateLeds(unsigned long now) {
  for (int i = 0; i < 4; i++) {
    Blinker &b = leds[i];
    if (b.toggles > 0 && (long)(now - b.nextAt) >= 0) {
      b.on = !b.on;
      digitalWrite(b.pin, b.on ? HIGH : LOW);
      b.toggles--;
      b.nextAt = now + b.period;
    }
  }
}

// ---------- PC 명령 처리 ----------
char cmdBuf[16];
byte cmdLen = 0;

void handleCommand(const char *cmd) {
  char type = cmd[0];
  int n = atoi(cmd + 1);
  switch (type) {
    case 'P': allLedsOff(); break;
    case 'B': if (n >= 4) blink(L_BALL, 1, 1200); else blink(L_BALL, n, 180); break;
    case 'S': blink(L_STRIKE, n > 0 ? n : 1, 180); break;
    case 'O': blink(L_OUT, n > 0 ? n : 1, 220); break;
    case 'H': if (n == 4) blink(L_HIT, 6, 90); else blink(L_HIT, 1, 700); break;
    case 'R': sevseg.setNumber(constrain(n, 0, 9999)); break;
    default: break;  // 모르는 명령은 무시
  }
}

void readCommands() {
  while (Serial.available() > 0) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      cmdBuf[cmdLen] = '\0';
      if (cmdLen > 0) handleCommand(cmdBuf);
      cmdLen = 0;
    } else if (cmdLen < sizeof(cmdBuf) - 1) {
      cmdBuf[cmdLen++] = c;
    } else {
      cmdLen = 0;  // 너무 긴 줄은 버림
    }
  }
}

// ---------- 입력 ----------
int joyAxis(int raw, int center) {
  int v = raw - center;
  if (abs(v) < JOY_DEADZONE) return 0;
  long scaled = (long)v * 100 / (v > 0 ? (1023 - center) : center);
  return constrain((int)scaled, -100, 100);
}

void readJoystick(unsigned long now) {
  if (now - lastJoyMs < JOY_PERIOD_MS) return;
  lastJoyMs = now;
  int x = joyAxis(analogRead(PIN_JOY_X), joyCenterX);
  int y = -joyAxis(analogRead(PIN_JOY_Y), joyCenterY);  // 모듈은 위로 밀면 값이 작아져서 뒤집는다
  if (abs(x - lastSentX) >= JOY_MIN_CHANGE || abs(y - lastSentY) >= JOY_MIN_CHANGE ||
      ((x == 0) != (lastSentX == 0)) || ((y == 0) != (lastSentY == 0))) {
    Serial.print("JOY ");
    Serial.print(x);
    Serial.print(' ');
    Serial.println(y);
    lastSentX = x;
    lastSentY = y;
  }
}

void readButton(unsigned long now) {
  int reading = digitalRead(PIN_BUTTON);
  if (reading != lastReading) {
    lastChangeMs = now;
    lastReading = reading;
  }
  if ((now - lastChangeMs) > DEBOUNCE_MS && reading != stableState) {
    stableState = reading;
    if (stableState == LOW) {  // 눌린 순간만 보낸다
      Serial.print("HIT ");
      Serial.println(lastChangeMs);
    }
  }
}

void setup() {
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  for (int i = 0; i < 4; i++) pinMode(leds[i].pin, OUTPUT);

  // 7세그먼트: 공통 캐소드, 저항은 자리(DIG) 쪽 4개, DP 사용 안 함
  bool resistorsOnSegments = false;  // 저항을 자리(DIG) 쪽에 단 간단 배선
  bool updateWithDelays = false;
  bool leadingZeros = false;
  bool disableDecPoint = true;
  sevseg.begin(COMMON_CATHODE, 4, digitPins, segmentPins, resistorsOnSegments,
               updateWithDelays, leadingZeros, disableDecPoint);
  sevseg.setBrightness(90);
  sevseg.setNumber(0);

  // 켤 때 조이스틱을 건드리지 않은 위치를 가운데로 기억 (모듈마다 가운데 값이 조금씩 다름)
  joyCenterX = analogRead(PIN_JOY_X);
  joyCenterY = analogRead(PIN_JOY_Y);

  Serial.begin(115200);
  Serial.println("READY");
}

void loop() {
  unsigned long now = millis();
  readButton(now);
  readJoystick(now);
  readCommands();
  updateLeds(now);
  sevseg.refreshDisplay();  // 4자리를 빠르게 번갈아 켜야 하므로 매 loop마다 호출 (delay 금지)
}
