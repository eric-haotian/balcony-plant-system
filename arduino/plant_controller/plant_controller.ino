/**
 * plant_controller.ino
 * 阳台植物监测与自动浇水控制系统 - Arduino Nano 下位机
 *
 * 【硬件更新说明】
 * 土壤湿度传感器：每个模块有 2 个输出
 *   - AO (模拟信号) → 用于计算 0-100% 湿度（需标定）
 *   - DO (开关/数字信号) → 比较器输出，阈值由模块电位器调节
 * 光线传感器：同上，AO + DO（光敏电阻 + 比较器模块）
 * 温湿度：DHT11 模块（单总线数字）
 *
 * 硬件连接（实际双输出 + DHT11）：
 * - 土壤1: AO→A0 , DO→D2
 * - 土壤2: AO→A1 , DO→D3
 * - 土壤3: AO→A2 , DO→D4
 * - 光照 : AO→A3 , DO→D5
 * - DHT11: DATA→D6   （必须在 D6 与 5V 之间接 4.7k~10kΩ 上拉电阻！）
 * - 继电器 IN: D8 (控制 USB 水泵 5V 正极 via 继电器 NO 触点)
 *
 * 串口协议 (115200 baud)：【协议格式不变】
 * 上行 (Arduino -> PC，每5秒自动 + 响应命令)：
 *   DATA,S1=xx,S2=yy,S3=zz,T=aa,RH=bb,LUX=cc,PUMP=0/1
 *   注意：LUX 字段现在是光线 AO 模拟原始值 (0~1023)，非真实 lux 单位。
 *   示例：DATA,S1=34,S2=48,S3=41,T=26.8,RH=52.1,LUX=712,PUMP=0
 * 下行 (PC -> Arduino)：
 *   STATUS          -> 返回当前 DATA 行
 *   WATER,5         -> 请求浇水N秒 (N<=10)
 *   STOP            -> 立即停泵
 *
 * 安全机制（Arduino 独立判断）：
 * - 默认上电水泵关闭
 * - 单次最长 MAX_PUMP_SECONDS
 * - 两次最小间隔 MIN_WATER_INTERVAL_SECONDS
 * - 命令异常 / 超长 / 太频繁 / 传感器异常 均拒绝
 * - 使用 millis() 非阻塞计时，确保最终一定关泵
 *
 * 预留接口（后续硬件扩展）：
 *   bool leakDetected();
 *   bool waterLevelLow();
 *
 * 编译依赖：标准 Arduino 核心（Arduino.h），无需安装任何额外库。
 *   DHT11 使用软件时序读取（函数内实现）。
 */

// 无需额外 #include，Arduino 构建系统会自动处理核心

// ==================== 配置常量 ====================
#define SERIAL_BAUD 115200
#define REPORT_INTERVAL_MS 5000UL   // 每5秒上报一次

// 继电器配置：大多数5V单路继电器模块为低电平触发
#define RELAY_ACTIVE_LOW true
#define RELAY_PIN 8

// 水泵安全参数
#define MAX_PUMP_SECONDS 10
#define MIN_WATER_INTERVAL_SECONDS 600

// 土壤湿度标定值（需实测干/湿标定 AO 引脚）
// 模块 AO 特性通常：干 → ADC 高，湿 → ADC 低
// moisture% = (dry - raw) / (dry - wet) * 100
#define SOIL1_DRY 850
#define SOIL1_WET 300
#define SOIL2_DRY 850
#define SOIL2_WET 300
#define SOIL3_DRY 850
#define SOIL3_WET 300

// ==================== 引脚定义（根据实际双输出传感器调整） ====================
// 土壤湿度模块（AO 模拟 + DO 开关）
#define SOIL1_AO A0
#define SOIL1_DO 2
#define SOIL2_AO A1
#define SOIL2_DO 3
#define SOIL3_AO A2
#define SOIL3_DO 4

// 光线传感器模块（AO 模拟 + DO 开关）—— 与土壤模块类似
#define LIGHT_AO A3
#define LIGHT_DO 5

// DHT11 温湿度模块（单数据线）
#define DHT11_PIN 6

// 继电器保持 D8

// ==================== 全局状态 ====================
bool pumpRunning = false;
unsigned long pumpStartTime = 0;
unsigned long lastWaterEndTime = 0;   // 上次浇水结束时间（用于间隔检查）
unsigned long lastReportTime = 0;

int lastS1 = 0, lastS2 = 0, lastS3 = 0;
float lastT = 0, lastRH = 0;
int lastLUX = 0;   // 现在存放光线 AO 原始值 0~1023

// 可选：缓存数字开关状态（当前未加入 DATA 协议，可后续扩展）
int lastSoil1DO = 0, lastSoil2DO = 0, lastSoil3DO = 0;
int lastLightDO = 0;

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

// ==================== DHT11 读取（纯软件时序，无需库） ====================
// 返回 true 表示成功读取，temp/hum 通过引用返回
// DHT11 典型：温度 0~50℃，湿度 20~90%，精度有限
bool readDHT11(uint8_t pin, float &temperature, float &humidity) {
  uint8_t bits[5] = {0};
  uint8_t cnt = 7;
  uint8_t idx = 0;

  // 1. 发送起始信号（主机拉低至少 18ms）
  pinMode(pin, OUTPUT);
  digitalWrite(pin, LOW);
  delay(18);
  digitalWrite(pin, HIGH);
  delayMicroseconds(40);
  pinMode(pin, INPUT);

  // 2. 等待 DHT11 响应（低 80us + 高 80us）
  unsigned long t = micros();
  // 等待变低（响应开始）
  while (digitalRead(pin) == HIGH) {
    if (micros() - t > 10000) return false; // 超时
  }
  t = micros();
  // 等待变高
  while (digitalRead(pin) == LOW) {
    if (micros() - t > 10000) return false;
  }
  t = micros();
  // 等待变低（准备发数据）
  while (digitalRead(pin) == HIGH) {
    if (micros() - t > 10000) return false;
  }

  // 3. 读取 40 bit 数据 (5字节)
  // 关键时序：高电平 > ~40us 为 1，否则为 0
  noInterrupts();  // 关闭中断保证时序
  for (int i = 0; i < 40; i++) {
    t = micros();
    while (digitalRead(pin) == LOW) {
      if (micros() - t > 10000) { interrupts(); return false; }
    }
    unsigned long highStart = micros();
    while (digitalRead(pin) == HIGH) {
      if (micros() - highStart > 10000) { interrupts(); return false; }
    }
    unsigned long highDur = micros() - highStart;

    if (highDur > 40) {  // bit = 1
      bits[idx] |= (1 << cnt);
    }

    if (cnt == 0) {
      cnt = 7;
      idx++;
    } else {
      cnt--;
    }
  }
  interrupts();

  // 4. 校验和
  uint8_t sum = bits[0] + bits[1] + bits[2] + bits[3];
  if (bits[4] != (sum & 0xFF)) {
    return false;
  }

  // 5. 解析 (DHT11 通常整数部分在 [0][2]，小数在 [1][3]，很多模块 [1][3] 为 0)
  humidity    = bits[0] + bits[1] * 0.1f;
  temperature = bits[2] + bits[3] * 0.1f;

  // 简单合理性检查
  if (humidity < 0 || humidity > 100 || temperature < -10 || temperature > 60) {
    return false;
  }
  return true;
}

// 读取单个土壤湿度 AO 并转换为百分比 (0-100)
// 公式适用于大多数带 AO 的土壤模块（干高湿低）
int readSoilPercent(int pin, int dry, int wet) {
  int raw = analogRead(pin);
  if (dry == wet) return 0;
  float pct = (float)(dry - raw) / (float)(dry - wet) * 100.0f;
  if (pct < 0) pct = 0;
  if (pct > 100) pct = 100;
  return (int)pct;
}

// 读取光线 AO 原始值（0-1023）。如需百分比或映射可在此处理。
int readLightAnalog() {
  return analogRead(LIGHT_AO);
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
// 协议保持不变：LUX 字段现在存放光线模拟原始值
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
  // 土壤 AO（模拟）
  lastS1 = readSoilPercent(SOIL1_AO, SOIL1_DRY, SOIL1_WET);
  lastS2 = readSoilPercent(SOIL2_AO, SOIL2_DRY, SOIL2_WET);
  lastS3 = readSoilPercent(SOIL3_AO, SOIL3_DRY, SOIL3_WET);

  // 同时读取 DO 状态（比较器输出），当前仅缓存，可用于未来报警或额外字段
  lastSoil1DO = digitalRead(SOIL1_DO);
  lastSoil2DO = digitalRead(SOIL2_DO);
  lastSoil3DO = digitalRead(SOIL3_DO);

  // 光照 AO（模拟原始值 0~1023）
  lastLUX = readLightAnalog();
  lastLightDO = digitalRead(LIGHT_DO);

  // 温湿度 - DHT11
  float t = 0, rh = 0;
  if (readDHT11(DHT11_PIN, t, rh)) {
    lastT = t;
    lastRH = rh;
  }
  // 失败则保留上次值（首次为 0）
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

  // 所有数字输入（DO + DHT）
  pinMode(SOIL1_DO, INPUT);
  pinMode(SOIL2_DO, INPUT);
  pinMode(SOIL3_DO, INPUT);
  pinMode(LIGHT_DO, INPUT);
  pinMode(DHT11_PIN, INPUT);   // DHT11 建议外部加 4.7k~10k 上拉电阻到 5V

  // 上电默认关闭水泵（重要！）
  setPump(false);

  // 初始采样一次，让 first DATA 有合理值
  // 注意：DHT11 上电后第一次读取有时需要等 1~2 秒，这里首次可能失败会保留 0
  sampleSensors();
  lastReportTime = millis();

  // 启动提示（调试用，可注释）
  Serial.println("# plant_controller ready (AO+DO soil/light + DHT11)");
  Serial.println("# RELAY_ACTIVE_LOW=" + String(RELAY_ACTIVE_LOW ? "true" : "false"));
  Serial.println("# Pins: Soils AO=A0-2 DO=D2-4, Light AO=A3 DO=D5, DHT11=D6, Relay=D8");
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
}