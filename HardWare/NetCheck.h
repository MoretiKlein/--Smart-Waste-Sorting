#ifndef __NETCHECK_H__
#define __NETCHECK_H__

#include "stm32f10x.h"

/*
 * ESP8266 分步自检：ESP_Start() 失败后调用，正常联网时不执行。
 * 顺序 AT -> CWMODE -> WiFi -> MQTT cmd，每步 OK/FAIL 显示在 OLED 上。
 */
void NetCheck_Run(void);

#endif
