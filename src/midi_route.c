/*
 * PicoRuby MIDI - Routing table (OS-free)
 *
 * See include/midi_route.h.
 */

#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "../include/midi_route.h"
#include "midi_transport.h"   /* picoruby-midi_transport */
#include "midi_packet.h"      /* picoruby-midi_transport */

typedef struct {
    volatile midi_tmask_t src;   /* single transport bit; 0 = slot unused */
    volatile midi_tmask_t dst;   /* transport mask */
    volatile uint32_t sel;   /* MIDI_ROUTE_SEL_* */
    volatile uint16_t sounding;  /* Channels a note on went through (see release) */
} midi_route_t;

typedef struct {
    volatile midi_tmask_t src; /* single transport bit; 0 = slot unused */
    volatile uint8_t overflow; /* MIDI_FILTER_OVERFLOW_* */
    volatile int8_t channel;   /* 0..15, or MIDI_ROUTE_ALL_CHANNELS */
    volatile uint32_t dst;     /* one destination bit (or MIDI_ROUTE_DST_RUBY) */
    volatile uint16_t types;   /* bit n = CIN n */
} midi_filter_t;

static midi_route_t g_routes[MIDI_ROUTE_MAX];
static midi_filter_t g_filters[MIDI_FILTER_MAX];
static volatile midi_tmask_t g_extra_sources;
static midi_filter_sink_t g_filter_sink;
static volatile uint32_t g_filter_overflows;
static volatile midi_tmask_t g_watch[2];   /* MIDI_WATCH_APP / MIDI_WATCH_SCRIPT */
static volatile midi_tmask_t g_virtual;          /* The virtual port's bit, 0: none */
static volatile uint16_t g_virtual_listen;       /* CINs queued for its input */

/* A SysEx being gathered for the filter queue, one per source (by bit
 * position), allocated the first time a source sends one. Each source is
 * forwarded by one task at a time, so its gatherer needs no lock. */
typedef struct {
    uint8_t *buf;
    uint16_t len, cap;
    bool active;          /* gathering: between F0 and F7 */
    uint32_t queued;      /* who takes it from the queue (settled at its F0) */
    midi_tmask_t divert;  /* transports among them (not sent directly) */
    midi_tmask_t bypass;  /* those that take it unfiltered on an overflow */
    bool spilling;        /* overflowed: the bypass ones get it directly until its end */
} sysex_gather_t;

static sysex_gather_t *g_sysex[MIDI_TRANSPORT_REGISTRY_SIZE];
static volatile int g_sysex_pending;   /* SysEx buffers out in the queue */
static void *(*g_sysex_realloc)(void *, size_t) = realloc;
static void (*g_sysex_free)(void *) = free;

static bool single_bit(midi_tmask_t b)
{
    return b != 0 && (b & (b - 1)) == 0;
}

uint32_t MIDI_route_selection(int channel)
{
    if (channel == MIDI_ROUTE_ALL_CHANNELS) return MIDI_ROUTE_SEL_ALL;
    if (channel == MIDI_ROUTE_CLOCK_ONLY) return MIDI_ROUTE_SEL_CLOCK;
    if (channel >= 0 && channel <= 15) return 1u << channel;
    return 0;
}

int MIDI_route_channel(uint32_t sel)
{
    if (sel & MIDI_ROUTE_SEL_ALL) return MIDI_ROUTE_ALL_CHANNELS;
    if (sel == MIDI_ROUTE_SEL_CLOCK) return MIDI_ROUTE_CLOCK_ONLY;
    for (int ch = 0; ch < 16; ch++) {
        if (sel == (1u << ch)) return ch;
    }
    return MIDI_ROUTE_SEVERAL;
}

int MIDI_route_add(midi_tmask_t src_bit, midi_tmask_t dst_mask, int channel)
{
    uint32_t sel = MIDI_route_selection(channel);
    if (sel == 0) return -1;
    return MIDI_route_add_selection(src_bit, dst_mask, sel);
}

int MIDI_route_add_selection(midi_tmask_t src_bit, midi_tmask_t dst_mask, uint32_t sel)
{
    if (!single_bit(src_bit)) return -1;
    dst_mask &= (midi_tmask_t)~src_bit;       /* no echo back to the source */
    if (dst_mask == 0) return -1;
    if (sel == 0 || (sel & ~(MIDI_ROUTE_SEL_CHANNELS | MIDI_ROUTE_SEL_CLOCK |
                             MIDI_ROUTE_SEL_SYSEX | MIDI_ROUTE_SEL_ALL))) return -1;
    if ((sel & MIDI_ROUTE_SEL_ALL) && sel != MIDI_ROUTE_SEL_ALL) return -1;

    for (int i = 0; i < MIDI_ROUTE_MAX; i++) {
        if (g_routes[i].src == src_bit && g_routes[i].sel == sel) {
            g_routes[i].dst |= dst_mask;
            return 0;
        }
    }
    for (int i = 0; i < MIDI_ROUTE_MAX; i++) {
        if (g_routes[i].src == 0) {
            g_routes[i].dst = dst_mask;
            g_routes[i].sel = sel;
            g_routes[i].sounding = 0;
            g_routes[i].src = src_bit;        /* last: publishes the slot */
            return 0;
        }
    }
    return -1;
}

/* A route to `dst` went away: on every channel a note on went through it,
 * Sustain off and All Notes Off, so nothing it started keeps sounding (a note
 * off coming later has no route to go by). To the virtual port that is input
 * for Ruby, queued as the route would have delivered it. */
static void release(midi_tmask_t src, midi_tmask_t dst, uint16_t channels)
{
    if (dst == 0 || channels == 0) return;
    midi_tmask_t virt = g_virtual;
    midi_tmask_t out = dst & (midi_tmask_t)~virt;
    bool to_ruby = virt && (dst & virt) && g_filter_sink && (g_virtual_listen & (1u << 0xB));
    static const uint8_t CCS[2] = { 64, 123 };   /* Sustain, All Notes Off */
    for (int ch = 0; ch < 16; ch++) {
        if (!(channels & (1u << ch))) continue;
        for (int k = 0; k < 2; k++) {
            uint8_t status = (uint8_t)(0xB0 | ch);
            if (out) MIDI_transport_send(out, 0, 0xB, status, CCS[k], 0);
            if (to_ruby) {
                midi_filter_event_t ev = { MIDI_ROUTE_DST_VIRTUAL, src, 0xB, status, CCS[k], 0, 0, NULL };
                if (!g_filter_sink(&ev)) g_filter_overflows++;
            }
        }
    }
}

int MIDI_route_remove(midi_tmask_t src_bit, midi_tmask_t dst_mask)
{
    int dropped = 0;
    for (int i = 0; i < MIDI_ROUTE_MAX; i++) {
        if (g_routes[i].src != src_bit) continue;
        midi_tmask_t gone = g_routes[i].dst & dst_mask;
        midi_tmask_t left = g_routes[i].dst & (midi_tmask_t)~dst_mask;
        uint16_t sounding = g_routes[i].sounding;
        if (left == 0) {
            g_routes[i].src = 0;              /* first: unpublishes the slot */
            g_routes[i].dst = 0;
            dropped++;
        } else {
            g_routes[i].dst = left;
        }
        release(src_bit, gone, sounding);
    }
    return dropped;
}

void MIDI_route_clear(void)
{
    for (int i = 0; i < MIDI_ROUTE_MAX; i++) {
        midi_tmask_t src = g_routes[i].src;
        midi_tmask_t dst = g_routes[i].dst;
        uint16_t sounding = g_routes[i].sounding;
        g_routes[i].src = 0;
        g_routes[i].dst = 0;
        if (src) release(src, dst, sounding);
    }
    for (int i = 0; i < MIDI_FILTER_MAX; i++) {
        g_filters[i].src = 0;
    }
    g_watch[MIDI_WATCH_SCRIPT] = 0;
    g_virtual_listen = 0;   /* Its listeners were the script's */
}

void MIDI_route_set_watch(int owner, midi_tmask_t src_mask)
{
    if (owner != MIDI_WATCH_APP && owner != MIDI_WATCH_SCRIPT) return;
    g_watch[owner] = src_mask;
}

midi_tmask_t MIDI_route_watched(void)
{
    return (midi_tmask_t)(g_watch[MIDI_WATCH_APP] | g_watch[MIDI_WATCH_SCRIPT]);
}

bool MIDI_route_active(void)
{
    for (int i = 0; i < MIDI_ROUTE_MAX; i++) {
        if (g_routes[i].src != 0) return true;
    }
    for (int i = 0; i < MIDI_FILTER_MAX; i++) {
        if (g_filters[i].src != 0) return true;
    }
    return MIDI_route_watched() != 0;
}

bool MIDI_route_from(midi_tmask_t src_bit)
{
    for (int i = 0; i < MIDI_ROUTE_MAX; i++) {
        if (g_routes[i].src == src_bit) return true;
    }
    for (int i = 0; i < MIDI_FILTER_MAX; i++) {
        if (g_filters[i].src == src_bit) return true;
    }
    return (MIDI_route_watched() & src_bit) != 0;
}

bool MIDI_route_get_selection(int i, midi_tmask_t *src_bit, midi_tmask_t *dst_mask, uint32_t *sel)
{
    if (i < 0 || i >= MIDI_ROUTE_MAX) return false;
    midi_tmask_t src = g_routes[i].src;
    if (src == 0) return false;
    if (src_bit) *src_bit = src;
    if (dst_mask) *dst_mask = g_routes[i].dst;
    if (sel) *sel = g_routes[i].sel;
    return true;
}

bool MIDI_route_get(int i, midi_tmask_t *src_bit, midi_tmask_t *dst_mask, int *channel)
{
    uint32_t sel;
    if (!MIDI_route_get_selection(i, src_bit, dst_mask, &sel)) return false;
    if (channel) *channel = MIDI_route_channel(sel);
    return true;
}

/* The channel a packet belongs to, or -1 for system messages (and SysEx,
 * whose continuation packets carry no status byte). */
static int packet_channel(uint8_t cin, uint8_t b1)
{
    switch (cin & 0x0F) {
    case 0x8: case 0x9: case 0xA: case 0xB:
    case 0xC: case 0xD: case 0xE:
        return b1 & 0x0F;
    default:
        return -1;
    }
}

/* Timing clock, start / continue / stop, song position pointer */
static bool packet_is_clock(uint8_t cin, uint8_t b1)
{
    switch (cin & 0x0F) {
    case 0xF:   /* single byte */
        return b1 == 0xF8 || b1 == 0xFA || b1 == 0xFB || b1 == 0xFC;
    case 0x3:   /* three-byte system common */
        return b1 == 0xF2;
    default:
        return false;
    }
}

midi_tmask_t MIDI_route_targets(midi_tmask_t src_bit, uint8_t cin, uint8_t b1)
{
    int ch = packet_channel(cin, b1);
    bool clock = packet_is_clock(cin, b1);
    bool sysex = midi_packet_is_sysex(cin, b1);
    midi_tmask_t dst = 0;
    for (int i = 0; i < MIDI_ROUTE_MAX; i++) {
        if (g_routes[i].src != src_bit) continue;
        uint32_t sel = g_routes[i].sel;
        if ((sel & MIDI_ROUTE_SEL_ALL) || (ch >= 0 && (sel & (1u << ch))) ||
            (clock && (sel & MIDI_ROUTE_SEL_CLOCK)) ||
            (sysex && (sel & MIDI_ROUTE_SEL_SYSEX))) {
            dst |= g_routes[i].dst;
            /* Remembered for release(): what removing the route has to stop */
            if ((cin & 0x0F) == 0x9 && !(g_routes[i].sounding & (1u << ch))) {
                g_routes[i].sounding |= (uint16_t)(1u << ch);
            }
        }
    }
    return dst;
}

void MIDI_route_set_source(midi_tmask_t bit, bool on)
{
    if (!single_bit(bit)) return;
    if (on) {
        g_extra_sources |= bit;
    } else {
        g_extra_sources &= (midi_tmask_t)~bit;
    }
}

midi_tmask_t MIDI_route_sources(void)
{
    return g_extra_sources;
}

/* --- Filters --------------------------------------------------------- */

void MIDI_route_set_filter_sink(midi_filter_sink_t sink)
{
    g_filter_sink = sink;
}

int MIDI_route_set_filter(midi_tmask_t src_bit, uint32_t dst_mask, uint16_t types,
                          int channel, uint8_t overflow)
{
    if (!single_bit(src_bit)) return -1;
    dst_mask &= ~(uint32_t)src_bit;
    dst_mask &= MIDI_ROUTE_DST_ALL;
    if (dst_mask == 0 || types == 0) return -1;
    if (channel < MIDI_ROUTE_ALL_CHANNELS || channel > 15) return -1;

    /* One slot per destination bit, so removing one leaves the others. Check
     * there is room for all of them first, so a failure changes nothing. */
    int need = 0;
    for (uint32_t bit = 1; bit <= MIDI_ROUTE_DST_RUBY; bit <<= 1) {
        if (!(dst_mask & bit)) continue;
        bool found = false;
        for (int i = 0; i < MIDI_FILTER_MAX; i++) {
            if (g_filters[i].src == src_bit && g_filters[i].dst == bit) found = true;
        }
        if (!found) need++;
    }
    int free_slots = 0;
    for (int i = 0; i < MIDI_FILTER_MAX; i++) {
        if (g_filters[i].src == 0) free_slots++;
    }
    if (need > free_slots) return -1;

    for (uint32_t bit = 1; bit <= MIDI_ROUTE_DST_RUBY; bit <<= 1) {
        if (!(dst_mask & bit)) continue;
        midi_filter_t *f = NULL;
        for (int i = 0; i < MIDI_FILTER_MAX && !f; i++) {
            if (g_filters[i].src == src_bit && g_filters[i].dst == bit) f = &g_filters[i];
        }
        bool fresh = (f == NULL);
        for (int i = 0; i < MIDI_FILTER_MAX && !f; i++) {
            if (g_filters[i].src == 0) f = &g_filters[i];
        }
        f->types = types;
        f->channel = (int8_t)channel;
        f->overflow = overflow;
        if (fresh) {
            f->dst = bit;
            f->src = src_bit;                 /* last: publishes the slot */
        }
    }
    return 0;
}

int MIDI_route_clear_filter(midi_tmask_t src_bit, uint32_t dst_mask)
{
    int removed = 0;
    for (int i = 0; i < MIDI_FILTER_MAX; i++) {
        if (g_filters[i].src == src_bit && (g_filters[i].dst & dst_mask)) {
            g_filters[i].src = 0;
            removed++;
        }
    }
    return removed;
}

uint32_t MIDI_route_filtered(midi_tmask_t src_bit)
{
    uint32_t dst = 0;
    for (int i = 0; i < MIDI_FILTER_MAX; i++) {
        if (g_filters[i].src == src_bit) dst |= g_filters[i].dst;
    }
    return dst;
}

uint32_t MIDI_route_filter_overflows(void)
{
    return g_filter_overflows;
}

void MIDI_route_set_virtual(midi_tmask_t bit)
{
    g_virtual = single_bit(bit) ? bit : 0;
}

midi_tmask_t MIDI_route_virtual(void)
{
    return g_virtual;
}

void MIDI_route_set_virtual_listen(uint16_t types)
{
    g_virtual_listen = types;
}

/* The filters from `src_bit` that take a packet of type bit `type` on
 * channel `ch` (-1: none) to a destination in `dst_mask` or to Ruby: their
 * destinations, and in *bypass those that take it unfiltered on overflow. */
static uint32_t filters_taking(midi_tmask_t src_bit, midi_tmask_t dst_mask, uint16_t type,
                               int ch, midi_tmask_t *bypass)
{
    uint32_t divert = 0;
    *bypass = 0;
    if (!g_filter_sink) return 0;
    uint32_t candidates = (uint32_t)dst_mask | MIDI_ROUTE_DST_RUBY;
    for (int i = 0; i < MIDI_FILTER_MAX; i++) {
        if (g_filters[i].src != src_bit) continue;
        uint32_t d = g_filters[i].dst;
        if (!(d & candidates)) continue;
        if (!(g_filters[i].types & type)) continue;
        /* The channel narrows channel messages; system ones have none */
        int fc = g_filters[i].channel;
        if (fc != MIDI_ROUTE_ALL_CHANNELS && ch >= 0 && fc != ch) continue;
        divert |= d;
        if (g_filters[i].overflow == MIDI_FILTER_OVERFLOW_BYPASS) *bypass |= (midi_tmask_t)d;
    }
    return divert;
}

/* --- SysEx for the filters -------------------------------------------- */

void MIDI_route_set_sysex_alloc(void *(*realloc_fn)(void *, size_t), void (*free_fn)(void *))
{
    if (realloc_fn && free_fn) {
        g_sysex_realloc = realloc_fn;
        g_sysex_free = free_fn;
    }
}

void MIDI_route_sysex_free(uint8_t *sysex)
{
    if (sysex == NULL) return;
    g_sysex_free(sysex);
    __atomic_sub_fetch(&g_sysex_pending, 1, __ATOMIC_RELAXED);
}

static sysex_gather_t *gather_for(midi_tmask_t src_bit)
{
    int i = 0;
    while (i < MIDI_TRANSPORT_REGISTRY_SIZE && (src_bit >> i) != 1) i++;
    if (i >= MIDI_TRANSPORT_REGISTRY_SIZE) return NULL;
    if (g_sysex[i] == NULL) g_sysex[i] = (sysex_gather_t *)calloc(1, sizeof(sysex_gather_t));
    return g_sysex[i];
}

static int send_one(void *arg, uint8_t cin, uint8_t b1, uint8_t b2, uint8_t b3)
{
    MIDI_transport_send(*(midi_tmask_t *)arg, 0, cin, b1, b2, b3);
    return 0;
}

/* Gathered bytes as packets to `mask`: a whole SysEx (F7 last), or the
 * start of one -- whole CIN 4 packets only, as they were gathered */
static void send_bytes(midi_tmask_t mask, const uint8_t *bytes, uint16_t len, bool whole)
{
    if (mask == 0 || len == 0) return;
    if (whole) {
        midi_packet_send_message(bytes, len, send_one, &mask);
        return;
    }
    for (uint16_t i = 0; i + 3 <= len; i += 3) {
        MIDI_transport_send(mask, 0, 0x4, bytes[i], bytes[i + 1], bytes[i + 2]);
    }
}

static void gather_drop(sysex_gather_t *g)
{
    if (g->buf) g_sysex_free(g->buf);
    g->buf = NULL;
    g->len = g->cap = 0;
    g->active = false;
}

/* Too long, or no room: what was gathered goes to the bypass destinations,
 * the rest of the message follows it there directly */
static void gather_overflow(sysex_gather_t *g)
{
    g_filter_overflows++;
    send_bytes(g->bypass, g->buf, g->len, false);
    g->spilling = true;
    gather_drop(g);
}

static bool gather_append(sysex_gather_t *g, uint8_t cin, uint8_t b1, uint8_t b2, uint8_t b3)
{
    uint8_t n = midi_packet_length(cin);
    if (g->len + n > MIDI_ROUTE_SYSEX_MAX) return false;
    if (g->len + n > g->cap) {
        uint32_t cap = g->cap ? (uint32_t)g->cap * 2 : 64;
        if (cap > MIDI_ROUTE_SYSEX_MAX) cap = MIDI_ROUTE_SYSEX_MAX;
        uint8_t *nb = (uint8_t *)g_sysex_realloc(g->buf, cap);
        if (nb == NULL) return false;
        g->buf = nb;
        g->cap = (uint16_t)cap;
    }
    const uint8_t b[3] = { b1, b2, b3 };
    memcpy(g->buf + g->len, b, n);
    g->len = (uint16_t)(g->len + n);
    return true;
}

/* One SysEx packet from `src_bit` for `dst_mask`: the destinations with a
 * filter for SysEx and Ruby's listeners get the whole message from the
 * queue at its end, the others each packet as it comes. */
static void dispatch_sysex(midi_tmask_t src_bit, midi_tmask_t dst_mask, uint8_t cin,
                           uint8_t b1, uint8_t b2, uint8_t b3)
{
    midi_tmask_t virt = g_virtual;
    sysex_gather_t *g = NULL;
    bool start = (b1 == 0xF0);
    bool end = (cin != 0x4);

    if (start) {
        g = gather_for(src_bit);
        if (g) {
            /* One left open (its end never came) is dropped */
            if (g->active) gather_drop(g);
            g->spilling = false;
            g->divert = 0;
            midi_tmask_t bypass;
            uint32_t divert = filters_taking(src_bit, dst_mask, MIDI_FILTER_TYPE_SYSEX, -1, &bypass);
            uint32_t queued = divert;
            if (virt && (dst_mask & virt) && g_filter_sink &&
                (g_virtual_listen & MIDI_FILTER_TYPE_SYSEX)) {
                queued |= MIDI_ROUTE_DST_VIRTUAL;
            }
            if (queued) {
                g->queued = queued;
                g->divert = (midi_tmask_t)divert;
                g->bypass = bypass & (midi_tmask_t)~virt;
                g->len = 0;
                g->active = true;
                if (__atomic_load_n(&g_sysex_pending, __ATOMIC_RELAXED) >= MIDI_ROUTE_SYSEX_PENDING) {
                    gather_overflow(g);
                }
            }
        }
    } else {
        int i = 0;
        while (i < MIDI_TRANSPORT_REGISTRY_SIZE && (src_bit >> i) != 1) i++;
        if (i < MIDI_TRANSPORT_REGISTRY_SIZE) g = g_sysex[i];
    }

    /* Into the virtual port is input for Ruby, never a send to it */
    midi_tmask_t direct = dst_mask & (midi_tmask_t)~virt;
    if (g && (g->active || g->spilling)) direct &= (midi_tmask_t)~g->divert;
    if (g && g->active) {
        if (!gather_append(g, cin, b1, b2, b3)) {
            gather_overflow(g);
        } else if (end) {
            midi_filter_event_t ev = { g->queued, src_bit, 0x4, 0, 0, 0, g->len, g->buf };
            g->active = false;
            __atomic_add_fetch(&g_sysex_pending, 1, __ATOMIC_RELAXED);
            if (g_filter_sink && g_filter_sink(&ev)) {
                g->buf = NULL;   /* the queue's now */
                g->len = g->cap = 0;
            } else {
                __atomic_sub_fetch(&g_sysex_pending, 1, __ATOMIC_RELAXED);
                g_filter_overflows++;
                send_bytes(g->bypass, g->buf, g->len, true);
                gather_drop(g);
            }
        }
    }
    if (g && g->spilling) direct |= g->bypass & dst_mask;
    if (g && end) {
        g->spilling = false;
        g->divert = 0;
    }

    if (direct != 0) MIDI_transport_send(direct, 0, cin, b1, b2, b3);
}

void MIDI_route_dispatch(midi_tmask_t src_bit, midi_tmask_t dst_mask, uint8_t cin,
                         uint8_t b1, uint8_t b2, uint8_t b3)
{
    cin &= 0x0F;
    if (midi_packet_is_sysex(cin, b1)) {
        dispatch_sysex(src_bit, dst_mask, cin, b1, b2, b3);
        return;
    }
    midi_tmask_t bypass;   /* diverted destinations that take it unfiltered on overflow */
    uint32_t divert = filters_taking(src_bit, dst_mask, (uint16_t)(1u << cin),
                                     packet_channel(cin, b1), &bypass);

    midi_tmask_t direct = dst_mask & (midi_tmask_t)~divert;
    /* Into the virtual port is input for Ruby, never a send to its transport
     * (that would be output from it) */
    midi_tmask_t virt = g_virtual;
    uint32_t queued = divert;
    if (virt && (direct & virt)) {
        direct &= (midi_tmask_t)~virt;
        if (g_filter_sink && (g_virtual_listen & (1u << cin))) queued |= MIDI_ROUTE_DST_VIRTUAL;
    }
    bypass &= (midi_tmask_t)~virt;
    if (queued) {
        midi_filter_event_t ev = { queued, src_bit, cin, b1, b2, b3, 0, NULL };
        if (!g_filter_sink(&ev)) {
            g_filter_overflows++;
            direct |= bypass;
        }
    }
    /* One send per destination even when several routes name it. */
    if (direct != 0) {
        MIDI_transport_send(direct, 0, cin, b1, b2, b3);
    }
}

void MIDI_route_packet(midi_tmask_t src_bit, uint8_t cin,
                       uint8_t b1, uint8_t b2, uint8_t b3)
{
    MIDI_route_dispatch(src_bit, MIDI_route_targets(src_bit, cin, b1), cin, b1, b2, b3);
}
