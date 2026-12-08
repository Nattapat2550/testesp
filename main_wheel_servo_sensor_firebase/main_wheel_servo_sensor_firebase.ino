// ESP32-S3 : Mecanum 4 ล้อ (L298N x2) + Servo 3 ตัว (PCA9685) + เซนเซอร์ 5 ตัว + สั่งด้วยเสียง
// ควบคุมผ่านเว็บ (ตั้งค่า WiFi เองทุกครั้งที่บูต) และ Serial Monitor (115200)
//
// Serial:  w s a d q e z c j l r t f g x = ทิศ | 1-9, +, - = ความเร็ว
//          u i o p (ทดสอบทีละล้อ FL FR RL RR เดินหน้า) | U I O P (ถอย)
//          v = พิมพ์ค่าเซนเซอร์ทั้งหมด | k = ไปคีบอัตโนมัติ (x = ยกเลิก)
//
// ไลบรารีที่ต้องติดตั้ง: Adafruit PWM Servo Driver (+ Adafruit BusIO), OneWire, DallasTemperature
//
// ขาที่ใช้
//   ล้อ:        FL 4,5 | FR 10,11 | RL 6,7 | RR 12,13
//   PCA9685:    SDA=20, SCL=21 (Wire)      servo ช่อง 0=Base, 1=Arm, 2=Gripper
//   MPU-6050:   SDA=38, SCL=39 (Wire1)     address 0x68
//   HC-SR04:    TRIG=14, ECHO=15 (ECHO ผ่านตัวแบ่งแรงดัน 1k+2k)
//   KY-001:     DATA=2
//   LDR 5528:   GPIO1 (ADC1)
//   HW-485:     A0=GPIO8 (ADC1), D0=GPIO9

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Adafruit_PWMServoDriver.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <math.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <limits.h>
#include <climits>
#include <driver/gpio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <soc/gpio_reg.h>
#include <soc/soc.h>

#include "secrets.h"

// =====================================================================
//                         MECANUM (L298N x2)
// =====================================================================
const int PWM_FREQ = 2000;
const int PWM_RES  = 8;

int speedVal = 180;
const int MIN_SPEED = 100;

struct Wheel {
  int inA;
  int inB;
  bool invert;
};

Wheel wheels[4] = {
  { 4,  5, false},  // 0 = FL
  {10, 11, false},  // 1 = FR
  { 6,  7, false},  // 2 = RL
  {12, 13, false},  // 3 = RR
};

int curDir[4] = {0, 0, 0, 0};

#if ESP_ARDUINO_VERSION_MAJOR < 3
int chanOfPin[40];
int nextChan = 0;
#endif

void pwmAttach(int pin) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(pin, PWM_FREQ, PWM_RES);
#else
  ledcSetup(nextChan, PWM_FREQ, PWM_RES);
  ledcAttachPin(pin, nextChan);
  chanOfPin[pin] = nextChan;
  nextChan++;
#endif
}

void pwmWrite(int pin, int duty) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(pin, duty);
#else
  ledcWrite(chanOfPin[pin], duty);
#endif
}

void applyWheel(int i) {
  int dir = curDir[i];
  if (wheels[i].invert) dir = -dir;

  if (dir > 0) {
    pwmWrite(wheels[i].inA, speedVal);
    pwmWrite(wheels[i].inB, 0);
  } else if (dir < 0) {
    pwmWrite(wheels[i].inA, 0);
    pwmWrite(wheels[i].inB, speedVal);
  } else {
    pwmWrite(wheels[i].inA, 0);
    pwmWrite(wheels[i].inB, 0);
  }
}

void applyAll() {
  for (int i = 0; i < 4; i++) applyWheel(i);
}

void drive(int fl, int fr, int rl, int rr) {
  curDir[0] = fl; curDir[1] = fr; curDir[2] = rl; curDir[3] = rr;
  applyAll();
}

bool carIsMoving() {
  for (int i = 0; i < 4; i++) if (curDir[i] != 0) return true;
  return false;
}

void stopAll() { drive(0, 0, 0, 0); }

void setSpeed(int v) {
  speedVal = constrain(v, 0, 255);
  applyAll();
  Serial.printf("ความเร็ว = %d / 255 (%d%%)\n", speedVal, speedVal * 100 / 255);
}

bool runDriveCmd(char c) {
  switch (c) {
    case 'w': drive(+1, +1, +1, +1); Serial.println("เดินหน้า");      break;
    case 's': drive(-1, -1, -1, -1); Serial.println("ถอยหลัง");       break;
    case 'a': drive(-1, +1, +1, -1); Serial.println("สไลด์ซ้าย");     break;
    case 'd': drive(+1, -1, -1, +1); Serial.println("สไลด์ขวา");      break;
    case 'q': drive( 0, +1, +1,  0); Serial.println("เฉียงหน้าซ้าย"); break;
    case 'e': drive(+1,  0,  0, +1); Serial.println("เฉียงหน้าขวา");  break;
    case 'z': drive(-1,  0,  0, -1); Serial.println("เฉียงหลังซ้าย"); break;
    case 'c': drive( 0, -1, -1,  0); Serial.println("เฉียงหลังขวา");  break;
    case 'j': drive(-1, +1, -1, +1); Serial.println("หมุนตัวซ้าย");   break;
    case 'l': drive(+1, -1, +1, -1); Serial.println("หมุนตัวขวา");    break;
    case 'r': drive( 0, +1,  0, +1); Serial.println("โค้งหน้าซ้าย");  break;
    case 't': drive(+1,  0, +1,  0); Serial.println("โค้งหน้าขวา");   break;
    case 'f': drive( 0, -1,  0, -1); Serial.println("โค้งหลังซ้าย");  break;
    case 'g': drive(-1,  0, -1,  0); Serial.println("โค้งหลังขวา");   break;

    case 'u': drive(+1,  0,  0,  0); Serial.println("ทดสอบ FL เดินหน้า"); break;
    case 'i': drive( 0, +1,  0,  0); Serial.println("ทดสอบ FR เดินหน้า"); break;
    case 'o': drive( 0,  0, +1,  0); Serial.println("ทดสอบ RL เดินหน้า"); break;
    case 'p': drive( 0,  0,  0, +1); Serial.println("ทดสอบ RR เดินหน้า"); break;
    case 'U': drive(-1,  0,  0,  0); Serial.println("ทดสอบ FL ถอย");      break;
    case 'I': drive( 0, -1,  0,  0); Serial.println("ทดสอบ FR ถอย");      break;
    case 'O': drive( 0,  0, -1,  0); Serial.println("ทดสอบ RL ถอย");      break;
    case 'P': drive( 0,  0,  0, -1); Serial.println("ทดสอบ RR ถอย");      break;

    case 'x':
    case ' ': stopAll(); Serial.println("หยุด");                      break;
    default: return false;
  }
  return true;
}

// Failsafe: คำสั่งจากเว็บต้องส่งซ้ำ ไม่งั้นรถหยุดเอง
bool webDriving = false;
unsigned long lastDriveMs = 0;
const unsigned long DRIVE_TIMEOUT_MS = 700;

void carWatchdog() {
  if (webDriving && carIsMoving() && millis() - lastDriveMs > DRIVE_TIMEOUT_MS) {
    stopAll();
    webDriving = false;
    Serial.println("Failsafe: ไม่ได้รับคำสั่ง จึงหยุดรถ");
  }
}

// =====================================================================
//                  SERVO positional x3 (PCA9685)
// =====================================================================
const int I2C_SDA = 20;
const int I2C_SCL = 21;

const uint8_t PCA9685_ADDR = 0x40;
const int   SERVO_FREQ = 50;
const float PWM_PERIOD = 20000.0;   // 50Hz = 20000 µs ต่อคาบ

Adafruit_PWMServoDriver pwm =
    Adafruit_PWMServoDriver(PCA9685_ADDR, Wire);

//   0: Base    -90..90 -> 2450..450
//   1: Arm     -90..90 -> 2500..500
//   2: Gripper   0..90 -> 1600..700
struct ServoCfg {
  const char* name;
  uint8_t channel;
  int minAngle;
  int maxAngle;
  int pulseAtMin;   // พัลส์ (µs) ที่ minAngle
  int pulseAtMax;   // พัลส์ (µs) ที่ maxAngle
};

const int NUM_SERVOS = 3;
const ServoCfg SERVO[NUM_SERVOS] = {
  {"Base",    0, -90, 90, 2450,  450},
  {"Arm",     1, -90, 90, 2500,  500},
  {"Gripper", 2,   0, 90, 1600,  700},
};

int servoAngle[NUM_SERVOS] = {0, 0, 0};
bool servoEnabled[NUM_SERVOS] = {false, false, false};
unsigned long servoLastCommandMs[NUM_SERVOS] = {0, 0, 0};

// ปิด PWM หลังสั่งมุมครบเวลานี้ (ปิดแล้ว servo ไม่ล็อกตำแหน่ง)
const unsigned long SERVO_ACTIVE_MS = 1500;

void servoOff(int i) {
  pwm.setPWM(SERVO[i].channel, 0, 4096);   // full off
  servoEnabled[i] = false;
}

void disableAllServos() {
  for (int i = 0; i < NUM_SERVOS; i++) servoOff(i);
}

void setServoAngle(int i, int angle) {
  const ServoCfg& s = SERVO[i];
  angle = constrain(angle, s.minAngle, s.maxAngle);
  servoAngle[i] = angle;

  int pulseWidth = map(angle, s.minAngle, s.maxAngle, s.pulseAtMin, s.pulseAtMax);

  // Convert pulse width to PCA9685 PWM count
  int pulseCount = (int)(
    pulseWidth * 4096.0 / PWM_PERIOD
  );

  // Set servo PWM
  pwm.setPWM(s.channel, 0, pulseCount);

  servoEnabled[i] = true;
  servoLastCommandMs[i] = millis();

  Serial.printf("%s (ch %d) -> %d degrees, Pulse: %d us, Count: %d\n",
                s.name, s.channel, angle, pulseWidth, pulseCount);
}

void updateServoOutputs() {
  for (int i = 0; i < NUM_SERVOS; i++) {
    if (servoEnabled[i] &&
        millis() - servoLastCommandMs[i] >= SERVO_ACTIVE_MS) {
      servoOff(i);
      Serial.printf("%s PWM disabled\n", SERVO[i].name);
    }
  }
}

// =====================================================================
//                              SENSORS
// =====================================================================
const int PIN_TRIG   = 14;   // HC-SR04
const int PIN_ECHO   = 15;   // HC-SR04 (ต้องผ่านตัวแบ่งแรงดัน 5V -> 3.3V)
const int PIN_DS18   = 2;    // KY-001 (DS18B20)
const int PIN_LDR    = 1;    // LDR 5528 (ADC1)
const int PIN_HW_A0  = 8;    // HW-485 A0 (ADC1)
const int PIN_HW_D0  = 9;    // HW-485 D0

const uint8_t MPU_ADDR = 0x68;
const int MPU_SDA = 38;      // I2C ชุดที่ 2 (Wire1) สำหรับ MPU-6050 โดยเฉพาะ
const int MPU_SCL = 39;

OneWire oneWire(PIN_DS18);
DallasTemperature ds18(&oneWire);

// ค่าล่าสุด (NAN = ยังไม่มี/อ่านไม่ได้)
float distCm  = NAN;
float tempC   = NAN;
int   ldrRaw  = 0;
int   hwA0    = 0;
int   hwD0    = 0;

bool  mpuOk = false;
float mpuAx = NAN, mpuAy = NAN, mpuAz = NAN;   // หน่วย g
float mpuGx = NAN, mpuGy = NAN, mpuGz = NAN;   // หน่วย °/s
float mpuTemp = NAN, mpuPitch = NAN, mpuRoll = NAN;

struct MpuReading {
  bool ok = false;
  float ax = NAN, ay = NAN, az = NAN;
  float gx = NAN, gy = NAN, gz = NAN;
  float temp = NAN, pitch = NAN, roll = NAN;
};

static void readMpu(MpuReading& reading);

struct MpuStartup {
  bool busReady;
  bool sensorReady;
};

struct EnvironmentReading {
  float temp = NAN;
  int ldr = 0, a0 = 0, d0 = 0;
};

static QueueHandle_t ultrasonicReadings = nullptr;
static QueueHandle_t mpuReadings = nullptr;
static QueueHandle_t environmentReadings = nullptr;
static QueueHandle_t echoPulses = nullptr;
static MpuStartup mpuStartup;

static constexpr uint32_t ECHO_TIMEOUT_US = 25000;
static constexpr uint32_t FAST_SAMPLE_MS = 100;
static constexpr uint32_t ADC_SAMPLE_MS = 200;
static constexpr uint32_t DS18_REQUEST_MS = 1000;
static constexpr uint32_t DS18_CONVERSION_MS = 800;

// Only the Echo ISR and ultrasonic task access this state, under echoMux.
enum class EchoPhase : uint8_t { Idle, WaitingForRise, WaitingForFall };

struct EchoCapture {
  EchoPhase phase = EchoPhase::Idle;
  uint32_t armedAtUs = 0;
  uint32_t riseUs = 0;

  void arm(uint32_t nowUs) {
    armedAtUs = nowUs;
    phase = EchoPhase::WaitingForRise;
  }

  uint32_t IRAM_ATTR recordEdge(uint32_t nowUs, bool high) {
    if (phase == EchoPhase::Idle) return 0;
    // Unsigned subtraction keeps the deadline and pulse width valid across wraparound.
    if (nowUs - armedAtUs > ECHO_TIMEOUT_US) {
      phase = EchoPhase::Idle;
      return 0;
    }
    if (phase == EchoPhase::WaitingForRise) {
      if (high) {
        riseUs = nowUs;
        phase = EchoPhase::WaitingForFall;
      }
      return 0;
    }
    phase = EchoPhase::Idle;
    return high ? 0 : nowUs - riseUs;
  }
};

static EchoCapture echoCapture;
static portMUX_TYPE echoMux = portMUX_INITIALIZER_UNLOCKED;

static bool IRAM_ATTR echoIsHigh() {
  // GPIO 15 is in the low GPIO input register on the ESP32-S3.
  return (REG_READ(GPIO_IN_REG) & (1UL << PIN_ECHO)) != 0;
}

static void IRAM_ATTR onEchoEdge(void*) {
  BaseType_t taskWoken = pdFALSE;
  portENTER_CRITICAL_ISR(&echoMux);
  const uint32_t nowUs = static_cast<uint32_t>(esp_timer_get_time());
  const bool high = echoIsHigh();
  const uint32_t pulseUs = echoCapture.recordEdge(nowUs, high);
  // Serialize publication with disarming. The task never waits on the queue under this lock.
  if (pulseUs != 0) xQueueOverwriteFromISR(echoPulses, &pulseUs, &taskWoken);
  portEXIT_CRITICAL_ISR(&echoMux);
  if (taskWoken == pdTRUE) portYIELD_FROM_ISR();
}

static bool setupEchoInterrupt() {
  const esp_err_t installed = gpio_install_isr_service(0);
  if (installed != ESP_OK && installed != ESP_ERR_INVALID_STATE) return false;
  const auto pin = static_cast<gpio_num_t>(PIN_ECHO);
  return gpio_set_intr_type(pin, GPIO_INTR_ANYEDGE) == ESP_OK &&
         gpio_isr_handler_add(pin, onEchoEdge, nullptr) == ESP_OK;
}

bool mpuInit() {
  Wire1.beginTransmission(MPU_ADDR);
  Wire1.write(0x6B);   // PWR_MGMT_1
  Wire1.write(0x00);   // ปลุกจาก sleep
  return Wire1.endTransmission() == 0;
}

static void readMpu(MpuReading& reading) {
  Wire1.beginTransmission(MPU_ADDR);
  Wire1.write(0x3B);   // ACCEL_XOUT_H
  if (Wire1.endTransmission(false) != 0) { reading.ok = false; return; }
  if (Wire1.requestFrom((int)MPU_ADDR, 14, 1) != 14) { reading.ok = false; return; }

  int16_t ax = (Wire1.read() << 8) | Wire1.read();
  int16_t ay = (Wire1.read() << 8) | Wire1.read();
  int16_t az = (Wire1.read() << 8) | Wire1.read();
  int16_t tp = (Wire1.read() << 8) | Wire1.read();
  int16_t gx = (Wire1.read() << 8) | Wire1.read();
  int16_t gy = (Wire1.read() << 8) | Wire1.read();
  int16_t gz = (Wire1.read() << 8) | Wire1.read();

  reading.ax = ax / 16384.0f;   // ช่วง ±2g
  reading.ay = ay / 16384.0f;
  reading.az = az / 16384.0f;
  reading.gx = gx / 131.0f;     // ช่วง ±250 °/s
  reading.gy = gy / 131.0f;
  reading.gz = gz / 131.0f;
  reading.temp = tp / 340.0f + 36.53f;
  reading.roll  = atan2f(reading.ay, reading.az) * 180.0f / PI;
  reading.pitch = atan2f(-reading.ax, sqrtf(reading.ay * reading.ay + reading.az * reading.az)) * 180.0f / PI;
}

float readUltrasonic() {
  // The previous window is disarmed before clearing its queued result.
  xQueueReset(echoPulses);
  digitalWrite(PIN_TRIG, LOW);
  delayMicroseconds(2);
  digitalWrite(PIN_TRIG, HIGH);
  delayMicroseconds(10);

  portENTER_CRITICAL(&echoMux);
  const bool echoReady = !echoIsHigh();
  if (echoReady) echoCapture.arm(static_cast<uint32_t>(esp_timer_get_time()));
  gpio_set_level(static_cast<gpio_num_t>(PIN_TRIG), LOW);
  portEXIT_CRITICAL(&echoMux);
  if (!echoReady) return NAN;

  // Allow one extra tick for tick alignment. The ISR enforces the 25 ms deadline.
  uint32_t pulseUs = 0;
  xQueueReceive(echoPulses, &pulseUs, pdMS_TO_TICKS(ECHO_TIMEOUT_US / 1000) + 1);
  portENTER_CRITICAL(&echoMux);
  echoCapture.phase = EchoPhase::Idle;
  portEXIT_CRITICAL(&echoMux);
  return pulseUs == 0 ? NAN : pulseUs * 0.0343f / 2.0f;
}

int readAdcAvg(int pin) {
  long sum = 0;
  for (int i = 0; i < 8; i++) sum += analogRead(pin);
  return (int)(sum / 8);
}

static void delayUntilNextSample(TickType_t started, TickType_t period) {
  const TickType_t elapsed = xTaskGetTickCount() - started;
  // Leave a full interval after an overrun so late Echo edges cannot enter a catch-up window.
  vTaskDelay(elapsed < period ? period - elapsed : period);
}

static void ultrasonicTask(void*) {
  for (;;) {
    const TickType_t started = xTaskGetTickCount();
    const float reading = readUltrasonic();
    xQueueOverwrite(ultrasonicReadings, &reading);
    delayUntilNextSample(started, pdMS_TO_TICKS(FAST_SAMPLE_MS));
  }
}

static void mpuTask(void* argument) {
  const auto startup = *static_cast<const MpuStartup*>(argument);
  bool busReady = startup.busReady;
  MpuReading reading;
  reading.ok = startup.sensorReady;
  uint32_t lastTry = 0;
  for (;;) {
    const TickType_t started = xTaskGetTickCount();
    const uint32_t now = millis();
    if (!reading.ok && now - lastTry >= 2000) {
      lastTry = now;
      if (!busReady) busReady = Wire1.begin(MPU_SDA, MPU_SCL);
      reading.ok = busReady && mpuInit();
    }
    if (reading.ok) readMpu(reading);
    xQueueOverwrite(mpuReadings, &reading);
    delayUntilNextSample(started, pdMS_TO_TICKS(FAST_SAMPLE_MS));
  }
}

static uint32_t timeUntilSample(uint32_t now, uint32_t since, uint32_t interval) {
  const uint32_t elapsed = now - since;
  return elapsed < interval ? interval - elapsed : 0;
}

static void environmentTask(void*) {
  EnvironmentReading reading;
  uint32_t lastAdc = 0, dsSince = 0;
  bool dsWaiting = false;
  for (;;) {
    const uint32_t now = millis();
    bool updated = false;
    if (now - lastAdc >= ADC_SAMPLE_MS) {
      lastAdc = now;
      reading.ldr = readAdcAvg(PIN_LDR);
      reading.a0 = readAdcAvg(PIN_HW_A0);
      reading.d0 = digitalRead(PIN_HW_D0);
      updated = true;
    }

    // Request conversion without blocking. Read it on a later task wake-up.
    if (millis() - dsSince >= (dsWaiting ? DS18_CONVERSION_MS : DS18_REQUEST_MS)) {
      if (dsWaiting) {
        const float t = ds18.getTempCByIndex(0);
        reading.temp = t == DEVICE_DISCONNECTED_C ? NAN : t;
        updated = true;
      } else {
        ds18.requestTemperatures();
      }
      dsWaiting = !dsWaiting;
      dsSince = millis();
    }
    if (updated) xQueueOverwrite(environmentReadings, &reading);

    const uint32_t end = millis();
    const uint32_t adcWait = timeUntilSample(end, lastAdc, ADC_SAMPLE_MS);
    const uint32_t dsWait = timeUntilSample(end, dsSince, dsWaiting ? DS18_CONVERSION_MS : DS18_REQUEST_MS);
    const TickType_t waitTicks = pdMS_TO_TICKS(adcWait < dsWait ? adcWait : dsWait);
    vTaskDelay(waitTicks > 0 ? waitTicks : 1);
  }
}

void updateSensors() {
  if (ultrasonicReadings) xQueueReceive(ultrasonicReadings, &distCm, 0);

  MpuReading mpu;
  if (mpuReadings && xQueueReceive(mpuReadings, &mpu, 0) == pdTRUE) {
    mpuOk = mpu.ok;
    mpuAx = mpu.ax;
    mpuAy = mpu.ay;
    mpuAz = mpu.az;
    mpuGx = mpu.gx;
    mpuGy = mpu.gy;
    mpuGz = mpu.gz;
    mpuTemp = mpu.temp;
    mpuPitch = mpu.pitch;
    mpuRoll = mpu.roll;
  }

  EnvironmentReading environment;
  if (environmentReadings && xQueueReceive(environmentReadings, &environment, 0) == pdTRUE) {
    tempC = environment.temp;
    ldrRaw = environment.ldr;
    hwA0 = environment.a0;
    hwD0 = environment.d0;
  }
}

static bool startSensorTask(QueueHandle_t& readings, size_t size, TaskFunction_t task,
                            const char* name, uint32_t stackBytes, UBaseType_t priority, void* argument) {
  readings = xQueueCreate(1, size);
  if (readings && xTaskCreate(task, name, stackBytes, argument, priority, nullptr) == pdPASS) return true;
  if (readings) vQueueDelete(readings);
  readings = nullptr;
  Serial.printf("Sensor task unavailable: %s\n", name);
  return false;
}

void sensorsInit() {
  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  pinMode(PIN_HW_D0, INPUT);
  analogReadResolution(12);                 // 0-4095
  analogSetAttenuation(ADC_11db);           // อ่านได้เต็มช่วง ~0-3.3V

  ds18.begin();
  ds18.setWaitForConversion(false);

  mpuStartup.busReady = Wire1.begin(MPU_SDA, MPU_SCL);
  mpuStartup.sensorReady = mpuStartup.busReady && mpuInit();
  mpuOk = mpuStartup.sensorReady;
  Serial.println(mpuOk ? "MPU-6050 พร้อม" : "ไม่พบ MPU-6050 (จะลองต่อใหม่ทุก 2 วินาที)");
  Serial.printf("DS18B20 พบ %d ตัว\n", ds18.getDeviceCount());

  // After initialization, the workers are the only callers of their sensor drivers.
  // Echo completion has the shortest deadline. MPU I2C runs at 100 ms.
  // The slower ADC and DS18B20 work can yield to both. All stack sizes are in bytes.
  echoPulses = xQueueCreate(1, sizeof(uint32_t));
  if (!echoPulses || !setupEchoInterrupt()) {
    if (echoPulses) vQueueDelete(echoPulses);
    echoPulses = nullptr;
    Serial.println("Ultrasonic Echo interrupt unavailable");
  } else if (!startSensorTask(ultrasonicReadings, sizeof(float), ultrasonicTask, "ultrasonic", 3072, 3, nullptr)) {
    gpio_isr_handler_remove(static_cast<gpio_num_t>(PIN_ECHO));
    vQueueDelete(echoPulses);
    echoPulses = nullptr;
  }
  if (!startSensorTask(mpuReadings, sizeof(MpuReading), mpuTask, "mpu6050", 4096, 2, &mpuStartup)) mpuOk = false;
  startSensorTask(environmentReadings, sizeof(EnvironmentReading), environmentTask, "environment", 4096, 1, nullptr);
}

// แปลงเลขเป็น JSON (NAN -> null)
String jnum(float v, int dec = 1) {
  if (isnan(v)) return "null";
  return String(v, dec);
}

String sensorsJson() {
  String j = "{";
  j += "\"dist\":" + jnum(distCm, 1);
  j += ",\"temp\":" + jnum(tempC, 1);
  j += ",\"ldr\":{\"raw\":" + String(ldrRaw) +
       ",\"pct\":" + String(ldrRaw * 100.0f / 4095.0f, 0) + "}";
  j += ",\"hw\":{\"a0\":" + String(hwA0) +
       ",\"pct\":" + String(hwA0 * 100.0f / 4095.0f, 0) +
       ",\"d0\":" + String(hwD0) + "}";
  j += ",\"mpu\":{\"ok\":" + String(mpuOk ? "true" : "false");
  if (mpuOk) {
    j += ",\"pitch\":" + jnum(mpuPitch, 1);
    j += ",\"roll\":" + jnum(mpuRoll, 1);
    j += ",\"ax\":" + jnum(mpuAx, 2) + ",\"ay\":" + jnum(mpuAy, 2) + ",\"az\":" + jnum(mpuAz, 2);
    j += ",\"gx\":" + jnum(mpuGx, 1) + ",\"gy\":" + jnum(mpuGy, 1) + ",\"gz\":" + jnum(mpuGz, 1);
    j += ",\"temp\":" + jnum(mpuTemp, 1);
  }
  j += "}}";
  return j;
}

void printSensors() {
  Serial.println("---- เซนเซอร์ ----");
  Serial.printf("HC-SR04 ระยะ: %s cm\n", isnan(distCm) ? "-" : String(distCm, 1).c_str());
  Serial.printf("KY-001 อุณหภูมิ: %s C\n", isnan(tempC) ? "-" : String(tempC, 1).c_str());
  Serial.printf("LDR: %d (%d%%)\n", ldrRaw, (int)(ldrRaw * 100.0f / 4095.0f));
  Serial.printf("HW-485 A0: %d (%d%%)  D0: %d\n", hwA0, (int)(hwA0 * 100.0f / 4095.0f), hwD0);
  if (mpuOk)
    Serial.printf("MPU-6050 pitch %.1f roll %.1f | acc %.2f %.2f %.2f g | gyro %.1f %.1f %.1f\n",
                  mpuPitch, mpuRoll, mpuAx, mpuAy, mpuAz, mpuGx, mpuGy, mpuGz);
  else
    Serial.println("MPU-6050: ไม่พบ");
}

// =====================================================================
//                    VOICE (แยก keyword จากข้อความ)
// =====================================================================
const int  VOICE_STEP_BASE = 15;   // องศาต่อคำสั่ง "ฐานซ้าย/ฐานขวา"
const int  VOICE_STEP_ARM  = 15;   // องศาต่อคำสั่ง "ขึ้น/ลง"
const int  BASE_LEFT_SIGN  = -1;   // ฐานซ้าย = มุมลด (หมุนผิดทางให้เปลี่ยนเป็น +1)
const int  ARM_UP_SIGN     = +1;   // ขึ้น = มุมเพิ่ม (หมุนผิดทางให้เปลี่ยนเป็น -1)
const int  GRIPPER_OPEN_ANGLE  = 90;   // มุมที่ "เปิด" (ถ้าสลับให้สลับสองค่านี้)
const int  GRIPPER_CLOSE_ANGLE = 0;
const unsigned long VOICE_DRIVE_MS = 3000;   // รถวิ่งจากเสียงนานสุดเท่านี้แล้วหยุดเอง

#define V_DRIVE 1
#define V_BASE  2
#define V_ARM   3
#define V_GRIP  4

#include "auto_pick.h"   // สั่งครั้งเดียวแล้วไปคีบเอง (ดู docs/auto-pick.md)

struct VoiceKw { const char* word; const char* label; int act; int arg; };

// เพิ่มคำพ้อง/คำที่ตัวถอดเสียงสะกดต่างกันได้ที่นี่ (label เดิมได้)
const VoiceKw VOICE_KW[] = {
  {"เดินกลาง",       "เดินกลาง",       V_DRIVE, 'w'},
  {"เดินหน้า",       "เดินกลาง",       V_DRIVE, 'w'},
  {"ถอยกลาง",        "ถอยกลาง",        V_DRIVE, 's'},
  {"ถอยหลัง",        "ถอยกลาง",        V_DRIVE, 's'},
  {"สไลด์ซ้าย",      "สไลด์ซ้าย",      V_DRIVE, 'a'},
  {"สไลด์ขวา",       "สไลด์ขวา",       V_DRIVE, 'd'},
  {"สไลด์หน้าซ้าย",  "สไลด์หน้าซ้าย",  V_DRIVE, 'q'},
  {"สไลด์หน้าขวา",   "สไลด์หน้าขวา",   V_DRIVE, 'e'},
  {"สไลด์หลังซ้าย",  "สไลด์หลังซ้าย",  V_DRIVE, 'z'},
  {"สไลด์หลังขวา",   "สไลด์หลังขวา",   V_DRIVE, 'c'},
  {"ฐานซ้าย",        "ฐานซ้าย",        V_BASE,  +1},
  {"ฐานขวา",         "ฐานขวา",         V_BASE,  -1},
  {"ขึ้น",            "ขึ้น",            V_ARM,   +1},
  {"ลง",              "ลง",              V_ARM,   -1},
  {"เปิด",            "เปิด",            V_GRIP,  1},
  {"ปิด",             "ปิด",             V_GRIP,  0},

  // ---- คำพ้อง/คำที่ตัวถอดเสียงมักสะกดผิด (ย้ายมาจาก docs/index.html ของ repo testesp) ----
  {"เดินกาง",         "เดินกลาง",       V_DRIVE, 'w'},
  {"เดินตรงกลาง",     "เดินกลาง",       V_DRIVE, 'w'},
  {"ตรงไป",           "เดินกลาง",       V_DRIVE, 'w'},
  {"ถอยกาง",          "ถอยกลาง",        V_DRIVE, 's'},
  {"ถอยตรงกลาง",      "ถอยกลาง",        V_DRIVE, 's'},
  {"ถอย",             "ถอยกลาง",        V_DRIVE, 's'},
  {"สไลด์ไปทางซ้าย",  "สไลด์ซ้าย",      V_DRIVE, 'a'},
  {"สไลด์ทางซ้าย",    "สไลด์ซ้าย",      V_DRIVE, 'a'},
  {"สไลด์ไปซ้าย",     "สไลด์ซ้าย",      V_DRIVE, 'a'},
  {"สไลด์ไปทางขวา",   "สไลด์ขวา",       V_DRIVE, 'd'},
  {"สไลด์ทางขวา",     "สไลด์ขวา",       V_DRIVE, 'd'},
  {"สไลด์ไปขวา",      "สไลด์ขวา",       V_DRIVE, 'd'},
  {"สไลด์ซ้ายหน้า",   "สไลด์หน้าซ้าย",  V_DRIVE, 'q'},
  {"เฉียงหน้าซ้าย",   "สไลด์หน้าซ้าย",  V_DRIVE, 'q'},
  {"สไลด์ขวาหน้า",    "สไลด์หน้าขวา",   V_DRIVE, 'e'},
  {"เฉียงหน้าขวา",    "สไลด์หน้าขวา",   V_DRIVE, 'e'},
  {"สไลด์ซ้ายหลัง",   "สไลด์หลังซ้าย",  V_DRIVE, 'z'},
  {"เฉียงหลังซ้าย",   "สไลด์หลังซ้าย",  V_DRIVE, 'z'},
  {"สไลด์ขวาหลัง",    "สไลด์หลังขวา",   V_DRIVE, 'c'},
  {"เฉียงหลังขวา",    "สไลด์หลังขวา",   V_DRIVE, 'c'},
  {"ถานซ้าย",         "ฐานซ้าย",        V_BASE,  +1},
  {"ถ่านซ้าย",        "ฐานซ้าย",        V_BASE,  +1},
  {"แขนซ้าย",         "ฐานซ้าย",        V_BASE,  +1},
  {"ถานขวา",          "ฐานขวา",         V_BASE,  -1},
  {"ถ่านขวา",         "ฐานขวา",         V_BASE,  -1},
  {"แขนขวา",          "ฐานขวา",         V_BASE,  -1},
  {"ยกแขนขึ้น",       "ขึ้น",            V_ARM,   +1},
  {"แขนขึ้น",         "ขึ้น",            V_ARM,   +1},
  {"ลดแขนลง",         "ลง",              V_ARM,   -1},
  {"แขนลง",           "ลง",              V_ARM,   -1},
  {"ปล่อย",           "เปิด",            V_GRIP,  1},
  {"วาง",             "เปิด",            V_GRIP,  1},
  {"หนีบ",            "ปิด",             V_GRIP,  0},
  {"คีบ",             "ปิด",             V_GRIP,  0},
  {"จับ",             "ปิด",             V_GRIP,  0},
  {"หยิบ",            "ปิด",             V_GRIP,  0},
};

bool voiceDriving = false;
unsigned long voiceDriveUntil = 0;

// คืนข้อความสรุปคำสั่งที่ทำ (ว่าง = ไม่พบ keyword)
String voiceHandle(String text) {
  text.toLowerCase();
  text.replace(" ", "");
  text.replace("\n", "");
  text.replace("\t", "");

  // แก้คำ "สไลด์" ที่ตัวถอดเสียงสะกดต่างกัน
  text.replace("สะไลด์", "สไลด์");
  text.replace("สไลท์", "สไลด์");
  text.replace("สไลน์", "สไลด์");
  text.replace("สไล้", "สไลด์");

  // "หยุด" (และคำพ้อง) ชนะทุกอย่าง
  if (text.indexOf("หยุด") >= 0 || text.indexOf("เบรก") >= 0 ||
      text.indexOf("เบรค") >= 0 || text.indexOf("จอด") >= 0 ||
      text.indexOf("stop") >= 0 || text.indexOf("halt") >= 0 ||
      text.indexOf("brake") >= 0) {
    autoPickAbort("หยุด");
    stopAll();
    voiceDriving = false;
    Serial.println("เสียง: หยุด");
    return "หยุด";
  }

  if (autoPickWanted(text)) {
    autoPickStart("เสียง");
    return "ไปคีบอัตโนมัติ";
  }

  const int n = sizeof(VOICE_KW) / sizeof(VOICE_KW[0]);
  String did = "";
  int i = 0, count = 0;

  while (i < (int)text.length() && count < 4) {
    int best = -1;
    size_t bestLen = 0;
    for (int k = 0; k < n; k++) {
      size_t L = strlen(VOICE_KW[k].word);
      if (L > bestLen && strncmp(text.c_str() + i, VOICE_KW[k].word, L) == 0) {
        best = k;
        bestLen = L;
      }
    }
    if (best < 0) { i++; continue; }

    const VoiceKw& kw = VOICE_KW[best];
    switch (kw.act) {
      case V_DRIVE:
        runDriveCmd((char)kw.arg);
        webDriving = false;
        voiceDriving = true;
        voiceDriveUntil = millis() + VOICE_DRIVE_MS;
        break;
      case V_BASE:
        setServoAngle(0, servoAngle[0] + kw.arg * BASE_LEFT_SIGN * VOICE_STEP_BASE);
        break;
      case V_ARM:
        setServoAngle(1, servoAngle[1] + kw.arg * ARM_UP_SIGN * VOICE_STEP_ARM);
        break;
      case V_GRIP:
        setServoAngle(2, kw.arg ? GRIPPER_OPEN_ANGLE : GRIPPER_CLOSE_ANGLE);
        break;
    }
    if (did.length()) did += " + ";
    did += kw.label;
    count++;
    i += bestLen;
  }

  Serial.printf("เสียง: %s\n", did.length() ? did.c_str() : "(ไม่พบคำสั่ง)");
  return did;
}

void voiceWatchdog() {
  if (voiceDriving && (long)(millis() - voiceDriveUntil) >= 0) {
    stopAll();
    voiceDriving = false;
    Serial.println("เสียง: ครบเวลา หยุดรถ");
  }
}


extern bool wifiConnected;  // ประกาศก่อน Firebase functions; นิยามจริงอยู่ในส่วน WiFi

// =====================================================================
//                    FIREBASE REMOTE COMMAND QUEUE
// =====================================================================
// ใช้ Firebase REST + Email/Password Authentication
// Schema จาก docs/index.html:
// POST /commands/pending { action, text, source, ts }  (ts เป็น Unix seconds)
//
// หมายเหตุ TLS: ต้องใส่ Root CA PEM ที่เชื่อถือได้ใน secrets.h
// อย่าใช้ setInsecure() กับระบบสั่งงานหุ่นยนต์

String firebaseIdToken;
String firebaseRefreshToken;
unsigned long firebaseTokenExpiresAt = 0;
unsigned long firebaseLastPollMs = 0;
unsigned long firebaseLastAuthMs = 0;
int firebaseGetFailures = 0;
String firebaseLastHandledKey = "";
bool firebaseReady = false;

const int FIREBASE_FAIL_LIMIT = 3;
const unsigned long FIREBASE_HTTP_TIMEOUT_MS = 2500;
const unsigned long FIREBASE_REFRESH_MARGIN_MS = 60000;

String firebaseBaseUrl() {
  String u = String(DB_URL);
  while (u.endsWith("/")) u.remove(u.length() - 1);
  return u;
}

bool firebaseHttpRequest(const String& url, const char* method,
                         const String& body, String& response,
                         int& statusCode, const char* contentType = "application/json") {
  WiFiClientSecure client;
  client.setCACert(FIREBASE_ROOT_CA);

  HTTPClient http;
  http.setConnectTimeout(FIREBASE_HTTP_TIMEOUT_MS);
  http.setTimeout(FIREBASE_HTTP_TIMEOUT_MS);

  if (!http.begin(client, url)) {
    statusCode = -1;
    return false;
  }

  http.addHeader("Content-Type", contentType);
  if (strcmp(method, "GET") == 0) {
    statusCode = http.GET();
  } else if (strcmp(method, "POST") == 0) {
    statusCode = http.POST(body);
  } else if (strcmp(method, "PUT") == 0) {
    statusCode = http.PUT(body);
  } else if (strcmp(method, "PATCH") == 0) {
    statusCode = http.PATCH(body);
  } else if (strcmp(method, "DELETE") == 0) {
    statusCode = http.sendRequest("DELETE", (uint8_t*)nullptr, 0);
  } else {
    http.end();
    statusCode = -2;
    return false;
  }

  response = (statusCode > 0) ? http.getString() : "";
  http.end();
  return statusCode > 0;
}

bool firebaseSignIn() {
  if (WiFi.status() != WL_CONNECTED) return false;

  String url = "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" + String(API_KEY);
  JsonDocument req;
  req["email"] = EMAIL;
  req["password"] = PASSWORD;
  req["returnSecureToken"] = true;
  String body;
  serializeJson(req, body);

  String response;
  int code = 0;
  if (!firebaseHttpRequest(url, "POST", body, response, code)) {
    Serial.printf("[Firebase] Sign-in transport error: %d\n", code);
    return false;
  }
  if (code != 200) {
    Serial.printf("[Firebase] Sign-in HTTP %d: %s\n", code, response.c_str());
    return false;
  }

  JsonDocument doc;
  if (deserializeJson(doc, response)) {
    Serial.println("[Firebase] อ่านผล Sign-in ไม่สำเร็จ");
    return false;
  }

  firebaseIdToken = doc["idToken"] | "";
  firebaseRefreshToken = doc["refreshToken"] | "";
  unsigned long expiresSec = String((const char*)(doc["expiresIn"] | "3600")).toInt();
  if (!firebaseIdToken.length() || !firebaseRefreshToken.length()) return false;

  firebaseTokenExpiresAt = millis() + expiresSec * 1000UL;
  firebaseReady = true;
  Serial.println("[Firebase] Authentication สำเร็จ");
  return true;
}

bool firebaseRefreshAuth() {
  if (!firebaseRefreshToken.length()) return firebaseSignIn();

  String url = "https://securetoken.googleapis.com/v1/token?key=" + String(API_KEY);
  String body = "grant_type=refresh_token&refresh_token=" + firebaseRefreshToken;

  String response;
  int code = 0;
  if (!firebaseHttpRequest(url, "POST", body, response, code,
                           "application/x-www-form-urlencoded")) {
    Serial.printf("[Firebase] Refresh transport error: %d\n", code);
    return false;
  }
  if (code != 200) {
    Serial.printf("[Firebase] Refresh HTTP %d: %s\n", code, response.c_str());
    firebaseReady = false;
    return firebaseSignIn();
  }

  JsonDocument doc;
  if (deserializeJson(doc, response)) return false;

  firebaseIdToken = doc["id_token"] | "";
  String newRefresh = doc["refresh_token"] | "";
  if (newRefresh.length()) firebaseRefreshToken = newRefresh;

  unsigned long expiresSec = String((const char*)(doc["expires_in"] | "3600")).toInt();
  if (!firebaseIdToken.length()) return false;

  firebaseTokenExpiresAt = millis() + expiresSec * 1000UL;
  firebaseReady = true;
  Serial.println("[Firebase] Refresh token สำเร็จ");
  return true;
}

bool firebaseEnsureAuth() {
  if (!firebaseReady || !firebaseIdToken.length()) return firebaseSignIn();

  if ((long)(millis() - (firebaseTokenExpiresAt - FIREBASE_REFRESH_MARGIN_MS)) >= 0) {
    return firebaseRefreshAuth();
  }
  return true;
}

bool firebaseDeleteCommand(const String& key) {
  String path = String(FIREBASE_COMMAND_PATH);
  if (!path.startsWith("/")) path = "/" + path;
  String url = firebaseBaseUrl() + path + "/" + key + ".json?auth=" + firebaseIdToken;

  String response;
  int code = 0;
  bool ok = firebaseHttpRequest(url, "DELETE", "", response, code);
  if (!ok || (code != 200 && code != 204)) {
    Serial.printf("[Firebase] ลบ command %s ไม่สำเร็จ HTTP %d\n", key.c_str(), code);
    return false;
  }
  return true;
}

bool firebaseActionOk = true;   // false เมื่อไม่รู้จักคำสั่ง (ใช้เขียน last_ack)

void firebaseExecuteAction(const String& action) {
  firebaseActionOk = true;
  Serial.printf("[Firebase] Execute action: %s\n", action.c_str());

  if (action == "auto_pick") {
    autoPickStart("Firebase");
    return;
  }

  if (action == "stop") {
    autoPickAbort("stop");
    stopAll();
    webDriving = false;
    voiceDriving = false;
    return;
  }

  // Action names ตรงกับ COMMANDS ใน docs/index.html
  char driveCmd = 0;
  if      (action == "forward")          driveCmd = 'w';
  else if (action == "backward")         driveCmd = 's';
  else if (action == "slide_left")       driveCmd = 'a';
  else if (action == "slide_right")      driveCmd = 'd';
  else if (action == "slide_front_left") driveCmd = 'q';
  else if (action == "slide_front_right")driveCmd = 'e';
  else if (action == "slide_back_left")  driveCmd = 'z';
  else if (action == "slide_back_right") driveCmd = 'c';
  else if (action == "spin_left")        driveCmd = 'j';
  else if (action == "spin_right")       driveCmd = 'l';
  else if (action == "turn_front_left")  driveCmd = 'r';
  else if (action == "turn_front_right") driveCmd = 't';
  else if (action == "turn_back_left")   driveCmd = 'f';
  else if (action == "turn_back_right")  driveCmd = 'g';

  if (driveCmd) {
    runDriveCmd(driveCmd);
    webDriving = false;
    voiceDriving = true;
    voiceDriveUntil = millis() + FIREBASE_DRIVE_TIMEOUT;
    return;
  }

  if (action == "base_left") {
    setServoAngle(0, servoAngle[0] + BASE_LEFT_SIGN * VOICE_STEP_BASE);
  } else if (action == "base_right") {
    setServoAngle(0, servoAngle[0] - BASE_LEFT_SIGN * VOICE_STEP_BASE);
  } else if (action == "arm_up") {
    setServoAngle(1, servoAngle[1] + VOICE_STEP_ARM * ARM_UP_SIGN);
  } else if (action == "arm_down") {
    setServoAngle(1, servoAngle[1] - VOICE_STEP_ARM * ARM_UP_SIGN);
  } else if (action == "arm_open") {
    setServoAngle(2, GRIPPER_OPEN_ANGLE);
  } else if (action == "arm_close") {
    setServoAngle(2, GRIPPER_CLOSE_ANGLE);
  } else {
    firebaseActionOk = false;
    Serial.printf("[Firebase] Unknown action: %s\n", action.c_str());
  }
}


// =====================================================================
//        ส่งข้อมูลขึ้น dashboard (telemetry / status / last_ack)
// =====================================================================
// โครงสร้างตรงกับ docs/dashboard.html
//   /telemetry/latest/<node>  : ค่าเซนเซอร์ล่าสุด (PUT)
//   /telemetry/logs/<node>    : ประวัติสำหรับกราฟ (POST ทุก LOG_INTERVAL_MS)
//   /status/gateway           : สถานะบอร์ด (PUT)
//   /commands/last_ack        : ผลคำสั่งล่าสุด (PUT)
const char* TELEMETRY_NODE_ID = "robot_main";
const unsigned long PUBLISH_INTERVAL_MS  = 4000;    // ส่งสลับ telemetry / status ทุก 4 วินาที
const unsigned long LOG_INTERVAL_MS      = 30000;   // บันทึกประวัติกราฟทุก 30 วินาที
const unsigned long PUBLISH_MAX_STALE_MS = 10000;   // ถ้ารถวิ่งอยู่จะเลื่อนการส่ง แต่ไม่เกินเท่านี้
const float OBSTACLE_CM = 20.0f;                    // ใกล้กว่านี้ = แสดง [OBSTACLE]

unsigned long pubLastMs = 0, pubLastLogMs = 0;
int pubStep = 0;
uint32_t pubHttpOk = 0, pubHttpFail = 0;
uint32_t pubLatMin = 0, pubLatMax = 0;
uint64_t pubLatSum = 0;

bool firebaseWrite(const String& path, const char* method, const String& body) {
  if (!firebaseEnsureAuth()) { pubHttpFail++; return false; }
  String url = firebaseBaseUrl() + path + ".json?auth=" + firebaseIdToken;
  String response;
  int code = 0;
  unsigned long t0 = millis();
  bool ok = firebaseHttpRequest(url, method, body, response, code);
  uint32_t dt = millis() - t0;
  if (ok && code >= 200 && code < 300) {
    pubHttpOk++;
    pubLatSum += dt;
    if (pubHttpOk == 1 || dt < pubLatMin) pubLatMin = dt;
    if (dt > pubLatMax) pubLatMax = dt;
    return true;
  }
  pubHttpFail++;
  Serial.printf("[Firebase] เขียน %s ไม่สำเร็จ HTTP %d\n", path.c_str(), code);
  if (code == 401 || code == 403) firebaseReady = false;
  return false;
}

static void putNum(JsonDocument& d, const char* key, float v, int dec) {
  if (isnan(v)) return;
  float m = 1;
  for (int i = 0; i < dec; i++) m *= 10;
  d[key] = roundf(v * m) / m;
}

String telemetryBody(time_t nowEpoch) {
  static uint32_t seq = 0;
  JsonDocument d;
  d["node_id"] = TELEMETRY_NODE_ID;
  d["ts"] = (long long)nowEpoch;
  d["seq"] = ++seq;
  putNum(d, "ultrasonic_cm", distCm, 1);
  putNum(d, "temp_c", tempC, 1);
  d["ldr_raw"] = ldrRaw;
  d["hw485_a0"] = hwA0;
  d["hw485_d0"] = hwD0;
  if (mpuOk) {
    putNum(d, "pitch_deg", mpuPitch, 1);
    putNum(d, "roll_deg", mpuRoll, 1);
  }
  String out;
  serializeJson(d, out);
  return out;
}

String statusBody(time_t nowEpoch) {
  JsonDocument d;
  d["ts"] = (long long)nowEpoch;
  d["uptime_s"] = (long long)(millis() / 1000UL);
  d["wifi_rssi"] = WiFi.RSSI();
  d["free_heap"] = (long long)ESP.getFreeHeap();
  d["estop"] = false;
  d["obstacle"] = (!isnan(distCm) && distCm > 0 && distCm < OBSTACLE_CM);
  d["buffered_items"] = 0;
  JsonObject m = d["metrics"].to<JsonObject>();
  m["http_ok_count"] = pubHttpOk;
  m["http_fail_count"] = pubHttpFail;
  m["latency_min_ms"] = pubLatMin;
  m["latency_avg_ms"] = pubHttpOk ? (uint32_t)(pubLatSum / pubHttpOk) : 0;
  m["latency_max_ms"] = pubLatMax;
  String out;
  serializeJson(d, out);
  return out;
}

void firebaseWriteAck(const String& action, bool ok) {
  time_t nowEpoch = time(nullptr);
  if (nowEpoch < 1700000000) return;
  JsonDocument d;
  d["action"] = action;
  d["status"] = ok ? "executed" : "rejected";
  if (!ok) d["reason"] = "unknown action";
  d["ts"] = (long long)nowEpoch;
  String body;
  serializeJson(d, body);
  firebaseWrite("/commands/last_ack", "PUT", body);
}

void firebasePublish() {
  if (!wifiConnected || WiFi.status() != WL_CONNECTED) return;
  unsigned long ms = millis();
  if (ms - pubLastMs < PUBLISH_INTERVAL_MS) return;
  // การส่งใช้เวลา (TLS) จึงเลื่อนไปก่อนถ้ารถกำลังวิ่ง แต่ไม่ให้ค้างเกิน PUBLISH_MAX_STALE_MS
  if (carIsMoving() && ms - pubLastMs < PUBLISH_MAX_STALE_MS) return;
  time_t nowEpoch = time(nullptr);
  if (nowEpoch < 1700000000) return;   // รอ NTP
  pubLastMs = ms;

  String node = String(TELEMETRY_NODE_ID);
  if (pubStep == 0) {
    String body = telemetryBody(nowEpoch);
    firebaseWrite("/telemetry/latest/" + node, "PUT", body);
    if (ms - pubLastLogMs >= LOG_INTERVAL_MS) {
      pubLastLogMs = ms;
      firebaseWrite("/telemetry/logs/" + node, "POST", body);
    }
  } else {
    firebaseWrite("/status/gateway", "PUT", statusBody(nowEpoch));
  }
  pubStep ^= 1;
}

void firebasePoll() {
  if (!wifiConnected || WiFi.status() != WL_CONNECTED) return;
  if (millis() - firebaseLastPollMs < FIREBASE_POLL_INTERVAL) return;
  firebaseLastPollMs = millis();

  // ต้อง sync เวลา NTP ก่อนตรวจอายุคำสั่ง (ts จากหน้าเว็บเป็น Unix seconds)
  time_t nowEpoch = time(nullptr);
  if (nowEpoch < 1700000000) {
    static bool ntpWarned = false;
    if (!ntpWarned) {
      Serial.println("[Firebase] รอ NTP sync ก่อนอ่านคำสั่ง");
      ntpWarned = true;
    }
    return;
  }

  if (!firebaseEnsureAuth()) {
    firebaseGetFailures++;
    if (firebaseGetFailures >= FIREBASE_FAIL_LIMIT && voiceDriving) {
      stopAll();
      voiceDriving = false;
      Serial.println("[Firebase] Auth ล้มเหลวต่อเนื่อง: หยุดรถ");
    }
    return;
  }

  String path = String(FIREBASE_COMMAND_PATH);
  if (!path.startsWith("/")) path = "/" + path;
  String url = firebaseBaseUrl() + path + ".json?auth=" + firebaseIdToken;

  String response;
  int code = 0;
  bool transportOk = firebaseHttpRequest(url, "GET", "", response, code);
  if (!transportOk || code != 200) {
    firebaseGetFailures++;
    Serial.printf("[Firebase] GET error HTTP %d (%d/%d)\n",
                  code, firebaseGetFailures, FIREBASE_FAIL_LIMIT);
    if (firebaseGetFailures >= FIREBASE_FAIL_LIMIT && voiceDriving) {
      stopAll();
      voiceDriving = false;
      Serial.println("[Firebase] อ่านคิวไม่ได้ต่อเนื่อง: หยุดรถ");
    }
    if (code == 401 || code == 403) firebaseReady = false;
    return;
  }

  firebaseGetFailures = 0;
  if (response == "null" || response.length() < 3) return;

  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, response);
  if (err || !doc.is<JsonObject>()) {
    Serial.println("[Firebase] JSON queue ไม่ถูกต้อง");
    return;
  }

  // POST สร้าง Push ID; เลือกคำสั่งที่ timestamp เก่าที่สุดก่อน
  String selectedKey = "";
  String selectedAction = "";
  long long selectedTs = LLONG_MAX;

  JsonObject root = doc.as<JsonObject>();
  for (JsonPair kv : root) {
    JsonObject item = kv.value().as<JsonObject>();
    if (item.isNull()) continue;

    const char* actionRaw = item["action"] | "";
    long long ts = item["ts"] | 0LL;
    String key = kv.key().c_str();

    if (!actionRaw[0] || ts <= 0) {
      // ข้อมูลไม่ครบ ลบออกเพื่อไม่ให้ค้างใน queue
      firebaseDeleteCommand(key);
      continue;
    }
    if (key == firebaseLastHandledKey) continue;

    // ts เป็น seconds ตาม docs/index.html
    long long age = (long long)nowEpoch - ts;
    if (age > (FIREBASE_COMMAND_MAX_AGE / 1000UL) || age < -30) {
      firebaseDeleteCommand(key);
      Serial.printf("[Firebase] ทิ้งคำสั่งเก่า/เวลาไม่ถูกต้อง: %s\n", key.c_str());
      continue;
    }

    // "capture" เป็นคำสั่งของกล้อง ไม่ใช่ของบอร์ดนี้ ปล่อยไว้ในคิว
    if (strcmp(actionRaw, "capture") == 0) continue;

    if (ts < selectedTs) {
      selectedTs = ts;
      selectedKey = key;
      selectedAction = String(actionRaw);
    }
  }

  if (!selectedKey.length()) return;

  // Execute once per key per boot. หาก DELETE ล้มเหลว จะไม่ execute key เดิมซ้ำใน session นี้
  firebaseLastHandledKey = selectedKey;
  firebaseExecuteAction(selectedAction);
  firebaseDeleteCommand(selectedKey);
  firebaseWriteAck(selectedAction, firebaseActionOk);
}


// =====================================================================
//                            WiFi / Web
// =====================================================================
const char* AP_SSID = "ESP32-Servo-Setup";
WebServer server(80);
DNSServer dns;
bool wifiConnected = false;

const char CONTROL_HTML[] PROGMEM = R"rawliteral(
<!doctype html><html lang="th"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,user-scalable=no">
<title>Robot Control</title>
<style>
body{font-family:system-ui,sans-serif;background:#111;color:#eee;margin:0;padding:16px}
h1{font-size:20px;margin:0 0 10px}
h2{font-size:16px;margin:0 0 8px}
.card{background:#1c1c1c;border-radius:12px;padding:14px;margin-bottom:14px;max-width:420px}
.ang{font-size:34px;font-weight:700}
.sub{color:#999;font-size:13px}
input[type=number]{width:80px;font-size:17px;padding:8px;border-radius:8px;border:1px solid #444;background:#000;color:#fff}
input[type=text]{width:100%;box-sizing:border-box;font-size:16px;padding:10px;border-radius:8px;border:1px solid #444;background:#000;color:#fff;margin-top:8px}
button{font-size:15px;padding:10px 12px;margin:3px 2px;border:0;border-radius:8px;cursor:pointer;color:#fff;background:#333}
button.go{background:#6c4bd1}
button.pm{background:#2a6fdb}
.pre{display:grid;grid-template-columns:repeat(5,1fr);gap:4px;margin-top:6px}
.pre button{margin:0;padding:9px 0;font-size:14px}
.pre button.zero{background:#2fa04f}
.pad{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;touch-action:none;user-select:none;-webkit-user-select:none}
.pad button{margin:0;padding:18px 0;font-size:20px;background:#2a6fdb;touch-action:none}
.pad button.x{background:#c0392b}
.row{display:grid;grid-template-columns:repeat(2,1fr);gap:8px;margin-top:8px;touch-action:none;user-select:none;-webkit-user-select:none}
.row button{margin:0;background:#6c4bd1;touch-action:none}
.row button.alt{background:#2a8a8a}
input[type=range]{width:100%}
.sr{display:flex;justify-content:space-between;padding:7px 0;border-bottom:1px solid #2a2a2a;font-size:14px}
.sr:last-child{border-bottom:0}
.sr b{font-variant-numeric:tabular-nums;text-align:right}
.bar{height:6px;background:#2a2a2a;border-radius:3px;margin-top:4px;overflow:hidden}
.bar>i{display:block;height:100%;width:0;background:#2a6fdb}
a{color:#7ab}
</style></head><body>
<h1>ควบคุมหุ่นยนต์</h1>

<div class="card">
  <h2>เซนเซอร์</h2>
  <div class="sr"><span>HC-SR04 ระยะ</span><b id="s_dist">—</b></div>
  <div class="sr"><span>KY-001 อุณหภูมิ</span><b id="s_temp">—</b></div>
  <div class="sr"><span>LDR แสง</span><b id="s_ldr">—</b></div>
  <div class="bar"><i id="b_ldr"></i></div>
  <div class="sr"><span>HW-485 A0</span><b id="s_a0">—</b></div>
  <div class="bar"><i id="b_a0"></i></div>
  <div class="sr"><span>HW-485 D0</span><b id="s_d0">—</b></div>
  <div class="sr"><span>MPU เอียง (pitch / roll)</span><b id="s_tilt">—</b></div>
  <div class="sr"><span>MPU accel (g)</span><b id="s_acc">—</b></div>
  <div class="sr"><span>MPU gyro (°/s)</span><b id="s_gyr">—</b></div>
  <div class="sr"><span>MPU อุณหภูมิชิป</span><b id="s_mt">—</b></div>
</div>

<div class="card">
  <h2>สั่งด้วยเสียง</h2>
  <div class="sub">เดินกลาง · ถอยกลาง · สไลด์ซ้าย/ขวา/หน้าซ้าย/หน้าขวา/หลังซ้าย/หลังขวา · หยุด<br>ฐานซ้าย/ฐานขวา · ขึ้น/ลง · เปิด/ปิด<br>ไปคีบ / เก็บยางลบ = ไปคีบเองอัตโนมัติ</div>
  <select id="vlang" style="font-size:15px;padding:9px;border-radius:8px;border:1px solid #444;background:#000;color:#fff">
    <option value="th-TH">ภาษาไทย (th-TH)</option>
    <option value="en-US">English (en-US)</option>
  </select>
  <button id="mic" style="background:#c0392b" onclick="toggleMic()">เริ่มฟัง</button>
  <div class="sub" id="vheard" style="margin-top:6px">—</div>
  <input type="text" id="vt" placeholder="พิมพ์ หรือกดไมค์บนคีย์บอร์ดมือถือ">
  <button class="go" onclick="vSend($('vt').value)">ส่งคำสั่ง</button>
</div>

<div class="card">
  <h2>รถ Mecanum</h2>
  <div class="sub">กดค้างเพื่อวิ่ง ปล่อยแล้วหยุด</div>
  <div class="sub" style="margin:8px 0 2px">ความเร็ว: <b id="spv">180</b>/255</div>
  <input type="range" id="sp" min="0" max="255" value="180" oninput="setSpeed(this.value)">
  <div class="pad" id="pad" style="margin-top:10px"></div>
  <div class="row" id="row"></div>
</div>

<div class="card">
  <h2>Servo ทุกตัว</h2>
  <button style="background:#2fa04f" onclick="allZero()">ทุกตัวไปที่ 0°</button>
</div>

<div id="cards"></div>
<p class="sub">Servo แบบตำแหน่ง แต่ละตัวมีช่วงมุมของตัวเอง<br>
<a href="/wifi">เปลี่ยน WiFi</a></p>

<script>
// ---------- เซนเซอร์ ----------
const $=id=>document.getElementById(id);
const f=(v,d,u)=>(v==null?'—':v.toFixed(d)+(u||''));
async function pollS(){
  try{
    const s=await (await fetch('/api/sensors')).json();
    $('s_dist').textContent=f(s.dist,1,' cm');
    $('s_temp').textContent=f(s.temp,1,' °C');
    $('s_ldr').textContent=s.ldr.raw+' ('+s.ldr.pct+'%)';
    $('b_ldr').style.width=s.ldr.pct+'%';
    $('s_a0').textContent=s.hw.a0+' ('+s.hw.pct+'%)';
    $('b_a0').style.width=s.hw.pct+'%';
    $('s_d0').textContent=s.hw.d0?'HIGH':'LOW';
    const m=s.mpu;
    if(m.ok){
      $('s_tilt').textContent=f(m.pitch,1,'°')+' / '+f(m.roll,1,'°');
      $('s_acc').textContent=f(m.ax,2)+', '+f(m.ay,2)+', '+f(m.az,2);
      $('s_gyr').textContent=f(m.gx,1)+', '+f(m.gy,1)+', '+f(m.gz,1);
      $('s_mt').textContent=f(m.temp,1,' °C');
    }else{
      ['s_tilt','s_acc','s_gyr','s_mt'].forEach(k=>$(k).textContent='ไม่พบ MPU-6050');
    }
  }catch(e){}
}
setInterval(pollS,500);pollS();

// ---------- เสียง ----------
const SR=window.SpeechRecognition||window.webkitSpeechRecognition;
let rec=null,wantListen=false;
async function syncServos(){
  try{
    const s=await (await fetch('/api/state')).json();
    if(CFG.length)s.servos.forEach((c,i)=>show(i,c.angle));
  }catch(e){}
}
async function vSend(t){
  t=(t||'').trim(); if(!t)return;
  $('vheard').textContent='ได้ยิน: '+t;
  try{
    const r=await (await fetch('/api/voice?text='+encodeURIComponent(t))).json();
    $('vheard').textContent='ได้ยิน: '+t+' → '+(r.ok?r.did:'ไม่พบคำสั่ง');
    syncServos();
  }catch(e){$('vheard').textContent='ส่งคำสั่งไม่สำเร็จ';}
}
function toggleMic(){
  if(!SR){alert('เบราว์เซอร์นี้ไม่รองรับ ให้พิมพ์หรือใช้ไมค์บนคีย์บอร์ดแทน');return;}
  if(wantListen){wantListen=false;if(rec)rec.stop();return;}
  wantListen=true;
  $('mic').textContent='หยุดฟัง';
  startListen();
}
// ฟังทีละประโยค (continuous=false) แล้วเริ่มใหม่เอง: เสถียรกว่าบน Android Chrome
function startListen(){
  rec=new SR();
  rec.lang=$('vlang').value;
  rec.continuous=false;
  rec.interimResults=true;
  rec.maxAlternatives=3;
  let last='',handled=false;
  rec.onstart=()=>{$('vheard').textContent='กำลังฟัง… พูดได้เลย';};
  rec.onresult=e=>{
    let interim='',fin='';
    for(let i=e.resultIndex;i<e.results.length;i++){
      const r=e.results[i];
      if(r.isFinal)fin+=r[0].transcript; else interim+=r[0].transcript;
    }
    const shown=fin||interim;
    if(shown){last=shown.trim();$('vheard').textContent='ได้ยิน: '+last;}
    if(fin&&!handled){handled=true;vSend(fin.trim());}
  };
  rec.onerror=e=>{
    if(e.error==='aborted')return;   // เกิดตอนกดหยุดฟัง ไม่ใช่ข้อผิดพลาดจริง
    const msg={
      'not-allowed':'ไม่ได้รับอนุญาตใช้ไมค์ (ต้องเป็น https หรือเปิด flag และกดอนุญาต)',
      'service-not-allowed':'ไม่ได้รับอนุญาตใช้บริการถอดเสียง',
      'no-speech':'ไม่ได้ยินเสียง ลองพูดใกล้ไมค์ขึ้น',
      'audio-capture':'ไม่พบไมโครโฟน',
      'network':'ถอดเสียงไม่ได้ ต้องมีอินเทอร์เน็ต'
    }[e.error]||('ไมค์ error: '+e.error);
    $('vheard').textContent=msg;
    if(e.error==='not-allowed'||e.error==='service-not-allowed')wantListen=false;
  };
  rec.onend=()=>{
    if(!handled&&last){handled=true;vSend(last);}   // บางเครื่องไม่ส่ง final ใช้ข้อความล่าสุดแทน
    if(wantListen)setTimeout(startListen,200);
    else $('mic').textContent='เริ่มฟัง';
  };
  try{rec.start();}catch(e){}
}

// ---------- รถ ----------
const padBtns=[['q','&#8598;'],['w','&#8593;'],['e','&#8599;'],
               ['a','&#8592;'],['x','&#9632;'],['d','&#8594;'],
               ['z','&#8601;'],['s','&#8595;'],['c','&#8600;']];
const rowBtns=[['j','&#8634; หมุนซ้าย',''],['l','หมุนขวา &#8635;',''],
               ['r','โค้งหน้าซ้าย','alt'],['t','โค้งหน้าขวา','alt'],
               ['f','โค้งหลังซ้าย','alt'],['g','โค้งหลังขวา','alt']];
let timer=null,active=null;
function sendCmd(c){fetch('/api/drive?c='+c).catch(()=>{});}
function press(c){
  if(active===c)return;
  release(false);
  active=c;
  sendCmd(c);
  timer=setInterval(()=>sendCmd(c),250);
}
function release(sendStop=true){
  if(timer){clearInterval(timer);timer=null;}
  if(active!==null&&sendStop)sendCmd('x');
  active=null;
}
function mkBtn(parent,c,label,cls){
  const b=document.createElement('button');
  b.innerHTML=label;if(cls)b.className=cls;
  if(c==='x'){
    b.onpointerdown=e=>{e.preventDefault();release(false);sendCmd('x');};
  }else{
    b.onpointerdown=e=>{e.preventDefault();b.setPointerCapture(e.pointerId);press(c);};
    b.onpointerup=()=>release();
    b.onpointercancel=()=>release();
    b.onlostpointercapture=()=>release();
  }
  b.oncontextmenu=e=>e.preventDefault();
  parent.appendChild(b);
}
padBtns.forEach(([c,l])=>mkBtn($('pad'),c,l,c==='x'?'x':''));
rowBtns.forEach(([c,l,cls])=>mkBtn($('row'),c,l,cls));
window.addEventListener('blur',()=>release());
document.addEventListener('visibilitychange',()=>{if(document.hidden)release();});

let spT=null;
function setSpeed(v){
  $('spv').textContent=v;
  clearTimeout(spT);
  spT=setTimeout(()=>fetch('/api/speed?v='+v).catch(()=>{}),80);
}
fetch('/api/speed').then(r=>r.text()).then(v=>{
  $('sp').value=v;$('spv').textContent=v;
}).catch(()=>{});

// ---------- Servo (ช่วงมุมต่อตัวมาจากบอร์ด) ----------
let CFG=[];
function clampA(i,v){return Math.max(CFG[i].min,Math.min(CFG[i].max,Math.round(v)));}
function show(i,v){
  $('a'+i).textContent=v+'°';
  $('r'+i).value=v;
  $('g'+i).value=v;
}
function sendAngle(i,v){
  v=clampA(i,v);
  show(i,v);
  fetch(`/api/servo?ch=${i}&angle=${v}`).catch(()=>{});
}
function allZero(){
  CFG.forEach((c,i)=>show(i,clampA(i,0)));
  fetch('/api/servo?ch=all&angle=0').catch(()=>{});
}
let slT={};
function sl(i,v){
  v=clampA(i,parseFloat(v));
  $('a'+i).textContent=v+'°';
  $('g'+i).value=v;
  clearTimeout(slT[i]);
  slT[i]=setTimeout(()=>sendAngle(i,v),40);
}
function goTo(i){
  const v=parseFloat($('g'+i).value);
  if(isNaN(v)){alert('กรอกตัวเลของศา');return;}
  sendAngle(i,v);
}
function step(i,dir){
  const deg=parseFloat($('d'+i).value);
  if(!(deg>0)){alert('กรอกองศาให้มากกว่า 0');return;}
  sendAngle(i,parseFloat($('r'+i).value)+dir*deg);
}
function buildCards(servos){
  CFG=servos;
  const cards=$('cards');
  cards.innerHTML='';
  servos.forEach((c,i)=>{
    cards.insertAdjacentHTML('beforeend',`
    <div class="card">
      <h2>${c.name} <span class="sub">(${c.min}° ถึง ${c.max}°)</span></h2>
      <div class="ang" id="a${i}">0°</div>
      <input type="range" id="r${i}" min="${c.min}" max="${c.max}" step="1" value="0" style="margin-top:8px"
             oninput="sl(${i},this.value)">
      <div class="pre" id="p${i}"></div>
      <div style="margin-top:8px">
        ไปที่ <input type="number" id="g${i}" value="0" min="${c.min}" max="${c.max}" step="1">
        <button class="go" onclick="goTo(${i})">ไป</button>
      </div>
      <div>
        ทีละ <input type="number" id="d${i}" value="10" min="1" max="180" step="1"> °
        <button class="pm" onclick="step(${i},-1)">&minus;</button>
        <button class="pm" onclick="step(${i},1)">+</button>
      </div>
    </div>`);
    const pre=$('p'+i);
    for(let k=0;k<5;k++){
      const v=Math.round(c.min+(c.max-c.min)*k/4);
      const b=document.createElement('button');
      b.textContent=v+'°'; if(v===0)b.className='zero';
      b.onclick=()=>sendAngle(i,v);
      pre.appendChild(b);
    }
    show(i,c.angle);
  });
}
fetch('/api/state').then(r=>r.json()).then(s=>buildCards(s.servos)).catch(()=>{});
</script></body></html>
)rawliteral";

String htmlEscape(const String& s) {
  String o;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '&') o += "&amp;";
    else if (c == '<') o += "&lt;";
    else if (c == '>') o += "&gt;";
    else if (c == '"') o += "&quot;";
    else o += c;
  }
  return o;
}

// ---------- API: รถ ----------
void handleDrive() {
  String c = server.arg("c");
  if (c == "x") autoPickAbort("กดหยุดบนเว็บ");
  if (c.length() != 1 || !runDriveCmd(c.charAt(0))) {
    server.send(400, "text/plain", "คำสั่งไม่ถูกต้อง");
    return;
  }
  webDriving = true;
  voiceDriving = false;   // ปุ่มบนเว็บยกเลิกการวิ่งจากเสียง
  lastDriveMs = millis();
  server.send(200, "text/plain", "OK");
}

void handleSpeed() {
  if (server.hasArg("v")) setSpeed(server.arg("v").toInt());
  server.send(200, "text/plain", String(speedVal));
}

// ---------- API: servo ----------
// /api/servo?ch=0&angle=45   -> servo ตัวที่ 0 ไปที่ 45° (จำกัดตามช่วงของตัวนั้น)
// /api/servo?ch=all&angle=0  -> ทุกตัว
void handleServo() {
  if (!server.hasArg("angle")) { server.send(400, "text/plain", "ต้องระบุ angle"); return; }
  int angle = server.arg("angle").toInt();

  if (server.arg("ch") == "all") {
    for (int i = 0; i < NUM_SERVOS; i++) setServoAngle(i, angle);
  } else {
    int ch = server.arg("ch").toInt();
    if (ch < 0 || ch >= NUM_SERVOS) { server.send(400, "text/plain", "ch ไม่ถูกต้อง"); return; }
    setServoAngle(ch, angle);
  }
  server.send(200, "text/plain", "OK");
}

void handleState() {
  String j = "{\"servos\":[";
  for (int i = 0; i < NUM_SERVOS; i++) {
    if (i) j += ",";
    j += "{\"name\":\"" + String(SERVO[i].name) + "\"" +
         ",\"min\":" + String(SERVO[i].minAngle) +
         ",\"max\":" + String(SERVO[i].maxAngle) +
         ",\"angle\":" + String(servoAngle[i]) + "}";
  }
  j += "]}";
  server.send(200, "application/json", j);
}

// ---------- API: เซนเซอร์ ----------
void handleSensors() {
  server.send(200, "application/json", sensorsJson());
}

// ---------- API: เสียง ----------
// /api/voice?text=สไลด์ซ้าย
void handleVoice() {
  if (!server.hasArg("text")) { server.send(400, "text/plain", "ต้องระบุ text"); return; }
  String did = voiceHandle(server.arg("text"));
  if (did.length() == 0) server.send(200, "application/json", "{\"ok\":false,\"did\":\"\"}");
  else server.send(200, "application/json", "{\"ok\":true,\"did\":\"" + did + "\"}");
}

// ---------- WiFi setup pages ----------
const char PAGE_HEAD[] PROGMEM =
  "<!doctype html><html lang='th'><head><meta charset='utf-8'>"
  "<meta name='viewport' content='width=device-width,initial-scale=1'>"
  "<title>ตั้งค่า WiFi</title><style>"
  "body{font-family:system-ui,sans-serif;background:#111;color:#eee;padding:16px}"
  "input,select,button{font-size:16px;padding:10px;margin:6px 0;width:100%;max-width:360px;"
  "border-radius:8px;border:1px solid #444;background:#000;color:#fff;box-sizing:border-box}"
  "button{background:#2a6fdb;border:0}a{color:#7ab}</style></head><body>";

String wifiFormPage(const String& msg = "") {
  String h = FPSTR(PAGE_HEAD);
  h += "<h2>ตั้งค่า WiFi</h2>";
  if (msg.length()) h += "<p style='color:#f5a623'>" + msg + "</p>";
  h += F("<form method='POST' action='/save'>"
         "<label>เลือกเครือข่าย</label><br><select onchange=\"document.getElementById('ssid').value=this.value\">"
         "<option value=''>-- เลือก --</option>");
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n; i++) {
    String s = htmlEscape(WiFi.SSID(i));
    h += "<option value=\"" + s + "\">" + s + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
  }
  h += F("</select><br><label>ชื่อ WiFi (SSID)</label><br>"
         "<input id='ssid' name='ssid' required><br>"
         "<label>รหัสผ่าน</label><br><input name='pass' type='password'><br>"
         "<button type='submit'>เชื่อมต่อ</button></form>");
  if (wifiConnected) h += "<p><a href='/'>กลับหน้าควบคุม</a></p>";
  h += F("</body></html>");
  return h;
}

void handleSave() {
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  if (ssid.length() == 0) {
    server.send(400, "text/html; charset=utf-8", wifiFormPage("กรุณากรอก SSID"));
    return;
  }

  // ขั้นตอนนี้บล็อกได้นานถึง 15 วินาที จึงหยุดรถก่อน
  stopAll();
  webDriving = false;
  voiceDriving = false;

  Serial.print("เชื่อมต่อ WiFi: ");
  Serial.println(ssid);
  WiFi.disconnect();
  WiFi.begin(ssid.c_str(), pass.c_str());

  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 15000) {
    delay(300);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    wifiConnected = true;
    configTime(0, 0, "pool.ntp.org", "time.google.com");
    firebaseReady = false;  // ให้ sign-in ใหม่หลังเปลี่ยนเครือข่าย
    String ip = WiFi.localIP().toString();
    Serial.print("เชื่อมต่อสำเร็จ IP: ");
    Serial.println(ip);

    String h = FPSTR(PAGE_HEAD);
    h += "<h3>เชื่อมต่อสำเร็จ</h3>"
         "<p>เชื่อมต่อ WiFi: <b>" + htmlEscape(ssid) + "</b></p>"
         "<p>IP ของบอร์ด: <b>" + ip + "</b></p>"
         "<p>ให้อุปกรณ์ของคุณกลับไปต่อ WiFi เดียวกัน แล้วเปิด "
         "<a href='http://" + ip + "/'>http://" + ip + "/</a></p>"
         "<p style='color:#999'>ถ้าต่อ WiFi ของบอร์ด (ESP32-Servo-Setup) ค้างไว้ "
         "ก็เปิด <a href='/'>หน้าควบคุม</a> ได้ทันที</p></body></html>";
    server.send(200, "text/html; charset=utf-8", h);
  } else {
    wifiConnected = false;
    WiFi.disconnect();
    server.send(200, "text/html; charset=utf-8",
                wifiFormPage("เชื่อมต่อไม่สำเร็จ ตรวจสอบชื่อและรหัสผ่านแล้วลองใหม่"));
  }
}

void handleRoot() {
  if (wifiConnected) {
    server.send_P(200, "text/html; charset=utf-8", CONTROL_HTML);
  } else {
    server.send(200, "text/html; charset=utf-8", wifiFormPage());
  }
}

void handleNotFound() {
  if (!wifiConnected) {
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

// =====================================================================
//                              Serial
// =====================================================================
void handleSerial() {
  if (!Serial.available()) return;
  char cmd = Serial.read();

  if (cmd >= '1' && cmd <= '9') {
    setSpeed(map(cmd - '0', 1, 9, MIN_SPEED, 255));
    return;
  }
  if (cmd == '+') { setSpeed(speedVal + 20); return; }
  if (cmd == '-') { setSpeed(speedVal - 20); return; }
  if (cmd == 'v') { printSensors(); return; }
  if (cmd == 'k') { autoPickStart("Serial"); return; }
  if (cmd == 'x' || cmd == ' ') autoPickAbort("Serial");

  if (runDriveCmd(cmd)) {      // คำสั่ง Serial ไม่ถูก failsafe หยุด
    webDriving = false;
    voiceDriving = false;
  }
}

// =====================================================================
//                           setup / loop
// =====================================================================
void setup() {
  Serial.begin(115200);

  // รถ
  for (int i = 0; i < 4; i++) {
    pwmAttach(wheels[i].inA);
    pwmAttach(wheels[i].inB);
  }
  stopAll();

  // I2C + Servo (PCA9685)
  Wire.begin(I2C_SDA, I2C_SCL);
  pwm.begin();
  pwm.setPWMFreq(SERVO_FREQ);
  delay(500);
  disableAllServos();   // ไม่สั่งให้ servo ขยับตอนบูต
  Serial.println("PCA9685 initialized");

  // เซนเซอร์
  sensorsInit();

  // WiFi: เข้าโหมดตั้งค่าเสมอทุกครั้งที่บูต
  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID);
  delay(100);
  dns.start(53, "*", WiFi.softAPIP());
  Serial.print("เชื่อมต่อ WiFi '");
  Serial.print(AP_SSID);
  Serial.print("' แล้วเปิด http://");
  Serial.println(WiFi.softAPIP());

  server.on("/", HTTP_GET, handleRoot);
  server.on("/wifi", HTTP_GET, []() {
    server.send(200, "text/html; charset=utf-8", wifiFormPage());
  });
  server.on("/save", HTTP_POST, handleSave);
  server.on("/api/drive", HTTP_GET, handleDrive);
  server.on("/api/speed", HTTP_GET, handleSpeed);
  server.on("/api/state", HTTP_GET, handleState);
  server.on("/api/servo", HTTP_GET, handleServo);
  server.on("/api/sensors", HTTP_GET, handleSensors);
  server.on("/api/voice", HTTP_GET, handleVoice);
  server.on("/api/auto", HTTP_GET, []() { autoPickHttp(server); });
  server.onNotFound(handleNotFound);
  server.begin();

  Serial.println("Mecanum + Servo + Sensors + Voice + Firebase พร้อมทำงาน (พิมพ์ v เพื่อดูค่าเซนเซอร์)");
  Serial.println("Firebase จะเริ่มเชื่อมต่อหลังตั้งค่า WiFi ผ่าน AP แล้ว");
}

void loop() {
  dns.processNextRequest();
  server.handleClient();
  handleSerial();
  carWatchdog();
  voiceWatchdog();
  updateServoOutputs();
  updateSensors();
  autoPickLoop();
  if (!autoPickMovingNow()) {   // ระหว่างล้อหมุนในโหมดอัตโนมัติ อย่าให้ HTTPS บล็อก
    firebasePoll();
    firebasePublish();
  }
}