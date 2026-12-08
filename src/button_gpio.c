// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file button_gpio.c
 * @brief Button GPIO + EXTI interrupt handler
 *
 * PC3 (button) and PD6 (UART BREAK) share the EXTI7_0 interrupt.
 */

#include "button_gpio.h"
#include "mini_gpio.h"
#include "proteus_config.h"
#include "awu.h"

volatile uint8_t iap_requested;

#define BUTTON_EXTI (1u << 3)
#define IAP_EXTI    (1u << 6)
#define WAKE_EXTI   (BUTTON_EXTI | IAP_EXTI)

/** @brief Handle the button and detect a sustained UART BREAK on PD6. */
void EXTI7_0_IRQHandler(void)
    __attribute__((interrupt("WCH-Interrupt-fast")));

void EXTI7_0_IRQHandler(void)
{
    uint32_t pending = EXTI->INTFR & EXTI->INTENR & WAKE_EXTI;
    EXTI->INTFR = pending; /* Acknowledge only our lines, leaving AWU alone. */
    if (pending & BUTTON_EXTI)
    {
#ifdef UART_DEBUG
        uart_tc_wait(); /* USART1 может быть незаклокан после STANDBY — цикл ограничен */
#endif

        need_sleep = false;
        wakeup_source = WS_BUTTON;
    }
    if (pending & IAP_EXTI)
    {
        /* A 460800 baud byte is low for at most 20 us. Require 2 ms. */
        SysTick->CNT = 0;
        SysTick->CTLR = 1; /* HCLK / 8 */
        while (!(GPIOD->INDR & GPIO_Pin_6))
        {
            if (SysTick->CNT >= SYSCLK_HZ / 4000u)
            {
                EXTI->INTENR &= ~IAP_EXTI;
                iap_requested = 1;
                break;
            }
        }
        SysTick->CTLR = 0;
    }
}

/** @brief Configure PC3 and PD6 after AWU_int_init() and led_init(). */
void button_gpio_init(void)
{
    /* AWU_int_init enables AFIO; led_init enables GPIOC and GPIOD. */
    GPIOC->BSHR = GPIO_Pin_3;
    GPIO_PinConfig(GPIOC, GPIO_Pin_3, CFG_IN_PULL);

    AFIO->EXTICR = 0x3080; /* EXTI3 -> PC3, EXTI6 -> PD6 */

    GPIOD->BSHR = GPIO_Pin_6;
    GPIO_PinConfig(GPIOD, GPIO_Pin_6, CFG_IN_PULL);
    EXTI->FTENR = WAKE_EXTI; /* AWU uses only a rising edge. */

    EXTI->INTFR = WAKE_EXTI;
    EXTI->INTENR |= WAKE_EXTI;
    NVIC->IENR[0] = (1 << 20);
}
