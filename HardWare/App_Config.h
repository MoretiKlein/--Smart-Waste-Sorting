#ifndef __APP_CONFIG_H__
#define __APP_CONFIG_H__
/*
 * ============================================================
 * 智能垃圾分类 · 配置模板（开源版）
 * ============================================================
 *
 * 这个文件不要填真实凭据 —— 它会被提交到公开仓库。
 *
 * 本地真实配置的做法：
 *   1. 复制 HardWare/App_Config.local.h.example
 *      为 HardWare/App_Config.local.h
 *   2. 填入你的 WiFi 与 IoTDA 设备信息
 *   3. Keil：Options for Target -> C/C++ -> Define
 *      加上 APP_CONFIG_LOCAL
 *
 * 不定义 APP_CONFIG_LOCAL 时，下面用占位值：工程仍可编译，
 * 但连不上热点和华为云。
 * ============================================================
 */
#if defined(APP_CONFIG_LOCAL)
#include "App_Config.local.h"
#else
#define WIFI_SSID             "YOUR_WIFI_SSID"
#define WIFI_PASSWORD         "YOUR_WIFI_PASSWORD"
#define HUAWEI_MQTT_HOST      "YOUR_INSTANCE_ID.st1.iotda-device.cn-north-4.myhuaweicloud.com"
#define HUAWEI_MQTT_PORT      1883
#define HUAWEI_DEVICE_ID      "YOUR_DEVICE_ID"
#define HUAWEI_CLIENT_ID      "YOUR_DEVICE_ID_0_0_2026010101"
#define HUAWEI_USERNAME       "YOUR_DEVICE_ID"
#define HUAWEI_PASSWORD       "YOUR_DEVICE_SECRET"
#endif /* APP_CONFIG_LOCAL */

#define HUAWEI_SERVICE_ID     "device_control_service"

/* 属性 */
#define PROPERTY_RECYCLABLE       "recyclable_fill_level"
#define PROPERTY_KITCHEN          "kitchen_fill_level"
#define PROPERTY_OTHER            "other_fill_level"
#define PROPERTY_HAZARDOUS        "hazardous_fill_level"
#define PROPERTY_LID_STATUS       "lid_status"

/* 每个桶各自的桶盖状态：true=开 false=关 */
#define PROPERTY_LID_1_STATUS     "lid_1_status"
#define PROPERTY_LID_2_STATUS     "lid_2_status"
#define PROPERTY_LID_3_STATUS     "lid_3_status"
#define PROPERTY_LID_4_STATUS     "lid_4_status"

/* 1 = 上报四个分桶状态；0 = 只报聚合 lid_status（兼容旧产品模型） */
#define REPORT_PER_BIN_LID        1

/* 命令：control_lid(lid_switch, bin_id)
 *   lid_switch : bool   true=开盖 false=关盖
 *   bin_id     : int    1~4 对应四个垃圾桶；0 或不下发=四路一起动作
 */
#define COMMAND_CONTROL_LID        "control_lid"
#define COMMAND_PARAM_LID_SWITCH   "lid_switch"
#define COMMAND_PARAM_BIN_ID       "bin_id"

/* 命令：set_report_interval(interval) */
#define COMMAND_SET_REPORT_INTERVAL "set_report_interval"
#define COMMAND_PARAM_INTERVAL      "interval"

/* 命令：take_photo（无参数） */
#define COMMAND_TAKE_PHOTO          "take_photo"
#endif
