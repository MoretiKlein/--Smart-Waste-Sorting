#include "stm32f10x.h"
#include "ESP32CAM.h"

/* ============================================================
 * ESP32CAM.c —— 通过 USART3 和 ESP32-CAM 通信
 * ------------------------------------------------------------
 * 硬件：
 *   PB10 = USART3_TX  -> ESP32 GPIO13 (RX)
 *   PB11 = USART3_RX  <- ESP32 GPIO12 (TX)
 *   115200 8N1
 *
 * 设计思路和 USART.c 里的 ESP8266 通道一致：
 *   接收中断只负责往环形缓冲里塞字节，解析全部放到主循环，避免在
 *   中断里做字符串处理。
 * ============================================================ */

#define ESP32CAM_RX_BUF_SIZE    256
#define ESP32CAM_LINE_MAX       64
#define ESP32CAM_REPLY_MAX      40

/* ---------------- 接收环形缓冲 ---------------- */
static volatile uint8_t  RxBuf[ESP32CAM_RX_BUF_SIZE];
static volatile uint16_t RxWrite = 0;
static volatile uint16_t RxRead  = 0;

/* ---------------- 行组装 ---------------- */
static char    LineBuf[ESP32CAM_LINE_MAX];
static uint16_t LineLen = 0;

/* ---------------- 对外状态 ---------------- */
static uint8_t  Ready      = 0;
static uint8_t  Event      = 0;     /* 0=无 1=拍成功 2=拍失败 */
static uint8_t  UploadResult = 0;   /* 0=未上传 1=上传成功 2=上传失败 */
static uint8_t  FailCode     = 0;   /* 最近一次 FAIL,<码> 里的码 */
static uint32_t LastSize   = 0;
static char     LastReply[ESP32CAM_REPLY_MAX];

/* AI 分类结果（ESP32 回的 CLASS,<桶号>）。
 * 单独用一个事件标志，不跟 Event 共用 —— 因为一次拍照会回来
 * SHOT 和 CLASS 两条消息，共用一个变量的话后到的会把前一个冲掉。 */
static uint8_t  ClassEvent   = 0;   /* 0=没有新结果 1=有新结果 */
static uint8_t  ClassBin     = 0;   /* 1~4 桶号，0 = 没认出来 */

/* 距离上次收到回复过了多少轮主循环（每轮约 10ms），
 * 用来做心跳超时：ESP32 挂了就不能再显示 CAM:OK */
static uint16_t SinceReply = 0;

/* ============================================================
 * 初始化
 * ============================================================ */
/**
  * @brief  初始化 USART3（PB10 = TX，PB11 = RX），用于和 ESP32-CAM 通信。
  * 先把本模块所有静态状态清零（环形缓冲指针、行缓冲长度、事件标志、
  * 心跳计数等），再依次做四件事：
  *   1. 打开 GPIOB（APB2）和 USART3（APB1）的时钟；
  *   2. 配引脚 —— PB10 配成复用推挽（AF_PP），PB11 配成上拉输入（IPU）；
  *   3. 设 115200、8 数据位、1 停止位、无校验、无硬件流控，收发都打开；
  *   4. 开接收非空中断（RXNE），挂到 NVIC 并使能串口。
  * 【两个容易踩的点】
  *   · USART3 的时钟挂在 APB1 上（USART1 才是 APB2），开错总线就完全收不到；
  *   · PB11 原来是 Key2，Key.c 里已经让出来了，不能再被配成普通 IO。
  * 【中断优先级】USART3 用抢占 2 / 子 1，比 USART1（抢占 1 / 子 1）低一级，
  * 这样 ESP8266 的数据不会被 ESP32-CAM 的接收打断。
  * @param  无
  * @retval 无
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

    /* USART3 挂在 APB1 上（注意不是 APB2，USART1 才是 APB2） */
    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);
    RCC_APB1PeriphClockCmd(RCC_APB1Periph_USART3, ENABLE);

    /* PB10 = USART3_TX，复用推挽输出 */
    GPIO_InitStructure.GPIO_Pin   = GPIO_Pin_10;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_InitStructure.GPIO_Mode  = GPIO_Mode_AF_PP;
    GPIO_Init(GPIOB, &GPIO_InitStructure);

    /* PB11 = USART3_RX，下拉输入。
     * 注意：这个脚原来是 Key2，Key.c 里已经删掉了，不会再被改回普通IO。
     *
     * 【为什么是下拉而不是上拉】PB11 连的是 ESP32 的 GPIO12，而 GPIO12
     * （MTDI）是 ESP32 的启动 strapping 脚：上电瞬间如果被拉高，会选错
     * flash 电压，表现为偶发启动失败 / Brownout。原来这里配成上拉输入
     * （GPIO_Mode_IPU），等于在 CAM 启动的瞬间把它往上拽，和
     * 底板设计.md 里"GPIO12 必须下拉"的要求正好相反。
     * 改成下拉以后，STM32 这一侧不再和 strapping 抢电平；
     * 正常通信不受影响 —— ESP32 的 TX 是推挽输出，40k 的弱下拉拉不动它。
     * 【硬件上那颗 10kΩ 下拉到 GND 仍然建议保留】，内部下拉只有 ~40k，
     * 只算"弱"下拉，抗干扰不如外部 10k。 */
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

    /* USART1 用的是抢占 1 / 子 1，这里给低一级，别抢 ESP8266 的通道 */
    NVIC_InitStructure.NVIC_IRQChannel                   = USART3_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 2;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority        = 1;
    NVIC_InitStructure.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&NVIC_InitStructure);

    USART_Cmd(USART3, ENABLE);
}

/* ============================================================
 * USART3 接收中断：只负责收字节进环形缓冲
 * ============================================================ */
/**
  * @brief  USART3 接收中断：把 ESP32-CAM 发来的每个字节塞进环形缓冲区。
  * 中断里只做"搬一个字节"，不解析、不判断、不延时、不发数据，
  * 保证中断本身极短。拆行和协议解析交给主循环的 ESP32CAM_ProcessIncoming()。
  * 写指针追上读指针（= 缓冲区满）时静默丢弃这个新字节，
  * 绝不覆盖还没被取走的旧数据，代价是溢出时丢最新的。
  * 被 ESP32CAM_Init() 打开的 RXNE 中断自动调用，不需要手动调。
  * @param  无
  * @retval 无
  */
void USART3_IRQHandler(void)
{
    uint8_t  data;
    uint16_t next;

    if (USART_GetITStatus(USART3, USART_IT_RXNE) != RESET)
    {
        data = (uint8_t)USART_ReceiveData(USART3);

        next = (uint16_t)((RxWrite + 1u) % ESP32CAM_RX_BUF_SIZE);

        if (next != RxRead)             /* 满了就丢，不覆盖未读数据 */
        {
            RxBuf[RxWrite] = data;
            RxWrite = next;
        }
    }
}

/**
  * @brief  【内部】从接收环形缓冲区取出 1 个字节，供拆行函数使用。
  * 判断依据是读指针和写指针是否相等：相等说明没有新数据。
  * 读指针只在本函数里被改，写指针只在中断里被改，所以没有竞争。
  * 不对外公开，只在 ESP32CAM_ProcessIncoming() 里被调用。
  * @param  Byte：用来接收字节的变量地址
  * @retval 1：成功取到 1 个字节，已经写进 *Byte；
  * 0：缓冲区是空的
  */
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

/* ============================================================
 * 解析一条完整回复
 * ============================================================ */
/**
  * @brief  【内部】解析 ESP32-CAM 回来的一整行，更新对应的状态和事件。
  * 支持的 5 种消息（都由 f103_camera.ino 发出）：
  *   READY                    上电就绪，置 Ready = 1
  *   PONG                     回应 PING，置 Ready = 1
  *   SHOT,<字节数>[,OK|ERR]   拍照成功；第三段可选，表示上传结果
  *   FAIL,<错误码>            拍照失败；错误码 1/2/3 见 FailCode
  *   CLASS,<桶号>             AI 分类结果；1~4 是桶号，0 是没认出来
  * 【为什么 UploadResult 分三段】第三段是后来加的，旧版只读到第二个逗号，
  * 所以省掉 "OK"/"ERR" 仍然能正常工作，属于向后兼容的写法。
  * 【SHOT 和 CLASS 为什么要两个事件标志】一次拍照 ESP32 会先后回两条
  * 消息，如果共用一个事件变量，后到的会把先到的冲掉，主循环就只能
  * 拿到其中一个。
  * 收到任何一条完整回复都会把心跳计数清零（SinceReply = 0），
  * 这是 ESP32CAM_Tick() 判断"它还活着"的唯一依据。
  * 不认识的行（ERR,... 或乱码）只保存原文到 LastReply，不产生任何事件。
  * @param  Line：已按 '\n' 切好、并以 '\0' 结尾的一行文本
  * @retval 无
  */
static void ESP32CAM_HandleLine(char *Line)
{
    uint16_t i;
    uint32_t Value;

    /* 收到任何一条完整回复，就把心跳计时清零 */
    SinceReply = 0;

    /* 保存原文，方便调试查看 */
    for (i = 0; (i < (ESP32CAM_REPLY_MAX - 1u)) && (Line[i] != '\0'); i++)
    {
        LastReply[i] = Line[i];
    }
    LastReply[i] = '\0';

    /* ---------------- READY / PONG：探活 ---------------- */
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

    /* ---------------- SHOT,<字节数>[,OK|ERR]：拍照成功 ----------------
     * 第三段是可选的，表示图片有没有上传成功：
     *   SHOT,5849        -> 只拍了照（ESP32 端没开上传功能）
     *   SHOT,5849,OK     -> 拍照 + 上传云端都成功
     *   SHOT,5849,ERR    -> 拍到了但上传失败
     * 旧版本的解析只读到逗号为止，所以加这一段是向后兼容的。 */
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

    /* ---------------- FAIL,<错误码>：拍照失败 ---------------- */
    if ((Line[0] == 'F') && (Line[1] == 'A') && (Line[2] == 'I') &&
        (Line[3] == 'L'))
    {
        /* 把错误码也解出来：FAIL,1 = 摄像头没初始化成功
         *                 FAIL,2 = 取帧失败（内存/传感器）
         *                 FAIL,3 = 上电时初始化就失败了 */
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

    /* ---------------- CLASS,<桶号>：云端 AI 分类结果 ----------------
     *   1 = 可回收物  2 = 厨余垃圾  3 = 其他垃圾  4 = 有害垃圾
     *   0 = AI 没认出来（或服务不可用）
     * 这个结果由 main 用来开对应的桶盖。 */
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

    /* 其它（ERR,... / 乱码）只记录原文，不产生事件 */
}

/* ============================================================
 * 主循环里轮询：拆行
 * ============================================================ */
/**
  * @brief  主循环里轮询调用：把环形缓冲里的字节拼成行，交给解析函数。
  * 处理规则：
  *   '\r'          直接丢掉（协议用的是 \r\n，只认 '\n' 当行尾）；
  *   '\n'          一行结束，若这一行非空就调用 ESP32CAM_HandleLine() 解析；
  *   普通字节      追加进 LineBuf；
  *   超过 64 字节  整行丢弃并从头开始，防止缓冲区越界。
  * 必须每轮主循环调一次，否则串口数据搬不及时，环形缓冲会被撑满丢字节。
  * 本函数不产生任何事件，只更新状态；事件由 PopEvent / PopClassEvent 取。
  * @param  无
  * @retval 无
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

/* ============================================================
 * 发送
 * ============================================================ */
/**
  * @brief  【内部】向 USART3 发送 1 个字节，供上层拼命令用。
  * 先死等 TXE（发送数据寄存器空）标志置位，再写入数据寄存器。
  * 115200 波特率下 1 个字节约 87 微秒，属于阻塞操作；
  * 本模块发出的命令都很短（最长的也就 "SHOOT" 5 个字符），可以接受。
  * @param  Byte：要发送的字节
  * @retval 无
  */
static void ESP32CAM_SendByte(uint8_t Byte)
{
    while (USART_GetFlagStatus(USART3, USART_FLAG_TXE) == RESET)
    {
        /* 等发送寄存器空 */
    }
    USART_SendData(USART3, Byte);
}

/**
  * @brief  向 ESP32-CAM 发送一条命令，函数内部自动补 "\r\n"。
  * ESP32 端按行解析（收到 '\n' 才开始处理），所以结尾必须带 CRLF，
  * 这里统一补上，调用者不用自己加。
  * 只是把命令"发出去"，不代表命令执行成功 —— 结果要靠
  * ESP32CAM_PopEvent() / ESP32CAM_PopClassEvent() 另外去取。
  * @param  Cmd：命令正文，例如 "SHOOT"、"PING"、"SCAN"、"WIFI"；
  * 传 0（空指针）会直接返回失败
  * @retval 1：命令已完整发出（不代表 ESP32 已经执行）；
  * 0：Cmd 是空指针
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
  * @brief  让 ESP32-CAM 拍一张照（发 "SHOOT"）。
  * 只负责把命令发出去。真正拍完的结果是异步回来的：
  * 成功走 ESP32CAM_PopEvent() 返回 1（可用 GetLastSize/GetUploadResult 取细节），
  * 失败走 ESP32CAM_PopEvent() 返回 2（用 GetFailCode 取错误码）。
  * 之后 ESP32 还会再回一条 CLASS,<桶号>，那是 AI 分类结果，
  * 走的是另一条独立的事件线 ESP32CAM_PopClassEvent()。
  * @param  无
  * @retval 1：命令已发出；0：发送失败（Cmd 为空）
  */
uint8_t ESP32CAM_Shoot(void)
{
    return ESP32CAM_SendCmd("SHOOT");
}

/**
  * @brief  给 ESP32-CAM 发心跳探测（发 "PING"）。
  * ESP32 收到会回 "PONG"，主循环收到后置 Ready = 1 并把心跳计时清零。
  * 主程序每 5 秒调一次，用来判断 ESP32-CAM 还在不在线。
  * @param  无
  * @retval 1：命令已发出；0：发送失败（Cmd 为空）
  */
uint8_t ESP32CAM_Ping(void)
{
    return ESP32CAM_SendCmd("PING");
}

/* ============================================================
 * 状态查询
 * ============================================================ */
/**
  * @brief  查询 ESP32-CAM 当前是否在线。
  * 只要收到过任意一条完整回复（READY / PONG / SHOT / CLASS）就是 1；
  * 但连续 ESP32CAM_ALIVE_TIMEOUT 轮主循环没收到任何回复后，
  * ESP32CAM_Tick() 会把它清回 0，所以这个值会随实际情况变化，
  * 不是"粘性"的 —— OLED 上的 CAM:OK / CAM:-- 就来自这里。
  * @param  无
  * @retval 1：在线（最近收到过回复）；0：离线或还没收到过回复
  */
uint8_t ESP32CAM_IsReady(void)
{
    return Ready;
}

/**
  * @brief  心跳超时检测：主循环每轮调用一次（约 10ms 一次）。
  * 每次调用让 SinceReply 加 1；一旦累计到 ESP32CAM_ALIVE_TIMEOUT
  * （3000 轮 ≈ 30 秒）还没收到任何回复，就把 Ready 清 0，
  * OLED 上的 CAM:OK 会自动变成 CAM:--。
  * 【为什么要有这一步】原来的 Ready 是"粘性"的 —— 收到过一次 READY
  * 就永远是 1，哪怕 ESP32 已经断电或死机，OLED 还显示 CAM:OK，会误导排查。
  * 【为什么是 30 秒】必须大于 ESP32 端 AI 请求的超时时间（20 秒），
  * 否则 ESP32 正在等 AI 返回、腾不出手回 PONG 的时候会被误判掉线。
  * SinceReply 加到 65535 就停住，防止溢出回绕导致误判。
  * @param  无
  * @retval 无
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

/**
  * @brief  取最近一张照片的字节数（JPEG 大小）。
  * 数据来自 ESP32 回的 "SHOT,<字节数>"，没拍过照或者还没收到回复时是 0。
  * @param  无
  * @retval 最近一张照片的字节数，0 表示还没拍过
  */
uint32_t ESP32CAM_GetLastSize(void)
{
    return LastSize;
}

/**
  * @brief  取最近一次拍照时，图片上传到电脑/云端的执行结果。
  * 数据来自 "SHOT,<字节数>,OK" 或 "SHOT,<字节数>,ERR" 的第三段；
  * 如果 ESP32 只回了两段（没开上传功能），这里保持 0。
  * @param  无
  * @retval 0：未上传（ESP32 端上传功能没开）；
  * 1：上传成功；2：上传失败
  */
uint8_t ESP32CAM_GetUploadResult(void)
{
    return UploadResult;
}

/**
  * @brief  取最近一次拍照失败的错误码，用来定位是摄像头哪一环坏了。
  * 数据来自 ESP32 回的 "FAIL,<错误码>"。
  * @param  无
  * @retval 0：没有错误码信息（或最近一次是成功的）；
  * 1：摄像头没初始化成功；
  * 2：取帧失败（内存不足 / 传感器异常）；
  * 3：上电时摄像头初始化就失败了
  */
uint8_t ESP32CAM_GetFailCode(void)
{
    return FailCode;
}

/**
  * @brief  取最近一条完整回复的原文（调试用）。
  * 每收到一行都会覆盖更新，最长保存 39 个字符（ESP32CAM_REPLY_MAX - 1），
  * 超出的部分直接截断。用它可以一眼看到 ESP32 到底回了什么，
  * 比只看 Parse 后的标志位更容易发现问题。
  * @param  无
  * @retval 指向模块内部静态缓冲区的指针，内容以 '\0' 结尾；
  * 调用者不要修改它，也不要保存这个指针长期使用
  */
char *ESP32CAM_GetLastReply(void)
{
    return LastReply;
}

/**
  * @brief  取一次拍照事件，取完自动清零（读完就没了）。
  * 这是"拍照结果"那条事件线，和 AI 分类的 ESP32CAM_PopClassEvent()
  * 是两条独立的事件线，因为一次拍照会先后回来两条消息。
  * @param  无
  * @retval 0：没有新事件；
  * 1：拍照成功（配套用 ESP32CAM_GetLastSize() 取大小、
  * ESP32CAM_GetUploadResult() 取上传结果）；
  * 2：拍照失败（配套用 ESP32CAM_GetFailCode() 取错误码）
  */
uint8_t ESP32CAM_PopEvent(void)
{
    uint8_t Temp = Event;

    Event = 0;
    return Temp;
}

/**
  * @brief  取一次 AI 分类事件，取完自动清零（读完就没了）。
  * 数据来自 ESP32 回的 "CLASS,<桶号>"，那个桶号是 ESP32 把 AI 服务返回的
  * 中文结果做关键字匹配后换算出来的。
  * 和 ESP32CAM_PopEvent() 是两条独立的事件线 —— 一次拍照会先回 SHOT
  * 再回 CLASS，如果共用一个事件变量，后到的会把先到的冲掉。
  * @param  Bin：用来接收桶号的变量地址，只有返回 1 时才被写入；
  * 传 0（空指针）也安全，此时只消费事件、不输出桶号
  * @retval 1：有新结果，桶号已经写进 *Bin（1~4，0 表示 AI 没认出来）；
  * 0：没有新结果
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
