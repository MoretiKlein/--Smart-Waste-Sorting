#include "stm32f10x.h"
#include "Delay.h"
#include "Key.h"
#include "OLED.h"
#include "usart.h"
#include "ESP8266.h"
#include "Cloud.h"
#include "Servo.h"
#include "ESP32CAM.h"
#include "NetCheck.h"
#include "HC_SR501.h"
#include <stdio.h>
/* 智能垃圾分类主程序：PIR / PB1 / 云端命令触发拍照，云端 AI 分类后开对应桶盖，
 * 并定时上报四类满溢度与 lid_status 到华为云 IoTDA。
 * PB1    本地启动 / 手动拍照
 * USART1 ESP8266 -> Wi-Fi -> MQTT -> 华为云 IoTDA
 * USART3 ESP32-CAM（PB10=TX -> GPIO13，PB11=RX <- GPIO12）
 * PA8    HC-SR501 OUT，EXTI8 上升沿
 * 云端命令：control_lid(lid_switch, bin_id) / set_report_interval(interval) / take_photo
 * OLED：第 1 行上报结果 + CAM:OK/--，第 2 行桶盖状态，第 3 行右侧 WARM/PIR1/PIR0
 * TODO：照片上传云端（ESP32 端 f103_camera.ino）、四类垃圾桶真实传感器 */
/* 传感器未接时上报缓慢变化的示例值，方便确认数据链路；接真实传感器后改 0，
 * 并在下面 B 段填满溢度计算 */
#define DEMO_FILL_LEVEL     1
/* 1 = 启用四路舵机（占 PA0~PA3）；0 = 完全不碰 PA0~PA3，用于对比调试 */
#define SERVO_ENABLE        1
/* 1 = 必须连上华为云才进主循环（连不上一直重试）；0 = 离线调试，
 * 跳过 WiFi/MQTT 和属性上报，只测本地按键、拍照、舵机 */
#define CLOUD_REQUIRED      1

/* HC-SR501 自动流程：1 = 人走近自动拍照 -> AI -> 开对应桶盖 -> 自动关盖；
 * 0 = 只显示状态，拍照仅由 PB1 或云端 take_photo 触发 */
#define PIR_AUTO_FLOW        1

/* 拍照门：三条触发源（PIR / PB1 / 云端 take_photo）共用。
 * CLASS,<桶号> 不带请求号，多拍一张就多一次把结果对错号、开错桶盖的机会 */

/* 两次拍照之间的最小间隔 */
#define SHOT_MIN_INTERVAL_MS   5000u

/* 一次拍照事务的最长在飞时间：ESP32 端 AI_TIMEOUT_MS 为 20 秒，留 5 秒余量。
 * 超时只解除在飞状态，迟到的 CLASS 不会开盖 */
#define SHOT_BUSY_TIMEOUT_MS   25000u

/* 人不再有动作后延时关盖；太短会夹手、夹垃圾 */
#define AUTO_CLOSE_MS          15000u

/* 开盖绝对上限，不管有没有续期到点必关，防止背景动静让盖子永不关 */
#define AUTO_CLOSE_MAX_MS      60000u

/* 人体感应指示灯（PB15）：有人亮、无人灭，状态源与 OLED 的 PIR1/PIR0 相同。
 * 选 PB15 是为避开 OLED 排针区，且本工程其它外设未占用该脚 */
#define PIR_LAMP_ENABLE       1

/* 1 = 高电平亮（灯另一端接 GND），0 = 低电平亮（接 3.3V） */
#define PIR_LAMP_ACTIVE_HIGH  1

/* 换脚只改这两行；换到 PA 口时 Lamp_Init() 里的 GPIOB 时钟要一起改 */
#define PIR_LAMP_PORT         GPIOB
#define PIR_LAMP_PIN          GPIO_Pin_15

/* 写 OLED 第 1 行：OLED 不自动清尾，统一补齐 16 字符避免残字 */
static void ShowLine1(char *Msg)
{
    uint8_t n = 0;

    while ((Msg[n] != '\0') && (n < 16u))
    {
        n++;
    }

    while (n < 16u)
    {
        Msg[n] = ' ';
        n++;
    }

    Msg[n] = '\0';

    OLED_ShowString(1, 1, Msg);
}

/* 写 OLED 第 2 行（固定 16 字符）：前 8 列 Lid:0000 桶盖，后 8 列 CAM:OK/-- */
static void ShowLine2(uint8_t Mask)
{
    char Buf[17];
    uint8_t i;

    Buf[0] = 'L';
    Buf[1] = 'i';
    Buf[2] = 'd';
    Buf[3] = ':';

    /* 从左到右是 1~4 号桶，1 = 开盖，0 = 关盖 */
    for (i = 0; i < CLOUD_BIN_COUNT; i++)
    {
        Buf[4 + i] = (Mask & (uint8_t)(1u << i)) ? '1' : '0';
    }

    Buf[8]  = ' ';
    Buf[9]  = 'C';
    Buf[10] = 'A';
    Buf[11] = 'M';
    Buf[12] = ':';

    if (ESP32CAM_IsReady())
    {
        Buf[13] = 'O';
        Buf[14] = 'K';
    }
    else
    {
        Buf[13] = '-';
        Buf[14] = '-';
    }

    Buf[15] = ' ';
    Buf[16] = '\0';

    OLED_ShowString(2, 1, Buf);
}

/* 写 OLED 第 3 行第 13~16 列：WARM = 上电屏蔽期（30~60 秒内输出不可信），
 * PIR1 = 有人，PIR0 = 无人 */
static void ShowPirState(void)
{
    if (HC_SR501_IsWarmingUp())
    {
        OLED_ShowString(3, 13, "WARM");
    }
    else if (HC_SR501_IsPresent())
    {
        OLED_ShowString(3, 13, "PIR1");
    }
    else
    {
        OLED_ShowString(3, 13, "PIR0");
    }
}

#if PIR_LAMP_ENABLE
/* 人体感应指示灯（PB15）：灯亮/灯灭，On 非 0 = 亮 */
static void Lamp_Set(uint8_t On)
{
    /* 用 ACTIVE_HIGH 统一高/低电平两种接法：同真同假输出高电平 */
    if ((On != 0) == (PIR_LAMP_ACTIVE_HIGH != 0))
    {
        GPIO_SetBits(PIR_LAMP_PORT, PIR_LAMP_PIN);
    }
    else
    {
        GPIO_ResetBits(PIR_LAMP_PORT, PIR_LAMP_PIN);
    }
}

/* 初始化指示灯：PB15 推挽输出，上电先灭 */
static void Lamp_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);

    GPIO_InitStructure.GPIO_Pin = PIR_LAMP_PIN;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_Out_PP;
    /* 2MHz 足够点灯，低速档开关噪声更小 */
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(PIR_LAMP_PORT, &GPIO_InitStructure);

    /* 上电先灭，避免复位、下载期间灯长亮 */
    Lamp_Set(0);
}
#endif

/* 统一拍照门：三条触发源都走 Shot_Request()，间隔与在飞状态自然统一 */
static uint8_t  ShootBusy    = 0;   /* 1 = 有一次拍照事务还没结束 */
static uint8_t  ShootSeen    = 0;   /* 是否已经拍过（让第一次不吃间隔） */
static uint32_t ShootTick    = 0;   /* 本次拍照的起点（算在飞超时） */
static uint32_t LastShotTick = 0;   /* 上次拍照的起点（算最小间隔） */

/* 申请一次拍照，所有触发源都走这里。1 = 已发出 SHOOT，0 = 被拒 */
static uint8_t Shot_Request(uint32_t Tick)
{
    /* 上一条还在飞（等 SHOT / CLASS 或等超时） */
    if (ShootBusy)
    {
        return 0;
    }

    /* 距上次不足最小间隔；第一次不受限 */
    if (ShootSeen && ((Tick - LastShotTick) < SHOT_MIN_INTERVAL_MS))
    {
        return 0;
    }

    /* 串口没发出去，不占在飞状态 */
    if (!ESP32CAM_Shoot())
    {
        return 0;
    }

    ShootBusy    = 1;
    ShootSeen    = 1;
    ShootTick    = Tick;
    LastShotTick = Tick;

    return 1;
}

/* 结束拍照事务放开拍照门：收到 CLASS、拍照失败、超时三个出口 */
static void Shot_Finish(void)
{
    ShootBusy = 0;
}

int main(void)
{
    uint8_t KeyNum;
    uint8_t i;
    uint8_t LidStatus;              /* 汇总桶盖状态：有一个开着就是 1 */
    uint8_t LidMask = 0;            /* 4 路桶盖状态位，bit0=1 号桶；必须先清零，
                                     * A6 段在 C 段算出它之前就会用到 */
    uint8_t LastLidMask = 0xFF;     /* 初值故意不同，进循环先刷一次屏 */
    uint8_t UpResult = 0;           /* 上次上报结果：0=没上报 1=成功 2=失败 */
    int Recyclable;                 /* 可回收物满溢度 0~100 */
    int Kitchen;                    /* 厨余垃圾满溢度 0~100 */
    int Other;                      /* 其他垃圾满溢度 0~100 */
    int Hazardous;                  /* 有害垃圾满溢度 0~100 */
    uint32_t Tick = 0;              /* 软件计时：一轮主循环约 10ms */
    uint32_t LastReportTick = 0;
    uint32_t ReportCount = 0;       /* 已上报次数，只用来在 OLED 上看进度 */
    uint32_t LastPingTick = 0;      /* 上次给 ESP32-CAM 发 PING 的时刻 */
    uint32_t PhotoMsgTick = 0;      /* 拍照结果临时提示的起始时刻 */
    uint8_t  PhotoMsgShow = 0;      /* 1 = 第 1 行正在显示拍照结果 */
    uint8_t  PhotoEvent;            /* ESP32CAM_PopEvent() 的返回值 */
    uint8_t  AiBin = 0;             /* 云端 AI 认出的桶号：1~4，0=没认出来 */
    uint8_t  LastCamReady = 0xFF;   /* 上次显示的摄像头在线状态，初值故意不同 */
    char     PhotoMsg[24];          /* 临时提示字符串，最长 "Shot:4294967295 ERR" */
    uint32_t AutoCloseAt[CLOUD_BIN_COUNT] = {0};  /* 关盖计时起点（"续期"时刷新） */
    uint32_t AutoOpenAt[CLOUD_BIN_COUNT]  = {0};  /* 开盖时刻（算绝对上限，不刷新） */
    uint8_t  PirShown = 0xFF;       /* 上次显示的 PIR 状态，初值故意不同 */
    uint8_t  PirState;              /* 本轮算出的 PIR 状态：2=WARM 1=有人 0=无人 */
#if SERVO_ENABLE
    /* 上电先把四路 PWM 起来并摆到关盖位置，避免舵机停在上电时的随机位置 */
    Servo_Init();
#endif
    Key_Init();
    OLED_Init();
    USART1_Init();
    ESP_Init();
    /* ESP32-CAM 走 USART3，和 ESP8266 的 USART1 互不干扰 */
    ESP32CAM_Init();
    /* HC-SR501 走 PA8 + EXTI8，必须在 USART1_Init() 之后：
     * 中断优先级分组（NVIC_PriorityGroup_2）在那里设置 */
    HC_SR501_Init();
#if PIR_LAMP_ENABLE
    /* 指示灯与传感器无时序依赖，放这里只是为了相邻 */
    Lamp_Init();
#endif
    OLED_Clear();
    OLED_ShowString(1, 1, "Starting...");
    /* 1. 上电停 1 秒后直接连网，不必等按 PB1；
     * 等待期间照常收串口，避免 ESP8266 启动日志撑满接收缓冲 */
    for (i = 0; i < 10u; i++)
    {
        ESP_ProcessIncoming();
        Delay_ms(100);
    }
    /* 2. 启动 ESP8266 + 连 WiFi + 连 MQTT，失败提示 2 秒后自动重试；
     * CLOUD_REQUIRED=0 时整段跳过 */
#if CLOUD_REQUIRED
    OLED_Clear();
    OLED_ShowString(1, 1, "WiFi starting...");
    while (!ESP_Start())
    {
        /* 连不上就做一次分步自检，把卡在哪一步显示出来 */
        NetCheck_Run();

        OLED_Clear();
        OLED_ShowString(1, 1, "Connect failed");
        OLED_ShowString(2, 1, "Retry in 2s...");
        /* 等待期间也要收串口，避免接收缓冲被撑满 */
        for (i = 0; i < 20; i++)
        {
            ESP_ProcessIncoming();
            Delay_ms(100);
        }
        OLED_Clear();
        OLED_ShowString(1, 1, "WiFi starting...");
    }
    OLED_Clear();
    OLED_ShowString(1, 1, "Cloud connected");
    Delay_ms(500);
#else
    /* 离线调试：不连 WiFi、不上报，只跑舵机 / 按键 / 摄像头 */
    OLED_Clear();
    OLED_ShowString(1, 1, "Offline mode");
    OLED_ShowString(2, 1, "Cloud disabled");
    Delay_ms(800);
#endif
    /* 让第一次上报在进入主循环后马上发生 */
    Tick = Cloud_GetReportInterval();
    LastReportTick = 0;
    /* 3. 主循环：处理云端命令 + 定时上报属性 */
    while (1)
    {
        /* A0. 网络看护：链路一断就地恢复（只重建 MQTT -> 重连 WiFi -> 硬复位模块），
         * 越早开始，云端空窗越短 */
        if (!ESP_LinkOk())
        {
            sprintf(PhotoMsg, "Net lost");
            ShowLine1(PhotoMsg);
            PhotoMsgShow = 0;

            if (ESP_Recover())
            {
                sprintf(PhotoMsg, "Net back");
                ShowLine1(PhotoMsg);
                /* 恢复成功后立刻补一条上报：既让 OLED 的 C:ER 变回 C:OK，
                 * 也确认 MQTT 真的通了（模块重启后 MQTT 不会自己回来） */
                LastReportTick = Tick - Cloud_GetReportInterval();
            }
            else
            {
                sprintf(PhotoMsg, "Net retry");
                ShowLine1(PhotoMsg);
                /* 这一轮没救回来：歇 2 秒再试，别把主循环卡死 */
                Delay_ms(2000);
            }
        }

        /* A. 处理云端下发命令：control_lid(lid_switch, bin_id) 按桶号驱动舵机，
         * set_report_interval(interval) 改上报周期，take_photo 让 ESP32-CAM 拍照 */
        ESP_ProcessIncoming();
        Cloud_ProcessPendingCommand();
        /* A2. 收 ESP32-CAM 回来的数据（READY / PONG / SHOT,xxx / FAIL,x） */
        ESP32CAM_ProcessIncoming();
        /* 心跳：连续 3000 轮（名义约 30 秒）没收到 ESP32 回复，CAM:OK 自动变回 CAM:-- */
        ESP32CAM_Tick();
        /* A2.5 HC-SR501：只产生"有人刚出现"这一个事件，等价于按 PB1。
         * PIR 分不清垃圾和路人，必须走完 拍照 -> AI -> 开对应桶盖 */
        HC_SR501_Tick(Tick);

#if PIR_AUTO_FLOW
        if (HC_SR501_PopTrigger())
        {
            /* 被拒时静默丢弃：事件已取走，不会堆积 */
            if (Shot_Request(Tick))
            {
                sprintf(PhotoMsg, "Person! Shoot");
                ShowLine1(PhotoMsg);
                PhotoMsgShow = 1;
                PhotoMsgTick = Tick;
            }
        }
#else
        /* PIR_AUTO_FLOW=0：只显示状态、不自动拍照，事件仍要取走，
         * 否则标志会一直挂着 */
        HC_SR501_PopTrigger();
#endif

        /* A2.7 在飞超时：SHOT / CLASS 丢了也不能一直占着拍照门 */
        if (ShootBusy && ((Tick - ShootTick) >= SHOT_BUSY_TIMEOUT_MS))
        {
            Shot_Finish();
        }

        /* A2.8 云端 take_photo：Cloud.c 只置一个标志，发不发由拍照门决定，
         * 这样三条触发源共用一套间隔规则 */
        if (Cloud_PopShotRequest())
        {
            if (Shot_Request(Tick))
            {
                sprintf(PhotoMsg, "Cloud shoot");
            }
            else
            {
                sprintf(PhotoMsg, "Busy, wait");
            }

            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }

        /* 遍历 4 个桶，处理 AI 开过的盖何时关，两条任一成立就关：
         * 距上次续期满 AUTO_CLOSE_MS；距开盖满 AUTO_CLOSE_MAX_MS（绝对上限）。
         * PIR 报有人就把续期起点推后，人一直在动盖子就一直开着；
         * 上限用于防背景动静把关盖无限续期 */
        for (i = 0; i < CLOUD_BIN_COUNT; i++)
        {
            if (AutoOpenAt[i] == 0)
            {
                continue;                   /* 这个桶没有待关的盖 */
            }

            /* 人还在动 -> 续期（用 IsPresent，不是触发事件） */
            if (HC_SR501_IsPresent())
            {
                AutoCloseAt[i] = Tick;
            }

            if (((Tick - AutoCloseAt[i]) >= AUTO_CLOSE_MS) ||
                ((Tick - AutoOpenAt[i])  >= AUTO_CLOSE_MAX_MS))
            {
                AutoOpenAt[i]  = 0;
                AutoCloseAt[i] = 0;
                Cloud_CloseLidAuto((uint8_t)(i + 1u));
            }
        }

        /* PIR 状态一变就同时刷新第 3 行右侧和 PB15 指示灯，
         * 不用等每 10 秒的整屏重画；2=WARM 1=有人 0=无人 */
        PirState = (uint8_t)(HC_SR501_IsWarmingUp() ? 2u :
                             (HC_SR501_IsPresent() ? 1u : 0u));

        if (PirState != PirShown)
        {
            PirShown = PirState;
            ShowPirState();
#if PIR_LAMP_ENABLE
            /* 屏蔽期不算"有人"：这段时间模块输出是乱的，点灯会让人误以为可用 */
            Lamp_Set(PirState == 1u);
#endif
        }
        /* A3. 主循环里再按一次 PB1 = 本地手动拍一张（Key_GetNum 内部有 200ms 消抖），
         * 方便脱离云端调试：能出现 Shot:xxx / Shot FAIL n 说明按键和 ESP32 回话都正常 */
        KeyNum = Key_GetNum();
        if (KeyNum == 1)
        {
            /* 被拍照门拒掉时也要给反馈，否则会以为按键坏了 */
            sprintf(PhotoMsg,
                    Shot_Request(Tick) ? "Shooting..." : "Busy, wait");

            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }
        /* A4. 每 5 秒给 ESP32-CAM 发一次 PING，判断它还在不在（Tick 单位为毫秒） */
        if ((Tick - LastPingTick) >= 5000)
        {
            LastPingTick = Tick;
            ESP32CAM_Ping();
        }
        /* A5. 处理拍照结果，在 OLED 第 1 行临时提示 3 秒 */
        PhotoEvent = ESP32CAM_PopEvent();
        if (PhotoEvent == 1)
        {
            /* 上传结果：Shot:<字节> B 只拍照 / UP 已上传 / ERR 上传失败 */
            if (ESP32CAM_GetUploadResult() == 1)
            {
                sprintf(PhotoMsg, "Shot:%u UP",
                        (unsigned)ESP32CAM_GetLastSize());
            }
            else if (ESP32CAM_GetUploadResult() == 2)
            {
                sprintf(PhotoMsg, "Shot:%u ERR",
                        (unsigned)ESP32CAM_GetLastSize());
            }
            else
            {
                sprintf(PhotoMsg, "Shot:%u B",
                        (unsigned)ESP32CAM_GetLastSize());
            }
            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }
        else if (PhotoEvent == 2)
        {
            /* 拍照失败，立即放开拍照门，否则要等到 25 秒超时才恢复 */
            Shot_Finish();

            /* 错误码：1=摄像头没初始化 2=取帧失败 3=上电初始化失败 */
            sprintf(PhotoMsg, "Shot FAIL %u",
                    (unsigned)ESP32CAM_GetFailCode());
            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }
        /* A5b. 云端 AI 分类结果：开对应的桶盖并显示类别。
         *      一次拍照会先回 SHOT 再回 CLASS，是两条独立事件线 */
        if (ESP32CAM_PopClassEvent(&AiBin))
        {
            if ((AiBin >= 1u) && (AiBin <= CLOUD_BIN_COUNT))
            {
                /* 走 Cloud_OpenLidAuto 才能同步桶盖状态表，上报的 lid_status 才准确 */
                Cloud_OpenLidAuto(AiBin);

                /* AI 开盖一律登记自动关，不区分这次拍照是谁触发的；
                 * 唯一不登记的是云端 control_lid，何时关由云端决定 */
                AutoOpenAt[AiBin - 1u]  = Tick;   /* 绝对上限从这里算 */
                AutoCloseAt[AiBin - 1u] = Tick;   /* 续期计时从这里算 */

                /* OLED 只有 ASCII 字库，所以这里用英文短名 */
                sprintf(PhotoMsg, "AI:%-7s",
                        (AiBin == 1u) ? "RECYCLE" :
                        (AiBin == 2u) ? "KITCHEN" :
                        (AiBin == 3u) ? "OTHER"   : "HARMFUL");
            }
            else
            {
                /* 0 = AI 没认出来或服务不可用，不开盖只提示 */
                sprintf(PhotoMsg, "AI: FAIL");
            }

            /* 不管 AI 认不认识，一次拍照事务到此结束，放开拍照门 */
            Shot_Finish();

            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }
        /* 提示满 3 秒（3000ms）后恢复第 1 行为上报计数 + 摄像头状态 */
        if (PhotoMsgShow && ((Tick - PhotoMsgTick) >= 3000))
        {
            PhotoMsgShow = 0;
            sprintf(PhotoMsg, "Rep:%-4u %s",
                    (unsigned)ReportCount,
                    ESP32CAM_IsReady() ? "CAM:OK" : "CAM:--");
            ShowLine1(PhotoMsg);
        }
        /* A6. 摄像头在线状态一变就立刻刷新第 2 行（CAM 显示在第 2 行末尾，
         * 第 1 行留给上云结果） */
        if (LastCamReady != ESP32CAM_IsReady())
        {
            LastCamReady = ESP32CAM_IsReady();
            ShowLine2(LidMask);
        }
        /* B. TODO：读取四类垃圾桶传感器，算出真实满溢度（0~100） */
#if DEMO_FILL_LEVEL
        /* 示例值：每次上报换一组数，便于在云端看到数据在变 */
        Recyclable = (int)((ReportCount * 3u) % 101u);
        Kitchen    = (int)((ReportCount * 5u) % 101u);
        Other      = (int)((ReportCount * 7u) % 101u);
        Hazardous  = (int)((ReportCount * 11u) % 101u);
#else
        Recyclable = 0;
        Kitchen    = 0;
        Other      = 0;
        Hazardous  = 0;
#endif
        /* C. 4 路桶盖状态打包成位掩码，并读汇总状态 */
        LidMask = 0;
        for (i = 0; i < CLOUD_BIN_COUNT; i++)
        {
            if (Cloud_GetLidStatusBin((uint8_t)(i + 1u)))
            {
                LidMask |= (uint8_t)(1u << i);
            }
        }
        LidStatus = Cloud_GetLidStatus();
        /* 云端刚下发过开关盖命令 -> 立刻刷新第 2 行，不用等下一次上报 */
        if (LidMask != LastLidMask)
        {
            LastLidMask = LidMask;
            ShowLine2(LidMask);
        }
        /* D. 按云端设定的周期上报属性（默认 10 秒）；
         * CLOUD_REQUIRED=0 时改成每 10 秒纯刷一次屏 */
        Tick += 10;
#if CLOUD_REQUIRED
        if ((Tick - LastReportTick) >= Cloud_GetReportInterval())
#else
        /* 离线模式没有云端下发的周期，就固定 10 秒刷一次屏 */
        if ((Tick - LastReportTick) >= 10000u)
#endif
        {
            LastReportTick = Tick;
#if CLOUD_REQUIRED
            /* 记下发布结果，OLED 第 1 行要显示 */
            UpResult = Cloud_ReportTrashProperties(
                Recyclable,
                Kitchen,
                Other,
                Hazardous,
                LidStatus
            ) ? 1u : 2u;
#endif
            ReportCount++;
            /* 重画 OLED；上报是阻塞的（等 ESP8266 回 OK），实际周期略长于设定值 */
            OLED_Clear();
            /* 整屏清过了，第 3 行右侧的 PIR 状态下一轮会重新写回 */
            PirShown = 0xFF;
            /* 第 1 行：上报次数 + 上云结果（C:OK 已发出 / C:ER 发布失败 / C:-- 未上报过）；
             * 正在提示拍照结果时保留拍照结果 */
            if (PhotoMsgShow)
            {
                ShowLine1(PhotoMsg);
            }
            else
            {
                sprintf(PhotoMsg, "Rep:%-4u %s",
                        (unsigned)ReportCount,
                        (UpResult == 1u) ? "C:OK" :
                        (UpResult == 2u) ? "C:ER" : "C:--");
                ShowLine1(PhotoMsg);
            }
            /* 第 2 行：4 路桶盖状态 + 摄像头在线状态 */
            ShowLine2(LidMask);
            OLED_ShowString(3, 1, "R:");
            OLED_ShowNum(3, 3, (uint32_t)Recyclable, 3);
            OLED_ShowString(3, 7, "K:");
            OLED_ShowNum(3, 9, (uint32_t)Kitchen, 3);
            OLED_ShowString(4, 1, "O:");
            OLED_ShowNum(4, 3, (uint32_t)Other, 3);
            OLED_ShowString(4, 7, "H:");
            OLED_ShowNum(4, 9, (uint32_t)Hazardous, 3);
        }
        /* E. 主循环节拍：约 10ms 一轮 */
        Delay_ms(10);
    }
}
