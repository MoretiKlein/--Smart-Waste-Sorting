# 智能垃圾分类（STM32F103 + ESP8266 + ESP32-CAM + 华为云 IoTDA）

## 这是什么

一套面向四分类投放的智能垃圾分类装置：

```
人走近 ──> 人体感应触发 ──> ESP32-CAM 拍照 ──> 云端 AI 识别
                                                    │
        桶盖自动关闭 <── 投放结束 <── 对应桶盖自动打开 ┘
                    │
                    └──> 四类垃圾状态上报华为云 IoTDA
```

三个处理器各管一段：STM32 做实时控制与状态机，ESP8266 专门跑 MQTT 上行，
ESP32-CAM 专门拍照并调 AI —— 谁卡住都不拖死另外两个。

## 功能

- **四路舵机开盖**：`PA0~PA3` 输出 PWM（TIM2），分别控制 4 个桶盖
- **人体感应（HC-SR501）**：人走近 → 自动拍照 → AI → 开对应桶盖 → **自动关盖**
- **拍照门**：PIR / 按键 / 云端三条触发源共用一套最小间隔 + 在飞保护
- **云端上报**：4 类垃圾满溢度 + 聚合桶盖 + 每个桶盖开合，上报周期可由云端下发修改
- **云端命令**：
  - `control_lid(lid_switch, bin_id)` —— 开/关指定桶盖，`bin_id=0` 表示四路一起动作
  - `set_report_interval(interval)` —— 修改上报间隔
  - `take_photo` —— 让 ESP32-CAM 拍一张走 AI 识别
- **本地交互**：上电自动连网；`PB1` 手动触发拍照；OLED 显示状态；`PB15` 指示灯有人亮
- **联网自愈**：链路断了自动分级恢复（只重建 MQTT → 重连 WiFi → 硬复位模块）
- **本机网页监控**：满溢度、每桶桶盖状态与开关、拍照墙、趋势、告警、二维码、大屏、CSV 导出
  （本机 Python 网关代持 AK/SK 调 IoTDA 应用侧 API，不改固件、不需要云服务器）

## 文档地图

**一份主题只在一个地方维护**，其他文档只做指向。引脚表若在两处各写一份，容易出现同一个
引脚被两个外设占用的情况，例如人体感应驱动占用 `PA0`，与 1 号桶舵机的 `TIM2_CH1` 冲突。

| 想知道 | 看这里 |
|---|---|
| **引脚怎么接** | `接线图.md` 第 2 节（引脚总表）、第 3 节（逐外设接线） |
| 电源怎么分、电流够不够、四个坑 | `接线图.md` 第 1 节 |
| 上电顺序、接线检查清单、故障速查 | `接线图.md` 第 5~7 节 |
| 舵机 PWM 等接线相关参数 | `接线图.md` 第 8 节 |
| 桶号 ↔ 类别 ↔ 舵机脚 ↔ AI 关键词 | `接线图.md` 第 9 节 |
| 打 PCB：连接器定义 / BOM / 走线 / 打样 | `底板设计.md` |
| 软件架构、主循环、**拍照门、自动关盖** | `技术框架.md` 第 4 节 |
| 串口行协议、MQTT 主题、AI 接口 | `技术框架.md` 第 5 节 |
| 通信参数（波特率 / 端口 / 服务地址） | `技术框架.md` 第 8.3 节 |
| 技术难点与解决方案汇总 | `技术框架.md` 第 6、7 节 |
| **网页怎么看数据、怎么开关桶盖** | `网页展示/README.md`（架构与接口见 `技术框架.md` 第 2.2、5.5 节） |
| `Cloud.c` 的函数级说明 | `函数说明/Cloud.md` |

> 接线时**只记一件事就够**：**串口一律交叉接**（A 的 TX 接 B 的 RX）。
> TX 接 TX 是最常见、也最难自己发现的错误。

## 目录结构

```
├── Project.uvprojx      Keil MDK 工程文件（工程本体）
├── User/                主程序、中断服务函数
│   └── main.c           主逻辑：拍照门、自动关盖、上报、命令处理、UI
├── HardWare/            硬件驱动（13 个模块）
│   ├── App_Config.h     ★ WiFi / 华为云凭据等配置
│   ├── Cloud.c/.h       华为云 IoTDA 属性上报与命令解析、桶盖状态表
│   ├── ESP8266.c/.h     ESP8266 AT 指令驱动 + 链路看护与自愈
│   ├── NetCheck.c/.h    联网分步自检（连不上云端时把卡点显示在 OLED 上）
│   ├── ESP32CAM.c/.h    ESP32-CAM 串口协议驱动
│   ├── HC_SR501.c/.h    HC-SR501 人体感应（EXTI 边沿捕获 + 屏蔽期 + 冷却）
│   ├── Servo.c/.h       四路舵机角度标定与控制
│   ├── PWM.c/.h         TIM2 PWM 输出
│   ├── OLED.c/.h        0.96" OLED 显示驱动
│   ├── Key.c/.h         按键扫描
│   ├── LED.c/.h         已废弃（PA1/PA2 让给了舵机，不要调用）
│   └── USART.c/.h       串口初始化、RXNE 中断 + 环形缓冲
├── System/              Delay 延时
├── Library/             STM32F10x 标准外设库
├── Start/               CMSIS 内核文件、启动文件、stm32f10x.h
├── DebugConfig/         Keil 调试器配置
├── 函数说明/            单文件 API 说明（目前有 Cloud.md）
├── ESP32CAM_Node/
│   └── f103_camera/
│       └── f103_camera.ino   ESP32-CAM 端固件（Arduino）
├── PC_Server/
│   ├── upload_server.py      电脑端照片接收服务（Python 标准库，零依赖）
│   └── config_local.py.example  → OBS 凭据模板（复制成 config_local.py，不入库）
├── 网页展示/              ★ 本机网页监控（独立小工程，见里面的 README）
│   ├── iotda_gateway.py      本机网关（页面 + 状态/开关/拍照/周期/照片/历史）
│   ├── iotda_client.py       IoTDA 应用侧封装（AK/SK 签名、影子、命令）
│   ├── iotda_check.py        命令行自检（先跑它，再开网页）
│   ├── history_store.py      满溢度历史（本地 SQLite，history.db 不入库）
│   ├── web/index.html        监控页面（单文件，无外部依赖）
│   ├── config_local.py.example  网页凭据模板（不入库）
│   ├── requirements.txt      华为云 SDK 依赖
│   ├── start_gateway.bat     双击启动（正式）
│   └── start_gateway_mock.bat  双击启动（演示模式，假数据）
├── 接线图.md            ★ 硬件唯一真相
├── 底板设计.md          PCB 设计输入
└── 技术框架.md          软件架构与技术难点
```

## 编译与烧录

1. 用 **Keil MDK5** 打开 `Project.uvprojx`
2. 芯片型号：STM32F103C8（`startup_stm32f10x_md.s`）
3. 编译后下载到开发板

`Objects/`、`Listings/` 是编译产物，已在 `.gitignore` 中排除，首次打开工程重新编译即可生成。

ESP32-CAM 端用 Arduino IDE 打开 `ESP32CAM_Node/f103_camera/f103_camera.ino` 烧录。

> ⚠️ **加新文件到工程时先关 Keil。** 否则 Keil 保存工程时会把外部对
> `Project.uvprojx` 的改动整份覆盖掉，表现为"文件明明加了，编译时说不存在"。

## 配置说明

### 云与 WiFi 凭据

集中在 `HardWare/App_Config.h`：

```c
#define WIFI_SSID        "..."
#define WIFI_PASSWORD    "..."
#define HUAWEI_MQTT_HOST "..."
#define HUAWEI_DEVICE_ID "..."
#define HUAWEI_PASSWORD  "..."
```

请替换为自己的热点名称、密码和 IoTDA 设备信息。云端还需要在产品模型中定义好
`control_lid`、`set_report_interval`、`take_photo` 三条命令，以及
`lid_1_status` ~ `lid_4_status` 四个分桶桶盖属性，否则下发的参数/上报的属性会被模型校验拦掉。

### 网页监控凭据（应用侧）

网页不看 `App_Config.h`，它用的是华为云**应用侧 API**（AK/SK 签名），凭据单独放：

```bash
cd 网页展示
copy config_local.py.example config_local.py
```

最少填 `IOTDA_AK`、`IOTDA_SK`、`IOTDA_PROJECT_ID` 三项，其余可自动推导。
`config_local.py` 已在 `.gitignore` 里，不会入库。

完整步骤、排错和已知限制见 **`网页展示/README.md`**。

### 编译开关（`main.c` 顶部）

| 宏 | 默认 | 作用 |
| --- | --- | --- |
| `DEMO_FILL_LEVEL` | `1` | `1` = 上报示例值（未接传感器时用），接真实传感器后改 `0` |
| `SERVO_ENABLE` | `1` | `1` = 启用四路舵机（占 `PA0~PA3`），`0` = 完全不碰这四个脚 |
| `CLOUD_REQUIRED` | `1` | `1` = 正式运行，连不上云端不进主循环；`0` = 离线调试 |
| `PIR_AUTO_FLOW` | `1` | `1` = 人走近自动拍照开盖；`0` = 只显示 `PIR1`/`PIR0`，不自动动作 |
| `PIR_LAMP_ENABLE` | `1` | `1` = 启用 `PB15` 指示灯；`0` = 整块去掉 |

### 节奏参数

| 宏 | 默认 | 作用 |
| --- | --- | --- |
| `SHOT_MIN_INTERVAL_MS` | `5000` | 两次拍照的最小间隔（三条触发源共用） |
| `SHOT_BUSY_TIMEOUT_MS` | `25000` | 一次拍照事务的最长在飞时间（超时兜底） |
| `AUTO_CLOSE_MS` | `15000` | 人不再有动作后，再等多久关盖 |
| `AUTO_CLOSE_MAX_MS` | `60000` | 开盖的绝对上限，到点必关 |
| `HC_SR501_WARMUP_MS` | `30000` | 人体感应上电屏蔽期（在 `HC_SR501.h` 里） |
| `HC_SR501_COOLDOWN_MS` | `3000` | 硬件层防重复脉冲（业务间隔在上面） |

> 这些默认值按常规投放节奏选取。人流量或投放节奏不同时应按需调整，并记录调整理由。

## 联网排错

`ESP_Start()` 需要连续通过 7 步（AT → CWMODE → CWJAP → MQTTUSERCFG →
MQTTCONNCFG → MQTTCONN → MQTTSUB），任何一步失败都只返回 0，
在 OLED 上表现成一样的 `Connect failed`。

所以连不上时程序会自动调用 `NetCheck_Run()` 做一次分步自检：

```
ESP8266 self-test
1.AT        OK      ← 模块供电 / TX-RX 是否交叉 / 是否共地 / 固件是否存在
2.CWMODE    OK      ← AT 指令能否正常执行
3.WiFi      OK      ← SSID、密码、是否为 2.4GHz 热点
4.MQTT cmd  OK      ← 固件是否为 ESP-AT 2.x（本项目用的新指令集）
```

第 4 步失败说明固件不是 ESP-AT 2.x，需要重新烧录模块固件。

**跑起来之后**还有一层看护：主循环每轮检查 `ESP_LinkOk()`，断了会显示
`Net lost` 并尝试自动恢复（只重建 MQTT → 重连 WiFi → 硬复位模块，逐级升级）。
恢复成功显示 `Net back` 并立刻补一条上报。

## 照片上传链路

```
华为云 IoTDA ──take_photo──> STM32 ──USART3 "SHOOT"──> ESP32-CAM
                                                          │ 拍照得到 JPEG
                                                          ▼
                                              HTTP POST 到电脑上的
                                              PC_Server/upload_server.py
                                                          │ 存盘
                                                          ▼
                                              (可选) 转传华为云 OBS
```

> 串口行协议（`PING`/`SHOOT`/`SHOT,<字节数>,OK`/`CLASS,<桶号>` 等）
> **只在 `技术框架.md` 第 5.2 节维护**，这里不重复。

### 电脑端服务

```bash
python PC_Server/upload_server.py
```

启动后会打印本机所有 IPv4 地址，找到**连手机热点那块网卡**的 IP，填进
`f103_camera.ino` 的 `SERVER_URL`。浏览器打开 `http://127.0.0.1:8080`
可以看到收到的照片。

> 第一次运行 Windows 会弹防火墙提示，**必须允许**，否则 ESP32 连不上。

要转传华为云 OBS 的话：把 `upload_server.py` 里的 `OBS_ENABLED` 改成 `True`，
填好 AK/SK/桶名/区域，再 `pip install esdk-obs-python` 即可。

## 功能范围

已实现：

- 四路舵机、OLED、按键
- ESP8266 接入华为云 IoTDA：属性上报 + 云端命令下发
- ESP32-CAM 通过 USART3 受 STM32 控制拍照
- 照片经 Wi-Fi 上传到电脑端接收服务（可选转传 OBS）
- HC-SR501 人体感应：自动拍照 → AI → 开盖 → 自动关盖
- 拍照门：三条触发源统一的间隔与在飞保护
- ESP8266 链路看护与分级自愈
- `PB15` 人体感应指示灯
- 本机网页监控：四类满溢度 + 每桶桶盖状态、按桶开关盖、拍照墙、
  上报周期下发、24 小时趋势、满溢告警、二维码 / 大屏 / CSV 导出
- 每桶桶盖状态上报（`lid_1_status` ~ `lid_4_status`），网页分桶显示开/关

已知限制（后续可扩展）：

- 四类垃圾桶的满溢度仍需真实传感器，未接时取自 `DEMO_FILL_LEVEL` 的示例值
- 串口协议暂不带请求号：`CLASS` 只有桶号，连续两次拍照时无法区分结果归属
- 照片转存 OBS 需要在云端控制台配置桶与转发，仓库内不含该配置

## 版本管理约定

**每完成一个可验证的功能节点，就要落一次提交 + 打一个标签**，这样任何一次改动把工程搞崩，
都能精确回退到"上一个跑通的时刻"。

### 提交信息格式

```
<类型>: <一句话标题>

<正文：为什么改 / 改了哪些文件 / 怎么验证的>
```

| 类型 | 用途 |
| --- | --- |
| `feat` | 新功能 |
| `fix` | 修 bug |
| `docs` | 只改文档或注释 |
| `refactor` | 重构，功能不变 |
| `chore` | 杂项（配置、往工程里加文件等） |

### 标准动作

```bash
git add -A
git status                    # 确认没有误加编译产物
git commit -F <信息文件>       # 信息文件用 UTF-8，避免 Windows 下中文乱码
git tag -a vX.Y.Z -m "<这一版做了什么>"
git push                      # 已开 push.followTags，标签会跟着一起推
```

> ⚠️ **`git push` 默认不推送标签**——这是 Git 的设计，不是 bug。
> 只推分支上的提交，标签要显式推。
>
> 本仓库已设置 `git config push.followTags true`：只要标签是**注解标签**
> （用 `git tag -a` 建的）并且指向本次推送的提交，就会自动跟着推。
>
> 如果哪天发现 GitHub 的 Tags 页上看不到新标签，手动补推：
>
> ```bash
> git push origin vX.Y.Z     # 推单个标签
> git push --tags            # 推所有本地标签
> ```
>
> 自查：`git ls-remote --tags origin` 能看到才算真的上去了。

### 版本

开源版从本仓库的初始提交开始；第一次公开时可以打 `v1.0.0` 标签。


## 开源版说明

- 仓库里**不含真实 WiFi 密码、IoTDA 设备密钥**，全部是 `YOUR_...` 占位。
- STM32：复制 `HardWare/App_Config.local.h.example` 为 `App_Config.local.h`，
  填好后在 Keil 的 `C/C++ -> Define` 加 `APP_CONFIG_LOCAL`。
- ESP32-CAM：复制 `ESP32CAM_Node/f103_camera/secrets.h.example` 为 `secrets.h`。
- 网页：复制 `网页展示/config_local.py.example` 为 `config_local.py`，
  填 AK/SK 和项目 ID。
- 照片接收（可选）：复制 `PC_Server/config_local.py.example` 为
  `config_local.py`，填 OBS 配置。
- 满溢度默认是 `DEMO_FILL_LEVEL=1` 的示例值；接真实传感器后改成 `0`。
- 许可证：MIT（见 `LICENSE`）；STM32 标准外设库等第三方组件见
  `THIRD_PARTY_NOTICES.md`。
