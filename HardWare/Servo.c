#include "stm32f10x.h"
#include "PWM.h"
#include "Servo.h"
#include "Delay.h"

/* Servo.c —— 四路舵机（垃圾桶桶盖）驱动，PWM 由 PWM.c 的 TIM2 提供。
 * 72MHz / 72 = 1MHz 计数，ARR = 20000-1 -> 20ms 周期；
 * CCR 500 -> 0.5ms -> 0°，CCR 2500 -> 2.5ms -> 180°。
 * 关盖到开盖转 90°（标称 180° -> 90°），各桶实际角度见下方两张标定表。
 * 四路同时动作电流叠加会拉低 5V，建议舵机单独供电并与单片机共地。 */

/* 各桶关盖角度（下标 0~3 即 1~4 号桶，基准 180°） */
static const float Servo_CloseAngle[SERVO_COUNT] =
{
    170.0f, 160.0f, 170.0f, 170.0f
};

/* 各桶开盖角度：从关盖位置顺时针转 90° */
static const float Servo_OpenAngle[SERVO_COUNT] =
{
    80.0f, 70.0f, 80.0f, 90.0f
};

/* 每路最近一次下发的角度，供上位机/OLED 查询 */
static float Servo_CurrentAngle[SERVO_COUNT] =
{
    180.0f, 180.0f, 180.0f, 180.0f
};

/** @brief 把角度限制在 0~180，避免云端下发非法值顶到死点 */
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

/** @brief 初始化 PWM，并把四路全部摆到关盖角度 */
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

/** @brief 设置某一路角度：BinID 1~4，Angle 0~180 */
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

/** @brief 桶盖开关：Open 非 0 开盖，0 关盖 */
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

        /* 四路同时启动电流叠加会拉低 5V，错开 SERVO_STAGGER_MS 逐个动作 */
        if (i < SERVO_COUNT)
        {
            Delay_ms(SERVO_STAGGER_MS);
        }
    }
}

/* 单路调试接口 */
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
