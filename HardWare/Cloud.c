#include "stm32f10x.h"
#include "ESP8266.h"
#include "Cloud.h"
#include "App_Config.h"
#include "Servo.h"
#include "ESP32CAM.h"
#include "Delay.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
/* 云端协议层：属性 JSON 生成与上报、云端命令解析与响应。
 * 已知限制：满溢度由调用方传入，本文件不做传感器读取。 */

/* 简易 JSON 字段提取：Key 传入时不带引号，值支持带引号字符串和不带引号数字 */
/** @brief 从 Json 中取 Key 字段的值写入 Out，成功返回 1；参数无效或没找到返回 0 */
static uint8_t JSON_GetString(
    char *Json,
    char *Key,
    char *Out,
    uint16_t OutSize
)
{
    char SearchKey[64];
    char *p;
    char *ValueStart;
    char *ValueEnd;
    uint16_t Len;
    if ((Json == 0) || (Key == 0) || (Out == 0) || (OutSize == 0))
        return 0;
    sprintf(SearchKey, "\"%s\"", Key);
    p = strstr(Json, SearchKey);
    if (p == 0)
        return 0;
    p = strchr(p, ':');
    if (p == 0)
        return 0;
    p++;
    while ((*p == ' ') || (*p == '\t'))
        p++;
    if (*p == '\"')
    {
        ValueStart = p + 1;
        ValueEnd = strchr(ValueStart, '\"');
        if (ValueEnd == 0)
            return 0;
    }
    else
    {
        ValueStart = p;
        ValueEnd = ValueStart;
        while ((*ValueEnd != '\0') &&
               (*ValueEnd != ',') &&
               (*ValueEnd != '}'))
        {
            ValueEnd++;
        }
    }
    Len = (uint16_t)(ValueEnd - ValueStart);
    if (Len >= OutSize)
        Len = OutSize - 1;
    memcpy(Out, ValueStart, Len);
    Out[Len] = '\0';
    return 1;
}
/* 属性 JSON 格式：{"services":[{"service_id":..,"properties":{..}}]} */
/** @brief 组装属性上报 JSON；LidStatus 非 0 输出 true，0 输出 false */
static void Cloud_BuildTrashPayload(
    char *Payload,
    uint16_t PayloadSize,
    int Recyclable,
    int Kitchen,
    int Other,
    int Hazardous,
    uint8_t LidStatus
)
{
    int n;

    n = sprintf(
        Payload,
        "{\"services\":[{\"service_id\":\"%s\",\"properties\":{"
        "\"%s\":%d,\"%s\":%d,\"%s\":%d,\"%s\":%d,\"%s\":%s",
        HUAWEI_SERVICE_ID,
        PROPERTY_RECYCLABLE, Recyclable,
        PROPERTY_KITCHEN, Kitchen,
        PROPERTY_OTHER, Other,
        PROPERTY_HAZARDOUS, Hazardous,
        PROPERTY_LID_STATUS, LidStatus ? "true" : "false"
    );

#if REPORT_PER_BIN_LID
    /* REPORT_PER_BIN_LID 打开时追加 4 个分桶桶盖状态，直接读下面的 Cloud_LidStatus 表 */
    n += sprintf(Payload + n, ",\"%s\":%s", PROPERTY_LID_1_STATUS,
                 Cloud_GetLidStatusBin(1u) ? "true" : "false");
    n += sprintf(Payload + n, ",\"%s\":%s", PROPERTY_LID_2_STATUS,
                 Cloud_GetLidStatusBin(2u) ? "true" : "false");
    n += sprintf(Payload + n, ",\"%s\":%s", PROPERTY_LID_3_STATUS,
                 Cloud_GetLidStatusBin(3u) ? "true" : "false");
    n += sprintf(Payload + n, ",\"%s\":%s", PROPERTY_LID_4_STATUS,
                 Cloud_GetLidStatusBin(4u) ? "true" : "false");
#endif

    sprintf(Payload + n, "}}]}");

    if (PayloadSize > 0)
        Payload[PayloadSize - 1] = '\0';
}
/* 属性上报：STM32 -> ESP8266 -> 华为云 */
/** @brief 组装 topic 与 JSON 后交给 ESP8266 用 MQTT 发布；返回 1=收到 AT 成功响应，0=失败或超时 */
uint8_t Cloud_ReportTrashProperties(
    int Recyclable,
    int Kitchen,
    int Other,
    int Hazardous,
    uint8_t LidStatus
)
{
    /* 工程栈只有 1KB，Topic+Payload 占 676 字节，所以放 .bss；本函数只在主循环调用，无重入 */
    static char Topic[256];
    static char Payload[420];
    memset(Topic, 0, sizeof(Topic));
    memset(Payload, 0, sizeof(Payload));
    sprintf(
        Topic,
        "$oc/devices/%s/sys/properties/report",
        HUAWEI_DEVICE_ID
    );
    Cloud_BuildTrashPayload(
        Payload,
        sizeof(Payload),
        Recyclable,
        Kitchen,
        Other,
        Hazardous,
        LidStatus
    );
    return ESP_MqttPublish(Topic, Payload);
}
/* 运行时状态：由云端命令修改，供 main 查询 */
/* 上报周期默认 10 秒；云端 set_report_interval 下发的是"秒" */
#define CLOUD_REPORT_INTERVAL_DEFAULT_MS   10000u
#define CLOUD_REPORT_INTERVAL_MIN_MS       1000u       /* 最快 1 秒 */
#define CLOUD_REPORT_INTERVAL_MAX_MS       3600000u    /* 最慢 1 小时 */

static uint32_t Cloud_ReportInterval_ms = CLOUD_REPORT_INTERVAL_DEFAULT_MS;

/* 桶盖状态：下标 0~3 对应 1~4 号桶，0=关盖 1=开盖，由 control_lid 的 bin_id 决定 */
static uint8_t Cloud_LidStatus[CLOUD_BIN_COUNT] = {0, 0, 0, 0};

/** @brief 取当前上报周期（毫秒），默认 10000，范围 1000~3600000；计时由 main 完成 */
uint32_t Cloud_GetReportInterval(void)
{
    return Cloud_ReportInterval_ms;
}

/** @brief 取某个桶的桶盖状态，BinID 取 1~4（1=可回收物 2=厨余 3=其他 4=有害），越界返回 0 */
uint8_t Cloud_GetLidStatusBin(uint8_t BinID)
{
    if ((BinID < 1u) || (BinID > CLOUD_BIN_COUNT))
    {
        return 0;
    }

    return Cloud_LidStatus[BinID - 1u];
}

/** @brief 汇总桶盖状态：4 个桶任一开盖返回 1，用于上报的 lid_status 属性 */
uint8_t Cloud_GetLidStatus(void)
{
    uint8_t i;

    for (i = 0; i < CLOUD_BIN_COUNT; i++)
    {
        if (Cloud_LidStatus[i])
        {
            return 1;
        }
    }

    return 0;
}

/** @brief 开/关一个桶盖：更新状态表后驱动舵机（角度在 Servo.c 标定表）。
 *  control_lid 与 AI 识别都走这里，状态表与舵机位置一致；BinID 越界直接返回。 */
static void Cloud_ApplyLid(uint8_t BinID, uint8_t Open)
{
    if ((BinID < 1u) || (BinID > CLOUD_BIN_COUNT))
    {
        return;
    }

    Cloud_LidStatus[BinID - 1u] = Open ? 1u : 0u;

    Servo_SetLidState(BinID, Open);
}

/** @brief AI 识别结果触发开盖，只开不关；走 Cloud_ApplyLid，使 lid_status 上报与实际一致 */
void Cloud_OpenLidAuto(uint8_t BinID)
{
    Cloud_ApplyLid(BinID, 1);
}

/** @brief 自动流程延时关盖；同样走 Cloud_ApplyLid，桶盖状态表和舵机一起更新 */
void Cloud_CloseLidAuto(uint8_t BinID)
{
    Cloud_ApplyLid(BinID, 0);
}

/* 云端拍照请求标志：take_photo 只置这个标志，由 main 的拍照门统一发 SHOOT。
 * 拍照间隔要覆盖 PIR / PB1 / 云端三路，门只有一处，否则总有一条路能绕过保护。 */
static uint8_t Cloud_ShotRequest = 0;

/** @brief 取一次云端拍照请求，取完自动清零；1=有请求 0=没有 */
uint8_t Cloud_PopShotRequest(void)
{
    if (Cloud_ShotRequest)
    {
        Cloud_ShotRequest = 0;
        return 1;
    }

    return 0;
}

/** @brief 解析一条 MQTT 下行命令并回响应（control_lid / set_report_interval / take_photo）；
 *  每次最多处理一条，无待处理命令时立即返回，不阻塞。 */
 //AT指令：+MQTTSUBRECV:0,"主题",JSON字节数,JSON内容
void Cloud_ProcessPendingCommand(void)
{
    /* 这些缓冲合计约 2KB，超过 1KB 栈空间，全部放 .bss 静态区 */
    static char CommandLine[768];
    static char Topic[256];
    static char Json[512];
    static char ServiceID[64];
    static char CommandName[64];
    static char LidSwitch[16];
    static char BinIDStr[16];
    static char Interval[32];
    static char ResponseTopic[320];
    static char RequestID[128];
    char *TopicStart;
    char *TopicEnd;
    char *LengthStart;
    char *LengthEnd;
    char *DataStart;
    char *p;
    unsigned long DataLength;
    uint16_t i;
    int Interval_s;
    int BinID;
    uint8_t LidOn;

    if (!ESP_GetCloudLine(CommandLine, sizeof(CommandLine)))
        return;
    memset(Topic, 0, sizeof(Topic));
    memset(Json, 0, sizeof(Json));
    memset(ServiceID, 0, sizeof(ServiceID));
    memset(CommandName, 0, sizeof(CommandName));
    memset(LidSwitch, 0, sizeof(LidSwitch));
    memset(BinIDStr, 0, sizeof(BinIDStr));
    memset(Interval, 0, sizeof(Interval));
    memset(ResponseTopic, 0, sizeof(ResponseTopic));
    memset(RequestID, 0, sizeof(RequestID));
    TopicStart = strchr(CommandLine, '"');
    if (TopicStart == 0)
        return;
    TopicStart++;
    TopicEnd = strchr(TopicStart, '"');
    if (TopicEnd == 0)
        return;
    if ((TopicEnd - TopicStart) >= sizeof(Topic))
        return;
    memcpy(Topic, TopicStart, TopicEnd - TopicStart);
    Topic[TopicEnd - TopicStart] = '\0';
    LengthStart = strchr(TopicEnd, ',');
    if (LengthStart == 0)
        return;
    LengthStart++;
    LengthEnd = strchr(LengthStart, ',');
    if (LengthEnd == 0)
        return;
    DataLength = 0;
    for (i = 0; (LengthStart + i) < LengthEnd; i++)
    {
        if ((LengthStart[i] >= '0') && (LengthStart[i] <= '9'))
        {
            DataLength = DataLength * 10 +
                         (unsigned long)(LengthStart[i] - '0');
        }
    }
    DataStart = LengthEnd + 1;
    if (DataLength >= sizeof(Json))
        DataLength = sizeof(Json) - 1;
    memcpy(Json, DataStart, (uint16_t)DataLength);
    Json[DataLength] = '\0';
    JSON_GetString(Json, "service_id", ServiceID, sizeof(ServiceID));
    JSON_GetString(Json, "command_name", CommandName, sizeof(CommandName));
    if (strcmp(ServiceID, HUAWEI_SERVICE_ID) == 0)
    {
        /* control_lid -> lid_switch + bin_id，云端下发的 paras 形如：
         *   {"lid_switch":true,"bin_id":2}  只开 2 号桶
         *   {"lid_switch":false,"bin_id":3} 只关 3 号桶
         *   {"lid_switch":true}             没有 bin_id，四路一起开 */
        if (strcmp(CommandName, COMMAND_CONTROL_LID) == 0)
        {
            JSON_GetString(
                Json,
                COMMAND_PARAM_LID_SWITCH,
                LidSwitch,
                sizeof(LidSwitch)
            );
            JSON_GetString(
                Json,
                COMMAND_PARAM_BIN_ID,
                BinIDStr,
                sizeof(BinIDStr)
            );

            if ((strcmp(LidSwitch, "true") == 0) ||
                (strcmp(LidSwitch, "1") == 0))
            {
                LidOn = 1;
            }
            else
            {
                LidOn = 0;
            }

            /* 没有 bin_id 参数时 atoi("") 返回 0，就走"四路一起动作" */
            BinID = atoi(BinIDStr);

            if ((BinID >= 1) && (BinID <= (int)CLOUD_BIN_COUNT))
            {
                Cloud_ApplyLid((uint8_t)BinID, LidOn);
            }
            else
            {
                /* bin_id=0 或非法：四路一起动作（兼容只发 lid_switch 的云端规则）。
                 * 四个舵机同时启动时电流叠加到 2~3A 会拉垮供电，故按 SERVO_STAGGER_MS 错开。 */
                for (i = 1u; i <= CLOUD_BIN_COUNT; i++)
                {
                    Cloud_ApplyLid((uint8_t)i, LidOn);

                    if (i < CLOUD_BIN_COUNT)
                    {
                        Delay_ms(SERVO_STAGGER_MS);
                    }
                }
            }
        }
        /* set_report_interval -> interval（秒） */
        else if (strcmp(CommandName, COMMAND_SET_REPORT_INTERVAL) == 0)
        {
            JSON_GetString(
                Json,
                COMMAND_PARAM_INTERVAL,
                Interval,
                sizeof(Interval)
            );
            /* 云端下发的是"秒"，转毫秒后限制在 1s~1h 之内 */
            Interval_s = atoi(Interval);
            if (Interval_s > 0)
            {
                Cloud_ReportInterval_ms = (uint32_t)Interval_s * 1000u;
                if (Cloud_ReportInterval_ms < CLOUD_REPORT_INTERVAL_MIN_MS)
                {
                    Cloud_ReportInterval_ms = CLOUD_REPORT_INTERVAL_MIN_MS;
                }
                if (Cloud_ReportInterval_ms > CLOUD_REPORT_INTERVAL_MAX_MS)
                {
                    Cloud_ReportInterval_ms = CLOUD_REPORT_INTERVAL_MAX_MS;
                }
            }
        }
        /* take_photo -> 只置请求标志，不直接发 SHOOT。
         * 拍照门只在 main.c 的 Shot_Request() 一处，绕过它云端定时规则就能把 SHOOT
         * 一条条塞进 ESP32 串口队列。响应里的 success 仅表示"已收到并排队"，不含拍摄结果。 */
        else if (strcmp(CommandName, COMMAND_TAKE_PHOTO) == 0)
        {
            Cloud_ShotRequest = 1;
        }
    }
    /* 命令响应：从 topic 里取 request_id 拼出响应主题 */
    p = strstr(Topic, "/sys/commands/request_id=");
    if (p != 0)
    {
        p += strlen("/sys/commands/request_id=");
        strncpy(RequestID, p, sizeof(RequestID) - 1);
        RequestID[sizeof(RequestID) - 1] = '\0';
        sprintf(
            ResponseTopic,
            "$oc/devices/%s/sys/commands/response/request_id=%s",
            HUAWEI_DEVICE_ID,
            RequestID
        );
        ESP_MqttPublish(
            ResponseTopic,
            "{\"result_code\":0,\"response_name\":\"COMMAND_RESPONSE\",\"paras\":{\"result\":\"success\"}}"
        );
    }
}
