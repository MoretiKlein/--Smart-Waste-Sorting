#ifndef __LED_H__
#define __LED_H__
/* 本工程已停用 LED：PA1/PA2 现在是 2、3 号舵机的 PWM 输出（TIM2_CH2/CH3）。
 * 调用 LED_Init() 会把这两个脚改成推挽输出，舵机失效，main.c 已不再调用。 */
void LED_Init(void);
void LED1_ON(void);
void LED1_OFF(void);
void LED2_ON(void);
void LED2_OFF(void);
void LED2_Turn(void);
void LED1_Turn(void);	
	
#endif