#!/usr/bin/env python3
"""
plant server - 阳台植物监测与自动浇水上位机
- 串口读取 Arduino 数据
- SQLite 持久化
- Flask Web Dashboard (127.0.0.1:8080)
- 简单登录保护 (PLANT_USER / PLANT_PASSWORD)
- 所有浇水控制必须经过 Arduino 安全判断

运行（Ubuntu 推荐）：
  cd server
  python3 -m venv venv
  source venv/bin/activate
  pip install -r requirements.txt

  # 显式指定串口（强烈推荐）
  SERIAL_PORT=/dev/ttyUSB0 \
  PLANT_USER=admin \
  PLANT_PASSWORD=你的强密码 \
  python app.py

  # 或让程序自动探测（需先解决 dialout 权限）
"""

import os
import sys
import time
import sqlite3
import threading
import queue
import json
import datetime
import platform
from dataclasses import dataclass, asdict
from typing import Optional, Dict, Any, List

from flask import (
    Flask, request, jsonify, render_template, redirect, url_for,
    session, flash, g
)
import serial
from serial.tools import list_ports

# ==================== 配置 ====================
DB_PATH = os.path.join(os.path.dirname(__file__), "plant.db")
SERIAL_PORT = os.environ.get("SERIAL_PORT", "").strip()
SERIAL_BAUD = int(os.environ.get("SERIAL_BAUD", "115200"))
WEB_HOST = os.environ.get("WEB_HOST", "127.0.0.1")
WEB_PORT = int(os.environ.get("WEB_PORT", "8080"))

# 登录账号
DEFAULT_USER = "admin"
DEFAULT_PASS = "change-me"
PLANT_USER = os.environ.get("PLANT_USER", DEFAULT_USER)
PLANT_PASSWORD = os.environ.get("PLANT_PASSWORD", DEFAULT_PASS)

# 历史数据保留
HISTORY_HOURS_DEFAULT = 24
MAX_HISTORY_POINTS = 2000  # 前端采样限制

# 串口重连参数
RECONNECT_DELAY = 3.0

# Flask
app = Flask(__name__)
app.secret_key = os.environ.get("FLASK_SECRET_KEY", os.urandom(24).hex())
app.config["SESSION_COOKIE_HTTPONLY"] = True
app.config["PERMANENT_SESSION_LIFETIME"] = datetime.timedelta(days=7)

# ==================== 全局状态 ====================
@dataclass
class LatestData:
    ts: float = 0.0
    s1: int = 0
    s2: int = 0
    s3: int = 0
    t: float = 0.0
    rh: float = 0.0
    lux: int = 0
    pump: int = 0   # 0/1
    connected: bool = False
    last_error: str = ""

latest = LatestData()
latest_lock = threading.Lock()

response_queue: queue.Queue = queue.Queue(maxsize=10)
serial_thread: Optional[threading.Thread] = None
ser: Optional[serial.Serial] = None
ser_lock = threading.Lock()
stop_event = threading.Event()

# ==================== 数据库 ====================
def get_db():
    """获取线程安全的 sqlite 连接"""
    if "db" not in g:
        g.db = sqlite3.connect(DB_PATH, timeout=10, check_same_thread=False)
        g.db.row_factory = sqlite3.Row
    return g.db

@app.teardown_appcontext
def close_db(exception):
    db = g.pop("db", None)
    if db is not None:
        db.close()

def init_db():
    """初始化数据库表"""
    conn = sqlite3.connect(DB_PATH)
    cur = conn.cursor()
    cur.execute("""
        CREATE TABLE IF NOT EXISTS readings (
            id INTEGER PRIMARY KEY AUTOINCREMENT,
            ts REAL NOT NULL,
            s1 INTEGER,
            s2 INTEGER,
            s3 INTEGER,
            t REAL,
            rh REAL,
            lux INTEGER,
            pump INTEGER
        )
    """)
    cur.execute("CREATE INDEX IF NOT EXISTS idx_readings_ts ON readings(ts)")
    conn.commit()
    conn.close()
    print(f"[DB] Initialized at {DB_PATH}")

def insert_reading(data: Dict[str, Any]):
    """插入一条传感器读数"""
    conn = sqlite3.connect(DB_PATH, timeout=5)
    try:
        cur = conn.cursor()
        cur.execute("""
            INSERT INTO readings (ts, s1, s2, s3, t, rh, lux, pump)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?)
        """, (
            data.get("ts", time.time()),
            data.get("s1", 0),
            data.get("s2", 0),
            data.get("s3", 0),
            data.get("t", 0),
            data.get("rh", 0),
            data.get("lux", 0),
            data.get("pump", 0),
        ))
        conn.commit()
    finally:
        conn.close()

def query_history(hours: int = 24) -> List[Dict[str, Any]]:
    """查询最近N小时数据，用于图表"""
    since = time.time() - hours * 3600
    conn = sqlite3.connect(DB_PATH, timeout=5)
    try:
        cur = conn.cursor()
        cur.execute("""
            SELECT ts, s1, s2, s3, t, rh, lux, pump
            FROM readings
            WHERE ts >= ?
            ORDER BY ts ASC
            LIMIT ?
        """, (since, MAX_HISTORY_POINTS))
        rows = cur.fetchall()
        result = []
        for r in rows:
            result.append({
                "ts": r[0],
                "s1": r[1], "s2": r[2], "s3": r[3],
                "t": r[4], "rh": r[5], "lux": r[6], "pump": r[7]
            })
        return result
    finally:
        conn.close()

# ==================== 串口处理 ====================
def find_serial_port() -> Optional[str]:
    """尝试自动发现可能的 Arduino / USB 串口（针对 Ubuntu/Linux 优化）"""
    ports = list_ports.comports()
    if not ports:
        return None

    candidates = []
    linux_ttyacm = []
    linux_ttyusb = []

    for p in ports:
        desc = (p.description or "").lower()
        dev = (p.device or "").lower()

        # 常见 Arduino Nano 克隆（CH340、CP210x 等在 Ubuntu 上非常普遍）
        is_arduino_like = any(k in desc for k in [
            "arduino", "nano", "ch340", "cp210", "ftdi",
            "usb serial", "silicon labs", "prolific", "wch"
        ])

        is_linux_acm = "ttyacm" in dev      # 常用于 CDC ACM 设备
        is_linux_usb = "ttyusb" in dev      # CH340/CP2102 等最常见

        if is_arduino_like:
            candidates.append(p.device)
        elif is_linux_acm:
            linux_ttyacm.append(p.device)
        elif is_linux_usb:
            linux_ttyusb.append(p.device)
        elif "cu.usb" in dev or "cu.wch" in dev:  # macOS
            candidates.append(p.device)

    # Ubuntu/Linux 优先级：ttyACM（更标准） > ttyUSB（克隆芯片常见）
    if linux_ttyacm:
        candidates.extend(sorted(linux_ttyacm))
    if linux_ttyusb:
        candidates.extend(sorted(linux_ttyusb))

    if candidates:
        # 去重并保持顺序
        seen = set()
        unique = [c for c in candidates if not (c in seen or seen.add(c))]
        print(f"[SERIAL] Auto-detected candidates: {unique}")
        return unique[0]

    # 最后兜底
    first = ports[0].device
    print(f"[SERIAL] No strong Arduino-like candidate, using first available port: {first}")
    return first

def parse_data_line(line: str) -> Optional[Dict[str, Any]]:
    """解析 DATA,S1=34,S2=48,... 行"""
    if not line.startswith("DATA,"):
        return None
    payload = line[5:]
    parts = payload.split(",")
    data = {"ts": time.time()}
    for p in parts:
        if "=" not in p:
            continue
        k, v = p.split("=", 1)
        k = k.strip().upper()
        v = v.strip()
        try:
            if k == "S1":
                data["s1"] = int(v)
            elif k == "S2":
                data["s2"] = int(v)
            elif k == "S3":
                data["s3"] = int(v)
            elif k == "T":
                data["t"] = float(v)
            elif k == "RH":
                data["rh"] = float(v)
            elif k == "LUX":
                data["lux"] = int(v)
            elif k == "PUMP":
                data["pump"] = int(v)
        except ValueError:
            pass
    return data

def update_latest(data: Dict[str, Any]):
    """线程安全更新最新状态"""
    global latest
    with latest_lock:
        latest.ts = data.get("ts", time.time())
        latest.s1 = data.get("s1", latest.s1)
        latest.s2 = data.get("s2", latest.s2)
        latest.s3 = data.get("s3", latest.s3)
        latest.t = data.get("t", latest.t)
        latest.rh = data.get("rh", latest.rh)
        latest.lux = data.get("lux", latest.lux)
        latest.pump = data.get("pump", latest.pump)
        latest.connected = True
        latest.last_error = ""

def get_latest() -> Dict[str, Any]:
    with latest_lock:
        d = asdict(latest)
        # 格式化时间字符串
        if d["ts"] > 0:
            d["last_update"] = datetime.datetime.fromtimestamp(d["ts"]).strftime("%Y-%m-%d %H:%M:%S")
        else:
            d["last_update"] = "从未"
        return d

def serial_worker():
    """串口读取线程：负责打开、读取、解析、重连"""
    global ser
    port = SERIAL_PORT
    if not port:
        port = find_serial_port()
        if not port:
            print("[SERIAL] No serial port found. Please set SERIAL_PORT env.")
            with latest_lock:
                latest.connected = False
                latest.last_error = "未找到串口"
            return

    print(f"[SERIAL] Using port: {port} @ {SERIAL_BAUD}")

    while not stop_event.is_set():
        try:
            with ser_lock:
                ser = serial.Serial(port, SERIAL_BAUD, timeout=1.0, write_timeout=1.0)
            print(f"[SERIAL] Opened {port}")
            with latest_lock:
                latest.connected = True
                latest.last_error = ""

            # 清空输入缓冲
            time.sleep(0.2)
            ser.reset_input_buffer()

            while not stop_event.is_set():
                try:
                    raw = ser.readline()
                    if not raw:
                        continue
                    line = raw.decode("utf-8", errors="ignore").strip()
                    if not line:
                        continue

                    # 调试：可取消注释
                    # print(f"[RX] {line}")

                    if line.startswith("DATA,"):
                        parsed = parse_data_line(line)
                        if parsed:
                            update_latest(parsed)
                            insert_reading(parsed)
                    else:
                        # 命令回复 (OK,... 或 ERR,...)
                        try:
                            response_queue.put_nowait(line)
                        except queue.Full:
                            pass  # 丢弃旧回复

                except serial.SerialException as e:
                    print(f"[SERIAL] Read error: {e}")
                    break
                except Exception as e:
                    print(f"[SERIAL] Unexpected read error: {e}")
                    time.sleep(0.1)

        except serial.SerialException as e:
            err_msg = str(e)
            print(f"[SERIAL] Failed to open {port}: {err_msg}")
            with latest_lock:
                latest.connected = False
                latest.last_error = err_msg

            # Ubuntu 24.04 常见权限问题提示
            if platform.system() == "Linux" and ("permission" in err_msg.lower() or "denied" in err_msg.lower()):
                print("[SERIAL][Ubuntu] 权限被拒绝！请执行以下命令，然后**完全退出登录并重新登录**：")
                print("    sudo usermod -aG dialout $USER")
                print("    # 然后 logout / 重新 ssh 登录，或重启工控机")
                print("    # 生效后可以用 'groups' 命令确认自己是否在 dialout 组")
        except Exception as e:
            print(f"[SERIAL] Worker error: {e}")
            with latest_lock:
                latest.connected = False
                latest.last_error = str(e)

        # 关闭当前串口
        with ser_lock:
            if ser and ser.is_open:
                try:
                    ser.close()
                except:
                    pass
            ser = None

        with latest_lock:
            latest.connected = False

        if not stop_event.is_set():
            print(f"[SERIAL] Reconnecting in {RECONNECT_DELAY}s ...")
            time.sleep(RECONNECT_DELAY)

    print("[SERIAL] Worker stopped.")

def send_command(cmd: str, timeout: float = 4.0) -> str:
    """
    发送命令给 Arduino 并等待回复。
    线程安全 + 超时保护。
    """
    global ser
    if stop_event.is_set():
        return "ERR,STOPPING"

    # 清空旧回复
    while not response_queue.empty():
        try:
            response_queue.get_nowait()
        except queue.Empty:
            break

    port_ok = False
    with ser_lock:
        if ser and ser.is_open:
            port_ok = True
            try:
                ser.write((cmd + "\n").encode("ascii", errors="ignore"))
                ser.flush()
            except Exception as e:
                return f"ERR,SERIAL_WRITE,{e}"

    if not port_ok:
        return "ERR,SERIAL_CLOSED"

    try:
        reply = response_queue.get(timeout=timeout)
        return reply
    except queue.Empty:
        return "ERR,NO_RESPONSE"

def start_serial_thread():
    global serial_thread
    if serial_thread and serial_thread.is_alive():
        return
    stop_event.clear()
    serial_thread = threading.Thread(target=serial_worker, daemon=True, name="serial-worker")
    serial_thread.start()
    print("[SERIAL] Thread started.")

def stop_serial_thread():
    stop_event.set()
    with ser_lock:
        if ser and ser.is_open:
            try:
                ser.close()
            except:
                pass
    if serial_thread:
        serial_thread.join(timeout=5)

# ==================== 认证 ====================
def is_logged_in() -> bool:
    return session.get("logged_in", False)

def require_login():
    if not is_logged_in():
        return redirect(url_for("login", next=request.path))
    return None

@app.before_request
def check_auth():
    # 允许登录相关路由和静态
    if request.endpoint in ("login", "do_login", "static"):
        return None
    # 健康检查等可放行
    if request.path == "/api/health":
        return None
    return require_login()

@app.route("/login", methods=["GET"])
def login():
    if is_logged_in():
        return redirect(url_for("index"))
    return render_template("login.html", error=None)

@app.route("/login", methods=["POST"])
def do_login():
    username = request.form.get("username", "").strip()
    password = request.form.get("password", "")
    if username == PLANT_USER and password == PLANT_PASSWORD:
        session["logged_in"] = True
        session.permanent = True
        next_url = request.args.get("next") or url_for("index")
        return redirect(next_url)
    flash("用户名或密码错误", "error")
    return render_template("login.html", error="用户名或密码错误"), 401

@app.route("/logout")
def logout():
    session.clear()
    return redirect(url_for("login"))

# ==================== Web 路由 ====================
@app.route("/")
def index():
    return render_template("index.html")

@app.route("/api/status")
def api_status():
    """当前最新状态 + 连接信息"""
    data = get_latest()
    data["server_time"] = time.time()
    return jsonify(data)

@app.route("/api/history")
def api_history():
    hours = request.args.get("hours", HISTORY_HOURS_DEFAULT, type=int)
    if hours < 1:
        hours = 1
    if hours > 72:
        hours = 72
    rows = query_history(hours)
    return jsonify({"hours": hours, "count": len(rows), "data": rows})

@app.route("/api/water", methods=["POST"])
def api_water():
    """请求浇水。必须由前端传 seconds (1-10)"""
    if not is_logged_in():
        return jsonify({"ok": False, "reply": "ERR,UNAUTHORIZED"}), 401

    try:
        seconds = int(request.json.get("seconds", 5))
    except (TypeError, ValueError):
        seconds = 5
    if seconds < 1:
        seconds = 1
    if seconds > 10:
        seconds = 10

    reply = send_command(f"WATER,{seconds}")
    return jsonify({"ok": reply.startswith("OK"), "reply": reply, "seconds": seconds})

@app.route("/api/stop", methods=["POST"])
def api_stop():
    if not is_logged_in():
        return jsonify({"ok": False, "reply": "ERR,UNAUTHORIZED"}), 401

    reply = send_command("STOP")
    return jsonify({"ok": reply.startswith("OK"), "reply": reply})

@app.route("/api/command", methods=["POST"])
def api_command():
    """高级调试：直接发任意命令（仅登录用户）"""
    if not is_logged_in():
        return jsonify({"ok": False, "reply": "ERR,UNAUTHORIZED"}), 401
    cmd = request.json.get("cmd", "").strip()
    if not cmd:
        return jsonify({"ok": False, "reply": "ERR,BAD_COMMAND"})
    reply = send_command(cmd, timeout=5.0)
    return jsonify({"ok": not reply.startswith("ERR"), "reply": reply})

@app.route("/api/health")
def api_health():
    return jsonify({
        "status": "ok",
        "connected": latest.connected,
        "db": os.path.exists(DB_PATH)
    })

# ==================== 启动 ====================
def main():
    print("=" * 50)
    print("Plant Monitor Server")
    print("=" * 50)
    print(f"Web: http://{WEB_HOST}:{WEB_PORT}")
    print(f"Auth: {PLANT_USER} / {'(from env)' if PLANT_PASSWORD != DEFAULT_PASS else DEFAULT_PASS}")
    if PLANT_PASSWORD == DEFAULT_PASS:
        print("!!! WARNING: Using default password 'change-me'. Set PLANT_PASSWORD env var !!!")
    print(f"Serial: {SERIAL_PORT or 'auto-detect'} @ {SERIAL_BAUD}")

    if platform.system() == "Linux":
        print("检测到 Linux (Ubuntu) 系统")
        print("  推荐显式指定串口：SERIAL_PORT=/dev/ttyUSB0 或 /dev/ttyACM0")
        print("  权限问题请参考 README『Ubuntu 24.04 专用部署』章节")
        print("  当前用户必须属于 dialout 组才能访问串口")

    print("=" * 50)

    init_db()
    start_serial_thread()

    try:
        app.run(host=WEB_HOST, port=WEB_PORT, debug=False, threaded=True, use_reloader=False)
    finally:
        stop_serial_thread()

if __name__ == "__main__":
    main()