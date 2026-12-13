/* ============================================================
 * f103_camera.ino   —— ESP32-CAM 端程序
 * ============================================================
 * 把 ESP32-CAM 当成 STM32F103 的"图像协处理器"：
 *
 *   华为云 ──MQTT──> STM32F103 ──UART3──> ESP32-CAM
 *                                            ├─ 拍一张 JPEG
 *                                            └─ HTTP POST 到电脑上的接收服务
 *                                                     └─> 华为云 OBS（可选）
 *
 * 串口协议（ASCII 行协议，\r\n 结尾）
 *
 *   STM32 发         ESP32 回                    说明
 *   ------------     -------------------------   ---------------------------
 *   PING          -> PONG                        探活
 *   IP            -> IP,<本机IP>                 看 ESP32 拿到的地址
 *   INFO          -> INFO,<宽>x<高>,WiFi=<0/1>   分辨率 + WiFi 状态
 *   SCAN          -> SCAN,<RSSI>                 重新扫一遍 WiFi（串口会打详情）
 *   WIFI          -> WIFI,<0/1>,<RSSI>,<IP>      当前 WiFi 状态
 *   SHOOT         -> SHOT,<字节数>               拍到图，但没开上传功能
 *                 -> SHOT,<字节数>,OK            拍到并上传成功
 *                 -> SHOT,<字节数>,ERR           拍到但上传失败
 *                 -> CLASS,<桶号>                云端 AI 识别结果
 *                                                1=可回收 2=厨余
 *                                                3=其他   4=有害
 *                                                0=没认出来
 *                 -> FAIL,<错误码>               拍照失败（1/2/3）
 *
 *   注意：一次 SHOOT 会回两条 —— 先 SHOT（拍照/上传结果），
 *         后 CLASS（AI 分类结果）。STM32 那边是两个独立事件。
 *
 *   READY 是上电初始化完成后 ESP32 主动发一次的
 *
 * ------------------------------------------------------------
 * 【特别设计】同时监听两个串口：
 *   Serial   (GPIO1/GPIO3，底座 USB 口)  <- 电脑上打字测试用
 *   Serial2  (GPIO12 / GPIO13，接 F103)  <- 和 STM32 通信
 * 在哪边收到命令就在哪边回复。所以可以先在 Arduino 串口监视器
 * 里敲 SHOOT 验证，跑通了再接 F103，省得两边一起排查。
 *
 * ------------------------------------------------------------
 * 【接线】ESP32-CAM            STM32F103C8T6
 *           5V      <--        5V（注意供电能力，见文档）
 *           GND     <--        GND
 *           GPIO13  <--        PB10 (USART3_TX)
 *           GPIO12  -->        PB11 (USART3_RX)
 *
 * ⚠️ GPIO13/GPIO12 是 SD 卡的脚，不用 SD 卡时是空的，在 ESP32-CAM
 *    的排针上引出来了。如果丝印找不到，换成任意两个空闲脚，
 *    改下面两个宏即可（ESP32 有 GPIO 矩阵，任意 IO 都能当串口）。
 * ⚠️ 绝对不要用 GPIO1 / GPIO3 —— 那是烧录口 U0T/U0R，底座占着。
 * ============================================================ */

#include "esp_camera.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <stdarg.h>
#include "mbedtls/base64.h"     /* 图片转 Base64 用 */
#include "esp_system.h"         /* esp_reset_reason() 用 */
#include "secrets.h"            /* WiFi / 服务器地址；复制 secrets.h.example 后填写 */

/* ============================================================
 * 1. 摄像头引脚（AI Thinker ESP32-CAM 定义，不要改）
 * ============================================================ */
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22

/* ============================================================
 * 2. 和 STM32 通信的第二路串口
 * ============================================================ */
#define STM32_RX_PIN   13       /* ESP32 收 <- 接 STM32 的 PB10(TX) */
#define STM32_TX_PIN   12       /* ESP32 发 -> 接 STM32 的 PB11(RX) */
#define STM32_BAUD     115200

HardwareSerial STM32Serial(2);

/* ============================================================
 * 3. ★ 图片上传配置（要改的就是这一块）
 * ============================================================ */
/* 0 = 只拍照不上传（想先单独验证串口链路就用这个）
 * 1 = 拍照后 HTTP POST 到下面这个地址 */
#define UPLOAD_ENABLE      1

/* 连【电脑开的移动热点】，必须 2.4GHz
 *
 * 为什么不用手机热点：手机热点的网段会变（我们先后遇到过
 * 10.82.0.x / 10.168.87.x / 10.230.36.x / 172.31.114.x），
 * 每次都得改 SERVER_IP 再重烧 ESP32，很折腾。
 *
 * Windows 移动热点的地址【永远是 192.168.137.1】，一劳永逸。
 * 设置方法：Windows 设置 -> 网络和 Internet -> 移动热点
 *          网络频段必须选【2.4GHz】（ESP32 只支持 2.4G） */
/* 【必须改】电脑的 IP。用电脑自带热点的话，这个地址永远是
 * 192.168.137.1，不用再改。
 *
 *   这里只填一个裸 IP，不要写 http:// 、不要写端口、不要写 /upload，
 *   完整的 URL 由程序自己拼，免得格式写错。
 *
 *   如果你改用手机热点/路由器，才需要按下面方法找 IP：
 *     1. 电脑和 ESP32 连到【同一个】WiFi
 *     2. 双击运行 PC_Server/start_server.bat
 *     3. 它打印的「本机网卡」列表里，找一个和 ESP32 串口打印的
 *        IP 前三段相同的地址，填到这里
 *        （例：ESP32 是 172.31.114.251 -> 这里填 172.31.114.250）
 *
 *   ⚠️ 列表里如果有 VPN / 代理软件的虚拟网卡（名字像 astral、TAP、
 *      WireGuard 之类），那些地址【不要填】—— ESP32 只能走真实网卡。
 *
 *   ✅ 正确：   *   ❌ 错误：   */
/* 下面两个一般不用改，要和 PC_Server/upload_server.py 里保持一致 */
#define SERVER_PORT       8080
#define SERVER_PATH       "/upload"

/* ============================================================
 * 3b. ★ 云端 AI 垃圾分类服务
 * ============================================================
 * 拍完照后把图片转成 Base64，POST 给队友部署在华为云上的
 * PyTorch 推理服务，拿回这属于哪一类垃圾，再让 STM32 开对应的桶盖。
 *
 *   请求： POST http://YOUR_AI_SERVER:5000/predict
 *          Header: Content-Type: application/json
 *          Body  : {"image":"<Base64 的 JPEG>"}
 *   响应： {"result":"其他垃圾","index":0}
 *
 * 走这条链路的是 ESP32 自己，不经过 STM32 —— STM32 手上没有图片，
 * 而且它只有 20KB RAM，绕一圈又慢又容易出错。
 * ============================================================ */
#define AI_ENABLE      1
#define AI_TIMEOUT_MS  20000

#define WIFI_TIMEOUT_MS     15000
#define UPLOAD_TIMEOUT_MS   15000

/* ============================================================
 * 4. 拍照参数
 * ============================================================ */
#define PHOTO_FRAMESIZE   FRAMESIZE_QVGA    /* 320x240：够识别，又省内存 */
#define PHOTO_QUALITY     12                /* 0~63，越小越清晰、文件越大 */
#define PHOTO_FB_COUNT    1                 /* 没有 PSRAM 就保持 1 */

/* ============================================================
 * 5. 行缓冲（两个串口各一份）
 * ============================================================ */
#define LINE_MAX   48
#define PORT_UART0 0
#define PORT_UART2 1

static char    lineBuf[2][LINE_MAX];
static uint8_t lineLen[2] = {0, 0};
static bool    cameraOk   = false;

/* ============================================================
 * 5. WiFi 稳定性相关
 * ============================================================
 * 【为什么 ESP8266 稳、ESP32-CAM 不稳？】
 * 三个可能，按概率排：
 *   1. 供电 —— ESP32-CAM 的板载稳压很弱、电容很小，WiFi 发射
 *      瞬间的电流冲击会把电压拉下去，触发 brownout 复位。这一条
 *      下面的日志会直接告诉你（看 reset reason 是不是 BROWNOUT）。
 *   2. 天线 —— ESP32-CAM 用的是板上蛇形天线，很小，而且容易被
 *      摄像头排线、面包板、金属桌面遮挡。ESP-12E 的天线大得多。
 *      → 把板子天线那一端朝外、远离金属和面包板电源线试试。
 *   3. WiFi 配置 —— 这个下面都修好了。
 * ============================================================ */

/* 发射功率。默认最大值；如果怀疑供电不足（老是 brownout），
 * 可以降到 WIFI_POWER_11dBm 试试 —— 峰值电流会小不少，
 * 代价是信号范围变短。可选值：
 *   WIFI_POWER_19_5dBm / 17dBm / 15dBm / 13dBm / 11dBm / 8_5dBm ... */
#define WIFI_TX_POWER     WIFI_POWER_19_5dBm

/* 每次重连失败后重新扫描的阈值：连着失败这么多次就彻底重置 WiFi 栈 */
#define WIFI_RESET_AFTER_FAILS   3

static uint8_t wifiFailCount = 0;

/* ESP32 Arduino 2.0.x 和 3.x 都用这套 arduino_event_id_t 名字，
 * 联合体成员也统一叫 wifi_sta_disconnected，所以不用做版本判断。
 * （踩过的坑：2.x 里不是 info.disconnected，那个是 ESP-IDF 原生
 *   system_event_info_t 的字段名，Arduino 封装时加了 wifi_sta_ 前缀） */
#define EV_STA_START        ARDUINO_EVENT_WIFI_STA_START
#define EV_STA_CONNECTED    ARDUINO_EVENT_WIFI_STA_CONNECTED
#define EV_STA_GOT_IP       ARDUINO_EVENT_WIFI_STA_GOT_IP
#define EV_STA_DISCONNECTED ARDUINO_EVENT_WIFI_STA_DISCONNECTED

/* ------------------------------------------------------------
 * WiFi 事件回调 —— 这是排查"连不上"最有用的一段日志。
 * 尤其断开时的 reason 码，直接指出原因：
 *   201 = 找不到这个 AP（信号太弱 / SSID 写错 / 热点关了）
 *   202 = 认证失败（密码错）
 *   203 = 关联失败（AP 拒绝，可能是连接数满了）
 *   200 = beacon 超时（信号差 / 干扰）
 *   15  = 4-way 握手超时（常见于密码错或 AP 兼容性）
 * ------------------------------------------------------------ */
static void wifiEvent(WiFiEvent_t event, WiFiEventInfo_t info)
{
    uint8_t reason;

    switch (event)
    {
        case EV_STA_START:
            Serial.println("[WIFI] STA started");
            break;

        case EV_STA_CONNECTED:
            Serial.println("[WIFI] associated with AP");
            break;

        case EV_STA_GOT_IP:
            Serial.printf("[WIFI] got IP %s  (RSSI %d dBm)\r\n",
                          WiFi.localIP().toString().c_str(),
                          WiFi.RSSI());
            wifiFailCount = 0;
            break;

        case EV_STA_DISCONNECTED:
            reason = (uint8_t)info.wifi_sta_disconnected.reason;
            Serial.printf("[WIFI] disconnected, reason = %u  (%s)\r\n",
                          (unsigned)reason,
                          (reason == 201) ? "NO_AP_FOUND 找不到AP" :
                          (reason == 202) ? "AUTH_FAIL 密码错" :
                          (reason == 203) ? "ASSOC_FAIL 被拒绝" :
                          (reason == 200) ? "BEACON_TIMEOUT 信号差" :
                          (reason == 15)  ? "4WAY_HANDSHAKE_TIMEOUT" :
                                            "其它");
            break;

        default:
            break;
    }
}

/* ------------------------------------------------------------
 * 扫一遍周围的 AP，打印 SSID / 信道 / 信号强度
 * 这条日志能直接回答"到底看不看得见热点、信号有多强"
 * ------------------------------------------------------------ */
static void wifiScan(void)
{
    int n;
    int i;
    bool found = false;

    WiFi.mode(WIFI_STA);
    WiFi.disconnect(false, false);
    delay(100);

    n = WiFi.scanNetworks();

    Serial.printf("[WIFI] scan: 共 %d 个 AP\r\n", n);

    for (i = 0; i < n; i++)
    {
        bool target = (WiFi.SSID(i) == WIFI_SSID);

        Serial.printf("   %-22s ch%-3d %4d dBm%s\r\n",
                      WiFi.SSID(i).c_str(),
                      WiFi.channel(i),
                      WiFi.RSSI(i),
                      target ? "   <== 目标热点" : "");

        if (target)
        {
            found = true;
        }
    }

    WiFi.scanDelete();

    if (!found)
    {
        Serial.println("[WIFI] !! 扫不到目标热点：SSID 写错了？热点没开？"
                       "还是只开了 5GHz（ESP32 只支持 2.4GHz）？");
    }
}

/* ------------------------------------------------------------
 * 连接（带完整的失败恢复）
 *
 * 原来只调 WiFi.begin() 然后就等 —— 反复这样调而不先 disconnect，
 * ESP32 的 WiFi 栈会卡在中间状态，这正是"偶尔连不上、重启又好了"
 * 的典型原因。
 * ------------------------------------------------------------ */
static bool wifiConnect(void)
{
    unsigned long t0;

    if (WiFi.status() == WL_CONNECTED)
    {
        return true;
    }

    /* 连续失败几次就彻底重置一次 WiFi 栈，比一直重试有效 */
    if (wifiFailCount >= WIFI_RESET_AFTER_FAILS)
    {
        Serial.println("[WIFI] 反复失败，彻底重置 WiFi 栈");
        WiFi.disconnect(true, false);
        delay(300);
        WiFi.mode(WIFI_OFF);
        delay(300);
        WiFi.mode(WIFI_STA);
        delay(200);
        wifiFailCount = 0;
    }

    /* 关键：每次连之前先断开，别让上一次的残留状态干扰 */
    WiFi.disconnect(false, false);
    delay(100);

    Serial.printf("[WIFI] connecting to \"%s\" ...\r\n", WIFI_SSID);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    t0 = millis();
    while ((WiFi.status() != WL_CONNECTED) &&
           ((millis() - t0) < WIFI_TIMEOUT_MS))
    {
        delay(200);
    }

    if (WiFi.status() == WL_CONNECTED)
    {
        wifiFailCount = 0;
        return true;
    }

    wifiFailCount++;
    Serial.printf("[WIFI] 连接失败（第 %u 次），status = %d\r\n",
                  (unsigned)wifiFailCount, (int)WiFi.status());
    return false;
}

/* 上电初始化 WiFi 栈（只调一次） */
static void wifiSetup(void)
{
    /* 默认会把 WiFi 凭据写进 NVS flash，反复连接会磨损 flash，
     * 也可能残留旧配置，这里关掉 */
    WiFi.persistent(false);

    WiFi.mode(WIFI_STA);

    /* 【重要】关掉 modem sleep。这一项对某些手机热点/路由器是
     * 决定性的 —— 开着省电模式时，ESP32 会周期性不进 beacon，
     * 表现就是"连上了又掉、或者干脆连不上"。代价是功耗高一点，
     * 但我们是插电的，无所谓。 */
    WiFi.setSleep(false);

    WiFi.setAutoReconnect(true);

    WiFi.onEvent(wifiEvent);

    /* 发射功率（见上面 WIFI_TX_POWER 的说明） */
    WiFi.setTxPower(WIFI_TX_POWER);
}

/* ============================================================
 * 小工具
 * ============================================================ */
static void reply(Stream &out, const char *msg)
{
    out.print(msg);
    out.print("\r\n");
}

static void replyf(Stream &out, const char *fmt, ...)
{
    char buf[80];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    out.print(buf);
    out.print("\r\n");
}

/* ============================================================
 * 把 SERVER_IP / SERVER_PORT / SERVER_PATH 拼成完整 URL
 * 拼一次就够了，之后一直复用
 * ============================================================ */
static const char *serverUrl(void)
{
    static char url[96];
    static bool built = false;

    if (!built)
    {
        snprintf(url, sizeof(url), "http://%s:%d%s",
                 SERVER_IP, SERVER_PORT, SERVER_PATH);
        built = true;
    }

    return url;
}

/* ============================================================
 * 把一张 JPEG 用 HTTP POST 发给电脑上的接收服务
 * ============================================================ */
static bool uploadPhoto(camera_fb_t *fb)
{
    HTTPClient http;
    int code;
    bool ok;

    if (WiFi.status() != WL_CONNECTED)
    {
        Serial.println("[UPLOAD] WiFi not connected");
        return false;
    }

    http.begin(serverUrl());
    http.addHeader("Content-Type", "image/jpeg");
    http.setTimeout(UPLOAD_TIMEOUT_MS);

    code = http.POST(fb->buf, fb->len);
    http.end();

    ok = ((code >= 200) && (code < 300));

    Serial.printf("[UPLOAD] %s -> HTTP %d %s\r\n",
                  serverUrl(), code, ok ? "OK" : "FAIL");

    return ok;
}

/* ============================================================
 * 云端 AI 分类
 * ============================================================ */

/* Unicode 码点 -> UTF-8 字节，返回写了几字节 */
static uint8_t utf8Encode(uint32_t cp, char *out)
{
    if (cp < 0x80u)
    {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u)
    {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u)
    {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

static int hexVal(char c)
{
    if ((c >= '0') && (c <= '9')) return c - '0';
    if ((c >= 'a') && (c <= 'f')) return c - 'a' + 10;
    if ((c >= 'A') && (c <= 'F')) return c - 'A' + 10;
    return -1;
}

/* ------------------------------------------------------------
 * 从返回的 JSON 里抠出 "result" 字段的值
 *
 * 为什么不能直接 strstr 找中文：
 *   Flask 的 jsonify 默认 ensure_ascii=True，中文会被转义成
 *   \u53ef\u56de\u6536\u7269 这种形式。所以这里顺手把
 *   \uXXXX 还原成 UTF-8，两种返回格式就都能认了。
 * ------------------------------------------------------------ */
static bool jsonGetResult(const char *json, char *out, size_t outSize)
{
    const char *p = strstr(json, "\"result\"");
    size_t n = 0;

    if (p == NULL)
    {
        return false;
    }

    p = strchr(p, ':');
    if (p == NULL)
    {
        return false;
    }

    p++;
    while ((*p == ' ') || (*p == '\t'))
    {
        p++;
    }

    if (*p != '\"')
    {
        return false;
    }
    p++;

    while ((*p != '\0') && (*p != '\"') && ((n + 4u) < outSize))
    {
        if ((p[0] == '\\') && (p[1] == 'u'))
        {
            uint32_t cp = 0;
            int d;
            uint8_t k;

            for (k = 2; k < 6; k++)
            {
                d = hexVal(p[k]);
                if (d < 0)
                {
                    out[n] = '\0';
                    return (n > 0);
                }
                cp = (cp << 4) | (uint32_t)d;
            }

            n += utf8Encode(cp, out + n);
            p += 6;
        }
        else if ((p[0] == '\\') && (p[1] != '\0'))
        {
            out[n] = p[1];
            n++;
            p += 2;
        }
        else
        {
            out[n] = *p;
            n++;
            p++;
        }
    }

    out[n] = '\0';
    return (n > 0);
}

/* ------------------------------------------------------------
 * 类别名 -> 桶编号
 *   1 = 可回收物   2 = 厨余垃圾   3 = 其他垃圾   4 = 有害垃圾
 *   0 = 认不出来
 *
 * 用【关键词】而不是完整字符串匹配，这样队友返回
 * "其他垃圾" / "其他" / "干垃圾" 都能认出来，不会因为多一个
 * "垃圾" 两个字就开不了盖。顺序也有讲究：先判断更有特征的
 * "可回收/厨余/有害/湿/干"，最后才用泛化的 "其他" 兜底。
 * ------------------------------------------------------------ */
static uint8_t classToBin(const char *name)
{
    if (name == NULL)
    {
        return 0;
    }

    if (strstr(name, "可回收") != NULL) return 1;
    if (strstr(name, "厨余")   != NULL) return 2;
    if (strstr(name, "湿垃圾") != NULL) return 2;
    if (strstr(name, "有害")   != NULL) return 4;
    if (strstr(name, "干垃圾") != NULL) return 3;
    if (strstr(name, "其他")   != NULL) return 3;

    return 0;
}

/* ------------------------------------------------------------
 * 把一张 JPEG 转 Base64 后 POST 给 AI 服务，返回桶编号（0 = 失败）
 * ------------------------------------------------------------ */
static uint8_t aiClassify(camera_fb_t *fb)
{
    HTTPClient http;
    char   *b64  = NULL;
    char   *body = NULL;
    size_t  b64Max;
    size_t  b64Len = 0;
    char    result[64];
    int     code;
    uint8_t bin = 0;

    if (WiFi.status() != WL_CONNECTED)
    {
        Serial.println("[AI] WiFi not connected");
        return 0;
    }

    /* Base64 后长度约是原来的 4/3，多留 4 字节给结束符 */
    b64Max = (4u * ((fb->len + 2u) / 3u)) + 4u;
    b64 = (char *)malloc(b64Max);
    if (b64 == NULL)
    {
        Serial.println("[AI] malloc base64 failed");
        return 0;
    }

    if (mbedtls_base64_encode((unsigned char *)b64, b64Max, &b64Len,
                              fb->buf, fb->len) != 0)
    {
        Serial.println("[AI] base64 encode failed");
        free(b64);
        return 0;
    }

    body = (char *)malloc(b64Len + 32u);
    if (body == NULL)
    {
        Serial.println("[AI] malloc body failed");
        free(b64);
        return 0;
    }
    snprintf(body, b64Len + 32u, "{\"image\":\"%s\"}", b64);

    free(b64);              /* 拼完 JSON 就能放掉，省内存 */
    b64 = NULL;

    http.begin(AI_URL);
    http.addHeader("Content-Type", "application/json");
    http.setTimeout(AI_TIMEOUT_MS);

    code = http.POST((uint8_t *)body, strlen(body));
    free(body);
    body = NULL;

    if (code == 200)
    {
        String resp = http.getString();

        /* 把原始响应打出来 —— 中文到底是 UTF-8 还是 \uXXXX，
         * 看一眼日志就知道了，方便排查 */
        Serial.printf("[AI] resp = %s\r\n", resp.c_str());

        if (jsonGetResult(resp.c_str(), result, sizeof(result)))
        {
            Serial.printf("[AI] result = %s\r\n", result);
            bin = classToBin(result);
        }
        else
        {
            Serial.println("[AI] no result field");
        }
    }
    else if (code < 0)
    {
        /* HTTPClient 用负数表示本地错误，和 HTTP 状态码不是一回事。
         * 分清楚"连不上"和"连上了但服务器不回"，排查方向完全不同。 */
        Serial.printf("[AI] 本地错误 %d  (%s)\r\n",
                      code,
                      (code == HTTPC_ERROR_CONNECTION_REFUSED)
                          ? "连接被拒绝：IP/端口不对，或服务没开" :
                      (code == HTTPC_ERROR_READ_TIMEOUT)
                          ? "读响应超时：TCP通了但服务器一直不回（服务卡住/太慢）" :
                      (code == HTTPC_ERROR_NOT_CONNECTED)
                          ? "根本没连上：网络不通" :
                      (code == HTTPC_ERROR_CONNECTION_LOST)
                          ? "连接中途断了" :
                      (code == HTTPC_ERROR_TOO_LESS_RAM)
                          ? "内存不够" :
                          "其它 HTTPClient 错误");
    }
    else
    {
        Serial.printf("[AI] 服务器返回 HTTP %d（非 200）\r\n", code);
    }

    http.end();
    return bin;
}

/* ============================================================
 * 拍照（可选上传）
 * ============================================================ */
static bool doShoot(Stream &out)
{
    camera_fb_t *fb;
    bool upOk    = false;
    bool upTried = false;
    uint8_t bin  = 0;
    bool aiTried = false;

    if (!cameraOk)
    {
        reply(out, "FAIL,1");       /* 1 = 摄像头没初始化成功 */
        return false;
    }

    fb = esp_camera_fb_get();
    if (fb == NULL)
    {
        reply(out, "FAIL,2");       /* 2 = 取帧失败（内存不足/传感器异常）*/
        return false;
    }

    /* ---------- 1. 先把图传给电脑（局域网，很快）---------- */
#if UPLOAD_ENABLE
    upTried = true;
    if (wifiConnect())
    {
        upOk = uploadPhoto(fb);
    }
#endif

    if (upTried)
    {
        replyf(out, "SHOT,%u,%s", (unsigned)fb->len, upOk ? "OK" : "ERR");
    }
    else
    {
        replyf(out, "SHOT,%u", (unsigned)fb->len);
    }

    /* ---------- 2. 再交给云端 AI 分类 ---------- */
#if AI_ENABLE
    aiTried = true;
    if (wifiConnect())
    {
        bin = aiClassify(fb);
    }
#endif

    /* bin = 1~4 表示识别出的桶号，0 表示没认出来/服务不可用。
     * 无论成功失败都要告诉 STM32 一声，这样它那边能给出"识别失败"
     * 的提示，不会一直干等。 */
    if (aiTried)
    {
        replyf(out, "CLASS,%u", (unsigned)bin);
    }

    esp_camera_fb_return(fb);
    return true;
}

/* ============================================================
 * 命令分发
 * ============================================================ */
static void handleLine(char *line, Stream &out)
{
    char *p;

    /* 统一转大写，容错小写输入 */
    for (p = line; *p != '\0'; p++)
    {
        if ((*p >= 'a') && (*p <= 'z'))
        {
            *p = (char)(*p - 'a' + 'A');
        }
    }

    if (strcmp(line, "PING") == 0)
    {
        reply(out, "PONG");
    }
    else if (strcmp(line, "IP") == 0)
    {
        replyf(out, "IP,%s", WiFi.localIP().toString().c_str());
    }
    else if (strcmp(line, "INFO") == 0)
    {
        replyf(out, "INFO,%ux%u,WiFi=%d",
               (unsigned)320, (unsigned)240,
               (WiFi.status() == WL_CONNECTED) ? 1 : 0);
    }
    else if (strcmp(line, "SHOOT") == 0)
    {
        doShoot(out);
    }
    else if (strcmp(line, "SCAN") == 0)
    {
        /* 重新扫一遍 WiFi，排查信号问题用 */
        wifiScan();
        replyf(out, "SCAN,%d", WiFi.RSSI());
    }
    else if (strcmp(line, "WIFI") == 0)
    {
        /* 报告当前 WiFi 状态：连接状态 + 信号强度 + IP */
        replyf(out, "WIFI,%d,%d,%s",
               (WiFi.status() == WL_CONNECTED) ? 1 : 0,
               WiFi.RSSI(),
               WiFi.localIP().toString().c_str());
    }
    else
    {
        replyf(out, "ERR,%s", line);
    }
}

/* ============================================================
 * 轮询一个串口，按行切分后交给 handleLine
 * ============================================================ */
static void pollPort(Stream &in, Stream &out, uint8_t idx)
{
    char c;

    while (in.available() > 0)
    {
        c = (char)in.read();

        if (c == '\r')
        {
            continue;
        }

        if (c == '\n')
        {
            if (lineLen[idx] > 0)
            {
                lineBuf[idx][lineLen[idx]] = '\0';
                handleLine(lineBuf[idx], out);
                lineLen[idx] = 0;
            }
        }
        else if (lineLen[idx] < (LINE_MAX - 1))
        {
            lineBuf[idx][lineLen[idx]] = c;
            lineLen[idx]++;
        }
        else
        {
            lineLen[idx] = 0;       /* 超长行直接丢弃 */
        }
    }
}

/* ============================================================
 * 初始化
 * ============================================================ */
void setup()
{
    camera_config_t config;
    esp_err_t err;
    camera_fb_t *fb;
    esp_reset_reason_t reason;

    Serial.begin(115200);
    delay(200);
    Serial.println();
    Serial.println("[BOOT] f103_camera starting...");

    /* ---------- 上次是怎么复位的？----------
     * 这条日志能一眼看出"网络不稳"是不是电源问题：
     *   BROWNOUT(9)  = 电压被拉低触发的复位  -> 供电不足，要加大电容/换电源
     *   PANIC(4)     = 程序崩了
     *   TASK_WDT(6)  = 卡死看门狗超时
     *   POWERON(1)   = 正常上电
     * 反复看到 BROWNOUT，那就别再折腾 WiFi 配置了，先解决供电。 */
    reason = esp_reset_reason();
    Serial.printf("[BOOT] reset reason = %d  (%s)\r\n",
                  (int)reason,
                  (reason == ESP_RST_POWERON)   ? "POWERON 正常上电" :
                  (reason == ESP_RST_BROWNOUT)  ? "!!! BROWNOUT 供电不足 !!!" :
                  (reason == ESP_RST_PANIC)     ? "PANIC 程序崩溃" :
                  (reason == ESP_RST_TASK_WDT)  ? "TASK_WDT 卡死" :
                  (reason == ESP_RST_INT_WDT)   ? "INT_WDT 中断卡死" :
                  (reason == ESP_RST_SW)        ? "SW 软复位" :
                  (reason == ESP_RST_DEEPSLEEP) ? "DEEPSLEEP 唤醒" :
                                                  "其它");

    STM32Serial.begin(STM32_BAUD, SERIAL_8N1, STM32_RX_PIN, STM32_TX_PIN);

    /* ---------------- 摄像头配置 ---------------- */
    config.ledc_channel = LEDC_CHANNEL_0;
    config.ledc_timer   = LEDC_TIMER_0;

    config.pin_d0 = Y2_GPIO_NUM;
    config.pin_d1 = Y3_GPIO_NUM;
    config.pin_d2 = Y4_GPIO_NUM;
    config.pin_d3 = Y5_GPIO_NUM;
    config.pin_d4 = Y6_GPIO_NUM;
    config.pin_d5 = Y7_GPIO_NUM;
    config.pin_d6 = Y8_GPIO_NUM;
    config.pin_d7 = Y9_GPIO_NUM;

    config.pin_xclk  = XCLK_GPIO_NUM;
    config.pin_pclk  = PCLK_GPIO_NUM;
    config.pin_vsync = VSYNC_GPIO_NUM;
    config.pin_href  = HREF_GPIO_NUM;

#if ESP_ARDUINO_VERSION_MAJOR >= 3
    config.pin_sccb_sda = SIOD_GPIO_NUM;
    config.pin_sccb_scl = SIOC_GPIO_NUM;
#else
    config.pin_sscb_sda = SIOD_GPIO_NUM;
    config.pin_sscb_scl = SIOC_GPIO_NUM;
#endif

    config.pin_pwdn  = PWDN_GPIO_NUM;
    config.pin_reset = RESET_GPIO_NUM;

    config.xclk_freq_hz = 20000000;
    config.pixel_format = PIXFORMAT_JPEG;
    config.frame_size   = PHOTO_FRAMESIZE;
    config.jpeg_quality = PHOTO_QUALITY;
    config.fb_count     = PHOTO_FB_COUNT;

    err = esp_camera_init(&config);
    if (err != ESP_OK)
    {
        Serial.printf("[ERR] camera init failed 0x%x\r\n", err);
        reply(STM32Serial, "FAIL,3");    /* 3 = 摄像头初始化失败 */
        cameraOk = false;
        return;
    }

    cameraOk = true;

    /* 【关键】丢掉开机第一帧 —— 传感器刚上电时第一帧经常是花的，
     * 不丢掉的话第一次拍照拿到的就是一张废图。 */
    fb = esp_camera_fb_get();
    if (fb != NULL)
    {
        esp_camera_fb_return(fb);
    }

    /* 先把 "我在" 告诉 STM32：WiFi 可能要连十几秒，不能让它等，
     * 否则 OLED 上会一直显示 CAM:-- 让人以为模块没起来。
     * （拍照本身不依赖 WiFi，没网时 SHOOT 会回 ,ERR） */
    Serial.println("[OK] camera ready");
    reply(STM32Serial, "READY");

#if UPLOAD_ENABLE
    /* 把最终拼出来的上传地址打印出来，配置写错了这里一眼就能看见 */
    Serial.printf("[CFG] upload url = %s\r\n", serverUrl());

    /* 先把 WiFi 栈配好（关省电、不写 flash、注册事件回调），再连 */
    wifiSetup();

    /* 上电先扫一遍，看目标热点在不在、信号多强。
     * 这一步能直接区分"看不见热点"和"看得见但连不上"。 */
    wifiScan();

    if (wifiConnect())
    {
        Serial.printf("[WIFI] OK, IP = %s  RSSI %d dBm\r\n",
                      WiFi.localIP().toString().c_str(),
                      WiFi.RSSI());
        Serial.println("[WIFI] 电脑要填的 IP 应该和上面这个前三段相同");
        reply(STM32Serial, "READY");     /* WiFi 也好了，再报一次 */
    }
    else
    {
        /* 连不上也不影响拍照，SHOOT 的时候会自动再试一次 */
        Serial.println("[WIFI] FAILED (SHOOT 时会自动重试)");
    }
#endif

    reply(Serial, "READY");
}

/* ============================================================
 * 主循环
 * ============================================================ */
void loop()
{
    pollPort(Serial, Serial, PORT_UART0);              /* 电脑 / 底座 USB */
    pollPort(STM32Serial, STM32Serial, PORT_UART2);    /* STM32F103 */

    delay(2);
}
