#ifndef __SERVO_H__
#define __SERVO_H__

#include "stm32f10x.h"

/*
 * 四路舵机（四个垃圾桶桶盖）驱动：TIM2_CH1~CH4 -> PA0~PA3，1~4 号桶依次对应。
 * 舵机信号：周期 20ms，脉宽 0.5ms~2.5ms 对应 0°~180°。
 * 不要调用 LED_Init()/LED1_ON()/LED2_ON()：它们会把 PA1/PA2 配成普通推挽输出，
 * 2、3 号舵机的 PWM 会失效。
 */

#define SERVO_COUNT     4u      /* 舵机路数 = 桶数 */

/* 多路一起动作时两路之间的间隔（毫秒）：错开动作把峰值电流降到约 1/4。
 * 电源足够（5V/5A 以上）可改小甚至为 0；仍掉电就加大到 500。 */
#define SERVO_STAGGER_MS   300u

/* 初始化 4 路 PWM，并把四个桶盖摆到关盖角度 */
void Servo_Init(void);

/* BinID 取 1~4，Angle 取 0~180（超范围自动截断） */
void Servo_SetAngle(uint8_t BinID, float Angle);

/* 桶盖开/关，角度取自 Servo.c 的标定表 */
void Servo_SetLidState(uint8_t BinID, uint8_t Open);
void Servo_OpenLid(uint8_t BinID);
void Servo_CloseLid(uint8_t BinID);
void Servo_CloseAll(void);

/* 单路调试接口 */
void Servo_SetAngle_1(float Angle);
void Servo_SetAngle_2(float Angle);
void Servo_SetAngle_3(float Angle);
void Servo_SetAngle_4(float Angle);

/* 取某一路最近一次下发的角度，BinID 非法时返回 0 */
float Servo_GetAngle(uint8_t BinID);

#endif
