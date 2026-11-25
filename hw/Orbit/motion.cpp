#include "motion.h"
#include "config.h"
#include <Wire.h>

const int MPU_I2C_ADDR = 0x68;

// 흔들기 감지 상수
static int shakeDirectionFlips = 0;
static unsigned long lastShakeActionTime = 0;
const unsigned long SHAKE_WINDOW = 1500;   // 3번을 1.5초 안에
const float SHAKE_MAG_G = 1.8;             // 흔들기 가속도 기준
const float SHAKE_GYRO_DPS = 180.0;        // 흔들기 회전 기준

// 만보기 임계치
const float STEP_PEAK_THRESHOLD = 1.15;          // 1.05 -> 1.15 (살짝 건드림 무시)
const float STEP_VALLEY_THRESHOLD = 0.85;        // 0.93 -> 0.85
const unsigned long MIN_STEP_INTERVAL = 250;     // 180 -> 250ms
const int STEP_CONFIRM_COUNT = 4;                // 연속 4걸음부터 인정
const unsigned long STEP_RHYTHM_GAP = 2000;      // 걸음 사이가 이보다 길면 연속 끊김
const unsigned long SHAKE_STEP_BLOCK_MS = 1000;  // 흔들기 감지 후 걸음 무시 시간
static int pendingSteps = 0;                     // 확정 전 걸음 후보 수

enum StepState { WAITING_FOR_PEAK, WAITING_FOR_VALLEY };
static StepState stepState = WAITING_FOR_PEAK;
static unsigned long lastStepTime = 0;
static unsigned long peakTime = 0;

// 딥슬립 간 걸음 수 유지를 위한 RTC 변수
RTC_DATA_ATTR static int totalStepCount = 0;

// 센서 영점 보정 계수
static float accelScaleOffset = 1.0; 
RTC_DATA_ATTR static float rtcAccelScale = 0;   // 0이면 미보정 (딥슬립 후 재사용)

static void initMPUSettings() {
  Wire.beginTransmission(MPU_I2C_ADDR);
  Wire.write(0x6B); Wire.write(0); // Power On
  Wire.endTransmission();

  Wire.beginTransmission(MPU_I2C_ADDR);
  Wire.write(0x1C); Wire.write(0x08); // 가속도 ±4g
  Wire.endTransmission();

  Wire.beginTransmission(MPU_I2C_ADDR);
  Wire.write(0x1B); Wire.write(0x08); // 자이로 ±500 deg/s
  Wire.endTransmission();

  Wire.beginTransmission(MPU_I2C_ADDR);
  Wire.write(0x1A); Wire.write(0x04); // DLPF 필터
  Wire.endTransmission();
}

void setupMotion() {
  Wire.begin(21, 22);
  Wire.setClock(100000);
  Wire.setTimeOut(25);
  initMPUSettings();

  // 터치로 깨어난 경우: 손에 든 상태라 재측정하면 부정확하므로 저장된 보정값 재사용
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_EXT0 && rtcAccelScale > 0) {
    accelScaleOffset = rtcAccelScale;
    Serial.printf("[Motion] 저장된 보정 계수 재사용 (%.2f)\n", accelScaleOffset);
    return;
  }

  // 전원 인가 직후 정지 상태 중력(1.0g) 캘리브레이션
  delay(100);
  float sumMag = 0, minMag = 99, maxMag = 0;
  int samples = 0;

  for (int i = 0; i < 20; i++) {
    Wire.beginTransmission(MPU_I2C_ADDR);
    Wire.write(0x3B);
    if (Wire.endTransmission(false) == 0 && Wire.requestFrom((uint16_t)MPU_I2C_ADDR, (uint8_t)6, (bool)true) >= 6) {
      int16_t rawAx = Wire.read() << 8 | Wire.read();
      int16_t rawAy = Wire.read() << 8 | Wire.read();
      int16_t rawAz = Wire.read() << 8 | Wire.read();
      float ax = rawAx / 8192.0 - ACC_OFFSET_X_G;
      float ay = rawAy / 8192.0 - ACC_OFFSET_Y_G;
      float az = rawAz / 8192.0 - ACC_OFFSET_Z_G;
      float m = sqrt(ax * ax + ay * ay + az * az);
      sumMag += m;
      if (m < minMag) minMag = m;
      if (m > maxMag) maxMag = m;
      samples++;
    }
    delay(10);
  }

  if (samples >= 10) {
    float avgMag = sumMag / samples;
    // 정지 상태(편차 작음) + 중력 범위일 때만 보정, 아니면 계수 1.0 유지
    if ((maxMag - minMag) < 0.08 && avgMag > 0.7 && avgMag < 1.4) {
      accelScaleOffset = 1.0 / avgMag;
      rtcAccelScale = accelScaleOffset;
      Serial.printf("[Motion] 센서 오프셋 보정 완료 (측정: %.2fg, 계수: %.2f)\n", avgMag, accelScaleOffset);
    } else {
      Serial.printf("[Motion] 움직임/이상값 감지 -> 보정 생략 (평균 %.2fg, 편차 %.2f)\n", avgMag, maxMag - minMag);
    }
  }
}

MotionResult updateMotion() {
  MotionResult res = { false, false, totalStepCount };

  Wire.beginTransmission(MPU_I2C_ADDR);
  Wire.write(0x3B);
  byte err = Wire.endTransmission(false);

  if (err != 0) {
    Wire.begin(21, 22);
    initMPUSettings();
    return res;
  }

  if (Wire.requestFrom((uint16_t)MPU_I2C_ADDR, (uint8_t)14, (bool)true) >= 14) {
    int16_t rawAx = Wire.read() << 8 | Wire.read();
    int16_t rawAy = Wire.read() << 8 | Wire.read();
    int16_t rawAz = Wire.read() << 8 | Wire.read();
    Wire.read(); Wire.read();
    int16_t rawGx = Wire.read() << 8 | Wire.read();
    int16_t rawGy = Wire.read() << 8 | Wire.read();
    int16_t rawGz = Wire.read() << 8 | Wire.read();

    float ax = (rawAx / 8192.0 - ACC_OFFSET_X_G) * accelScaleOffset;
    float ay = (rawAy / 8192.0 - ACC_OFFSET_Y_G) * accelScaleOffset;
    float az = (rawAz / 8192.0 - ACC_OFFSET_Z_G) * accelScaleOffset;

    float gx = rawGx / 65.5;
    float gy = rawGy / 65.5;
    float gz = rawGz / 65.5;

    float mag = sqrt(ax * ax + ay * ay + az * az);

    if (mag < 0.05) {
      initMPUSettings();
      return res;
    }

    unsigned long now = millis();
    float totalGyroSpeed = sqrt(gx * gx + gy * gy + gz * gz);

    // 디버그용 주기적 센서 출력 주석 처리
    /*
    static unsigned long lastDebugPrint = 0;
    if (now - lastDebugPrint > 200) {
      lastDebugPrint = now;
      Serial.printf("센서 가속도(mag): %.2f g | 자이로 회전: %.2f\n", mag, totalGyroSpeed);
    }
    */
    
    // 1.5초 이상 미감지 시 흔들기 카운터 리셋
    if (now - lastShakeActionTime > SHAKE_WINDOW && shakeDirectionFlips > 0) {
      shakeDirectionFlips = 0;
    }

    // 1. 흔들기 감지
    if (mag > SHAKE_MAG_G && totalGyroSpeed > SHAKE_GYRO_DPS) {   // 상수로 교체
      pendingSteps = 0;                 // 흔들림 시작 -> 쌓이던 걸음 후보 버림
      if (now - lastShakeActionTime > 120) {
        shakeDirectionFlips++;
        lastShakeActionTime = now;
      }
    }

    if (shakeDirectionFlips >= 3) {
      res.isShaken = true;
      shakeDirectionFlips = 0;
    }

    // 흔드는 중에는 걸음 판정 안 함
    if (now - lastShakeActionTime < SHAKE_STEP_BLOCK_MS) {
      stepState = WAITING_FOR_PEAK;
      return res;
    }

    // 2. 걸음 수 감지
    switch (stepState) {
      case WAITING_FOR_PEAK:
        if (mag > STEP_PEAK_THRESHOLD && (now - lastStepTime > MIN_STEP_INTERVAL)) {
          stepState = WAITING_FOR_VALLEY;
          peakTime = now;
        }
        break;

      case WAITING_FOR_VALLEY:
        if (mag < STEP_VALLEY_THRESHOLD) {
          if (now - lastStepTime > STEP_RHYTHM_GAP) pendingSteps = 0;   // 연속 끊김
          lastStepTime = now;
          stepState = WAITING_FOR_PEAK;
          pendingSteps++;
          if (pendingSteps >= STEP_CONFIRM_COUNT) {
            totalStepCount += (pendingSteps == STEP_CONFIRM_COUNT) ? STEP_CONFIRM_COUNT : 1;
            res.stepDetected = true;
            res.currentSteps = totalStepCount;
          }
        } else if (now - peakTime > 900) {
          stepState = WAITING_FOR_PEAK;
        }
        break;
    }
  }

  return res;
}

int getTotalSteps() { return totalStepCount; }

void resetSteps() { totalStepCount = 0; }