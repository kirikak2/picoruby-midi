/*
 * PicoRuby MIDI - Constants and Clock Timer API
 */

#ifndef MIDI_DEFINED_H_
#define MIDI_DEFINED_H_

#include <stdint.h>
#include <stdbool.h>
#include "midi_transport.h"   /* picoruby-midi_transport: midi_tmask_t */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The MIDI clock (platform-specific)
 *
 * One per process: a send-only transport in the registry and a route
 * source (midi_route.h). From MIDI_Clock_init() on, a timer ticks 24 times
 * per quarter note and sends Timing Clock (F8) along the routes from
 * MIDI_Clock_bit() while there are any. Start / Continue / Stop go the same
 * way and leave the F8s running.
 */

/* Start the timer (once; later calls return 0). Call it before routing
 * from the clock in C. Returns 0, or -1 when the timer cannot be made. */
int MIDI_Clock_init(void);

/* Stop and delete the timer */
void MIDI_Clock_deinit(void);

/* The clock's bit in the transport registry (0 if the registry was full) */
midi_tmask_t MIDI_Clock_bit(void);

/* The tempo (clamped to 20..300) */
void MIDI_Clock_set_bpm(float bpm);
float MIDI_Clock_get_bpm(void);

/* Run at `bpm` instead of the tempo while it is above 0 (an application
 * following an external clock); 0 goes back to the tempo. */
void MIDI_Clock_set_follow_bpm(float bpm);

/* What the clock runs at: the follow BPM, else the tempo */
float MIDI_Clock_current_bpm(void);

/* Send Start (FA; the next F8 is the downbeat) / Continue (FB) / Stop (FC)
 * along the clock's routes. Start and Continue start the timer if needed. */
void MIDI_Clock_start(void);
void MIDI_Clock_continue(void);
void MIDI_Clock_stop(void);

/* Back to stopped without sending anything (the application has just sent
 * Stop everywhere at the end of a script) */
void MIDI_Clock_reset(void);

/* Between Start / Continue and Stop */
bool MIDI_Clock_is_running(void);

/* Ticks since MIDI_Clock_init() (wraps), and microseconds until the next */
uint32_t MIDI_Clock_count(void);
uint32_t MIDI_Clock_us_to_next(void);

/* Set a callback for each tick (called from the timer task) */
typedef void (*midi_clock_callback_t)(void);
void MIDI_Clock_set_callback(midi_clock_callback_t callback);

/*
 * Cooperative-stop hook
 *
 * The input task periodically consults the registered stop-check function
 * (if any) and exits when it returns true. Application-supplied so
 * picoruby-midi stays free of application-layer references (e.g.
 * picoruby-esp32's script-stop flag).
 */
typedef bool (*midi_stop_check_fn)(void);

/* Register the stop-requested predicate. NULL disables. */
void MIDI_set_stop_check(midi_stop_check_fn fn);

/*
 * MIDI Input Background Task API
 */

/* MIDI event types */
typedef enum {
    MIDI_EVENT_NONE = 0,
    MIDI_EVENT_NOTE_ON,
    MIDI_EVENT_NOTE_OFF,
    MIDI_EVENT_CONTROL_CHANGE,
    MIDI_EVENT_PROGRAM_CHANGE,
    MIDI_EVENT_PITCH_BEND,
    MIDI_EVENT_POLY_AFTERTOUCH,
    MIDI_EVENT_CHANNEL_PRESSURE,
    MIDI_EVENT_CLOCK,
    MIDI_EVENT_START,
    MIDI_EVENT_STOP,
    MIDI_EVENT_CONTINUE,
    MIDI_EVENT_ACTIVE_SENSING,
    MIDI_EVENT_SYSTEM_RESET,
    MIDI_EVENT_SYSEX
} midi_event_type_t;

/* MIDI event source */
typedef enum {
    MIDI_SOURCE_NONE = 0,
    MIDI_SOURCE_USB = 1,
    MIDI_SOURCE_SAM2695 = 2
} midi_event_source_t;

/* Maximum SysEx message length (including F0/F7). Longer messages are truncated. */
#define MIDI_SYSEX_MAX_LEN 512

/* MIDI event structure */
typedef struct {
    midi_event_type_t type;
    midi_event_source_t source;  /* Source of the event (USB or SAM2695) */
    uint8_t channel;
    uint8_t data1;   /* note, cc number, program, pressure */
    uint8_t data2;   /* velocity, cc value */
    int16_t value;   /* pitch bend value (-8192 to 8191) */
    uint16_t sysex_len;      /* SysEx payload length (0 if not SysEx) */
    uint8_t *sysex_data;     /* malloc'd SysEx payload incl. F0/F7, NULL if not SysEx.
                                Consumer owns the buffer and must free() after use. */
} midi_event_t;

/*
 * Input task
 *
 * Reads the transports registered as input sources (picoruby-midi_transport:
 * MIDI_TRANSPORT_F_PACKET_SOURCE / _BYTE_SOURCE) while they are connected and
 * a route, filter or watch starts from them, and forwards what they send
 * along the routes. It hears of them through the registry's events (a
 * transport never calls it); ports/esp32/midi.c.
 */
int  MIDI_Input_init(void);
void MIDI_Input_deinit(void);

/* Start the input task, if there is something to read. -1 otherwise. */
int MIDI_Input_start(void);

/* Start the input task for MIDI.route. Like MIDI_Input_start(), but also
 * marks the task as wanted when nothing is connected yet, so it starts once
 * a source reports CONNECTED. */
int MIDI_Input_start_routing(void);

/* Make sure something reads route source `src_bit` (what MIDI.route does from
 * Ruby, for C callers such as the MIDI Devices screen): has the transport
 * start receiving (its start_input op, if any), then starts the input task.
 * 0 for a transport that is no input source. */
int MIDI_route_start_source(midi_tmask_t src_bit);

/* Have the input task make a pass now instead of at its next poll (any
 * task or esp_timer callback; not from an ISR). A transport asks for it
 * with MIDI_TRANSPORT_EV_DATA_READY (picoruby-midi_transport). */
void MIDI_Input_kick(void);

#if defined(MIDI_INPUT_POLLED)
/* A host without tasks (MIDI_INPUT_POLLED) calls this from its loop instead
 * of the input task running: one pass of what the task does. */
void MIDI_Input_poll(void);
#endif

/* Stop the input task (it goes on while routes need it) */
void MIDI_Input_stop(void);
bool MIDI_Input_is_running(void);
/* Whether the task was ever wanted (to start it again on a connect) */
bool MIDI_Input_was_started(void);

/* External BPM of the input source `src_bit`, if it was registered with
 * MIDI_TRANSPORT_F_TRACK_CLOCK or as a byte source (0.0 for any other, or
 * until enough clocks arrived). Tracked by the input task while it reads
 * that source. */
float MIDI_Input_get_external_bpm_from(midi_tmask_t src_bit);
void MIDI_Input_reset_external_clock_from(midi_tmask_t src_bit);

/*
 * Filter queue (MIDI.filter / MIDI.on)
 *
 * The port's sink for the route table's filters (midi_route.h): packets a
 * filter diverts wait here for Ruby. Created on first use. Each entry is a
 * midi_filter_event_t; its fields are returned through the out
 * parameters so this header does not need midi_route.h.
 */
int  MIDI_Filter_init(void);
/* Pop one event. false when empty. A SysEx comes whole in *sysex (F0..F7,
 * *sysex_len bytes; NULL for any other message), the caller's to release
 * with MIDI_route_sysex_free() (midi_route.h). With sysex NULL it is freed
 * here. */
bool MIDI_Filter_pop(uint32_t *dst, midi_tmask_t *src, uint8_t *cin,
                     uint8_t *b1, uint8_t *b2, uint8_t *b3,
                     uint8_t **sysex, uint16_t *sysex_len);
/* Block up to timeout_ms until an event is queued. true if one is. */
bool MIDI_Filter_wait(uint32_t timeout_ms);
/* Whether MIDI_Filter_wait() can block. false on a host without tasks
 * (MIDI_INPUT_POLLED): it returns at once there, and the caller sleeps in
 * the VM instead so the host's loop gets the thread back. */
bool MIDI_Filter_can_wait(void);
/* Drop everything queued (a script's filters are gone, so are its events),
 * SysEx buffers freed. */
void MIDI_Filter_flush(void);

/*
 * Note Scheduler API
 *
 * Allows triggering notes with automatic note-off after specified duration.
 * Designed for simultaneous multi-note triggering (e.g., multi-touch pads).
 */

/* Maximum number of scheduled notes */
#define MIDI_MAX_SCHEDULED_NOTES 32

/* Initialize note scheduler */
int MIDI_Note_scheduler_init(void);

/* Deinitialize note scheduler */
void MIDI_Note_scheduler_deinit(void);

/* Trigger a note (sends note_on immediately, schedules note_off after duration)
 *
 * @param transport_mask  Which transports to send to (their registry bits)
 * @param channel         MIDI channel (0-15)
 * @param note            Note number (0-127)
 * @param velocity        Velocity (0-127)
 * @param duration_ms     Duration in milliseconds before note_off
 * @return 0 on success, -1 on error (scheduler full)
 */
int MIDI_Note_trigger(midi_tmask_t transport_mask, uint8_t channel, uint8_t note,
                      uint8_t velocity, uint32_t duration_ms);

/* Cancel all scheduled notes and send all-notes-off */
void MIDI_Note_scheduler_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* MIDI_DEFINED_H_ */
