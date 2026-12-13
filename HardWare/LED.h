#ifndef __LED_H__
#define __LED_H__
/*
 * 【本工程已停用 LED】
 * 原来 LED1=PA1、LED2=PA2，但 PA1/PA2 现在是 2、3 号舵机的 PWM 输出
 * （TIM2_CH2 / TIM2_CH3）。一旦调用 LED_Init()，PA1/PA2 会被重新配置成
 * 普通推挽输出，2、3 号垃圾桶的舵机立刻失效。
 * 所以 main.c 已经删掉了所有 LED 调用，这里的函数仅作保留，
 * 除非把 LED 改接到别的空闲引脚，否则不要再调用。
 */
void LED_Init(void);
void LED1_ON(void);
void LED1_OFF(void);
void LED2_ON(void);
void LED2_OFF(void);
void LED2_Turn(void);
void LED1_Turn(void);	
	
#endif