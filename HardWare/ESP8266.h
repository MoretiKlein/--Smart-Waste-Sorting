#ifndef __ESP8266_H__
#define __ESP8266_H__

#include "stm32f10x.h"

/*
 * ESP8266/AT 模块接口：接收数据、发 AT 指令、MQTT 发布、云端下行暂存与读取、
 * Wi-Fi + MQTT 启动、链路看护与分级自愈。
 * ESP_SendAT() 内部自动补 AT 结束符 "\r\n"，发送前先吃掉串口残留字节，
 * 避免上一条指令的迟到应答被当成这一条的成功返回。
 */

/* 模块 RST（NodeMCU 丝印也可能是 EN）接 PB0：开漏输出，空闲释放，复位时拉低 200ms；
 * 不接也能跑，只是救不回挂死的模块，别接 GPIO0 之类会让模块进不了正常启动的脚。 */
#define ESP_RST_GPIO_PORT     GPIOB
#define ESP_RST_GPIO_PIN      GPIO_Pin_0
#define ESP_RST_GPIO_CLK      RCC_APB2Periph_GPIOB

void ESP_Init(void);
uint8_t ESP_Start(void);

/* 返回本次从环形缓冲取走的字节数，给 ESP_Drain() 判断线路是否安静用 */
uint16_t ESP_ProcessIncoming(void);

uint8_t ESP_SendAT(char *Cmd, uint32_t Timeout_ms);
uint8_t ESP_MqttPublish(char *Topic, char *Payload);
uint8_t ESP_GetCloudLine(char *Line, uint16_t Size);

/* 链路看护（给主循环用） */
/* 1 = 链路可用，0 = 已经知道断了（URC 报告断线，或连续发布失败） */
uint8_t ESP_LinkOk(void);

/* 分级自愈：只重建 MQTT -> 重新连 Wi-Fi -> 硬复位模块。
 * 阻塞函数，正常 1~3 秒，最坏十几秒。返回 1 表示链路已恢复。 */
uint8_t ESP_Recover(void);

/* 只拉低 RST 硬复位模块（需要上面那根线），然后等它启动。 */
void ESP_HardReset(void);

#endif
