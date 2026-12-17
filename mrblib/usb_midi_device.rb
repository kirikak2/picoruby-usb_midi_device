# USB-MIDI Device transport layer
#
# Provides low-level USB MIDI communication when the board acts as a USB MIDI
# device (ESP32-S3 / -P4, RP2040 / RP2350).
# Use picoruby-midi for high-level MIDI operations, or make this a
# picoruby-midibase transport (mrblib_midibase/, see the README).
#
class USB_MIDI_DEVICE
  def self.instance
    $__usb_midi_device_instance__ = new if $__usb_midi_device_instance__.nil?
    $__usb_midi_device_instance__
  end

  def initialize
    _init
  end

  # Its bit in the transport registry (picoruby-midi_transport), what
  # picoruby-midi routes by: whichever was free when the device first
  # initialized (no bit is reserved); 0 before
  def transport_id
    _transport_bit
  end

  # Returns true when host PC has enumerated this device.
  def connected?
    _connected
  end

  # Send a USB-MIDI packet (device → host, MIDI IN jack on host side).
  # @param cable [Integer] Cable number (0-15)
  # @param cin   [Integer] Code Index Number (CIN_* constants)
  # @param midi1 [Integer] First MIDI byte
  # @param midi2 [Integer] Second MIDI byte
  # @param midi3 [Integer] Third MIDI byte
  # @return [Integer] 0 on success, -1 on error
  def send_packet(cable, cin, midi1, midi2, midi3)
    _send_packet(cable, cin, midi1, midi2, midi3)
  end

  # Get number of bytes available from host (host → device, MIDI OUT jack).
  def bytes_available
    _bytes_available
  end

  # Read available MIDI packets from host.
  # Returns binary String containing 4-byte USB-MIDI packets, or nil if none.
  def read_available
    _read_available
  end
end
