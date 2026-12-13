#include "stm32f10x.h"
#include "Delay.h"
#include "USART.h"
#include "ESP8266.h"
#include "App_Config.h"
#include <string.h>
#include <stdio.h>

/*
 * ESP8266.c —— 切行判应答、发 AT 指令、MQTT 发布、启动 Wi-Fi + MQTT，
 * 以及链路看护：掉线检测 -> 分级恢复 -> 硬复位兜底。
 * 两处预防：开机 AT+SLEEP=0 关省电模式；每条 AT 发送前先等串口安静。
 */

/* 单行最大长度：+MQTTSUBRECV 的整行（含 JSON）都装在里面 */
#define ESP_LINE_BUF_SIZE        768

/* 发指令前等线路安静：连续这么多毫秒没有新字节才算安静 */
#define ESP_DRAIN_QUIET_MS        15u

/* 链路状态位 */
#define ESP_FLAG_WIFI_DOWN      0x01u
#define ESP_FLAG_MQTT_DOWN      0x02u

/* 超时集中放这里，单位 ms，便于调整 */
#define ESP_TMO_AT               500u
#define ESP_TMO_CWMODE          2000u
#define ESP_TMO_CWQAP           1000u
#define ESP_TMO_CWJAP          15000u
#define ESP_TMO_MQTT_CFG        3000u
#define ESP_TMO_MQTT_CONN      10000u
#define ESP_TMO_MQTT_SUB        3000u
#define ESP_TMO_PUB_PROMPT      3000u
#define ESP_TMO_PUB_OK          5000u

/* 连续几次发布失败才算链路坏了；模块自己用 URC 报断线则不受此限制 */
#define ESP_FAIL_LIMIT             2u

static char ESP_LineBuf[ESP_LINE_BUF_SIZE];
static uint16_t ESP_LineLen = 0;

static volatile uint8_t AT_OK_Flag = 0;
static volatile uint8_t AT_ERROR_Flag = 0;

/* AT+MQTTPUBRAW 会先回 '>' 再等正文。'>' 后面不跟换行，拆行逻辑看不到它，
 * 只能在收字节时单独抓。 */
static volatile uint8_t AT_PROMPT_Flag = 0;

/* 云端异步消息暂存：未取走之前不再覆盖，新消息会被丢弃 */
static char Cloud_Command_Line[ESP_LINE_BUF_SIZE];
static uint8_t Cloud_Command_Ready = 0;

/* 链路状态，只在主循环上下文里改，不需要 volatile */
static uint8_t ESP_NetFlags = 0;      /* WIFI_DOWN / MQTT_DOWN */
static uint8_t ESP_FailStreak = 0;    /* 连续发布失败次数 */

static void ESP_ClearFlags(void);
static void ESP_Drain(uint16_t QuietMs);
static void ESP_HandleLine(char *Line);
static void ESP_ResetPin_Init(void);
static void ESP_MarkPublishFail(uint8_t Silent);
static uint8_t ESP_JoinWifi(void);
static uint8_t ESP_MqttInit(void);

/**
  * @brief  初始化软件状态并配置模块 RST 引脚；串口由 USART1_Init() 负责
  */
void ESP_Init(void)
{
    ESP_LineLen = 0;
    AT_OK_Flag = 0;
    AT_ERROR_Flag = 0;
    AT_PROMPT_Flag = 0;
    Cloud_Command_Ready = 0;
    ESP_NetFlags = 0;
    ESP_FailStreak = 0;

    memset(ESP_LineBuf, 0, sizeof(ESP_LineBuf));
    memset(Cloud_Command_Line, 0, sizeof(Cloud_Command_Line));

    ESP_ResetPin_Init();
}

/**
  * @brief  RST 引脚配置为开漏输出，空闲释放（靠模块内部上拉保持高）
  */
static void ESP_ResetPin_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;

    RCC_APB2PeriphClockCmd(ESP_RST_GPIO_CLK, ENABLE);

    GPIO_InitStructure.GPIO_Pin = ESP_RST_GPIO_PIN;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_Out_OD;
    GPIO_Init(ESP_RST_GPIO_PORT, &GPIO_InitStructure);

    GPIO_SetBits(ESP_RST_GPIO_PORT, ESP_RST_GPIO_PIN);
}

/**
  * @brief  从 USART1 环形缓冲取字节并按 '\r\n' 切行，交给 ESP_HandleLine()，
  * 返回本次取走的字节数；每轮主循环必须调用一次，否则环形缓冲会丢字节
  */
uint16_t ESP_ProcessIncoming(void)
{
    uint8_t Data;
    uint16_t Count = 0;

    while (USART1_GetRxByte(&Data))
    {
        Count++;

        /* '>' 后面不跟换行，只能按字节单独抓 */
        if (Data == '>')
        {
            AT_PROMPT_Flag = 1;
        }

        /* 忽略 '\r'，只按 '\n' 切行 */
        if (Data == '\r')
        {
            continue;
        }

        if (Data == '\n')
        {
            if (ESP_LineLen > 0)
            {
                ESP_LineBuf[ESP_LineLen] = '\0';

                ESP_HandleLine(ESP_LineBuf);

                ESP_LineLen = 0;
            }
        }
        else if (ESP_LineLen < (ESP_LINE_BUF_SIZE - 1u))
        {
            ESP_LineBuf[ESP_LineLen] = (char)Data;
            ESP_LineLen++;
        }
        else
        {
            /* 超长行丢弃重来，避免数组越界 */
            ESP_LineLen = 0;
        }
    }

    return Count;
}

/**
  * @brief  把一行模块输出分类：链路 URC / 云端下行 / AT 应答
  * +MQTTSUBRECV 只暂存，其中 OK/FAIL 字样不能污染 AT 判定；'+' 开头的主动上报不参与判定
  */
static void ESP_HandleLine(char *Line)
{
    /* 1. 链路状态 URC */
    if (strstr(Line, "WIFI DISCONNECT") != 0)
    {
        ESP_NetFlags |= (ESP_FLAG_WIFI_DOWN | ESP_FLAG_MQTT_DOWN);
    }
    else if (strstr(Line, "WIFI GOT IP") != 0)
    {
        /* 拿到 IP 才算真的通：清 WIFI_DOWN，但 MQTT_DOWN 要留着 ——
         * 模块重连 Wi-Fi 后 MQTT 不会自己回来，恢复流程只需重建 MQTT */
        ESP_NetFlags &= (uint8_t)(~ESP_FLAG_WIFI_DOWN);
    }
    else if ((strstr(Line, "MQTTDISCONNECT") != 0) ||
             (strstr(Line, "MQTT DISCONNECT") != 0))
    {
        /* 不同 ESP-AT 版本措辞不同（带 ED 后缀或带空格），两种都认 */
        ESP_NetFlags |= ESP_FLAG_MQTT_DOWN;
    }

    /* 2. 云端下行：整行暂存，交给 Cloud.c 解析 */
    if (strstr(Line, "+MQTTSUBRECV:") != 0)
    {
        if (Cloud_Command_Ready == 0)
        {
            strncpy(
                Cloud_Command_Line,
                Line,
                sizeof(Cloud_Command_Line) - 1
            );

            /* strncpy() 不保证补 '\0' */
            Cloud_Command_Line[sizeof(Cloud_Command_Line) - 1] = '\0';

            Cloud_Command_Ready = 1;
        }

        return;
    }

    /* 3. 主动上报的 URC 不算 AT 应答 */
    if (Line[0] == '+')
    {
        return;
    }

    /* 4. 普通应答 */
    if (strstr(Line, "OK") != 0)
    {
        AT_OK_Flag = 1;
    }

    if ((strstr(Line, "ERROR") != 0) ||
        (strstr(Line, "FAIL") != 0))
    {
        AT_ERROR_Flag = 1;
    }
}

/**
  * @brief  清三条 AT 应答标志（不动链路状态位）
  */
static void ESP_ClearFlags(void)
{
    AT_OK_Flag = 0;
    AT_ERROR_Flag = 0;
    AT_PROMPT_Flag = 0;
}

/**
  * @brief  把已收到的字节全部解析掉，直到连续 QuietMs 毫秒没有新字节为止
  * 发送前先 drain，避免上一条指令迟到的 "OK" 被当成本条应答；期间到达的云端下行仍会暂存
  */
static void ESP_Drain(uint16_t QuietMs)
{
    uint16_t Idle = 0;

    while (Idle < QuietMs)
    {
        if (ESP_ProcessIncoming() > 0u)
        {
            Idle = 0;
        }
        else
        {
            Delay_ms(1);
            Idle++;
        }
    }
}

/**
  * @brief  记一次发布失败：Silent=1 或已收到断线 URC 时直接判定断开，否则累加
  */
static void ESP_MarkPublishFail(uint8_t Silent)
{
    if ((Silent != 0) || (ESP_NetFlags != 0))
    {
        ESP_FailStreak = ESP_FAIL_LIMIT;
    }
    else if (ESP_FailStreak < ESP_FAIL_LIMIT)
    {
        ESP_FailStreak++;
    }
}

/**
  * @brief  取出一条暂存的云端下行并返回 1（取走后标志清零，一次一条），无消息返回 0
  */
uint8_t ESP_GetCloudLine(char *Line, uint16_t Size)
{
    if ((Cloud_Command_Ready == 0) ||
        (Line == 0) ||
        (Size == 0))
    {
        return 0;
    }

    strncpy(Line, Cloud_Command_Line, Size - 1);

    Line[Size - 1] = '\0';

    Cloud_Command_Ready = 0;

    return 1;
}

/**
  * @brief  发送一条 AT 指令并等待应答（阻塞，单位 ms）：收到 "OK" 返回 1，
  * "ERROR"/"FAIL" 或超时返回 0；发送前先 drain + 清标志，只认本次发送之后的应答
  * 已带 '\n' 不补结束符，只有 '\r' 补一个 '\n'，都没有则补 CRLF
  */
uint8_t ESP_SendAT(char *Cmd, uint32_t Timeout_ms)
{
    uint32_t t;
    uint16_t CmdLen;

    if (Cmd == 0)
    {
        return 0;
    }

    CmdLen = (uint16_t)strlen(Cmd);

    if (CmdLen == 0)
    {
        return 0;
    }

    ESP_Drain(ESP_DRAIN_QUIET_MS);
    ESP_ClearFlags();

    Serial_SendString((uint8_t *)Cmd);

    if (Cmd[CmdLen - 1] == '\n')
    {
    }
    else if (Cmd[CmdLen - 1] == '\r')
    {
        Serial_SendString((uint8_t *)"\n");
    }
    else
    {
        Serial_SendString((uint8_t *)"\r\n");
    }

    for (t = 0; t < Timeout_ms; t++)
    {
        ESP_ProcessIncoming();

        if (AT_ERROR_Flag)
        {
            return 0;
        }

        if (AT_OK_Flag)
        {
            return 1;
        }

        Delay_ms(1);
    }

    return 0;
}

/**
  * @brief  用 AT+MQTTPUBRAW 分两段发布：先发 topic + 长度，收到 '>' 再写正文
  * 长度与数据分开，不受单条 AT 指令长度上限约束也不用转义；
  * 返回 1 仅表示模块回了 OK（QoS 0，不代表云端已收到）
  */
uint8_t ESP_MqttPublish(char *Topic, char *Payload)
{
    /* 指令里只有 topic 和长度，320 字节足够；放静态区不占栈，仅主循环调用 */
    static char Cmd[320];

    uint16_t i;
    uint16_t Len;
    uint32_t t;
    uint8_t  GotPrompt = 0;

    if ((Topic == 0) || (Payload == 0))
    {
        return 0;
    }

    Len = (uint16_t)strlen(Payload);

    if (Len == 0)
    {
        return 0;
    }

    /* 已知断开：别在这儿白等，让主循环马上去恢复 */
    if (!ESP_LinkOk())
    {
        return 0;
    }

    memset(Cmd, 0, sizeof(Cmd));

    /* 第一步：只报长度，指令很短，不会被长度上限卡住 */
    sprintf(
        Cmd,
        "AT+MQTTPUBRAW=0,\"%s\",%u,0,0",
        Topic,
        (unsigned)Len
    );

    /* drain + 清标志，避免把上一条留下的 '>' / OK 误认成这一条的 */
    ESP_Drain(ESP_DRAIN_QUIET_MS);
    ESP_ClearFlags();

    Serial_SendString((uint8_t *)Cmd);
    Serial_SendString((uint8_t *)"\r\n");

    /* 第二步：等 '>' 提示符 */
    for (t = 0; t < ESP_TMO_PUB_PROMPT; t++)
    {
        ESP_ProcessIncoming();

        if (AT_ERROR_Flag)
        {
            /* 模块回 ERROR 说明它已知 MQTT 断了，直接标记，不等连续失败计数 */
            ESP_NetFlags |= ESP_FLAG_MQTT_DOWN;
            ESP_MarkPublishFail(0);
            return 0;
        }

        if (AT_PROMPT_Flag)
        {
            GotPrompt = 1;
            break;
        }

        Delay_ms(1);
    }

    if (!GotPrompt)
    {
        /* 连 '>' 都不回，比一次普通失败严重 */
        ESP_MarkPublishFail(1);
        return 0;
    }

    /* 第三步：按字节写入正文，长度必须和上面报的一致，末尾不能补 "\r\n" ——
     * 模块按长度收，多发一个字节会被当成下一条指令的开头 */
    for (i = 0; i < Len; i++)
    {
        Serial_SendByte((uint8_t)Payload[i]);
    }

    /* 第四步：等模块回 OK */
    ESP_ClearFlags();

    for (t = 0; t < ESP_TMO_PUB_OK; t++)
    {
        ESP_ProcessIncoming();

        if (AT_ERROR_Flag)
        {
            /* 正文已发完仍回 ERROR，同样按 MQTT 掉线处理 */
            ESP_NetFlags |= ESP_FLAG_MQTT_DOWN;
            ESP_MarkPublishFail(0);
            return 0;
        }

        if (AT_OK_Flag)
        {
            ESP_FailStreak = 0;
            return 1;
        }

        Delay_ms(1);
    }

    ESP_MarkPublishFail(0);
    return 0;
}

/**
  * @brief  链路是否可用（不阻塞）；URC 报过断线或连续发布失败达到 ESP_FAIL_LIMIT 即为断开
  */
uint8_t ESP_LinkOk(void)
{
    if (ESP_NetFlags != 0u)
    {
        return 0;
    }

    if (ESP_FailStreak >= ESP_FAIL_LIMIT)
    {
        return 0;
    }

    return 1;
}

/**
  * @brief  拉低 RST 200ms 再松开，等同按一下复位键；随后等 3 秒让模块启动
  * 未接 RST 线时本函数无效，也救不回彻底挂死的模块
  */
void ESP_HardReset(void)
{
    GPIO_WriteBit(ESP_RST_GPIO_PORT, ESP_RST_GPIO_PIN, Bit_RESET);
    Delay_ms(200);
    GPIO_WriteBit(ESP_RST_GPIO_PORT, ESP_RST_GPIO_PIN, Bit_SET);
    Delay_ms(3000);

    /* 清掉模块重启打印的启动日志 */
    ESP_Drain(50);
}

/* 联网各步骤（ESP_Start 和 ESP_Recover 共用） */
/**
  * @brief  连 App_Config.h 里的 Wi-Fi：先 CWQAP 断旧关联（结果不看），再 CWJAP 重新关联
  */
static uint8_t ESP_JoinWifi(void)
{
    static char Cmd[192];

    ESP_SendAT("AT+CWQAP", ESP_TMO_CWQAP);

    memset(Cmd, 0, sizeof(Cmd));
    sprintf(
        Cmd,
        "AT+CWJAP=\"%s\",\"%s\"",
        WIFI_SSID,
        WIFI_PASSWORD
    );

    return ESP_SendAT(Cmd, ESP_TMO_CWJAP);
}

/**
  * @brief  按序执行 USERCFG / CONNCFG / CONN / SUB，四步全成功才返回 1
  * MQTT 配置存在模块 RAM 里，模块一重启就全丢，所以只把 Wi-Fi 连回来还不够
  */
static uint8_t ESP_MqttInit(void)
{
    static char Cmd[320];

    /* 1. 配置 MQTT 用户信息（华为云的 ClientID / 用户名 / 设备密钥） */
    memset(Cmd, 0, sizeof(Cmd));
    sprintf(
        Cmd,
        "AT+MQTTUSERCFG=0,1,\"%s\",\"%s\",\"%s\",0,0,\"\"",
        HUAWEI_CLIENT_ID,
        HUAWEI_USERNAME,
        HUAWEI_PASSWORD
    );

    if (!ESP_SendAT(Cmd, ESP_TMO_MQTT_CFG))
    {
        return 0;
    }

    /* 2. 配置 MQTT 连接参数，Keep Alive 120 秒 */
    if (!ESP_SendAT("AT+MQTTCONNCFG=0,120,0,\"\",\"\",0,0",
                    ESP_TMO_MQTT_CFG))
    {
        return 0;
    }

    /* 3. 连接 MQTT 服务器，端口由 HUAWEI_MQTT_PORT 决定（当前为 1883） */
    memset(Cmd, 0, sizeof(Cmd));
    sprintf(
        Cmd,
        "AT+MQTTCONN=0,\"%s\",%d,1",
        HUAWEI_MQTT_HOST,
        HUAWEI_MQTT_PORT
    );

    if (!ESP_SendAT(Cmd, ESP_TMO_MQTT_CONN))
    {
        return 0;
    }

    /* 4. 订阅华为云设备命令主题 */
    memset(Cmd, 0, sizeof(Cmd));
    sprintf(
        Cmd,
        "AT+MQTTSUB=0,\"$oc/devices/%s/sys/commands/#\",0",
        HUAWEI_DEVICE_ID
    );

    if (!ESP_SendAT(Cmd, ESP_TMO_MQTT_SUB))
    {
        return 0;
    }

    return 1;
}

/**
  * @brief  依次 AT 测通、CWMODE=1、SLEEP=0、CWAUTOCONN=1、CWJAP，
  * 再由 ESP_MqttInit() 建 MQTT 并订阅命令主题；关键步骤失败立即返回 0
  * SLEEP / CWAUTOCONN 不判失败，老固件回 ERROR 也不卡启动
  */
uint8_t ESP_Start(void)
{
    /* 1. AT 测通 */
    if (!ESP_SendAT("AT", 1000))
    {
        return 0;
    }

    /* 2. Station 模式 */
    if (!ESP_SendAT("AT+CWMODE=1", ESP_TMO_CWMODE))
    {
        return 0;
    }

    /* 3. 关 modem sleep：省电模式按 DTIM 收 beacon，某些热点会漏信标被判掉线，不判失败 */
    ESP_SendAT("AT+SLEEP=0", 1000);

    /* 4. 显式打开自动重连；不判失败，真正兜底的是 ESP_Recover() */
    ESP_SendAT("AT+CWAUTOCONN=1", 1000);

    /* 5. 连接 Wi-Fi */
    if (!ESP_JoinWifi())
    {
        return 0;
    }

    /* 6. 配置并连接 MQTT、订阅命令主题 */
    if (!ESP_MqttInit())
    {
        return 0;
    }

    ESP_NetFlags = 0;
    ESP_FailStreak = 0;

    return 1;
}

/**
  * @brief  分级恢复，阻塞 1~3 秒（最坏十几秒），返回 1 表示链路已恢复
  * 顺序：AT 探活（不回则硬复位）-> 只重建 MQTT -> 重连 Wi-Fi 再建 MQTT -> 硬复位后完整启动
  * 起始级别看断在哪层：见过 WIFI DISCONNECT 从第 2 级起，否则从第 1 级起；
  * 返回 0 时调用者稍后再调，不要在这里死循环
  */
uint8_t ESP_Recover(void)
{
    uint8_t Level;

    if ((ESP_NetFlags & ESP_FLAG_WIFI_DOWN) != 0u)
    {
        Level = 2u;
    }
    else
    {
        Level = 1u;
    }

    /* 0 级：模块还活着吗 */
    if (!ESP_SendAT("AT", ESP_TMO_AT))
    {
        /* AT 都不回：软恢复没戏，只能硬复位 */
        ESP_HardReset();

        if (!ESP_SendAT("AT", 2000))
        {
            /* 复位后仍无应答：接线 / 供电 / 波特率问题，本轮放弃 */
            return 0;
        }

        /* 模块刚重启、配置全丢，直接走完整启动 */
        return ESP_Start();
    }

    /* 1 级：只重建 MQTT */
    if (Level <= 1u)
    {
        if (ESP_MqttInit())
        {
            ESP_NetFlags = 0;
            ESP_FailStreak = 0;
            return 1;
        }

        Level = 2u;
    }

    /* 2 级：重连 Wi-Fi 再建 MQTT */
    if (Level <= 2u)
    {
        if (ESP_JoinWifi())
        {
            if (ESP_MqttInit())
            {
                ESP_NetFlags = 0;
                ESP_FailStreak = 0;
                return 1;
            }
        }

        Level = 3u;
    }

    /* 3 级：硬复位 + 完整启动 */
    ESP_HardReset();

    if (ESP_Start())
    {
        return 1;
    }

    return 0;
}
