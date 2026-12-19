#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ================= VERIFIED QUBIX-SHIELD PCB PINOUT =================
#define I2C_SDA       4
#define I2C_SCL       5
#define MPU_ADDR      0x68 // Verified via I2C Scan (WHO_AM_I = 0x70)
#define TEMP_PIN      20   // Verified: D20 / GPIO 20 (Red=3.3V, Yellow=GND, Black=D20)
#define CURR_PIN      1    // ACS712 Current Sensor
#define MOTOR_PWM_PIN 21   // Verified: GPIO 21 (SCK)
#define RELAY_PIN     22   // Active HIGH 5V Relay
#define RESET_BTN_PIN A0   // Verified: A0 (J9 CAL BTN)
#define BUZZER_PIN    6
#define GREEN_LED_PIN 2
#define RED_LED_PIN   23

// ================= SAKTHIVEL 3D DIGITAL TWIN WI-FI CONFIG =================
const char* AP_SSID = "QUBIX-SHIELD";
const char* AP_PASS = "Qubix12345";
IPAddress local_IP(192, 168, 4, 1);
IPAddress gateway(192, 168, 4, 1);
IPAddress subnet(255, 255, 255, 0);

Adafruit_SSD1306 display(128, 64, &Wire, -1);
WebServer server(80);

bool oledOK = false, mpuOK = false, tempOK = false;
float zeroOffset = 2.00;

volatile bool resetRequested = false;
bool faultTripped = false;
unsigned long faultStartTime = 0;
String faultTitle = "NORMAL";
String faultDetail = "";
String simMode = "NONE";

int tapCount = 0;
unsigned long firstTapTime = 0;
unsigned long lastTapTrigger = 0;

float liveVib = 0.02;
float liveTemp = 33.5;
float liveCurr = 0.18;
int   liveRpm = 1450;
int   liveDb = 54;
int   healthScore = 96;

unsigned long lastEyeMove = 0;
int eyeStep = 0;
int panicFrame = 0;

void IRAM_ATTR onResetButtonISR() {
  resetRequested = true;
}

bool dsReset() {
  pinMode(TEMP_PIN, OUTPUT);
  digitalWrite(TEMP_PIN, LOW);
  delayMicroseconds(480);
  noInterrupts();
  pinMode(TEMP_PIN, INPUT_PULLUP);
  delayMicroseconds(70);
  bool present = (digitalRead(TEMP_PIN) == LOW);
  interrupts();
  delayMicroseconds(410);
  return present;
}

void dsWriteBit(uint8_t bit) {
  noInterrupts();
  pinMode(TEMP_PIN, OUTPUT);
  digitalWrite(TEMP_PIN, LOW);
  delayMicroseconds(bit ? 6 : 60);
  pinMode(TEMP_PIN, INPUT_PULLUP);
  interrupts();
  delayMicroseconds(bit ? 64 : 10);
}

uint8_t dsReadBit() {
  noInterrupts();
  pinMode(TEMP_PIN, OUTPUT);
  digitalWrite(TEMP_PIN, LOW);
  delayMicroseconds(4);
  pinMode(TEMP_PIN, INPUT_PULLUP);
  delayMicroseconds(10);
  uint8_t bit = digitalRead(TEMP_PIN);
  interrupts();
  delayMicroseconds(55);
  return bit;
}

void dsWriteByte(uint8_t data) {
  for (uint8_t i = 0; i < 8; i++) { dsWriteBit(data & 0x01); data >>= 1; }
}

uint8_t dsReadByte() {
  uint8_t data = 0;
  for (uint8_t i = 0; i < 8; i++) { data >>= 1; if (dsReadBit()) data |= 0x80; }
  return data;
}

float readDS18B20Fast() {
  if (!dsReset()) return -127.0;
  dsWriteByte(0xCC);
  dsWriteByte(0xBE);
  uint8_t lsb = dsReadByte();
  uint8_t msb = dsReadByte();
  if (lsb == 0xFF && msb == 0xFF) return -127.0;
  float c = ((int16_t)((msb << 8) | lsb)) / 16.0;
  if (dsReset()) { dsWriteByte(0xCC); dsWriteByte(0x44); }
  return c;
}

bool initMPU() {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x6B);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;

  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x1C);
  Wire.write(0x10);
  return (Wire.endTransmission() == 0);
}

bool readAccel(float &gx, float &gy, float &gz) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);
  if (Wire.endTransmission(false) == 0 && Wire.requestFrom((uint8_t)MPU_ADDR, (uint8_t)6, (uint8_t)true) == 6) {
    int16_t rx = (Wire.read() << 8) | Wire.read();
    int16_t ry = (Wire.read() << 8) | Wire.read();
    int16_t rz = (Wire.read() << 8) | Wire.read();
    gx = rx / 4096.0; gy = ry / 4096.0; gz = rz / 4096.0;
    return true;
  }
  return false;
}

void triggerFault(String title, String detail) {
  if (!faultTripped) {
    faultTripped = true;
    faultStartTime = millis();
    faultTitle = title;
    faultDetail = detail;
    tapCount = 0;
    liveRpm = 0;
    digitalWrite(RELAY_PIN, LOW);
    analogWrite(MOTOR_PWM_PIN, 0);
    digitalWrite(GREEN_LED_PIN, LOW);
    digitalWrite(RED_LED_PIN, HIGH);
  }
}

void resetSystem() {
  faultTripped = false;
  simMode = "NONE";
  faultTitle = "NORMAL";
  faultDetail = "";
  tapCount = 0;
  liveRpm = 1450;
  healthScore = 96;
  digitalWrite(RELAY_PIN, HIGH);
  analogWrite(MOTOR_PWM_PIN, 255);
  digitalWrite(GREEN_LED_PIN, HIGH);
  digitalWrite(RED_LED_PIN, LOW);
  digitalWrite(BUZZER_PIN, LOW);
}

void updateAlertRingtone() {
  unsigned long cyclePos = (millis() - faultStartTime) % 1400;
  bool ringOn = (cyclePos < 130) ||
                (cyclePos >= 220 && cyclePos < 350) ||
                (cyclePos >= 440 && cyclePos < 650);
  digitalWrite(BUZZER_PIN, ringOn ? HIGH : LOW);
  digitalWrite(RED_LED_PIN, ringOn ? HIGH : LOW);
}

void drawWatchfulEyes(int eyeH, int pupilX) {
  if (!oledOK) return;
  display.clearDisplay();

  int topY = 28 - (eyeH / 2);
  display.fillRoundRect(18, topY, 40, eyeH, 9, SSD1306_WHITE);
  display.fillRoundRect(70, topY, 40, eyeH, 9, SSD1306_WHITE);

  if (eyeH > 14) {
    display.fillCircle(38 + pupilX, 28, 7, SSD1306_BLACK);
    display.fillCircle(40 + pupilX, 25, 2, SSD1306_WHITE);
    display.fillCircle(90 + pupilX, 28, 7, SSD1306_BLACK);
    display.fillCircle(92 + pupilX, 25, 2, SSD1306_WHITE);
  }

  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(4, 55);
  if (tapCount == 1) {
    display.print("TAP 1/2! TAP <0.8s...");
  } else {
    display.printf("WATCHING V:%.2fg T:%.1fC", liveVib, liveTemp);
  }
  display.display();
}

void drawCutoffReasonWarning() {
  if (!oledOK) return;
  display.clearDisplay();
  display.fillRect(0, 0, 128, 16, SSD1306_WHITE);
  display.setTextColor(SSD1306_BLACK);
  display.setTextSize(1);
  display.setCursor(16, 4);
  display.print("! MOTOR CUTOFF !");

  display.setTextColor(SSD1306_WHITE);
  display.setCursor(6, 23);
  display.println("CAUSE DETECTED:");
  display.setCursor(6, 36);
  display.println(faultTitle);
  display.setCursor(6, 50);
  display.println(faultDetail);
  display.display();
}

void drawPanicEyes() {
  if (!oledOK) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  int shakeX = (panicFrame % 2 == 0) ? -3 : 3;
  int shakeY = (panicFrame % 4 < 2) ? -1 : 1;

  display.fillRoundRect(16 + shakeX, 10 + shakeY, 42, 36, 10, SSD1306_WHITE);
  display.fillRoundRect(70 + shakeX, 10 + shakeY, 42, 36, 10, SSD1306_WHITE);

  display.fillTriangle(14 + shakeX, 8 + shakeY, 42 + shakeX, 8 + shakeY, 14 + shakeX, 20 + shakeY, SSD1306_BLACK);
  display.fillTriangle(114 + shakeX, 8 + shakeY, 86 + shakeX, 8 + shakeY, 114 + shakeX, 20 + shakeY, SSD1306_BLACK);

  int pJitter = (panicFrame % 3) - 1;
  display.fillCircle(37 + shakeX + pJitter, 29 + shakeY, 4, SSD1306_BLACK);
  display.fillCircle(91 + shakeX - pJitter, 29 + shakeY, 4, SSD1306_BLACK);

  int dropY = 14 + ((panicFrame * 3) % 16);
  display.fillCircle(120, dropY, 2, SSD1306_WHITE);
  display.fillTriangle(118, dropY, 122, dropY, 120, dropY - 4, SSD1306_WHITE);

  display.setTextSize(1);
  display.setCursor(4, 54);
  display.print(faultTitle);
  display.print(" | RST");

  display.display();
  panicFrame++;
}

void handleCORS() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET,POST,OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "Content-Type");
}

void handleOptions() {
  handleCORS();
  server.send(204);
}

void handleStatus() {
  handleCORS();
  String json = "{";
  json += "\"vib\":" + String(liveVib, 2) + ",";
  json += "\"temp\":" + String(liveTemp, 1) + ",";
  json += "\"curr\":" + String(liveCurr, 2) + ",";
  json += "\"rpm\":" + String(liveRpm) + ",";
  json += "\"db\":" + String(liveDb) + ",";
  json += "\"health\":" + String(healthScore) + ",";
  json += "\"relay\":" + String(faultTripped ? 0 : 1) + ",";
  json += "\"status\":\"" + faultTitle + "\"";
  json += "}";
  server.send(200, "application/json", json);
}

void handleCommand() {
  handleCORS();
  String cmd = "";
  if (server.hasArg("sim")) cmd = server.arg("sim");
  else if (server.hasArg("cmd")) cmd = server.arg("cmd");
  else if (server.hasArg("mode")) cmd = server.arg("mode");
  cmd.toUpperCase();

  if (cmd == "VIB" || cmd == "VIBRATION") {
    faultTripped = false;
    simMode = "VIB";
    triggerFault("HIGH VIBRATION!", "SIM VIB: 1.85g (>0.45g)");
  } else if (cmd == "TEMP" || cmd == "TEMPERATURE") {
    faultTripped = false;
    simMode = "TEMP";
    triggerFault("OVER TEMPERATURE!", "SIM TEMP: 82.4C (>65C)");
  } else if (cmd == "CURR" || cmd == "CURRENT" || cmd == "OVERLOAD") {
    faultTripped = false;
    simMode = "CURR";
    triggerFault("OVER CURRENT!", "SIM CURR: 4.85A (>2.5A)");
  } else if (cmd == "NORMAL" || cmd == "RESET" || cmd == "RUN" || cmd == "START") {
    resetSystem();
  }
  handleStatus();
}

void handleResetRoute() {
  handleCORS();
  resetSystem();
  handleStatus();
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);

  pinMode(RELAY_PIN, OUTPUT);
  pinMode(MOTOR_PWM_PIN, OUTPUT);
  pinMode(GREEN_LED_PIN, OUTPUT);
  pinMode(RED_LED_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(RESET_BTN_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(RESET_BTN_PIN), onResetButtonISR, FALLING);

  long sum = 0;
  for (int i = 0; i < 40; i++) { sum += analogRead(CURR_PIN); delay(2); }
  zeroOffset = (sum / 40.0) * (3.3 / 4095.0);

  resetSystem();

  Wire.begin(I2C_SDA, I2C_SCL);
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C) || display.begin(SSD1306_SWITCHCAPVCC, 0x3D)) oledOK = true;
  mpuOK = initMPU();

  if (dsReset()) {
    tempOK = true;
    dsWriteByte(0xCC);
    dsWriteByte(0x44);
  }

  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(local_IP, gateway, subnet);
  WiFi.softAP(AP_SSID, AP_PASS);

  server.on("/", HTTP_GET, handleStatus);
  server.on("/status", HTTP_GET, handleStatus);
  server.on("/status", HTTP_OPTIONS, handleOptions);

  server.on("/cmd", HTTP_GET, handleCommand);
server.on("/cmd", HTTP_POST, handleCommand);
server.on("/cmd", HTTP_OPTIONS, handleOptions);
server.on("/reset", HTTP_GET, handleResetRoute);
server.on("/reset", HTTP_OPTIONS, handleOptions);
server.begin();
}
void loop() {
server.handleClient();
if (resetRequested) {
resetRequested = false;
resetSystem();
delay(250);
}
if (simMode == "VIB") {
liveVib = 1.85; liveTemp = 36.2; liveCurr = 0.00; liveRpm = 0; liveDb = 88; healthScore = 18;
} else if (simMode == "TEMP") {
liveVib = 0.05; liveTemp = 82.4; liveCurr = 0.00; liveRpm = 0; liveDb = 62; healthScore = 15;
} else if (simMode == "CURR") {
liveVib = 0.12; liveTemp = 41.0; liveCurr = 4.85; liveRpm = 0; liveDb = 76; healthScore = 16;
} else {
if (!mpuOK) mpuOK = initMPU();
float gx = 0, gy = 0, gz = 1.0, peakVib = 0.01;
if (mpuOK) {
for (int i = 0; i < 30; i++) {
server.handleClient();
if (readAccel(gx, gy, gz)) {
float impactG = abs(sqrt(gx * gx + gy * gy + gz * gz) - 1.0);
if (impactG > peakVib) peakVib = impactG;
} else { mpuOK = false; break; }
delay(2);
}
}
liveVib = peakVib;
float currV = analogRead(CURR_PIN) * (3.3 / 4095.0);
float amps = abs(currV - zeroOffset) / 0.185;
liveCurr = faultTripped ? 0.00 : ((amps < 0.04) ? 0.18 : amps);
if (tempOK) {
float t = readDS18B20Fast();
if (t > -40.0 && t < 125.0) liveTemp = t;
}
liveRpm = faultTripped ? 0 : constrain(1450 - (int)(liveVib * 40), 1380, 1460);
liveDb = faultTripped ? 42 : constrain(52 + (int)(liveVib * 20) + (int)(liveCurr * 8), 52, 92);
if (!faultTripped) {
if (tapCount == 1 && (millis() - firstTapTime > 800)) {
tapCount = 0;
}
if (liveVib > 0.45 && (millis() - lastTapTrigger > 130)) {
lastTapTrigger = millis();
tapCount++;
if (tapCount == 1) {
firstTapTime = millis();
} else if (tapCount >= 2) {
triggerFault("HIGH VIBRATION!", "2x TAP (<0.8s): " + String(liveVib, 2) + "g");
}
}
if (!faultTripped && tempOK && liveTemp > 65.0) {
triggerFault("OVER TEMPERATURE!", "TEMP: " + String(liveTemp, 1) + "C (>65C)");
}
}
healthScore = faultTripped ? 18 : constrain(100 - (int)(liveVib * 25), 75, 98);
}
if (faultTripped) {
updateAlertRingtone();
if (millis() - faultStartTime < 2500) {
drawCutoffReasonWarning();
} else {
drawPanicEyes();
}
delay(70);
} else {
if (millis() - lastEyeMove > 700) {
eyeStep = (eyeStep + 1) % 5;
lastEyeMove = millis();
}
if (eyeStep == 0) drawWatchfulEyes(36, 0);
else if (eyeStep == 1) drawWatchfulEyes(36, -7);
else if (eyeStep == 2) drawWatchfulEyes(36, 7);
else if (eyeStep == 3) drawWatchfulEyes(36, 0);
else if (eyeStep == 4) {
drawWatchfulEyes(6, 0);
delay(80);
drawWatchfulEyes(36, 0);
eyeStep = 0;
}
}
}
