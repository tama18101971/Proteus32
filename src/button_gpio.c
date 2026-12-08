// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file button_gpio.c
 * @brief Button GPIO + EXTI interrupt handler
 *
 * Button: PC3 -> EXTI Line3 -> EXTI7_0_IRQHandler
 *
 * Initialisation (button_gpio_init):
 *   1. Clock GPIOC + AFIO
 *   2. PC3 = Input Pull-Up
 *   3. EXTI3 -> GPIOC
 *   4. EXTI Line3: falling edge interrupt
 *   5. NVIC: EXTI7_0_IRQn (IRQn=20)
 *
 * In ISR (EXTI7_0_IRQHandler):
 *   - Wait for UART TC (if debug enabled)
 *   - need_sleep = false
 *   - wakeup_source = WS_BUTTON
 *   - Clear EXTI3 flag
 */

#include "button_gpio.h"
#include "mini_gpio.h"
#include "proteus_config.h"
#include "awu.h"

volatile uint8_t iap_requested;

/** @brief Handle the button and detect a sustained UART BREAK on PD6. */
void EXTI7_0_IRQHandler(void)
    __attribute__((interrupt("WCH-Interrupt-fast")));

void EXTI7_0_IRQHandler(void)
{
    uint32_t pending = EXTI->INTFR & EXTI->INTENR;
    if (pending & (1U << 3))
    {
#ifdef UART_DEBUG
        uart_tc_wait(); /* USART1 может быть незаклокан после STANDBY — цикл ограничен */
#endif

        need_sleep = false;
        wakeup_source = WS_BUTTON;
        
        EXTI->INTFR = (1U << 3);
    }
    if (pending & (1U << 6))
    {
        EXTI->INTFR = 1U << 6;
        /* A 460800 baud byte is low for at most 20 us. Require 2 ms. */
        SysTick->CNT = 0;
        SysTick->CTLR = 1; /* HCLK / 8 */
        while (!(GPIOD->INDR & GPIO_Pin_6))
        {
            if (SysTick->CNT >= SYSCLK_HZ / 4000u)
            {
                EXTI->INTENR &= ~(1U << 6);
                iap_requested = 1;
                break;
            }
        }
        SysTick->CTLR = 0;
    }
}

/** @brief Initialise button GPIO, EXTI and NVIC. */
void button_gpio_init(void)
{
    RCC->APB2PCENR |= RCC_APB2Periph_GPIOC | RCC_APB2Periph_GPIOD | RCC_APB2Periph_AFIO;

    GPIO_PinConfig(GPIOC, GPIO_Pin_3, CFG_IN_PULL);
    GPIOC->OUTDR |= GPIO_Pin_3;

    AFIO->EXTICR = 0x3080; /* EXTI3 -> PC3, EXTI6 -> PD6 */

    GPIOD->BSHR = GPIO_Pin_6;
    GPIO_PinConfig(GPIOD, GPIO_Pin_6, CFG_IN_PULL);
    EXTI->FTENR |= (1U << 3) | (1U << 6);
    EXTI->RTENR &= ~((1U << 3) | (1U << 6));

    EXTI->INTFR = (1U << 3) | (1U << 6);
    EXTI->INTENR |= (1U << 3) | (1U << 6);
    NVIC->IENR[0] = (1 << 20);
}
