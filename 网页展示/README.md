# 网页展示 · 云端监控（本机运行）

> 一句话：**本机跑一个小网关，浏览器就能看四个桶的满溢度、点按钮开关桶盖。**
> 不需要云服务器、不需要改固件、不需要加传感器。

本目录是独立小工程：除了读 `HardWare/App_Config.h`（设备 ID）和 `User/main.c`
（判断是不是演示数据）之外，不依赖仓库里的其他代码；和 `PC_Server/` 的照片接收
服务互不影响。

```
浏览器页面  ──HTTP──>  本机网关(Python)  ──HTTPS──>  华为云 IoTDA 应用侧 API
 127.0.0.1:8765        持有 AK/SK 并签名          ├─ 读：设备影子（reported 区）
                                                    └─ 写：control_lid 同步命令
```

设备（STM32 + ESP8266）仍然照旧连 IoTDA，**完全不需要知道网页的存在**。

---

## 一、为什么必须有一个网关

浏览器不能直接调 IoTDA 应用侧 API，三个原因：

1. 应用侧 API 要 **AK/SK 签名**。把密钥写进网页 JS，等于公开给每个打开页面的人。
2. IoTDA 应用侧 API **不带 CORS 头**，浏览器跨域会被拦掉。
3. 设备侧虽然支持 MQTT over WebSocket（wss 443），但**设备只能收自己那条设备的命令、看不到自己的属性上报**，拿来做监控台是反的。

所以密钥只留在本机 Python 进程里，网页只跟这个进程说话。

---

## 二、读和写分别走哪条接口

| 用途 | 接口 | 说明 |
|---|---|---|
| 看满溢度 / 桶盖状态 | `GET /v5/iot/{project_id}/devices/{device_id}/shadow` | 读 `reported` 区，**不打扰设备** |
| 设备在不在线 | `GET /v5/iot/{project_id}/devices/{device_id}` | 页面顶部状态灯 |
| 开 / 关桶盖 | `POST /v5/iot/{project_id}/devices/{device_id}/commands` | `service_id=device_control_service`、`command_name=control_lid`、`paras={"lid_switch":true,"bin_id":2}`，平台最多等设备 **20 秒** |

两个容易踩的坑：

- **不要用「查询设备属性」接口看数据**：`GET .../properties` 是平台主动去问设备，
  STM32 没实现属性查询订阅，会 20 秒超时。看历史值只能读设备影子。
- **应用侧域名不是设备侧那个**：设备侧是 `...iotda-device...`，
  应用侧是 `...iotda-app...`，填错就是连不上。

---

## 三、第一次配置（5 分钟）

### 1. 准备四个值

| 值 | 从哪来 |
|---|---|
| AccessKeyId / SecretAccessKey | IAM → 用户 → 安全设置 → 访问密钥 → **新增访问密钥**（`credentials.csv` 只给一次） |
| `project_id` | 控制台右上角 → 我的凭证 → API 凭证 → 项目列表 → 华北-北京四 |
| 应用侧 endpoint | IoTDA 控制台 → 总览 → 接入信息 → 应用侧（HTTPS） |
| 实例 ID（一般不用填） | IoTDA 控制台 → 总览 → 实例 ID；**留空即可**，填了反而可能 403 |

> 想更安全：建一个只给 IoTDA 权限的子用户，别用主账号 AK/SK。
> 密钥**不要**发到聊天里、不要截图不遮。

### 2. 填进 `config_local.py`

```bash
cd 网页展示
copy config_local.py.example config_local.py
```

编辑 `config_local.py`，最少填这三项：

```python
IOTDA_AK = "..."
IOTDA_SK = "..."
IOTDA_PROJECT_ID = "..."
```

`IOTDA_ENDPOINT` 留空会自动从 `HardWare/App_Config.h` 的 `HUAWEI_MQTT_HOST`
推导（把 `iotda-device` 换成 `iotda-app`）。`IOTDA_INSTANCE_ID` 保持留空。

`config_local.py` 已在 `.gitignore` 里，不会被提交。

### 3. 装依赖（只有网页用到）

```bash
pip install -r requirements.txt -i https://repo.huaweicloud.com/repository/pypi/simple
```

走华为云镜像，国内通常几十秒。`PC_Server/upload_server.py` 仍然是零依赖，不受影响。

---

## 四、先自检，再开网页

```bash
cd 网页展示
python iotda_check.py
```

看到四类满溢度 + 设备在线，就说明密钥、权限、endpoint 全对了。

想验证命令通道（会真的动舵机）：

```bash
python iotda_check.py --close 0     # 四路一起关，最安全的动作测试
python iotda_check.py --open 2      # 只开 2 号桶，测完记得关
```

然后启动网页：

```bash
python iotda_gateway.py --open
```

浏览器打开 **http://127.0.0.1:8765**（同一 Wi-Fi 的手机用启动时打印的局域网地址）。
`--open` 会在启动 1 秒后自动打开默认浏览器；双击 `start_gateway.bat` 也会自动打开。

> ⚠️ **不要直接双击 `web/index.html`。** 页面要由网关提供，直接打开没有后端接口，
> 会提示"连不上"。一定要先启动网关，再访问 `http://127.0.0.1:8765`。

不想配密钥、只想看页面长什么样：

```bash
python iotda_gateway.py --mock --open
```

或者直接双击 `start_gateway_mock.bat`。演示模式不需要 AK/SK、不需要装 SDK，
也不会碰真实设备。

---

## 五、页面能做什么

- 四张卡片：可回收物 / 厨余 / 其他 / 有害，显示满溢度百分比和进度条
  （≥80% 红色、≥60% 黄色、**≥90% 卡片红框 + 顶部告警**）
- 每张卡：**桶盖：开启 / 关闭**（来自 `lid_1_status` ~ `lid_4_status`）
- 每张卡：**开盖 / 关盖** 两个按钮（对应 `bin_id` 1~4）
- 底部：**全部开盖 / 全部关盖**（`bin_id=0`，固件会错开 300ms 逐个动）
- **拍一张**：发 `take_photo`，下面「最近拍照」显示 PC_Server 收到的照片
- **上报周期**：填秒数下发 `set_report_interval`（1~3600）
- **满溢度趋势**：24 小时折线图，数据来自网关每分钟存的本地历史
- **液体桶**：每张卡右侧一个桶，液面高度 = 满溢度，颜色随阈值变化；
  桶盖随 `lid_x_status` 开合，数字变化有滚动动画
- **二维码**：右上角「二维码」列出本机所有局域网地址并生成扫码图（多网卡时一次看全）
- **大屏模式**：右上角「大屏」全屏放大四张卡片，隐藏日志/照片/工具，适合投影
- **导出**：趋势面板「导出 CSV」导出 24 小时历史；操作日志「导出」导出当前日志
- 顶部：设备在线状态、数据时间、演示数据标识
- 操作日志：每次命令的结果和耗时

### 分桶桶盖状态怎么来的

`lid_status` 是"任一路开着 = true"的聚合值，页面顶部的总状态用它。
每张卡上的"开启/关闭"来自设备多报的 4 个布尔属性：

| 属性 | 含义 |
|---|---|
| `lid_1_status` | 1 号桶（可回收物）开/关 |
| `lid_2_status` | 2 号桶（厨余）开/关 |
| `lid_3_status` | 3 号桶（其他）开/关 |
| `lid_4_status` | 4 号桶（有害）开/关 |

这 4 个属性需要在 **IoTDA 控制台 → 产品 → 服务 `device_control_service` → 属性**
里建好（类型选布尔、可读），并且固件要重新编译烧录（`Cloud.c` 已改好，
由 `App_Config.h` 的 `REPORT_PER_BIN_LID` 控制，默认 `1`）。

卡片上如果显示"桶盖：未上报"，说明固件还是旧的、或者产品模型里没加这 4 个属性。

### 显示语义（很重要）

- **满溢度只是"最近一次上报"**：设备默认 10 秒上报一次，页面 3 秒轮询，
  所以数据最多滞后约 10 秒。页面上的"数据 X 秒前"就是干这个的。
- **桶盖状态也是"最近一次上报"**：命令是同步的，设备收到就动；但页面上的
  开/关要等下一次属性上报（≤10 秒）才更新。
- **卡片上的"上次操作"** 只是网页自己记的，不是设备状态；设备状态看"桶盖："那一行。

### 拍照、周期、趋势、告警

- **拍照**：点「拍一张」→ 网关发 `take_photo` → ESP32-CAM 拍照 → 上传到
  `PC_Server/received_photos/` → 页面每 20 秒刷新缩略图。
  命令返回的 success 只表示"已排队"，照片要过几秒才出现。
  拍照会触发 AI 识别，识别成功会自动开对应桶盖，所以按钮有确认框。
  AI 识别结果目前只到 OLED，不在网页上。
- **上报周期**：填 1~3600 秒下发 `set_report_interval`，设备下一轮生效。
  页面不显示"当前值"（设备没有回报这个属性），下发后以日志为准。
- **趋势图**：网关后台**每分钟**存一条影子到 `网页展示/history.db`，
  只存距上次上报 ≤180 秒的新鲜数据；网关重启曲线还在。
  页面默认看最近 24 小时，最多取 240 个点。
- **满溢告警**：任意一桶 ≥90% 时卡片加红框、顶部出现"接近满溢"提示。

### 二维码 / 大屏 / 导出

- **二维码**：点「二维码」会现查本机所有 IPv4（多网卡、换网络都能看到），
  每个地址配一张 SVG 扫码图。二维码由后端生成，需要 `pip install qrcode`；
  没装时面板会退化成"只显示地址 + 安装命令"，不影响其他功能。
- **大屏**：点「大屏」进入全屏，只留四张卡片和操作按钮；按 Esc 或右下角
  「退出大屏」恢复。适合答辩投影。
- **导出**：历史 CSV 带 BOM，Excel 打开中文不乱码；操作日志 CSV 在浏览器本地生成，
  导出的是当前浏览器里已有的日志（刷新页面会清空）。

---

## 六、局域网访问 / 只允许本机

默认监听 `0.0.0.0`，启动时会打印两个地址：

```
浏览器打开：http://127.0.0.1:8765
局域网访问：http://192.168.x.x:8765  （同一 Wi-Fi 的手机/平板）
```

手机连同一个 Wi-Fi，打开局域网那个地址即可。

- **只想本机用**：`python iotda_gateway.py --local`（只监听 127.0.0.1）
- **手机打不开**：检查 Windows 防火墙是否放行 Python（专用网络）
- **安全**：页面没有登录，**同一网络里任何人打开都能开关桶盖**。
  只在宿舍/实验室这种可信网络用；演示完关窗口。
- 电脑不能休眠/关机，网关窗口要一直开着。

---

## 七、排错

| 现象 | 原因 / 处理 |
|---|---|
| 401 Authentication failed | AK/SK 不对，或标准版需要衍生签名：把 `IOTDA_DERIVED_AUTH` 改成 `"on"`；再不行试 `"off"` |
| 403 / `IOTDA.000021` | 先把 `IOTDA_INSTANCE_ID` 留空（填了域名前缀会 403）；仍不行再查 IAM 权限 |
| 404 / `IOTDA.000002` | `device_id`、`instance_id` 或 endpoint 区域不对；对照控制台"总览"页 |
| 命令超时（约 20 秒，`IOTDA.014111`） | 平台把命令发出去了，设备没回应：设备在线但 STM32 主循环没跑。看 OLED 上报计数是否在变、复位开发板 |
| 数据时间很旧（几小时/几天前） | 影子是"最后一次上报"，不是实时值；说明设备已经很久没上报，同样先查 STM32/ESP8266 |
| 影子是空的 | 设备还没上报过属性，或产品模型里没定义这些属性 |
| 卡片显示"桶盖：未上报" | 固件没更新（没带 `lid_1_status`~`lid_4_status`），或产品模型没加这 4 个属性 |
| 上报后控制台报属性未定义 | 产品模型里缺属性；按第五节的 4 个名字补上，或先把 `REPORT_PER_BIN_LID` 改 0 |
| 照片墙一直是空的 | `PC_Server/upload_server.py` 没在跑、或还没拍过；网关只读 `PC_Server/received_photos/` |
| 趋势图一直是"数据还不够" | 网关刚启动，每分钟才存一条；设备离线时不会存。开着页面等 2~3 分钟 |
| 点「二维码」只显示地址、没有图 | 没装 qrcode：`pip install qrcode -i https://repo.huaweicloud.com/repository/pypi/simple`，然后重启网关 |
| 手机扫码打开还是打不开 | 二维码里是电脑的局域网地址；手机必须和电脑同一网络，防火墙放行 |
| 页面显示"缺少华为云 SDK" | 没装依赖，或装到了另一个 Python：`python -m pip install -r requirements.txt -i https://repo.huaweicloud.com/repository/pypi/simple` |
| 端口被占用 | `python iotda_gateway.py --port 8766` |
| 双击 web/index.html 打开没数据 / 报错 | 页面必须由网关提供；双击 `start_gateway.bat`，它会自动打开 `http://127.0.0.1:8765` |
| 网页能开但一直报配置错误 | 看 `python iotda_check.py` 的输出，它比网页说得细 |

---

## 八、安全须知

- AK/SK 只放 `网页展示/config_local.py`，不进 git、不进网页、不发聊天。
  （`PC_Server/config_local.py` 是照片上传用的 OBS 配置，两者独立。）
- 建议给网页用一个**只给 IoTDA 权限的子用户**，别用主账号密钥。
- 页面能开盖 = 能控制物理装置。现在默认对局域网开放（`--local` 只本机），
  同一网络里的人都能打开，自己权衡。
- 演示机用完直接关窗口即可，没有后台常驻服务。

---

## 九、文件清单

| 文件 | 作用 |
|---|---|
| `iotda_client.py` | IoTDA 应用侧封装：读影子、发命令、错误翻译 |
| `iotda_check.py` | 命令行自检（先跑这个） |
| `iotda_gateway.py` | 本机网页网关（页面 + 状态/开关/拍照/周期/照片/历史接口） |
| `history_store.py` | 满溢度历史（本地 SQLite，`history.db` 不入库） |
| `web/index.html` | 页面本体（单文件，无外部依赖） |
| `config_local.py.example` | 配置模板（复制成 `config_local.py` 填真值） |
| `requirements.txt` | 两个 SDK 依赖 |
| `start_gateway.bat` | 双击启动 |
| `start_gateway_mock.bat` | 双击启动演示模式（假数据，不需要密钥） |

---

## 十、已知限制

1. **满溢度是演示值**（`DEMO_FILL_LEVEL=1`），页面顶部会标"演示数据"。
2. **AI 识别结果不在网页上**：照片传到了电脑，但识别类别走的是 STM32 串口/OLED；
   要在页面显示"识别成什么"，需要固件再上报一个属性。
3. **趋势图每分钟一个点**，只保留 24 小时窗口，不做长期存储。
4. **与 AI 自动关盖的时序**：`control_lid` 开盖不登记自动关盖（设计如此）；
   但如果 AI 刚开过同一号桶、自动关盖计时还在跑，几秒后可能把你网页开的盖关掉。
   出现频率很低，真遇到再改固件（约 10 行）。
