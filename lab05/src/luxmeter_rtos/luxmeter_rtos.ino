#include <Arduino_FreeRTOS.h>
#include <EEPROM.h>
#include <Keypad.h>
#include <LiquidCrystal_I2C.h>
#include <RTClib.h>
#include <Wire.h>
#include <avr/pgmspace.h>
#include <queue.h>

constexpr uint8_t LDR_PIN = A0;
constexpr uint8_t ROWS = 4;
constexpr uint8_t COLS = 4;
constexpr uint16_t MEASURE_PERIOD_MS = 200;
constexpr uint16_t LOG_PERIOD_MS = 1000;
constexpr uint16_t EEPROM_PERIOD_MS = 5000;
constexpr uint16_t EEPROM_MAGIC = 0x4C35;

char keys[ROWS][COLS] = {
    {'1', '2', '3', 'A'},
    {'4', '5', '6', 'B'},
    {'7', '8', '9', 'C'},
    {'*', '0', '#', 'D'},
};
uint8_t rowPins[ROWS] = {9, 8, 7, 6};
uint8_t colPins[COLS] = {5, 4, 3, 2};

Keypad keypad = Keypad(makeKeymap(keys), rowPins, colPins, ROWS, COLS);
LiquidCrystal_I2C lcd(0x27, 16, 2);
RTC_DS1307 rtc;

struct CalibrationPoint {
  uint16_t adc;
  uint32_t luxTenths;
};

const CalibrationPoint calibration[] PROGMEM = {
    {39, 10},       {112, 50},      {170, 100},
    {390, 500},     {512, 1000},    {634, 2000},
    {743, 4000},    {854, 10000},   {984, 100000},
    {1015, 1000000},
};
constexpr uint8_t CALIBRATION_SIZE = sizeof(calibration) / sizeof(calibration[0]);

struct LuxSample {
  uint32_t sequence;
  uint32_t measuredAtMs;
  uint16_t periodMs;
  uint16_t rawAdc;
  uint16_t brightAdc;
  uint32_t luxTenths;
};

struct __attribute__((packed)) EepromRecord {
  uint16_t magic;
  uint16_t sequence;
  uint32_t unixTime;
  uint16_t brightAdc;
  uint32_t luxTenths;
  char label[20];
  uint16_t checksum;
};

const char EEPROM_LABEL[20] = {
    'L', 'U', 'X', '_', 'S', 'A', 'M', 'P', 'L', 'E',
    '_', 'R', 'O', 'O', 'M', '_', '0', '0', '0', '1',
};

QueueHandle_t displayQueue;

volatile bool dumpRequested = false;
LuxSample latestSample = {};
uint8_t nextEepromSlot = 0;
uint16_t nextRecordSequence = 1;

bool editingTime = false;
char timeDigits[13] = {};
uint8_t timeDigitCount = 0;

extern int __heap_start;
extern void *__brkval;

int freeRam() {
  int stackTop;
  return reinterpret_cast<int>(&stackTop) -
         reinterpret_cast<int>(__brkval ? __brkval : &__heap_start);
}

TickType_t ticksFromMs(uint32_t milliseconds) {
  return static_cast<TickType_t>((milliseconds * static_cast<uint32_t>(configTICK_RATE_HZ)) / 1000UL);
}

CalibrationPoint calibrationAt(uint8_t index) {
  CalibrationPoint point;
  memcpy_P(&point, &calibration[index], sizeof(point));
  return point;
}

uint32_t calculateLuxTenths(uint16_t brightAdc) {
  const CalibrationPoint first = calibrationAt(0);
  const CalibrationPoint last = calibrationAt(CALIBRATION_SIZE - 1);
  if (brightAdc <= first.adc) return first.luxTenths;
  if (brightAdc >= last.adc) return last.luxTenths;

  uint8_t low = 0;
  uint8_t high = CALIBRATION_SIZE - 1;
  while (high - low > 1) {
    const uint8_t middle = (low + high) / 2;
    if (brightAdc < calibrationAt(middle).adc) {
      high = middle;
    } else {
      low = middle;
    }
  }

  const CalibrationPoint left = calibrationAt(low);
  const CalibrationPoint right = calibrationAt(high);
  const float measuredR = 10000.0f * (1023.0f - brightAdc) / brightAdc;
  const float leftR = 10000.0f * (1023.0f - left.adc) / left.adc;
  const float rightR = 10000.0f * (1023.0f - right.adc) / right.adc;
  const float ratio = log(measuredR / leftR) / log(rightR / leftR);
  const float leftLux = left.luxTenths / 10.0f;
  const float rightLux = right.luxTenths / 10.0f;
  const float lux = exp(log(leftLux) + ratio * log(rightLux / leftLux));
  return static_cast<uint32_t>(lux * 10.0f + 0.5f);
}

void printLux(Print &output, uint32_t luxTenths) {
  output.print(luxTenths / 10);
  output.print('.');
  output.print(luxTenths % 10);
}

uint16_t readAveragedAdc() {
  uint32_t sum = 0;
  for (uint8_t i = 0; i < 8; ++i) sum += analogRead(LDR_PIN);
  return (sum + 4) / 8;
}

DateTime readRtc() {
  vTaskSuspendAll();
  const DateTime now = rtc.now();
  xTaskResumeAll();
  return now;
}

void formatDateTime(const DateTime &value, char *buffer, size_t size) {
  snprintf(buffer, size, "%04u-%02u-%02u %02u:%02u:%02u",
           value.year(), value.month(), value.day(),
           value.hour(), value.minute(), value.second());
}

bool isLeapYear(uint16_t year) {
  return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

bool validDateTime(uint8_t day, uint8_t month, uint16_t year,
                   uint8_t hour, uint8_t minute, uint8_t second) {
  static const uint8_t daysByMonth[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12 || hour > 23 || minute > 59 || second > 59) return false;
  uint8_t maxDay = daysByMonth[month - 1];
  if (month == 2 && isLeapYear(year)) ++maxDay;
  return day >= 1 && day <= maxDay;
}

uint8_t pairValue(uint8_t index) {
  return (timeDigits[index] - '0') * 10 + timeDigits[index + 1] - '0';
}

void printTimeSetResult(bool ok, const DateTime *value = nullptr) {
  vTaskSuspendAll();
  if (ok && value != nullptr) {
    char timestamp[20];
    formatDateTime(*value, timestamp, sizeof(timestamp));
    Serial.print(F("L05:TIME_SET="));
    Serial.println(timestamp);
  } else {
    Serial.println(F("L05:TIME_INVALID"));
  }
  xTaskResumeAll();
}

void saveEditedTime() {
  if (timeDigitCount != 12) {
    printTimeSetResult(false);
    return;
  }

  const uint8_t day = pairValue(0);
  const uint8_t month = pairValue(2);
  const uint16_t year = 2000 + pairValue(4);
  const uint8_t hour = pairValue(6);
  const uint8_t minute = pairValue(8);
  const uint8_t second = pairValue(10);
  if (!validDateTime(day, month, year, hour, minute, second)) {
    printTimeSetResult(false);
    return;
  }

  const DateTime updated(year, month, day, hour, minute, second);
  vTaskSuspendAll();
  rtc.adjust(updated);
  xTaskResumeAll();
  printTimeSetResult(true, &updated);
  editingTime = false;
  timeDigitCount = 0;
}

void handleKey(char key) {
  if (key == NO_KEY || key == '\r' || key == '\n') return;
  if (!editingTime) {
    if (key == 'A') {
      editingTime = true;
      timeDigitCount = 0;
      vTaskSuspendAll();
      Serial.println(F("L05:TIME_EDIT DDMMYYHHMMSS then #; *=cancel"));
      xTaskResumeAll();
    } else if (key == 'D') {
      dumpRequested = true;
    }
    return;
  }

  if (key >= '0' && key <= '9' && timeDigitCount < 12) {
    timeDigits[timeDigitCount++] = key;
  } else if (key == '*') {
    editingTime = false;
    timeDigitCount = 0;
  } else if (key == '#') {
    saveEditedTime();
  }
}

void pollInput() {
  handleKey(keypad.getKey());
  while (Serial.available()) handleKey(Serial.read());
}

void drawTimeEditor() {
  vTaskSuspendAll();
  lcd.setCursor(0, 0);
  lcd.print(F("DDMMYYHHMMSS # "));
  lcd.setCursor(0, 1);
  for (uint8_t i = 0; i < 12; ++i) lcd.print(i < timeDigitCount ? timeDigits[i] : '_');
  lcd.print(F("    "));
  xTaskResumeAll();
}

void drawMeasurement(const LuxSample &sample) {
  const DateTime now = readRtc();
  vTaskSuspendAll();
  lcd.setCursor(0, 0);
  lcd.print(F("Lux:"));
  printLux(lcd, sample.luxTenths);
  lcd.print(F("        "));
  lcd.setCursor(0, 1);
  lcd.print(F("D:"));
  lcd.print(sample.brightAdc);
  lcd.print(' ');
  if (now.hour() < 10) lcd.print('0');
  lcd.print(now.hour());
  lcd.print(':');
  if (now.minute() < 10) lcd.print('0');
  lcd.print(now.minute());
  lcd.print(':');
  if (now.second() < 10) lcd.print('0');
  lcd.print(now.second());
  lcd.print(F("  "));
  xTaskResumeAll();
}

uint16_t recordChecksum(const EepromRecord &record) {
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&record);
  uint16_t checksum = 0xFFFF;
  for (size_t i = 0; i < sizeof(record) - sizeof(record.checksum); ++i) {
    checksum ^= bytes[i];
    for (uint8_t bit = 0; bit < 8; ++bit) {
      checksum = (checksum & 1) ? (checksum >> 1) ^ 0xA001 : checksum >> 1;
    }
  }
  return checksum;
}

bool validRecord(const EepromRecord &record) {
  return record.magic == EEPROM_MAGIC && record.checksum == recordChecksum(record);
}

const uint8_t EEPROM_SLOT_COUNT = EEPROM.length() / sizeof(EepromRecord);

void initializeEepromIndex() {
  uint16_t latestSequence = 0;
  int8_t latestSlot = -1;
  for (uint8_t slot = 0; slot < EEPROM_SLOT_COUNT; ++slot) {
    EepromRecord record;
    EEPROM.get(slot * sizeof(EepromRecord), record);
    if (validRecord(record) && record.sequence >= latestSequence) {
      latestSequence = record.sequence;
      latestSlot = slot;
    }
  }
  nextRecordSequence = latestSequence + 1;
  nextEepromSlot = (latestSlot + 1) % EEPROM_SLOT_COUNT;
}

void writeEepromRecord(const LuxSample &sample) {
  const DateTime now = readRtc();
  EepromRecord record = {};
  record.magic = EEPROM_MAGIC;
  record.sequence = nextRecordSequence++;
  record.unixTime = now.unixtime();
  record.brightAdc = sample.brightAdc;
  record.luxTenths = sample.luxTenths;
  memcpy(record.label, EEPROM_LABEL, sizeof(record.label));
  record.checksum = recordChecksum(record);

  const int address = nextEepromSlot * sizeof(EepromRecord);
  const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&record);
  for (size_t i = 0; i < sizeof(record); ++i) EEPROM.update(address + i, bytes[i]);

  vTaskSuspendAll();
  Serial.print(F("L05:EEPROM_WRITE seq="));
  Serial.print(record.sequence);
  Serial.print(F(" slot="));
  Serial.println(nextEepromSlot);
  xTaskResumeAll();
  nextEepromSlot = (nextEepromSlot + 1) % EEPROM_SLOT_COUNT;
}

void dumpLatestEepromRecord() {
  const uint8_t slot = (nextEepromSlot + EEPROM_SLOT_COUNT - 1) % EEPROM_SLOT_COUNT;
  EepromRecord record;
  EEPROM.get(slot * sizeof(EepromRecord), record);

  vTaskSuspendAll();
  if (!validRecord(record)) {
    Serial.println(F("L05:EEPROM_EMPTY"));
  } else {
    const DateTime timestamp(record.unixTime);
    char formatted[20];
    formatDateTime(timestamp, formatted, sizeof(formatted));
    Serial.print(F("L05:EEPROM_RECORD seq="));
    Serial.print(record.sequence);
    Serial.print(F(" time="));
    Serial.print(formatted);
    Serial.print(F(" D="));
    Serial.print(record.brightAdc);
    Serial.print(F(" LUX="));
    printLux(Serial, record.luxTenths);
    Serial.print(F(" LABEL="));
    for (char value : record.label) Serial.print(value);
    Serial.println();
  }
  xTaskResumeAll();
}

void sensorTask(void *) {
  Serial.println(F("L05:SENSOR_TASK_START"));
  uint32_t previousMs = millis();
  uint32_t sequence = 0;

  for (;;) {
    const uint16_t rawAdc = readAveragedAdc();
    const uint32_t nowMs = millis();
    LuxSample sample = {};
    sample.sequence = ++sequence;
    sample.measuredAtMs = nowMs;
    sample.periodMs = nowMs - previousMs;
    sample.rawAdc = rawAdc;
    sample.brightAdc = 1023 - rawAdc;
    sample.luxTenths = calculateLuxTenths(sample.brightAdc);
    previousMs = nowMs;

    taskENTER_CRITICAL();
    latestSample = sample;
    taskEXIT_CRITICAL();
    xQueueOverwrite(displayQueue, &sample);
    vTaskDelay(ticksFromMs(MEASURE_PERIOD_MS));
  }
}

void displayTask(void *) {
  Serial.println(F("L05:DISPLAY_TASK_START"));
  LuxSample sample = {};
  for (;;) {
    pollInput();
    if (editingTime) {
      drawTimeEditor();
      vTaskDelay(ticksFromMs(30));
      continue;
    }
    if (xQueueReceive(displayQueue, &sample, ticksFromMs(30)) == pdPASS) {
      drawMeasurement(sample);
    }
  }
}

void loggerTask(void *) {
  Serial.println(F("L05:LOGGER_TASK_START"));
  TickType_t lastWake = xTaskGetTickCount();
  TickType_t lastEepromWrite = lastWake;
  for (;;) {
    LuxSample latest;
    taskENTER_CRITICAL();
    latest = latestSample;
    taskEXIT_CRITICAL();
    const DateTime now = readRtc();
    char timestamp[20];
    formatDateTime(now, timestamp, sizeof(timestamp));

    vTaskSuspendAll();
    Serial.print(F("L05:LOG n="));
    Serial.print(latest.sequence);
    Serial.print(F(" time="));
    Serial.print(timestamp);
    Serial.print(F(" RAW="));
    Serial.print(latest.rawAdc);
    Serial.print(F(" D="));
    Serial.print(latest.brightAdc);
    Serial.print(F(" LUX="));
    printLux(Serial, latest.luxTenths);
    Serial.print(F(" PERIOD_MS="));
    Serial.print(latest.periodMs);
    Serial.println(F(" QDROP=0"));
    xTaskResumeAll();

    const TickType_t nowTicks = xTaskGetTickCount();
    if (latest.sequence != 0 && nowTicks - lastEepromWrite >= ticksFromMs(EEPROM_PERIOD_MS)) {
      lastEepromWrite = nowTicks;
      writeEepromRecord(latest);
    }
    if (dumpRequested) {
      dumpRequested = false;
      dumpLatestEepromRecord();
    }

    vTaskDelayUntil(&lastWake, ticksFromMs(LOG_PERIOD_MS));
  }
}

void setup() {
  Serial.begin(115200);
  Serial.println(F("L05:BOOT"));
  Wire.begin();
  lcd.init();
  lcd.backlight();

  displayQueue = xQueueCreate(1, sizeof(LuxSample));
  if (!displayQueue) {
    Serial.println(F("L05:FATAL allocation"));
    Serial.flush();
    while (true) {}
  }
  Serial.println(F("L05:ALLOC_OK"));

  if (!rtc.begin()) {
    Serial.println(F("L05:FATAL RTC"));
    Serial.flush();
    while (true) {}
  }
  Serial.println(F("L05:RTC_OK"));
  initializeEepromIndex();

  const BaseType_t sensorOk = xTaskCreate(sensorTask, "Measure", 160, nullptr, 3, nullptr);
  const BaseType_t displayOk = xTaskCreate(displayTask, "Display", 208, nullptr, 2, nullptr);
  const BaseType_t loggerOk = xTaskCreate(loggerTask, "LoggerEEPROM", 224, nullptr, 1, nullptr);
  if (sensorOk != pdPASS || displayOk != pdPASS || loggerOk != pdPASS) {
    Serial.println(F("L05:FATAL task"));
    Serial.flush();
    while (true) {}
  }

  Serial.print(F("L05:FREE_RAM_BEFORE_SCHEDULER="));
  Serial.println(freeRam());

  Serial.println(F("L05:READY RTOS=3 TASKS=Measure,Display,LoggerEEPROM RTC=DS1307_SIM"));
  Serial.println(F("L05:KEYS A=set DDMMYYHHMMSS, #=save, *=cancel, D=dump EEPROM"));
}

void loop() {}
