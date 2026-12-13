#ifndef __USART_H
#define __USART_H

#include "stm32f10x.h"
#include "usart.h"
#include <string.h>
void USART1_Init(void);
void Serial_SendByte(uint8_t Byte);
void Serial_SendString(uint8_t* String);
uint8_t AT_SendCmd(char *cmd, uint32_t timeout);
uint8_t USART1_GetRxByte(uint8_t *Byte);
void USART1_ClearRxBuffer(void);

#endif