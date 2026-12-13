#include "stm32f10x.h"
#include "ESP8266.h"
#include "OLED.h"
#include "Delay.h"
#include "App_Config.h"
#include <string.h>
#include <stdio.h>

/* ============================================================
 * NetCheck.c —— ESP8266 分步自检
 * ------------------------------------------------------------
 * 调用时机：ESP_Start() 返回 0（连不上云端）之后。
 * 每一步的结论都留在 OLED 上几秒，方便肉眼记录。
 *
 * 【为什么用 ESP_SendAT 而不是自己写 AT】
 *   ESP_SendAT() 是 ESP8266.c 已经公开的接口，内部会自动补 \r\n、
 *   等 OK/ERROR、超时返回 0，直接拿来分步测最省事。
 * ============================================================ */

/**
  * @brief  对 ESP8266 做一次分步自检，把"卡在哪一步"直接显示在 OLED 上。
  * 一共 4 步，每步的结论都停在屏幕上几秒，方便拍照或抄下来：
  *   1. AT               最基本的应答，测 STM32 和模块的串口通不通；
  *   2. AT+CWMODE=1      设成 Station 模式（作为 Wi-Fi 客户端）；
  *   3. AT+CWJAP         连 WiFi，账号密码来自 App_Config.h；
  *   4. AT+MQTTUSERCFG?  查 MQTT 指令集在不在，用来判断固件版本。
  * 【第 1 步失败就直接返回】连 AT 都不回，后面三步没有任何意义，
  * 所以只在屏幕上给出排查方向（供电 / TX-RX 接线 / 固件）就结束。
  * 【第 4 步为什么用带问号的查询形式】AT+MQTTUSERCFG? 是"只查不写"：
  * 命令存在就回 OK，不存在就回 ERROR。既能判断模块是不是 ESP-AT 2.x
  * （只有 2.x 才有 MQTT 指令），又不会改掉模块里已有的配置。
  * 【和 ESP_Start() 的关系】ESP_Start() 跑的是完整开机流程，任何一步
  * 失败都会立即返回 0，但不告诉你卡在哪；本函数是它的"诊断版"，
  * 由 main 在 ESP_Start() 失败后调用，跑完自己返回，main 随后重试联网。
  * 本函数是阻塞的：正常情况约 1~3 秒，第 1 步就 FAIL 时约 7.5 秒，
  * 全部跑完（含两次停顿）最长可达 35 秒左右（第 3 步 CWJAP 超时就占 20 秒）。
  * @param  无
  * @retval 无（结论全部通过 OLED 显示，不通过返回值传递）
  */
void NetCheck_Run(void)
{
    /* 这个数组只在这个函数里用，而且只在小内存里做 AT 指令拼装，
     * 放 static 进 .bss，不占那 1KB 的栈 */	
    static char Cmd[128];
    uint8_t ok;

    /* ---------------- 第 1 步：最基本的 AT 应答 ---------------- */
    OLED_Clear();
    OLED_ShowString(1, 1, "ESP8266 self-test");

    ok = ESP_SendAT("AT", 1500);
    OLED_ShowString(2, 1, ok ? "1.AT        OK" : "1.AT      FAIL");

    if (!ok)
    {
        /* 连 AT 都不回，后面的测试没有意义，直接给排查方向 */
        OLED_ShowString(3, 1, "check power");
        OLED_ShowString(4, 1, "TX-RX / firmware");
        Delay_ms(6000);
        return;
    }

    /* ---------------- 第 2 步：设置 Station 模式 ---------------- */
    ok = ESP_SendAT("AT+CWMODE=1", 2000);
    OLED_ShowString(3, 1, ok ? "2.CWMODE    OK" : "2.CWMODE  FAIL");

    /* ---------------- 第 3 步：连 WiFi ---------------- */
    memset(Cmd, 0, sizeof(Cmd));
    sprintf(Cmd, "AT+CWJAP=\"%s\",\"%s\"", WIFI_SSID, WIFI_PASSWORD);

    ok = ESP_SendAT(Cmd, 20000);
    OLED_ShowString(4, 1, ok ? "3.WiFi      OK" : "3.WiFi    FAIL");

    Delay_ms(4000);

    /* ---------------- 第 4 步：MQTT 指令集在不在 ---------------- */
    /* AT+MQTTUSERCFG 是 ESP-AT 2.x 才有的指令。
     * 用查询形式 AT+MQTTUSERCFG? 测一下：命令存在就回 OK，
     * 不存在就回 ERROR —— 这是判断固件版本最快的方法，
     * 而且不会改动模块里已有的配置。 */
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
