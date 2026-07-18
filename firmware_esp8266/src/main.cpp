#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <Servo.h>

// --- PIN DEFINITIONS (NodeMCU ESP8266) ---
// Using 9 available standard digital pins
#define PIN_IR_LEFT     14 // D5
#define PIN_IR_RIGHT    12 // D6
#define PIN_TRIG        15 // D8 (Must be LOW on boot)
#define PIN_ECHO        16 // D0
#define PIN_SERVO       13 // D7

#define PIN_L298_IN1    5  // D1
#define PIN_L298_IN2    4  // D2
#define PIN_L298_IN3    0  // D3 (Must be HIGH on boot, L298N high impedance is fine)
#define PIN_L298_IN4    2  // D4 (Must be HIGH on boot, L298N high impedance is fine)

// Hacks to add indicators without enough pins:
#define PIN_LED_GREEN   1 // TX
#define PIN_LED_RED_BUZ 3 // RX

// ENA/ENB are removed - use jumper caps on the L298N module!
// We will achieve speed control by applying PWM directly to the IN1-4 pins!

// --- CONSTANTS ---
const char* WIFI_SSID = "VICHARAK 13R";
const char* WIFI_PASSWORD = "12345678";
const char* HUB_WS_URL = "ws://10.122.60.140:3000"; // Update to match backend IP
const String TRAIN_ID = "A";

const int SAFE_STOP_DISTANCE_CM = 30;
const int CRITICAL_STOP_DISTANCE_CM = 20;
const int IR_DEBOUNCE_SAMPLES = 2; // Reduced from 3 to 2 for faster response on ESP8266

// Speed Control (0-255 scale)
const int BASE_SPEED = 127; // 50% speed
const int TURN_SPEED = 127;

// --- STATE ENUMS ---
enum TrainState {
  MOVING,
  OBSTACLE_EVALUATING,
  TRAIN_DETECTED,
  OBSTACLE_DETECTED,
  MANUAL_STOPPED,
  BLOCKED
};

enum ManualDir { DIR_STOP = 0, DIR_FORWARD = 1, DIR_BACKWARD = 2, DIR_LEFT = 3, DIR_RIGHT = 4 };

// --- SHARED STATUS STRUCT ---
struct TrainStatus {
  TrainState state = MANUAL_STOPPED;
  char track = 'A'; // 'A' or 'B'
  int distanceCm = 999;
  int angleDeg = 90;
  int speedPwm = 0;
  bool isHubConnected = false;
  ManualDir manualDir = DIR_STOP;

  bool newManualCommand = false;
  bool needsBlockAlert = false;
  int blockAlertDistanceCm = 999;
};

TrainStatus status;

// --- OBJECTS ---
Servo ultrasonicServo;
using namespace websockets;
WebsocketsClient client;

// --- TIMING VARIABLES ---
unsigned long lastTrackUpdate = 0;
unsigned long lastObstacleUpdate = 0;
unsigned long lastCommUpdate = 0;
unsigned long lastStateUpdate = 0;
unsigned long lastMotorUpdate = 0;
unsigned long lastTelemetry = 0;

// Variables for TrackSensing
int irLastState = -1;
int irTransitionCount = 0;
unsigned long irLastReset = 0;
int irDebounceBuf[IR_DEBOUNCE_SAMPLES] = {0};
int irDebounceIdx = 0;
int irDebounceCount = 0;
int offTrackCounter = 0;

// Function prototypes
void updateTrackSensing();
void updateObstacleSensing();
void updateComm();
void updateStateMachine();
void updateMotorControl();
void onMessageCallback(WebsocketsMessage message);

void setup() {
  // Serial.begin(115200); // DISABLED to use TX/RX pins for LEDs/Buzzer!

  pinMode(PIN_IR_LEFT, INPUT);
  pinMode(PIN_IR_RIGHT, INPUT);
  
  pinMode(PIN_LED_GREEN, OUTPUT);
  pinMode(PIN_LED_RED_BUZ, OUTPUT);

  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  digitalWrite(PIN_TRIG, LOW);

  pinMode(PIN_L298_IN1, OUTPUT);
  pinMode(PIN_L298_IN2, OUTPUT);
  pinMode(PIN_L298_IN3, OUTPUT);
  pinMode(PIN_L298_IN4, OUTPUT);
  
  // ESP8266 analogWrite range default is 1023, let's use 255 to match ESP32
  analogWriteRange(255);

  ultrasonicServo.attach(PIN_SERVO);
  ultrasonicServo.write(90);

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    digitalWrite(PIN_LED_GREEN, HIGH);
    delay(250);
    digitalWrite(PIN_LED_GREEN, LOW);
    delay(250);
  }

  // Solid green once connected for 1 second to confirm
  digitalWrite(PIN_LED_GREEN, HIGH);
  delay(1000);
  digitalWrite(PIN_LED_GREEN, LOW);

  client.onMessage(onMessageCallback);
}

void loop() {
  unsigned long now = millis();

  if (now - lastTrackUpdate >= 10) {
    lastTrackUpdate = now;
    updateTrackSensing();
  }

  // Poll ultrasonic when moving OR when blocked (to know when obstacle is removed)
  // It will NOT poll when MANUAL_STOPPED (idle), saving servo noise.
  bool isMoving = (status.state == MOVING);
  bool isBlocked = (status.state == OBSTACLE_DETECTED || status.state == BLOCKED || status.state == OBSTACLE_EVALUATING);
  if (isMoving || isBlocked) {
    unsigned long obsInterval = isMoving ? 120 : 400; // Poll slower when blocked
    if (now - lastObstacleUpdate >= obsInterval) {
      lastObstacleUpdate = now;
      updateObstacleSensing();
    }
  }

  if (now - lastCommUpdate >= 10) {
    lastCommUpdate = now;
    updateComm();
  }

  if (now - lastStateUpdate >= 20) {
    lastStateUpdate = now;
    updateStateMachine();
  }

  if (now - lastMotorUpdate >= 10) {
    lastMotorUpdate = now;
    updateMotorControl();
  }
}

static void emergencyBrake() {
  digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
  digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
  status.speedPwm = 0;
}

int readUltrasonic() {
  int readings[3];
  for(int i = 0; i < 3; i++) {
    digitalWrite(PIN_TRIG, LOW);
    delayMicroseconds(2);
    digitalWrite(PIN_TRIG, HIGH);
    delayMicroseconds(10);
    digitalWrite(PIN_TRIG, LOW);
    
    // Read pulse (removed noInterrupts as it can trigger ESP8266 WDT malfunctions)
    long duration = pulseIn(PIN_ECHO, HIGH, 30000);
    
    int dist = (duration / 2) / 29.1;

    readings[i] = (dist <= 2 || dist > 400) ? 999 : dist;
    delay(5);
  }

  // Median filter
  if (readings[0] > readings[1]) { int t = readings[0]; readings[0] = readings[1]; readings[1] = t; }
  if (readings[1] > readings[2]) { int t = readings[1]; readings[1] = readings[2]; readings[2] = t; }
  if (readings[0] > readings[1]) { int t = readings[0]; readings[0] = readings[1]; readings[1] = t; }

  return readings[1];
}

void updateTrackSensing() {
  int l = digitalRead(PIN_IR_LEFT) == HIGH ? 1 : 0;
  int r = digitalRead(PIN_IR_RIGHT) == HIGH ? 1 : 0;
  
  // Changed from && to || to make it MUCH more sensitive to thin lines
  // Now if EITHER sensor sees the line, it counts as a crossing.
  int rawState = (l == 1 || r == 1) ? 1 : 0;

  if (l == 1 && r == 1) {
    offTrackCounter++;
  } else {
    offTrackCounter = 0;
  }

  if (offTrackCounter > 50) {
    status.track = 'N';
  }

  int currentState = rawState;

  if (irLastState != -1 && currentState != irLastState) {
    irTransitionCount++;
  }
  irLastState = currentState;

  if (millis() - irLastReset > 2000) {
    if (status.state == MOVING && offTrackCounter <= 50) {
      // Dotted line generates many transitions. Solid line generates very few.
      char detectedTrack = (irTransitionCount >= 3) ? 'B' : 'A';
      status.track = detectedTrack;
    }
    irTransitionCount = 0;
    irLastReset = millis();
  }
}

void updateObstacleSensing() {
  static const int angles[] = {0, 30, 60, 90, 120, 150, 180};
  static int angleIdx = 3; // start at 90
  static int angleDir = 1;
  static unsigned long lastObstacleSeen = 0;

  int currentAngle = angles[angleIdx];
  int distance = readUltrasonic();

  bool isMovingForward = (status.state == MOVING && status.manualDir != DIR_BACKWARD);
  bool isMovingBackward = (status.state == MOVING && status.manualDir == DIR_BACKWARD);

  if (distance < CRITICAL_STOP_DISTANCE_CM && distance > 0) {
    lastObstacleSeen = millis();

    if (!isMovingBackward) {
      if (isMovingForward) {
        emergencyBrake();
      }

      status.distanceCm = distance;
      status.angleDeg = currentAngle;
      status.state = OBSTACLE_DETECTED;
      status.needsBlockAlert = true;
      status.blockAlertDistanceCm = distance;
    }
  } else {
    status.distanceCm = distance;
    status.angleDeg = currentAngle;

    if (status.state == OBSTACLE_DETECTED || status.state == BLOCKED) {
      if (millis() - lastObstacleSeen > 2000) {
        status.state = MANUAL_STOPPED;
      }
    }
  }

  // Only sweep servo when moving, center it when stopped/blocked
  if (status.state == MOVING) {
    angleIdx += angleDir;
    if (angleIdx >= 6 || angleIdx <= 0) angleDir = -angleDir;
  } else {
    angleIdx = 3;
  }
  ultrasonicServo.write(angles[angleIdx]);
}

void onMessageCallback(WebsocketsMessage message) {
  StaticJsonDocument<256> doc;
  DeserializationError error = deserializeJson(doc, message.data());
  if (error) return;

  const char* cmd = doc["command"];
  const char* target = doc["targetTrain"];

  if (cmd && target && String(target) == TRAIN_ID) {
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
  }
}

void updateComm() {
  if (!client.available()) {
    if (WiFi.status() != WL_CONNECTED) {
      WiFi.disconnect();
      WiFi.reconnect();
    }
    status.isHubConnected = false;
    client.connect(HUB_WS_URL);
    return;
  } else {
    status.isHubConnected = true;
  }

  client.poll();

  if (millis() - lastTelemetry > 250) {
    lastTelemetry = millis();

    StaticJsonDocument<256> doc;
    doc["trainId"] = TRAIN_ID;
    doc["track"] = String(status.track);

    switch (status.state) {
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

    char jsonBuffer[256];
    serializeJson(doc, jsonBuffer);
    client.send(jsonBuffer);
  }

  static bool obstacleSent = false;
  if (status.needsBlockAlert) {
    status.needsBlockAlert = false;
    StaticJsonDocument<128> blockDoc;
    blockDoc["trainId"] = TRAIN_ID;
    blockDoc["state"] = "BLOCKED";
    blockDoc["reason"] = (status.state == TRAIN_DETECTED) ? "TRAIN_DETECTED" : "OBJECT_DETECTED";
    blockDoc["distanceCm"] = status.blockAlertDistanceCm;
    char bJson[128];
    serializeJson(blockDoc, bJson);
    client.send(bJson);
  }

  if (status.state == OBSTACLE_EVALUATING && !obstacleSent) {
    obstacleSent = true;
    StaticJsonDocument<256> obsDoc;
    obsDoc["type"] = "obstacle_check";
    obsDoc["trainId"] = TRAIN_ID;
    obsDoc["distanceCm"] = status.distanceCm;
    obsDoc["angleDeg"] = status.angleDeg;
    obsDoc["timestamp"] = millis();
    char obsJson[256];
    serializeJson(obsDoc, obsJson);
    client.send(obsJson);
  }
  
  if (status.state != OBSTACLE_EVALUATING) {
    obstacleSent = false;
  }
}

void updateStateMachine() {
  if (!status.isHubConnected) {
    status.state = MANUAL_STOPPED;
  }

  // Clear stale distance when idle so pressing FORWARD won't instantly block
  if (status.state == MANUAL_STOPPED) {
    status.distanceCm = 999;
  }

  if (status.state == MOVING && status.distanceCm < SAFE_STOP_DISTANCE_CM && status.manualDir != DIR_BACKWARD) {
    status.state = OBSTACLE_EVALUATING;
  }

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

  if (status.newManualCommand) {
    status.newManualCommand = false;

    if (status.manualDir == DIR_STOP) {
      status.state = MANUAL_STOPPED;
    } else {
      if (status.distanceCm < SAFE_STOP_DISTANCE_CM && status.manualDir != DIR_BACKWARD) {
        status.state = BLOCKED;
        status.needsBlockAlert = true;
        status.blockAlertDistanceCm = status.distanceCm;
      } else {
        status.state = MOVING;
      }
    }
  }

  // Natural clearing logic: when obstacle is removed, clear back to MANUAL_STOPPED
  if ((status.state == BLOCKED || status.state == OBSTACLE_DETECTED || status.state == TRAIN_DETECTED)
      && status.distanceCm >= SAFE_STOP_DISTANCE_CM) {
    status.state = MANUAL_STOPPED;
  }

  // --- INDICATORS UPDATE ---
  if (status.state == MOVING) {
    digitalWrite(PIN_LED_GREEN, HIGH);
    digitalWrite(PIN_LED_RED_BUZ, LOW);
  } else if (status.state == OBSTACLE_DETECTED || status.state == BLOCKED || status.state == TRAIN_DETECTED) {
    digitalWrite(PIN_LED_GREEN, LOW);
    digitalWrite(PIN_LED_RED_BUZ, HIGH);
  } else {
    // Idle / Stopped
    digitalWrite(PIN_LED_GREEN, LOW);
    digitalWrite(PIN_LED_RED_BUZ, LOW);
  }
}

void updateMotorControl() {
  if (status.state != MOVING) {
    digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
    digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
    status.speedPwm = 0;
  } else {
    // Restored to digitalWrite (100% speed) to ensure motors have enough torque to move
    if (status.manualDir == DIR_FORWARD) {
      digitalWrite(PIN_L298_IN1, HIGH); digitalWrite(PIN_L298_IN2, LOW);
      digitalWrite(PIN_L298_IN3, HIGH); digitalWrite(PIN_L298_IN4, LOW);
    } else if (status.manualDir == DIR_BACKWARD) {
      digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, HIGH);
      digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, HIGH);
    } else if (status.manualDir == DIR_LEFT) {
      digitalWrite(PIN_L298_IN1, HIGH); digitalWrite(PIN_L298_IN2, LOW);
      digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, HIGH);
    } else if (status.manualDir == DIR_RIGHT) {
      digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, HIGH);
      digitalWrite(PIN_L298_IN3, HIGH); digitalWrite(PIN_L298_IN4, LOW);
    } else {
      digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
      digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
    }
    status.speedPwm = 255;
  }
}
