#ifndef __ESP32CAM_H__
#define __ESP32CAM_H__

#include "stm32f10x.h"

/*
 * ============================================================
 * ESP32-CAM 图像模块驱动（STM32 侧）
 * ============================================================
 * 走 USART3，和 ESP8266 用的 USART1 完全独立，互不干扰：
 *
 *   PB10 (USART3_TX)  ->  ESP32-CAM 的 GPIO13 (RX)
 *   PB11 (USART3_RX)  <-  ESP32-CAM 的 GPIO12 (TX)
 *   GND               <-> GND（必须共地）
 *
 * 【重要】PB11 原来被 Key.c 当成 Key2 用了，本工程已经把 Key2
 *         让出来给 USART3，Key.c 里已经删掉 PB11。
 *
 * 串口协议（详细见 ESP32 端 f103_camera.ino）：
 *   发 PING   -> 回 PONG
 *   发 SHOOT  -> 回 SHOT,<字节数>  或  FAIL,<错误码>
 *   上电时 ESP32 会主动发一次 READY
 * ============================================================
 */

/* 初始化 USART3 + 接收中断 */
void ESP32CAM_Init(void);

/* 主循环里轮询调用：把 ESP32 回的整行拆出来解析 */
void ESP32CAM_ProcessIncoming(void);

/* 心跳：主循环每轮调一次（约 10ms 一次）。
 * 超过 ESP32CAM_ALIVE_TIMEOUT 轮没收到回复，就认为 ESP32 掉线，
 * ESP32CAM_IsReady() 会变回 0（OLED 显示 CAM:--）。
 *
 * 这个值必须【大于】ESP32 端 AI 请求的超时时间（AI_TIMEOUT_MS = 20 秒），
 * 否则 ESP32 正在等云端 AI 返回、暂时没法回 PONG 的时候，OLED 会
 * 误报 CAM:--。留到约 30 秒。 */
#define ESP32CAM_ALIVE_TIMEOUT   3000u   /* 约 30 秒 */
void ESP32CAM_Tick(void);

/* 发一条命令（内部自动补 \r\n），成功返回 1 */
uint8_t ESP32CAM_SendCmd(char *Cmd);

/* 让 ESP32 拍一张照，成功返回 1（注意：只是把命令发出去，
 * 真正拍完的结果要等 ESP32CAM_PopEvent() 返回非 0） */
uint8_t ESP32CAM_Shoot(void);

/* 探活 */
uint8_t ESP32CAM_Ping(void);

/* 有没有收到过 ESP32 的任何回复（READY / PONG / SHOT / FAIL） */
uint8_t ESP32CAM_IsReady(void);

/* 最近一张照片的字节数，没拍过是 0 */
uint32_t ESP32CAM_GetLastSize(void);

/* 最近一次拍照的图片上传结果：
 *   0 = 未上传（ESP32 端 UPLOAD_ENABLE=0）
 *   1 = 上传成功
 *   2 = 上传失败 */
uint8_t ESP32CAM_GetUploadResult(void);

/* 最近一次拍照失败的错误码（对应 ESP32 回的 FAIL,<码>）：
 *   1 = 摄像头没初始化成功
 *   2 = 取帧失败（内存不足 / 传感器异常）
 *   3 = 上电时摄像头初始化就失败了
 *   0 = 没有错误码信息 */
uint8_t ESP32CAM_GetFailCode(void);

/* 最近一条完整回复的原文，调试用（最长 32 字节） */
char *ESP32CAM_GetLastReply(void);

/* 取一次事件，取完自动清零：
 *   0 = 没有新事件
 *   1 = 拍照成功（可用 ESP32CAM_GetLastSize() 取大小）
 *   2 = 拍照失败
 */
uint8_t ESP32CAM_PopEvent(void);

/* 取一次云端 AI 分类事件（和上面那条是两条独立的事件线，
 * 因为一次拍照会回来 SHOT 和 CLASS 两条消息）。
 *   返回 1 = 有新结果，桶号写进 *Bin（1~4；0 = AI 没认出来）
 *   返回 0 = 没有新结果
 * 桶号含义：1=可回收物 2=厨余垃圾 3=其他垃圾 4=有害垃圾
 */
uint8_t ESP32CAM_PopClassEvent(uint8_t *Bin);

#endif
