/*
 * EdgeCollect Gateway - STM32F103C8T6 bring-up firmware
 *
 * Purpose: prove the STM32 <-> Raspberry Pi UART link before building the
 *          real Modbus/RS485 stack.
 *
 * Output (USART1, 115200 8N1, PA9=TX PA10=RX):
 *   BOOT,bringup-1,sysclk=64MHz
 *   DATA,<seq>,<uptime_ms>,<temp_decicelsius>,<adc_raw>
 *   ECHO,<line>                              (anything sent by the Pi)
 *
 * Clock: HSI/2 * 16 = 64 MHz  (no external crystal needed, works on any clone)
 * LED:   PC13 (blue pill on-board LED, active low) toggles every reading.
 */

#include <stdint.h>
#include "stm32f1xx.h"

#define FW_TAG      "bringup-1"
#define SYSCLK_HZ   64000000UL
#define BAUDRATE    115200UL

volatile uint32_t g_ms;

void SysTick_Handler(void)
{
    g_ms++;
}

static void delay_loop(volatile uint32_t n)
{
    while (n--) {
        __NOP();
    }
}

static void clock_init_64mhz(void)
{
    /* 64 MHz needs 2 wait states */
    FLASH->ACR = FLASH_ACR_PRFTBE | FLASH_ACR_LATENCY_2;

    /* APB1 must stay <= 36 MHz : PCLK1 = SYSCLK / 2 */
    RCC->CFGR &= ~(RCC_CFGR_PLLMULL | RCC_CFGR_PLLSRC | RCC_CFGR_HPRE |
                   RCC_CFGR_PPRE1 | RCC_CFGR_PPRE2);
    RCC->CFGR |= RCC_CFGR_PPRE1_DIV2;   /* 32 MHz */
    RCC->CFGR |= RCC_CFGR_PLLMULL16;    /* PLLSRC = 0 -> HSI/2 = 4 MHz, x16 = 64 MHz */

    RCC->CR |= RCC_CR_PLLON;
    while (!(RCC->CR & RCC_CR_PLLRDY)) {
    }

    RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_SW) | RCC_CFGR_SW_PLL;
    while ((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_PLL) {
    }

    SystemCoreClock = SYSCLK_HZ;
}

static void gpio_init(void)
{
    RCC->APB2ENR |= RCC_APB2ENR_IOPAEN | RCC_APB2ENR_IOPCEN | RCC_APB2ENR_AFIOEN;

    /* PA9  = USART1_TX : alternate function push-pull, 50 MHz  -> 0xB */
    GPIOA->CRH = (GPIOA->CRH & ~(0xFu << 4)) | (0xBu << 4);
    /* PA10 = USART1_RX : input floating                          -> 0x4 */
    GPIOA->CRH = (GPIOA->CRH & ~(0xFu << 8)) | (0x4u << 8);

    /* PC13 = on-board LED : output push-pull, 2 MHz               -> 0x2 */
    GPIOC->CRH = (GPIOC->CRH & ~(0xFu << 20)) | (0x2u << 20);
    GPIOC->BSRR = GPIO_BSRR_BS13;   /* LED off (active low) */
}

static void uart_init(void)
{
    RCC->APB2ENR |= RCC_APB2ENR_USART1EN;

    USART1->CR1 = 0;
    USART1->BRR = (SYSCLK_HZ + BAUDRATE / 2) / BAUDRATE;   /* 64 MHz / 115200 = 556 */
    USART1->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE;
}

static void uart_putc(char c)
{
    while (!(USART1->SR & USART_SR_TXE)) {
    }
    USART1->DR = (uint8_t)c;
}

static void uart_puts(const char *s)
{
    while (*s) {
        uart_putc(*s++);
    }
}

static void uart_putu(uint32_t v)
{
    char buf[11];
    int  i = 0;

    if (v == 0) {
        uart_putc('0');
        return;
    }
    while (v) {
        buf[i++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (i--) {
        uart_putc(buf[i]);
    }
}

static void uart_puti(int32_t v)
{
    if (v < 0) {
        uart_putc('-');
        uart_putu((uint32_t)(-v));
    } else {
        uart_putu((uint32_t)v);
    }
}

static void adc_init(void)
{
    uint32_t spin;

    RCC->APB2ENR |= RCC_APB2ENR_ADC1EN;
    RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_ADCPRE) | RCC_CFGR_ADCPRE_DIV6;  /* 64/6 MHz */

    ADC1->CR2 |= ADC_CR2_TSVREFE;                                      /* temp sensor on */
    ADC1->SMPR1 |= (ADC_SMPR1_SMP16_2 | ADC_SMPR1_SMP16_1 | ADC_SMPR1_SMP16_0); /* 239.5 cyc */

    /*
     * 关键：F1 的 SWSTART 位只有在 EXTSEL = 0b111 (SWSTART) 且 EXTTRIG = 1 时
     * 才会真正启动转换。默认 EXTSEL = TIM1_CC1，此时置 SWSTART 无效果，
     * EOC 永远不置位 —— 这正是上一版固件打印完 BOOT 就卡死的原因。
     */
    ADC1->CR2 = (ADC1->CR2 & ~ADC_CR2_EXTSEL) | ADC_CR2_EXTTRIG |
                ADC_CR2_EXTSEL_0 | ADC_CR2_EXTSEL_1 | ADC_CR2_EXTSEL_2;   /* EXTSEL = 0b111 (SWSTART) */

    ADC1->CR2 |= ADC_CR2_ADON;
    delay_loop(2000);                     /* tSTAB */

    ADC1->CR2 |= ADC_CR2_RSTCAL;
    spin = 100000u;
    while ((ADC1->CR2 & ADC_CR2_RSTCAL) && --spin) {
    }

    ADC1->CR2 |= ADC_CR2_CAL;
    spin = 100000u;
    while ((ADC1->CR2 & ADC_CR2_CAL) && --spin) {
    }
}

static uint16_t adc_read_temp_raw(void)
{
    uint32_t spin;

    ADC1->SQR1 &= ~ADC_SQR1_L;            /* 1 conversion */
    ADC1->SQR3 = 16;                      /* channel 16 = internal temp sensor */

    ADC1->CR2 |= ADC_CR2_SWSTART;

    spin = 200000u;
    while (!(ADC1->SR & ADC_SR_EOC) && --spin) {
    }
    if (!(ADC1->SR & ADC_SR_EOC)) {
        return 0xFFFFu;                   /* 超时哨兵：主循环照常输出，绝不卡死 */
    }
    return (uint16_t)ADC1->DR;            /* reading DR clears EOC */
}

int main(void)
{
    char     line[64];
    uint32_t line_len = 0;
    uint32_t seq = 0;
    uint32_t next_tick = 0;

    clock_init_64mhz();
    gpio_init();
    uart_init();
    adc_init();

    SysTick_Config(SYSCLK_HZ / 1000u);    /* 1 ms tick */

    uart_puts("\r\nBOOT," FW_TAG ",sysclk=");
    uart_putu(SYSCLK_HZ / 1000000u);
    uart_puts("MHz\r\n");

    for (;;) {
        /* ---- echo whatever the Pi sends, so the RX direction is testable ---- */
        if (USART1->SR & USART_SR_RXNE) {
            char c = (char)(USART1->DR & 0xFFu);

            if (c == '\n' || c == '\r' || line_len >= sizeof(line) - 1u) {
                line[line_len] = '\0';
                if (line_len > 0u) {
                    uart_puts("ECHO,");
                    uart_puts(line);
                    uart_puts("\r\n");
                    line_len = 0;
                }
            } else {
                line[line_len++] = c;
            }
        }

        /* ---- 1 Hz sensor frame ---- */
        if ((uint32_t)(g_ms - next_tick) >= 1000u) {
            next_tick += 1000u;

            uint16_t raw   = adc_read_temp_raw();
            int32_t  tdc;

            if (raw == 0xFFFFu) {
                tdc = -999;                       /* ADC 超时（不该发生） */
            } else {
                uint32_t mv = ((uint32_t)raw * 3300u) / 4095u;
                tdc = (((int32_t)1430 - (int32_t)mv) * 100) / 43 + 250;
            }

            uart_puts("DATA,");
            uart_putu(seq++);
            uart_putc(',');
            uart_putu(g_ms);
            uart_putc(',');
            uart_puti(tdc);
            uart_putc(',');
            uart_putu(raw);
            uart_puts("\r\n");

            GPIOC->ODR ^= GPIO_ODR_ODR13;     /* heartbeat LED */
        }
    }
}
