#include <LiquidCrystal_I2C.h>
#include <Wire.h>

constexpr uint8_t LDR_PIN = A0;
constexpr uint8_t SAMPLE_COUNT = 16;
constexpr unsigned long UPDATE_MS = 500;

LiquidCrystal_I2C lcd(0x27, 16, 2);

uint32_t referenceLux = 0;
bool referenceIsSet = false;

uint16_t readAveragedAdc() {
  uint32_t sum = 0;
  for (uint8_t i = 0; i < SAMPLE_COUNT; ++i) {
    sum += analogRead(LDR_PIN);
  }
  return (sum + SAMPLE_COUNT / 2) / SAMPLE_COUNT;
}

void readReferenceFromSerial() {
  static char buffer[11];
  static uint8_t length = 0;

  while (Serial.available()) {
    const char value = Serial.read();
    if (value == '\r') continue;
    if (value == '\n') {
      buffer[length] = '\0';
      if (length > 0) {
        referenceLux = strtoul(buffer, nullptr, 10);
        referenceIsSet = true;
      }
      length = 0;
      continue;
    }
    if (value >= '0' && value <= '9' && length < sizeof(buffer) - 1) {
      buffer[length++] = value;
    }
  }
}

void printReading(uint16_t rawAdc, uint16_t brightAdc) {
  Serial.print(F("L05:CAL "));
  if (referenceIsSet) {
    Serial.print(F("REF="));
    Serial.print(referenceLux);
    Serial.print(' ');
  }
  Serial.print(F("RAW="));
  Serial.print(rawAdc);
  Serial.print(F(" D="));
  Serial.println(brightAdc);

  lcd.setCursor(0, 0);
  lcd.print(F("D:"));
  lcd.print(brightAdc);
  lcd.print(F(" RAW:"));
  lcd.print(rawAdc);
  lcd.print(F("    "));
  lcd.setCursor(0, 1);
  if (referenceIsSet) {
    lcd.print(F("REF:"));
    lcd.print(referenceLux);
    lcd.print(F(" lux      "));
  } else {
    lcd.print(F("Enter ref in COM"));
  }
}

void setup() {
  Serial.begin(115200);
  lcd.init();
  lcd.backlight();
  Serial.println(F("L05:CAL_READY send reference lux + Enter"));
}

void loop() {
  static unsigned long nextUpdate = 0;
  readReferenceFromSerial();

  const unsigned long now = millis();
  if (static_cast<long>(now - nextUpdate) < 0) return;
  nextUpdate = now + UPDATE_MS;

  const uint16_t rawAdc = readAveragedAdc();
  const uint16_t brightAdc = 1023 - rawAdc;
  printReading(rawAdc, brightAdc);
}
