/* SPDX-License-Identifier: GPL-3.0-only
 * NORILSK: boot, the interrupts, the main loop (Tonitor's main.c, without its sessions). The boot order, the TIMER5 and audio ISRs, the crash screen and the update hooks follow SLOOP's
 * / Felucca's main.c and audio.c (Leo Kuroshita, GPL-3.0). */
extern uint32_t _data_start[], _data_end[], _data_load[], _bss_start[], _bss_end[];
extern uint32_t _pool_start[], _pool_end[], _rt_start[], _rt_end[], _rt_load[];
extern uint32_t _ft_start[], _ft_end[], _ft_load[];

/* ------------------------------------------------------------ audio --- */
#define HALF_WORDS (HALF_FRAMES * 2u)
#define OUT_SHIFT 7              /* Q15 -> 24 bit, a -6 dBFS ceiling */
static int32_t abuf[2u * HALF_WORDS] __attribute__((aligned(4)));

static struct {
    volatile uint32_t in_audio;  /* TIMER5 reads it: what may nest in the render */
    uint32_t halves, late, max_us, last_us, cpu_q8;
    uint8_t over;                /* bit k: the half k halves ago was over 90 % */
} dbg;
static volatile uint32_t t5_nested_ticks;

void fm1_alnk0_irq(void)         /* via isr_alnk0 (hal/fm1_isr.S) */
{
    uint8_t p;
    uint32_t t0;
    dbg.in_audio = 1;
    p = fm1_audio_pending();
    t0 = fm1_ticks();
    t5_nested_ticks = 0;
    fm1_audio_ack_aux(p);
    if (p & FM1_AUDIO_HALF) {
        uint32_t half = fm1_audio_free_half(), b, i, all, us;
        int32_t *o = &abuf[half * HALF_WORDS];
#if FELUCCA_UAC
        uac_render_start();                      /* (USB audio: the ring checked, primed if the host starts reading) */
#endif
        for (b = 0; b < HALF_FRAMES; b += CTL) {
            mix_block(o + 2u * b);
#if FELUCCA_UAC
            uac_tap(usb_blk, CTL);               /* (the block, Q15, to the host -- before the MASTER knob: usb.c) */
#endif
            for (i = 0; i < 2u * CTL; i++)
                o[2u * b + i] <<= OUT_SHIFT;
        }
        fm1_audio_ack_half();
        all = fm1_ticks() - t0;
        us = (all - t5_nested_ticks) / FM1_TICKS_PER_US;
        {
            uint32_t pc = all / FM1_TICKS_PER_US * 100u / (HALF_FRAMES * 1000000u / FS);
            dbg.over = (uint8_t)(dbg.over << 1 | (pc > 90u));
            if (pc >= 100u)
                shed_req = 2;                    /* late: something goes, a held note if it must (gens.c) */
            else if ((dbg.over & 3u) == 3u && !shed_req)
                shed_req = 1;                    /* two near the edge in a row: a tail goes */
            load_pct = (uint8_t)(pc > 255u ? 255u : pc);
        }
        dbg.cpu_q8 = (dbg.cpu_q8 * 15u + (us * 256u) / (HALF_FRAMES * 1000000u / FS)) / 16u;
        if (us > dbg.max_us)
            dbg.max_us = us;
        dbg.last_us = us;
        if (fm1_audio_free_half() != half)
            dbg.late++;
        dbg.halves++;
    }
    dbg.in_audio = 0;
}
extern void isr_alnk0(void);

static void audio_init(void)
{
    uint32_t i;
    for (i = 0; i < 2u * HALF_WORDS; i++)
        abuf[i] = 0;
    fm1_audio_init(abuf, HALF_WORDS, isr_alnk0, 3);
}

/* --------------------------------------- TIMER5: the panel, time, USB --- */
/* 10 kHz, above the audio (it may nest in the render: the scan keeps its pace, the LEDs do not shimmer);
 * USB is polled at 2 kHz, never nested -- but for its audio endpoint, served nested too (a packet each 1 ms frame:
 * the host must not find it empty while a half renders; usb.c uac_service, Tonitor's) */
void fm1_timer5_irq(void)
{
    static uint32_t sub, owed, last, acc;
    uint32_t t0 = fm1_ticks();
    fm1_timer5_ack();
    fm1_input_tick();
    acc += t0 - last;
    last = t0;
    while (acc >= 1000u * FM1_TICKS_PER_US) {
        acc -= 1000u * FM1_TICKS_PER_US;
        fm1_ms++;
    }
    if (sub % 5u == 0u)
        owed |= 1u;
    if (sub % 5u == 2u)
        uart_midi_poll();                        /* (the TRS jack, 2 kHz, nested in the audio too: build 43) */
    if (++sub == 10u)
        sub = 0;
#if FELUCCA_UAC
    uac_service();                               /* USB audio's packet each 1 ms frame, looked to every tick (10 kHz), also
                                                  * while a half renders (build 43, TONITOR build 62's: more than two
                                                  * channels are longer on the wire, and a look each 0.5 ms now and then
                                                  * queued the next too late for its frame -- macOS then resets its
                                                  * clock and drops audio) */
#endif
    if (dbg.in_audio) {
        t5_nested_ticks += fm1_ticks() - t0;
        return;                                  /* (owed stays: usb_poll runs after the render, as before) */
    }
    if (owed & 1u)
        usb_poll();
    owed = 0;
}
extern void isr_timer5(void);

/* -------------------------------------------------------------- faults --- */
static void hexs(char *b, uint32_t v)
{
    uint32_t i;
    for (i = 0; i < 8u; i++)
        b[i] = "0123456789ABCDEF"[(v >> (28u - 4u * i)) & 15u];
    b[8] = 0;
}
static void fm1_fault(const fm1_crash_t *c)
{
    char b[12];
    uint32_t t0;
    fm1_audio_stop();
    lcd_fill(0, 0, 240, 240, RGB(150, 0, 0));
    draw_text_box(0, 20, 240, &FONT_M, "CRASH", C_WHITE, 1);
    hexs(b, c->vec);
    draw_text_box(0, 80, 240, &FONT_M, b, C_WHITE, 1);
    hexs(b, c->pc);
    draw_text_box(0, 130, 240, &FONT_M, b, C_WHITE, 1);
    t0 = fm1_ticks();
    while ((uint32_t)(fm1_ticks() - t0) < 4000u * 1000u * FM1_TICKS_PER_US)
        ;
    fm1_reboot();
}

/* ------------------------------------------- the flash and the update --- */
#include "fm1_flash.h"
static uint8_t flash_ok;
static uint8_t recovery_active;
static int st_read(uint32_t off, void *dst, uint32_t n)   /* 256-byte IRQ-off windows: the audio keeps up */
{
    uint8_t *d = dst;
    while (n) {
        uint32_t k = n > 256u ? 256u : n, f = irq_save();
        int rc = FL_FAR(fl_read_ram)(off, d, k);
        irq_restore(f);
        if (rc)
            return rc;
        off += k;
        d += k;
        n -= k;
    }
    return 0;
}
/* a sector erase with the audio silenced in the same interrupts-off window (else the DMA loops stale audio) */
static int fl_erase4k_quiet(uint32_t off, uint32_t *took)
{
    uint32_t f = irq_save(), i;
    int rc;
    for (i = 0; i < sizeof abuf / sizeof abuf[0]; i++)
        abuf[i] = 0;
    rc = FL_FAR(fl_erase4k_ram)(off, took);
    irq_restore(f);
    return rc;
}

/* the sessions' flash (sessions.c), Tonitor's: reads anywhere; erases and writes only inside the sessions' area */
static int ses_flash_read(uint32_t off, void *p, uint32_t n) { return st_read(off, p, n); }
static int ses_flash_erase(uint32_t off)
{
    uint32_t took;
    if (!FL_IN(off, 0x1000u, SES_LO, SES_HI) || (off & 0xFFFu))
        return -8;
    return fl_erase4k_quiet(off, &took);
}
static int ses_flash_prog(uint32_t off, const void *p, uint32_t n)
{
    if (!FL_IN(off, n, SES_LO, SES_HI))
        return -8;
    return fl_write(off, p, n);
}
/* every event posted taken by the ISR (it takes them at a block's start: ~0.7 ms) */
static void ses_isr_sync(void)
{
    uint32_t t0 = fm1_ms;
    while (ev_r != ev_w && (uint32_t)(fm1_ms - t0) < 100u)
        fm1_wdt_feed();
    t0 = fm1_ms;
    while ((uint32_t)(fm1_ms - t0) < 3u)             /* (and a block or two more: the looper's own) */
        fm1_wdt_feed();
}

#define OTA_IDENTITY (recovery_active ? "FM-1_000" : NORILSK_ID)
#include "ota.c"
static int bk_wire(const uint8_t *p, uint32_t n) { return ota_wire_send(p, n); }   /* (backup.c) */
static void recovery_poll(void);
static uint32_t ota_now_ms(void) { return fm1_ms; }
static void ota_idle(void)
{
    fm1_wdt_feed();
    if (recovery_active)
        recovery_poll();
}
static int ota_in_area(uint32_t off, uint32_t n) { return FL_IN(off, n, OTA_AREA, OTA_AREA + OTA_AREA_LEN); }
static int ota_erase(uint32_t off)
{
    uint32_t took;
    if (!ota_in_area(off, 0x1000u) || (off & 0xFFFu))
        return -8;
    return fl_erase4k_quiet(off, &took);
}
static int ota_prog(uint32_t off, const void *p, uint32_t n)
{
    if (!ota_in_area(off, n))
        return -8;
    return fl_write(off, p, n);
}
static int ota_fread(uint32_t off, void *p, uint32_t n) { return st_read(off, p, n); }
static void ota_show(uint32_t step, int32_t code)
{
    static const char *const STEP[] = {"", "PACKAGE", "CHECK", "LOADER", "CONFIRM", "RESTART"};
    char b[16];
    if (recovery_active)
        return;
    lcd_fill(0, 0, 240, 240, C_BLACK);
    draw_text_box(0, 60, 240, &FONT_L, "UPDATE", C_WHITE, 1);
    if (step < 9u) {
        draw_text_box(0, 130, 240, &FONT_M, STEP[step < 6u ? step : 0], RGB(255, 214, 0), 1);
        return;
    }
    if (code == 1)
        str_cpy(b, "DRY RUN OK", sizeof b);
    else {
        uint32_t k = 0, v = (uint32_t)-code;
        str_cpy(b, "FAILED -", sizeof b);
        while (b[k])
            k++;
        if (v >= 10u)
            b[k++] = (char)('0' + v / 10u);
        b[k++] = (char)('0' + v % 10u);
        b[k] = 0;
    }
    draw_text_box(0, 130, 240, &FONT_M, b, RGB(255, 214, 0), 1);
    fm1_delay_ms(1500);
}
static void ota_commit(const uint8_t *parm)
{
    bootguard_clear(&bootguard);                     /* an intended reset */
    usb_detach();
    fm1_delay_ms(30);
    fm1_enter_update(parm);
}
#include "recovery.c"

/* ------------------------------------------------------------ the loop --- */
static void splash(void)
{
    splash_draw(NORILSK_BUILD);                      /* (the logo, the name, the build: logo.c) */
}

static void enter_uboot(const char *why)
{
    fm1_audio_stop();
    lcd_fill(0, 0, 240, 240, C_BLACK);
    draw_text_box(0, 104, 240, &FONT_M, why, RGB(80, 140, 255), 1);
    fm1_delay_ms(20);
    usb_detach();
    fm1_delay_ms(30);
    bootguard.pending = 0;                           /* an intended reset: not a failed boot */
    fm1_enter_uboot();
}

static void fm1_main(void)
{
    int32_t knob = 512 * 16, batt_acc = 0;
    uint32_t healthy_since, t_both = 0, batt_at = 0;
    {
        uint32_t f = irq_save();
        flash_ok = FL_JEDEC_OK(FL_FAR(fl_jedec_ram)());   /* a known 1 MiB part (fm1_flash_id.h) */
        irq_restore(f);
    }
    if (flash_ok)
        ota_boot_cleanup();                          /* a staging area left by an update */
    lcd_init();
    splash();
    fm1_input_init();
    fm1_adc_init();
    ui_init();
    gens_init(ui.seed);                              /* three generators and three effect slots drawn (~1 s: the sounds
                                                      * measured) */
    ses_init(flash_ok);                              /* the sessions in the flash: listed (none loaded: a fresh start) */
    setup_load();                                    /* GLOBAL SETUP's settings (MIDI, USB audio: build 43) */
    pre_scan();                                      /* the presets' names (build 47) */
#if FELUCCA_UAC
    uac_set_nch(mcfg.usb_aud ? UAC_NMAX : 2u);       /* (the USB audio's channels, before the host first sees it) */
#endif
    /* CPU1: after a supply setup that held, on a boot after no failed one, and not barred since power-on. It starts
     * through the mask ROM before it reaches our RAM loop: the PC limit only after (Melodee, Tonitor) */
    if (fm1_core1_boot_allowed(fm1_power_ready, bootguard.failed))
        fm1_multicore_start();
    fm1_guard_enable(FM1_GUARD_PC);
    ui.was_on = (uint8_t)audio_worker_online;
    if (!audio_worker_online)
        say("1 CORE", 4000);                         /* (CPU1 held: half the room. Said, not silent) */
    audio_init();
    usb_start();
    uart_midi_init();                                /* the TRS MIDI IN jack (before TIMER5: PORTH; build 43) */
    fm1_timer5_start(isr_timer5, 4);
    fm1_guard_lock_top();
    fm1_irq_enable_all();
    fm1_delay_ms(700);
    lcd_fill(0, 0, 240, 240, C_BLACK);
    ui.force = 1;
    healthy_since = fm1_ms;
    for (;;) {
        uint32_t m = fm1_ms;
        fm1_wdt_feed();
        usb_retry(fm1_ms);
        if ((uint32_t)(m - healthy_since) >= 30000u && bootguard.pending)
            bootguard_clear(&bootguard);             /* 30 s of this boot: a good one */
        {
            int32_t a = fm1_adc_read(FM1_ADC_MASTER);
            if (a >= 0) {
                uint32_t k10;
                knob += (a * 16 - knob) / 8;
                k10 = (uint32_t)(knob / 16);
                master_q12 = (int32_t)((k10 * k10) >> 8);   /* 0 .. ~4096 */
            }
        }
        if ((uint32_t)(m - batt_at) >= 20u) {        /* the battery's divider (ADC 3), 50 times a second, smoothed */
            int32_t b = fm1_adc_read(FM1_ADC_BATT);
            batt_at = m;
            if (b > 0) {
                batt_acc = batt_acc ? batt_acc + (b * 32 - batt_acc) / 32 : b * 32;
                batt_raw = batt_acc / 32;
            }
        }
        {   /* OCT- and OCT+ held 5 s: UBOOT, the chip's own updater (a way back whatever happens) */
            uint32_t both = (1u << PANEL_BTN[B_OCTDN]) | (1u << PANEL_BTN[B_OCTUP]);
            if ((fm1_in.buttons & both) != both)
                t_both = fm1_ms;
            else if ((uint32_t)(fm1_ms - t_both) > 5000u)
                enter_uboot("UBOOT");
        }
        ota_service();                               /* the installer's handshake */
        if (usb.ota_req) {
            usb.ota_req = 0;
            ev_post(EV_STOP, 0, 0, 0);
            if (flash_ok)
                ota_session();                       /* returns only if nothing was committed */
            lcd_fill(0, 0, 240, 240, C_BLACK);
            ui.force = 1;
        }
        if (usb.uboot_req)
            enter_uboot("UBOOT (USB)");
        ui_input();
        ui_leds();
        ui_draw();
        ses_idle(!gens_sounding() && !loops_playing());   /* (Norilsk's retired sectors blanked, in silence) */
        setup_poll();                                /* (GLOBAL SETUP left: its changes written; USB AUDIO set) */
        midi_poll();                                 /* (the generators' CCs sent as they change) */
        while ((uint32_t)(fm1_ms - m) < 15u)        /* ~60 frames a second at most */
            ui_input();
    }
}

void fm1_cstart(void)
{
    uint32_t *s, *d, p3, src, wdt, boot_mode;
    fm1_time_init();
    fm1_reset_reason();
    p3 = fm1_boot.p3_rst;
    src = fm1_boot.rst_src;
    wdt = fm1_boot.wdt_con;
    fm1_wdt_arm(0x0D);
    fm1_core1_stop();                                /* CPU1 held before the RAM is cleared and copied (Melodee) */
    if ((p3 & 1u) && !(p3 & (4u | 0x40u)))
        bootguard_clear(&bootguard);                /* a power-on: no failed boot to count */
    boot_mode = bootguard_begin(&bootguard);
    if (boot_mode == BOOT_ROM)
        fm1_enter_uboot();
    fm1_irq_init();
    for (d = _bss_start; d < _bss_end; d++)
        *d = 0;
    for (d = _pool_start; d < _pool_end; d++)
        *d = 0;
    for (s = _data_load, d = _data_start; d < _data_end; s++, d++)
        *d = *s;
    for (s = _rt_load, d = _rt_start; d < _rt_end; s++, d++)
        *d = *s;                                     /* the flash driver, which runs from RAM */
    for (s = _ft_load, d = _ft_start; d < _ft_end; s++, d++)
        *d = *s;                                     /* the audio's hottest code, run from RAM too */
    fm1_mailbox_clear();
    fm1_power_ready = (uint8_t)fm1_power_init();   /* stock V15's supplies (Melodee) */
    fm1_guard_enable(FM1_GUARD_STACK | FM1_GUARD_WRITE | FM1_GUARD_BUS);
    fm1_boot.p3_rst = (uint8_t)p3;
    fm1_boot.rst_src = src;
    fm1_boot.wdt_con = (uint8_t)wdt;
    if (boot_mode == BOOT_RECOVERY || recovery_key()) {
        fm1_guard_enable(FM1_GUARD_PC);
        recovery_main();                             /* two failed boots, or OCT- held at power-on */
    }
    fm1_main();
    for (;;)
        ;
}
