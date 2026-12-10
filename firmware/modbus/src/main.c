/*
 * EdgeCollect — STM32F103C8T6 Modbus RTU 从站固件
 *
 * 寄存器映射（保持寄存器，0x03 / 0x04 均可读）：
 *   0x0000  芯片温度 ×10（int16，294 表示 29.4 °C）   只读
 *   0x0001  ADC 原始值（uint16，0..4095）             只读
 *   0x0002  运行秒数高 16 位（32 位大端字序）          只读
 *   0x0003  运行秒数低 16 位                          只读
 *   0x0004  已处理请求帧数（uint16，回绕）             只读
 *   0x0005  CRC 错误计数（uint16，回绕）               只读
 *   0x0006  固件版本 ×100（100 表示 1.00）             只读
 *   0x0007  从站地址                                  可写
 *
 * 多寄存器值（int32 / uint32 / float32）按 Modbus 惯例使用大端字序：高字在前。
 *
 * 实现要点：
 *   - HSI/2 × 16 = 64 MHz，不依赖外部晶振
 *   - 1 ms SysTick；串口空闲 ≥2 ms 判为一帧结束（115200 下 3.5 字符约 0.3 ms）
 *   - CRC16/MODBUS 校验失败直接丢弃并计数，不回异常帧
 *   - 初始化未完成时不回包，避免上位机读到全 0 的假数据
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "stm32f1xx.h"

#define SLAVE_ADDR        0x01u
#define ADDR_BROADCAST    0x00u
#define FW_VERSION        103u          /* 1.03，配合网关 point.scale = 0.01 */
#define REG_COUNT         8u

#define FC_READ_HOLDING   0x03u
#define FC_READ_INPUT     0x04u
#define FC_WRITE_SINGLE   0x06u
#define FC_WRITE_MULTIPLE 0x10u

/* 厂商自定义功能码（Modbus 规定 65..72 可由用户自定义） */
#define FC_OTA_BEGIN      0x41u
#define FC_OTA_DATA       0x42u
#define FC_OTA_FINISH     0x43u
#define FC_OTA_ABORT      0x44u
#define FC_OTA_INFO       0x45u

/* Flash 分区（与 bootloader 保持一致） */
#define SLOT_A            0x08002000u   /* 本程序运行的位置 */
#define SLOT_B            0x08008000u   /* 升级暂存区 */
#define META_ADDR         0x0800E000u   /* OTA 元数据页 */
#define IMG_MAX           (24u * 1024u)
#define FLASH_PAGE        1024u
#define META_MAGIC        0x45434F54u   /* "ECOT" */

#define EXC_ILLEGAL_FUNCTION 0x01u
#define EXC_ILLEGAL_ADDRESS  0x02u
#define EXC_ILLEGAL_VALUE    0x03u

#define RX_MAX            256u
#define FRAME_GAP_MS      2u

static volatile uint16_t g_regs[REG_COUNT];
static volatile uint32_t g_ms;              /* SysTick 毫秒计数 */
static volatile uint8_t  g_rx[RX_MAX];
static volatile uint32_t g_rx_len;
static volatile uint32_t g_last_rx_ms;
static volatile uint32_t g_crc_errors;
static volatile uint32_t g_frames;
static volatile uint8_t  g_ready;           /* 首次采样完成后置 1 */

/* ------------------------------------------------------------------ */
/* 工具函数                                                             */
/* ------------------------------------------------------------------ */

static uint16_t crc16(const uint8_t *p, uint32_t n)
{
    uint16_t crc = 0xFFFFu;
    for (uint32_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1u) ? (uint16_t)((crc >> 1) ^ 0xA001u) : (uint16_t)(crc >> 1);
        }
    }
    return crc;
}

static void uart_send(const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        while ((USART1->SR & USART_SR_TXE) == 0u) {
        }
        USART1->DR = p[i];
    }
    while ((USART1->SR & USART_SR_TC) == 0u) {
    }
}

static void send_exception(uint8_t addr, uint8_t fc, uint8_t code)
{
    uint8_t buf[5];
    buf[0] = addr;
    buf[1] = (uint8_t)(fc | 0x80u);
    buf[2] = code;
    uint16_t crc = crc16(buf, 3);
    buf[3] = (uint8_t)(crc & 0xFFu);
    buf[4] = (uint8_t)(crc >> 8);
    uart_send(buf, sizeof(buf));
}

static void send_response(uint8_t addr, const uint8_t *pdu, uint32_t n)
{
    uint8_t buf[RX_MAX + 2u];
    if (n > RX_MAX) {
        return;
    }
    buf[0] = addr;
    memcpy(&buf[1], pdu, n);
    uint16_t crc = crc16(buf, n + 1u);
    buf[n + 1u] = (uint8_t)(crc & 0xFFu);
    buf[n + 2u] = (uint8_t)(crc >> 8);
    uart_send(buf, n + 3u);
}

/* ------------------------------------------------------------------ */
/* OTA：Flash 写入 + 元数据                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t magic;
    uint32_t pending;   /* 1 = 暂存区有待安装镜像 */
    uint32_t size;
    uint32_t crc;
    uint32_t pad[8];
    uint32_t crc_meta;
} ota_meta_t;

static struct {
    uint8_t  active;
    uint32_t size;
    uint32_t crc;
    uint32_t written;
} g_ota;

static volatile uint32_t g_reboot_at;   /* 非 0 表示到点重启 */

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) {
            crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
        }
    }
    return crc;
}

static uint32_t crc32_flash(uint32_t addr, uint32_t n)
{
    return crc32_update(0xFFFFFFFFu, (const uint8_t *)addr, n) ^ 0xFFFFFFFFu;
}

static void flash_unlock(void)
{
    FLASH->KEYR = 0x45670123u;
    FLASH->KEYR = 0xCDEF89ABu;
}

static void flash_lock(void) { FLASH->CR |= FLASH_CR_LOCK; }

static void flash_clear(void)
{
    FLASH->SR = FLASH_SR_EOP | FLASH_SR_PGERR | FLASH_SR_WRPRTERR;
}

static uint8_t flash_erase_page(uint32_t addr)
{
    while (FLASH->SR & FLASH_SR_BSY) {
    }
    flash_clear();
    FLASH->CR = FLASH_CR_PER;
    FLASH->AR = addr;
    FLASH->CR = FLASH_CR_PER | FLASH_CR_STRT;
    while (FLASH->SR & FLASH_SR_BSY) {
    }
    const uint8_t ok = (FLASH->SR & (FLASH_SR_PGERR | FLASH_SR_WRPRTERR)) == 0u;
    FLASH->CR = 0;
    return ok;
}

static uint8_t flash_write(uint32_t addr, const uint8_t *data, uint32_t len)
{
    for (uint32_t i = 0; i + 1 < len; i += 2) {
        while (FLASH->SR & FLASH_SR_BSY) {
        }
        flash_clear();
        FLASH->CR = FLASH_CR_PG;
        *(volatile uint16_t *)(addr + i) =
            (uint16_t)(data[i] | ((uint32_t)data[i + 1u] << 8));
        while (FLASH->SR & FLASH_SR_BSY) {
        }
        if (FLASH->SR & (FLASH_SR_PGERR | FLASH_SR_WRPRTERR)) {
            FLASH->CR = 0;
            return 0;
        }
    }
    FLASH->CR = 0;
    return 1;
}

static uint8_t ota_begin(const uint8_t *f)
{
    const uint32_t size = ((uint32_t)f[2] << 24) | ((uint32_t)f[3] << 16) |
                          ((uint32_t)f[4] << 8) | f[5];
    const uint32_t crc = ((uint32_t)f[6] << 24) | ((uint32_t)f[7] << 16) |
                         ((uint32_t)f[8] << 8) | f[9];
    if (size == 0u || size > IMG_MAX) {
        return 1u;
    }
    flash_unlock();
    for (uint32_t a = SLOT_B; a < SLOT_B + IMG_MAX; a += FLASH_PAGE) {
        if (!flash_erase_page(a)) {
            flash_lock();
            return 2u;
        }
    }
    flash_lock();
    g_ota.active = 1u;
    g_ota.size = size;
    g_ota.crc = crc;
    g_ota.written = 0u;
    return 0u;
}

static uint8_t ota_data(const uint8_t *f, uint32_t n, uint32_t *acked)
{
    if (!g_ota.active) {
        return 1u;
    }
    const uint32_t off = ((uint32_t)f[2] << 24) | ((uint32_t)f[3] << 16) |
                         ((uint32_t)f[4] << 8) | f[5];
    const uint32_t len = n - 8u;          /* 去掉 addr+fc+offset(6) + crc(2) */
    if (len == 0u || (len & 1u) != 0u) {
        return 2u;
    }
    if ((uint64_t)off + len > g_ota.size) {
        return 3u;
    }
    flash_unlock();
    const uint8_t ok = flash_write(SLOT_B + off, &f[6], len);
    flash_lock();
    if (!ok) {
        return 4u;
    }
    if (off + len > g_ota.written) {
        g_ota.written = off + len;
    }
    *acked = off + len;
    return 0u;
}

static uint8_t ota_finish(void)
{
    if (!g_ota.active) {
        return 1u;
    }
    if (g_ota.written != g_ota.size) {
        return 2u;
    }
    if (crc32_flash(SLOT_B, g_ota.size) != g_ota.crc) {
        return 3u;
    }
    ota_meta_t m;
    memset(&m, 0, sizeof(m));
    m.magic = META_MAGIC;
    m.pending = 1u;
    m.size = g_ota.size;
    m.crc = g_ota.crc;
    m.crc_meta = crc32_update(0xFFFFFFFFu, (const uint8_t *)&m,
                              (uint32_t)offsetof(ota_meta_t, crc_meta)) ^ 0xFFFFFFFFu;

    flash_unlock();
    uint8_t ok = flash_erase_page(META_ADDR);
    if (ok) {
        ok = flash_write(META_ADDR, (const uint8_t *)&m, sizeof(m));
    }
    flash_lock();
    if (!ok) {
        return 4u;
    }
    g_reboot_at = g_ms + 300u;   /* 先把响应发出去，再重启进 bootloader */
    return 0u;
}

/* ------------------------------------------------------------------ */
/* Modbus 请求处理                                                      */
/* ------------------------------------------------------------------ */

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void handle_read(uint8_t addr, uint8_t fc, const uint8_t *f, uint32_t n)
{
    if (n != 8u) {
        send_exception(addr, fc, EXC_ILLEGAL_VALUE);
        return;
    }
    const uint16_t start = read_be16(&f[2]);
    const uint16_t count = read_be16(&f[4]);
    if (count < 1u || count > 125u) {
        send_exception(addr, fc, EXC_ILLEGAL_VALUE);
        return;
    }
    if ((uint32_t)start + count > REG_COUNT) {
        send_exception(addr, fc, EXC_ILLEGAL_ADDRESS);
        return;
    }

    uint8_t pdu[1u + 1u + 250u];
    pdu[0] = fc;
    pdu[1] = (uint8_t)(count * 2u);
    for (uint16_t i = 0; i < count; i++) {
        const uint16_t v = g_regs[start + i];
        pdu[2u + i * 2u] = (uint8_t)(v >> 8);
        pdu[3u + i * 2u] = (uint8_t)(v & 0xFFu);
    }
    send_response(addr, pdu, 2u + count * 2u);
}

static void handle_write_single(uint8_t addr, uint8_t fc, const uint8_t *f, uint32_t n)
{
    if (n != 8u) {
        send_exception(addr, fc, EXC_ILLEGAL_VALUE);
        return;
    }
    const uint16_t reg = read_be16(&f[2]);
    const uint16_t val = read_be16(&f[4]);
    if (reg >= REG_COUNT) {
        send_exception(addr, fc, EXC_ILLEGAL_ADDRESS);
        return;
    }
    if (reg == 7u) {
        g_regs[7] = (uint16_t)(val & 0xFFu);
    }
    send_response(addr, &f[1], 5u);   /* 回显 功能码 + 地址 + 值 */
}

static void handle_write_multiple(uint8_t addr, uint8_t fc, const uint8_t *f, uint32_t n)
{
    if (n < 9u) {
        send_exception(addr, fc, EXC_ILLEGAL_VALUE);
        return;
    }
    const uint16_t start = read_be16(&f[2]);
    const uint16_t count = read_be16(&f[4]);
    const uint8_t bytes = f[6];
    if (n != (uint32_t)(9u + bytes) || bytes != (uint8_t)(count * 2u)) {
        send_exception(addr, fc, EXC_ILLEGAL_VALUE);
        return;
    }
    if (count < 1u || (uint32_t)start + count > REG_COUNT) {
        send_exception(addr, fc, EXC_ILLEGAL_ADDRESS);
        return;
    }
    for (uint16_t i = 0; i < count; i++) {
        g_regs[start + i] = read_be16(&f[7u + i * 2u]);
    }
    uint8_t pdu[5];
    pdu[0] = fc;
    pdu[1] = f[2];
    pdu[2] = f[3];
    pdu[3] = f[4];
    pdu[4] = f[5];
    send_response(addr, pdu, 5u);
}

static void handle_frame(const uint8_t *f, uint32_t n)
{
    if (n < 4u) {
        return;
    }

    const uint16_t rx_crc = (uint16_t)(f[n - 2u] | ((uint16_t)f[n - 1u] << 8));
    if (crc16(f, n - 2u) != rx_crc) {
        g_crc_errors++;
        return;
    }

    const uint8_t addr = f[0];
    if (addr != SLAVE_ADDR && addr != ADDR_BROADCAST) {
        return;
    }
    if (!g_ready) {                     /* 初始化未完成，宁可不回 */
        return;
    }
    const uint8_t fc = f[1];
    if ((fc & 0x80u) != 0u) {
        return;
    }
    if (addr != ADDR_BROADCAST) {
        g_frames++;
    }
    const uint8_t reply = (addr != ADDR_BROADCAST) ? 1u : 0u;

    switch (fc) {
        case FC_READ_HOLDING:
        case FC_READ_INPUT:
            if (reply) handle_read(addr, fc, f, n);
            break;
        case FC_WRITE_SINGLE:
            if (reply) handle_write_single(addr, fc, f, n);
            else if (n == 8u && read_be16(&f[2]) == 7u) g_regs[7] = (uint16_t)(f[5]);
            break;
        case FC_WRITE_MULTIPLE:
            if (reply) handle_write_multiple(addr, fc, f, n);
            break;
        case FC_OTA_BEGIN: {
            if (!reply) break;
            uint8_t pdu[2];
            pdu[0] = fc;
            pdu[1] = ota_begin(f);
            send_response(addr, pdu, sizeof(pdu));
            break;
        }
        case FC_OTA_DATA: {
            if (!reply) break;
            uint32_t acked = 0u;
            uint8_t pdu[6];
            pdu[0] = fc;
            pdu[1] = ota_data(f, n, &acked);
            pdu[2] = (uint8_t)(acked >> 24);
            pdu[3] = (uint8_t)(acked >> 16);
            pdu[4] = (uint8_t)(acked >> 8);
            pdu[5] = (uint8_t)(acked & 0xFFu);
            send_response(addr, pdu, sizeof(pdu));
            break;
        }
        case FC_OTA_FINISH: {
            if (!reply) break;
            uint8_t pdu[2];
            pdu[0] = fc;
            pdu[1] = ota_finish();
            send_response(addr, pdu, sizeof(pdu));
            break;
        }
        case FC_OTA_ABORT: {
            if (!reply) break;
            g_ota.active = 0u;
            uint8_t pdu[2] = {fc, 0u};
            send_response(addr, pdu, sizeof(pdu));
            break;
        }
        case FC_OTA_INFO: {
            if (!reply) break;
            uint8_t pdu[7];
            pdu[0] = fc;
            pdu[1] = (uint8_t)(FW_VERSION >> 8);
            pdu[2] = (uint8_t)(FW_VERSION & 0xFFu);
            pdu[3] = (uint8_t)(IMG_MAX >> 24);
            pdu[4] = (uint8_t)(IMG_MAX >> 16);
            pdu[5] = (uint8_t)(IMG_MAX >> 8);
            pdu[6] = (uint8_t)(IMG_MAX & 0xFFu);
            send_response(addr, pdu, sizeof(pdu));
            break;
        }
        default:
            if (reply) send_exception(addr, fc, EXC_ILLEGAL_FUNCTION);
            break;
    }
}

/* ------------------------------------------------------------------ */
/* 外设初始化                                                           */
/* ------------------------------------------------------------------ */

static void clock_init_64mhz(void)
{
    FLASH->ACR = FLASH_ACR_PRFTBE | FLASH_ACR_LATENCY_2;

    RCC->CR |= RCC_CR_HSION;
    while ((RCC->CR & RCC_CR_HSIRDY) == 0u) {
    }
    RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_SW) | RCC_CFGR_SW_HSI;
    while ((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_HSI) {
    }

    RCC->CR &= ~RCC_CR_HSEON;
    RCC->CFGR = (RCC->CFGR & ~(RCC_CFGR_PLLSRC | RCC_CFGR_PLLMULL | RCC_CFGR_PPRE1)) |
                RCC_CFGR_PLLMULL16 | RCC_CFGR_PPRE1_DIV2;
    RCC->CR |= RCC_CR_PLLON;
    while ((RCC->CR & RCC_CR_PLLRDY) == 0u) {
    }

    RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_SW) | RCC_CFGR_SW_PLL;
    while ((RCC->CFGR & RCC_CFGR_SWS) != RCC_CFGR_SWS_PLL) {
    }
    SystemCoreClock = 64000000u;
}

static void gpio_init(void)
{
    RCC->APB2ENR |= RCC_APB2ENR_IOPAEN | RCC_APB2ENR_IOPCEN | RCC_APB2ENR_AFIOEN;

    /* PA9 = USART1_TX，复用推挽 50 MHz */
    GPIOA->CRH = (GPIOA->CRH & ~(0xFu << 4)) | (0xBu << 4);
    /* PA10 = USART1_RX，浮空输入 */
    GPIOA->CRH = (GPIOA->CRH & ~(0xFu << 8)) | (0x4u << 8);
    /* PC13 = 板载 LED，推挽 2 MHz，低电平点亮 */
    GPIOC->CRH = (GPIOC->CRH & ~(0xFu << 20)) | (0x2u << 20);
    GPIOC->BSRR = GPIO_BSRR_BS13;
}

static void uart1_init(uint32_t baud)
{
    RCC->APB2ENR |= RCC_APB2ENR_USART1EN;
    USART1->BRR = (uint16_t)((64000000u + baud / 2u) / baud);
    USART1->CR1 = USART_CR1_UE | USART_CR1_TE | USART_CR1_RE | USART_CR1_RXNEIE;
    NVIC_EnableIRQ(USART1_IRQn);
}

static void adc1_temp_init(void)
{
    RCC->APB2ENR |= RCC_APB2ENR_ADC1EN;
    RCC->CFGR = (RCC->CFGR & ~RCC_CFGR_ADCPRE) | RCC_CFGR_ADCPRE_DIV6;

    ADC1->CR1 = 0;
    ADC1->CR2 = ADC_CR2_TSVREFE | ADC_CR2_ADON;
    /* 采样时间 239.5 周期 */
    ADC1->SMPR1 = ADC_SMPR1_SMP16;
    /* 外部触发选 SWSTART 并开启触发，否则 SWSTART 不生效 */
    ADC1->CR2 |= ADC_CR2_EXTSEL_0 | ADC_CR2_EXTSEL_1 | ADC_CR2_EXTSEL_2 | ADC_CR2_EXTTRIG;

    ADC1->CR2 |= ADC_CR2_RSTCAL;
    for (volatile uint32_t i = 0; i < 100000u; i++) {
    }
    ADC1->CR2 &= ~ADC_CR2_RSTCAL;
    ADC1->CR2 |= ADC_CR2_CAL;
    for (volatile uint32_t i = 0; i < 100000u; i++) {
    }
    ADC1->CR2 &= ~ADC_CR2_CAL;
}

static uint16_t adc1_read_temp_raw(void)
{
    ADC1->SQR1 = 0;
    ADC1->SQR2 = 0;
    ADC1->SQR3 = 16u;
    ADC1->CR2 |= ADC_CR2_SWSTART;

    for (volatile uint32_t i = 0; i < 200000u; i++) {
        if ((ADC1->SR & ADC_SR_EOC) != 0u) {
            return (uint16_t)ADC1->DR;
        }
    }
    return 0xFFFFu;
}

static void update_registers(void)
{
    const uint16_t raw = adc1_read_temp_raw();
    const uint32_t s = g_ms / 1000u;

    if (raw < 0xFFF0u) {
        /* 内部温度传感器：V25 = 1.43 V，斜率 4.3 mV/°C，VDDA = 3.3 V */
        const uint32_t mv = (uint32_t)raw * 3300u / 4095u;
        const int32_t tdc = ((int32_t)(1430 - (int32_t)mv) * 100) / 43 + 250;
        g_regs[0] = (uint16_t)tdc;              /* 0.1 °C 单位，int16 */
        g_regs[1] = raw;
    }
    g_regs[2] = (uint16_t)(s >> 16);            /* 32 位大端字序 */
    g_regs[3] = (uint16_t)(s & 0xFFFFu);
    g_regs[4] = (uint16_t)g_frames;
    g_regs[5] = (uint16_t)g_crc_errors;
    g_regs[6] = FW_VERSION;
    g_regs[7] = SLAVE_ADDR;
    g_ready = 1;
}

/* ------------------------------------------------------------------ */
/* 中断                                                                 */
/* ------------------------------------------------------------------ */

void SysTick_Handler(void)
{
    g_ms++;
}

void USART1_IRQHandler(void)
{
    const uint32_t sr = USART1->SR;
    if ((sr & (USART_SR_RXNE | USART_SR_ORE)) != 0u) {
        const uint8_t b = (uint8_t)USART1->DR;   /* 读 DR 同时清 RXNE / ORE */
        if (g_rx_len < RX_MAX) {
            g_rx[g_rx_len++] = b;
        }
        g_last_rx_ms = g_ms;
    }
}

int main(void)
{
    /* 本程序链接在 0x08002000（slot A），必须先把中断向量表搬过来 */
    SCB->VTOR = SLOT_A;

    clock_init_64mhz();
    gpio_init();
    uart1_init(115200);
    adc1_temp_init();
    SysTick_Config(64000u);                    /* 1 ms */
    __enable_irq();

    uint32_t last_sample = 0;
    uint32_t last_blink = 0;

    while (1) {
        if (g_reboot_at != 0u && g_ms >= g_reboot_at) {
            NVIC_SystemReset();                /* bootloader 起来装新固件 */
        }

        if ((g_ms - last_sample) >= 1000u) {
            last_sample = g_ms;
            update_registers();
        }

        /* 串口静默 ≥ FRAME_GAP_MS 且有数据 -> 一帧结束 */
        const uint32_t len = g_rx_len;
        if (len > 0u && (g_ms - g_last_rx_ms) >= FRAME_GAP_MS) {
            uint8_t frame[RX_MAX];
            __disable_irq();
            const uint32_t n = g_rx_len;
            for (uint32_t i = 0; i < n; i++) {
                frame[i] = g_rx[i];
            }
            g_rx_len = 0;
            __enable_irq();
            handle_frame(frame, n);
        }

        if ((g_ms - last_blink) >= 1000u) {
            last_blink = g_ms;
            GPIOC->ODR ^= GPIO_ODR_ODR13;
        }
    }
}
