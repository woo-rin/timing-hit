// 배선 테스트 (라이브러리 필요 없음)

// 업로드 후 시리얼 모니터 115200 으로 열고, 화면에 적힌 대로 켜지는지 보세요.
// 순서: LED 4개 -> 자리 1~4 -> 세그먼트 a~g -> 버튼/조이스틱 확인 -> 반복

const byte SEG[7] = {2, 3, 4, 5, 6, 7, 8};      // a b c d e f g
const char SEGN[] = "abcdefg";
const byte DIG[4] = {9, 10, 11, 12};           // 자리1~4 (공통 음극: LOW=켜짐)
const byte LEDP[4] = {A3, A4, A5, 13};
const char* LEDN[4] = {"초록 LED (볼, A3)", "노랑 LED (스트라이크, A4)", "빨강 LED (아웃, A5)", "파랑 LED (안타, D13)"};
const byte BTN = A2, JX = A0, JY = A1;

void allOff() {
  for (byte i = 0; i < 7; i++) digitalWrite(SEG[i], LOW);
  for (byte i = 0; i < 4; i++) digitalWrite(DIG[i], HIGH);
}

// 한 번에 세그먼트 1칸만 켜서 빠르게 돌림 (저항이 자리 쪽에 있어서 이렇게 해야 밝기가 같음)
void showFor(unsigned long ms, byte digMask, byte segMask) {
  unsigned long t = millis();
  while (millis() - t < ms) {
    for (byte d = 0; d < 4; d++) {
      if (!(digMask & (1 << d))) continue;
      for (byte s = 0; s < 7; s++) {
        if (!(segMask & (1 << s))) continue;
        allOff();
        digitalWrite(SEG[s], HIGH);
        digitalWrite(DIG[d], LOW);
        delayMicroseconds(400);
      }
    }
  }
  allOff();
}

void setup() {
  Serial.begin(115200);
  for (byte i = 0; i < 7; i++) pinMode(SEG[i], OUTPUT);
  for (byte i = 0; i < 4; i++) { pinMode(DIG[i], OUTPUT); pinMode(LEDP[i], OUTPUT); }
  pinMode(BTN, INPUT_PULLUP);
  allOff();
  Serial.println(F("=== 배선 테스트 시작 ==="));
}

void loop() {
  Serial.println(F("\n[1단계] LED 하나씩"));
  for (byte i = 0; i < 4; i++) {
    Serial.print(F("  지금 켜져야 함: ")); Serial.println(LEDN[i]);
    digitalWrite(LEDP[i], HIGH); delay(1200); digitalWrite(LEDP[i], LOW); delay(200);
  }

  Serial.println(F("\n[2단계] 자리 하나씩 (그 자리에 8 이 떠야 함)"));
  for (byte d = 0; d < 4; d++) {
    Serial.print(F("  자리 ")); Serial.print(d + 1);
    Serial.print(F(" (D")); Serial.print(DIG[d]); Serial.println(F(") 에 8"));
    showFor(1500, 1 << d, 0x7F);
    delay(200);
  }

  Serial.println(F("\n[3단계] 세그먼트 한 칸씩 (4자리 모두 같은 칸)"));
  Serial.println(F("  위치:  a=위  b=오른쪽위  c=오른쪽아래  d=아래  e=왼쪽아래  f=왼쪽위  g=가운데"));
  for (byte s = 0; s < 7; s++) {
    Serial.print(F("  세그먼트 ")); Serial.print(SEGN[s]);
    Serial.print(F(" (D")); Serial.print(SEG[s]); Serial.println(F(")"));
    showFor(1000, 0x0F, 1 << s);
    delay(150);
  }

  Serial.println(F("\n[4단계] 10초 동안 버튼 누르고 조이스틱 움직여 보기"));
  Serial.println(F("  버튼 누르면 파랑 LED 켜짐 / 조이스틱 값: 가운데 약 512, 끝 0 또는 1023"));
  unsigned long t = millis();
  while (millis() - t < 10000) {
    bool pressed = digitalRead(BTN) == LOW;
    digitalWrite(13, pressed);
    Serial.print(F("  버튼: ")); Serial.print(pressed ? F("눌림  ") : F("안눌림"));
    Serial.print(F("   X(A0): ")); Serial.print(analogRead(JX));
    Serial.print(F("   Y(A1): ")); Serial.println(analogRead(JY));
    delay(250);
  }
  digitalWrite(13, LOW);
  Serial.println(F("\n=== 한 바퀴 끝, 다시 시작 ==="));
}
