#ifndef __CLOUD_H__
#define __CLOUD_H__

#include "stm32f10x.h"

/* 华为云协议层：属性 JSON 生成与上报、云端命令解析与响应、上报周期与桶盖状态查询 */

/* 上报四类垃圾桶满溢度(0~100) + 桶盖状态，成功返回 1 */
uint8_t Cloud_ReportTrashProperties(int Recyclable,
                                    int Kitchen,
                                    int Other,
                                    int Hazardous,
                                    uint8_t LidStatus);

/* 处理一条云端下发命令（control_lid / set_report_interval / take_photo） */
void Cloud_ProcessPendingCommand(void);

/* 当前上报周期，单位毫秒（默认 10000） */
uint32_t Cloud_GetReportInterval(void);

/* 桶的数量，和 Servo.c 的 SERVO_COUNT 一致 */
#define CLOUD_BIN_COUNT     4u

/* 某个桶的桶盖状态：0=关盖 1=开盖，BinID 取 1~4 */
uint8_t Cloud_GetLidStatusBin(uint8_t BinID);

/* AI 识别结果触发开盖。与 control_lid 同走 Cloud_ApplyLid，所以 lid_status 上报同步。
 * BinID 取 1~4（1=可回收物 2=厨余 3=其他 4=有害） */
void Cloud_OpenLidAuto(uint8_t BinID);

/* 自动流程延时关盖，由 main 调用。同样走 Cloud_ApplyLid，状态表与舵机同步。
 * BinID 取 1~4（1=可回收物 2=厨余 3=其他 4=有害） */
void Cloud_CloseLidAuto(uint8_t BinID);

/* 取一次云端拍照请求。take_photo 只置标志，由 main 的拍照门统一发 SHOOT，
 * 使最小间隔覆盖 PIR / PB1 / 云端三条触发源。返回 1=有新请求，取一次自动清零。 */
uint8_t Cloud_PopShotRequest(void);

/* 汇总桶盖状态：任一桶开盖返回 1，即上报的 lid_status 属性 */
uint8_t Cloud_GetLidStatus(void);

#endif
