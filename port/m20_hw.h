/* Descent on the m20: the few hardware accesses the host test harness
 * (tools/host/host.c, make host: M20_HOST) replaces. On the board these are
 * the same register accesses and instructions the port always used; on the
 * host the span engine's registers go to the engine's C model
 * (../core/firmware/span_emu.c), the clock, the UART's receive register and
 * the vertical blank to the harness, and the cache and interrupt
 * instructions are dropped. */
#ifndef M20_HW_H
#define M20_HW_H

#include <stdint.h>
#include "m9b_map.h"

#ifdef M20_HOST
uint32_t m20_host_clock(void);              /* CLOCK_CNT: virtual time, on 1 us a read */
uint32_t m20_host_clock_peek(void);         /* the same without moving it on (for measurements:
                                             * the game's time doesn't depend on them) */
uint32_t m20_host_uart_rx(void);            /* the UART's data register: the script's bytes */
void m20_host_vblank(void);                 /* a vertical blank now (waiting for one) */
void m20_host_frame(void);                  /* gr_update has a frame ready */
uint32_t m20_host_sdram_off(const void *p); /* SDRAM_OFF, checked */
void span_emu_write(uint32_t reg, uint32_t v);
uint32_t span_emu_read(uint32_t reg);
#define M20_CLOCK_CNT    m20_host_clock()
#define M20_CLOCK_PEEK   m20_host_clock_peek()
#define M20_UART_DATA    m20_host_uart_rx()
#define SPAN_W(r, v)     span_emu_write((r), (v))
#define SPAN_R(r)        span_emu_read(r)
#define CBO_CLEAN(a)     ((void)(a))
#define CBO_FLUSH(a)     ((void)(a))
#define IRQ_OFF(m)       ((m) = 0)
#define IRQ_ON()         ((void)0)
#else
#define M20_CLOCK_CNT    (*(volatile uint32_t*)(M9B_TIMING + 0xCu))
#define M20_CLOCK_PEEK   (*(volatile uint32_t*)(M9B_TIMING + 0xCu))
#define M20_UART_DATA    (*(volatile uint32_t*)M9B_UART)
#define SPAN_W(r, v)     (((volatile uint32_t *)0x490000u)[r] = (v))
#define SPAN_R(r)        (((volatile uint32_t *)0x490000u)[r])
#define CBO_CLEAN(a)     asm volatile("cbo.clean (%0)" :: "r"(a) : "memory")
#define CBO_FLUSH(a)     asm volatile("cbo.flush (%0)" :: "r"(a) : "memory")
#define IRQ_OFF(m)       asm volatile("csrrci %0, mstatus, 8" : "=r"(m))
#define IRQ_ON()         asm volatile("csrsi mstatus, 8")
#endif

#endif
