#include "HC_SR501.h"

/* ============================================================
 * HC-SR501 人体红外感应模块驱动（STM32 侧）
 * ============================================================
 * 【设计要点】
 *   1. 边沿捕获放在 EXTI8 中断里 —— 主循环会被 AT 指令阻塞好几秒，
 *      轮询会漏掉落在盲区里的整个触发脉冲。
 *   2. 消抖 / 上电屏蔽 / 冷却 / 过期判断全部放在主循环的
 *      HC_SR501_Tick() 里 —— 中断里只置一个标志，尽量短。
 *   3. "过期判断"：中断记下了边沿，但主循环恢复时可能人已经走了。
 *      这时如果还去拍照，拍到的是空桶，AI 会瞎猜一个类别，直接
 *      开错盖子。所以处理触发时要求"此刻引脚仍为高"，宁可丢掉这次。
 *      前提是模块 Tx 延时调到 10~20 秒（见 HC_SR501.h 的说明）。
 *
 * 状态量全部是 static，Tick 只在主循环里调用，ISR 只碰 volatile 的
 * HcSr501_Edge 一个字节（单字节读写是原子的，不需要关中断）。
 * ============================================================ */

/* EXTI 中断里置 1、主循环里取走后清 0。
 * 【必须 volatile】否则编译器会把主循环里的读取优化成一个寄存器缓存，
 * 中断改了也看不见。 */
static volatile uint8_t HcSr501_Edge = 0;

static uint8_t  HcSr501_Stable   = 0;   /* 消抖后的稳定状态：1 = 有人 */
static uint8_t  HcSr501_Counter  = 0;   /* 连续高电平计数 */
static uint8_t  HcSr501_TrigFlag = 0;   /* 待取走的触发事件 */
static uint8_t  HcSr501_TrigSeen = 0;   /* 是否触发过（让第一次不吃冷却） */
static uint8_t  HcSr501_Warming  = 1;   /* 1 = 还在上电屏蔽期 */
static uint8_t  HcSr501_BaseSet  = 0;   /* 是否已经记录过起始 Tick */
static uint32_t HcSr501_BaseTick = 0;
static uint32_t HcSr501_LastTrig = 0;

/**
  * @brief  初始化 HC-SR501：PA8 下拉输入 + EXTI8 上升沿中断。
  * @param  无
  * @retval 无
  */
void HC_SR501_Init(void)
{
    GPIO_InitTypeDef GPIO_InitStructure;
    EXTI_InitTypeDef EXTI_InitStructure;
    NVIC_InitTypeDef NVIC_InitStructure;

    /* AFIO 时钟必须开，否则 GPIO_EXTILineConfig() 写不进去。
     * GPIOA 的时钟虽然别处已经开过，这里再开一次无害，保证本模块
     * 不依赖调用顺序。 */
    RCC_APB2PeriphClockCmd(HC_SR501_GPIO_CLK | RCC_APB2Periph_AFIO, ENABLE);

    /* ---- 1. PA8 配成下拉输入 ----
     * 【为什么是下拉】模块没接 / 杜邦线松了的时候读到 0，
     * 不会因为引脚浮空被当成"一直有人"而疯狂触发。 */
    GPIO_InitStructure.GPIO_Pin   = HC_SR501_GPIO_PIN;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_50MHz;
    GPIO_InitStructure.GPIO_Mode  = GPIO_Mode_IPD;
    GPIO_Init(HC_SR501_GPIO_PORT, &GPIO_InitStructure);

    /* ---- 2. PA8 -> EXTI8，上升沿触发 ----
     * 用上升沿（而不是双边沿）是因为"有人刚出现"就是一次上升沿；
     * 下降沿只是模块延时到期，对我们没意义。 */
    GPIO_EXTILineConfig(GPIO_PortSourceGPIOA, GPIO_PinSource8);

    EXTI_InitStructure.EXTI_Line    = EXTI_Line8;
    EXTI_InitStructure.EXTI_Mode    = EXTI_Mode_Interrupt;
    EXTI_InitStructure.EXTI_Trigger = EXTI_Trigger_Rising;
    EXTI_InitStructure.EXTI_LineCmd = ENABLE;
    EXTI_Init(&EXTI_InitStructure);

    /* ---- 3. NVIC ----
     * EXTI 线 5~9 共用 EXTI9_5_IRQn。
     * 优先级放到最低（抢占 3 / 子 3）：它只是记一个标志，
     * 绝不能去抢 USART1（抢占 1）和 USART3（抢占 2）的接收中断，
     * 否则串口会丢字节。
     * 注意：优先级分组是 USART1_Init() 里设的 NVIC_PriorityGroup_2，
     * 所以本函数要在 USART1_Init() 之后调用。 */
    NVIC_InitStructure.NVIC_IRQChannel                   = EXTI9_5_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 3;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority        = 3;
    NVIC_InitStructure.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&NVIC_InitStructure);
}

/**
  * @brief  EXTI 线 5~9 的中断服务函数（PA8 走的是线 8）。
  *         这里只做两件事：置一个标志、清中断挂起位。
  *         所有判断都留给主循环，避免在中断里做耗时逻辑。
  * @param  无
  * @retval 无
  */
void EXTI9_5_IRQHandler(void)
{
    if (EXTI_GetITStatus(EXTI_Line8) != RESET)
    {
        HcSr501_Edge = 1;

        /* 【必须清】不清的话中断会一直反复进，主循环永远出不来 */
        EXTI_ClearITPendingBit(EXTI_Line8);
    }
}

/**
  * @brief  读一次原始电平，不做任何消抖。
  * @param  无
  * @retval 1：OUT 为高（有人）；0：OUT 为低（无人）
  */
uint16_t HC_SR501_GetData(void)
{
    return GPIO_ReadInputDataBit(HC_SR501_GPIO_PORT, HC_SR501_GPIO_PIN);
}

/**
  * @brief  主循环每轮调一次。做四件事：
  *           1. 取走中断标志
  *           2. 上电屏蔽期（模块上电 30~60 秒内输出乱跳）
  *           3. 过期判断 + 冷却判断 -> 产生触发事件
  *           4. 更新"当前有人/无人"状态（给 OLED 用）
  * @param  Tick：主循环的软件毫秒计时（main.c 里的 Tick，每轮 +10）
  * @retval 无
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

    /* ---- 1. 先取走中断标志 ----
     * 屏蔽期里也要取走，否则标志会一直挂着，屏蔽期一结束立刻
     * 蹦出来一个"过期触发"。 */
    Edge = HcSr501_Edge;
    HcSr501_Edge = 0;

    /* ---- 2. 上电屏蔽期 ---- */
    if (HcSr501_Warming)
    {
        if ((Tick - HcSr501_BaseTick) >= HC_SR501_WARMUP_MS)
        {
            HcSr501_Warming = 0;
            HcSr501_Counter = 0;
            HcSr501_Stable  = 0;    /* 屏蔽期结束，从干净状态开始 */
        }
        else
        {
            HcSr501_Counter = 0;
            HcSr501_Stable  = 0;
            return;                 /* 屏蔽期内的 Edge 已经取走了，直接丢 */
        }
    }

    /* ---- 3. 读引脚，更新"当前有人"状态 ---- */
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

    /* ---- 4. 边沿 + 过期 + 冷却 -> 触发事件 ---- */
    if (Edge)
    {
        /* 冷却期内直接丢掉（人走开又回来，8 秒内不重复拍） */
        if ((!HcSr501_TrigSeen) ||
            ((Tick - HcSr501_LastTrig) >= HC_SR501_COOLDOWN_MS))
        {
            /* 【过期判断】主循环可能被 AT 指令阻塞好几秒，等它回来时
             * 人可能已经走了。这时再拍一张，拍到的是空桶，AI 会瞎猜
             * 一个类别直接开错盖子 —— 比"没反应"更糟。
             * 所以要求"此刻引脚仍是高"，否则把这次触发当过期丢掉。
             * （前提：模块 Tx 延时调到 10~20 秒） */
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
  * @brief  消抖后的当前状态。
  * @param  无
  * @retval 1：有人；0：无人
  */
uint8_t HC_SR501_IsPresent(void)
{
    return HcSr501_Stable;
}

/**
  * @brief  是否还在上电屏蔽期。
  * @param  无
  * @retval 1：是（OLED 上显示 WARM）；0：否
  */
uint8_t HC_SR501_IsWarmingUp(void)
{
    return HcSr501_Warming;
}

/**
  * @brief  取一次"有人刚出现"事件，取完自动清零。
  * @param  无
  * @retval 1：有新触发；0：没有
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
