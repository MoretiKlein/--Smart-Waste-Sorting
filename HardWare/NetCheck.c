#include "stm32f10x.h"
#include "ESP8266.h"
#include "OLED.h"
#include "Delay.h"
#include "App_Config.h"
#include <string.h>
#include <stdio.h>

/* NetCheck.c —— ESP8266 分步自检，在 ESP_Start() 失败后调用 */

/**
  * @brief  对 ESP8266 做一次分步自检，把"卡在哪一步"显示在 OLED 上。
  * 顺序：AT -> CWMODE=1 -> CWJAP（账号来自 App_Config.h）-> MQTTUSERCFG?。
  * 阻塞执行：正常 1~3 秒，全部跑完最长约 35 秒（CWJAP 超时占 20 秒）。
  */
void NetCheck_Run(void)
{
    /* AT 指令拼装缓冲，放 .bss 不占栈 */	
    static char Cmd[128];
    uint8_t ok;

    /* 1. 最基本的 AT 应答 */
    OLED_Clear();
    OLED_ShowString(1, 1, "ESP8266 self-test");

    ok = ESP_SendAT("AT", 1500);
    OLED_ShowString(2, 1, ok ? "1.AT        OK" : "1.AT      FAIL");

    if (!ok)
    {
        /* AT 不通则后面无意义，直接给排查方向 */
        OLED_ShowString(3, 1, "check power");
        OLED_ShowString(4, 1, "TX-RX / firmware");
        Delay_ms(6000);
        return;
    }

    /* 2. 设成 Station 模式 */
    ok = ESP_SendAT("AT+CWMODE=1", 2000);
    OLED_ShowString(3, 1, ok ? "2.CWMODE    OK" : "2.CWMODE  FAIL");

    /* 3. 连 WiFi，账号密码来自 App_Config.h */
    memset(Cmd, 0, sizeof(Cmd));
    sprintf(Cmd, "AT+CWJAP=\"%s\",\"%s\"", WIFI_SSID, WIFI_PASSWORD);

    ok = ESP_SendAT(Cmd, 20000);
    OLED_ShowString(4, 1, ok ? "3.WiFi      OK" : "3.WiFi    FAIL");

    Delay_ms(4000);

    /* 4. 查 MQTT 指令集：AT+MQTTUSERCFG? 只查不写，有回 OK 说明固件是 ESP-AT 2.x */
    OLED_Clear();
    OLED_ShowString(1, 1, "ESP8266 self-test");
    ok = ESP_SendAT("AT+MQTTUSERCFG?", 3000);
    OLED_ShowString(2, 1, ok ? "4.MQTT cmd  OK" : "4.MQTT cmd FAIL");

    if (!ok)
    {
        OLED_ShowString(3, 1, "need ESP-AT 2.x");
        OLED_ShowString(4, 1, "reflash module");
    }
    else
    {
        OLED_ShowString(3, 1, "esp8266 all OK");
        OLED_ShowString(4, 1, "check ID / key");
    }

    Delay_ms(6000);
}
