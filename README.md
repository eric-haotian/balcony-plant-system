# 阳台植物监测与自动浇水控制系统

完整的一套「上位机 + Arduino 下位机」方案，用于阳台/室内多盆植物的土壤湿度、光照、温湿度监测，并通过继电器安全控制 USB 水泵自动/手动浇水。

- **上位机**：Python + Flask (Web Dashboard)
- **下位机**：Arduino Nano（独立安全判断，绝不让上位机直接控制水泵）
- **后续扩展**：预留液位 + 漏水传感器接口
- **外网访问**：通过 Cloudflare Tunnel 映射到 `plant.haotianblog.com`

## 硬件结构

### 上位机
- 工控机（或树莓派 / mini PC）
- 通过 USB 串口连接 Arduino Nano
- 运行 Python 程序：读取数据 → SQLite 存库 → 本地 Web Dashboard（默认监听 `127.0.0.1:8080`）

### 下位机
- Arduino Nano
- 负责采集全部传感器 + 继电器控制 + **所有安全逻辑**
- 工控机只能发「请求」，Arduino 自己决定是否允许开泵

### 传感器
| 传感器       | 型号          | 接口          | 引脚                  |
|--------------|---------------|---------------|-----------------------|
| 土壤湿度1    | 电容式        | 模拟          | A0                    |
| 土壤湿度2    | 电容式        | 模拟          | A1                    |
| 土壤湿度3    | 电容式        | 模拟          | A2                    |
| 光照         | BH1750        | I2C           | A4 (SDA) / A5 (SCL)   |
| 空气温湿度   | SHT30 / SHT31 | I2C           | A4 (SDA) / A5 (SCL)   |

### 执行器
- **USB 水泵**（5V）
- **5V 单路继电器模块**（低电平触发常见）
  - Relay IN → Arduino **D8**
  - 使用 **常开 (NO)** 触点串在 USB 水泵 **5V 正极**
  - **默认必须关闭**（上电即关）

> **安全警告**：水泵绝对不能直接由 Arduino 引脚供电！必须经过继电器 + 外部 5V 电源（USB 供电）。

## Arduino 引脚分配（完整）

```
Arduino Nano
+----------------------------------+
| D8  → 继电器 IN (水泵)            |
| A0  → 土壤湿度1                   |
| A1  → 土壤湿度2                   |
| A2  → 土壤湿度3                   |
| A4  → I2C SDA (BH1750 + SHT3x)    |
| A5  → I2C SCL (BH1750 + SHT3x)    |
| 5V / GND / VIN 按需接线           |
+----------------------------------+
```

## 串口通信协议（115200 baud）

### Arduino → 上位机（每 5 秒自动发送 + 命令响应）
```
DATA,S1=34,S2=48,S3=41,T=26.8,RH=52.1,LUX=18500,PUMP=0
```

字段说明：
- `S1/S2/S3`：土壤湿度百分比（0~100）
- `T`：温度 ℃
- `RH`：相对湿度 %
- `LUX`：光照 lux
- `PUMP`：0=关闭，1=运行中

### 上位机 → Arduino
| 命令          | 说明                     | Arduino 回复示例                  |
|---------------|--------------------------|-----------------------------------|
| `STATUS`      | 请求立即返回当前数据     | `DATA,S1=...`                     |
| `WATER,5`     | 请求开泵 5 秒（≤10）     | `OK,WATERING,5` 或 `ERR,TOO_SOON` |
| `STOP`        | 立即停止水泵             | `OK,STOPPED`                      |

拒绝原因（`ERR,REASON`）：
- `BAD_COMMAND` - 格式错误
- `TIME_TOO_LONG` - 请求时间 > 10 秒
- `TOO_SOON` - 两次浇水间隔 < 10 分钟
- `LEAK` - 检测到漏水（预留）
- `LOW_WATER` - 水箱水位低（预留）
- `BUSY` - 水泵正在运行
- `NO_RESPONSE` / `SERIAL_CLOSED` - 上位机侧

## Arduino 安全逻辑（核心）

Arduino **完全独立** 判断：
1. 上电默认关闭水泵
2. 单次最长 10 秒（硬编码 `MAX_PUMP_SECONDS`）
3. 两次浇水最小间隔 600 秒（10 分钟）
4. 使用 `millis()` 非阻塞计时 + 兜底强制关泵
5. 任何异常命令、时间超长、太频繁、未来传感器异常 → 拒绝
6. 预留 `leakDetected()` / `waterLevelLow()` 接口（当前返回 `false`）

**即使上位机被黑或程序崩溃，水泵也不会失控。**

## 土壤湿度标定

Arduino 代码顶部有每路独立的干/湿值：

```cpp
#define SOIL1_DRY 850
#define SOIL1_WET 300
// 同理 SOIL2 / SOIL3
```

计算公式（电容式越湿 ADC 越低）：
```cpp
moisture = (dry - raw) / (dry - wet) * 100   // 限制 0~100
```

### 如何重新标定（推荐步骤）

1. 把传感器插在**完全干的土**里（或悬空在空气中），等待数值稳定，记录 `Serial` 打印的 raw ADC（可临时修改代码打印 raw）。
2. 把传感器插在**充分湿透的水或湿土**里，等待稳定，记录 raw。
3. 把 `DRY` 设为干土值，`WET` 设为湿土值。
4. 重新上传 Arduino。

**建议每种土壤/花盆单独标定一次**，不同传感器之间也会有差异。

默认值 `850/300` 是常见电容式传感器的经验值，实际使用前**必须重新标定**。

## 项目目录结构

```
plant/
├── arduino/
│   └── plant_controller/
│       └── plant_controller.ino
├── server/
│   ├── app.py
│   ├── requirements.txt
│   ├── plant.db                 # 运行后自动生成
│   ├── templates/
│   │   ├── index.html
│   │   └── login.html
│   └── static/
│       └── style.css
├── README.md
└── .gitignore
```

## 快速开始

### 1. 安装 Python 依赖

```bash
cd server
python3 -m venv venv
source venv/bin/activate          # Windows: venv\Scripts\activate
pip install -r requirements.txt
```

### 2. 上传 Arduino 程序

1. 用 Arduino IDE 打开 `arduino/plant_controller/plant_controller.ino`
2. 选择板子 **Arduino Nano**，处理器选 **ATmega328P (Old Bootloader)**（常见）
3. 选择正确的串口
4. 上传

首次上传后打开串口监视器（115200），应该能看到每 5 秒的 `DATA,...` 行。

### 3. 运行上位机

```bash
cd server
# 推荐方式（设置环境变量）
SERIAL_PORT=/dev/ttyUSB0 \
PLANT_USER=admin \
PLANT_PASSWORD=你的强密码 \
python app.py
```

常用环境变量：
- `SERIAL_PORT`：指定串口（macOS 常为 `/dev/tty.usbserial-XXXX` 或 `/dev/ttyUSB0`）
- `SERIAL_BAUD`：默认 115200
- `WEB_HOST` / `WEB_PORT`：默认 `127.0.0.1:8080`
- `PLANT_USER` / `PLANT_PASSWORD`：登录账号（**必须修改默认密码**）

程序会自动尝试发现串口（如果没指定 `SERIAL_PORT`）。

访问：http://127.0.0.1:8080

### 4. 配置 Cloudflare Tunnel（外网访问）

1. 安装 `cloudflared`
2. 登录并创建 Tunnel：
   ```bash
   cloudflared tunnel login
   cloudflared tunnel create plant-monitor
   cloudflared tunnel route dns plant-monitor plant.haotianblog.com
   ```
3. 运行（推荐用 systemd / launchd）：
   ```bash
   cloudflared tunnel run --url http://127.0.0.1:8080 plant-monitor
   ```
4. 即可通过 `https://plant.haotianblog.com` 访问（注意仍受登录保护）

## 常见问题

**Q: 串口打不开 / 权限拒绝？**
- Linux/macOS：`sudo usermod -aG dialout $USER` 然后重新登录
- macOS 可能需要允许「输入监控」权限

**Q: 土壤湿度一直是 0% 或 100%？**
- 必须重新标定 `DRY` / `WET` 值（见上文）

**Q: 想加自动浇水规则？**
- 当前版本只提供手动按钮 + Arduino 安全层
- 后续可在 Python 侧增加规则（当 S1<30 且 10 分钟内没浇过 → 请求 WATER），但最终仍由 Arduino 批准

**Q: 水泵一直不关？**
- Arduino 有双重保护（请求时长 + millis 兜底 10s 强制关）
- 检查继电器是否接反、是否用了 NO 触点

## 安全注意事项（必读）

1. **水泵必须走继电器**，Arduino 引脚只能控制继电器线圈，**绝对不能直接给水泵供电**。
2. 继电器模块建议单独用一个 5V 电源（或与 Arduino 共地但大电流走继电器）。
3. 生产环境一定要修改默认登录密码。
4. 建议加上 UPS 或至少良好电源，避免突然断电导致状态不一致。
5. 未来加入漏水/液位传感器后，`leakDetected()` 返回 true 时所有浇水请求会被拒绝。

## 扩展计划（预留接口）

- `leakDetected()` → 漏水传感器（数字输入）
- `waterLevelLow()` → 液位传感器
- 增加更多继电器（多路浇水）
- Python 侧规则引擎 + 定时任务
- 历史数据导出 / 告警推送

## 许可证

自用项目，随意参考。

---

有问题欢迎提 Issue 或直接修改代码后 PR。保持 Arduino 端的「绝对安全」是本项目的核心原则。
