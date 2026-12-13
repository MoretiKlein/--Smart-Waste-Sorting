#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
============================================================
 iotda_check.py —— 华为云 IoTDA 连通性自检（命令行版）
============================================================

先跑这个，再开网页。它只做三件事，任何一步失败都会直接告诉你
是"密钥错了""权限不够""设备没上线"还是"域名写错"：

    1. 读一次设备影子      -> 证明 AK/SK、endpoint、project_id 都对
    2. 查一次设备在线状态  -> 证明 device_id / instance_id 对
    3. （可选）发一次关盖  -> 证明命令通道通，且网页开盖不会是空的

用法（在 网页展示 目录下）：
    python iotda_check.py                 # 只看数据，不动舵机
    python iotda_check.py --close 0       # 四路一起关（最安全的动作测试）
    python iotda_check.py --open 2        # 只开 2 号桶（厨余），测完记得关
    python iotda_check.py --close 2

退出码：0 = 全部通过；1 = 有一步失败。
============================================================
"""

from __future__ import annotations

import argparse
import sys

import iotda_client as iotda


def _print_summary(cfg: iotda.IotdaConfig) -> None:
    print("=" * 60)
    print(" 配置")
    print("=" * 60)
    for key, value in iotda.config_summary(cfg).items():
        print("  %-12s %s" % (key, value))
    print()


def _print_shadow(cfg: iotda.IotdaConfig) -> None:
    print("=" * 60)
    print(" 设备影子（reported 区）")
    print("=" * 60)
    shadow = iotda.fetch_shadow(cfg)
    props = shadow["properties"]
    for prop, label in iotda.FILL_PROPERTIES:
        value = props.get(prop, "—")
        print("  %-6s %-26s %s" % (label, prop, value))
    lid = props.get(iotda.PROPERTY_LID_STATUS)
    print("  %-6s %-26s %s" % ("桶盖", iotda.PROPERTY_LID_STATUS,
                               "开（至少一路）" if lid else "关"))
    for index in range(1, 5):
        key = "lid_%d_status" % index
        if key in props:
            print("  %d号桶  %-26s %s" % (index, key, "开" if props[key] else "关"))
    age = shadow.get("data_age_sec")
    print("  数据时间 %s（%s 秒前）" % (shadow.get("event_time"), age if age is not None else "?"))
    if age is not None and age > 60:
        print("  ⚠ 数据已经 %s 秒没更新，先确认设备是否在线、ESP8266 是否在断线重连" % age)
    print()


def _print_device(cfg: iotda.IotdaConfig) -> None:
    print("=" * 60)
    print(" 设备状态")
    print("=" * 60)
    info = iotda.fetch_device(cfg)
    print("  %-8s %s" % ("名称", info.get("name") or "—"))
    print("  %-8s %s" % ("device_id", info.get("id")))
    print("  %-8s %s" % ("状态", info.get("status") or "—"))
    print()


def _send(cfg: iotda.IotdaConfig, bin_id: int, lid_on: bool) -> None:
    action = "开盖" if lid_on else "关盖"
    target = "四路一起" if bin_id == 0 else "%d 号桶" % bin_id
    print("=" * 60)
    print(" 下发命令：%s —— %s" % (target, action))
    print("=" * 60)
    result = iotda.send_lid(cfg, bin_id, lid_on)
    print("  command_id  %s" % result.get("command_id"))
    print("  设备响应    %s" % (result.get("response") or "—"))
    print("  耗时        %s ms" % result.get("elapsed_ms"))
    if result.get("error_code"):
        print("  error       %s %s" % (result.get("error_code"), result.get("error_msg")))
    print()


def main() -> int:
    parser = argparse.ArgumentParser(
        description="华为云 IoTDA 连通性自检（默认只读，加参数才会动舵机）",
    )
    parser.add_argument("--open", dest="open_bin", type=int, metavar="N",
                        help="开 N 号桶盖（1~4，0=四路一起）")
    parser.add_argument("--close", dest="close_bin", type=int, metavar="N",
                        help="关 N 号桶盖（1~4，0=四路一起）")
    args = parser.parse_args()

    try:
        cfg = iotda.load_config()
        _print_summary(cfg)
        _print_device(cfg)
        _print_shadow(cfg)

        if args.close_bin is not None:
            _send(cfg, args.close_bin, False)
        if args.open_bin is not None:
            _send(cfg, args.open_bin, True)
            print("提示：测完记得 `python iotda_check.py --close %d` 关回去。\n" % args.open_bin)

    except iotda.IotdaError as exc:
        print()
        print("✗ 失败：%s" % exc.message)
        if exc.hint:
            print("  %s" % exc.hint.replace("\n", "\n  "))
        return 1
    except KeyboardInterrupt:
        print("\n已取消。")
        return 130

    print("✓ 自检通过。接下来可以运行：python iotda_gateway.py")
    return 0


if __name__ == "__main__":
    sys.exit(main())
