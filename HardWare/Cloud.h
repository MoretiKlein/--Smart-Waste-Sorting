#ifndef __CLOUD_H__
#define __CLOUD_H__

#include "stm32f10x.h"

/*
 * 华为云部分：
 *   - 属性 JSON 生成
 *   - 属性上报
 *   - 云端命令解析与响应
 *   - 上报周期 / 桶盖状态（由云端命令修改，供 main 查询）
 */

/* 上报四类垃圾桶满溢度(0~100) + 桶盖状态，成功返回 1 */
uint8_t Cloud_ReportTrashProperties(int Recyclable,
                                    int Kitchen,
                                    int Other,
                                    int Hazardous,
                                    uint8_t LidStatus);

/* 处理一条云端下发命令（control_lid / set_report_interval） */
void Cloud_ProcessPendingCommand(void);

/* 当前上报周期，单位毫秒（默认 10000） */
uint32_t Cloud_GetReportInterval(void);

/* 桶的数量，和 Servo.c 的 SERVO_COUNT 一致 */
#define CLOUD_BIN_COUNT     4u

/* 某个桶的桶盖状态：0=关盖 1=开盖，BinID 取 1~4 */
uint8_t Cloud_GetLidStatusBin(uint8_t BinID);

/* 【AI 识别结果触发开盖】云端 AI 认出类别后，main 调这个开对应的桶盖。
 * 内部和云端 control_lid 命令走同一条路径，所以桶盖状态是同步的 ——
 * 不会出现"盖子开着、上报给云端的 lid_status 却还是关着"。
 * BinID 取 1~4（1=可回收物 2=厨余 3=其他 4=有害） */
void Cloud_OpenLidAuto(uint8_t BinID);

/* 【自动关盖】人体感应自动流程开过的盖子，延时到了由 main 调这个关回去。
 * 内部和 Cloud_OpenLidAuto 走同一条路径（Cloud_ApplyLid），
 * 所以桶盖状态表同样会同步，上报的 lid_status 不会和实际不一致。
 * BinID 取 1~4（1=可回收物 2=厨余 3=其他 4=有害） */
void Cloud_CloseLidAuto(uint8_t BinID);

/* 【云端拍照请求】take_photo 命令到达时不直接发 SHOOT，只置一个标志，
 * 由 main 的拍照门统一决定发不发 —— 这样拍照间隔才能覆盖
 * PIR / PB1 / 云端三条触发源。
 * 返回 1 = 有新请求；0 = 没有。取一次自动清零。 */
uint8_t Cloud_PopShotRequest(void);

/* 汇总桶盖状态：只要有一个桶开着就返回 1
 * （上报给云端的 lid_status 属性用的就是它） */
uint8_t Cloud_GetLidStatus(void);

#endif
