#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "xsdk/kernel.h"
#include "xsdk/plugin.h"
#include "bt_opus.h"

// Bluetooth over USB for the dashboard, stage 1: a plugin (docs/GUIDE.md, "Plugins") that hooks into the kernel's USB stack as
// a class driver, claims the Bluetooth dongle the user chose in the dashboard's settings, and talks HCI to it: it reads the
// dongle's descriptors, resets it, and asks for its address and version. Nothing more yet; pairing and the controllers
// follow once this runs on the console.
//
// The kernel side is the USB stack of retail kernel 17559 as another project's reverse engineering describes it
// (Jacckii/Xbox360-Series-Controllers-Native, docs/INTERNALS.md and xbox360/usbd.h, cited as xcn:): a runtime list of class
// drivers that Usbd walks when a device is plugged in, a driver's callbacks and transfers' completions running on Usbd's DPC,
// and Usbd taking no locks, so everything that touches it runs there too. This file takes those facts, not that code. None
// is checked against the kernel here but by the guard at the start, which refuses to hook anything on a kernel that
// doesn't look as the facts say; every step goes to the log.
//
// The thread owns the files and the log; the callbacks, which run in a DPC, may not touch either, so they leave records in a
// ring that the thread writes out.

#define FOLDER "\\Device\\Harddisk0\\Partition1\\PeerPressure\\Metrodash\\"
static const char LOG_PATH[] = FOLDER "logs\\bluetooth.log";
// The last start's log, kept at the next: after a freeze, what the plugin did before it.
static const char OLD_LOG_PATH[] = FOLDER "logs\\bluetooth.old.log";
static const char LOG_FOLDER[] = FOLDER "logs";
// Its presence, the dashboard's setting, stops the log.
static const char NOLOG_PATH[] = FOLDER "nolog.txt";
static volatile bool no_log;
#define xsdk_plugin_log(...) (no_log ? (void)0 : xsdk_plugin_log(__VA_ARGS__))
// What the dashboard asks of the plugin: "enabled=1" and "device=0A12:0001", the dongle it chose.
static const char CONFIG_PATH[] = FOLDER "bluetooth.txt";
// What the plugin tells the dashboard: lines of "key=value".
static const char STATUS_PATH[] = FOLDER "bluetooth.status";
// Its presence unloads the plugin.
static const char UNLOAD_PATH[] = FOLDER "bluetooth_unload.txt";
// Its presence, made by the dashboard, starts a search for Bluetooth devices nearby.
static const char SCAN_PATH[] = FOLDER "bluetooth_scan.txt";
// Its content, the address of a controller found by the search, is the one to pair with and connect to.
static const char PAIR_PATH[] = FOLDER "bluetooth_pair.txt";
// The controllers that were paired, and their link keys.
static const char KEYS_PATH[] = FOLDER "bluetooth_keys.txt";
// Its presence runs the probe of the input functions (reads, and one write of a word to itself), for getting controllers into games.
static const char PROBE_PATH[] = FOLDER "bluetooth_probe.txt";
// Its presence is "auto-connect": the plugin searches by itself, pairs with any controller it finds.
static const char AUTO_PATH[] = FOLDER "bluetooth_auto.txt";
// Its presence has the plugin let every controller go, as a console turning off does: they turn off.
static const char QUIET_PATH[] = FOLDER "bluetooth_quiet.txt";
// Its content, "<address> <length>" in hex (one per line), has the plugin write that kernel memory to the log, as words.
static const char DUMP_PATH[] = FOLDER "bluetooth_dump.txt";
// Its presence, made by the dashboard, has the plugin start over: the dongle is reset and every link let go.
static const char RESTART_PATH[] = FOLDER "bluetooth_restart.txt";
// Its presence, made by the dashboard when the user has chosen a dongle, asks the kernel to offer the plugged-in dongle again.
static const char RESCAN_PATH[] = FOLDER "bluetooth_rescan.txt";
// Made by the dashboard before it loads the plugin and removed by the plugin once it has run well for a while: if it is
// still there at the next start, the last one didn't, and the dashboard turns Bluetooth off.
static const char TRIES_PATH[] = FOLDER "bluetooth.tries";
// Its presence asks the kernel to offer a parked Sony controller again, so that the probe logs its descriptors.
static const char USBPROBE_PATH[] = FOLDER "bluetooth_usbprobe.txt";
// Its presence at load turns the detailed log on.
static const char AUDIOPROBE_PATH[] = FOLDER "bluetooth_audioprobe.txt";
static const char NOAUDIO_PATH[] = FOLDER "bluetooth_noaudio.txt";
// The pad's speaker is on while this file is there (the dashboard's setting).
static const char SPEAKER_PATH[] = FOLDER "bluetooth_speaker.txt";
// The volume the touchpad has set, 0 to 10, for the pad's speaker, and the same for what is plugged into its jack: each
// keeps its own.
static const char VOLUME_PATH[] = FOLDER "bluetooth_volume.txt";
static const char HEADPHONE_VOLUME_PATH[] = FOLDER "bluetooth_volume_headphones.txt";
// The controllers' lights as the dashboard's settings have them, "<address> <colour> <brightness>" a line; and the file the
// dashboard makes to have that read again.
static const char LIGHTS_PATH[] = FOLDER "bluetooth_lights.txt";
static const char RELIGHT_PATH[] = FOLDER "bluetooth_relight.txt";
// A USB headset's volume, 0 to 10, as a DualSense's touchpad has set it.
static const char HEADSET_VOLUME_PATH[] = FOLDER "bluetooth_volume_headset.txt";
static const char DEBUG_PATH[] = FOLDER "bluetooth_debug.txt";

enum {
	// Kernel 17559's: Usbd's list of class drivers, the console's own wireless controller driver (whose flags word is
	// copied), and Usbd's DPC, whose byte 3 is the processor it runs on, plus one (xcn:xbox360/usbd.h).
	K_DRIVER_LIST = 0x801A8048,
	K_WGC_DRIVER = 0x80172598,
	K_USBD_DPC = 0x801721D0,
	// Words of the kernel's code that must be as the facts say before anything is linked (xcn:xbox360/xa_plugin.c).
	K_GUARD_A = 0x800D6184,
	K_GUARD_B = 0x800D618C,
	POLL_MS = 100,
	// Whether the unload file unloads the plugin. It doesn't: an unload with a dongle held crashed the console afterwards.
	UNLOAD_ENABLED = 0,
	// Whether turning Bluetooth off makes the plugin let go of the dongle. It doesn't, for the same reason.
	RELEASE_ENABLED = 0,
	// The dongle must have run well this many polls for the plugin to count itself healthy.
	HEALTHY_POLLS = 80,
	RING_SIZE = 32,
	SEEN_MAX = 8,
	USBD_TYPE_INTERRUPT = 3,
	STATUS_CANCELLED = (int32_t)0xC0000120,
	DESCRIPTOR_MAX = 255,
};

// ---- the kernel's side: DPCs and Usbd (ordinals and layouts: xcn:xbox360/usbd.h)

typedef struct Kdpc {
	uint16_t type;
	uint8_t inserted;
	uint8_t target_processor;
	void *flink, *blink;
	void (*routine)(struct Kdpc *dpc, void *context, void *arg1, void *arg2);
	void *context, *arg1, *arg2;
} Kdpc;
_Static_assert(sizeof(Kdpc) == 0x1C, "a DPC is 0x1C bytes");

// A transfer block: UsbdOpen*Endpoint fills endpoint, and before each queue it is copied to saved_endpoint.
typedef struct {
	uint32_t endpoint;
	void *callback;
	uint32_t saved_endpoint;
	uint32_t cancel_link;
	uint8_t flags;
	uint8_t state;
	uint8_t controller_index;
	uint8_t endpoint_index;
	void *buffer;
	uint32_t length;
} Transfer;
_Static_assert(sizeof(Transfer) == 0x1C, "a transfer block is 0x1C bytes");

// A control transfer: the setup packet's 16-bit fields are stored byte-swapped.
typedef struct {
	Transfer t;
	uint8_t reserved[4];
	uint8_t request_type;
	uint8_t request;
	uint16_t value;
	uint16_t index;
	uint16_t length;
} Control;
_Static_assert(sizeof(Control) == 0x28, "a control transfer is 0x28 bytes");

// An entry in Usbd's list of class drivers.
typedef struct Driver {
	struct Driver *flink, *blink;
	uint32_t flags;
	void (*add_device)(void *node);
	void (*remove_device)(void *node);
	uint32_t (*match)(const uint8_t *interface_descriptor, const uint8_t *device_descriptor, struct Driver *self);
	void (*after_add)(void *node, uint32_t one, void *context);
} Driver;
_Static_assert(sizeof(Driver) == 0x1C, "a class driver entry is 0x1C bytes");

void KeInitializeDpc(Kdpc *dpc, void *routine, void *context);
uint32_t KeInsertQueueDpc(Kdpc *dpc, void *arg1, void *arg2);
void UsbdAddDeviceComplete(void *node, int32_t status);
void UsbdCancelAsyncTransfer(void *transfer);
int32_t UsbdOpenDefaultEndpoint(void *node, Control *control);
int32_t UsbdOpenEndpoint(void *node, int32_t type, int32_t address, int32_t max_packet, int32_t interval, Transfer *transfer);
void UsbdQueueAsyncTransfer(void *node, void *transfer);
void UsbdQueueCloseDefaultEndpoint(void *node, void *transfer);
void UsbdQueueCloseEndpoint(void *node, void *transfer);
void UsbdRemoveDeviceComplete(void *node);
void UsbdResetDevice(void *node, uint32_t reenumerate);
const uint8_t *UsbdGetDeviceDescriptor(void *node);

#define BARRIER() __asm__ volatile("sync" ::: "memory")

// ---- what the callbacks leave for the thread

enum { REC_NOTE, REC_DESCRIPTOR, REC_EVENT, REC_CONFIG, REC_BDADDR, REC_VERSION, REC_L2CAP_IN, REC_L2CAP_OUT, REC_USBPROBE, REC_AUDIODESC };

typedef struct {
	uint8_t kind;
	uint8_t length;
	const char *text;
	int32_t a, b;
	uint32_t at;
	uint8_t data[64];
} Record;

static Record ring[RING_SIZE];
static volatile uint32_t ring_head, ring_tail;
// The packet by packet log, and the running counts: only when bluetooth_debug.txt is beside the plugin at load. Each line is a file
// opened and appended on the hard disk, and doing that every few seconds made the dashboard stutter.
static volatile uint32_t verbose_log;
static volatile uint32_t audio_probe, audio_wanted;

static uint64_t read_timebase(void);

// Tenths of a second since the console started (the timebase runs at 49.875 MHz).
static uint32_t now_tenths(void)
{
	return (uint32_t)(read_timebase() >> 10) / 4871u;
}

// Called in the DPC, the one writer; a full ring drops the newest.
static void rec_push(uint8_t kind, const char *text, int32_t a, int32_t b, const uint8_t *data, uint32_t length)
{
	if (!verbose_log && (kind == REC_EVENT || kind == REC_L2CAP_IN || kind == REC_L2CAP_OUT || kind == REC_CONFIG || kind == REC_DESCRIPTOR ||
			kind == REC_USBPROBE))
		return;
	const uint32_t head = ring_head;
	if (((head + 1) % RING_SIZE) == ring_tail)
		return;
	Record *const r = &ring[head];
	r->kind = kind;
	r->at = now_tenths();
	r->text = text;
	r->a = a;
	r->b = b;
	if (length > sizeof r->data)
		length = sizeof r->data;
	for (uint32_t i = 0; i < length; i++)
		r->data[i] = data[i];
	r->length = (uint8_t)length;
	BARRIER();
	ring_head = (head + 1) % RING_SIZE;
}

// The Bluetooth devices the kernel offered to the class driver: what the dashboard lists for the user to choose from.
typedef struct {
	uint16_t vid, pid;
} Seen;
static Seen seen[SEEN_MAX];
static volatile uint32_t seen_count;

static void seen_add(uint16_t vid, uint16_t pid)
{
	for (uint32_t i = 0; i < seen_count; i++)
		if (seen[i].vid == vid && seen[i].pid == pid)
			return;
	if (seen_count < SEEN_MAX) {
		seen[seen_count].vid = vid;
		seen[seen_count].pid = pid;
		BARRIER();
		seen_count++;
	}
}

// ---- the claimed device, all of it driven from the DPC

enum { DEV_NONE, DEV_CLAIMING, DEV_SETUP, DEV_RESETTING, DEV_READY, DEV_FAILED, DEV_CLOSING };
static volatile uint32_t dev_state = DEV_NONE;
static const char *const dev_state_names[] = { "no dongle claimed", "claiming the dongle", "reading the dongle's setup",
	"resetting the dongle", "ready", "failed", "letting go of the dongle" };

enum { STEP_CONFIG_HEADER, STEP_CONFIG_FULL, STEP_SET_CONFIG, STEP_RUN };

// What the dashboard chose, set by the thread: the dongle, and whether Bluetooth is on at all. Off, the driver stays linked
// but takes nothing, and lets go of a dongle it holds.
static volatile uint16_t chosen_vid, chosen_pid;
static volatile uint32_t enabled_flag, auto_flag;

static void *volatile node_in_use;
static Control control __attribute__((aligned(16)));
static Transfer interrupt_in __attribute__((aligned(16)));
static Transfer closer_interrupt __attribute__((aligned(16)));
static Transfer closer_control __attribute__((aligned(16)));
// The data pipes (bulk): ACL packets, which carry L2CAP, in on 0x82 and out on 0x02.
static Transfer bulk_in __attribute__((aligned(16)));
static Transfer bulk_out __attribute__((aligned(16)));
static Transfer closer_bulk_in __attribute__((aligned(16)));
static Transfer closer_bulk_out __attribute__((aligned(16)));
static uint8_t acl_in_buffer[0x1000] __attribute__((aligned(0x1000)));
static uint8_t acl_out_buffer[0x1000] __attribute__((aligned(0x1000)));
static volatile uint32_t bulk_in_open, bulk_out_open, bulk_in_pending, bulk_out_pending;
static long on_acl_in(Transfer *t, long status);
static long on_acl_out(Transfer *t, long status);
// Each transfer's data: IN buffers are page aligned and fit one EHCI descriptor (xcn:docs/INTERNALS.md).
static uint8_t control_buffer[0x1000] __attribute__((aligned(0x1000)));
static uint8_t event_buffer[0x1000] __attribute__((aligned(0x1000)));
static volatile uint32_t step, control_busy, interrupt_pending, interrupt_open, control_open, cancel_sent, close_phase;
static volatile uint32_t event_errors;
// The commands waiting to go down the control pipe: one is outstanding at a time, until its Command Status or Command Complete.
enum { CMD_QUEUE = 16, CMD_PARAMS = 24 };
typedef struct {
	uint16_t opcode;
	uint8_t length;
	uint8_t params[CMD_PARAMS];
} Command;
static Command cmd_queue[CMD_QUEUE];
static volatile uint32_t cmd_head, cmd_tail, cmd_in_flight;
// An event being put together: its length is in its second byte, and it is cut at the transfer's 16 bytes.
static uint8_t event_whole[260];
static uint32_t event_have, event_total;
static uint8_t configuration_value = 1;

static long on_control_done(Transfer *t, long status);
static long on_event(Transfer *t, long status);
static long on_close_done(Transfer *t, long status);

static void control_submit(uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length, void *buffer)
{
	control.t.saved_endpoint = control.t.endpoint;
	control.t.callback = (void *)on_control_done;
	control.t.flags = 1;
	control.t.state = 0;
	control.t.buffer = length ? buffer : NULL;
	control.t.length = length;
	control.request_type = type;
	control.request = request;
	control.value = __builtin_bswap16(value);
	control.index = __builtin_bswap16(index);
	control.length = __builtin_bswap16(length);
	control_busy = 1;
	UsbdQueueAsyncTransfer(node_in_use, &control);
}

// An HCI command goes down the control pipe as a class request (Bluetooth core spec vol 4, part B).
static void cmd_pump(void)
{
	if (control_busy || cmd_in_flight || cmd_head == cmd_tail || !node_in_use || dev_state == DEV_CLOSING)
		return;
	const Command *const c = &cmd_queue[cmd_tail];
	control_buffer[0] = (uint8_t)c->opcode;
	control_buffer[1] = (uint8_t)(c->opcode >> 8);
	control_buffer[2] = c->length;
	for (uint32_t i = 0; i < c->length; i++)
		control_buffer[3 + i] = c->params[i];
	const uint32_t total = 3u + c->length;
	cmd_tail = (cmd_tail + 1) % CMD_QUEUE;
	cmd_in_flight = 1;
	control_submit(0x20, 0, 0, 0, (uint16_t)total, control_buffer);
}

static void hci_send(uint16_t opcode, const uint8_t *params, uint32_t length)
{
	if ((cmd_head + 1) % CMD_QUEUE == cmd_tail) {
		rec_push(REC_NOTE, "the command queue was full; dropped opcode", opcode, 0, NULL, 0);
		return;
	}
	Command *const c = &cmd_queue[cmd_head];
	c->opcode = opcode;
	c->length = (uint8_t)(length < CMD_PARAMS ? length : CMD_PARAMS);
	for (uint32_t i = 0; i < c->length; i++)
		c->params[i] = params[i];
	cmd_head = (cmd_head + 1) % CMD_QUEUE;
	cmd_pump();
}

static void interrupt_queue(void)
{
	for (uint32_t i = 0; i < 64; i++)
		event_buffer[i] = 0;
	interrupt_in.saved_endpoint = interrupt_in.endpoint;
	interrupt_in.callback = (void *)on_event;
	interrupt_in.flags = 1;
	interrupt_in.state = 0;
	interrupt_in.buffer = event_buffer;
	interrupt_in.length = 16;
	interrupt_pending = 1;
	UsbdQueueAsyncTransfer(node_in_use, &interrupt_in);
}

// Lets go of the device a step at a time; each callback that ends something comes back here.
static void close_step(void)
{
	void *const node = node_in_use;
	if (!node)
		return;
	if (control_busy || interrupt_pending || bulk_in_pending || bulk_out_pending) {
		if (!cancel_sent) {
			cancel_sent = 1;
			if (interrupt_pending)
				UsbdCancelAsyncTransfer(&interrupt_in);
			if (bulk_in_pending)
				UsbdCancelAsyncTransfer(&bulk_in);
			if (bulk_out_pending)
				UsbdCancelAsyncTransfer(&bulk_out);
		}
		return;
	}
	// A block of its own for each close: Usbd may touch a block after its completion callback has run, so one block that
	// is queued again from inside its own callback could be written to under the next close.
	if (close_phase == 0) {
		close_phase = 1;
		if (interrupt_open) {
			interrupt_open = 0;
			closer_interrupt.callback = (void *)on_close_done;
			closer_interrupt.flags = 1;
			closer_interrupt.state = 0;
			closer_interrupt.saved_endpoint = interrupt_in.endpoint;
			UsbdQueueCloseEndpoint(node, &closer_interrupt);
			return;
		}
	}
	if (close_phase == 1) {
		close_phase = 2;
		if (bulk_in_open) {
			bulk_in_open = 0;
			closer_bulk_in.callback = (void *)on_close_done;
			closer_bulk_in.flags = 1;
			closer_bulk_in.state = 0;
			closer_bulk_in.saved_endpoint = bulk_in.endpoint;
			UsbdQueueCloseEndpoint(node, &closer_bulk_in);
			return;
		}
	}
	if (close_phase == 2) {
		close_phase = 3;
		if (bulk_out_open) {
			bulk_out_open = 0;
			closer_bulk_out.callback = (void *)on_close_done;
			closer_bulk_out.flags = 1;
			closer_bulk_out.state = 0;
			closer_bulk_out.saved_endpoint = bulk_out.endpoint;
			UsbdQueueCloseEndpoint(node, &closer_bulk_out);
			return;
		}
	}
	if (close_phase == 3) {
		close_phase = 4;
		if (control_open) {
			control_open = 0;
			closer_control.callback = (void *)on_close_done;
			closer_control.flags = 1;
			closer_control.state = 0;
			closer_control.saved_endpoint = control.t.endpoint;
			UsbdQueueCloseDefaultEndpoint(node, &closer_control);
			return;
		}
	}
	if (close_phase == 4) {
		close_phase = 5;
		node_in_use = NULL;
		UsbdRemoveDeviceComplete(node);
		rec_push(REC_NOTE, "the dongle was let go", 0, 0, NULL, 0);
		dev_state = DEV_NONE;
	}
}

static long on_close_done(Transfer *t, long status)
{
	(void)t;
	(void)status;
	close_step();
	return 0;
}

static void drop_all_links(void);

static void begin_close(void)
{
	if (!node_in_use || dev_state == DEV_CLOSING)
		return;
	dev_state = DEV_CLOSING;
	drop_all_links();
	cancel_sent = 0;
	close_phase = 0;
	close_step();
}

enum { OP_READ_SCAN_ENABLE = 0x0C19 };
enum { OP_RESET = 0x0C03, OP_READ_VERSION = 0x1001, OP_READ_BD_ADDR = 0x1009, OP_INQUIRY = 0x0401, OP_REMOTE_NAME = 0x0419 };

// ---- the search: an inquiry finds the devices that answer, and then each is asked its name
enum { FOUND_MAX = 8, NAME_MAX = 32 };
enum { SCAN_IDLE, SCAN_SEARCHING, SCAN_NAMING, SCAN_DONE };

typedef struct {
	uint8_t address[6];
	uint8_t class_of_device[3];
	uint8_t page_scan_mode;
	uint8_t clock_offset[2];
	// 0 not asked yet, 1 asked, 2 answered (or not going to).
	uint8_t name_state;
	char name[NAME_MAX];
} Found;
static Found found[FOUND_MAX];
static volatile uint32_t found_count;
static volatile uint32_t scan_state = SCAN_IDLE;

static bool any_link_busy(void);

static void ask_next_name(void)
{
	if (any_link_busy()) {
		scan_state = SCAN_DONE;
		return;
	}
	for (uint32_t i = 0; i < found_count; i++) {
		if (found[i].name_state != 0)
			continue;
		found[i].name_state = 1;
		uint8_t params[10];
		for (uint32_t k = 0; k < 6; k++)
			params[k] = found[i].address[k];
		params[6] = found[i].page_scan_mode;
		params[7] = 0;
		// The clock offset from the inquiry, with its valid bit.
		params[8] = found[i].clock_offset[0];
		params[9] = (uint8_t)(found[i].clock_offset[1] | 0x80);
		scan_state = SCAN_NAMING;
		hci_send(OP_REMOTE_NAME, params, 10);
		return;
	}
	scan_state = SCAN_DONE;
}

static Found *find_found(const uint8_t *address)
{
	for (uint32_t i = 0; i < found_count; i++) {
		uint32_t same = 1;
		for (uint32_t k = 0; k < 6; k++)
			if (found[i].address[k] != address[k])
				same = 0;
		if (same)
			return &found[i];
	}
	return NULL;
}

// Events other than the answers to the commands of the dongle's setup: the search's.
static void on_search_event(const uint8_t *e)
{
	switch (e[0]) {
	case 0x0F:
		// Command Status: the status, the commands the dongle takes, the opcode. A refusal ends the search or the name asked.
		if (e[2] != 0) {
			rec_push(REC_NOTE, "a command was refused, HCI status", e[2], (int32_t)(e[4] | e[5] << 8), NULL, 0);
			const uint16_t opcode = (uint16_t)(e[4] | e[5] << 8);
			if (opcode == OP_INQUIRY)
				scan_state = SCAN_DONE;
			else if (opcode == OP_REMOTE_NAME)
				ask_next_name();
		}
		break;
	case 0x02: {
		// Inquiry Result: a count, then for each device its address, a mode, two reserved bytes, its class and a clock offset.
		const uint32_t n = e[2];
		for (uint32_t i = 0; i < n && 3 + (i + 1) * 14 <= (uint32_t)e[1] + 2u; i++) {
			const uint8_t *const r = e + 3 + i * 14;
			if (find_found(r) || found_count >= FOUND_MAX)
				continue;
			Found *const f = &found[found_count];
			for (uint32_t k = 0; k < 6; k++)
				f->address[k] = r[k];
			f->page_scan_mode = r[6];
			for (uint32_t k = 0; k < 3; k++)
				f->class_of_device[k] = r[9 + k];
			f->clock_offset[0] = r[12];
			f->clock_offset[1] = r[13];
			f->name_state = 0;
			f->name[0] = 0;
			BARRIER();
			found_count++;
		}
		break;
	}
	case 0x01:
		// Inquiry Complete: the names are asked for, one at a time.
		ask_next_name();
		break;
	case 0x07: {
		// Remote Name Request Complete: the status, the address, the name.
		Found *const f = find_found(e + 3);
		if (f) {
			uint32_t n = 0;
			if (e[2] == 0) {
				for (; n + 1 < NAME_MAX && n < (uint32_t)e[1] - 7u && e[9 + n] != 0; n++)
					f->name[n] = (e[9 + n] >= 0x20 && e[9 + n] < 0x7F && e[9 + n] != '|') ? (char)e[9 + n] : '?';
			}
			f->name[n] = 0;
			f->name_state = 2;
		}
		ask_next_name();
		break;
	}
	default:
		break;
	}
}

// ---- links, pairing and L2CAP: the controllers
enum {
	OP_CREATE_CONNECTION = 0x0405, OP_DISCONNECT = 0x0406, OP_ACCEPT_CONNECTION = 0x0409, OP_REJECT_CONNECTION = 0x040A,
	OP_LINK_KEY_REPLY = 0x040B, OP_LINK_KEY_NEGATIVE = 0x040C, OP_PIN_REPLY = 0x040D, OP_AUTH_REQUESTED = 0x0411,
	OP_SET_ENCRYPTION = 0x0413, OP_IO_CAPABILITY_REPLY = 0x042B, OP_USER_CONFIRM_REPLY = 0x042C,
	OP_SET_EVENT_MASK = 0x0C01, OP_WRITE_SCAN_ENABLE = 0x0C1A, OP_WRITE_SSP_MODE = 0x0C56,
	OP_WRITE_PAGE_SCAN_ACTIVITY = 0x081C, OP_WRITE_PAGE_SCAN_TYPE = 0x0C47,
};
enum { LINK_MAX = 4, KEY_MAX = 8, ACL_QUEUE = 16, ACL_PACKET = 440 };
enum { LK_FREE, LK_CONNECTING, LK_ACL, LK_AUTH, LK_ENCRYPT, LK_L2CAP, LK_CONNECTED };
enum { CH_NONE, CH_CONN_SENT, CH_CONFIG, CH_OPEN };
enum { PSM_SDP = 0x01, PSM_CONTROL = 0x11, PSM_INTERRUPT = 0x13 };

// The link keys of the controllers that were paired: kept in a file, so that they connect by themselves afterwards.
typedef struct {
	uint8_t used;
	uint8_t address[6];
	uint8_t key[16];
	char name[NAME_MAX];
} KeyEntry;
static KeyEntry keys[KEY_MAX];
static volatile uint32_t keys_dirty;

typedef struct {
	uint8_t state, cfg_in, cfg_out;
	uint16_t local, remote;
} Channel;

// A connection to a controller: its radio link, and the two channels a Bluetooth gamepad uses (control 0x11, interrupt 0x13).
typedef struct {
	uint8_t stage, outgoing;
	uint16_t handle;
	uint8_t address[6];
	char name[NAME_MAX];
	Channel ch[3];
	uint32_t reports;
	uint8_t auth_tries, retry, master;
	// 1 while the controller is given time to start the authentication itself; 2 when the host is to start it.
	uint8_t auth_defer;
	// The last input report: four sticks, three bytes of buttons, two triggers.
	uint8_t pad[9];
	// A DualSense: 1 once known; whether its full reports (0x31) have begun; how many times the switch to them was asked.
	uint8_t ds5, ds5_full, ds5_requests, ds5_lit;
	// Whether its touchpad was clicked in the report before.
	uint8_t pad_click;
	// A DualSense with headphones in its jack (read from its full reports).
	uint8_t headphones;
} Link;
static Link links[LINK_MAX];

// What the dashboard reads each frame, straight from memory: its address is in the status file. The last report of each controller.
typedef struct {
	uint32_t magic;
	volatile uint32_t sequence;
	volatile uint8_t connected[LINK_MAX];
	volatile uint8_t pad[LINK_MAX][9];
	// What the dashboard asks of the motors, written by it: the strong (left) and the weak (right) one, 0 to 255, for each controller.
	volatile uint8_t rumble[LINK_MAX][2];
	// Not used any more (always 0xFF): kept so that what follows it stays where the dashboard looks.
	volatile uint8_t primary;
	// Set by the dashboard while its controller test is open: the PS button doesn't open the Guide then.
	volatile uint8_t guide_block;
} Shared;
static Shared shared = { .magic = 0x50414431, .primary = 0xFF };
// The slots (of the four) that USB controllers hold: the Bluetooth links keep out of them.
static volatile uint8_t usb_used[LINK_MAX];
// Which slots are bound to the system as a controller (the Guide's), and as which user: set by the thread that binds them.
static volatile uint8_t vpad_bound[LINK_MAX], vpad_user[LINK_MAX];
static void usb_drop_if_twin(Link *l);

// A DualSense's five lights below the touchpad show the player's number as a PlayStation does: one light for player 1, up to
// four for player 4. The number is the one the system gave the controller when it was bound, not the plugin's slot.
static uint8_t player_lights(uint32_t slot)
{
	static const uint8_t lights[4] = { 0x04, 0x0A, 0x15, 0x1B };
	uint32_t player = vpad_bound[slot] ? vpad_user[slot] : slot;
	return lights[player & 3];
}

// A slot that is bound to the system but has no controller (one that went off or was unplugged): the one with the lowest user, or -1.
static int best_ghost_slot(void)
{
	int best = -1;
	for (int i = 0; i < LINK_MAX; i++) {
		if (!vpad_bound[i] || shared.connected[i] || usb_used[i] || links[i].stage != LK_FREE)
			continue;
		if (best < 0 || vpad_user[i] < vpad_user[best])
			best = i;
	}
	return best;
}
static const char *volatile pair_failure;
static uint8_t l2cap_id;

static bool same_address(const uint8_t *a, const uint8_t *b)
{
	for (uint32_t i = 0; i < 6; i++)
		if (a[i] != b[i])
			return false;
	return true;
}

static KeyEntry *find_key(const uint8_t *address)
{
	for (uint32_t i = 0; i < KEY_MAX; i++)
		if (keys[i].used && same_address(keys[i].address, address))
			return &keys[i];
	return NULL;
}

static Link *link_by_address(const uint8_t *address)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (links[i].stage != LK_FREE && same_address(links[i].address, address))
			return &links[i];
	return NULL;
}

static Link *link_by_handle(uint16_t handle)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (links[i].stage >= LK_ACL && links[i].handle == handle)
			return &links[i];
	return NULL;
}

// Which controller each slot was last given to (its Bluetooth address, in either byte order: a pad plugged in reports it one way round),
// so that the same controller gets the same slot, and with it the same user, whichever way it connects.
static uint8_t slot_addr[LINK_MAX][6];
static uint8_t slot_known[LINK_MAX];

static bool addr_same(const uint8_t *a, const uint8_t *b)
{
	bool same = true, reversed = true;
	for (uint32_t i = 0; i < 6; i++) {
		if (a[i] != b[i])
			same = false;
		if (a[5 - i] != b[i])
			reversed = false;
	}
	return same || reversed;
}

static void slot_remember(uint32_t slot, const uint8_t *address)
{
	for (uint32_t i = 0; i < 6; i++)
		slot_addr[slot][i] = address[i];
	slot_known[slot] = 1;
}

// The slot that this controller had, if it is free and still bound to the system; -1 if none.
static int slot_of_pad(const uint8_t *address)
{
	for (int i = 0; i < LINK_MAX; i++)
		if (slot_known[i] && addr_same(slot_addr[i], address) && !usb_used[i] && links[i].stage == LK_FREE && !shared.connected[i])
			return i;
	return -1;
}

static Link *link_new(const uint8_t *address)
{
	Link *l = link_by_address(address);
	if (l)
		return l;
	// A slot that is still bound to the system but empty (a controller that went off or was unplugged) is taken first: the new
	// controller then keeps that slot's user, which the Guide listens to.
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (usb_used[i] && slot_known[i] && addr_same(slot_addr[i], address))
			return NULL;
	int ghost = slot_of_pad(address);
	if (ghost < 0)
		ghost = best_ghost_slot();
	for (uint32_t n = 0; n < 2 * LINK_MAX; n++) {
		const uint32_t i = n % LINK_MAX;
		if (links[i].stage != LK_FREE || usb_used[i])
			continue;
		if (n < LINK_MAX && (int)i != ghost)
			continue;
		l = &links[i];
		uint8_t *const raw = (uint8_t *)l;
		for (uint32_t k = 0; k < sizeof *l; k++)
			raw[k] = 0;
		for (uint32_t k = 0; k < 6; k++)
			l->address[k] = address[k];
		l->stage = LK_CONNECTING;
		slot_remember(i, address);
		const KeyEntry *const key = find_key(address);
		const Found *const seen_in_search = find_found(address);
		const char *const name = key ? key->name : seen_in_search ? seen_in_search->name : "";
		for (uint32_t k = 0; k + 1 < NAME_MAX && name[k]; k++)
			l->name[k] = name[k];
		return l;
	}
	return NULL;
}

static void link_free(Link *l)
{
	// A slot that the same pad has taken over by USB stays as it is.
	if (!usb_used[l - links]) {
		shared.connected[l - links] = 0;
	}
	l->headphones = 0;
	l->auth_defer = 0;
	l->stage = LK_FREE;
}

static void drop_all_links(void)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (links[i].stage != LK_FREE) {
			if (!usb_used[i])
				shared.rumble[i][0] = shared.rumble[i][1] = 0;
			link_free(&links[i]);
		}
	// A search that was running ended with the dongle.
	scan_state = SCAN_IDLE;
}

// The address of the controller that the last failure is about, so that the dashboard can show it on that controller's row.
static uint8_t failure_address[6];
static volatile uint8_t failure_has;

// A short reason (capital first letter, no full stop) for a controller: what the row of the list says at its right.
static void fail_for(const uint8_t *address, const char *why)
{
	failure_has = 0;
	for (uint32_t i = 0; i < 6; i++)
		failure_address[i] = address[i];
	BARRIER();
	pair_failure = why;
	failure_has = 1;
}

static void link_fail(Link *l, const char *why)
{
	fail_for(l->address, why);
	rec_push(REC_NOTE, why, 0, 0, NULL, 0);
	link_free(l);
}

// ---- ACL data out: one packet on the bulk pipe at a time
typedef struct {
	uint16_t length;
	uint8_t data[ACL_PACKET];
} AclOut;
static AclOut acl_queue[ACL_QUEUE];
static volatile uint32_t acl_head, acl_tail, acl_out_busy;
// The dongle's data buffers (Read Buffer Size): the size of a piece and how many, and how many hold a packet that has not gone yet.
static volatile uint32_t acl_dongle_size, acl_dongle_count, acl_outstanding;

static void acl_pump(void)
{
	if (acl_out_busy || acl_head == acl_tail || !node_in_use || dev_state == DEV_CLOSING || !bulk_out_open)
		return;
	const AclOut *const out = &acl_queue[acl_tail];
	const uint32_t total = out->length;
	for (uint32_t i = 0; i < total; i++)
		acl_out_buffer[i] = out->data[i];
	acl_tail = (acl_tail + 1) % ACL_QUEUE;
	acl_outstanding++;
	bulk_out.saved_endpoint = bulk_out.endpoint;
	bulk_out.callback = (void *)on_acl_out;
	bulk_out.flags = 1;
	bulk_out.state = 0;
	bulk_out.buffer = acl_out_buffer;
	bulk_out.length = total;
	acl_out_busy = 1;
	bulk_out_pending = 1;
	UsbdQueueAsyncTransfer(node_in_use, &bulk_out);
}

static void acl_send(const Link *l, uint16_t cid, const uint8_t *payload, uint32_t length)
{
	if (length + 8 > ACL_PACKET || (acl_head + 1) % ACL_QUEUE == acl_tail) {
		rec_push(REC_NOTE, "an ACL packet was dropped, length", (int32_t)length, 0, NULL, 0);
		return;
	}
	AclOut *const out = &acl_queue[acl_head];
	const uint16_t first = (uint16_t)(l->handle | 0x2000);
	const uint16_t l2cap_length = (uint16_t)length;
	const uint16_t acl_length = (uint16_t)(length + 4);
	out->data[0] = (uint8_t)first;
	out->data[1] = (uint8_t)(first >> 8);
	out->data[2] = (uint8_t)acl_length;
	out->data[3] = (uint8_t)(acl_length >> 8);
	out->data[4] = (uint8_t)l2cap_length;
	out->data[5] = (uint8_t)(l2cap_length >> 8);
	out->data[6] = (uint8_t)cid;
	out->data[7] = (uint8_t)(cid >> 8);
	for (uint32_t i = 0; i < length; i++)
		out->data[8 + i] = payload[i];
	out->length = (uint16_t)(length + 8);
	acl_head = (acl_head + 1) % ACL_QUEUE;
	acl_pump();
}

static long on_acl_out(Transfer *t, long status)
{
	(void)t;
	bulk_out_pending = 0;
	acl_out_busy = 0;
	if (dev_state == DEV_CLOSING) {
		close_step();
		return 0;
	}
	if (status != 0)
		rec_push(REC_NOTE, "an ACL packet failed to go out, status", (int32_t)status, 0, NULL, 0);
	acl_pump();
	return 0;
}

// ---- L2CAP
static uint8_t next_id(void)
{
	if (++l2cap_id == 0)
		l2cap_id = 1;
	return l2cap_id;
}

static void signal_send(const Link *l, uint8_t code, uint8_t id, const uint8_t *data, uint32_t length)
{
	uint8_t b[64];
	if (length > sizeof b - 4)
		return;
	rec_push(REC_L2CAP_OUT, "out", code, (int32_t)length, data, length < 24 ? length : 24);
	b[0] = code;
	b[1] = id;
	b[2] = (uint8_t)length;
	b[3] = (uint8_t)(length >> 8);
	for (uint32_t i = 0; i < length; i++)
		b[4 + i] = data[i];
	acl_send(l, 1, b, 4 + length);
}

static uint16_t local_cid(const Link *l, uint32_t ch)
{
	return (uint16_t)(0x40 + (uint32_t)(l - links) * 3 + ch);
}

static void l2cap_connect(Link *l, uint32_t ch)
{
	Channel *const c = &l->ch[ch];
	c->local = local_cid(l, ch);
	c->state = CH_CONN_SENT;
	c->cfg_in = c->cfg_out = 0;
	const uint8_t d[4] = { ch ? PSM_INTERRUPT : PSM_CONTROL, 0, (uint8_t)c->local, (uint8_t)(c->local >> 8) };
	signal_send(l, 0x02, next_id(), d, 4);
}

static void send_config_request(const Link *l, uint32_t ch)
{
	const uint8_t d[4] = { (uint8_t)l->ch[ch].remote, (uint8_t)(l->ch[ch].remote >> 8), 0, 0 };
	signal_send(l, 0x04, next_id(), d, 4);
}

static void channel_check_open(Link *l, uint32_t ch)
{
	Channel *const c = &l->ch[ch];
	if (c->state != CH_CONFIG || !c->cfg_in || !c->cfg_out)
		return;
	c->state = CH_OPEN;
	rec_push(REC_NOTE, ch == 2 ? "the SDP channel is open, link" : ch ? "the interrupt channel is open, link" : "the control channel is open, link",
		(int32_t)(l - links), 0, NULL, 0);
	if (l->outgoing && ch == 0 && l->ch[1].state == CH_NONE)
		l2cap_connect(l, 1);
	if (l->ch[0].state == CH_OPEN && l->ch[1].state == CH_OPEN) {
		l->stage = LK_CONNECTED;
		usb_drop_if_twin(l);
		rec_push(REC_NOTE, "the controller is connected, link", (int32_t)(l - links), 0, NULL, 0);
	}
}

static int channel_of(const Link *l, uint16_t local)
{
	for (int ch = 0; ch < 3; ch++)
		if (l->ch[ch].state != CH_NONE && l->ch[ch].local == local)
			return ch;
	return -1;
}

static void on_signal(Link *l, const uint8_t *s, uint32_t length)
{
	uint32_t at = 0;
	while (at + 4 <= length) {
		const uint8_t code = s[at], id = s[at + 1];
		const uint32_t n = (uint32_t)(s[at + 2] | s[at + 3] << 8);
		const uint8_t *const d = s + at + 4;
		if (at + 4 + n > length)
			break;
		rec_push(REC_L2CAP_IN, "in", code, (int32_t)n, d, n < 24 ? n : 24);
		switch (code) {
		case 0x02: {
			// Connection Request: the PSM, the sender's channel.
			if (n < 4)
				break;
			const uint32_t psm = (uint32_t)(d[0] | d[1] << 8);
			const uint16_t theirs = (uint16_t)(d[2] | d[3] << 8);
			const int ch = psm == PSM_CONTROL ? 0 : psm == PSM_INTERRUPT ? 1 : psm == PSM_SDP ? 2 : -1;
			uint8_t r[8] = { 0, 0, (uint8_t)theirs, (uint8_t)(theirs >> 8), 0, 0, 0, 0 };
			if (ch < 0) {
				// No such service here.
				r[4] = 2;
			} else {
				Channel *const c = &l->ch[ch];
				c->local = local_cid(l, (uint32_t)ch);
				c->remote = theirs;
				c->state = CH_CONFIG;
				c->cfg_in = c->cfg_out = 0;
				r[0] = (uint8_t)c->local;
				r[1] = (uint8_t)(c->local >> 8);
			}
			signal_send(l, 0x03, id, r, 8);
			if (ch >= 0)
				send_config_request(l, (uint32_t)ch);
			break;
		}
		case 0x03: {
			// Connection Response: the channel made for us, ours, the result.
			if (n < 8)
				break;
			const int ch = channel_of(l, (uint16_t)(d[2] | d[3] << 8));
			const uint32_t result = (uint32_t)(d[4] | d[5] << 8);
			if (ch < 0)
				break;
			if (result == 0) {
				l->ch[ch].remote = (uint16_t)(d[0] | d[1] << 8);
				l->ch[ch].state = CH_CONFIG;
				send_config_request(l, (uint32_t)ch);
			} else if (result != 1) {
				l->ch[ch].state = CH_NONE;
				fail_for(l->address, "Channel refused");
				rec_push(REC_NOTE, "a channel was refused, result", (int32_t)result, ch, NULL, 0);
			}
			break;
		}
		case 0x04: {
			// Configuration Request: our channel, flags, options. Everything is accepted as it comes.
			if (n < 4)
				break;
			const int ch = channel_of(l, (uint16_t)(d[0] | d[1] << 8));
			if (ch < 0)
				break;
			const uint8_t r[6] = { (uint8_t)l->ch[ch].remote, (uint8_t)(l->ch[ch].remote >> 8), 0, 0, 0, 0 };
			signal_send(l, 0x05, id, r, 6);
			l->ch[ch].cfg_in = 1;
			channel_check_open(l, (uint32_t)ch);
			break;
		}
		case 0x05: {
			// Configuration Response: our channel, flags, result.
			if (n < 6)
				break;
			const int ch = channel_of(l, (uint16_t)(d[0] | d[1] << 8));
			const uint32_t result = (uint32_t)(d[4] | d[5] << 8);
			if (ch < 0)
				break;
			if (result == 0) {
				l->ch[ch].cfg_out = 1;
				channel_check_open(l, (uint32_t)ch);
			} else {
				rec_push(REC_NOTE, "a channel's configuration was refused, result", (int32_t)result, ch, NULL, 0);
			}
			break;
		}
		case 0x06: {
			// Disconnection Request: our channel, theirs. Answered with the same, and the channel is gone.
			if (n < 4)
				break;
			const int ch = channel_of(l, (uint16_t)(d[0] | d[1] << 8));
			signal_send(l, 0x07, id, d, 4);
			if (ch >= 0) {
				l->ch[ch].state = CH_NONE;
				if (l->stage == LK_CONNECTED)
					l->stage = LK_L2CAP;
			}
			break;
		}
		case 0x08:
			signal_send(l, 0x09, id, d, n < 40 ? n : 40);
			break;
		case 0x0A: {
			// Information Request: nothing is offered.
			if (n < 2)
				break;
			// 2 is the extended features (none), 3 the fixed channels (the signalling one); the rest isn't offered.
			const uint32_t type = (uint32_t)(d[0] | d[1] << 8);
			if (type == 2) {
				const uint8_t r[8] = { d[0], d[1], 0, 0, 0, 0, 0, 0 };
				signal_send(l, 0x0B, id, r, 8);
			} else if (type == 3) {
				const uint8_t r[12] = { d[0], d[1], 0, 0, 0x02, 0, 0, 0, 0, 0, 0, 0 };
				signal_send(l, 0x0B, id, r, 12);
			} else {
				const uint8_t r[4] = { d[0], d[1], 1, 0 };
				signal_send(l, 0x0B, id, r, 4);
			}
			break;
		}
		case 0x01:
		case 0x07:
		case 0x09:
		case 0x0B:
			break;
		default: {
			const uint8_t r[2] = { 0, 0 };
			signal_send(l, 0x01, id, r, 2);
			break;
		}
		}
		at += 4 + n;
	}
}

// Service discovery: a controller that connects by itself asks the host's SDP server something first, and hung up when the channel
// was refused. Nothing is offered (an empty answer to a search, an error to a record), which is at least an answer.
static void on_sdp(Link *l, const uint8_t *d, uint32_t n)
{
	if (n < 5)
		return;
	rec_push(REC_L2CAP_IN, "SDP in", d[0], (int32_t)n, d, n < 24 ? n : 24);
	const uint16_t remote = l->ch[2].remote;
	uint8_t r[16];
	uint32_t length = 0;
	r[1] = d[1];
	r[2] = d[2];
	if (d[0] == 0x02) {
		// ServiceSearchRequest: no records.
		r[0] = 0x03;
		static const uint8_t body[5] = { 0, 0, 0, 0, 0 };
		for (uint32_t i = 0; i < 5; i++)
			r[5 + i] = body[i];
		length = 5;
	} else if (d[0] == 0x06) {
		// ServiceSearchAttributeRequest: an empty list of attribute lists.
		r[0] = 0x07;
		static const uint8_t body[5] = { 0, 2, 0x35, 0, 0 };
		for (uint32_t i = 0; i < 5; i++)
			r[5 + i] = body[i];
		length = 5;
	} else {
		// ServiceAttributeRequest and the rest: the record isn't there.
		r[0] = 0x01;
		r[5] = 0;
		r[6] = 2;
		length = 2;
	}
	r[3] = (uint8_t)(length >> 8);
	r[4] = (uint8_t)length;
	acl_send(l, remote, r, 5 + length);
}

// ---- the lights: a colour and a brightness for each controller that was given one, by its address; green at half otherwise
//
// The dashboard has the same colours and levels in the same order.
enum { LIGHT_COLOURS = 9, LIGHT_LEVELS = 6, LIGHTS_KEPT = 16, LEVEL_DEFAULT = 3 };
static const uint8_t light_colours[LIGHT_COLOURS][3] = { { 0, 255, 0 }, { 0, 0, 255 }, { 255, 0, 0 }, { 255, 0, 160 },
	{ 128, 0, 255 }, { 255, 208, 0 }, { 255, 80, 0 }, { 0, 255, 255 }, { 255, 255, 255 } };
static const uint8_t light_percent[LIGHT_LEVELS] = { 0, 10, 25, 50, 75, 100 };
static struct {
	// As a Bluetooth address is on the wire: its last byte first.
	uint8_t address[6], colour, level;
} light_table[LIGHTS_KEPT];
static volatile uint32_t light_entries;

static bool addr_same(const uint8_t *a, const uint8_t *b);

// The red, green and blue of the controller with this address (NULL: not known); false if its lights are to be off.
static bool light_for(const uint8_t *address, uint8_t rgb[3])
{
	uint32_t colour = 0, level = LEVEL_DEFAULT;
	const uint32_t entries = light_entries;
	for (uint32_t i = 0; address && i < entries && i < LIGHTS_KEPT; i++)
		if (addr_same(light_table[i].address, address)) {
			colour = light_table[i].colour;
			level = light_table[i].level;
		}
	for (uint32_t k = 0; k < 3; k++)
		rgb[k] = (uint8_t)((uint32_t)light_colours[colour][k] * light_percent[level] / 100);
	return level != 0;
}

// A DualSense has two identical voice-coil actuators, not a heavy and a light motor: the console's strong (low) and weak (high) rumble are
// imitated by driving both, the left one carrying the strong motor and the right one the weak.
static uint8_t ds5_level(uint32_t v)
{
	if (v > 255)
		v = 255;
	return (uint8_t)(v ? 24 + v * 231 / 255 : 0);
}

static uint8_t ds5_left(uint32_t strong, uint32_t weak)
{
	return ds5_level(strong + weak * 5 / 8);
}

static uint8_t ds5_right(uint32_t strong, uint32_t weak)
{
	return ds5_level(strong + weak * 5 / 8);
}

static void send_output(uint32_t index);

static bool name_is_dualsense(const char *n)
{
	static const char key[] = "DualSense";
	for (uint32_t i = 0; n[i]; i++) {
		uint32_t k = 0;
		while (key[k] && n[i + k] == key[k])
			k++;
		if (!key[k])
			return true;
	}
	return false;
}

// What a DualShock 4 calls itself, and nothing more.
static bool name_is_dualshock(const char *n)
{
	static const char name[] = "Wireless Controller";
	uint32_t i = 0;
	while (name[i] && n[i] == name[i])
		i++;
	return !name[i] && !n[i];
}

// The input reports on the interrupt channel. A DualShock 4 sends 0x01, the short one, by itself and 0x11, the long one. A DualSense
// sends 0x01 until it is asked for its calibration (feature report 0x05), and then 0x31, the long one, whose sticks start two bytes
// earlier. Both end up as the same nine bytes: four sticks, three of buttons, two triggers.
static volatile uint32_t last_report_at;

static bool head_click(uint8_t *was, uint8_t click, const uint8_t *finger);
// What a DualSense's full report says of its jack and touchpad, for the sound over Bluetooth; and what it adds to the output report.
static void bt_audio_input(Link *l, uint32_t index, const uint8_t *d);
static void ds5_audio_state(const Link *l, uint32_t index, uint8_t *state);
static uint8_t ds5_sequence;

// What came on the interrupt channel, for the log: reports of each kind, and the last other one's number and length.
static volatile uint32_t hid_full_n, hid_full, hid_short, hid_other, hid_other_id, hid_other_n;

static void on_hid_data(Link *l, const uint8_t *d, uint32_t n)
{
	if (n < 2 || d[0] != 0xA1)
		return;
	if (d[1] == 0x31) {
		hid_full++;
		hid_full_n = n;
	} else if (d[1] == 0x01)
		hid_short++;
	else {
		hid_other++;
		hid_other_id = d[1];
		hid_other_n = n;
	}
	const uint8_t *report;
	uint8_t full[9];
	const uint32_t index = (uint32_t)(l - links);
	if (usb_used[index])
		return;
	if (d[1] == 0x31 && n >= 13) {
		full[0] = d[3];
		full[1] = d[4];
		full[2] = d[5];
		full[3] = d[6];
		full[4] = d[10];
		full[5] = d[11];
		full[6] = d[12];
		full[7] = d[7];
		full[8] = d[8];
		report = full;
		l->ds5 = 1;
		if (n >= 57)
			bt_audio_input(l, index, d);
		if (!l->ds5_full) {
			l->ds5_full = 1;
			rec_push(REC_NOTE, "a DualSense sends its full reports, link", (int32_t)index, 0, NULL, 0);
			send_output(index);
		}
	} else if (d[1] == 0x01 && n >= 11) {
		report = d + 2;
		if (!l->ds5 && name_is_dualsense(l->name))
			l->ds5 = 1;
		if (l->ds5 && !l->ds5_full && l->ds5_requests < 12 && l->reports % 40 == 0 && l->ch[0].state == CH_OPEN) {
			// A GET_REPORT of the feature report 0x05 on the control channel is what makes it send the long reports.
			static const uint8_t get[2] = { 0x43, 0x05 };
			acl_send(l, l->ch[0].remote, get, 2);
			l->ds5_requests++;
		}
	} else if (d[1] == 0x11 && n >= 13) {
		report = d + 4;
	} else {
		return;
	}
	if (!l->ds5 && !l->ds5_lit && l->reports >= 2 && name_is_dualshock(l->name))
		send_output(index);
	for (uint32_t i = 0; i < 9; i++) {
		l->pad[i] = report[i];
		shared.pad[index][i] = report[i];
	}
	shared.connected[index] = 1;
	shared.sequence++;
	l->reports++;
	last_report_at = now_tenths();
}

// The rumble: an output report on the interrupt channel, with a CRC32 of its own bytes after a seed of 0xA2. A DualShock 4's is 0x11,
// a DualSense's 0x31 (which also sets its light bar and player lights).
static uint32_t crc32_update(uint32_t crc, const uint8_t *data, uint32_t length)
{
	for (uint32_t i = 0; i < length; i++) {
		crc ^= data[i];
		for (uint32_t k = 0; k < 8; k++)
			crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)-(int32_t)(crc & 1));
	}
	return crc;
}

static void send_output(uint32_t index)
{
	Link *const l = &links[index];
	if (usb_used[index] || dev_state != DEV_READY || l->stage != LK_CONNECTED || l->ch[1].state != CH_OPEN)
		return;
	uint8_t out[79];
	for (uint32_t k = 0; k < sizeof out; k++)
		out[k] = 0;
	out[0] = 0xA2;
	uint8_t *const report = out + 1;
	const uint32_t strong = shared.rumble[index][0], weak = shared.rumble[index][1];
	if (l->ds5) {
		uint8_t rgb[3];
		(void)light_for(l->address, rgb);
		report[0] = 0x31;
		report[1] = (uint8_t)((ds5_sequence++ & 15) << 4);
		report[2] = 0x10;
		report[3] = 0x03;  // the motors
		report[4] = 0x14; // the light bar and the player lights
		report[5] = ds5_right(strong, weak);
		report[6] = ds5_left(strong, weak);
		report[41] = l->ds5_lit ? 0x04 : 0x06; // the improved vibration, and the light bar's setup the first time
		report[44] = 0x02;
		report[46] = player_lights(index);
		report[47] = rgb[0];
		report[48] = rgb[1];
		report[49] = rgb[2];
		ds5_audio_state(l, index, report + 3);
	} else {
		report[0] = 0x11;
		report[1] = 0xC4;
		// The motors and the light.
		report[3] = 0x03;
		uint8_t rgb[3];
		(void)light_for(l->address, rgb);
		report[8] = rgb[0];
		report[9] = rgb[1];
		report[10] = rgb[2];
		// The weak motor: 112 to 255; the strong: 48 to 255.
		report[6] = (uint8_t)(weak ? 112 + weak * 143 / 255 : 0);
		report[7] = (uint8_t)(strong ? 48 + strong * 207 / 255 : 0);
	}
	uint32_t crc = 0xFFFFFFFFu;
	const uint8_t seed = 0xA2;
	crc = crc32_update(crc, &seed, 1);
	crc = ~crc32_update(crc, report, 74);
	report[74] = (uint8_t)crc;
	report[75] = (uint8_t)(crc >> 8);
	report[76] = (uint8_t)(crc >> 16);
	report[77] = (uint8_t)(crc >> 24);
	l->ds5_lit = 1;
	acl_send(l, l->ch[1].remote, out, sizeof out);
}

static void usb_send_outputs(void);

// The sound over Bluetooth, which carries the motors in each of its packets (about 94 a second): the link it plays to, and when the
// last packet went (tenths of a second). A game's rumble changes then need no reports of their own, which take radio time from the sound.
static volatile int32_t bt_audio_link = -1;
static volatile uint32_t bt_audio_last;

static void do_rumble_send(void)
{
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		if (bt_audio_link == (int32_t)i && now_tenths() - bt_audio_last < 3)
			continue;
		send_output(i);
	}
	usb_send_outputs();
}

// An L2CAP packet that the dongle gave in pieces (a DualSense's long report comes as 48 bytes and the rest): the pieces as they come.
static uint8_t l2_buf[1100];
static uint32_t l2_have, l2_need;
static uint16_t l2_handle;

static void on_acl_whole(const uint8_t *p, uint32_t total);

static void on_acl(const uint8_t *p, uint32_t total)
{
	if (total < 4)
		return;
	const uint32_t flags = (uint32_t)(p[1] >> 4) & 3;
	const uint16_t handle = (uint16_t)((p[0] | p[1] << 8) & 0x0FFF);
	if (flags == 1) {
		// The next piece of the packet that began.
		if (!l2_have || handle != l2_handle || l2_have + (total - 4) > sizeof l2_buf) {
			l2_have = 0;
			return;
		}
		for (uint32_t i = 0; i < total - 4; i++)
			l2_buf[l2_have + i] = p[4 + i];
		l2_have += total - 4;
		if (l2_have >= l2_need) {
			const uint32_t have = l2_have;
			l2_have = 0;
			on_acl_whole(l2_buf, have);
		}
		return;
	}
	l2_have = 0;
	if (total < 8)
		return;
	const uint32_t need = 8 + (uint32_t)(p[4] | p[5] << 8);
	if (need > total && need <= sizeof l2_buf && total <= sizeof l2_buf) {
		for (uint32_t i = 0; i < total; i++)
			l2_buf[i] = p[i];
		l2_have = total;
		l2_need = need;
		l2_handle = handle;
		return;
	}
	on_acl_whole(p, total);
}

static void on_acl_whole(const uint8_t *p, uint32_t total)
{
	Link *const l = link_by_handle((uint16_t)((p[0] | p[1] << 8) & 0x0FFF));
	if (!l)
		return;
	uint32_t length = (uint32_t)(p[4] | p[5] << 8);
	if (length > total - 8)
		length = total - 8;
	const uint16_t cid = (uint16_t)(p[6] | p[7] << 8);
	if (cid == 1)
		on_signal(l, p + 8, length);
	else if (l->ch[1].state == CH_OPEN && cid == l->ch[1].local)
		on_hid_data(l, p + 8, length);
	else if (l->ch[2].state == CH_OPEN && cid == l->ch[2].local)
		on_sdp(l, p + 8, length);
}

// ---- ACL data in: reassembled from the pipe's 64-byte packets, by the length in its header
static uint8_t acl_whole[1100];
static uint32_t acl_have, acl_total;

// Failures in a row of the data pipe: past these it is left alone, not asked again and again from the interrupt.
static uint32_t bulk_errors;

static void bulk_in_queue(void)
{
	for (uint32_t i = 0; i < 64; i++)
		acl_in_buffer[i] = 0;
	bulk_in.saved_endpoint = bulk_in.endpoint;
	bulk_in.callback = (void *)on_acl_in;
	bulk_in.flags = 1;
	bulk_in.state = 0;
	bulk_in.buffer = acl_in_buffer;
	bulk_in.length = 64;
	bulk_in_pending = 1;
	UsbdQueueAsyncTransfer(node_in_use, &bulk_in);
}

static long on_acl_in(Transfer *t, long status)
{
	(void)t;
	bulk_in_pending = 0;
	if (dev_state == DEV_CLOSING) {
		close_step();
		return 0;
	}
	if (status != 0) {
		rec_push(REC_NOTE, "the data pipe failed, status", (int32_t)status, 0, NULL, 0);
		acl_have = 0;
		if (++bulk_errors < 20)
			bulk_in_queue();
		return 0;
	}
	bulk_errors = 0;
	const uint8_t *const chunk = acl_in_buffer;
	if (acl_have == 0) {
		if (chunk[0] == 0 && chunk[1] == 0 && chunk[2] == 0 && chunk[3] == 0) {
			bulk_in_queue();
			return 0;
		}
		acl_total = 4u + (uint32_t)(chunk[2] | chunk[3] << 8);
	}
	uint32_t take = acl_total - acl_have;
	if (take > 64)
		take = 64;
	if (acl_total <= sizeof acl_whole) {
		for (uint32_t i = 0; i < take; i++)
			acl_whole[acl_have + i] = chunk[i];
		acl_have += take;
	} else {
		acl_have = acl_total;
	}
	if (acl_have >= acl_total) {
		if (acl_total <= sizeof acl_whole)
			on_acl(acl_whole, acl_total);
		acl_have = 0;
	}
	bulk_in_queue();
	return 0;
}

// ---- the events of a link
static void do_soft_restart(void);

// The controller began the pairing (its own Link Key Request or IO Capability Request reached the host): the host leaves it to it.
static void controller_started(const uint8_t *address)
{
	Link *const l = link_by_address(address);
	if (l && l->auth_defer == 1) {
		l->auth_defer = 0;
		rec_push(REC_NOTE, "the controller started the pairing itself, link", (int32_t)(l - links), 0, NULL, 0);
	}
}

static void on_link_event(const uint8_t *e)
{
	switch (e[0]) {
	case 0x10:
		// Hardware Error: the dongle's own firmware says something went wrong. It is reset and set up again.
		rec_push(REC_NOTE, "the dongle reported a hardware error, code", e[2], 0, NULL, 0);
		if (dev_state == DEV_READY)
			do_soft_restart();
		break;
	case 0x12:
		rec_push(REC_NOTE, "a role change, new role and status", e[9], e[2], NULL, 0);
		{
			Link *const l = link_by_address(e + 3);
			if (l && e[2] == 0)
				l->master = e[9] == 0;
		}
		break;
	case 0x04: {
		// Connection Request: from a controller that was paired, or the one that is being paired; no other.
		const uint8_t *const address = e + 2;
		if (e[11] != 1 || !(find_key(address) || link_by_address(address))) {
			uint8_t r[7];
			for (uint32_t i = 0; i < 6; i++)
				r[i] = address[i];
			r[6] = 0x0F;
			hci_send(OP_REJECT_CONNECTION, r, 7);
			rec_push(REC_NOTE, "a connection from a device that wasn't paired was turned away", 0, 0, address, 6);
			break;
		}
		Link *const l = link_new(address);
		if (!l)
			break;
		uint8_t r[7];
		for (uint32_t i = 0; i < 6; i++)
			r[i] = address[i];
		// Accepted as the master of the link (a role switch): the master is the one that can start the encryption, which the
		// controller waits for. As the slave, nothing started it and the controller hung up.
		r[6] = 0;
		l->master = 1;
		hci_send(OP_ACCEPT_CONNECTION, r, 7);
		rec_push(REC_NOTE, "a controller is connecting by itself, link", (int32_t)(l - links), 0, NULL, 0);
		break;
	}
	case 0x03: {
		// Connection Complete: the status, the handle, the address.
		Link *const l = link_by_address(e + 5);
		if (!l) {
			if (e[2] == 0) {
				const uint8_t r[3] = { e[3], e[4], 0x13 };
				hci_send(OP_DISCONNECT, r, 3);
			}
			break;
		}
		if (e[2] != 0) {
			rec_push(REC_NOTE, "the connection failed, HCI status", e[2], 0, NULL, 0);
			link_fail(l, e[2] == 0x04 ? "No answer" : e[2] == 0x08 || e[2] == 0x22 ? "Timed out" : "Connection failed");
			break;
		}
		l->handle = (uint16_t)(e[3] | e[4] << 8);
		l->stage = LK_ACL;
		rec_push(REC_NOTE, "the radio link is up, handle", l->handle, l->outgoing, NULL, 0);
		// The host starts the authentication on every link: a controller that connected by itself waits for it, and goes
		// away if it doesn't come.
		l->stage = LK_AUTH;
		l->auth_tries = 1;
		const uint8_t r[2] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8) };
		if (verbose_log) {
			// What the controller says it is, for the detailed log: its Bluetooth version and maker (event 0x0C), its features
			// (0x0B) and its host features (0x23, page 1: whether it has simple pairing and secure connections).
			const uint8_t page[3] = { r[0], r[1], 1 };
			hci_send(0x041D, r, 2);
			hci_send(0x041B, r, 2);
			hci_send(0x041C, page, 3);
		}
		// A DualShock 4 that was connected to for pairing is given a moment to start the authentication itself (one that wouldn't pair
		// when the host started it); the host does it after 2.5 seconds if the controller hasn't.
		if (l->outgoing && name_is_dualshock(l->name)) {
			l->auth_defer = 1;
			rec_push(REC_NOTE, "a DualShock was connected to: it may start the pairing itself, link", (int32_t)(l - links), 0, NULL, 0);
			break;
		}
		hci_send(OP_AUTH_REQUESTED, r, 2);
		break;
	}
	case 0x05: {
		// Disconnection Complete.
		Link *const l = link_by_handle((uint16_t)(e[3] | e[4] << 8));
		if (!l)
			break;
		rec_push(REC_NOTE, "the controller disconnected, reason", e[5], (int32_t)(l - links), NULL, 0);
		link_free(l);
		break;
	}
	case 0x06: {
		// Authentication Complete.
		Link *const l = link_by_handle((uint16_t)(e[3] | e[4] << 8));
		if (!l)
			break;
		if (e[2] != 0) {
			rec_push(REC_NOTE, "authentication failed, HCI status", e[2], 0, NULL, 0);
			fail_for(l->address, "Pairing rejected");
			// 0x06, key missing: the controller has lost the key kept for it (it was paired with something else since). The
			// kept one would fail the same way every time, so it is forgotten and the next try pairs afresh.
			KeyEntry *const stale = e[2] == 0x06 ? find_key(l->address) : NULL;
			if (stale) {
				stale->used = 0;
				keys_dirty = 1;
				fail_for(l->address, "Pair again");
				rec_push(REC_NOTE, "the controller had lost its pairing: the kept key is forgotten", 0, 0, NULL, 0);
			}
			const uint8_t r[3] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8), 0x13 };
			hci_send(OP_DISCONNECT, r, 3);
			break;
		}
		if (l->stage == LK_AUTH) {
			l->stage = LK_ENCRYPT;
			// Only the master of a link can start its encryption: the ones the host connected to are, and a controller that
			// connected by itself is (the host stays the slave), so that one starts it and the host waits for it.
			if (l->outgoing || l->master) {
				const uint8_t r[3] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8), 1 };
				hci_send(OP_SET_ENCRYPTION, r, 3);
			}
		}
		break;
	}
	case 0x08: {
		// Encryption Change.
		Link *const l = link_by_handle((uint16_t)(e[3] | e[4] << 8));
		if (!l)
			break;
		if (e[2] != 0 || !e[5]) {
			rec_push(REC_NOTE, "encryption didn't start, HCI status", e[2], 0, NULL, 0);
			break;
		}
		if (l->stage < LK_L2CAP)
			l->stage = LK_L2CAP;
		// The one that made the connection opens the channels; the other waits for them.
		if (l->outgoing && l->ch[0].state == CH_NONE)
			l2cap_connect(l, 0);
		break;
	}
	case 0x16: {
		// PIN Code Request: the old way of pairing; the DualShock's PIN is four zeros.
		uint8_t r[23] = { 0 };
		for (uint32_t i = 0; i < 6; i++)
			r[i] = e[2 + i];
		r[6] = 4;
		r[7] = r[8] = r[9] = r[10] = '0';
		hci_send(OP_PIN_REPLY, r, 23);
		break;
	}
	case 0x17: {
		// Link Key Request: the key if it is known, else none and the pairing starts.
		const KeyEntry *const k = find_key(e + 2);
		uint8_t r[22];
		for (uint32_t i = 0; i < 6; i++)
			r[i] = e[2 + i];
		controller_started(e + 2);
		if (k) {
			for (uint32_t i = 0; i < 16; i++)
				r[6 + i] = k->key[i];
			hci_send(OP_LINK_KEY_REPLY, r, 22);
		} else {
			hci_send(OP_LINK_KEY_NEGATIVE, r, 6);
		}
		break;
	}
	case 0x18: {
		// Link Key Notification: the pairing worked; the key is kept.
		KeyEntry *k = find_key(e + 2);
		if (!k) {
			for (uint32_t i = 0; i < KEY_MAX && !k; i++)
				if (!keys[i].used)
					k = &keys[i];
		}
		if (!k)
			k = &keys[0];
		const Link *const l = link_by_address(e + 2);
		for (uint32_t i = 0; i < 6; i++)
			k->address[i] = e[2 + i];
		for (uint32_t i = 0; i < 16; i++)
			k->key[i] = e[8 + i];
		for (uint32_t i = 0; i < NAME_MAX; i++)
			k->name[i] = l ? l->name[i] : 0;
		BARRIER();
		k->used = 1;
		keys_dirty = 1;
		rec_push(REC_NOTE, "paired: the link key is kept", 0, 0, NULL, 0);
		break;
	}
	case 0x31: {
		// IO Capability Request: it has no screen and no keys, so the pairing is the "just works" kind.
		uint8_t r[9] = { 0 };
		for (uint32_t i = 0; i < 6; i++)
			r[i] = e[2 + i];
		controller_started(e + 2);
		// DisplayYesNo, as a computer's own Bluetooth is: the user confirmation that follows is answered yes at once. A newer
		// dongle ended the pairing of a DualShock 4 when both sides said they had no input and no output.
		r[6] = 1;
		r[7] = 0;
		r[8] = 4;
		hci_send(OP_IO_CAPABILITY_REPLY, r, 9);
		break;
	}
	case 0x33: {
		// User Confirmation Request: confirmed.
		hci_send(OP_USER_CONFIRM_REPLY, e + 2, 6);
		break;
	}
	case 0x36:
		rec_push(REC_NOTE, "simple pairing ended, HCI status", e[2], 0, NULL, 0);
		break;
	case 0x0F:
		if (e[2] != 0 && (uint16_t)(e[4] | e[5] << 8) == OP_AUTH_REQUESTED) {
			for (uint32_t i = 0; i < LINK_MAX; i++)
				if (links[i].stage == LK_AUTH)
					links[i].retry = 1;
		}
		if (e[2] != 0 && (uint16_t)(e[4] | e[5] << 8) == OP_CREATE_CONNECTION) {
			for (uint32_t i = 0; i < LINK_MAX; i++)
				if (links[i].stage == LK_CONNECTING && links[i].outgoing)
					link_fail(&links[i], "Rejected by dongle");
		}
		break;
	default:
		break;
	}
}

// Pairing, asked for by the dashboard: this controller's address, the way the plugin keeps it (least significant byte first).
static uint8_t pair_address[6];

static bool any_link_busy(void)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (links[i].stage != LK_FREE && links[i].stage != LK_CONNECTED)
			return true;
	return false;
}

// Authentications that were refused are sent again; a link that hasn't got anywhere is let go.
static volatile uint32_t timeout_mask, connect_mask;

static void do_housekeeping(void)
{
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		Link *const l = &links[i];
		if (l->stage == LK_AUTH && l->auth_defer == 2) {
			l->auth_defer = 0;
			rec_push(REC_NOTE, "the controller didn't start the pairing: the host does, link", (int32_t)i, 0, NULL, 0);
			const uint8_t r[2] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8) };
			hci_send(OP_AUTH_REQUESTED, r, 2);
		}
		if (l->stage == LK_AUTH && l->retry && l->auth_tries < 6) {
			l->retry = 0;
			l->auth_tries++;
			const uint8_t r[2] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8) };
			hci_send(OP_AUTH_REQUESTED, r, 2);
		}
		if ((connect_mask & (1u << i)) && l->stage == LK_L2CAP && l->ch[0].state == CH_NONE) {
			rec_push(REC_NOTE, "the controller didn't open its channels; the host opens them, link", (int32_t)i, 0, NULL, 0);
			l->outgoing = 1;
			l2cap_connect(l, 0);
		}
		if (timeout_mask & (1u << i)) {
			if (l->stage >= LK_ACL && l->stage != LK_CONNECTED) {
				const uint8_t r[3] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8), 0x13 };
				hci_send(OP_DISCONNECT, r, 3);
			}
			if (l->stage != LK_FREE && l->stage != LK_CONNECTED) {
				fail_for(l->address, "Timed out");
				link_free(l);
			}
		}
	}
	timeout_mask = 0;
	connect_mask = 0;
}

// Starts the state over, on Usbd's DPC: no links, nothing queued, the dongle reset and set up again (its setup ends at ready).
static void do_soft_restart(void)
{
	if (!node_in_use || dev_state == DEV_CLOSING || dev_state == DEV_NONE || dev_state == DEV_CLAIMING || dev_state == DEV_SETUP)
		return;
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		if (!usb_used[i])
			shared.connected[i] = 0;
		links[i].stage = LK_FREE;
	}
	cmd_head = cmd_tail = cmd_in_flight = 0;
	acl_head = acl_tail = 0;
	acl_outstanding = 0;
	event_have = acl_have = 0;
	scan_state = SCAN_IDLE;
	found_count = 0;
	pair_failure = NULL;
	dev_state = DEV_RESETTING;
	hci_send(OP_RESET, NULL, 0);
}

static void do_check_scan(void)
{
	if (dev_state == DEV_READY)
		hci_send(OP_READ_SCAN_ENABLE, NULL, 0);
}

// Every link is ended with the reason "power off" (0x15), which a controller takes as the host going away, and the dongle stops
// listening, so that none comes back while the console restarts.
static void do_quiet(void)
{
	static const uint8_t no_scan = 0;
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		shared.rumble[i][0] = shared.rumble[i][1] = 0;
		Link *const l = &links[i];
		if (l->stage >= LK_ACL) {
			const uint8_t r[3] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8), 0x15 };
			hci_send(OP_DISCONNECT, r, 3);
		}
	}
	hci_send(OP_WRITE_SCAN_ENABLE, &no_scan, 1);
}

// Whether a pad with this address is plugged in by USB, which holds its place.
static bool cable_holds(const uint8_t *address)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (usb_used[i] && slot_known[i] && addr_same(slot_addr[i], address))
			return true;
	return false;
}

// A pad plugged in by USB that was asked to connect by Bluetooth: 1 while the cable is in, 2 once it is out and the connection is being
// tried (every four seconds, up to eight times, unless the pad connects by itself first).
static uint8_t wait_address[6];
static volatile uint8_t wait_state;
static uint32_t wait_tries, wait_next;

static void do_pair_start(void)
{
	if (dev_state != DEV_READY)
		return;
	Link *const l = link_new(pair_address);
	if (!l) {
		// No link: its pad is plugged in by USB, which holds its place (it connects when the cable is out), or all four places are taken.
		if (cable_holds(pair_address)) {
			for (uint32_t i = 0; i < 6; i++)
				wait_address[i] = pair_address[i];
			wait_tries = 0;
			wait_state = 1;
			fail_for(pair_address, "Connects when unplugged");
		} else {
			fail_for(pair_address, "No free place");
		}
		return;
	}
	if (l->stage != LK_CONNECTING) {
		rec_push(REC_NOTE, "that controller is connected already, link", (int32_t)(l - links), 0, NULL, 0);
		return;
	}
	pair_failure = NULL;
	l->outgoing = 1;
	const Found *const f = find_found(pair_address);
	uint8_t r[13];
	for (uint32_t i = 0; i < 6; i++)
		r[i] = pair_address[i];
	r[6] = 0x18;
	r[7] = 0xCC;
	r[8] = 1;
	r[9] = 0;
	r[10] = f ? f->clock_offset[0] : 0;
	r[11] = f ? (uint8_t)(f->clock_offset[1] | 0x80) : 0;
	r[12] = 1;
	hci_send(OP_CREATE_CONNECTION, r, 13);
	rec_push(REC_NOTE, "connecting to a controller, link", (int32_t)(l - links), 0, pair_address, 6);
}

// What the dongle says of the link's signal (RSSI) and quality, read every 20 seconds while the sound plays.
static volatile int32_t link_signal = 127, link_quality = -1;
// Set while the sound plays over Bluetooth: the dongle doesn't listen for a controller's page then, which would take the radio's time.
static volatile uint32_t bt_scan_off;

static void on_hci_event_inner(const uint8_t *e)
{
	if (e[0] == 0x13) {
		// Number Of Completed Packets: a count of handles, then a handle and its packets for each (one event holds three here).
		for (uint32_t i = 0; i < e[2] && 6 + i * 4 < (uint32_t)e[1] + 2; i++) {
			const uint32_t gone = (uint32_t)(e[3 + i * 4 + 2] | e[3 + i * 4 + 3] << 8);
			acl_outstanding = acl_outstanding > gone ? acl_outstanding - gone : 0;
		}
		return;
	}
	if (e[0] == 0x05)
		acl_outstanding = 0;
	if (e[0] == 0x1D)
		rec_push(REC_NOTE, "the link's packet types changed, status and types", e[2], e[5] | e[6] << 8, NULL, 0);
	if (e[0] == 0x1B)
		rec_push(REC_NOTE, "the link's longest packets, slots", e[4], 0, NULL, 0);
	if (e[0] != 0x0E) {
		on_search_event(e);
		on_link_event(e);
		return;
	}
	// Command Complete: the number of commands the dongle takes, the opcode, the status, then what was asked for.
	if (e[1] < 4)
		return;
	const uint16_t opcode = (uint16_t)(e[3] | e[4] << 8);
	const uint8_t status = e[5];
	const bool setup = opcode == OP_RESET || opcode == OP_READ_BD_ADDR || opcode == OP_READ_VERSION;
	if (status != 0) {
		rec_push(REC_NOTE, "a command failed, HCI status", status, opcode, NULL, 0);
		if (setup) {
			dev_state = DEV_FAILED;
			return;
		}
	}
	if (opcode == OP_RESET) {
		hci_send(OP_READ_BD_ADDR, NULL, 0);
	} else if (opcode == OP_READ_BD_ADDR) {
		rec_push(REC_BDADDR, "address", 0, 0, e + 6, 6);
		hci_send(OP_READ_VERSION, NULL, 0);
	} else if (opcode == OP_READ_VERSION) {
		rec_push(REC_VERSION, "version", 0, 0, e + 6, 8);
		hci_send(0x1005, NULL, 0); // Read Buffer Size
		// What the pairing needs: its events, simple pairing, and page scan, so that a paired controller can connect by itself.
		static const uint8_t mask[8] = { 0xFF, 0xFF, 0xFB, 0xFF, 0x07, 0xF8, 0xBF, 0x3D };
		static const uint8_t one = 1, page_scan = 2;
		hci_send(OP_SET_EVENT_MASK, mask, 8);
		// The dongle listens for a controller's page the whole time (the window as long as the interval, 0x0800 slots of 0.625 ms)
		// and the interlaced way, so that a controller that pages it is heard at once.
		static const uint8_t activity[4] = { 0x00, 0x08, 0x00, 0x08 };
		hci_send(OP_WRITE_SSP_MODE, &one, 1);
		hci_send(OP_WRITE_PAGE_SCAN_ACTIVITY, activity, 4);
		hci_send(OP_WRITE_PAGE_SCAN_TYPE, &one, 1);
		hci_send(OP_WRITE_SCAN_ENABLE, &page_scan, 1);
	} else if (opcode == 0x1405) {
		link_signal = (int8_t)e[8];
	} else if (opcode == 0x1403) {
		link_quality = e[8];
	} else if (opcode == 0x1005) {
		acl_dongle_size = (uint32_t)(e[6] | e[7] << 8);
		acl_dongle_count = (uint32_t)(e[9] | e[10] << 8);
		rec_push(REC_NOTE, "the dongle's data buffers: bytes, count", (int32_t)acl_dongle_size, (int32_t)acl_dongle_count, NULL, 0);
	} else if (opcode == OP_WRITE_SCAN_ENABLE) {
		dev_state = DEV_READY;
	} else if (opcode == OP_READ_SCAN_ENABLE) {
		if (verbose_log)
			rec_push(REC_NOTE, "scan enable reads", e[6], 0, NULL, 0);
		if (!(e[6] & 2) && !bt_scan_off) {
			static const uint8_t page_scan = 2;
			rec_push(REC_NOTE, "page scan was off; it is set again", 0, 0, NULL, 0);
			hci_send(OP_WRITE_SCAN_ENABLE, &page_scan, 1);
		}
	}
}

static void on_hci_event(const uint8_t *e)
{
	// A command is over at its Command Status or Command Complete: the next may go.
	if (e[0] == 0x0E || e[0] == 0x0F)
		cmd_in_flight = 0;
	on_hci_event_inner(e);
	cmd_pump();
}

static long on_event(Transfer *t, long status)
{
	(void)t;
	interrupt_pending = 0;
	if (dev_state == DEV_CLOSING) {
		close_step();
		return 0;
	}
	if (status != 0) {
		rec_push(REC_NOTE, "the event pipe failed, status", (int32_t)status, 0, NULL, 0);
		if (++event_errors < 3)
			interrupt_queue();
		else
			dev_state = DEV_FAILED;
		return 0;
	}
	event_errors = 0;
	const uint8_t *const chunk = event_buffer;
	if (event_have == 0) {
		if (chunk[0] == 0) {
			// Nothing came: no event has the code 0.
			interrupt_queue();
			return 0;
		}
		event_total = (uint32_t)chunk[1] + 2;
	}
	uint32_t take = event_total - event_have;
	if (take > 16)
		take = 16;
	if (event_have + take <= sizeof event_whole) {
		for (uint32_t i = 0; i < take; i++)
			event_whole[event_have + i] = chunk[i];
		event_have += take;
	} else {
		event_have = event_total;
	}
	if (event_have >= event_total) {
		if (event_total <= sizeof event_whole) {
			// Number Of Completed Packets comes for each packet of the sound: not worth a line each.
			if (event_whole[0] != 0x13)
				rec_push(REC_EVENT, "event", event_whole[0], event_whole[1], event_whole, event_total < 16 ? event_total : 16);
			on_hci_event(event_whole);
		}
		event_have = 0;
	}
	if (dev_state != DEV_CLOSING)
		interrupt_queue();
	return 0;
}

static long on_control_done(Transfer *t, long status)
{
	(void)t;
	control_busy = 0;
	if (dev_state == DEV_CLOSING) {
		close_step();
		return 0;
	}
	if (status != 0) {
		rec_push(REC_NOTE, "a control transfer failed, status", (int32_t)status, (int32_t)step, NULL, 0);
		dev_state = DEV_FAILED;
		return 0;
	}
	if (step == STEP_CONFIG_HEADER) {
		const uint32_t total = (uint32_t)(control_buffer[2] | control_buffer[3] << 8);
		configuration_value = control_buffer[5];
		step = STEP_CONFIG_FULL;
		control_submit(0x80, 6, 0x0200, 0, (uint16_t)(total < DESCRIPTOR_MAX ? total : DESCRIPTOR_MAX), control_buffer);
	} else if (step == STEP_CONFIG_FULL) {
		const uint32_t total = (uint32_t)(control_buffer[2] | control_buffer[3] << 8);
		const uint32_t shown = total < DESCRIPTOR_MAX ? total : DESCRIPTOR_MAX;
		for (uint32_t at = 0; at < shown; at += 48)
			rec_push(REC_CONFIG, "configuration descriptor", (int32_t)at, (int32_t)total, control_buffer + at,
				shown - at < 48 ? shown - at : 48);
		step = STEP_SET_CONFIG;
		control_submit(0x00, 9, configuration_value, 0, 0, NULL);
	} else if (step == STEP_SET_CONFIG) {
		// The standard Bluetooth dongle: events on the interrupt IN endpoint 0x81, 16 bytes, every millisecond.
		const int32_t opened = UsbdOpenEndpoint(node_in_use, USBD_TYPE_INTERRUPT, 0x81, 16, 1, &interrupt_in);
		rec_push(REC_NOTE, "opened the event endpoint, result", opened, (int32_t)interrupt_in.endpoint, NULL, 0);
		interrupt_open = 1;
		// The data pipes: bulk, 64 bytes a packet, 0x82 in and 0x02 out.
		const int32_t bulk_a = UsbdOpenEndpoint(node_in_use, 2, 0x82, 64, 0, &bulk_in);
		bulk_in_open = 1;
		const int32_t bulk_b = UsbdOpenEndpoint(node_in_use, 2, 0x02, 64, 0, &bulk_out);
		bulk_out_open = 1;
		rec_push(REC_NOTE, "opened the data endpoints, results", bulk_a, bulk_b, NULL, 0);
		step = STEP_RUN;
		dev_state = DEV_RESETTING;
		interrupt_queue();
		bulk_in_queue();
		hci_send(OP_RESET, NULL, 0);
	} else {
		cmd_pump();
	}
	return 0;
}

// ---- USB controllers: a DualShock 4 or a DualSense plugged into the console. The kernel offers each interface of the device to the
// class drivers, and the HID one (interface 3, class 3: an interrupt IN endpoint 0x84 and an interrupt OUT endpoint 0x03, 64 bytes)
// is taken here. Its input reports (0x01, 64 bytes) become the same nine bytes as a Bluetooth controller's, in a slot of the shared
// block that no Bluetooth link holds, so everything above (the dashboard, games, the Guide, rumble) treats it as one more controller.
enum { USB_PADS = 2, USB_FREE = 0, USB_CLAIMED, USB_SETUP, USB_RUN, USB_CLOSING };
// A block for UsbdQueueIsochTransfer on a high speed device, as the 17559 kernel's code reads it. The packet lengths go beside it, one
// for each microframe (125 us), 48 at most; every eight make one of the endpoint's 16 hardware descriptors, one a millisecond. The
// callback gets the block, a status for each packet and a length for each.
typedef struct {
	uint32_t endpoint;
	void *callback;
	uint32_t saved_endpoint;
	uint32_t link;
	uint8_t *buffer;
	uint32_t length;
	uint8_t packets, start_slot, high_speed, spare;
} IsoTransfer;
// The DualSense's speaker stream: endpoint 0x01 of interface 1 (alternate 1), four channels of 16 bits at 48 kHz, so 384 bytes each
// millisecond, sent in the first microframe of each. Three transfers of 4 ms are kept queued (12 of the 16 descriptors).
enum { AUDIO_OFF, AUDIO_SELECTING, AUDIO_PLAYING, AUDIO_FAILED };
enum { AUDIO_TRANSFERS = 3, AUDIO_MS = 4, AUDIO_PACKETS = AUDIO_MS * 8, AUDIO_BYTES_MS = 384, AUDIO_MAX_PACKET = 392 };
typedef struct {
	volatile uint32_t state;
	void *volatile node;
	uint16_t pid;
	uint8_t slot, is5;
	// The pad's own Bluetooth address, as it reports it over USB (in the order it gives, or the reverse of it): whether a Bluetooth
	// link is this same pad.
	uint8_t mac[6], mac_ok, step, lit;
	Control control __attribute__((aligned(16)));
	Transfer in __attribute__((aligned(16)));
	Transfer out __attribute__((aligned(16)));
	Transfer closer_in __attribute__((aligned(16)));
	Transfer closer_out __attribute__((aligned(16)));
	Transfer closer_control __attribute__((aligned(16)));
	volatile uint32_t control_busy, in_pending, out_pending, out_dirty, in_open, out_open, control_open, cancel_sent, close_phase;
	volatile uint32_t errors, reports;
	Transfer audio_ep __attribute__((aligned(16)));
	Transfer closer_audio __attribute__((aligned(16)));
	IsoTransfer audio[AUDIO_TRANSFERS] __attribute__((aligned(16)));
	volatile uint32_t audio_state, audio_open, audio_pending, audio_completed, audio_bad, audio_status;
	uint8_t headphones, pad_click;
} UsbPad;
static UsbPad upads[USB_PADS] __attribute__((aligned(16)));
static uint8_t usb_in_buffer[USB_PADS][0x1000] __attribute__((aligned(0x1000)));
static uint8_t usb_out_buffer[USB_PADS][0x1000] __attribute__((aligned(0x1000)));
static uint8_t usb_control_buffer[USB_PADS][0x1000] __attribute__((aligned(0x1000)));

static long usb_in_done(Transfer *t, long status);
static void usb_drop_twin(UsbPad *p);
static long usb_out_done(Transfer *t, long status);
static long usb_control_done(Transfer *t, long status);
static long usb_close_done(Transfer *t, long status);
static void audio_begin(UsbPad *p);
static void audio_selected(UsbPad *p, long status);
static void usb_close_step(UsbPad *p);
static void usb_send_pad(UsbPad *p);

static bool usb_active(void)
{
	for (uint32_t i = 0; i < USB_PADS; i++)
		if (upads[i].state == USB_RUN)
			return true;
	return false;
}

static UsbPad *usb_pad_of(const void *t)
{
	for (uint32_t i = 0; i < USB_PADS; i++)
		if ((uintptr_t)t - (uintptr_t)&upads[i] < sizeof upads[i])
			return &upads[i];
	return NULL;
}

static UsbPad *usb_reserve(uint16_t pid)
{
	for (uint32_t i = 0; i < USB_PADS; i++) {
		if (upads[i].state != USB_FREE)
			continue;
		int slot = -1;
		// A slot that is still bound to the system but empty first, so that the pad keeps that slot's user.
		slot = best_ghost_slot();
		for (int k = LINK_MAX - 1; k >= 0 && slot < 0; k--)
			if (!usb_used[k] && links[k].stage == LK_FREE && !shared.connected[k]) {
				slot = k;
				break;
			}
		if (slot < 0)
			return NULL;
		UsbPad *const p = &upads[i];
		uint8_t *const raw = (uint8_t *)p;
		for (uint32_t k = 0; k < sizeof *p; k++)
			raw[k] = 0;
		p->pid = pid;
		p->slot = (uint8_t)slot;
		p->is5 = pid == 0x0CE6 || pid == 0x0DF2;
		usb_used[slot] = 1;
		p->state = USB_CLAIMED;
		return p;
	}
	return NULL;
}

static void usb_control_submit(UsbPad *p, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length, void *buffer)
{
	if (buffer)
		for (uint32_t i = 0; i < 32; i++)
			((uint8_t *)buffer)[i] = 0;
	p->control.t.saved_endpoint = p->control.t.endpoint;
	p->control.t.callback = (void *)usb_control_done;
	p->control.t.flags = 1;
	p->control.t.state = 0;
	p->control.t.buffer = length ? buffer : NULL;
	p->control.t.length = length;
	p->control.request_type = type;
	p->control.request = request;
	p->control.value = __builtin_bswap16(value);
	p->control.index = __builtin_bswap16(index);
	p->control.length = __builtin_bswap16(length);
	p->control_busy = 1;
	UsbdQueueAsyncTransfer(p->node, &p->control);
}

static void usb_in_queue(UsbPad *p)
{
	uint8_t *const b = usb_in_buffer[p - upads];
	for (uint32_t i = 0; i < 64; i++)
		b[i] = 0;
	p->in.saved_endpoint = p->in.endpoint;
	p->in.callback = (void *)usb_in_done;
	p->in.flags = 1;
	p->in.state = 0;
	p->in.buffer = b;
	p->in.length = 64;
	p->in_pending = 1;
	UsbdQueueAsyncTransfer(p->node, &p->in);
}

static void (*queue_isoch)(void *node, IsoTransfer *t, const uint16_t *lengths);
static uint8_t audio_buffer[USB_PADS][AUDIO_TRANSFERS][0x1000] __attribute__((aligned(0x1000)));
static uint16_t audio_lengths[AUDIO_PACKETS];

// The sound on its way to the pad: a ring of stereo samples for each of the console's sound clients, written where the client hands its
// frame to the kernel (one writer a ring) and read here on Usbd's DPC (the one reader).
enum { RINGS = 3, RING_FRAMES = 4096, RING_MASK = RING_FRAMES - 1, MS_FRAMES = 48, CHUNK = MS_FRAMES * AUDIO_MS,
	// The fill that starts a ring playing, and the two the reader steers between (the console's sound clock and USB's differ a little).
	RING_START = 1024, RING_LOW = 512, RING_HIGH = 1536 };
typedef struct {
	volatile uint32_t driver, last_at, write, read, primed;
	int16_t samples[RING_FRAMES][2];
} SoundRing;
static SoundRing rings[RINGS];
static void *volatile audio_owner; // the one pad or sound device that is playing

// ---- a USB headset or sound device (USB Audio Class 1) on a full speed port, which the console's OHCI controller serves.
// UsbdQueueIsochTransfer takes the same block there, read from kernel 17559's code at 0x800DC9A8: one packet each
// millisecond, EIGHT at most in a transfer (it fills the controller's eight offsets without looking), and the callback
// gets that many statuses. A transfer that is cancelled comes back through the same callback.
enum { HEAD_FREE, HEAD_CLAIMED, HEAD_SETUP, HEAD_RUN, HEAD_FAILED, HEAD_CLOSING };
enum { HEAD_PACKETS = 8, HEAD_SAMPLES = HEAD_PACKETS * 48, HEAD_TRANSFERS = 3, HEAD_CONFIG_MOST = 1024 };
enum { HS_HEADER, HS_CONFIG, HS_CURRENT, HS_SET_CONFIG, HS_SET_ALT, HS_SET_RATE, HS_MUTE, HS_VOLUME_NOW, HS_VOLUME_MOST,
	HS_VOLUME_SET };
// Usbd's host controllers, by the low two bits of a node's byte 8; bit 1 of a controller's byte 150 says it is OHCI.
enum { K_HOSTS = 0x801A8230 };
typedef struct {
	volatile uint32_t state;
	void *volatile node;
	uint16_t vid, pid, max_packet;
	uint8_t step, config, interface, alternate, endpoint, sample_bytes, set_rate;
	// The device's own mute and volume for what comes over USB: its feature unit, and which channels have which.
	uint8_t control_interface, unit, mutes, volumes, channel;
	int16_t volume;
	Control control __attribute__((aligned(16)));
	Transfer audio_ep __attribute__((aligned(16)));
	Transfer closer_audio __attribute__((aligned(16)));
	Transfer closer_control __attribute__((aligned(16)));
	IsoTransfer audio[HEAD_TRANSFERS] __attribute__((aligned(16)));
	volatile uint32_t control_busy, control_open, audio_open, pending, completed, bad, status;
} UsbHead;
static UsbHead head __attribute__((aligned(16)));
static uint8_t head_buffer[HEAD_TRANSFERS][0x1000] __attribute__((aligned(0x1000)));
static uint8_t head_control_buffer[0x1000] __attribute__((aligned(0x1000)));
static uint16_t head_lengths[HEAD_PACKETS];
static int32_t head_mix[HEAD_SAMPLES][2];
static volatile uint32_t head_allowed, head_level = 6;
static volatile uint32_t audio_underruns, audio_overruns;
static volatile uint32_t speaker_on, volume_level = 7, headphone_level = 4;
// The speaker setting 'USB only': nothing is sent over Bluetooth, which leaves the radio to the controls.
static volatile uint32_t bt_usb_only;
// What a sample is multiplied by, in 256ths, for each volume: 7 is the sound as it is mixed.
static const uint16_t volume_gain[11] = { 0, 16, 32, 64, 96, 128, 181, 256, 362, 512, 724 };
// Headphones are far more sensitive than the speaker, so theirs start much lower (the first is 38 dB down, where the
// speaker's is 24) and reach the same top.
static const uint16_t headphone_gain[11] = { 0, 3, 6, 12, 22, 40, 72, 128, 256, 512, 724 };

// Whether the pad is heard at all: through headphones always, through its speaker when that is switched on.
static bool audio_audible(const UsbPad *p)
{
	return p->headphones || speaker_on;
}

static int32_t clip16(int32_t v)
{
	return v > 32767 ? 32767 : v < -32768 ? -32768 : v;
}

// The next count samples of all the console's sound clients together.
static void audio_mix(int32_t (*mix)[2], uint32_t count)
{
	for (uint32_t i = 0; i < count; i++)
		mix[i][0] = mix[i][1] = 0;
	for (uint32_t n = 0; n < RINGS; n++) {
		SoundRing *const r = &rings[n];
		const uint32_t write = r->write, read = r->read, fill = write - read;
		BARRIER();
		if (!r->primed) {
			if (fill < RING_START)
				continue;
			r->primed = 1;
		}
		if (fill <= count) {
			r->primed = 0;
			audio_underruns++;
			continue;
		}
		const uint32_t take = fill > RING_HIGH ? count + count / CHUNK : fill < RING_LOW ? count - count / CHUNK : count;
		for (uint32_t i = 0; i < count; i++) {
			const int16_t *const sample = r->samples[(read + i * take / count) & RING_MASK];
			mix[i][0] += sample[0];
			mix[i][1] += sample[1];
		}
		BARRIER();
		r->read = read + take;
	}
}

static void audio_fill(UsbPad *p, uint8_t *buffer)
{
	static int32_t mix[CHUNK][2];
	// The sound goes to one place: a headset that is plugged in has it, and a pad gets it back when the headset goes.
	if (!audio_owner)
		audio_owner = p;
	if (audio_owner == p)
		audio_mix(mix, CHUNK);
	else
		for (uint32_t i = 0; i < CHUNK; i++)
			mix[i][0] = mix[i][1] = 0;
	uint16_t *out = (uint16_t *)buffer;
	const bool stereo = p->headphones != 0;
	// The jack and the speaker each have their own volume.
	const uint32_t level = p->headphones ? headphone_level : volume_level;
	const int32_t gain = audio_audible(p) ? (p->headphones ? headphone_gain : volume_gain)[level <= 10 ? level : 10] : 0;
	for (uint32_t i = 0; i < CHUNK; i++) {
		int32_t left = mix[i][0], right = mix[i][1];
		// The speaker plays the second channel only: both get the two sides together.
		if (!stereo)
			left = right = (left + right) / 2;
		*out++ = __builtin_bswap16((uint16_t)clip16(clip16(left) * gain >> 8));
		*out++ = __builtin_bswap16((uint16_t)clip16(clip16(right) * gain >> 8));
		*out++ = 0;
		*out++ = 0;
	}
}

static void audio_done(IsoTransfer *t, const uint32_t *status, const uint16_t *lengths);

static void audio_submit(UsbPad *p, uint32_t which)
{
	IsoTransfer *const t = &p->audio[which];
	uint8_t *const buffer = audio_buffer[p - upads][which];
	audio_fill(p, buffer);
	t->endpoint = p->audio_ep.endpoint;
	t->saved_endpoint = p->audio_ep.endpoint;
	t->callback = (void *)audio_done;
	t->link = 0;
	t->buffer = buffer;
	t->length = AUDIO_MS * AUDIO_BYTES_MS;
	t->packets = AUDIO_PACKETS;
	t->start_slot = t->high_speed = t->spare = 0;
	p->audio_pending++;
	BARRIER();
	queue_isoch(p->node, t, audio_lengths);
}

static void audio_done(IsoTransfer *t, const uint32_t *status, const uint16_t *lengths)
{
	(void)lengths;
	UsbPad *const p = usb_pad_of(t);
	if (!p)
		return;
	p->audio_pending--;
	p->audio_completed++;
	for (uint32_t i = 0; i < AUDIO_PACKETS; i += 8)
		if (status[i] != 0) {
			p->audio_bad++;
			p->audio_status = status[i];
		}
	if (p->state == USB_CLOSING) {
		usb_close_step(p);
		return;
	}
	if (p->state == USB_RUN && p->audio_state == AUDIO_PLAYING)
		audio_submit(p, (uint32_t)(t - p->audio));
}

// The interface's alternate setting with the endpoint is chosen first.
static void audio_begin(UsbPad *p)
{
	if (!queue_isoch || audio_owner || p->audio_state != AUDIO_OFF || p->control_busy || !p->control_open)
		return;
	// Only a high speed device takes the kernel's path that was read (bits 5 and 6 of the node's byte 8).
	const uint8_t speed = ((const uint8_t *)p->node)[8];
	rec_push(REC_NOTE, "audio: starting; the node's byte 8", speed, p->slot, NULL, 0);
	if ((speed & 0x60) != 0x40) {
		p->audio_state = AUDIO_FAILED;
		rec_push(REC_NOTE, "audio: not a high speed device, nothing done", 0, 0, NULL, 0);
		return;
	}
	p->audio_state = AUDIO_SELECTING;
	usb_control_submit(p, 0x01, 11, 1, 1, 0, NULL);
}

static void audio_selected(UsbPad *p, long status)
{
	if (status != 0) {
		p->audio_state = AUDIO_FAILED;
		rec_push(REC_NOTE, "audio: the audio interface wasn't selected, status", (int32_t)status, 0, NULL, 0);
		return;
	}
	// Type 1 is isochronous; the fifth number is the packets a microframe may carry (the kernel keeps it as the descriptor's "mult").
	const int32_t opened = UsbdOpenEndpoint(p->node, 1, 0x01, AUDIO_MAX_PACKET, 1, &p->audio_ep);
	rec_push(REC_NOTE, "audio: opened the audio endpoint, result", opened, (int32_t)p->audio_ep.endpoint, NULL, 0);
	if (opened < 0 || !p->audio_ep.endpoint) {
		p->audio_state = AUDIO_FAILED;
		return;
	}
	p->audio_open = 1;
	for (uint32_t i = 0; i < AUDIO_PACKETS; i++)
		audio_lengths[i] = i % 8 == 0 ? AUDIO_BYTES_MS : 0;
	// What is in the rings is old.
	for (uint32_t i = 0; i < RINGS; i++) {
		rings[i].read = rings[i].write;
		rings[i].primed = 0;
	}
	p->audio_state = AUDIO_PLAYING;
	BARRIER();
	audio_owner = p;
	// The speaker is switched on through the output report.
	usb_send_pad(p);
	for (uint32_t i = 0; i < AUDIO_TRANSFERS; i++)
		audio_submit(p, i);
	rec_push(REC_NOTE, "audio: the transfers are queued", AUDIO_TRANSFERS, 0, NULL, 0);
}

// The motors, the light bar and the player lights: a DualShock 4's output report is 0x05 (32 bytes), a DualSense's 0x02 (63 bytes).
static void usb_send_pad(UsbPad *p)
{
	if (p->state != USB_RUN || !p->out_open)
		return;
	if (p->out_pending) {
		p->out_dirty = 1;
		return;
	}
	uint8_t *const b = usb_out_buffer[p - upads];
	for (uint32_t i = 0; i < 64; i++)
		b[i] = 0;
	const uint32_t strong = shared.rumble[p->slot][0], weak = shared.rumble[p->slot][1];
	uint8_t c[3];
	(void)light_for(p->mac_ok ? p->mac : NULL, c);
	uint32_t length;
	if (p->is5) {
		b[0] = 0x02;
		b[1] = 0x03;
		b[2] = 0x14;
		b[3] = ds5_right(strong, weak);
		b[4] = ds5_left(strong, weak);
		b[39] = p->lit ? 0x04 : 0x06;
		b[42] = 0x02;
		b[44] = player_lights(p->slot);
		b[45] = c[0];
		b[46] = c[1];
		b[47] = c[2];
		if (p->audio_state == AUDIO_PLAYING) {
			b[1] |= 0xB0; // the headphone and speaker volumes and the audio path are valid
			b[2] |= 0x80; // the second audio control is valid
			b[5] = 0x60;
			b[6] = 0x64;
			b[8] = p->headphones ? 0x00 : 0x30; // the headphones in stereo, or the internal speaker
			b[38] = 0x05; // the speaker preamplifier, as over Bluetooth (state[37])
		}
		length = 63;
	} else {
		b[0] = 0x05;
		b[1] = 0x03;
		b[4] = (uint8_t)(weak ? 112 + weak * 143 / 255 : 0);
		b[5] = (uint8_t)(strong ? 48 + strong * 207 / 255 : 0);
		b[6] = c[0];
		b[7] = c[1];
		b[8] = c[2];
		length = 32;
	}
	p->lit = 1;
	p->out.saved_endpoint = p->out.endpoint;
	p->out.callback = (void *)usb_out_done;
	p->out.flags = 1;
	p->out.state = 0;
	p->out.buffer = b;
	p->out.length = length;
	p->out_pending = 1;
	p->out_dirty = 0;
	UsbdQueueAsyncTransfer(p->node, &p->out);
}

static void usb_send_outputs(void)
{
	for (uint32_t i = 0; i < USB_PADS; i++)
		usb_send_pad(&upads[i]);
}

// Lets go of the device a step at a time, as the dongle's is.
static void usb_close_step(UsbPad *p)
{
	void *const node = p->node;
	if (!node)
		return;
	if (p->control_busy || p->in_pending || p->out_pending || p->audio_pending) {
		if (!p->cancel_sent) {
			p->cancel_sent = 1;
			if (p->in_pending)
				UsbdCancelAsyncTransfer(&p->in);
			if (p->out_pending)
				UsbdCancelAsyncTransfer(&p->out);
		}
		return;
	}
	if (p->close_phase == 0) {
		p->close_phase = 1;
		if (p->in_open) {
			p->in_open = 0;
			p->closer_in.callback = (void *)usb_close_done;
			p->closer_in.flags = 1;
			p->closer_in.state = 0;
			p->closer_in.saved_endpoint = p->in.endpoint;
			UsbdQueueCloseEndpoint(node, &p->closer_in);
			return;
		}
	}
	if (p->close_phase == 1) {
		p->close_phase = 2;
		if (p->out_open) {
			p->out_open = 0;
			p->closer_out.callback = (void *)usb_close_done;
			p->closer_out.flags = 1;
			p->closer_out.state = 0;
			p->closer_out.saved_endpoint = p->out.endpoint;
			UsbdQueueCloseEndpoint(node, &p->closer_out);
			return;
		}
	}
	if (p->close_phase == 2 && p->audio_open) {
		p->audio_open = 0;
		p->closer_audio.callback = (void *)usb_close_done;
		p->closer_audio.flags = 1;
		p->closer_audio.state = 0;
		p->closer_audio.saved_endpoint = p->audio_ep.endpoint;
		UsbdQueueCloseEndpoint(node, &p->closer_audio);
		return;
	}
	if (p->close_phase == 2) {
		p->close_phase = 3;
		if (p->control_open) {
			p->control_open = 0;
			p->closer_control.callback = (void *)usb_close_done;
			p->closer_control.flags = 1;
			p->closer_control.state = 0;
			p->closer_control.saved_endpoint = p->control.t.endpoint;
			UsbdQueueCloseDefaultEndpoint(node, &p->closer_control);
			return;
		}
	}
	if (p->close_phase == 3) {
		p->close_phase = 4;
		p->node = NULL;
		UsbdRemoveDeviceComplete(node);
		rec_push(REC_NOTE, "a USB controller was let go, slot", p->slot, 0, NULL, 0);
		usb_used[p->slot] = 0;
		p->state = USB_FREE;
	}
}

static void usb_begin_close(UsbPad *p)
{
	if (!p->node || p->state == USB_CLOSING || p->state == USB_FREE)
		return;
	p->state = USB_CLOSING;
	if (audio_owner == p) {
		audio_owner = NULL;
		rec_push(REC_NOTE, "audio: stopped; transfers completed, milliseconds with an error", (int32_t)p->audio_completed,
			(int32_t)p->audio_bad, NULL, 0);
	}
	shared.connected[p->slot] = 0;
	shared.rumble[p->slot][0] = shared.rumble[p->slot][1] = 0;
	p->cancel_sent = 0;
	p->close_phase = 0;
	usb_close_step(p);
}

static long usb_close_done(Transfer *t, long status)
{
	(void)status;
	UsbPad *const p = usb_pad_of(t);
	if (p)
		usb_close_step(p);
	return 0;
}

static long usb_control_done(Transfer *t, long status)
{
	UsbPad *const p = usb_pad_of(t);
	if (!p)
		return 0;
	p->control_busy = 0;
	if (p->state == USB_CLOSING) {
		usb_close_step(p);
		return 0;
	}
	if (p->state == USB_RUN && p->audio_state == AUDIO_SELECTING) {
		audio_selected(p, status);
		return 0;
	}
	if (p->state == USB_SETUP && p->step == 0 && status == 0) {
		// Configured: now the pad's own Bluetooth address (a feature report: 0x09 of a DualSense, 0x12 of a DualShock 4).
		p->step = 1;
		usb_control_submit(p, 0xA1, 0x01, p->is5 ? 0x0309 : 0x0312, 3, p->is5 ? 20 : 16, usb_control_buffer[p - upads]);
		return 0;
	}
	if (p->state == USB_SETUP && p->step == 1) {
		p->step = 2;
		if (status == 0) {
			const uint8_t *const b = usb_control_buffer[p - upads];
			for (uint32_t i = 0; i < 6; i++)
				p->mac[i] = b[1 + i];
			p->mac_ok = 1;
			{
				// The slot this pad has, whether it is empty or its Bluetooth link is still up: USB takes it over, so the console sees one
				// controller that stays, with the same user (the link is dropped at the pad's first report).
				int own = -1;
				for (int i = 0; i < LINK_MAX; i++)
					if (i != p->slot && !usb_used[i] && slot_known[i] && addr_same(slot_addr[i], p->mac))
						own = i;
				if (own >= 0) {
					usb_used[p->slot] = 0;
					usb_used[own] = 1;
					p->slot = (uint8_t)own;
				}
				slot_remember(p->slot, p->mac);
			}
			rec_push(REC_NOTE, "a USB controller's address was read, slot", p->slot, (int32_t)(p->mac[0] << 24 | p->mac[1] << 16 | p->mac[2] << 8 | p->mac[3]),
				NULL, 0);
		} else {
			rec_push(REC_NOTE, "a USB controller's address couldn't be read, status", (int32_t)status, p->slot, NULL, 0);
		}
		status = 0;
		if (audio_probe) {
			// The whole configuration descriptor: where the audio interfaces and their endpoints are.
			uint8_t *const b = usb_control_buffer[p - upads];
			for (uint32_t i = 0; i < 512; i++)
				b[i] = 0;
			p->step = 3;
			usb_control_submit(p, 0x80, 6, 0x0200, 0, 512, b);
			return 0;
		}
	}
	if (p->state == USB_SETUP && p->step == 3) {
		p->step = 4;
		if (status == 0) {
			const uint8_t *const b = usb_control_buffer[p - upads];
			uint32_t total = (uint32_t)(b[2] | b[3] << 8);
			if (total > 512)
				total = 512;
			for (uint32_t at = 0; at < total; at += 32)
				rec_push(REC_AUDIODESC, "configuration", (int32_t)at, (int32_t)total, b + at, total - at < 32 ? total - at : 32);
		} else {
			rec_push(REC_NOTE, "the configuration descriptor couldn't be read, status", (int32_t)status, p->slot, NULL, 0);
		}
		status = 0;
	}
	if (status != 0) {
		rec_push(REC_NOTE, "a USB controller's setup failed, status", (int32_t)status, p->slot, NULL, 0);
		return 0;
	}
	if (p->state == USB_SETUP) {
		const int32_t a = UsbdOpenEndpoint(p->node, USBD_TYPE_INTERRUPT, 0x84, 64, 4, &p->in);
		p->in_open = 1;
		const int32_t b = UsbdOpenEndpoint(p->node, USBD_TYPE_INTERRUPT, 0x03, 64, 4, &p->out);
		p->out_open = 1;
		rec_push(REC_NOTE, "opened a USB controller's endpoints, results", a, b, NULL, 0);
		p->state = USB_RUN;
		usb_in_queue(p);
	}
	return 0;
}

static long usb_out_done(Transfer *t, long status)
{
	UsbPad *const p = usb_pad_of(t);
	if (!p)
		return 0;
	p->out_pending = 0;
	if (p->state == USB_CLOSING) {
		usb_close_step(p);
		return 0;
	}
	if (status != 0 && p->errors < 3)
		rec_push(REC_NOTE, "a USB controller's output failed, status", (int32_t)status, p->slot, NULL, 0);
	if (p->out_dirty)
		usb_send_pad(p);
	return 0;
}

static long usb_in_done(Transfer *t, long status)
{
	UsbPad *const p = usb_pad_of(t);
	if (!p)
		return 0;
	p->in_pending = 0;
	if (p->state == USB_CLOSING) {
		usb_close_step(p);
		return 0;
	}
	if (status != 0) {
		p->errors++;
		if (p->errors <= 3)
			rec_push(REC_NOTE, "a USB controller's input failed, status", (int32_t)status, p->slot, NULL, 0);
		// A pad that was pulled out is let go by the kernel; until then a failing pipe isn't hammered.
		if (p->errors <= 20)
			usb_in_queue(p);
		return 0;
	}
	const uint8_t *const d = usb_in_buffer[p - upads];
	if (d[0] == 0x01) {
		uint8_t r[9];
		if (p->is5) {
			// The DualSense's: sticks, the two triggers, a counter, then the buttons (the hat with the four, then the rest).
			r[0] = d[1];
			r[1] = d[2];
			r[2] = d[3];
			r[3] = d[4];
			r[4] = d[8];
			r[5] = d[9];
			r[6] = d[10];
			r[7] = d[5];
			r[8] = d[6];
		} else {
			// The DualShock 4's are the Bluetooth ones, the same nine bytes after the report's number.
			for (uint32_t i = 0; i < 9; i++)
				r[i] = d[1 + i];
		}
		for (uint32_t i = 0; i < 9; i++)
			shared.pad[p->slot][i] = r[i];
		p->errors = 0;
		if (p->reports == 0) {
			rec_push(REC_NOTE, "a USB controller sends reports, slot", p->slot, (int32_t)p->pid, NULL, 0);
			usb_drop_twin(p);
			shared.connected[p->slot] = 1;
			usb_send_pad(p);
		}
		shared.connected[p->slot] = 1;
		shared.sequence++;
		p->reports++;
		// The sound starts about a second after the pad is up (and again later, if another pad had it and has gone).
		if (audio_wanted && p->is5 && p->reports % 250 == 249)
			audio_begin(p);
		// Headphones in the pad's jack: bit 0 of byte 54 of its report.
		if (p->is5 && p->audio_state == AUDIO_PLAYING && (d[54] & 1) != p->headphones) {
			p->headphones = d[54] & 1;
			rec_push(REC_NOTE, "audio: headphones in the pad's jack", p->headphones, d[54], NULL, 0);
			usb_send_pad(p);
		}
		// A click of the touchpad (bit 1 of byte 10), with the first finger's place across it (0 to 1919): bytes 33 to 36.
		if (p->is5 && !head_click(&p->pad_click, (d[10] >> 1) & 1, d + 33) && p->audio_state == AUDIO_PLAYING) {
			const uint8_t click = (d[10] >> 1) & 1;
			if (click && !p->pad_click && !(d[33] & 0x80) && audio_audible(p)) {
				const uint32_t x = (uint32_t)(d[34] | (d[35] & 0x0F) << 8);
				// The volume of what is playing now: the jack's or the speaker's.
				volatile uint32_t *const level = p->headphones ? &headphone_level : &volume_level;
				if (x >= 960 && *level < 10)
					(*level)++;
				else if (x < 960 && *level > 0)
					(*level)--;
				rec_push(REC_NOTE, p->headphones ? "audio: the touchpad set the headphone volume to, finger at" :
					"audio: the touchpad set the speaker volume to, finger at", (int32_t)*level, (int32_t)x, NULL, 0);
			}
			p->pad_click = click;
		}
	}
	usb_in_queue(p);
	return 0;
}

static void usb_add(void *node)
{
	UsbPad *p = NULL;
	for (uint32_t i = 0; i < USB_PADS; i++)
		if (upads[i].state == USB_CLAIMED && !upads[i].node) {
			p = &upads[i];
			break;
		}
	UsbdAddDeviceComplete(node, 0);
	if (!p) {
		rec_push(REC_NOTE, "a Sony device was added with no slot reserved", 0, 0, NULL, 0);
		return;
	}
	p->node = node;
	const int32_t opened = UsbdOpenDefaultEndpoint(node, &p->control);
	rec_push(REC_NOTE, "opened a USB controller's control endpoint, result", opened, (int32_t)p->control.t.endpoint, NULL, 0);
	p->control_open = 1;
	p->state = USB_SETUP;
	// The device's one configuration.
	usb_control_submit(p, 0x00, 9, 1, 0, 0, NULL);
}

// Whether a Bluetooth link is the same pad as this USB one (the address read either way round).
static bool usb_is_link(const UsbPad *p, const Link *l)
{
	if (!p->mac_ok)
		return false;
	bool same = true, reversed = true;
	for (uint32_t i = 0; i < 6; i++) {
		if (p->mac[i] != l->address[i])
			same = false;
		if (p->mac[5 - i] != l->address[i])
			reversed = false;
	}
	return same || reversed;
}

// A Bluetooth link that is this pad: its address is the pad's, or, when the pad's couldn't be read, it is a connected pad of the same
// kind (a DualSense by its name).
static bool usb_link_twin(const UsbPad *p, const Link *l)
{
	if (l->stage < LK_ACL)
		return false;
	if (p->mac_ok)
		return usb_is_link(p, l);
	return l->stage == LK_CONNECTED && p->is5 == (name_is_dualsense(l->name) ? 1 : 0);
}

static void usb_hang_up(const Link *l)
{
	const uint8_t r[3] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8), 0x13 };
	hci_send(OP_DISCONNECT, r, 3);
	rec_push(REC_NOTE, "a pad plugged in by USB was also connected by Bluetooth: the link goes, link", (int32_t)(l - links), 0, NULL, 0);
}

static void usb_drop_twin(UsbPad *p)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (usb_link_twin(p, &links[i]))
			usb_hang_up(&links[i]);
}

// A Bluetooth link that has just connected while its pad is on USB.
static void usb_drop_if_twin(Link *l)
{
	for (uint32_t i = 0; i < USB_PADS; i++)
		if (upads[i].state == USB_RUN && usb_link_twin(&upads[i], l)) {
			usb_hang_up(l);
			return;
		}
}

static volatile uint32_t dedupe_link;

// The link is ended as the other side's own wish (0x13), which a pad takes as nothing more than a hang-up.
static void do_dedupe_disconnect(void)
{
	const Link *const l = &links[dedupe_link];
	if (l->stage >= LK_ACL) {
		const uint8_t r[3] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8), 0x13 };
		hci_send(OP_DISCONNECT, r, 3);
	}
}

static bool usb_remove(void *node)
{
	for (uint32_t i = 0; i < USB_PADS; i++)
		if (upads[i].node == node && upads[i].state != USB_FREE) {
			usb_begin_close(&upads[i]);
			return true;
		}
	return false;
}

static void head_close_step(void);
static void head_done(IsoTransfer *t, const uint32_t *status, const uint16_t *lengths);

// A click of a DualSense's touchpad while a headset plays: the right half is louder, the left quieter. finger is the
// first finger's three bytes (bit 7 of the first: not touching; then its place across, 0 to 1919). False without a
// headset, when the touchpad is the pad's own volume as before.
static bool head_click(uint8_t *was, uint8_t click, const uint8_t *finger)
{
	if (head.state != HEAD_RUN)
		return false;
	if (click && !*was && !(finger[0] & 0x80)) {
		const uint32_t x = (uint32_t)(finger[1] | (finger[2] & 0x0F) << 8);
		if (x >= 960 && head_level < 10)
			head_level++;
		else if (x < 960 && head_level > 0)
			head_level--;
		rec_push(REC_NOTE, "headset: the touchpad set the volume to, finger at", (int32_t)head_level, (int32_t)x, NULL, 0);
	}
	*was = click;
	return true;
}

static void head_fill(uint8_t *out)
{
	if (audio_owner == &head)
		audio_mix(head_mix, HEAD_SAMPLES);
	else
		for (uint32_t i = 0; i < HEAD_SAMPLES; i++)
			head_mix[i][0] = head_mix[i][1] = 0;
	const int32_t gain = headphone_gain[head_level <= 10 ? head_level : 10];
	for (uint32_t i = 0; i < HEAD_SAMPLES; i++) {
		const int32_t pair[2] = { clip16(clip16(head_mix[i][0]) * gain >> 8), clip16(clip16(head_mix[i][1]) * gain >> 8) };
		for (uint32_t c = 0; c < 2; c++) {
			if (head.sample_bytes == 3)
				*out++ = 0;
			*out++ = (uint8_t)pair[c];
			*out++ = (uint8_t)(pair[c] >> 8);
		}
	}
}

static void head_submit(uint32_t which)
{
	IsoTransfer *const t = &head.audio[which];
	head_fill(head_buffer[which]);
	t->endpoint = head.audio_ep.endpoint;
	t->saved_endpoint = head.audio_ep.endpoint;
	t->callback = (void *)head_done;
	t->link = 0;
	t->buffer = head_buffer[which];
	t->length = HEAD_SAMPLES * 2u * head.sample_bytes;
	t->packets = HEAD_PACKETS;
	t->start_slot = t->high_speed = t->spare = 0;
	head.pending++;
	BARRIER();
	queue_isoch(head.node, t, head_lengths);
}

static void head_done(IsoTransfer *t, const uint32_t *status, const uint16_t *lengths)
{
	(void)lengths;
	head.pending--;
	head.completed++;
	for (uint32_t i = 0; i < HEAD_PACKETS; i++)
		if (status[i] != 0) {
			head.bad++;
			head.status = status[i];
		}
	if (head.state == HEAD_CLOSING)
		head_close_step();
	else if (head.state == HEAD_RUN)
		head_submit((uint32_t)(t - head.audio));
}

static void head_fail(const char *why, int32_t a)
{
	head.state = HEAD_FAILED;
	rec_push(REC_NOTE, why, a, (int32_t)(head.vid << 16 | head.pid), NULL, 0);
}

static void head_play(void)
{
	const uint8_t *const node = head.node;
	const uint8_t *const host = ((const uint8_t *const *)(uintptr_t)K_HOSTS)[node[8] & 3];
	if (!queue_isoch) {
		head_fail("headset: the console's sound is off, nothing done", 0);
		return;
	}
	// A high speed device, or one behind a hub on the other kind of controller, takes another path: not handled.
	if (!host || !(host[150] & 2)) {
		head_fail("headset: not on the full speed controller, nothing done; the node's byte 8", node[8]);
		return;
	}
	const int32_t opened = UsbdOpenEndpoint(head.node, 1, head.endpoint, head.max_packet, 1, &head.audio_ep);
	rec_push(REC_NOTE, "headset: opened the sound endpoint, result", opened, (int32_t)head.audio_ep.endpoint, NULL, 0);
	if (opened < 0 || !head.audio_ep.endpoint) {
		head_fail("headset: the endpoint didn't open", opened);
		return;
	}
	head.audio_open = 1;
	for (uint32_t i = 0; i < HEAD_PACKETS; i++)
		head_lengths[i] = (uint16_t)(48u * 2u * head.sample_bytes);
	// What is in the rings is old.
	for (uint32_t i = 0; i < RINGS; i++) {
		rings[i].read = rings[i].write;
		rings[i].primed = 0;
	}
	head.state = HEAD_RUN;
	BARRIER();
	audio_owner = &head;
	for (uint32_t i = 0; i < HEAD_TRANSFERS; i++)
		head_submit(i);
	rec_push(REC_NOTE, "headset: playing; bytes a sample, endpoint", head.sample_bytes, head.endpoint, NULL, 0);
}

// The first setting of a streaming interface that takes stereo PCM at 48 kHz in 16 or 24 bits.
static void head_request(uint8_t step, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length);

static void head_parse_controls(const uint8_t *d, uint32_t total)
{
	bool control = false;
	uint8_t from_usb = 0;
	for (uint32_t at = 0; at + 2 <= total;) {
		const uint32_t length = d[at];
		if (length < 2 || at + length > total)
			break;
		const uint8_t *const x = d + at;
		if (x[1] == 4 && length >= 9) {
			control = x[5] == 1 && x[6] == 1;
			if (control)
				head.control_interface = x[2];
		} else if (control && x[1] == 0x24 && length >= 8 && x[2] == 2 && x[4] == 1 && x[5] == 1) {
			from_usb = x[3];
		} else if (control && x[1] == 0x24 && length >= 8 && x[2] == 6 && from_usb && x[4] == from_usb && x[5]) {
			head.unit = x[3];
			// The master channel, then the left and the right.
			for (uint32_t c = 0; c < 3 && 6 + c * x[5] < length - 1u; c++) {
				if (x[6 + c * x[5]] & 1)
					head.mutes |= (uint8_t)(1u << c);
				if (x[6 + c * x[5]] & 2)
					head.volumes |= (uint8_t)(1u << c);
			}
		}
		at += length;
	}
}

// Unmutes each channel that can be, then sets each volume to 0 dB, or to the most the device has if that is less.
// Returns false once there is nothing more to ask. A device that refuses any of it is played to all the same.
static bool head_next_setting(void)
{
	for (; head.mutes; head.mutes &= (uint8_t)(head.mutes - 1)) {
		const uint32_t c = (uint32_t)__builtin_ctz(head.mutes);
		head.mutes &= (uint8_t)(head.mutes - 1);
		head_control_buffer[0] = 0;
		head_request(HS_MUTE, 0x21, 0x01, (uint16_t)(0x0100 | c), (uint16_t)(head.unit << 8 | head.control_interface), 1);
		return true;
	}
	if (head.volumes) {
		head.channel = (uint8_t)__builtin_ctz(head.volumes);
		head.volumes &= (uint8_t)(head.volumes - 1);
		head_request(HS_VOLUME_NOW, 0xA1, 0x81, (uint16_t)(0x0200 | head.channel), (uint16_t)(head.unit << 8 | head.control_interface), 2);
		return true;
	}
	return false;
}

static bool head_parse(const uint8_t *d, uint32_t total)
{
	bool streaming = false, pcm = false, format = false;
	for (uint32_t at = 0; at + 2 <= total;) {
		const uint32_t length = d[at];
		if (length < 2 || at + length > total)
			break;
		const uint8_t *const x = d + at;
		if (x[1] == 4 && length >= 9) {
			streaming = x[5] == 1 && x[6] == 2 && x[3] != 0;
			pcm = format = false;
			head.interface = x[2];
			head.alternate = x[3];
		} else if (streaming && x[1] == 0x24 && length >= 7 && x[2] == 1) {
			pcm = x[5] == 1 && x[6] == 0;
		} else if (streaming && x[1] == 0x24 && length >= 8 && x[2] == 2 && x[3] == 1) {
			bool at_48000 = false;
			if (x[7] == 0 && length >= 14)
				at_48000 = (uint32_t)(x[8] | x[9] << 8 | x[10] << 16) <= 48000 && (uint32_t)(x[11] | x[12] << 8 | x[13] << 16) >= 48000;
			for (uint32_t k = 0; k < x[7] && 11 + 3 * k <= length; k++)
				if ((uint32_t)(x[8 + 3 * k] | x[9 + 3 * k] << 8 | x[10 + 3 * k] << 16) == 48000)
					at_48000 = true;
			format = at_48000 && x[4] == 2 && (x[5] == 2 || x[5] == 3);
			head.sample_bytes = x[5];
			head.set_rate = x[7] != 1;
		} else if (streaming && pcm && format && x[1] == 5 && length >= 7 && !(x[2] & 0x80) && (x[3] & 3) == 1) {
			head.endpoint = x[2];
			head.max_packet = (uint16_t)((x[4] | x[5] << 8) & 0x7FF);
			if (head.max_packet >= 48u * 2u * head.sample_bytes && head.max_packet <= 1023)
				return true;
		}
		at += length;
	}
	return false;
}

static long head_control_done(Transfer *t, long status);

static void head_request(uint8_t step, uint8_t type, uint8_t request, uint16_t value, uint16_t index, uint16_t length)
{
	head.step = step;
	head.control.t.saved_endpoint = head.control.t.endpoint;
	head.control.t.callback = (void *)head_control_done;
	head.control.t.flags = 1;
	head.control.t.state = 0;
	head.control.t.buffer = length ? head_control_buffer : NULL;
	head.control.t.length = length;
	head.control.request_type = type;
	head.control.request = request;
	head.control.value = __builtin_bswap16(value);
	head.control.index = __builtin_bswap16(index);
	head.control.length = __builtin_bswap16(length);
	head.control_busy = 1;
	UsbdQueueAsyncTransfer(head.node, &head.control);
}

static long head_control_done(Transfer *t, long status)
{
	(void)t;
	head.control_busy = 0;
	if (head.state == HEAD_CLOSING) {
		head_close_step();
		return 0;
	}
	if (head.state != HEAD_SETUP)
		return 0;
	// A device may refuse to be told its rate, mute or volume: those failures are let by.
	if (status != 0 && head.step < HS_SET_RATE) {
		head_fail("headset: a request failed, step", head.step);
		return 0;
	}
	const uint8_t *const b = head_control_buffer;
	if (head.step == HS_HEADER) {
		uint32_t total = (uint32_t)(b[2] | b[3] << 8);
		head.config = b[5];
		if (total > HEAD_CONFIG_MOST)
			total = HEAD_CONFIG_MOST;
		head_request(HS_CONFIG, 0x80, 6, 0x0200, 0, (uint16_t)total);
	} else if (head.step == HS_CONFIG) {
		head_parse_controls(b, __builtin_bswap16(head.control.length));
		if (!head_parse(b, __builtin_bswap16(head.control.length)))
			head_fail("headset: no stereo 48 kHz output that can be used", 0);
		else
			head_request(HS_CURRENT, 0x80, 8, 0, 0, 1);
	} else if (head.step == HS_CURRENT && b[0] != head.config) {
		// Only if it isn't set: setting it again would reset the device's other interfaces, which others may hold.
		head_request(HS_SET_CONFIG, 0x00, 9, head.config, 0, 0);
	} else if (head.step == HS_CURRENT || head.step == HS_SET_CONFIG) {
		head_request(HS_SET_ALT, 0x01, 11, head.alternate, head.interface, 0);
	} else if (head.step == HS_SET_ALT && head.set_rate) {
		head_control_buffer[0] = 0x80;
		head_control_buffer[1] = 0xBB;
		head_control_buffer[2] = 0;
		head_request(HS_SET_RATE, 0x22, 1, 0x0100, head.endpoint, 3);
	} else if (head.step == HS_VOLUME_NOW) {
		head.volume = status ? 0 : (int16_t)(b[0] | b[1] << 8);
		rec_push(REC_NOTE, "headset: the volume was, in 1/256 dB, channel", head.volume, head.channel, NULL, 0);
		head_request(HS_VOLUME_MOST, 0xA1, 0x83, (uint16_t)(0x0200 | head.channel), (uint16_t)(head.unit << 8 | head.control_interface), 2);
	} else if (head.step == HS_VOLUME_MOST) {
		const int16_t most = status ? 0 : (int16_t)(b[0] | b[1] << 8);
		const int16_t wanted = most < 0 ? most : 0;
		rec_push(REC_NOTE, "headset: the most is, set to", most, wanted, NULL, 0);
		head_control_buffer[0] = (uint8_t)wanted;
		head_control_buffer[1] = (uint8_t)((uint16_t)wanted >> 8);
		head_request(HS_VOLUME_SET, 0x21, 0x01, (uint16_t)(0x0200 | head.channel), (uint16_t)(head.unit << 8 | head.control_interface), 2);
	} else {
		if (head.step == HS_MUTE || head.step == HS_VOLUME_SET)
			rec_push(REC_NOTE, "headset: a mute or volume setting, result", (int32_t)status, head.step, NULL, 0);
		if (!head_next_setting())
			head_play();
	}
	return 0;
}

static long head_closed(Transfer *t, long status)
{
	(void)t;
	(void)status;
	head_close_step();
	return 0;
}

static void head_close_step(void)
{
	void *const node = head.node;
	if (!node || head.control_busy || head.pending)
		return;
	if (head.audio_open) {
		head.audio_open = 0;
		head.closer_audio.callback = (void *)head_closed;
		head.closer_audio.flags = 1;
		head.closer_audio.state = 0;
		head.closer_audio.saved_endpoint = head.audio_ep.endpoint;
		UsbdQueueCloseEndpoint(node, &head.closer_audio);
		return;
	}
	if (head.control_open) {
		head.control_open = 0;
		head.closer_control.callback = (void *)head_closed;
		head.closer_control.flags = 1;
		head.closer_control.state = 0;
		head.closer_control.saved_endpoint = head.control.t.endpoint;
		UsbdQueueCloseDefaultEndpoint(node, &head.closer_control);
		return;
	}
	head.node = NULL;
	UsbdRemoveDeviceComplete(node);
	head.state = HEAD_FREE;
	rec_push(REC_NOTE, "headset: let go; transfers completed, milliseconds with an error", (int32_t)head.completed,
		(int32_t)head.bad, NULL, 0);
}

static void head_begin_close(void)
{
	if (!head.node || head.state == HEAD_CLOSING || head.state == HEAD_FREE)
		return;
	head.state = HEAD_CLOSING;
	if (audio_owner == &head)
		audio_owner = NULL;
	head_close_step();
}

// Whether the audio control interface at q has an input terminal fed from USB, which is a device that plays what it is
// sent. A microphone has none, and is left alone.
static bool head_plays(const uint8_t *q)
{
	for (uint32_t at = q[0]; at < 256;) {
		const uint8_t *const x = q + at;
		if (x[0] < 3 || x[1] != 0x24)
			return false;
		if (x[0] >= 8 && x[2] == 2 && x[4] == 1 && x[5] == 1)
			return true;
		at += x[0];
	}
	return false;
}

// An audio control interface of the first USB audio standard, on a device that plays: it is taken. Not Microsoft's own,
// which the console knows what to do with.
static bool head_claim(const uint8_t *q, uint16_t vid, uint16_t pid)
{
	if (!head_allowed || head.state != HEAD_FREE || vid == 0x054C || vid == 0x045E || (uintptr_t)q <= 0x10000000u || q[1] != 4 ||
			q[5] != 1 || q[6] != 1 || q[7] != 0 || q[0] < 9 || !head_plays(q))
		return false;
	uint8_t *const raw = (uint8_t *)&head;
	for (uint32_t i = 0; i < sizeof head; i++)
		raw[i] = 0;
	head.vid = vid;
	head.pid = pid;
	head.state = HEAD_CLAIMED;
	return true;
}

static bool head_add(void *node)
{
	const uint8_t *const d = UsbdGetDeviceDescriptor(node);
	if (head.state != HEAD_CLAIMED || head.node || !d || (uint16_t)(d[8] | d[9] << 8) != head.vid ||
			(uint16_t)(d[10] | d[11] << 8) != head.pid)
		return false;
	UsbdAddDeviceComplete(node, 0);
	head.node = node;
	const int32_t opened = UsbdOpenDefaultEndpoint(node, &head.control);
	rec_push(REC_NOTE, "headset: added; control endpoint result, vendor and product", opened,
		(int32_t)(head.vid << 16 | head.pid), NULL, 0);
	head.control_open = 1;
	head.state = HEAD_SETUP;
	head_request(HS_HEADER, 0x80, 6, 0x0200, 0, 9);
	return true;
}

// Usbd's callbacks: a device it offers, one it hands over, one that went away.
static uint32_t on_match(const uint8_t *interface_descriptor, const uint8_t *device_descriptor, Driver *self)
{
	(void)interface_descriptor;
	(void)self;
	const uint16_t vid = (uint16_t)(device_descriptor[8] | device_descriptor[9] << 8);
	const uint16_t pid = (uint16_t)(device_descriptor[10] | device_descriptor[11] << 8);
	// Every device the kernel offers is logged, taken or not: what other drivers (the HID driver in launch.ini) are offered too.
	rec_push(REC_NOTE, "a device was offered, vendor and product", (int32_t)(vid << 16 | pid),
		(int32_t)(device_descriptor[4] << 16 | device_descriptor[5] << 8 | device_descriptor[6]), NULL, 0);
	if (head_claim(interface_descriptor, vid, pid))
		return 1;
	// The USB probe: a Sony device's descriptors, and its interface's with the HID and endpoint descriptors that follow it. Never taken.
	if (vid == 0x054C) {
		rec_push(REC_USBPROBE, "Sony device descriptor", 0, 18, device_descriptor, 18);
		const uint8_t *const q = interface_descriptor;
		if ((uintptr_t)q > 0x10000000u && q[0] >= 9 && q[1] == 4) {
			uint8_t buf[64];
			uint32_t off = 0, endpoints = 0;
			const uint32_t want = q[4];
			for (uint32_t k = 0; k < 12; k++) {
				const uint32_t len = q[off];
				if (len < 2 || off + len > sizeof buf)
					break;
				for (uint32_t i = 0; i < len; i++)
					buf[off + i] = q[off + i];
				if (q[off + 1] == 5)
					endpoints++;
				off += len;
				if (endpoints >= want)
					break;
			}
			rec_push(REC_USBPROBE, "Sony interface descriptors, interface", q[2], (int32_t)off, buf, off);
		}
	}
	// A DualShock 4 or a DualSense: its HID interface is taken.
	if (vid == 0x054C && (pid == 0x05C4 || pid == 0x09CC || pid == 0x0CE6 || pid == 0x0DF2)) {
		const uint8_t *const q = interface_descriptor;
		if ((uintptr_t)q > 0x10000000u && q[1] == 4 && q[5] == 3 && usb_reserve(pid))
			return 1;
		return 0;
	}
	// Class E0, subclass 1, protocol 1: a Bluetooth radio.
	if (!(device_descriptor[4] == 0xE0 && device_descriptor[5] == 0x01 && device_descriptor[6] == 0x01))
		return 0;
	seen_add(vid, pid);
	if (!enabled_flag || chosen_vid == 0 || vid != chosen_vid || pid != chosen_pid || dev_state != DEV_NONE)
		return 0;
	dev_state = DEV_CLAIMING;
	return 1;
}

static void on_add_device(void *node)
{
	if (head_add(node))
		return;
	{
		const uint8_t *const dd = UsbdGetDeviceDescriptor(node);
		if (dd && dd[8] == 0x4C && dd[9] == 0x05) {
			usb_add(node);
			return;
		}
	}
	node_in_use = node;
	UsbdAddDeviceComplete(node, 0);
	const uint8_t *const descriptor = UsbdGetDeviceDescriptor(node);
	if (descriptor)
		rec_push(REC_DESCRIPTOR, "device descriptor", 0, 0, descriptor, 18);
	control_open = 0;
	interrupt_open = 0;
	interrupt_pending = 0;
	control_busy = 0;
	cmd_head = cmd_tail = cmd_in_flight = 0;
	acl_head = acl_tail = acl_out_busy = 0;
	acl_outstanding = 0;
	bulk_in_open = bulk_out_open = bulk_in_pending = bulk_out_pending = 0;
	acl_have = 0;
	for (uint32_t i = 0; i < LINK_MAX; i++)
		links[i].stage = LK_FREE;
	event_errors = 0;
	bulk_errors = 0;
	event_have = 0;
	for (uint32_t i = 0; i < sizeof control; i++)
		((volatile uint8_t *)&control)[i] = 0;
	const int32_t opened = UsbdOpenDefaultEndpoint(node, &control);
	rec_push(REC_NOTE, "opened the control endpoint, result", opened, (int32_t)control.t.endpoint, NULL, 0);
	control_open = 1;
	dev_state = DEV_SETUP;
	step = STEP_CONFIG_HEADER;
	control_submit(0x80, 6, 0x0200, 0, 9, control_buffer);
}

static void on_remove_device(void *node)
{
	if (usb_remove(node))
		return;
	if (head.node == node) {
		head_begin_close();
		return;
	}
	rec_push(REC_NOTE, "a device was removed, node, then the dongle's node", (int32_t)(uintptr_t)node, (int32_t)(uintptr_t)node_in_use, NULL, 0);
	if (node != node_in_use || dev_state == DEV_NONE) {
		// Not the dongle's: a pad that went again before it was added (its reservation is let go).
		for (uint32_t i = 0; i < USB_PADS; i++)
			if (upads[i].state == USB_CLAIMED && !upads[i].node) {
				usb_used[upads[i].slot] = 0;
				upads[i].state = USB_FREE;
				rec_push(REC_NOTE, "a pad that was offered went before it was added, slot", upads[i].slot, 0, NULL, 0);
			}
		return;
	}
	rec_push(REC_NOTE, "the dongle was unplugged", 0, 0, NULL, 0);
	{
		uint32_t motors = 0;
		for (uint32_t i = 0; i < LINK_MAX; i++)
			motors |= (uint32_t)(shared.rumble[i][0] | shared.rumble[i][1]);
		rec_push(REC_NOTE, "at that moment: tenths since a controller report, motors on",
			last_report_at ? (int32_t)(now_tenths() - last_report_at) : -1, motors != 0, NULL, 0);
	}
	begin_close();
}

static Driver driver;
static Kdpc work_dpc;
static void (*volatile work_function)(void);
static volatile uint32_t work_done;
static uint8_t usbd_processor;

static void work_routine(Kdpc *dpc, void *context, void *arg1, void *arg2)
{
	(void)dpc;
	(void)context;
	(void)arg1;
	(void)arg2;
	work_function();
	BARRIER();
	work_done = 1;
}

static void sleep_ms(uint32_t milliseconds)
{
	const int64_t interval = -(int64_t)milliseconds * 10000;
	(void)KeDelayExecutionThread(KERNEL_MODE, 0, &interval);
}

// Runs a function on Usbd's DPC, where Usbd's lists are safe to touch, and waits for it.
static bool run_on_usbd(void (*function)(void), uint32_t timeout_ms)
{
	work_function = function;
	work_done = 0;
	KeInitializeDpc(&work_dpc, (void *)work_routine, NULL);
	work_dpc.target_processor = usbd_processor;
	BARRIER();
	(void)KeInsertQueueDpc(&work_dpc, NULL, NULL);
	for (uint32_t waited = 0; waited < timeout_ms; waited += 10) {
		if (work_done)
			return true;
		sleep_ms(10);
	}
	return work_done != 0;
}

static void do_link(void)
{
	Driver *const head = (Driver *)(uintptr_t)K_DRIVER_LIST;
	driver.flink = head->flink;
	driver.blink = head;
	// The entry is whole before Usbd can reach it.
	BARRIER();
	head->flink->blink = &driver;
	head->flink = &driver;
}

static void do_unlink(void)
{
	driver.blink->flink = driver.flink;
	driver.flink->blink = driver.blink;
	BARRIER();
}

static void do_close(void)
{
	begin_close();
}

// The inquiry: the general access code, about ten seconds (the length is in units of 1.28 s), as many answers as there are.
static void do_scan_start(void)
{
	if (dev_state != DEV_READY)
		return;
	found_count = 0;
	for (uint32_t i = 0; i < FOUND_MAX; i++)
		found[i].name_state = 0;
	static const uint8_t params[5] = { 0x33, 0x8B, 0x9E, 8, 0 };
	scan_state = SCAN_SEARCHING;
	hci_send(OP_INQUIRY, params, 5);
}

// Has Usbd re-enumerate the dongle: it calls the remove callback, and the device comes back as if plugged in again.
static void do_reset(void)
{
	void *const node = node_in_use;
	if (node && dev_state != DEV_NONE && dev_state != DEV_CLOSING)
		UsbdResetDevice(node, 1);
}

// The kernel's UsbdTitleDriverResetAllUnrecognizedPorts (ordinal 890): a dongle that was plugged in before this driver was
// linked was turned away and parked; this asks Usbd to offer every parked device to the class drivers again, ours among them.
// It runs on Usbd's DPC and finishes by itself; its one argument is a context of about 0xF40 bytes with a notification KEVENT
// at +0x1C that it sets when it's done (xcn:xbox360/xa_plugin.c). Used only on the 17559 routine the facts were read from.
enum { K_RESCAN_ROUTINE = 0x800D9BB8, RESCAN_ORDINAL = 890 };
static void (*rescan_function)(void *context);
static uint8_t rescan_context[0x1000] __attribute__((aligned(16)));

typedef struct {
	uint8_t type, absolute, size, inserted;
	int32_t signal_state;
	void *wait_flink, *wait_blink;
} Kevent;

__attribute__((unused)) static void do_rescan(void)
{
	rescan_function(rescan_context);
}

static void find_rescan(void)
{
	HANDLE kernel = 0;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, RESCAN_ORDINAL, &address)))
		return;
	const uint32_t *const code = (const uint32_t *)address;
	if ((uintptr_t)address == K_RESCAN_ROUTINE && code[0] == 0x7D8802A6 && code[1] == 0x4803300D)
		rescan_function = (void (*)(void *))address;
}

// Usbd's table of the ports with a device no driver took: 20 entries of a node and a mask (xcn:xbox360/xa_plugin.c).
enum { K_UNRECOGNIZED = 0x801A7FA0, UNRECOGNIZED_ENTRIES = 20 };

static bool parked_device_present(void)
{
	const volatile uint32_t *const table = (const volatile uint32_t *)(uintptr_t)K_UNRECOGNIZED;
	for (uint32_t i = 0; i < UNRECOGNIZED_ENTRIES; i++)
		if (table[i * 2] != 0)
			return true;
	return false;
}

// The kernel's rescan walks a table of parked device interfaces (a hub node and a mask of its ports) and offers each to the
// class drivers again. A boot leaves the dongle there beside the DualSense, which a HID driver keeps working through its own
// claim: offered again, it stopped working. So the entries are told apart by the device each one leads to, and the rescan is
// run with only the dongle's entry left in the table (the others are put back at once).
static volatile uint32_t dongle_reset_done;
// Not 0: the rescan picks the first parked device of this vendor (any class) and not the dongle.
static volatile uint32_t rescan_vendor;

static bool heap_pointer(uint32_t p)
{
	return p >= 0xE0000000u && p < 0xF0000000u && (p & 3) == 0;
}

// A table entry is a hub node and a mask of its ports. The device an entry leads to is the hub's first child, the only node the
// descriptor call is known to take (walking the others crashed the console). The child's node keeps its port in bits 2 to 4 of byte 8,
// so the rescan is run with the other entries gone and, in the dongle's entry, only the dongle's port in the mask: two devices on one hub
// share an entry, and offering the other one again stops a HID driver's pad.
static void log_parked_table(void)
{
	const volatile uint32_t *const table = (const volatile uint32_t *)(uintptr_t)K_UNRECOGNIZED;
	for (uint32_t i = 0; i < UNRECOGNIZED_ENTRIES; i++) {
		const uint32_t hub = table[i * 2], mask = table[i * 2 + 1];
		if (!hub)
			continue;
		xsdk_plugin_log("bluetooth: parked entry %u: hub 0x%08X, ports 0x%08X", (unsigned)i, (unsigned)hub, (unsigned)mask);
		if (!heap_pointer(hub))
			continue;
		const volatile uint32_t *const h = (const volatile uint32_t *)(uintptr_t)hub;
		xsdk_plugin_log("bluetooth: parked entry %u hub words: %08X %08X %08X %08X %08X %08X %08X %08X", (unsigned)i, (unsigned)h[0],
			(unsigned)h[1], (unsigned)h[2], (unsigned)h[3], (unsigned)h[4], (unsigned)h[5], (unsigned)h[6], (unsigned)h[7]);
	}
}

static void do_dongle_rescan(void)
{
	volatile uint32_t *const table = (volatile uint32_t *)(uintptr_t)K_UNRECOGNIZED;
	int target = -1;
	uint32_t target_port = 0xFF;
	dongle_reset_done = 0;
	// With two or more devices parked (the dongle and a pad that nothing has claimed), no entry is looked into: the pad's entry,
	// read for its device descriptor, is where the console stopped. The kernel offers everything that is parked, and the match
	// function takes what it wants (the dongle that was chosen, a Sony pad's HID interface) and leaves the rest.
	{
		uint32_t parked = 0;
		for (uint32_t i = 0; i < UNRECOGNIZED_ENTRIES; i++)
			if (table[i * 2] != 0)
				parked++;
		if (parked >= 2) {
			if (!rescan_function)
				return;
			rec_push(REC_NOTE, "several devices are parked, all offered again, count", (int32_t)parked, 0, NULL, 0);
			rescan_function(rescan_context);
			dongle_reset_done = 1;
			return;
		}
	}
	for (uint32_t i = 0; i < UNRECOGNIZED_ENTRIES; i++) {
		const uint32_t hub = table[i * 2];
		if (hub == 0)
			continue;
		if (!heap_pointer(hub)) {
			rec_push(REC_NOTE, "a table entry that isn't a node, entry and value", (int32_t)i, (int32_t)hub, NULL, 0);
			continue;
		}
		const uint32_t mask = (table[i * 2 + 1] >> 24) & 0xFF;
		const volatile uint8_t *const h = (const volatile uint8_t *)(uintptr_t)hub;
		const uint32_t controller = ((const volatile uint32_t *)(uintptr_t)0x801A8230)[h[8] & 3];
		if (!heap_pointer(controller))
			continue;
		const uint32_t base = *(const volatile uint32_t *)(uintptr_t)(controller + 0x40);
		const uint32_t first = h[0xE];
		if (!heap_pointer(base) || first == 0xFF || first > 62)
			continue;
		const uint32_t child = base + first * 16;
		const uint8_t *const d = UsbdGetDeviceDescriptor((void *)(uintptr_t)child);
		if (!d) {
			rec_push(REC_NOTE, "a table entry whose device couldn't be read, entry and hub", (int32_t)i, (int32_t)hub, NULL, 0);
			continue;
		}
		const uint32_t port = (uint32_t)(((const volatile uint8_t *)(uintptr_t)child)[8] >> 2) & 7;
		const uint16_t vid = (uint16_t)(d[8] | d[9] << 8), pid = (uint16_t)(d[10] | d[11] << 8);
		rec_push(REC_NOTE, "a table entry's device, vendor and product", (int32_t)(vid << 16 | pid), (int32_t)(i << 16 | port << 8 | mask), NULL, 0);
		if (target < 0 && (rescan_vendor ? vid == rescan_vendor : (d[4] == 0xE0 && (chosen_vid == 0 || (vid == chosen_vid && pid == chosen_pid))))) {
			target = (int)i;
			target_port = port;
		}
	}
	if (target < 0 || !rescan_function)
		return;
	const uint32_t entry_mask = (table[target * 2 + 1] >> 24) & 0xFF;
	uint32_t keep = 0;
	if (target_port < 8 && (entry_mask >> target_port & 1))
		keep = 1u << target_port;
	else if (entry_mask && (entry_mask & (entry_mask - 1)) == 0)
		keep = entry_mask;
	if (!keep) {
		// Not offered at all rather than offering a pad that works.
		rec_push(REC_NOTE, "the dongle's port isn't in its entry's mask, port and mask", (int32_t)target_port, (int32_t)entry_mask, NULL, 0);
		return;
	}
	uint32_t saved_node[UNRECOGNIZED_ENTRIES], saved_mask[UNRECOGNIZED_ENTRIES];
	for (uint32_t j = 0; j < UNRECOGNIZED_ENTRIES; j++) {
		saved_node[j] = table[j * 2];
		saved_mask[j] = table[j * 2 + 1];
	}
	// The table as the kernel has always had it for this rescan: the one entry, first, and nothing after it (a hole before the entry,
	// with the pad's entry first and the dongle's second, is where the rescan stopped for good).
	for (uint32_t j = 0; j < UNRECOGNIZED_ENTRIES; j++) {
		table[j * 2] = 0;
		table[j * 2 + 1] = 0;
	}
	table[1] = (saved_mask[target] & 0x00FFFFFFu) | (keep << 24);
	table[0] = saved_node[target];
	BARRIER();
	rescan_function(rescan_context);
	for (uint32_t j = 0; j < UNRECOGNIZED_ENTRIES; j++) {
		table[j * 2] = saved_node[j];
		table[j * 2 + 1] = saved_mask[j];
	}
	BARRIER();
	dongle_reset_done = 1;
}

// Asks for it once, with the rescan's event ready; returns whether the dongle's entry was found and offered.
static bool request_rescan(void)
{
	dongle_reset_done = 0;
	if (!rescan_function)
		return false;
	for (uint32_t i = 0; i < sizeof rescan_context; i++)
		rescan_context[i] = 0;
	Kevent *const event = (Kevent *)(rescan_context + 0x1C);
	event->type = 0;
	event->absolute = 0;
	event->size = sizeof(Kevent) / 4;
	event->inserted = 0;
	event->signal_state = 0;
	event->wait_flink = event->wait_blink = &event->wait_flink;
	BARRIER();
	if (!run_on_usbd(do_dongle_rescan, 2000))
		return false;
	return dongle_reset_done != 0;
}

// ---- the probe: where the console's input functions are, what they begin with, and whether their code can be written
static void flush_code_word(volatile uint32_t *address)
{
	__asm__ volatile("dcbst 0,%0\n\tsync\n\ticbi 0,%0\n\tisync" ::"r"(address) : "memory");
}

static void probe_function(const char *module_name, uint32_t ordinal, const char *label)
{
	HANDLE module = 0;
	void *address = NULL;
	if (XexGetModuleHandle(module_name, &module) != 0 || !NT_SUCCESS(XexGetProcedureAddress(module, ordinal, &address)) || !address) {
		xsdk_plugin_log("probe: %s (%s ordinal %u) wasn't found", label, module_name, (unsigned)ordinal);
		return;
	}
	const volatile uint32_t *const code = (const volatile uint32_t *)address;
	xsdk_plugin_log("probe: %s is at 0x%08X: %08X %08X %08X %08X %08X %08X %08X %08X", label, (unsigned)(uintptr_t)address,
		(unsigned)code[0], (unsigned)code[1], (unsigned)code[2], (unsigned)code[3], (unsigned)code[4], (unsigned)code[5],
		(unsigned)code[6], (unsigned)code[7]);
}

static void run_probe(void)
{
	xsdk_plugin_log("probe: starting");
	probe_function("xam.xex", 0x190, "XamInputGetCapabilities");
	probe_function("xam.xex", 0x191, "XamInputGetState");
	probe_function("xam.xex", 0x192, "XamInputSetState");
	probe_function("xam.xex", 685, "XamInputGetCapabilitiesEx");
	probe_function("xboxkrnl.exe", 486, "XInputdReadState");
	probe_function("xboxkrnl.exe", 0x28, "HalReturnToFirmware");
	probe_function("xboxkrnl.exe", 0x29, "HalSendSMCMessage");
	// The write: the first word of XamInputGetState is written with its own value. If the code can't be written, this fails here.
	HANDLE module = 0;
	void *address = NULL;
	if (XexGetModuleHandle("xam.xex", &module) == 0 && NT_SUCCESS(XexGetProcedureAddress(module, 0x191, &address)) && address) {
		volatile uint32_t *const word = (volatile uint32_t *)address;
		const uint32_t value = *word;
		xsdk_plugin_log("probe: writing XamInputGetState's first word back as it is (%08X)", (unsigned)value);
		*word = value;
		flush_code_word(word);
		xsdk_plugin_log("probe: the write went through; the word reads %08X", (unsigned)*word);
	}
	// The same on this plugin's own code: the hook's landing place would be written at run time.
	volatile uint32_t *const own = (volatile uint32_t *)(uintptr_t)run_probe;
	const uint32_t own_value = *own;
	xsdk_plugin_log("probe: writing the plugin's own first word back (%08X)", (unsigned)own_value);
	*own = own_value;
	flush_code_word(own);
	xsdk_plugin_log("probe: done");
}

// ---- games: the Bluetooth controllers join the ones the console reports to a title
//
// XamInputGetState and XamInputGetCapabilities are what a title asks. Their first four instructions are replaced by a jump to a
// function here, which calls the original (through a copy of those four instructions, in a trampoline) and, where the original
// says no controller is there, answers with a Bluetooth one. Both begin "mflr r12; bl <helper>; two plain instructions", so the
// trampoline repeats the call to the helper by its absolute address and goes on at the fifth instruction.
__asm__(".section .text\n\t.balign 16\n\t.globl bt_trampoline_state\nbt_trampoline_state:\n\t.rept 16\n\tnop\n\t.endr\n"
	"\t.globl bt_trampoline_caps\nbt_trampoline_caps:\n\t.rept 16\n\tnop\n\t.endr\n"
	"\t.globl bt_trampoline_read\nbt_trampoline_read:\n\t.rept 16\n\tnop\n\t.endr\n"
	"\t.globl bt_trampoline_capsex\nbt_trampoline_capsex:\n\t.rept 16\n\tnop\n\t.endr\n"
	"\t.globl bt_trampoline_setstate\nbt_trampoline_setstate:\n\t.rept 16\n\tnop\n\t.endr\n"
	"\t.globl bt_trampoline_halt\nbt_trampoline_halt:\n\t.rept 16\n\tnop\n\t.endr\n"
	"\t.globl bt_trampoline_audio\nbt_trampoline_audio:\n\t.rept 24\n\tnop\n\t.endr\n");
extern uint32_t bt_trampoline_audio[24];
extern uint32_t bt_trampoline_state[16], bt_trampoline_caps[16], bt_trampoline_read[16], bt_trampoline_capsex[16], bt_trampoline_setstate[16],
	bt_trampoline_halt[16];

typedef uint32_t (*InputFunction)(uint32_t user, uint32_t flags, void *out);
static InputFunction original_get_state, original_get_caps;
static volatile uint32_t games_flag;
static volatile uint32_t hooks_installed;
// XamIsUIActive (XAM 0x2EC): nonzero while the Guide or a system dialog is on screen.
static uint32_t (*xam_is_ui_active)(void);

static volatile uint32_t ui_blocked_calls, ui_allowed_calls;

// The calling thread's process type, byte 0x73 of its thread object: 1 a title, 2 the system (the Guide's threads, XAM's).
static uint32_t caller_process_type(void)
{
	uint32_t region;
	__asm__ volatile("mr %0, 13" : "=r"(region));
	const uint32_t thread = *(volatile uint32_t *)(uintptr_t)(region + 0x100);
	return *(volatile uint8_t *)(uintptr_t)(thread + 0x73);
}

// True when the Guide or a dialog is up and the caller is a title, which then sees nothing pressed.
static bool ui_active(void)
{
	if (xam_is_ui_active == NULL || xam_is_ui_active() == 0)
		return false;
	if (caller_process_type() == 1) {
		ui_blocked_calls++;
		return true;
	}
	ui_allowed_calls++;
	return false;
}

static bool is_virtual_user(uint32_t user);
static bool is_ghost_user(uint32_t user);

// The gamepad part of an XINPUT_STATE, after its packet number, made nothing pressed.
static void clear_gamepad(void *state)
{
	uint8_t *const p = state;
	for (uint32_t k = 4; k < 16; k++)
		p[k] = 0;
}
// How the titles use the hooks, for the log: calls of the state function for each user index (the last is any other), the ones
// answered by a Bluetooth controller, and the calls of the capabilities function.
static volatile uint32_t hook_state_calls[5], hook_state_served[5], hook_caps_calls[5], hook_caps_served[5];
static volatile uint32_t calls_from_title, calls_from_system;

static void write_code_word(volatile uint32_t *address, uint32_t value)
{
	*address = value;
	flush_code_word(address);
}

static uint32_t load_immediate_high(uint32_t value) { return 0x3C000000u | (value >> 16); }
static uint32_t or_immediate_low(uint32_t value) { return 0x60000000u | (value & 0xFFFF); }

// The jump through r0 and the counter register that replaces instructions: lis, ori, mtctr, then bctr (or bctrl).
static void write_jump(volatile uint32_t *at, uint32_t destination, bool link)
{
	at[0] = load_immediate_high(destination);
	at[1] = or_immediate_low(destination);
	at[2] = 0x7C0903A6u;
	at[3] = link ? 0x4E800421u : 0x4E800420u;
}

static bool is_branch(uint32_t instruction)
{
	const uint32_t op = instruction >> 26;
	return op >= 16 && op <= 19;
}

static bool install_hook(const char *label, volatile uint32_t *target, uint32_t expect2, uint32_t expect3, void *hook, uint32_t *trampoline,
	InputFunction *original)
{
	// What the console's own code must be, word for word, for this to be done.
	if (target[0] != 0x7D8802A6u || (target[1] & 0xFC000003u) != 0x48000001u || target[2] != expect2 || target[3] != expect3 ||
		is_branch(expect2) || is_branch(expect3)) {
		xsdk_plugin_log("bluetooth: %s isn't what it was read to be (%08X %08X %08X %08X); not hooked", label, (unsigned)target[0],
			(unsigned)target[1], (unsigned)target[2], (unsigned)target[3]);
		return false;
	}
	int32_t offset = (int32_t)(target[1] & 0x03FFFFFCu);
	if (offset & 0x02000000)
		offset |= (int32_t)0xFC000000;
	const uint32_t helper = (uint32_t)(uintptr_t)&target[1] + (uint32_t)offset;
	volatile uint32_t *const t = (volatile uint32_t *)trampoline;
	t[0] = 0x7D8802A6u;
	write_jump(&t[1], helper, true);
	t[5] = expect2;
	t[6] = expect3;
	write_jump(&t[7], (uint32_t)(uintptr_t)&target[4], false);
	for (uint32_t i = 0; i < 11; i++)
		flush_code_word(&t[i]);
	*original = (InputFunction)(void *)trampoline;
	// The target: its first word is made a jump to itself while the other three are written, so that a thread coming in
	// waits there, and then the first word becomes the real one.
	write_code_word(&target[0], 0x48000000u);
	volatile uint32_t jump[4];
	write_jump(jump, (uint32_t)(uintptr_t)hook, false);
	write_code_word(&target[1], jump[1]);
	write_code_word(&target[2], jump[2]);
	write_code_word(&target[3], jump[3]);
	write_code_word(&target[0], jump[0]);
	xsdk_plugin_log("bluetooth: hooked %s at 0x%08X, helper 0x%08X", label, (unsigned)(uintptr_t)target, (unsigned)helper);
	return true;
}

// ---- the sound on its way out: XAudioSubmitRenderDriverFrame (kernel 501) takes a client's next 256 samples of each of six channels,
// as floats. While a pad plays, each frame is copied for it, and passed on unchanged.
enum { FRAME_SAMPLES = 256 };
typedef uint32_t (*SubmitFunction)(uint32_t driver, const uint32_t *samples, uint32_t a, uint32_t b, uint32_t c, uint32_t d);
static SubmitFunction original_submit;

// A float's size as a 16 bit sample's, 0 to 32767, by its bits alone (the plugin may not touch the floating point registers).
static uint32_t float_magnitude(uint32_t bits)
{
	const uint32_t exponent = (bits >> 23) & 0xFF;
	if (exponent >= 127)
		return 32767;
	if (exponent <= 111)
		return 0;
	return ((bits & 0x7FFFFF) | 0x800000) >> (135 - exponent);
}

// A float as a signed 16 bit sample.
static int32_t float_sample(uint32_t bits)
{
	const int32_t m = (int32_t)float_magnitude(bits);
	return bits >> 31 ? -m : m;
}

// The frame, brought down to two channels (front left, front right, centre, bass, back left, back right come one after another), goes
// into its client's ring.
static void ring_push(uint32_t driver, const uint32_t *samples)
{
	const uint32_t now = now_tenths();
	SoundRing *r = NULL;
	for (uint32_t i = 0; i < RINGS && !r; i++)
		if (rings[i].driver == driver)
			r = &rings[i];
	// A new client takes a ring that is free, or that nothing has written for a second.
	for (uint32_t i = 0; i < RINGS && !r; i++)
		if (rings[i].driver == 0 || now - rings[i].last_at > 10) {
			r = &rings[i];
			r->driver = driver;
		}
	if (!r)
		return;
	r->last_at = now;
	const uint32_t write = r->write;
	if (write - r->read > RING_FRAMES - FRAME_SAMPLES) {
		audio_overruns++;
		return;
	}
	for (uint32_t i = 0; i < FRAME_SAMPLES; i++) {
		const int32_t centre = float_sample(samples[2 * FRAME_SAMPLES + i]) * 181;
		const int32_t left = float_sample(samples[i]) * 256 + centre + float_sample(samples[4 * FRAME_SAMPLES + i]) * 181;
		const int32_t right = float_sample(samples[FRAME_SAMPLES + i]) * 256 + centre + float_sample(samples[5 * FRAME_SAMPLES + i]) * 181;
		int16_t *const out = r->samples[(write + i) & RING_MASK];
		out[0] = (int16_t)clip16((left * 3) >> 10);
		out[1] = (int16_t)clip16((right * 3) >> 10);
	}
	BARRIER();
	r->write = write + FRAME_SAMPLES;
}

// Set while a DualSense is played to over Bluetooth: the rings are filled then too. The encoder's thread waits on the event, which each
// frame of the console's sound sets: a sleep ends only at the kernel's tick (about 16 ms), which sent the packets in uneven bursts.
static volatile uint32_t bt_audio_on;
static HANDLE bt_wake;

static uint32_t hook_submit(uint32_t driver, const uint32_t *samples, uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
	const void *const owner = audio_owner;
	if (samples && ((owner && (owner == &head || audio_audible(owner))) || bt_audio_on)) {
		ring_push(driver, samples);
		if (bt_audio_on && bt_wake)
			(void)NtSetEvent(bt_wake, NULL);
	}
	return original_submit(driver, samples, a, b, c, d);
}

// The function's first four instructions are repeated in the trampoline, a relative call among them made absolute.
static void install_audio_capture(void)
{
	HANDLE kernel = 0;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 501, &address)) || !address) {
		xsdk_plugin_log("audio capture: the kernel's function wasn't found");
		return;
	}
	volatile uint32_t *const target = (volatile uint32_t *)address;
	xsdk_plugin_log("audio capture: the function at 0x%08X begins %08X %08X %08X %08X %08X %08X", (unsigned)(uintptr_t)target,
		(unsigned)target[0], (unsigned)target[1], (unsigned)target[2], (unsigned)target[3], (unsigned)target[4], (unsigned)target[5]);
	volatile uint32_t *const t = (volatile uint32_t *)bt_trampoline_audio;
	uint32_t n = 0;
	for (uint32_t i = 0; i < 4; i++) {
		const uint32_t word = target[i], op = word >> 26;
		if (op == 18 && (word & 3) == 1) {
			int32_t offset = (int32_t)(word & 0x03FFFFFCu);
			if (offset & 0x02000000)
				offset |= (int32_t)0xFC000000;
			write_jump(&t[n], (uint32_t)(uintptr_t)&target[i] + (uint32_t)offset, true);
			n += 4;
		} else if (op == 16 || op == 18 || op == 19) {
			// Any other branch there can't be moved.
			xsdk_plugin_log("audio capture: not hooked, instruction %u is a branch that can't be moved", (unsigned)i);
			return;
		} else {
			t[n++] = word;
		}
	}
	write_jump(&t[n], (uint32_t)(uintptr_t)&target[4], false);
	for (uint32_t i = 0; i < n + 4; i++)
		flush_code_word(&t[i]);
	original_submit = (SubmitFunction)(void *)bt_trampoline_audio;
	BARRIER();
	write_code_word(&target[0], 0x48000000u);
	volatile uint32_t jump[4];
	write_jump(jump, (uint32_t)(uintptr_t)hook_submit, false);
	write_code_word(&target[1], jump[1]);
	write_code_word(&target[2], jump[2]);
	write_code_word(&target[3], jump[3]);
	write_code_word(&target[0], jump[0]);
	xsdk_plugin_log("audio capture: hooked");
}

// ---- the sound over Bluetooth, for a DualSense (not while the sound plays on USB: a headset or a pad on a cable has it first).
// A thread of its own takes 512 samples from the rings every 10.667 ms (the pad's pace), makes them 480, encodes them as one Opus
// packet of 200 bytes (160 kbit/s), and hands that to Usbd's DPC, which puts it in an output report (0x35, 334 bytes, with no haptics
// block: with one, 0x36, it needs two radio packets and the link drops a third of them) and sends it. The rules are the USB ones: the jack and the speaker each have their volume, the touchpad's click
// sets the one that is playing, the speaker is heard only when switched on, and the sound goes mono to the speaker.
// BT_MAIL is a power of two. After a stall of the encoder's thread (the game took its processor) up to BT_MAIL packets are made at once to
// catch up, and the rings keep what came in for as long as 5 packets (53 ms) before the oldest is let go.
// The audio's size in a packet. It must be 200 (160 kbit/s): 187 (150 kbit/s, to fit the 206 byte report) and 100, 80 sounded horrible, the pad
// probably reads 200 bytes whatever the packet says.
enum { BT_SEND_BYTES = 200 };
enum { BT_TAKE = 512, BT_REPORT = 398, BT_MAIL = 4, BT_FRAGMENT = 420 };
static uint8_t bt_mail[BT_MAIL][BT_OPUS_BYTES];
static volatile uint32_t bt_mail_head, bt_mail_tail, bt_audio_queued;
static volatile uint32_t bt_state_sent;
static volatile uint32_t bt_audio_sent, bt_audio_dropped, bt_audio_failed, bt_audio_slowest, bt_audio_time, bt_audio_timed;
static Kdpc bt_audio_dpc, bt_setup_dpc, bt_scan_dpc, link_dpc;
// For the log: the longest time between two packets leaving, and how many were over 16 ms and over 30 ms (10.7 is right).
static volatile uint32_t bt_gap_max, bt_gap_late, bt_gap_very_late;

// Read RSSI and Read Link Quality of the first connected link, for the log.
static void link_routine(Kdpc *dpc, void *context, void *arg1, void *arg2)
{
	(void)dpc;
	(void)context;
	(void)arg1;
	(void)arg2;
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (links[i].stage == LK_CONNECTED && dev_state == DEV_READY) {
			const uint8_t r[2] = { (uint8_t)links[i].handle, (uint8_t)(links[i].handle >> 8) };
			hci_send(0x1405, r, 2);
			hci_send(0x1403, r, 2);
			break;
		}
}

static bool link_audible(const Link *l)
{
	return !bt_usb_only && (l->headphones || speaker_on);
}

// The state as both kinds of report carry it, from the first flag byte: the volumes and where the sound goes.
static void ds5_audio_state(const Link *l, uint32_t index, uint8_t *state)
{
	if (bt_audio_link != (int32_t)index)
		return;
	state[0] |= 0xB0;  // the headphone and speaker volumes and the audio path are valid
	state[1] |= 0x80;  // the second audio control is valid
	state[4] = 0x60;   // headphones
	state[5] = 0x64;   // speaker
	state[7] = l->headphones ? 0x00 : 0x30; // the headphones in stereo, or the internal speaker
	state[37] = 0x05;  // the speaker's preamplifier: the same as over USB (b[38] there)
}

// The link, for the log: the pad's reports and the longest time between two of them (microseconds), and those over 30 ms.
static volatile uint32_t link_reports, link_gap, link_late;
static uint64_t link_last_report;

// From a full report (the USB report's bytes one further on): the headphone jack, and clicks of the touchpad.
static void bt_audio_input(Link *l, uint32_t index, const uint8_t *d)
{
	if (bt_audio_link == (int32_t)index) {
		const uint64_t now = read_timebase();
		if (link_last_report) {
			const uint32_t gap = (uint32_t)(now - link_last_report) / 50;
			if (gap > link_gap)
				link_gap = gap;
			if (gap > 30000)
				link_late++;
			// The same for the pad's reports (the controls): more than 60 ms without one can be felt.
			if (gap > 60000)
				rec_push(REC_NOTE, "audio: no report from the pad for, ms, packets sent so far", (int32_t)(gap / 1000), (int32_t)bt_audio_sent, NULL, 0);
		}
		link_last_report = now;
		link_reports++;
	}
	if ((d[56] & 1) != l->headphones) {
		l->headphones = d[56] & 1;
		if (bt_audio_link == (int32_t)index) {
			rec_push(REC_NOTE, "audio: headphones in the Bluetooth pad's jack", l->headphones, d[56], NULL, 0);
			send_output(index);
		}
	}
	const uint8_t click = (d[12] >> 1) & 1;
	// With a headset in use the touchpad is its volume.
	if (head_click(&l->pad_click, click, d + 35))
		return;
	if (click && !l->pad_click && !(d[35] & 0x80) && bt_audio_link == (int32_t)index && link_audible(l)) {
		const uint32_t x = (uint32_t)(d[36] | (d[37] & 0x0F) << 8);
		volatile uint32_t *const level = l->headphones ? &headphone_level : &volume_level;
		if (x >= 960 && *level < 10)
			(*level)++;
		else if (x < 960 && *level > 0)
			(*level)--;
		rec_push(REC_NOTE, l->headphones ? "audio: the touchpad set the headphone volume to, finger at" :
			"audio: the touchpad set the speaker volume to, finger at", (int32_t)*level, (int32_t)x, NULL, 0);
	}
	l->pad_click = click;
}

static void bt_send_audio(const Link *l, uint32_t index, const uint8_t *packet, uint32_t bytes)
{
	static uint8_t message[1 + BT_REPORT];
	static uint8_t counter;
	// The state block (65 bytes, nearly all zeros) goes with the first packet, when what it says changes (the rumble, the headphones), and
	// every 32 packets (a third of a second) in case one was lost; the others leave it out, which is 64 bytes less on the air.
	static uint32_t last_sig, since_state, last_clock;
	static int32_t last_link = -1;
	const uint32_t sig = (uint32_t)ds5_right(shared.rumble[index][0], shared.rumble[index][1]) << 16 | (uint32_t)ds5_left(shared.rumble[index][0], shared.rumble[index][1]) << 8 | (l->headphones ? 1u : 0u);
	const uint32_t clock = now_tenths();
	const bool with_state = last_link != (int32_t)index || sig != last_sig || since_state >= 31 || clock - last_clock > 10;
	const uint32_t audio_at = with_state ? 76 : 11, need = audio_at + 2 + bytes + 4;
	uint32_t number = 0x32, report = 142;
	while (report < need && report < BT_REPORT) {
		number++;
		report += 64;
	}
	if (need > report)
		return;
	const uint32_t length = 1 + report;
	const uint32_t total = 4 + length; // with the L2CAP header
	const uint32_t fragment = acl_dongle_size && acl_dongle_size < BT_FRAGMENT ? acl_dongle_size : BT_FRAGMENT;
	const uint32_t pieces = (total + fragment - 1) / fragment;
	const uint32_t buffers = acl_dongle_count ? acl_dongle_count : 6;
	const uint32_t waiting = (acl_head + ACL_QUEUE - acl_tail) % ACL_QUEUE;
	// A frame that would wait is old by the time it leaves: it is dropped, and one of the dongle's buffers is left for the rest.
	if (waiting + pieces >= ACL_QUEUE || acl_outstanding + waiting + pieces + 1 > buffers) {
		bt_audio_dropped++;
		return;
	}
	last_link = (int32_t)index;
	last_sig = sig;
	last_clock = clock;
	since_state = with_state ? 0 : since_state + 1;
	if (with_state)
		bt_state_sent++;
	for (uint32_t i = 0; i < sizeof message; i++)
		message[i] = 0;
	message[0] = 0xA2;
	uint8_t *const r = message + 1;
	r[0] = (uint8_t)number;
	r[1] = (uint8_t)((ds5_sequence++ & 15) << 4);
	r[2] = 0x91; // a block of settings, 7 bytes
	r[3] = 7;
	r[4] = 0xFE;
	for (uint32_t i = 5; i <= 9; i++)
		r[i] = 64;
	r[10] = counter++;
	if (with_state) {
		r[11] = 0x90; // the state, 63 bytes
		r[12] = 63;
		uint8_t *const state = r + 13;
		state[0] = 0x03;
		state[2] = ds5_right(shared.rumble[index][0], shared.rumble[index][1]);
		state[3] = ds5_left(shared.rumble[index][0], shared.rumble[index][1]);
		state[38] = 0x04;
		ds5_audio_state(l, index, state);
	}
	r[audio_at] = l->headphones ? 0x96 : 0x93; // the headphones' or the speaker's packet
	r[audio_at + 1] = (uint8_t)bytes;
	for (uint32_t i = 0; i < bytes; i++)
		r[audio_at + 2 + i] = packet[i];
	const uint8_t seed = 0xA2;
	uint32_t crc = crc32_update(0xFFFFFFFFu, &seed, 1);
	crc = ~crc32_update(crc, r, report - 4);
	r[report - 4] = (uint8_t)crc;
	r[report - 3] = (uint8_t)(crc >> 8);
	r[report - 2] = (uint8_t)(crc >> 16);
	r[report - 1] = (uint8_t)(crc >> 24);

	const uint16_t cid = l->ch[1].remote;
	const uint8_t header[4] = { (uint8_t)length, (uint8_t)(length >> 8), (uint8_t)cid, (uint8_t)(cid >> 8) };
	uint32_t at = 0;
	while (at < total) {
		const uint32_t n = total - at < fragment ? total - at : fragment;
		AclOut *const out = &acl_queue[acl_head];
		// The first piece is marked as a packet's start, the others as its continuation.
		const uint16_t handle = (uint16_t)(l->handle | (at ? 0x1000 : 0x2000));
		out->data[0] = (uint8_t)handle;
		out->data[1] = (uint8_t)(handle >> 8);
		out->data[2] = (uint8_t)n;
		out->data[3] = (uint8_t)(n >> 8);
		for (uint32_t i = 0; i < n; i++)
			out->data[4 + i] = at + i < 4 ? header[at + i] : message[at + i - 4];
		out->length = (uint16_t)(n + 4);
		acl_head = (acl_head + 1) % ACL_QUEUE;
		at += n;
	}
	bt_audio_sent++;
	bt_audio_last = now_tenths();
	acl_pump();
}

static void bt_audio_routine(Kdpc *dpc, void *context, void *arg1, void *arg2)
{
	(void)dpc;
	(void)context;
	(void)arg1;
	(void)arg2;
	bt_audio_queued = 0;
	BARRIER();
	while (bt_mail_tail != bt_mail_head) {
		{
			// The time between two packets leaving, in microseconds (49.875 ticks each).
			static uint64_t last_send;
			const uint64_t now = read_timebase();
			if (last_send) {
				const uint32_t gap = (uint32_t)(now - last_send) / 50;
				if (gap > bt_gap_max)
					bt_gap_max = gap;
				if (gap > 16000)
					bt_gap_late++;
				if (gap > 30000)
					bt_gap_very_late++;
				// More than 60 ms is a stutter: noted with the log's time stamp, how long, and the packets dropped so far.
				if (gap > 60000)
					rec_push(REC_NOTE, "audio: a pause between two packets leaving, ms, packets dropped so far", (int32_t)(gap / 1000), (int32_t)bt_audio_dropped, NULL, 0);
			}
			last_send = now;
		}
		const int32_t index = bt_audio_link;
		if (index >= 0 && dev_state == DEV_READY && links[index].stage == LK_CONNECTED && links[index].ch[1].state == CH_OPEN)
			bt_send_audio(&links[index], (uint32_t)index, bt_mail[bt_mail_tail % BT_MAIL], BT_SEND_BYTES);
		BARRIER();
		bt_mail_tail++;
	}
}

// The state with the sound's settings, sent once when the sound starts, and every packet type allowed on the link (the faster ones).
static void bt_setup_routine(Kdpc *dpc, void *context, void *arg1, void *arg2)
{
	(void)dpc;
	(void)context;
	(void)arg1;
	(void)arg2;
	if (bt_audio_link >= 0 && dev_state == DEV_READY) {
		const Link *const l = &links[bt_audio_link];
		const uint8_t r[4] = { (uint8_t)l->handle, (uint8_t)(l->handle >> 8), 0x18, 0xCC };
		hci_send(0x040F, r, 4); // Change Connection Packet Type
		static const uint8_t none = 0;
		hci_send(OP_WRITE_SCAN_ENABLE, &none, 1);
		send_output((uint32_t)bt_audio_link);
	}
}

// When the sound stops: the dongle listens for a controller's page again.
static void bt_scan_routine(Kdpc *dpc, void *context, void *arg1, void *arg2)
{
	(void)dpc;
	(void)context;
	(void)arg1;
	(void)arg2;
	static const uint8_t page_scan = 2;
	if (dev_state == DEV_READY && bt_audio_link < 0) {
		bt_scan_off = 0;
		hci_send(OP_WRITE_SCAN_ENABLE, &page_scan, 1);
	}
}

// 512 samples of each ring that is playing, added together.
static bool bt_mix(int32_t mix[BT_TAKE][2], uint32_t want)
{
	uint32_t most = 0;
	for (uint32_t n = 0; n < RINGS; n++) {
		const uint32_t fill = rings[n].write - rings[n].read;
		if (fill > most)
			most = fill;
	}
	if (most < 2 * want)
		return false;
	for (uint32_t i = 0; i < BT_TAKE; i++)
		mix[i][0] = mix[i][1] = 0;
	for (uint32_t n = 0; n < RINGS; n++) {
		SoundRing *const r = &rings[n];
		const uint32_t write = r->write;
		uint32_t read = r->read, fill = write - read;
		BARRIER();
		if (fill > 5 * want) {
			read = write - 2 * want;
			fill = 2 * want;
			r->read = read;
		}
		if (!r->primed) {
			if (fill < want + 256)
				continue;
			r->primed = 1;
		}
		if (fill <= want + 2) {
			r->primed = 0;
			audio_underruns++;
			continue;
		}
		const uint32_t take = fill > 4 * want ? want + 2 : want;
		for (uint32_t i = 0; i < want; i++) {
			const int16_t *const sample = r->samples[(read + i * take / want) & RING_MASK];
			mix[i][0] += sample[0];
			mix[i][1] += sample[1];
		}
		BARRIER();
		r->read = read + take;
	}
	return true;
}

static uint32_t bt_audio_thread(void *context)
{
	(void)context;
	static int32_t mix[BT_TAKE][2];
	static int16_t pcm[BT_OPUS_FRAMES * 2];
	const int size = bt_opus_init();
	xsdk_plugin_log("audio: the Bluetooth encoder %s (%d)", size > 0 ? "is ready, bytes" : "didn't start", size);
	if (size <= 0)
		return 0;
	{
		HANDLE kernel = 0;
		void *address = NULL;
		if (XexGetModuleHandle("xboxkrnl.exe", &kernel) == 0 && NT_SUCCESS(XexGetProcedureAddress(kernel, 153, &address)) && address) {
			uint32_t region;
			__asm__ volatile("mr %0, 13" : "=r"(region));
			void *const self = (void *)(uintptr_t) * (volatile uint32_t *)(uintptr_t)(region + 0x100);
			const int32_t before = ((int32_t(*)(void *, int32_t))address)(self, 15);
			xsdk_plugin_log("audio: the encoder's thread was given the highest priority (it had %d)", (int)before);
		}
	}
	KeInitializeDpc(&bt_audio_dpc, (void *)bt_audio_routine, NULL);
	bt_audio_dpc.target_processor = usbd_processor;
	KeInitializeDpc(&bt_setup_dpc, (void *)bt_setup_routine, NULL);
	bt_setup_dpc.target_processor = usbd_processor;
	KeInitializeDpc(&bt_scan_dpc, (void *)bt_scan_routine, NULL);
	bt_scan_dpc.target_processor = usbd_processor;
	KeInitializeDpc(&link_dpc, (void *)link_routine, NULL);
	link_dpc.target_processor = usbd_processor;
	(void)NtCreateEvent(&bt_wake, NULL, SYNCHRONIZATION_EVENT, 0);
	for (;;) {
		// Woken by each frame of the sound; with none (or no event) it looks again after 20 ms, or 2 ms of sleep.
		if (bt_wake) {
			const int64_t timeout = -(int64_t)20 * 10000;
			(void)NtWaitForSingleObjectEx(bt_wake, KERNEL_MODE, 0, &timeout);
		} else {
			sleep_ms(2);
		}
		int32_t found = -1;
		if (!audio_owner && dev_state == DEV_READY)
			for (uint32_t i = 0; i < LINK_MAX && found < 0; i++)
				if (links[i].stage == LK_CONNECTED && links[i].ds5 && links[i].ds5_full && !usb_used[i] && link_audible(&links[i]))
					found = (int32_t)i;
		if (found != bt_audio_link) {
			bt_audio_on = 0;
			bt_audio_link = found;
			if (found >= 0) {
				for (uint32_t i = 0; i < RINGS; i++) {
					rings[i].read = rings[i].write;
					rings[i].primed = 0;
				}
				BARRIER();
				bt_audio_on = 1;
				bt_scan_off = 1;
				(void)KeInsertQueueDpc(&bt_setup_dpc, NULL, NULL);
				xsdk_plugin_log("audio: playing over Bluetooth, link %d", (int)found);
			} else {
				(void)KeInsertQueueDpc(&bt_scan_dpc, NULL, NULL);
				xsdk_plugin_log("audio: Bluetooth sound stopped; sent %u, dropped %u, encoder failed %u, slowest %u us, average %u us",
					(unsigned)bt_audio_sent, (unsigned)bt_audio_dropped, (unsigned)bt_audio_failed, (unsigned)bt_audio_slowest,
					(unsigned)(bt_audio_timed ? bt_audio_time / bt_audio_timed : 0));
			}
		}
		if (found < 0)
			continue;
		{
			// One line every 20 seconds while it plays: what went out, what was dropped, how the link is.
			static uint32_t last_stats;
			const uint32_t now = now_tenths();
			if (now - last_stats >= 200) {
				last_stats = now;
				xsdk_plugin_log("audio: sent %u, dropped %u, encoder failed %u, encoder slowest %u us, average %u us, in the dongle %u; pad's reports %u, longest gap %u us, over 30 ms %u, with the state block %u",
					(unsigned)bt_audio_sent, (unsigned)bt_audio_dropped, (unsigned)bt_audio_failed, (unsigned)bt_audio_slowest,
					(unsigned)(bt_audio_timed ? bt_audio_time / bt_audio_timed : 0),
					(unsigned)acl_outstanding, (unsigned)link_reports, (unsigned)link_gap, (unsigned)link_late, (unsigned)bt_state_sent);
				xsdk_plugin_log("audio: reports in: full %u (length %u), short %u, others %u (last number %02X, length %u); signal %d, quality %d",
					(unsigned)hid_full, (unsigned)hid_full_n, (unsigned)hid_short, (unsigned)hid_other, (unsigned)hid_other_id,
					(unsigned)hid_other_n, (int)link_signal, (int)link_quality);
				xsdk_plugin_log("audio: packets left %u us apart at most, over 16 ms %u, over 30 ms %u; the rings ran dry %u times, overran %u times",
					(unsigned)bt_gap_max, (unsigned)bt_gap_late, (unsigned)bt_gap_very_late, (unsigned)audio_underruns,
					(unsigned)audio_overruns);
				bt_gap_max = 0;
				(void)KeInsertQueueDpc(&link_dpc, NULL, NULL);
				link_gap = 0;
			}
		}
		// A few at most after a delay: what is older than that would only be dropped.
		for (uint32_t k = 0; k < BT_MAIL && bt_mail_head - bt_mail_tail < BT_MAIL; k++) {
			const uint32_t want = BT_TAKE;
			if (!bt_mix(mix, want))
				break;
			const uint64_t began = read_timebase();
			const bool stereo = links[found].headphones != 0;
			const uint32_t level = stereo ? headphone_level : volume_level;
			const int32_t gain = (stereo ? headphone_gain : volume_gain)[level <= 10 ? level : 10];
			for (uint32_t j = 0; j < BT_OPUS_FRAMES; j++) {
				const uint32_t position = j * want * 256 / BT_OPUS_FRAMES;
				const uint32_t at = position >> 8, next = at + 1 < want ? at + 1 : at;
				const int32_t part = (int32_t)(position & 255);
				int32_t left = mix[at][0] + ((mix[next][0] - mix[at][0]) * part >> 8);
				int32_t right = mix[at][1] + ((mix[next][1] - mix[at][1]) * part >> 8);
				// The speaker plays the second channel only: both get the two sides together.
				if (!stereo)
					left = right = (left + right) / 2;
				pcm[2 * j] = (int16_t)clip16(clip16(left) * gain >> 8);
				pcm[2 * j + 1] = (int16_t)clip16(clip16(right) * gain >> 8);
			}
			if (bt_opus_encode(pcm, bt_mail[bt_mail_head % BT_MAIL], BT_SEND_BYTES, 2) != 0) {
				bt_audio_failed++;
				continue;
			}
			// In microseconds (49.875 ticks each).
			const uint32_t took = (uint32_t)(read_timebase() - began) / 50;
			bt_audio_time += took;
			bt_audio_timed++;
			if (took > bt_audio_slowest)
				bt_audio_slowest = took;
			BARRIER();
			bt_mail_head++;
			if (!bt_audio_queued) {
				bt_audio_queued = 1;
				(void)KeInsertQueueDpc(&bt_audio_dpc, NULL, NULL);
			}
		}
	}
	return 0;
}

// Which Bluetooth controller answers for this user index: the ones the console has no controller for take the free indexes
// in order, and a controller that is plugged in or wireless keeps its own. -1 if none.
static int bluetooth_pad_for(uint32_t user, uint32_t flags)
{
	if (!games_flag || user > 3)
		return -1;
	// With no controller of ours there is nothing to hand out, and no need to ask the console about the other users.
	bool any = false;
	for (uint32_t i = 0; i < LINK_MAX; i++)
		any = any || shared.connected[i];
	if (!any)
		return -1;
	uint32_t free_before = 0;
	for (uint32_t j = 0; j < user; j++) {
		uint32_t scratch[8];
		if (original_get_state(j, flags, scratch) != 0)
			free_before++;
	}
	uint32_t seen_pads = 0;
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		// One bound to the system has its number from the console already: it is not handed a free one as well.
		if (!shared.connected[i] || vpad_bound[i])
			continue;
		if (seen_pads++ == free_before)
			return (int)i;
	}
	return -1;
}


// For a test: the patches stay, and only hand each call on to the console's own function.
static volatile uint32_t test_passthrough;

static uint32_t hook_get_state(uint32_t user, uint32_t flags, void *out)
{
	if (test_passthrough)
		return original_get_state(user, flags, out);
	if (caller_process_type() == 1)
		calls_from_title++;
	else
		calls_from_system++;
	uint32_t result = original_get_state(user, flags, out);
	if (result == 0 && is_ghost_user(user))
		result = 0x48F;
	hook_state_calls[user > 3 ? 4 : user]++;
	if (result == 0) {
		// The registered Bluetooth controller is answered by the console from our own read hook, which the Guide must keep: a title
		// behind the Guide gets nothing pressed from it.
		if (out && is_virtual_user(user) && ui_active())
			clear_gamepad(out);
		return result;
	}
	if (!out)
		return result;
	const int pad = bluetooth_pad_for(user, flags);
	if (pad < 0)
		return result;
	hook_state_served[user > 3 ? 4 : user]++;
	uint8_t p[9];
	for (uint32_t i = 0; i < 9; i++)
		p[i] = shared.pad[pad][i];
	uint16_t b = 0;
	const unsigned hat = p[4] & 15;
	if (hat == 7 || hat == 0 || hat == 1)
		b |= 0x0001;
	if (hat >= 5 && hat <= 7)
		b |= 0x0004;
	if (hat >= 3 && hat <= 5)
		b |= 0x0002;
	if (hat >= 1 && hat <= 3)
		b |= 0x0008;
	if (p[5] & 0x20)
		b |= 0x0010;
	if (p[5] & 0x10)
		b |= 0x0020;
	if (p[5] & 0x40)
		b |= 0x0040;
	if (p[5] & 0x80)
		b |= 0x0080;
	if (p[5] & 0x01)
		b |= 0x0100;
	if (p[5] & 0x02)
		b |= 0x0200;
	if (p[4] & 0x20)
		b |= 0x1000;
	if (p[4] & 0x40)
		b |= 0x2000;
	if (p[4] & 0x10)
		b |= 0x4000;
	if (p[4] & 0x80)
		b |= 0x8000;
	const int ly = (128 - (int)p[1]) * 256, ry = (128 - (int)p[3]) * 256;
	// XINPUT_STATE: the packet number, then the gamepad.
	struct {
		uint32_t packet;
		uint16_t buttons;
		uint8_t left_trigger, right_trigger;
		int16_t lx, ly, rx, ry;
	} *const state = out;
	state->packet = shared.sequence;
	state->buttons = b;
	state->left_trigger = p[7];
	state->right_trigger = p[8];
	state->lx = (int16_t)(((int)p[0] - 128) * 256);
	state->ly = (int16_t)(ly > 32767 ? 32767 : ly);
	state->rx = (int16_t)(((int)p[2] - 128) * 256);
	state->ry = (int16_t)(ry > 32767 ? 32767 : ry);
	if (ui_active())
		clear_gamepad(out);
	return 0;
}

static uint32_t hook_get_caps(uint32_t user, uint32_t flags, void *out)
{
	if (test_passthrough)
		return original_get_caps(user, flags, out);
	uint32_t result = original_get_caps(user, flags, out);
	hook_caps_calls[user > 3 ? 4 : user]++;
	if (result == 0 && is_ghost_user(user))
		result = 0x48F;
	if (result == 0 || !out)
		return result;
	if (bluetooth_pad_for(user, flags) < 0)
		return result;
	hook_caps_served[user > 3 ? 4 : user]++;
	// XINPUT_CAPABILITIES: a gamepad, every button, both triggers and sticks, and no rumble.
	struct {
		uint8_t type, sub_type;
		uint16_t flags;
		uint16_t buttons;
		uint8_t left_trigger, right_trigger;
		int16_t lx, ly, rx, ry;
		uint16_t left_motor, right_motor;
	} *const caps = out;
	caps->type = 1;
	caps->sub_type = 1;
	caps->flags = 0;
	caps->buttons = 0xF3FF;
	caps->left_trigger = 255;
	caps->right_trigger = 255;
	caps->lx = caps->ly = caps->rx = caps->ry = (int16_t)0xFFC0;
	caps->left_motor = caps->right_motor = 0;
	return 0;
}


// ---- a virtual controller: the system's own screens (the profile list, the Guide) read controllers through XAM's input path, which
// the HID driver in launch.ini has hooked at XInputdReadState (kernel 486) and XamInputGetCapabilitiesEx (XAM 685). A Bluetooth
// controller is bound to XAM as a device of its own, with a context, and XInputdReadState is hooked once more to answer for that
// context; the HID driver's hook is the first four instructions there, and a trampoline runs them.
enum {
	VPAD_CONTEXT = 0x10000205,
	VPAD_ID = 0xA7553A52,
	XAM_BIND_ADDRESS = 0x816D9060,
	K_XAM_CALLBACKS = 0x80189EA0,
};
typedef int (*BindFunction)(uint32_t controller_id, uint32_t context, uint8_t category, int disconnect, uint8_t *user_index);
typedef void (*GuideFunction)(uint32_t context, uint32_t zero_a, uint32_t zero_b);
typedef long (*ReadStateFunction)(uint32_t context, uint32_t *packet, void *out, int *unknown);
static BindFunction xam_bind;
static GuideFunction xam_guide;
static ReadStateFunction original_read_state;
static InputFunction original_caps_ex;
typedef uint32_t (*SetStateFunction)(uint32_t user, uint32_t flags, void *vibration, uint32_t a, uint32_t b, uint32_t c);
static SetStateFunction original_set_state;
static volatile uint32_t vpad_set_calls, vpad_set_served;
static volatile uint8_t vpad_bound[LINK_MAX], vpad_user[LINK_MAX];
static volatile uint32_t vpad_packet, vpad_read_calls, vpad_read_served, vpad_caps_served, vpad_binds, vpad_guides;

// The buttons, as XInput numbers them, from a Bluetooth controller's last report (a DualShock 4's).
typedef struct {
	uint16_t buttons;
	uint8_t left_trigger, right_trigger;
	int16_t lx, ly, rx, ry;
} Gamepad;

static void gamepad_from_report(uint32_t pad, Gamepad *g)
{
	uint8_t p[9];
	for (uint32_t i = 0; i < 9; i++)
		p[i] = shared.pad[pad][i];
	uint16_t b = 0;
	const unsigned hat = p[4] & 15;
	if (hat == 7 || hat == 0 || hat == 1)
		b |= 0x0001;
	if (hat >= 5 && hat <= 7)
		b |= 0x0004;
	if (hat >= 3 && hat <= 5)
		b |= 0x0002;
	if (hat >= 1 && hat <= 3)
		b |= 0x0008;
	if (p[5] & 0x20)
		b |= 0x0010;
	if (p[5] & 0x10)
		b |= 0x0020;
	if (p[5] & 0x40)
		b |= 0x0040;
	if (p[5] & 0x80)
		b |= 0x0080;
	if (p[5] & 0x01)
		b |= 0x0100;
	if (p[5] & 0x02)
		b |= 0x0200;
	if (p[4] & 0x20)
		b |= 0x1000;
	if (p[4] & 0x40)
		b |= 0x2000;
	if (p[4] & 0x10)
		b |= 0x4000;
	if (p[4] & 0x80)
		b |= 0x8000;
	const int ly = (128 - (int)p[1]) * 256, ry = (128 - (int)p[3]) * 256;
	g->buttons = b;
	g->left_trigger = p[7];
	g->right_trigger = p[8];
	g->lx = (int16_t)(((int)p[0] - 128) * 256);
	g->ly = (int16_t)(ly > 32767 ? 32767 : ly);
	g->rx = (int16_t)(((int)p[2] - 128) * 256);
	g->ry = (int16_t)(ry > 32767 ? 32767 : ry);
}

static long hook_read_state(uint32_t context, uint32_t *packet, void *out, int *unknown)
{
	vpad_read_calls++;
	const uint32_t slot = context - VPAD_CONTEXT;
	if (context >= VPAD_CONTEXT && slot < LINK_MAX && vpad_bound[slot] && !shared.connected[slot])
		return 0x48F;
	if (context >= VPAD_CONTEXT && slot < LINK_MAX && vpad_bound[slot] && shared.connected[slot]) {
		if (!out)
			return 87;
		gamepad_from_report(slot, (Gamepad *)out);
		if (packet)
			*packet = ++vpad_packet;
		if (unknown)
			*unknown = 0;
		vpad_read_served++;
		return 0;
	}
	return original_read_state(context, packet, out, unknown);
}

static uint32_t hook_caps_ex(uint32_t unknown, uint32_t user, uint32_t flags, void *caps)
{
	const uint32_t status = ((uint32_t(*)(uint32_t, uint32_t, uint32_t, void *))(void *)original_caps_ex)(unknown, user, flags, caps);
	if (status != 0x48F || !caps)
		return status;
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		if (vpad_bound[i] && shared.connected[i] && vpad_user[i] == user) {
			uint8_t *const c = caps;
			for (uint32_t k = 0; k < 20; k++)
				c[k] = 0;
			c[0] = 1;
			c[1] = 1;
			vpad_caps_served++;
			return 0;
		}
	}
	return status;
}

// A title's vibration: XamInputSetState. For the user a Bluetooth controller is bound as, the two motor speeds (16 bits each) go to the
// plugin's rumble bytes, and the plugin sends them to the controller. Everything else, and every other user, is the original's.
// A change of the motors goes to the controller at once, on Usbd's DPC, and not at the plugin thread's next look (every 100 ms): a short
// pulse in a game would be lost, or smoothed, by that. One DPC is queued at a time; it sends whatever the motors are by then.
static Kdpc rumble_dpc;
static volatile uint32_t rumble_queued, rumble_dpc_ready;

static void rumble_routine(Kdpc *dpc, void *context, void *arg1, void *arg2)
{
	(void)dpc;
	(void)context;
	(void)arg1;
	(void)arg2;
	rumble_queued = 0;
	BARRIER();
	do_rumble_send();
}

static void kick_rumble(void)
{
	if (!rumble_dpc_ready || rumble_queued)
		return;
	rumble_queued = 1;
	(void)KeInsertQueueDpc(&rumble_dpc, NULL, NULL);
}

static uint32_t hook_set_state(uint32_t user, uint32_t flags, void *vibration, uint32_t a, uint32_t b, uint32_t c)
{
	const uint32_t result = original_set_state(user, flags, vibration, a, b, c);
	vpad_set_calls++;
	const uint32_t wanted = (user & 0xFF) == 0xFF ? 0 : user;
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		if (vpad_bound[i] && vpad_user[i] == wanted && vibration) {
			const uint8_t *const v = vibration;
			// A bound slot with no controller (it went off) isn't the pad: the one the game reads for this user is.
			int target = (int)i;
			if (!shared.connected[i]) {
				target = bluetooth_pad_for(wanted, 0);
				if (target < 0)
					return result;
			}
			// XINPUT_VIBRATION: the left (strong) and the right (weak) motor, 16 bits each.
			shared.rumble[target][0] = v[0];
			shared.rumble[target][1] = v[2];
			vpad_set_served++;
			kick_rumble();
			return 0;
		}
	}
	return result;
}


static bool is_virtual_user(uint32_t user)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (vpad_bound[i] && vpad_user[i] == user)
			return true;
	return false;
}

static bool is_ghost_user(uint32_t user)
{
	for (uint32_t i = 0; i < LINK_MAX; i++)
		if (vpad_bound[i] && !shared.connected[i] && vpad_user[i] == user)
			return true;
	return false;
}

// A function the HID driver has already hooked begins with its jump (lis r0; ori r0; mtctr r0; bctr): the four are copied into the
// trampoline as they are, which jumps to the HID driver's code, and ours takes their place.
static bool install_stub_hook(const char *label, volatile uint32_t *target, void *hook, uint32_t *trampoline, void **original)
{
	if ((target[0] >> 16) != 0x3C00 || (target[1] >> 16) != 0x6000 || target[2] != 0x7C0903A6u || target[3] != 0x4E800420u) {
		xsdk_plugin_log("bluetooth: %s isn't the HID driver's jump (%08X %08X %08X %08X); not hooked", label, (unsigned)target[0],
			(unsigned)target[1], (unsigned)target[2], (unsigned)target[3]);
		return false;
	}
	volatile uint32_t *const t = (volatile uint32_t *)trampoline;
	for (uint32_t i = 0; i < 4; i++) {
		t[i] = target[i];
		flush_code_word(&t[i]);
	}
	*original = trampoline;
	write_code_word(&target[0], 0x48000000u);
	volatile uint32_t jump[4];
	write_jump(jump, (uint32_t)(uintptr_t)hook, false);
	write_code_word(&target[1], jump[1]);
	write_code_word(&target[2], jump[2]);
	write_code_word(&target[3], jump[3]);
	write_code_word(&target[0], jump[0]);
	xsdk_plugin_log("bluetooth: hooked %s at 0x%08X", label, (unsigned)(uintptr_t)target);
	return true;
}

// The thread that makes the XAM calls: binds a controller when it connects, unbinds it when it goes, and reports the Guide
// button the way the console's own wireless driver does, on release after a short press.
static uint32_t xam_thread(void *context)
{
	(void)context;
	uint32_t down_ticks[LINK_MAX] = { 0 }, since_guide[LINK_MAX] = { 1000, 1000, 1000, 1000 };
	uint32_t ticks = 0, shown_users = 0xFFFFFFFFu;
	for (;;) {
		sleep_ms(10);
		// Which player numbers have a controller, noted when that changes: two controllers given one number show as one. Not asked
		// while a system menu is up.
		if (++ticks % 100 == 0 && original_get_state && !(xam_is_ui_active && xam_is_ui_active())) {
			uint32_t users = 0;
			for (uint32_t u = 0; u < 4; u++) {
				uint32_t scratch[8];
				if (original_get_state(u, 0, scratch) == 0)
					users |= 1u << u;
			}
			if (users != shown_users) {
				shown_users = users;
				xsdk_plugin_log("bluetooth: player numbers with a controller, one bit each: %X", (unsigned)users);
			}
		}
		for (uint32_t i = 0; i < LINK_MAX; i++) {
			const bool want = games_flag && shared.connected[i];
			if (want && !vpad_bound[i]) {
				uint8_t user = 0xFF;
				const int result = xam_bind(VPAD_ID + i, VPAD_CONTEXT + i, 0, 0, &user);
				vpad_user[i] = user == 0xFF ? 0 : user;
				BARRIER();
				vpad_bound[i] = 1;
				vpad_binds++;
				xsdk_plugin_log("bluetooth: the controller was bound to the system as user %u (result %d)", (unsigned)vpad_user[i], result);
				// Its player lights.
				kick_rumble();
			} else if (!games_flag && vpad_bound[i]) {
				vpad_bound[i] = 0;
				shared.rumble[i][0] = shared.rumble[i][1] = 0;
				BARRIER();
				(void)xam_bind(VPAD_ID + i, VPAD_CONTEXT + i, 0, 1, NULL);
				xsdk_plugin_log("bluetooth: the controller was unbound from the system");
			}
			if (since_guide[i] < 1000)
				since_guide[i]++;
			if (!vpad_bound[i] || !shared.connected[i]) {
					down_ticks[i] = 0;
					continue;
				}
				if (shared.pad[i][6] & 1) {
				down_ticks[i]++;
			} else if (down_ticks[i]) {
				const uint32_t held = down_ticks[i];
				down_ticks[i] = 0;
				if (held < 200 && xam_guide && !shared.guide_block && since_guide[i] >= 70) {
					since_guide[i] = 0;
					vpad_guides++;
					xam_guide(VPAD_CONTEXT + i, 0, 0);
				}
			}
		}
	}
	return 0;
}

// The console's own XInputdReadState begins with three plain instructions and a conditional branch (rlwinm, rlwinm, cmplwi cr6, beq
// cr6): the trampoline runs the three, then goes either way the branch would have gone.
static bool install_raw_read_hook(volatile uint32_t *target)
{
	if (target[0] != 0x546B0006u || target[1] != 0x5463073Eu || target[2] != 0x2B060000u || target[3] != 0x419A000Cu) {
		xsdk_plugin_log("bluetooth: XInputdReadState isn't what it was read to be (%08X %08X %08X %08X); not hooked", (unsigned)target[0],
			(unsigned)target[1], (unsigned)target[2], (unsigned)target[3]);
		return false;
	}
	volatile uint32_t *const t = (volatile uint32_t *)bt_trampoline_read;
	t[0] = target[0];
	t[1] = target[1];
	t[2] = target[2];
	t[3] = 0x419A0014u; // beq cr6, to the jump to the branch's target, five words on
	write_jump(&t[4], (uint32_t)(uintptr_t)&target[4], false);
	write_jump(&t[8], (uint32_t)(uintptr_t)&target[6], false);
	for (uint32_t i = 0; i < 12; i++)
		flush_code_word(&t[i]);
	original_read_state = (ReadStateFunction)(void *)bt_trampoline_read;
	write_code_word(&target[0], 0x48000000u);
	volatile uint32_t jump[4];
	write_jump(jump, (uint32_t)(uintptr_t)hook_read_state, false);
	write_code_word(&target[1], jump[1]);
	write_code_word(&target[2], jump[2]);
	write_code_word(&target[3], jump[3]);
	write_code_word(&target[0], jump[0]);
	xsdk_plugin_log("bluetooth: hooked XInputdReadState (the console's own code) at 0x%08X", (unsigned)(uintptr_t)target);
	return true;
}

static bool is_hid_stub(const volatile uint32_t *t)
{
	return (t[0] >> 16) == 0x3C00 && (t[1] >> 16) == 0x6000 && t[2] == 0x7C0903A6u && t[3] == 0x4E800420u;
}

static void install_virtual_pad(void)
{
	volatile uint32_t *const bind = (volatile uint32_t *)(uintptr_t)XAM_BIND_ADDRESS;
	volatile uint32_t *const callbacks = (volatile uint32_t *)(uintptr_t)K_XAM_CALLBACKS;
	if (bind[0] != 0x7C8B2378u || bind[1] != 0x7CA42B78u) {
		xsdk_plugin_log("bluetooth: XamUserBindDeviceCallback isn't where it was read (%08X %08X); no virtual controller", (unsigned)bind[0],
			(unsigned)bind[1]);
		return;
	}
	HANDLE kernel = 0, xam = 0;
	void *read_address = NULL, *caps_ex_address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || XexGetModuleHandle("xam.xex", &xam) != 0 ||
		!NT_SUCCESS(XexGetProcedureAddress(kernel, 486, &read_address)) || !NT_SUCCESS(XexGetProcedureAddress(xam, 685, &caps_ex_address)) ||
		!read_address || !caps_ex_address) {
		xsdk_plugin_log("bluetooth: XInputdReadState or XamInputGetCapabilitiesEx wasn't found; no virtual controller");
		return;
	}
	KeInitializeDpc(&rumble_dpc, (void *)rumble_routine, NULL);
	rumble_dpc.target_processor = usbd_processor;
	BARRIER();
	rumble_dpc_ready = 1;
	xam_bind = (BindFunction)(void *)(uintptr_t)XAM_BIND_ADDRESS;
	if (callbacks[4] == XAM_BIND_ADDRESS && (callbacks[3] >> 24) == 0x81)
		xam_guide = (GuideFunction)(void *)(uintptr_t)callbacks[3];
	xsdk_plugin_log("bluetooth: the Guide callback is 0x%08X", (unsigned)callbacks[3]);
	{
		volatile uint32_t *const rd = (volatile uint32_t *)read_address;
		const bool read_ok = is_hid_stub(rd) ? install_stub_hook("XInputdReadState", rd, (void *)hook_read_state, bt_trampoline_read,
							(void **)&original_read_state)
						     : install_raw_read_hook(rd);
		if (!read_ok)
			return;
		volatile uint32_t *const ce = (volatile uint32_t *)caps_ex_address;
		if (is_hid_stub(ce))
			(void)install_stub_hook("XamInputGetCapabilitiesEx", ce, (void *)hook_caps_ex, bt_trampoline_capsex, (void **)&original_caps_ex);
		else
			(void)install_hook("XamInputGetCapabilitiesEx", ce, 0x9421FF60u, 0x546B043Eu, (void *)hook_caps_ex, bt_trampoline_capsex,
				&original_caps_ex);
	}
	void *set_address = NULL;
	if (NT_SUCCESS(XexGetProcedureAddress(xam, 402, &set_address)) && set_address)
	{
		volatile uint32_t *const st = (volatile uint32_t *)set_address;
		if (is_hid_stub(st))
			(void)install_stub_hook("XamInputSetState", st, (void *)hook_set_state, bt_trampoline_setstate, (void **)&original_set_state);
		else
			(void)install_hook("XamInputSetState", st, 0x9421FF70u, 0x7CBE2B78u, (void *)hook_set_state, bt_trampoline_setstate,
				(InputFunction *)(void *)&original_set_state);
	}
	HANDLE thread;
	uint32_t thread_id;
	const NTSTATUS status = ExCreateThread(&thread, 0x10000, &thread_id, NULL, (void *)xam_thread, NULL, 0x10000002u);
	if (NT_SUCCESS(status))
		(void)NtClose(thread);
	xsdk_plugin_log("bluetooth: the virtual controller is ready (thread status 0x%08X)", (unsigned)status);
}

static bool file_exists(const char *path);

// Done once, when the setting is on.
static void install_game_hooks(void)
{
	if (hooks_installed)
		return;
	hooks_installed = 1;
	HANDLE module = 0;
	void *state_address = NULL, *caps_address = NULL;
	if (XexGetModuleHandle("xam.xex", &module) != 0 || !NT_SUCCESS(XexGetProcedureAddress(module, 0x191, &state_address)) ||
		!NT_SUCCESS(XexGetProcedureAddress(module, 0x190, &caps_address)) || !state_address || !caps_address) {
		xsdk_plugin_log("bluetooth: the input functions weren't found; games get nothing");
		return;
	}
	{
		void *ui_address = NULL;
		if (NT_SUCCESS(XexGetProcedureAddress(module, 0x2EC, &ui_address)) && ui_address)
			xam_is_ui_active = (uint32_t (*)(void))ui_address;
	}
	test_passthrough = file_exists(FOLDER "bluetooth_passthrough.txt");
	if (test_passthrough)
		xsdk_plugin_log("bluetooth: test: the patches only pass calls on");
	// Kernel 17559's XAM: the words after the helper call, as the probe read them.
	const bool state_ok = install_hook("XamInputGetState", (volatile uint32_t *)state_address, 0x9421FF60u, 0x3BC00000u, (void *)hook_get_state,
		bt_trampoline_state, &original_get_state);
	if (state_ok)
		(void)install_hook("XamInputGetCapabilities", (volatile uint32_t *)caps_address, 0x9421FF70u, 0x7CBF2B78u, (void *)hook_get_caps,
			bt_trampoline_caps, &original_get_caps);
	if (!state_ok)
		xsdk_plugin_log("bluetooth: the state function wasn't hooked; games get nothing");
	else if (!file_exists(FOLDER "bluetooth_novpad.txt"))
		install_virtual_pad();
	else
		xsdk_plugin_log("bluetooth: test: no virtual controller");
}

// ---- the console going away: HalReturnToFirmware is what a reboot, a halt and a power-off all call. Before it goes on, the controllers
// are let go with the reason "power off", so that they turn off with the console. Its first four instructions (mflr r12; stw r12,-8(r1);
// stwu r1,-0x60(r1); cmpwi cr6,r3,0) are plain ones, so the trampoline repeats them and goes on at the fifth.
typedef void (*HaltFunction)(uint32_t routine);
static HaltFunction original_halt;
static volatile uint32_t shutdown_done;

static uint64_t read_timebase(void)
{
	uint32_t high, low, again;
	do {
		__asm__ volatile("mftbu %0" : "=r"(high));
		__asm__ volatile("mftb %0" : "=r"(low));
		__asm__ volatile("mftbu %0" : "=r"(again));
	} while (high != again);
	return (uint64_t)high << 32 | low;
}

// Runs a function on Usbd's DPC without waiting for it (the caller may be at any level, where it can't sleep).
static void queue_on_usbd(void (*function)(void))
{
	work_function = function;
	work_done = 0;
	KeInitializeDpc(&work_dpc, (void *)work_routine, NULL);
	work_dpc.target_processor = usbd_processor;
	BARRIER();
	(void)KeInsertQueueDpc(&work_dpc, NULL, NULL);
}

static void hook_halt(uint32_t routine)
{
	if (!shutdown_done && enabled_flag && dev_state == DEV_READY) {
		bool any = false;
		for (uint32_t i = 0; i < LINK_MAX; i++)
			if (links[i].stage >= LK_ACL)
				any = true;
		if (any) {
			shutdown_done = 1;
			queue_on_usbd(do_quiet);
			// The controllers go within a moment, or it goes on without them: about 1.2 seconds, in timebase ticks (49.875 MHz).
			const uint64_t until = read_timebase() + 60000000ull;
			while (read_timebase() < until) {
				bool left = false;
				for (uint32_t i = 0; i < LINK_MAX; i++)
					if (links[i].stage >= LK_ACL)
						left = true;
				if (!left)
					break;
			}
		}
	}
	original_halt(routine);
}

static void install_shutdown_hook(void)
{
	HANDLE kernel = 0;
	void *address = NULL;
	if (XexGetModuleHandle("xboxkrnl.exe", &kernel) != 0 || !NT_SUCCESS(XexGetProcedureAddress(kernel, 0x28, &address)) || !address)
		return;
	volatile uint32_t *const target = (volatile uint32_t *)address;
	static const uint32_t expect[4] = { 0x7D8802A6u, 0x9181FFF8u, 0x9421FFA0u, 0x2F030000u };
	for (uint32_t i = 0; i < 4; i++) {
		if (target[i] != expect[i]) {
			xsdk_plugin_log("bluetooth: HalReturnToFirmware isn't what it was read to be; the controllers won't be let go at shutdown");
			return;
		}
	}
	volatile uint32_t *const t = (volatile uint32_t *)bt_trampoline_halt;
	for (uint32_t i = 0; i < 4; i++)
		t[i] = expect[i];
	write_jump(&t[4], (uint32_t)(uintptr_t)&target[4], false);
	for (uint32_t i = 0; i < 8; i++)
		flush_code_word(&t[i]);
	original_halt = (HaltFunction)(void *)bt_trampoline_halt;
	write_code_word(&target[0], 0x48000000u);
	volatile uint32_t jump[4];
	write_jump(jump, (uint32_t)(uintptr_t)hook_halt, false);
	write_code_word(&target[1], jump[1]);
	write_code_word(&target[2], jump[2]);
	write_code_word(&target[3], jump[3]);
	write_code_word(&target[0], jump[0]);
	xsdk_plugin_log("bluetooth: hooked HalReturnToFirmware at 0x%08X: the controllers are let go when the console goes away", (unsigned)(uintptr_t)address);
}

// ---- files

static ANSI_STRING ansi(const char *text)
{
	const ANSI_STRING string = { (uint16_t)strlen(text), (uint16_t)(strlen(text) + 1), text };
	return string;
}

static bool file_exists(const char *path)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	FILE_NETWORK_OPEN_INFORMATION information;
	return NT_SUCCESS(NtQueryFullAttributesFile(&attributes, &information));
}

static uint64_t file_bytes(const char *path)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	FILE_NETWORK_OPEN_INFORMATION information;
	return NT_SUCCESS(NtQueryFullAttributesFile(&attributes, &information)) ? (uint64_t)information.end_of_file : 0;
}

static int read_file(const char *path, char *buffer, uint32_t max)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	HANDLE file;
	IO_STATUS_BLOCK io_status;
	if (!NT_SUCCESS(NtCreateFile(&file, GENERIC_READ | SYNCHRONIZE, &attributes, &io_status, NULL, FILE_ATTRIBUTE_NORMAL,
			FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
		return -1;
	const NTSTATUS status = NtReadFile(file, 0, NULL, NULL, &io_status, buffer, max - 1, NULL);
	(void)NtClose(file);
	if (!NT_SUCCESS(status))
		return -1;
	buffer[io_status.information] = 0;
	return (int)io_status.information;
}

// The speaker file beside the XEX: absent is off, empty is on over USB and Bluetooth, and 'u' is on over USB only.
static void read_speaker(void)
{
	char text[4] = { 0 };
	const bool on = file_exists(SPEAKER_PATH);
	if (on && read_file(SPEAKER_PATH, text, sizeof text) < 0)
		text[0] = 0;
	speaker_on = on;
	bt_usb_only = on && text[0] == 'u';
}

static bool write_file(const char *path, const char *text, uint32_t length)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	HANDLE file;
	IO_STATUS_BLOCK io_status;
	if (!NT_SUCCESS(NtCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &attributes, &io_status, NULL, FILE_ATTRIBUTE_NORMAL,
			FILE_SHARE_READ, FILE_OVERWRITE_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
		return false;
	const NTSTATUS status = NtWriteFile(file, 0, NULL, NULL, &io_status, text, length, NULL);
	(void)NtClose(file);
	return NT_SUCCESS(status);
}

static void remove_file(const char *path)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	HANDLE file;
	IO_STATUS_BLOCK io_status;
	if (!NT_SUCCESS(NtCreateFile(&file, DELETE | SYNCHRONIZE, &attributes, &io_status, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OPEN,
			FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
		return;
	const FILE_DISPOSITION_INFORMATION disposition = { .delete_file = 1 };
	(void)NtSetInformationFile(file, &io_status, &disposition, sizeof disposition, FILE_DISPOSITION_INFORMATION_CLASS);
	(void)NtClose(file);
}

// Renames a file, replacing what has the new name; to is a whole path, as from is.
static void rename_file(const char *from, const char *to)
{
	const ANSI_STRING name = ansi(from);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	HANDLE file;
	IO_STATUS_BLOCK io_status;
	if (!NT_SUCCESS(NtCreateFile(&file, DELETE | SYNCHRONIZE, &attributes, &io_status, NULL, FILE_ATTRIBUTE_NORMAL, 0, FILE_OPEN,
			FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
		return;
	const FILE_RENAME_INFORMATION information = { .replace_if_exists = 1, .name = ansi(to) };
	(void)NtSetInformationFile(file, &io_status, &information, sizeof information, FILE_RENAME_INFORMATION_CLASS);
	(void)NtClose(file);
}

// Asks the kernel to put what is cached of the file on the disk, so that a freeze soon after doesn't lose it.
static void flush_file(const char *path)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	HANDLE file;
	IO_STATUS_BLOCK io_status;
	if (!NT_SUCCESS(NtCreateFile(&file, GENERIC_WRITE | SYNCHRONIZE, &attributes, &io_status, NULL, FILE_ATTRIBUTE_NORMAL,
			FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE)))
		return;
	(void)NtFlushBuffersFile(file, &io_status);
	(void)NtClose(file);
}

static bool make_folder(const char *path)
{
	const ANSI_STRING name = ansi(path);
	const OBJECT_ATTRIBUTES attributes = { .name = &name };
	HANDLE folder;
	IO_STATUS_BLOCK io_status;
	if (!NT_SUCCESS(NtCreateFile(&folder, GENERIC_READ | SYNCHRONIZE, &attributes, &io_status, NULL, FILE_ATTRIBUTE_NORMAL,
			FILE_SHARE_READ | FILE_SHARE_WRITE, FILE_OPEN_IF, FILE_SYNCHRONOUS_IO_NONALERT | FILE_DIRECTORY_FILE)))
		return false;
	(void)NtClose(folder);
	return true;
}

// ---- text

static const char HEX[] = "0123456789ABCDEF";

static void hex_bytes(const uint8_t *data, uint32_t length, char *out)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < length; i++) {
		out[n++] = HEX[data[i] >> 4];
		out[n++] = HEX[data[i] & 15];
		if (i + 1 < length)
			out[n++] = ' ';
	}
	out[n] = 0;
}

static uint32_t append(char *out, uint32_t at, uint32_t max, const char *text)
{
	while (*text && at + 1 < max)
		out[at++] = *text++;
	out[at] = 0;
	return at;
}

static uint32_t append_hex16(char *out, uint32_t at, uint32_t max, uint16_t value)
{
	char text[5] = { HEX[value >> 12], HEX[(value >> 8) & 15], HEX[(value >> 4) & 15], HEX[value & 15], 0 };
	return append(out, at, max, text);
}

static int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static bool parse_id(const char *text, uint16_t *vid, uint16_t *pid)
{
	uint32_t v = 0, p = 0;
	int digits = 0;
	while (hex_digit(*text) >= 0 && digits < 4) {
		v = v << 4 | (uint32_t)hex_digit(*text++);
		digits++;
	}
	if (digits == 0 || *text++ != ':')
		return false;
	digits = 0;
	while (hex_digit(*text) >= 0 && digits < 4) {
		p = p << 4 | (uint32_t)hex_digit(*text++);
		digits++;
	}
	if (digits == 0)
		return false;
	*vid = (uint16_t)v;
	*pid = (uint16_t)p;
	return true;
}

// The dashboard's choice, from "device=0A12:0001" in the config.
static void read_config(void)
{
	char text[128];
	uint16_t vid = 0, pid = 0;
	if (read_file(CONFIG_PATH, text, sizeof text) > 0) {
		enabled_flag = strstr(text, "enabled=1") != NULL;
		for (const char *line = text; *line;) {
			if (strncmp(line, "device=", 7) == 0 && parse_id(line + 7, &vid, &pid))
				break;
			const char *const next = strchr(line, '\n');
			if (!next)
				break;
			line = next + 1;
		}
	}
	chosen_vid = vid;
	chosen_pid = pid;
}

static bool kernel_ok(void)
{
	const uint32_t a = *(volatile uint32_t *)(uintptr_t)K_GUARD_A;
	const uint32_t b = *(volatile uint32_t *)(uintptr_t)K_GUARD_B;
	const uint32_t wgc = *(volatile uint32_t *)(uintptr_t)(K_WGC_DRIVER + 0x0C);
	const uint16_t dpc_type = *(volatile uint16_t *)(uintptr_t)K_USBD_DPC;
	xsdk_plugin_log("bluetooth: guard words 0x%08X 0x%08X 0x%08X, Usbd DPC type 0x%04X, kernel build %u", (unsigned)a,
		(unsigned)b, (unsigned)wgc, (unsigned)dpc_type, (unsigned)XboxKrnlVersion->build);
	return XboxKrnlVersion->build == 17559 && a == 0x3D60801B && b == 0x3BCB8048 && wgc == 0x800F3400 && dpc_type == 0x0013;
}

// ---- the keys file: address (as kept, 12 hex), key (32 hex), name, a line for each controller
static void keys_load(void)
{
	char text[1024];
	if (read_file(KEYS_PATH, text, sizeof text) <= 0)
		return;
	uint32_t count = 0;
	for (const char *line = text; *line && count < KEY_MAX;) {
		const char *const next = strchr(line, '\n');
		uint8_t raw[22];
		uint32_t i = 0;
		for (; i < 22; i++) {
			const int hi = hex_digit(line[i * 2]), lo = hex_digit(line[i * 2 + 1]);
			if (hi < 0 || lo < 0)
				break;
			raw[i] = (uint8_t)(hi << 4 | lo);
		}
		if (i == 22 && line[44] == '|') {
			KeyEntry *const k = &keys[count++];
			for (uint32_t b = 0; b < 6; b++)
				k->address[b] = raw[b];
			for (uint32_t b = 0; b < 16; b++)
				k->key[b] = raw[6 + b];
			uint32_t n = 0;
			for (const char *c = line + 45; *c && *c != '\n' && *c != '\r' && n + 1 < NAME_MAX; c++)
				k->name[n++] = *c;
			k->name[n] = 0;
			k->used = 1;
		}
		if (!next)
			break;
		line = next + 1;
	}
}

static void keys_save(void)
{
	char text[1024];
	uint32_t n = 0;
	text[0] = 0;
	for (uint32_t i = 0; i < KEY_MAX; i++) {
		if (!keys[i].used)
			continue;
		char hex[45];
		uint32_t h = 0;
		for (uint32_t b = 0; b < 6; b++) {
			hex[h++] = HEX[keys[i].address[b] >> 4];
			hex[h++] = HEX[keys[i].address[b] & 15];
		}
		for (uint32_t b = 0; b < 16; b++) {
			hex[h++] = HEX[keys[i].key[b] >> 4];
			hex[h++] = HEX[keys[i].key[b] & 15];
		}
		hex[h] = 0;
		n = append(text, n, sizeof text, hex);
		n = append(text, n, sizeof text, "|");
		n = append(text, n, sizeof text, keys[i].name);
		n = append(text, n, sizeof text, "\n");
	}
	(void)write_file(KEYS_PATH, text, n);
}

// "AA:BB:CC:DD:EE:FF", the way the dashboard writes it, into the order the plugin keeps (least significant byte first).
static bool parse_address(const char *text, uint8_t *out)
{
	for (uint32_t i = 0; i < 6; i++) {
		const int hi = hex_digit(text[i * 3]), lo = hex_digit(text[i * 3 + 1]);
		if (hi < 0 || lo < 0 || (i < 5 && text[i * 3 + 2] != ':'))
			return false;
		out[5 - i] = (uint8_t)(hi << 4 | lo);
	}
	return true;
}

static void put_address(char *out, const uint8_t *address)
{
	uint32_t n = 0;
	for (uint32_t k = 0; k < 6; k++) {
		out[n++] = HEX[address[5 - k] >> 4];
		out[n++] = HEX[address[5 - k] & 15];
		if (k < 5)
			out[n++] = ':';
	}
	out[n] = 0;
}

static const char *const stage_names[] = { "", "connecting", "linked", "pairing", "securing", "opening", "connected" };

// The status file: the state, the dongle it holds and its address, the Bluetooth devices seen.
static char status_text[2560];
static uint32_t status_length;
static char last_status[2560];

static char bd_address[24];
static char version_text[48];

static uint32_t append_pad(char *out, uint32_t at, uint32_t max, const uint8_t *address, bool ds5, const char *how)
{
	at = append(out, at, max, "\npad=");
	for (uint32_t k = 0; k < 6; k++) {
		const char pair[3] = { HEX[address[5 - k] >> 4], HEX[address[5 - k] & 15], 0 };
		at = append(out, at, max, pair);
	}
	at = append(out, at, max, ds5 ? "|5|" : "|4|");
	return append(out, at, max, how);
}

static void lights_read(void)
{
	static char text[LIGHTS_KEPT * 24 + 1];
	int got = read_file(LIGHTS_PATH, text, sizeof text - 1);
	text[got > 0 ? got : 0] = 0;
	uint32_t entries = 0;
	for (const char *line = text; *line && entries < LIGHTS_KEPT;) {
		const char *at = line;
		uint8_t bytes[6] = { 0 };
		uint32_t digits = 0;
		while (digits < 12 && hex_digit(*at) >= 0) {
			bytes[digits / 2] = (uint8_t)(bytes[digits / 2] << 4 | (uint32_t)hex_digit(*at++));
			digits++;
		}
		if (digits == 12 && at[0] == ' ' && at[1] >= '0' && at[1] < '0' + LIGHT_COLOURS && at[2] == ' ' && at[3] >= '0' &&
			at[3] < '0' + LIGHT_LEVELS) {
			for (uint32_t k = 0; k < 6; k++)
				light_table[entries].address[k] = bytes[5 - k];
			light_table[entries].colour = (uint8_t)(at[1] - '0');
			light_table[entries].level = (uint8_t)(at[3] - '0');
			entries++;
		}
		while (*line && *line != '\n')
			line++;
		if (*line)
			line++;
	}
	light_entries = entries;
}

static void write_status(const char *state_text)
{
	uint32_t n = 0;
	n = append(status_text, n, sizeof status_text, "state=");
	n = append(status_text, n, sizeof status_text, state_text);
	{
		bool dualsense = false;
		for (uint32_t i = 0; i < USB_PADS; i++)
			if (upads[i].state == USB_RUN && upads[i].is5)
				dualsense = true;
		for (uint32_t i = 0; i < LINK_MAX; i++)
			if (links[i].stage == LK_CONNECTED && links[i].ds5)
				dualsense = true;
		if (dualsense)
			n = append(status_text, n, sizeof status_text, "\ndualsense=1");
	}
	// pad=<address, most significant byte first>|<5 or 4>|<usb or bt>, a line for each Sony controller that is connected
	for (uint32_t i = 0; i < USB_PADS; i++) {
		const UsbPad *const p = &upads[i];
		if (p->state != USB_RUN || !p->reports)
			continue;
		uint8_t address[6] = { 0 };
		if (p->mac_ok)
			for (uint32_t k = 0; k < 6; k++)
				address[k] = p->mac[k];
		else
			address[0] = (uint8_t)(i + 1);
		n = append_pad(status_text, n, sizeof status_text, address, p->is5 != 0, "usb");
	}
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		const Link *const l = &links[i];
		if (l->stage == LK_CONNECTED && !usb_used[i] && l->reports && (l->ds5 || name_is_dualshock(l->name)))
			n = append_pad(status_text, n, sizeof status_text, l->address, l->ds5 != 0, "bt");
	}
	n = append(status_text, n, sizeof status_text, "\nseen=");
	for (uint32_t i = 0; i < seen_count; i++) {
		if (i)
			n = append(status_text, n, sizeof status_text, ",");
		n = append_hex16(status_text, n, sizeof status_text, seen[i].vid);
		n = append(status_text, n, sizeof status_text, ":");
		n = append_hex16(status_text, n, sizeof status_text, seen[i].pid);
	}
	n = append(status_text, n, sizeof status_text, "\naddress=");
	n = append(status_text, n, sizeof status_text, bd_address);
	n = append(status_text, n, sizeof status_text, "\nversion=");
	n = append(status_text, n, sizeof status_text, version_text);
	n = append(status_text, n, sizeof status_text, "\npads=");
	n = append_hex16(status_text, n, sizeof status_text, (uint16_t)((uintptr_t)&shared >> 16));
	n = append_hex16(status_text, n, sizeof status_text, (uint16_t)(uintptr_t)&shared);
	n = append(status_text, n, sizeof status_text, "\nscan=");
	n = append(status_text, n, sizeof status_text,
		scan_state == SCAN_SEARCHING ? "searching" : scan_state == SCAN_NAMING ? "naming" : scan_state == SCAN_DONE ? "done" : "idle");
	n = append(status_text, n, sizeof status_text, "\n");
	for (uint32_t i = 0; i < found_count && i < FOUND_MAX; i++) {
		// device=<address, most significant byte first>|<class of device>|<name>
		const Found *const f = &found[i];
		n = append(status_text, n, sizeof status_text, "device=");
		for (uint32_t k = 0; k < 6; k++) {
			const char pair[3] = { HEX[f->address[5 - k] >> 4], HEX[f->address[5 - k] & 15], 0 };
			n = append(status_text, n, sizeof status_text, pair);
			if (k < 5)
				n = append(status_text, n, sizeof status_text, ":");
		}
		n = append(status_text, n, sizeof status_text, "|");
		for (uint32_t k = 0; k < 3; k++) {
			const char pair[3] = { HEX[f->class_of_device[2 - k] >> 4], HEX[f->class_of_device[2 - k] & 15], 0 };
			n = append(status_text, n, sizeof status_text, pair);
		}
		n = append(status_text, n, sizeof status_text, "|");
		n = append(status_text, n, sizeof status_text, f->name);
		n = append(status_text, n, sizeof status_text, "\n");
	}
	for (uint32_t i = 0; i < LINK_MAX; i++) {
		const Link *const l = &links[i];
		if (l->stage == LK_FREE)
			continue;
		// link=<address>|<stage>|<name>|<last report: sticks, buttons, triggers, as hex>|<reports so far>
		char address[18];
		put_address(address, l->address);
		n = append(status_text, n, sizeof status_text, "link=");
		n = append(status_text, n, sizeof status_text, address);
		n = append(status_text, n, sizeof status_text, "|");
		n = append(status_text, n, sizeof status_text, stage_names[l->stage]);
		n = append(status_text, n, sizeof status_text, "|");
		n = append(status_text, n, sizeof status_text, l->name);
		n = append(status_text, n, sizeof status_text, "|");
		n = append(status_text, n, sizeof status_text, l->reports ? "reports" : "none");
		n = append(status_text, n, sizeof status_text, "|");
		n = append(status_text, n, sizeof status_text, "0");
		n = append(status_text, n, sizeof status_text, "\n");
	}
	if (pair_failure) {
		n = append(status_text, n, sizeof status_text, "failure=");
		n = append(status_text, n, sizeof status_text, pair_failure);
		n = append(status_text, n, sizeof status_text, "\n");
		if (failure_has) {
			char address[18];
			put_address(address, failure_address);
			n = append(status_text, n, sizeof status_text, "failure_for=");
			n = append(status_text, n, sizeof status_text, address);
			n = append(status_text, n, sizeof status_text, "\n");
		}
	}
	status_length = n;
	if (strcmp(status_text, last_status) != 0) {
		(void)write_file(STATUS_PATH, status_text, status_length);
		strcpy(last_status, status_text);
	}
}

static void drain_ring(void)
{
	while (ring_tail != ring_head) {
		const Record *const r = &ring[ring_tail];
		char hex[64 * 3 + 1];
		hex_bytes(r->data, r->length, hex);
		switch (r->kind) {
		case REC_NOTE:
			xsdk_plugin_log("bluetooth: [%u.%u] %s %d (0x%08X)", (unsigned)(r->at / 10), (unsigned)(r->at % 10), r->text, (int)r->a,
				(unsigned)r->b);
			break;
		case REC_AUDIODESC:
			xsdk_plugin_log("audio probe: descriptor %d of %d: %s", (int)r->a, (int)r->b, hex);
			break;
		case REC_DESCRIPTOR:
			xsdk_plugin_log("bluetooth: device descriptor: %s", hex);
			break;
		case REC_L2CAP_IN:
		case REC_L2CAP_OUT:
			xsdk_plugin_log("bluetooth: L2CAP %s: command 0x%02X, %d bytes: %s", r->text, (unsigned)r->a, (int)r->b, hex);
			break;
					case REC_USBPROBE:
				xsdk_plugin_log("bluetooth: usb probe: %s %d, %d bytes: %s", r->text, (int)r->a, (int)r->b, hex);
				break;
			case REC_CONFIG:
			xsdk_plugin_log("bluetooth: configuration descriptor, bytes %d of %d: %s", (int)r->a, (int)r->b, hex);
			break;
		case REC_EVENT:
			xsdk_plugin_log("bluetooth: HCI event 0x%02X, %d bytes: %s", (unsigned)r->a, (int)r->b, hex);
			break;
		case REC_BDADDR: {
			// The address comes least significant byte first; shown the usual way, most significant first.
			uint8_t reversed[6];
			for (uint32_t i = 0; i < 6; i++)
				reversed[i] = r->data[5 - i];
			char text[6 * 3 + 1];
			hex_bytes(reversed, 6, text);
			for (char *c = text; *c; c++)
				if (*c == ' ')
					*c = ':';
			xsdk_plugin_log("bluetooth: the dongle's address is %s", text);
			strcpy(bd_address, text);
			break;
		}
		case REC_VERSION:
			xsdk_plugin_log("bluetooth: local version: HCI %u (revision 0x%04X), LMP %u (subversion 0x%04X), manufacturer %u",
				(unsigned)r->data[0], (unsigned)(r->data[1] | r->data[2] << 8), (unsigned)r->data[3],
				(unsigned)(r->data[6] | r->data[7] << 8), (unsigned)(r->data[4] | r->data[5] << 8));
			{
				uint32_t n = append(version_text, 0, sizeof version_text, "HCI ");
				const char digit[3] = { (char)('0' + r->data[0] / 10 % 10), (char)('0' + r->data[0] % 10), 0 };
				n = append(version_text, n, sizeof version_text, r->data[0] >= 10 ? digit : digit + 1);
				n = append(version_text, n, sizeof version_text, ", manufacturer ");
				n = append_hex16(version_text, n, sizeof version_text, (uint16_t)(r->data[4] | r->data[5] << 8));
			}
			break;
		default:
			break;
		}
		ring_tail = (ring_tail + 1) % RING_SIZE;
	}
}

void plugin_main(HANDLE module)
{
	(void)make_folder(LOG_FOLDER);
	// Each start has its own log, and the last start's is kept beside it: a freeze's log isn't lost at the start after it.
	rename_file(LOG_PATH, OLD_LOG_PATH);
	verbose_log = file_exists(DEBUG_PATH);
	no_log = file_exists(NOLOG_PATH);
	xsdk_plugin_log_open(LOG_PATH);
	xsdk_plugin_log("bluetooth: loaded, module 0x%08X", (unsigned)module);
	if (!kernel_ok()) {
		xsdk_plugin_log("bluetooth: this kernel isn't the one the USB facts are for, so nothing is hooked; unloading");
		write_status("this kernel isn't supported");
		remove_file(TRIES_PATH);
		return;
	}
	usbd_processor = *(volatile uint8_t *)(uintptr_t)(K_USBD_DPC + 3);
	read_config();
	keys_load();
	xsdk_plugin_log("bluetooth: Usbd's processor %u, the dashboard's choice is %04X:%04X", (unsigned)usbd_processor,
		(unsigned)chosen_vid, (unsigned)chosen_pid);
	driver.flags = *(volatile uint32_t *)(uintptr_t)(K_WGC_DRIVER + 0x08);
	driver.add_device = on_add_device;
	driver.remove_device = on_remove_device;
	driver.match = on_match;
	driver.after_add = NULL;
	audio_wanted = !file_exists(NOAUDIO_PATH);
	if (audio_wanted) {
		// UsbdQueueIsochTransfer (ordinal 895), only where and as it was read.
		HANDLE kernel = 0;
		void *address = NULL;
		if (XexGetModuleHandle("xboxkrnl.exe", &kernel) == 0 && NT_SUCCESS(XexGetProcedureAddress(kernel, 895, &address)) &&
			(uintptr_t)address == 0x800D82C0u && *(const uint32_t *)address == 0x89430008u)
			queue_isoch = (void (*)(void *, IsoTransfer *, const uint16_t *))address;
		xsdk_plugin_log("audio: on; the kernel's function %s", queue_isoch ? "is as expected" : "isn't as expected, so nothing will play");
		// To find which half of the sound a freeze comes from: either can be left out by a file beside the XEX.
		if (queue_isoch && !file_exists(FOLDER "bluetooth_nocapture.txt")) {
			install_audio_capture();
			// The sound over Bluetooth, for a DualSense: a thread of its own; a file beside the XEX leaves it out.
			if (file_exists(FOLDER "bluetooth_nobtaudio.txt")) {
				xsdk_plugin_log("audio: test: no sound over Bluetooth");
			} else {
				HANDLE thread;
				uint32_t thread_id;
				(void)ExCreateThread(&thread, 0x10000, &thread_id, NULL, (void *)bt_audio_thread, NULL, 0x10000002u);
			}
		} else if (queue_isoch)
			xsdk_plugin_log("audio: test: the console's sound is not captured");
		if (file_exists(FOLDER "bluetooth_nostream.txt")) {
			queue_isoch = NULL;
			xsdk_plugin_log("audio: test: nothing is streamed to a controller");
		}
	}
	head_allowed = audio_wanted;
	if (!run_on_usbd(do_link, 2000)) {
		// The DPC may still come and use the entry: stay loaded.
		xsdk_plugin_log("bluetooth: the link didn't run on Usbd's DPC in time; staying loaded without touching anything");
		for (;;)
			sleep_ms(1000);
	}
	find_rescan();
	audio_probe = file_exists(AUDIOPROBE_PATH);
	read_speaker();
	lights_read();
	{
		char text[8];
		int got = read_file(VOLUME_PATH, text, sizeof text);
		if (got > 0 && text[0] >= '0' && text[0] <= '9') {
			uint32_t level = (uint32_t)(text[0] - '0');
			if (got > 1 && level == 1 && text[1] == '0')
				level = 10;
			volume_level = level;
		}
		got = read_file(HEADPHONE_VOLUME_PATH, text, sizeof text);
		if (got > 0 && text[0] >= '0' && text[0] <= '9') {
			uint32_t level = (uint32_t)(text[0] - '0');
			if (got > 1 && level == 1 && text[1] == '0')
				level = 10;
			headphone_level = level;
		}
	}
	{
		char text[8];
		const int got = read_file(HEADSET_VOLUME_PATH, text, sizeof text);
		if (got > 0 && text[0] >= '0' && text[0] <= '9')
			head_level = got > 1 && text[0] == '1' && text[1] == '0' ? 10u : (uint32_t)(text[0] - '0');
	}
	uint32_t saved_volume = volume_level, saved_headphone = headphone_level, saved_headset = head_level;
	if (audio_probe) {
		// Where the kernel's USB functions are, so that their code can be read through the dump file.
		static const uint16_t ordinals[] = { 740, 741, 744, 747, 748, 750, 892, 895 };
		HANDLE kernel = 0;
		if (XexGetModuleHandle("xboxkrnl.exe", &kernel) == 0)
			for (uint32_t i = 0; i < sizeof ordinals / sizeof ordinals[0]; i++) {
				void *address = NULL;
				if (NT_SUCCESS(XexGetProcedureAddress(kernel, ordinals[i], &address)))
					xsdk_plugin_log("audio probe: kernel export %u is at 0x%08X", (unsigned)ordinals[i], (unsigned)(uintptr_t)address);
			}
	}
	// The hook on the console's firmware exit is off: it stopped the plugin from starting. The reboot in the dashboard still lets the
	// controllers go, through the quiet file.
	(void)install_shutdown_hook;
	xsdk_plugin_log("bluetooth: linked as a class driver (flags 0x%08X); the rescan routine is %s", (unsigned)driver.flags,
		rescan_function ? "there" : "not there, so the dongle has to be plugged in again to be offered");

	uint32_t polls = 0, last_state = 0xFFFFFFFF, last_seen = 0;
	bool healthy = false, release_asked = false;
	uint32_t rescan_tries = 0;
	uint32_t scan_began = 0, last_scan_state = SCAN_IDLE, last_found = 0, cmd_age = 0;
	uint8_t last_stage[LINK_MAX] = { 0 };
	uint32_t link_age[LINK_MAX] = { 0 };
	bool auto_done_handled = false;
	uint32_t last_auto_scan = 0, tried_at[4] = { 0 }, tried_next = 0;
	uint8_t tried[4][6] = { { 0 } };
	uint8_t last_rumble[LINK_MAX][2] = { { 0 } };
	uint32_t connect_wait[LINK_MAX] = { 0 };
	uint32_t defer_wait[LINK_MAX] = { 0 };
	const char *last_failure = NULL;
	// XamGetCurrentTitleId (XAM 463).
	uint32_t (*get_title_id)(void) = NULL;
	uint32_t last_title = 0, last_menu = 0, last_look = 0;
	uint32_t shown_title_calls = 0, shown_system_calls = 0, shown_reads = 0;
	{
		HANDLE xam = 0;
		void *address = NULL;
		if (XexGetModuleHandle("xam.xex", &xam) == 0 && NT_SUCCESS(XexGetProcedureAddress(xam, 463, &address)))
			get_title_id = (uint32_t (*)(void))address;
	}
	for (;;) {
		sleep_ms(POLL_MS);
		polls++;
		drain_ring();
		// While a pad plays, every ten seconds: how the stream is doing.
		if (verbose_log && polls % 100 == 0) {
			const UsbPad *const owner = audio_owner;
			if (owner && (const void *)owner != &head)
				xsdk_plugin_log("audio: transfers %u, errors %u, ran dry %u, frames dropped %u", (unsigned)owner->audio_completed,
					(unsigned)owner->audio_bad, (unsigned)audio_underruns, (unsigned)audio_overruns);
		}
		{
			const uint32_t title = get_title_id ? get_title_id() : 0;
			const uint32_t menu = xam_is_ui_active ? xam_is_ui_active() != 0 : 0;
			const uint32_t at = now_tenths();
			if (last_look && at - last_look > 15)
				xsdk_plugin_log("bluetooth: [%u.%u] the plugin thread was held up for %u tenths", (unsigned)(at / 10), (unsigned)(at % 10),
					(unsigned)(at - last_look));
			last_look = at;
			// Every three seconds, while something reads the pad: who does.
			if (verbose_log && polls % 30 == 0) {
				const uint32_t t = calls_from_title, y = calls_from_system, r = vpad_read_calls;
				if (t != shown_title_calls || y != shown_system_calls || r != shown_reads)
					xsdk_plugin_log("bluetooth: [%u.%u] pad reads in the last 3 s: title %u, system %u, console's %u; menu %u",
						(unsigned)(at / 10), (unsigned)(at % 10), (unsigned)(t - shown_title_calls), (unsigned)(y - shown_system_calls),
						(unsigned)(r - shown_reads), (unsigned)menu);
				shown_title_calls = t;
				shown_system_calls = y;
				shown_reads = r;
			}
			if (title != last_title) {
				last_title = title;
				// A title that ended while a controller shook, or with the Guide held back, can't take that back itself.
				for (uint32_t i = 0; i < LINK_MAX; i++)
					shared.rumble[i][0] = shared.rumble[i][1] = 0;
				shared.guide_block = 0;
				xsdk_plugin_log("bluetooth: [%u.%u] the running title is %08X", (unsigned)(at / 10), (unsigned)(at % 10), (unsigned)title);
			}
			if (menu != last_menu) {
				last_menu = menu;
				xsdk_plugin_log("bluetooth: [%u.%u] a system menu %s", (unsigned)(at / 10), (unsigned)(at % 10), menu ? "opened" : "closed");
			}
		}
		const uint32_t state = dev_state;
		if (state != last_state) {
			xsdk_plugin_log("bluetooth: %s", dev_state_names[state]);
			last_state = state;
		}
		if (seen_count != last_seen) {
			last_seen = seen_count;
			xsdk_plugin_log("bluetooth: %u Bluetooth device(s) offered by the kernel", (unsigned)seen_count);
		}
		write_status(!enabled_flag ? "off" : state == DEV_NONE ? (chosen_vid ? "waiting for the dongle" : "no dongle chosen")
			: dev_state_names[state]);
		// Turned off with the dongle held: it is left held and idle until the console restarts. Letting go of it did not work:
		// unloading the plugin after the release, and asking Usbd to re-enumerate the dongle, both crashed the console
		// (the log ended at the call). The release code is kept, off, for when the cause is found.
		if (RELEASE_ENABLED && state == DEV_NONE)
			release_asked = false;
		if (RELEASE_ENABLED && !enabled_flag && !release_asked && polls > 20 &&
			(state == DEV_SETUP || state == DEV_RESETTING || state == DEV_READY || state == DEV_FAILED)) {
			release_asked = true;
			xsdk_plugin_log("bluetooth: turned off with the dongle held: asking Usbd to re-enumerate it");
			(void)run_on_usbd(do_reset, 2000);
		}
		// The dongle was plugged in before this driver was linked: asked for by the dashboard when the user has chosen it, or
		// once by itself a little after the plugin loaded (a title switch, which resets the ports itself, is over by then).
		// Not while a title switch could overlap: never in the first 10 seconds.
		// The plugin is loaded by the dashboard, after the title switch has reset the ports, so the dongle is looked for at once, and
		// again every half second until it is held (it may still be starting up as a USB device), up to a minute.
		if (polls >= 2 && ((polls % 5 == 0 && file_exists(USBPROBE_PATH)) || (polls == 12 && chosen_vid == 0 && !usb_active()))) {
			remove_file(USBPROBE_PATH);
			log_parked_table();
			if (!parked_device_present()) {
				xsdk_plugin_log("bluetooth: usb probe: no unrecognized device is waiting");
			} else {
				rescan_vendor = 0x054C;
				const bool offered = request_rescan();
				rescan_vendor = 0;
				xsdk_plugin_log("bluetooth: usb probe: a waiting Sony device was %s", offered ? "offered again" : "not found");
			}
		}
		const bool asked = polls >= 2 && polls % 5 == 0 && file_exists(RESCAN_PATH);
		const bool automatic = polls >= 3 && polls % 5 == 0 && polls <= 600 && chosen_vid != 0 && state == DEV_NONE;
		if (asked) {
			remove_file(RESCAN_PATH);
			// What was just chosen or switched on is read now, not at the next look.
			read_config();
		}
		if ((asked || automatic) && state == DEV_NONE && enabled_flag) {
			rescan_tries++;
			if (rescan_tries <= 3)
				xsdk_plugin_log("bluetooth: looking for the dongle (try %u)", (unsigned)rescan_tries);
			if (rescan_tries <= 2)
				log_parked_table();
			if (!parked_device_present()) {
				if (rescan_tries <= 2)
					xsdk_plugin_log("bluetooth: no unrecognized device is waiting, so no rescan yet");
			} else if (!request_rescan()) {
				if (rescan_tries <= 2)
					xsdk_plugin_log("bluetooth: the dongle isn't among the waiting devices yet (or Usbd's DPC didn't answer); nothing else was touched");
			} else {
				xsdk_plugin_log("bluetooth: reset the dongle's port, so that it is offered again");
				for (uint32_t waited = 0; waited < 4000 && dev_state == DEV_NONE; waited += POLL_MS) {
					sleep_ms(POLL_MS);
					drain_ring();
				}
				xsdk_plugin_log("bluetooth: after the rescan: %s", dev_state_names[dev_state]);
			}
		}
		if (polls % 10 == 0) {
			read_config();
			read_speaker();
			no_log = file_exists(NOLOG_PATH);
		}
		if (polls % 20 == 0 && volume_level != saved_volume) {
			saved_volume = volume_level;
			const char text[2] = { saved_volume == 10 ? '1' : (char)('0' + saved_volume), '0' };
			(void)write_file(VOLUME_PATH, text, saved_volume == 10 ? 2 : 1);
		}
		if (polls % 20 == 0 && headphone_level != saved_headphone) {
			saved_headphone = headphone_level;
			const char text[2] = { saved_headphone == 10 ? '1' : (char)('0' + saved_headphone), '0' };
			(void)write_file(HEADPHONE_VOLUME_PATH, text, saved_headphone == 10 ? 2 : 1);
		}
		if (polls % 20 == 0 && head_level != saved_headset) {
			saved_headset = head_level;
			const char text[2] = { saved_headset == 10 ? '1' : (char)('0' + saved_headset), '0' };
			(void)write_file(HEADSET_VOLUME_PATH, text, saved_headset == 10 ? 2 : 1);
		}
		if (!healthy && polls >= HEALTHY_POLLS && state != DEV_CLAIMING && state != DEV_FAILED) {
			healthy = true;
			remove_file(TRIES_PATH);
			xsdk_plugin_log("bluetooth: running well, the start is counted good");
		}
		// A line every ten seconds, put on the disk: after a freeze, the last one says about when it came and what was going on.
		if (polls % 100 == 0) {
			const uint32_t at = now_tenths();
			xsdk_plugin_log("bluetooth: [%u.%u] alive: %s; links %u/%u/%u/%u, reports %u/%u/%u/%u; audio %u sent, %u dropped; "
				"pad reads title %u, system %u; event errors %u, pipe errors %u, command %s, ring %u waiting, running title %08X",
				(unsigned)(at / 10), (unsigned)(at % 10), dev_state_names[state],
				(unsigned)links[0].stage, (unsigned)links[1].stage, (unsigned)links[2].stage, (unsigned)links[3].stage,
				(unsigned)links[0].reports, (unsigned)links[1].reports, (unsigned)links[2].reports, (unsigned)links[3].reports,
				(unsigned)bt_audio_sent, (unsigned)bt_audio_dropped, (unsigned)calls_from_title, (unsigned)calls_from_system,
				(unsigned)event_errors, (unsigned)bulk_errors, cmd_in_flight ? "waiting" : "idle",
				(unsigned)((ring_head + RING_SIZE - ring_tail) % RING_SIZE), (unsigned)last_title);
			if (!no_log)
				flush_file(LOG_PATH);
			// Appending costs more as the file grows: past 1 MB it becomes the old one and a new one starts.
			if (file_bytes(LOG_PATH) > 1024 * 1024)
				rename_file(LOG_PATH, OLD_LOG_PATH);
		}
		// A line in the log every ten seconds: what a title launch does to the dongle shows in the times between.
		if (verbose_log && polls % 100 == 0) {
			xsdk_plugin_log("bluetooth: alive: %s; links %u/%u/%u/%u reports %u/%u/%u/%u", dev_state_names[state], (unsigned)links[0].stage,
				(unsigned)links[1].stage, (unsigned)links[2].stage, (unsigned)links[3].stage, (unsigned)links[0].reports,
				(unsigned)links[1].reports, (unsigned)links[2].reports, (unsigned)links[3].reports);
			if (hooks_installed)
				xsdk_plugin_log("bluetooth: titles: state calls %u/%u/%u/%u/%u, served %u/%u/%u/%u/%u; capabilities calls %u/%u/%u/%u/%u, served %u/%u/%u/%u/%u; games flag %u",
					(unsigned)hook_state_calls[0], (unsigned)hook_state_calls[1], (unsigned)hook_state_calls[2], (unsigned)hook_state_calls[3],
					(unsigned)hook_state_calls[4], (unsigned)hook_state_served[0], (unsigned)hook_state_served[1], (unsigned)hook_state_served[2],
					(unsigned)hook_state_served[3], (unsigned)hook_state_served[4], (unsigned)hook_caps_calls[0], (unsigned)hook_caps_calls[1],
					(unsigned)hook_caps_calls[2], (unsigned)hook_caps_calls[3], (unsigned)hook_caps_calls[4], (unsigned)hook_caps_served[0],
					(unsigned)hook_caps_served[1], (unsigned)hook_caps_served[2], (unsigned)hook_caps_served[3], (unsigned)hook_caps_served[4],
					(unsigned)games_flag);
			if (xam_is_ui_active)
				xsdk_plugin_log("bluetooth: while the Guide was up, %u calls from titles got nothing pressed and %u from the system kept the pad",
					(unsigned)ui_blocked_calls, (unsigned)ui_allowed_calls);
			if (vpad_binds)
				xsdk_plugin_log("bluetooth: system pad: bound %u, reads %u, served %u, capabilities served %u, guide %u, vibration calls %u, served %u",
					(unsigned)vpad_binds, (unsigned)vpad_read_calls, (unsigned)vpad_read_served, (unsigned)vpad_caps_served, (unsigned)vpad_guides,
					(unsigned)vpad_set_calls, (unsigned)vpad_set_served);
		}
		// The motors: sent when the dashboard changes them, and again every half second while they run, so they don't stop.
		{
			bool changed = false, running = false;
			for (uint32_t i = 0; i < LINK_MAX; i++)
				for (uint32_t k = 0; k < 2; k++) {
					if (shared.rumble[i][k] != last_rumble[i][k]) {
						changed = true;
						last_rumble[i][k] = shared.rumble[i][k];
					}
					if (shared.rumble[i][k])
						running = true;
				}
			if ((state == DEV_READY || usb_active()) && (changed || (running && polls % 5 == 0)))
				(void)run_on_usbd(do_rumble_send, 500);
		}
		// A pad that is plugged in while it is also connected over Bluetooth is two controllers with one light bar: the Bluetooth link goes.
		if (polls % 5 == 1 && state == DEV_READY) {
			static uint32_t last_drop;
			for (uint32_t u = 0; u < USB_PADS; u++) {
				if (upads[u].state != USB_RUN)
					continue;
				for (uint32_t i = 0; i < LINK_MAX; i++) {
					if (links[i].stage != LK_CONNECTED || !usb_is_link(&upads[u], &links[i]) || polls - last_drop < 20)
						continue;
					dedupe_link = i;
					last_drop = polls;
					xsdk_plugin_log("bluetooth: a pad is plugged in by USB and connected by Bluetooth: the Bluetooth link %u goes", (unsigned)i);
					(void)run_on_usbd(do_dedupe_disconnect, 500);
				}
			}
		}
		if (polls % 100 == 50 && state == DEV_READY && enabled_flag)
			(void)run_on_usbd(do_check_scan, 1000);
		if (polls % 10 == 3) {
			// Controllers in games are not a setting: with Bluetooth on, they are there.
			const bool wanted = enabled_flag || usb_active();
			if (wanted && !hooks_installed && original_get_state == NULL && (state == DEV_READY || usb_active()) && polls >= 80 &&
				!file_exists(FOLDER "bluetooth_nohooks.txt"))
				install_game_hooks();
			games_flag = wanted && original_get_state != NULL && original_get_caps != NULL;
		}
		if (polls % 5 == 0 && file_exists(DUMP_PATH)) {
			char text[256];
			const int got = read_file(DUMP_PATH, text, sizeof text);
			remove_file(DUMP_PATH);
			for (const char *line = got > 0 ? text : ""; *line;) {
				uint32_t address = 0, length = 0;
				const char *at = line;
				while (hex_digit(*at) >= 0)
					address = address << 4 | (uint32_t)hex_digit(*at++);
				while (*at == ' ')
					at++;
				while (hex_digit(*at) >= 0)
					length = length << 4 | (uint32_t)hex_digit(*at++);
				// Only the kernel's own range, and a few kilobytes at most, as words.
				if ((address & 3) == 0 && ((address >= 0x80000000u && address < 0xA0000000u) || (address >= 0xE0000000u && address < 0xF0000000u)) && length > 0 && length <= 0x1000) {
					for (uint32_t o = 0; o < length; o += 32) {
						const volatile uint32_t *const w = (const volatile uint32_t *)(uintptr_t)(address + o);
						xsdk_plugin_log("dump %08X: %08X %08X %08X %08X %08X %08X %08X %08X", (unsigned)(address + o), (unsigned)w[0],
							(unsigned)w[1], (unsigned)w[2], (unsigned)w[3], (unsigned)w[4], (unsigned)w[5], (unsigned)w[6], (unsigned)w[7]);
					}
				}
				const char *const next = strchr(line, '\n');
				if (!next)
					break;
				line = next + 1;
			}
		}
		if (polls % 2 == 0 && file_exists(QUIET_PATH)) {
			remove_file(QUIET_PATH);
			xsdk_plugin_log("bluetooth: quiet: the controllers are let go, as the console turns off");
			(void)run_on_usbd(do_quiet, 1000);
		}
		// A light was set: every controller is told.
		if (polls % 3 == 0 && file_exists(RELIGHT_PATH)) {
			remove_file(RELIGHT_PATH);
			lights_read();
			(void)run_on_usbd(do_rumble_send, 1000);
		}
		if (polls % 5 == 0 && file_exists(PROBE_PATH)) {
			remove_file(PROBE_PATH);
			run_probe();
		}
		// Starting over, asked for by the dashboard.
		if (polls % 5 == 0 && file_exists(RESTART_PATH)) {
			remove_file(RESTART_PATH);
			xsdk_plugin_log("bluetooth: starting over: the dongle is reset and the pairings are read again");
			for (uint32_t i = 0; i < KEY_MAX; i++)
				keys[i].used = 0;
			keys_load();
			read_config();
			(void)run_on_usbd(do_soft_restart, 2000);
		}
		// A controller to pair with and connect to, asked for by the dashboard.
		if (polls % 5 == 0 && file_exists(PAIR_PATH)) {
			char text[64];
			const int got = read_file(PAIR_PATH, text, sizeof text);
			remove_file(PAIR_PATH);
			if (got >= 17 && parse_address(text, pair_address) && enabled_flag && state == DEV_READY) {
				xsdk_plugin_log("bluetooth: connecting to %.17s", text);
				(void)run_on_usbd(do_pair_start, 2000);
			} else {
				xsdk_plugin_log("bluetooth: a pairing was asked for, but not possible (%s)", dev_state_names[state]);
			}
		}
		// A pad that was asked to connect while it was on a cable: once the cable is out, the connection is tried.
		if (wait_state && polls % 10 == 4 && state == DEV_READY) {
			if (wait_state == 1 && !cable_holds(wait_address)) {
				wait_state = 2;
				wait_next = polls;
				xsdk_plugin_log("bluetooth: the cable is out: connecting to the pad that was asked for");
			}
			if (wait_state == 2 && polls >= wait_next) {
				const Link *const started = link_by_address(wait_address);
				if (wait_tries >= 8 || (started && started->stage != LK_FREE)) {
					wait_state = 0;
				} else {
					wait_tries++;
					wait_next = polls + 40;
					for (uint32_t i = 0; i < 6; i++)
						pair_address[i] = wait_address[i];
					(void)run_on_usbd(do_pair_start, 2000);
				}
			}
		}
		if (keys_dirty) {
			keys_dirty = 0;
			keys_save();
			xsdk_plugin_log("bluetooth: the link keys were saved");
		}
		// A command that never got its answer would hold up the rest.
		if (cmd_in_flight) {
			if (++cmd_age > 50) {
				xsdk_plugin_log("bluetooth: a command got no answer in five seconds; going on");
				cmd_in_flight = 0;
				cmd_age = 0;
				(void)run_on_usbd(cmd_pump, 1000);
			}
		} else {
			cmd_age = 0;
		}
		// Retries of refused steps, and links that got nowhere in thirty seconds.
		{
			bool work = false;
			for (uint32_t i = 0; i < LINK_MAX; i++) {
				if (links[i].stage == LK_FREE || links[i].stage == LK_CONNECTED) {
					link_age[i] = 0;
					continue;
				}
				if (links[i].retry && polls % 5 == 0)
					work = true;
				// A DualShock that is given 2.5 seconds to start the pairing itself.
				if (links[i].stage == LK_AUTH && links[i].auth_defer == 1) {
					if (++defer_wait[i] >= 25) {
						links[i].auth_defer = 2;
						defer_wait[i] = 0;
						work = true;
					}
				} else {
					defer_wait[i] = 0;
				}
				if (links[i].stage == LK_L2CAP && links[i].ch[0].state == CH_NONE && !links[i].outgoing) {
					if (++connect_wait[i] == 15) {
						connect_mask |= 1u << i;
						work = true;
					}
				} else {
					connect_wait[i] = 0;
				}
				if (++link_age[i] > 300) {
					timeout_mask |= 1u << i;
					link_age[i] = 0;
					work = true;
				}
			}
			if (work)
				(void)run_on_usbd(do_housekeeping, 1000);
		}
		// What the controllers do, in the log.
		for (uint32_t i = 0; i < LINK_MAX; i++) {
			if (links[i].stage != last_stage[i]) {
				last_stage[i] = links[i].stage;
				xsdk_plugin_log("bluetooth: link %u: %s", (unsigned)i, links[i].stage ? stage_names[links[i].stage] : "gone");
			}
		}
		if (pair_failure != last_failure) {
			last_failure = pair_failure;
			if (pair_failure)
				xsdk_plugin_log("bluetooth: %s", pair_failure);
		}
		// Auto-connect: on while the file is there. The plugin searches by itself when no controller is being connected, and pairs with the
		// first game controller that answers; the one that connects becomes player 1.
		if (polls % 10 == 7) {
			auto_flag = enabled_flag && file_exists(AUTO_PATH);
		}
		// A finished search is looked at once, before the next one can start: a game controller in it is connected to.
		if (scan_state != SCAN_DONE)
			auto_done_handled = false;
		if (auto_flag && scan_state == SCAN_DONE && !auto_done_handled) {
			auto_done_handled = true;
			last_auto_scan = polls;
			{
					// The first game controller that isn't connected, and wasn't tried a moment ago.
					for (uint32_t i = 0; i < found_count; i++) {
						const uint32_t cod = (uint32_t)(found[i].class_of_device[0] | found[i].class_of_device[1] << 8 | found[i].class_of_device[2] << 16);
						const bool gamepad = ((cod >> 8) & 0x1F) == 5 && (((cod >> 2) & 0x0F) == 1 || ((cod >> 2) & 0x0F) == 2);
						if (!gamepad || link_by_address(found[i].address))
							continue;
						bool recent = false;
						for (uint32_t k = 0; k < 4; k++) {
							bool same = true;
							for (uint32_t b = 0; b < 6; b++)
								if (tried[k][b] != found[i].address[b])
									same = false;
							if (same && polls - tried_at[k] < 150)
								recent = true;
						}
						if (recent)
							continue;
						for (uint32_t b = 0; b < 6; b++) {
							pair_address[b] = found[i].address[b];
							tried[tried_next][b] = found[i].address[b];
						}
						tried_at[tried_next] = polls;
						tried_next = (tried_next + 1) % 4;
						xsdk_plugin_log("bluetooth: auto-connect: a game controller was found; connecting to it");
						(void)run_on_usbd(do_pair_start, 2000);
						break;
					}
				}
				
		}
		if (auto_flag && state == DEV_READY && scan_state != SCAN_SEARCHING && scan_state != SCAN_NAMING && polls - last_auto_scan >= 50 &&
			!any_link_busy()) {
			uint32_t connected = 0;
			for (uint32_t i = 0; i < LINK_MAX; i++)
				if (links[i].stage == LK_CONNECTED)
					connected++;
			if (connected < LINK_MAX) {
				last_auto_scan = polls;
				scan_began = polls;
				(void)run_on_usbd(do_scan_start, 2000);
			}
		}
		// A search asked for by the dashboard.
		if (polls % 5 == 0 && file_exists(SCAN_PATH)) {
			remove_file(SCAN_PATH);
			if (!enabled_flag || state != DEV_READY) {
				xsdk_plugin_log("bluetooth: a search was asked for, but the dongle isn't ready (%s)", dev_state_names[state]);
			} else if (scan_state == SCAN_SEARCHING || scan_state == SCAN_NAMING) {
				xsdk_plugin_log("bluetooth: a search is already going");
			} else {
				xsdk_plugin_log("bluetooth: searching for devices");
				scan_began = polls;
				(void)run_on_usbd(do_scan_start, 2000);
			}
		}
		if ((scan_state == SCAN_SEARCHING || scan_state == SCAN_NAMING) && polls - scan_began > 400) {
			// A search is ten seconds and a few names: if it's still on after forty, it's over.
			xsdk_plugin_log("bluetooth: the search took too long; ending it");
			scan_state = SCAN_DONE;
		}
		if (scan_state != last_scan_state) {
			last_scan_state = scan_state;
			if (verbose_log)
				xsdk_plugin_log("bluetooth: search: %s", scan_state == SCAN_SEARCHING ? "searching" : scan_state == SCAN_NAMING ? "asking names"
				: scan_state == SCAN_DONE ? "done" : "idle");
			if (verbose_log && scan_state == SCAN_DONE) {
					for (uint32_t i = 0; i < found_count; i++)
				for (uint32_t i = 0; i < found_count; i++)
					xsdk_plugin_log("bluetooth: found %02X:%02X:%02X:%02X:%02X:%02X class %02X%02X%02X \"%s\"", found[i].address[5],
						found[i].address[4], found[i].address[3], found[i].address[2], found[i].address[1], found[i].address[0],
						found[i].class_of_device[2], found[i].class_of_device[1], found[i].class_of_device[0], found[i].name);
			}
		}
		if (found_count != last_found) {
			last_found = found_count;
			if (verbose_log)
				xsdk_plugin_log("bluetooth: %u device(s) answered the search so far", (unsigned)found_count);
		}
		// Unloading is off: the plugin stays until the console restarts (see above). The code below is kept for a build that
		// proves it safe.
		if (UNLOAD_ENABLED && polls % 5 == 0 && file_exists(UNLOAD_PATH))
			break;
	}

	// Unload: no new devices, let go of the one held, and only then leave: the kernel would call into code that isn't
	// there after.
	xsdk_plugin_log("bluetooth: unloading");
	(void)run_on_usbd(do_unlink, 2000);
	if (node_in_use) {
		// A dongle that's still plugged in is made to re-enumerate, so the kernel takes it back whole: Usbd then calls
		// the remove callback, which lets go of it. Letting go of it by hand alone left the kernel holding a device it had
		// freed, and the next rescan after that crashed the console.
		xsdk_plugin_log("bluetooth: asking Usbd to re-enumerate the dongle, so that it's left as the kernel expects");
		(void)run_on_usbd(do_reset, 2000);
		for (uint32_t waited = 0; waited < 3000 && dev_state != DEV_NONE; waited += POLL_MS) {
			sleep_ms(POLL_MS);
			drain_ring();
		}
		if (dev_state != DEV_NONE && dev_state != DEV_CLOSING) {
			xsdk_plugin_log("bluetooth: no removal came; letting go of the dongle by hand");
			(void)run_on_usbd(do_close, 2000);
		}
	}
	for (uint32_t waited = 0; waited < 3000 && dev_state != DEV_NONE; waited += POLL_MS) {
		sleep_ms(POLL_MS);
		drain_ring();
	}
	drain_ring();
	if (dev_state != DEV_NONE) {
		xsdk_plugin_log("bluetooth: the dongle wasn't let go; staying loaded so the kernel has nothing to call into");
		write_status("couldn't let go of the dongle; restart the console");
		for (;;)
			sleep_ms(1000);
	}
	sleep_ms(100);
	remove_file(UNLOAD_PATH);
	write_status("off");
	xsdk_plugin_log("bluetooth: unloaded");
}
