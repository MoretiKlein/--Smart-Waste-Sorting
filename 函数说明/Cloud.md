# Cloud.c 函数说明

> 华为云协议层。负责「把数据包装成华为云格式发出去」和「把云端命令拆开执行」，
> 本身不采集数据，也不直接操作串口和舵机。

---

## 一、对外接口（`main.c` 调用的 6 个）

| 函数 | 一句话作用 | 谁调它 |
|---|---|---|
| `Cloud_ProcessPendingCommand` | 处理一条云端命令（`control_lid` / `set_report_interval` / `take_photo`） | 主循环每轮 |
| `Cloud_ReportTrashProperties` | 把 4 类满溢度 + 聚合桶盖 + 每桶桶盖状态上报华为云 | 主循环（定时） |
| `Cloud_GetReportInterval` | 读出当前上报周期 | 主循环判断要不要上报 |
| `Cloud_GetLidStatus` | 读"汇总"桶盖状态（任一开着就算 1），用于上报 | 主循环 |
| `Cloud_GetLidStatusBin` | 读某一个桶的盖状态，用于 OLED 显示 | 主循环 |
| `Cloud_OpenLidAuto` | AI 认出来后开对应桶的盖 | 主循环 |

## 二、内部工具（`static`，只在本文件用）

| 函数 | 作用 |
|---|---|
| `JSON_GetString` | 从 JSON 里抠出一个字段（`bin_id`、`lid_switch` 等） |
| `Cloud_BuildTrashPayload` | 把数据拼成华为云要求的 JSON |
| `Cloud_ApplyLid` | 改状态表 + 驱动舵机（**所有开盖动作的唯一出口**） |

---

## 三、三条调用链

### 链 1️⃣ 上报线

```
main（每 10 秒）
   └─> Cloud_ReportTrashProperties
          └─> Cloud_BuildTrashPayload        （拼 JSON）
                 └─> ESP_MqttPublish          （→ ESP8266 → 华为云）
```

### 链 2️⃣ 命令线

```
main（每轮）
   └─> Cloud_ProcessPendingCommand
          ├─> JSON_GetString                  （抠 service_id / command_name / 参数）
          │
          ├─[control_lid]──────────> Cloud_ApplyLid ──> Servo_SetLidState（→ 舵机）
          │                              └─ 四路一起时插 Delay_ms 错开
          │
          ├─[set_report_interval]──> 改 Cloud_ReportInterval_ms
          │
          ├─[take_photo]───────────> ESP32CAM_Shoot（→ ESP32-CAM）
          │
          └─> ESP_MqttPublish                 （回命令响应 result_code）
```

### 链 3️⃣ AI 开盖线

```
main（收到 CLASS 事件）
   └─> Cloud_OpenLidAuto
          └─> Cloud_ApplyLid ──> Servo_SetLidState（→ 舵机）
```

---

## 四、一张图看懂

```
                    main.c
                      │
    ┌────────┬────────┼────────┬─────────┐
    │        │        │        │         │
  上报线    周期    盖状态   命令线    AI 开盖
    │        │        │        │         │
    ▼        ▼        ▼        ▼         ▼
┌───────────────────────────────────────────────┐
│                   Cloud.c                     │
│                                               │
│  ReportTrashProperties      ProcessPending    │
│         │                        │            │
│         ▼                        ▼            │
│  BuildTrashPayload         JSON_GetString     │
│         │                        │            │
│         │                        ├──> ESP32CAM_Shoot（拍照）
│         │                        │            │
│         │                        ▼            │
│         │                  Cloud_ApplyLid ◄───┘ OpenLidAuto
│         │                        │
│         ▼                        ▼
│    ESP_MqttPublish         Servo_SetLidState
│    （→ ESP8266）           （→ 4 路舵机）
└───────────────────────────────────────────────┘
```

---

## 五、一句话总结

> **`Cloud.c` 干三件事：**
> **① 把数据包装成华为云格式发出去（上报）**
> **② 把华为云的下行命令拆开、分派执行（命令）**
> **③ 维护"4 个桶盖开没开"这张状态表，并且是所有开盖动作的唯一出口**
>
> 它**不采集数据**（那是 `main.c` 的 `DEMO_FILL_LEVEL` / 传感器），
> 也**不直接碰串口和舵机**（交给 `ESP8266.c` / `Servo.c` / `ESP32CAM.c` 干）。

---

## 附：桶号约定

桶号 ↔ 类别 ↔ 舵机引脚的完整对照表**只在 `接线图.md` 第 9 节维护**，这里不重复。

四条和本文件直接相关的约定：

- 云端命令 `control_lid` 的 `bin_id` 取 1~4；取 0 或不带该参数表示四路一起动作。
- 代码里数组下标是 0~3，所以有 `Cloud_LidStatus[BinID - 1u]` 这个转换。
- AI 结果开盖走 `Cloud_OpenLidAuto()`，自动关盖走 `Cloud_CloseLidAuto()`，
  两者都内部复用 `Cloud_ApplyLid()` —— 所以桶盖状态表和舵机位置永远同步，
  上报的 `lid_status` 不会和实际不一致。
- `take_photo` 命令**不直接发 SHOOT**，只置一个请求标志，由 `main.c` 的拍照门
  统一决定发不发（见 `Cloud_PopShotRequest()`）。所以它回的 `success`
  语义是"命令已收到并排队"，不是"照片已经拍好"。
- 上报 JSON 里除了聚合的 `lid_status`，还有 `lid_1_status` ~ `lid_4_status`
  四个分桶状态（由 `Cloud_BuildTrashPayload` 直接读 `Cloud_LidStatus` 表生成，
  `main.c` 不用改）。`App_Config.h` 的 `REPORT_PER_BIN_LID=0` 可以退回旧格式，
  但对应产品模型必须建好这 4 个属性，否则平台会拦上报。
