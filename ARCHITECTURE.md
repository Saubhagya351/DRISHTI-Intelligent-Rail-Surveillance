# RailGuard System Architecture

The **RailGuard** project is a real-time IoT system designed to control and monitor automated robotic "trains" (or vehicles), featuring collision detection, telemetry monitoring, and manual overrides. 

The system follows a three-tier architecture: 
1. **Edge/Hardware Layer**: Physical trains running ESP8266 firmware.
2. **Hub/Backend Layer**: A NestJS WebSocket server acting as the central router and logic unit.
3. **Client/Frontend Layer**: A Next.js React application serving as the operator dashboard.

---

## 1. High-Level Architecture Diagram

```mermaid
graph TD
    subgraph Frontend [Operations Dashboard - Next.js]
        UI[Web UI / Canvas Radar]
        WS_Client[WebSocket Client]
        UI <--> WS_Client
    end

    subgraph Backend [Central Hub - NestJS]
        WS_Server[WebSocket Gateway]
        Logic[Collision & Correlation Logic]
        WS_Server <--> Logic
    end

    subgraph Firmware [Train Firmware - ESP8266]
        Sensors[IR & Ultrasonic Sensors]
        Motor[L298N Motor Driver]
        WS_MCU[ArduinoWebsockets Client]
        
        Sensors --> WS_MCU
        WS_MCU --> Motor
    end

    WS_Client <==>|JSON Telemetry & Commands| WS_Server
    WS_MCU <==>|JSON Telemetry & Commands| WS_Server
```

---

## 2. Component Breakdown

### 2.1 Hardware & Sensing Layer (ESP8266 Firmware)
**Location:** `/firmware_esp8266/src/main.cpp`
**Tech Stack:** C++, Arduino framework, `ArduinoWebsockets`, `ArduinoJson`

The firmware acts as the brain on the physical train and manages physical movement and environmental sensing in a continuous non-blocking loop.

*   **Track Sensing (IR Sensors):** Two IR sensors (Left and Right) point at the ground. By debouncing and counting line transitions, the firmware determines if the train is on Track 'A' or Track 'B', or if it has derailed (Track 'N').
*   **Radar & Obstacle Detection (Ultrasonic + Servo):** 
    *   An ultrasonic sensor is mounted on a servo motor sweeping between 0° and 180° in 30° increments.
    *   **Predictive Braking:** If an object is detected within `25cm`, the train pauses and enters an `OBSTACLE_EVALUATING` state. If an object is detected within `10cm` (or if it calculates an impact is imminent based on velocity), it instantly cuts power to the motors (Emergency Brake).
*   **Telemetry Broadcast:** Every 250 milliseconds, the ESP8266 bundles its current state (`MOVING`, `BLOCKED`, `OBSTACLE_DETECTED`, etc.), track position, distance to obstacle, servo angle, and motor speed into a JSON payload and sends it over Wi-Fi to the Backend.

### 2.2 Communication Hub & Logic (NestJS Backend)
**Location:** `/backend/src/train.gateway.ts`
**Tech Stack:** TypeScript, NestJS, `@nestjs/platform-ws` (Raw WebSockets)

The backend acts as the central router and "traffic controller" for the entire system.

*   **WebSocket Connection:** It opens a raw WebSocket server on port 3000. Both the physical trains and the web dashboard connect to this central hub.
*   **Telemetry Routing:** Standard telemetry (speed, angle, distance) sent by a train is instantly broadcasted to all other connected clients (the frontend dashboard), keeping the UI synced in real-time.
*   **Collision Correlation (Head-on Prevention):**
    *   When a train detects an obstacle within 25cm, it sends a specialized `obstacle_check` payload to the backend.
    *   The backend temporarily stores this timestamp. 
    *   If **Train A** and **Train B** both send an `obstacle_check` within a 1-second window, the backend logic deduces they are facing each other.
    *   The backend immediately fires a `TRAIN_CONFIRMED` command back to both trains, forcing them into a locked `TRAIN_DETECTED` alert state to prevent a collision.

### 2.3 Operations Dashboard (Next.js Frontend)
**Location:** `/frontend/src/app/page.tsx`
**Tech Stack:** TypeScript, Next.js (App Router), React, HTML5 Canvas

The frontend provides a rich visual interface for human operators to monitor and control the fleet.

*   **Real-time UI Updates:** It listens to the WebSocket connection. Every time it receives a JSON payload, it updates the React state, rendering visual changes instantly without polling.
*   **Radar Canvas:** It reads the `angleDeg` and `distanceCm` from telemetry and draws it on an HTML5 Canvas. It stores history to create a visual "radar sweep" that plots red dots when obstacles breach the safe zone.
*   **Track Visualization:** It visually maps the train to Track A or Track B on the screen based on the IR sensor telemetry.
*   **Manual Control Pipeline:** 
    *   The operator has access to a digital D-Pad (Forward, Reverse, Left, Right, Stop).
    *   Clicking a button sends a JSON command (e.g., `{"command": "MOVE_FORWARD", "targetTrain": "A"}`) to the Backend.
    *   The Backend forwards this to the ESP8266 Firmware, which receives it, updates its internal `manualDir` state, and activates the L298N motor driver pins to move the physical motors.

---

## 3. Core Data Flow Loop

1. **Sense:** The physical train's servo sweeps, ultrasonic sensor pings, and IR sensors check the ground.
2. **Report:** The train sends its status `{"trainId": "A", "distanceCm": 15, "state": "OBSTACLE_EVALUATING", ...}` to the Backend over WebSockets.
3. **Analyze:** The Backend receives the payload. It checks if another train also reported an obstacle recently. If yes, it triggers a mutual collision alert. If no, it forwards the data untouched.
4. **Display:** The Frontend dashboard receives the data, updates the HTML5 radar to show a blip at 15cm, and logs the state change in the UI.
5. **Command (Optional):** An operator sees the obstacle on the UI and presses the "Reverse" button. The Frontend sends `MOVE_BACKWARD` to the Backend, which forwards it to the train, prompting the firmware to reverse the motors.
