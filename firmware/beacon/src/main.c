/*
 * beacon — 最小串口心跳固件（诊断用）
 *
 * 目的：完全排除 bring-up 固件里时钟/PLL/ADC/中断逻辑的嫌疑。
 * 只做三件事：
 *   1. 用最原始的 HSI 8MHz（不碰 PLL）
 *   2. 在 PA9 上以 115200 8N1 每约 0.5 秒打印一行 BEACON
 *   3. 每打印一次翻转 PC13（蓝板 LED），肉眼可见程序在跑
 *
 * 若此固件仍无输出，问题一定在硬件（供电/引脚/线），不在代码。
 */

#include <stdint.h>
#include "stm32f1xx.h"

static void delay_loops(volatile uint32_t n)
{
    while (n--) {
        __NOP();
    }
}

static void uart_putc(char c)
{
    while (!(USART1->SR & USART_SR_TXE)) {
        /* 等发送寄存器空 */
    }
    USART1->DR = (uint8_t)c;
}

static void uart_puts(const char *s)
{
    while (*s) {
        uart_putc(*s++);
    }
}

int main(void)
{
    /* 打开 GPIOA / GPIOC / USART1 时钟 */
    RCC->APB2ENR |= RCC_APB2ENR_IOPAEN | RCC_APB2ENR_IOPCEN | RCC_APB2ENR_USART1EN;

    /* PA9 = USART1_TX: 复用推挽输出 50MHz (CRH bits 4..7 = 0xB) */
    GPIOA->CRH = (GPIOA->CRH & ~(0xFu << 4)) | (0xBu << 4);
    /* PA10 = USART1_RX: 浮空输入 (CRH bits 8..11 = 0x4) */
    GPIOA->CRH = (GPIOA->CRH & ~(0xFu << 8)) | (0x4u << 8);
    /* PC13 = 板载 LED: 推挽输出 2MHz (CRH bits 20..23 = 0x2)，低电平点亮 */
    GPIOC->CRH = (GPIOC->CRH & ~(0xFu << 20)) | (0x2u << 20);

    /* HSI 8MHz / 115200 ≈ 69.44 -> BRR = 4*16 + 5 = 0x45 */
    USART1->BRR = 0x45;
    USART1->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE;

    while (1) {
        uart_puts("\r\nBEACON,alive\r\n");
        GPIOC->ODR ^= (1u << 13);
        delay_loops(400000);
    }
}
