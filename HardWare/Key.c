#include "stm32f10x.h"                  // Device header
#include "Delay.h"  
void Key_Init(void)
{
	RCC_APB2PeriphClockCmd( RCC_APB2Periph_GPIOB,ENABLE);
	GPIO_InitTypeDef GPIO_InitStructure;
	GPIO_InitStructure.GPIO_Mode=GPIO_Mode_IPU;//上拉模式，确保按键在未被按下时保持高电平
	/* 【修改】原来这里还有 GPIO_Pin_11（Key2），
	 * 但 PB11 现在是 USART3_RX，用来接 ESP32-CAM，已经让出去了。
	 * 如果在这里再把它配成上拉输入，会把串口接收脚改掉，通信就断了。 */
	GPIO_InitStructure.GPIO_Pin=GPIO_Pin_1;
	GPIO_InitStructure.GPIO_Speed=GPIO_Speed_50MHz;
	
	
	GPIO_Init(GPIOB,&GPIO_InitStructure);
	
	
}
uint8_t Key_GetNum(void)
{
	uint8_t KeyNum=0;
	if(GPIO_ReadInputDataBit(GPIOB,GPIO_Pin_1)==0)
	{
		Delay_ms(200);
		while(GPIO_ReadInputDataBit(GPIOB,GPIO_Pin_1) == 0); /* 【修改】 */
		Delay_ms(200);
		KeyNum=1;
	}
	/* 【修改】Key2(PB11) 已经让给 USART3，这里不再检测 */
	return KeyNum;
}