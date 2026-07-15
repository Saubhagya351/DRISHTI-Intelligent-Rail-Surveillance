#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <ESP32Servo.h>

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
#define PWM_CH_ENA 0
#define PWM_CH_ENB 1

// --- CONSTANTS ---
const char* WIFI_SSID = "VICHARAK 13R";
const char* WIFI_PASSWORD = "12345678";
const char* HUB_WS_URL = "ws://10.122.60.140:3000"; // Update to match backend IP
const String TRAIN_ID = "B";

const int SAFE_STOP_DISTANCE_CM = 25; // 25cm stop threshold
const int CRITICAL_STOP_DISTANCE_CM = 10; // 10cm emergency brake — instant stop, no evaluation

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
  Serial.begin(115200);

  pinMode(PIN_IR_LEFT, INPUT);
  pinMode(PIN_IR_RIGHT, INPUT);

  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);

  pinMode(PIN_L298_IN1, OUTPUT);
  pinMode(PIN_L298_IN2, OUTPUT);
  pinMode(PIN_L298_IN3, OUTPUT);
  pinMode(PIN_L298_IN4, OUTPUT);

  ledcSetup(PWM_CH_ENA, PWM_FREQ, PWM_RES);
  ledcAttachPin(PIN_L298_ENA, PWM_CH_ENA);

  ledcSetup(PWM_CH_ENB, PWM_FREQ, PWM_RES);
  ledcAttachPin(PIN_L298_ENB, PWM_CH_ENB);

  pinMode(PIN_BUZZER, OUTPUT);
  pinMode(PIN_LED_GREEN, OUTPUT);
  pinMode(PIN_LED_RED, OUTPUT);

  // Allow allocation of all timers for ESP32Servo to prevent PWM conflicts
  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  ESP32PWM::allocateTimer(2);
  ESP32PWM::allocateTimer(3);
  
  ultrasonicServo.setPeriodHertz(50); // Standard 50Hz servo frequency
  ultrasonicServo.attach(PIN_SERVO, 500, 2400); // Attach with standard min/max pulse widths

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
  const TickType_t xFrequency = pdMS_TO_TICKS(20); // 50Hz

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
    int rawState = (l == 1 && r == 1) ? 1 : 0;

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

    // FIX: push into debounce ring buffer, only accept a state once it
    // has a clear majority over the last N samples (kills single-sample noise)
    debounceBuf[debounceIdx] = rawState;
    debounceIdx = (debounceIdx + 1) % IR_DEBOUNCE_SAMPLES;
    if (debounceCount < IR_DEBOUNCE_SAMPLES) debounceCount++;

    int sum = 0;
    for (int i = 0; i < debounceCount; i++) sum += debounceBuf[i];
    int currentState = (sum * 2 > debounceCount) ? 1 : 0; // majority vote

    if (lastState != -1 && currentState != lastState) {
      transitionCount++;
    }
    lastState = currentState;

    if (millis() - lastReset > 2000) { // Every 2 seconds evaluate
      if (status.state == MOVING && offTrackCounter <= 50) {
        char detectedTrack = (transitionCount >= 2) ? 'B' : 'A';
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
  digitalWrite(PIN_TRIG, LOW);
  delayMicroseconds(2);
  digitalWrite(PIN_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_TRIG, LOW);
  long duration = pulseIn(PIN_ECHO, HIGH, 30000);
  int distance = (duration / 2) / 29.1;
  return (distance == 0 || distance > 400) ? 999 : distance;
}

void ObstacleSensingTask(void *pvParameters) {
  static const int angles[] = {0, 30, 60, 90, 120, 150, 180};
  int angleIdx = 3; // start at 90
  int angleDir = 1;
  unsigned long lastObstacleSeen = 0;

  while (true) {
    int currentAngle = angles[angleIdx];
    ultrasonicServo.write(currentAngle);
    vTaskDelay(pdMS_TO_TICKS(150)); // Give it time to rotate cleanly to the step

    int distance = readUltrasonic();

    bool isMovingForward = false;
    bool isMovingBackward = false;
    bool isStopped = false;
    if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
      isMovingForward = (status.state == MOVING && status.manualDir != DIR_BACKWARD);
      isMovingBackward = (status.state == MOVING && status.manualDir == DIR_BACKWARD);
      isStopped = (status.state == MANUAL_STOPPED);
      xSemaphoreGive(statusMutex);
    }

    if (distance < CRITICAL_STOP_DISTANCE_CM && distance > 0) {
      lastObstacleSeen = millis();
      
      // Do not block if we are actively reversing away from it
      if (!isMovingBackward) {
        if (isMovingForward) {
           emergencyBrake();
        }
        
        if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
          status.distanceCm = distance;
          status.angleDeg = currentAngle;
          status.state = OBSTACLE_DETECTED;
          status.needsBlockAlert = true;
          status.blockAlertDistanceCm = distance;
          xSemaphoreGive(statusMutex);
        }
      }
    } else {
      if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
        status.distanceCm = distance;
        status.angleDeg = currentAngle;
        
        // Clear obstacle state ONLY if 2 seconds have passed since we last saw ANY obstacle
        if (status.state == OBSTACLE_DETECTED || status.state == BLOCKED) {
           if (millis() - lastObstacleSeen > 2000) {
               status.state = MANUAL_STOPPED;
           }
        }
        xSemaphoreGive(statusMutex);
      }
    }

    if (!isStopped) {
      angleIdx += angleDir;
      if (angleIdx >= 6 || angleIdx <= 0) angleDir = -angleDir;
    } else {
      angleIdx = 3; // Force 90 degrees when fully stopped
    }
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
  while (true) {
    if (xSemaphoreTake(statusMutex, portMAX_DELAY)) {
      if (status.state != MOVING) {
        // Stop motors completely
        ledcWrite(PWM_CH_ENA, 0);
        ledcWrite(PWM_CH_ENB, 0);
        digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
        digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
        status.speedPwm = 0;
      } else {
        // Manual Control directional driving
        int baseSpeed = 255; // Max speed to prevent stalling
        int turnSpeed = 255; // NOTE: identical to baseSpeed today — if turns are
                              // meant to run slower for control, set this separately.

        if (status.manualDir == DIR_FORWARD) {
          ledcWrite(PWM_CH_ENA, baseSpeed);
          ledcWrite(PWM_CH_ENB, baseSpeed);
          digitalWrite(PIN_L298_IN1, HIGH); digitalWrite(PIN_L298_IN2, LOW);
          digitalWrite(PIN_L298_IN3, HIGH); digitalWrite(PIN_L298_IN4, LOW);
        } else if (status.manualDir == DIR_BACKWARD) {
          ledcWrite(PWM_CH_ENA, baseSpeed);
          ledcWrite(PWM_CH_ENB, baseSpeed);
          digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, HIGH); // Left backward
          digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, HIGH); // Right backward
        } else if (status.manualDir == DIR_LEFT) {
          // FIX (reported bug): pressing LEFT was turning the vehicle right.
          // Swapped the IN1-4 pattern with what was previously under
          // DIR_RIGHT. If it's still backwards after this, the mismatch is
          // downstream of here (see notes below) — don't re-swap this block
          // again, fix it at the wiring/labeling layer instead.
          ledcWrite(PWM_CH_ENA, turnSpeed);
          ledcWrite(PWM_CH_ENB, turnSpeed);
          digitalWrite(PIN_L298_IN1, HIGH); digitalWrite(PIN_L298_IN2, LOW); // Left forward
          digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, HIGH); // Right backward
        } else if (status.manualDir == DIR_RIGHT) {
          ledcWrite(PWM_CH_ENA, turnSpeed);
          ledcWrite(PWM_CH_ENB, turnSpeed);
          digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, HIGH); // Left backward
          digitalWrite(PIN_L298_IN3, HIGH); digitalWrite(PIN_L298_IN4, LOW); // Right forward
        } else { // DIR_STOP
          ledcWrite(PWM_CH_ENA, 0);
          ledcWrite(PWM_CH_ENB, 0);
          digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
          digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
        }
        status.speedPwm = baseSpeed;
      }
      xSemaphoreGive(statusMutex);
    }
    vTaskDelay(pdMS_TO_TICKS(10)); // 100Hz motor control for instant response
  }
}