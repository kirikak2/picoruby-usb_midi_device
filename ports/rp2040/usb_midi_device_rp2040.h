/*
 * PicoRuby USB-MIDI Device - RP2040 / RP2350 port entry points
 */

#ifndef PICORUBY_USB_MIDI_DEVICE_RP2040_H_
#define PICORUBY_USB_MIDI_DEVICE_RP2040_H_

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Report the host configuring the device, or going away, to
 * picoruby-midi_transport's registry (MIDI_TRANSPORT_EV_CONNECTED /
 * _DISCONNECTED), so routes made before a host plugged in start once it
 * does. Call it from thread context, as often as tud_task() runs. Does
 * nothing in a build without picoruby-midi_transport.
 */
void USB_MIDI_DEVICE_service(void);

#ifdef __cplusplus
}
#endif

#endif /* PICORUBY_USB_MIDI_DEVICE_RP2040_H_ */
