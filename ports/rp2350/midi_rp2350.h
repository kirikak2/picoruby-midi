/*
 * PicoRuby MIDI - RP2040 / RP2350 port entry point
 */

#ifndef MIDI_RP2350_DEFINED_H_
#define MIDI_RP2350_DEFINED_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Drive the MIDI clock, the note scheduler and the input pass.
 *
 * This port has no task and no timer interrupt: what it sends goes out
 * through TinyUSB (picoruby-usb_midi_host), whose calls belong to the
 * context that runs tuh_task(), not to an interrupt handler. Call this
 * from the loop that pumps the USB stack, as often as that runs. The
 * timing of the clock and of scheduled note offs is as fine as that loop.
 */
void MIDI_task(void);

/*
 * Drive the clock, the note scheduler and the input pass (routing,
 * filters) from a periodic interrupt (every millisecond, say), so their
 * timing does not depend on how busy the VM is: a device's clock routed to
 * another goes on within the period. Once it has been called, MIDI_task()
 * does nothing. What it sends goes through the transports from the
 * interrupt, so they have to allow that (picoruby-usb_midi_host does when
 * the application runs tuh_task() from the same interrupt).
 */
void MIDI_tick(void);

/*
 * The lock the API takes, in task context, around the clock, the note
 * scheduler, the input state and the filter queue. The port's own
 * definitions are weak and do nothing, which is right without MIDI_tick()
 * or with it called from task context. An application calling MIDI_tick()
 * from an interrupt defines both to keep that interrupt out (doing nothing
 * inside it). They must nest.
 */
void MIDI_port_lock(void);
void MIDI_port_unlock(void);

/*
 * Where this port's buffers come from (the filter queue, a byte source's
 * packetizer) and the SysEx gathered for Ruby (MIDI_route_set_sysex_alloc).
 * The default is the C library's heap. A board whose SRAM heap is small
 * can hand over another one (external PSRAM, say). realloc_fn(NULL, n)
 * must allocate. Call it once at boot, before anything allocates.
 */
void MIDI_set_allocator(void *(*realloc_fn)(void *, size_t), void (*free_fn)(void *));

#ifdef __cplusplus
}
#endif

#endif /* MIDI_RP2350_DEFINED_H_ */
