#include "stm32f10x.h"
#include "ESP32CAM.h"

/* ESP32CAM.c —— 通过 USART3 和 ESP32-CAM 通信。
 * 硬件：PB10 = USART3_TX -> ESP32 GPIO13 (RX)
 *       PB11 = USART3_RX <- ESP32 GPIO12 (TX)，115200 8N1
 * 接收中断只往环形缓冲塞字节，解析全部放到主循环。 */

#define ESP32CAM_RX_BUF_SIZE    256
#define ESP32CAM_LINE_MAX       64
#define ESP32CAM_REPLY_MAX      40

/* 接收环形缓冲 */
static volatile uint8_t  RxBuf[ESP32CAM_RX_BUF_SIZE];
static volatile uint16_t RxWrite = 0;
static volatile uint16_t RxRead  = 0;

/* 行组装 */
static char    LineBuf[ESP32CAM_LINE_MAX];
static uint16_t LineLen = 0;

/* 对外状态 */
static uint8_t  Ready      = 0;
static uint8_t  Event      = 0;     /* 0=无 1=拍成功 2=拍失败 */
static uint8_t  UploadResult = 0;   /* 0=未上传 1=上传成功 2=上传失败 */
static uint8_t  FailCode     = 0;   /* 最近一次 FAIL,<码> 里的码 */
static uint32_t LastSize   = 0;
static char     LastReply[ESP32CAM_REPLY_MAX];

/* AI 分类结果单独用一个事件标志：一次拍照会先回 SHOT 再回 CLASS，
 * 与 Event 共用会被后到的冲掉。 */
static uint8_t  ClassEvent   = 0;   /* 0=没有新结果 1=有新结果 */
static uint8_t  ClassBin     = 0;   /* 1~4 桶号，0 = 没认出来 */

/* 距上次收到回复过了多少轮主循环（每轮约 10ms），用于心跳超时 */
static uint16_t SinceReply = 0;

/**
  * @brief  初始化 USART3（PB10=TX 复用推挽，PB11=RX 下拉输入），115200 8N1，开接收中断。
  * USART3 的时钟挂在 APB1 上，不是 APB2（USART1 才是 APB2）。
  * PB11 配下拉：它接 ESP32 的 GPIO12（MTDI strapping 脚），上电时被拉高可能选错
  * flash 电压导致偶发启动失败；内部弱下拉约 40k，外部 10k 下拉仍建议保留。
  */
void ESP32CAM_Init(void)
{
    GPIO_InitTypeDef  GPIO_InitStructure;
    USART_InitTypeDef USART_InitStructure;
    NVIC_InitTypeDef  NVIC_InitStructure;
    uint16_t i;

    RxWrite = 0;
    RxRead  = 0;
    LineLen = 0;
    Ready   = 0;
    Event   = 0;
    UploadResult = 0;
    FailCode     = 0;
    ClassEvent   = 0;
    ClassBin     = 0;
    SinceReply   = 0;
    LastSize = 0;

    for (i = 0; i < ESP32CAM_REPLY_MAX; i++)
    {
        LastReply[i] = '\0';
    }

    /* USART3 挂在 APB1 上 */
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_USART3, ENABLE);

    /* PB10 = USART3_TX，复用推挽输出 */
    GPIO_InitStructure.GPIO_Pin   = GPIO_Pin_10;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_InitStructure.GPIO_Mode  = GPIO_Mode_AF_PP;
    GPIO_Init(GPIOB, &GPIO_InitStructure);

    /* PB11 = USART3_RX，下拉输入。不能配成上拉：ESP32 的 GPIO12 是
     * strapping 脚，上电瞬间被拉高会选错 flash 电压。ESP32 TX 是推挽
     * 输出，弱下拉拉不动它，正常通信不受影响。 */
    GPIO_InitStructure.GPIO_Pin  = GPIO_Pin_11;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPD;
    GPIO_Init(GPIOB, &GPIO_InitStructure);

    USART_InitStructure.USART_BaudRate            = 115200;
    USART_InitStructure.USART_WordLength          = USART_WordLength_8b;
    USART_InitStructure.USART_StopBits            = USART_StopBits_1;
    USART_InitStructure.USART_Parity              = USART_Parity_No;
    USART_InitStructure.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    USART_InitStructure.USART_Mode                = USART_Mode_Rx | USART_Mode_Tx;
    USART_Init(USART3, &USART_InitStructure);

    USART_ITConfig(USART3, USART_IT_RXNE, ENABLE);

    /* 比 USART1（抢占 1 / 子 1）低一级，别抢 ESP8266 的通道 */
    NVIC_InitStructure.NVIC_IRQChannel                   = USART3_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 2;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority        = 1;
    NVIC_InitStructure.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&NVIC_InitStructure);

    USART_Cmd(USART3, ENABLE);
}

/**
  * @brief  USART3 接收中断：只把字节塞进环形缓冲，拆行和解析交给主循环。
  * 缓冲满时丢弃这个新字节，不覆盖未读的旧数据。
  */
void USART3_IRQHandler(void)
{
    uint8_t  data;
    uint16_t next;

    if (USART_GetITStatus(USART3, USART_IT_RXNE) != RESET)
    {
        data = (uint8_t)USART_ReceiveData(USART3);

        next = (uint16_t)((RxWrite + 1u) % ESP32CAM_RX_BUF_SIZE);

        if (next != RxRead)
        {
            RxBuf[RxWrite] = data;
            RxWrite = next;
        }
    }
}

/** @brief 从接收环形缓冲取 1 个字节，空则返回 0。 */
static uint8_t ESP32CAM_GetByte(uint8_t *Byte)
{
    if (RxRead == RxWrite)
    {
        return 0;
    }

    *Byte = RxBuf[RxRead];
    RxRead = (uint16_t)((RxRead + 1u) % ESP32CAM_RX_BUF_SIZE);

    return 1;
}

/**
  * @brief  解析一行完整回复，更新状态和事件。
  *   READY / PONG            探活，置 Ready = 1
  *   SHOT,<字节数>[,OK|ERR]  拍照成功；第三段可选，表示上传结果
  *   FAIL,<错误码>           1=摄像头初始化失败 2=取帧失败 3=上电初始化就失败
  *   CLASS,<桶号>            1~4 是桶号，0 是没认出来
  * 收到任何一条完整回复都清零心跳计数；不认识的行只存原文，不产生事件。
  */
static void ESP32CAM_HandleLine(char *Line)
{
    uint16_t i;
    uint32_t Value;

    /* 收到任何一条回复，就清零心跳计时 */
    SinceReply = 0;

    /* 保存原文，方便调试查看 */
    for (i = 0; (i < (ESP32CAM_REPLY_MAX - 1u)) && (Line[i] != '\0'); i++)
    {
        LastReply[i] = Line[i];
    }
    LastReply[i] = '\0';

    if ((Line[0] == 'R') && (Line[1] == 'E') && (Line[2] == 'A') &&
        (Line[3] == 'D') && (Line[4] == 'Y') && (Line[5] == '\0'))
    {
        Ready = 1;
        return;
    }

    if ((Line[0] == 'P') && (Line[1] == 'O') && (Line[2] == 'N') &&
        (Line[3] == 'G') && (Line[4] == '\0'))
    {
        Ready = 1;
        return;
    }

    /* SHOT,<字节数>[,OK|ERR]：第三段可选，缺省表示 ESP32 端没开上传功能 */
    if ((Line[0] == 'S') && (Line[1] == 'H') && (Line[2] == 'O') &&
        (Line[3] == 'T') && (Line[4] == ','))
    {
        Value = 0;
        for (i = 5; (Line[i] >= '0') && (Line[i] <= '9'); i++)
        {
            Value = Value * 10u + (uint32_t)(Line[i] - '0');
        }

        LastSize = Value;
        Event    = 1;
        Ready    = 1;

        UploadResult = 0;
        if (Line[i] == ',')
        {
            i++;
            if ((Line[i] == 'O') && (Line[i + 1] == 'K'))
            {
                UploadResult = 1;
            }
            else
            {
                UploadResult = 2;
            }
        }
        return;
    }

    /* FAIL,<错误码>：拍照失败 */
    if ((Line[0] == 'F') && (Line[1] == 'A') && (Line[2] == 'I') &&
        (Line[3] == 'L'))
    {
        FailCode = 0;
        if (Line[4] == ',')
        {
            for (i = 5; (Line[i] >= '0') && (Line[i] <= '9'); i++)
            {
                FailCode = (uint8_t)(FailCode * 10u +
                                     (uint8_t)(Line[i] - '0'));
            }
        }

        Event = 2;
        return;
    }

    /* CLASS,<桶号>：1=可回收物 2=厨余垃圾 3=其他垃圾 4=有害垃圾，0=没认出来 */
    if ((Line[0] == 'C') && (Line[1] == 'L') && (Line[2] == 'A') &&
        (Line[3] == 'S') && (Line[4] == 'S') && (Line[5] == ','))
    {
        Value = 0;
        for (i = 6; (Line[i] >= '0') && (Line[i] <= '9'); i++)
        {
            Value = Value * 10u + (uint32_t)(Line[i] - '0');
        }

        ClassBin   = (uint8_t)Value;
        ClassEvent = 1;
        Ready      = 1;
        return;
    }
}

/**
  * @brief  主循环轮询调用：把环形缓冲里的字节拼成行交给解析函数。
  * 丢弃 '\r'，遇 '\n' 解析整行；超过 63 字节的行整行丢弃。
  * 必须每轮主循环都调，否则环形缓冲会被撑满丢字节。
  */
void ESP32CAM_ProcessIncoming(void)
{
    uint8_t Data;

    while (ESP32CAM_GetByte(&Data))
    {
        if (Data == '\r')
        {
            continue;
        }

        if (Data == '\n')
        {
            if (LineLen > 0)
            {
                LineBuf[LineLen] = '\0';
                ESP32CAM_HandleLine(LineBuf);
                LineLen = 0;
            }
        }
        else if (LineLen < (ESP32CAM_LINE_MAX - 1u))
        {
            LineBuf[LineLen] = (char)Data;
            LineLen++;
        }
        else
        {
            LineLen = 0;        /* 超长行丢弃，重新开始 */
        }
    }
}

/** @brief 向 USART3 发送 1 个字节，阻塞等 TXE。 */
static void ESP32CAM_SendByte(uint8_t Byte)
{
    while (USART_GetFlagStatus(USART3, USART_FLAG_TXE) == RESET)
    {
        /* 等发送寄存器空 */
    }
    USART_SendData(USART3, Byte);
}

/**
  * @brief  向 ESP32-CAM 发一条命令，内部自动补 "\r\n"（ESP32 端按行解析）。
  * 返回 1 只表示命令已发出，结果要靠 PopEvent / PopClassEvent 另外去取。
  */
uint8_t ESP32CAM_SendCmd(char *Cmd)
{
    if (Cmd == 0)
    {
        return 0;
    }

    while (*Cmd != '\0')
    {
        ESP32CAM_SendByte((uint8_t)(*Cmd));
        Cmd++;
    }

    ESP32CAM_SendByte('\r');
    ESP32CAM_SendByte('\n');

    return 1;
}

/**
  * @brief  让 ESP32-CAM 拍一张照（发 "SHOOT"）。结果异步回来：SHOT 走
  * PopEvent()，随后的 CLASS 走 PopClassEvent()。
  */
uint8_t ESP32CAM_Shoot(void)
{
    return ESP32CAM_SendCmd("SHOOT");
}

/** @brief 发心跳探测（"PING"），ESP32 回 "PONG" 即置 Ready 并清零心跳。 */
uint8_t ESP32CAM_Ping(void)
{
    return ESP32CAM_SendCmd("PING");
}

/**
  * @brief  是否在线：收到过任意一条回复就是 1。
  * 连续 ESP32CAM_ALIVE_TIMEOUT 轮无回复后由 Tick() 清回 0，不是"粘性"的。
  */
uint8_t ESP32CAM_IsReady(void)
{
    return Ready;
}

/**
  * @brief  心跳超时检测：主循环每轮调一次（约 10ms），让 SinceReply 加 1。
  * 累计到 ESP32CAM_ALIVE_TIMEOUT（3000 轮 ≈ 30 秒）无回复就清 Ready，
  * 否则 ESP32 断电或死机后 OLED 还显示 CAM:OK，会误导排查。
  * 3000 必须大于 ESP32 端 AI 请求超时（20 秒），避免等 AI 时被误判掉线。
  */
void ESP32CAM_Tick(void)
{
    if (SinceReply < 0xFFFFu)
    {
        SinceReply++;
    }

    if (SinceReply >= ESP32CAM_ALIVE_TIMEOUT)
    {
        Ready = 0;
    }
}

/** @brief 最近一张照片的字节数，没拍过（或还没收到回复）是 0。 */
uint32_t ESP32CAM_GetLastSize(void)
{
    return LastSize;
}

/** @brief 图片上传结果：0 = 未上传（ESP32 没开上传）1 = 成功 2 = 失败。 */
uint8_t ESP32CAM_GetUploadResult(void)
{
    return UploadResult;
}

/** @brief 最近一次拍照的错误码：1 = 摄像头没初始化成功 2 = 取帧失败 3 = 上电初始化就失败 0 = 无。 */
uint8_t ESP32CAM_GetFailCode(void)
{
    return FailCode;
}

/** @brief 最近一条完整回复的原文，调试用（最长 39 字，超出截断，调用者勿改）。 */
char *ESP32CAM_GetLastReply(void)
{
    return LastReply;
}

/**
  * @brief  取一次拍照事件，取完清零：0 = 无 1 = 拍照成功 2 = 拍照失败。
  * 与 PopClassEvent 是两条独立事件线，一次拍照会先后回 SHOT 和 CLASS。
  */
uint8_t ESP32CAM_PopEvent(void)
{
    uint8_t Temp = Event;

    Event = 0;
    return Temp;
}

/**
  * @brief  取一次 AI 分类事件，取完清零：返回 1 时桶号写进 *Bin（1~4，0 = 未认出）。
  * 与 PopEvent 独立：一次拍照会先回 SHOT 再回 CLASS，共用变量会互相冲掉。
  */
uint8_t ESP32CAM_PopClassEvent(uint8_t *Bin)
{
    if (ClassEvent == 0)
    {
        return 0;
    }

    ClassEvent = 0;

    if (Bin != 0)
    {
        *Bin = ClassBin;
    }

    return 1;
}
