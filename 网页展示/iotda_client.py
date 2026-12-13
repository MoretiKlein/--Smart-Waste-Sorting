#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
 iotda_client.py —— 华为云 IoTDA 应用侧客户端（设备影子 + 命令）

 浏览器不能直接调 IoTDA 应用侧 API（需 AK/SK 签名），密钥由本机进程代持。
 读：GET  /v5/iot/{project_id}/devices/{device_id}/shadow    设备影子
 写：POST /v5/iot/{project_id}/devices/{device_id}/commands  同步命令
 读影子而不查设备属性：STM32 端没实现属性查询订阅，ListProperties 会 20 秒超时。

 依赖：pip install huaweicloudsdkcore huaweicloudsdkiotda ^
       -i https://repo.huaweicloud.com/repository/pypi/simple
 凭据：网页展示/config_local.py（.gitignore 已排除），模板见 config_local.py.example
"""

from __future__ import annotations

import os
import re
import sys
from dataclasses import dataclass
from datetime import datetime, timezone
from typing import Any, Dict, Optional

# 允许 `python 网页展示/xxx.py` 和 `cd 网页展示 && python xxx.py` 两种跑法
HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

# 默认值：真实设备 ID / 服务 ID 来自 HardWare/App_Config.h，这里是读不到时的兜底
DEFAULT_DEVICE_ID = "YOUR_DEVICE_ID"
DEFAULT_SERVICE_ID = "device_control_service"
DEFAULT_REGION = "cn-north-4"

COMMAND_CONTROL_LID = "control_lid"
COMMAND_TAKE_PHOTO = "take_photo"
COMMAND_SET_REPORT_INTERVAL = "set_report_interval"
PROPERTY_LID_STATUS = "lid_status"

# 页面要展示的四个满溢度属性，和 Cloud.c 里的 PROPERTY_* 一一对应
FILL_PROPERTIES = (
    ("recyclable_fill_level", "可回收物"),
    ("kitchen_fill_level", "厨余垃圾"),
    ("other_fill_level", "其他垃圾"),
    ("hazardous_fill_level", "有害垃圾"),
)

_SDK_CACHE: Any = None


class IotdaError(Exception):
    """异常带 message 与 hint，自检脚本和网页都直接展示。"""

    def __init__(self, message: str, hint: str = ""):
        super().__init__(message)
        self.message = message
        self.hint = hint

    def to_dict(self) -> Dict[str, str]:
        return {"error": self.message, "hint": self.hint}


# 配置
@dataclass
class IotdaConfig:
    ak: str
    sk: str
    project_id: str
    endpoint: str                 # 已补全 https://
    region: str = DEFAULT_REGION
    device_id: str = DEFAULT_DEVICE_ID
    service_id: str = DEFAULT_SERVICE_ID
    instance_id: str = ""         # 标准版/企业版；基础版留空
    derived_auth: str = "auto"    # auto / on / off

    @property
    def masked_ak(self) -> str:
        """日志里只露 AK 头尾，避免整串密钥外泄。"""
        if len(self.ak) <= 8:
            return "****"
        return self.ak[:4] + "****" + self.ak[-4:]


def _read_app_config() -> Dict[str, str]:
    """从 HardWare/App_Config.h 读设备 ID / 服务 ID / MQTT 域名，设备信息只留这一份来源。"""
    path = os.path.join(HERE, os.pardir, "HardWare", "App_Config.h")
    values = {
        "device_id": DEFAULT_DEVICE_ID,
        "service_id": DEFAULT_SERVICE_ID,
        "mqtt_host": "",
    }
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as f:
            text = f.read()
    except OSError:
        return values

    def grab(name: str) -> str:
        m = re.search(r'#define\s+%s\s+"([^"]*)"' % name, text)
        return m.group(1) if m else ""

    values["device_id"] = grab("HUAWEI_DEVICE_ID") or values["device_id"]
    values["service_id"] = grab("HUAWEI_SERVICE_ID") or values["service_id"]
    values["mqtt_host"] = grab("HUAWEI_MQTT_HOST")
    return values


def _endpoint_to_region(endpoint: str) -> str:
    m = re.search(r"\.(cn-[a-z]+-\d+)\.", endpoint)
    return m.group(1) if m else DEFAULT_REGION


def _derive_endpoint_from_device_host(host: str) -> str:
    """设备侧地址转应用侧地址：把 iotda-device 换成 iotda-app，其余前缀保留。"""
    if not host:
        return ""
    if "iotda-device" in host:
        return "https://" + host.replace("iotda-device", "iotda-app", 1)
    return "https://" + host


def _load_local_config() -> Dict[str, Any]:
    try:
        import config_local as local  # noqa: WPS433
    except ImportError:
        return {}
    return {name: getattr(local, name) for name in dir(local) if name.isupper()}


def load_config() -> IotdaConfig:
    """读配置并做最基本校验；缺 AK/SK 时提示去哪填。"""
    local = _load_local_config()
    app = _read_app_config()

    ak = str(local.get("IOTDA_AK", "") or "").strip()
    sk = str(local.get("IOTDA_SK", "") or "").strip()
    project_id = str(local.get("IOTDA_PROJECT_ID", "") or "").strip()
    endpoint = str(local.get("IOTDA_ENDPOINT", "") or "").strip()
    instance_id = str(local.get("IOTDA_INSTANCE_ID", "") or "").strip()
    device_id = str(local.get("IOTDA_DEVICE_ID", "") or "").strip() or app["device_id"]
    service_id = str(local.get("IOTDA_SERVICE_ID", "") or "").strip() or app["service_id"]
    derived_auth = str(local.get("IOTDA_DERIVED_AUTH", "auto") or "auto").strip().lower()

    missing = []
    if not ak or ak.startswith("在这里填"):
        missing.append("IOTDA_AK")
    if not sk or sk.startswith("在这里填"):
        missing.append("IOTDA_SK")
    if not project_id or project_id.startswith("在这里填"):
        missing.append("IOTDA_PROJECT_ID")
    if missing:
        raise IotdaError(
            "还没配置 IoTDA 凭据：" + "、".join(missing),
            "把 网页展示/config_local.py.example 复制成 config_local.py，"
            "填好 AccessKeyId / SecretAccessKey / 项目 ID 后重试。\n"
            "（config_local.py 已被 .gitignore 排除，不会入库）",
        )

    if not endpoint:
        endpoint = _derive_endpoint_from_device_host(app["mqtt_host"])
    if not endpoint:
        raise IotdaError(
            "不知道 IoTDA 应用侧地址",
            "在 config_local.py 里填 IOTDA_ENDPOINT，"
            "值取 IoTDA 控制台 → 总览 → 接入信息 → 应用侧（HTTPS）。",
        )
    if not endpoint.startswith("http"):
        endpoint = "https://" + endpoint

    # Instance-Id 头默认不发：填错实例 ID 会被平台判 403 IOTDA.000021。
    # 只有控制台明确标了实例 ID 且接口要求时，才在 config_local.py 里填。
    if not instance_id:
        instance_id = ""

    if derived_auth not in ("auto", "on", "off"):
        derived_auth = "auto"

    return IotdaConfig(
        ak=ak,
        sk=sk,
        project_id=project_id,
        endpoint=endpoint,
        region=_endpoint_to_region(endpoint),
        device_id=device_id,
        service_id=service_id,
        instance_id=instance_id,
        derived_auth=derived_auth,
    )


# SDK 装载
def _sdk():
    """延迟导入 SDK；没装依赖时抛 IotdaError 而不是 ImportError。"""
    global _SDK_CACHE
    if _SDK_CACHE is not None:
        return _SDK_CACHE
    try:
        from huaweicloudsdkcore.auth.credentials import BasicCredentials, DerivedCredentials
        from huaweicloudsdkcore.http.http_config import HttpConfig
        from huaweicloudsdkcore.region.region import Region
        from huaweicloudsdkcore.exceptions import exceptions
        from huaweicloudsdkiotda.v5 import (
            CreateCommandRequest,
            DeviceCommandRequest,
            IoTDAClient,
            ShowDeviceRequest,
            ShowDeviceShadowRequest,
        )
    except ImportError as exc:  # pragma: no cover
        raise IotdaError(
            "缺少华为云 Python SDK",
            "在 网页展示 目录执行（走华为云镜像，国内速度快）：\n"
            "  pip install huaweicloudsdkcore huaweicloudsdkiotda "
            "-i https://repo.huaweicloud.com/repository/pypi/simple",
        ) from exc

    import types

    _SDK_CACHE = types.SimpleNamespace(
        BasicCredentials=BasicCredentials,
        DerivedCredentials=DerivedCredentials,
        HttpConfig=HttpConfig,
        Region=Region,
        exceptions=exceptions,
        CreateCommandRequest=CreateCommandRequest,
        DeviceCommandRequest=DeviceCommandRequest,
        IoTDAClient=IoTDAClient,
        ShowDeviceRequest=ShowDeviceRequest,
        ShowDeviceShadowRequest=ShowDeviceShadowRequest,
    )
    return _SDK_CACHE


def _build_client(cfg: IotdaConfig):
    """建一个 API 客户端。

    derived_auth：接入域名带实例前缀的标准版/企业版要衍生 AK/SK 签名，否则 401；
    基础版用普通签名。auto 交给 SDK 判断，on/off 强制指定。
    """
    sdk = _sdk()
    creds = sdk.BasicCredentials(cfg.ak, cfg.sk, cfg.project_id)
    if cfg.derived_auth == "on":
        creds.with_derived_predicate(lambda _request: True)
    elif cfg.derived_auth == "auto":
        creds.with_derived_predicate(sdk.DerivedCredentials.get_default_derived_predicate())

    builder = (
        sdk.IoTDAClient.new_builder()
        .with_credentials(creds)
        .with_region(sdk.Region(id=cfg.region, endpoint=cfg.endpoint))
        .with_http_config(sdk.HttpConfig(timeout=(10, 35)))
    )
    return builder.build()


def _clean(value: Optional[str]) -> Optional[str]:
    """SDK 跳过 None，但会原样发送空串，所以统一转成 None。"""
    return value or None


def _translate_error(exc: Exception, cfg: IotdaConfig) -> IotdaError:
    """把 SDK 的异常翻译成用户能照着修的提示。"""
    sdk = _sdk()
    ex = sdk.exceptions
    status = getattr(exc, "status_code", None)
    code = getattr(exc, "error_code", None) or ""
    msg = getattr(exc, "error_msg", None) or str(exc)
    rid = getattr(exc, "request_id", None)
    tail = "（request_id=%s）" % rid if rid else ""

    if isinstance(exc, (ex.HostUnreachableException, ex.ConnectionException,
                        ex.SslHandShakeException)):
        return IotdaError(
            "连不上 IoTDA（网络层失败）",
            "检查：1) 电脑能不能上网；2) endpoint 域名是否写错（应用侧是 iotda-app，"
            "不是设备侧的 iotda-device）；3) 公司/学校代理是否拦了 443。",
        )
    if isinstance(exc, (ex.RequestTimeoutException, ex.CallTimeoutException)):
        return IotdaError(
            "请求超时",
            "命令是同步下发，平台最多等设备 20 秒。设备离线、或 ESP8266 链路卡住时会这样；"
            "先看设备是否在线、OLED 上网络是否正常。",
        )
    if status == 401 or "Authentication" in msg:
        return IotdaError(
            "认证失败（401）" + tail,
            "AK/SK 不对，或者不是这个华为云账号下的密钥；也可能是标准版需要衍生签名——"
            "把 config_local.py 里的 IOTDA_DERIVED_AUTH 改成 \"on\" 再试。",
        )
    if code == "IOTDA.014016" or "not online" in msg.lower():
        return IotdaError(
            "设备不在线（403 IOTDA.014016）" + tail,
            "平台不允许给离线设备下发命令。先给 STM32/ESP8266 上电、确认连上热点，"
            "等页面顶部显示「设备：在线」再点。",
        )
    if status == 403:
        return IotdaError(
            "没有权限（403 %s）%s" % (code, tail),
            "错误信息：%s。若不是 IOTDA.000021，按提示处理；000021 先检查 "
            "IOTDA_INSTANCE_ID 是否留空。" % msg,
        )
    if status == 404:
        return IotdaError(
            "找不到设备或实例（404）" + tail,
            "检查 device_id / instance_id 是否正确，以及 endpoint 的区域是不是 cn-north-4。",
        )
    return IotdaError(
        "IoTDA 返回错误：%s %s" % (code, msg) + tail,
        "对照 request_id 在 IoTDA 控制台或工单里查；HTTP 状态码 %s。" % status,
    )


def _run(cfg: IotdaConfig, fn):
    """统一跑一次 API 调用，把 SDK 异常翻译成 IotdaError。"""
    client = _build_client(cfg)
    try:
        return fn(client)
    except IotdaError:
        raise
    except Exception as exc:  # noqa: BLE001 - 这里就是要收口所有 SDK 异常
        raise _translate_error(exc, cfg) from exc


# 读：设备影子 / 设备状态
def fetch_shadow(cfg: IotdaConfig) -> Dict[str, Any]:
    """读设备影子 reported 区，返回 properties / event_time / data_age_sec / service_id。"""
    sdk = _sdk()
    request = sdk.ShowDeviceShadowRequest(
        device_id=cfg.device_id,
        instance_id=_clean(cfg.instance_id),
    )
    response = _run(cfg, lambda client: client.show_device_shadow(request))

    services = list(response.shadow or [])
    chosen = None
    merged: Dict[str, Any] = {}
    for item in services:
        if item.service_id == cfg.service_id and item.reported and item.reported.properties:
            chosen = item
            break
        if item.reported and item.reported.properties:
            merged.update(item.reported.properties)
            if chosen is None:
                chosen = item

    if chosen is None:
        raise IotdaError(
            "设备影子是空的",
            "设备还没上报过属性，或者产品模型里没有这些属性。"
            "先在 IoTDA 控制台看设备是否在线、有没有上报记录。",
        )

    props = dict(chosen.reported.properties or merged)
    event_time = getattr(chosen.reported, "event_time", None)

    return {
        "properties": props,
        "event_time": event_time,
        "data_age_sec": _age_seconds(event_time),
        "service_id": chosen.service_id,
    }


def fetch_device(cfg: IotdaConfig) -> Dict[str, Any]:
    """查设备基础信息（主要用在线状态）。权限不足时由调用方决定是否忽略。"""
    sdk = _sdk()
    request = sdk.ShowDeviceRequest(
        device_id=cfg.device_id,
        instance_id=_clean(cfg.instance_id),
    )
    response = _run(cfg, lambda client: client.show_device(request))
    return {
        "id": response.device_id,
        "name": response.device_name,
        "status": response.status,
        "active_time": response.active_time,
    }


def _age_seconds(event_time: Optional[str]) -> Optional[int]:
    """影子时间（20261125T081000Z，UTC）到现在的秒数。"""
    if not event_time:
        return None
    try:
        stamp = datetime.strptime(event_time, "%Y%m%dT%H%M%SZ").replace(tzinfo=timezone.utc)
    except ValueError:
        return None
    return max(0, int((datetime.now(timezone.utc) - stamp).total_seconds()))


# 写：同步命令（三条命令共用一条通道）
def _send_command(cfg: IotdaConfig, command_name: str,
                  paras: Dict[str, Any]) -> Dict[str, Any]:
    """下发一条同步命令，并检查平台带回的 error_code。

    200 不代表设备执行了：设备 20 秒内没回应会带回 IOTDA.014111，
    必须当失败处理，否则页面显示成功而设备没动。
    """
    sdk = _sdk()
    body = sdk.DeviceCommandRequest(
        service_id=cfg.service_id,
        command_name=command_name,
        paras=paras,
    )
    request = sdk.CreateCommandRequest(
        device_id=cfg.device_id,
        instance_id=_clean(cfg.instance_id),
        body=body,
    )

    started = datetime.now()
    response = _run(cfg, lambda client: client.create_command(request))
    elapsed_ms = int((datetime.now() - started).total_seconds() * 1000)

    error_code = getattr(response, "error_code", None)
    if error_code:
        raise IotdaError(
            "命令未执行成功：%s" % (getattr(response, "error_msg", "") or error_code),
            "平台已经下发，但设备 20 秒内没有响应（IOTDA.014111 就是这种情况）。"
            "设备在线但 STM32 主循环没跑时会这样：看 OLED 上报计数是否在变、复位开发板。",
        )

    return {
        "command_id": getattr(response, "command_id", None),
        "response": getattr(response, "response", None),
        "error_code": getattr(response, "error_code", None),
        "error_msg": getattr(response, "error_msg", None),
        "elapsed_ms": elapsed_ms,
    }


def send_lid(cfg: IotdaConfig, bin_id: int, lid_on: bool) -> Dict[str, Any]:
    """下发 control_lid：bin_id 1~4 对应四个桶，0 = 四路一起动；lid_on 开/关盖。"""
    if bin_id not in (0, 1, 2, 3, 4):
        raise IotdaError("bin_id 只能是 0~4", "0 表示四路一起动作。")

    return _send_command(cfg, COMMAND_CONTROL_LID, {
        # 固件用自制 JSON 解析，bool/int 和字符串都认；这里保持 JSON 原生类型
        "lid_switch": bool(lid_on),
        "bin_id": int(bin_id),
    })


def send_photo(cfg: IotdaConfig) -> Dict[str, Any]:
    """让 ESP32-CAM 拍照（take_photo 无参数）。

    命令成功的语义是"已排队"而非"已拍好"；实际结果看 received_photos 里有没有新文件。
    """
    return _send_command(cfg, COMMAND_TAKE_PHOTO, {})


def set_report_interval(cfg: IotdaConfig, seconds: int) -> Dict[str, Any]:
    """修改设备属性上报周期（秒，1~3600）。"""
    seconds = int(seconds)
    if seconds < 1 or seconds > 3600:
        raise IotdaError("上报周期只能是 1~3600 秒", "按秒填，例如 10。")
    return _send_command(cfg, COMMAND_SET_REPORT_INTERVAL, {"interval": seconds})


def config_summary(cfg: IotdaConfig) -> Dict[str, str]:
    """给 /api/health 和自检脚本用的脱敏摘要。"""
    return {
        "endpoint": cfg.endpoint,
        "region": cfg.region,
        "device_id": cfg.device_id,
        "service_id": cfg.service_id,
        "instance_id": cfg.instance_id or "(未使用)",
        "derived_auth": cfg.derived_auth,
        "ak": cfg.masked_ak,
    }
