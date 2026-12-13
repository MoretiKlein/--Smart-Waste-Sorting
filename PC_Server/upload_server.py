#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
============================================================
 upload_server.py —— 接收 ESP32-CAM 发来的照片
============================================================

作用：
    ESP32-CAM 拍完照 -> HTTP POST -> 本脚本存盘
                                   └-> (可选) 再传到华为云 OBS

为什么用 Python 标准库写：
    零依赖。装好 Python 直接 `python upload_server.py` 就能跑，
    不用 pip install 任何东西。

------------------------------------------------------------
用法：
    1. 电脑连上和 ESP32 同一个手机热点（REDMI K80 Pro）
    2. 双击运行，或者在命令行执行：
           python upload_server.py
    3. 脚本会打印出本机 IP 和要填进 Arduino 代码的地址
    4. 浏览器打开 http://127.0.0.1:8080 可以看到收到的照片列表

------------------------------------------------------------
⚠️ Windows 防火墙：
    第一次运行会弹出"是否允许 Python 访问网络"，**必须勾选
    "专用网络"并点允许**，否则 ESP32 连不上这个服务。
    如果当时点了取消：控制面板 -> Windows Defender 防火墙 ->
    允许应用通过防火墙 -> 找到 Python 勾上。
============================================================
"""

import os
import re
import sys
import socket
import html
import subprocess
from datetime import datetime
# ThreadingHTTPServer 是 Python 3.7+ 的多线程版本。
# 原来的单线程 HTTPServer 只要有一条连接卡住（浏览器保持连接、
# 或者客户端声明了 Content-Length 却没发完），整个服务就不再响应
# 新请求了 —— 表现就是浏览器突然打不开页面，但端口还在监听。
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

# ============================================================
# 配置
# ============================================================
PORT = 8080

BASE_DIR = os.path.dirname(os.path.abspath(__file__))
SAVE_DIR = os.path.join(BASE_DIR, "received_photos")

# ---------- 可选：上传到华为云 OBS ----------
# 先按 False 跑通"ESP32 -> 电脑"，确认没问题后再开
OBS_ENABLED = False

# 下面这些是占位值。真实的 AK/SK 不要写在这里 —— 这个文件是要提交到
# git 的，写进去就等于把华为云密钥公开了。
# 正确做法：把 PC_Server/config_local.py.example 复制成 config_local.py，
#          在那边填真实值。config_local.py 已在 .gitignore 里，不会入库。
OBS_AK       = "你的 AccessKeyId"
OBS_SK       = "你的 SecretAccessKey"
OBS_ENDPOINT = "obs.cn-north-4.myhuaweicloud.com"   # 按你桶所在的区域改
OBS_BUCKET   = "trash-photos"                       # 你的桶名
OBS_PREFIX   = "photos/"                            # 桶里的目录前缀

# 如果存在 config_local.py，就用它里面的值覆盖上面的占位值。
# 运行脚本时 Python 会把脚本所在目录加进 sys.path，所以直接 import 就行。
try:
    import config_local as _local

    OBS_ENABLED = getattr(_local, "OBS_ENABLED", OBS_ENABLED)
    OBS_AK = getattr(_local, "OBS_AK", OBS_AK)
    OBS_SK = getattr(_local, "OBS_SK", OBS_SK)
    OBS_ENDPOINT = getattr(_local, "OBS_ENDPOINT", OBS_ENDPOINT)
    OBS_BUCKET = getattr(_local, "OBS_BUCKET", OBS_BUCKET)
    OBS_PREFIX = getattr(_local, "OBS_PREFIX", OBS_PREFIX)

    print("[配置] 已加载 config_local.py")
except ImportError:
    pass

# 需要安装官方 SDK：pip install esdk-obs-python
try:
    from obs import ObsClient
    _OBS_SDK_OK = True
except ImportError:
    _OBS_SDK_OK = False

_obs_client = None


# ============================================================
# 工具函数
# ============================================================
def get_lan_ip():
    """拿到本机在局域网里的 IP（也就是 ESP32 要连的那个地址）。

    用连一个外网 UDP 地址的方式问操作系统"你会从哪个网卡出去"，
    不会真的发包。电脑同时连着 WiFi 和热点时，这个方法拿到的是
    默认路由那块网卡，**不一定是你想要的那个**，所以下面还会把
    所有网卡的 IP 都列出来。
    """
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except Exception:
        return "127.0.0.1"
    finally:
        s.close()


def list_all_ips():
    """列出本机所有 IPv4 地址，方便找出热点网卡的那个。"""
    ips = []
    try:
        hostname = socket.gethostname()
        for info in socket.getaddrinfo(hostname, None, socket.AF_INET):
            ip = info[4][0]
            if ip not in ips:
                ips.append(ip)
    except Exception:
        pass
    if not ips:
        ips.append(get_lan_ip())
    return ips


def windows_adapters():
    """Windows 专用：解析 ipconfig，返回 [(网卡名, IPv4), ...]。

    只列 IP 不显示是哪块网卡的话，电脑同时连着校园网和手机热点时
    很容易填错（比如把 10.103.x.x 的校园网地址当成热点地址）。
    把这个列表打出来就一目了然了。
    """
    result = []
    try:
        out = subprocess.run(
            ["ipconfig"],
            capture_output=True, text=True,
            encoding="gbk", errors="replace",
        ).stdout
    except Exception:
        return result

    name = None
    for line in out.splitlines():
        if not line.strip():
            continue
        # 网卡名那一行：顶格、以冒号结尾，例如 "无线局域网适配器 WLAN:"
        if (not line.startswith(" ")) and line.rstrip().endswith(":"):
            name = line.rstrip()[:-1].strip()
            continue
        # IPv4 那一行：中英文系统都含 "IPv4"
        if "IPv4" in line:
            m = re.search(r"(\d+\.\d+\.\d+\.\d+)", line)
            if m:
                result.append((name or "?", m.group(1)))
    return result


def obs_upload(local_path, object_name):
    """把本地文件传到华为云 OBS，返回可访问的 URL；失败返回 None。"""
    global _obs_client

    if not OBS_ENABLED:
        return None

    if not _OBS_SDK_OK:
        print("  [OBS] 没装 SDK，执行：pip install esdk-obs-python")
        return None

    try:
        if _obs_client is None:
            _obs_client = ObsClient(
                access_key_id=OBS_AK,
                secret_access_key=OBS_SK,
                server="https://" + OBS_ENDPOINT,
            )

        key = OBS_PREFIX + object_name
        resp = _obs_client.putFile(OBS_BUCKET, key, local_path)

        if resp.status < 300:
            url = "https://%s.%s/%s" % (OBS_BUCKET, OBS_ENDPOINT, key)
            print("  [OBS] 上传成功 %s" % url)
            return url

        print("  [OBS] 上传失败 status=%s" % resp.status)
        return None

    except Exception as e:
        print("  [OBS] 异常：%s" % e)
        return None


# ============================================================
# HTTP 处理
# ============================================================
class UploadHandler(BaseHTTPRequestHandler):

    # 每条连接最多等 20 秒。没有这个的话，只要有一个客户端连上来
    # 却迟迟不发完整请求，read() 就会永久阻塞，把服务拖死。
    timeout = 20

    # ---------- ESP32 上传照片走这里 ----------
    def do_POST(self):
        try:
            length = int(self.headers.get("Content-Length") or 0)
        except ValueError:
            length = 0

        if length <= 0:
            self.send_response(400)
            self.end_headers()
            self.wfile.write(b"empty body")
            return

        data = self.rfile.read(length)

        now = datetime.now()
        name = now.strftime("photo_%Y%m%d_%H%M%S_") + \
            "%03d.jpg" % (now.microsecond // 1000)
        path = os.path.join(SAVE_DIR, name)

        with open(path, "wb") as f:
            f.write(data)

        print("[%s] 收到 %d 字节  <- %s" % (
            now.strftime("%H:%M:%S"), length, self.client_address[0]))
        print("           保存为 %s" % name)

        obs_upload(path, name)

        body = b"OK"
        self.send_response(200)
        self.send_header("Content-Type", "text/plain")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    # ---------- 浏览器打开首页看照片列表 ----------
    def do_GET(self):
        files = sorted(
            [f for f in os.listdir(SAVE_DIR) if f.lower().endswith(".jpg")],
            reverse=True,
        )

        if self.path.startswith("/photo/"):
            fname = os.path.basename(self.path[len("/photo/"):])
            fpath = os.path.join(SAVE_DIR, fname)
            if os.path.isfile(fpath):
                with open(fpath, "rb") as f:
                    img = f.read()
                self.send_response(200)
                self.send_header("Content-Type", "image/jpeg")
                self.send_header("Content-Length", str(len(img)))
                # 文件名带时间戳，内容永不变，可以放心让浏览器缓存
                self.send_header("Cache-Control", "public, max-age=86400")
                self.end_headers()
                self.wfile.write(img)
            else:
                self.send_response(404)
                self.end_headers()
            return

        rows = "".join(
            '<div style="display:inline-block;margin:8px;text-align:center">'
            '<a href="/photo/%s"><img src="/photo/%s" width="240"></a>'
            '<div style="font-size:12px;color:#666">%s</div></div>'
            % (html.escape(f), html.escape(f), html.escape(f))
            for f in files
        )

        page = (
            "<!doctype html><html><head><meta charset='utf-8'>"
            # 每 4 秒自动刷新一次，拍完照页面上自己就会多出来，
            # 不用手动按 F5
            "<meta http-equiv='refresh' content='4'>"
            "<title>ESP32-CAM 收到的照片</title></head>"
            "<body style='font-family:sans-serif;background:#fafafa'>"
            "<h2>ESP32-CAM 收到的照片（共 %d 张）</h2>"
            "<p style='color:#888'>保存目录：%s　　每 4 秒自动刷新</p>%s"
            "</body></html>"
            % (len(files), html.escape(SAVE_DIR), rows or "<p>还没有收到照片</p>")
        ).encode("utf-8")

        self.send_response(200)
        self.send_header("Content-Type", "text/html; charset=utf-8")
        self.send_header("Content-Length", str(len(page)))
        # 【关键】照片列表页绝对不能缓存。
        # 不然浏览器会一直显示上一次打开时的内容，表现就是
        # "拍了 A 不显示，拍了 B 才显示 A"——永远慢一拍。
        self.send_header("Cache-Control", "no-store, no-cache, must-revalidate")
        self.send_header("Pragma", "no-cache")
        self.send_header("Expires", "0")
        self.end_headers()
        self.wfile.write(page)

    # 关掉默认的每条请求日志，我们自己打印更清爽的
    def log_message(self, fmt, *args):
        pass


# ============================================================
# 主程序
# ============================================================
def main():
    # Windows 控制台默认是 GBK，遇到编码不了的字符会直接抛
    # UnicodeEncodeError 把程序弄崩。这里把错误策略改成 replace，
    # 最差也就是显示成问号，不会崩。
    try:
        sys.stdout.reconfigure(errors="replace")
        sys.stderr.reconfigure(errors="replace")
    except Exception:
        pass

    os.makedirs(SAVE_DIR, exist_ok=True)

    # 优先用 ipconfig 解析出来的"网卡名 + IP"，看得最清楚
    adapters = windows_adapters() if os.name == "nt" else []

    print("=" * 64)
    print(" ESP32-CAM 照片接收服务")
    print("=" * 64)
    print(" 保存目录 : %s" % SAVE_DIR)
    print(" 监听端口 : %d" % PORT)
    print("-" * 64)

    if adapters:
        print(" 本机网卡：")
        for name, ip in adapters:
            print("     %-24s %s" % (name, ip))
    else:
        print(" 本机所有 IPv4：")
        for ip in list_all_ips():
            print("     %s" % ip)

    print("-" * 64)
    print(" 到底该填哪个？按这三步来，别猜：")
    print("")
    print("   1. ESP32-CAM 上电时会在 Arduino 串口里打印它拿到的 IP，")
    print("      比如  10.82.0.251")
    print("   2. 在上面列表里找【前三段和它相同】的那个 IP")
    print("      例：ESP32 是 10.82.0.251  ->  电脑要填 10.82.0.x")
    print("   3. 列表里找不到同网段的地址，就说明电脑和 ESP32")
    print("      根本不在一个网络里，最常见的原因是：")
    print("        · 电脑连着校园网 / 家里 WiFi")
    print("        · ESP32 连着手机热点")
    print("      两边必须连【同一个】手机热点才行。")
    print("")
    print(" 选好之后填进 Arduino 代码：")
    print('     #define SERVER_URL  "http://<上面选出的IP>:%d/upload"' % PORT)

    print("-" * 64)
    print(" 浏览器打开 http://127.0.0.1:%d 可以看收到的照片" % PORT)
    print(" OBS 上传 : %s" % ("开启" if OBS_ENABLED else "关闭"))
    if OBS_ENABLED and not _OBS_SDK_OK:
        print("            需要先 pip install esdk-obs-python")
    print("=" * 64)
    print(" 按 Ctrl+C 停止\n")

    if OBS_ENABLED and not _OBS_SDK_OK:
        print("错误：OBS_ENABLED=True 但没装 SDK。")
        print("     要么 pip install esdk-obs-python，要么先把它设回 False。")
        sys.exit(1)

    # 用多线程版本：一个请求卡住不会把整个服务拖死。
    # daemon_threads = True 让 Ctrl+C 能立刻退出，不用等线程结束。
    server = ThreadingHTTPServer(("0.0.0.0", PORT), UploadHandler)
    server.daemon_threads = True
    server.allow_reuse_address = True

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\n已停止。")
    finally:
        server.server_close()
        if _obs_client is not None:
            _obs_client.close()


if __name__ == "__main__":
    main()
