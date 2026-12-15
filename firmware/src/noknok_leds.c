/* SPDX-License-Identifier: MIT
 * Copyright (c) noknok
 */
/*
 * noknok LEDs Module - Firmware v1.9.0 (USBD / FSDEV)
 * MCU:   CH32V203G6U6
 * CLOCK: boots on HSI, manual switch to HSE(24MHz) x2 = 48 MHz (crystal-accurate).
 * USB:   USBD (FSDEV) controller via extralibs/usbd.c - the SAME controller the
 *        WCH bootloader uses (D+ pull-up via EXTEN_USBD_PU_EN).
 *        48 MHz core -> USBPRE=DIV1 -> 48 MHz USB clock.
 * LEDs:  8x WS2812b on PA3 via TIM2_CH4 + DMA1_Channel2 (polling).
 * TIME:  TIM3 free-running 1 kHz (1 ms/tick) timebase for durations + animations.
 *
 * v1.6 changes:
 *   - UNIQUE USB SERIAL: iSerialNumber is built at boot from the 96-bit chip UID
 *     (ESIG at 0x1FFFF7E8) -> 24 hex chars, so every module is uniquely
 *     identifiable on the USB bus (USB counterpart of the I2C UID).
 *   - 0x10 SET_LED: full per-LED control in one command (index/RGB/brightness/duration).
 *   - 0x20 PLAY_PRESET: 5 non-blocking animations (rainbow/breathe/chase/wipe/twinkle),
 *     fire-and-forget on the module (mirrors the buzzer's preset tunes).
 *
 * Command protocol (binary over USB serial; see module README):
 *   0x00                              all off
 *   0x01 R G B                        all one colour
 *   0x02 i R G B                      one LED
 *   0x03 B                            global brightness
 *   0x04 [24]                         8x RGB at once
 *   0x05                              show (re-latch current frame)
 *   0x10 i R G B BR durLo durHi       SET_LED: i(0xFF=all), brightness, duration ms (0=hold)
 *   0x20 preset speed R G B           PLAY_PRESET 1..6 (speed=ms/step, 0=default -
 *                                     EXCEPT preset 6 SUNDOWN, where speed instead
 *                                     means MINUTES, 0=default 30 - see below)
 *   0xF0  -> 4E 4E 04                 identity
 *   0xB1  -> PROTO MAJ MIN PAT        GET_VERSION
 *   0xB0  -> (no reply)               ENTER_BOOTLOADER: hand off to the noknok USB bootloader (OTA)
 *
 * v1.8 changes (OTA-capable, bootloader-hosted):
 *   - App relinked at 0x2000 (app.ld) to run UNDER the noknok USB bootloader
 *     (module-USB-bootloader), with the top 16 B of RAM reserved as the handoff cell.
 *   - 0xB0 ENTER_BOOTLOADER: writes the handoff magic (0x6E6B4F54 @ 0x200027F0) +
 *     NVIC_SystemReset(); the bootloader catches it on reset and stays in USB
 *     flashing mode. Same proven pattern as the I2C modules.
 *   - Requires the bootloader flashed once via the BOOT0 jumper; thereafter the
 *     app updates over USB (tools/usb_flash.ps1 in module-USB-bootloader).
 *
 * v1.8.1 changes:
 *   - NEW PRESET 6 = SUNDOWN: a ONE-SHOT fade from full brightness to off in the
 *     caller-supplied colour (e.g. blue, for a "help my kid fall asleep" light).
 *     Unlike presets 1-5 (which loop forever until the next command), SUNDOWN
 *     runs once and then stops itself (anim=0) with the LEDs off.
 *   - EASING: quadratic ease-out, fraction = (1 - t/total)^2, computed in Q10
 *     fixed point (no FPU on this MCU). This is CONCAVE: brightness drops fast
 *     at the start and crawls the last stretch down to zero, not a linear ramp.
 *   - SPEED FIELD REPURPOSED FOR THIS PRESET ONLY: the existing `speed` byte in
 *     0x20 PLAY_PRESET means "ms per animation step" for presets 1-5, but a
 *     single byte of milliseconds cannot encode a useful total duration for a
 *     multi-minute fade. For preset 6 ONLY, `speed` is reinterpreted as MINUTES
 *     (1-255 min); 0 defaults to 30 min. This is a deliberate, flagged exception
 *     -- not a silent redefinition -- so a future preset must NOT assume `speed`
 *     always means ms/step without checking which preset it's serving.
 *
 * v1.8.2 changes (29 Sep 2026):
 *   - LOSSLESS USB RECEIVE. usbd.c's printf RX path (64 B buffer, discard-oldest)
 *     could drop bytes when more than one packet arrived before the main loop polled;
 *     the parser then desynced and stray 0x00 bytes executed as ALL OFF. Now our own
 *     256 B ring + USB NAK flow control (see 'USB receive path').
 *     FUNCONF_USE_USBPRINTF = 0. Same fix as the LEDs 16x firmware v2.0.1.
 *
 * v1.8.3 changes (19 Nov 2026, DEV-269):
 *   - GLITCH-FREE LED FRAMES on fast re-sends: compare preload on, every frame starts
 *     from a stopped bit timer with a leading low slot, IRQs off during the frame.
 *     Same fix as the LEDs 16x firmware v2.2.2 (DEV-78). See ws_show().
 */

#include "ch32fun.h"
#include "usbd.h"
#include <string.h>

/* Firmware version - reported via 0xB1 GET_VERSION (noknok ecosystem standard,
 * command range 0xB0-0xBF). PROTOCOL_VERSION = shared noknok protocol level;
 * FW_VERSION_* = this firmware's semver (keep equal to the release tag). */
#define PROTOCOL_VERSION  0x01
#define FW_VERSION_MAJOR  1
#define FW_VERSION_MINOR  9
#define FW_VERSION_PATCH  0

/* noknok app header + watchdog (DEV-102, ADR-017). Stage-1 2.1.0 reads this
 * header at app base + 0x200 (app.ld places it) at every boot. Flag bit 0 =
 * WATCHDOG-AWARE: stage-1 then arms the IWDG (~4 s) before the jump and counts
 * the boot in the no-init cell 0x200027FC; this app kicks the IWDG every main
 * loop pass and clears the cell after APP_HEALTHY_MS of normal running. Three
 * watchdog resets without getting healthy -> the module waits in its bootloader
 * (PID 0x4E42) and the brain reflashes it. On an older bootloader (no header
 * check) the IWDG never starts: the kick and the cell write are harmless. */
typedef struct { uint32_t magic, target, layout, version, flags; } app_hdr_t;
__attribute__((section(".app_hdr"), used))
const app_hdr_t app_hdr = {
    0x31414B4Eu,                 /* "NKA1"                     */
    0x33303256u,                 /* "V203"                     */
    4u,                          /* flash layout 4             */
    ((uint32_t)PROTOCOL_VERSION << 24) | ((uint32_t)FW_VERSION_MAJOR << 16) |
    ((uint32_t)FW_VERSION_MINOR << 8)  |  (uint32_t)FW_VERSION_PATCH,
    0x00000001u,                 /* flags: bit 0 watchdog-aware */
};
#define APP_ATTEMPT_CELL  (*(volatile uint32_t *)0x200027FCu)
#define APP_HEALTHY_MS    5000u
static inline void iwdg_kick(void) { IWDG->CTLR = 0xAAAA; }

/* ============================================================
 * Unique USB serial number (built from chip UID at boot)
 * Raw USB string descriptor: [bLength=50, bDescriptorType=3, 24x UTF-16LE hex].
 * usb_config.h references this via `extern uint8_t noknok_serial[]`.
 * ============================================================ */
uint8_t noknok_serial[2 + 24 * 2];

static void build_serial(void) {
    const volatile uint8_t *uid = (const volatile uint8_t *)0x1FFFF7E8; /* ESIG UNIID, 96-bit */
    static const char H[] = "0123456789ABCDEF";
    noknok_serial[0] = sizeof(noknok_serial);  /* bLength = 50 */
    noknok_serial[1] = 0x03;                    /* bDescriptorType = String */
    for (int i = 0; i < 12; i++) {              /* 12 UID bytes -> 24 hex chars */
        uint8_t b = uid[i];
        uint8_t hi = H[b >> 4], lo = H[b & 0x0F];
        noknok_serial[2 + (i * 2) * 2]     = hi;  noknok_serial[2 + (i * 2) * 2 + 1]     = 0x00;
        noknok_serial[2 + (i * 2 + 1) * 2] = lo;  noknok_serial[2 + (i * 2 + 1) * 2 + 1] = 0x00;
    }
}

/* ============================================================
 * Manual clock: HSI boot -> HSE 24 MHz x2 = 48 MHz
 * ============================================================ */
static int clock_to_hse_48(void) {
    RCC->CTLR |= RCC_HSEON;
    volatile uint32_t t = 1500000;
    while (t--) { if (RCC->CTLR & RCC_HSERDY) break; }
    if (!(RCC->CTLR & RCC_HSERDY)) return 0;
    FLASH->ACTLR = (FLASH->ACTLR & ~0x07u) | 0x01u;       /* 1 wait-state @48MHz */
    RCC->CFGR0 = RCC_HPRE_DIV1 | RCC_PPRE1_DIV1 | RCC_PPRE2_DIV1
               | RCC_PLLSRC | RCC_PLLMULL2;
    RCC->CTLR |= RCC_PLLON;
    t = 1500000;
    while (t--) { if (RCC->CTLR & RCC_PLLRDY) break; }
    if (!(RCC->CTLR & RCC_PLLRDY)) return 0;
    RCC->CFGR0 = (RCC->CFGR0 & ~(uint32_t)0x03) | RCC_SW_PLL;
    t = 1500000;
    while (t--) { if ((RCC->CFGR0 & RCC_SWS) == 0x08) break; }
    return ((RCC->CFGR0 & RCC_SWS) == 0x08);
}

/* ============================================================
 * TIM3 free-running 1 ms timebase
 * ============================================================ */
static void timebase_init(void) {
    RCC->APB1PCENR |= RCC_APB1Periph_TIM3;
    TIM3->PSC    = 48000 - 1;     /* 48 MHz / 48000 = 1 kHz -> 1 tick per ms */
    TIM3->ATRLR  = 0xFFFF;
    TIM3->CTLR1  = TIM_ARPE;
    TIM3->SWEVGR = TIM_UG;
    TIM3->CTLR1 |= TIM_CEN;
}
static inline uint16_t now_ms(void) { return (uint16_t)TIM3->CNT; }

/* ============================================================
 * WS2812b driver (polling) @48MHz
 * ============================================================ */
#define LED_COUNT      8
#define WS_PERIOD      60
#define WS_T1H         38
#define WS_T0H         19
#define WS_RESET_BITS  60
#define WS_LEAD_SLOTS  1    /* DEV-269: one low slot before the first data bit */
#define WS_BUF_LEN     (WS_LEAD_SLOTS + LED_COUNT * 24 + WS_RESET_BITS)

static uint16_t ws_dma_buf[WS_BUF_LEN] __attribute__((aligned(4)));

static void ws_build_buf(uint8_t *grb) {
    uint16_t *p = ws_dma_buf;
    *p++ = 0;                                          /* lead slot, see ws_show() */
    for (int i = 0; i < LED_COUNT * 3; i++) {
        uint8_t byte = grb[i];
        for (int bit = 7; bit >= 0; bit--)
            *p++ = (byte >> bit) & 1 ? WS_T1H : WS_T0H;
    }
    memset(p, 0, WS_RESET_BITS * sizeof(uint16_t));
}

static void ws_init(void) {
    RCC->APB1PCENR |= RCC_APB1Periph_TIM2;
    RCC->AHBPCENR  |= RCC_AHBPeriph_DMA1;     /* re-enable DMA1 (USBDSetup overwrote AHBPCENR) */
    RCC->APB2PCENR |= RCC_APB2Periph_AFIO | RCC_APB2Periph_GPIOA;
    GPIOA->CFGLR = (GPIOA->CFGLR & ~(0xFUL << 12)) | (0xBUL << 12);
    TIM2->PSC     = 0;
    TIM2->ATRLR   = WS_PERIOD - 1;
    TIM2->CH4CVR  = 0;
    /* CH4: PWM mode 1 (OC4M=110) + output-compare PRELOAD (OC4PE): a DMA-written pulse
     * width only becomes active at the next update, so every bit is a whole pulse (DEV-269). */
    TIM2->CHCTLR2 = (TIM2->CHCTLR2 & ~0xFF00) | ((0x60 | 0x08) << 8);
    TIM2->CCER   |= TIM_CC4E;
    TIM2->CTLR1  |= TIM_ARPE;
    TIM2->DMAINTENR |= TIM_UDE;
    DMA1_Channel2->CFGR  = 0;
    DMA1_Channel2->PADDR = (uint32_t)&TIM2->CH4CVR;
    DMA1_Channel2->CFGR  =
        DMA_CFGR1_DIR | DMA_CFGR1_MINC | DMA_CFGR1_PSIZE_0 |
        DMA_CFGR1_MSIZE_0 | DMA_CFGR1_PL_1;
    TIM2->CTLR1 |= TIM_CEN;
}

static void ws_show(uint8_t *grb) {
    ws_build_buf(grb);
    /* DEV-269 (v1.8.3, same fix as LEDs 16x 2.2.2 / DEV-78): every frame starts from a
     * STOPPED bit timer. Before, the DMA was armed while TIM2 kept running and without
     * compare preload, so a stale update request or a late DMA write could double, drop
     * or cut a bit slot and the frame arrived shifted (one LED off-colour / ring flash on
     * fast re-sends). Now: stop the timer (line low, CCR = 0), arm the DMA, restart from
     * CNT = 0; a stale request can only move the LEAD slot (0) into the preload early.
     * Interrupts are off for the ~0.4 ms of the frame; the USB hardware NAKs meanwhile. */
    TIM2->CTLR1 &= ~TIM_CEN;
    DMA1_Channel2->CFGR  &= ~DMA_CFGR1_EN;
    DMA1->INTFCR = DMA1_IT_TC2;
    DMA1_Channel2->CNTR  = WS_BUF_LEN;
    DMA1_Channel2->MADDR = (uint32_t)ws_dma_buf;
    DMA1_Channel2->CFGR |= DMA_CFGR1_EN;
    TIM2->CNT = 0;
    __disable_irq();
    TIM2->CTLR1 |= TIM_CEN;                   /* first update in 1.25 us loads the lead slot */
    while (!(DMA1->INTFR & DMA1_IT_TC2));
    __enable_irq();
    DMA1->INTFCR = DMA1_IT_TC2;
}

/* ============================================================
 * LED state
 * ============================================================ */
static uint8_t fr[LED_COUNT], fg[LED_COUNT], fb[LED_COUNT];
static uint8_t brightness = 255;
static inline uint8_t scale(uint8_t v) { return (uint16_t)v * brightness / 255; }

static void show(void) {
    uint8_t grb[LED_COUNT * 3];
    for (int i = 0; i < LED_COUNT; i++) {
        grb[i*3+0] = scale(fg[i]); grb[i*3+1] = scale(fr[i]); grb[i*3+2] = scale(fb[i]);
    }
    ws_show(grb);
}
static void set_all(uint8_t r, uint8_t g, uint8_t b) {
    for (int i = 0; i < LED_COUNT; i++) { fr[i]=r; fg[i]=g; fb[i]=b; }
}

/* ============================================================
 * Per-LED timed-off (0x10 duration) + animation engine (0x20)
 * ============================================================ */
static uint16_t led_deadline[LED_COUNT];   /* TIM3 ms value at which the LED turns off */
static uint8_t  led_timed[LED_COUNT];      /* 1 = a deadline is armed for this LED */

static uint8_t  anim = 0;                   /* 0 = none, 1..6 = active preset */
static uint8_t  anim_r, anim_g, anim_b;     /* preset base colour */
static uint16_t anim_step_ms = 40;          /* ms between animation steps */
static uint16_t anim_last;                  /* last step timestamp */
static uint16_t anim_phase;                 /* animation phase counter (also used as
                                              * SUNDOWN's elapsed-step counter) */
static uint16_t anim_total_steps;           /* SUNDOWN only: steps for a full fade */

static uint32_t rng_state = 0xA5A5F00D;
static inline uint32_t rng(void) {
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 17; rng_state ^= rng_state << 5;
    return rng_state;
}

/* Stop any running animation and clear all pending timed-off deadlines. Called
 * by every immediate command so manual control always wins. */
static void cancel_dynamic(void) {
    anim = 0;
    for (int i = 0; i < LED_COUNT; i++) led_timed[i] = 0;
}

/* NeoPixel-style colour wheel: hue 0..255 -> RGB. */
static void wheel(uint8_t pos, uint8_t *r, uint8_t *g, uint8_t *b) {
    if (pos < 85)       { *r = 255 - pos*3; *g = pos*3;       *b = 0; }
    else if (pos < 170) { pos -= 85;  *r = 0; *g = 255 - pos*3; *b = pos*3; }
    else                { pos -= 170; *r = pos*3; *g = 0;     *b = 255 - pos*3; }
}

static void anim_render(void) {
    switch (anim) {
        case 1: /* rainbow rotate */
            for (int i = 0; i < LED_COUNT; i++)
                wheel((uint8_t)(anim_phase + i * (256 / LED_COUNT)), &fr[i], &fg[i], &fb[i]);
            anim_phase += 4;
            break;
        case 2: { /* breathe (triangle on base colour) */
            uint8_t t = anim_phase & 0xFF;
            uint8_t lvl = (t < 128) ? (uint8_t)(t * 2) : (uint8_t)((255 - t) * 2);
            for (int i = 0; i < LED_COUNT; i++) {
                fr[i] = (uint16_t)anim_r * lvl / 255;
                fg[i] = (uint16_t)anim_g * lvl / 255;
                fb[i] = (uint16_t)anim_b * lvl / 255;
            }
            anim_phase += 4;
            break;
        }
        case 3: /* theatre chase (every 3rd LED, base colour) */
            for (int i = 0; i < LED_COUNT; i++) {
                uint8_t on = (((i + anim_phase) % 3) == 0);
                fr[i] = on ? anim_r : 0; fg[i] = on ? anim_g : 0; fb[i] = on ? anim_b : 0;
            }
            anim_phase += 1;
            break;
        case 4: { /* colour wipe (fill up then clear, repeat) */
            uint8_t k = anim_phase % (LED_COUNT + 1);
            for (int i = 0; i < LED_COUNT; i++) {
                uint8_t on = (i < k);
                fr[i] = on ? anim_r : 0; fg[i] = on ? anim_g : 0; fb[i] = on ? anim_b : 0;
            }
            anim_phase += 1;
            break;
        }
        case 5: /* twinkle (random sparkle in base colour) */
            for (int i = 0; i < LED_COUNT; i++) {
                if ((rng() & 0x07) == 0) { fr[i] = anim_r; fg[i] = anim_g; fb[i] = anim_b; }
                else                     { fr[i] = 0; fg[i] = 0; fb[i] = 0; }
            }
            anim_phase += 1;
            break;
        case 6: { /* SUNDOWN: one-shot fade from full brightness to off over
                   * anim_total_steps steps, EASED (quadratic ease-out: fast
                   * dim at the start, slow crawl to zero at the end) - see the
                   * SUNDOWN comment block above anim_render() for the formula
                   * and why speed means "minutes" here, not "ms/step". */
            uint16_t t = anim_phase;                       /* elapsed steps */
            if (t >= anim_total_steps) {
                set_all(0, 0, 0);
                anim = 0;                                   /* one-shot: stop, stay off */
                break;
            }
            /* frac = (1 - t/total)^2, computed in Q10 fixed point (0..1024).
             * remain10 = (1 - t/total) scaled to 0..1024 (16x16->32 bit, no FPU). */
            uint32_t remain10 = ((uint32_t)(anim_total_steps - t) << 10) / anim_total_steps;
            uint32_t frac10   = (remain10 * remain10) >> 10;  /* square, rescale back to Q10 */
            for (int i = 0; i < LED_COUNT; i++) {
                fr[i] = (uint8_t)(((uint32_t)anim_r * frac10) >> 10);
                fg[i] = (uint8_t)(((uint32_t)anim_g * frac10) >> 10);
                fb[i] = (uint8_t)(((uint32_t)anim_b * frac10) >> 10);
            }
            anim_phase += 1;
            break;
        }
        default: return;
    }
    show();
}

/* ============================================================
 * Command parser
 * ============================================================ */
typedef enum { PARSE_IDLE, PARSE_WAIT } ParseState;
static ParseState ps = PARSE_IDLE;
static uint8_t cmd_byte=0, cmd_buf[24], cmd_need=0, cmd_got=0;

/* ------------------------------------------------------------
 * 0xB0 ENTER_BOOTLOADER - hand off to the noknok USB bootloader for OTA.
 * Writes the agreed magic to the no-init handoff cell (top 16 B of RAM, kept
 * out of the linker's RAM region by app.ld so it survives a warm reset), then
 * a system reset. The bootloader runs first on every reset, sees the magic,
 * and stays in USB flashing mode. Same proven pattern as the I2C modules, and
 * NVIC_SystemReset is the reset we validated reboots cleanly on this chip.
 * NOTE: this app must be built with app.ld (linked at 0x2000 + handoff cell).
 * ------------------------------------------------------------ */
#define HANDOFF_CELL    (*(volatile uint32_t *)0x200027F0u)
#define ENTER_BL_MAGIC  0x6E6B4F54u   /* 'nkOT' - must match the bootloader */

static void enter_bootloader(void) {
    HANDOFF_CELL = ENTER_BL_MAGIC;
    NVIC_SystemReset();
    while (1) { }   /* unreachable */
}

static void execute(void) {
    switch (cmd_byte) {
        case 0x00: cancel_dynamic(); set_all(0,0,0); show(); break;
        case 0x01: cancel_dynamic(); set_all(cmd_buf[0],cmd_buf[1],cmd_buf[2]); show(); break;
        case 0x02:
            cancel_dynamic();
            if (cmd_buf[0] < LED_COUNT) {
                fr[cmd_buf[0]]=cmd_buf[1]; fg[cmd_buf[0]]=cmd_buf[2]; fb[cmd_buf[0]]=cmd_buf[3]; show();
            }
            break;
        case 0x03: brightness = cmd_buf[0]; show(); break;
        case 0x04:
            cancel_dynamic();
            for (int i=0;i<LED_COUNT;i++){ fr[i]=cmd_buf[i*3+0]; fg[i]=cmd_buf[i*3+1]; fb[i]=cmd_buf[i*3+2]; }
            show(); break;
        case 0x05: show(); break;

        case 0x10: { /* SET_LED: i R G B brightness durLo durHi */
            cancel_dynamic();
            uint8_t idx = cmd_buf[0], r = cmd_buf[1], g = cmd_buf[2], b = cmd_buf[3];
            brightness = cmd_buf[4];
            uint16_t dur = (uint16_t)cmd_buf[5] | ((uint16_t)cmd_buf[6] << 8);
            uint16_t deadline = now_ms() + dur;
            if (idx == 0xFF) {
                set_all(r, g, b);
                if (dur) for (int i=0;i<LED_COUNT;i++){ led_deadline[i]=deadline; led_timed[i]=1; }
            } else if (idx < LED_COUNT) {
                fr[idx]=r; fg[idx]=g; fb[idx]=b;
                if (dur) { led_deadline[idx]=deadline; led_timed[idx]=1; }
            }
            show();
            break;
        }
        case 0x20: { /* PLAY_PRESET: preset speed R G B */
            uint8_t p = cmd_buf[0];
            if (p >= 1 && p <= 6) {
                for (int i=0;i<LED_COUNT;i++) led_timed[i]=0;  /* drop pending timed-offs */
                anim = p;
                anim_r = cmd_buf[2]; anim_g = cmd_buf[3]; anim_b = cmd_buf[4];
                anim_phase = 0;
                if (p == 6) {
                    /* SUNDOWN reinterprets `speed` as MINUTES (not ms/step) -
                     * a 1-byte ms/step can't encode a 30-minute total duration.
                     * speed=0 -> default 30 min. Fixed cadence: 1 render/second
                     * (smooth enough for a slow fade, keeps anim_total_steps
                     * within a uint16_t for up to ~18 hours). */
                    uint8_t minutes = cmd_buf[1] ? cmd_buf[1] : 30;
                    anim_step_ms = 1000;
                    anim_total_steps = (uint16_t)((uint32_t)minutes * 60u);
                } else {
                    anim_step_ms = cmd_buf[1] ? cmd_buf[1] : 40;
                }
                anim_last = now_ms();
                anim_render();   /* draw first frame immediately */
            }
            break;
        }

        case 0xF0: { static const uint8_t id[3]={0x4E,0x4E,0x04}; USBD_SendEndpoint(3, (uint8_t*)id, 3); break; }
        case 0xB1: { static const uint8_t ver[4]={PROTOCOL_VERSION,FW_VERSION_MAJOR,FW_VERSION_MINOR,FW_VERSION_PATCH}; USBD_SendEndpoint(3, (uint8_t*)ver, 4); break; }
        case 0xB0: enter_bootloader(); break;  /* ENTER_BOOTLOADER (no reply; resets) */
    }
}

static void process_byte(uint8_t b) {
    if (ps == PARSE_IDLE) {
        cmd_byte = b; cmd_got = 0;
        switch (b) {
            case 0x00: cmd_need=0; break;
            case 0x01: cmd_need=3; break;
            case 0x02: cmd_need=4; break;
            case 0x03: cmd_need=1; break;
            case 0x04: cmd_need=24; break;
            case 0x05: cmd_need=0; break;
            case 0x10: cmd_need=7; break;
            case 0x20: cmd_need=5; break;
            case 0xF0: cmd_need=0; break;
            case 0xB1: cmd_need=0; break;
            case 0xB0: cmd_need=0; break;
            default: return;
        }
        if (cmd_need==0) execute(); else ps=PARSE_WAIT;
    } else {
        cmd_buf[cmd_got++] = b;
        if (cmd_got >= cmd_need) { execute(); ps=PARSE_IDLE; }
    }
}

/* ============================================================
 * USB receive path (CDC OUT = EP2) - lossless, with USB flow control
 *
 * WHY this is ours and not usbd.c's (v1.8.2): usbd.c's built-in receive path
 * (FUNCONF_USE_USBPRINTF) has a 64-byte buffer that silently DISCARDS THE
 * OLDEST BYTES when a second packet arrives before the main loop polls. A
 * long command, or several back-to-back commands, arriving in more than one
 * packet could lose bytes; the rest was then parsed as commands (0x00 =
 * ALL OFF). Found on the LEDs 16x bench 29 Sep 2026, ported here in v1.8.2.
 *
 * Here: a 256-byte ring filled from the USB interrupt. If fewer than 64 bytes
 * (one full packet) are free after a packet, the USB interrupt is masked. The
 * endpoint hardware then NAKs further OUT packets on its own, so the host just
 * retries - it can never overrun us. The main loop drains the ring and unmasks.
 * ============================================================ */
#define RX_RING_SIZE   256                     /* power of two */
#define RX_PKT_MAX     64                      /* full-speed bulk max packet */
static uint8_t           rx_ring[RX_RING_SIZE];
static volatile uint16_t rx_head;              /* written by the USB IRQ only */
static volatile uint16_t rx_tail;              /* written by the main loop only */
static volatile uint8_t  rx_paused;            /* 1 = USB IRQ masked for flow control */

/* usbd.c callback (USB IRQ context): data arrived on an OUT endpoint. */
void HandleDataOut(struct _USBState *ctx, int endp, uint8_t *data, int len) {
    if (endp == 0) { ctx->USBD_SetupReqLen = 0; return; }   /* EP0 data stage: ACK */
    if (endp != 2) return;
    uint16_t h = rx_head;
    for (int i = 0; i < len; i++) rx_ring[h++ & (RX_RING_SIZE - 1)] = data[i];
    rx_head = h;
    if (RX_RING_SIZE - (uint16_t)(h - rx_tail) < RX_PKT_MAX) {
        NVIC_DisableIRQ(USB_LP_CAN1_RX0_IRQn);   /* no room for another packet -> NAK */
        rx_paused = 1;
    }
}

/* usbd.c callback: IN request on an endpoint - nothing queued here. */
int HandleInRequest(struct _USBState *ctx, int endp, uint8_t *data, int len) {
    (void)ctx; (void)endp; (void)data; (void)len;
    return 0;
}

/* usbd.c callback: CDC class requests (line coding etc.) - accept them all.
 * Identical to usbd.c's FUNCONF_USE_USBPRINTF version. */
int HandleSetupCustom(struct _USBState *ctx, int setup_code) {
    int ret = -1;
    if (ctx->USBD_SetupReqType & USB_REQ_TYP_CLASS) {
        switch (setup_code) {
            case CDC_SET_LINE_CODING:
            case CDC_SET_LINE_CTLSTE:
            case CDC_SEND_BREAK:      ret = (ctx->USBD_SetupReqLen) ? ctx->USBD_SetupReqLen : -1; break;
            case CDC_GET_LINE_CODING: ret = ctx->USBD_SetupReqLen; break;
            default:                  ret = 0; break;
        }
    } else {
        ret = 0;   /* go to STALL */
    }
    return ret;
}

/* Main loop: take everything received so far, release flow control, then parse.
 * The IRQ is unmasked BEFORE parsing so replies (0xF0/0xB1 on EP3) can complete. */
static void rx_poll(void) {
    uint8_t buf[RX_RING_SIZE];
    uint16_t t = rx_tail, n = (uint16_t)(rx_head - t);
    for (uint16_t i = 0; i < n; i++) buf[i] = rx_ring[(t + i) & (RX_RING_SIZE - 1)];
    rx_tail = t + n;
    if (rx_paused) { rx_paused = 0; NVIC_EnableIRQ(USB_LP_CAN1_RX0_IRQn); }
    for (uint16_t i = 0; i < n; i++) process_byte(buf[i]);
}

/* ============================================================
 * Main
 * ============================================================ */
int main(void) {
#ifdef TEST_HANG_AT_BOOT
    /* BENCH TEST BUILD ONLY (DEV-102, never released): a flagged app that hangs
     * before its first kick, so stage-1 must park it after three strikes. */
    while (1) { }
#endif
    clock_to_hse_48();        /* crystal-accurate 48 MHz first */
    build_serial();           /* fill iSerialNumber from chip UID before enumeration */
    USBDSetup();              /* FSDEV USB device (asserts EXTEN_USBD_PU_EN) */
    timebase_init();          /* TIM3 1 ms tick */
    ws_init();                /* re-enables DMA1 after USBDSetup AHBPCENR overwrite */

    /* Boot flash: dim white 300 ms */
    set_all(20,20,20); show();
    Delay_Ms(300);
    set_all(0,0,0); show();

    uint16_t boot_ms = now_ms();
    uint8_t healthy = 0;
    while (1) {
        iwdg_kick();          /* DEV-102: watchdog-aware app (header flag) */
        if (!healthy && (uint16_t)(now_ms() - boot_ms) >= APP_HEALTHY_MS) {
            APP_ATTEMPT_CELL = 0;   /* healthy: stage-1 stops counting this boot */
            healthy = 1;
        }
        rx_poll();            /* parse everything received over USB since last pass */

        uint16_t t = now_ms();

        /* Service per-LED timed-off deadlines (0x10 duration). */
        uint8_t need_show = 0;
        for (int i = 0; i < LED_COUNT; i++) {
            if (led_timed[i] && (int16_t)(t - led_deadline[i]) >= 0) {
                fr[i] = fg[i] = fb[i] = 0; led_timed[i] = 0; need_show = 1;
            }
        }
        if (need_show) show();

        /* Service the active animation (0x20). */
        if (anim && (int16_t)(t - anim_last) >= (int16_t)anim_step_ms) {
            anim_last += anim_step_ms;
            anim_render();
        }

        Delay_Ms(1);
    }
}
