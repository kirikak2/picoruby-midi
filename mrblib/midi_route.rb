# MIDI routing (MIDI Thru)
#
# Forward what arrives on one transport straight to others. The forwarding
# happens in C, in the input task, as each message is read -- no Ruby in the
# path -- so a keyboard on the USB host port can play a synth with no more
# delay than the input task's poll (one RTOS tick, 10 ms at 100 Hz),
# whatever the script is doing.
#
#   MIDI.route(MIDIDevices.usb_midi_host, MIDIDevices.amy)              # everything
#   MIDI.route(MIDIDevices.usb_midi_host, MIDIDevices.sam2695, channel: 9)
#   MIDI.unroute(MIDIDevices.usb_midi_host, MIDIDevices.amy)
#   MIDI.unroute_all
#
# Sources are the transports the input task reads -- the USB-MIDI host, the
# UART (SAM2695 / UART_MIDI) and the USB-MIDI device (what the PC sends) --
# plus transports that declare themselves a
# source and forward their own output in C (e.g. picoruby-ui's UI::Keys, an
# on-screen keyboard). Any registered transport can be a destination.
# A MIDI::Input on the same source keeps working alongside: it receives the
# same messages, routed or not.
#
# MIDI.route returns a MIDI::Route, which can take a Ruby filter
# (MIDI.filter, midi_filter.rb):
#
#   MIDI.route(kb, syn).filter(types: [:note_on, :note_off]) { |m| m.note += 12; m }
module MIDI
  # A route may start from any transport in MIDI._route_sources: the ones the
  # input task reads (registered as input sources: the USB-MIDI host's
  # devices, the USB-MIDI device, a UART, BLE-MIDI ...) and the ones that
  # forward their own output (UI::Keys, the clock). No bit is fixed: a
  # transport tells its own (transport_id).
  #
  # An input source is read by the input task only while a route, filter or
  # watch starts from it; it then takes every packet that arrives, so do not
  # also poll its read_available meanwhile.

  # channel: value meaning "every channel, plus clock / start / stop / SysEx"
  ROUTE_ALL_CHANNELS = -1
  # channel: :clock -- timing clock, start / continue / stop, song position only
  ROUTE_CLOCK_ONLY = -2
  # MIDI._route_get's channel for a route passing several channels / the clock
  ROUTE_SEVERAL = -3
  # A route's selection (MIDI._route_get's 4th element): bits 0..15 the
  # channels, then the clock, everything, and SysEx
  ROUTE_SEL_CLOCK = 0x10000
  ROUTE_SEL_ALL = 0x20000
  ROUTE_SEL_SYSEX = 0x40000

  class << self
    # Forward messages from one transport to another.
    #
    # @param from [Object] source transport, or a MIDI::Device on it
    # @param to [Object] destination transport, or a MIDI::Device on it
    # @param channel [Integer, Symbol, Array, nil] 0..15 to pass only that
    #   channel's voice messages; :clock to pass only the clock (timing
    #   clock, start / continue / stop, song position); :sysex to pass only
    #   SysEx; an Array of those for several (`[0, 9, :clock, :sysex]`); nil
    #   (default) passes every channel and system messages, SysEx included
    # @return [MIDI::Route, false] false if the route table is full
    def route(from, to, channel: nil)
      src = _check_source(from, "MIDI.route")
      dst = route_bit(to)
      raise ArgumentError, "MIDI.route: destination is not a registered transport" if dst == 0
      raise ArgumentError, "MIDI.route: source and destination are the same" if src == dst

      if channel.is_a?(Array)
        raise ArgumentError, "MIDI.route: channel must not be empty" if channel.empty?
        sel = 0
        channel.each { |c| sel |= _route_selection(c) }
        result = _route_add_sel(src, dst, sel)
      elsif channel.nil?
        result = _route_add(src, dst, ROUTE_ALL_CHANNELS)
      elsif channel == :sysex
        result = _route_add_sel(src, dst, ROUTE_SEL_SYSEX)
      else
        _route_selection(channel)   # Raises for a bad one
        result = _route_add(src, dst, channel == :clock ? ROUTE_CLOCK_ONLY : channel)
      end
      return false if result != 0
      _start_source(from, src)
      Route.new(from, to, channel)
    end

    # Internal: the selection bit of one channel: argument (0..15, :clock
    # or :sysex)
    def _route_selection(channel)
      return ROUTE_SEL_CLOCK if channel == :clock
      return ROUTE_SEL_SYSEX if channel == :sysex
      if channel.is_a?(Integer) && channel >= 0 && channel <= 15
        return 1 << channel
      end
      raise ArgumentError, "MIDI.route: channel must be 0..15, :clock or :sysex"
    end

    # Internal: a route's channel as MIDI.route takes it -- nil, 0..15,
    # :clock, :sysex or an Array of those -- from MIDI._route_get's channel
    # and selection
    def _route_channel(ch, sel)
      return :clock if ch == ROUTE_CLOCK_ONLY
      return ch if ch >= 0
      return nil if ch != ROUTE_SEVERAL || sel.nil?
      list = []
      c = 0
      while c < 16
        list << c if (sel & (1 << c)) != 0
        c += 1
      end
      list << :clock if (sel & ROUTE_SEL_CLOCK) != 0
      list << :sysex if (sel & ROUTE_SEL_SYSEX) != 0
      return :sysex if list.size == 1 && list[0] == :sysex
      list
    end

    # Stop forwarding from `from` to `to`, or everything from `from` when
    # `to` is omitted. Their filters go too; MIDI.on listeners stay.
    # @return [Integer] routes removed
    def unroute(from, to = nil)
      unfilter(from, to)
      dst = to.nil? ? ALL_TRANSPORTS : route_bit(to)
      _route_remove(route_bit(from), dst)
    end

    # Remove every route, filter and listener.
    def unroute_all
      _chain_drop(nil, nil) if $__midi_chains__.size > 0
      _route_clear
      $__midi_filters__ = {}
      $__midi_clock_handler__ = nil
    end

    # The transport-registry bit of a transport or of a MIDI::Device's
    # transport (0 if it has none). An Integer is taken as the bit itself.
    def route_bit(obj)
      return obj if obj.is_a?(Integer)
      transport = obj.respond_to?(:transport) ? obj.transport : obj
      transport.respond_to?(:transport_id) ? transport.transport_id : 0
    end

    # Internal: the bit of `from`, raising unless a route may start there.
    def _check_source(from, who)
      src = route_bit(from)
      if src == 0 || (src & _route_sources) == 0
        raise ArgumentError, "#{who}: source must be the USB-MIDI host / device, a UART transport, " \
                             "or a transport that forwards its own output (e.g. UI::Keys)"
      end
      src
    end

    # Internal: make sure something reads `from` now that a route or filter
    # starts there. C knows what reads a source: the input task for an input
    # source (after telling a transport that must be told, such as a UART, to
    # receive), nothing for one that pushes its own packets (UI::Keys, the
    # clock). Fails (-1) while nothing is connected; the input task starts
    # once a source reports it is.
    def _start_source(from, src)
      _route_start(src)
    end
  end

  # A route as MIDI.route returned it.
  class Route
    attr_reader :from, :to, :channel

    def initialize(from, to, channel)
      @from = from
      @to = to
      @channel = channel
    end

    # MIDI.filter on this route. Returns the block (for MIDI.unfilter).
    def filter(types: nil, channel: nil, overflow: :bypass, &block)
      MIDI.filter(@from, @to, types: types, channel: channel, overflow: overflow, &block)
    end

    # Remove this route's filters (the route stays).
    def unfilter(handler = nil)
      MIDI.unfilter(@from, @to, handler)
    end

    # Remove the route (and its filters).
    def unroute
      MIDI.unroute(@from, @to)
    end
  end
end
