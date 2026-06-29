/*
 * AI Smart Traffic De-Congestion System — Phase 1  v4.0
 * ─────────────────────────────────────────────────────
 * Changes over v3.0:
 *   • Stepper replaced with dual SG90 servo arrangement
 *       Base servo (S1) on GPIO13 — 0–180° sweep (covers L1/L2/L3 angles)
 *       Arm  servo (S2) on GPIO2  — 0–180° sweep (offset to reach L4)
 *       Pointer always knows its position; auto-homes on boot/reset.
 *   • Servo movement occurs DURING yellow cooldown (not after green starts).
 *   • On boot/reset: servos home to L1 position first, then move to first lane.
 *   • Servo angle visualization in dashboard fully corrected — needle angle
 *     tracks the REAL combined pointer heading (0=L1,90=L2,180=L3,270=L4),
 *     broadcast via stepperAngle field (unchanged field name, new meaning).
 *   • Yellow → Green: direct transition, no all-red flash.
 *     doTransition() ends with toLane going GREEN immediately after
 *     both LEDs clear RED — no extra allRed() between.
 *   • Load formula updated:
 *       Load = Cars×4 + Riksha×3 + Bikes×2
 *       Green = 10 + (Load/Total)×40 s   (range 10–50 s)
 *       Emergency = Green + 3 s
 *   • Mid-session emergency (Mode 2): only ONE allowed at a time.
 *     If a flag is already set (or lane is already being served),
 *     subsequent mid-session clicks are IGNORED.
 *     Flag is hard-cleared at end of that lane — no loop possible.
 *   • Multi-emergency Mode 1 (pre-session):
 *       - All flagged lanes go GREEN simultaneously.
 *       - Servo points to the lane with the highest load value (longest run).
 *       - LCD shows timer of the HIGHEST-LOAD lane (ET tag, row 0).
 *       - Row 1 shows "ET!" for the other active lane.
 *       - Once all emergencies finish, cycle continues normally.
 *   • Buzzer and LCD structure unchanged from v3.0.
 *
 * Wiring:
 *   LCD I2C  : SDA=GPIO21, SCL=GPIO22
 *   Servo S1 : Signal=GPIO13  (base — ULN2003 no longer needed)
 *   Servo S2 : Signal=GPIO2   (arm)
 *   Lane1 LEDs: R=GPIO32,  Y=GPIO33,  G=GPIO25
 *   Lane2 LEDs: R=GPIO26,  Y=GPIO4,   G=GPIO16
 *   Lane3 LEDs: R=GPIO17,  Y=GPIO5,   G=GPIO18
 *   Lane4 LEDs: R=GPIO19,  Y=GPIO23,  G=GPIO15
 *   Buzzer (active): + → GPIO12,  − → GND
 *
 * SG90 angle mapping (Clockwise):
 *   Lane 1 (0° heading)   → S1=0°,  S2=0°   (Home)
 *   Lane 2 (90° heading)  → S1=0°,  S2=90°
 *   Lane 3 (180° heading) → S1=0°,  S2=180°
 *   Lane 4 (270° heading) → S1=90°, S2=180°
 *   Combined heading broadcast as stepperAngle (0/90/180/270).
 */

#include "dashboard.h"
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ArduinoJson.h>
#include <AsyncTCP.h>
#include <ESP32Servo.h>
#include <ESPAsyncWebServer.h>
#include <LiquidCrystal_I2C.h>
#include <WiFi.h>
#include <Wire.h>

// ─────────────────────────────────────────
//  0.96" SSD1306 OLED Config
// ─────────────────────────────────────────
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define SCREEN_ADDRESS 0x3C
Adafruit_SSD1306 oled(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// ─────────────────────────────────────────
//  Queue struct — MUST be before any usage
// ─────────────────────────────────────────
struct Queue {
  int lane[8];
  int greenSec[8];
  bool isEmergency[8];
  int count;
};

// ─────────────────────────────────────────
//  WiFi Credentials
// ─────────────────────────────────────────
const char* ssid = "YOUR_WIFI_NAME";
const char* password = "YOUR_WIFI_PASSWORD";
// ─────────────────────────────────────────
//  LCD  (try 0x3F if nothing shows)
// ─────────────────────────────────────────
LiquidCrystal_I2C lcd(0x27, 16, 2);

char lcdCache[2][17];

// ─────────────────────────────────────────
//  Traffic state
// ─────────────────────────────────────────
struct LaneData {
  int cars = 0, riksha = 0, bikes = 0;
  int load = 0, greenTime = 0;
  float congestion = 0.0f;
};

LaneData lanes[4];
int activeLane = -1;
int nextLane = -1;
int countdown = 0;
bool sessionActive = false;
bool cycleComplete = false;
String phaseLabel = "IDLE";

TaskHandle_t trafficTaskHandle = NULL;
void updateOled();

// ambulanceFlag[i]: set by web handler (Core 0), cleared by serviceLane (Core
// 1) Mode 2 (mid-session): only ONE flag may be active at a time.
volatile bool ambulanceFlag[4] = {false, false, false, false};
bool ambulancePreSet[4] = {false, false, false, false};
bool emergencyActive = false;
bool midSessionEmergActive = false; // blocks a second mid-session request

// Interrupted lane tracking
int interruptedLane = -1;
int interruptedRemain = 0;

// Dual-yellow broadcast
int dualYellowLane = -1;

// Multi-emergency broadcast (Mode 1 only)
bool multiEmergActive = false;
int multiEmergLanes[4];
int multiEmergCount = 0;

void lcdWriteCell(int row, int col, const char *text, int padTo) {
  char buf[17] = {0};
  int len = strlen(text);
  for (int i = 0; i < padTo; i++)
    buf[i] = (i < len) ? text[i] : ' ';
  buf[padTo] = 0;
  bool changed = false;
  for (int i = 0; i < padTo; i++) {
    if (lcdCache[row][col + i] != buf[i]) {
      changed = true;
      break;
    }
  }
  if (!changed)
    return;
  lcd.setCursor(col, row);
  lcd.print(buf);
  for (int i = 0; i < padTo; i++)
    lcdCache[row][col + i] = buf[i];
}

void lcdCacheInit() {
  memset(lcdCache, ' ', sizeof(lcdCache));
  for (int r = 0; r < 2; r++)
    lcdCache[r][16] = 0;
}

void lcdFull(const char *r0, const char *r1) {
  lcd.clear();
  lcdCacheInit();
  lcd.setCursor(0, 0);
  lcd.print(r0);
  lcd.setCursor(0, 1);
  lcd.print(r1);
  strncpy(lcdCache[0], r0, 16);
  strncpy(lcdCache[1], r1, 16);
  updateOled();
}

// ─────────────────────────────────────────
//  LCD live update — exact format spec:
//
//  SINGLE lane (green / yellow / emergency):
//    Row 0:  "L1:xx L2:xx TTnn"   (TT = GT/YT/ET, nn = 2-digit timer)
//    Row 1:  "L3:xx L4:xx Ln   "  (n = 1-digit lane, rest spaces)
//
//  MULTIPLE emergency (Mode 1):
//    Row 0:  "L1:xx L2:xx ETnn"   (nn = timer of highest-load lane)
//    Row 1:  "L3:xx L4:xx ET! "   (other lane shown with ET! marker)
// ─────────────────────────────────────────
void lcdUpdateSingle(const char *tag2, int timer, int laneDisp, int l1, int l2,
                     int l3, int l4) {
  char tmp[8];
  snprintf(tmp, sizeof(tmp), "%2d", l1);
  lcdWriteCell(0, 3, tmp, 2);
  snprintf(tmp, sizeof(tmp), "%2d", l2);
  lcdWriteCell(0, 9, tmp, 2);
  lcdWriteCell(0, 12, tag2, 2);
  snprintf(tmp, sizeof(tmp), "%02d", timer);
  lcdWriteCell(0, 14, tmp, 2);

  snprintf(tmp, sizeof(tmp), "%2d", l3);
  lcdWriteCell(1, 3, tmp, 2);
  snprintf(tmp, sizeof(tmp), "%2d", l4);
  lcdWriteCell(1, 9, tmp, 2);
  lcdWriteCell(1, 12, "L", 1);
  snprintf(tmp, sizeof(tmp), "%d", laneDisp);
  lcdWriteCell(1, 13, tmp, 1);
  lcdWriteCell(1, 14, "  ", 2);
  updateOled();
}

// Multi-emergency LCD: shows primary (highest load) lane timer on row 0
// and ET! on row 1 for the secondary lane.
void lcdUpdateMultiEmerg(int l1, int l2, int l3, int l4, int primaryTimer,
                         int primaryLane) {
  // Row 0: "L1:xx L2:xx ETnn"
  char tmp[8];
  snprintf(tmp, sizeof(tmp), "%2d", l1);
  lcdWriteCell(0, 3, tmp, 2);
  snprintf(tmp, sizeof(tmp), "%2d", l2);
  lcdWriteCell(0, 9, tmp, 2);
  lcdWriteCell(0, 12, "ET", 2);
  snprintf(tmp, sizeof(tmp), "%02d", primaryTimer);
  lcdWriteCell(0, 14, tmp, 2);

  // Row 1: "L3:xx L4:xx ET! "
  snprintf(tmp, sizeof(tmp), "%2d", l3);
  lcdWriteCell(1, 3, tmp, 2);
  snprintf(tmp, sizeof(tmp), "%2d", l4);
  lcdWriteCell(1, 9, tmp, 2);
  lcdWriteCell(1, 12, "ET", 2);
  lcdWriteCell(1, 14, "! ", 2);
  (void)primaryLane; // lane info visible via load values
  updateOled();
}

void lcdWriteStaticLabels() {
  lcd.setCursor(0, 0);
  lcd.print("L1:   L2:   ");
  lcd.setCursor(0, 1);
  lcd.print("L3:   L4:   ");
  const char *r0s = "L1:   L2:   ";
  const char *r1s = "L3:   L4:   ";
  for (int i = 0; i < 12; i++) {
    lcdCache[0][i] = r0s[i];
    lcdCache[1][i] = r1s[i];
  }
}

// ─────────────────────────────────────────
//  Dual SG90 Servo — replaces 28BYJ-48 stepper
//  corrected clockwise angles
// ─────────────────────────────────────────
#define SERVO1_PIN 13
#define SERVO2_PIN 2

Servo servo1;
Servo servo2;

int stepperPos = 0; // logical heading: 0/90/180/270

// Simplified clockwise physical servo mappings:
// L1 (0° heading)   → S1=0,  S2=0
// L2 (90° heading)  → S1=0,  S2=90
// L3 (180° heading) → S1=0,  S2=180
// L4 (270° heading) → S1=90, S2=180
const int SERVO_S1[4] = {180, 180, 180, 90};
const int SERVO_S2[4] = {180, 90, 0, 0};
const int HEADINGS[4] = {0, 90, 180, 270};

// Software-tracked current positions — avoids relying on servo.read()
// which returns unreliable values on ESP32Servo before first write.
// Initialised to Lane 1 home (0°, 0°) and kept in sync on every write.
int s1_pos = 180;
int s2_pos = 180;

void servoMoveTo(int targetLane) {
  if (targetLane < 0 || targetLane > 3)
    return;

  int s1_current = s1_pos; // use software-tracked position (not servo.read())
  int s2_current = s2_pos;

  int s1_target = SERVO_S1[targetLane];
  int s2_target = SERVO_S2[targetLane];

  int steps = max(abs(s1_target - s1_current), abs(s2_target - s2_current));

  if (steps == 0) {
    stepperPos = HEADINGS[targetLane];
    return;
  }

  // Smooth concurrent stepping with 15ms step delay to support display
  // attachment
  for (int i = 1; i <= steps; i++) {
    float t = (float)i / steps;
    int s1 = s1_current + (int)((s1_target - s1_current) * t);
    int s2 = s2_current + (int)((s2_target - s2_current) * t);

    servo1.write(s1);
    servo2.write(s2);
    delay(15);
  }

  servo1.write(s1_target);
  servo2.write(s2_target);
  s1_pos = s1_target; // keep software tracker in sync
  s2_pos = s2_target;
  delay(150); // settling time

  stepperPos = HEADINGS[targetLane];
}

void servoHome() {
  // Smoothly return to Lane 1
  servoMoveTo(0);
  s1_pos = 180;
  s2_pos = 180;
  stepperPos = 0;
}

// ─────────────────────────────────────────
//  OLED Display Update
// ─────────────────────────────────────────
void updateOled() {
  oled.clearDisplay();

  // Sleek premium rounded border
  oled.drawRoundRect(0, 0, 128, 64, 4, SSD1306_WHITE);

  // Header separator line
  oled.drawFastHLine(8, 18, 112, SSD1306_WHITE);

  if (sessionActive && activeLane >= 0) {
    char modeChar = 'G'; // Capitalized 'G' for green time
    if (phaseLabel == "YELLOW") {
      modeChar = 'Y';
    } else if (emergencyActive) {
      modeChar = 'E';
    }

    // Active state title
    char laneStr[20];
    if (emergencyActive) {
      snprintf(laneStr, sizeof(laneStr), "EMERGENCY L%d", activeLane + 1);
    } else {
      snprintf(laneStr, sizeof(laneStr), "LANE %d ACTIVE", activeLane + 1);
    }

    int len = strlen(laneStr);
    int startX = (128 - (len * 6)) / 2;
    oled.setTextSize(1);
    oled.setTextColor(SSD1306_WHITE);
    oled.setCursor(startX, 8);
    oled.print(laneStr);

    // Large centered timer display (Size 4)
    char timerStr[8];
    snprintf(timerStr, sizeof(timerStr), "%c:%02d", modeChar, countdown);
    oled.setTextSize(4);
    oled.setCursor(16, 24);
    oled.print(timerStr);
  } else {
    // System header title
    const char *titleStr = "AI TRAFFIC SYS";
    oled.setTextSize(1);
    oled.setTextColor(SSD1306_WHITE);
    oled.setCursor(22, 8);
    oled.print(titleStr);

    // Main status text (Size 2)
    const char *statusStr = "READY";
    if (phaseLabel == "IDLE") {
      statusStr = "IDLE";
    } else if (phaseLabel == "MOVING") {
      statusStr = "MOVING";
    } else if (cycleComplete) {
      statusStr = "COMPLETE";
    }

    int len = strlen(statusStr);
    int startX = (128 - (len * 12)) / 2;
    oled.setTextSize(2);
    oled.setCursor(startX, 30);
    oled.print(statusStr);
  }

  oled.display();
}

// ─────────────────────────────────────────
//  Buzzer — GPIO12
// ─────────────────────────────────────────
#define BUZZER_PIN 12

void buzzerBeep(int count, int onMs, int offMs) {
  for (int i = 0; i < count; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(onMs);
    digitalWrite(BUZZER_PIN, LOW);
    if (i < count - 1)
      delay(offMs);
  }
}

// ─────────────────────────────────────────
//  LED GPIO [lane][R=0,Y=1,G=2]
// ─────────────────────────────────────────
const int LED[4][3] = {{32, 33, 25}, {26, 4, 16}, {17, 5, 18}, {19, 23, 15}};
#define R_IDX 0
#define Y_IDX 1
#define G_IDX 2

// ─────────────────────────────────────────
//  LED helpers
// ─────────────────────────────────────────
void setLane(int lane, int color) {
  for (int c = 0; c < 3; c++)
    digitalWrite(LED[lane][c], c == color ? HIGH : LOW);
}
void allRed() {
  for (int l = 0; l < 4; l++)
    setLane(l, R_IDX);
}

// ─────────────────────────────────────────
//  SSE / Web broadcast
// ─────────────────────────────────────────
AsyncWebServer server(80);
AsyncEventSource events("/events");

void broadcastState() {
  StaticJsonDocument<768> doc;
  doc["activeLane"] = activeLane;
  doc["nextLane"] = nextLane;
  doc["dualYellowLane"] = dualYellowLane;
  doc["countdown"] = countdown;
  doc["phase"] = phaseLabel;
  doc["cycleComplete"] = cycleComplete;
  doc["stepperAngle"] = stepperPos; // 0/90/180/270 logical heading
  doc["sessionActive"] = sessionActive;
  doc["emergencyActive"] = emergencyActive;
  doc["multiEmerg"] = multiEmergActive;
  doc["interruptedLane"] = interruptedLane;
  doc["interruptedRemain"] = interruptedRemain;

  JsonArray meArr = doc.createNestedArray("multiEmergLanes");
  for (int i = 0; i < multiEmergCount; i++)
    meArr.add(multiEmergLanes[i]);

  JsonArray ambArr = doc.createNestedArray("ambulance");
  for (int i = 0; i < 4; i++)
    ambArr.add(ambulanceFlag[i] || ambulancePreSet[i]);

  JsonArray arr = doc.createNestedArray("lanes");
  for (int i = 0; i < 4; i++) {
    JsonObject o = arr.createNestedObject();
    o["load"] = lanes[i].load;
    o["greenTime"] = lanes[i].greenTime;
    o["congestion"] = lanes[i].congestion;
  }
  String out;
  serializeJson(doc, out);
  events.send(out.c_str(), "state", millis());
}

// ─────────────────────────────────────────
//  Calculate green times & loads  (v4.0 formula)
//  Load  = Cars×4 + Riksha×3 + Bikes×2
//  Green = 10 + (Load/Total)×40  (range 10–50 s)
// ─────────────────────────────────────────
void calculateAll() {
  int total = 0;
  for (int i = 0; i < 4; i++) {
    lanes[i].load =
        lanes[i].cars * 4 + lanes[i].riksha * 3 + lanes[i].bikes * 2;
    total += lanes[i].load;
  }
  for (int i = 0; i < 4; i++) {
    if (total > 0) {
      lanes[i].greenTime = 10 + (int)((float)lanes[i].load / total * 25);
      lanes[i].congestion = (float)lanes[i].load / total * 100.0f;
    } else {
      lanes[i].greenTime = 10;
      lanes[i].congestion = 25.0f;
    }
  }
}

// ─────────────────────────────────────────
//  Transition: from→to
//  Both lanes go YELLOW simultaneously.
//  Servo moves DURING the yellow window.
//  After yellow ends: both go RED, then toLane immediately GREEN.
//  No all-red flash between yellow and green.
// ─────────────────────────────────────────
void doTransition(int fromLane, int toLane) {
  dualYellowLane = toLane;
  phaseLabel = "YELLOW";

  // Both yellow simultaneously
  setLane(fromLane, Y_IDX);
  setLane(toLane, Y_IDX);

  // Broadcast so dashboard shows yellow on both
  broadcastState();

  // Start servo move in the background using a non-blocking approach.
  // We kick off the servo motion here (it takes ~400-600ms for 90°)
  // and interleave the 2-second LCD/broadcast ticks around it.
  // Strategy: first 1s = servo moves, second 1s = delay.
  phaseLabel = "MOVING";
  broadcastState();
  servoMoveTo(toLane); // ~400–600 ms

  // Pad remaining time to complete the 2-second yellow window
  // The servo move typically takes < 1s, so we still do an LCD update tick.
  phaseLabel = "YELLOW";
  countdown = 1;
  lcdUpdateSingle("YT", 1, fromLane + 1, lanes[0].load, lanes[1].load,
                  lanes[2].load, lanes[3].load);
  broadcastState();
  delay(700); // total yellow ≈ servo_time + 700ms ≈ 1.3-1.6s

  // Both RED simultaneously — then immediately toLane GREEN (no flash pause)
  setLane(fromLane, R_IDX);
  setLane(toLane, R_IDX);
  dualYellowLane = -1;
  // Minimal settling — not enough for a visible all-red flash
  delayMicroseconds(500);
  // toLane will be set GREEN by serviceLane() immediately after return
}

// ─────────────────────────────────────────
//  Yellow-clear for multi-emergency lead-in
// ─────────────────────────────────────────
void doYellowClearAll(int fromLane) {
  phaseLabel = "YELLOW";
  setLane(fromLane, Y_IDX);
  for (int t = 2; t > 0; t--) {
    countdown = t;
    lcdUpdateSingle("YT", t, fromLane + 1, lanes[0].load, lanes[1].load,
                    lanes[2].load, lanes[3].load);
    broadcastState();
    delay(1000);
  }
  setLane(fromLane, R_IDX);
  dualYellowLane = -1;
  delay(200);
}

// ─────────────────────────────────────────
//  Service one lane (GREEN countdown)
//  Returns false if interrupted by a NEW mid-session ambulance.
//  Mode 2 guard: only one mid-session emergency allowed.
// ─────────────────────────────────────────
bool serviceLane(int lane, int greenSec, bool isEmergency) {
  activeLane = lane;
  emergencyActive = isEmergency;
  phaseLabel = "GREEN";
  setLane(lane, G_IDX);
  countdown = greenSec;
  broadcastState();
  lcdWriteStaticLabels();

  for (int t = greenSec; t > 0; t--) {
    countdown = t;
    const char *tag = isEmergency ? "ET" : "GT";
    lcdUpdateSingle(tag, t, lane + 1, lanes[0].load, lanes[1].load,
                    lanes[2].load, lanes[3].load);
    broadcastState();

    if (isEmergency) {
      buzzerBeep(2, 80, 80);
      delay(640);
    } else {
      delay(1000);
    }

    // Check for a NEW mid-session ambulance on a DIFFERENT lane
    // (Mode 2: only if no other mid-session emergency is already active)
    for (int a = 0; a < 4; a++) {
      if (ambulanceFlag[a] && a != lane) {
        // Save interrupted state
        interruptedLane = lane;
        interruptedRemain = t - 1;
        setLane(lane, Y_IDX);
        phaseLabel = "YELLOW";
        broadcastState();
        delay(400);
        setLane(lane, R_IDX);
        // Clear emergency flag for the interrupted lane (it will resume)
        emergencyActive = false;
        return false;
      }
    }
  }

  // Lane fully served — clear its flags
  ambulanceFlag[lane] = false;
  ambulancePreSet[lane] = false;
  emergencyActive = false;
  midSessionEmergActive = false; // allow next mid-session emergency
  return true;
}

// ─────────────────────────────────────────
//  Multi-emergency service (Mode 1 — pre-session only)
//  All emergency lanes → GREEN simultaneously.
//  Servo points to the lane with the HIGHEST load.
//  LCD shows timer of highest-load lane (row 0 ET+timer).
//  Row 1 shows "ET!" for the secondary lane(s).
//  Returns the lane that ran longest.
// ─────────────────────────────────────────
int serviceMultiEmergency(int emrgLanes[], int count) {
  multiEmergActive = true;
  multiEmergCount = count;
  for (int i = 0; i < count; i++)
    multiEmergLanes[i] = emrgLanes[i];

  // Find highest-load lane among emergencies — servo points there
  int primaryIdx = 0;
  for (int i = 1; i < count; i++) {
    if (lanes[emrgLanes[i]].load > lanes[emrgLanes[primaryIdx]].load)
      primaryIdx = i;
  }
  int primaryLane = emrgLanes[primaryIdx];

  // Build timers
  int timers[4];
  for (int i = 0; i < count; i++)
    timers[i] = lanes[emrgLanes[i]].greenTime + 3;

  // Move servo to highest-load lane
  servoMoveTo(primaryLane);

  // All → GREEN
  for (int i = 0; i < count; i++)
    setLane(emrgLanes[i], G_IDX);

  phaseLabel = "GREEN";
  emergencyActive = true;
  activeLane = primaryLane;
  broadcastState();
  lcdWriteStaticLabels();

  // Max timer
  int maxT = 0;
  for (int i = 0; i < count; i++)
    if (timers[i] > maxT)
      maxT = timers[i];

  int lastLane = primaryLane;
  int lastTime = timers[primaryIdx];

  for (int t = 1; t <= maxT; t++) {
    // Compute remaining time for primary (highest-load) lane
    int primaryRemaining = timers[primaryIdx] - t + 1;
    if (primaryRemaining < 0)
      primaryRemaining = 0;

    lcdUpdateMultiEmerg(lanes[0].load, lanes[1].load, lanes[2].load,
                        lanes[3].load, primaryRemaining, primaryLane);
    broadcastState();

    buzzerBeep(2, 80, 80);
    delay(640);

    // Turn off lanes whose time has expired
    for (int i = 0; i < count; i++) {
      if (timers[i] == t) {
        setLane(emrgLanes[i], R_IDX);
        ambulanceFlag[emrgLanes[i]] = false;
        ambulancePreSet[emrgLanes[i]] = false;
      }
    }

    // Track the lane with the longest timer
    for (int i = 0; i < count; i++) {
      if (timers[i] > lastTime) {
        lastTime = timers[i];
        lastLane = emrgLanes[i];
      }
    }
  }

  multiEmergActive = false;
  multiEmergCount = 0;
  emergencyActive = false;
  return lastLane;
}

// ─────────────────────────────────────────
//  Build service queue
// ─────────────────────────────────────────
Queue buildQueue(int startFrom, bool skipLanes[4]) {
  Queue q;
  q.count = 0;

  // Emergency lanes first (cyclic from startFrom)
  for (int offset = 0; offset < 4; offset++) {
    int lane = (startFrom + offset) % 4;
    if (skipLanes[lane])
      continue;
    if (ambulanceFlag[lane] || ambulancePreSet[lane]) {
      q.lane[q.count] = lane;
      q.greenSec[q.count] = lanes[lane].greenTime + 3;
      q.isEmergency[q.count] = true;
      q.count++;
    }
  }
  // Normal lanes after
  for (int offset = 0; offset < 4; offset++) {
    int lane = (startFrom + offset) % 4;
    if (skipLanes[lane])
      continue;
    if (!ambulanceFlag[lane] && !ambulancePreSet[lane]) {
      q.lane[q.count] = lane;
      q.greenSec[q.count] = lanes[lane].greenTime;
      q.isEmergency[q.count] = false;
      q.count++;
    }
  }
  return q;
}

// ─────────────────────────────────────────
//  Main traffic cycle task (Core 1)
// ─────────────────────────────────────────
void trafficCycleTask(void *param) {

  bool served[4] = {false, false, false, false};
  int currentLane = -1;

  bool noSkip[4] = {false, false, false, false};
  Queue q = buildQueue(0, noSkip);
  int qi = 0;

  while (qi < q.count) {
    int lane = q.lane[qi];
    int greenSec = q.greenSec[qi];
    bool isEmrg = q.isEmergency[qi];

    // ── Check for multiple simultaneous ambulances (Mode 1 pre-set only) ──
    // Count pre-session flags only (ambulancePreSet), not mid-session flags
    // since Mode 2 is limited to one.
    int emrgPending[4];
    int numEmrg = 0;
    for (int i = 0; i < 4; i++) {
      if ((ambulanceFlag[i] || ambulancePreSet[i]) && !served[i])
        emrgPending[numEmrg++] = i;
    }

    if (numEmrg >= 2) {
      // ── MULTI-EMERGENCY PATH (Mode 1) ────────────────────────────
      if (currentLane >= 0) {
        doYellowClearAll(currentLane);
      }
      allRed();

      int lastLane = serviceMultiEmergency(emrgPending, numEmrg);

      for (int i = 0; i < numEmrg; i++)
        served[emrgPending[i]] = true;
      currentLane = lastLane;

      bool doneFlags[4];
      for (int i = 0; i < 4; i++)
        doneFlags[i] = served[i];
      q = buildQueue((lastLane + 1) % 4, doneFlags);
      qi = 0;

      // Restore interrupted lane if any
      if (interruptedRemain > 0 && interruptedLane >= 0 &&
          !served[interruptedLane]) {
        Queue nq2;
        nq2.count = 0;
        nq2.lane[0] = interruptedLane;
        nq2.greenSec[0] = interruptedRemain;
        nq2.isEmergency[0] = false;
        nq2.count = 1;
        for (int k = 0; k < q.count; k++) {
          if (q.lane[k] == interruptedLane)
            continue;
          nq2.lane[nq2.count] = q.lane[k];
          nq2.greenSec[nq2.count] = q.greenSec[k];
          nq2.isEmergency[nq2.count] = q.isEmergency[k];
          nq2.count++;
        }
        q = nq2;
        qi = 0;
        interruptedLane = -1;
        interruptedRemain = 0;
      }
      broadcastState();
      continue;
    }

    // ── SINGLE LANE PATH ─────────────────────────────────────────
    // Transition: dual-yellow + servo movement (during yellow window)
    if (currentLane >= 0) {
      doTransition(currentLane, lane);
      // toLane already has servo aligned; set GREEN immediately (no red flash)
    } else {
      // Very first lane — home servo then move to lane
      phaseLabel = "MOVING";
      broadcastState();
      servoMoveTo(lane);
    }

    // Green service
    bool completed = serviceLane(lane, greenSec, isEmrg);

    if (completed) {
      served[lane] = true;
      currentLane = lane;
      qi++;
    } else {
      // Interrupted by mid-session ambulance on a different lane (Mode 2)
      currentLane = lane;
      bool doneFlags[4];
      for (int i = 0; i < 4; i++)
        doneFlags[i] = served[i];

      Queue nq;
      nq.count = 0;
      // Emergency lane first
      for (int offset = 1; offset <= 4; offset++) {
        int l = (lane + offset) % 4;
        if (doneFlags[l])
          continue;
        if (ambulanceFlag[l] || ambulancePreSet[l]) {
          nq.lane[nq.count] = l;
          nq.greenSec[nq.count] = lanes[l].greenTime + 3;
          nq.isEmergency[nq.count] = true;
          nq.count++;
        }
      }
      // Interrupted lane with saved remaining time
      if (interruptedRemain > 0 && interruptedLane >= 0 &&
          !doneFlags[interruptedLane]) {
        nq.lane[nq.count] = interruptedLane;
        nq.greenSec[nq.count] = interruptedRemain;
        nq.isEmergency[nq.count] = false;
        nq.count++;
        interruptedLane = -1;
        interruptedRemain = 0;
      }
      // Remaining normal lanes
      for (int offset = 1; offset <= 4; offset++) {
        int l = (lane + offset) % 4;
        if (doneFlags[l])
          continue;
        if (!ambulanceFlag[l] && !ambulancePreSet[l]) {
          bool inQ = false;
          for (int k = 0; k < nq.count; k++)
            if (nq.lane[k] == l) {
              inQ = true;
              break;
            }
          if (!inQ) {
            nq.lane[nq.count] = l;
            nq.greenSec[nq.count] = lanes[l].greenTime;
            nq.isEmergency[nq.count] = false;
            nq.count++;
          }
        }
      }
      q = nq;
      qi = 0;
      broadcastState();
    }
  }

  // ── Final yellow on last lane, servo returns home ──────────────
  if (currentLane >= 0) {
    dualYellowLane = -1;
    phaseLabel = "YELLOW";
    setLane(currentLane, Y_IDX);
    for (int t = 2; t > 0; t--) {
      countdown = t;
      lcdUpdateSingle("YT", t, currentLane + 1, lanes[0].load, lanes[1].load,
                      lanes[2].load, lanes[3].load);
      broadcastState();
      delay(1000);
    }
    setLane(currentLane, R_IDX);
  }

  phaseLabel = "MOVING";
  broadcastState();
  servoHome(); // return to Lane 1 home

  activeLane = -1;
  sessionActive = false;
  cycleComplete = true;
  emergencyActive = false;
  midSessionEmergActive = false;
  phaseLabel = "IDLE";
  allRed();
  for (int i = 0; i < 4; i++) {
    ambulanceFlag[i] = false;
    ambulancePreSet[i] = false;
  }

  lcdFull("Cycle Complete!", "Repeat / New?  ");
  broadcastState();

  trafficTaskHandle = NULL;
  vTaskDelete(NULL);
}

// ─────────────────────────────────────────
//  Setup
// ─────────────────────────────────────────
void setup() {
  Serial.begin(115200);

  // Buzzer
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  // I2C Wire begin (21, 22)
  Wire.begin(21, 22);

  // LCD
  lcd.init();
  lcd.backlight();
  lcdCacheInit();

  // OLED Init
  if (!oled.begin(SSD1306_SWITCHCAPVCC, SCREEN_ADDRESS)) {
    Serial.println(F("OLED SSD1306 allocation failed"));
  } else {
    oled.clearDisplay();
    oled.display();
  }

  lcdFull("AI Traffic Sys", "Booting...     ");

  // LED pins
  for (int l = 0; l < 4; l++)
    for (int c = 0; c < 3; c++) {
      pinMode(LED[l][c], OUTPUT);
      digitalWrite(LED[l][c], LOW);
    }
  allRed();

  // Dual SG90 servos — attach and home immediately on boot
  servo1.attach(SERVO1_PIN);
  servo2.attach(SERVO2_PIN);
  // Drive to 0° immediately so the physical position matches s1_pos/s2_pos = 0
  servo1.write(180);
  servo2.write(180);
  delay(300); // allow servos to reach 0° before smooth-home starts
  lcdFull("Homing Servos", "Please wait...");
  servoHome(); // both go to Lane 1 position
  lcdFull("AI Traffic Sys", "Servos Ready   ");
  delay(500);

  // WiFi
  lcdFull("Connecting WiFi", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  int att = 0;
  while (WiFi.status() != WL_CONNECTED && att < 30) {
    delay(500);
    Serial.print(".");
    att++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    String ip = WiFi.localIP().toString();
    Serial.println("\nIP: " + ip);
    lcdFull("IP Address:", ip.c_str());
    delay(2000);
    lcdFull("AI Traffic Sys", "Ready!         ");
  } else {
    lcdFull("WiFi Failed!", "Check creds    ");
    Serial.println("\nWiFi failed");
  }

  // ── Routes ──────────────────────────────────────────────────────

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *req) {
    req->send_P(200, "text/html", DASHBOARD_HTML);
  });

  server.on("/state", HTTP_GET, [](AsyncWebServerRequest *req) {
    StaticJsonDocument<768> doc;
    doc["activeLane"] = activeLane;
    doc["nextLane"] = nextLane;
    doc["dualYellowLane"] = dualYellowLane;
    doc["countdown"] = countdown;
    doc["phase"] = phaseLabel;
    doc["cycleComplete"] = cycleComplete;
    doc["stepperAngle"] = stepperPos;
    doc["sessionActive"] = sessionActive;
    doc["emergencyActive"] = emergencyActive;
    doc["multiEmerg"] = multiEmergActive;
    doc["interruptedLane"] = interruptedLane;
    doc["interruptedRemain"] = interruptedRemain;
    JsonArray meArr = doc.createNestedArray("multiEmergLanes");
    for (int i = 0; i < multiEmergCount; i++)
      meArr.add(multiEmergLanes[i]);
    JsonArray ambArr = doc.createNestedArray("ambulance");
    for (int i = 0; i < 4; i++)
      ambArr.add(ambulanceFlag[i] || ambulancePreSet[i]);
    JsonArray arr = doc.createNestedArray("lanes");
    for (int i = 0; i < 4; i++) {
      JsonObject o = arr.createNestedObject();
      o["load"] = lanes[i].load;
      o["greenTime"] = lanes[i].greenTime;
      o["congestion"] = lanes[i].congestion;
    }
    String out;
    serializeJson(doc, out);
    req->send(200, "application/json", out);
  });

  server.on(
      "/start", HTTP_POST, [](AsyncWebServerRequest *req) {}, NULL,
      [](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index,
         size_t total) {
        if (sessionActive) {
          req->send(400, "application/json", "{\"error\":\"active\"}");
          return;
        }
        StaticJsonDocument<512> doc;
        if (deserializeJson(doc, data, len)) {
          req->send(400, "application/json", "{\"error\":\"json\"}");
          return;
        }
        for (int i = 0; i < 4; i++) {
          String k = "lane" + String(i + 1);
          lanes[i].cars = doc[k]["cars"] | 0;
          lanes[i].riksha = doc[k]["riksha"] | 0;
          lanes[i].bikes = doc[k]["bikes"] | 0;
          ambulancePreSet[i] = doc[k]["ambulance"] | false;
          ambulanceFlag[i] = false;
        }
        calculateAll();
        sessionActive = true;
        cycleComplete = false;
        interruptedLane = -1;
        interruptedRemain = 0;
        multiEmergActive = false;
        multiEmergCount = 0;
        midSessionEmergActive = false;
        // Guard: ensure enough heap before spawning task
        if (ESP.getFreeHeap() < 30000) {
          req->send(503, "application/json", "{\"error\":\"low_heap\"}");
          return;
        }
        xTaskCreatePinnedToCore(trafficCycleTask, "TrafficCycle", 12288, NULL, 1,
                                &trafficTaskHandle, 1);
        req->send(200, "application/json", "{\"status\":\"started\"}");
      });

  // POST /ambulance  {"lane": 0-3, "active": true/false}
  // Pre-session:  toggles ambulancePreSet freely.
  // Mid-session:  only ONE may be set; subsequent requests ignored while one is
  // active.
  server.on(
      "/ambulance", HTTP_POST, [](AsyncWebServerRequest *req) {}, NULL,
      [](AsyncWebServerRequest *req, uint8_t *data, size_t len, size_t index,
         size_t total) {
        StaticJsonDocument<128> doc;
        if (deserializeJson(doc, data, len)) {
          req->send(400, "application/json", "{\"error\":\"json\"}");
          return;
        }
        int lane = doc["lane"] | -1;
        bool active = doc["active"] | false;
        if (lane < 0 || lane > 3) {
          req->send(400, "application/json", "{\"error\":\"lane\"}");
          return;
        }

        if (!sessionActive) {
          ambulancePreSet[lane] = active;
        } else {
          // Mode 2: only allow if no mid-session emergency is already active
          if (active && !midSessionEmergActive && !ambulanceFlag[lane]) {
            ambulanceFlag[lane] = true;
            midSessionEmergActive = true;
          }
          // Clearing during session is ignored — auto-cleared by serviceLane
        }
        broadcastState();
        req->send(200, "application/json", "{\"status\":\"ok\"}");
      });

  server.on("/reset", HTTP_POST, [](AsyncWebServerRequest *req) {
    // Abort active session if running
    if (sessionActive && trafficTaskHandle != NULL) {
      vTaskDelete(trafficTaskHandle);
      trafficTaskHandle = NULL;
    }

    // Clear all state
    sessionActive = false;
    cycleComplete = false;
    phaseLabel = "IDLE";
    activeLane = -1;
    interruptedLane = -1;
    interruptedRemain = 0;
    dualYellowLane = -1;
    multiEmergActive = false;
    multiEmergCount = 0;
    midSessionEmergActive = false;
    emergencyActive = false;

    for (int i = 0; i < 4; i++) {
      lanes[i] = LaneData();
      ambulanceFlag[i] = false;
      ambulancePreSet[i] = false;
    }

    // Turn all lights RED
    allRed();

    // Re-home servos smoothly on reset so position is known
    servoHome();

    lcdFull("AI Traffic Sys", "Ready for Input");
    req->send(200, "application/json", "{\"status\":\"reset\"}");
  });


  // ── /logo  serves the base64 logo from Flash ──────────────────
  server.on("/logo", HTTP_GET, [](AsyncWebServerRequest *req) {
    req->send_P(200, "text/plain", LOGO_DATA);
  });

  events.onConnect([](AsyncEventSourceClient *c) {});
  server.addHandler(&events);
  server.begin();
  Serial.println("Server started");
}

void loop() {
  static unsigned long lastBcast = 0;
  if (sessionActive && millis() - lastBcast > 800) {
    broadcastState();
    lastBcast = millis();
  }
}
