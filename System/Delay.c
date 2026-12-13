#include "stm32f10x.h"

/**
  * @brief  微秒级延时，用 SysTick 递减计数实现（xus 上限 233015）
  */
void Delay_us(uint32_t xus)
{
	SysTick->LOAD = 72 * xus;				//72MHz 下 1us 计 72 个数
	SysTick->VAL = 0x00;
	SysTick->CTRL = 0x00000005;
	while(!(SysTick->CTRL & 0x00010000));	//等计数归零
	SysTick->CTRL = 0x00000004;
}

/** @brief  毫秒级延时 */
void Delay_ms(uint32_t xms)
{
	while(xms--)
	{
		Delay_us(1000);
	}
}
 
/** @brief  秒级延时 */
void Delay_s(uint32_t xs)
{
	while(xs--)
	{
		Delay_ms(1000);
	}
} 
