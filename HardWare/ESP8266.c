#include "stm32f10x.h"
#include "Delay.h"
#include "USART.h"
#include "ESP8266.h"
#include "App_Config.h"
#include <string.h>
#include <stdio.h>

/*
 * ============================================================
 * ESP8266.c
 * ============================================================
 * 功能：
 *   1. 接收 ESP8266 返回的数据，切行、判应答、暂存云端下行
 *   2. 发送 AT 指令
 *   3. MQTT 发布
 *   4. 启动 Wi-Fi + MQTT
 *   5. 【新增】链路看护与自愈：掉线检测 -> 分级恢复 -> 硬复位兜底
 *
 * 【为什么加第 5 项】
 *   现场出现过"模块还在、OLED 从 C:OK 变 C:ER、热点客户端列表里
 *   看不到它、按一下模块自己的复位键就全好"的现象。结论是：
 *   丢关联只是一次事件，"丢掉之后没有任何东西去恢复"才是故障。
 *   固件自己的 AT 自动重连并不可靠（这一点已经用复位键验证过），
 *   所以恢复动作必须由 STM32 主动做。
 *
 * 【分级恢复】能软恢复就不硬复位，代价从低到高：
 *   0 级：先发一条 AT，看模块还有没有反应
 *   1 级：只重建 MQTT（USERCFG + CONNCFG + CONN + SUB），1~3 秒
 *   2 级：重新关联 Wi-Fi（CWQAP + CWJAP）再重建 MQTT
 *   3 级：拉低模块 RST 硬复位，再走一遍完整启动
 *
 * 【尽量避免断联】两处预防：
 *   · 开机发 AT+SLEEP=0：省电模式下模块会周期性错过 AP 的 beacon，
 *     表现就是"连上了又掉"（ESP32 那边已经踩过同样的坑）；
 *   · 每条 AT 发送前先等串口安静：否则上一条指令迟到的 "OK" 会被
 *     当成这一条的成功返回，出现"假成功"。
 * ============================================================
 */

/* 单行最大长度：+MQTTSUBRECV 的整行（含 JSON）都装在里面 */
#define ESP_LINE_BUF_SIZE        768

/* 发指令前等线路安静的毫秒数。有数据就一直重新计时，
 * 连续这么长时间没新字节才算"安静"。 */
#define ESP_DRAIN_QUIET_MS        15u

/* 链路状态位 */
#define ESP_FLAG_WIFI_DOWN      0x01u
#define ESP_FLAG_MQTT_DOWN      0x02u

/* 超时集中放这里，现场好调 */
#define ESP_TMO_AT               500u
#define ESP_TMO_CWMODE          2000u
#define ESP_TMO_CWQAP           1000u
#define ESP_TMO_CWJAP          15000u
#define ESP_TMO_MQTT_CFG        3000u
#define ESP_TMO_MQTT_CONN      10000u
#define ESP_TMO_MQTT_SUB        3000u
#define ESP_TMO_PUB_PROMPT      3000u
#define ESP_TMO_PUB_OK          5000u

/* 连续几次发布失败才认为链路坏了。
 * 注意：如果模块自己用 URC 说了"断了"，就不受这个限制，立刻恢复。 */
#define ESP_FAIL_LIMIT             2u

static char ESP_LineBuf[ESP_LINE_BUF_SIZE];
static uint16_t ESP_LineLen = 0;

static volatile uint8_t AT_OK_Flag = 0;
static volatile uint8_t AT_ERROR_Flag = 0;

/* AT+MQTTPUBRAW 这类"分段接收"的指令，模块会先回一个 '>' 提示符，
 * 然后等设备把数据正文送进来。'>' 后面【不跟换行】，
 * 所以拆行逻辑永远看不到它，只能在收字节时单独抓。 */
static volatile uint8_t AT_PROMPT_Flag = 0;

/* 云端异步消息暂存 */
static char Cloud_Command_Line[ESP_LINE_BUF_SIZE];
static uint8_t Cloud_Command_Ready = 0;

/* 链路状态。只在主循环上下文里改，不需要 volatile。 */
static uint8_t ESP_NetFlags = 0;      /* WIFI_DOWN / MQTT_DOWN */
static uint8_t ESP_FailStreak = 0;    /* 连续发布失败次数 */

/* --- 内部函数 --- */
static void ESP_ClearFlags(void);
static void ESP_Drain(uint16_t QuietMs);
static void ESP_HandleLine(char *Line);
static void ESP_ResetPin_Init(void);
static void ESP_MarkPublishFail(uint8_t Silent);
static uint8_t ESP_JoinWifi(void);
static uint8_t ESP_MqttInit(void);

/* ============================================================
 * 初始化
 * ============================================================ */
/**
  * @brief  初始化 ESP8266 通信层的软件状态，并把"硬件复位引脚"配好。
  * 清掉行缓冲长度、AT 成功/失败标志、'>' 提示符标志、云端消息标志、
  * 链路状态，并清空两块静态缓冲区。
  * 它只清软件状态、配一根 GPIO，不做串口硬件初始化 —— USART1 的引脚和
  * 中断由 USART1_Init() 负责。
  * @param  无
  * @retval 无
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
  * @brief  配置模块的 RST 引脚（开漏输出，空闲释放）。
  * 开漏的好处：不接这根线时它只是"悬空的输出"，不会顶到别人；
  * 接上时靠模块内部上拉保持高电平，和模块上的复位按键互不干扰。
  * @param  无
  * @retval 无
  */
static void ESP_ResetPin_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;

    RCC_APB2PeriphClockCmd(ESP_RST_GPIO_CLK, ENABLE);

    GPIO_InitStructure.GPIO_Pin = ESP_RST_GPIO_PIN;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_Out_OD;
    GPIO_Init(ESP_RST_GPIO_PORT, &GPIO_InitStructure);

    /* 空闲：释放，让模块内部上拉把 RST 保持高电平 */
    GPIO_SetBits(ESP_RST_GPIO_PORT, ESP_RST_GPIO_PIN);
}

/* ============================================================
 * 处理 ESP8266 接收数据
 * ============================================================ */
/**
  * @brief  从 USART1 的接收环形缓冲里把数据取出来，按 '\r\n' 切成一行一行，
  * 然后交给 ESP_HandleLine() 分类处理。
  * 整行超过 768 字节会被丢弃并重新开始，避免数组越界。
  * 必须在主循环里反复调用（每轮调一次），否则串口来的数据搬不及时，
  * 环形缓冲会被撑满丢字节。
  * 【本次改动】返回值改成"这次取走了多少字节"：ESP_Drain() 用它判断
  * 线路有没有安静下来。原来的调用方式（当语句用）完全不受影响。
  * @param  无
  * @retval 本次从环形缓冲里取走的字节数
  */
uint16_t ESP_ProcessIncoming(void)
{
    uint8_t Data;
    uint16_t Count = 0;

    /* USART1_GetRxByte()：从串口接收缓冲区取出 1 个字节 */
    while (USART1_GetRxByte(&Data))
    {
        Count++;

        /* AT+MQTTPUBRAW 的 '>' 提示符后面不跟换行，只能按字节单独抓 */
        if (Data == '>')
        {
            AT_PROMPT_Flag = 1;
        }

        /* ESP8266 的一行通常以 "\r\n" 结束，这里忽略 '\r' */
        if (Data == '\r')
        {
            continue;
        }

        /* 收到 '\n'，说明当前一行数据接收完毕 */
        if (Data == '\n')
        {
            if (ESP_LineLen > 0)
            {
                /* C 字符串必须以 '\0' 结尾 */
                ESP_LineBuf[ESP_LineLen] = '\0';

                ESP_HandleLine(ESP_LineBuf);

                /* 当前这一行处理完成，准备接收下一行 */
                ESP_LineLen = 0;
            }
        }
        /* 预留 1 个字节给字符串结束符 '\0' */
        else if (ESP_LineLen < (ESP_LINE_BUF_SIZE - 1u))
        {
            ESP_LineBuf[ESP_LineLen] = (char)Data;
            ESP_LineLen++;
        }
        else
        {
            /* 当前行超长：丢掉本行并重新开始，避免数组越界 */
            ESP_LineLen = 0;
        }
    }

    return Count;
}

/**
  * @brief  给一行完整的模块输出分类：是链路 URC、是云端下行，还是 AT 应答。
  * 【为什么要分类】原来只要行里出现 "OK" 就算成功，而模块主动上报的
  * +MQTTSUBRECV 里如果恰好含 OK/FAIL 字样，就会污染正在等待的 AT 指令。
  * 现在把三类分开：
  *   1. +MQTTSUBRECV   -> 只做云端消息暂存，不参与 AT 判定；
  *   2. 以 '+' 开头的行 -> 模块主动上报的 URC，只更新链路状态，不参与 AT 判定；
  *   3. 其余行          -> 才是对"我们刚发的那条指令"的应答（OK / ERROR / FAIL）。
  * 另外新增链路 URC 识别：WIFI DISCONNECT 和 MQTT 断开都会置位，
  * 让主循环立刻知道"该去恢复了"，不用等发布失败才发现。
  * @param  Line：以 '\0' 结尾的一整行
  * @retval 无
  */
static void ESP_HandleLine(char *Line)
{
    /* ---------- 1. 链路状态 URC ---------- */
    if (strstr(Line, "WIFI DISCONNECT") != 0)
    {
        /* Wi-Fi 都没了，MQTT 必然一起完蛋 */
        ESP_NetFlags |= (ESP_FLAG_WIFI_DOWN | ESP_FLAG_MQTT_DOWN);
    }
    else if (strstr(Line, "WIFI GOT IP") != 0)
    {
        /* 模块自己把关联恢复了（拿到 IP 才算真的通了）。
         * 这时候可以清掉 WIFI_DOWN，但 MQTT_DOWN 必须留着：
         * 模块重连 Wi-Fi 之后 MQTT 不会自己回来，交给恢复流程
         * 只重建 MQTT 就行，不用再断一次 Wi-Fi。 */
        ESP_NetFlags &= (uint8_t)(~ESP_FLAG_WIFI_DOWN);
    }
    else if ((strstr(Line, "MQTTDISCONNECT") != 0) ||
             (strstr(Line, "MQTT DISCONNECT") != 0))
    {
        /* 不同 ESP-AT 版本的措辞不完全一样（有的带 ED 后缀、有的带空格），
         * 这里只匹配 "MQTTDISCONNECT" 前缀，两种都能认出来。 */
        ESP_NetFlags |= ESP_FLAG_MQTT_DOWN;
    }

    /* ---------- 2. 云端下行：整行暂存，交给 Cloud.c 解析 ---------- */
    if (strstr(Line, "+MQTTSUBRECV:") != 0)
    {
        if (Cloud_Command_Ready == 0)
        {
            strncpy(
                Cloud_Command_Line,
                Line,
                sizeof(Cloud_Command_Line) - 1
            );

            /* 防止 strncpy() 不能自动补 '\0' */
            Cloud_Command_Line[sizeof(Cloud_Command_Line) - 1] = '\0';

            Cloud_Command_Ready = 1;
        }

        return;
    }

    /* ---------- 3. 模块主动上报的 URC 不算 AT 应答 ---------- */
    if (Line[0] == '+')
    {
        return;
    }

    /* ---------- 4. 普通应答 ---------- */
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

/* ============================================================
 * 内部小工具
 * ============================================================ */
/**
  * @brief  清掉三条 AT 应答标志（不动链路状态位）。
  * @param  无
  * @retval 无
  */
static void ESP_ClearFlags(void)
{
    AT_OK_Flag = 0;
    AT_ERROR_Flag = 0;
    AT_PROMPT_Flag = 0;
}

/**
  * @brief  等串口"安静"下来：把已经收到的字节全部解析掉，直到连续
  * QuietMs 毫秒没有新字节为止。
  * 【为什么要它】上一条指令超时之后，模块迟到的 "OK" 还躺在环形缓冲里，
  * 下一条指令一进等待循环就会把它当成自己的应答，出现"假成功"。
  * 发送前先 drain 一遍，这类误判就没了。
  * 注意这里是把数据"解析掉"而不是"扔掉"：drain 过程中到达的云端下行
  * 仍然会被暂存下来，不会丢命令。
  * @param  QuietMs：连续安静的毫秒数，一般传 ESP_DRAIN_QUIET_MS
  * @retval 无
  */
static void ESP_Drain(uint16_t QuietMs)
{
    uint16_t Idle = 0;

    while (Idle < QuietMs)
    {
        if (ESP_ProcessIncoming() > 0u)
        {
            /* 还有数据：重新计时 */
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
  * @brief  记一次发布失败。
  * Silent = 1 表示"模块连应答都没有"（比超时更严重），直接认定链路坏了；
  * Silent = 0 时，如果行内已经收到过断线 URC 也直接认定，否则只累加。
  * @param  Silent：1 = 模块完全没应答；0 = 有应答但失败/超时
  * @retval 无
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

/* ============================================================
 * 取一条云端下发数据
 * ============================================================ */
/**
  * @brief  取出一条暂存的云端下行消息，交给调用者解析。
  * 消息取走之后"有新消息"标志会被清零，所以同一条消息只能取一次；
  * 一次只能取一条，有多条时下一轮主循环再取。
  * @param  Line：接收结果的缓冲区，函数把整行原文复制到这里
  * @param  Size：Line 的缓冲区大小，单位字节；函数会保证以 '\0' 结尾
  * @retval 1：成功取到一条消息；0：当前没有待处理消息，或者参数无效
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

    /* 保证目标缓冲区一定以 '\0' 结尾 */
    Line[Size - 1] = '\0';

    /* 消息已经被取走，清除"有新消息"标志 */
    Cloud_Command_Ready = 0;

    return 1;
}

/* ============================================================
 * 发送 AT 指令
 * ============================================================ */
/**
  * @brief  发送一条 AT 指令并等待 ESP8266 的应答。
  * 【本次改动】发送前先 ESP_Drain() + 清标志：等线路安静、把上一条指令
  * 迟到的应答吃干净，再记录"从现在开始才算数"。这是"假成功"的根治办法。
  * 指令末尾如果已经带了结束符就不重复补（以 '\n' 结尾的不补，
  * 只有 '\r' 的补一个 '\n'，什么都没有的补 CRLF），避免 "\r\n\r\n"。
  * 发送后以 1ms 为单位轮询等待，收到 "OK" 判成功、收到
  * "ERROR"/"FAIL" 判失败。**这是阻塞函数**。
  * @param  Cmd：AT 指令正文，例如 "AT"、"AT+CWMODE=1"；可以带也可以不带 CRLF
  * @param  Timeout_ms：等待应答的超时时间，单位毫秒
  * @retval 1：收到 "OK"，指令执行成功；
  * 0：收到 "ERROR"/"FAIL"、等待超时，或者 Cmd 是空指针/空串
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

    /* 先等线路安静，再清标志：只有这次发送之后的应答才算数 */
    ESP_Drain(ESP_DRAIN_QUIET_MS);
    ESP_ClearFlags();

    Serial_SendString((uint8_t *)Cmd);

    if (Cmd[CmdLen - 1] == '\n')
    {
        /* 已经以 '\n' 结束，不再补充结束符 */
    }
    else if (Cmd[CmdLen - 1] == '\r')
    {
        /* 只有 '\r'，补充一个 '\n' */
        Serial_SendString((uint8_t *)"\n");
    }
    else
    {
        /* 没有结束符，补充标准 AT 指令结束符 CRLF */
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

    /* 超时仍未收到 OK 或 ERROR/FAIL */
    return 0;
}

/* ============================================================
 * MQTT 发布
 * ============================================================ */
/**
  * @brief  通过 ESP8266 向指定主题发布一条 MQTT 消息（用 AT+MQTTPUBRAW 分两段发）。
  * 【为什么用 MQTTPUBRAW】AT+MQTTPUB 要把整个 JSON 塞在一条 AT 指令里，
  * 而部分 ESP-AT 固件单条指令上限只有 256 字节，属性上报会被直接回 ERROR。
  * MQTTPUBRAW 把长度和数据分开：先发一条只有 topic 和长度的短指令，
  * 模块回 '>' 之后再把 JSON 原文直接写进去，既不受指令长度限制，
  * 也完全不需要转义。
  * 【本次改动】1) 已知链路断了就立刻返回 0，不再白等 8 秒；
  *             2) 发送前 drain，避免残留的 '>' 或 OK 误判；
  *             3) 失败时记入 ESP_FailStreak，交给主循环去恢复。
  * 【流程】发指令头 -> 等 '>' -> 发 Len 个字节 -> 等 OK
  * @param  Topic：MQTT 主题，例如华为云属性上报主题
  * @param  Payload：消息正文，通常是 JSON 字符串；原样发送，不做转义
  * @retval 1：模块回了 OK，认为已交给它发送（QoS 0，不代表云端已确认收到）；
  * 0：链路已知断开、参数无效、没等到 '>' 提示符、模块回 ERROR，或等 OK 超时
  */
uint8_t ESP_MqttPublish(char *Topic, char *Payload)
{
    /* 指令里只有 topic 和长度，几百字节的 JSON 不再进指令，
     * 所以 320 字节足够了。仍然放 .bss，不占那 1KB 的栈。
     * 本函数只在主循环里调用，不存在重入问题。 */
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

    /* 已经知道断了：别在这儿白等 3+5 秒，让主循环马上去恢复 */
    if (!ESP_LinkOk())
    {
        return 0;
    }

    memset(Cmd, 0, sizeof(Cmd));

    /* 第一步：只告诉模块"要发多少字节"，这条指令很短，不会被长度上限卡住 */
    sprintf(
        Cmd,
        "AT+MQTTPUBRAW=0,\"%s\",%u,0,0",
        Topic,
        (unsigned)Len
    );

    /* 等线路安静 + 清标志，防止把上一条指令留下的 '>' / OK 误认成这一条的 */
    ESP_Drain(ESP_DRAIN_QUIET_MS);
    ESP_ClearFlags();

    Serial_SendString((uint8_t *)Cmd);
    Serial_SendString((uint8_t *)"\r\n");

    /* 第二步：等模块回 '>' 提示符 */
    for (t = 0; t < ESP_TMO_PUB_PROMPT; t++)
    {
        ESP_ProcessIncoming();

        if (AT_ERROR_Flag)
        {
            /* 模块明确回了 ERROR：这时它基本已经知道 MQTT 断了，
             * 直接标记成 MQTT_DOWN，让主循环本轮就恢复，
             * 不用等到"连续失败两次"凑够数。 */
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
        /* 连 '>' 都不回：模块可能已经不理人了，比一次普通失败严重 */
        ESP_MarkPublishFail(1);
        return 0;
    }

    /* 第三步：把 JSON 原文按字节写进去。
     * 长度必须和上面报的完全一致，而且【末尾绝对不能补 "\r\n"】——
     * 模块是按长度收的，多发一个字节都会把它当成下一条指令的开头。 */
    for (i = 0; i < Len; i++)
    {
        Serial_SendByte((uint8_t)Payload[i]);
    }

    /* 第四步：等模块回 OK（QoS 0 只代表"已经交给模块去发"） */
    ESP_ClearFlags();

    for (t = 0; t < ESP_TMO_PUB_OK; t++)
    {
        ESP_ProcessIncoming();

        if (AT_ERROR_Flag)
        {
            /* 数据已经灌进去了，模块还回 ERROR：同样按"MQTT 掉线"处理 */
            ESP_NetFlags |= ESP_FLAG_MQTT_DOWN;
            ESP_MarkPublishFail(0);
            return 0;
        }

        if (AT_OK_Flag)
        {
            /* 成功一次就把失败计数清零 */
            ESP_FailStreak = 0;
            return 1;
        }

        Delay_ms(1);
    }

    ESP_MarkPublishFail(0);
    return 0;
}

/* ============================================================
 * 链路看护
 * ============================================================ */
/**
  * @brief  问一句"链路现在还能用吗"，给主循环做判断用，本身不阻塞。
  * 两种情况算断开：
  *   1. 模块自己用 URC 报过 WIFI DISCONNECT / MQTT 断开；
  *   2. 连续发布失败达到 ESP_FAIL_LIMIT 次（连续失败基本就是真断了，
  *      偶发一次超时不至于把好好的连接拆掉）。
  * @param  无
  * @retval 1：链路可用；0：已经知道断了，该调 ESP_Recover() 了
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
  * @brief  把模块硬复位：拉低 RST 200ms 再松开，等于用手按一下复位键。
  * 需要模块的 RST 已经接到 ESP_RST_GPIO_PIN（默认 PB0）；
  * 没接这根线的话本函数什么也不会发生（不会把系统搞坏，只是救不回挂死的模块）。
  * 复位后留 3 秒给模块启动：AT 固件大约 300ms 就能应答，
  * 但 Wi-Fi 栈初始化完、能接受 CWJAP 需要更久一点。
  * @param  无
  * @retval 无
  */
void ESP_HardReset(void)
{
    GPIO_WriteBit(ESP_RST_GPIO_PORT, ESP_RST_GPIO_PIN, Bit_RESET);
    Delay_ms(200);
    GPIO_WriteBit(ESP_RST_GPIO_PORT, ESP_RST_GPIO_PIN, Bit_SET);
    Delay_ms(3000);

    /* 模块重启后串口里全是启动日志，顺手清干净 */
    ESP_Drain(50);
}

/* ============================================================
 * 联网各步骤（ESP_Start 和 ESP_Recover 共用）
 * ============================================================ */
/**
  * @brief  连接 App_Config.h 里配置的 Wi-Fi。
  * 先 CWQAP 断掉旧关联（没连时模块可能回 ERROR，结果不看），
  * 再 CWJAP 重新关联。这样即使模块停在"以为自己还连着"的半开状态，
  * 也能强制它重新走一遍认证。
  * @param  无
  * @retval 1：重新关联成功；0：失败或超时
  */
static uint8_t ESP_JoinWifi(void)
{
    static char Cmd[192];

    /* 结果不看：本来就断开时它可能回 ERROR */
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
  * @brief  配置 MQTT 用户信息、连接参数、连上服务器并订阅命令主题。
  * 这四步必须按顺序做，而且【模块一重启就全丢】—— 这就是为什么
  * 只把 Wi-Fi 连回来是不够的，云端还是离线：
  * MQTT 的配置在模块 RAM 里，不在 flash 里。
  * @param  无
  * @retval 1：四步全部成功，可以正常收发；0：某一步失败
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

/* ============================================================
 * 启动 ESP8266 + Wi-Fi + MQTT
 * ============================================================ */
/**
  * @brief  按顺序完成 ESP8266 的联网与上云：
  *   1. AT 测通（确认 STM32 与模块串口通信正常）
  *   2. AT+CWMODE=1（设为 Station 模式，作为 Wi-Fi 客户端）
  *   3. AT+SLEEP=0（关掉省电模式，避免周期性错过 beacon 掉线）
  *   4. AT+CWAUTOCONN=1（确保模块掉线后自己也会尝试重连）
  *   5. AT+CWJAP（连接 WiFi，账号密码来自 App_Config.h）
  *   6. MQTTUSERCFG / MQTTCONNCFG / MQTTCONN / MQTTSUB（ESP_MqttInit）
  * 第 3、4 步是"锦上添花"：老固件不支持会回 ERROR，这里刻意不判失败，
  * 免得因为固件版本差异把整个启动流程卡死。
  * 任何关键步骤失败就立即返回 0，由调用者决定重试还是恢复。
  * 整个流程是阻塞的，最长可能耗时二十秒以上。
  * @param  无
  * @retval 1：全部成功，可以正常收发；0：中途某一步失败
  */
uint8_t ESP_Start(void)
{
    /* 1. AT 测试：确认 STM32 与 ESP8266 串口通信正常 */
    if (!ESP_SendAT("AT", 1000))
    {
        return 0;
    }

    /* 2. 设置为 Station 模式：ESP8266 作为 Wi-Fi 客户端 */
    if (!ESP_SendAT("AT+CWMODE=1", ESP_TMO_CWMODE))
    {
        return 0;
    }

    /* 3. 关掉 modem sleep。省电模式下模块只按 DTIM 醒来收 beacon，
     *    对某些热点（尤其 Windows 移动热点）会周期性漏掉信标被判掉线，
     *    表现就是"连上了又掉、复位又好了"。ESP32 那边已经踩过这个坑。
     *    老固件不支持这条指令会回 ERROR —— 不判失败，继续往下走。 */
    ESP_SendAT("AT+SLEEP=0", 1000);

    /* 4. 确认"掉线后自动重连"是开着的（默认就是开，这里显式设一遍）。
     *    同样不判失败：这条只管锦上添花，真正兜底的是 ESP_Recover()。 */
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

    /* 全部成功：把链路状态清干净 */
    ESP_NetFlags = 0;
    ESP_FailStreak = 0;

    return 1;
}

/* ============================================================
 * 分级自愈
 * ============================================================ */
/**
  * @brief  链路断了之后的分级恢复，给 main 在主循环里调用。
  * 【分级思路】先试最便宜的，不行再升级，尽量不硬复位：
  *   0 级：发一条 AT。模块连 AT 都不回 -> 直接硬复位 + 完整启动。
  *   1 级：只重建 MQTT（USERCFG/CONNCFG/CONN/SUB）。适合"Wi-Fi 还在、
  *         只是 MQTT 被断"的情况，1~3 秒就能回来。
  *   2 级：CWQAP + CWJAP 重新关联 Wi-Fi，再重建 MQTT。适合
  *         "模块还在跑、但关联已经丢了"的情况（也就是现场遇到的那种）。
  *   3 级：拉低 RST 硬复位模块，再走一遍 ESP_Start()。前面都不行才用。
  * 起始级别由"断在哪一层"决定：看到过 WIFI DISCONNECT 就从第 2 级开始，
  * 否则从第 1 级开始。
  * 本函数是阻塞的：正常 1~3 秒，最坏十几秒。返回 0 表示这一轮没救回来，
  * 调用者歇一下再调一次即可（不要在这里死循环，否则 OLED 和按键都停了）。
  * @param  无
  * @retval 1：链路已恢复（Wi-Fi + MQTT + 订阅都重新建立好了）；
  * 0：这一轮没恢复成功
  */
uint8_t ESP_Recover(void)
{
    uint8_t Level;

    /* Wi-Fi 掉了就直接从第 2 级开始；否则先试便宜的第 1 级 */
    if ((ESP_NetFlags & ESP_FLAG_WIFI_DOWN) != 0u)
    {
        Level = 2u;
    }
    else
    {
        Level = 1u;
    }

    /* ---------- 0 级：模块还活着吗 ---------- */
    if (!ESP_SendAT("AT", ESP_TMO_AT))
    {
        /* AT 都不回：软恢复没戏了，只能硬复位 */
        ESP_HardReset();

        if (!ESP_SendAT("AT", 2000))
        {
            /* 复位之后还是不理人：接线/供电/波特率问题，本轮放弃 */
            return 0;
        }

        /* 模块刚重启，配置全丢，直接走完整启动 */
        return ESP_Start();
    }

    /* ---------- 1 级：只重建 MQTT ---------- */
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

    /* ---------- 2 级：重新关联 Wi-Fi，再重建 MQTT ---------- */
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

    /* ---------- 3 级：硬复位 + 完整启动 ---------- */
    ESP_HardReset();

    if (ESP_Start())
    {
        /* ESP_Start() 内部已经把状态位清干净了 */
        return 1;
    }

    return 0;
}
