#ifndef __ESP32CAM_H__
#define __ESP32CAM_H__

#include "stm32f10x.h"

/* ESP32-CAM 驱动（STM32 侧），走 USART3，与 ESP8266 的 USART1 互不影响。
 *   PB10 (USART3_TX) -> ESP32 GPIO13 (RX)
 *   PB11 (USART3_RX) <- ESP32 GPIO12 (TX)，需共地
 * 协议（详见 f103_camera.ino）：上电时 ESP32 主动发一次 READY；PING -> PONG；
 *   SHOOT -> SHOT,<字节数> 或 FAIL,<错误码>，随后另回 CLASS,<桶号> */

/* 初始化 USART3 + 接收中断 */
void ESP32CAM_Init(void);

/* 主循环里轮询调用：把 ESP32 回的整行拆出来解析 */
void ESP32CAM_ProcessIncoming(void);

/* 心跳：主循环每轮调一次（约 10ms 一次）。连续 ESP32CAM_ALIVE_TIMEOUT 轮没收到
 * 回复即判掉线，IsReady() 变回 0。该值须大于 ESP32 端 AI 请求超时（20 秒），否则等 AI 时会误判。 */
#define ESP32CAM_ALIVE_TIMEOUT   3000u   /* 约 30 秒 */
void ESP32CAM_Tick(void);

/* 发一条命令（内部自动补 \r\n），成功返回 1 */
uint8_t ESP32CAM_SendCmd(char *Cmd);

/* 让 ESP32 拍一张照，成功返回 1（只是把命令发出去，结果等 PopEvent()） */
uint8_t ESP32CAM_Shoot(void);

/* 探活 */
uint8_t ESP32CAM_Ping(void);

/* 有没有收到过 ESP32 的任何回复 */
uint8_t ESP32CAM_IsReady(void);

/* 最近一张照片的字节数，没拍过是 0 */
uint32_t ESP32CAM_GetLastSize(void);

/* 最近一次拍照的图片上传结果：0 = 未上传 1 = 上传成功 2 = 上传失败 */
uint8_t ESP32CAM_GetUploadResult(void);

/* 最近一次拍照的错误码：1 = 摄像头没初始化成功 2 = 取帧失败 3 = 上电初始化就失败 0 = 无 */
uint8_t ESP32CAM_GetFailCode(void);

/* 最近一条完整回复的原文，调试用（最长 32 字节） */
char *ESP32CAM_GetLastReply(void);

/* 取一次事件，取完自动清零：0 = 没有 1 = 拍照成功 2 = 拍照失败 */
uint8_t ESP32CAM_PopEvent(void);

/* 取一次 AI 分类事件，取完清零：返回 1 时桶号写进 *Bin（1~4，0 = 未认出）。
 * 与 PopEvent 是两条独立事件线，因为一次拍照会先回 SHOT 再回 CLASS。
 * 桶号：1=可回收物 2=厨余垃圾 3=其他垃圾 4=有害垃圾 */
uint8_t ESP32CAM_PopClassEvent(uint8_t *Bin);

#endif
