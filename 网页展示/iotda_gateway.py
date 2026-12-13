#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
============================================================
 iotda_gateway.py —— 本机网页网关（看满溢度 + 开关四个桶盖）
============================================================

它做三件事：
    1. 托管网页（网页展示/web/index.html）
    2. GET  /api/status  读 IoTDA 设备影子，返回 4 个满溢度 + 桶盖状态
    3. POST /api/lid     下发 control_lid 同步命令，开/关指定桶盖

【为什么要有这一层】
    浏览器直连 IoTDA 应用侧 API 需要 AK/SK 签名 + 没有 CORS，
    密钥也不能放进网页。所以由本机 Python 代持密钥，网页只跟它说话。

【局域网访问】
    默认监听 0.0.0.0:8765，同一 Wi-Fi 的手机/平板用
    http://<电脑局域网IP>:8765 就能打开。
    只想本机用：加 --local（只监听 127.0.0.1）。

    注意：页面没有登录，同一网络里的人都能开关桶盖，
    只在信得过的网络里用；第一次运行 Windows 会弹防火墙提示，要允许。

【用法】
    pip install huaweicloudsdkcore huaweicloudsdkiotda ^
        -i https://repo.huaweicloud.com/repository/pypi/simple
    python iotda_check.py            # 先自检
    python iotda_gateway.py          # 再开网页
    浏览器打开 http://127.0.0.1:8765

    --mock   用假数据预览页面（不动真实设备，不需要 AK/SK）
============================================================
"""

from __future__ import annotations

import argparse
import io
import json
import math
import mimetypes
import os
import random
import re
import socket
import subprocess
import sys
import threading
import time
import webbrowser
from datetime import datetime, timezone
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, quote, unquote, urlparse

import history_store
import iotda_client as iotda

HERE = os.path.dirname(os.path.abspath(__file__))
WEB_DIR = os.path.join(HERE, "web")
INDEX_PATH = os.path.join(WEB_DIR, "index.html")

# ESP32-CAM 拍的照片由 PC_Server/upload_server.py 存在这里
PHOTO_DIR = os.path.join(HERE, os.pardir, "PC_Server", "received_photos")
PHOTO_LIMIT = 12

DEFAULT_PORT = 8765
STATUS_CACHE_SEC = 2.0        # 多个标签页同时刷新时，别把 IoTDA 打爆
COMMAND_MIN_GAP_SEC = 0.8     # 防连点：两条命令至少隔 0.8 秒

MOCK = False

_status_lock = threading.Lock()
_status_cache = {"ts": 0.0, "data": None}

_command_lock = threading.Lock()
_last_command_ts = 0.0

_mock_state = {
    "levels": {prop: 45 + i * 12 for i, (prop, _label) in enumerate(iotda.FILL_PROPERTIES)},
    "lids": [False, False, False, False],
    "interval": 10,
    "rng": random.Random(20261125),
}


# ============================================================
# 小工具
# ============================================================
def now_iso() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


def demo_enabled() -> bool:
    """读 main.c 的 DEMO_FILL_LEVEL，页面据此标"演示数据"。"""
    path = os.path.join(HERE, os.pardir, "User", "main.c")
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            text = f.read()
    except OSError:
        return True
    m = re.search(r"#define\s+DEMO_FILL_LEVEL\s+(\d+)", text)
    return True if m is None else m.group(1) != "0"


def lan_ip() -> str:
    """拿一个局域网 IP，用来打印手机访问地址（不真正发包）。"""
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        sock.connect(("8.8.8.8", 80))
        return sock.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        sock.close()


_addr_cache = {"ts": 0.0, "ips": []}


def _collect_addresses():
    """列出本机所有非回环 IPv4（Windows 上再借 ipconfig 兜底多网卡）。"""
    ips = set()
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ips.add(info[4][0])
    except OSError:
        pass

    primary = lan_ip()
    if primary:
        ips.add(primary)

    if os.name == "nt":
        try:
            raw = subprocess.run(
                ["ipconfig"], capture_output=True, timeout=3, check=False
            ).stdout
            text = raw.decode("gbk", "ignore")
            # 只抓 "IPv4 地址 / IPv4 Address" 后面的地址，避免把子网掩码也收进来
            for match in re.finditer(r"IPv4[^\d]*(\d{1,3}(?:\.\d{1,3}){3})", text):
                ips.add(match.group(1))
        except (OSError, subprocess.SubprocessError):
            pass

    return sorted(
        ip for ip in ips
        if not ip.startswith(("127.", "169.254.", "255.", "0."))
    )


def local_addresses():
    if time.time() - _addr_cache["ts"] > 10:
        _addr_cache["ips"] = _collect_addresses()
        _addr_cache["ts"] = time.time()
    return _addr_cache["ips"]


def qr_available() -> bool:
    try:
        import qrcode  # noqa: F401
        import qrcode.image.svg  # noqa: F401
        return True
    except ImportError:
        return False


def make_qr_svg(text: str) -> bytes:
    import qrcode
    import qrcode.image.svg

    image = qrcode.make(
        text,
        image_factory=qrcode.image.svg.SvgPathImage,
        box_size=6,
        border=2,
    )
    buffer = io.BytesIO()
    image.save(buffer)
    return buffer.getvalue()


# ============================================================
# 状态：真实数据
# ============================================================
def _build_status() -> dict:
    cfg = iotda.load_config()
    shadow = iotda.fetch_shadow(cfg)

    device = None
    device_error = None
    try:
        device = iotda.fetch_device(cfg)
    except iotda.IotdaError as exc:
        # 查设备状态失败不影响看数据，页面会显示"状态未知"
        device_error = exc.message

    return {
        "ok": True,
        "mock": False,
        "demo": demo_enabled(),
        "server_time": now_iso(),
        "device": device,
        "device_error": device_error,
        "properties": shadow["properties"],
        "event_time": shadow.get("event_time"),
        "data_age_sec": shadow.get("data_age_sec"),
        "service_id": shadow.get("service_id"),
    }


def get_status() -> dict:
    """带 2 秒缓存的版本，避免多个页面同时轮询时把 API 打爆。"""
    with _status_lock:
        cached = _status_cache["data"]
        if cached is not None and (time.time() - _status_cache["ts"]) < STATUS_CACHE_SEC:
            return cached

    data = _build_status()

    with _status_lock:
        _status_cache["data"] = data
        _status_cache["ts"] = time.time()
    return data


# ============================================================
# 状态：假数据（--mock，用来看页面效果）
# ============================================================
def _mock_status() -> dict:
    rng = _mock_state["rng"]
    props = {}
    for prop, _label in iotda.FILL_PROPERTIES:
        level = _mock_state["levels"][prop] + rng.randint(-1, 1)
        level = max(3, min(97, level))
        _mock_state["levels"][prop] = level
        props[prop] = level
    for index, lid_on in enumerate(_mock_state["lids"], start=1):
        props["lid_%d_status" % index] = lid_on
    props[iotda.PROPERTY_LID_STATUS] = any(_mock_state["lids"])
    return {
        "ok": True,
        "mock": True,
        "demo": True,
        "server_time": now_iso(),
        "device": {"id": "MOCK_DEVICE", "name": "演示模式", "status": "ONLINE"},
        "device_error": None,
        "properties": props,
        "event_time": datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ"),
        "data_age_sec": 0,
        "service_id": iotda.DEFAULT_SERVICE_ID,
    }


# ============================================================
# 命令
# ============================================================
def _check_command_gap() -> None:
    """所有命令共用的防连点：两条命令至少隔 COMMAND_MIN_GAP_SEC 秒。"""
    global _last_command_ts
    with _command_lock:
        now = time.time()
        if now - _last_command_ts < COMMAND_MIN_GAP_SEC:
            raise iotda.IotdaError(
                "操作太频繁",
                "按钮至少间隔 0.8 秒；连续下发的命令会让舵机动作叠加。",
            )
        _last_command_ts = now


def send_command(bin_id: int, lid_on: bool) -> dict:
    _check_command_gap()

    if MOCK:
        time.sleep(0.5)
        if bin_id == 0:
            _mock_state["lids"] = [bool(lid_on)] * 4
        else:
            _mock_state["lids"][bin_id - 1] = bool(lid_on)
        return {
            "command_id": "mock-%d" % int(time.time() * 1000),
            "response": {"result_code": 0, "response_name": "COMMAND_RESPONSE",
                         "paras": {"result": "success"}},
            "error_code": None,
            "error_msg": None,
            "elapsed_ms": 500,
        }

    cfg = iotda.load_config()
    result = iotda.send_lid(cfg, bin_id, lid_on)
    # 命令成功后清缓存，让页面下一次刷新拿到最新影子
    with _status_lock:
        _status_cache["data"] = None
        _status_cache["ts"] = 0.0
    return result


def _clear_status_cache() -> None:
    with _status_lock:
        _status_cache["data"] = None
        _status_cache["ts"] = 0.0


def send_photo_command() -> dict:
    """让 ESP32-CAM 拍一张（命令只表示"已排队"，照片要过几秒才出现）。"""
    _check_command_gap()
    if MOCK:
        time.sleep(0.4)
        return {
            "command_id": "mock-shot",
            "response": {"result": "queued"},
            "error_code": None,
            "error_msg": None,
            "elapsed_ms": 400,
        }
    cfg = iotda.load_config()
    result = iotda.send_photo(cfg)
    _clear_status_cache()
    return result


def send_interval_command(seconds: int) -> dict:
    """修改设备上报周期（秒）。"""
    _check_command_gap()
    if MOCK:
        _mock_state["interval"] = int(seconds)
        time.sleep(0.3)
        return {
            "command_id": "mock-interval",
            "response": {"result": "ok"},
            "error_code": None,
            "error_msg": None,
            "elapsed_ms": 300,
        }
    cfg = iotda.load_config()
    result = iotda.set_report_interval(cfg, seconds)
    _clear_status_cache()
    return result


def list_photos(limit: int = PHOTO_LIMIT):
    """列出 PC_Server 收到的照片，按时间倒序。"""
    try:
        names = os.listdir(PHOTO_DIR)
    except OSError:
        return []
    items = []
    for name in names:
        if not name.lower().endswith((".jpg", ".jpeg", ".png")):
            continue
        path = os.path.join(PHOTO_DIR, name)
        try:
            stat = os.stat(path)
        except OSError:
            continue
        if not os.path.isfile(path):
            continue
        items.append({"name": name, "size": stat.st_size, "mtime": int(stat.st_mtime)})
    items.sort(key=lambda item: item["mtime"], reverse=True)
    return items[:limit]


def _history_loop() -> None:
    """每分钟存一条满溢度，供页面画 24 小时曲线。

    只存"新鲜的"影子（距上次上报 ≤180 秒），否则设备离线时会把
    同一个旧值重复存成一条直线。
    """
    last_event = None
    while True:
        try:
            data = get_status()
            event = data.get("event_time")
            age = data.get("data_age_sec")
            fresh = (age is None) or (age <= 180)
            if event and event != last_event and fresh:
                if history_store.record(data.get("properties") or {}):
                    last_event = event
        except Exception:  # noqa: BLE001 - 后台线程不能因为一次失败就退出
            pass
        time.sleep(60)


def _mock_history(hours: int = 24):
    """演示模式下的假曲线，方便先看图表效果。"""
    now = int(time.time())
    hours = max(1, min(168, int(hours)))
    count = 120
    step = max(60, hours * 3600 // count)
    points = []
    for index in range(count + 1):
        t = now - (count - index) * step
        phase = (t % 7200) / 7200.0 * 6.283185307
        points.append({
            "t": t,
            "r": int(55 + 15 * math.sin(phase + 0.2)),
            "k": int(65 + 20 * math.sin(phase + 1.1)),
            "o": int(35 + 12 * math.sin(phase + 2.0)),
            "h": int(75 + 15 * math.sin(phase + 2.8)),
        })
    return points


# ============================================================
# HTTP
# ============================================================
class Handler(BaseHTTPRequestHandler):
    server_version = "TrashGateway/1.0"

    # 日志只留一行，别把浏览器请求全刷屏
    def log_message(self, fmt, *args):  # noqa: A003
        sys.stderr.write("[%s] %s\n" % (now_iso(), fmt % args))

    # ---------- 响应工具 ----------
    def _send_bytes(self, status: int, body: bytes, content_type: str) -> None:
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _send_json(self, obj: dict, status: int = 200) -> None:
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self._send_bytes(status, body, "application/json; charset=utf-8")

    # ---------- 路由 ----------
    def do_GET(self):  # noqa: N802
        path = urlparse(self.path).path

        if path in ("/", "/index.html"):
            return self._serve_index()
        if path == "/api/status":
            return self._api_status()
        if path == "/api/health":
            return self._api_health()
        if path == "/api/photos":
            return self._api_photos()
        if path == "/api/history":
            return self._api_history()
        if path == "/api/history/export":
            return self._api_history_export()
        if path == "/api/addresses":
            return self._api_addresses()
        if path == "/api/qr":
            return self._api_qr()
        if path.startswith("/photos/"):
            return self._serve_photo(path[len("/photos/"):])
        if path == "/favicon.ico":
            self.send_response(204)
            self.end_headers()
            return
        return self._send_json({"ok": False, "error": "未知路径：%s" % path}, 404)

    def do_POST(self):  # noqa: N802
        path = urlparse(self.path).path
        if path == "/api/lid":
            return self._api_lid_post()
        if path == "/api/photo":
            return self._api_photo_post()
        if path == "/api/interval":
            return self._api_interval_post()
        return self._send_json({"ok": False, "error": "未知路径：%s" % path}, 404)

    def _api_lid_post(self) -> None:
        try:
            payload = self._read_json()
        except ValueError as exc:
            return self._send_json({"ok": False, "error": str(exc)}, 400)

        bin_id = payload.get("bin")
        lid_on = payload.get("on")
        if not isinstance(bin_id, int) or isinstance(bin_id, bool) or bin_id not in (0, 1, 2, 3, 4):
            return self._send_json({"ok": False, "error": "bin 必须是 0~4 的整数"}, 400)
        if not isinstance(lid_on, bool):
            return self._send_json({"ok": False, "error": "on 必须是 true 或 false"}, 400)

        try:
            result = send_command(bin_id, lid_on)
        except iotda.IotdaError as exc:
            return self._send_json({"ok": False, **exc.to_dict()}, 200)
        except Exception as exc:  # noqa: BLE001 - 兜底，别让服务线程崩掉
            return self._send_json({"ok": False, "error": "内部错误：%s" % exc}, 500)

        return self._send_json({"ok": True, **result})

    def _api_photo_post(self) -> None:
        try:
            result = send_photo_command()
        except iotda.IotdaError as exc:
            return self._send_json({"ok": False, **exc.to_dict()}, 200)
        except Exception as exc:  # noqa: BLE001
            return self._send_json({"ok": False, "error": "内部错误：%s" % exc}, 500)
        return self._send_json({"ok": True, **result})

    def _api_interval_post(self) -> None:
        try:
            payload = self._read_json()
        except ValueError as exc:
            return self._send_json({"ok": False, "error": str(exc)}, 400)

        seconds = payload.get("seconds")
        if not isinstance(seconds, int) or isinstance(seconds, bool):
            return self._send_json({"ok": False, "error": "seconds 必须是整数秒"}, 400)
        if seconds < 1 or seconds > 3600:
            return self._send_json({"ok": False, "error": "seconds 只能是 1~3600"}, 400)

        try:
            result = send_interval_command(seconds)
        except iotda.IotdaError as exc:
            return self._send_json({"ok": False, **exc.to_dict()}, 200)
        except Exception as exc:  # noqa: BLE001
            return self._send_json({"ok": False, "error": "内部错误：%s" % exc}, 500)
        return self._send_json({"ok": True, "seconds": seconds, **result})

    # ---------- 具体实现 ----------
    def _serve_index(self) -> None:
        try:
            with open(INDEX_PATH, "rb") as f:
                body = f.read()
        except OSError:
            return self._send_bytes(
                500,
                "找不到网页文件：%s" % INDEX_PATH.encode("utf-8"),
                "text/plain; charset=utf-8",
            )
        self._send_bytes(200, body, "text/html; charset=utf-8")

    def _api_status(self) -> None:
        if MOCK:
            return self._send_json(_mock_status())
        try:
            return self._send_json(get_status())
        except iotda.IotdaError as exc:
            return self._send_json({"ok": False, **exc.to_dict()}, 200)
        except Exception as exc:  # noqa: BLE001
            return self._send_json({"ok": False, "error": "内部错误：%s" % exc}, 500)

    def _api_health(self) -> None:
        if MOCK:
            return self._send_json({
                "ok": True,
                "mock": True,
                "sdk": False,
                "config": {"endpoint": "(mock)"},
            })
        try:
            iotda._sdk()  # noqa: SLF001 - 只是探测依赖装没装
            sdk_ok, sdk_error = True, ""
        except iotda.IotdaError as exc:
            sdk_ok, sdk_error = False, exc.message + "\n" + exc.hint

        try:
            cfg = iotda.load_config()
            config = iotda.config_summary(cfg)
            config_ok, config_error = True, ""
        except iotda.IotdaError as exc:
            config = {}
            config_ok, config_error = False, exc.message + "\n" + exc.hint

        return self._send_json({
            "ok": sdk_ok and config_ok,
            "mock": False,
            "sdk": sdk_ok,
            "sdk_error": sdk_error,
            "config": config,
            "config_error": config_error,
        })

    def _api_photos(self) -> None:
        photos = list_photos()
        self._send_json({
            "ok": True,
            "dir_exists": os.path.isdir(PHOTO_DIR),
            "photos": [
                {
                    "name": item["name"],
                    "url": "/photos/" + quote(item["name"]),
                    "mtime": item["mtime"],
                    "size": item["size"],
                }
                for item in photos
            ],
        })

    def _hours_param(self, default: int = 24) -> int:
        hours = default
        query = urlparse(self.path).query
        for part in query.split("&"):
            if part.startswith("hours="):
                try:
                    hours = int(part[len("hours="):])
                except ValueError:
                    pass
        return max(1, min(168, hours))

    def _api_history(self) -> None:
        hours = self._hours_param()
        points = _mock_history(hours) if MOCK else history_store.query(hours)
        self._send_json({
            "ok": True,
            "hours": hours,
            "mock": MOCK,
            "points": points,
        })

    def _api_history_export(self) -> None:
        hours = self._hours_param()
        points = _mock_history(hours) if MOCK else history_store.export_rows(hours)

        lines = ["时间,可回收物(%),厨余垃圾(%),其他垃圾(%),有害垃圾(%)"]
        for point in points:
            stamp = datetime.fromtimestamp(point["t"]).strftime("%Y-%m-%d %H:%M:%S")
            lines.append("%s,%s,%s,%s,%s" % (
                stamp, point["r"], point["k"], point["o"], point["h"],
            ))
        body = ("\ufeff" + "\n".join(lines) + "\n").encode("utf-8")
        filename = "history_%s.csv" % datetime.now().strftime("%Y%m%d_%H%M")

        self.send_response(200)
        self.send_header("Content-Type", "text/csv; charset=utf-8")
        self.send_header("Content-Disposition", 'attachment; filename="%s"' % filename)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _api_addresses(self) -> None:
        port = self.server.server_port
        self._send_json({
            "ok": True,
            "port": port,
            "qr": qr_available(),
            "addresses": [
                {"ip": ip, "url": "http://%s:%d" % (ip, port)}
                for ip in local_addresses()
            ],
        })

    def _api_qr(self) -> None:
        text = parse_qs(urlparse(self.path).query).get("text", [""])[0].strip()
        if not text or len(text) > 300:
            return self._send_json({"ok": False, "error": "text 参数不合法"}, 400)
        if not qr_available():
            return self._send_json({
                "ok": False,
                "error": "缺少 qrcode 库，无法生成二维码",
                "hint": "pip install qrcode -i https://repo.huaweicloud.com/repository/pypi/simple",
            }, 503)
        try:
            svg = make_qr_svg(text)
        except Exception as exc:  # noqa: BLE001
            return self._send_json({"ok": False, "error": "生成二维码失败：%s" % exc}, 500)
        self._send_bytes(200, svg, "image/svg+xml")

    def _serve_photo(self, name: str) -> None:
        name = unquote(name)
        if not name or os.path.basename(name) != name:
            return self._send_json({"ok": False, "error": "非法文件名"}, 404)
        path = os.path.join(PHOTO_DIR, name)
        if not os.path.isfile(path):
            return self._send_json({"ok": False, "error": "照片不存在"}, 404)
        try:
            with open(path, "rb") as handle:
                body = handle.read()
        except OSError as exc:
            return self._send_json({"ok": False, "error": "读取失败：%s" % exc}, 500)

        content_type = mimetypes.guess_type(path)[0] or "application/octet-stream"
        self.send_response(200)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "public, max-age=86400")
        self.end_headers()
        try:
            self.wfile.write(body)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def _read_json(self) -> dict:
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            raise ValueError("Content-Length 不合法")
        if length <= 0:
            raise ValueError("请求体为空")
        if length > 4096:
            raise ValueError("请求体太大")
        raw = self.rfile.read(length)
        try:
            data = json.loads(raw.decode("utf-8"))
        except (UnicodeDecodeError, json.JSONDecodeError):
            raise ValueError("请求体不是合法 JSON")
        if not isinstance(data, dict):
            raise ValueError("请求体必须是 JSON 对象")
        return data


# ============================================================
# 启动
# ============================================================
def print_banner(host: str, port: int) -> None:
    print("=" * 62)
    print("  智能垃圾分类 · 云端监控（本机网关）")
    print("=" * 62)
    if MOCK:
        print("  ⚠ 演示模式：数据是假的，命令不会真的动舵机")
    print("  浏览器打开：http://127.0.0.1:%d" % port)
    if host == "0.0.0.0":
        print("  局域网访问：http://%s:%d  （同一 Wi-Fi 的手机/平板）" % (lan_ip(), port))
        print("  ⚠ 已对局域网开放：同一网络里的人都能开关桶盖")
        print("    手机打不开时，检查 Windows 防火墙是否放行 Python（专用网络）")
    if not MOCK:
        try:
            iotda._sdk()  # noqa: SLF001 - 启动时先探一下依赖装没装
        except iotda.IotdaError as exc:
            print("  ✗ %s" % exc.message)
            if exc.hint:
                print("    %s" % exc.hint.replace("\n", "\n    "))
        try:
            cfg = iotda.load_config()
            print("  设备     ：%s" % cfg.device_id)
            print("  endpoint ：%s" % cfg.endpoint)
            print("  AK       ：%s" % cfg.masked_ak)
        except iotda.IotdaError as exc:
            print("  ✗ 配置未就绪：%s" % exc.message)
            if exc.hint:
                print("    %s" % exc.hint.replace("\n", "\n    "))
            print("    网页能打开，但会显示配置错误。")
    print("  Ctrl+C 停止")
    print("=" * 62)
    sys.stdout.flush()


def main() -> int:
    global MOCK

    parser = argparse.ArgumentParser(description="本机网页网关：看 IoTDA 满溢度、开关桶盖")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help="端口（默认 8765）")
    parser.add_argument("--local", action="store_true",
                        help="只监听 127.0.0.1（默认对局域网开放）")
    parser.add_argument("--lan", action="store_true",
                        help="兼容旧写法；现在默认就是对局域网开放")
    parser.add_argument("--mock", action="store_true", help="演示模式：假数据，不需要 AK/SK")
    parser.add_argument("--open", action="store_true", help="启动后自动用默认浏览器打开页面")
    args = parser.parse_args()

    MOCK = args.mock
    host = "127.0.0.1" if args.local else "0.0.0.0"

    try:
        history_store.init()
    except Exception as exc:  # noqa: BLE001 - 历史库坏了也不该挡着主功能
        print("  ⚠ 历史库初始化失败：%s" % exc)

    try:
        server = ThreadingHTTPServer((host, args.port), Handler)
    except OSError as exc:
        print("✗ 端口 %d 绑定失败：%s" % (args.port, exc))
        print("  换一个端口：python iotda_gateway.py --port 8766")
        return 1

    server.daemon_threads = True
    print_banner(host, args.port)

    if not MOCK:
        threading.Thread(target=_history_loop, daemon=True).start()

    if args.open:
        def _open_browser():
            time.sleep(1.0)
            webbrowser.open("http://127.0.0.1:%d/" % args.port)

        threading.Thread(target=_open_browser, daemon=True).start()

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n已停止。")
    finally:
        server.server_close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
