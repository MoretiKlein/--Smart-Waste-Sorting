#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
============================================================
 history_store.py —— 满溢度历史（本地 SQLite）
============================================================

网关每分钟把设备影子里的四个满溢度存一条，页面画 24 小时曲线。
只存在本机 网页展示/history.db，不上传、不入库（.gitignore 已排除）。

为什么不放内存：
    关掉网关再打开，曲线还在，答辩演示不用"等十分钟攒数据"。

注意：这里的连接都显式 close()，不要用 `with sqlite3.connect(...)`——
它只提交事务、不关连接，Windows 上会一直占着文件，删都删不掉。
"""
from __future__ import annotations

import os
import sqlite3
import threading
import time
from typing import Any, Dict, List

HERE = os.path.dirname(os.path.abspath(__file__))
DB_PATH = os.path.join(HERE, "history.db")

_LOCK = threading.Lock()


def _connect():
    return sqlite3.connect(DB_PATH, timeout=5)


def init(path: str = DB_PATH) -> None:
    global DB_PATH
    DB_PATH = path
    conn = _connect()
    try:
        conn.execute(
            """
            CREATE TABLE IF NOT EXISTS samples (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                ts INTEGER NOT NULL,
                recyclable INTEGER,
                kitchen INTEGER,
                other INTEGER,
                hazardous INTEGER,
                lid INTEGER
            )
            """
        )
        conn.execute("CREATE INDEX IF NOT EXISTS idx_samples_ts ON samples(ts)")
        conn.commit()
    finally:
        conn.close()


def last_ts() -> int:
    conn = _connect()
    try:
        row = conn.execute("SELECT MAX(ts) FROM samples").fetchone()
        return int(row[0] or 0)
    except sqlite3.Error:
        return 0
    finally:
        conn.close()


def record(properties: Dict[str, Any], min_gap_sec: int = 55) -> bool:
    """存一条样本；距上一条不足 min_gap_sec 就跳过。

    返回 True 表示真的写了，False 表示被节流或数据不全。
    """
    levels = {}
    for key, name in (
        ("recyclable", "recyclable_fill_level"),
        ("kitchen", "kitchen_fill_level"),
        ("other", "other_fill_level"),
        ("hazardous", "hazardous_fill_level"),
    ):
        value = properties.get(name)
        if not isinstance(value, (int, float)):
            return False
        levels[key] = int(value)

    now = int(time.time())
    if now - last_ts() < min_gap_sec:
        return False

    lid = 1 if properties.get("lid_status") is True else 0
    with _LOCK:
        conn = _connect()
        try:
            conn.execute(
                "INSERT INTO samples(ts, recyclable, kitchen, other, hazardous, lid) "
                "VALUES (?, ?, ?, ?, ?, ?)",
                (now, levels["recyclable"], levels["kitchen"],
                 levels["other"], levels["hazardous"], lid),
            )
            conn.commit()
        finally:
            conn.close()
    return True


def query(hours: int = 24, max_points: int = 240) -> List[Dict[str, int]]:
    hours = max(1, min(168, int(hours)))
    since = int(time.time()) - hours * 3600
    conn = _connect()
    try:
        rows = conn.execute(
            "SELECT ts, recyclable, kitchen, other, hazardous "
            "FROM samples WHERE ts >= ? ORDER BY ts",
            (since,),
        ).fetchall()
    except sqlite3.Error:
        return []
    finally:
        conn.close()

    if len(rows) > max_points:
        step = len(rows) / float(max_points)
        rows = [rows[min(len(rows) - 1, int(i * step))] for i in range(max_points)]

    return [
        {"t": int(row[0]), "r": row[1], "k": row[2], "o": row[3], "h": row[4]}
        for row in rows
    ]


def export_rows(hours: int = 24) -> List[Dict[str, int]]:
    """导出用：窗口内所有样本，不降采样。"""
    return query(hours, max_points=100000)
