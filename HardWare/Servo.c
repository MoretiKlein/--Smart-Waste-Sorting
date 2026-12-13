#include "stm32f10x.h"
#include "PWM.h"
#include "Servo.h"
#include "Delay.h"

/* ============================================================
 * Servo.c
 * 四路舵机（垃圾桶桶盖）驱动
 * ------------------------------------------------------------
 * PWM 由 PWM.c 的 TIM2 提供：
 *   72MHz / 72 = 1MHz 计数，ARR = 20000-1 -> 20ms 周期
 *   CCR = 500  -> 0.5ms -> 0°
 *   CCR = 2000 -> 2.0ms -> 135°
 *   CCR = 2500 -> 2.5ms -> 180°（关盖）
 *
 * 【开盖方向】以"四个桶全部关盖"的位置为基准，开盖要顺时针转 90°。
 *         原来写的是 关盖 0° / 开盖 90°，实际转出来是逆时针 90°（方向反了）；
 *         0° 是舵机行程下限、没法再往反方向转，所以把整张标定表镜像：
 *            关盖 180°  ->  开盖 90°   —— 同样是 90°，但方向反过来了。
 *
 * 【标定】不同垃圾桶的机械结构不一样，开盖/关盖需要的角度也不同，
 *         直接改下面两张表即可，下标 0 对应 1 号桶。
 *         例如 2 号桶装上后是反的，就把该桶两个角度都镜像成 180°-原值。
 *
 * 【注意】舵机是堵转电流很大的器件，四路同时动会拉低 5V，
 *         如果出现复位/抖动，请给舵机单独供电并与单片机共地。
 * ============================================================ */

/* 每个桶"关盖"时对应的舵机角度（下标 0~3 即 1~4 号桶）
 * 【基准】180° 是四个桶的关盖位置，开盖从它顺时针转到 90° */
static const float Servo_CloseAngle[SERVO_COUNT] =
{
    170.0f, 160.0f, 170.0f, 170.0f
};

/* 每个桶"开盖"时对应的舵机角度（下标 0~3 即 1~4 号桶）
 * 【方向】180° -> 90°：顺时针 90° */
//修改，使理论值和现实舵机角度相匹配
static const float Servo_OpenAngle[SERVO_COUNT] =
{
    80.0f, 70.0f, 80.0f, 90.0f
};

/* 记录每路当前角度，方便上位机/OLED 查询 */
static float Servo_CurrentAngle[SERVO_COUNT] =
{
    180.0f, 180.0f, 180.0f, 180.0f
};

/* ------------------------------------------------------------
 * 把角度限制在 0~180，避免云端下发非法值把舵机顶到死点
 * ------------------------------------------------------------ */
static float Servo_LimitAngle(float Angle)
{
    if (Angle < 0.0f)
    {
        return 0.0f;
    }
    if (Angle > 180.0f)
    {
        return 180.0f;
    }
    return Angle;
}

/* ------------------------------------------------------------
 * 初始化：PWM + 四路全部关盖
 * ------------------------------------------------------------ */
void Servo_Init(void)
{
    uint8_t i;

    PWM_Init();

    for (i = 0; i < SERVO_COUNT; i++)
    {
        Servo_CurrentAngle[i] = Servo_CloseAngle[i];
    }

    Servo_CloseAll();
}

/* ------------------------------------------------------------
 * 通用角度设置
 *   BinID : 1~4
 *   Angle : 0~180
 * ------------------------------------------------------------ */
void Servo_SetAngle(uint8_t BinID, float Angle)
{
    uint16_t Compare;

    if ((BinID < 1u) || (BinID > SERVO_COUNT))
    {
        return;
    }

    Angle = Servo_LimitAngle(Angle);

    /* 0°->500, 180°->2500，即 0.5ms~2.5ms */
    Compare = (uint16_t)(Angle / 180.0f * 2000.0f + 500.0f);

    switch (BinID)
    {
        case 1:
            PWM_SetCompare1(Compare);
            break;

        case 2:
            PWM_SetCompare2(Compare);
            break;

        case 3:
            PWM_SetCompare3(Compare);
            break;

        case 4:
            PWM_SetCompare4(Compare);
            break;

        default:
            return;
    }

    Servo_CurrentAngle[BinID - 1u] = Angle;
}

/* ------------------------------------------------------------
 * 桶盖开关：Open 非 0 表示开盖，0 表示关盖
 * ------------------------------------------------------------ */
void Servo_SetLidState(uint8_t BinID, uint8_t Open)
{
    if ((BinID < 1u) || (BinID > SERVO_COUNT))
    {
        return;
    }

    if (Open)
    {
        Servo_SetAngle(BinID, Servo_OpenAngle[BinID - 1u]);
    }
    else
    {
        Servo_SetAngle(BinID, Servo_CloseAngle[BinID - 1u]);
    }
}

void Servo_OpenLid(uint8_t BinID)
{
    Servo_SetLidState(BinID, 1);
}

void Servo_CloseLid(uint8_t BinID)
{
    Servo_SetLidState(BinID, 0);
}

void Servo_CloseAll(void)
{
    uint8_t i;

    for (i = 1u; i <= SERVO_COUNT; i++)
    {
        Servo_CloseLid(i);

        /* 【为什么要延时】四个舵机同时启动的话，电流会叠加
         * （每个 200~700mA，堵转能到 1A），把供电电压瞬间拉垮，
         * 表现就是"四路一起动的时候整机断电、然后又自己恢复"。
         *
         * 错开 300ms 一个个来，峰值电流降到大约 1/4。
         * 演示时几乎看不出区别（多花 1 秒而已）。 */
        if (i < SERVO_COUNT)
        {
            Delay_ms(SERVO_STAGGER_MS);
        }
    }
}

/* ------------------------------------------------------------
 * 单路调试接口
 * ------------------------------------------------------------ */
void Servo_SetAngle_1(float Angle)
{
    Servo_SetAngle(1u, Angle);
}

void Servo_SetAngle_2(float Angle)
{
    Servo_SetAngle(2u, Angle);
}

void Servo_SetAngle_3(float Angle)
{
    Servo_SetAngle(3u, Angle);
}

void Servo_SetAngle_4(float Angle)
{
    Servo_SetAngle(4u, Angle);
}

float Servo_GetAngle(uint8_t BinID)
{
    if ((BinID < 1u) || (BinID > SERVO_COUNT))
    {
        return 0.0f;
    }

    return Servo_CurrentAngle[BinID - 1u];
}
