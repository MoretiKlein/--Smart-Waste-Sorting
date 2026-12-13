#include "USART.h"
/*
 * USART1 接 ESP8266（AT 固件），115200 8N1。
 *   PA9  = USART1_TX ---> ESP8266 的 RX
 *   PA10 = USART1_RX <--- ESP8266 的 TX
 *   GND 必须共地，否则收不到。
 * 串口交叉接：STM32 的 TX 接模块的 RX。接收用 RXNE 中断 + 1KB 环形缓冲，
 * 发送是查询方式（等 TXE），会阻塞。
 */

#define USART1_RX_BUF_SIZE 1024

static volatile uint8_t USART1_RxBuf[USART1_RX_BUF_SIZE];
static volatile uint16_t USART1_RxWrite = 0;
static volatile uint16_t USART1_RxRead = 0;

/**
  * @brief  初始化 USART1：PA10 上拉输入 RX，PA9 复用推挽 TX，115200 8N1，开 RXNE 中断。
  *         中断优先级分组 NVIC_PriorityGroup_2 在这里设置。
  */
void USART1_Init(void)
{   RCC_APB2PeriphClockCmd(RCC_APB2Periph_USART1 |
                           RCC_APB2Periph_GPIOA, ENABLE);

    /* PA10 = RX */
    GPIO_InitTypeDef GPIO_InitStructure;
    GPIO_InitStructure.GPIO_Pin = GPIO_Pin_10;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IPU;
    GPIO_Init(GPIOA, &GPIO_InitStructure);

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
  * @brief  接收中断：每个字节塞进环形缓冲区，解析交给主循环 ESP_ProcessIncoming()。
  *         缓冲区满时丢弃新字节，不覆盖旧数据。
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
  * @brief  从环形缓冲区取 1 个字节：取到返回 1，缓冲区空或空指针返回 0。
  *         读指针追上写指针即无数据；写指针只在中断里改，无竞争。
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
  * @brief  清空接收缓冲区：读指针追平写指针。
  *         用于丢掉上电日志，或 AT 指令超时后倒掉残留数据。
  */
void USART1_ClearRxBuffer(void)
{
    USART1_RxRead = USART1_RxWrite;
}

/**
  * @brief  发送 1 个字节：死等 TXE，阻塞操作（115200 下约 87 微秒/字节）。
  */
void Serial_SendByte(uint8_t Byte)
{
    while (USART_GetFlagStatus(USART1, USART_FLAG_TXE) == RESET);
    USART_SendData(USART1, Byte);
}

/**
  * @brief  发送以 '\0' 结尾的字符串，不自动补 "\r\n"（AT 结束符由 ESP_SendAT() 补）。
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
  * @brief  发送一条 AT 指令并阻塞等待应答（旧接口，新代码用 ESP_SendAT()）。
  *         会取走环形缓冲区数据，不能与 ESP_ProcessIncoming() 共用。
  *         timeout 是空转次数而不是毫秒；1 = 收到 OK，0 = ERROR/FAIL/超时。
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
