#include <ESP32Servo.h>
#include <math.h>

// ===== Pins =====
const int LDR_PIN   = 34;  // ADC1 channel (good choice)
const int SERVO_PIN = 13;  // PWM to servo

// ===== Servo config =====
Servo myservo;
int   servoPos   = 90;     // start centered
const int MIN_POS = 10;
const int MAX_POS = 170;

// ===== Sampling / Filters =====
const int  ADC_WIDTH_BITS = 12;      // 0..4095
const auto ADC_ATTEN      = ADC_11db; // full 0..~3.3V range
const int  N_SAMPLES      = 9;       // multisample count (odd for median)
const float EMA_ALPHA     = 0.25f;   // 0..1 (higher reacts faster)
uint16_t emaValue = 0;

// ===== Control tuning =====
int   MOVE_STEP      = 2;     // base step size
float NOISE_EPS      = 8.0f;  // will be auto-tuned after boot
int   PARABOLIC_DELTA = 4;    // degrees for side samples at peak refine
bool  movingClockwise = true;

// ===== Adaptive calibration =====
uint16_t observedMin = 4095, observedMax = 0;
unsigned long lastCalibMs = 0;
const unsigned long CALIB_WINDOW_MS = 3000;

// ===== Utility: median of an array (small N) =====
uint16_t median9(uint16_t a[], int n) {
  // simple insertion sort (n is small)
  for (int i = 1; i < n; ++i) {
    uint16_t key = a[i];
    int j = i - 1;
    while (j >= 0 && a[j] > key) { a[j+1] = a[j]; j--; }
    a[j+1] = key;
  }
  return a[n/2];
}

// Read LDR with multisample + median + EMA
uint16_t readLDRFiltered() {
  uint16_t buf[N_SAMPLES];
  for (int i = 0; i < N_SAMPLES; ++i) {
    buf[i] = analogRead(LDR_PIN);
    delayMicroseconds(500); // small spacing reduces correlation
  }
  uint16_t med = median9(buf, N_SAMPLES);

  // Initialize EMA on first call
  if (emaValue == 0) emaValue = med;
  emaValue = (uint16_t)(EMA_ALPHA * med + (1.0f - EMA_ALPHA) * emaValue);

  // Track min/max for auto-calibration
  if (millis() - lastCalibMs < CALIB_WINDOW_MS) {
    observedMin = min(observedMin, emaValue);
    observedMax = max(observedMax, emaValue);
  }
  return emaValue;
}

// Estimate noise by tiny differential probing (no servo move)
float estimateNoise() {
  // Sample a few times to approximate local variance
  const int K = 8;
  uint32_t sum = 0, sum2 = 0;
  for (int i = 0; i < K; ++i) {
    uint16_t v = readLDRFiltered();
    sum  += v;
    sum2 += (uint32_t)v * v;
    delay(5);
  }
  float mean = sum / (float)K;
  float var  = (sum2 / (float)K) - mean*mean;
  float stdv = sqrtf(max(0.0f, var));
  return stdv;
}

// Small hill-climb step with hysteresis
void hillClimbStep(uint16_t &prevVal, uint16_t currVal) {
  int diff = (int)currVal - (int)prevVal;

  // Dynamically scale deadband by measured noise
  float eps = max(NOISE_EPS, 2.0f);     // never <2
  if (fabsf((float)diff) <= eps) {
    // within noise—hold position to avoid jitter
    return;
  }

  if (diff > 0) {
    // Got brighter: keep turning in same direction
  } else {
    // Got dimmer: reverse direction
    movingClockwise = !movingClockwise;
  }

  // Adaptive step: bigger steps when far from peak (large |diff|), smaller near peak
  int step = MOVE_STEP + (int)min(4.0f, fabsf(diff) / (eps * 2.0f));
  if (movingClockwise) servoPos += step;
  else                 servoPos -= step;

  prevVal = currVal;
}

// Quadratic peak refinement: sample at a-d, a, a+d and jump to vertex
void refinePeakParabolic(int deltaDeg, uint16_t (*readFn)()) {
  int a0 = constrain(servoPos - deltaDeg, MIN_POS, MAX_POS);
  int a1 = constrain(servoPos,           MIN_POS, MAX_POS);
  int a2 = constrain(servoPos + deltaDeg, MIN_POS, MAX_POS);

  myservoWrite(a0); delay(120); uint16_t L0 = readFn();
  myservoWrite(a1); delay(120); uint16_t L1 = readFn();
  myservoWrite(a2); delay(120); uint16_t L2 = readFn();

  // Vertex of parabola through points (-d,L0), (0,L1), (+d,L2):
  // x* = d * (L0 - L2) / (2*(L0 - 2*L1 + L2))
  float denom = (float)L0 - 2.0f*(float)L1 + (float)L2;
  if (fabsf(denom) < 1e-3f) return; // near-flat; skip

  float xstar = (float)deltaDeg * ((float)L0 - (float)L2) / (2.0f * denom);
  int best = (int)roundf((float)a1 + xstar);
  servoPos = constrain(best, MIN_POS, MAX_POS);
}

// Wrapper to write servo with clamping
void myservoWrite(int angle) {
  angle = constrain(angle, MIN_POS, MAX_POS);
  myservo.write(angle);
}

// ====== Setup ======
void setup() {
  Serial.begin(115200);

  // ESP32 ADC setup
  analogSetWidth(ADC_WIDTH_BITS);
  analogSetAttenuation(ADC_ATTEN);   // better linearity across 0..3.3V
  pinMode(LDR_PIN, INPUT);

  // Servo init
  myservo.setPeriodHertz(50);
  myservo.attach(SERVO_PIN, 500, 2400);
  myservoWrite(servoPos);
  delay(500);

  // Boot calibration window
  lastCalibMs = millis();
  uint16_t v = readLDRFiltered();
  (void)v;

  // Measure noise and set deadband
  float stdv = estimateNoise();
  NOISE_EPS = max(8.0f, stdv * 2.5f);  // ~95% confidence band
  Serial.printf("Calibrated NOISE_EPS=%.2f, min=%u, max=%u\n", NOISE_EPS, observedMin, observedMax);
}

// ====== Loop ======
void loop() {
  static uint16_t prevVal = 0;
  static unsigned long lastRefine = 0;

  uint16_t curr = readLDRFiltered();

  // Perform hill-climb micro step
  hillClimbStep(prevVal, curr);

  // Clamp & move
  servoPos = constrain(servoPos, MIN_POS, MAX_POS);
  myservoWrite(servoPos);

  // Occasionally do a quick parabolic refinement near the peak
  if (millis() - lastRefine > 3500) {
    refinePeakParabolic(PARABOLIC_DELTA, readLDRFiltered);
    myservoWrite(servoPos);
    lastRefine = millis();
  }

  // Slow down loop a bit; filters already smooth the signal
  delay(120);
}
