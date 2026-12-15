/*
 * PicoRuby MIDI - Routing (MIDI Thru between transports)
 *
 * A route forwards what arrives on one transport straight to others, in C,
 * as the input task reads it -- no Ruby in the path, so a keyboard on the
 * USB host port can play a synth with the latency of the input task rather
 * than that of a script's polling loop.
 *
 * Transports are named by their bit in the transport registry (see
 * midi_transport.h). Packets are USB-MIDI packets (CIN + 3 bytes), and
 * forwarding goes through MIDI_transport_send().
 *
 * Sources are the transports the input task reads (USB host, UART, USB
 * device -- the last only while a route starts from it) plus
 * any transport that declares itself one with MIDI_route_set_source() and
 * pushes its own packets through MIDI_route_targets() -- e.g. an on-screen
 * keyboard, which produces MIDI on the UI task rather than receiving it.
 *
 * OS-free. The table is small and fixed; writers (Ruby, via the bindings)
 * and the reader (the input task) are not locked against each other, so a
 * packet that races a change may go by the old or the new table.
 */

#ifndef MIDI_ROUTE_DEFINED_H_
#define MIDI_ROUTE_DEFINED_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "midi_transport.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MIDI_ROUTE_MAX          32
#define MIDI_ROUTE_ALL_CHANNELS (-1)
/* A route's "channel" that passes only what synchronises: timing clock,
 * start / continue / stop and song position pointer. */
#define MIDI_ROUTE_CLOCK_ONLY   (-2)
/* What MIDI_route_get() gives for a route that passes several of the above
 * (see MIDI_route_get_selection). */
#define MIDI_ROUTE_SEVERAL      (-3)

/*
 * A route's selection: what it passes, as a set. Bits 0..15 are the
 * channels' voice messages, MIDI_ROUTE_SEL_CLOCK the clock (as for
 * MIDI_ROUTE_CLOCK_ONLY), MIDI_ROUTE_SEL_SYSEX SysEx, and MIDI_ROUTE_SEL_ALL
 * everything -- every channel plus all system messages, SysEx included. ALL
 * is on its own; the others combine (channels 1 and 10 plus the clock and
 * SysEx, say).
 */
#define MIDI_ROUTE_SEL_CHANNELS 0xFFFFu
#define MIDI_ROUTE_SEL_CLOCK    (1u << 16)
#define MIDI_ROUTE_SEL_ALL      (1u << 17)
#define MIDI_ROUTE_SEL_SYSEX    (1u << 18)

/* The selection of a channel argument (0..15, MIDI_ROUTE_ALL_CHANNELS or
 * MIDI_ROUTE_CLOCK_ONLY); 0 for anything else. */
uint32_t MIDI_route_selection(int channel);

/* The channel argument a selection stands for, or MIDI_ROUTE_SEVERAL when
 * it holds more than one channel / the clock. */
int MIDI_route_channel(uint32_t sel);

/* Forward everything from transport `src_bit` to the transports in
 * `dst_mask`. channel is 0..15 to pass only that channel's voice messages,
 * MIDI_ROUTE_ALL_CHANNELS to pass every channel plus system messages
 * (clock, start / stop, SysEx), or MIDI_ROUTE_CLOCK_ONLY for the clock alone
 * (SysEx alone, or with channels: MIDI_route_add_selection).
 * A route to the same source and channel as an existing one adds its
 * destinations to it.
 * Returns 0, or -1 when the arguments are invalid (src_bit not a single
 * bit, an empty destination, a destination equal to the source) or the
 * table is full. */
int MIDI_route_add(midi_tmask_t src_bit, midi_tmask_t dst_mask, int channel);

/* MIDI_route_add with a selection (MIDI_ROUTE_SEL_*): one route passing
 * every channel / the clock in it. A route with the same source and
 * selection takes the destinations. Returns 0, or -1 as MIDI_route_add
 * (also for an empty selection, or ALL combined with anything). */
int MIDI_route_add_selection(midi_tmask_t src_bit, midi_tmask_t dst_mask, uint32_t sel);

/* Remove the destinations in `dst_mask` from every route out of `src_bit`
 * (all of them for dst_mask MIDI_TMASK_ALL); routes left without a
 * destination are dropped. Returns how many routes were dropped.
 *
 * A removed destination gets Sustain off (CC 64 = 0) and All Notes Off
 * (CC 123) on every channel a note on went through that route, so the notes
 * it started do not hang (their note offs have no route left to go by).
 * Routes that never passed a note on (a clock-only route) send nothing.
 * Into the virtual port, the same reaches Ruby's listeners as input. */
int MIDI_route_remove(midi_tmask_t src_bit, midi_tmask_t dst_mask);

/* Drop every route and every filter, the script's watches (below) and the
 * virtual port's listen types. Each route's destinations are released as
 * by MIDI_route_remove(). */
void MIDI_route_clear(void);

/* Whether any route, filter or watch is set (the input task keeps running
 * while one is). */
bool MIDI_route_active(void);

/* The transports a packet from `src_bit` would be forwarded to (0 for
 * none). For a source that sends on its own and wants to fold the routes
 * into one MIDI_transport_send() with destinations of its own. */
midi_tmask_t MIDI_route_targets(midi_tmask_t src_bit, uint8_t cin, uint8_t b1);

/* Whether any route, filter or watch starts from `src_bit`. */
bool MIDI_route_from(midi_tmask_t src_bit);

/* Declare (on) or retract (off) `bit` as a route source: a transport the
 * input task reads (the port declares those as they register), or one that
 * forwards its own packets (see MIDI_route_targets / MIDI_route_packet). */
void MIDI_route_set_source(midi_tmask_t bit, bool on);

/* Every transport a route may start from: the declared ones. */
midi_tmask_t MIDI_route_sources(void);

/* Forward one packet received on `src_bit` along the matching routes.
 * cin is the USB-MIDI Code Index Number (low nibble used), b1..b3 the
 * message bytes. Filters apply (see below). */
void MIDI_route_packet(midi_tmask_t src_bit, uint8_t cin,
                       uint8_t b1, uint8_t b2, uint8_t b3);

/*
 * Watches: sources to read with nothing routed from them, for what reading
 * them measures -- the external clock tempo (MIDI.external_bpm). Without a
 * route, filter or watch the input task does not read the USB device or the
 * UART at all. Two owners, so neither undoes the other: the application (the
 * Tempo screen) and the script (sync_from:); MIDI_route_clear() drops the
 * script's only. Callers start reading with MIDI_route_start_source().
 */
#define MIDI_WATCH_APP    0
#define MIDI_WATCH_SCRIPT 1

void         MIDI_route_set_watch(int owner, midi_tmask_t src_mask);
midi_tmask_t MIDI_route_watched(void);

/* Read route `i` (0..MIDI_ROUTE_MAX-1). Returns false for an unused slot.
 * channel is MIDI_route_channel() of its selection. */
bool MIDI_route_get(int i, midi_tmask_t *src_bit, midi_tmask_t *dst_mask, int *channel);
bool MIDI_route_get_selection(int i, midi_tmask_t *src_bit, midi_tmask_t *dst_mask, uint32_t *sel);

/*
 * Filters (MIDI.filter / MIDI.on)
 *
 * A filter diverts what a route would forward from `src_bit` to some of its
 * destinations into a queue that Ruby drains (MIDI._run_filters), so a block
 * can rewrite, multiply or drop each message before Ruby sends it on. Only
 * the packets that match the filter's types and channel are diverted; the
 * rest -- and every destination without a filter -- still go straight out
 * in C.
 *
 * MIDI_ROUTE_DST_RUBY is a destination of its own: a filter to it receives
 * packets from `src_bit` with no route needed (what MIDI.on listens with).
 * It never names a transport, so it costs no registry bit: it is the bit
 * just above them, which is why filter destinations are uint32_t.
 *
 * The queue itself is the port's (a FreeRTOS queue on ESP32): it hands a
 * sink to MIDI_route_set_filter_sink(). Without a sink nothing is diverted.
 *
 * SysEx: a filter's types take it as CIN 4's bit (MIDI_FILTER_TYPE_SYSEX),
 * which stands for every packet of a SysEx (CIN 4..7). Its packets are
 * gathered per source, and the whole message -- F0 to F7, in a heap buffer
 * -- is queued as one event when its last packet arrives. Which destinations
 * take it from the queue is settled at its F0 and holds for the message.
 * One longer than MIDI_ROUTE_SYSEX_MAX, or arriving while
 * MIDI_ROUTE_SYSEX_PENDING others wait in the queue, counts as an overflow:
 * the destinations with overflow BYPASS get it unfiltered (sent on as it
 * arrives), the others and Ruby's listeners do not.
 */
#define MIDI_ROUTE_DST_RUBY       (1u << MIDI_TRANSPORT_REGISTRY_SIZE)
/* Every destination a filter can have */
#define MIDI_ROUTE_DST_ALL        ((uint32_t)MIDI_TMASK_ALL | MIDI_ROUTE_DST_RUBY)
#define MIDI_FILTER_MAX           16

/* A filter type bit (bit n = CIN n): CIN 4's bit is the whole SysEx */
#define MIDI_FILTER_TYPE_SYSEX    (1u << 0x4)

/* Longest SysEx a filter gets (F0 and F7 included) */
#ifndef MIDI_ROUTE_SYSEX_MAX
#define MIDI_ROUTE_SYSEX_MAX      8192
#endif
/* SysEx messages that may wait in the queue at once */
#ifndef MIDI_ROUTE_SYSEX_PENDING
#define MIDI_ROUTE_SYSEX_PENDING  4
#endif

/* What happens to a packet the queue has no room for */
#define MIDI_FILTER_OVERFLOW_BYPASS 0   /* sent on unfiltered */
#define MIDI_FILTER_OVERFLOW_DROP   1   /* dropped */

/* One diverted packet: from `src`, for the destinations in `dst` (transport
 * bits, MIDI_ROUTE_DST_RUBY and / or MIDI_ROUTE_DST_VIRTUAL). A SysEx is
 * one event with `sysex` set: the whole message (F0..F7, sysex_len bytes),
 * cin 0x4 and b1..b3 unused. */
typedef struct {
    uint32_t dst;
    midi_tmask_t src;
    uint8_t cin;
    uint8_t b1, b2, b3;
    uint16_t sysex_len;
    uint8_t *sysex;
} midi_filter_event_t;

/* Queues one event; false when the queue is full. Called from whatever task
 * forwards the packet (the input task, the UI task for UI::Keys). The
 * queue takes over an event's `sysex` buffer when it returns true; whoever
 * takes the event out releases it with MIDI_route_sysex_free(). */
typedef bool (*midi_filter_sink_t)(const midi_filter_event_t *ev);

void MIDI_route_set_filter_sink(midi_filter_sink_t sink);

/* Release a SysEx buffer of a filter event (NULL: nothing). */
void MIDI_route_sysex_free(uint8_t *sysex);

/* What SysEx buffers are allocated with (default: realloc / free). A port
 * that would rather have them in PSRAM sets its own. */
void MIDI_route_set_sysex_alloc(void *(*realloc_fn)(void *, size_t), void (*free_fn)(void *));

/* Divert packets from `src_bit` to each destination in `dst_mask` whose CIN
 * bit is set in `types` (bit n = CIN n; MIDI_FILTER_TYPE_SYSEX for SysEx)
 * and, for channel messages, whose channel is `channel` (or any, for
 * MIDI_ROUTE_ALL_CHANNELS; system messages have none and are not held
 * back by it). Setting it
 * again for the same source and destination replaces it.
 * Returns 0, or -1 for invalid arguments or a full table. */
int MIDI_route_set_filter(midi_tmask_t src_bit, uint32_t dst_mask, uint16_t types,
                          int channel, uint8_t overflow);

/* Remove the filters from `src_bit` to the destinations in `dst_mask`
 * (MIDI_ROUTE_DST_ALL: all of them). Returns how many were removed. */
int MIDI_route_clear_filter(midi_tmask_t src_bit, uint32_t dst_mask);

/* Destinations that have a filter from `src_bit` (for the UI). */
uint32_t MIDI_route_filtered(midi_tmask_t src_bit);

/* Packets the queue had no room for, since start-up (a SysEx counts once,
 * also when it was too long or too many were waiting). */
uint32_t MIDI_route_filter_overflows(void);

/*
 * The virtual port: one transport bit with a direction for each side.
 *
 * Sending TO it (MIDI_transport_send, its transport's send_packet) is output
 * FROM it: the transport's send_packet should call MIDI_route_packet(bit, ...),
 * so what a program writes to the port goes wherever the port is routed.
 * A route INTO it (another device's output) is input for the program: the
 * route table never sends it to the transport but queues it for Ruby
 * (MIDI_ROUTE_DST_VIRTUAL in the event, MIDI.on(port) listens), and only the
 * CINs in `types` (bit n = CIN n, MIDI_FILTER_TYPE_SYSEX for a whole SysEx;
 * 0: nothing is queued). A route from the
 * port to itself cannot be made, so nothing loops through it.
 *
 * On Midori it is the "Script" device: the script's midi_out / midi_in.
 */
#define MIDI_ROUTE_DST_VIRTUAL    (1u << (MIDI_TRANSPORT_REGISTRY_SIZE + 1))

void         MIDI_route_set_virtual(midi_tmask_t bit);   /* 0: none */
midi_tmask_t MIDI_route_virtual(void);
void         MIDI_route_set_virtual_listen(uint16_t types);

/* For a source that sends on its own (e.g. UI::Keys): forward one packet to
 * `dst_mask` (normally MIDI_route_targets() of it) with the filters from
 * `src_bit` applied -- diverted destinations and Ruby listeners get it
 * through the queue, the rest directly. */
void MIDI_route_dispatch(midi_tmask_t src_bit, midi_tmask_t dst_mask, uint8_t cin,
                         uint8_t b1, uint8_t b2, uint8_t b3);

#ifdef __cplusplus
}
#endif

#endif /* MIDI_ROUTE_DEFINED_H_ */
