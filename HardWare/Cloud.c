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
/* ============================================================
 * 说明
 * 这里完成"云端协议层"：
 * 1. 属性 JSON 生成
 * 2. 属性上报
 * 3. 云端命令解析
 * 4. 命令响应
 * 5. control_lid 按 bin_id 分别驱动 4 路舵机
 * 6. 【本次新增】take_photo 通过 USART3 触发 ESP32-CAM 拍照
 *
 * 暂时不加入：
 * - 超声波/红外等传感器读取
 * - 四类垃圾桶实际满溢度计算
 * ============================================================ */
/**
  * @brief  简易JSON字段提取函数
  * @param  Json:输入的 JSON 字符串，要求以 '\0' 结尾。
  * @param  Key：要查找的字段名，例如 "bin_id"。传入时不需要带双引号。
  * @param  Out：接收结果的缓冲区
  * @param  OutSize：Out 的缓冲区大小，包含最后的字符串结束符 '\0'
  * @retval 返回 1：找到了字段并复制了值；返回 0：参数无效、没找到字段，或值格式不符合它能处理的形式
  */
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
        return 0;//只要有指针是空指针，或者输出缓冲区大小为零，就直接失败。
    sprintf(SearchKey, "\"%s\"", Key);
    p = strstr(Json, SearchKey);//该函数作用：在字符串里找子串，返回首次出现位置
    if (p == 0)
        return 0;
    p = strchr(p, ':');//该函数作用：找某个字符首次出现位置，p为起始地址
    if (p == 0)
        return 0;
    p++;
    while ((*p == ' ') || (*p == '\t'))//跳过冒号后的空格和制表符
        p++;
    if (*p == '\"')//判断字段值是否带双引号，如果值以 " 开头，就从开引号之后开始取值，到遇到的第一个双引号为止；输出中不包括这对引号。
    {
        ValueStart = p + 1;
        ValueEnd = strchr(ValueStart, '\"');
        if (ValueEnd == 0)
            return 0;
    }
    else//不带引号的值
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
/* ------------------------------------------------------------
 * 生成垃圾桶属性 JSON
 * ------------------------------------------------------------ */
/**
  * @brief  把四类垃圾桶的数值和桶盖状态组装成 JSON 字符串，供上报给云端（写入调用方提供的Payload缓冲区）
  * @param  Payload：接收结果的缓冲区，函数把生成的 JSON 写到这里
  * @param  PayloadSize：Payload 的缓冲区大小，单位字节，包含最后的字符串结束符 '\0'
  * @param  Recyclable：可回收垃圾桶的数值
  * @param  Kitchen：厨房垃圾桶的数值
  * @param  Other：其他垃圾桶的数值
  * @param  Hazardous：有害垃圾桶的数值
  * @param  LidStatus：桶盖状态，0 会输出 JSON 布尔值 false，非 0 会输出 true。
  * @retval 无
  */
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
    /* 【本次新增】分桶桶盖状态：页面靠这 4 个字段显示每个桶是开还是关。
     * 直接读本文件下面的 Cloud_LidStatus 表，main 不需要多传参数。 */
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
/* ------------------------------------------------------------
 * STM32 -> ESP8266 -> 华为云：属性上报
 * ------------------------------------------------------------ */
/**
  * @brief  上报垃圾桶属性给华为云，把 4 类垃圾桶数值和桶盖状态组成云端需要的主题与 JSON，
  * 再交给 ESP8266 通过 MQTT 发布。它本身不负责采集数据，也不直接操作串口。
  * @param  Recyclable：可回收垃圾桶的数值
  * @param  Kitchen：厨房垃圾桶的数值
  * @param  Other：其他垃圾桶的数值
  * @param  Hazardous：有害垃圾桶的数值
  * @param  LidStatus：桶盖状态，0 会输出 JSON 布尔值 false，非 0 会输出 true。
  * @retval ESP_MqttPublish：
  * 1：ESP8266 的发布 AT 命令收到了成功响应。
  * 0：发布失败、ESP8266 返回错误，或等待响应超时。
  */
uint8_t Cloud_ReportTrashProperties(
    int Recyclable,
    int Kitchen,
    int Other,
    int Hazardous,
    uint8_t LidStatus
)
{
    /* 【修复】本工程栈只有 1KB（startup_stm32f10x_md.s 中 Stack_Size=0x400），
     * Topic+Payload 就占 676 字节，再往下调用 ESP_MqttPublish() 必然溢出，
     * 踩坏 .bss 里的 USART1 环形缓冲、ESP_LineBuf 等静态变量。
     * 所以把大数组改成 static 放进 .bss（RAM 20KB 足够），栈上只留小变量。
     * 本函数只在主循环里调用，不存在重入问题。 */
    static char Topic[256];
    static char Payload[420];
    memset(Topic, 0, sizeof(Topic));//void *memset(void *s, int c, size_t n)	把 n 字节都设为 c
    memset(Payload, 0, sizeof(Payload));//这里是为了格式化俩数组，常用手段
    sprintf(
        Topic,
        "$oc/devices/%s/sys/properties/report",
        HUAWEI_DEVICE_ID
    );//生成 MQTT 发布主题
    Cloud_BuildTrashPayload(
        Payload,
        sizeof(Payload),
        Recyclable,
        Kitchen,
        Other,
        Hazardous,
        LidStatus
    );
    return ESP_MqttPublish(Topic, Payload);//通过 ESP8266 发布
}
/* ------------------------------------------------------------
 * 运行时状态（由云端命令修改，供 main 查询）
 * ------------------------------------------------------------ */
/* 上报周期：默认 10 秒，云端 set_report_interval 下发的是"秒" */
#define CLOUD_REPORT_INTERVAL_DEFAULT_MS   10000u
#define CLOUD_REPORT_INTERVAL_MIN_MS       1000u       /* 最快 1 秒 */
#define CLOUD_REPORT_INTERVAL_MAX_MS       3600000u    /* 最慢 1 小时 */

static uint32_t Cloud_ReportInterval_ms = CLOUD_REPORT_INTERVAL_DEFAULT_MS;

/* 【本次修改】桶盖状态由 1 个变成 4 个，下标 0~3 对应 1~4 号桶
 *   0 = 关盖，1 = 开盖
 * 四个状态分别由云端 control_lid 命令的 bin_id 参数决定。 */
static uint8_t Cloud_LidStatus[CLOUD_BIN_COUNT] = {0, 0, 0, 0};

/* 取当前上报周期（毫秒），main 用它做定时上报 */
/**
  * @brief  取当前的上报周期。周期值由云端 set_report_interval 命令修改，
  * 函数本身只负责读出来，不参与计时；计时由 main 里的 Tick 变量完成。
  * @param  无
  * @retval 当前上报周期，单位毫秒。默认 10000，合法范围 1000~3600000。
  */
uint32_t Cloud_GetReportInterval(void)
{
    return Cloud_ReportInterval_ms;
}

/**
  * @brief  取某一个桶的桶盖状态，供 main 在 OLED 上显示 4 个桶各自的开合情况。
  * @param  BinID：桶编号，取 1~4（1=可回收物 2=厨余 3=其他 4=有害）
  * @retval 1：该桶盖子开着；0：该桶盖子关着，或者 BinID 超出 1~4 的范围。
  */
uint8_t Cloud_GetLidStatusBin(uint8_t BinID)
{
    if ((BinID < 1u) || (BinID > CLOUD_BIN_COUNT))
    {
        return 0;
    }

    return Cloud_LidStatus[BinID - 1u];
}

/* 取"汇总"桶盖状态，main 把它一起上报给云端
 * 只要有一个桶盖是开的就返回 1 */
/**
  * @brief  取"汇总"的桶盖状态。上报给云端的 lid_status 属性只有一个布尔量，
  * 所以这里把 4 个桶的状态合并成一个：只要有一个桶开着就算 1。
  * @param  无
  * @retval 1：至少有一个桶盖是开的；0：四个桶盖都关着。
  */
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

/* ------------------------------------------------------------
 * 执行一次桶盖动作：改状态 + 驱动对应舵机
 *   BinID : 1~4
 *   Open  : 非 0 开盖，0 关盖
 * ------------------------------------------------------------ */
/**
  * @brief  执行一次桶盖动作：先更新桶盖状态表，再驱动对应的舵机转动。
  * 云端 control_lid 命令和 AI 识别结果两条路径最终都走到这里，
  * 所以状态表和实际舵机位置始终保持一致。
  * @param  BinID：桶编号，取 1~4；超出范围时函数直接返回，不做任何动作。
  * @param  Open：非 0 表示开盖，0 表示关盖。开盖/关盖的角度在 Servo.c 的标定表里。
  * @retval 无
  */
static void Cloud_ApplyLid(uint8_t BinID, uint8_t Open)
{
    if ((BinID < 1u) || (BinID > CLOUD_BIN_COUNT))
    {
        return;
    }

    Cloud_LidStatus[BinID - 1u] = Open ? 1u : 0u;

    /* 真正去转舵机（角度在 Servo.c 的标定表里） */
    Servo_SetLidState(BinID, Open);
}

/* ------------------------------------------------------------
 * 【AI 识别结果触发开盖】给 main 用
 *
 * 特意复用 Cloud_ApplyLid，而不是直接调 Servo_SetLidState ——
 * 这样桶盖状态表也会一起更新，下一次属性上报里的 lid_status
 * 才和实际一致，不会出现"盖子开着、云端却显示关着"。
 * ------------------------------------------------------------ */
/**
  * @brief  由云端 AI 的识别结果触发开盖，供 main 调用。
  * 内部特意复用 Cloud_ApplyLid 而不是直接调 Servo_SetLidState，目的是让
  * 桶盖状态表也同步更新，这样下一次属性上报里的 lid_status 才和实际情况
  * 一致，不会出现"盖子开着、云端却显示关着"。本函数只负责开盖，不关盖。
  * @param  BinID：AI 认出的桶编号，取 1~4（1=可回收物 2=厨余 3=其他 4=有害）
  * @retval 无
  */
void Cloud_OpenLidAuto(uint8_t BinID)
{
    Cloud_ApplyLid(BinID, 1);
}

/* ------------------------------------------------------------
 * 【人体感应自动流程的关盖】给 main 用
 *
 * 自动流程是"人走近 -> 拍照 -> AI -> 开盖 -> 过一会儿自动关"。
 * 关盖这一半如果直接调 Servo_SetLidState()，桶盖状态表不会更新，
 * 云端就会一直显示"盖子开着"，和实际不符。所以同样复用
 * Cloud_ApplyLid。
 * ------------------------------------------------------------ */
/**
  * @brief  关闭由自动流程打开的桶盖，供 main 调用。
  * 内部复用 Cloud_ApplyLid，桶盖状态表和舵机位置一起更新。
  * @param  BinID：桶编号，取 1~4；超出范围时函数直接返回，不做任何动作。
  * @retval 无
  */
void Cloud_CloseLidAuto(uint8_t BinID)
{
    Cloud_ApplyLid(BinID, 0);
}

/* ------------------------------------------------------------
 * 【云端拍照请求标志】给 main 的拍照门用
 *
 * take_photo 命令到达时不直接发 SHOOT，而是置这个标志，由主循环的
 * 拍照门统一决定发不发。原因：拍照间隔必须覆盖 PIR / PB1 / 云端
 * 三条路，门只能有一处，否则总有一条路能绕过保护。
 * ------------------------------------------------------------ */
static uint8_t Cloud_ShotRequest = 0;

/**
  * @brief  取一次云端拍照请求，取完自动清零。
  * @param  无
  * @retval 1：有请求；0：没有
  */
uint8_t Cloud_PopShotRequest(void)
{
    if (Cloud_ShotRequest)
    {
        Cloud_ShotRequest = 0;
        return 1;
    }

    return 0;
}

/* ------------------------------------------------------------
 * 云端命令处理骨架
 * ------------------------------------------------------------ */
/**
  * @brief  处理一条华为云下发的命令。从 ESP8266 的接收缓冲里取一行 MQTT
  * 下行数据（+MQTTSUBRECV:0,"topic",length,json），解析出 service_id、
  * command_name 和参数，目前支持三条命令：
  *   control_lid          按 bin_id 开关对应桶盖（bin_id=0 或没带该参数时四路一起动作）
  *   set_report_interval  修改属性上报周期，单位秒
  *   take_photo           通过 USART3 通知 ESP32-CAM 拍一张照
  * 处理完会把执行结果发布到对应的命令响应主题上。每调用一次最多处理一条
  * 命令，没有待处理命令时立即返回，不会阻塞。
  * @param  无
  * @retval 无
  */
 //AT指令：+MQTTSUBRECV:0,"主题",JSON字节数,JSON内容
void Cloud_ProcessPendingCommand(void)
{
    /* 【修复】原来这 9 个数组占 2160 字节栈空间，而整个工程的栈只有 1KB，
     * 一进函数栈指针就插进 .bss 中间，串口中断/字符串处理互相踩内存，
     * 表现为 AT 应答丢失、云端命令偶尔解析失败、甚至死机。
     * 现在全部改成 static 放进 .bss，栈占用接近 0。 */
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
    memset(RequestID, 0, sizeof(RequestID));//以上全为数组格式化
    /* +MQTTSUBRECV:0,"TOPIC",LEN,JSON */
    //取出topic
    TopicStart = strchr(CommandLine, '"');
    if (TopicStart == 0)
        return;
    TopicStart++;
    TopicEnd = strchr(TopicStart, '"');
    if (TopicEnd == 0)
        return;
    if ((TopicEnd - TopicStart) >= sizeof(Topic))
        return;
    memcpy(Topic, TopicStart, TopicEnd - TopicStart);//把 TopicStart 到 TopicEnd 之间的内容复制到 Topic 数组里
    Topic[TopicEnd - TopicStart] = '\0';
    LengthStart = strchr(TopicEnd, ',');
    if (LengthStart == 0)
        return;
    LengthStart++;
    LengthEnd = strchr(LengthStart, ',');
    if (LengthEnd == 0)
        return;
    //取JSON长度
    DataLength = 0;
    for (i = 0; (LengthStart + i) < LengthEnd; i++)//遍历数组
    {
        if ((LengthStart[i] >= '0') && (LengthStart[i] <= '9'))//ASCII码中，'0'~'9'的十进制值是48~57
        {
            DataLength = DataLength * 10 +
                         (unsigned long)(LengthStart[i] - '0');
                         //第一次取得值为首位数字，所以要乘以个十，
                         //随后第二次取值就为次位数，最后减掉单字符'0'的ASCII码，就为实际数字
        }
    }
    //提取 JSON 中的服务和命令名称
    DataStart = LengthEnd + 1;
    if (DataLength >= sizeof(Json))
        DataLength = sizeof(Json) - 1;
    memcpy(Json, DataStart, (uint16_t)DataLength);
    Json[DataLength] = '\0';
    JSON_GetString(Json, "service_id", ServiceID, sizeof(ServiceID));
    JSON_GetString(Json, "command_name", CommandName, sizeof(CommandName));
    /* 先确认服务和命令 */
    if (strcmp(ServiceID, HUAWEI_SERVICE_ID) == 0)
    {
        /* ----------------------------------------------------
         * 1. 开关桶盖命令
         *    control_lid -> lid_switch + bin_id
         *
         * 云端下发的 paras 形如：
         *   {"lid_switch":true,"bin_id":2}   -> 只开 2 号桶
         *   {"lid_switch":false,"bin_id":3}  -> 只关 3 号桶
         *   {"lid_switch":true}              -> 没有 bin_id，四路一起开
         * ---------------------------------------------------- */
//         {
//     "service_id": "device_control_service",
//     "command_name": "control_lid",
//     "paras": {
//         "lid_switch": true,
//         "bin_id": "0"
//             }
//         }这个是取得华为云平台上发送的指令实例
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
                /* 指定了某一号桶：只动这一路舵机 */
                Cloud_ApplyLid((uint8_t)BinID, LidOn);
            }
            else
            {
                /* bin_id = 0 或非法：四路一起动作
                 * （兼容以前只发 lid_switch 的云端规则）
                 *
                 * 【为什么要错开】四个舵机同时启动，电流叠加到
                 * 2~3A 会把供电拉垮，表现为"四路一起动时整机断电
                 * 又恢复"。间隔 SERVO_STAGGER_MS 一个个来。 */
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
        /* ----------------------------------------------------
         * 2. 修改上报周期命令
         *    set_report_interval -> interval
         * ---------------------------------------------------- */
        else if (strcmp(CommandName, COMMAND_SET_REPORT_INTERVAL) == 0)
        {
            JSON_GetString(
                Json,
                COMMAND_PARAM_INTERVAL,
                Interval,
                sizeof(Interval)
            );
            /* 云端下发的是"秒"，转成毫秒存起来，并限制范围，
             * 避免 0 或者超大值把上报逻辑弄乱 */
            Interval_s = atoi(Interval);
            if (Interval_s > 0)
            {
                Cloud_ReportInterval_ms = (uint32_t)Interval_s * 1000u;//只有结果大于 0 才更新
                //范围为1s到1h之内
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
        /* ----------------------------------------------------
         * 3. 拍照命令
         *    take_photo -> 只置一个请求标志，不直接发 SHOOT
         *
         * 【为什么不在改这里发】拍照间隔（最小间隔 + 在飞判断）必须
         * 覆盖 PIR / PB1 / 云端三条触发源，门只能有一处，都在
         * main.c 的 Shot_Request() 里。这里绕过它的话，云端配个
         * 定时规则就能把 SHOOT 一条条塞进 ESP32 的串口队列。
         *
         * 所以这条命令回的 success 语义是"命令已收到并排队"，
         * 不是"照片已经拍好"—— 实际结果看 OLED 上的
         * Shot:xxxx / Shot FAIL，或者看云端有没有新的识别结果。
         * ---------------------------------------------------- */
        else if (strcmp(CommandName, COMMAND_TAKE_PHOTO) == 0)
        {
            Cloud_ShotRequest = 1;
        }
    }
    /* --------------------------------------------------------
     * 返回华为云命令执行结果
     * -------------------------------------------------------- */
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
