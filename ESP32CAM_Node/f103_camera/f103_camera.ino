/* f103_camera.ino — ESP32-CAM 端程序：接收 STM32F103 的命令，拍照、上传、调云端 AI 分类。
 *
 * 链路：华为云 --MQTT--> STM32F103 --UART3--> ESP32-CAM --HTTP--> 电脑接收服务 / 云端 AI
 *
 * 串口协议（ASCII 行协议，\r\n 结尾）：
 *   PING   -> PONG
 *   SHOOT  -> SHOT,<字节数>          拍到图，未开上传
 *          -> SHOT,<字节数>,OK       拍到并上传成功
 *          -> SHOT,<字节数>,ERR      拍到但上传失败
 *          -> CLASS,<桶号>           1=可回收 2=厨余 3=其他 4=有害，0=没认出来
 *          -> FAIL,<错误码>          1=摄像头不可用 2=取帧失败 3=上电初始化失败
 *   IP     -> IP,<本机IP>
 *   INFO   -> INFO,<宽>x<高>,WiFi=<0/1>
 *   SCAN   -> SCAN,<RSSI>
 *   WIFI   -> WIFI,<0/1>,<RSSI>,<IP>
 *
 * 一次 SHOOT 回两条：先 SHOT，后 CLASS，STM32 按两个独立事件处理。
 * READY 在上电初始化完成后主动发一次。
 *
 * 接线：ESP32-CAM 5V/GND 接 STM32F103C8T6 5V/GND，
 *       GPIO13 接 PB10(USART3_TX)，GPIO12 接 PB11(USART3_RX)。
 *       GPIO1/GPIO3 是烧录口 U0T/U0R，不能用。
 *
 * 同时监听两个串口，在哪边收到命令就在哪边回复：
 *   Serial  (GPIO1/GPIO3，底座 USB 口)：接电脑串口监视器调试
 *   Serial2 (GPIO12/GPIO13，接 F103)：和 STM32 通信
 */

#include "esp_camera.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <stdarg.h>
#include "mbedtls/base64.h"     /* 图片转 Base64 用 */
#include "esp_system.h"         /* esp_reset_reason() 用 */
#include "secrets.h"            /* WiFi / 服务器地址；复制 secrets.h.example 后填写 */

/* 摄像头引脚（AI Thinker ESP32-CAM 定义，不要改） */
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

/* 和 STM32 通信的第二路串口：GPIO13 接 PB10(USART3_TX)，GPIO12 接 PB11(USART3_RX) */
#define STM32_RX_PIN   13
#define STM32_TX_PIN   12
#define STM32_BAUD     115200

HardwareSerial STM32Serial(2);

/* 图片上传：0 = 只拍照不上传（先单验串口链路用），1 = 拍照后 POST 到电脑 */
#define UPLOAD_ENABLE      1

/* SERVER_IP 在 secrets.h 里填电脑的裸 IP（不带 http://、端口、路径，URL 由程序拼）。
 * Windows 移动热点地址固定为 192.168.137.1，频段须为 2.4GHz；换其他热点则取
 * 与 ESP32 前三段相同、且属于真实网卡的地址。 */
/* 端口和路径要和 PC_Server/upload_server.py 保持一致 */
#define SERVER_PORT       8080
#define SERVER_PATH       "/upload"

/* 云端 AI 垃圾分类：拍完照把 JPEG 转 Base64，POST 给推理服务换回桶号。
 *   请求 POST AI_URL（secrets.h），Content-Type: application/json，Body: {"image":"<Base64 JPEG>"}
 *   响应 {"result":"其他垃圾","index":0}
 * 请求由 ESP32 自己发，不经过 STM32（它没有图片，RAM 也只有 20KB）。 */
#define AI_ENABLE      1
#define AI_TIMEOUT_MS  20000    /* AI 请求超时，ms */

#define WIFI_TIMEOUT_MS     15000   /* 单次 WiFi 连接超时，ms */
#define UPLOAD_TIMEOUT_MS   15000   /* 图片上传超时，ms */

/* 拍照参数 */
#define PHOTO_FRAMESIZE   FRAMESIZE_QVGA    /* 320x240，够识别又省内存 */
#define PHOTO_QUALITY     12                /* 0~63，越小越清晰、文件越大 */
#define PHOTO_FB_COUNT    1                 /* 帧缓冲数量，没有 PSRAM 就保持 1 */

/* 行缓冲，两个串口各一份 */
#define LINE_MAX   48
#define PORT_UART0 0
#define PORT_UART2 1

static char    lineBuf[2][LINE_MAX];
static uint8_t lineLen[2] = {0, 0};
static bool    cameraOk   = false;

/* WiFi 发射功率：怀疑供电不足（反复 brownout）时降到 WIFI_POWER_11dBm，
 * 峰值电流会小一些，代价是信号范围变短 */
#define WIFI_TX_POWER     WIFI_POWER_19_5dBm

/* 连接失败达到这个次数就彻底重置一次 WiFi 栈 */
#define WIFI_RESET_AFTER_FAILS   3

static uint8_t wifiFailCount = 0;

/* 事件名在 ESP32 Arduino 2.0.x / 3.x 下一致，不需要版本判断 */
#define EV_STA_START        ARDUINO_EVENT_WIFI_STA_START
#define EV_STA_CONNECTED    ARDUINO_EVENT_WIFI_STA_CONNECTED
#define EV_STA_GOT_IP       ARDUINO_EVENT_WIFI_STA_GOT_IP
#define EV_STA_DISCONNECTED ARDUINO_EVENT_WIFI_STA_DISCONNECTED

/* WiFi 事件回调。断开 reason 码：201 找不到 AP，202 密码错，
 * 203 被 AP 拒绝，200 beacon 超时，15 四次握手超时。 */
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

/* 扫描周围 AP，打印 SSID / 信道 / 信号强度 */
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

/* 连接 WiFi，带失败恢复 */
static bool wifiConnect(void)
{
    unsigned long t0;

    if (WiFi.status() == WL_CONNECTED)
    {
        return true;
    }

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

    /* 先断开，避免上一次的残留状态让 WiFi 栈卡住 */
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
    /* 不把凭据写进 NVS flash：减少磨损，也不残留旧配置 */
    WiFi.persistent(false);

    WiFi.mode(WIFI_STA);

    /* 关掉 modem sleep，否则会周期性错过 beacon，表现为连上又掉 */
    WiFi.setSleep(false);

    WiFi.setAutoReconnect(true);

    WiFi.onEvent(wifiEvent);

    WiFi.setTxPower(WIFI_TX_POWER);
}

/* 串口回复小工具 */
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

/* 把 SERVER_IP / SERVER_PORT / SERVER_PATH 拼成完整 URL，只拼一次，之后复用 */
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

/* 把一张 JPEG raw body POST 给电脑接收服务，HTTP 2xx 视为成功 */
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

/* 云端 AI 分类 */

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

/* 从返回的 JSON 里取出 "result" 字段值。Flask 的 jsonify 默认
 * ensure_ascii=True，中文可能是 \uXXXX 转义，这里一并还原成 UTF-8。 */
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

/* 类别名 -> 桶编号：1 可回收 2 厨余 3 其他 4 有害，0 认不出来。
 * 用关键词匹配，"其他"/"干垃圾" 等写法都能认；先判特征词，"其他" 兜底。 */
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

/* 把一张 JPEG 转 Base64 后 POST 给 AI 服务，返回桶编号（0 = 失败） */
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

    free(b64);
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

        /* 打印原始响应，便于确认中文是 UTF-8 还是 \uXXXX */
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
        /* HTTPClient 用负数表示本地错误，和 HTTP 状态码不是一回事 */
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

/* 拍照，按需上传并调用云端 AI 分类 */
static bool doShoot(Stream &out)
{
    camera_fb_t *fb;
    bool upOk    = false;
    bool upTried = false;
    uint8_t bin  = 0;
    bool aiTried = false;

    if (!cameraOk)
    {
        reply(out, "FAIL,1");
        return false;
    }

    fb = esp_camera_fb_get();
    if (fb == NULL)
    {
        reply(out, "FAIL,2");
        return false;
    }

    /* 1. 先上传到电脑（局域网，很快） */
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

    /* 2. 再交给云端 AI 分类 */
#if AI_ENABLE
    aiTried = true;
    if (wifiConnect())
    {
        bin = aiClassify(fb);
    }
#endif

    /* bin 1~4 为识别出的桶号，0 表示没认出来；失败也要回 CLASS，避免 STM32 干等 */
    if (aiTried)
    {
        replyf(out, "CLASS,%u", (unsigned)bin);
    }

    esp_camera_fb_return(fb);
    return true;
}

/* 命令分发 */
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
        wifiScan();
        replyf(out, "SCAN,%d", WiFi.RSSI());
    }
    else if (strcmp(line, "WIFI") == 0)
    {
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

/* 轮询一个串口，非阻塞读：loop 里两个口都要及时响应，不能整行等 */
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

/* 初始化：串口、摄像头、WiFi */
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

    /* 上次复位原因：反复 BROWNOUT(9) 说明供电不足，先解决电源再查 WiFi */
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

    /* 摄像头配置：引脚、20MHz XCLK、JPEG 输出、分辨率/质量/帧缓冲 */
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
        reply(STM32Serial, "FAIL,3");
        cameraOk = false;
        return;
    }

    cameraOk = true;

    /* 丢掉开机第一帧：传感器刚上电时第一帧常是花的 */
    fb = esp_camera_fb_get();
    if (fb != NULL)
    {
        esp_camera_fb_return(fb);
    }

    /* 先报 READY：WiFi 可能要连十几秒，不能让 STM32 干等。
     * 拍照本身不依赖 WiFi，没网时 SHOOT 会回 ,ERR */
    Serial.println("[OK] camera ready");
    reply(STM32Serial, "READY");

#if UPLOAD_ENABLE
    /* 打印拼好的上传地址，配置写错一眼能看到 */
    Serial.printf("[CFG] upload url = %s\r\n", serverUrl());

    wifiSetup();

    /* 上电先扫一遍，确认目标热点可见、信号多强 */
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

/* 主循环：轮询两个串口 */
void loop()
{
    pollPort(Serial, Serial, PORT_UART0);              /* 电脑 / 底座 USB */
    pollPort(STM32Serial, STM32Serial, PORT_UART2);    /* STM32F103 */

    delay(2);
}
