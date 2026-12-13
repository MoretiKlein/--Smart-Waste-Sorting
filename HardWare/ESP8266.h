#ifndef __ESP8266_H__
#define __ESP8266_H__

#include "stm32f10x.h"

/*
 * ESP8266/AT 模块接口：
 *   1. 接收 ESP8266 数据
 *   2. 发送 AT 指令
 *   3. MQTT 发布
 *   4. MQTT 下行数据暂存与读取
 *   5. Wi-Fi + MQTT 启动
 *   6. 【新增】链路看护与自愈（掉线检测 + 分级恢复 + 硬复位兜底）
 *
 * 注意：
 *   ESP_SendAT() 内部会自动补充 AT 指令结束符 "\r\n"，
 *   并在发送前先把串口里残留的字节吃掉，避免上一条指令的
 *   迟到应答被当成这一条的成功返回。
 */

/* ------------------------------------------------------------
 * 【硬件复位引脚】
 *
 * 把模块的 RST（NodeMCU 丝印也可能是 EN）接到 STM32 的 PB0：
 *
 *     NodeMCU 的 RST  ──────  STM32 的 PB0
 *
 * 多一根杜邦线即可，共地已经有了（UART 那根 GND）。
 * 开漏输出：空闲释放（靠模块内部上拉保持高），要复位时拉低 200ms，
 * 效果等于用手按一下模块上的复位键。
 *
 * 不接这根线程序也能跑，只是"模块彻底挂死"那一档救不回来；
 * 接错脚（比如接到 GPIO0）会让模块进不了正常启动，所以只接 RST。
 * 如果以后 PB0 被别的外设占用，改下面三行即可。
 * ------------------------------------------------------------ */
#define ESP_RST_GPIO_PORT     GPIOB
#define ESP_RST_GPIO_PIN      GPIO_Pin_0
#define ESP_RST_GPIO_CLK      RCC_APB2Periph_GPIOB

void ESP_Init(void);
uint8_t ESP_Start(void);

/* 【改动】返回值改成"这次从环形缓冲里取走了多少字节"。
 * 调用者当成语句用、忽略返回值完全没问题（原来的写法照旧有效），
 * 只是为了 ESP_Drain() 能判断线路有没有安静下来。 */
uint16_t ESP_ProcessIncoming(void);

uint8_t ESP_SendAT(char *Cmd, uint32_t Timeout_ms);
uint8_t ESP_MqttPublish(char *Topic, char *Payload);
uint8_t ESP_GetCloudLine(char *Line, uint16_t Size);

/* ------------------------------------------------------------
 * 链路看护（给主循环用）
 * ------------------------------------------------------------ */
/* 1 = 链路可用，0 = 已经知道断了（URC 报告断线，或连续发布失败） */
uint8_t ESP_LinkOk(void);

/* 分级自愈：按"只重建 MQTT -> 重新连 Wi-Fi -> 硬复位模块"逐级升级。
 * 阻塞函数，正常 1~3 秒，最坏十几秒。返回 1 表示链路已恢复。 */
uint8_t ESP_Recover(void);

/* 只拉低 RST 把模块硬复位（需要上面那根线），然后等它启动。
 * 也开放出来，方便以后做"长按按键复位模块"之类的功能。 */
void ESP_HardReset(void);

#endif
