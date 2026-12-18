/*
 * PicoRuby MIDI - RP2040 / RP2350 port
 *
 * The same facade as ports/esp32/midi.c (include/midi.h) on the OS-free
 * cores in src/, without an RTOS. Everything this port sends ends up in a
 * transport such as picoruby-usb_midi_host, which talks to TinyUSB, and
 * TinyUSB is only to be called from the context that runs tuh_task(). A
 * pico-sdk alarm runs in an interrupt handler, so neither the clock nor the
 * note scheduler can send from one. Instead MIDI_task() (midi_rp2350.h) does
 * one pass of everything that is due: clock ticks, scheduled note offs and
 * the input sources. The application calls it from the loop that pumps the
 * USB stack (on an RP2350 with PIO-USB: the function that runs tuh_task()).
 *
 * Or MIDI_tick() does all of it from a periodic interrupt, so the timing of
 * the clock, of scheduled note offs and of routing (a device's clock
 * forwarded to another) does not depend on the VM (a frame drawn, a line
 * printed). Once MIDI_tick() has been called, MIDI_task() does nothing.
 * The API called from task context then takes MIDI_port_lock() around what
 * the interrupt also touches (the clock, the scheduler, the input state,
 * the filter queue); the application defines it to keep that interrupt
 * out. The route table is read there unlocked, as the ESP32 port's input
 * task reads it.
 *
 * Everything on one core. Apart from MIDI_tick(), do not call this API
 * from an interrupt handler.
 */

#include <stdlib.h>
#include <string.h>

#include "pico/time.h"

#include "../../include/midi.h"
#include "../../include/midi_parser.h"
#include "../../include/midi_scheduler.h"
#include "../../include/midi_clock_gen.h"
#include "../../include/midi_route.h"
#include "midi_transport.h"   /* picoruby-midi_transport */
#include "midi_packet.h"      /* picoruby-midi_transport */

#include "midi_rp2350.h"

/* System realtime status bytes the clock sends */
#define MIDI_STATUS_TIMING_CLOCK 0xF8
#define MIDI_STATUS_START        0xFA
#define MIDI_STATUS_CONTINUE     0xFB
#define MIDI_STATUS_STOP         0xFC

static inline uint64_t now_us(void)
{
    return time_us_64();
}

/* Default lock: nothing to keep out while MIDI_tick() is not used, or is
 * called from task context (midi_rp2350.h) */
__attribute__((weak)) void MIDI_port_lock(void) {}
__attribute__((weak)) void MIDI_port_unlock(void) {}

/* MIDI_tick() drives everything: MIDI_task() does nothing */
static volatile bool g_ticked_elsewhere = false;

/* ========================================
 * Allocator (midi_rp2350.h)
 * ======================================== */

/* The port's own buffers live as long as the firmware, so only the
 * allocating half is kept; free_fn goes to the SysEx path, which frees. */
static void *(*g_realloc)(void *, size_t) = realloc;

void MIDI_set_allocator(void *(*realloc_fn)(void *, size_t), void (*free_fn)(void *))
{
    if (realloc_fn == NULL || free_fn == NULL) return;
    g_realloc = realloc_fn;
    MIDI_route_set_sysex_alloc(realloc_fn, free_fn);
}

static void *port_calloc(size_t count, size_t size)
{
    void *p = g_realloc(NULL, count * size);
    if (p) memset(p, 0, count * size);
    return p;
}

/* ========================================
 * Cooperative-stop hook
 * ======================================== */

static midi_stop_check_fn g_stop_check_fn = NULL;

void MIDI_set_stop_check(midi_stop_check_fn fn)
{
    g_stop_check_fn = fn;
}

static inline bool midi_stop_requested(void)
{
    return g_stop_check_fn ? g_stop_check_fn() : false;
}

/* ========================================
 * The MIDI clock (one per process)
 *
 * A send-only transport and a route source, as on ESP32: each tick sends
 * Timing Clock (F8) along the routes from the clock while there is one.
 * The ticks are kept on a schedule of absolute times; MIDI_task() sends
 * the ones that are due. After a stall longer than CLOCK_MAX_CATCH_UP
 * ticks the rest are dropped and the schedule starts again from now, so a
 * receiver sees a short pause instead of a burst.
 * ======================================== */

#define CLOCK_MAX_CATCH_UP 4

static bool g_clock_initialized;
static midi_tmask_t g_clock_bit;
static float g_clock_follow_bpm;           /* 0: not following */
static uint32_t g_clock_period_us;         /* Period from the next tick on */
static uint64_t g_clock_next_us;           /* When the next tick is due */
static bool g_clock_running;               /* Between Start and Stop */
static uint32_t g_clock_count;             /* Ticks since init */
static midi_clock_callback_t g_clock_user_cb;

static int clock_tx_send_packet(void *ctx, uint8_t cable, uint8_t cin,
                                uint8_t b1, uint8_t b2, uint8_t b3)
{
    (void)ctx; (void)cable; (void)cin; (void)b1; (void)b2; (void)b3;
    return 0;  /* Nothing is sent to the clock */
}

static bool clock_tx_is_connected(void *ctx)
{
    (void)ctx;
    return true;
}

static const midi_transport_ops_t g_clock_tx_ops = {
    .send_packet     = clock_tx_send_packet,
    .read_bytes      = NULL,
    .bytes_available = NULL,
    .is_connected    = clock_tx_is_connected,
    .transport_id    = MIDI_TRANSPORT_ID_NONE,
};

static const midi_transport_t g_clock_transport = {
    .ops = &g_clock_tx_ops,
    .ctx = NULL,
};

__attribute__((constructor))
static void register_clock_transport(void)
{
    g_clock_bit = MIDI_transport_register(&g_clock_transport);
    if (g_clock_bit) MIDI_route_set_source(g_clock_bit, true);
}

static void clock_send(uint8_t status)
{
    midi_tmask_t bit = g_clock_bit;
    if (!bit) return;
    midi_tmask_t dst = MIDI_route_targets(bit, 0x0F, status);
    MIDI_route_dispatch(bit, dst, 0x0F, status, 0, 0);
}

static float clock_current_bpm(void)
{
    float follow = g_clock_follow_bpm;
    return follow > 0.0f ? follow : midi_clock_gen_get_bpm();
}

static uint32_t clock_period_us(float bpm)
{
    if (bpm < 20.0f) bpm = 20.0f;
    if (bpm > 300.0f) bpm = 300.0f;
    return (uint32_t)(60000000.0f / (bpm * 24.0f));
}

/* A new tempo takes effect from the next tick on: the tick already due
 * keeps its time, so a following clock does not stretch one period every
 * time the follow BPM changes. */
static void clock_retime(void)
{
    g_clock_period_us = clock_period_us(clock_current_bpm());
}

static void clock_poll(uint64_t now)
{
    if (!g_clock_initialized || now < g_clock_next_us) return;

    int sent = 0;
    while (now >= g_clock_next_us && sent < CLOCK_MAX_CATCH_UP) {
        g_clock_count++;
        g_clock_next_us += g_clock_period_us;
        if (MIDI_route_from(g_clock_bit)) clock_send(MIDI_STATUS_TIMING_CLOCK);
        midi_clock_callback_t cb = g_clock_user_cb;
        if (cb) cb();
        sent++;
    }
    if (now >= g_clock_next_us) {
        g_clock_next_us = now + g_clock_period_us;
    }
}

int MIDI_Clock_init(void)
{
    if (g_clock_initialized) return 0;
    MIDI_port_lock();
    g_clock_period_us = clock_period_us(clock_current_bpm());
    g_clock_next_us = now_us() + g_clock_period_us;
    g_clock_initialized = true;
    MIDI_port_unlock();
    return 0;
}

void MIDI_Clock_deinit(void)
{
    MIDI_port_lock();
    g_clock_initialized = false;
    g_clock_running = false;
    MIDI_port_unlock();
}

midi_tmask_t MIDI_Clock_bit(void)
{
    return g_clock_bit;
}

void MIDI_Clock_set_bpm(float bpm)
{
    MIDI_port_lock();
    midi_clock_gen_set_bpm(bpm);
    clock_retime();
    MIDI_port_unlock();
}

float MIDI_Clock_get_bpm(void)
{
    return midi_clock_gen_get_bpm();
}

void MIDI_Clock_set_follow_bpm(float bpm)
{
    MIDI_port_lock();
    g_clock_follow_bpm = bpm > 0.0f ? bpm : 0.0f;
    clock_retime();
    MIDI_port_unlock();
}

float MIDI_Clock_current_bpm(void)
{
    return clock_current_bpm();
}

void MIDI_Clock_start(void)
{
    if (MIDI_Clock_init() != 0) return;
    MIDI_port_lock();
    g_clock_running = true;
    clock_send(MIDI_STATUS_START);
    /* The first clock after Start marks the downbeat: start the period
     * afresh */
    g_clock_next_us = now_us() + g_clock_period_us;
    MIDI_port_unlock();
}

void MIDI_Clock_continue(void)
{
    if (MIDI_Clock_init() != 0) return;
    MIDI_port_lock();
    g_clock_running = true;
    clock_send(MIDI_STATUS_CONTINUE);
    MIDI_port_unlock();
}

void MIDI_Clock_stop(void)
{
    MIDI_port_lock();
    g_clock_running = false;
    clock_send(MIDI_STATUS_STOP);
    MIDI_port_unlock();
}

void MIDI_Clock_reset(void)
{
    g_clock_running = false;
}

bool MIDI_Clock_is_running(void)
{
    return g_clock_running;
}

uint32_t MIDI_Clock_count(void)
{
    return g_clock_count;
}

uint32_t MIDI_Clock_us_to_next(void)
{
    if (!g_clock_initialized) return 0;
    MIDI_port_lock();
    uint64_t next = g_clock_next_us;
    MIDI_port_unlock();
    uint64_t now = now_us();
    return now >= next ? 0 : (uint32_t)(next - now);
}

void MIDI_Clock_set_callback(midi_clock_callback_t callback)
{
    g_clock_user_cb = callback;
}

/* ========================================
 * MIDI input
 *
 * Reads the transports registered as input sources while they are
 * connected and a route, filter or watch starts from them, and forwards
 * what they send along the routes (see ports/esp32/midi.c, whose
 * MIDI_INPUT_POLLED mode this follows: "the task" is a flag that
 * MIDI_task() looks at).
 * ======================================== */

static bool g_input_running = false;
static bool g_input_was_started = false;

static midi_parser_t *g_parsers[MIDI_TRANSPORT_REGISTRY_SIZE];
static midi_packet_parser_t *g_packetizers[MIDI_TRANSPORT_REGISTRY_SIZE];

static int input_bit_index(midi_tmask_t bit)
{
    if (bit == 0 || (bit & (bit - 1)) != 0) return -1;
    int i = 0;
    while ((bit >>= 1) != 0) i++;
    return i < MIDI_TRANSPORT_REGISTRY_SIZE ? i : -1;
}

static midi_parser_t *parser_for(midi_tmask_t bit)
{
    int i = input_bit_index(bit);
    return i < 0 ? NULL : g_parsers[i];
}

static void reset_parsers(void)
{
    for (int i = 0; i < MIDI_TRANSPORT_REGISTRY_SIZE; i++) {
        if (g_parsers[i]) midi_parser_reset(g_parsers[i]);
        if (g_packetizers[i]) midi_packet_parser_reset(g_packetizers[i]);
    }
}

/* Realtime packets to a source's clock parser (the external BPM) */
static void track_clock(midi_parser_t *clock, uint8_t cin, uint8_t b1)
{
    if (clock == NULL || cin != 0xF) return;
    midi_event_t event;
    midi_parser_feed_usb(clock, cin, b1, 0, 0, now_us(), &event);
}

void MIDI_Input_kick(void)
{
    /* MIDI_task() makes a pass every time it runs */
}

static midi_tmask_t sources_wanted(void)
{
    midi_tmask_t want = 0;
    midi_tmask_t sources = MIDI_transport_with_flags(MIDI_TRANSPORT_F_PACKET_SOURCE)
                         | MIDI_transport_with_flags(MIDI_TRANSPORT_F_BYTE_SOURCE);
    for (midi_tmask_t bit = 1; sources && bit; bit <<= 1) {
        if (!(sources & bit)) continue;
        const midi_transport_t *t = MIDI_transport_get(bit);
        if (t && t->ops && t->ops->is_connected && t->ops->read_bytes && t->ops->bytes_available
            && t->ops->is_connected(t->ctx) && MIDI_route_from(bit)) {
            want |= bit;
        }
    }
    return want;
}

static void read_packet_source(midi_tmask_t bit, const midi_transport_t *t,
                               uint8_t *buffer, size_t buffer_size)
{
    midi_parser_t *clock = parser_for(bit);
    while (t->ops->bytes_available(t->ctx) >= 4) {
        int read_len = t->ops->read_bytes(t->ctx, buffer, buffer_size);
        if (read_len <= 0) break;
        for (int i = 0; i + 3 < read_len; i += 4) {
            uint8_t cin = buffer[i] & 0x0F;
            MIDI_route_packet(bit, cin, buffer[i + 1], buffer[i + 2], buffer[i + 3]);
            track_clock(clock, cin, buffer[i + 1]);
        }
    }
}

static void read_byte_source(midi_tmask_t bit, const midi_transport_t *t,
                             uint8_t *buffer, size_t buffer_size)
{
    int i = input_bit_index(bit);
    midi_packet_parser_t *pk = i < 0 ? NULL : g_packetizers[i];
    if (pk == NULL || t->ops->bytes_available(t->ctx) <= 0) return;
    midi_parser_t *clock = parser_for(bit);
    int read_len = t->ops->read_bytes(t->ctx, buffer, buffer_size);
    for (int n = 0; n < read_len; n++) {
        uint8_t pkts[2][4];
        int k = midi_packet_parse_byte(pk, buffer[n], pkts);
        for (int j = 0; j < k; j++) {
            MIDI_route_packet(bit, pkts[j][0], pkts[j][1], pkts[j][2], pkts[j][3]);
            track_clock(clock, pkts[j][0], pkts[j][1]);
        }
    }
}

/* One pass over the input sources. False when there is nothing left to
 * read (the input stops until it is started again). */
static bool midi_input_pass(void)
{
    static uint8_t buffer[128];
    if (midi_stop_requested()) return false;
    midi_tmask_t sources = sources_wanted();
    if (!sources) return false;
    for (midi_tmask_t bit = 1; sources && bit; bit <<= 1) {
        if (!(sources & bit)) continue;
        const midi_transport_t *t = MIDI_transport_get(bit);
        if (!t) continue;
        if (MIDI_transport_flags(bit) & MIDI_TRANSPORT_F_BYTE_SOURCE) {
            read_byte_source(bit, t, buffer, sizeof(buffer));
        } else {
            read_packet_source(bit, t, buffer, sizeof(buffer));
        }
    }
    return true;
}

static void input_poll(void)
{
    if (!g_input_running) return;
    if (!midi_input_pass()) {
        g_input_running = false;
        reset_parsers();
    }
}

int MIDI_Input_init(void)
{
    return 0;
}

void MIDI_Input_deinit(void)
{
    MIDI_Input_stop();
}

int MIDI_Input_start(void)
{
    MIDI_port_lock();
    int ret = 0;
    if (!g_input_running) {
        if (sources_wanted()) {
            reset_parsers();
            g_input_running = true;
            g_input_was_started = true;
        } else {
            ret = -1;
        }
    }
    MIDI_port_unlock();
    return ret;
}

bool MIDI_Input_was_started(void)
{
    return g_input_was_started;
}

int MIDI_Input_start_routing(void)
{
    /* Wanted even if no source is connected yet: it starts once one
     * reports CONNECTED (transport_listener) */
    g_input_was_started = true;
    return MIDI_Input_start();
}

int MIDI_route_start_source(midi_tmask_t src_bit)
{
    uint8_t flags = MIDI_transport_flags(src_bit);
    if (!(flags & (MIDI_TRANSPORT_F_PACKET_SOURCE | MIDI_TRANSPORT_F_BYTE_SOURCE))) return 0;
    const midi_transport_t *t = MIDI_transport_get(src_bit);
    if (t && t->ops && t->ops->start_input) t->ops->start_input(t->ctx);
    return MIDI_Input_start_routing();
}

void MIDI_Input_stop(void)
{
    MIDI_port_lock();
    /* Routes still need it */
    if (g_input_running && !MIDI_route_active()) {
        g_input_running = false;
        reset_parsers();
    }
    MIDI_port_unlock();
}

bool MIDI_Input_is_running(void)
{
    return g_input_running;
}

float MIDI_Input_get_external_bpm_from(midi_tmask_t src_bit)
{
    return midi_parser_get_external_bpm(parser_for(src_bit));  /* NULL-safe */
}

void MIDI_Input_reset_external_clock_from(midi_tmask_t src_bit)
{
    midi_parser_t *p = parser_for(src_bit);
    MIDI_port_lock();
    if (p) midi_parser_reset_external_clock(p);
    MIDI_port_unlock();
}

/* What the transports report (picoruby-midi_transport's events); see
 * ports/esp32/midi.c */
static void transport_listener(midi_tmask_t bit, midi_transport_event_t ev, void *arg)
{
    (void)arg;
    int i = input_bit_index(bit);
    if (i < 0) return;
    switch (ev) {
    case MIDI_TRANSPORT_EV_REGISTERED: {
        uint8_t flags = MIDI_transport_flags(bit);
        if (flags & (MIDI_TRANSPORT_F_PACKET_SOURCE | MIDI_TRANSPORT_F_BYTE_SOURCE)) {
            MIDI_route_set_source(bit, true);
        }
        if ((flags & (MIDI_TRANSPORT_F_BYTE_SOURCE | MIDI_TRANSPORT_F_TRACK_CLOCK)) && g_parsers[i] == NULL) {
            g_parsers[i] = midi_parser_new((flags & MIDI_TRANSPORT_F_BYTE_SOURCE) ? MIDI_SOURCE_SAM2695
                                                                                   : MIDI_SOURCE_USB);
        }
        if ((flags & MIDI_TRANSPORT_F_BYTE_SOURCE) && g_packetizers[i] == NULL) {
            midi_packet_parser_t *pk = (midi_packet_parser_t *)port_calloc(1, sizeof(*pk));
            if (pk) midi_packet_parser_reset(pk);
            g_packetizers[i] = pk;
        }
        break;
    }
    case MIDI_TRANSPORT_EV_UNREGISTERED:
        MIDI_route_set_source(bit, false);
        break;
    case MIDI_TRANSPORT_EV_CONNECTED:
        if (MIDI_Input_was_started() && !MIDI_Input_is_running()) MIDI_Input_start();
        break;
    default:
        break;
    }
}

__attribute__((constructor))
static void listen_to_transports(void)
{
    MIDI_transport_set_listener(transport_listener, NULL);
}

/* ========================================
 * Filter queue (MIDI.filter / MIDI.on)
 *
 * A ring of midi_filter_event_t, filled by MIDI_task() and drained by the
 * VM on the same core. MIDI_Filter_wait() cannot block: the VM's tasks
 * (and with them the USB stack) would stop while it waited. The Ruby side
 * sleeps in the VM instead (MIDI_Filter_can_wait() is false).
 * ======================================== */

#ifndef MIDI_FILTER_QUEUE_SIZE
#define MIDI_FILTER_QUEUE_SIZE 32   /* Power of two */
#endif
#define FILTER_QUEUE_MASK (MIDI_FILTER_QUEUE_SIZE - 1)

static midi_filter_event_t *g_filter_queue = NULL;
static uint32_t g_filter_head;
static uint32_t g_filter_tail;

/* Pushed from task context (the input pass) and, for a filter on a route
 * from the clock, from MIDI_tick(): the lock keeps the two apart */
static bool filter_sink(const midi_filter_event_t *ev)
{
    MIDI_port_lock();
    bool ok = g_filter_head - g_filter_tail < MIDI_FILTER_QUEUE_SIZE;
    if (ok) {
        g_filter_queue[g_filter_head & FILTER_QUEUE_MASK] = *ev;
        g_filter_head++;
    }
    MIDI_port_unlock();
    return ok;
}

int MIDI_Filter_init(void)
{
    if (g_filter_queue != NULL) return 0;
    g_filter_queue = (midi_filter_event_t *)port_calloc(MIDI_FILTER_QUEUE_SIZE,
                                                        sizeof(midi_filter_event_t));
    if (g_filter_queue == NULL) return -1;
    g_filter_head = 0;
    g_filter_tail = 0;
    MIDI_route_set_filter_sink(filter_sink);
    return 0;
}

bool MIDI_Filter_pop(uint32_t *dst, midi_tmask_t *src, uint8_t *cin,
                     uint8_t *b1, uint8_t *b2, uint8_t *b3,
                     uint8_t **sysex, uint16_t *sysex_len)
{
    if (g_filter_queue == NULL) return false;
    MIDI_port_lock();
    bool got = g_filter_head != g_filter_tail;
    midi_filter_event_t ev;
    if (got) {
        ev = g_filter_queue[g_filter_tail & FILTER_QUEUE_MASK];
        g_filter_tail++;
    }
    MIDI_port_unlock();
    if (!got) return false;
    *dst = ev.dst; *src = ev.src; *cin = ev.cin;
    *b1 = ev.b1; *b2 = ev.b2; *b3 = ev.b3;
    if (sysex) {
        *sysex = ev.sysex;
        *sysex_len = ev.sysex_len;
    } else {
        MIDI_route_sysex_free(ev.sysex);
    }
    return true;
}

bool MIDI_Filter_can_wait(void)
{
    return false;
}

bool MIDI_Filter_wait(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return g_filter_queue != NULL && g_filter_head != g_filter_tail;
}

void MIDI_Filter_flush(void)
{
    if (g_filter_queue == NULL) return;
    midi_filter_event_t ev;
    while (MIDI_Filter_pop(&ev.dst, &ev.src, &ev.cin, &ev.b1, &ev.b2, &ev.b3, NULL, NULL)) {
    }
}

/* ========================================
 * Note scheduler
 *
 * The OS-free core in src/midi_scheduler.c, ticked from MIDI_task()
 * ======================================== */

static bool g_scheduler_running = false;

static void scheduler_send_packet(midi_tmask_t transport_mask, uint8_t cin,
                                  uint8_t status, uint8_t data1, uint8_t data2)
{
    MIDI_transport_send(transport_mask, 0, cin, status, data1, data2);
}

int MIDI_Note_scheduler_init(void)
{
    if (g_scheduler_running) return 0;
    MIDI_port_lock();
    midi_scheduler_core_init();
    midi_scheduler_set_send_callback(scheduler_send_packet);
    g_scheduler_running = true;
    MIDI_port_unlock();
    return 0;
}

void MIDI_Note_scheduler_deinit(void)
{
    MIDI_port_lock();
    g_scheduler_running = false;
    midi_scheduler_core_deinit();
    MIDI_port_unlock();
}

int MIDI_Note_trigger(midi_tmask_t transport_mask, uint8_t channel, uint8_t note,
                      uint8_t velocity, uint32_t duration_ms)
{
    if (!g_scheduler_running && MIDI_Note_scheduler_init() != 0) return -1;
    MIDI_port_lock();
    int ret = midi_scheduler_trigger(transport_mask, channel, note, velocity,
                                     duration_ms, now_us());
    MIDI_port_unlock();
    return ret;
}

void MIDI_Note_scheduler_clear(void)
{
    MIDI_port_lock();
    midi_scheduler_clear();
    MIDI_port_unlock();
}

/* ========================================
 * MIDI_task (midi_rp2350.h)
 * ======================================== */

void MIDI_tick(void)
{
    static volatile bool in_tick = false;
    if (in_tick) return;
    in_tick = true;
    g_ticked_elsewhere = true;

    uint64_t now = now_us();
    clock_poll(now);
    if (g_scheduler_running) midi_scheduler_tick(now);
    input_poll();

    in_tick = false;
}

void MIDI_task(void)
{
    /* A transport's send may call back into the USB stack's pump; one
     * pass at a time */
    static bool in_task = false;
    if (in_task) return;
    in_task = true;

    if (!g_ticked_elsewhere) {
        uint64_t now = now_us();
        clock_poll(now);
        if (g_scheduler_running) midi_scheduler_tick(now);
        input_poll();
    }

    in_task = false;
}
