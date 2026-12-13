#ifndef __SERVO_H__
#define __SERVO_H__

#include "stm32f10x.h"

/*
 * ============================================================
 * 四路舵机（四个垃圾桶桶盖）驱动
 * ============================================================
 * 硬件连接（TIM2 四个通道，PA0~PA3 独占）：
 *   1 号桶 -> PA0 -> TIM2_CH1
 *   2 号桶 -> PA1 -> TIM2_CH2
 *   3 号桶 -> PA2 -> TIM2_CH3
 *   4 号桶 -> PA3 -> TIM2_CH4
 *
 * 舵机信号：周期 20ms，脉宽 0.5ms~2.5ms 对应 0°~180°
 *
 * 【重要】PA1、PA2 原来是 LED1/LED2 的引脚，本工程已彻底不用 LED。
 *         千万不要再调用 LED_Init()/LED1_ON()/LED2_ON()，
 *         它们会把 PA1、PA2 重新配置成普通推挽输出，
 *         2、3 号舵机的 PWM 会立刻失效。
 * ============================================================
 */

#define SERVO_COUNT     4u      /* 舵机路数（桶的数量） */

/* 多个桶一起动作时，两路之间插入的间隔（毫秒）
 *
 * 【为什么需要】四个舵机同时启动，电流会叠加到 2~3A，把供电电压
 * 瞬间拉垮，表现为"四路一起动时整机断电又恢复"。错开动作能把
 * 峰值电流降到大约 1/4。
 *
 * 如果换了足够大的电源（5V/5A 以上）且线足够粗，可以改小甚至改成 0；
 * 如果还会掉电，就加大到 500。 */
#define SERVO_STAGGER_MS   300u

/* 初始化 4 路 PWM，并把四个桶盖都摆到"关盖"角度 */
void Servo_Init(void);

/* 通用接口：BinID 取 1~4，Angle 取 0~180（超范围自动截断） */
void Servo_SetAngle(uint8_t BinID, float Angle);

/* 桶盖开/关，角度取自 Servo.c 里的标定表 */
void Servo_SetLidState(uint8_t BinID, uint8_t Open);
void Servo_OpenLid(uint8_t BinID);
void Servo_CloseLid(uint8_t BinID);
void Servo_CloseAll(void);

/* 单路调试接口（和原来保持一致） */
void Servo_SetAngle_1(float Angle);
void Servo_SetAngle_2(float Angle);
void Servo_SetAngle_3(float Angle);
void Servo_SetAngle_4(float Angle);

/* 取某一路最近一次下发的角度，BinID 非法时返回 0 */
float Servo_GetAngle(uint8_t BinID);

#endif
