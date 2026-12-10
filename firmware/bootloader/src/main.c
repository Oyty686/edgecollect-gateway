/*
 * EdgeCollect OTA bootloader (STM32F103C8T6, 64KB flash)
 *
 *  Flash layout (1KB pages):
 *    0x08000000 .. 0x08001FFF   bootloader (8KB)          <- this program
 *    0x08002000 .. 0x08007FFF   slot A: running image (24KB)
 *    0x08008000 .. 0x0800DFFF   slot B: staging image (24KB)
 *    0x0800E000 .. 0x0800E3FF   metadata page (1KB)
 *
 *  Why copy instead of jumping to slot B directly:
 *    the application is linked for slot A only. Copying the staged image into
 *    slot A keeps the image position-dependent and avoids PIC/null-pointer-table
 *    complications. The copy is idempotent: metadata.pending stays 1 until the
 *    copy verified OK, so a power loss in the middle is recovered on next boot.
 *
 *  There is no rollback to a previous version (64KB has no room for three
 *  images). The safety property we do provide: a bad/partial staging image is
 *  never installed, and a power cut during copy resumes from slot B.
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "stm32f1xx.h"

#define SLOT_A      0x08002000u
#define SLOT_B      0x08008000u
#define META_ADDR   0x0800E000u
#define IMG_MAX     (24u * 1024u)
#define PAGE_SIZE   1024u

#define META_MAGIC  0x45434F54u  /* "ECOT" */

typedef struct {
  uint32_t magic;
  uint32_t pending;   /* 1 = slot B holds a verified image waiting to install */
  uint32_t size;
  uint32_t crc;
  uint32_t pad[8];
  uint32_t crc_meta;
} meta_t;

static meta_t g_meta;

/* ---------- LED (PC13, active low) ---------- */

static void led_init(void) {
  RCC->APB2ENR |= RCC_APB2ENR_IOPCEN;
  GPIOC->CRH &= ~(0xFu << 20);
  GPIOC->CRH |= (0x2u << 20); /* output push-pull, 2MHz */
  GPIOC->BSRR = GPIO_BSRR_BS13;
}

static void led(bool on) {
  if (on) {
    GPIOC->BSRR = GPIO_BSRR_BR13;
  } else {
    GPIOC->BSRR = GPIO_BSRR_BS13;
  }
}

static void blink(int times, int ms) {
  for (int i = 0; i < times; i++) {
    led(true);
    for (volatile int d = 0; d < ms * 2000; d++) __NOP();
    led(false);
    for (volatile int d = 0; d < ms * 2000; d++) __NOP();
  }
}

/* ---------- CRC32 (same algorithm as Python zlib.crc32) ---------- */

static uint32_t crc32_update(uint32_t crc, const uint8_t* p, uint32_t n) {
  for (uint32_t i = 0; i < n; i++) {
    crc ^= p[i];
    for (int k = 0; k < 8; k++) {
      crc = (crc & 1u) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
    }
  }
  return crc;
}

static uint32_t crc32_buf(const void* data, uint32_t n) {
  return crc32_update(0xFFFFFFFFu, (const uint8_t*)data, n) ^ 0xFFFFFFFFu;
}

static uint32_t crc32_flash(uint32_t addr, uint32_t n) {
  return crc32_update(0xFFFFFFFFu, (const uint8_t*)addr, n) ^ 0xFFFFFFFFu;
}

/* ---------- minimal flash driver ---------- */

static void flash_unlock(void) {
  FLASH->KEYR = 0x45670123u;
  FLASH->KEYR = 0xCDEF89ABu;
}

static void flash_lock(void) { FLASH->CR |= FLASH_CR_LOCK; }

static void flash_clear(void) {
  FLASH->SR = FLASH_SR_EOP | FLASH_SR_PGERR | FLASH_SR_WRPRTERR;
}

static bool flash_erase_page(uint32_t addr) {
  while (FLASH->SR & FLASH_SR_BSY) {
  }
  flash_clear();
  FLASH->CR = FLASH_CR_PER;
  FLASH->AR = addr;
  FLASH->CR = FLASH_CR_PER | FLASH_CR_STRT;
  while (FLASH->SR & FLASH_SR_BSY) {
  }
  bool ok = (FLASH->SR & (FLASH_SR_PGERR | FLASH_SR_WRPRTERR)) == 0;
  FLASH->CR = 0;
  return ok;
}

/* Write halfwords (little endian); length must be even. */
static bool flash_write(uint32_t addr, const uint8_t* data, uint32_t len) {
  bool ok = true;
  for (uint32_t i = 0; i + 1 < len; i += 2) {
    while (FLASH->SR & FLASH_SR_BSY) {
    }
    flash_clear();
    FLASH->CR = FLASH_CR_PG;
    *(volatile uint16_t*)(addr + i) =
        (uint16_t)(data[i] | ((uint32_t)data[i + 1] << 8));
    while (FLASH->SR & FLASH_SR_BSY) {
    }
    if (FLASH->SR & (FLASH_SR_PGERR | FLASH_SR_WRPRTERR)) {
      ok = false;
      break;
    }
  }
  FLASH->CR = 0;
  return ok;
}

/* ---------- metadata ---------- */

static bool meta_load(void) {
  memcpy(&g_meta, (const void*)META_ADDR, sizeof(g_meta));
  if (g_meta.magic != META_MAGIC) return false;
  const uint32_t n = (uint32_t)offsetof(meta_t, crc_meta);
  return crc32_buf(&g_meta, n) == g_meta.crc_meta;
}

static bool meta_save(void) {
  const uint32_t n = (uint32_t)offsetof(meta_t, crc_meta);
  g_meta.magic = META_MAGIC;
  g_meta.crc_meta = crc32_buf(&g_meta, n);

  flash_unlock();
  bool ok = flash_erase_page(META_ADDR);
  if (ok) ok = flash_write(META_ADDR, (const uint8_t*)&g_meta, sizeof(g_meta));
  flash_lock();
  return ok;
}

/* ---------- image helpers ---------- */

static bool image_ok(uint32_t base, uint32_t size, uint32_t crc) {
  if (size == 0 || size > IMG_MAX) return false;
  return crc32_flash(base, size) == crc;
}

static bool install_from_slot_b(void) {
  /* erase slot A first (idempotent: any partial state is rewritten next boot) */
  flash_unlock();
  for (uint32_t addr = SLOT_A; addr < SLOT_A + IMG_MAX; addr += PAGE_SIZE) {
    if (!flash_erase_page(addr)) {
      flash_lock();
      return false;
    }
  }
  for (uint32_t off = 0; off < g_meta.size; off += 256) {
    uint32_t n = g_meta.size - off;
    if (n > 256) n = 256;
    if (!flash_write(SLOT_A + off, (const uint8_t*)(SLOT_B + off), n)) {
      flash_lock();
      return false;
    }
  }
  flash_lock();
  return image_ok(SLOT_A, g_meta.size, g_meta.crc);
}

static void jump_to(uint32_t base) {
  const uint32_t sp = *(volatile uint32_t*)base;
  const uint32_t pc = *(volatile uint32_t*)(base + 4);
  /* sanity: stack pointer must live in SRAM, reset vector must be in flash */
  if ((sp & 0x2FFE0000u) != 0x20000000u) return;
  if (pc < 0x08000000u || pc > 0x0800FFFFu) return;

  SysTick->CTRL = 0;
  SysTick->LOAD = 0;
  SysTick->VAL = 0;
  for (int i = 0; i < 8; i++) NVIC->ICER[i] = 0xFFFFFFFFu;
  SCB->VTOR = base;
  __DSB();
  __ISB();

  /* Do the final Msp/branch in asm: after Msp is replaced the C stack is gone,
     so any compiler-generated stack access (e.g. reloading the function pointer)
     would read garbage. */
  __asm volatile("msr msp, %0\n\t"
                 "bx  %1\n\t"
                 :
                 : "r"(sp), "r"(pc)
                 : "memory");
  __builtin_unreachable();
}

int main(void) {
  led_init();
  blink(2, 60);

  if (!meta_load()) {
    /* first boot / erased metadata: assume slot A holds a valid image */
    blink(3, 40);
    jump_to(SLOT_A);
    for (;;) {
    }
  }

  if (g_meta.pending == 1) {
    if (!image_ok(SLOT_B, g_meta.size, g_meta.crc)) {
      /* staging image is bad: drop it and keep running the current slot A */
      g_meta.pending = 0;
      meta_save();
      blink(4, 120);
    } else {
      /* fast blink = copying staged image into slot A */
      led(true);
      bool ok = install_from_slot_b();
      led(false);
      if (ok) {
        g_meta.pending = 0;
        meta_save();
        blink(3, 40);
      } else {
        /* copy failed; slot B is still valid, so a power cycle retries */
        for (;;) {
          blink(10, 200);
        }
      }
    }
  }

  jump_to(SLOT_A);
  for (;;) {
    /* nothing to run: blink slowly and wait for ST-Link */
    blink(1, 500);
  }
}
