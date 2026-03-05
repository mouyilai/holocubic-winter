#include <SPI.h>
#include <SD.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <math.h>
#include <WiFi.h>
#include <HTTPClient.h>

const char* ssid     = "ED417C";    // 要跟你電腦連的那個 Wi-Fi 一樣
const char* password = "4172417@";

const char* host = "192.168.50.76";      // 填你電腦的IP位址
const int   port = 8000;                 


#define SD_CS      5
#define TFT_CS    13
#define TFT_DC     2
#define TFT_RST    4
#define PIN_SCK   18
#define PIN_MISO  19
#define PIN_MOSI  23
#define I2C_SDA   21
#define I2C_SCL   22
#define MPU_ADDR        0x68
#define REG_PWR_MGMT_1  0x6B
#define REG_ACCEL_XOUT  0x3B

Adafruit_ST7735 tft = Adafruit_ST7735(TFT_CS, TFT_DC, TFT_RST);
const int TFT_W = 128;
const int TFT_H = 160;

// 要換成你的 gif 的資訊
const int numberOfStates = 3;
const int gifFrames[numberOfStates + 1] = { 0, 4, 12, 15 }; 
const int gifW[numberOfStates + 1] = { 0, 128, 128, 128 };
const int gifH[numberOfStates + 1] = { 0, 101, 128,  78 };
const unsigned int gifDelay[numberOfStates + 1] = { 0, 100, 80, 70 };

const int CANVAS_W = 128;  
const int CANVAS_H = 128;  
GFXcanvas16 *canvas = nullptr;   
const int CANVAS_X = (TFT_W - CANVAS_W) / 2;
const int CANVAS_Y = (TFT_H - CANVAS_H) / 2;

const int MAX_ROWBUF = ((CANVAS_W * 3 + 3) & ~3);
static uint8_t rowBuf[MAX_ROWBUF];

int currentState = 1;   // 1-base
int frameIndex   = 0;
float off_ax = 0, off_ay = 0, off_az = 0; 

enum Tilt { TiltNeutral, TiltLeft, TiltRight };
Tilt lastTilt = TiltNeutral;

const float ENTER_TILT_DEG = 25.0f;
const float EXIT_TILT_DEG  = 15.0f;
// 冷卻時間
const unsigned long SWITCH_COOLDOWN_MS = 2000; 
unsigned long lastSwitchMs = 0;            
unsigned long lastFrameTime = 0;

bool downloadToSD(const char* remoteName, const char* localName);
void syncAllFramesFromPC();
uint16_t read16(File &f);
uint32_t read32(File &f);
void ensureCanvas();
void drawCurrentFrame();
void bmpToCanvas(const char *filename);
void mpuInit();
void mpuCalibrate(int samples = 300);
void mpuReadAccel(float &ax, float &ay, float &az);
float readRollDeg();
void changeState(int dir);
void updateTiltAndMaybeSwitch();

void setup() {
  Serial.begin(115200);
  delay(200);
  SPI.begin();

  if (!SD.begin(SD_CS)) {
    Serial.println("SD init failed");
    while (1) delay(100);
  }
  Serial.println("SD init OK");

  // 防止打架
  pinMode(TFT_RST, OUTPUT);
  digitalWrite(TFT_RST, LOW);  delay(20);
  digitalWrite(TFT_RST, HIGH); delay(50);

  tft.initR(INITR_BLACKTAB);
  tft.setRotation(2);
  tft.fillScreen(ST77XX_BLACK);

  // 防止打架二
  pinMode(TFT_CS, OUTPUT); digitalWrite(TFT_CS, HIGH);
  pinMode(SD_CS,  OUTPUT); digitalWrite(SD_CS,  HIGH);
  
  WiFi.begin(ssid, password);  
  tft.setCursor(10, 70);
  tft.print("Connecting WiFi...");
  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print(".");
  }
  Serial.println("\nWiFi connected!");
  Serial.print("ESP32 IP: ");
  Serial.println(WiFi.localIP());
  tft.fillScreen(ST77XX_BLACK);
  tft.setCursor(10, 70);
  tft.print("Uploading Frames...");
  
  syncAllFramesFromPC();   

  canvas = new GFXcanvas16(CANVAS_W, CANVAS_H);
  if (!canvas) {
    Serial.println("canvas alloc failed");
    while (1) delay(100);
  }

  Wire.begin(I2C_SDA, I2C_SCL);
  Wire.setClock(400000);
  mpuInit();
  delay(50);
  mpuCalibrate(300);
  Serial.println("MPU calibrated.");

  Serial.println("Ready! Tilt left/right to switch GIFs.");
}

void loop() {
  updateTiltAndMaybeSwitch();
  
  digitalWrite(SD_CS, HIGH);
  drawCurrentFrame();

  unsigned int delayMs = gifDelay[currentState];
  delay(delayMs);

  frameIndex = (frameIndex + 1) % gifFrames[currentState];
}

bool downloadToSD(const char* remoteName, const char* localName) {
  char url[128];
  snprintf(url, sizeof(url), "http://%s:%d/%s", host, port, remoteName);

  Serial.print("HTTP GET: ");
  Serial.println(url);

  HTTPClient http;
  http.begin(url);
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.print("HTTP error: ");
    Serial.println(code);
    http.end();
    return false;
  }

  File f = SD.open(localName, FILE_WRITE);
  if (!f) {
    Serial.print("SD open fail: ");
    Serial.println(localName);
    http.end();
    return false;
  }

  WiFiClient *stream = http.getStreamPtr();
  uint8_t buf[512];
  int total = 0;

  while (http.connected()) {
    size_t avail = stream->available();
    if (avail) {
      if (avail > sizeof(buf)) avail = sizeof(buf);
      int len = stream->readBytes(buf, avail);
      f.write(buf, len);
      total += len;
    } else {
      delay(1);
    }

    if (!stream->connected() && !stream->available()) break;
  }

  f.close();
  http.end();
  Serial.print("Downloaded bytes: ");
  Serial.println(total);
  return true;
}

void syncAllFramesFromPC() {
  for (int state = 1; state <= numberOfStates; ++state) {
    for (int i = 0; i < gifFrames[state]; ++i) {
      char remote[32];
      char local[32];
      snprintf(remote, sizeof(remote), "frame%d-%d.bmp", state, i);
      snprintf(local,  sizeof(local),  "/frame%d-%d.bmp", state, i);

      Serial.print("Syncing "); Serial.println(remote);
      if (!downloadToSD(remote, local)) {
        Serial.println("  -> failed, keep old SD copy if exists");
      }
    }
  }
}


void drawCurrentFrame() {
  char path[32];
  snprintf(path, sizeof(path), "/frame%d-%d.bmp", currentState, frameIndex);

  bmpToCanvas(path);
  tft.drawRGBBitmap(CANVAS_X, CANVAS_Y, canvas->getBuffer(), CANVAS_W, CANVAS_H);  
}

void bmpToCanvas(const char *filename) {
  File bmp = SD.open(filename);
  if (!bmp) {
    Serial.print("Missing: "); Serial.println(filename);
    canvas->fillScreen(ST77XX_BLACK);
    return;
  }

  // verify BMP 'BM'
  if (read16(bmp) != 0x4D42) { bmp.close(); return; }

  bmp.seek(10);
  uint32_t dataOffset = read32(bmp);

  bmp.seek(18);
  int32_t w = (int32_t)read32(bmp);
  int32_t h = (int32_t)read32(bmp);

  bmp.seek(28);
  uint16_t bits = read16(bmp);
  bmp.seek(30);
  uint32_t comp = read32(bmp);

  if (bits != 24 || comp != 0) {
    Serial.println("Unsupported BMP (need 24-bit, uncompressed)");
    bmp.close();
    return;
  }

  bool flip = true;
  if (h < 0) { flip = false; h = -h; }

  uint32_t rowSize = ((uint32_t)w * 3 + 3) & ~3;
  if (rowSize > (uint32_t)MAX_ROWBUF) {
    Serial.println("BMP width too large for row buffer");
    bmp.close();
    return;
  }

  canvas->fillScreen(ST77XX_BLACK);

  // 置中
  int offsetX = (CANVAS_W - w) / 2;
  int offsetY = (CANVAS_H - h) / 2;
  if (offsetX < 0) offsetX = 0;
  if (offsetY < 0) offsetY = 0;

  // buffer pointer for canvas
  uint16_t *fb = canvas->getBuffer();

  bmp.seek(dataOffset);
  for (int row = 0; row < h; row++) {
    bmp.read(rowBuf, rowSize);

    int dstRow = flip ? (h - 1 - row) : row;
    int canvasRow = offsetY + dstRow;
    if (canvasRow < 0 || canvasRow >= CANVAS_H) continue;

    uint16_t *dst = fb + canvasRow * CANVAS_W + offsetX;
    uint8_t *p = rowBuf;

    int copyW = w;
    if (offsetX + copyW > CANVAS_W) copyW = CANVAS_W - offsetX;
    for (int col = 0; col < copyW; col++) {
      uint8_t b = *p++, g = *p++, r = *p++;
      uint16_t c = ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
      dst[col] = c;
    }
  }

  bmp.close();
}

void changeState(int dir) {
  currentState += dir;
  if (currentState > numberOfStates) currentState = 1;
  if (currentState <= 0) currentState = numberOfStates;
  frameIndex = 0;
  Serial.print("Switched to state "); Serial.println(currentState);
}

void updateTiltAndMaybeSwitch() {
  float roll = readRollDeg();        
  unsigned long now = millis();

  if (lastTilt == TiltNeutral) {
    if (roll >= ENTER_TILT_DEG && (now - lastSwitchMs >= SWITCH_COOLDOWN_MS)) {
      changeState(+1);            
      lastSwitchMs = now;         
      lastTilt = TiltRight; // 回到中立才能再切
    }
    else if (roll <= -ENTER_TILT_DEG && (now - lastSwitchMs >= SWITCH_COOLDOWN_MS)) {
      changeState(-1);
      lastSwitchMs = now;
      lastTilt = TiltLeft;
    }
  }
  else if (lastTilt == TiltRight) {
    if (roll < EXIT_TILT_DEG) lastTilt = TiltNeutral;
  }
  else if (lastTilt == TiltLeft) {
    if (roll > -EXIT_TILT_DEG) lastTilt = TiltNeutral;
  }
}


void mpuInit() {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(REG_PWR_MGMT_1);
  Wire.write(0x00); // wake up
  Wire.endTransmission();
  delay(50);
}

void mpuCalibrate(int samples) {
  long sumx = 0, sumy = 0, sumz = 0;
  for (int i = 0; i < samples; i++) {
    float ax, ay, az;
    mpuReadAccel(ax, ay, az);
    sumx += ax; sumy += ay; sumz += az;
    delay(2);
  }
  off_ax = (float)sumx / samples;
  off_ay = (float)sumy / samples;
  off_az = (float)sumz / samples;
}

void mpuReadAccel(float &ax, float &ay, float &az) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(REG_ACCEL_XOUT);
  Wire.endTransmission(false);
  Wire.requestFrom(MPU_ADDR, 6, true);

  int16_t raw_ax = (Wire.read() << 8) | Wire.read();
  int16_t raw_ay = (Wire.read() << 8) | Wire.read();
  int16_t raw_az = (Wire.read() << 8) | Wire.read();

  ax = (float)raw_ax / 16384.0f;
  ay = (float)raw_ay / 16384.0f;
  az = (float)raw_az / 16384.0f;

  // remove offsets
  ax -= off_ax;
  ay -= off_ay;
  az -= off_az;
}

float readRollDeg() {
  float ax, ay, az;
  mpuReadAccel(ax, ay, az);
  float roll = atan2f(ay, az) * 180.0f / PI; 
  return roll;
}

uint16_t read16(File &f) {
  uint16_t lo = f.read();
  uint16_t hi = f.read();
  return (hi << 8) | lo;
}
uint32_t read32(File &f) {
  uint32_t b0 = f.read();
  uint32_t b1 = f.read();
  uint32_t b2 = f.read();
  uint32_t b3 = f.read();
  return (b3 << 24) | (b2 << 16) | (b1 << 8) | b0;
}
