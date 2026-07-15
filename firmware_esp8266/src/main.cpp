#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ArduinoWebsockets.h>
#include <ArduinoJson.h>
#include <Servo.h>

// --- PIN DEFINITIONS (NodeMCU ESP8266) ---
// Using all 9 available standard digital pins
#define PIN_IR_LEFT     14 // D5
#define PIN_IR_RIGHT    12 // D6

#define PIN_TRIG        15 // D8 (must be LOW on boot, TRIG is input on sensor, so fine)
#define PIN_ECHO        16 // D0
#define PIN_SERVO       13 // D7

#define PIN_L298_IN1    5  // D1
#define PIN_L298_IN2    4  // D2
#define PIN_L298_IN3    0  // D3 (must be HIGH on boot, IN3 is high impedance, fine)
#define PIN_L298_IN4    2  // D4 (must be HIGH on boot, IN4 is high impedance, fine)

// ENA/ENB are removed - use jumper caps on the L298N module to force 100% speed!
// Buzzers and LEDs are omitted because the ESP8266 has no more usable pins.

// --- CONSTANTS ---
const char* WIFI_SSID = "VICHARAK 13R";
const char* WIFI_PASSWORD = "12345678";
const char* HUB_WS_URL = "ws://10.122.60.140:3000"; // Update to match backend IP
const String TRAIN_ID = "A";

const int SAFE_STOP_DISTANCE_CM = 25; // 25cm stop threshold
const int CRITICAL_STOP_DISTANCE_CM = 10; // 10cm emergency brake — instant stop

const int IR_DEBOUNCE_SAMPLES = 3;

// --- STATE ENUM ---
enum TrainState {
  MOVING,
  OBSTACLE_EVALUATING,
  TRAIN_DETECTED,
  OBSTACLE_DETECTED,
  MANUAL_STOPPED,
  BLOCKED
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

  bool newManualCommand = false;
  bool needsBlockAlert = false;
  int  blockAlertDistanceCm = 999;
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

// Variables for ObstacleSensing
int obsAngle = 90;
int obsDir = 3;

// Variables for TrackSensing
int irLastState = -1;
int irTransitionCount = 0;
unsigned long irLastReset = 0;
int irDebounceBuf[IR_DEBOUNCE_SAMPLES] = {0};
int irDebounceIdx = 0;
int irDebounceCount = 0;

// Function prototypes
void updateTrackSensing();
void updateObstacleSensing();
void updateComm();
void updateStateMachine();
void updateMotorControl();
void onMessageCallback(WebsocketsMessage message);

void setup() {
  Serial.begin(115200);

  pinMode(PIN_IR_LEFT, INPUT);
  pinMode(PIN_IR_RIGHT, INPUT);

  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  
  // Ensure TRIG is LOW
  digitalWrite(PIN_TRIG, LOW);

  pinMode(PIN_L298_IN1, OUTPUT);
  pinMode(PIN_L298_IN2, OUTPUT);
  pinMode(PIN_L298_IN3, OUTPUT);
  pinMode(PIN_L298_IN4, OUTPUT);

  ultrasonicServo.attach(PIN_SERVO);

  Serial.print("Connecting to WiFi: ");
  Serial.println(WIFI_SSID);

  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi Connected!");
  
  client.onMessage(onMessageCallback);
}

void loop() {
  unsigned long now = millis();

  if (now - lastTrackUpdate >= 20) {
    lastTrackUpdate = now;
    updateTrackSensing();
  }

  // Obstacle sensing timing is dynamic depending on whether we are moving or idle
  bool isMoving = (status.state == MOVING);
  bool isBlocked = (status.state == OBSTACLE_DETECTED || status.state == BLOCKED);

  if (isMoving || isBlocked) {
    unsigned long obsInterval = isMoving ? 120 : 400;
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

// Emergency brake helper
static void emergencyBrake() {
  digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
  digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
  status.speedPwm = 0;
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

void updateTrackSensing() {
  static int offTrackCounter = 0;
  // Use digitalRead since ESP8266 only has one Analog pin
  int l = digitalRead(PIN_IR_LEFT) == HIGH ? 1 : 0;
  int r = digitalRead(PIN_IR_RIGHT) == HIGH ? 1 : 0;
  int rawState = (l == 1 && r == 1) ? 1 : 0;

  if (l == 1 && r == 1) {
    offTrackCounter++;
  } else {
    offTrackCounter = 0;
  }

  if (offTrackCounter > 50) {
    status.track = 'N';
  }

  irDebounceBuf[irDebounceIdx] = rawState;
  irDebounceIdx = (irDebounceIdx + 1) % IR_DEBOUNCE_SAMPLES;
  if (irDebounceCount < IR_DEBOUNCE_SAMPLES) irDebounceCount++;

  int sum = 0;
  for (int i = 0; i < irDebounceCount; i++) sum += irDebounceBuf[i];
  int currentState = (sum * 2 > irDebounceCount) ? 1 : 0;

  if (irLastState != -1 && currentState != irLastState) {
    irTransitionCount++;
  }
  irLastState = currentState;

  if (millis() - irLastReset > 2000) {
    if (status.state == MOVING && offTrackCounter <= 50) {
      char detectedTrack = (irTransitionCount >= 2) ? 'B' : 'A';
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

  unsigned long nowTime = millis();
  static int lastDist = 999;
  static unsigned long lastTime = 0;
  
  bool isMovingForward = (status.state == MOVING && status.manualDir != DIR_BACKWARD);
  bool isMovingBackward = (status.state == MOVING && status.manualDir == DIR_BACKWARD);
  bool isStopped = (status.state == MANUAL_STOPPED);

  bool emergency = false;
  if (distance < CRITICAL_STOP_DISTANCE_CM && distance > 0) {
    emergency = true;
  } else if (lastTime > 0 && distance < 400 && lastDist < 400) {
    float dt = (nowTime - lastTime) / 1000.0;
    float velocity = (lastDist - distance) / dt; // cm/s
    if (velocity > 0 && (distance / velocity) < 1.2) {
      emergency = true; // Predictive Braking (TTC < 1.2s)
    }
  }
  lastDist = distance;
  lastTime = nowTime;

  if (emergency) {
    lastObstacleSeen = millis();
    
    if (!isMovingBackward) {
      if (isMovingForward) emergencyBrake();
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

  if (!isStopped) {
    angleIdx += angleDir;
    if (angleIdx >= 6 || angleIdx <= 0) angleDir = -angleDir;
  } else {
    angleIdx = 3; // Force 90 degrees when fully stopped
  }

  // Write the new angle for the NEXT cycle to give the servo 120ms to physically move and settle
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

  if ((status.state == BLOCKED || status.state == OBSTACLE_DETECTED || status.state == TRAIN_DETECTED)
      && status.distanceCm >= SAFE_STOP_DISTANCE_CM) {
    status.state = MANUAL_STOPPED;
  }
}

void updateMotorControl() {
  if (status.state != MOVING) {
    digitalWrite(PIN_L298_IN1, LOW); digitalWrite(PIN_L298_IN2, LOW);
    digitalWrite(PIN_L298_IN3, LOW); digitalWrite(PIN_L298_IN4, LOW);
    status.speedPwm = 0;
  } else {
    // ENA/ENB are hardware bypassed with jumpers (100% duty cycle)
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
    status.speedPwm = 255; // Always full speed due to jumpers
  }
}
