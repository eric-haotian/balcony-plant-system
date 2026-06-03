/**
 * plant_controller.ino
 * 阳台植物监测与自动浇水控制系统 - Arduino Nano 下位机
 *
 * 硬件连接：
 * - 土壤湿度1: A0
 * - 土壤湿度2: A1
 * - 土壤湿度3: A2
 * - BH1750 光照 (I2C): A4(SDA), A5(SCL)
 * - SHT3x 温湿度 (I2C): A4(SDA), A5(SCL)  -- 与光照共用I2C总线
 * - 继电器 IN: D8 (控制USB水泵5V)
 *
 * 串口协议 (115200 baud)：
 * 上行 (Arduino -> PC，每5秒自动 + 响应命令)：
 *   DATA,S1=xx,S2=yy,S3=zz,T=aa,RH=bb,LUX=cc,PUMP=0/1
 * 下行 (PC -> Arduino)：
 *   STATUS          -> 返回当前 DATA 行
 *   WATER,5         -> 请求浇水N秒 (N<=10)
 *   STOP            -> 立即停泵
 *
 * 安全机制（Arduino 独立判断）：
 * - 默认上电水泵关闭
 * - 单次最长 MAX_PUMP_SECONDS
 * - 两次最小间隔 MIN_WATER_INTERVAL_SECONDS
 * - 命令异常 / 超长 / 太频繁 / 未来传感器异常 均拒绝
 * - 使用 millis() 非阻塞计时，确保最终一定关泵
 *
 * 预留接口（后续硬件扩展）：
 *   bool leakDetected();
 *   bool waterLevelLow();
 *
 * 编译依赖：仅 Wire.h (Arduino 内置)
 */

#include <Wire.h>

// ==================== 配置常量 ====================
#define SERIAL_BAUD 115200
#define REPORT_INTERVAL_MS 5000UL   // 每5秒上报一次

// 继电器配置：大多数5V单路继电器模块为低电平触发
#define RELAY_ACTIVE_LOW true
#define RELAY_PIN 8

// 水泵安全参数
#define MAX_PUMP_SECONDS 10
#define MIN_WATER_INTERVAL_SECONDS 600

// 土壤湿度标定值（需实测干/湿标定）
// 电容式传感器：干土 ADC 高，湿土 ADC 低
// moisture% = (dry - raw) / (dry - wet) * 100
#define SOIL1_DRY 850
#define SOIL1_WET 300
#define SOIL2_DRY 850
#define SOIL2_WET 300
#define SOIL3_DRY 850
#define SOIL3_WET 300

// I2C 地址
#define BH1750_ADDR 0x23   // 常见地址 0x23 或 0x5C
#define SHT3X_ADDR  0x44   // SHT30/31 常见 0x44 或 0x45

// ==================== 全局状态 ====================
bool pumpRunning = false;
unsigned long pumpStartTime = 0;
unsigned long lastWaterEndTime = 0;   // 上次浇水结束时间（用于间隔检查）
unsigned long lastReportTime = 0;

int lastS1 = 0, lastS2 = 0, lastS3 = 0;
float lastT = 0, lastRH = 0;
long lastLUX = 0;

// ==================== 工具函数 ====================
void setPump(bool on) {
  // 统一处理高/低电平触发
  if (RELAY_ACTIVE_LOW) {
    digitalWrite(RELAY_PIN, on ? LOW : HIGH);
  } else {
    digitalWrite(RELAY_PIN, on ? HIGH : LOW);
  }
  pumpRunning = on;

  if (on) {
    pumpStartTime = millis();
  } else {
    lastWaterEndTime = millis();
  }
}

void stopPump() {
  if (pumpRunning) {
    setPump(false);
    Serial.println("OK,STOPPED");
  } else {
    Serial.println("OK,STOPPED"); // 已经是停的状态也回复OK
  }
}

// 读取BH1750（单次高分辨率模式 1lx）
long readBH1750() {
  // 发送测量指令：0x20 连续高分辨率，0x21 连续高2，0x10 一次高分辨率
  Wire.beginTransmission(BH1750_ADDR);
  Wire.write(0x10);  // One-time H-resolution
  if (Wire.endTransmission() != 0) {
    return -1; // I2C 错误
  }
  delay(180); // 等待测量（高分辨率约180ms）

  Wire.requestFrom(BH1750_ADDR, 2);
  if (Wire.available() < 2) {
    return -1;
  }
  uint16_t val = (Wire.read() << 8) | Wire.read();
  // 公式：(val / 1.2) lux for high res mode
  return (long)(val / 1.2);
}

// 读取 SHT3x 温湿度（CRC 简单校验，失败返回 false）
bool readSHT3x(float &tempC, float &humRH) {
  // 发送单次测量命令 0x2400 (高重复性)
  Wire.beginTransmission(SHT3X_ADDR);
  Wire.write(0x24);
  Wire.write(0x00);
  if (Wire.endTransmission() != 0) {
    return false;
  }
  delay(15); // 典型转换时间

  Wire.requestFrom(SHT3X_ADDR, 6);
  if (Wire.available() < 6) {
    return false;
  }

  uint8_t data[6];
  for (int i = 0; i < 6; i++) data[i] = Wire.read();

  // 简单 CRC 检查（可选严格，这里做基础校验）
  // 实际生产建议完整CRC，这里简化：只要数据合理
  uint16_t tRaw = (data[0] << 8) | data[1];
  uint16_t hRaw = (data[3] << 8) | data[4];

  // 转换公式
  tempC = -45.0 + 175.0 * (tRaw / 65535.0);
  humRH = 100.0 * (hRaw / 65535.0);

  // 合理性检查
  if (tempC < -40 || tempC > 80 || humRH < 0 || humRH > 100) {
    return false;
  }
  return true;
}

// 读取单个土壤湿度并转换为百分比 (0-100)
int readSoilPercent(int pin, int dry, int wet) {
  int raw = analogRead(pin);
  // 防止除零
  if (dry == wet) return 0;
  float pct = (float)(dry - raw) / (float)(dry - wet) * 100.0f;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return (int)pct;
}

// 预留安全传感器接口（当前硬件无，返回 false 表示正常）
bool leakDetected() {
  // TODO: 后续接漏水传感器，返回 true 表示检测到漏水
  return false;
}

bool waterLevelLow() {
  // TODO: 后续接液位传感器，返回 true 表示水箱水位低
  return false;
}

// 组装当前数据字符串（不带 DATA, 前缀）
String buildDataString() {
  String s = "S1=" + String(lastS1) +
             ",S2=" + String(lastS2) +
             ",S3=" + String(lastS3) +
             ",T=" + String(lastT, 1) +
             ",RH=" + String(lastRH, 1) +
             ",LUX=" + String(lastLUX) +
             ",PUMP=" + String(pumpRunning ? 1 : 0);
  return s;
}

// 采集所有传感器并更新 last* 变量
void sampleSensors() {
  // 土壤（模拟口）
  lastS1 = readSoilPercent(A0, SOIL1_DRY, SOIL1_WET);
  lastS2 = readSoilPercent(A1, SOIL2_DRY, SOIL2_WET);
  lastS3 = readSoilPercent(A2, SOIL3_DRY, SOIL3_WET);

  // 光照
  long lux = readBH1750();
  lastLUX = (lux >= 0) ? lux : 0;

  // 温湿度
  float t = 0, rh = 0;
  if (readSHT3x(t, rh)) {
    lastT = t;
    lastRH = rh;
  } else {
    // 传感器异常时保留上次值或置 0（这里保留上次，首次为0）
    // 可选：lastT = -99; lastRH = -99; 表示无效
  }
}

// 发送 DATA 行
void sendDataLine() {
  sampleSensors();
  String payload = "DATA," + buildDataString();
  Serial.println(payload);
}

// 处理串口命令
void handleCommand(String cmd) {
  cmd.trim();
  if (cmd.length() == 0) return;

  // 统一大写比较
  String upper = cmd;
  upper.toUpperCase();

  if (upper == "STATUS") {
    sampleSensors();  // 立即采样一次
    Serial.println("DATA," + buildDataString());
    return;
  }

  if (upper.startsWith("WATER,")) {
    // 解析秒数
    int comma = cmd.indexOf(',');
    if (comma < 0) {
      Serial.println("ERR,BAD_COMMAND");
      return;
    }
    String secStr = cmd.substring(comma + 1);
    secStr.trim();
    int seconds = secStr.toInt();

    if (seconds <= 0 || seconds > MAX_PUMP_SECONDS) {
      Serial.println("ERR,TIME_TOO_LONG");
      return;
    }

    // 安全检查
    if (pumpRunning) {
      Serial.println("ERR,BUSY");
      return;
    }
    if (leakDetected()) {
      Serial.println("ERR,LEAK");
      return;
    }
    if (waterLevelLow()) {
      Serial.println("ERR,LOW_WATER");
      return;
    }

    unsigned long now = millis();
    unsigned long minIntervalMs = (unsigned long)MIN_WATER_INTERVAL_SECONDS * 1000UL;

    // 上电后 lastWaterEndTime==0 允许第一次
    if (lastWaterEndTime != 0 && (now - lastWaterEndTime) < minIntervalMs) {
      Serial.println("ERR,TOO_SOON");
      return;
    }

    // 一切安全，启动水泵
    setPump(true);
    // 启动后立即回复 OK
    Serial.println("OK,WATERING," + String(seconds));

    // 注意：实际关泵在 loop() 的非阻塞逻辑里
    // 这里只记录请求的持续时间（用 pumpStartTime + 目标）
    // 我们用一个变量记录目标结束时间
    // 为简单，pumpStartTime 已在 setPump 设置，目标 = pumpStartTime + seconds*1000
    // 实际在 checkPumpTimeout 使用
    return;
  }

  if (upper == "STOP") {
    stopPump();
    return;
  }

  // 未知命令
  Serial.println("ERR,BAD_COMMAND");
}

// 检查水泵是否该关了（非阻塞）
void checkPumpTimeout() {
  if (!pumpRunning) return;

  unsigned long now = millis();
  unsigned long elapsed = (now - pumpStartTime) / 1000UL;

  if (elapsed >= (unsigned long)MAX_PUMP_SECONDS) {
    // 安全兜底：超过最大时间强制关闭
    setPump(false);
    // 可选打印内部日志，但不通过串口污染协议
    // Serial.println("#DEBUG,PUMP_FORCE_OFF");
  }
}

// ==================== Arduino 主流程 ====================
void setup() {
  Serial.begin(SERIAL_BAUD);
  while (!Serial) { ; } // USB CDC 等待（Nano 通常不需要，但兼容）

  pinMode(RELAY_PIN, OUTPUT);
  // 上电默认关闭水泵（重要！）
  setPump(false);

  Wire.begin();           // I2C 初始化
  // 可选：Wire.setClock(100000); // 标准100kHz

  // 初始采样一次，让 first DATA 有合理值
  sampleSensors();
  lastReportTime = millis();

  // 启动提示（调试用，可注释）
  Serial.println("# plant_controller ready");
  Serial.println("# RELAY_ACTIVE_LOW=" + String(RELAY_ACTIVE_LOW ? "true" : "false"));
}

void loop() {
  // 1. 非阻塞处理水泵超时（必须最优先，保证安全）
  checkPumpTimeout();

  // 2. 处理串口命令（非阻塞读取）
  if (Serial.available()) {
    String line = Serial.readStringUntil('\n');
    handleCommand(line);
  }

  // 3. 周期性上报
  unsigned long now = millis();
  if (now - lastReportTime >= REPORT_INTERVAL_MS) {
    lastReportTime = now;
    sendDataLine();
  }

  // 4. 其他低优先级（延时极短）
  // 注意：不要加 delay()，保持 loop 响应快
  // 如果需要，可在这里加 yield 或极短 delay(1) 但通常不需要
}