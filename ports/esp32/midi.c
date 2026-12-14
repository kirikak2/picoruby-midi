/*
 * PicoRuby MIDI - ESP32 High-Precision Clock Timer
 *
 * Uses esp_timer for accurate MIDI clock generation
 */

#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "../../include/midi.h"
#include "../../include/midi_parser.h"
#include "../../include/midi_scheduler.h"
#include "../../include/midi_clock_gen.h"
#include "midi_transport.h"   /* picoruby-midi_transport */
#include "../../include/midi_route.h"

/* System realtime status bytes the clock sends */
#define MIDI_STATUS_TIMING_CLOCK 0xF8
#define MIDI_STATUS_START        0xFA
#define MIDI_STATUS_CONTINUE     0xFB
#define MIDI_STATUS_STOP         0xFC

/* Application-supplied cooperative-stop check. Defaults to NULL, meaning
 * "never stop on app request". The host application registers it via
 * MIDI_set_stop_check() at init time. */
static midi_stop_check_fn g_stop_check_fn = NULL;

void MIDI_set_stop_check(midi_stop_check_fn fn)
{
    g_stop_check_fn = fn;
}

static inline bool midi_stop_requested(void)
{
    return g_stop_check_fn ? g_stop_check_fn() : false;
}

static const char *TAG = "MIDI_CLOCK";

/* ========================================
 * The MIDI clock (one per process)
 *
 * A send-only transport of its own, and a route source that pushes its
 * output: MIDI.route(MIDI::Clock, dev) sends its clock to dev. An esp_timer
 * fires 24 times per quarter note from MIDI_Clock_init() on, and each tick
 * sends Timing Clock (F8) along the routes from the clock -- only while
 * there is one -- through MIDI_route_dispatch(), so filters and listeners on
 * it work too. Start / Continue / Stop go the same way; they do not stop the
 * F8s (receivers follow the tempo while stopped). The ticks are counted for
 * loops that run in step with the clock (MIDI.bpm_loop with output:).
 *
 * The tempo is the BPM set with MIDI_Clock_set_bpm(), or the one given to
 * MIDI_Clock_set_follow_bpm() while that is non-zero (an application
 * following an external clock).
 * ======================================== */

static esp_timer_handle_t g_clock_timer = NULL;
static midi_tmask_t g_clock_bit;
static float g_clock_follow_bpm;              /* 0: not following */
static uint64_t g_clock_period_us;            /* Period the timer runs at */
static volatile uint32_t g_clock_next_period_us; /* Period from the next tick on (0: none) */
static volatile bool g_clock_running;         /* Between Start and Stop */
static volatile uint32_t g_clock_count;       /* Ticks since init */
static volatile uint32_t g_clock_last_tick_us; /* Low 32 bits of the last tick's time */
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

/* Const: in .rodata, off the internal-DRAM .bss (see CLAUDE.md). */
static const midi_transport_t g_clock_transport = {
    .ops = &g_clock_tx_ops,
    .ctx = NULL,
};

/* After the built-ins (constructor priority is not needed: the registry is
 * plain static data), so the clock takes the first dynamic bit. */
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

/* esp_timer task */
static void clock_timer_callback(void *arg)
{
    (void)arg;
    g_clock_last_tick_us = (uint32_t)esp_timer_get_time();
    g_clock_count++;
    /* A new tempo starts here, a whole period after this tick */
    uint32_t next = __atomic_exchange_n(&g_clock_next_period_us, 0, __ATOMIC_RELAXED);
    if (next) {
        g_clock_period_us = next;
        esp_timer_restart(g_clock_timer, next);
    }
    if (MIDI_route_from(g_clock_bit)) clock_send(MIDI_STATUS_TIMING_CLOCK);
    midi_clock_callback_t cb = g_clock_user_cb;
    if (cb) cb();
}

static float clock_current_bpm(void)
{
    float follow = g_clock_follow_bpm;
    return follow > 0.0f ? follow : midi_clock_gen_get_bpm();
}

static uint64_t clock_period_us(float bpm)
{
    if (bpm < 20.0f) bpm = 20.0f;
    if (bpm > 300.0f) bpm = 300.0f;
    return (uint64_t)(60000000.0f / (bpm * 24.0f));
}

/* Run the timer at the current tempo's period, from the next tick on.
 * Restarting the timer here would start the period afresh from now and
 * drop the time since the last tick: in Sync mode the follow BPM changes
 * several times a second, and each change stretched one clock by up to a
 * whole period (a receiver saw the tempo drag and wobble). */
static void clock_retime(void)
{
    if (g_clock_timer == NULL) return;
    uint32_t period = (uint32_t)clock_period_us(clock_current_bpm());
    __atomic_store_n(&g_clock_next_period_us,
                     period == g_clock_period_us ? 0 : period, __ATOMIC_RELAXED);
}

int MIDI_Clock_init(void)
{
    if (g_clock_timer != NULL) {
        return 0;  /* Already initialized */
    }

    esp_timer_create_args_t timer_args = {
        .callback = clock_timer_callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "midi_clock",
        .skip_unhandled_events = true
    };

    esp_err_t ret = esp_timer_create(&timer_args, &g_clock_timer);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to create timer: %d", ret);
        g_clock_timer = NULL;
        return -1;
    }
    g_clock_period_us = clock_period_us(clock_current_bpm());
    g_clock_next_period_us = 0;
    g_clock_last_tick_us = (uint32_t)esp_timer_get_time();
    esp_timer_start_periodic(g_clock_timer, g_clock_period_us);

    ESP_LOGI(TAG, "Clock initialized, BPM=%.1f, period=%llu us",
             clock_current_bpm(), g_clock_period_us);

    return 0;
}

void MIDI_Clock_deinit(void)
{
    if (g_clock_timer != NULL) {
        esp_timer_stop(g_clock_timer);
        esp_timer_delete(g_clock_timer);
        g_clock_timer = NULL;
    }
    g_clock_period_us = 0;
    g_clock_next_period_us = 0;
    g_clock_running = false;
}

midi_tmask_t MIDI_Clock_bit(void)
{
    return g_clock_bit;
}

void MIDI_Clock_set_bpm(float bpm)
{
    midi_clock_gen_set_bpm(bpm);
    clock_retime();
}

float MIDI_Clock_get_bpm(void)
{
    return midi_clock_gen_get_bpm();
}

void MIDI_Clock_set_follow_bpm(float bpm)
{
    g_clock_follow_bpm = bpm > 0.0f ? bpm : 0.0f;
    clock_retime();
}

float MIDI_Clock_current_bpm(void)
{
    return clock_current_bpm();
}

void MIDI_Clock_start(void)
{
    if (MIDI_Clock_init() != 0) return;
    g_clock_running = true;
    clock_send(MIDI_STATUS_START);
    /* The first clock after Start marks the downbeat: start the period afresh
     * (at the new tempo, if one is waiting for the next tick) */
    uint32_t next = __atomic_exchange_n(&g_clock_next_period_us, 0, __ATOMIC_RELAXED);
    if (next) g_clock_period_us = next;
    esp_timer_restart(g_clock_timer, g_clock_period_us);
    g_clock_last_tick_us = (uint32_t)esp_timer_get_time();
}

void MIDI_Clock_continue(void)
{
    if (MIDI_Clock_init() != 0) return;
    g_clock_running = true;
    clock_send(MIDI_STATUS_CONTINUE);
}

void MIDI_Clock_stop(void)
{
    g_clock_running = false;
    clock_send(MIDI_STATUS_STOP);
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
    if (g_clock_timer == NULL) return 0;
    uint32_t elapsed = (uint32_t)esp_timer_get_time() - g_clock_last_tick_us;
    uint32_t period = (uint32_t)g_clock_period_us;
    return elapsed >= period ? 0 : period - elapsed;
}

void MIDI_Clock_set_callback(midi_clock_callback_t callback)
{
    g_clock_user_cb = callback;
}

/* ========================================
 * MIDI Input Background Task Implementation
 * ======================================== */

static const char *INPUT_TAG = "MIDI_INPUT";

/* The input task reads the transports registered as input sources
 * (MIDI_TRANSPORT_F_PACKET_SOURCE: 4-byte USB-MIDI packets;
 * MIDI_TRANSPORT_F_BYTE_SOURCE: a MIDI byte stream, parsed back into packets
 * here) while they are connected and a route, filter or watch starts from
 * them, and forwards what they send along the routes. No transport is known
 * by name: they register themselves (picoruby-midi_transport) and report
 * what happens to them there (transport_listener below). Ruby hears them
 * through the filters (MIDI.on); MIDI::Input is a layer over that. */

/* Above the PicoRuby VM task (3) on the same core, so routed MIDI is not
 * held up while a script computes. The task sleeps at least one tick every
 * pass (see MIDI_INPUT_POLL_MS), so this costs the VM next to nothing. */
#ifndef MIDI_INPUT_TASK_PRIORITY
#define MIDI_INPUT_TASK_PRIORITY 4
#endif

/* Pause between passes over the input sources. Rounded up to one tick (10 ms
 * at the usual 100 Hz), which is then also the worst-case extra latency of a
 * routed message. */
#ifndef MIDI_INPUT_POLL_MS
#define MIDI_INPUT_POLL_MS 5
#endif

/* Task handle */
static TaskHandle_t g_input_task = NULL;
/* MIDI_Input_kick: wakes the task's wait between passes. A semaphore, not a
 * task notification, so that it outlives the task (which ends and starts
 * again with the sources). */
static SemaphoreHandle_t g_input_wake = NULL;
static volatile bool g_input_running = false;
static volatile bool g_input_was_started = false;  /* Wanted (for the restart on a connect) */

/* A parser per transport bit, for a byte source (its stream back into
 * packets) and for one whose clock is tracked (external BPM). Allocated when
 * the transport registers; the parser layer is OS-free (src/midi_parser.c). */
static midi_parser_t *volatile g_parsers[MIDI_TRANSPORT_REGISTRY_SIZE];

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
    }
}

void MIDI_Input_kick(void)
{
    SemaphoreHandle_t w = g_input_wake;
    if (w && g_input_running) xSemaphoreGive(w);
}

/* A parsed event back as a USB-MIDI packet, for routing what arrived as a
 * byte stream. Returns false for what is not forwarded (SysEx). */
static bool event_to_packet(const midi_event_t *e, uint8_t *cin,
                            uint8_t *b1, uint8_t *b2, uint8_t *b3)
{
    uint8_t ch = e->channel & 0x0F;
    *b2 = 0;
    *b3 = 0;
    switch (e->type) {
    case MIDI_EVENT_NOTE_ON:         *cin = 0x9; *b1 = 0x90 | ch; *b2 = e->data1; *b3 = e->data2; return true;
    case MIDI_EVENT_NOTE_OFF:        *cin = 0x8; *b1 = 0x80 | ch; *b2 = e->data1; *b3 = e->data2; return true;
    case MIDI_EVENT_POLY_AFTERTOUCH: *cin = 0xA; *b1 = 0xA0 | ch; *b2 = e->data1; *b3 = e->data2; return true;
    case MIDI_EVENT_CONTROL_CHANGE:  *cin = 0xB; *b1 = 0xB0 | ch; *b2 = e->data1; *b3 = e->data2; return true;
    case MIDI_EVENT_PROGRAM_CHANGE:  *cin = 0xC; *b1 = 0xC0 | ch; *b2 = e->data1; return true;
    case MIDI_EVENT_CHANNEL_PRESSURE:*cin = 0xD; *b1 = 0xD0 | ch; *b2 = e->data1; return true;
    case MIDI_EVENT_PITCH_BEND: {
        int v = e->value + 8192;
        if (v < 0) v = 0;
        if (v > 16383) v = 16383;
        *cin = 0xE; *b1 = 0xE0 | ch; *b2 = v & 0x7F; *b3 = (v >> 7) & 0x7F;
        return true;
    }
    case MIDI_EVENT_CLOCK:          *cin = 0xF; *b1 = 0xF8; return true;
    case MIDI_EVENT_START:          *cin = 0xF; *b1 = 0xFA; return true;
    case MIDI_EVENT_CONTINUE:       *cin = 0xF; *b1 = 0xFB; return true;
    case MIDI_EVENT_STOP:           *cin = 0xF; *b1 = 0xFC; return true;
    case MIDI_EVENT_ACTIVE_SENSING: *cin = 0xF; *b1 = 0xFE; return true;
    case MIDI_EVENT_SYSTEM_RESET:   *cin = 0xF; *b1 = 0xFF; return true;
    default:                        return false;
    }
}

/* The sources to read now: registered as input sources, connected, and
 * something (a route, filter or watch) starts from them. Otherwise what they
 * receive stays in their own buffer (for read_available, getevent ...). */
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

/* A packet source: forward every packet as it arrived (SysEx included),
 * and feed the clock parser if its clock is tracked */
static void read_packet_source(midi_tmask_t bit, const midi_transport_t *t,
                               uint8_t *buffer, size_t buffer_size)
{
    midi_parser_t *clock = parser_for(bit);
    midi_event_t event;
    while (t->ops->bytes_available(t->ctx) >= 4) {
        int read_len = t->ops->read_bytes(t->ctx, buffer, buffer_size);
        if (read_len <= 0) break;
        for (int i = 0; i + 3 < read_len; i += 4) {
            MIDI_route_packet(bit, buffer[i] & 0x0F, buffer[i + 1], buffer[i + 2], buffer[i + 3]);
            if (clock && midi_parser_feed_usb(clock, buffer[i] & 0x0F,
                                              buffer[i + 1], buffer[i + 2], buffer[i + 3],
                                              (uint64_t)esp_timer_get_time(), &event)
                && event.sysex_data) {
                free(event.sysex_data);   /* parsed for the clock only */
            }
        }
    }
}

/* A byte source: parse the stream (which tracks its clock too) and forward
 * each message as a packet. SysEx is not forwarded. */
static void read_byte_source(midi_tmask_t bit, const midi_transport_t *t,
                             uint8_t *buffer, size_t buffer_size)
{
    midi_parser_t *p = parser_for(bit);
    if (p == NULL || t->ops->bytes_available(t->ctx) <= 0) return;
    int read_len = t->ops->read_bytes(t->ctx, buffer, buffer_size);
    midi_event_t event;
    for (int i = 0; i < read_len; i++) {
        if (!midi_parser_feed_raw(p, buffer[i], (uint64_t)esp_timer_get_time(), &event)) continue;
        uint8_t cin, b1, b2, b3;
        if (event_to_packet(&event, &cin, &b1, &b2, &b3)) MIDI_route_packet(bit, cin, b1, b2, b3);
        if (event.sysex_data) free(event.sysex_data);
    }
}

/* One pass of the input task: reads what the sources have and forwards it
 * along the routes. False when the task should end (nothing left to read). */
static bool midi_input_pass(uint8_t *buffer, size_t buffer_size)
{
    if (midi_stop_requested()) {
        ESP_LOGI(INPUT_TAG, "Stop requested, exiting input task");
        return false;
    }
    midi_tmask_t sources = sources_wanted();
    if (!sources) {
        ESP_LOGI(INPUT_TAG, "No input sources available, exiting input task");
        return false;
    }
    for (midi_tmask_t bit = 1; sources && bit; bit <<= 1) {
        if (!(sources & bit)) continue;
        const midi_transport_t *t = MIDI_transport_get(bit);
        if (!t) continue;
        if (MIDI_transport_flags(bit) & MIDI_TRANSPORT_F_BYTE_SOURCE) {
            read_byte_source(bit, t, buffer, buffer_size);
        } else {
            read_packet_source(bit, t, buffer, buffer_size);
        }
    }
    return true;
}

/* What the task does as it ends */
static void midi_input_finish(void)
{
    g_input_running = false;
    reset_parsers();   /* running status, SysEx, BPM tracker */
    ESP_LOGI(INPUT_TAG, "Input task stopped");
}

#if defined(MIDI_INPUT_POLLED)
/* MIDI_INPUT_POLLED (a host without tasks, such as the MIDoRI simulator):
 * no task; the host calls MIDI_Input_poll() from its loop, and each call is
 * one pass of what the task would do. */
static bool g_input_polling = false;

void MIDI_Input_poll(void)
{
    static uint8_t buffer[256];
    if (!g_input_polling) return;
    if (!g_input_running || !midi_input_pass(buffer, sizeof(buffer))) {
        g_input_polling = false;
        midi_input_finish();
    }
}
#else
/* Background task that reads the input sources and forwards along the routes */
static void midi_input_task(void *arg)
{
    /* Large buffer to drain RX buffer completely each iteration */
    uint8_t buffer[256];
    (void)arg;

    ESP_LOGI(INPUT_TAG, "Input task started");

    while (g_input_running) {
        if (!midi_input_pass(buffer, sizeof(buffer))) break;

        /* Yield the CPU until the next pass. At least one tick: with the
         * usual 100 Hz tick, pdMS_TO_TICKS(5) is 0, and vTaskDelay(0) does
         * not block -- the task then spins. That went unnoticed while it ran
         * at priority 1, but above the Ruby VM it starved the VM (no
         * UI.process, no scripts) for as long as a USB device was plugged in. */
        TickType_t wait = pdMS_TO_TICKS(MIDI_INPUT_POLL_MS);
        if (wait == 0) wait = 1;
        if (g_input_wake) xSemaphoreTake(g_input_wake, wait);
        else vTaskDelay(wait);
    }

    midi_input_finish();
    vTaskDelete(NULL);
}
#endif

int MIDI_Input_init(void)
{
    if (g_input_wake == NULL) g_input_wake = xSemaphoreCreateBinary();
    return g_input_wake ? 0 : -1;
}

void MIDI_Input_deinit(void)
{
    MIDI_Input_stop();
}

int MIDI_Input_start(void)
{
    if (MIDI_Input_init() != 0) return -1;
    if (g_input_running) return 0;

    midi_tmask_t sources = sources_wanted();
    if (!sources) {
        ESP_LOGD(INPUT_TAG, "Input task not started: nothing to read yet");
        return -1;
    }
    ESP_LOGI(INPUT_TAG, "Starting input task - sources 0x%04X", (unsigned)sources);
    reset_parsers();

    g_input_running = true;
#if defined(MIDI_INPUT_POLLED)
    g_input_polling = true;
    BaseType_t ret = pdTRUE;
#else
    BaseType_t ret = xTaskCreatePinnedToCore(
        midi_input_task,
        "midi_input",
        4096,
        NULL,
        MIDI_INPUT_TASK_PRIORITY,
        &g_input_task,
        1   /* Core 1, with PicoRuby */
    );
#endif
    if (ret != pdTRUE) {
        ESP_LOGE(INPUT_TAG, "Failed to create input task");
        g_input_running = false;
        return -1;
    }
    g_input_was_started = true;
    return 0;
}

bool MIDI_Input_was_started(void)
{
    return g_input_was_started;
}

int MIDI_Input_start_routing(void)
{
    /* Mark the task as wanted even if no source is connected yet: it starts
     * once one reports CONNECTED (transport_listener). */
    g_input_was_started = true;
    return MIDI_Input_start();
}

int MIDI_route_start_source(midi_tmask_t src_bit)
{
    uint8_t flags = MIDI_transport_flags(src_bit);
    if (!(flags & (MIDI_TRANSPORT_F_PACKET_SOURCE | MIDI_TRANSPORT_F_BYTE_SOURCE))) return 0;
    /* A transport that has to be told to receive (a UART's own task, which
     * keeps its RX buffer from overflowing) */
    const midi_transport_t *t = MIDI_transport_get(src_bit);
    if (t && t->ops && t->ops->start_input) t->ops->start_input(t->ctx);
    return MIDI_Input_start_routing();
}

void MIDI_Input_stop(void)
{
    if (!g_input_running) return;
    /* Routes still need the task */
    if (MIDI_route_active()) return;

    g_input_running = false;
    /* Wait for task to finish */
    vTaskDelay(pdMS_TO_TICKS(50));
    g_input_task = NULL;
    reset_parsers();
    ESP_LOGI(INPUT_TAG, "Input task stopped");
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
    if (p) midi_parser_reset_external_clock(p);
}

/*
 * What the transports report (picoruby-midi_transport's events). A transport
 * gem registers itself and reports there without knowing picoruby-midi; this
 * is where the input task hears of it:
 *   REGISTERED    an input source (PACKET_SOURCE / BYTE_SOURCE) becomes a
 *                 route source; a byte source or one whose clock is tracked
 *                 (TRACK_CLOCK) gets its parser
 *   UNREGISTERED  no longer a route source
 *   CONNECTED     start the input task again if it was wanted (routes made
 *                 before the device came, or a replug)
 *   DATA_READY    wake the input task now
 * A disconnect needs nothing: the task ends by itself when nothing is left
 * to read.
 */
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
        break;
    }
    case MIDI_TRANSPORT_EV_UNREGISTERED:
        /* The parser stays: the input task may be using it */
        MIDI_route_set_source(bit, false);
        break;
    case MIDI_TRANSPORT_EV_CONNECTED:
        if (MIDI_Input_was_started() && !MIDI_Input_is_running()) MIDI_Input_start();
        break;
    case MIDI_TRANSPORT_EV_DATA_READY:
        MIDI_Input_kick();
        break;
    default:
        break;
    }
}

/* Before app_main; replays what registered earlier */
__attribute__((constructor))
static void listen_to_transports(void)
{
    MIDI_transport_set_listener(transport_listener, NULL);
}

/* ========================================
 * Filter queue (MIDI.filter / MIDI.on)
 * ======================================== */

/* Each entry is 12 bytes. Deep enough for a chord or a burst of CCs while the
 * script is between MIDI.sleep_ms / UI.process calls. */
#ifndef MIDI_FILTER_QUEUE_SIZE
#define MIDI_FILTER_QUEUE_SIZE 64
#endif

static QueueHandle_t g_filter_queue = NULL;

/* Runs on whatever task forwards the packet (input task, UI task): never
 * blocks. */
static bool filter_sink(const midi_filter_event_t *ev)
{
    return xQueueSend(g_filter_queue, ev, 0) == pdTRUE;
}

int MIDI_Filter_init(void)
{
    if (g_filter_queue != NULL) return 0;
    g_filter_queue = xQueueCreate(MIDI_FILTER_QUEUE_SIZE, sizeof(midi_filter_event_t));
    if (g_filter_queue == NULL) {
        ESP_LOGE(INPUT_TAG, "Failed to create filter queue");
        return -1;
    }
    MIDI_route_set_filter_sink(filter_sink);
    return 0;
}

bool MIDI_Filter_pop(uint32_t *dst, midi_tmask_t *src, uint8_t *cin,
                     uint8_t *b1, uint8_t *b2, uint8_t *b3)
{
    midi_filter_event_t ev;
    if (g_filter_queue == NULL || xQueueReceive(g_filter_queue, &ev, 0) != pdTRUE) {
        return false;
    }
    *dst = ev.dst; *src = ev.src; *cin = ev.cin;
    *b1 = ev.b1; *b2 = ev.b2; *b3 = ev.b3;
    return true;
}

bool MIDI_Filter_can_wait(void)
{
#if defined(MIDI_INPUT_POLLED)
    return false;
#else
    return true;
#endif
}

bool MIDI_Filter_wait(uint32_t timeout_ms)
{
    midi_filter_event_t ev;
    if (g_filter_queue == NULL) {
        vTaskDelay(pdMS_TO_TICKS(timeout_ms));
        return false;
    }

    TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
    if (ticks == 0 && timeout_ms > 0) ticks = 1;   /* < 1 tick at 100 Hz would not block */
    return xQueuePeek(g_filter_queue, &ev, ticks) == pdTRUE;
}

void MIDI_Filter_flush(void)
{
    if (g_filter_queue != NULL) xQueueReset(g_filter_queue);
}

/* ========================================
 * Note Scheduler Port - drives the OS-free scheduler core in
 * src/midi_scheduler.c via an esp_timer and routes its send callback
 * through the transport registry.
 * ======================================== */

static const char *SCHED_TAG = "NOTE_SCHED";

static esp_timer_handle_t g_note_scheduler_timer = NULL;
static volatile bool g_scheduler_running = false;

/* Timer tick interval (check every 1ms for responsive note-offs) */
#define NOTE_SCHEDULER_TICK_US 1000

/* Send callback registered with the scheduler core: routes a single
 * 3-byte channel-voice message to every registered transport selected
 * by transport_mask.
 */
static void scheduler_send_packet(midi_tmask_t transport_mask, uint8_t cin,
                                  uint8_t status, uint8_t data1, uint8_t data2)
{
    MIDI_transport_send(transport_mask, 0, cin, status, data1, data2);
}

static void note_scheduler_callback(void *arg)
{
    if (!g_scheduler_running) {
        return;
    }
    midi_scheduler_tick((uint64_t)esp_timer_get_time());
}

int MIDI_Note_scheduler_init(void)
{
    if (g_note_scheduler_timer != NULL) {
        return 0;  /* Already initialized */
    }

    midi_scheduler_core_init();
    midi_scheduler_set_send_callback(scheduler_send_packet);

    esp_timer_create_args_t timer_args = {
        .callback = note_scheduler_callback,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "note_scheduler",
        .skip_unhandled_events = true
    };

    esp_err_t ret = esp_timer_create(&timer_args, &g_note_scheduler_timer);
    if (ret != ESP_OK) {
        ESP_LOGE(SCHED_TAG, "Failed to create timer: %d", ret);
        return -1;
    }

    ret = esp_timer_start_periodic(g_note_scheduler_timer, NOTE_SCHEDULER_TICK_US);
    if (ret != ESP_OK) {
        ESP_LOGE(SCHED_TAG, "Failed to start timer: %d", ret);
        esp_timer_delete(g_note_scheduler_timer);
        g_note_scheduler_timer = NULL;
        return -1;
    }

    g_scheduler_running = true;
    ESP_LOGI(SCHED_TAG, "Note scheduler initialized");
    return 0;
}

void MIDI_Note_scheduler_deinit(void)
{
    g_scheduler_running = false;

    if (g_note_scheduler_timer != NULL) {
        esp_timer_stop(g_note_scheduler_timer);
        esp_timer_delete(g_note_scheduler_timer);
        g_note_scheduler_timer = NULL;
    }

    midi_scheduler_core_deinit();
    ESP_LOGI(SCHED_TAG, "Note scheduler deinitialized");
}

int MIDI_Note_trigger(midi_tmask_t transport_mask, uint8_t channel, uint8_t note,
                      uint8_t velocity, uint32_t duration_ms)
{
    /* Auto-initialize scheduler if needed */
    if (g_note_scheduler_timer == NULL) {
        if (MIDI_Note_scheduler_init() != 0) {
            return -1;
        }
    }

    int ret = midi_scheduler_trigger(transport_mask, channel, note, velocity,
                                     duration_ms,
                                     (uint64_t)esp_timer_get_time());
    if (ret != 0) {
        ESP_LOGW(SCHED_TAG,
                 "Scheduler full, note_off for note %d won't be automatic",
                 note);
    }
    return ret;
}

void MIDI_Note_scheduler_clear(void)
{
    midi_scheduler_clear();
    ESP_LOGI(SCHED_TAG, "Scheduler cleared");
}
