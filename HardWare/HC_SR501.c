#include "HC_SR501.h"

/* HC-SR501 人体红外感应模块驱动（STM32 侧）。
 * 主循环会被 AT 指令阻塞数秒，轮询会漏掉整个脉冲，所以边沿捕获放 EXTI8 中断。
 * 消抖、上电屏蔽、冷却、过期判断都在 HC_SR501_Tick() 里做，中断只置标志。
 * 触发时要求引脚仍为高（前提 Tx 延时调到 10~20 秒），否则按过期丢弃。 */

/* EXTI 中断里置 1、主循环取走后清 0。必须 volatile，否则编译器会缓存读取。 */
static volatile uint8_t HcSr501_Edge = 0;

static uint8_t  HcSr501_Stable   = 0;   /* 消抖后的状态：1 = 有人 */
static uint8_t  HcSr501_Counter  = 0;
static uint8_t  HcSr501_TrigFlag = 0;   /* 待取走的触发事件 */
static uint8_t  HcSr501_TrigSeen = 0;   /* 第一次触发不吃冷却 */
static uint8_t  HcSr501_Warming  = 1;   /* 1 = 上电屏蔽期 */
static uint8_t  HcSr501_BaseSet  = 0;
static uint32_t HcSr501_BaseTick = 0;
static uint32_t HcSr501_LastTrig = 0;

/**
  * @brief  初始化 HC-SR501：PA8 下拉输入 + EXTI8 上升沿中断。
  */
void HC_SR501_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;
    EXTI_InitTypeDef EXTI_InitStructure;
    NVIC_InitTypeDef NVIC_InitStructure;

    /* AFIO 时钟必须开，否则 GPIO_EXTILineConfig() 无效。 */
    RCC_APB2PeriphClockCmd(HC_SR501_GPIO_CLK | RCC_APB2Periph_AFIO, ENABLE);

    /* PA8 配成下拉输入：模块没接或线松时读到 0，不会误判为一直有人。 */
    GPIO_InitStructure.GPIO_Pin   = HC_SR501_GPIO_PIN;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_InitStructure.GPIO_Mode  = GPIO_Mode_IPD;
    GPIO_Init(HC_SR501_GPIO_PORT, &GPIO_InitStructure);

    /* PA8 -> EXTI8，上升沿触发：上升沿 = 人刚出现，下降沿只是模块延时到期。 */
    GPIO_EXTILineConfig(GPIO_PortSourceGPIOA, GPIO_PinSource8);

    EXTI_InitStructure.EXTI_Line    = EXTI_Line8;
    EXTI_InitStructure.EXTI_Mode    = EXTI_Mode_Interrupt;
    EXTI_InitStructure.EXTI_Trigger = EXTI_Trigger_Rising;
    EXTI_InitStructure.EXTI_LineCmd = ENABLE;
    EXTI_Init(&EXTI_InitStructure);

    /* EXTI 线 5~9 共用 EXTI9_5_IRQn，优先级放到最低（3/3），不抢串口接收中断。
     * 优先级分组在 USART1_Init() 里设置，本函数必须在它之后调用。 */
    NVIC_InitStructure.NVIC_IRQChannel                   = EXTI9_5_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 3;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority        = 3;
    NVIC_InitStructure.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&NVIC_InitStructure);
}

/**
  * @brief  EXTI 线 5~9 中断服务函数（PA8 走线 8）：只置标志、清挂起位。
  */
void EXTI9_5_IRQHandler(void)
{
    if (EXTI_GetITStatus(EXTI_Line8) != RESET)
    {
        HcSr501_Edge = 1;

        /* 必须清挂起位，否则会反复进中断 */
        EXTI_ClearITPendingBit(EXTI_Line8);
    }
}

/**
  * @brief  读一次原始电平，不消抖：1 = 有人，0 = 无人。
  */
uint16_t HC_SR501_GetData(void)
{
    return GPIO_ReadInputDataBit(HC_SR501_GPIO_PORT, HC_SR501_GPIO_PIN);
}

/**
  * @brief  主循环每轮调一次：取中断标志、上电屏蔽、消抖、过期与冷却判断。
  *         Tick 为 main.c 的软件毫秒计时，每轮 +10。
  */
void HC_SR501_Tick(uint32_t Tick)
{
    uint8_t PinHigh;
    uint8_t Edge;

    /* 第一次调用时记下起点，主循环拿不到"绝对时间" */
    if (!HcSr501_BaseSet)
    {
        HcSr501_BaseSet  = 1;
        HcSr501_BaseTick = Tick;
    }

    /* 屏蔽期里也要取走标志，否则屏蔽期一结束就会冒出一个过期触发。 */
    Edge = HcSr501_Edge;
    HcSr501_Edge = 0;

    if (HcSr501_Warming)
    {
        if ((Tick - HcSr501_BaseTick) >= HC_SR501_WARMUP_MS)
        {
            HcSr501_Warming = 0;
            HcSr501_Counter = 0;
            HcSr501_Stable  = 0;
        }
        else
        {
            HcSr501_Counter = 0;
            HcSr501_Stable  = 0;
            return;                 /* 屏蔽期内的边沿直接丢弃 */
        }
    }

    PinHigh = (HC_SR501_GetData() != 0);

    if (PinHigh)
    {
        if (HcSr501_Counter < HC_SR501_CONFIRM_COUNT)
        {
            HcSr501_Counter++;
        }
    }
    else
    {
        HcSr501_Counter = 0;
    }

    if (HcSr501_Counter >= HC_SR501_CONFIRM_COUNT)
    {
        HcSr501_Stable = 1;
    }
    else if (HcSr501_Counter == 0)
    {
        HcSr501_Stable = 0;
    }

    if (Edge)
    {
        /* 冷却期内丢弃，避免模块重复脉冲连续触发 */
        if ((!HcSr501_TrigSeen) ||
            ((Tick - HcSr501_LastTrig) >= HC_SR501_COOLDOWN_MS))
        {
            /* 主循环可能被 AT 指令阻塞数秒，人已走时再拍就是空桶、会开错盖子，
             * 所以要求此刻引脚仍为高（前提 Tx 延时调到 10~20 秒）。 */
            if (PinHigh)
            {
                HcSr501_TrigSeen = 1;
                HcSr501_LastTrig = Tick;
                HcSr501_TrigFlag = 1;
            }
        }
    }
}

/**
  * @brief  消抖后的当前状态：1 = 有人，0 = 无人。
  */
uint8_t HC_SR501_IsPresent(void)
{
    return HcSr501_Stable;
}

/**
  * @brief  是否还在上电屏蔽期：1 = 是（OLED 显示 WARM）。
  */
uint8_t HC_SR501_IsWarmingUp(void)
{
    return HcSr501_Warming;
}

/**
  * @brief  取一次"有人刚出现"事件，取完自动清零：1 = 有新触发，0 = 没有。
  */
uint8_t HC_SR501_PopTrigger(void)
{
    if (HcSr501_TrigFlag)
    {
        HcSr501_TrigFlag = 0;
        return 1;
    }

    return 0;
}
