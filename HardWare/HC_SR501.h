#ifndef __HC_SR501_H__
#define __HC_SR501_H__
#include "stm32f10x.h"

/* HC-SR501 人体红外感应模块。
 *   VCC -> 5V（逻辑 5V 母线，不要接舵机那条线）
 *   OUT -> PA8（FT 脚，不与 TIM2 舵机的 PA0~PA3 冲突）
 *   GND -> GND，必须共地
 * 主循环会被 AT 指令阻塞数秒，所以触发走 EXTI 中断而不是轮询。
 * 电位器：Tx 输出延时调到 10~20 秒；Sx 灵敏度调到覆盖桶前 0.5~1.5 米。 */

#define HC_SR501_GPIO_CLK       RCC_APB2Periph_GPIOA
#define HC_SR501_GPIO_PORT      GPIOA
#define HC_SR501_GPIO_PIN       GPIO_Pin_8

/* 上电屏蔽期（毫秒）：模块上电后 30~60 秒内输出乱跳，此期间忽略触发。
 * 计时从进入主循环开始，主循环前还要连 WiFi/MQTT；模块实测更久可改 60000u。 */
#define HC_SR501_WARMUP_MS      30000u

/* 连续读到高电平多少次才算"当前有人"（10ms 一轮，5 次 = 50ms）。
 * 只影响 OLED 显示，触发事件走中断，不受此影响。 */
#define HC_SR501_CONFIRM_COUNT  5u

/* 冷却时间（毫秒）：一次触发后这段时间内不再产生新事件。
 * 防连拍由 main.c 的拍照门负责，这里只防模块重复脉冲，取略大于 2.5 秒。 */
#define HC_SR501_COOLDOWN_MS    3000u

/* 初始化：PA8 下拉输入 + EXTI8 上升沿中断 + NVIC。
 * 必须在 USART1_Init() 之后调用，中断优先级分组在那里设置。 */
void HC_SR501_Init(void);

/* 读一次原始电平，不消抖：1 = 有人，0 = 无人 */
uint16_t HC_SR501_GetData(void);

/* 主循环每轮调一次，Tick 是 main.c 的软件毫秒计时。 */
void HC_SR501_Tick(uint32_t Tick);

/* 消抖后的状态：1 = 有人，0 = 无人（OLED 显示用） */
uint8_t HC_SR501_IsPresent(void);

/* 取一次"有人刚出现"事件并清零：1 = 有新触发，0 = 没有。
 * 触发不等于开盖，拿到事件后还要走 拍照 -> AI 识别 -> 开对应桶盖。 */
uint8_t HC_SR501_PopTrigger(void);

/* 1 = 还在上电屏蔽期（OLED 显示 WARM） */
uint8_t HC_SR501_IsWarmingUp(void);

#endif
