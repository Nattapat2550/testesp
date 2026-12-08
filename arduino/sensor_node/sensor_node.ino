// ESP32-S3 : Mecanum 4 ล้อ (L298N x2) + Servo 3 ตัว (PCA9685) + เซนเซอร์ 5 ตัว + สั่งด้วยเสียง
// ควบคุมผ่านเว็บ (ตั้งค่า WiFi เองทุกครั้งที่บูต) และ Serial Monitor (115200)
//
// Serial:  w s a d q e z c j l r t f g x = ทิศ | 1-9, +, - = ความเร็ว
//          u i o p (ทดสอบทีละล้อ FL FR RL RR เดินหน้า) | U I O P (ถอย)
//          v = พิมพ์ค่าเซนเซอร์ทั้งหมด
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
#include <math.h>
#include <limits.h>
#include <climits>
#include <driver/gpio.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <soc/gpio_reg.h>
#include <soc/soc.h>

#if __has_include("secrets.h")
#include "secrets.h"
#else
#include "robot_config.example.h"
#endif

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

bool setServoAngle(int i, int angle) {
  const ServoCfg& s = SERVO[i];
  angle = constrain(angle, s.minAngle, s.maxAngle);

  int pulseWidth = map(angle, s.minAngle, s.maxAngle, s.pulseAtMin, s.pulseAtMax);

  // Convert pulse width to PCA9685 PWM count
  int pulseCount = (int)(
    pulseWidth * 4096.0 / PWM_PERIOD
  );

  // Set servo PWM
  if (pwm.setPWM(s.channel, 0, pulseCount) != 0) return false;

  servoAngle[i] = angle;
  servoEnabled[i] = true;
  servoLastCommandMs[i] = millis();

  Serial.printf("%s (ch %d) -> %d degrees, Pulse: %d us, Count: %d\n",
                s.name, s.channel, angle, pulseWidth, pulseCount);
  return true;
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
const uint8_t MPU_ADDR = 0x68;
const int MPU_SDA = 38;      // I2C ชุดที่ 2 (Wire1) สำหรับ MPU-6050 โดยเฉพาะ
const int MPU_SCL = 39;

// ค่าล่าสุด (NAN = ยังไม่มี/อ่านไม่ได้)
float distCm  = NAN;
struct UltrasonicReading { float cm; uint32_t sampleAt; };
static UltrasonicReading ultrasonic = {NAN, 0};
float tempC   = NAN;
int   ldrRaw  = -1;
int   hwD0    = -1;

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

static QueueHandle_t ultrasonicReadings = nullptr;
static QueueHandle_t mpuReadings = nullptr;
static QueueHandle_t echoPulses = nullptr;
static MpuStartup mpuStartup;

static constexpr uint32_t ECHO_TIMEOUT_US = 25000;
static constexpr uint32_t FAST_SAMPLE_MS = 100;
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

static void delayUntilNextSample(TickType_t started, TickType_t period) {
  const TickType_t elapsed = xTaskGetTickCount() - started;
  // Leave a full interval after an overrun so late Echo edges cannot enter a catch-up window.
  vTaskDelay(elapsed < period ? period - elapsed : period);
}

static void ultrasonicTask(void*) {
  for (;;) {
    const TickType_t started = xTaskGetTickCount();
    const float cm = readUltrasonic();
    const UltrasonicReading reading = {cm, millis()};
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

void updateSensors() {
  if (ultrasonicReadings && xQueueReceive(ultrasonicReadings, &ultrasonic, 0) == pdTRUE) distCm = ultrasonic.cm;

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
  mpuStartup.busReady = Wire1.begin(MPU_SDA, MPU_SCL);
  mpuStartup.sensorReady = mpuStartup.busReady && mpuInit();
  mpuOk = mpuStartup.sensorReady;
  Serial.println(mpuOk ? "MPU-6050 พร้อม" : "ไม่พบ MPU-6050 (จะลองต่อใหม่ทุก 2 วินาที)");

  // After initialization, the workers are the only callers of their sensor drivers.
  // Echo completion has the shortest deadline. MPU I2C runs at 100 ms.
  // The ESP-NOW task yields to both acquisition tasks. Stack sizes are in bytes.
  echoPulses = xQueueCreate(1, sizeof(uint32_t));
  if (!echoPulses || !setupEchoInterrupt()) {
    if (echoPulses) vQueueDelete(echoPulses);
    echoPulses = nullptr;
    Serial.println("Ultrasonic Echo interrupt unavailable");
  } else if (!startSensorTask(ultrasonicReadings, sizeof(UltrasonicReading), ultrasonicTask, "ultrasonic", 3072, 3, nullptr)) {
    gpio_isr_handler_remove(static_cast<gpio_num_t>(PIN_ECHO));
    vQueueDelete(echoPulses);
    echoPulses = nullptr;
  }
  if (!startSensorTask(mpuReadings, sizeof(MpuReading), mpuTask, "mpu6050", 4096, 2, &mpuStartup)) mpuOk = false;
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
  j += ",\"ldr\":{\"raw\":" + jnum(ldrRaw < 0 ? NAN : ldrRaw, 0) +
       ",\"pct\":" + jnum(ldrRaw < 0 ? NAN : ldrRaw * 100.0f / 4095.0f, 0) + "}";
  j += ",\"hw\":{\"a0\":null,\"pct\":null,\"d0\":" + jnum(hwD0 < 0 ? NAN : hwD0, 0) + "}";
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
  Serial.printf("LDR: %s\n", ldrRaw < 0 ? "-" : String(ldrRaw).c_str());
  Serial.printf("HW-485 A0: unavailable; D0: %s\n", hwD0 < 0 ? "-" : String(hwD0).c_str());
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
bool remoteDriving = false;
unsigned long voiceDriveUntil = 0;

#include "robot_pickup.h"
#include "robot_link.h"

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
      text.indexOf("brake") >= 0 || text.indexOf("cancel") >= 0 || text.indexOf("ยกเลิก") >= 0) {
    pickup::manual();
    stopAll();
    remoteDriving = voiceDriving = false;
    Serial.println("เสียง: หยุด");
    return "หยุด";
  }
  if (text == "autopick" || text == "ไปคีบ" || text == "ไปหยิบ") {
    return robotLink::requestPickup() ? "Auto Pick" : "";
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
    pickup::manual();
    switch (kw.act) {
      case V_DRIVE:
        remoteDriving = false;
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


const char* AP_SSID = "ESP32-Servo-Setup";
WebServer server(80);
DNSServer dns;
bool wifiConnected = false;

#include "control_page.h"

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
static bool isDriveCommand(char key) {
  return key && strchr("wasdqezcjlrtfguiopUIOPx ", key);
}

void handleDrive() {
  String c = server.arg("c");
  if (c.length() != 1 || !isDriveCommand(c.charAt(0))) {
    server.send(400, "text/plain", "คำสั่งไม่ถูกต้อง");
    return;
  }
  pickup::manual();
  runDriveCmd(c.charAt(0));
  webDriving = true;
  remoteDriving = false;
  voiceDriving = false;   // ปุ่มบนเว็บยกเลิกการวิ่งจากเสียง
  lastDriveMs = millis();
  server.send(200, "text/plain", "OK");
}

void handleSpeed() {
  if (server.hasArg("v")) { pickup::manual(); setSpeed(server.arg("v").toInt()); }
  server.send(200, "text/plain", String(speedVal));
}

// ---------- API: servo ----------
// /api/servo?ch=0&angle=45   -> servo ตัวที่ 0 ไปที่ 45° (จำกัดตามช่วงของตัวนั้น)
// /api/servo?ch=all&angle=0  -> ทุกตัว
void handleServo() {
  if (!server.hasArg("angle")) { server.send(400, "text/plain", "ต้องระบุ angle"); return; }
  int angle = server.arg("angle").toInt();

  if (server.arg("ch") == "all") {
    pickup::manual();
    for (int i = 0; i < NUM_SERVOS; i++) setServoAngle(i, angle);
  } else {
    int ch = server.arg("ch").toInt();
    if (ch < 0 || ch >= NUM_SERVOS) { server.send(400, "text/plain", "ch ไม่ถูกต้อง"); return; }
    pickup::manual();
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
  const int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_FAILED && !carIsMoving()) WiFi.scanNetworks(true);
  for (int i = 0; i < n; i++) {
    String s = htmlEscape(WiFi.SSID(i));
    h += "<option value=\"" + s + "\">" + s + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
  }
  h += F("</select><br><label>ชื่อ WiFi (SSID)</label><br>"
         "<input id='ssid' name='ssid' required><br>"
         "<label>รหัสผ่าน</label><br><input name='pass' type='password'><br>"
         "<button type='submit'>เชื่อมต่อ</button></form>");
  if (wifiConnected) h += "<p><a href='/'>กลับหน้าควบคุม</a></p>";
  h += F("<p><a href='/control'>Robot controls</a></p></body></html>");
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
  remoteDriving = voiceDriving = false;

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
  if (isDriveCommand(cmd) || (cmd && strchr("123456789+-", cmd))) pickup::manual();

  if (cmd >= '1' && cmd <= '9') {
    setSpeed(map(cmd - '0', 1, 9, MIN_SPEED, 255));
    return;
  }
  if (cmd == '+') { setSpeed(speedVal + 20); return; }
  if (cmd == '-') { setSpeed(speedVal - 20); return; }
  if (cmd == 'v') { printSensors(); return; }

  if (runDriveCmd(cmd)) {      // คำสั่ง Serial ไม่ถูก failsafe หยุด
    webDriving = false;
    remoteDriving = voiceDriving = false;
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
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.softAP(AP_SSID, nullptr, ROBOT_AP_CHANNEL);
  delay(100);
  dns.start(53, "*", WiFi.softAPIP());
  robotLink::begin();
  if (ROBOT_WIFI_SSID[0]) WiFi.begin(ROBOT_WIFI_SSID, ROBOT_WIFI_PASSWORD);
  Serial.print("เชื่อมต่อ WiFi '");
  Serial.print(AP_SSID);
  Serial.print("' แล้วเปิด http://");
  Serial.println(WiFi.softAPIP());

  server.on("/", HTTP_GET, handleRoot);
  server.on("/control", HTTP_GET, []() { server.send_P(200, "text/html; charset=utf-8", CONTROL_HTML); });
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
  server.onNotFound(handleNotFound);
  server.begin();

  Serial.println("Mecanum + Servo + Sensors + Voice + ESP-NOW พร้อมทำงาน (พิมพ์ v เพื่อดูค่าเซนเซอร์)");
}

void loop() {
  robotLink::guardPickup();
  wifiConnected = WiFi.status() == WL_CONNECTED;
  dns.processNextRequest();
  server.handleClient();
  handleSerial();
  carWatchdog();
  voiceWatchdog();
  updateServoOutputs();
  updateSensors();
  robotLink::service();
}
