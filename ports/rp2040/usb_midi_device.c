/*
 * PicoRuby USB-MIDI Device - RP2040 / RP2350 port
 *
 * Unlike the ESP32 port, this gem does not run the USB stack here: the
 * application initialises TinyUSB and is the single caller of tud_task().
 * Its tusb_config.h must turn CFG_TUD_MIDI on. The descriptors are either
 *
 *   - this gem's (usb_descriptors.c, USB_MIDI_DEVICE_OWN_DESCRIPTORS=1, the
 *     default): the device is the MIDI interface (plus CDC if configured),
 *     with the identity in usb_midi_device_config.h; or
 *   - the application's (USB_MIDI_DEVICE_OWN_DESCRIPTORS=0): it puts a MIDI
 *     interface among its own (on an RP2350 board: next to its CDC serial
 *     console).
 *
 * Either way this file is the same. TinyUSB has no locking (OPT_OS_NONE),
 * so every TinyUSB call of this port runs inside tud_task(): in
 * tud_midi_rx_cb(), or in a function the VM queues there with TinyUSB's own
 * usbd_defer_func():
 *
 *   TX: VM -> tx ring -> (deferred) tud_midi_packet_write()
 *   RX: tud_midi_rx_cb() -> tud_midi_packet_read() -> rx ring -> VM
 *
 * usbd_defer_func() puts the call in the queue tud_task() empties, with the
 * USB interrupt off. Do not send from inside tud_task(): deferring there
 * would keep tud_task() going round until the queue is empty.
 *
 * The rings are guarded by disabling interrupts around each push and pop.
 * A packet the rx ring has no room for stays in TinyUSB's FIFO, which then
 * NAKs the host (backpressure rather than loss), and is fetched once the
 * VM has read some.
 *
 * Sending may also come from an interrupt handler (picoruby-midi's
 * MIDI_tick(): the clock, scheduled note offs). The rings disable
 * interrupts around each push and pop, and usbd_defer_func() is called
 * with in_isr = false, which masks the USB interrupt around the queue
 * write: right from thread context and from a handler below the USB
 * interrupt alike.
 *
 * The device is a transport in picoruby-midi_transport's registry, as on
 * ESP32: USB_MIDI_DEVICE_init() registers it, and USB_MIDI_DEVICE_service(),
 * called from thread context, reports the host configuring it or going
 * away. The application's build adds picoruby-midi_transport's include/.
 *
 * Without USB_MIDI_DEVICE_ENABLED this file is the stubs.
 */

#include "../../include/usb_midi_device_config.h"
#include "../../include/usb_midi_device.h"
#include "usb_midi_device_rp2040.h"

#include <string.h>

#include "midi_transport.h"   /* picoruby-midi_transport */

#if USB_MIDI_DEVICE_ENABLED

#include "pico/time.h"
#include "hardware/sync.h"
#include "tusb.h"
#include "device/usbd_pvt.h"   /* usbd_defer_func */

#if !CFG_TUD_MIDI
#error "USB_MIDI_DEVICE_ENABLED needs CFG_TUD_MIDI in the application's tusb_config.h"
#endif

/* Both rings hold whole 4-byte USB-MIDI packets. Power of 2. */
#define RX_PACKETS (USB_MIDI_DEVICE_RX_BUFFER_SIZE / 4)
#ifndef USB_MIDI_DEVICE_TX_PACKETS
#define USB_MIDI_DEVICE_TX_PACKETS 64
#endif
#define TX_PACKETS USB_MIDI_DEVICE_TX_PACKETS

typedef struct {
    uint32_t head, tail;   /* free-running */
} ring_t;

static uint8_t g_rx_data[RX_PACKETS][4];
static ring_t  g_rx;
static uint8_t g_tx_data[TX_PACKETS][4];
static ring_t  g_tx;

/* Diagnostics (USB_MIDI_DEVICE_get_stats) */
static volatile uint32_t s_midi_rx_pkts, s_midi_tx_ok, s_midi_tx_fail,
                         s_midi_tx_drop, s_tusb_task_ms;

static inline uint32_t uptime_ms(void)
{
    return to_ms_since_boot(get_absolute_time());
}

static bool ring_push(ring_t *r, uint8_t (*data)[4], uint32_t size, const uint8_t *packet)
{
    bool ok = false;
    uint32_t irq = save_and_disable_interrupts();
    if (r->head - r->tail < size) {
        memcpy(data[r->head % size], packet, 4);
        r->head++;
        ok = true;
    }
    restore_interrupts(irq);
    return ok;
}

static uint32_t ring_count(const ring_t *r)
{
    return r->head - r->tail;   /* one aligned read each: no lock needed */
}

/*--------------------------------------------------------------------+
 * Inside tud_task()
 *--------------------------------------------------------------------*/

/* TinyUSB still holds packets the rx ring had no room for */
static volatile bool s_rx_waiting;

/* Move what TinyUSB received into the rx ring while it has room */
static void rx_drain(void)
{
    uint8_t packet[4];
    while (ring_count(&g_rx) < RX_PACKETS && tud_midi_packet_read(packet)) {
        if (ring_push(&g_rx, g_rx_data, RX_PACKETS, packet)) {
            s_midi_rx_pkts++;
        }
    }
    s_rx_waiting = tud_midi_available() > 0;
}

/* Hand the tx ring to TinyUSB while its FIFO takes them. Only this pops,
 * so the packet at the tail stays put while it is being written. What the
 * FIFO cannot take waits for the next send. */
static void tx_drain(void)
{
    while (ring_count(&g_tx) > 0) {
        if (!tud_ready()) {
            /* Unplugged / not configured: nothing will take them */
            uint32_t irq = save_and_disable_interrupts();
            s_midi_tx_drop += g_tx.head - g_tx.tail;
            g_tx.tail = g_tx.head;
            restore_interrupts(irq);
            return;
        }
        if (!tud_midi_packet_write(g_tx_data[g_tx.tail % TX_PACKETS])) {
            s_midi_tx_fail++;
            return;
        }
        uint32_t irq = save_and_disable_interrupts();
        g_tx.tail++;
        restore_interrupts(irq);
        s_midi_tx_ok++;
    }
}

/* TinyUSB: MIDI data arrived from the host */
void tud_midi_rx_cb(uint8_t itf)
{
    (void)itf;
    s_tusb_task_ms = uptime_ms();
    rx_drain();
}

/* A call queued into tud_task() is pending (and since when). One at a
 * time: TinyUSB's event queue is 16 entries, shared with the USB
 * interrupt. A call the full queue dropped is queued again after
 * DEFER_RETRY_MS rather than leaving the flag up for good. */
#define DEFER_RETRY_MS 5
static volatile bool s_deferred;
static volatile uint32_t s_deferred_ms;

static void deferred_drain(void *param)
{
    (void)param;
    s_deferred = false;
    rx_drain();
    tx_drain();
}

/* Thread context, or a handler below the USB interrupt: have the next
 * tud_task() drain both rings. in_isr = false masks the USB interrupt
 * around the queue write, which is what both need. */
static void request_drain(void)
{
    uint32_t now = uptime_ms();
    if (s_deferred && now - s_deferred_ms < DEFER_RETRY_MS) return;
    s_deferred = true;
    s_deferred_ms = now;
    usbd_defer_func(deferred_drain, NULL, false);
}

/*--------------------------------------------------------------------+
 * Init / Start
 *--------------------------------------------------------------------*/

/*--------------------------------------------------------------------+
 * The device as a transport (picoruby-midi_transport), as on ESP32: a
 * packet source whose clock is measured
 *--------------------------------------------------------------------*/

static uint16_t g_bit;
static bool g_reported_connected;

static int t_send(void *ctx, uint8_t cable, uint8_t cin, uint8_t b1, uint8_t b2, uint8_t b3)
{
    (void)ctx;
    return USB_MIDI_DEVICE_send_packet(cable, cin, b1, b2, b3);
}
static int t_read(void *ctx, uint8_t *buf, size_t maxlen) { (void)ctx; return USB_MIDI_DEVICE_read_packet(buf, maxlen); }
static int t_avail(void *ctx) { (void)ctx; return USB_MIDI_DEVICE_bytes_available(); }
static bool t_connected(void *ctx) { (void)ctx; return USB_MIDI_DEVICE_connected(); }

static const midi_transport_ops_t s_ops = {
    .send_packet     = t_send,
    .read_bytes      = t_read,
    .bytes_available = t_avail,
    .is_connected    = t_connected,
    .transport_id    = MIDI_TRANSPORT_ID_USB,
};
static const midi_transport_t s_transport = { &s_ops, NULL };

uint16_t USB_MIDI_DEVICE_transport_bit(void)
{
    return g_bit;
}

void USB_MIDI_DEVICE_service(void)
{
    if (g_bit == 0) return;
    bool connected = USB_MIDI_DEVICE_connected();
    if (connected == g_reported_connected) return;
    g_reported_connected = connected;
    MIDI_transport_notify(g_bit, connected ? MIDI_TRANSPORT_EV_CONNECTED
                                           : MIDI_TRANSPORT_EV_DISCONNECTED);
}

int USB_MIDI_DEVICE_init(void)
{
    if (g_bit == 0) {
        g_bit = MIDI_transport_register_with(&s_transport,
                                             MIDI_TRANSPORT_F_PACKET_SOURCE | MIDI_TRANSPORT_F_TRACK_CLOCK);
    }
    return 0;   /* the rings are static; the USB stack is the application's */
}

int USB_MIDI_DEVICE_start(void)
{
    return 0;   /* the application started TinyUSB, MIDI interface included */
}

int USB_MIDI_DEVICE_set_cdc_rx_callback(usb_midi_device_cdc_rx_cb_t callback,
                                        void *arg)
{
    (void)callback; (void)arg;
    return -1;   /* any CDC interface is the application's */
}

/*--------------------------------------------------------------------+
 * Status
 *--------------------------------------------------------------------*/

bool USB_MIDI_DEVICE_connected(void)
{
    return tud_ready() && tud_midi_mounted();
}

/*--------------------------------------------------------------------+
 * TX (thread context)
 *--------------------------------------------------------------------*/

int USB_MIDI_DEVICE_send_packet(uint8_t cable, uint8_t cin,
                                uint8_t midi1, uint8_t midi2, uint8_t midi3)
{
    if (!USB_MIDI_DEVICE_connected()) {
        s_midi_tx_drop++;
        return -1;
    }
    uint8_t packet[4] = {
        (uint8_t)((cable << 4) | (cin & 0x0F)), midi1, midi2, midi3
    };
    bool ok = ring_push(&g_tx, g_tx_data, TX_PACKETS, packet);
    request_drain();   /* also what an earlier full FIFO left */
    if (!ok) {
        s_midi_tx_drop++;
        return -1;
    }
    return 0;
}

/*--------------------------------------------------------------------+
 * RX: ring buffer API (thread context)
 *--------------------------------------------------------------------*/

int USB_MIDI_DEVICE_bytes_available(void)
{
    return (int)(ring_count(&g_rx) * 4);
}

int USB_MIDI_DEVICE_read_packet(uint8_t *out_buffer, size_t max_len)
{
    if (out_buffer == NULL || max_len < 4) return 0;
    size_t n = 0;
    uint32_t irq = save_and_disable_interrupts();
    while (n + 4 <= max_len && g_rx.head != g_rx.tail) {
        memcpy(out_buffer + n, g_rx_data[g_rx.tail % RX_PACKETS], 4);
        g_rx.tail++;
        n += 4;
    }
    restore_interrupts(irq);
    if (n > 0 && s_rx_waiting) request_drain();   /* room for what TinyUSB holds */
    return (int)n;
}

void USB_MIDI_DEVICE_push_rx_packet(const uint8_t *packet)
{
    if (packet == NULL) return;
    ring_push(&g_rx, g_rx_data, RX_PACKETS, packet);
}

/*--------------------------------------------------------------------+
 * Diagnostics
 *--------------------------------------------------------------------*/

void USB_MIDI_DEVICE_get_stats(usb_midi_device_stats_t *out)
{
    if (out == NULL) return;
    memset(out, 0, sizeof(*out));
    out->mounted   = tud_mounted();
    out->suspended = tud_suspended();
    out->tx_queue_waiting = ring_count(&g_tx);
    out->midi_rx_pkts = s_midi_rx_pkts;
    out->midi_tx_ok   = s_midi_tx_ok;
    out->midi_tx_fail = s_midi_tx_fail;
    out->midi_tx_drop = s_midi_tx_drop;
    out->tusb_task_ms = s_tusb_task_ms;
}

#else /* !USB_MIDI_DEVICE_ENABLED */

/*--------------------------------------------------------------------+
 * Stubs for builds without the MIDI interface
 *--------------------------------------------------------------------*/

int  USB_MIDI_DEVICE_init(void)                                          { return -1; }
int  USB_MIDI_DEVICE_start(void)                                         { return -1; }
bool USB_MIDI_DEVICE_connected(void)                                     { return false; }
int  USB_MIDI_DEVICE_send_packet(uint8_t c, uint8_t ci,
                                  uint8_t m1, uint8_t m2, uint8_t m3)   { return -1; }
int  USB_MIDI_DEVICE_bytes_available(void)                               { return 0; }
int  USB_MIDI_DEVICE_read_packet(uint8_t *b, size_t l)                   { return 0; }
void USB_MIDI_DEVICE_push_rx_packet(const uint8_t *p)                   {}
void USB_MIDI_DEVICE_get_stats(usb_midi_device_stats_t *out)
{
    if (out) memset(out, 0, sizeof(*out));
}
int  USB_MIDI_DEVICE_set_cdc_rx_callback(usb_midi_device_cdc_rx_cb_t cb,
                                          void *arg)                     { return -1; }
uint16_t USB_MIDI_DEVICE_transport_bit(void)                             { return 0; }
void USB_MIDI_DEVICE_service(void)                                       {}

#endif /* USB_MIDI_DEVICE_ENABLED */
