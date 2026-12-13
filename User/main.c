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
/* ============================================================
 * 当前阶段：四路舵机 + ESP32-CAM 图像模块都已接入。
 *
 * 已确定：
 * PB1 -> 启动演示（主循环里再按一次 = 本地触发拍照）
 * STM32 -> USART1 -> ESP8266 -> Wi-Fi -> MQTT -> 华为云 IoTDA
 * STM32 -> USART3 -> ESP32-CAM（拍照）
 * 云端命令：control_lid(lid_switch, bin_id)
 *           set_report_interval(interval)
 *           take_photo（无参数）
 * 云端属性：4类垃圾满溢度 + lid_status
 *
 * 【本次修改：接入 ESP32-CAM】
 * 1. 新增 HardWare/ESP32CAM.c，用 USART3 和 ESP32-CAM 通信：
 *      PB10 (USART3_TX) -> ESP32 GPIO13
 *      PB11 (USART3_RX) <- ESP32 GPIO12
 * 2. 【重要】PB11 原来是 Key2，现在让给 USART3，Key.c 里已删除 Key2。
 * 3. 云端 take_photo 命令 / 本地按 PB1 都会触发一次拍照。
 * 4. OLED 第 1 行右侧显示 CAM:OK / CAM:-- 表示 ESP32-CAM 在线与否。
 *
 * 暂未实现：
 * 1. 照片上传到云端（ESP32 端 f103_camera.ino 里留了 TODO）
 * 2. 四类垃圾桶实际传感器（见下面的 DEMO_FILL_LEVEL）
 *
 * 【本次修改：接入 HC-SR501 人体感应模块】
 * 1. 新增 HardWare/HC_SR501.c，PA8 + EXTI8 上升沿中断：
 *      HC-SR501 OUT -> PA8
 *      HC-SR501 VCC -> 逻辑 5V（不是舵机母线）
 * 2. 【重要】原来的 HC_SR501.h 把引脚定义成 PA0，而 PA0 是 1 号桶
 *    （可回收物）舵机的 TIM2_CH1。哪个先初始化，另一个就废掉。
 *    已改为 PA8。
 * 3. 人走近 -> 自动拍照 -> 云端 AI -> 开对应桶盖
 *                   -> AUTO_CLOSE_MS 后自动关盖。
 * 4. OLED 第 3 行右侧显示 PIR 状态：WARM / PIR1 / PIR0。
 * 5. PIR_AUTO_FLOW 设 0 可关掉自动流程，只保留状态显示。
 * ============================================================ */
/* 传感器还没接：先上报一组会缓慢变化的演示值，
 * 方便在华为云 IoTDA 上确认"整条数据链路是通的"。
 * 接上真实传感器后改成 0，并在下面 B 处填自己的满溢度计算。 */
#define DEMO_FILL_LEVEL     1
/* 1 = 启用四路舵机（占 PA0~PA3）；0 = 完全不碰 PA0~PA3，用于对比调试 */
#define SERVO_ENABLE        1
/* 是否需要连上华为云才进主循环：
 *   1 = 正式运行。连不上 ESP8266 就一直重试，不会进主循环。
 *   0 = 离线调试模式。跳过 WiFi/MQTT 连接和属性上报，直接进主循环，
 *       这样只靠 STM32 + ESP32-CAM 就能测舵机、按键、拍照，
 *       不用等 ESP8266 那边调通。
 *       【调摄像头/舵机的时候设成 0，正式跑的时候改回 1】
 *
 * ⚠️ 注意 0 的代价：不连云端，所以云端的命令（control_lid / take_photo）
 *    和设备上报都不工作。但它能让按键、拍照、AI 识别、开盖这些本地
 *    功能立刻可测 —— 而 1 的时候只要 ESP8266 连不上，连主循环都进不去，
 *    按键按了也毫无反应。 */
#define CLOUD_REQUIRED      1

/* ------------------------------------------------------------
 * HC-SR501 人体感应（PA8）
 *
 * 1 = 自动流程：人走近 -> 自动拍照 -> 云端 AI -> 开对应桶盖
 *                   -> AUTO_CLOSE_MS 后自动关盖
 * 0 = 只显示状态，不自动动作（PIR1/PIR0 照常显示）。
 *     现场人流量大、怕评委路过被误触发时，烧这个版本最稳：
 *     拍照仍然只能由 PB1 或云端 take_photo 触发，行为和现在完全一致。
 * ------------------------------------------------------------ */
#define PIR_AUTO_FLOW        1

/* ------------------------------------------------------------
 * 拍照门：三条触发源（PIR / PB1 / 云端 take_photo）共用
 *
 * 【为什么必须统一】之前只有 PIR 那条路有冷却。PB1 连按、云端
 * 循环拍照都没有任何保护，会把 SHOOT 一条条塞进 ESP32 的串口
 * 队列；而 CLASS 消息里没有请求号（`CLASS,<桶号>`），多拍一张
 * 就多一次把 AI 结果对错号、开错桶盖的机会。
 * ------------------------------------------------------------ */

/* 两次拍照之间的最小间隔 */
#define SHOT_MIN_INTERVAL_MS   5000u

/* 一次拍照事务的最长"在飞"时间。
 * ESP32 端 aiClassify() 的 AI_TIMEOUT_MS 是 20 秒，这里留 5 秒余量。
 * 超时只解除在飞状态，不会开盖 —— 迟到的 CLASS 也不会误开。 */
#define SHOT_BUSY_TIMEOUT_MS   25000u

/* ------------------------------------------------------------
 * AI 开盖后的自动关盖
 * ------------------------------------------------------------ */

/* 人不再有动作之后，再等多久关盖。
 * 【别调太小】人还在往桶里扔垃圾时盖子关下来会夹手、夹垃圾。 */
#define AUTO_CLOSE_MS          15000u

/* 开盖的绝对上限：不管有没有在"续期"，到点必关。
 * 防止视场里有背景动静时盖子被无限续期、永远不关。 */
#define AUTO_CLOSE_MAX_MS      60000u

/* ------------------------------------------------------------
 * 人体感应指示灯（PB15）
 *
 *   有人 -> 灯亮；没人 -> 灯灭。
 *   驱动源和 OLED 上的 PIR1/PIR0 是同一个状态，所以"灯"和"屏幕"
 *   永远不会互相矛盾。
 *
 * 【为什么是 PB15，而不是更"顺"的 PB5】
 *   PB5/PB6/PB7 在 Blue Pill 右侧排针上和 OLED 用的 PB8/PB9 挨在一起，
 *   实际装机时那一小段常被 4 针排母或一排杜邦线挡住，插不进去。
 *   PB15 在排针的另一头（右侧最下），离 OLED 那块最远，不会打架。
 *
 * 【PB15 本身干净吗】干净：
 *   · 本工程没有任何文件用过它；
 *   · 不在超声波预留表里（PB12~PB14 / PB0 / PA4~PA7 才是）；
 *   · 不是 JTAG(PB3,PB4,PA15)、不是 USB(PA11,PA12)、不是 SWD(PA13,PA14)；
 *   · 是 FT（5V 容忍），和 PA8 一样。
 *
 * 【为什么不给灯单独开一个 .c 文件】
 *   就几十行，放进 main.c 可以完全不碰 Project.uvprojx。
 *   Keil 开着的时候改工程文件容易被它回写覆盖（上次差点踩到）。
 * ------------------------------------------------------------ */
#define PIR_LAMP_ENABLE       1

/* 1 = 引脚输出高电平时灯亮（灯的另一端接 GND）—— 推荐这种接法
 * 0 = 引脚输出低电平时灯亮（灯的另一端接 3.3V）
 * 接完发现逻辑反了，只改这一个数字就行，不用动电路 */
#define PIR_LAMP_ACTIVE_HIGH  1

/* 【换脚只改这两行】GPIOA/GPIOB，以及 GPIO_Pin_0 ~ GPIO_Pin_15。
 * 换到 PA 口的话，Lamp_Init() 里打开 GPIOB 时钟那句要一起改成 GPIOA。 */
#define PIR_LAMP_PORT         GPIOB
#define PIR_LAMP_PIN          GPIO_Pin_15

/* ------------------------------------------------------------
 * 往 OLED 第 1 行写一整行（固定 16 个字符）
 *
 * 【为什么必须补齐】OLED_ShowString 只覆盖字符串那么长的字符，
 * 后面不会自动清除。所以：
 *      上一次显示： Rep:0058 CAM:OK   （写满了 16 列）
 *      这次写：     Shot FAIL 3        （只有 11 个字符）
 *      屏幕上就变成： Shot FAIL 3M:OK  ← 第 12~15 列残留了上次的 "M:OK"
 *
 * 统一补齐到 16 个字符再写，就不会有残留，也不用整屏 OLED_Clear
 * （整屏清会闪一下）。
 * ------------------------------------------------------------ */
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

/* ------------------------------------------------------------
 * 往 OLED 第 2 行写"4 路桶盖状态 + 摄像头在线状态"（固定 16 字符）
 *
 *    Lid:0000 CAM:OK     ← 前 8 列是桶盖，后 8 列是摄像头
 *
 * 和 ShowLine1() 同样的道理，必须补齐 16 个字符，
 * 否则状态从 "CAM:OK" 变成 "CAM:--" 时会留下上一次的残字。
 * ------------------------------------------------------------ */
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

/* ------------------------------------------------------------
 * 往 OLED 第 3 行右侧写 HC-SR501 的状态（第 13~16 列，固定 4 字符）
 *
 *   WARM = 还在上电屏蔽期（模块上电 30~60 秒内输出不可信）
 *   PIR1 = 检测到有人
 *   PIR0 = 无人
 *
 * 【为什么放第 3 行】第 1 行被拍照结果 / AI 结果 / 上报结果占满 16 列，
 * 第 2 行被 ShowLine2() 的 "Lid:0000 CAM:OK" 占满 16 列，都没有空位了。
 * 第 3 行的 "R:xxxK:xxx" 只用掉第 1~11 列。
 * ------------------------------------------------------------ */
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
/* ------------------------------------------------------------
 * 人体感应指示灯（PB15）
 * ------------------------------------------------------------ */

/**
  * @brief  灯亮/灯灭。
  * @param  On：非 0 = 亮，0 = 灭
  * @retval 无
  */
static void Lamp_Set(uint8_t On)
{
    /* 用 PIR_LAMP_ACTIVE_HIGH 把"高电平亮 / 低电平亮"两种接法统一掉：
     * On 与 ACTIVE_HIGH 同真同假 -> 输出高电平，否则输出低电平 */
    if ((On != 0) == (PIR_LAMP_ACTIVE_HIGH != 0))
    {
        GPIO_SetBits(PIR_LAMP_PORT, PIR_LAMP_PIN);
    }
    else
    {
        GPIO_ResetBits(PIR_LAMP_PORT, PIR_LAMP_PIN);
    }
}

/**
  * @brief  初始化指示灯：PB15 推挽输出，上电先灭。
  * @param  无
  * @retval 无
  */
static void Lamp_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;

    RCC_APB2PeriphClockCmd(RCC_APB2Periph_GPIOB, ENABLE);

    GPIO_InitStructure.GPIO_Pin = PIR_LAMP_PIN;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_Out_PP;
    /* 2MHz 足够点灯；低速档开关噪声更小，也不影响别的脚 */
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_2MHz;
    GPIO_Init(PIR_LAMP_PORT, &GPIO_InitStructure);

    /* 上电先灭：避免复位、下载期间灯莫名其妙一直亮着 */
    Lamp_Set(0);
}
#endif

/* ------------------------------------------------------------
 * 统一拍照门
 *
 * 三条触发源都只能通过 Shot_Request() 发起拍照，间隔和在飞状态
 * 就自然统一了。这两个状态量是文件级 static：主循环里只有一处
 * 调用，不存在重入问题。
 * ------------------------------------------------------------ */
static uint8_t  ShootBusy    = 0;   /* 1 = 有一次拍照事务还没结束 */
static uint8_t  ShootSeen    = 0;   /* 是否已经拍过（让第一次不吃间隔） */
static uint32_t ShootTick    = 0;   /* 本次拍照的起点（算在飞超时） */
static uint32_t LastShotTick = 0;   /* 上次拍照的起点（算最小间隔） */

/**
  * @brief  申请一次拍照。所有触发源都必须走这里。
  * @param  Tick：主循环的软件毫秒计时
  * @retval 1：已把 SHOOT 发出去；0：被拒（正在拍 / 间隔不够 / 串口发失败）
  */
static uint8_t Shot_Request(uint32_t Tick)
{
    /* 第 1 道门：上一条还在飞（等 SHOT / CLASS，或等超时） */
    if (ShootBusy)
    {
        return 0;
    }

    /* 第 2 道门：距上次拍照不足最小间隔。
     * 第一次不受限（ShootSeen=0），否则开机后要空等一个间隔。 */
    if (ShootSeen && ((Tick - LastShotTick) < SHOT_MIN_INTERVAL_MS))
    {
        return 0;
    }

    /* 串口没发出去也算失败，不要占着"在飞"状态 */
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

/**
  * @brief  结束一次拍照事务，放开拍照门。
  *         三个出口：收到 CLASS（正常结束）、拍照失败（FAIL）、
  *         超过 SHOT_BUSY_TIMEOUT_MS（AI 那边丢了消息）。
  * @param  无
  * @retval 无
  */
static void Shot_Finish(void)
{
    ShootBusy = 0;
}

int main(void)
{
    uint8_t KeyNum;
    uint8_t i;
    uint8_t LidStatus;              /* 汇总桶盖状态：有一个开着就是 1 */
    uint8_t LidMask = 0;            /* 4 路桶盖状态位，bit0=1 号桶 ...
                                     * 【为什么要给初值】下面 A6 段（摄像头
                                     * 在线状态变化时重画第 2 行）会在 C 段
                                     * 算出 LidMask 之前就用到它，不清零的话
                                     * 第一轮会把栈上的垃圾值画到第 2 行上 */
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
    /* 先把四路 PWM 起来并把桶盖摆到关盖位置，再等按键
     * （上电就定位，避免舵机停在上电时的随机位置） */
    Servo_Init();
#endif
    Key_Init();
    OLED_Init();
    USART1_Init();
    ESP_Init();
    /* ESP32-CAM 走 USART3，和 ESP8266 的 USART1 互不干扰 */
    ESP32CAM_Init();
    /* HC-SR501 走 PA8 + EXTI8。
     * 【顺序要求】必须放在 USART1_Init() 之后：中断优先级分组
     * （NVIC_PriorityGroup_2）是在 USART1_Init() 里设的。 */
    HC_SR501_Init();
#if PIR_LAMP_ENABLE
    /* 人体感应指示灯：PB15。放在 HC_SR501_Init() 之后只是为了让
     * "传感器 + 指示灯"两件事在一起，没有时序依赖。 */
    Lamp_Init();
#endif
    OLED_Clear();
    OLED_ShowString(1, 1, "Starting...");
    /* ========================================================
     * 1. 上电自动启动（不再等待按 PB1）
     *    【为什么改】原来必须按一下 PB1 才往下走。比赛现场一旦断电
     *    重启，没人按的话程序就一直停在那一屏，云端始终离线、
     *    一条数据都没有。现在改成上电停 1 秒就直接连网；
     *    PB1 仍然保留主循环里"手动拍一张"的功能。
     *    等待期间照样收串口，避免 ESP8266 的启动日志把接收缓冲撑满。
     * ======================================================== */
    for (i = 0; i < 10u; i++)
    {
        ESP_ProcessIncoming();
        Delay_ms(100);
    }
    /* ========================================================
     * 2. 启动 ESP8266 + 连接WiFi + 连接MQTT云端
     *    失败不再死循环，提示 2 秒后自动重试
     *    CLOUD_REQUIRED=0 时整段跳过，直接进主循环做离线调试
     * ======================================================== */
#if CLOUD_REQUIRED
    OLED_Clear();
    OLED_ShowString(1, 1, "WiFi starting...");
    while (!ESP_Start())
    {
        /* 连不上就做一次分步自检，把"卡在哪一步"直接显示出来，
         * 不用靠猜（每步结果会停几秒，看完自己继续重试） */
        NetCheck_Run();

        OLED_Clear();
        OLED_ShowString(1, 1, "Connect failed");
        OLED_ShowString(2, 1, "Retry in 2s...");
        /* 等待期间也要收串口，避免 ESP8266 打印的数据把接收缓冲撑满 */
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
    /* 离线调试模式：不连 WiFi、不上报，只跑本地功能
     * （舵机 / 按键 / 摄像头），用来把硬件链路先验证通 */
    OLED_Clear();
    OLED_ShowString(1, 1, "Offline mode");
    OLED_ShowString(2, 1, "Cloud disabled");
    Delay_ms(800);
#endif
    /* 让第一次上报在进入主循环后马上发生 */
    Tick = Cloud_GetReportInterval();
    LastReportTick = 0;
    /* ========================================================
     * 3. 主循环：处理云端命令 + 定时上报属性
     * ======================================================== */
    while (1)
    {
        /* A0. 网络看护：链路一断就地恢复，不等下一次上报才发现。
         * 【为什么放在最前面】恢复要花几秒到十几秒，越早开始，演示时
         * 云端的空窗越短；而且恢复过程中照样在收串口，不会把模块刚
         * 吐出来的数据憋在环形缓冲里。
         * 正常在线时这里只读两个标志位，几乎不花时间。
         * 【分级】ESP_Recover() 内部是"只重建 MQTT -> 重连 WiFi ->
         * 硬复位模块"逐级升级，能软恢复就不会去动复位脚。 */
        if (!ESP_LinkOk())
        {
            sprintf(PhotoMsg, "Net lost");
            ShowLine1(PhotoMsg);
            PhotoMsgShow = 0;

            if (ESP_Recover())
            {
                sprintf(PhotoMsg, "Net back");
                ShowLine1(PhotoMsg);
                /* 恢复成功后立刻补一条上报：既让 OLED 上的 C:ER 尽快变回
                 * C:OK，也顺便确认"云端这条链路真的通了"，而不是只看
                 * Wi-Fi 连回来了就以为完事（模块重启后 MQTT 是不会自己
                 * 回来的，必须重新配置 + 连接 + 订阅）。 */
                LastReportTick = Tick - Cloud_GetReportInterval();
            }
            else
            {
                sprintf(PhotoMsg, "Net retry");
                ShowLine1(PhotoMsg);
                /* 这一轮没救回来：歇 2 秒再试，别把主循环卡成死循环，
                 * 否则按键和摄像头也跟着停摆 */
                Delay_ms(2000);
            }
        }

        /* A. 处理云端下发命令
         *    control_lid(lid_switch, bin_id)
         *        -> 按 bin_id 单独驱动 1~4 号舵机（Cloud.c 里执行）
         *    set_report_interval(interval)
         *        -> 改下面的上报周期
         *    take_photo
         *        -> 通过 USART3 让 ESP32-CAM 拍一张（Cloud.c 里执行） */
        ESP_ProcessIncoming();
        Cloud_ProcessPendingCommand();
        /* A2. 收 ESP32-CAM 回来的数据（READY / PONG / SHOT,xxx / FAIL,x） */
        ESP32CAM_ProcessIncoming();
        /* 心跳：超过 15 秒没收到 ESP32 任何回复，CAM:OK 会自动变回 CAM:-- */
        ESP32CAM_Tick();
        /* ====================================================
         * A2.5 HC-SR501 人体感应
         *
         * 只负责产生"有人刚出现"这一个事件，和按 PB1 是等价的触发源。
         * 为什么不直接拿它开盖：PIR 只知道"有东西在动"，不知道是垃圾
         * 还是路过的人，必须走完 拍照 -> AI -> 开对应桶盖 这条链。
         * ==================================================== */
        HC_SR501_Tick(Tick);

#if PIR_AUTO_FLOW
        if (HC_SR501_PopTrigger())
        {
            /* 被拒时静默丢弃：人根本不知道有这回事，提示反而奇怪
             * （事件已经取走，不会堆积） */
            if (Shot_Request(Tick))
            {
                sprintf(PhotoMsg, "Person! Shoot");
                ShowLine1(PhotoMsg);
                PhotoMsgShow = 1;
                PhotoMsgTick = Tick;
            }
        }
#else
        /* PIR_AUTO_FLOW=0：只显示状态，不自动拍照。
         * 触发事件仍然要取走，否则标志会一直挂着。 */
        HC_SR501_PopTrigger();
#endif

        /* A2.7 在飞超时：SHOT / CLASS 丢了也不能一直占着拍照门，
         * 否则这一整场下来只能拍到第一张 */
        if (ShootBusy && ((Tick - ShootTick) >= SHOT_BUSY_TIMEOUT_MS))
        {
            Shot_Finish();
        }

        /* A2.8 云端 take_photo 的请求
         *    Cloud.c 收到命令后只置一个标志（见 Cloud_PopShotRequest），
         *    真正发不发由这里的拍照门决定 —— 这样三条触发源共用一套
         *    间隔规则，不会出现"命令一到就拍"绕过保护的情况。 */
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

        /* 遍历 4 个桶，处理"AI 开过的盖"何时关。
         *
         * 两条终止条件，任一条成立就关：
         *   1. 距上次"续期"满 AUTO_CLOSE_MS    —— 正常的"人走了就关"
         *   2. 距开盖时刻满 AUTO_CLOSE_MAX_MS  —— 兜底上限
         *
         * 【为什么能"续期"】PIR 检测不到静止的人，但人在投放垃圾时
         * 一定在动。只要此刻 PIR 还在报"有人"，就把计时起点往后推，
         * 效果就是"人还在动，盖子就一直开着"，比固定延时自然。
         * 【为什么还要上限】视场里如果有背景动静（空调风、走廊人影），
         * 续期会永远成立，盖子就再也关不上了。 */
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
         * 不用等每 10 秒的整屏重画。
         * 2 = WARM（上电屏蔽期），1 = 有人，0 = 无人 */
        PirState = (uint8_t)(HC_SR501_IsWarmingUp() ? 2u :
                             (HC_SR501_IsPresent() ? 1u : 0u));

        if (PirState != PirShown)
        {
            PirShown = PirState;
            ShowPirState();
#if PIR_LAMP_ENABLE
            /* 屏蔽期不算"有人"：这段时间模块输出是乱的，
             * 点灯只会让人误以为已经可以用了 */
            Lamp_Set(PirState == 1u);
#endif
        }
        /* A3. 主循环里再按一次 PB1 = 本地手动拍一张，方便脱离云端调试
         *     （Key_GetNum 内部有 200ms 消抖延时，按下时才阻塞）
         *     按下后先显示 Shooting...，用来看"按键和发送"这一环通不通：
         *       · 变成了 Shot:xxx / Shot FAIL n -> 按键好的，ESP32 也回话了
         *       · 3 秒后自己变回去、中间没有 Shot:xxx -> 按键好的，
         *         但 ESP32 没回话（线路或模块的问题）
         *       · 连 Shooting... 都不出现 -> 按键或主循环有问题 */
        KeyNum = Key_GetNum();
        if (KeyNum == 1)
        {
            /* 【必须给反馈】被拍照门拒掉时如果什么都不显示，
             * 会以为按键坏了，然后一直按 */
            sprintf(PhotoMsg,
                    Shot_Request(Tick) ? "Shooting..." : "Busy, wait");

            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }
        /* A4. 每 5 秒给 ESP32-CAM 发一次 PING，用于判断它还在不在
         *     Tick 的单位是毫秒（每轮 +10） */
        if ((Tick - LastPingTick) >= 5000)
        {
            LastPingTick = Tick;
            ESP32CAM_Ping();
        }
        /* A5. 处理拍照结果，在 OLED 第 1 行临时提示 3 秒 */
        PhotoEvent = ESP32CAM_PopEvent();
        if (PhotoEvent == 1)
        {
            /* 第三段是 ESP32 报回来的上传结果：
             *   "Shot:5849 B"   只拍了照（ESP32 端没开上传）
             *   "Shot:5849 UP"  拍到并且已上传到电脑/云端
             *   "Shot:5849 ERR" 拍到了但上传失败 */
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
            /* 拍照失败，放开拍照门：否则要等到 25 秒超时才恢复 */
            Shot_Finish();

            /* 把 ESP32 报的错误码一起显示出来，否则只能看到"失败"
             * 1 = 摄像头没初始化   2 = 取帧失败   3 = 上电初始化失败 */
            sprintf(PhotoMsg, "Shot FAIL %u",
                    (unsigned)ESP32CAM_GetFailCode());
            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }
        /* A5b. 云端 AI 分类结果：开对应的桶盖 + 在 OLED 上显示类别
         *      （和上面的拍照结果是两条独立的事件线，一次拍照会
         *        先回 SHOT 再回 CLASS） */
        if (ESP32CAM_PopClassEvent(&AiBin))
        {
            if ((AiBin >= 1u) && (AiBin <= CLOUD_BIN_COUNT))
            {
                /* 开这个桶的盖。走 Cloud_OpenLidAuto 是为了让桶盖
                 * 状态表同步，云端上报的 lid_status 才和实际一致。 */
                Cloud_OpenLidAuto(AiBin);

                /* 【所有 AI 开盖都登记自动关】不再区分这次拍照是谁触发的。
                 * 唯一不登记的是云端 control_lid —— 那是遥控指令，
                 * 什么时候关由云端决定，程序不插手。
                 *
                 * 之前这里有个 if (AutoBusy) 判断，后果是"PB1 和云端
                 * take_photo 开的盖永远不会关"，四个桶会越开越多。 */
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
                /* 0 = AI 没认出来 / 服务不可用，不开盖，只提示 */
                sprintf(PhotoMsg, "AI: FAIL");
            }

            /* 不管 AI 认不认识，一次拍照事务到此结束，放开拍照门 */
            Shot_Finish();

            ShowLine1(PhotoMsg);
            PhotoMsgShow = 1;
            PhotoMsgTick = Tick;
        }
        /* 提示满 3 秒（3000ms）后把第 1 行恢复成上报计数 + 摄像头状态 */
        if (PhotoMsgShow && ((Tick - PhotoMsgTick) >= 3000))
        {
            PhotoMsgShow = 0;
            sprintf(PhotoMsg, "Rep:%-4u %s",
                    (unsigned)ReportCount,
                    ESP32CAM_IsReady() ? "CAM:OK" : "CAM:--");
            ShowLine1(PhotoMsg);
        }
        /* A6. 摄像头在线状态一变就立刻刷新第 2 行，不用等下一次整屏刷新
         *     （CAM 状态已经挪到第 2 行末尾，第 1 行留给上云结果） */
        if (LastCamReady != ESP32CAM_IsReady())
        {
            LastCamReady = ESP32CAM_IsReady();
            ShowLine2(LidMask);
        }
        /* B. TODO：读取四类垃圾桶传感器，算出真实满溢度（0~100） */
#if DEMO_FILL_LEVEL
        /* 演示值：每次上报换一组数，方便在云端看到数据在变 */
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
        /* C. 把 4 路桶盖状态打包成一个位掩码，并读汇总状态 */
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
        /* D. 按云端设定的周期上报属性（默认 10 秒）
         *    CLOUD_REQUIRED=0 时不联网，改成每 10 秒纯刷一次屏，
         *    这样离线也能看到满溢度和桶盖状态 */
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
            /* 把发布结果记下来，OLED 第 1 行要显示出来。
             * 以前这里直接把返回值丢掉，上报失败也完全无声，
             * 排查的时候没有任何线索（"在线但云端一条数据都没有"就卡在这）。 */
            UpResult = Cloud_ReportTrashProperties(
                Recyclable,
                Kitchen,
                Other,
                Hazardous,
                LidStatus
            ) ? 1u : 2u;
#endif
            ReportCount++;
            /* 每刷新一次重画一下 OLED
             * 注意：联网时上报本身是阻塞的（要等 ESP8266 回 OK），
             *       所以实际周期会比设定值稍长一点，以后换成
             *       非阻塞发送就准确了。 */
            OLED_Clear();
            /* 整屏清过了，第 3 行右侧的 PIR 状态被擦掉了，
             * 下一轮 A2.5 那段会重新写回去 */
            PirShown = 0xFF;
            /* 第 1 行：上报次数 + 上云结果
             *   C:OK = 这条属性确实交给 ESP8266 发出去了
             *   C:ER = 发布失败（模块回 ERROR 或超时）
             *   C:-- = 还没上报过（刚开机，或者离线调试模式）
             * （此刻如果在提示拍照结果，就显示拍照结果，别被盖掉） */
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
