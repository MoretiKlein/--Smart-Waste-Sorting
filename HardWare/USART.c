#include "USART.h"
/*

 * USART1:  接 ESP8266（AT 固件）
 *
 *   PA9  = USART1_TX  --->  ESP8266 的 RX
 *   PA10 = USART1_RX  <---  ESP8266 的 TX
 *   GND                <--> ESP8266 的 GND   （必须共地，否则收不到）
 *
 * 【接线重点】串口是【交叉】接的：STM32 的 TX 接模块的 RX，
 * STM32 的 RX 接模块的 TX。上面 PA9/PA10 后面写的是它们在 STM32
 * 上的功能名，不是"要接到模块同名的脚"。TX 接 TX 一定不通。
 *
 * 115200 8N1
 *
 * 【修改】
 * 1. 修正 PA10 RX 没有 GPIO_Init() 的问题。
 * 2. 增加 RXNE 中断 + 环形缓冲区，供 ESP8266 异步 MQTT 消息使用。
 * 3. 保留原有发送函数和 AT_SendCmd()。
 */

#define USART1_RX_BUF_SIZE 1024

static volatile uint8_t USART1_RxBuf[USART1_RX_BUF_SIZE];
static volatile uint16_t USART1_RxWrite = 0;
static volatile uint16_t USART1_RxRead = 0;

/**
  * @brief  初始化 USART1（PA9 = TX，PA10 = RX），用于和 ESP8266 通信。
  * 依次做四件事：
  *   1. 打开 USART1 和 GPIOA 的时钟（都在 APB2 上）；
  *   2. 配引脚 —— PA10 配成上拉输入（IPU，收模块的 TX），
  *      PA9 配成复用推挽（AF_PP，由外设自己驱动）；
  *   3. 设 115200、8 数据位、1 停止位、无校验、无硬件流控，收发都打开；
  *   4. 开接收非空中断（RXNE），挂到 NVIC 并使能串口。
  * 只开接收中断，发送用的是查询方式（Serial_SendByte 里等 TXE），
  * 所以发数据会阻塞，收数据不会。
  * 本函数不会清空环形缓冲区，需要清空请另外调用 USART1_ClearRxBuffer()。
  * @param  无
  * @retval 无
  */
void USART1_Init(void)
{   RCC_APB2PeriphClockCmd(RCC_APB2Periph_USART1 |
                           RCC_APB2Periph_GPIOA, ENABLE);

    /* PA10 = RX */
    GPIO_InitTypeDef GPIO_InitStructure;
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_10;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOA, &GPIO_InitStructure);                 /* 【修改】 */

    /* PA9 = TX */
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_9;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_AF_PP;
    GPIO_Init(GPIOA, &GPIO_InitStructure);

    USART_InitTypeDef USART_InitStructure;
    USART_InitStructure.USART_BaudRate = 115200;
    USART_InitStructure.USART_HardwareFlowControl =
        USART_HardwareFlowControl_None;
    USART_InitStructure.USART_Mode =
        USART_Mode_Tx | USART_Mode_Rx;
    USART_InitStructure.USART_Parity = USART_Parity_No;
    USART_InitStructure.USART_StopBits = USART_StopBits_1;
    USART_InitStructure.USART_WordLength = USART_WordLength_8b;

    USART_Init(USART1, &USART_InitStructure);

    USART_ITConfig(USART1, USART_IT_RXNE, ENABLE);

    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_2);

    NVIC_InitTypeDef NVIC_InitStructure;
    NVIC_InitStructure.NVIC_IRQChannel = USART1_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 1;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority = 1;
    NVIC_InitStructure.NVIC_IRQChannelCmd = ENABLE;
    NVIC_Init(&NVIC_InitStructure);

    USART_Cmd(USART1, ENABLE);
}

/**
  * @brief  【修改】USART1 接收中断：把收到的每个字节塞进环形缓冲区。
  * 中断里只做"搬一个字节"这一件事，不解析、不判断、不延时、不发数据，
  * 保证中断本身极短。真正的协议解析交给主循环里的 ESP_ProcessIncoming()。
  * 写指针追上读指针（= 缓冲区满）时会静默丢弃这个新字节，
  * 这样绝不会覆盖还没被取走的旧数据，代价是溢出时丢最新的。
  * 被 USART1_Init() 里打开的 RXNE 中断自动调用，不需要手动调。
  * @param  无
  * @retval 无
  */
void USART1_IRQHandler(void)
{
    uint8_t data;
    uint16_t next_write;

    if (USART_GetITStatus(USART1, USART_IT_RXNE) != RESET)
    {
        data = (uint8_t)USART_ReceiveData(USART1);

        next_write = (uint16_t)((USART1_RxWrite + 1) %
                                USART1_RX_BUF_SIZE);

        if (next_write != USART1_RxRead)
        {
            USART1_RxBuf[USART1_RxWrite] = data;
            USART1_RxWrite = next_write;
        }
    }
}

/**
  * @brief  【新增】从接收环形缓冲区取出 1 个字节。
  * 典型用法是 while (USART1_GetRxByte(&Data)) { ... }，
  * 一次把缓冲区里攒下的数据全部榨干。
  * 判断依据是读指针和写指针是否相等：相等就说明没有新数据。
  * 取到数据后读指针后移一位，到末尾就绕回 0（循环利用这 1KB）。
  * 读指针只在这里被改，写指针只在中断里被改，所以不存在竞争。
  * @param  Byte：用来接收字节的变量地址；传 0（空指针）会直接返回失败
  * @retval 1：成功取到 1 个字节，已经写进 *Byte；
  * 0：缓冲区是空的，或者传入的是空指针
  */
uint8_t USART1_GetRxByte(uint8_t *Byte)
{
    if (Byte == 0)
    {
        return 0;
    }

    if (USART1_RxRead == USART1_RxWrite)
    {
        return 0;
    }

    *Byte = USART1_RxBuf[USART1_RxRead];

    USART1_RxRead = (uint16_t)((USART1_RxRead + 1) %
                               USART1_RX_BUF_SIZE);

    return 1;
}

/**
  * @brief  【新增】清空接收缓冲区。
  * 做法是把读指针直接追到写指针的位置，让缓冲区立刻"看起来是空的"，
  * 并不真的去擦那 1KB 的数据（没必要，反正马上会被新数据覆盖）。
  * 和中断不冲突：写指针是 16 位变量，一次写入是原子的。
  * 典型用途：
  *   1. 上电初始化时丢掉 ESP8266 的启动日志；
  *   2. 某条 AT 指令超时失败后，把残留的脏数据倒掉再重试。
  * @param  无
  * @retval 无
  */
void USART1_ClearRxBuffer(void)
{
    USART1_RxRead = USART1_RxWrite;
}

/**
  * @brief  原有：向 USART1 发送 1 个字节。
  * 先死等 TXE（发送数据寄存器空）标志置位，再把字节写进数据寄存器。
  * 115200 波特率下 1 个字节约 87 微秒，所以这是阻塞操作；
  * 连续发长字符串时会占着 CPU，但本项目的 AT 指令长度完全可以接受。
  * 只负责发，不负责加结束符。
  * @param  Byte：要发送的字节
  * @retval 无
  */
void Serial_SendByte(uint8_t Byte)
{
    while (USART_GetFlagStatus(USART1, USART_FLAG_TXE) == RESET);
    USART_SendData(USART1, Byte);
}

/**
  * @brief  原有：向 USART1 发送一个以 '\0' 结尾的字符串。
  * 内部逐字节调用 Serial_SendByte()，遇到 '\0' 就停止，
  * 所以字符串本身的 '\0' 不会被发出去。
  * 注意它【不会】自动补 "\r\n" —— AT 指令的结束符由 ESP_SendAT() 负责补，
  * 直接拿它发 AT 指令的话，模块会因为收不到结束符而不理你。
  * @param  String：要发送的字符串，必须以 '\0' 结尾
  * @retval 无
  */
void Serial_SendString(uint8_t* String)
{
    uint16_t i = 0;

    while (String[i])
    {
        Serial_SendByte(String[i]);
        i++;
    }
}

/**
  * @brief  原有：发送一条 AT 指令并阻塞等待应答（旧接口，主程序已不再使用）。
  * 流程：先用 Serial_SendString() 发正文，再补一个 "\r\n"；
  * 然后把收到的字节不断攒进本地数组 res_buf，边攒边匹配：
  * 出现 "OK" 判成功，出现 "ERROR" 或 "FAIL" 判失败。
  * 【和 ESP_SendAT() 的区别】
  *   · 接收方式：本函数自己从环形缓冲里往外掏，掏完的数据就没了，
  *     因此不能和主循环里的 ESP_ProcessIncoming() 共用同一份数据；
  *   · 超时含义：收不到数据才累加 t，收到数据就把 t 清零重来，
  *     所以 t 实际上是"空转次数"，并不是精确的毫秒数，不要拿它当时间用；
  *   · 功能：不认识 +MQTTSUBRECV 这类异步下发，只能判断 OK/ERROR。
  * 保留它只是为了不影响旧的调用，新代码请一律使用 ESP_SendAT()。
  * @param  cmd：AT 指令正文，不需要自己加 CRLF
  * @param  timeout：空转次数上限（不是毫秒），数越大等得越久
  * @retval 1：收到 "OK"；
  * 0：收到 "ERROR" / "FAIL"，或者空转次数用完（超时）
  */
uint8_t AT_SendCmd(char *cmd, uint32_t timeout)
{
    char res_buf[256] = {0};
    uint16_t i = 0;
    uint32_t t = 0;

    Serial_SendString((uint8_t *)cmd);
    Serial_SendString((uint8_t *)"\r\n");

    while (t < timeout)
    {
        if (USART1_GetRxByte((uint8_t *)&res_buf[i]))
        {
            i++;

            if (i >= sizeof(res_buf) - 1)
            {
                i = sizeof(res_buf) - 1;
            }

            res_buf[i] = '\0';

            if (strstr(res_buf, "OK") != 0)
            {
                return 1;
            }

            if ((strstr(res_buf, "ERROR") != 0) ||
                (strstr(res_buf, "FAIL") != 0))
            {
                return 0;
            }

            t = 0;
        }
        else
        {
            t++;
        }
    }

    return 0;
}
