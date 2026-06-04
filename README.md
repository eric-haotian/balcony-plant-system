# 阳台植物监测与自动浇水控制系统

[![GitHub](https://img.shields.io/badge/GitHub-zhonghaotian%2Fbalcony--plant--system-blue?logo=github)](https://github.com/zhonghaotian/balcony-plant-system)

完整的一套「上位机 + Arduino 下位机」方案，用于阳台/室内多盆植物的土壤湿度（带 AO+DO）、光照（带 AO+DO）、温湿度（DHT11）监测，并通过继电器安全控制 USB 水泵自动/手动浇水。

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

### 传感器（实际硬件）
每个土壤和光线传感器模块均有两个输出引脚（常见 LM393 比较器模块）：

| 传感器       | 类型             | 输出引脚                  | Arduino 连接          |
|--------------|------------------|---------------------------|-----------------------|
| 土壤湿度1    | 带 AO+DO 模块    | AO(模拟) + DO(开关)       | AO→A0, DO→D2          |
| 土壤湿度2    | 带 AO+DO 模块    | AO(模拟) + DO(开关)       | AO→A1, DO→D3          |
| 土壤湿度3    | 带 AO+DO 模块    | AO(模拟) + DO(开关)       | AO→A2, DO→D4          |
| 光照         | 光敏电阻+比较器  | AO(模拟) + DO(开关)       | AO→A3, DO→D5          |
| 空气温湿度   | DHT11 模块       | 单数据线 (数字)           | DATA→D6                |

- **AO**：模拟量输出，用于计算精确百分比（土壤）或相对光强（光照）
- **DO**：数字开关输出，阈值由模块上的蓝色电位器调节（可用于简单干/湿或亮/暗判断）
- **DHT11**：单总线，精度较低（温度 ±2℃，湿度 ±5%RH），但接线简单

**重要**：DHT11 的 DATA 引脚**必须接 4.7kΩ~10kΩ 上拉电阻到 5V**，否则读取极不稳定。

### 执行器
- **USB 水泵**（5V）
- **5V 单路继电器模块**（低电平触发常见）
  - Relay IN → Arduino **D8**
  - 使用 **常开 (NO)** 触点串在 USB 水泵 **5V 正极**
  - **默认必须关闭**（上电即关）

> **安全警告**：水泵绝对不能直接由 Arduino 引脚供电！必须经过继电器 + 外部 5V 电源（USB 供电）。

## Arduino 引脚分配（完整，匹配你的双输出传感器）

```
Arduino Nano
+---------------------------------------------+
| D8       → 继电器 IN (水泵控制)              |
| A0       → 土壤1 AO (模拟湿度)               |
| A1       → 土壤2 AO                         |
| A2       → 土壤3 AO                         |
| D2       → 土壤1 DO (开关信号)               |
| D3       → 土壤2 DO                         |
| D4       → 土壤3 DO                         |
| A3       → 光照 AO (模拟光强)                |
| D5       → 光照 DO (开关信号)                |
| D6       → DHT11 DATA (单总线，需上拉电阻)   |
| 5V/GND   → 各传感器供电 + DHT11 上拉电阻    |
+---------------------------------------------+
```

**DHT11 上拉电阻**：在 DHT11 DATA (D6) 与 5V 之间接一个 4.7kΩ ~ 10kΩ 电阻（强烈推荐）。
所有 GND 共地，VCC 接 Arduino 5V（或单独稳压 5V）。

## 串口通信协议（115200 baud）

### Arduino → 上位机（每 5 秒自动发送 + 命令响应）
```
DATA,S1=34,S2=48,S3=41,T=26.8,RH=52.1,LUX=712,PUMP=0
```

字段说明：
- `S1/S2/S3`：土壤湿度百分比（0~100），**由 AO 模拟值 + 标定计算得到**
- `T`：温度 ℃（来自 DHT11）
- `RH`：相对湿度 %（来自 DHT11）
- `LUX`：**当前为光照传感器 AO 模拟原始值 (0~1023)**，非真实 lux（光敏模块特性）
- `PUMP`：0=关闭，1=运行中

> 协议格式保持不变，Dashboard 已调整显示为“光照 (模拟) / raw”。如果你后续换成 BH1750 等数字光照计，可以在 Arduino 端把 LUX 字段改回真实 lux 值。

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

## 土壤湿度标定（针对 AO 模拟输出）

你的土壤传感器模块的 **AO** 引脚输出模拟电压，Arduino 通过 `analogRead` 获取 raw 值（0~1023）。标定逻辑完全基于 AO。

Arduino 代码顶部有每路独立的干/湿值（仅用于 AO 计算百分比）：

```cpp
#define SOIL1_DRY 850
#define SOIL1_WET 300
// 同理 SOIL2 / SOIL3
```

计算公式（大多数带 AO 的土壤模块：干土 ADC 高，湿土 ADC 低）：
```cpp
moisture = (dry - raw) / (dry - wet) * 100   // 限制 0~100
```

### 如何重新标定 AO（推荐步骤）

1. 把传感器探头插在**完全干的土**（或空气中干燥状态），等待数值稳定。
2. 打开 Arduino 串口监视器（115200），观察 `DATA,S1=...` 里的 S1，或临时在代码里 `Serial.print(raw);` 打印 AO raw。
3. 记录此时的 raw ADC 作为该传感器的 `DRY` 值。
4. 把探头插在**充分浇透水的湿土或水中**，等待稳定，记录 raw 作为 `WET` 值。
5. 修改 .ino 顶部的对应 `SOILx_DRY / SOILx_WET`，重新上传。
6. 重复对 2、3 号传感器。

**注意**：
- **DO 开关信号** 的阈值是独立调节的：模块上蓝色电位器（pot）顺时针/逆时针旋转可改变 DO 触发点（不影响 AO 和百分比计算）。
- 建议**每盆土 + 每个传感器单独标定一次**，因为探头、土质、插入深度都会影响。
- 默认 `850/300` 是常见模块经验值，**必须根据你的实际传感器重新标定**，否则百分比会严重失真。

光照传感器的 AO 目前直接上报原始值（0~1023），如需换算成 0-100% 亮度或 lux 近似值，可在 Arduino `readLightAnalog()` 里加映射逻辑。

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

## Ubuntu 24.04 工控机部署指南（推荐）

上位机是 Ubuntu 24.04（或 24.10），以下是针对 Ubuntu 的完整适配步骤。

### 0. 准备工作（强烈建议先做）

```bash
# 更新系统
sudo apt update && sudo apt upgrade -y

# 安装必要工具（Python venv + 串口调试）
sudo apt install -y python3-venv python3-pip python3-serial minicom

# 查看当前用户所属组（后面会用到）
groups
```

### 1. 给当前用户添加串口权限（最重要！）

Ubuntu 24.04 上访问 `/dev/ttyUSB0` 或 `/dev/ttyACM0` **必须** 属于 `dialout` 组，否则会出现 `Permission denied`。

```bash
sudo usermod -aG dialout $USER
```

**执行完后必须完全退出登录并重新登录**（ssh 的话重新 ssh 一次，或者重启工控机）。

验证是否生效：
```bash
groups | grep dialout
# 应该能看到 dialout
```

常见串口设备：
- CH340/CP2102 等克隆芯片 → 通常是 `/dev/ttyUSB0`
- 某些 Arduino Nano 官方或 CDC 设备 → `/dev/ttyACM0`

查看当前可用串口：
```bash
ls -l /dev/ttyUSB* /dev/ttyACM* 2>/dev/null || echo "暂无"
dmesg | grep -i tty | tail -10
lsusb
```

### 2. 安装 Python 依赖

```bash
cd server
python3 -m venv venv
source venv/bin/activate
pip install -r requirements.txt
```

### 3. 上传 Arduino 程序（在你的开发电脑或工控机上均可）

（步骤同下文“Arduino 上传”，此处不再重复）

上传后在工控机上可以用 `minicom` 快速验证：

```bash
# 替换成你的实际串口
sudo minicom -D /dev/ttyUSB0 -b 115200
# 按 Ctrl+A 然后 Z 进入菜单，设置本地回显等
# 应该能看到 DATA,... 行
# 退出：Ctrl+A 然后 X
```

### 4. 运行上位机（推荐方式）

```bash
cd server
source venv/bin/activate

# 方式一：显式指定串口（最稳妥）
SERIAL_PORT=/dev/ttyUSB0 \
PLANT_USER=admin \
PLANT_PASSWORD=请修改为强密码 \
python app.py

# 方式二：让程序自动探测（需 dialout 权限已生效）
SERIAL_PORT= \
PLANT_USER=admin \
PLANT_PASSWORD=请修改为强密码 \
python app.py
```

程序启动时会打印 Linux 检测信息和候选串口。

访问 http://127.0.0.1:8080 登录即可看到 Dashboard。

### 5. 配置为 systemd 服务（后台常驻，推荐生产用法）

创建服务文件：

```bash
sudo tee /etc/systemd/system/plant-monitor.service > /dev/null << 'EOF'
[Unit]
Description=Plant Balcony Monitor Server
After=network.target

[Service]
Type=simple
User=你的用户名          # ← 改成你的 Ubuntu 用户名
WorkingDirectory=/home/你的用户名/plant/server     # ← 改成实际路径
Environment="SERIAL_PORT=/dev/ttyUSB0"
Environment="PLANT_USER=admin"
Environment="PLANT_PASSWORD=你的强密码"
Environment="WEB_HOST=127.0.0.1"
Environment="WEB_PORT=8080"
ExecStart=/home/你的用户名/plant/server/venv/bin/python app.py
Restart=always
RestartSec=5

[Install]
WantedBy=multi-user.target
EOF
```

然后启用：

```bash
sudo systemctl daemon-reload
sudo systemctl enable plant-monitor
sudo systemctl start plant-monitor
sudo systemctl status plant-monitor
```

查看日志：
```bash
journalctl -u plant-monitor -f
```

### 6. 配置 Cloudflare Tunnel（外网）

Ubuntu 推荐使用官方 deb 或二进制：

```bash
# 方式一：官方仓库（推荐）
curl -L https://pkg.cloudflare.com/cloudflared-pubkey.gpg | sudo gpg --dearmor -o /usr/share/keyrings/cloudflare-archive-keyring.gpg
echo "deb [signed-by=/usr/share/keyrings/cloudflare-archive-keyring.gpg] https://pkg.cloudflare.com/cloudflared $(lsb_release -cs) main" | sudo tee /etc/apt/sources.list.d/cloudflared.list
sudo apt update
sudo apt install -y cloudflared
```

创建 tunnel 并运行（或同样做成 systemd 服务）。

---

访问：http://127.0.0.1:8080 （或通过 Cloudflare Tunnel 映射后的域名）

常用环境变量（所有系统通用）：
- `SERIAL_PORT`：显式指定串口（Ubuntu 推荐 `/dev/ttyUSB0` 或 `/dev/ttyACM0`）
- `SERIAL_BAUD`：默认 115200
- `WEB_HOST` / `WEB_PORT`：默认 `127.0.0.1:8080`
- `PLANT_USER` / `PLANT_PASSWORD`：登录账号（**必须修改默认密码**）

程序会自动尝试发现串口（如果没指定 `SERIAL_PORT`）。

### 7. 配置 Cloudflare Tunnel（外网访问）

详见上面「Ubuntu 24.04 工控机部署指南」第 6 步。

经典命令（通用）：
```bash
cloudflared tunnel login
cloudflared tunnel create plant-monitor
cloudflared tunnel route dns plant-monitor plant.haotianblog.com
cloudflared tunnel run --url http://127.0.0.1:8080 plant-monitor
```

## 常见问题

**Q: 串口打不开 / 权限拒绝？（Ubuntu 最常见）**
- 必须执行：`sudo usermod -aG dialout $USER`
- **执行后必须完全退出登录并重新登录**（ssh 也要重新连）
- 验证：`groups | grep dialout`
- 详细步骤见上方「Ubuntu 24.04 工控机部署指南」第 1 步
- 其他 Linux/macOS 类似，但 Ubuntu 24.04 权限管理更严格

**快速查看串口**：
```bash
ls /dev/ttyUSB* /dev/ttyACM* 2>/dev/null
dmesg | grep -i "tty\|usb" | tail -5
```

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
