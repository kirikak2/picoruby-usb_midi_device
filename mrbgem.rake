MRuby::Gem::Specification.new('picoruby-usb_midi_device') do |spec|
  spec.license = 'MIT'
  spec.author  = 'Toshio Maki'
  spec.summary = 'USB-MIDI Device transport layer'
  spec.require_name = 'usb_midi_device'
  spec.add_dependency 'picoruby-machine'
  # The transport registry the ESP32 port registers in (midi_transport.h)
  spec.add_dependency 'picoruby-midi_transport', github: 'kirikak2/picoruby-midi_transport'
end
