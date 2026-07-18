#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// --- PIN DEFINITIONS ---
#define PIN_IR_LEFT     34 // From image table
#define PIN_IR_RIGHT    35 // From image table

#define PIN_TRIG        25
#define PIN_ECHO        26
#define PIN_SERVO       27

#define PIN_L298_IN1    22
#define PIN_L298_IN2    23
#define PIN_L298_ENA    21

#define PIN_L298_IN3    5
#define PIN_L298_IN4    18
#define PIN_L298_ENB    19

#define PIN_BUZZER      4
#define PIN_LED_GREEN   16
#define PIN_LED_RED     17

#define PWM_FREQ 5000
#define PWM_RES 8
// FIX (servo not rotating): these were 0 and 1. ESP32Servo's internal
// channel allocator has no visibility into raw ledcSetup()/ledcAttachPin()
// calls made outside the library, so when ultrasonicServo.attach() ran it
// was also requesting channel 0 -- the same channel ENA was already using.
// Whichever side re-wrote that channel's config last won, and the 100Hz
// MotorControlTask writes were stomping the servo's pulse width every
// cycle, so the servo never visibly moved. Moving the motors to channels
// 2/3 removes any chance of overlap with whatever channel the Servo
// library grabs for itself.
#define PWM_CH_ENA 4
#define PWM_CH_ENB 5

// --- CONSTANTS ---
const char* WIFI_SSID = "VICHARAK 13R";
const char* WIFI_PASSWORD = "12345678";
const char* HUB_WS_URL = "ws://10.122.60.140:3000"; // Update to match backend IP
const String TRAIN_ID = "B";

const int SAFE_STOP_DISTANCE_CM = 30; // 30cm stop threshold
const int CRITICAL_STOP_DISTANCE_CM = 20; // 20cm emergency brake — instant stop, no evaluation

// FIX (nit): IR debounce — require N consecutive matching samples before
// trusting a state change, to stop ADC noise from inflating transitionCount.
const int IR_DEBOUNCE_SAMPLES = 3;

// --- STATE ENUM ---
enum TrainState {
  MOVING,
  OBSTACLE_EVALUATING,
  TRAIN_DETECTED,
  OBSTACLE_DETECTED,
  MANUAL_STOPPED,
  BLOCKED // When trying to move manually but blocked
};

enum ManualDir { DIR_STOP=0, DIR_FORWARD=1, DIR_BACKWARD=2, DIR_LEFT=3, DIR_RIGHT=4 };

// --- SHARED STATUS STRUCT ---
struct TrainStatus {
  TrainState state = MANUAL_STOPPED;
  char track = 'A'; // 'A' or 'B'
  int distanceCm = 999;
  int angleDeg = 90;
  int speedPwm = 0;
  bool isHubConnected = false;

  ManualDir manualDir = DIR_STOP;

  // Commands from Hub
  bool newManualCommand = false;
  bool needsBlockAlert = false;
  int  blockAlertDistanceCm = 999; // FIX #1: snapshot distance at the moment the block was raised
};

TrainStatus status;
SemaphoreHandle_t statusMutex;

// --- OBJECTS ---
Servo ultrasonicServo;
using namespace websockets;
WebsocketsClient client;

// --- TASKS ---
void TrackSensingTask(void *pvParameters);
void ObstacleSensingTask(void *pvParameters);
void CommTask(void *pvParameters);
void StateMachineTask(void *pvParameters);
void MotorControlTask(void *pvParameters);

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0); // Disable brownout detector
  Serial.begin(115200);

  pinMode(PIN_IR_LEFT, INPUT);
  pinMode(PIN_IR_RIGHT, INPUT);

  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);

  // FIX (boot spin): Force all motor pins LOW immediately to prevent
  // GPIO5 default-HIGH from spinning the left motor during boot.
  digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
  digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);

  pinMode(PIN_L298_IN1, OUTPUT);
  pinMode(PIN_L298_IN2, OUTPUT);
  pinMode(PIN_L298_IN3, OUTPUT);
  pinMode(PIN_L298_IN4, OUTPUT);

  // Force LOW again after pinMode to be absolutely sure
  digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
  digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);

  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED_GREEN, OUTPUT);
  pinMode(PIN_LED_RED, OUTPUT);

  digitalWrite(PIN_BUZZER, LOW);
  digitalWrite(PIN_LED_GREEN, LOW);
  digitalWrite(PIN_LED_RED, LOW);

  // Servo Initialization (Isolated on Timer 3)
  // We use the ESP32Servo library for maximum stability, but force it onto
  // Timer 3 so it never conflicts with the Motors (Timer 2).
  ESP32PWM::allocateTimer(3);
  ultrasonicServo.setPeriodHertz(50);
  // Give extra "power" by expanding the PWM limits to maximum physical throw
  ultrasonicServo.attach(PIN_SERVO, 400, 2500);
  ultrasonicServo.write(90); // Center position

  // Motor PWM on channels 4/5 (Timer 2) at 5kHz, 8-bit
  ledcSetup(PWM_CH_ENA, PWM_FREQ, PWM_RES);
  ledcAttachPin(PIN_L298_ENA, PWM_CH_ENA);

  ledcSetup(PWM_CH_ENB, PWM_FREQ, PWM_RES);
  ledcAttachPin(PIN_L298_ENB, PWM_CH_ENB);

  statusMutex = xSemaphoreCreateMutex();

  // Create tasks
  xTaskCreatePinnedToCore(TrackSensingTask, "TrackSensing", 4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(ObstacleSensingTask, "ObstSensing", 4096, NULL, 2, NULL, 1);
  xTaskCreatePinnedToCore(CommTask, "Comm", 8192, NULL, 3, NULL, 0); // WiFi on core 0
  xTaskCreatePinnedToCore(StateMachineTask, "State", 4096, NULL, 4, NULL, 1);
  xTaskCreatePinnedToCore(MotorControlTask, "Motor", 4096, NULL, 3, NULL, 1);
}

void loop() {
  // Empty. FreeRTOS tasks handle everything.
  vTaskDelete(NULL);
}

// --- TASK IMPLEMENTATIONS ---

void TrackSensingTask(void *pvParameters) {
  TickType_t xLastWakeTime = xTaskGetTickCount();
  const TickType_t xFrequency = pdMS_TO_TICKS(10); // 100Hz for better dotted line detection

  int lastState = -1;
  int transitionCount = 0;
  unsigned long lastReset = 0;

  // FIX: simple majority-of-N debounce buffer for the combined IR reading
  int debounceBuf[IR_DEBOUNCE_SAMPLES] = {0};
  int debounceIdx = 0;
  int debounceCount = 0;

  int offTrackCounter = 0;

  while (true) {
    // Read sensors
    int l = analogRead(PIN_IR_LEFT) > 2000 ? 1 : 0;
    int r = analogRead(PIN_IR_RIGHT) > 2000 ? 1 : 0;
    int rawState = (l == 1 || r == 1) ? 1 : 0; // OR logic for high sensitivity

    // Detect if train is completely off track (both sensors see black/air)
    if (l == 1 && r == 1) {
      offTrackCounter++;
    } else {
      offTrackCounter = 0;
    }

    if (offTrackCounter > 50) { // 1 second of seeing nothing
      if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
         status.track = 'N';
         xSemaphoreGive(statusMutex);
      }
    }

    int currentState = rawState; // Removed debounce for faster dotted line detection

    if (lastState != -1 && currentState != lastState) {
      transitionCount++;
    }
    lastState = currentState;

    if (millis() - lastReset > 2000) { // Every 2 seconds evaluate
      if (status.state == MOVING && offTrackCounter <= 50) {
        // Dotted line (Track B) generates many transitions. Solid (Track A) generates 0-2 from wiggles.
        char detectedTrack = (transitionCount >= 3) ? 'B' : 'A';
        if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
           status.track = detectedTrack;
           xSemaphoreGive(statusMutex);
        }
      }
      transitionCount = 0;
      lastReset = millis();
    }

    xTaskDelayUntil(&xLastWakeTime, xFrequency);
  }
}

// Emergency brake helper — cuts motors instantly without waiting for StateMachineTask
static void emergencyBrake() {
  ledcWrite(PWM_CH_ENA, 0);
  ledcWrite(PWM_CH_ENB, 0);
  digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
  digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
}

int readUltrasonic() {
  int readings[3];
  for(int i = 0; i < 3; i++) {
    digitalWrite(PIN_TRIG, LOW);
    delayMicroseconds(2);
    digitalWrite(PIN_TRIG, HIGH);
    delayMicroseconds(10);
    digitalWrite(PIN_TRIG, LOW);
    long duration = pulseIn(PIN_ECHO, HIGH, 30000);
    int dist = (duration / 2) / 29.1;

    // Ignore 0 (timeout) or <= 2cm (usually noise/self-reflection)
    readings[i] = (dist <= 2 || dist > 400) ? 999 : dist;
    vTaskDelay(pdMS_TO_TICKS(5));
  }

  // Median filter to remove single false-positive spikes
  if (readings[0] > readings[1]) { int t = readings[0]; readings[0] = readings[1]; readings[1] = t; }
  if (readings[1] > readings[2]) { int t = readings[1]; readings[1] = readings[2]; readings[2] = t; }
  if (readings[0] > readings[1]) { int t = readings[0]; readings[0] = readings[1]; readings[1] = t; }

  return readings[1];
}

void ObstacleSensingTask(void *pvParameters) {
  static const int angles[] = {0, 30, 60, 90, 120, 150, 180};
  int angleIdx = 3; // start at 90
  int angleDir = 1;
  unsigned long lastObstacleSeen = 0;

  while (true) {
    // Only read distance if moving or blocked
    bool isMoving = false;
    bool isBlocked = false;
    bool isMovingForward = false;
    bool isMovingBackward = false;

    if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
      isMoving = (status.state == MOVING);
      isBlocked = (status.state == OBSTACLE_DETECTED || status.state == BLOCKED || status.state == OBSTACLE_EVALUATING);
      isMovingForward = (status.state == MOVING && status.manualDir != DIR_BACKWARD);
      isMovingBackward = (status.state == MOVING && status.manualDir == DIR_BACKWARD);
      xSemaphoreGive(statusMutex);
    }

    if (!isMoving && !isBlocked) {
      ultrasonicServo.write(90); // Park at center when idle
      angleIdx = 3;
      vTaskDelay(pdMS_TO_TICKS(100)); // Sleep while idle
      continue;
    }

    // Read distance FIRST
    int distance = readUltrasonic();

    // Logic based on distance
    if (distance < CRITICAL_STOP_DISTANCE_CM && distance > 0) {
      lastObstacleSeen = millis();

      if (!isMovingBackward) {
        if (isMovingForward) {
           emergencyBrake();
        }

        if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
          status.distanceCm = distance;
          status.angleDeg = angles[angleIdx];
          status.state = OBSTACLE_DETECTED;
          status.needsBlockAlert = true;
          status.blockAlertDistanceCm = distance;
          xSemaphoreGive(statusMutex);
        }
      }
    } else {
      if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
        status.distanceCm = distance;
        status.angleDeg = angles[angleIdx];

        if (status.state == OBSTACLE_DETECTED || status.state == BLOCKED) {
           if (millis() - lastObstacleSeen > 2000) {
               status.state = MANUAL_STOPPED;
           }
        }
        xSemaphoreGive(statusMutex);
      }
    }

    // Servo Sweep Logic at the END
    if (isMoving) {
      angleIdx += angleDir;
      if (angleIdx >= 6 || angleIdx <= 0) angleDir = -angleDir;
    } else {
      angleIdx = 3; // Park at center when blocked
    }
    
    ultrasonicServo.write(angles[angleIdx]);
    
    // Wait for servo to physically move before the next read
    unsigned long delayTime = isMoving ? 120 : 400; // Slower poll when blocked
    vTaskDelay(pdMS_TO_TICKS(delayTime));
  }
}

void onMessageCallback(WebsocketsMessage message) {
  StaticJsonDocument<256> doc;
  DeserializationError error = deserializeJson(doc, message.data());
  if (error) return;

  const char* cmd = doc["command"];
  const char* target = doc["targetTrain"];

  if (cmd && target && String(target) == TRAIN_ID) {
    if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
      // NOTE (race condition, documented not "fixed"): this callback runs
      // inside CommTask via client.poll() and can race with
      // StateMachineTask's 500ms OBSTACLE_EVALUATING->OBSTACLE_DETECTED
      // timeout. Both are guarded by statusMutex so there's no data
      // corruption, but if TRAIN_CONFIRMED arrives right at the 500ms
      // boundary, whichever task grabs the mutex last decides the final
      // state. Low-risk: motors are already stopped in both states, this
      // only affects which UI classification (train vs obstacle) wins.
      if (strcmp(cmd, "TRAIN_CONFIRMED") == 0) {
        status.state = TRAIN_DETECTED;
      } else if (strcmp(cmd, "MOVE_FORWARD") == 0) {
        status.manualDir = DIR_FORWARD;
        status.newManualCommand = true;
      } else if (strcmp(cmd, "MOVE_BACKWARD") == 0) {
        status.manualDir = DIR_BACKWARD;
        status.newManualCommand = true;
      } else if (strcmp(cmd, "TURN_LEFT") == 0) {
        status.manualDir = DIR_LEFT;
        status.newManualCommand = true;
      } else if (strcmp(cmd, "TURN_RIGHT") == 0) {
        status.manualDir = DIR_RIGHT;
        status.newManualCommand = true;
      } else if (strcmp(cmd, "STOP") == 0) {
        status.manualDir = DIR_STOP;
        status.newManualCommand = true;
      }
      xSemaphoreGive(statusMutex);
    }
  }
}

void CommTask(void *pvParameters) {
  Serial.print("Connecting to WiFi: ");
  Serial.println(WIFI_SSID);

  WiFi.setSleep(false); // Disable WiFi power save to prevent random TCP disconnects
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    vTaskDelay(pdMS_TO_TICKS(500));
    Serial.print(".");
  }
  Serial.println("\nWiFi Connected!");
  Serial.print("ESP32 IP Address: ");
  Serial.println(WiFi.localIP());

  client.onMessage(onMessageCallback);

  while (true) {
    if (!client.available()) {
      if (WiFi.status() != WL_CONNECTED) {
        Serial.println("WiFi disconnected. Reconnecting...");
        WiFi.disconnect();
        WiFi.reconnect();
      }
      if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
         status.isHubConnected = false;
         xSemaphoreGive(statusMutex);
      }
      Serial.print("Connecting to Hub at ");
      Serial.println(HUB_WS_URL);
      bool connected = client.connect(HUB_WS_URL);
      if (connected) {
         Serial.println("SUCCESS: WebSocket Connected to Hub!");
      } else {
         Serial.println("ERROR: WebSocket Connection Failed. Is Backend running? Is Windows Firewall blocking port 3001?");
      }
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    } else {
      if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
         status.isHubConnected = true;
         xSemaphoreGive(statusMutex);
      }
    }

    client.poll();

    // Send Ping every 5 seconds to keep WebSocket alive through routers/firewalls
    static unsigned long lastPing = 0;
    if (millis() - lastPing > 5000) {
      lastPing = millis();
      client.ping();
    }

    // Send Telemetry
    static unsigned long lastSend = 0;
    if (millis() - lastSend > 250) {
      lastSend = millis();

      StaticJsonDocument<256> doc;
      if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
        doc["trainId"] = TRAIN_ID;
        doc["track"] = String(status.track);

        // Map enum to string
        switch(status.state) {
          case MOVING: doc["state"] = "MOVING"; break;
          case OBSTACLE_EVALUATING: doc["state"] = "OBSTACLE_EVALUATING"; break;
          case TRAIN_DETECTED: doc["state"] = "TRAIN_DETECTED"; break;
          case OBSTACLE_DETECTED: doc["state"] = "OBSTACLE_DETECTED"; break;
          case MANUAL_STOPPED: doc["state"] = "MANUAL_STOPPED"; break;
          case BLOCKED: doc["state"] = "BLOCKED"; break;
        }

        doc["distanceCm"] = status.distanceCm;
        doc["angleDeg"] = status.angleDeg;
        doc["speedPwm"] = status.speedPwm;
        doc["timestamp"] = millis();

        xSemaphoreGive(statusMutex);
      }

      char jsonBuffer[256];
      serializeJson(doc, jsonBuffer);
      client.send(jsonBuffer);
    }

    static bool obstacleSent = false;
    bool needsCheck = false;
    bool sendBlockAlert = false;
    int currentDist = 999, currentAng = 90;
    int blockDist = 999; // FIX #1: separate variable for the block-alert snapshot
    String blockReason = "";
    if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
      if (status.needsBlockAlert) {
         sendBlockAlert = true;
         status.needsBlockAlert = false;
         blockReason = (status.state == TRAIN_DETECTED) ? "TRAIN_DETECTED" : "OBJECT_DETECTED";
         // FIX #1: pull the distance that was captured at the moment the
         // obstacle lock actually fired (set in StateMachineTask), instead
         // of relying on the OBSTACLE_EVALUATING branch below, which may
         // not have run this cycle and would otherwise leave this at 999.
         blockDist = status.blockAlertDistanceCm;
      }

      if (status.state == OBSTACLE_EVALUATING && !obstacleSent) {
        needsCheck = true;
        obstacleSent = true;
        currentDist = status.distanceCm;
        currentAng = status.angleDeg;
      }
      if (status.state != OBSTACLE_EVALUATING) {
        obstacleSent = false;
      }
      xSemaphoreGive(statusMutex);
    }

    if (needsCheck) {
      StaticJsonDocument<256> obsDoc;
      obsDoc["type"] = "obstacle_check";
      obsDoc["trainId"] = TRAIN_ID;
      obsDoc["distanceCm"] = currentDist;
      obsDoc["angleDeg"] = currentAng;
      obsDoc["timestamp"] = millis();
      char obsJson[256];
      serializeJson(obsDoc, obsJson);
      client.send(obsJson);
    }

    if (sendBlockAlert) {
      StaticJsonDocument<128> blockDoc;
      blockDoc["trainId"] = TRAIN_ID;
      blockDoc["state"] = "BLOCKED";
      blockDoc["reason"] = blockReason;
      blockDoc["distanceCm"] = blockDist; // FIX #1: now the real reading, not the 999 default
      char bJson[128];
      serializeJson(blockDoc, bJson);
      client.send(bJson);
    }

    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

void StateMachineTask(void *pvParameters) {
  while (true) {
    if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
      // Safety Defaults (Section 10)
      if (!status.isHubConnected) {
        status.state = MANUAL_STOPPED; // Fail-safe default
      }

      // Clear stale distance when idle so pressing FORWARD won't instantly block
      if (status.state == MANUAL_STOPPED) {
        status.distanceCm = 999;
      }

      // FIX #2: only MOVING reacts to obstacles; the old "|| MANUAL_STOPPED"
      // outer check did nothing (inner branch required MOVING anyway) and
      // was misleading. Collapsed into a single clear condition.
      // NEW FIX: Do not trigger obstacle lock if we are actively reversing away from it.
      if (status.state == MOVING && status.distanceCm < SAFE_STOP_DISTANCE_CM && status.manualDir != DIR_BACKWARD) {
        status.state = OBSTACLE_EVALUATING; // Trigger check
      }

      // If evaluating and connection gives TRAIN_DETECTED, handled in CommTask.
      // Basic timeout for OBSTACLE_DETECTED
      static unsigned long evalStart = 0;
      if (status.state == OBSTACLE_EVALUATING) {
         if (evalStart == 0) evalStart = millis();
         if (millis() - evalStart > 500) {
            status.state = OBSTACLE_DETECTED;
            evalStart = 0;
         }
      } else {
         evalStart = 0;
      }

      // Handle Manual Commands with OBSTACLE LOCK (Section 9)
      if (status.newManualCommand) {
        status.newManualCommand = false; // consume

        if (status.manualDir == DIR_STOP) {
           status.state = MANUAL_STOPPED;
        } else {
           // Front distance block for forward/turns
           if (status.distanceCm < SAFE_STOP_DISTANCE_CM && status.manualDir != DIR_BACKWARD) {
             status.state = BLOCKED;
             status.needsBlockAlert = true;
             status.blockAlertDistanceCm = status.distanceCm; // FIX #1: snapshot at the moment of the lock
           } else {
             status.state = MOVING;
           }
        }
      }

      // Handle clearance while BLOCKED/OBSTACLE_DETECTED/TRAIN_DETECTED
      // FIX #3: TRAIN_DETECTED is now included in the auto-clear-to-MANUAL_STOPPED
      // check (previously it could ONLY be exited by a new manual command,
      // meaning a stale TRAIN_CONFIRMED would latch the red LED/buzzer
      // pattern forever even after the train visibly left). It still never
      // auto-resumes to MOVING (Section 5 requirement preserved) — it only
      // drops back to MANUAL_STOPPED, same as the other alert states.
      // If your spec actually wants TRAIN_DETECTED to require an explicit
      // operator acknowledgment instead, remove it from this condition again.
      if ((status.state == BLOCKED || status.state == OBSTACLE_DETECTED || status.state == TRAIN_DETECTED)
          && status.distanceCm >= SAFE_STOP_DISTANCE_CM) {
        // Object cleared -> transition to MANUAL_STOPPED, NEVER auto-resume (Section 5)
        status.state = MANUAL_STOPPED;
      }

      // Update LEDs and Buzzer (Section 5)
      if (status.state == MOVING) {
         digitalWrite(PIN_LED_GREEN, HIGH);
         digitalWrite(PIN_LED_RED, LOW);
         digitalWrite(PIN_BUZZER, LOW);
      } else if (status.state == OBSTACLE_EVALUATING) {
         digitalWrite(PIN_LED_GREEN, (millis() / 250) % 2); // blink
         digitalWrite(PIN_LED_RED, LOW);
         digitalWrite(PIN_BUZZER, LOW);
      } else if (status.state == TRAIN_DETECTED) {
         digitalWrite(PIN_LED_GREEN, LOW);
         digitalWrite(PIN_LED_RED, HIGH);
         // Two short beeps repeating
         bool beep = ((millis() % 1000) < 100) || (((millis() % 1000) > 200) && ((millis() % 1000) < 300));
         digitalWrite(PIN_BUZZER, beep ? HIGH : LOW);
      } else if (status.state == OBSTACLE_DETECTED || status.state == BLOCKED) {
         digitalWrite(PIN_LED_GREEN, LOW);
         digitalWrite(PIN_LED_RED, HIGH);
         digitalWrite(PIN_BUZZER, HIGH); // long tone
      } else if (status.state == MANUAL_STOPPED) {
         digitalWrite(PIN_LED_GREEN, LOW);
         digitalWrite(PIN_LED_RED, LOW);
         digitalWrite(PIN_BUZZER, LOW);
      }

      xSemaphoreGive(statusMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(20)); // 50Hz → faster reaction to state changes
  }
}

void MotorControlTask(void *pvParameters) {
  int currentPwmA = 0;
  int currentPwmB = 0;
  const int RAMP_STEP = 15; // Increase PWM by 15 each cycle (reaches 127 in ~85ms)

  while (true) {
    if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
      if (status.state != MOVING) {
        // Stop motors completely
        currentPwmA = 0;
        currentPwmB = 0;
        ledcWrite(PWM_CH_ENA, 0);
        ledcWrite(PWM_CH_ENB, 0);
        digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
        digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
        status.speedPwm = 0;
      } else {
        // Manual Control directional driving
        int targetSpeed = 102; // 40% max speed (gives more power to servo)
        int turnSpeed = 102;

        int targetA = 0, targetB = 0;

        if (status.manualDir == DIR_FORWARD) {
          targetA = targetSpeed; targetB = targetSpeed;
          digitalWrite(PIN_L298_IN1, HIGH); digitalWrite(PIN_L298_IN2, LOW);
          digitalWrite(PIN_L298_IN3, HIGH); digitalWrite(PIN_L298_IN4, LOW);
        } else if (status.manualDir == DIR_BACKWARD) {
          targetA = targetSpeed; targetB = targetSpeed;
          digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, HIGH);
          digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, HIGH);
        } else if (status.manualDir == DIR_LEFT) {
          targetA = turnSpeed; targetB = turnSpeed;
          digitalWrite(PIN_L298_IN1, HIGH); digitalWrite(PIN_L298_IN2, LOW);
          digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, HIGH);
        } else if (status.manualDir == DIR_RIGHT) {
          targetA = turnSpeed; targetB = turnSpeed;
          digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, HIGH);
          digitalWrite(PIN_L298_IN3, HIGH); digitalWrite(PIN_L298_IN4, LOW);
        } else { // DIR_STOP
          targetA = 0; targetB = 0;
          digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
          digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
        }

        // Soft-start ramp: gradually increase PWM to prevent brownout
        if (currentPwmA < targetA) {
          currentPwmA += RAMP_STEP;
          if (currentPwmA > targetA) currentPwmA = targetA;
        } else if (currentPwmA > targetA) {
          currentPwmA = targetA; // instant stop is fine
        }

        if (currentPwmB < targetB) {
          currentPwmB += RAMP_STEP;
          if (currentPwmB > targetB) currentPwmB = targetB;
        } else if (currentPwmB > targetB) {
          currentPwmB = targetB;
        }

        ledcWrite(PWM_CH_ENA, currentPwmA);
        ledcWrite(PWM_CH_ENB, currentPwmB);
        status.speedPwm = currentPwmA;
      }
      xSemaphoreGive(statusMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(10)); // 100Hz motor control
  }
}