# picoruby-midi

MIDI protocol layer for PicoRuby — parser, scheduler, clock, and a
transport-agnostic device wrapper. Pair with one of the transport gems
(`picoruby-usb_midi_host`, `picoruby-uart_midi`, `picoruby-sam2695`) to
actually send and receive MIDI bytes.

## Usage

### Send notes

```ruby
require 'midi'
require 'sam2695'

device = MIDI::Device.new(SAM2695.new(17, 18))
device.note_on(60, 100)
sleep 1
device.note_off(60)
```

### Trigger with auto-off (multitouch-friendly)

```ruby
device.trigger(60, 100, duration: 200)   # note_off auto-fires after 200ms
```

### Receive events

```ruby
MIDI.on(device, :note_on) { |m| puts "ON #{m.note} vel=#{m.velocity}" }
loop do
  MIDI.sleep_ms 20      # listeners run here, as messages arrive
end
```

`MIDI.on` is a filter with no destination (below), so it hears every
route source: the transports the input task reads (the USB-MIDI host's
devices, the UART, the USB-MIDI device, BLE-MIDI) and transports that push
their own output. (`MIDI::Input` is deprecated; it is now a layer over
`MIDI.on`.)

### Route one transport to another (MIDI Thru)

Forwarding happens in C, in the input task, as each message is read --
no Ruby in the path, so a keyboard keeps playing a synth whatever the
script is doing:

```ruby
MIDI.route(MIDIDevices.usb_midi_host, MIDIDevices.sam2695)              # everything
MIDI.route(MIDIDevices.usb_midi_host, MIDIDevices.amy, channel: 0)      # channel 1 only
MIDI.route(MIDIDevices.usb_midi_device, MIDIDevices.sam2695, channel: :clock)  # clock / start / stop / SPP only
MIDI.route(MIDIDevices.usb_midi_host, MIDIDevices.amy, channel: [0, 9, :clock]) # channels 1 and 10 plus the clock
MIDI.unroute(MIDIDevices.usb_midi_host)                                 # all routes from it
MIDI.unroute_all
```

Sources are the transports the input task reads -- the ones that registered
as input sources (`MIDI_TRANSPORT_F_PACKET_SOURCE` / `_BYTE_SOURCE`: the
USB-MIDI host's devices, the USB-MIDI device, a UART, BLE-MIDI) -- plus
transports that produce MIDI themselves and declare it with
`MIDI_route_set_source()` -- they look up their destinations with
`MIDI_route_targets()` and send on their own (an on-screen keyboard, for
example). Any transport in the registry can be a destination. No transport
has a fixed bit: each takes the lowest free one when it registers and tells
it (`transport_id`). Listeners (`MIDI.on`) on a source still receive every
message, routed or not.

### Filter a route in Ruby

A filter diverts what a route would forward to one destination into a
Ruby block. Only the message types it asks for leave C (clock and the
rest still go straight through), and other destinations are untouched:

```ruby
MIDI.route(kb, synth).filter(types: [:note_on, :note_off]) do |m|
  m.note += 12
  m                     # a Message is sent, an Array of them each sent, nil dropped
end
```

Blocks run in `MIDI.run_filters`, which `MIDI.sleep_ms`, the clock
loops and `process_all_inputs` call; while a filter exists, those sleep
on the filter queue and wake as soon as a message is queued. A full queue
sends messages on unfiltered (`overflow: :bypass`, default) or drops them
(`overflow: :drop`). `MIDI::NoteMap` keeps note offs in step with note ons
through a filter that changes notes differently each time.

### The MIDI clock

`MIDI::Clock` is the master clock: one per process, run in C by the port
(an esp_timer on ESP32, `MIDI_task()` on RP2040 / RP2350), and a MIDI
device that only sends. Route it to
where the clock should go:

```ruby
MIDI.route(MIDI::Clock, synth)   # Timing Clock (F8), 24 per quarter note
MIDI::Clock.bpm = 128
MIDI::Clock.start                # Start (FA) along the routes; .stop / .continue
```

The F8s run while something is routed from the clock, started or not;
Start / Stop are messages of their own. The script's loop does not move
the clock, so any loop works with it (`MIDI.start!`, `MIDI.bpm_loop`,
`loop do ... MIDI.sleep_ms ... end`, ...).

### BPM-synced loop

`MIDI.start!` runs the clock + dispatches MIDI Input events + invokes
the block at every subdivision tick:

```ruby
require 'midi'

MIDI.start!(bpm: 120, output: device, subdivisions: 4) do |clock|
  beat = clock.beat
  device.note_on(60 + (beat % 8), 100)
end
```

With a port and an `output:` that is a registered transport, the loop
routes `MIDI::Clock` to `output` while it runs (a route that was already
there stays) and the block follows the clock's ticks; otherwise the loop
sends the clock itself. A `bpm:` sets the clock's tempo; without one the
loop runs at the clock's current tempo.

External BPM source (e.g. an incoming clock from another device) can be
fed in by hooking `MIDI.on_bpm_change`:

```ruby
MIDI.on_bpm_change { |new_bpm| puts "BPM is now #{new_bpm}" }
```

## API

### Top-level

- `MIDI.start!(bpm:, output:, sync:, subdivisions:) { |clock| ... }` -
  Canonical BPM-synced loop entry point.
- `MIDI.on_bpm_change { |new_bpm| ... }` - Register a hook called when
  the live BPM changes (manual set or external sync).
- `MIDI.input(device)` / `MIDI.clock(device)` - Convenience builders.
- `MIDI.usb_host_device` - Returns a `MIDI::Device` wrapping the USB MIDI
  Host transport, or `nil` if nothing is connected.
- `MIDI.sam2695_device(tx_pin, rx_pin = -1)` - Returns a `MIDI::Device`
  wrapping a SAM2695 synth on the given UART pins, or `nil` if not ready.
- `MIDI.sleep_ms(ms)` - Sleep that yields to MIDI input dispatch so you
  don't drop incoming events.
- `MIDI.route(from, to, channel: nil)` - Forward messages from one transport
  (or `MIDI::Device`) to another in C. `channel:` 0..15 passes only that
  channel's voice messages; `:clock` only timing clock, start / continue /
  stop and song position; `:sysex` only SysEx; an Array of those for
  several (`[0, 9, :clock, :sysex]`); `nil` passes every channel plus clock /
  start / stop / SysEx. Returns `false` when the route table (32 entries) is full.
  Returns a `MIDI::Route` (`#filter`, `#unfilter`, `#unroute`).
- `MIDI.unroute(from, to = nil)` / `MIDI.unroute_all` - Remove routes (and
  their filters).
- `MIDI.filter(from, to = nil, types: nil, channel: nil, overflow: :bypass) { |m| ... }` -
  Run a block on what the route from `from` to `to` forwards; with no `to`, a
  listener. Returns the block, or `false` when a table is full.
- `MIDI.unfilter(from, to = nil, handler = nil)` - Remove filters (not listeners).
- `MIDI.on(from, type = :any, channel: nil) { |m| ... }` / `MIDI.off(from, type = nil, handler = nil)` -
  Listeners. `:any` is every channel message; realtime types and `:sysex`
  only when named. A SysEx comes whole (`m.data` = `[0xF0, ..., 0xF7]`);
  `MIDI::Message.sysex(bytes)` makes one for a filter to send.
- `MIDI.external_bpm(from)` / `MIDI.reset_external_clock(from)` - Tempo of the
  clock arriving on a source (one registered with `MIDI_TRANSPORT_F_TRACK_CLOCK`
  or as a byte source: the USB host's devices, the UART, the USB device, BLE-MIDI).
- `MIDI.run_filters(max = 64)` - Run queued filter work (for loops of your own).
- `MIDI.filter_stats` - `{ overflows: }`.
- `MIDI.bpm_loop(bpm = nil, output:, ...)` - Legacy version of `start!`.
  Kept for now; prefer `start!`. Like `start!`, an omitted `bpm` follows
  `MIDI::Clock`, and `output:` routes the clock rather than sending it
  from Ruby when it can.

### `MIDI::Device`

Wraps any transport that implements `send_packet` / `transport_id` /
`connected?`.

- `note_on(note, velocity = 127, channel: 0)`
- `note_off(note, velocity = 0, channel: 0)`
- `trigger(note, velocity = 127, duration: 100, channel: 0)` - Sends
  `note_on` immediately and schedules `note_off` after `duration` ms
  via the gem's note scheduler.
- `trigger_batch([{note:, velocity:, duration:, channel:}, ...])`
- `control_change(cc, value, channel: 0)`
- `program_change(program, channel: 0)`
- `pitch_bend(value, channel: 0)` - 14-bit, range 0..16383, 8192 = center
- `poly_aftertouch(note, pressure, channel: 0)`
- `channel_pressure(pressure, channel: 0)`
- Convenience CC wrappers: `modulation`, `volume`, `pan`, `expression`,
  `sustain`
- `all_notes_off(channel: 0)` / `all_sound_off(channel: 0)` /
  `reset_all_controllers(channel: 0)`
- Realtime: `send_clock` / `send_start` / `send_stop` / `send_continue`
- `send_sysex(data, wrap: false)` - Send a SysEx message. `data` is an
  array of bytes; with `wrap: true` the leading `0xF0` and trailing `0xF7`
  are added automatically.

### `MIDI::Message`

What filters and listeners get: `type`, `channel`, `note` / `velocity`,
`cc` / `program`, `value` (pitch bend as -8192..8191), `source` (Symbol),
`device`, `raw` (`[cin, b1, b2, b3]`, data clamped to 0..127),
`with(note:, velocity:, ...)` for a changed copy.

### `MIDI::Input` (deprecated: use `MIDI.on`)

A thin layer over `MIDI.on` on the device's transport: any transport that
is a route source works.

- `MIDI::Input.new(device, auto_process: true)`
- `on(event_type) { |event| ... }` where `event_type` is `:note_on`,
  `:note_off`, `:control_change`, `:program_change`, `:pitch_bend`,
  `:poly_aftertouch`, `:channel_pressure`, `:clock`, `:start`, `:stop`,
  `:continue`, `:system_reset`, `:sysex`, or `:any`. The event is a Hash:
  `type:`, `source:` (the source's name, or nil), `channel:`, and `note:` /
  `velocity:`, `cc:` / `value:`, `program:`, `value:` (pitch bend), `note:` /
  `pressure:`, `pressure:`, `data:` (a SysEx's bytes, F0..F7) by type
- `start` / `stop` - Start/stop listening
- `process(max_events = 64)` - Run the filters and dispatch what arrived
- `external_bpm` / `reset_external_clock` - The device's incoming clock

### `MIDI::Clock`

The clock (class methods; one per process):

- `MIDI.route(MIDI::Clock, dev)` / `MIDI.unroute(MIDI::Clock, dev)` -
  Where the clock goes (`transport_id` is its registry bit; 0 without a port)
- `MIDI::Clock.bpm`, `MIDI::Clock.bpm = value` (20..300)
- `MIDI::Clock.start` / `.continue` / `.stop` / `.running?` - Start (FA),
  Continue (FB), Stop (FC) along its routes. The F8s go on either way.
- `MIDI::Clock.hardware?` - Whether the port runs it in C

The older handle (same clock):

- `MIDI::Clock.new(device = nil)` / `MIDI.clock(device)` - `start` routes the
  clock to `device` and sends Start (unless the clock is running already),
  `stop` sends Stop and removes that route
- `bpm`, `bpm=(new_bpm)` - The clock's tempo
- `start` / `stop` / `continue` / `running?`
- `receive_clock` / `receive_start` / `receive_stop` - Feed in external
  clock bytes for sync.
- `external_bpm` / `sync_to_external`

### `MIDI::Note`

- `MIDI::Note.number(MIDI::Note::C, 4)` -> 60
- `MIDI::Note.name(60)` -> `"C4"`
- Note-name constants: `MIDI::Note::C`, `Cs`/`Db`, `D`, `Ds`/`Eb`, `E`, `F`,
  `Fs`/`Gb`, `G`, `Gs`/`Ab`, `A`, `As`/`Bb`, `B` (0..11)

## Architecture

The protocol code is split into OS-free cores plus thin per-platform
ports:

- `src/midi_parser.c` - Byte/packet parser, SysEx accumulator
- `src/midi_scheduler.c` - Note off scheduler (driven by `tick(now_us)`)
- `src/midi_clock_gen.c` - Clock generator (driven by `tick(now_us)`;
  the ESP32 port keeps only its tempo and drives the clock from its timer)
- `src/midi_route.c` - Route table for `MIDI.route`
- `ports/esp32/midi.c` - ESP32 port: the clock (an esp_timer; a transport
  and route source of its own), FreeRTOS input task
- `ports/rp2350/midi.c` - RP2040 / RP2350 port (pico-sdk, no RTOS): the
  clock, the note scheduler and the input pass, driven by `MIDI_task()`
  and optionally `MIDI_tick()` (see below)

Transports plug in via the `midi_transport_t` interface of
[picoruby-midi_transport](https://github.com/kirikak2/picoruby-midi_transport)
(`midi_transport.h`), which this gem depends on: the transport registry,
one bit of the transport mask per transport, lives there. Transport gems
register themselves there and report connects, disconnects and input with
`MIDI_transport_notify()`; the port listens (`transport_listener` in
`ports/*/midi.c`) and reads them with the input task. A transport gem
needs picoruby-midi_transport only, not this gem.

### RP2040 / RP2350

The pico-sdk port has no task and no timer interrupt of its own: what it
sends ends up in a transport such as picoruby-usb_midi_host, which talks
to TinyUSB, and TinyUSB is not to be called from the alarm interrupt a
pico-sdk timer would use. The application calls one function from task
context instead ([ports/rp2350/midi_rp2350.h](ports/rp2350/midi_rp2350.h)):

```c
#include "midi_rp2350.h"

/* As often as the loop that pumps the USB stack runs */
MIDI_task();   /* clock ticks and note offs that are due, then the input pass */

/* Optional, once at boot: take the port's buffers and the SysEx gathered
 * for Ruby from another heap (PSRAM) when the C heap is small */
MIDI_set_allocator(my_realloc, my_free);

/* Optional, every millisecond from a periodic interrupt: the clock, the
 * note scheduler and the input pass (routing, filters), so they keep time
 * whatever the VM does. MIDI_task() then does nothing. */
MIDI_tick();
```

- The clock and the note scheduler keep absolute due times, and routing
  forwards what came in, so their timing is as fine as the loop calling
  `MIDI_task()`, or `MIDI_tick()` once that is used. Driven by a busy VM,
  a device's clock forwarded to another reached it in bunches, which a
  computer read as a lower tempo (135 BPM as 130); from a 1 ms interrupt
  it keeps its spacing. After a stall, at most four late clock ticks go out
  and the clock starts again from now.
- With `MIDI_tick()` in an interrupt, what it sends goes through the
  transports from there, and the API called from task context takes
  `MIDI_port_lock()` / `MIDI_port_unlock()` around the clock, the scheduler,
  the input state and the filter queue. The route table is read there
  unlocked, as the ESP32 port's input task reads it. The port's definitions are weak no-ops; the
  application defines them to mask that interrupt (doing nothing inside
  it), and they must nest.
- `MIDI_Filter_wait()` never blocks (`MIDI_Filter_can_wait()` is false):
  blocking in C would stop every Ruby task. `MIDI.sleep_ms` sleeps in the
  VM in short steps instead and runs the filters between them.
- Everything runs on one core: the VM, `MIDI_task()` and the interrupt
  calling `MIDI_tick()`.

## Notes

- Default PPQ is 24 (MIDI standard).
- `trigger` is non-blocking and multitouch-safe: the note off comes from
  the note scheduler in C (a 1 ms esp_timer on ESP32, `MIDI_tick()` or
  `MIDI_task()` on RP2040 / RP2350).
- mruby and mrubyc bindings are at feature parity.
